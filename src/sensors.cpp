#define LOG_LOCAL_LEVEL ESP_LOG_VERBOSE

#include <app.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <esp32DHT.h>
#include <esp_system.h>
#include <esp_random.h>
#include <math.h>
#include <string.h>

#include <atomic>
#include <unordered_map>

#if USE_BLE
  #include <NimBLEDevice.h>
  #include <WiFi.h>
  #include "bluetooth.hpp"
#endif

#if USE_BLE && defined(CONFIG_BT_NIMBLE_PINNED_TO_CORE)
static constexpr BaseType_t SENSORS_TASK_CORE = CONFIG_BT_NIMBLE_PINNED_TO_CORE;
#else
static constexpr BaseType_t SENSORS_TASK_CORE = tskNO_AFFINITY;
#endif

TaskManager sensorsTaskManager("Sensors");

static const unsigned int wiredDisconnectTimeout = 180000u;
static const unsigned int wirelessDisconnectTimeout = 600000u;
static const unsigned short dallasSearchInterval = 60000u;
static const unsigned short dallasPollingInterval = 10000u;
static const unsigned short dhtPollingInterval = 15000;

// OneWire
static std::unordered_map<uint8_t, OneWire> owInstances;
static std::unordered_map<uint8_t, DallasTemperature> dallasInstances;
static std::unordered_map<uint8_t, unsigned long> dallasSearchTime;
static std::unordered_map<uint8_t, unsigned long> dallasLastPollingTime;
static std::unordered_map<uint8_t, bool> dallasPolling;

#if USE_BLE
static BluetoothScanCallbacks bluetoothScanCallbacks;
static NimBLEScan* pBLEScan = nullptr;
static bool activeScanBle = false;
#endif

static bool isEmptyAddress(const uint8_t *addr, const uint8_t length = 8) {
  bool result = true;

  for (uint8_t i = 0; i < length; i++) {
    if (addr[i] != 0) {
      result = false;
      break;
    }
  }

  return result;
}

static void updateMasterValues() {
  const float previousIndoorTemp = vars.master.heating.indoorTemp;
  vars.master.heating.indoorTemp = Sensors::meanByPurpose(
    Sensors::Purpose::INDOOR_TEMP,
    Sensors::ValueType::TEMPERATURE,
    settings.heating.indoorTempAvgType,
    true,
    0.0f
  );

  if (previousIndoorTemp != vars.master.heating.indoorTemp) {
    writeRoomTemperatureTask.requestEarlyRun();
    writeRoomTemperatureCh2Task.requestEarlyRun();
  }

  vars.master.heating.outdoorTemp = Sensors::meanByPurpose(
    Sensors::Purpose::OUTDOOR_TEMP,
    Sensors::ValueType::TEMPERATURE,
    settings.heating.outdoorTempAvgType,
    true,
    0.0f
  );

  vars.master.heating.currentTemp = Sensors::meanByPurpose(
    Sensors::Purpose::HEATING_TEMP,
    Sensors::ValueType::TEMPERATURE,
    Sensors::AverageType::MEAN,
    true,
    0.0f
  );
  vars.master.heating.returnTemp = Sensors::meanByPurpose(
    Sensors::Purpose::HEATING_RETURN_TEMP,
    Sensors::ValueType::TEMPERATURE,
    Sensors::AverageType::MEAN,
    true,
    0.0f
  );

  vars.master.dhw.currentTemp = Sensors::meanByPurpose(
    Sensors::Purpose::DHW_TEMP,
    Sensors::ValueType::TEMPERATURE,
    Sensors::AverageType::MEAN,
    true,
    0.0f
  );
  vars.master.dhw.returnTemp = Sensors::meanByPurpose(
    Sensors::Purpose::DHW_RETURN_TEMP,
    Sensors::ValueType::TEMPERATURE,
    Sensors::AverageType::MEAN,
    true,
    0.0f
  );
}

