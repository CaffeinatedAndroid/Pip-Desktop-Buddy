#include <Arduino.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <Preferences.h>
#include <WiFi.h>
#include <Wire.h>
#include <atomic>
#include <cJSON.h>
#include <esp_sntp.h>
#include <iterator>
#include <time.h>
#include "WeatherRootCA.h"
#include "PhoneSync.h"

// ===== 01. Pip board pins, servo axes, timing, and behavior tables =====
constexpr int TRIG_PIN = 9;  // Shares the BOOT button and its pull-up.
constexpr int ECHO_PIN = 10;  // 3.3 V echo; shares the onboard RGB LED data line.
constexpr int BASE_SERVO_PIN = 3;
constexpr int TOUCH_LED_PIN = 8;  // Active-low touch LED; brightness duty is inverted.
constexpr int SDA_PIN = 4;
constexpr int SCL_PIN = 5;
constexpr int HEAD_SERVO_PIN = 1;
constexpr int SERVO_NEUTRAL_US = 1500;
constexpr int BASE_HOME_US = SERVO_NEUTRAL_US - 55;
constexpr int HEAD_FORWARD_US = SERVO_NEUTRAL_US;  // Calibrate the physical 90-degree position here.
constexpr int SERVO_PWM_HZ = 50;
constexpr int SERVO_PWM_BITS = 14;
constexpr int HEAD_TEST_OFFSETS_US[] = {-300, 300, 0};
constexpr int BODY_SERVO_PIN = 0;  // Forward/back tilt.
constexpr int LED_PIN = 7;  // Active-high clock/touch LED; on means 100% brightness.
constexpr int LEFT_TOUCH_PIN = 6;  // Head touch.
constexpr int RIGHT_TOUCH_PIN = 2;  // Base touch sensor; GPIO2 is a boot strap.
constexpr int BUZZER_PIN = 20;
constexpr int BUZZER_PWM_BITS = 10;
// analogWrite uses an 8-bit PWM value: 255 is full output on the active-high LED.
constexpr int LED_PWM_MAX = 255;
constexpr int TOUCH_LED_MIN_PERCENT = 5;
constexpr int TOUCH_LED_MAX_PERCENT = 15;
constexpr uint32_t TOUCH_LED_RAMP_MS = 500;  // One half of the 5%-to-15%-to-5% breathing cycle.
constexpr int WIDTH = 128;
constexpr int HEIGHT = 64;
constexpr int WAKE_DISTANCE_MM = 300;
constexpr int KEEP_AWAKE_DISTANCE_MM = 350;
constexpr uint32_t PRESENCE_HOLD_MS = 15000;
constexpr uint32_t FACE_MS = 6000;
constexpr uint32_t UWU_START_MS = 3600;
constexpr uint32_t IDLE_CYCLE_MS = 14500;
constexpr int IDLE_HEAD_SWING_US = 225;

enum class Expression { Sleeping, Neutral, Smile, Uwu };

// One idle animation phase: end time, head/eye offsets, eye height, expression.
struct IdlePose {
  uint32_t untilMs;
  int headOffsetUs;
  int eyeOffsetPx;
  int eyeHeight;
  Expression expression;
};

constexpr IdlePose IDLE_POSES[] = {
  {1800,                    0,  0,  3, Expression::Sleeping},
  {5200,  -IDLE_HEAD_SWING_US, -3, 20, Expression::Neutral},
  {9600,   IDLE_HEAD_SWING_US,  3, 23, Expression::Smile},
  {12300,                   0,  0, 23, Expression::Uwu},
  {IDLE_CYCLE_MS,           0,  0,  8, Expression::Sleeping}
};
enum class Gesture { None, Dance, Happy };

// One gesture frame: time boundary, three servo offsets, face details.
struct GesturePose {
  uint16_t untilMs;
  int16_t baseUs;
  int16_t bodyUs;
  int16_t headUs;
  int8_t eyeOffset;
  uint8_t eyeHeight;
  Expression expression;
};

// Runtime state for a servo axis that is attached only during movement.
struct GestureAxis {
  int pin;
  int homeUs = SERVO_NEUTRAL_US;
  int pulseUs = homeUs;
  bool attached = false;
  uint32_t homeStartedAt = 0;
};

enum class SweepResult { Holding, Reached, Complete, ReadbackFailed };

// State machine for stepping through diagnostic positions without delays.
struct ServoSweep {
  int stage = -1;
  bool settled = false;
  uint32_t settledAt = 0;

  bool active() const { return stage >= 0; }
  void start() { stage = 0; settled = false; }
  void cancel() { stage = -1; }
};

// Offsets from each axis's neutral pulse. Both routines end at neutral.
// Each row holds the time boundary and offsets for one non-blocking dance pose.
constexpr GesturePose DANCE_POSES[] = {
    {500,    0,   0,    0,  0, 23, Expression::Smile},
    {1330, -90,  65,  115,  3, 18, Expression::Smile},
    {2260,  90, -55, -115, -3, 23, Expression::Uwu},
    {3150, -80,  55,  100,  3, 18, Expression::Smile},
    {4020,  70, -50,  -90, -2, 23, Expression::Uwu},
    {5000,   0,   0,    0,  0, 23, Expression::Smile},
};

// The shorter happy routine uses the same pose timeline as the dance.
constexpr GesturePose HAPPY_POSES[] = {
    {400,    0,   0,   0,  0, 23, Expression::Smile},
    {1010,   0,  55, -65, -2, 23, Expression::Uwu},
    {1660,   0, -35,  65,  2, 23, Expression::Uwu},
    {2450,   0,   0,   0,  0, 22, Expression::Smile},
};

constexpr char WIFI_SETUP_HELP[] =
    "Wi-Fi: use Pip app with both touch pads held, or USB SSID <network>, PASS <password>. USB also supports FORGET, PHONESYNC, BASEHOME, BODYHOME.";
// Brisbane uses fixed AEST (UTC+10), with no daylight-saving change.
constexpr char NTP_SERVER[] = "au.pool.ntp.org";
constexpr char TIME_ZONE[] = "AEST-10";
constexpr char WEATHER_URL[] =
    "https://api.open-meteo.com/v1/forecast"
    "?latitude=-27.47&longitude=153.03&current=temperature_2m"
    "&temperature_unit=celsius&forecast_days=1";

// Debounce state for one digital touch sensor.
struct TouchInput {
  int pin;
  bool sampled = false;
  bool pressed = false;
  uint32_t changedAt = 0;
};

