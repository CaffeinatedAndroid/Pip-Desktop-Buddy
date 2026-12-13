#pragma once

#include <BLEDevice.h>
#include <Preferences.h>
#include <atomic>
#include <sys/time.h>
#include <cstring>
#include <WiFi.h>

namespace PhoneSync {
// ===== 01. BLE service identifiers, packet, and action flags =====
constexpr char SERVICE[] = "9b07a601-ae5f-4d02-bdbf-64beaa128107";
constexpr char DATA[] = "9b07a602-ae5f-4d02-bdbf-64beaa128107";
constexpr char STATUS[] = "9b07a603-ae5f-4d02-bdbf-64beaa128107";
constexpr char WIFI_CONFIG[] = "9b07a604-ae5f-4d02-bdbf-64beaa128107";
constexpr uint32_t WINDOW_MS = 90000;
constexpr uint32_t FIRST_VALID_TIME = 1704067200;
constexpr uint8_t HAS_WEATHER = 1;
constexpr uint8_t SET_ALARM = 2;
constexpr uint8_t CLEAR_ALARM = 4;

// Fixed-size transfer object copied from the BLE callback into the main-loop queue.
struct WifiPacket {
  char ssid[33];
  char password[65];
  uint8_t id;
};

// Manual time/weather/alarm packet shared with the Android companion.
struct Packet {
  uint32_t epoch;
  uint32_t alarm;
  int16_t tempTenths;
  uint8_t flags;
  uint8_t id;
};

// Values are returned as the second byte of the status characteristic.
enum Result : uint8_t { Pending, Applied, Closed, Invalid, StorageError, Busy, ClockError };

// BLE callbacks enqueue work; the main Arduino loop performs storage and Wi-Fi calls.
inline QueueHandle_t inbox = nullptr;
inline QueueHandle_t wifiInbox = nullptr;
inline BLEAdvertising *advertiser = nullptr;
// BLE callbacks run asynchronously, so the advertising-window flag must be atomic.
inline std::atomic<bool> windowOpen{false};
inline std::atomic<bool> restartAdvertising{false};
inline std::atomic<uint16_t> acknowledgment{0};
inline uint32_t windowStartedAt = 0;
inline uint32_t alarmAt = 0;
inline bool alarmShowing = false;

// ===== 02. Time packet decoding and acknowledgments =====
// Decode a little-endian 32-bit unsigned field from a phone packet.
inline uint32_t read32(const uint8_t *bytes) {
  return uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) |
         (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
}

// Store the latest request ID and result for the status characteristic to read.
inline void acknowledge(uint8_t id, Result result) {
  acknowledgment.store(uint16_t(id) | (uint16_t(result) << 8));
}

// ===== 03. Validate manual sync/alarm packets from the phone =====
// Validate ordinary sync/alarm writes before passing them to the main-loop queue.
class Incoming final : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    const String value = characteristic->getValue();
    if (value.length() != 13) {
      return;
    }
    const auto *data = reinterpret_cast<const uint8_t *>(value.c_str());
    const uint8_t id = data[12];
    if (!windowOpen.load()) {
      acknowledge(id, Closed);
      return;
    }
    // Decode each fixed offset from the 13-byte little-endian app packet.
    const Packet packet{
        read32(data + 2), read32(data + 8),
        static_cast<int16_t>(uint16_t(data[6]) | (uint16_t(data[7]) << 8)),
        data[1], id
    };
    const bool set = packet.flags & SET_ALARM;
    if (data[0] != 1 || !id || (packet.flags & ~7) ||
        (set && (packet.flags & CLEAR_ALARM)) || packet.epoch < FIRST_VALID_TIME ||
        packet.epoch > 4102444800UL ||
        ((packet.flags & HAS_WEATHER) && (packet.tempTenths < -1000 || packet.tempTenths > 1000)) ||
        (set && (packet.alarm <= packet.epoch || packet.alarm - packet.epoch > 25 * 3600UL))) {
      acknowledge(id, Invalid);
      return;
    }
    acknowledge(id, Pending);
    if (xQueueSend(inbox, &packet, 0) != pdTRUE) {
      acknowledge(id, Busy);
    }
  }
};