static void makeDallasInstances() {
  for (uint8_t sensorId = 0; sensorId <= Sensors::getMaxId(); sensorId++) {
    const auto sSensor = Sensors::getSettings(sensorId);
    if (!sSensor) {
      continue;
    }

    if (!sSensor->enabled || sSensor->type != Sensors::Type::DALLAS_TEMP || sSensor->purpose == Sensors::Purpose::NOT_CONFIGURED || !GPIO_IS_VALID_OUTPUT(sSensor->gpio)) {
      continue;

    } else if (dallasInstances.count(sSensor->gpio)) {
      // no need to make instances
      continue;
    }

    auto& owInstance = owInstances[sSensor->gpio];
    owInstance.begin(sSensor->gpio);
    owInstance.reset();

    dallasSearchTime[sSensor->gpio] = 0;
    dallasPolling[sSensor->gpio] = false;
    dallasLastPollingTime[sSensor->gpio] = 0;

    auto& instance = dallasInstances[sSensor->gpio];
    instance.setOneWire(&owInstance);
    instance.setWaitForConversion(false);

    ESP_LOGI(L_SENSORS_DALLAS, "Started on GPIO %hhu", sSensor->gpio);
  }
}

static void cleanDallasInstances() {
  // for (auto& [gpio, instance] : dallasInstances) {
  auto it = dallasInstances.begin();
  while (it != dallasInstances.end()) {
    auto gpio = it->first;
    bool instanceUsed = false;

    for (uint8_t sensorId = 0; sensorId <= Sensors::getMaxId(); sensorId++) {
      const auto sSensor = Sensors::getSettings(sensorId);
      if (!sSensor) {
        continue;
      }

      if (!sSensor->enabled || sSensor->type != Sensors::Type::DALLAS_TEMP || sSensor->purpose == Sensors::Purpose::NOT_CONFIGURED) {
        continue;
      }

      if (sSensor->gpio == gpio) {
        instanceUsed = true;
        break;
      }
    }

    if (!instanceUsed) {
      it = dallasInstances.erase(it);
      owInstances.erase(gpio);
      dallasSearchTime.erase(gpio);
      dallasPolling.erase(gpio);
      dallasLastPollingTime.erase(gpio);

      ESP_LOGI(L_SENSORS_DALLAS, "Stopped on GPIO %hhu", gpio);
      continue;
    }

    it++;
  }
}

static void searchDallasSensors() {
  // search sensors on bus
  for (auto& [gpio, instance] : dallasInstances) {
    // do not search if polling!
    if (dallasPolling[gpio]) {
      continue;
    }

    if (millis() - dallasSearchTime[gpio] < dallasSearchInterval) {
      continue;
    }

    dallasSearchTime[gpio] = millis();
    owInstances[gpio].reset();
    instance.begin();

    ESP_LOGD(
      L_SENSORS_DALLAS,
      "GPIO %hhu, devices on bus: %hhu, DS18* devices: %hhu",
      gpio, instance.getDeviceCount(), instance.getDS18Count()
    );
  }
}

static void fillingAddressesDallasSensors() {
  // check & filling sensors address
  for (uint8_t sensorId = 0; sensorId <= Sensors::getMaxId(); sensorId++) {
    const auto sSensor = Sensors::getSettings(sensorId);
    if (!sSensor) {
      continue;
    }

    if (!sSensor->enabled || sSensor->type != Sensors::Type::DALLAS_TEMP || sSensor->purpose == Sensors::Purpose::NOT_CONFIGURED) {
      continue;

    } else if (!dallasInstances.count(sSensor->gpio)) {
      continue;
    }

    // do nothing if address not empty
    if (!isEmptyAddress(sSensor->address)) {
      continue;
    }

    // do nothing if polling
    if (dallasPolling[sSensor->gpio]) {
      continue;
    }

    auto& instance = dallasInstances[sSensor->gpio];
    DeviceAddress devAddr;
    for (uint8_t devId = 0; devId < instance.getDeviceCount(); devId++) {
      if (!instance.getAddress(devAddr, devId)) {
        continue;
      }

      bool freeAddress = true;

      // checking address usage
      for (uint8_t checkingSensorId = 0; checkingSensorId <= Sensors::getMaxId(); checkingSensorId++) {
        const auto sCheckingSensor = Sensors::getSettings(checkingSensorId);
        if (!sCheckingSensor) {
          continue;
        }
        if (sCheckingSensor->type != Sensors::Type::DALLAS_TEMP || checkingSensorId == sensorId) {
          continue;
        }

        if (sCheckingSensor->gpio != sSensor->gpio || isEmptyAddress(sCheckingSensor->address)) {
          continue;
        }

        if (Sensors::isEqualAddress(sCheckingSensor->address, devAddr)) {
          freeAddress = false;
          break;
        }
      }

      // address already in use
      if (!freeAddress) {
        continue;
      }

      if (Sensors::setAddressById(sensorId, devAddr)) {
        ESP_LOGD(
          L_SENSORS_DALLAS, "GPIO %hhu, sensor #%hhu '%s', set address: %hhX:%hhX:%hhX:%hhX:%hhX:%hhX:%hhX:%hhX",
          sSensor->gpio, sensorId, sSensor->name,
          devAddr[0], devAddr[1], devAddr[2], devAddr[3],
          devAddr[4], devAddr[5], devAddr[6], devAddr[7]
        );

        requestSaveSensorsSettings();
      }

      break;
    }
  }
}

