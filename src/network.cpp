#define LOG_LOCAL_LEVEL ESP_LOG_VERBOSE

#include <app.h>

#include <DNSServer.h>
#include <ESPmDNS.h>
#include <ESPAsyncWebServer.h>
#if USE_ETHERNET
  #include <ETH.h>
  #include <driver/spi_common.h>
#endif
#if USE_ETHERNET || CONFIG_LWIP_IPV6
  #include <esp_netif.h>
#endif
#include <Network.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <freertos/queue.h>
#include <atomic>
#include <cstdlib>
#include <vector>

// Requests and state shared with other workers.
static std::atomic<bool> reconnectRequested{false};
static std::atomic<bool> staStarted{false};
static std::atomic<bool> apStarted{false};
static std::atomic<NetworkState> staState{NetworkState::NETWORK_DISABLED};
static std::atomic<NetworkState> apState{NetworkState::NETWORK_DISABLED};
#if USE_ETHERNET
static std::atomic<bool> ethStarted{false};
static eth_phy_type_t ethType = ETH_PHY_MAX;
static std::atomic<NetworkState> ethState{NetworkState::NETWORK_DISABLED};
#endif

// Subscriptions are fixed before the worker starts.
static std::vector<NetworkEventCallback> networkCallbacks;
static std::vector<NetworkStateCallback> stateCallbacks;

// Framework callbacks only copy events. Driver and service operations stay in this worker.
struct PendingNetworkEvent {
  NetworkEvent event;
  uint16_t reason; // Wi-Fi disconnect reason.
  esp_ip_addr_t ip;
};

static constexpr size_t NETWORK_EVENT_QUEUE_LENGTH = 32;
static StaticQueue_t networkEventQueueStorage;
static uint8_t networkEventBuffer[NETWORK_EVENT_QUEUE_LENGTH * sizeof(PendingNetworkEvent)];
static QueueHandle_t networkEventQueue = nullptr;
static std::atomic<bool> networkEventsOverflowed{false};
static std::atomic<bool> networkRecoveryRequested{false};

// Station state and timers; only the system worker accesses these values.
static unsigned long lastConnectionAttempt = 0;
static unsigned long connectedTime = 0;
static unsigned long disconnectedTime = 0;
static unsigned long lastUplinkCheck = 0;
static uint32_t connectedIp = 0;
static uint8_t disconnectReason = 0;
static bool staAssociated = false;
static bool connectionPending = false;
static bool ntpStarted = false;

// Fallback access point
static unsigned long lastApAttempt = 0;
static uint32_t apIp = 0;
static uint8_t apClients = 0;

// Full driver recovery
static unsigned long lastNetworkRecoveryAttempt = 0;
static bool recoveryPending = false;

// DNS is asynchronous in the current framework; it needs no polling task.
static bool webServerReady = false;
static DNSServer dnsServer;
static bool dnsStarted = false;
static bool mdnsStarted = false;
static unsigned long lastDnsAttempt = 0;
static unsigned long lastMdnsAttempt = 0;
static char mdnsHostname[sizeof(networkSettings.hostname)] = {};
static void stopMdns();

// Event subscriptions
void onNetworkEvent(NetworkEventCallback callback) {
  if (!callback) {
    return;
  }

  for (auto registered : networkCallbacks) {
    if (registered == callback) {
      return;
    }
  }

  networkCallbacks.push_back(callback);
}

void onNetworkStateChange(NetworkStateCallback callback) {
  if (callback) {
    stateCallbacks.push_back(std::move(callback));
  }
}

// Published interface state
NetworkState getNetworkState(NetworkMode mode) {
  if (mode == NetworkMode::STA) {
    return staState.load();
  }

  if (mode == NetworkMode::AP) {
    return apState.load();
  }

  #if USE_ETHERNET
  if (mode == NetworkMode::ETH) {
    return ethState.load();
  }
  #endif

  return NetworkState::NETWORK_DISABLED;
}

bool isNetworkConnected() {
  return getNetworkState(NetworkMode::STA) == NetworkState::NETWORK_CONNECTED ||
         getNetworkState(NetworkMode::ETH) == NetworkState::NETWORK_CONNECTED;
}

NetworkMode getNetworkMode() {
  if (getNetworkState(NetworkMode::STA) == NetworkState::NETWORK_CONNECTED) {
    return NetworkMode::STA;
  }

  if (getNetworkState(NetworkMode::ETH) == NetworkState::NETWORK_CONNECTED) {
    return NetworkMode::ETH;
  }

  return apStarted.load() ? NetworkMode::AP : NetworkMode::NONE;
}

const char* getNetworkConnectionType() {
  switch (getNetworkMode()) {
    case NetworkMode::ETH:
      return S_ETHERNET;
    case NetworkMode::STA:
      return "wifi";
    case NetworkMode::AP:
      return "wifi-ap";
    default:
      return "none";
  }
}

static NetworkInterface& getNetworkInterface() {
  const NetworkMode mode = getNetworkMode();

  #if USE_ETHERNET
  if (mode == NetworkMode::ETH) {
    return ETH;
  }
  #endif

  if (mode == NetworkMode::AP) {
    return WiFi.AP;
  }

  return WiFi.STA;
}

IPAddress getNetworkIp() {
  return getNetworkInterface().localIP();
}