// ===== 04. Validate phone-provisioned Wi-Fi credentials =====
class WifiIncoming final : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    const String value = characteristic->getValue();
    const auto *data = reinterpret_cast<const uint8_t *>(value.c_str());
    if (!windowOpen.load()) {
      if (value.length()) acknowledge(data[value.length() - 1], Closed);
      return;
    }
    if (value.length() < 4 || data[0] != 1) {
      if (value.length()) acknowledge(data[value.length() - 1], Invalid);
      return;
    }
    // Credential packet: version, SSID length, password length, text bytes, request ID.
    const uint8_t ssidLength = data[1];
    const uint8_t passwordLength = data[2];
    const size_t expected = 4 + ssidLength + passwordLength;
    const uint8_t id = data[value.length() - 1];
    if (!id || ssidLength == 0 || ssidLength > 32 || passwordLength > 63 ||
        (passwordLength != 0 && passwordLength < 8) || value.length() != expected) {
      acknowledge(id, Invalid);
      return;
    }
    WifiPacket packet{};
    packet.id = id;
    memcpy(packet.ssid, data + 3, ssidLength);
    memcpy(packet.password, data + 3 + ssidLength, passwordLength);
    acknowledge(id, Pending);
    if (!wifiInbox || xQueueSend(wifiInbox, &packet, 0) != pdTRUE) {
      acknowledge(id, Busy);
    }
  }
};

// ===== 05. Read acknowledgments and handle client reconnects =====
// Expose the latest two-byte request/result acknowledgment.
class Outgoing final : public BLECharacteristicCallbacks {
  void onRead(BLECharacteristic *characteristic) override {
    const uint16_t result = acknowledgment.load();
    const uint8_t value[] = {uint8_t(result), uint8_t(result >> 8)};
    characteristic->setValue(value, sizeof(value));
  }
};

// Resume advertising after disconnect if the physical window is still open.
class Connection final : public BLEServerCallbacks {
  void onDisconnect(BLEServer *) override {
    restartAdvertising.store(true);
  }
};

// ===== 06. Persist the one-time alarm deadline =====
// Persist one alarm deadline and update the in-memory due-time check.
inline bool saveAlarm(uint32_t deadline) {
  Preferences prefs;
  if (!prefs.begin("robot-alarm", false)) {
    return false;
  }
  const bool ok = prefs.putUInt("when", deadline) == sizeof(deadline);
  prefs.end();
  if (ok) {
    alarmAt = deadline;
  }
  return ok;
}

// ===== 07. Restore settings and start the touch-open BLE service =====
// Restore the alarm and register the BLE service, queues, and callbacks.
inline void begin() {
  Preferences prefs;
  if (prefs.begin("robot-alarm", true)) {
    alarmAt = prefs.getUInt("when", 0);
    prefs.end();
  }
  inbox = xQueueCreate(1, sizeof(Packet));
  wifiInbox = xQueueCreate(1, sizeof(WifiPacket));
  if (!inbox || !wifiInbox) {
    Serial.println("Phone sync: queue unavailable");
    return;
  }

  BLEDevice::init("Pip");
  BLEDevice::setMTU(128);
  BLEServer *server = BLEDevice::createServer();
  static Connection connection;
  server->setCallbacks(&connection);
  BLEService *service = server->createService(SERVICE);
  static Incoming incoming;
  static WifiIncoming wifiIncoming;
  static Outgoing outgoing;
  service->createCharacteristic(DATA, BLECharacteristic::PROPERTY_WRITE)->setCallbacks(&incoming);
  service->createCharacteristic(WIFI_CONFIG, BLECharacteristic::PROPERTY_WRITE)->setCallbacks(&wifiIncoming);
  service->createCharacteristic(STATUS, BLECharacteristic::PROPERTY_READ)->setCallbacks(&outgoing);
  service->start();
  advertiser = BLEDevice::getAdvertising();
  advertiser->addServiceUUID(SERVICE);
}