// Stored byte layout also used by the BLE Wi-Fi provisioning queue.
struct WifiConfig {
  char ssid[33];
  char password[65];
};

// Worker cadence: refresh valid readings every 10 minutes, retry failures after 1 minute.
constexpr uint32_t WEATHER_REFRESH_MS = 10 * 60 * 1000;
constexpr uint32_t WEATHER_RETRY_MS = 60 * 1000;
// These flags are read by both the main loop and the background weather task.
std::atomic<bool> clockSynced{false};
std::atomic<bool> ntpSynced{false};
QueueHandle_t weatherResults = nullptr;
uint8_t oled = 0;
uint8_t frame[WIDTH * HEIGHT / 8];
// NAN means no valid reading has arrived yet.
float temperature = NAN;
uint32_t weatherReceivedAt = 0;
// Shared robot state consumed by the screen, head, sound, and gestures.
bool awake = false;
uint32_t awakeSince = 0;
uint32_t idleSince = 0;
bool headPwmReady = false;
int headCurrentUs = HEAD_FORWARD_US;
ServoSweep headSweep;
uint32_t lastPresenceAt = 0;
Gesture gesture = Gesture::None;
uint32_t gestureStartedAt = 0;
uint32_t presenceSoundStartedAt = 0;
uint16_t presenceSoundHz = 0;
// True while either debounced pad is held; used by both LED outputs.
bool touchLedsActive = false;
uint32_t touchLedStartedAt = 0;

// ===== 02. Proximity wake and idle state =====
// Mark the robot active and optionally queue a short proximity/touch chirp.
void wakeRobot(uint32_t now, const char *reason, bool chirp = true) {
  lastPresenceAt = now;
  if (!awake) {
    awake = true;
    awakeSince = now;
    if (chirp) {
      presenceSoundStartedAt = now;
      presenceSoundHz = 2900;
    }
    Serial.printf("Robot awake: %s\n", reason);
  }
}

void updatePresence(uint32_t now) {
  constexpr uint32_t SAMPLE_INTERVAL_MS = 100;
  constexpr uint32_t ECHO_TIMEOUT_US = 9000;
  static uint32_t lastSampleAt = 0;
  static uint8_t nearSamples = 0;
  static bool firstEchoLogged = false;

  if (now - lastSampleAt >= SAMPLE_INTERVAL_MS) {
    lastSampleAt = now;
    digitalWrite(TRIG_PIN, HIGH);
    delayMicroseconds(15);  // Allow the open-drain pull-up to raise TRIG.
    digitalWrite(TRIG_PIN, LOW);
    const uint32_t echoUs = pulseIn(ECHO_PIN, HIGH, ECHO_TIMEOUT_US);
    // An echo travels to the target and back. Ignore anything inside the sensor's blind zone.
    const int distanceMm = (echoUs * 343 + 1000) / 2000;
    const bool valid = distanceMm >= 20;
    if (valid && !firstEchoLogged) {
      Serial.printf("Ultrasonic echo: %d mm\n", distanceMm);
      firstEchoLogged = true;
    }
    const int threshold = awake ? KEEP_AWAKE_DISTANCE_MM : WAKE_DISTANCE_MM;
    if (!valid || distanceMm > threshold) {
      nearSamples = 0;
    } else {
      if (nearSamples < 2) {
        ++nearSamples;
      }
      if (nearSamples == 2) {
        wakeRobot(now, "ultrasonic proximity");
      }
    }
  }
  if (awake && now - lastPresenceAt >= PRESENCE_HOLD_MS) {
    awake = false;
    idleSince = now;
    nearSamples = 0;
    presenceSoundStartedAt = now;
    presenceSoundHz = 2100;
    Serial.println("Robot idle: proximity hold expired");
  }
}

const IdlePose &idlePoseAt(uint32_t now) {
  constexpr size_t LAST_POSE = sizeof(IDLE_POSES) / sizeof(IDLE_POSES[0]) - 1;
  const uint32_t phase = (now - idleSince) % IDLE_CYCLE_MS;
  for (const IdlePose &pose : IDLE_POSES) {
    if (phase < pose.untilMs) {
      return pose;
    }
  }
  return IDLE_POSES[LAST_POSE];
}

// ===== 03. Servo PWM, gesture choreography, homing, and motion =====
// Convert a pulse width in microseconds to the ESP32 LEDC duty count.
uint32_t servoDuty(int pulseUs) {
  constexpr int PERIOD_US = 1000000 / SERVO_PWM_HZ;
  return ((1 << SERVO_PWM_BITS) * pulseUs + PERIOD_US / 2) / PERIOD_US;
}

// Send one calibrated servo pulse using the shared 50 Hz PWM frequency.
bool setServoPulse(int pin, int pulseUs) {
  return ledcWrite(pin, servoDuty(pulseUs));
}

// Move in small pulse increments so multi-axis gestures do not jump suddenly.
bool moveServoTowards(int pin, int target, int maxStep, int &currentUs) {
  if (target == currentUs) {
    return true;
  }
  const int next = currentUs + constrain(target - currentUs, -maxStep, maxStep);
  if (!setServoPulse(pin, next)) {
    return false;
  }
  currentUs = next;
  return true;
}

void idleServoPin(int pin) {
  pinMode(pin, OUTPUT);
  digitalWrite(pin, LOW);
}

// Call after the servo has reached its target and a PWM period has elapsed.
// Check PWM readback after the servo reaches a test point, then hold before advancing.
SweepResult settleSweep(ServoSweep &sweep, int pin, int target, int count,
                       uint32_t holdMs, uint32_t now) {
  if (!sweep.settled) {
    if (ledcReadFreq(pin) != SERVO_PWM_HZ || ledcRead(pin) != servoDuty(target)) {
      return SweepResult::ReadbackFailed;
    }
    sweep.settled = true;
    sweep.settledAt = now;
    return SweepResult::Reached;
  }
  if (now - sweep.settledAt >= holdMs) {
    sweep.settled = false;
    if (++sweep.stage == count) {
      return SweepResult::Complete;
    }
  }
  return SweepResult::Holding;
}

// Detach PWM and leave the pin low so an idle servo is not driven continuously.
void stopHead() {
  if (headPwmReady) {
    ledcDetach(HEAD_SERVO_PIN);
  }
  headPwmReady = false;
  headSweep.cancel();
  idleServoPin(HEAD_SERVO_PIN);
}