static bool isPollingDallasSensors() {
  for (auto& [gpio, instance] : dallasInstances) {
    if (dallasPolling.count(gpio) && dallasPolling[gpio]) {
      return true;
    }
  }

  return false;
}

static void pollingDallasSensors(bool newPolling = true) {
  for (auto& [gpio, instance] : dallasInstances) {
    unsigned long ts = millis();

    if (dallasPolling[gpio]) {
      unsigned long minPollingTime = instance.millisToWaitForConversion(12) * 2;
      unsigned long estimatePollingTime = ts - dallasLastPollingTime[gpio];

      // check conversion time
      // isConversionComplete does not work with chinese clones!
      if (estimatePollingTime < minPollingTime) {
        continue;
      }

      // read sensors data for current instance
      for (uint8_t sensorId = 0; sensorId <= Sensors::getMaxId(); sensorId++) {
        const auto sSensor = Sensors::getSettings(sensorId);
        if (!sSensor) {
          continue;
        }

        // only target & valid sensors
        if (!sSensor->enabled || sSensor->type != Sensors::Type::DALLAS_TEMP || sSensor->purpose == Sensors::Purpose::NOT_CONFIGURED) {
          continue;

        } else if (sSensor->gpio != gpio || isEmptyAddress(sSensor->address)) {
          continue;
        }

        float value = instance.getTempC(sSensor->address);
        if (value == DEVICE_DISCONNECTED_C) {
          ESP_LOGW(
            L_SENSORS_DALLAS, "GPIO %hhu, sensor #%hhu '%s': failed receiving data",
            sSensor->gpio, sensorId, sSensor->name
          );

          Sensors::adjustSignalQuality(sensorId, -1);

          continue;
        }

        ESP_LOGD(
          L_SENSORS_DALLAS, "GPIO %hhu, sensor #%hhu '%s', received data: %.2f",
          sSensor->gpio, sensorId, sSensor->name, value
        );

        Sensors::adjustSignalQuality(sensorId, 1);

        // set sensor value
        Sensors::setValueById(sensorId, value, Sensors::ValueType::TEMPERATURE);
      }

      // reset polling flag
      dallasPolling[gpio] = false;

    } else if (newPolling) {
      auto estimateLastPollingTime = ts - dallasLastPollingTime[gpio];

      // check last polling time
      if (estimateLastPollingTime < dallasPollingInterval) {
        continue;
      }

      // start polling
      instance.setResolution(12);
      instance.requestTemperatures();
      dallasPolling[gpio] = true;
      dallasLastPollingTime[gpio] = ts;

      ESP_LOGD(L_SENSORS_DALLAS, "GPIO %hhu, polling...", gpio);
    }
  }
}

#if USE_BLE
template<typename T = esp_power_level_t>
consteval T getMaxBlePower() {
  if constexpr (requires { T::ESP_PWR_LVL_P20; }) {
    return T::ESP_PWR_LVL_P20;

  } else if constexpr (requires { T::ESP_PWR_LVL_P18; }) {
    return T::ESP_PWR_LVL_P18;

  } else if constexpr (requires { T::ESP_PWR_LVL_P15; }) {
    return T::ESP_PWR_LVL_P15;

  } else if constexpr (requires { T::ESP_PWR_LVL_P12; }) {
    return T::ESP_PWR_LVL_P12;

  } else if constexpr (requires { T::ESP_PWR_LVL_P9; }) {
    return T::ESP_PWR_LVL_P9;

  } else if constexpr (requires { T::ESP_PWR_LVL_P6; }) {
    return T::ESP_PWR_LVL_P6;

  } else if constexpr (requires { T::ESP_PWR_LVL_P3; }) {
    return T::ESP_PWR_LVL_P3;

  } else if constexpr (requires { T::ESP_PWR_LVL_N0; }) {
    return T::ESP_PWR_LVL_N0;

  } else {
    static_assert(false, "No supported BLE power level found");
  }
}