#if CONFIG_LWIP_IPV6
NetworkIPv6Addresses getNetworkIPv6Addresses(NetworkMode mode) {
  NetworkIPv6Addresses addresses;
  if (mode != NetworkMode::STA && mode != NetworkMode::ETH) {
    return addresses;
  }

  struct ReadContext {
    const char* ifKey;
    NetworkIPv6Addresses& addresses;
  } context{mode == NetworkMode::STA ? "WIFI_STA_DEF" : "ETH_DEF", addresses};

  // Serialize the lookup and address read with interface teardown.
  esp_netif_tcpip_exec([](void* data) -> esp_err_t {
    auto& context = *static_cast<ReadContext*>(data);
    auto* netif = esp_netif_get_handle_from_ifkey(context.ifKey);
    esp_ip6_addr_t preferred[CONFIG_LWIP_IPV6_NUM_ADDRESSES];
    const int count = esp_netif_get_all_preferred_ip6(netif, preferred);

    // Keep the first preferred address of each type when several prefixes are advertised.
    for (int i = count - 1; i >= 0; --i) {
      const auto& address = preferred[i];
      const IPAddress ip(IPv6, reinterpret_cast<const uint8_t*>(address.addr), address.zone);
      switch (esp_netif_ip6_get_addr_type(&address)) {
        case ESP_IP6_ADDR_IS_UNIQUE_LOCAL:
          context.addresses.uniqueLocal = ip;
          break;
        case ESP_IP6_ADDR_IS_GLOBAL:
          context.addresses.global = ip;
          break;
        case ESP_IP6_ADDR_IS_LINK_LOCAL:
          context.addresses.linkLocal = ip;
          break;
        default:
          break;
      }
    }
    return ESP_OK;
  }, &context);

  return addresses;
}

static bool hasUplinkIPv6(NetworkMode mode) {
  const auto addresses = getNetworkIPv6Addresses(mode);
  const IPAddress empty(IPv6);
  return addresses.uniqueLocal != empty || addresses.global != empty;
}

IPAddress getNetworkIPv6(esp_ip6_addr_type_t type) {
  const auto addresses = getNetworkIPv6Addresses(getNetworkMode());
  const IPAddress empty(IPv6);
  switch (type) {
    case ESP_IP6_ADDR_IS_UNKNOWN:
      if (addresses.uniqueLocal != empty) {
        return addresses.uniqueLocal;
      }
      return addresses.global != empty ? addresses.global : addresses.linkLocal;
    case ESP_IP6_ADDR_IS_UNIQUE_LOCAL:
      return addresses.uniqueLocal;
    case ESP_IP6_ADDR_IS_GLOBAL:
      return addresses.global;
    case ESP_IP6_ADDR_IS_LINK_LOCAL:
      return addresses.linkLocal;
    default:
      return empty;
  }
}
#endif

IPAddress getNetworkSubnet() {
  return getNetworkInterface().subnetMask();
}

IPAddress getNetworkGateway() {
  return getNetworkInterface().gatewayIP();
}

IPAddress getNetworkDns() {
  return getNetworkInterface().dnsIP();
}

String getNetworkMac() {
  return getNetworkInterface().macAddress();
}

bool isEthernetConfigValid(const NetworkSettings& src) {
  #if USE_ETHERNET
    #if CONFIG_ETH_USE_SPI_ETHERNET && CONFIG_ETH_SPI_ETHERNET_W5500
      if (src.ethernet.type == EthernetType::W5500) {
        const auto& config = src.ethernet.w5500;

        return GPIO_IS_VALID_OUTPUT(config.clk) &&
              GPIO_IS_VALID_OUTPUT(config.mosi) &&
              GPIO_IS_VALID_INPUT(config.miso) &&
              GPIO_IS_VALID_OUTPUT(config.cs) &&
              (config.irq == GPIO_IS_NOT_CONFIGURED || GPIO_IS_VALID_INPUT(config.irq)) &&
              (config.rst == GPIO_IS_NOT_CONFIGURED || GPIO_IS_VALID_OUTPUT(config.rst));
      }
    #endif

    #if CONFIG_ETH_USE_ESP32_EMAC && CONFIG_IDF_TARGET_ESP32
      if (src.ethernet.type == EthernetType::LAN8720) {
        const auto& config = src.ethernet.lan8720;
        static const uint8_t clockGpios[] = {0, 0, 16, 17}; // eth_clock_mode_t order

        if (config.phyAddr > 31 || config.clockMode >= sizeof(clockGpios)) {
          return false;
        }

        const auto clockGpio = clockGpios[config.clockMode];
        const auto isControlGpio = [clockGpio](uint8_t gpio) {
          // The ESP32 reserves the RMII data lines and the selected reference clock.
          return GPIO_IS_VALID_OUTPUT(gpio) && gpio != clockGpio &&
                 gpio != ETH_RMII_TX_EN && gpio != ETH_RMII_TX0 && gpio != ETH_RMII_TX1 &&
                 gpio != ETH_RMII_CRS_DV && gpio != ETH_RMII_RX0 && gpio != ETH_RMII_RX1_EN;
        };

        return isControlGpio(config.mdc) && isControlGpio(config.mdio) &&
               (config.power == GPIO_IS_NOT_CONFIGURED || isControlGpio(config.power)) &&
               config.mdc != config.mdio && config.power != config.mdc && config.power != config.mdio;
      }
    #endif
  #else
    (void)src;
  #endif

  return false;
}

bool isNetworkInterfaceStarted(NetworkMode mode) {
  if (mode == NetworkMode::STA) {
    return staStarted.load();
  }

  #if USE_ETHERNET
  if (mode == NetworkMode::ETH) {
    return ethStarted.load();
  }
  #endif

  if (mode == NetworkMode::AP) {
    return apStarted.load();
  }

  return false;
}

// Requests from other tasks; driver operations run in the system worker.
void reconnectNetwork() {
  reconnectRequested.store(true);
}

// State transitions and notifications
static void notifyNetworkEvent(NetworkEvent event) {
  for (auto callback : networkCallbacks) {
    callback(event);
  }
}

static void setNetworkState(NetworkMode mode, NetworkState next) {
  auto* state = mode == NetworkMode::STA ? &staState : &apState;
  #if USE_ETHERNET
  if (mode == NetworkMode::ETH) {
    state = &ethState;
  }
  #endif

  const NetworkState previous = state->load();
  if (previous == next) {
    return;
  }

  const bool uplink = mode == NetworkMode::STA || mode == NetworkMode::ETH;
  if (uplink) {
    if (previous == NetworkState::NETWORK_CONNECTED) {
      disconnectedTime = millis();
      connectedIp = 0;
      vars.network.rssi = 0;
      ntpStarted = false;
      Sensors::setConnectionStatusByType(Sensors::Type::MANUAL, false, false);
    }

    if (next == NetworkState::NETWORK_CONNECTED) {
      connectedTime = millis();
      lastUplinkCheck = connectedTime;
      vars.network.rssi = mode == NetworkMode::STA ? WiFi.STA.RSSI() : 0;
    }
  }

  // Publish before callbacks so getters and JSON already reflect the new state.
  state->store(next);
  for (auto& callback : stateCallbacks) {
    callback(mode, previous, next);
  }

  if (uplink) {
    if (next == NetworkState::NETWORK_CONNECTED) {
      notifyNetworkEvent(NetworkEvent::CONNECTED);

    } else if (previous == NetworkState::NETWORK_CONNECTED) {
      notifyNetworkEvent(NetworkEvent::DISCONNECTED);
    }
  }
}