// Attach the head servo and place it at the calibrated forward position.
bool startHead() {
  if (headPwmReady) {
    return true;
  }
  if (!ledcAttach(HEAD_SERVO_PIN, SERVO_PWM_HZ, SERVO_PWM_BITS)) {
    return false;
  }
  headPwmReady = true;
  headCurrentUs = HEAD_FORWARD_US;
  if (!setServoPulse(HEAD_SERVO_PIN, headCurrentUs)) {
    stopHead();
  }
  return headPwmReady;
}

// Begin the three-point head servo pulse/readback diagnostic.
void startHeadTest() {
  if (!headSweep.active()) {
    headSweep.start();
    Serial.println("Head test: sweep starting");
  }
}

GestureAxis danceBase{BASE_SERVO_PIN, BASE_HOME_US};
GestureAxis gestureBody{BODY_SERVO_PIN};
// Release temporary base/body PWM after a gesture or homing step completes.
void releaseGestureAxis(GestureAxis &axis) {
  if (axis.attached) {
    ledcDetach(axis.pin);
    idleServoPin(axis.pin);
    axis.attached = false;
  }
}

// Attach an axis only when needed and ease it toward home plus pose offset.
bool stepGestureAxis(GestureAxis &axis, int offset) {
  if (!axis.attached) {
    if (!offset) {
      return true;
    }
    if (!ledcAttach(axis.pin, SERVO_PWM_HZ, SERVO_PWM_BITS)) {
      return false;
    }
    axis.attached = true;
    axis.pulseUs = axis.homeUs;
  }
  return moveServoTowards(axis.pin, axis.homeUs + offset, 7, axis.pulseUs);
}

// Stop both gesture axes and choose whether the clock panel follows the animation.
void stopGesture(uint32_t now, bool completed) {
  const Gesture previous = gesture;
  if (previous == Gesture::None) {
    return;
  }
  releaseGestureAxis(danceBase);
  releaseGestureAxis(gestureBody);
  gesture = Gesture::None;
  if (completed && previous == Gesture::Dance) {
    awakeSince = now - FACE_MS;  // Reveal clock and weather after the dance.
  } else {
    awakeSince = now;
  }
  if (awake) {
    lastPresenceAt = now;
  }
  Serial.println(completed ? "Animation: complete" : "Animation: stopped");
}

// Ignore gestures during alarm/servo diagnostics; otherwise start a named routine.
void startGesture(Gesture next, uint32_t now) {
  if (!headPwmReady || gesture != Gesture::None || headSweep.active() ||
      danceBase.attached || gestureBody.attached || PhoneSync::alarmShowing) {
    return;
  }
  wakeRobot(now, "gesture", false);
  gesture = next;
  gestureStartedAt = now;
  Serial.println(next == Gesture::Dance ? "Animation: dance started"
                                         : "Animation: happy started");
}

// Drive an axis to its configured home pulse for a one-second verification.
void homeAxis(GestureAxis &axis, uint32_t now) {
  stopGesture(now, false);
  if (!axis.attached) {
    axis.attached = ledcAttach(axis.pin, SERVO_PWM_HZ, SERVO_PWM_BITS);
  }
  if (!axis.attached || !setServoPulse(axis.pin, axis.homeUs)) {
    releaseGestureAxis(axis);
    Serial.printf("Servo home GPIO%d: PWM unavailable\n", axis.pin);
    return;
  }
  axis.pulseUs = axis.homeUs;
  axis.homeStartedAt = now;
}

// Verify a homing PWM command, then release that servo output.
void updateAxisHome(GestureAxis &axis, uint32_t now) {
  if (!axis.attached || now - axis.homeStartedAt < 1000) {
    return;
  }
  const bool verified = ledcReadFreq(axis.pin) == SERVO_PWM_HZ &&
                        ledcRead(axis.pin) == servoDuty(axis.homeUs);
  releaseGestureAxis(axis);
  if (verified) {
    Serial.printf("Servo home GPIO%d: %d us at %d Hz, output released\n",
                  axis.pin, axis.homeUs, SERVO_PWM_HZ);
  } else {
    Serial.printf("Servo home GPIO%d: PWM readback failed\n", axis.pin);
  }
}

// Select the current pose by elapsed time and advance servo motion every 20 ms.
const GesturePose *updateGesture(uint32_t now) {
  static uint32_t lastStep = 0;
  static const GesturePose *lastPose = nullptr;
  if (gesture == Gesture::None) {
    updateAxisHome(danceBase, now);
    updateAxisHome(gestureBody, now);
    lastPose = nullptr;
    return nullptr;
  }
  if (PhoneSync::alarmShowing) {
    stopGesture(now, false);
    return nullptr;
  }
  const bool dance = gesture == Gesture::Dance;
  const GesturePose *poses = dance ? DANCE_POSES : HAPPY_POSES;
  const size_t count = dance ? sizeof(DANCE_POSES) / sizeof(DANCE_POSES[0])
                             : sizeof(HAPPY_POSES) / sizeof(HAPPY_POSES[0]);
  const uint32_t elapsed = now - gestureStartedAt;
  const GesturePose *pose = poses;
  while (pose != poses + count && elapsed >= pose->untilMs) {
    ++pose;
  }
  if (pose == poses + count) {
    stopGesture(now, true);
    return nullptr;
  }
  if (now - lastStep >= 20) {
    lastStep = now;
    if (!stepGestureAxis(danceBase, pose->baseUs) ||
        !stepGestureAxis(gestureBody, pose->bodyUs)) {
      Serial.println("Animation: servo PWM failed");
      stopGesture(now, false);
      return nullptr;
    }
    if (pose != lastPose) {
      Serial.printf("Animation pose: base %d, body %d, head %d us offset\n",
                    pose->baseUs, pose->bodyUs, pose->headUs);
      lastPose = pose;
    }
  }
  return pose;
}

