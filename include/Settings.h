#pragma once

#include <esp_log.h>

#include "macros.h"
#include "types.h"
#include "Sensors.h"

struct NetworkSettings {
  char hostname[25] = DEFAULT_HOSTNAME;
  NetworkMode type = NetworkMode::STA;

  struct {
    bool dhcp = true;
    char ip[16] = "192.168.0.100";
    char gateway[16] = "192.168.0.1";
    char subnet[16] = "255.255.255.0";
    char dns[16] = "192.168.0.1";
  } staticConfig;

  struct {
    struct {
      char ssid[33] = DEFAULT_AP_SSID;
      char password[65] = DEFAULT_AP_PASSWORD;
      uint8_t channel = 6;
    } ap;

    struct {
      char ssid[33] = DEFAULT_STA_SSID;
      char password[65] = DEFAULT_STA_PASSWORD;
      uint8_t channel = 0;
    } sta;
  } wifi;

  struct {
    EthernetType type = DEFAULT_ETHERNET_TYPE;

    struct {
      uint8_t clk = DEFAULT_ETH_CLK_GPIO;
      uint8_t mosi = DEFAULT_ETH_MOSI_GPIO;
      uint8_t miso = DEFAULT_ETH_MISO_GPIO;
      uint8_t cs = DEFAULT_ETH_CS_GPIO;
      uint8_t irq = DEFAULT_ETH_IRQ_GPIO;
      uint8_t rst = DEFAULT_ETH_RST_GPIO;
    } w5500;

    struct {
      uint8_t mdc = DEFAULT_ETH_MDC_GPIO;
      uint8_t mdio = DEFAULT_ETH_MDIO_GPIO;
      uint8_t power = DEFAULT_ETH_POWER_GPIO;
      uint8_t phyAddr = DEFAULT_ETH_PHY_ADDR;
      uint8_t clockMode = 0; // External REF_CLK on GPIO0.
    } lan8720;
  } ethernet;
};

struct SystemSettings {
  esp_log_level_t logLevel = static_cast<esp_log_level_t>(DEFAULT_LOG_LEVEL);

  struct {
    bool enabled = DEFAULT_SERIAL_ENABLED;
    unsigned int baudrate = DEFAULT_SERIAL_BAUD;
  } serial;

  struct {
    bool enabled = DEFAULT_WEBSERIAL_ENABLED;
  } webSerial;

  struct {
    char server[49] = "pool.ntp.org";
    char timezone[49] = "UTC0";
  } ntp;

  UnitSystem unitSystem = UnitSystem::METRIC;
  uint8_t statusLedGpio = DEFAULT_STATUS_LED_GPIO;
};

struct PortalSettings {
  bool auth = false;
  char login[13] = DEFAULT_PORTAL_LOGIN;
  char password[33] = DEFAULT_PORTAL_PASSWORD;
  bool mdns = true;
};

struct OpenThermSettings {
  uint8_t inGpio = DEFAULT_OT_IN_GPIO;
  uint8_t outGpio = DEFAULT_OT_OUT_GPIO;
  uint8_t rxLedGpio = DEFAULT_OT_RX_LED_GPIO;
  uint8_t memberId = 0;
  uint8_t flags = 0;
  ChannelDisablingAction heatingDisablingAction = ChannelDisablingAction::OFF_AND_ZERO_SETPOINT;
  ChannelDisablingAction dhwDisablingAction = ChannelDisablingAction::OFF_AND_ZERO_SETPOINT;
  ChannelDisablingAction ch2DisablingAction = ChannelDisablingAction::OFF_AND_ZERO_SETPOINT;
  float minPower = 0.0f;
  float maxPower = 0.0f;

  struct {
    bool dhwSupport = true;
    bool coolingSupport = false;
    bool summerWinterMode = false;
    bool heatingStateToSummerWinterMode = false;
    bool ch2AlwaysEnabled = true;
    bool heatingToCh2 = false;
    bool dhwToCh2 = false;
    bool dhwBlocking = false;
    bool dhwStateAsDhwBlocking = false;
    bool maxTempSyncWithTargetTemp = true;
    bool getMinMaxTemp = true;
    bool ignoreDiagState = false;
    bool autoFaultReset = false;
    bool autoDiagReset = false;
    bool setDateAndTime = false;
    bool alwaysSendIndoorTemp = true;
    bool nativeOTC = false;
    bool immergasFix = false;
  } options;
};

