#pragma once

#include <errno.h>
#include <esp_log.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <cmath>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <Arduino.h>
#include "macros.h"
#include "utils.h"
#include "strings_shared.h"

class Sensors {
protected:
  static uint8_t maxSensors;

public:
  enum class Type : uint8_t {
    OT_OUTDOOR_TEMP         = 0,
    OT_HEATING_TEMP         = 1,
    OT_HEATING_RETURN_TEMP  = 2,
    OT_DHW_TEMP             = 3,
    OT_DHW_TEMP2            = 4,
    OT_DHW_FLOW_RATE        = 5,
    OT_CH2_TEMP             = 6,
    OT_EXHAUST_TEMP         = 7,
    OT_HEAT_EXCHANGER_TEMP  = 8,
    OT_PRESSURE             = 9,
    OT_MODULATION_LEVEL     = 10,
    OT_CURRENT_POWER        = 11,
    OT_EXHAUST_CO2          = 12,
    OT_EXHAUST_FAN_SPEED    = 13,
    OT_SUPPLY_FAN_SPEED     = 14,
    OT_SOLAR_STORAGE_TEMP   = 15,
    OT_SOLAR_COLLECTOR_TEMP = 16,
    OT_FAN_SPEED_SETPOINT   = 17,
    OT_FAN_SPEED_CURRENT    = 18,

    OT_BURNER_STARTS        = 19,
    OT_DHW_BURNER_STARTS    = 20,
    OT_HEATING_PUMP_STARTS  = 21,
    OT_DHW_PUMP_STARTS      = 22,
    OT_BURNER_HOURS         = 23,
    OT_DHW_BURNER_HOURS     = 24,
    OT_HEATING_PUMP_HOURS   = 25,
    OT_DHW_PUMP_HOURS       = 26,
    OT_COOLING_HOURS        = 27,

    NTC_10K_TEMP            = 50,
    DALLAS_TEMP             = 51,
    BLUETOOTH               = 52,
    DHT11                   = 53,
    DHT22                   = 54,

    HEATING_SETPOINT_TEMP   = 253,
    MANUAL                  = 254,
    NOT_CONFIGURED          = 255
  };

  enum class Purpose : uint8_t {
    OUTDOOR_TEMP          = 0,
    INDOOR_TEMP           = 1,
    HEATING_TEMP          = 2,
    HEATING_RETURN_TEMP   = 3,
    DHW_TEMP              = 4,
    DHW_RETURN_TEMP       = 5,
    DHW_FLOW_RATE         = 6,
    EXHAUST_TEMP          = 7,
    MODULATION_LEVEL      = 8,

    NUMBER                = 247,
    POWER_FACTOR          = 248,
    POWER                 = 249,
    FAN_SPEED             = 250,
    CO2                   = 251,
    PRESSURE              = 252,
    HUMIDITY              = 253,
    TEMPERATURE           = 254,
    NOT_CONFIGURED        = 255
  };

  enum class ValueType : uint8_t {
    PRIMARY     = 0,
    TEMPERATURE = 0,
    HUMIDITY    = 1,
    BATTERY     = 2,
    RSSI        = 3
  };

  static inline const char* toString(ValueType valueType) {
    switch (valueType) {
      case ValueType::PRIMARY: // TEMPERATURE is an alias for PRIMARY.
        return S_PRIMARY;

      case ValueType::HUMIDITY:
        return S_HUMIDITY;

      case ValueType::BATTERY:
        return S_BATTERY;

      case ValueType::RSSI:
        return S_RSSI;

      default:
        return S_UNKNOWN;
    }
  }

  enum class AverageType : uint8_t {
    MEAN    = 0,
    MINIMUM = 1,
    MAXIMUM = 2
  };

  typedef struct {
    bool enabled = false;
    char name[33] = {};
    char slug[33] = {};
    Purpose purpose = Purpose::NOT_CONFIGURED;
    Type type = Type::NOT_CONFIGURED;
    uint8_t gpio = GPIO_IS_NOT_CONFIGURED;
    uint8_t address[8] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    float offset = 0.0f;
    float factor = 1.0f;
    bool filtering = false;
    float filteringFactor = 0.15f;
  } Settings;