// Framework events
static void queueNetworkEvent(const PendingNetworkEvent& pending) {
  // Never wait here: this worker can be waiting for the framework inside STA/AP.begin().
  if (xQueueSend(networkEventQueue, &pending, 0) != pdTRUE) {
    networkEventsOverflowed.store(true);
  }
}

static void queueNetworkEvent(NetworkEvent event, const esp_ip4_addr_t& ipv4 = {}, uint16_t reason = 0) {
  const esp_ip_addr_t ip{.u_addr = {.ip4 = ipv4}, .type = ESP_IPADDR_TYPE_V4};
  queueNetworkEvent({event, reason, ip});
}

#if CONFIG_LWIP_IPV6
static void queueNetworkEvent(NetworkEvent event, const esp_ip6_addr_t& ipv6) {
  const esp_ip_addr_t ip{.u_addr = {.ip6 = ipv6}, .type = ESP_IPADDR_TYPE_V6};
  queueNetworkEvent({event, 0, ip});
}
#endif

static void handleNetworkEvent(arduino_event_id_t event, arduino_event_info_t info) {
  // This callback runs in the Arduino event task; only copy the event data here.
  switch (event) {
    // Station
    case ARDUINO_EVENT_WIFI_STA_START:
      queueNetworkEvent(NetworkEvent::STA_STARTED);
      break;
    case ARDUINO_EVENT_WIFI_STA_STOP:
      queueNetworkEvent(NetworkEvent::STA_STOPPED);
      break;
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
      queueNetworkEvent(NetworkEvent::STA_CONNECTED);
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      queueNetworkEvent(NetworkEvent::STA_DISCONNECTED, {}, info.wifi_sta_disconnected.reason);
      break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      queueNetworkEvent(NetworkEvent::STA_GOT_IP, info.got_ip.ip_info.ip);
      break;
    case ARDUINO_EVENT_WIFI_STA_LOST_IP:
      queueNetworkEvent(NetworkEvent::STA_LOST_IP);
      break;
    #if CONFIG_LWIP_IPV6
    case ARDUINO_EVENT_WIFI_STA_GOT_IP6:
      queueNetworkEvent(NetworkEvent::STA_GOT_IP6, info.got_ip6.ip6_info.ip);
      break;
    #endif

    // Access point
    case ARDUINO_EVENT_WIFI_AP_START:
      queueNetworkEvent(NetworkEvent::AP_STARTED, esp_ip4_addr_t{WiFi.AP.localIP()});
      break;
    case ARDUINO_EVENT_WIFI_AP_STOP:
      queueNetworkEvent(NetworkEvent::AP_STOPPED);
      break;
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
      queueNetworkEvent(NetworkEvent::AP_CLIENT_CONNECTED);
      break;
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
      queueNetworkEvent(NetworkEvent::AP_CLIENT_DISCONNECTED, {}, info.wifi_ap_stadisconnected.reason);
      break;
    case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED:
      queueNetworkEvent(NetworkEvent::AP_CLIENT_GOT_IP);
      break;
    #if CONFIG_LWIP_IPV6
    case ARDUINO_EVENT_WIFI_AP_GOT_IP6:
      queueNetworkEvent(NetworkEvent::AP_GOT_IP6);
      break;
    #endif

    #if USE_ETHERNET
    case ARDUINO_EVENT_ETH_START:
      queueNetworkEvent(NetworkEvent::ETH_STARTED);
      break;
    case ARDUINO_EVENT_ETH_STOP:
      queueNetworkEvent(NetworkEvent::ETH_STOPPED);
      break;
    case ARDUINO_EVENT_ETH_CONNECTED:
      queueNetworkEvent(NetworkEvent::ETH_CONNECTED);
      break;
    case ARDUINO_EVENT_ETH_DISCONNECTED:
      queueNetworkEvent(NetworkEvent::ETH_DISCONNECTED);
      break;
    case ARDUINO_EVENT_ETH_GOT_IP:
      queueNetworkEvent(NetworkEvent::ETH_GOT_IP, info.got_ip.ip_info.ip);
      break;
    case ARDUINO_EVENT_ETH_LOST_IP:
      queueNetworkEvent(NetworkEvent::ETH_LOST_IP);
      break;
    #if CONFIG_LWIP_IPV6
    case ARDUINO_EVENT_ETH_GOT_IP6:
      queueNetworkEvent(NetworkEvent::ETH_GOT_IP6, info.got_ip6.ip6_info.ip);
      break;
    #endif
    #endif

    default:
      break;
  }
}

static void postInterfaceStopped(arduino_event_id_t type) {
  // Interface teardown can remove native STOP handlers. Keep our notification ordered
  // after already queued framework START/GOT_IP events and before the next start.
  arduino_event_t event{};
  event.event_id = type;
  if (!Network.postEvent(&event)) {
    ESP_LOGE(L_NETWORK, "Failed post interface stop, reset network requested");
    networkRecoveryRequested.store(true);
  }
}

// WiFi interfaces
static bool shouldEnableWifiRadio() {
  return networkSettings.type == NetworkMode::STA;
}

static void fallbackToWifi() {
  ESP_LOGW(L_NETWORK, "Ethernet unavailable, switching to WiFi");
  networkSettings.type = NetworkMode::STA;
}