// Select alarm, gesture, or proximity tones without blocking the display loop.
void updateBuzzer(uint32_t now) {
  // MIDI note numbers for an original monophonic alarm melody. Zero is a rest.
  constexpr uint8_t ALARM_NOTES[] = {96, 100, 103, 100, 101, 103, 105, 0, 0, 0};
  constexpr uint32_t ALARM_BEAT_MS = 190;
  constexpr uint32_t ALARM_NOTE_MS = 150;
  static uint32_t previousHz = 0;
  static bool reportPending = false;
  static bool alarmWasShowing = false;
  static uint32_t alarmStartedAt = 0;
  uint32_t hz = 0;
  const uint32_t elapsed = now - gestureStartedAt;
  if (PhoneSync::alarmShowing) {
    presenceSoundHz = 0;
    if (!alarmWasShowing) {
      alarmStartedAt = now;
    }
    const uint32_t position = (now - alarmStartedAt) % (std::size(ALARM_NOTES) * ALARM_BEAT_MS);
    const uint8_t note = ALARM_NOTES[position / ALARM_BEAT_MS];
    if (note && position % ALARM_BEAT_MS < ALARM_NOTE_MS) {
      hz = lroundf(440.0f * exp2f((note - 69) / 12.0f));
    }
  } else if (gesture != Gesture::None) {
    presenceSoundHz = 0;
    if (gesture == Gesture::Happy && elapsed < 160) {
      hz = 3000;
    } else if (gesture == Gesture::Dance) {
      if (elapsed < 150) {
        hz = 2700;
      } else if (elapsed >= 530 && elapsed < 710) {
        hz = 3200;
      }
    }
  } else if (presenceSoundHz != 0) {
    if (now - presenceSoundStartedAt < (awake ? 140U : 95U)) {
      hz = presenceSoundHz;
    } else {
      presenceSoundHz = 0;
    }
  }
  alarmWasShowing = PhoneSync::alarmShowing;

  if (hz != previousHz) {
    if (previousHz != 0) {
      ledcDetach(BUZZER_PIN);
      pinMode(BUZZER_PIN, OUTPUT);
      digitalWrite(BUZZER_PIN, LOW);
    }
    previousHz = hz;
    // The 10-bit buzzer PWM uses a different timer from the 14-bit servos.
    reportPending = hz != 0 && ledcAttach(BUZZER_PIN, hz, BUZZER_PWM_BITS) &&
                    ledcWrite(BUZZER_PIN, 1U << (BUZZER_PWM_BITS - 1));
    if (hz != 0 && !reportPending) {
      Serial.println("Buzzer: PWM unavailable");
    }
    return;
  }
  // Duty readback latches on the next PWM period.
  if (reportPending) {
    const uint32_t actualHz = ledcReadFreq(BUZZER_PIN);
    if (actualHz != 0) {
      reportPending = false;
      Serial.printf("Buzzer: %lu Hz; head servo PWM: %lu Hz\n",
                    static_cast<unsigned long>(actualHz),
                    static_cast<unsigned long>(ledcReadFreq(HEAD_SERVO_PIN)));
    }
  }
}

// Give diagnostics and active gestures priority over idle head motion.
void updateHead(uint32_t now, const IdlePose &idlePose, const GesturePose *pose) {
  if (!headPwmReady) {
    return;
  }
  static uint32_t lastStep = 0;
  static int lastTarget = -1;
  static bool reportedForward = false;
  const bool testing = headSweep.active();
  const bool reacting = awake;
  const int offset = testing ? HEAD_TEST_OFFSETS_US[headSweep.stage]
                     : pose ? pose->headUs : (reacting ? 0 : idlePose.headOffsetUs);
  const int target = HEAD_FORWARD_US + offset;
  if (target != lastTarget) {
    if (!reacting && !testing) {
      Serial.printf("Head: idle target %d us\n", target);
    }
    lastTarget = target;
  }
  if (!reacting) {
    reportedForward = false;
  }
  if (now - lastStep >= 20 && headCurrentUs != target) {
    lastStep = now;
    const int maxStep = (reacting || testing) ? 8 : 3;
    if (!moveServoTowards(HEAD_SERVO_PIN, target, maxStep, headCurrentUs)) {
      stopHead();
      Serial.println("Head: PWM update failed");
      return;
    }
  }
  if (testing && headCurrentUs == target && now - lastStep >= 30) {
    switch (settleSweep(headSweep, HEAD_SERVO_PIN, target, std::size(HEAD_TEST_OFFSETS_US), 900, now)) {
      case SweepResult::Reached:
        Serial.printf("Head test: %d us at %d Hz on GPIO%d\n", target, SERVO_PWM_HZ, HEAD_SERVO_PIN);
        break;
      case SweepResult::ReadbackFailed:
        Serial.printf("Head test: PWM readback mismatch (%lu Hz, duty %lu)\n",
                      static_cast<unsigned long>(ledcReadFreq(HEAD_SERVO_PIN)),
                      static_cast<unsigned long>(ledcRead(HEAD_SERVO_PIN)));
        headSweep.cancel();
        return;
      case SweepResult::Complete:
        headSweep.cancel();
        if (!awake) {
          idleSince = now;
        }
        Serial.println("Head test: sweep complete");
        break;
      case SweepResult::Holding:
        break;
    }
  }
  if (!testing && !pose && reacting && headCurrentUs == HEAD_FORWARD_US && !reportedForward) {
    Serial.printf("Head: forward 90-degree command, %d us\n", HEAD_FORWARD_US);
    reportedForward = true;
  }
}

// ===== 04. Touch debounce, BLE-window gesture, and user actions =====
// Debounce one touch pad and return true only on a stable press edge.
bool touchStarted(TouchInput &input, uint32_t now) {
  constexpr uint32_t DEBOUNCE_MS = 30;
  const bool sample = digitalRead(input.pin) == HIGH;
  if (sample != input.sampled) {
    input.sampled = sample;
    input.changedAt = now;
  }
  if (input.pressed == input.sampled || now - input.changedAt < DEBOUNCE_MS) {
    return false;
  }
  input.pressed = input.sampled;
  return input.pressed;
}

// Return a smooth triangular brightness ramp from 5% to 15% and back.
uint8_t touchLedBrightnessPercent(uint32_t elapsedMs) {
  const uint32_t cycleMs = TOUCH_LED_RAMP_MS * 2;
  const uint32_t phaseMs = elapsedMs % cycleMs;
  const uint32_t rampMs = phaseMs <= TOUCH_LED_RAMP_MS ? phaseMs : cycleMs - phaseMs;
  return TOUCH_LED_MIN_PERCENT +
         (TOUCH_LED_MAX_PERCENT - TOUCH_LED_MIN_PERCENT) * rampMs / TOUCH_LED_RAMP_MS;
}