struct MqttSettings {
  bool enabled = DEFAULT_MQTT_ENABLED;
  bool secured = DEFAULT_MQTT_SECURED;
  char server[81] = DEFAULT_MQTT_SERVER;
  unsigned short port = DEFAULT_MQTT_PORT;
  char user[33] = DEFAULT_MQTT_USER;
  char password[33] = DEFAULT_MQTT_PASSWORD;
  char prefix[33] = DEFAULT_MQTT_PREFIX;
  unsigned short interval = 60;
  bool homeAssistantDiscovery = DEFAULT_HA_DISCOVERY_ENABLED;
  char homeAssistantDiscoveryPrefix[33] = DEFAULT_HA_DISCOVERY_PREFIX;
};

struct EmergencySettings {
  float target = DEFAULT_HEATING_TARGET_TEMP;
  unsigned short thresholdTime = 120;
};

struct HeatingSettings {
  bool enabled = true;
  bool turbo = false;
  float target = DEFAULT_HEATING_TARGET_TEMP;
  float turboFactor = 7.5f;
  uint8_t minTemp = DEFAULT_HEATING_MIN_TEMP;
  uint8_t maxTemp = DEFAULT_HEATING_MAX_TEMP;
  uint8_t maxModulation = 100;
  Sensors::AverageType indoorTempAvgType = Sensors::AverageType::MEAN;
  Sensors::AverageType outdoorTempAvgType = Sensors::AverageType::MEAN;

  struct {
    bool enabled = true;
    float value = 0.5f;
  } hysteresis;

  struct {
    bool enabled = false;
    float delta = 2.0f;
    float step = 1.0f;
    float interval = 1.0f;
  } softHeating;

  struct {
    uint8_t highTemp = 95;
    uint8_t lowTemp = 90;
  } overheatProtection;

  struct {
    uint8_t highTemp = 15;
    uint8_t lowTemp = 10;
  } freezeProtection;
};

struct DhwSettings {
  bool enabled = true;
  float target = DEFAULT_DHW_TARGET_TEMP;
  uint8_t minTemp = DEFAULT_DHW_MIN_TEMP;
  uint8_t maxTemp = DEFAULT_DHW_MAX_TEMP;
  uint8_t maxModulation = 100;

  struct {
    uint8_t highTemp = 95;
    uint8_t lowTemp = 90;
  } overheatProtection;
};

struct PidSettings {
  bool enabled = false;
  float p_factor = 2.0f;
  float i_factor = 0.002f;
  float d_factor = 0.0f;
  unsigned short dt = 300;
  short minTemp = 0;
  short maxTemp = DEFAULT_HEATING_MAX_TEMP;

  struct {
    bool enabled = true;
    float p_multiplier = 1.0f;
    float i_multiplier = 0.05f;
    float d_multiplier = 1.0f;
    float thresholdHigh = 0.5f;
    float thresholdLow = 1.0f;
  } deadband;
};

struct EquithermSettings {
  bool enabled = false;
  float slope = 0.7f;
  float exponent = 1.3f;
  float shift = 0.0f;
  float targetDiffFactor = 2.0f;
};

struct ExternalPumpSettings {
  bool use = false;
  uint8_t gpio = DEFAULT_EXT_PUMP_GPIO;
  bool invertState = false;
  unsigned short postCirculationTime = 600;
  unsigned int antiStuckInterval = 2592000;
  unsigned short antiStuckTime = 300;
};

struct CascadeControlSettings {
  struct {
    bool enabled = false;
    uint8_t gpio = GPIO_IS_NOT_CONFIGURED;
    bool invertState = false;
    unsigned short thresholdTime = 60;
  } input;

  struct {
    bool enabled = false;
    uint8_t gpio = GPIO_IS_NOT_CONFIGURED;
    bool invertState = false;
    unsigned short thresholdTime = 60;
    bool onFault = true;
    bool onLossConnection = true;
    bool onEnabledHeating = false;
  } output;
};

struct Settings {
  SystemSettings system;
  PortalSettings portal;
  OpenThermSettings opentherm;
  MqttSettings mqtt;
  EmergencySettings emergency;
  HeatingSettings heating;
  DhwSettings dhw;
  PidSettings pid;
  EquithermSettings equitherm;
  ExternalPumpSettings externalPump;
  CascadeControlSettings cascadeControl;

  char validationValue[8] = SETTINGS_VALID_VALUE;
};