static void configureWifiRadio() {
  // Apply the existing channel policy after the WiFi driver has started.
  // JP allows channel 14
  const wifi_country_t country = {
    "JP",
    1,
    14,
    CONFIG_ESP_PHY_MAX_WIFI_TX_POWER,
    WIFI_COUNTRY_POLICY_MANUAL
  };

  esp_wifi_set_country(&country);

  constexpr auto txPower = static_cast<wifi_power_t>(CONFIG_ESP_PHY_MAX_WIFI_TX_POWER * 4);
  WiFi.setTxPower(txPower);
  WiFi.setSleep(WIFI_PS_NONE);
}

static void stopAccessPoint() {
  stopMdns();
  if (!WiFi.AP.end()) {
    ESP_LOGE(L_NETWORK, "Failed stop AP, reset WiFi requested");
    networkRecoveryRequested.store(true);
    return;
  }

  postInterfaceStopped(ARDUINO_EVENT_WIFI_AP_STOP);
}

static void startAccessPoint() {
  if (!shouldEnableWifiRadio()) {
    return;
  }

  lastApAttempt = millis();
  setNetworkState(NetworkMode::AP, NetworkState::AP_STARTING);

  // Keep STA available for scans and retries while the fallback AP is running.
  WiFi.STA.begin();
  if (!WiFi.AP.begin()) {
    // begin() can enable AP but time out before its STARTED event arrives.
    stopAccessPoint();
    setNetworkState(NetworkMode::AP, NetworkState::NETWORK_DISABLED);
    ESP_LOGE(L_NETWORK, "Failed start AP");
    return;
  }

  configureWifiRadio();
  WiFi.AP.setHostname(networkSettings.hostname);

  const bool apCreated = WiFi.AP.create(
    networkSettings.wifi.ap.ssid,
    networkSettings.wifi.ap.password[0] ? networkSettings.wifi.ap.password : nullptr,
    networkSettings.wifi.ap.channel
  );
  if (!apCreated) {
    stopAccessPoint();
    setNetworkState(NetworkMode::AP, NetworkState::NETWORK_DISABLED);
    ESP_LOGE(L_NETWORK, "Failed configure AP");
    return;
  }

  WiFi.scanNetworks(true, true, true);
}

static bool resetWifi() {
  const bool restoreAp = WiFi.AP.started();
  connectionPending = false;
  stopMdns();

  // A failed driver reset must also respect the retry cooldown.
  lastConnectionAttempt = millis();
  if (!WiFi.mode(WIFI_OFF)) {
    ESP_LOGE(L_NETWORK, "Failed reset WiFi");
    return false;
  }

  postInterfaceStopped(ARDUINO_EVENT_WIFI_STA_STOP);
  if (restoreAp) {
    postInterfaceStopped(ARDUINO_EVENT_WIFI_AP_STOP);
  }

  lastConnectionAttempt = 0;
  if (restoreAp && shouldEnableWifiRadio()) {
    startAccessPoint();
  }

  return true;
}

static bool stopStation() {
  const bool wasStarted = WiFi.STA.started();
  // mDNS keeps netif pointers; release them before the driver destroys STA.
  stopMdns();
  if (!WiFi.STA.end()) {
    ESP_LOGW(L_NETWORK, "Failed stop STA, reset WiFi requested");
    return false;
  }

  if (wasStarted) {
    postInterfaceStopped(ARDUINO_EVENT_WIFI_STA_STOP);
  }

  lastConnectionAttempt = 0;
  connectionPending = false;
  return true;
}

static bool startNetworkConnection() {
  if (!shouldEnableWifiRadio()) {
    return false;
  }

  if (!WiFi.STA.begin()) {
    return false;
  }

  // Cancel an unfinished attempt without destroying the netif used by mDNS.
  const esp_err_t result = esp_wifi_disconnect();
  if (result != ESP_OK && result != ESP_ERR_WIFI_NOT_CONNECT) {
    ESP_LOGW(L_NETWORK, "Failed cancel STA connection: %s", esp_err_to_name(result));
    return false;
  }

  configureWifiRadio();
  #if CONFIG_LWIP_IPV6
  WiFi.STA.enableIPv6();
  #endif
  WiFi.STA.setAutoReconnect(false);
  WiFi.STA.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.STA.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);

  if (!WiFi.STA.setHostname(networkSettings.hostname)) {
    ESP_LOGE(L_NETWORK, "Set hostname '%s': fail", networkSettings.hostname);
  }

  if (networkSettings.staticConfig.dhcp) {
    if (!WiFi.STA.config()) {
      return false;
    }

  } else {
    IPAddress ip, gateway, subnet, dns;
    ip.fromString(networkSettings.staticConfig.ip);
    gateway.fromString(networkSettings.staticConfig.gateway);
    subnet.fromString(networkSettings.staticConfig.subnet);
    dns.fromString(networkSettings.staticConfig.dns);

    if (!WiFi.STA.config(ip, gateway, subnet, dns)) {
      return false;
    }
  }

  setNetworkState(
    NetworkMode::STA,
    connectedTime ? NetworkState::NETWORK_RECONNECTING : NetworkState::NETWORK_CONNECTING
  );

  return WiFi.STA.connect(
    networkSettings.wifi.sta.ssid,
    networkSettings.wifi.sta.password[0] ? networkSettings.wifi.sta.password : nullptr,
    networkSettings.wifi.sta.channel
  );
}

// Ethernet driver
#if USE_ETHERNET
static bool stopEthernet() {
  stopMdns();
  ethStarted.store(false);
  setNetworkState(NetworkMode::ETH, NetworkState::NETWORK_DISABLED);
  ETH.end();

  // end() can return before releasing a partially initialized driver.
  if (ETH.handle() != nullptr || ETH.netif() != nullptr) {
    if (ETH.netif() != nullptr) {
      ETH.setRoutePrio(0);
      esp_netif_action_stop(ETH.netif(), ETH_EVENT, ETHERNET_EVENT_STOP, nullptr);
    }
    ESP_LOGE(L_NETWORK, "Failed release Ethernet driver");
    return false;
  }

  #if CONFIG_ETH_USE_SPI_ETHERNET && CONFIG_ETH_SPI_ETHERNET_W5500
  // SPI bus free
  if (ethType == ETH_PHY_W5500) {
    const esp_err_t result = spi_bus_free(SPI2_HOST);
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
      ESP_LOGE(L_NETWORK, "Failed release Ethernet SPI bus: %s", esp_err_to_name(result));
      return false;
    }
  }
  #endif

  ethType = ETH_PHY_MAX;
  postInterfaceStopped(ARDUINO_EVENT_ETH_STOP);
  return true;
}