// A single release starts an animation; holding both pads opens BLE and suppresses gestures.
void updateTouches(uint32_t now) {
  static TouchInput left{LEFT_TOUCH_PIN};
  static TouchInput right{RIGHT_TOUCH_PIN};

  // Let the pads establish their reference level before accepting touches.
  if (now < 750) {
    return;
  }
  const bool leftWasPressed = left.pressed;
  const bool rightWasPressed = right.pressed;
  const bool leftTap = touchStarted(left, now);
  const bool rightTap = touchStarted(right, now);
  const bool leftReleased = leftWasPressed && !left.pressed;
  const bool rightReleased = rightWasPressed && !right.pressed;

  // Start the touch LED ramp at its dimmest point whenever either pad is pressed.
  const bool padHeld = left.pressed || right.pressed;
  if (padHeld != touchLedsActive) {
    touchLedsActive = padHeld;
    if (touchLedsActive) {
      touchLedStartedAt = now;
    }
  }

  static bool bothHeld = false;
  static bool opened = false;
  static bool suppressGesture = false;
  static uint32_t heldAt = 0;
  if (left.pressed && right.pressed) {
    suppressGesture = true;
    if (!bothHeld) {
      heldAt = now;
      bothHeld = true;
    } else if (!opened && now - heldAt >= 1500) {
      PhoneSync::openWindow(now);
      opened = true;
    }
  } else {
    bothHeld = false;
    opened = false;
  }
  if ((leftTap || rightTap) && PhoneSync::alarmShowing) {
    PhoneSync::alarmShowing = false;
    suppressGesture = true;
    Serial.println("Robot alarm: dismissed");
  }
  if ((leftReleased || rightReleased) && !suppressGesture) {
    startGesture(leftReleased ? Gesture::Happy : Gesture::Dance, now);
  }
  if (!left.pressed && !right.pressed) {
    suppressGesture = false;
  }
  if (leftTap || rightTap) {
    Serial.printf("Touch LEDs: GPIO%d at 100%%; GPIO%d breathing 5-15%%\n",
                  LED_PIN, TOUCH_LED_PIN);
  }

  // GPIO8 sinks current, so invert PWM duty to get the requested LED brightness.
  const uint8_t brightnessPercent = touchLedsActive
      ? touchLedBrightnessPercent(now - touchLedStartedAt) : 0;
  const int ledOnDuty = (brightnessPercent * LED_PWM_MAX + 50) / 100;
  analogWrite(TOUCH_LED_PIN, LED_PWM_MAX - ledOnDuty);
}

// ===== 05. OLED transport, framebuffer, font, and drawing primitives =====
// Send command or display bytes to the selected I2C OLED address.
bool oledWrite(uint8_t control, const uint8_t *bytes, size_t length) {
  Wire.beginTransmission(oled);
  Wire.write(control);
  Wire.write(bytes, length);
  return Wire.endTransmission() == 0;
}

// Probe the common OLED addresses, then initialize the display controller.
void initDisplay() {
  for (uint8_t address : {0x3C, 0x3D}) {
    Wire.beginTransmission(address);
    if (Wire.endTransmission() == 0) {
      oled = address;
      break;
    }
  }
  const uint8_t settings[] = {
    0xAE, 0xD5, 0x80, 0xA8, 0x3F, 0xD3, 0x00, 0x40,
    0x8D, 0x14, 0x20, 0x00, 0xA1, 0xC8, 0xDA, 0x12,
    0x81, 0x7F, 0xD9, 0xF1, 0xDB, 0x40, 0xA4, 0xA6, 0xAF
  };
  if (oled && oledWrite(0x00, settings, sizeof(settings))) {
    Serial.printf("OLED ready at 0x%02X\n", oled);
  } else {
    oled = 0;
    Serial.println("OLED did not initialize");
  }
}

// Set the OLED write window and send the framebuffer in small I2C chunks.
bool showFrame() {
  const uint8_t window[] = {0x21, 0, WIDTH - 1, 0x22, 0, HEIGHT / 8 - 1};
  if (!oledWrite(0x00, window, sizeof(window))) {
    return false;
  }
  for (size_t offset = 0; offset < sizeof(frame); offset += 32) {
    if (!oledWrite(0x40, frame + offset, 32)) {
      return false;
    }
  }
  return true;
}

// Set one in-bounds monochrome framebuffer pixel.
void pixel(int x, int y) {
  if (x >= 0 && x < WIDTH && y >= 0 && y < HEIGHT) {
    frame[x + WIDTH * (y / 8)] |= 1 << (y % 8);
  }
}

// Draw an elliptical eye; the caller controls height for blinks.
void eye(int centerX, int centerY, int rx, int ry) {
  const int rx2 = rx * rx;
  const int ry2 = ry * ry;
  for (int y = -ry; y <= ry; ++y) {
    for (int x = -rx; x <= rx; ++x) {
      if (x * x * ry2 + y * y * rx2 <= rx2 * ry2) {
        pixel(centerX + x, centerY + y);
      }
    }
  }
}