  typedef struct {
    bool connected = false;
    unsigned long activityAt = 0;
    unsigned long updatedAt = 0;
    uint8_t signalQuality = 100;
    //float raw[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float values[4] = {NAN, NAN, NAN, NAN};

    bool hasValue(ValueType type) const {
      const auto id = static_cast<uint8_t>(type);
      return isValidValueId(id) && std::isfinite(values[id]);
    }
  } Result;

  struct Snapshot {
    Settings settings;
    Result result;
  };

  // Set the backing pointers before starting workers.
  // Methods lock internally; hold mutex when accessing the arrays directly.
  static Settings* settings;
  static Result* results;
  static std::mutex mutex;

  static std::optional<Settings> getSettings(uint8_t sensorId) {
    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr || !hasValidId(sensorId)) {
      return std::nullopt;
    }

    return settings[sensorId];
  }

  static std::optional<Snapshot> getSnapshot(uint8_t sensorId) {
    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr || results == nullptr || !hasValidId(sensorId)) {
      return std::nullopt;
    }

    return Snapshot{settings[sensorId], results[sensorId]};
  }

  static inline void setMaxSensors(uint8_t value) {
    // The slot count and backing arrays are configured before starting workers.
    maxSensors = value;
  }

  static inline uint8_t getMaxSensors() {
    return maxSensors;
  }

  static inline uint8_t getMaxId() {
    return getMaxSensors() > 1
      ? (getMaxSensors() - 1)
      : 0;
  }

  template <class T>
  static inline bool hasValidId(const T id) {
    return getMaxSensors() > 0 && id >= 0 && id <= getMaxId();
  }

  static std::optional<uint8_t> parseId(const char* value) {
    if (!isDigit(value)) {
      return std::nullopt;
    }

    errno = 0;
    const unsigned long parsed = strtoul(value, nullptr, 10);
    if (errno == ERANGE || !hasValidId(parsed)) {
      return std::nullopt;
    }

    return static_cast<uint8_t>(parsed);
  }

  static inline bool isValidValueId(const uint8_t id) {
    return id >= (uint8_t) ValueType::TEMPERATURE && id <= (uint8_t) ValueType::RSSI;
  }

  static bool isEqualAddress(const uint8_t* addr1, const uint8_t* addr2, const uint8_t length = 8) {
    return memcmp(addr1, addr2, length) == 0;
  }

  static bool isMetadataDifferent(const Settings& previous, const Settings& current) {
    return previous.enabled != current.enabled ||
           strcmp(previous.name, current.name) != 0 ||
           strcmp(previous.slug, current.slug) != 0 ||
           previous.purpose != current.purpose ||
           previous.type != current.type;
  }

  static bool isMetadataDifferent(const std::optional<Settings>& previous, const std::optional<Settings>& current) {
    if (previous && current) {
      return isMetadataDifferent(*previous, *current);
    }

    return previous.has_value() != current.has_value();
  }

  static bool isDifferent(const Settings& previous, const Settings& current) {
    return isMetadataDifferent(previous, current) ||
           previous.gpio != current.gpio ||
           !isEqualAddress(previous.address, current.address) ||
           isFloatDifferent(previous.offset, current.offset, 0.0001f) ||
           isFloatDifferent(previous.factor, current.factor, 0.0001f) ||
           previous.filtering != current.filtering ||
           isFloatDifferent(previous.filteringFactor, current.filteringFactor, 0.0001f);
  }

  static bool hasEnabledAndValid(const Settings& sensor) {
    return sensor.enabled &&
           sensor.slug[0] != '\0' &&
           sensor.type != Type::NOT_CONFIGURED &&
           sensor.purpose != Purpose::NOT_CONFIGURED;
  }

  static bool hasEnabledAndValid(const uint8_t id) {
    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr || !hasValidId(id)) {
      return false;
    }

    return hasEnabledAndValid(settings[id]);
  }

  /*
  static uint8_t getAmountByType(Type type, bool onlyEnabled = false) {
    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr) {
      return 0;
    }

    uint8_t amount = 0;
    for (uint8_t id = 0; id <= getMaxId(); id++) {
      if (settings[id].type == type && (!onlyEnabled || settings[id].enabled)) {
        amount++;
      }
    }

    return amount;
  }
  */

  static bool hasByType(Type type, bool onlyEnabled = false) {
    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr) {
      return false;
    }

    for (uint8_t id = 0; id < getMaxSensors(); id++) {
      if (settings[id].type == type && (!onlyEnabled || settings[id].enabled)) {
        return true;
      }
    }

    return false;
  }

  static bool hasByPurpose(Purpose purpose, bool onlyEnabled = false) {
    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr) {
      return false;
    }

    for (uint8_t id = 0; id < getMaxSensors(); id++) {
      if (settings[id].purpose == purpose && (!onlyEnabled || settings[id].enabled)) {
        return true;
      }
    }

    return false;
  }

  static std::optional<uint8_t> getIdByName(const char* name) {
    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr) {
      return std::nullopt;
    }

    for (uint8_t id = 0; id <= getMaxId(); id++) {
      if (strcmp(settings[id].name, name) == 0) {
        return id;
      }
    }

    return std::nullopt;
  }

  static std::optional<uint8_t> getIdBySlug(const char* slug) {
    if (slug == nullptr || !slug[0]) {
      return std::nullopt;
    }

    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr) {
      return std::nullopt;
    }

    for (uint8_t id = 0; id <= getMaxId(); id++) {
      if (strcmp(settings[id].slug, slug) == 0) {
        return id;
      }
    }

    return std::nullopt;
  }

  static float convertValue(const Settings& sensor, const ValueType valueType, float value, const UnitSystem unitFrom, const UnitSystem unitTo) {
    if (valueType != ValueType::PRIMARY || !std::isfinite(value) || unitFrom == unitTo) {
      return value;
    }

    if (sensor.type == Type::HEATING_SETPOINT_TEMP && value == 0) {
      return 0;
    }

    Purpose purpose = sensor.purpose;
    if (sensor.type != Type::MANUAL) {
      switch (sensor.type) {
        case Type::OT_OUTDOOR_TEMP:
        case Type::OT_HEATING_TEMP:
        case Type::OT_HEATING_RETURN_TEMP:
        case Type::OT_DHW_TEMP:
        case Type::OT_DHW_TEMP2:
        case Type::OT_CH2_TEMP:
        case Type::OT_EXHAUST_TEMP:
        case Type::OT_HEAT_EXCHANGER_TEMP:
        case Type::OT_SOLAR_STORAGE_TEMP:
        case Type::OT_SOLAR_COLLECTOR_TEMP:
        case Type::NTC_10K_TEMP:
        case Type::DALLAS_TEMP:
        case Type::BLUETOOTH:
        case Type::DHT11:
        case Type::DHT22:
        case Type::HEATING_SETPOINT_TEMP:
          purpose = Purpose::TEMPERATURE;
          break;

        case Type::OT_PRESSURE:
          purpose = Purpose::PRESSURE;
          break;

        case Type::OT_DHW_FLOW_RATE:
          purpose = Purpose::DHW_FLOW_RATE;
          break;

        default:
          return value;
      }
    }

    switch (purpose) {
      case Purpose::OUTDOOR_TEMP:
      case Purpose::INDOOR_TEMP:
      case Purpose::HEATING_TEMP:
      case Purpose::HEATING_RETURN_TEMP:
      case Purpose::DHW_TEMP:
      case Purpose::DHW_RETURN_TEMP:
      case Purpose::EXHAUST_TEMP:
      case Purpose::TEMPERATURE:
        return convertTemp(value, unitFrom, unitTo);

      case Purpose::PRESSURE:
        return convertPressure(value, unitFrom, unitTo);

      case Purpose::DHW_FLOW_RATE:
        return convertVolume(value, unitFrom, unitTo);

      default:
        return value;
    }
  }

  static bool setValueById(uint8_t sensorId, float value, ValueType valueType) {
    std::unique_lock<std::mutex> lock(mutex);
    if (settings == nullptr || results == nullptr || !hasValidId(sensorId)) {
      return false;
    }

    return applyValue(lock, sensorId, value, valueType);
  }

  static bool setManualValueById(uint8_t sensorId, float value, const UnitSystem srcUnit) {
    std::unique_lock<std::mutex> lock(mutex);
    if (settings == nullptr || results == nullptr || !hasValidId(sensorId)) {
      return false;
    }

    const auto& sensor = settings[sensorId];
    if (!sensor.enabled || sensor.type != Type::MANUAL) {
      return false;
    }

    value = convertValue(sensor, ValueType::PRIMARY, value, srcUnit, UnitSystem::METRIC);
    return applyValue(lock, sensorId, value, ValueType::PRIMARY);
  }

  static std::optional<uint8_t> setManualValueBySlug(std::string_view slug, float value, const UnitSystem srcUnit) {
    if (slug.empty()) {
      return std::nullopt;
    }

    std::unique_lock<std::mutex> lock(mutex);
    if (settings == nullptr || results == nullptr) {
      return std::nullopt;
    }

    for (uint8_t id = 0; id < getMaxSensors(); id++) {
      const auto& sensor = settings[id];
      if (!sensor.enabled || sensor.type != Type::MANUAL || slug != sensor.slug) {
        continue;
      }

      value = convertValue(sensor, ValueType::PRIMARY, value, srcUnit, UnitSystem::METRIC);
      if (!applyValue(lock, id, value, ValueType::PRIMARY)) {
        return std::nullopt;
      }

      return id;
    }

    return std::nullopt;
  }

  static uint8_t setValueByType(Type type, float value, ValueType valueType) {
    std::unique_lock<std::mutex> lock(mutex);
    if (settings == nullptr || results == nullptr) {
      return 0;
    }

    uint8_t updated = 0;
    for (uint8_t sensorId = 0; sensorId < getMaxSensors(); sensorId++) {
      if (!lock.owns_lock()) {
        lock.lock();
      }

      const auto& sensor = settings[sensorId];
      if (!sensor.enabled || sensor.type != type) {
        continue;
      }

      if (applyValue(lock, sensorId, value, valueType)) {
        updated++;
      }
    }

    return updated;
  }

  static bool setConnectionStatusById(const uint8_t sensorId, const bool status, const bool updateActivityAt = true) {
    bool changed;

    {
      std::lock_guard<std::mutex> lock(mutex);
      if (settings == nullptr || results == nullptr || !hasValidId(sensorId)) {
        return false;
      }

      changed = applyConnectionStatus(sensorId, status, updateActivityAt);
    }

    if (changed) {
      logConnectionStatus(sensorId, status);
    }

    return true;
  }

  static uint8_t setConnectionStatusByType(Type type, const bool status, const bool updateActivityAt = true) {
    uint8_t updated = 0;
    for (uint8_t sensorId = 0; sensorId <= getMaxId(); sensorId++) {
      bool changed;

      {
        std::lock_guard<std::mutex> lock(mutex);
        if (settings == nullptr || results == nullptr) {
          return updated;
        }

        const auto& sensor = settings[sensorId];
        if (!sensor.enabled || sensor.type != type) {
          continue;
        }

        changed = applyConnectionStatus(sensorId, status, updateActivityAt);
      }

      if (changed) {
        logConnectionStatus(sensorId, status);
      }

      updated++;
    }

    return updated;
  }

  static bool adjustSignalQuality(uint8_t sensorId, int8_t delta) {
    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr || results == nullptr || !hasValidId(sensorId)) {
      return false;
    }

    int value = constrain(results[sensorId].signalQuality + delta, 0, 100);
    if (value != results[sensorId].signalQuality) {
      results[sensorId].signalQuality = static_cast<uint8_t>(value);
      results[sensorId].updatedAt = millis();
    }

    return true;
  }

  static bool setAddressById(uint8_t sensorId, const uint8_t* address) {
    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr || address == nullptr || !hasValidId(sensorId)) {
      return false;
    }

    // Same address, no change needed
    if (isEqualAddress(settings[sensorId].address, address)) {
      return false;
    }

    // Set address
    memcpy(settings[sensorId].address, address, sizeof(Settings::address));

    return true;
  }

  static bool updateConnectionStatusById(uint8_t sensorId, unsigned long wiredTimeout, unsigned long wirelessTimeout) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (settings == nullptr || results == nullptr) {
        return false;

      } else if (!hasValidId(sensorId) || !results[sensorId].connected) {
        return false;
      }

      const auto& sensor = settings[sensorId];
      const auto& result = results[sensorId];
      bool disconnected = !hasEnabledAndValid(sensor);
      if (!disconnected) {
        const auto timeout = sensor.type == Type::MANUAL || sensor.type == Type::BLUETOOTH
          ? wirelessTimeout
          : wiredTimeout;
        disconnected = millis() - result.activityAt > timeout;
      }

      if (!disconnected) {
        return false;
      }

      applyConnectionStatus(sensorId, false, false);
    }

    logConnectionStatus(sensorId, false);
    return true;
  }

  static float meanByPurpose(Purpose purpose, const ValueType valueType, const AverageType avgType = AverageType::MEAN, const bool onlyConnected = true, const float defaultValue = NAN) {
    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr || results == nullptr) {
      return defaultValue;
    }

    uint8_t valueId = (uint8_t) valueType;
    if (!isValidValueId(valueId)) {
      return defaultValue;
    }

    float value = 0.0f;
    uint8_t items = 0;

    for (uint8_t id = 0; id <= getMaxId(); id++) {
      const auto& result = results[id];
      if (settings[id].purpose != purpose || (onlyConnected && !result.connected) || !result.hasValue(valueType)) {
        continue;
      }

      const float reading = result.values[valueId];
      items++;

      switch (avgType) {
        case AverageType::MEAN:
          // Opposite-sign readings can overflow when subtracted.
          if ((value < 0.0f) != (reading < 0.0f)) {
            value -= value / items;
            value += reading / items;

          } else {
            value += (reading - value) / items;
          }
          break;

        case AverageType::MINIMUM:
          if (items == 1 || reading < value) {
            value = reading;
          }
          break;

        case AverageType::MAXIMUM:
          if (items == 1 || reading > value) {
            value = reading;
          }
          break;

        default:
          return defaultValue;
      }
    }

    return items > 0 ? value : defaultValue;
  }

  // A connected sensor may have reported only some channels
  static bool hasValueByPurpose(Purpose purpose, ValueType valueType) {
    std::lock_guard<std::mutex> lock(mutex);
    if (settings == nullptr || results == nullptr || !isValidValueId(static_cast<uint8_t>(valueType))) {
      return false;
    }

    for (uint8_t id = 0; id < getMaxSensors(); id++) {
      const auto& sensor = settings[id];
      if (!sensor.enabled || sensor.purpose != purpose) {
        continue;
      }

      const auto& result = results[id];
      if (result.connected && result.hasValue(valueType)) {
        return true;
      }
    }

    return false;
  }

  static std::string& cleanName(std::string& value, char space = ' ') {
    for (char& symbol : value) {
      if (symbol >= '0' && symbol <= '9') {
        continue;
      }
      if (symbol >= 'A' && symbol <= 'Z') {
        continue;
      }
      if (symbol >= 'a' && symbol <= 'z') {
        continue;
      }
      if (symbol == '_' || symbol == '-' || symbol == space) {
        continue;
      }
      symbol = space;
    }

    // trim
    const auto first = value.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string::npos) {
      value.clear();
      return value;
    }

    value.erase(value.find_last_not_of(" \t\r\n\f\v") + 1);
    value.erase(0, first);

    return value;
  }

  static std::string cleanName(std::string_view value, char space = ' ') {
    std::string result(value);
    cleanName(result, space);
    return result;
  }

  static std::string makeSlug(std::string_view value, char separator = '_') {
    auto result = cleanName(value);

    for (char& symbol : result) {
      if (symbol >= 'A' && symbol <= 'Z') {
        symbol += 'a' - 'A';
      }
      if (symbol == ' ') {
        symbol = separator;
      }
    }

    return result;
  }

  static uint8_t bluetoothRssiToQuality(int rssi) {
    return constrain(map(rssi, -110, -50, 0, 100), 0, 100);;
  }