static bool configureEthernet() {
  ETH.setHostname(networkSettings.hostname);
  if (networkSettings.staticConfig.dhcp) {
    return ETH.config();
  }

  IPAddress ip, gateway, subnet, dns;
  ip.fromString(networkSettings.staticConfig.ip);
  gateway.fromString(networkSettings.staticConfig.gateway);
  subnet.fromString(networkSettings.staticConfig.subnet);
  dns.fromString(networkSettings.staticConfig.dns);
  return ETH.config(ip, gateway, subnet, dns);
}

static bool startEthernet() {
  // A previous begin() can leave driver resources allocated.
  if (ethType != ETH_PHY_MAX || ETH.handle() != nullptr || ETH.netif() != nullptr) {
    // Release them before starting the next driver.
    if (!stopEthernet()) {
      return false;
    }
  }

  #if CONFIG_LWIP_IPV6
  ETH.enableIPv6();
  #endif

  bool initialized = false;
  const auto type = networkSettings.ethernet.type;
  #if CONFIG_ETH_USE_SPI_ETHERNET && CONFIG_ETH_SPI_ETHERNET_W5500
  if (type == EthernetType::W5500) {
    const auto& config = networkSettings.ethernet.w5500;
    ESP_LOGI(L_NETWORK, "Initializing W5500 driver...");

    ethType = ETH_PHY_W5500;
    initialized = ETH.begin(
      ETH_PHY_W5500, 1, config.cs,
      config.irq == GPIO_IS_NOT_CONFIGURED ? -1 : config.irq,
      config.rst == GPIO_IS_NOT_CONFIGURED ? -1 : config.rst,
      SPI2_HOST, config.clk, config.miso, config.mosi, 12
    );
  }
  #endif

  #if CONFIG_ETH_USE_ESP32_EMAC && CONFIG_IDF_TARGET_ESP32
  if (type == EthernetType::LAN8720) {
    const auto& config = networkSettings.ethernet.lan8720;
    ESP_LOGI(L_NETWORK, "Initializing LAN8720 driver...");

    ethType = ETH_PHY_LAN8720;
    initialized = ETH.begin(
      ETH_PHY_LAN8720, config.phyAddr, config.mdc, config.mdio,
      config.power == GPIO_IS_NOT_CONFIGURED ? -1 : config.power,
      static_cast<eth_clock_mode_t>(config.clockMode)
    );
  }
  #endif

  if (!initialized) {
    ESP_LOGE(L_NETWORK, "Ethernet initialization failed!");
    stopEthernet();
    return false;
  }

  ethStarted.store(true);
  setNetworkState(NetworkMode::ETH, NetworkState::NETWORK_CONNECTING);
  return true;
}

#endif

// Station connection and recovery timeouts
static void updateConnection() {
  if (!networkSettings.wifi.sta.ssid[0]) {
    return;
  }

  // Let the portal scan finish before starting another connection or recovery.
  if (WiFi.scanComplete() == WIFI_SCAN_RUNNING) {
    return;
  }

  if (connectionPending) {
    if (millis() - lastConnectionAttempt < 10000) {
      return;
    }

    connectionPending = false;
    lastConnectionAttempt = millis();
    setNetworkState(NetworkMode::STA, NetworkState::NETWORK_TIMEOUT);

    ESP_LOGD(
      L_NETWORK,
      "Connection attempt timed out. Status: %d",
      WiFi.STA.status()
    );
  }

  // Associated without IP: allow DHCP to recover before resetting the whole driver.
  if (staAssociated) {
    if (millis() - lastConnectionAttempt > 90000) {
      ESP_LOGW(L_NETWORK, "Connection timeout, reset WiFi...");
      resetWifi();
    }

    return;
  }

  if (!lastConnectionAttempt || millis() - lastConnectionAttempt > 15000) {
    ESP_LOGI(L_NETWORK, "Try connect...");

    connectionPending = startNetworkConnection();
    lastConnectionAttempt = millis();

    if (!connectionPending) {
      setNetworkState(NetworkMode::STA, NetworkState::NETWORK_TIMEOUT);
      ESP_LOGW(L_NETWORK, "Failed start connection");
    }
  }
}

// Fallback access point
static void updateAccessPoint() {
  if (isNetworkConnected()) {
    if (apStarted.load() && millis() - connectedTime > 15000 && !apClients) {
      ESP_LOGI(L_NETWORK, "Stop AP because STA connected");
      stopAccessPoint();
    }

    return;
  }

  if (!apStarted.load() && (!networkSettings.wifi.sta.ssid[0] || millis() - disconnectedTime > 185000)) {
    if (!lastApAttempt || millis() - lastApAttempt > 15000) {
      ESP_LOGI(L_NETWORK, "Start fallback AP");
      startAccessPoint();
    }
  }
}

// Captive DNS and mDNS
static void stopCaptiveDns(bool complete = false) {
  if (!dnsStarted) {
    return;
  }

  dnsServer.stop();
  dnsStarted = false;
  lastDnsAttempt = 0;

  if (complete) {
    setNetworkState(NetworkMode::AP, NetworkState::PORTAL_COMPLETE);
  }

  setNetworkState(
    NetworkMode::AP,
    apStarted.load() ? NetworkState::AP_STARTED : NetworkState::NETWORK_DISABLED
  );
  notifyNetworkEvent(NetworkEvent::PORTAL_STOPPED);
  ESP_LOGD(L_PORTAL_DNSSERVER, "Stopped");
}