// Five rows per glyph, with three bitmap bits per row.
constexpr char GLYPHS[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ:-.~";
constexpr uint8_t FONT[][5] = {
  {7,5,5,5,7}, {2,6,2,2,7}, {7,1,7,4,7}, {7,1,7,1,7}, {5,5,7,1,1},
  {7,4,7,1,7}, {7,4,7,5,7}, {7,1,2,2,2}, {7,5,7,5,7}, {7,5,7,1,7},
  {2,5,7,5,5}, {6,5,6,5,6}, {7,4,4,4,7}, {6,5,5,5,6}, {7,4,6,4,7},
  {7,4,6,4,4}, {7,4,5,5,7}, {5,5,7,5,5}, {7,2,2,2,7}, {1,1,1,5,7},
  {5,5,6,5,5}, {4,4,4,4,7}, {5,7,7,5,5}, {5,7,7,7,5}, {7,5,5,5,7},
  {7,5,7,4,4}, {7,5,5,7,1}, {6,5,6,5,5}, {7,4,7,1,7}, {7,2,2,2,2},
  {5,5,5,5,7}, {5,5,5,5,2}, {5,5,7,7,5}, {5,5,2,5,5}, {5,5,2,2,2},
  {7,1,2,4,7}, {0,2,0,2,0}, {0,0,7,0,0}, {0,0,0,0,2}, {2,5,2,0,0}
};
static_assert(sizeof(FONT) / sizeof(FONT[0]) == sizeof(GLYPHS) - 1);

// Render characters from the small built-in 5-column font.
void drawText(int x, int y, const char *text, int scale) {
  for (; *text; ++text, x += 4 * scale) {
    const char letter = (*text >= 'a' && *text <= 'z') ? *text - 'a' + 'A' : *text;
    const char *match = strchr(GLYPHS, letter);
    if (!match) {
      continue;
    }
    const uint8_t *glyph = FONT[match - GLYPHS];
    for (int row = 0; row < 5; ++row) {
      for (int col = 0; col < 3; ++col) {
        if (glyph[row] & (4 >> col)) {
          for (int dy = 0; dy < scale; ++dy) {
            for (int dx = 0; dx < scale; ++dx) {
              pixel(x + col * scale + dx, y + row * scale + dy);
            }
          }
        }
      }
    }
  }
}

// Measure text width, then draw it centered in the 128-pixel display.
void drawCentered(int y, const char *text, int scale) {
  const int width = (static_cast<int>(strlen(text)) * 4 - 1) * scale;
  drawText((WIDTH - width) / 2, y, text, scale);
}

// ===== 06. Wi-Fi persistence and USB serial setup/diagnostics =====
// Read the saved SSID/password pair from ESP32 Preferences.
bool loadWifi(WifiConfig &config) {
  Preferences prefs;
  if (!prefs.begin("robot-wifi", true)) {
    return false;
  }
  const bool found = prefs.getBytes("config", &config, sizeof(config)) == sizeof(config);
  prefs.end();
  return found && config.ssid[0];
}

// Start station-mode Wi-Fi using the saved credentials.
void connectWifi(const WifiConfig &config) {
  WiFi.begin(config.ssid, config.password);
  Serial.println("Wi-Fi: connecting");
}

// Handle one newline-terminated USB command; credentials are stored outside BLE.
void processCommand(const char *line) {
  static WifiConfig pending{};
  if (strncmp(line, "SSID ", 5) == 0) {
    const size_t length = strlen(line + 5);
    if (length == 0 || length >= sizeof(pending.ssid)) {
      pending.ssid[0] = '\0';
      Serial.println("Wi-Fi SSID must be 1 to 32 bytes");
      return;
    }
    strcpy(pending.ssid, line + 5);
    Serial.println("Wi-Fi SSID received. Send PASS followed by a space and the password.");
  } else if (strncmp(line, "PASS ", 5) == 0) {
    if (!pending.ssid[0] || strlen(line + 5) >= sizeof(pending.password)) {
      Serial.println("Send a valid SSID first. Password maximum is 64 bytes.");
      return;
    }
    strcpy(pending.password, line + 5);
    Preferences prefs;
    if (prefs.begin("robot-wifi", false)) {
      const bool saved = prefs.putBytes("config", &pending, sizeof(pending)) == sizeof(pending);
      prefs.end();
      if (!saved) {
        Serial.println("Wi-Fi details could not be saved");
      }
    } else {
      Serial.println("Wi-Fi storage unavailable");
    }
    connectWifi(pending);
    memset(&pending, 0, sizeof(pending));
  } else if (strcmp(line, "PHONESYNC") == 0) {
    PhoneSync::openWindow(millis());
  } else if (strcmp(line, "BASEHOME") == 0) {
    homeAxis(danceBase, millis());
  } else if (strcmp(line, "BODYHOME") == 0) {
    homeAxis(gestureBody, millis());
  } else if (strcmp(line, "FORGET") == 0) {
    Preferences prefs;
    if (prefs.begin("robot-wifi", false)) {
      prefs.remove("config");
      prefs.end();
    }
    WiFi.disconnect();
    memset(&pending, 0, sizeof(pending));
    Serial.println("Wi-Fi details cleared");
  } else {
    Serial.println("Unknown USB command");
    Serial.println(WIFI_SETUP_HELP);
  }
}

// Assemble serial input safely, discard overlong lines, and dispatch complete commands.
void readSerial() {
  static char line[80];
  static size_t used = 0;
  static bool tooLong = false;
  while (Serial.available()) {
    const char ch = static_cast<char>(Serial.read());
    if (ch == '\n') {
      if (tooLong) {
        Serial.println("Serial command too long");
      } else if (used) {
        line[used] = '\0';
        processCommand(line);
      }
      memset(line, 0, sizeof(line));
      used = 0;
      tooLong = false;
    } else if (ch != '\r') {
      if (used < sizeof(line) - 1) {
        line[used++] = ch;
      } else {
        tooLong = true;
      }
    }
  }
}

// ===== 07. HTTPS Open-Meteo worker and ESP32 NTP callback =====
// Request current Brisbane temperature over certificate-validated HTTPS.
bool fetchWeather(float &result) {
  NetworkClientSecure client;
  client.setCACert(WEATHER_ROOT_CA);
  client.setHandshakeTimeout(8);
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(5000);
  if (!http.begin(client, WEATHER_URL)) {
    Serial.println("Weather: unable to start HTTPS");
    return false;
  }

  const int status = http.GET();
  if (status != HTTP_CODE_OK) {
    Serial.printf("Weather: HTTPS request failed (%d)\n", status);
    http.end();
    return false;
  }

  const String body = http.getString();
  http.end();
  cJSON *document = cJSON_Parse(body.c_str());
  cJSON *current = cJSON_GetObjectItemCaseSensitive(document, "current");
  cJSON *value = cJSON_GetObjectItemCaseSensitive(current, "temperature_2m");
  const bool valid = cJSON_IsNumber(value) && isfinite(value->valuedouble) &&
                     value->valuedouble >= -100 && value->valuedouble <= 100;
  if (valid) {
    result = static_cast<float>(value->valuedouble);
  } else {
    Serial.println("Weather: invalid temperature response");
  }
  cJSON_Delete(document);
  return valid;
}

// Keep the HTTPS request off the display loop so the eyes keep blinking.
// FreeRTOS worker: wait for Wi-Fi and valid time, then fetch and queue weather.
void weatherTask(void *) {
  uint32_t waitMs = 0;
  uint32_t lastAttempt = 0;
  for (;;) {
    if (clockSynced.load() && WiFi.status() == WL_CONNECTED &&
        millis() - lastAttempt >= waitMs) {
      float value;
      if (fetchWeather(value)) {
        xQueueOverwrite(weatherResults, &value);
        waitMs = WEATHER_REFRESH_MS;
      } else {
        waitMs = WEATHER_RETRY_MS;
      }
      lastAttempt = millis();
    }
    vTaskDelay(pdMS_TO_TICKS(250));
  }
}

// NTP callback marks the system clock valid for the display and weather worker.
void onTimeSync(struct timeval *) {
  ntpSynced.store(true);
  clockSynced.store(true);
}

// ===== 08. Face, clock/weather panel, and screen transitions =====
// Draw a small parabolic curve used for mouths and stylized expressions.
void drawCurve(int centerX, int centerY, int halfWidth, int depth) {
  const int halfWidthSquared = halfWidth * halfWidth;
  for (int x = -halfWidth; x <= halfWidth; ++x) {
    const int y = centerY + depth * (halfWidthSquared - x * x) / halfWidthSquared;
    for (int thickness = -1; thickness <= 1; ++thickness) {
      pixel(centerX + x, y + thickness);
    }
  }
}

// Combine eyes, curves, and expression choice into the Pip face.
void drawFace(int top, int eyeHeight, int eyeOffset, Expression expression) {
  if (expression == Expression::Uwu) {
    drawCurve(17, top + 33, 11, -9);
    drawCurve(106, top + 33, 11, -9);
    drawCurve(57, top + 49, 7, 6);
    drawCurve(71, top + 49, 7, 6);
  } else {
    eye(17 + eyeOffset, top + 33, 11, eyeHeight);
    eye(106 + eyeOffset, top + 33, 11, eyeHeight);
    drawCurve(63, top + 51, 18, expression == Expression::Smile ? 7 : 0);
  }
}

// Compose the clock, date/status, and temperature rows for one screen frame.
void drawWeatherPage(int top, const char *timeText, const char *status,
                     const char *weather) {
  drawCentered(top + 9, timeText, 3);
  drawCentered(top + 31, status, 1);
  drawCentered(top + 45, weather, 2);
}

// Choose face/panel positions and redraw only when state changes or force is set.
void updateDisplay(uint32_t now, const tm &local, bool ready, const IdlePose &idlePose, const GesturePose *pose, bool force) {
  constexpr uint32_t INFO_MS = 5000;
  constexpr uint32_t SCROLL_MS = 800;
  constexpr uint32_t REVEAL_END = FACE_MS + SCROLL_MS;
  constexpr uint32_t RETURN_START = REVEAL_END + INFO_MS;
  constexpr uint32_t CYCLE_MS = RETURN_START + SCROLL_MS;
  const bool reacting = awake && !pose;
  const uint32_t activeMs = now - awakeSince;
  const uint32_t phase = reacting ? activeMs % CYCLE_MS : 0;
  const bool uwuCycle = (activeMs / CYCLE_MS) % 2 == 0;

  // The next screen starts one screen-height below and moves up with the current one.
  int faceTop;
  int weatherTop;
  if (phase < FACE_MS) {
    faceTop = 0;
    weatherTop = HEIGHT;
  } else if (phase < REVEAL_END) {
    faceTop = -static_cast<int>((phase - FACE_MS) * HEIGHT / SCROLL_MS);
    weatherTop = faceTop + HEIGHT;
  } else if (phase < RETURN_START) {
    faceTop = HEIGHT;
    weatherTop = 0;
  } else {
    weatherTop = -static_cast<int>((phase - RETURN_START) * HEIGHT / SCROLL_MS);
    faceTop = weatherTop + HEIGHT;
  }

  // Each wake begins with a smile, then a blink. The w mouth appears on alternate cycles.
  Expression expression = Expression::Neutral;
  int eyeHeight = 23;
  const int eyeOffset = pose ? pose->eyeOffset : (reacting ? 0 : idlePose.eyeOffsetPx);
  if (pose) {
    expression = pose->expression;
    eyeHeight = pose->eyeHeight;
  } else if (!reacting) {
    expression = idlePose.expression;
    eyeHeight = idlePose.eyeHeight;
  } else if (phase < 2100) {
    expression = Expression::Smile;
  } else if (phase >= 2600 && phase < 2880) {
    eyeHeight = phase >= 2680 && phase < 2800 ? 2 : 12;
  } else if (uwuCycle && phase >= UWU_START_MS && phase < 5000) {
    expression = Expression::Uwu;
  }

  char timeText[16] = "--:--:--";
  char status[16];
  char weather[12] = "--~C";
  if (ready) {
    strftime(timeText, sizeof(timeText), "%H:%M:%S", &local);
    strftime(status, sizeof(status), "%d %b %Y", &local);
  } else {
    strcpy(status, WiFi.status() == WL_CONNECTED ? "SYNCING NTP" : "WAITING WIFI");
  }
  if (isfinite(temperature) && now - weatherReceivedAt < 30 * 60 * 1000UL) {
    snprintf(weather, sizeof(weather), "%.1f~C", temperature);
  }

  static int lastFaceTop = HEIGHT;
  static int lastWeatherTop = HEIGHT;
  static int lastEyeHeight = 0;
  static int lastEyeOffset = 0;
  static Expression lastExpression = Expression::Sleeping;
  static char lastTime[16] = "";
  static char lastStatus[16] = "";
  static char lastWeather[12] = "";
  static bool faceLogged = false;
  static bool uwuLogged = false;
  static bool blinkLogged = false;
  static bool revealLogged = false;
  static bool returnLogged = false;
  const bool faceChanged = faceTop != lastFaceTop ||
                           (faceTop < HEIGHT &&
                            (eyeHeight != lastEyeHeight || eyeOffset != lastEyeOffset ||
                             expression != lastExpression));
  const bool weatherChanged = weatherTop != lastWeatherTop ||
                              (weatherTop < HEIGHT &&
                               (strcmp(timeText, lastTime) != 0 ||
                                strcmp(status, lastStatus) != 0 ||
                                strcmp(weather, lastWeather) != 0));
  if (!force && !faceChanged && !weatherChanged) {
    return;
  }

  memset(frame, 0, sizeof(frame));
  if (faceTop > -HEIGHT && faceTop < HEIGHT) {
    drawFace(faceTop, eyeHeight, eyeOffset, expression);
  }
  if (weatherTop > -HEIGHT && weatherTop < HEIGHT) {
    drawWeatherPage(weatherTop, timeText, status, weather);
  }
  if (!showFrame()) {
    return;
  }

  if (phase < FACE_MS && !faceLogged) {
    Serial.println("OLED: full-screen face written");
    faceLogged = true;
  }
  if (reacting && faceTop == 0 && eyeHeight == 2 && !blinkLogged) {
    Serial.println("OLED: blink frame written");
    blinkLogged = true;
  }
  if (faceTop == 0 && expression == Expression::Uwu && !uwuLogged) {
    Serial.println("OLED: uwu expression written");
    uwuLogged = true;
  }
  if (faceTop < 0 && weatherTop > 0 && weatherTop < HEIGHT && !revealLogged) {
    Serial.println("OLED: scrolling face up to reveal time and weather");
    revealLogged = true;
  }
  if (weatherTop == 0 && phase >= REVEAL_END && !returnLogged) {
    Serial.println("OLED: full-screen time and weather written");
    returnLogged = true;
  }

  lastFaceTop = faceTop;
  lastWeatherTop = weatherTop;
  lastEyeHeight = eyeHeight;
  lastEyeOffset = eyeOffset;
  lastExpression = expression;
  strcpy(lastTime, timeText);
  strcpy(lastStatus, status);
  strcpy(lastWeather, weather);
}

// ===== 09. Hardware and network service initialization =====
// Arduino startup: initialize hardware and services before the cooperative loop begins.
void setup() {
  pinMode(TRIG_PIN, OUTPUT_OPEN_DRAIN);  // Avoid driving against the BOOT button.
  digitalWrite(TRIG_PIN, LOW);
  pinMode(ECHO_PIN, INPUT_PULLDOWN);
  // Base and body PWM run only during a gesture or homing.
  idleServoPin(BASE_SERVO_PIN);
  idleServoPin(BODY_SERVO_PIN);
  pinMode(LED_PIN, OUTPUT);
  pinMode(TOUCH_LED_PIN, OUTPUT);
  analogWrite(LED_PIN, 0);  // Active-high clock/touch LED starts off.
  analogWrite(TOUCH_LED_PIN, LED_PWM_MAX);  // Active-low touch LED starts off.
  pinMode(LEFT_TOUCH_PIN, INPUT_PULLDOWN);
  pinMode(RIGHT_TOUCH_PIN, INPUT_PULLDOWN);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  Serial.begin(115200);
  Serial.printf("Base servo: GPIO%d idle; touch LED: GPIO%d\n", BASE_SERVO_PIN, TOUCH_LED_PIN);
  Serial.printf("Body servo: GPIO%d; dance and happy tilt\n", BODY_SERVO_PIN);
  stopHead();
  if (startHead()) {
    Serial.printf("Head: startup animation enabled on GPIO%d\n", HEAD_SERVO_PIN);
  } else {
    Serial.println("Head: PWM setup failed");
  }
  Serial.printf("Touch inputs: button 1 GPIO%d, button 2 GPIO%d\n",
                LEFT_TOUCH_PIN, RIGHT_TOUCH_PIN);
  Serial.printf("Ultrasonic pins: TRIG GPIO%d, ECHO GPIO%d\n", TRIG_PIN, ECHO_PIN);
  Serial.printf("Ultrasonic thresholds: wake %d mm, keep-awake %d mm\n",
                WAKE_DISTANCE_MM, KEEP_AWAKE_DISTANCE_MM);
  idleSince = millis();
  Wire.begin(SDA_PIN, SCL_PIN, 400000);
  initDisplay();
  setenv("TZ", TIME_ZONE, 1);
  tzset();
  PhoneSync::begin();

  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WifiConfig config{};
  if (loadWifi(config)) {
    connectWifi(config);
  }
  Serial.println(WIFI_SETUP_HELP);

  weatherResults = xQueueCreate(1, sizeof(float));
  if (!weatherResults || xTaskCreate(weatherTask, "weather", 10240, nullptr, 1, nullptr) != pdPASS) {
    Serial.println("Weather worker could not start");
  }
  if (headPwmReady) {
    startHeadTest();
  }
}

// ===== 10. Main cooperative robot loop =====
// Main loop: service short tasks frequently; long network work stays in weatherTask.
void loop() {
  // Log network transitions and start one NTP sync when Wi-Fi first connects.
  static bool previouslyConnected = false;
  static bool reportedNtp = false;
  static bool reportedPhone = false;
  readSerial();
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !previouslyConnected) {
    Serial.println("Wi-Fi: connected");
    sntp_set_time_sync_notification_cb(onTimeSync);
    configTzTime(TIME_ZONE, NTP_SERVER);
    Serial.printf("NTP: waiting for %s\n", NTP_SERVER);
  } else if (!connected && previouslyConnected) {
    Serial.println("Wi-Fi: disconnected");
  }
  previouslyConnected = connected;

  // Keep a single millisecond snapshot so all state machines advance consistently.
  const uint32_t now = millis();
  PhoneSync::service(now, ntpSynced.load(), clockSynced, temperature, weatherReceivedAt);
  updatePresence(now);
  updateTouches(now);
  const IdlePose &idlePose = idlePoseAt(now);
  // Gestures return the pose for this frame; nullptr means use idle/reactive behavior.
  const GesturePose *pose = updateGesture(now);
  updateHead(now, idlePose, pose);
  updateBuzzer(now);
  if (weatherResults && xQueueReceive(weatherResults, &temperature, 0) == pdTRUE) {
    weatherReceivedAt = now;
    Serial.printf("Weather: Brisbane %.1f C (Open-Meteo)\n", temperature);
  }

  // Convert Unix time to Brisbane local time only after NTP or phone sync succeeds.
  tm local{};
  const bool ready = clockSynced.load();
  if (ready) {
    const time_t timestamp = time(nullptr);
    localtime_r(&timestamp, &local);
    const bool fromNtp = ntpSynced.load();
    bool &reported = fromNtp ? reportedNtp : reportedPhone;
    if (!reported) {
      char stamp[32];
      strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S %Z", &local);
      Serial.printf("%s: synchronized, Brisbane %s\n", fromNtp ? "NTP" : "Phone clock", stamp);
      reported = true;
    }
  }
  static int ledSecond = -1;
  static uint32_t ledStartedAt = 0;
  if (ready && local.tm_sec != ledSecond) {
    ledSecond = local.tm_sec;
    ledStartedAt = now;
  }
  // The clock tick stays at full brightness; any held pad also turns it fully on.
  const bool clockTickOn = ready && now - ledStartedAt < 120;
  analogWrite(LED_PIN, (clockTickOn || touchLedsActive) ? LED_PWM_MAX : 0);
  static bool alarmFrameShown = false;
  if (oled && PhoneSync::alarmShowing) {
    if (!alarmFrameShown) {
      memset(frame, 0, sizeof(frame));
      drawCentered(22, "ALARM", 5);
      alarmFrameShown = showFrame();
      if (alarmFrameShown) {
        Serial.println("Robot alarm: ALARM written to OLED");
      }
    }
  } else if (oled) {
    updateDisplay(now, local, ready, idlePose, pose, alarmFrameShown);
    alarmFrameShown = false;
  }
  delay(5);
}