struct Variables {
  struct {
    int8_t rssi = 0;
  } network;

  struct {
    bool state = false;
  } emergency;

  struct {
    bool state = false;
    unsigned long lastEnabledTime = 0;
  } externalPump;

  struct {
    bool input = false;
    bool output = false;
  } cascadeControl;

  struct {
    uint8_t memberId = 0;
    uint8_t flags = 0;
    uint8_t type = 0x01;
    uint8_t appVersion = 0x3F;
    float protocolVersion = 2.2f;

    struct {
      bool blocking = false;
      bool enabled = false;
      bool smartControl = false;
      bool softHeating = false;
      bool overheat = false;
      bool freezing = false;
      float setpointTemp = 0.0f;
      float targetTemp = 0.0f;
      float currentTemp = 0.0f;
      float returnTemp = 0.0f;
      float indoorTemp = 0.0f;
      float outdoorTemp = 0.0f;
      float minTemp = 0.0f;
      float maxTemp = 0.0f;
    } heating;

    struct {
      bool enabled = false;
      bool overheat = false;
      float targetTemp = 0.0f;
      float currentTemp = 0.0f;
      float returnTemp = 0.0f;
      uint8_t minTemp = 0;
      uint8_t maxTemp = 0;
    } dhw;

    struct {
      bool enabled = false;
      float targetTemp = 0.0f;
    } ch2;
  } master;

  struct {
    uint8_t memberId = 0;
    uint8_t flags = 0;
    uint8_t type = 0;
    uint8_t appVersion = 0;
    float protocolVersion = 0.0f;

    bool connected = false;
    bool flame = false;
    float pressure = 0.0f;
    float heatExchangerTemp = 0.0f;

    struct {
      bool active = false;
      uint8_t setpoint = 0;
    } cooling;

    struct {
      bool active = false;
      uint8_t code = 0;
    } fault;

    struct {
      bool active = false;
      uint16_t code = 0;
    } diag;

    struct {
      uint8_t current = 0;
      uint8_t min = 0;
      uint8_t max = 100;
    } modulation;

    struct {
      float current = 0.0f;
      float min = 0.0f;
      float max = 0.0f;
    } power;

    struct {
      float temp = 0.0f;
      uint16_t co2 = 0;
      uint16_t fanSpeed = 0;
    } exhaust;

    struct {
      float storage = 0.0f;
      float collector = 0.0f;
    } solar;

    struct {
      uint8_t setpoint = 0;
      uint8_t current = 0;
      uint16_t supply = 0;
    } fanSpeed;

    struct {
      uint16_t burnerStarts = 0;
      uint16_t dhwBurnerStarts = 0;
      uint16_t heatingPumpStarts = 0;
      uint16_t dhwPumpStarts = 0;
      uint16_t coolingHours = 0;
      uint16_t burnerHours = 0;
      uint16_t dhwBurnerHours = 0;
      uint16_t heatingPumpHours = 0;
      uint16_t dhwPumpHours = 0;
      uint32_t heatingBurnerStartAt = 0;
      uint32_t dhwBurnerStartAt = 0;
    } stats;

    struct {
      bool active = false;
      bool enabled = false;
      float targetTemp = 0.0f;
      float roomTargetTemp = 0.0f;
      float currentTemp = 0.0f;
      float returnTemp = 0.0f;
      float indoorTemp = 0.0f;
      float outdoorTemp = 0.0f;
      uint8_t minTemp = DEFAULT_HEATING_MIN_TEMP;
      uint8_t maxTemp = DEFAULT_HEATING_MAX_TEMP;
    } heating;

    struct {
      bool active = false;
      bool enabled = false;
      float targetTemp = 0.0f;
      float currentTemp = 0.0f;
      float currentTemp2 = 0.0f;
      float returnTemp = 0.0f;
      float flowRate = 0.0f;
      uint8_t minTemp = DEFAULT_DHW_MIN_TEMP;
      uint8_t maxTemp = DEFAULT_DHW_MAX_TEMP;
    } dhw;

    struct {
      bool active = false;
      bool enabled = false;
      float targetTemp = 0.0f;
      float roomTargetTemp = 0.0f;
      float currentTemp = 0.0f;
      float indoorTemp = 0.0f;
    } ch2;
  } slave;

  struct {
    bool resetFault = false;
    bool resetDiagnostic = false;
  } actions;
};