static void stopMdns() {
  if (mdnsStarted) {
    MDNS.end();
    mdnsStarted = false;
    lastMdnsAttempt = 0;
    notifyNetworkEvent(NetworkEvent::MDNS_STOPPED);
    ESP_LOGD(L_PORTAL_WEBSERVER, "mDNS disabled");
  }
}

static void updateNetworkServices() {
  // Serve captive DNS only while HTTP is ready and no upstream connection exists.
  const bool captive = webServerReady && apStarted.load() && apIp && !isNetworkConnected();

  if (!captive) {
    stopCaptiveDns(isNetworkConnected());

  } else if (!dnsStarted && (!lastDnsAttempt || millis() - lastDnsAttempt >= 5000)) {
    lastDnsAttempt = millis();
    setNetworkState(NetworkMode::AP, NetworkState::PORTAL_STARTING);

    if (dnsServer.start(53, "*", IPAddress(apIp))) {
      dnsStarted = true;
      setNetworkState(NetworkMode::AP, NetworkState::PORTAL_STARTED);
      notifyNetworkEvent(NetworkEvent::PORTAL_STARTED);
      ESP_LOGD(L_PORTAL_DNSSERVER, "Started: AP up");

    } else {
      dnsServer.stop();
      setNetworkState(NetworkMode::AP, NetworkState::AP_STARTED);
      ESP_LOGE(L_PORTAL_DNSSERVER, "Failed start DNS");
    }
  }

  // mDNS tracks native interface/IP events without restarting the responder.
  const bool enableMdns = webServerReady && settings.portal.mdns;

  if (!enableMdns) {
    stopMdns();

  } else {
    if (mdnsStarted && strcmp(mdnsHostname, networkSettings.hostname) != 0) {
      stopMdns();
      lastMdnsAttempt = 0;
    }

    if (!mdnsStarted && (!lastMdnsAttempt || millis() - lastMdnsAttempt >= 5000)) {
      lastMdnsAttempt = millis();
      bool started = MDNS.begin(networkSettings.hostname);

      if (started) {
        started = MDNS.addService("http", "tcp", 80);
      }

      if (started) {
        strcpy(mdnsHostname, networkSettings.hostname);
        mdnsStarted = true;
        notifyNetworkEvent(NetworkEvent::MDNS_STARTED);
        ESP_LOGD(L_PORTAL_WEBSERVER, "mDNS enabled and service added");

      } else {
        MDNS.end();
        ESP_LOGE(L_PORTAL_WEBSERVER, "Failed start mDNS");
      }
    }
  }
}