static void scanBleSensors() {
  if (!Sensors::hasByType(Sensors::Type::BLUETOOTH, true)) {
    if (NimBLEDevice::isInitialized()) {
      if (pBLEScan != nullptr) {
        if (pBLEScan->isScanning()) {
          pBLEScan->stop();

        } else {
          pBLEScan = nullptr;
        }
      }

      if (pBLEScan == nullptr) {
        if (NimBLEDevice::deinit(true)) {
          ESP_LOGI(L_SENSORS_BLE, "Deinitialized");

        } else {
          ESP_LOGW(L_SENSORS_BLE, "Unable to deinitialize!");
        }
      }
    }

    return;
  }

  if (!NimBLEDevice::isInitialized() && millis() > 5000) {
    if (NimBLEDevice::init(PROJECT_NAME)) {
      ESP_LOGI(L_SENSORS_BLE, "Initialized");

      // Set max power
      NimBLEDevice::setPower(getMaxBlePower());

    } else {
      ESP_LOGW(L_SENSORS_BLE, "Unable to initialize!");
      return;
    }
  }

  if (pBLEScan == nullptr) {
    pBLEScan = NimBLEDevice::getScan();
    pBLEScan->setCallbacks(bluetoothScanCallbacks);
    #if MYNEWT_VAL(BLE_EXT_ADV)
    pBLEScan->setPhy(NimBLEScan::Phy::SCAN_ALL);
    #endif
    pBLEScan->setDuplicateFilter(false);
    pBLEScan->setMaxResults(0);

    ESP_LOGI(L_SENSORS_BLE, "Scanning initialized");
  }

  // BLE and WiFi share the radio. Pause scanning while AP clients are connected
  // to keep the portal responsive and avoid disconnects.
  if (isNetworkInterfaceStarted(NetworkMode::AP) && WiFi.AP.stationCount() > 0) {
    if (pBLEScan->isScanning()) {
      if (!pBLEScan->stop()) {
        ESP_LOGW(L_SENSORS_BLE, "Unable to stop scanning for WiFi AP");
        return;
      }

      ESP_LOGI(L_SENSORS_BLE, "Scanning paused for AP clients");
    }

    return;
  }

  if (!pBLEScan->isScanning()) {
    activeScanBle = !activeScanBle;

    constexpr uint16_t minScanInterval = 5120;
    constexpr uint16_t maxScanInterval = 10240;
    constexpr uint16_t scanIntervalStep = 5;

    const uint16_t scanInterval = minScanInterval + (esp_random() % (
        (maxScanInterval - minScanInterval) / scanIntervalStep + 1
      )) * scanIntervalStep;

    #if MYNEWT_VAL(BLE_EXT_ADV)
    const uint32_t scanDuration = scanInterval * 3UL * 2; // scanInterval x 3 channels x 2 PHY
    #else
    const uint32_t scanDuration = scanInterval * 3UL; // scanInterval x 3 channels
    #endif

    pBLEScan->setActiveScan(activeScanBle);
    pBLEScan->setInterval(scanInterval);
    pBLEScan->setWindow(scanInterval);

    //const bool useWhitelist = bluetoothScanCallbacks.updateWhitelist();
    //pBLEScan->setFilterPolicy(useWhitelist ? BLE_HCI_SCAN_FILT_USE_WL : BLE_HCI_SCAN_FILT_NO_WL);

    if (pBLEScan->start(scanDuration, false, false)) {
      ESP_LOGI(
        L_SENSORS_BLE,
        "%s scanning started, window/interval: %hu ms, duration: %lu ms",
        activeScanBle ? "Active" : "Passive", scanInterval, scanDuration
      );

    } else {
      ESP_LOGI(L_SENSORS_BLE, "Unable to start scanning");
    }
  }
}
#endif

static void updateConnectionStatus() {
  for (uint8_t sensorId = 0; sensorId <= Sensors::getMaxId(); sensorId++) {
    Sensors::updateConnectionStatusById(sensorId, wiredDisconnectTimeout, wirelessDisconnectTimeout);
  }
}