private:
  // The caller holds the lock on entry and a successful write releases it before logging
  static bool applyValue(std::unique_lock<std::mutex>& lock, uint8_t sensorId, float newValue, ValueType valueType) {
    const auto valueId = static_cast<uint8_t>(valueType);
    if (!isValidValueId(valueId)) {
      return false;
    }

    const auto& sensorSettings = settings[sensorId];
    auto& sensorResult = results[sensorId];
    const float previousValue = sensorResult.values[valueId];
    const bool hadValue = std::isfinite(previousValue);

    float compensatedValue = newValue;
    float value = newValue;
    if (sensorSettings.type != Type::HEATING_SETPOINT_TEMP && sensorSettings.type != Type::MANUAL) {
      if (valueType == ValueType::PRIMARY) {
        if (fabsf(sensorSettings.factor) > 0.001f) {
          compensatedValue *= sensorSettings.factor;
        }

        if (fabsf(sensorSettings.offset) > 0.001f) {
          compensatedValue += sensorSettings.offset;
        }
      }

      value = hadValue && sensorSettings.filtering
        ? previousValue + (compensatedValue - previousValue) * sensorSettings.filteringFactor
        : compensatedValue;
    }

    if (!std::isfinite(value)) {
      return false;
    }

    sensorResult.values[valueId] = value;

    const auto now = millis();
    const auto previousQuality = sensorResult.signalQuality;
    bool connectedChanged = false;
    if (valueType != ValueType::RSSI) {
      connectedChanged = !sensorResult.connected;
      sensorResult.connected = true;
      sensorResult.activityAt = now;

    } else if (sensorSettings.type == Type::BLUETOOTH) {
      // A BLE packet can supply RSSI without a sensor reading
      sensorResult.signalQuality = bluetoothRssiToQuality(newValue);
    }

    bool changed = !hadValue;
    changed |= connectedChanged;
    changed |= sensorResult.signalQuality != previousQuality;
    changed |= isFloatDifferent(previousValue, value, 0.0001f);
    if (changed) {
      sensorResult.updatedAt = now;
    }

    const char* connection = connectionText(sensorResult.connected, connectedChanged);
    lock.unlock();

    ESP_LOG_LEVEL_LOCAL(
      changed ? ESP_LOG_INFO : ESP_LOG_DEBUG,
      L_SENSORS, "ID %hhu, %s (%hhu); conn: %s; raw: %.2f; comp: %.2f; set value: %.2f",
      sensorId, toString(valueType), valueId, connection, newValue, compensatedValue, value
    );

    return true;
  }

  // The caller holds mutex; the status log is emitted after it is released.
  static bool applyConnectionStatus(uint8_t sensorId, bool status, bool updateActivityAt) {
    auto& result = results[sensorId];
    const bool changed = result.connected != status;
    result.connected = status;
    if (!status) {
      for (float& value : result.values) {
        value = NAN;
      }
    }

    const auto now = millis();
    if (changed) {
      result.updatedAt = now;
    }

    if (updateActivityAt) {
      result.activityAt = now;
    }

    return changed;
  }

  static const char* connectionText(bool connected, bool changed) {
    if (changed) {
      return connected ? "false => true" : "true => false";
    }

    return connected ? S_TRUE : S_FALSE;
  }

  static void logConnectionStatus(uint8_t sensorId, bool connected) {
    ESP_LOGI(L_SENSORS, "ID %hhu; conn: %s", sensorId, connectionText(connected, true));
  }

  static constexpr bool isDigit(const char* value) {
    if (value == nullptr || *value == '\0') {
      return false;
    }

    while (*value != '\0') {
      if (*value < '0' || *value > '9') {
        return false;
      }
      value++;
    }

    return true;
  }
};

inline uint8_t Sensors::maxSensors = 0;
inline Sensors::Settings* Sensors::settings = nullptr;
inline Sensors::Result* Sensors::results = nullptr;
inline std::mutex Sensors::mutex;