// Event processing and recovery
static void processNetworkEvent(const PendingNetworkEvent& pending) {
  switch (pending.event) {
    // Station
    case NetworkEvent::STA_STARTED:
      if (!shouldEnableWifiRadio()) {
        return;
      }

      // Repeated START must not invalidate an active connection.
      if (staStarted.exchange(true)) {
        break;
      }

      if (connectionPending) {
        setNetworkState(
          NetworkMode::STA,
          connectedTime ? NetworkState::NETWORK_RECONNECTING : NetworkState::NETWORK_CONNECTING
        );

      } else {
        setNetworkState(NetworkMode::STA, NetworkState::NETWORK_ENABLED);
      }
      break;

    case NetworkEvent::STA_STOPPED: {
      const bool started = staStarted.exchange(false);
      staAssociated = false;
      disconnectReason = 0;
      setNetworkState(NetworkMode::STA, NetworkState::NETWORK_DISABLED);
      if (!started) {
        return;
      }
      break;
    }

    case NetworkEvent::STA_CONNECTED:
      if (!shouldEnableWifiRadio()) {
        return;
      }

      // Association alone does not confirm a usable IP address.
      staAssociated = true;
      break;

    case NetworkEvent::STA_GOT_IP: {
      const auto ipv4 = pending.ip.u_addr.ip4.addr;
      if (!shouldEnableWifiRadio() || !ipv4) {
        return;
      }

      // GOT_IP confirms both DHCP and configured static IPv4 after association.
      // IP changes invalidate the previous client session, including A -> B -> A.
      if (connectedIp && connectedIp != ipv4) {
        disconnectReason = 0;
        setNetworkState(NetworkMode::STA, NetworkState::NETWORK_DISCONNECTED);
      }

      staAssociated = true;
      connectedIp = ipv4;
      setNetworkState(NetworkMode::STA, NetworkState::NETWORK_CONNECTED);
      break;
    }

    case NetworkEvent::STA_DISCONNECTED:
      staAssociated = false;
      disconnectReason = pending.reason;
      setNetworkState(NetworkMode::STA, NetworkState::NETWORK_DISCONNECTED);
      break;

    case NetworkEvent::STA_LOST_IP:
      // Keep association so the DHCP recovery timeout remains active.
      disconnectReason = 0;
      #if CONFIG_LWIP_IPV6
      if (shouldEnableWifiRadio() && staAssociated && hasUplinkIPv6(NetworkMode::STA)) {
        connectedIp = 0;
        break;
      }
      #endif
      setNetworkState(NetworkMode::STA, NetworkState::NETWORK_DISCONNECTED);
      break;

    #if CONFIG_LWIP_IPV6
    case NetworkEvent::STA_GOT_IP6:
    #if USE_ETHERNET
    case NetworkEvent::ETH_GOT_IP6:
    #endif
    {
      const auto mode = pending.event == NetworkEvent::STA_GOT_IP6 ? NetworkMode::STA : NetworkMode::ETH;
      const auto type = esp_netif_ip6_get_addr_type(&pending.ip.u_addr.ip6);
      if (mode == networkSettings.type && (type == ESP_IP6_ADDR_IS_UNIQUE_LOCAL || type == ESP_IP6_ADDR_IS_GLOBAL)
          && hasUplinkIPv6(mode)) {
        setNetworkState(mode, NetworkState::NETWORK_CONNECTED);
      }
      break;
    }
    #endif

    #if USE_ETHERNET
    case NetworkEvent::ETH_STARTED:
      if (!ethStarted.load() || networkSettings.type != NetworkMode::ETH) {
        return;
      }

      // Apply after native START so a preceding STOP cannot clear the static-IP state.
      if (!configureEthernet()) {
        ESP_LOGE(L_NETWORK, "Failed configure Ethernet IPv4");
        setNetworkState(NetworkMode::ETH, NetworkState::NETWORK_TIMEOUT);
        break;
      }

      if (getNetworkState(NetworkMode::ETH) == NetworkState::NETWORK_DISABLED) {
        setNetworkState(NetworkMode::ETH, NetworkState::NETWORK_ENABLED);
      }
      break;

    case NetworkEvent::ETH_STOPPED:
      setNetworkState(NetworkMode::ETH, NetworkState::NETWORK_DISABLED);
      break;

    case NetworkEvent::ETH_CONNECTED:
      if (!ethStarted.load() || networkSettings.type != NetworkMode::ETH) {
        return;
      }

      if (getNetworkState(NetworkMode::ETH) != NetworkState::NETWORK_CONNECTED) {
        setNetworkState(NetworkMode::ETH, NetworkState::NETWORK_CONNECTING);
      }
      break;

    case NetworkEvent::ETH_GOT_IP: {
      if (!ethStarted.load() || networkSettings.type != NetworkMode::ETH) {
        return;
      }

      const auto ipv4 = pending.ip.u_addr.ip4.addr;
      if (!ipv4 || !ETH.connected() || !ETH.hasIP()) {
        return;
      }

      if (connectedIp && connectedIp != ipv4) {
        setNetworkState(NetworkMode::ETH, NetworkState::NETWORK_DISCONNECTED);
      }

      connectedIp = ipv4;
      setNetworkState(NetworkMode::ETH, NetworkState::NETWORK_CONNECTED);
      break;
    }

    case NetworkEvent::ETH_LOST_IP:
      #if CONFIG_LWIP_IPV6
      if (ethStarted.load() && networkSettings.type == NetworkMode::ETH && hasUplinkIPv6(NetworkMode::ETH)) {
        connectedIp = 0;
        break;
      }
      #endif
      [[fallthrough]];
    case NetworkEvent::ETH_DISCONNECTED:
      setNetworkState(
        NetworkMode::ETH,
        ethStarted.load() ? NetworkState::NETWORK_DISCONNECTED : NetworkState::NETWORK_DISABLED
      );
      break;
    #endif

    // Access point
    case NetworkEvent::AP_STARTED:
      if (!shouldEnableWifiRadio()) {
        return;
      }

      // Preserve clients and captive portal state on a repeated START.
      if (apStarted.exchange(true)) {
        break;
      }

      apIp = pending.ip.u_addr.ip4.addr;
      apClients = 0;
      setNetworkState(NetworkMode::AP, NetworkState::AP_STARTED);
      break;

    case NetworkEvent::AP_STOPPED: {
      stopCaptiveDns();
      const bool started = apStarted.exchange(false);
      apIp = 0;
      apClients = 0;
      setNetworkState(NetworkMode::AP, NetworkState::NETWORK_DISABLED);
      if (!started) {
        return;
      }
      break;
    }

    case NetworkEvent::AP_CLIENT_CONNECTED:
      if (apClients < UINT8_MAX) {
        ++apClients;
      }
      ESP_LOGI(L_NETWORK, "AP client connected, clients: %hhu", apClients);
      break;

    case NetworkEvent::AP_CLIENT_DISCONNECTED:
      if (apClients) {
        --apClients;
      }
      ESP_LOGI(L_NETWORK, "AP client disconnected, clients: %hhu, reason: %hu", apClients, pending.reason);
      break;

    default:
      break;
  }

  notifyNetworkEvent(pending.event);
}

static void processNetworkEvents() {
  const bool overflowed = networkEventsOverflowed.exchange(false);
  const bool recoveryRequested = networkRecoveryRequested.exchange(false);

  if (overflowed || recoveryRequested) {
    // Lost events invalidate published state immediately, even during the reset cooldown.
    xQueueReset(networkEventQueue);
    stopCaptiveDns();
    stopMdns();

    staStarted.store(false);
    staAssociated = false;
    setNetworkState(NetworkMode::STA, NetworkState::NETWORK_DISABLED);

    apStarted.store(false);
    setNetworkState(NetworkMode::AP, NetworkState::NETWORK_DISABLED);

    #if USE_ETHERNET
    setNetworkState(NetworkMode::ETH, NetworkState::NETWORK_DISABLED);
    #endif

    if (overflowed) {
      ESP_LOGW(L_NETWORK, "Network event queue overflow, reset network requested");
      notifyNetworkEvent(NetworkEvent::EVENTS_OVERFLOW);
    }

    recoveryPending = true;
  }

  if (recoveryPending) {
    // Limit driver resets, but keep the published state offline while waiting.
    if (lastNetworkRecoveryAttempt && millis() - lastNetworkRecoveryAttempt < 15000) {
      return;
    }

    lastNetworkRecoveryAttempt = millis();
    // Keep callbacks nonblocking; recover through the existing full-reset path.
    ESP_LOGW(L_NETWORK, "Reset network after event failure...");
    #if USE_ETHERNET
    if (ethStarted.load() && !stopEthernet()) {
      fallbackToWifi();
    }
    #endif

    if (!resetWifi()) {
      return;
    }

    recoveryPending = false;
  }

  // Bound each pass so event bursts leave time for the rest of the worker.
  PendingNetworkEvent pending;
  for (size_t count = 0; count < NETWORK_EVENT_QUEUE_LENGTH; ++count) {
    if (xQueueReceive(networkEventQueue, &pending, 0) != pdTRUE) {
      break;
    }

    processNetworkEvent(pending);
  }
}

// Connection services
static void updateUplink() {
  if (!isNetworkConnected() || millis() - lastUplinkCheck < 1000) {
    return;
  }
  lastUplinkCheck = millis();
  const auto mode = getNetworkMode();
  #if CONFIG_LWIP_IPV6
  // ESP-IDF has no LOST_IP6 event when an advertised prefix expires.
  if (!connectedIp && !hasUplinkIPv6(mode)) {
    setNetworkState(mode, NetworkState::NETWORK_DISCONNECTED);
    return;
  }
  #endif
  if (mode == NetworkMode::STA) {
    vars.network.rssi = WiFi.STA.RSSI();
  }
}