static bool canRunSensors() {
  return !upgrading && !restartTask.scheduled() && !restartTask.active();
}

static Task readDallasSensorsTask("Read Dallas sensors", [](void*) {
  pollingDallasSensors(false);
});

static Task pollDhtSensorsTask("Poll DHT sensors", [](void*) {
  static DHT instance;
  static uint8_t lastPollingSensorId{0};
  static std::unordered_map<uint8_t, unsigned long> lastPollingTime(2);

  if (instance.isPolling()) {
    return;
  }

  for (uint8_t sensorId = 0; sensorId <= Sensors::getMaxId(); sensorId++) {
    const auto sSensor = Sensors::getSettings(sensorId);
    if (!sSensor) {
      continue;
    }

    if (!sSensor->enabled || sSensor->purpose == Sensors::Purpose::NOT_CONFIGURED) {
      continue;
    }

    if (sSensor->type != Sensors::Type::DHT11 && sSensor->type != Sensors::Type::DHT22) {
      continue;
    }

    if (lastPollingTime.count(sSensor->gpio) && millis() - lastPollingTime[sSensor->gpio] < dhtPollingInterval) {
      continue;
    }

    const auto sensorGpio = static_cast<gpio_num_t>(sSensor->gpio);
    DHT::Type sensorType = DHT::Type::DHT22;
    if (sSensor->type == Sensors::Type::DHT11) {
      sensorType = DHT::Type::DHT11;

    } else if (sSensor->type == Sensors::Type::DHT22) {
      sensorType = DHT::Type::DHT22;
    }

    if (lastPollingSensorId != sensorId || instance.getGpio() != sensorGpio || instance.getType() != sensorType) {
      instance.reset();
      instance.onData([sensorId, gpio = sSensor->gpio](float humidity, float temperature) {
        const auto sSensor = Sensors::getSettings(sensorId);
        if (!sSensor) {
          lastPollingTime[gpio] = millis();
          return;
        }

        ESP_LOGD(
          L_SENSORS_DHT, "GPIO %hhu, sensor #%hhu '%s', temp: %.2f, humidity: %.2f%%",
          sSensor->gpio, sensorId, sSensor->name, temperature, humidity
        );

        // set temperature
        Sensors::setValueById(sensorId, temperature, Sensors::ValueType::TEMPERATURE);

        // set humidity
        Sensors::setValueById(sensorId, humidity, Sensors::ValueType::HUMIDITY);

        Sensors::adjustSignalQuality(sensorId, 1);
        lastPollingTime[gpio] = millis();
      });

      instance.onError([sensorId, gpio = sSensor->gpio](DHT::Status status) {
        const auto sSensor = Sensors::getSettings(sensorId);
        if (!sSensor) {
          lastPollingTime[gpio] = millis();
          return;
        }

        ESP_LOGW(
          L_SENSORS_DHT, "GPIO %hhu, sensor #%hhu '%s': failed receiving data (err: %s)",
          sSensor->gpio, sensorId, sSensor->name, DHT::statusToString(status)
        );

        Sensors::adjustSignalQuality(sensorId, -1);
        lastPollingTime[gpio] = millis();
      });

      if (instance.setup(sensorGpio, sensorType)) {
        ESP_LOGI(L_SENSORS_DHT, "Started on GPIO %hhu", sSensor->gpio);

      } else {
        ESP_LOGW(
          L_SENSORS_DHT, "Failed to start on GPIO %hhu (err: %s)",
          sSensor->gpio, DHT::statusToString(instance.getStatus())
        );
      }
    }

    lastPollingSensorId = sensorId;
    if (!instance.poll()) {
      lastPollingTime[sSensor->gpio] = millis();
    }

    break;
  }
});

static Task maintainDallasSensorsTask("Maintain Dallas sensors", [](void*) {
  cleanDallasInstances();
  makeDallasInstances();
  searchDallasSensors();
  fillingAddressesDallasSensors();
  pollingDallasSensors();
});