// Begin advertising; the caller only invokes this after both pads are held.
inline void openWindow(uint32_t now) {
  if (!advertiser) {
    return;
  }
  windowStartedAt = now;
  windowOpen.store(true);
  advertiser->start();
  Serial.println("Phone sync: Bluetooth available for 90 seconds");
}

// ===== 08. Apply phone Wi-Fi, time, weather, and alarm commands =====
// Run from Pip.loop: expire BLE window, save Wi-Fi, apply sync, and evaluate alarm.
inline void service(uint32_t now, bool ntpReady, std::atomic<bool> &clockReady,
                    float &temperature, uint32_t &weatherReceivedAt) {
  // Close advertising after its short physical-touch-authorized window.
  if (windowOpen.load() && now - windowStartedAt >= WINDOW_MS) {
    windowOpen.store(false);
    advertiser->stop();
  }
  if (restartAdvertising.exchange(false) && windowOpen.load()) {
    advertiser->start();
  }

  // Handle credentials outside the BLE callback so NVS and Wi-Fi stay in loop context.
  WifiPacket wifiPacket{};
  if (wifiInbox && xQueueReceive(wifiInbox, &wifiPacket, 0) == pdTRUE) {
    Preferences prefs;
    if (!prefs.begin("robot-wifi", false)) {
      acknowledge(wifiPacket.id, StorageError);
    } else {
      constexpr size_t CONFIG_BYTES = sizeof(wifiPacket.ssid) + sizeof(wifiPacket.password);
      const bool saved = prefs.putBytes("config", &wifiPacket, CONFIG_BYTES) == CONFIG_BYTES;
      prefs.end();
      if (!saved) {
        acknowledge(wifiPacket.id, StorageError);
      } else {
        WiFi.disconnect();
        WiFi.begin(wifiPacket.ssid, wifiPacket.password);
        acknowledge(wifiPacket.id, Applied);
        Serial.println("Wi-Fi credentials saved from phone; connecting");
      }
    }
  }

  // Process one manual sync/alarm packet after validating it in the BLE callback.
  Packet packet{};
  if (inbox && xQueueReceive(inbox, &packet, 0) == pdTRUE) {
    if (!ntpReady) {
      const timeval current{static_cast<time_t>(packet.epoch), 0};
      if (settimeofday(&current, nullptr) != 0) {
        acknowledge(packet.id, ClockError);
        return;
      }
      clockReady.store(true);
    }
    if (packet.flags & (SET_ALARM | CLEAR_ALARM)) {
      const uint32_t deadline = (packet.flags & SET_ALARM) ? packet.alarm : 0;
      if (!saveAlarm(deadline)) {
        acknowledge(packet.id, StorageError);
        return;
      }
      alarmShowing = false;
      Serial.printf("Robot alarm: %s (%lu)\n", deadline ? "set" : "cleared",
                    static_cast<unsigned long>(deadline));
    }
    if (packet.flags & HAS_WEATHER) {
      temperature = packet.tempTenths / 10.0f;
      weatherReceivedAt = now;
      Serial.printf("Phone weather: Brisbane %.1f C\n", temperature);
    }
    acknowledge(packet.id, Applied);
    Serial.println(ntpReady ? "Phone sync: applied; robot NTP time retained"
                           : "Phone sync: applied using phone time");
  }

  // A stored deadline is meaningful only once the device has a valid clock.
  if (alarmAt && clockReady.load() && time(nullptr) >= static_cast<time_t>(alarmAt)) {
    if (!saveAlarm(0)) {
      alarmAt = 0;
      Serial.println("Robot alarm: failed to clear stored alarm");
    }
    alarmShowing = true;
    Serial.println("Robot alarm: due");
  }
}
} // namespace PhoneSync