static void updateNtp() {
  if (!ntpStarted && settings.system.ntp.server[0]) {
    configTime(0, 0, settings.system.ntp.server);
    setenv("TZ", settings.system.ntp.timezone, 1);
    tzset();
    ntpStarted = true;
  }
}

static void logNetworkState(NetworkMode mode, NetworkState previous, NetworkState state) {
  if (mode != networkSettings.type) {
    return;
  }

  if (state == NetworkState::NETWORK_CONNECTED) {
    IPAddress address(connectedIp);
    #if CONFIG_LWIP_IPV6
    if (!connectedIp) {
      address = getNetworkIPv6();
    }
    #endif
    ESP_LOGI(
      L_NETWORK,
      "Connected, downtime: %lu s., IP: %s, RSSI: %hhd",
      (millis() - disconnectedTime) / 1000,
      address.toString().c_str(),
      vars.network.rssi
    );

  } else if (previous == NetworkState::NETWORK_CONNECTED) {
    ESP_LOGI(
      L_NETWORK,
      "Disconnected, reason: %hhu, uptime: %lu s.",
      disconnectReason,
      (millis() - connectedTime) / 1000
    );
  }
}

// Tasks
static Task networkStartTask("Start network services", Task::Type::ONCE, [](void*) {
  if (webServerReady || (!isNetworkInterfaceStarted(NetworkMode::AP) && !isNetworkConnected())) {
    return;
  }

  webServer->begin();
  webServerReady = true;
  configureLoggingTask.resume();
  ESP_LOGD(L_PORTAL_WEBSERVER, "Started: AP up or uplink connected");
});

static Task reconnectTask("Reconnect network", Task::Type::ONCE, [](void*) {
  ESP_LOGI(L_NETWORK, "Reconnecting...");

  #if USE_ETHERNET
  if (ethStarted.load() && !stopEthernet()) {
    fallbackToWifi();
  }
  #endif

  if (shouldEnableWifiRadio()) {
    if (!stopStation()) {
      networkRecoveryRequested.store(true);
    }

  } else if (!resetWifi()) {
    networkRecoveryRequested.store(true);
  }
});

static Task networkTask("Network", [](void*) {
  #if USE_BLE
  // Coex WiFi with BT
  if (isNetworkInterfaceStarted(NetworkMode::AP)) {
    if (WiFi.getSleep() == WIFI_PS_MIN_MODEM) {
      WiFi.setSleep(WIFI_PS_NONE);
    }

  } else if (isNetworkInterfaceStarted(NetworkMode::STA)) {
    if (WiFi.getSleep() == WIFI_PS_NONE && Sensors::hasByType(Sensors::Type::BLUETOOTH, true)) {
      WiFi.setSleep(WIFI_PS_MIN_MODEM);

    } else if (WiFi.getSleep() == WIFI_PS_MIN_MODEM && !Sensors::hasByType(Sensors::Type::BLUETOOTH, true)) {
      WiFi.setSleep(WIFI_PS_NONE);
    }
  }
  #endif

  // Delay explicit reconnects so the HTTP handler can finish its response.
  if (reconnectRequested.exchange(false)) {
    reconnectTask.resume(5000);
  }

  // Apply queued transitions before using the interfaces and services.
  processNetworkEvents();
  if (!isNetworkConnected()) {
    Sensors::setConnectionStatusByType(Sensors::Type::MANUAL, false, false);
  }

  if (recoveryPending || networkRecoveryRequested.load() || networkEventsOverflowed.load()) {
    return;
  }

  updateUplink();
  updateNetworkServices();

  // Continue processing events and services during the reconnect delay.
  if (!reconnectTask.paused()) {
    return;
  }

  if (networkSettings.type == NetworkMode::ETH && !isEthernetConfigValid()) {
    #if USE_ETHERNET
    if (ethStarted.load()) {
      stopEthernet();
    }
    #endif
    fallbackToWifi();
  }

  if (networkSettings.type == NetworkMode::ETH) {
    if (WiFi.getMode() != WIFI_OFF && !resetWifi()) {
      networkRecoveryRequested.store(true);
      return;
    }

    #if USE_ETHERNET
    if (!ethStarted.load() && !startEthernet()) {
      fallbackToWifi();
    }
    #endif

    if (isNetworkConnected()) {
      updateNtp();
    }
    return;
  }

  #if USE_ETHERNET
  if (ethStarted.load()) {
    stopEthernet();
  }
  #endif

  if (isNetworkConnected()) {
    if (connectionPending) {
      connectionPending = false;
      lastConnectionAttempt = millis();
    }

    updateNtp();
    updateAccessPoint();

  } else {
    updateAccessPoint();
    updateConnection();
  }
});

// Initialization
void initNetwork() {
  // The queue must exist before registering framework callbacks or starting WiFi.
  networkEventQueue = xQueueCreateStatic(
    NETWORK_EVENT_QUEUE_LENGTH,
    sizeof(PendingNetworkEvent),
    networkEventBuffer,
    &networkEventQueueStorage
  );

  if (!networkEventQueue) {
    ESP_LOGE(L_NETWORK, "Failed create network event queue");
    std::abort();
  }

  dnsServer.setTTL(0);
  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);

  onNetworkEvent([](NetworkEvent event) {
    if (!webServerReady && (event == NetworkEvent::AP_STARTED || event == NetworkEvent::CONNECTED)) {
      networkStartTask.resume();
    }
  });

  Network.begin();
  Network.onEvent(handleNetworkEvent);
  onNetworkStateChange(logNetworkState);
  WiFi.persistent(false);
  WiFi.STA.setAutoReconnect(false);
  Network.setHostname(networkSettings.hostname);

  systemTaskManager.addTask(reconnectTask);
  systemTaskManager.addTask(networkTask.setInterval(100));
  systemTaskManager.addTask(networkStartTask);
}