static Task readNtcSensorsTask("Read NTC sensors", [](void*) {
  for (uint8_t sensorId = 0; sensorId <= Sensors::getMaxId(); sensorId++) {
    const auto sSensor = Sensors::getSettings(sensorId);
    if (!sSensor) {
      continue;
    }

    if (!sSensor->enabled || sSensor->type != Sensors::Type::NTC_10K_TEMP || sSensor->purpose == Sensors::Purpose::NOT_CONFIGURED) {
      continue;

    } else if (!GPIO_IS_VALID_ANALOG(sSensor->gpio)) {
      continue;
    }

    const auto value = analogReadMilliVolts(sSensor->gpio);
    if (value < DEFAULT_NTC_VLOW_THRESHOLD || value > DEFAULT_NTC_VHIGH_THRESHOLD) {
      Sensors::setConnectionStatusById(sensorId, false, false);

      ESP_LOGW(
        L_SENSORS_NTC, "GPIO %hhu, sensor #%hhu '%s', voltage is out of threshold: %.3f",
        sSensor->gpio, sensorId, sSensor->name, (value / 1000.0f)
      );

      continue;
    }

    const float sensorResistance = value > 1
      ? DEFAULT_NTC_REF_RESISTANCE / (DEFAULT_NTC_VREF / static_cast<float>(value) - 1.0f)
      : 0.0f;
    const float rawTemp = 1.0f / (
      1.0f / (DEFAULT_NTC_NOMINAL_TEMP + 273.15f) +
      log(sensorResistance / DEFAULT_NTC_NOMINAL_RESISTANCE) / DEFAULT_NTC_BETA_FACTOR
    ) - 273.15f;

    ESP_LOGD(
      L_SENSORS_NTC, "GPIO %hhu, sensor #%hhu '%s', raw temp: %.2f, raw voltage: %.3f, raw resistance: %.2f",
      sSensor->gpio, sensorId, sSensor->name, rawTemp, (value / 1000.0f), sensorResistance
    );

    // set temp
    Sensors::setValueById(sensorId, rawTemp, Sensors::ValueType::TEMPERATURE);
  }
});

#if USE_BLE
static Task scanBleSensorsTask("Scan BLE sensors", [](void*) {
  scanBleSensors();
});
#endif

static Task updateSensorsTask("Update sensor states", [](void*) {
  updateConnectionStatus();
  updateMasterValues();
});

void initSensors() {
  dallasLastPollingTime.reserve(2);
  owInstances.reserve(2);
  dallasInstances.reserve(2);
  dallasSearchTime.reserve(2);
  dallasPolling.reserve(2);

  readDallasSensorsTask.setInterval(1000)
    .setEnabledWhen([] {
      return canRunSensors() && isPollingDallasSensors();
    });
  sensorsTaskManager.addTask(readDallasSensorsTask);

  pollDhtSensorsTask.setInterval(1000)
    .setEnabledWhen([] {
      return canRunSensors() && (
        Sensors::hasByType(Sensors::Type::DHT11, true) ||
        Sensors::hasByType(Sensors::Type::DHT22, true)
      );
    });
  sensorsTaskManager.addTask(pollDhtSensorsTask);

  maintainDallasSensorsTask.setEnabledWhen([] {
      return canRunSensors() && (
        !dallasInstances.empty() ||
        Sensors::hasByType(Sensors::Type::DALLAS_TEMP, true)
      );
    })
    .resume(15000);
  sensorsTaskManager.addTask(maintainDallasSensorsTask);

  readNtcSensorsTask.setEnabledWhen([] {
      return canRunSensors() && Sensors::hasByType(Sensors::Type::NTC_10K_TEMP, true);
    })
    .resume(15000);
  sensorsTaskManager.addTask(readNtcSensorsTask);

  #if USE_BLE
  scanBleSensorsTask.setEnabledWhen([] {
      return canRunSensors() && (
        NimBLEDevice::isInitialized() ||
        Sensors::hasByType(Sensors::Type::BLUETOOTH, true)
      );
    })
    .onDone([](const Task&, uint32_t) {
      if (scanBleSensorsTask.interval() != 1000) {
        scanBleSensorsTask.setInterval(1000);
      }
    })
    .resume(15000);
  sensorsTaskManager.addTask(scanBleSensorsTask);
  #endif

  updateSensorsTask.setInterval(1000).setEnabledWhen(canRunSensors);
  sensorsTaskManager.addTask(updateSensorsTask);


  // Start
  if (!sensorsTaskManager.asyncStart(4096, 4, SENSORS_TASK_CORE, 1000, false)) {
    esp_system_abort("Failed to start Sensors task manager");
  }

  ESP_LOGI(L_MAIN, "Started %s task manager", sensorsTaskManager.name());
}
