#pragma once

#include <BLEDevice.h>
#include <Preferences.h>
#include <atomic>
#include <sys/time.h>

namespace PhoneSync {
constexpr char SERVICE[] = "9b07a601-ae5f-4d02-bdbf-64beaa128107";
constexpr char DATA[] = "9b07a602-ae5f-4d02-bdbf-64beaa128107";
constexpr char STATUS[] = "9b07a603-ae5f-4d02-bdbf-64beaa128107";
constexpr uint32_t WINDOW_MS = 90000;
constexpr uint32_t FIRST_VALID_TIME = 1704067200;
constexpr uint8_t HAS_WEATHER = 1;
constexpr uint8_t SET_ALARM = 2;
constexpr uint8_t CLEAR_ALARM = 4;

struct Packet {
  uint32_t epoch;
  uint32_t alarm;
  int16_t tempTenths;
  uint8_t flags;
  uint8_t id;
};

enum Result : uint8_t { Pending, Applied, Closed, Invalid, StorageError, Busy, ClockError };

inline QueueHandle_t inbox = nullptr;
inline BLEAdvertising *advertiser = nullptr;
inline std::atomic<bool> windowOpen{false};
inline std::atomic<bool> restartAdvertising{false};
inline std::atomic<uint16_t> acknowledgment{0};
inline uint32_t windowStartedAt = 0;
inline uint32_t alarmAt = 0;
inline bool alarmShowing = false;

inline uint32_t read32(const uint8_t *bytes) {
  return uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) |
         (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
}

inline void acknowledge(uint8_t id, Result result) {
  acknowledgment.store(uint16_t(id) | (uint16_t(result) << 8));
}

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

class Outgoing final : public BLECharacteristicCallbacks {
  void onRead(BLECharacteristic *characteristic) override {
    const uint16_t result = acknowledgment.load();
    const uint8_t value[] = {uint8_t(result), uint8_t(result >> 8)};
    characteristic->setValue(value, sizeof(value));
  }
};

class Connection final : public BLEServerCallbacks {
  void onDisconnect(BLEServer *) override {
    restartAdvertising.store(true);
  }
};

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

inline void begin() {
  Preferences prefs;
  if (prefs.begin("robot-alarm", true)) {
    alarmAt = prefs.getUInt("when", 0);
    prefs.end();
  }
  inbox = xQueueCreate(1, sizeof(Packet));
  if (!inbox) {
    Serial.println("Phone sync: queue unavailable");
    return;
  }

  BLEDevice::init("Pip");
  BLEServer *server = BLEDevice::createServer();
  static Connection connection;
  server->setCallbacks(&connection);
  BLEService *service = server->createService(SERVICE);
  static Incoming incoming;
  static Outgoing outgoing;
  service->createCharacteristic(DATA, BLECharacteristic::PROPERTY_WRITE)->setCallbacks(&incoming);
  service->createCharacteristic(STATUS, BLECharacteristic::PROPERTY_READ)->setCallbacks(&outgoing);
  service->start();
  advertiser = BLEDevice::getAdvertising();
  advertiser->addServiceUUID(SERVICE);
}

inline void openWindow(uint32_t now) {
  if (!advertiser) {
    return;
  }
  windowStartedAt = now;
  windowOpen.store(true);
  advertiser->start();
  Serial.println("Phone sync: Bluetooth available for 90 seconds");
}

inline void service(uint32_t now, bool ntpReady, std::atomic<bool> &clockReady,
                    float &temperature, uint32_t &weatherReceivedAt) {
  if (windowOpen.load() && now - windowStartedAt >= WINDOW_MS) {
    windowOpen.store(false);
    advertiser->stop();
  }
  if (restartAdvertising.exchange(false) && windowOpen.load()) {
    advertiser->start();
  }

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
