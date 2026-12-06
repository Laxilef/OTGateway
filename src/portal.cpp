#define LOG_LOCAL_LEVEL ESP_LOG_VERBOSE

#include <app.h>
#include <metrics.h>
//#define PORTAL_CACHE "max-age=86400"
#define PORTAL_CACHE nullptr

#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <AsyncJson.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Update.h>
#include <UpgradeHandler.h>
#include <WiFi.h>
#if USE_ETHERNET
  #include <ETH.h>
#endif
#include <MycilaWebSerial.h>

#include <esp_core_dump.h>
#include <esp_partition.h>
#include <esp_random.h>
#include <nvs.h>
#include <psa/crypto.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

WebSerial* webSerial = nullptr;
AsyncWebServer* webServer = nullptr;

static RequestInterface getRequestInterface(AsyncWebServerRequest* request) {
  if (request == nullptr || request->client() == nullptr) {
    return RequestInterface::UNKNOWN;
  }

  // Classify the connection by its destination address.
  const IPAddress localIP = request->client()->localIP();
  if (localIP == IPAddress(0, 0, 0, 0)) {
    return RequestInterface::UNKNOWN;
  }

  const IPAddress apIP = WiFi.AP.localIP();
  const IPAddress staIP = WiFi.STA.localIP();
  const bool matchesAp = localIP == apIP;
  const bool matchesSta = localIP == staIP;
  #if USE_ETHERNET
  const bool matchesEth = localIP == ETH.localIP();
  #else
  const bool matchesEth = false;
  #endif

  if (matchesAp + matchesSta + matchesEth > 1) {
    // Matching interface addresses cannot identify the connection.
    return RequestInterface::UNKNOWN;
  }

  if (localIP == apIP) {
    return RequestInterface::AP;
  }

  if (localIP == staIP) {
    return RequestInterface::STA;
  }

  if (matchesEth) {
    return RequestInterface::ETH;
  }

  return RequestInterface::UNKNOWN;
}

static void onCaptivePortal(AsyncWebServerRequest *request) {
  const auto& url = request->url();

  if (url.equals("/connecttest.txt")) {
    request->redirect("http://logout.net", 302);

    ESP_LOGD(L_PORTAL_CAPTIVE, "Redirect to http://logout.net with 302 code");

  } else if (url.equals("/wpad.dat")) {
    request->send(404);

    ESP_LOGD(L_PORTAL_CAPTIVE, "Send empty page with 404 code");

  } else if (url.equals("/success.txt")) {
    request->send(200);

    ESP_LOGD(L_PORTAL_CAPTIVE, "Send empty page with 200 code");

  } else {
    std::string portalUrl;
    portalUrl.reserve(7 + 15 + 1);
    portalUrl = "http://";
    portalUrl += WiFi.AP.localIP().toString().c_str();
    portalUrl += '/';

    request->redirect(portalUrl.c_str(), 302);

    ESP_LOGD(L_PORTAL_CAPTIVE, "Redirect to portal page with 302 code");
  }
}

static bool isAuthenticationRequired(AsyncWebServerRequest* request) {
  if (isNetworkInterfaceStarted(NetworkMode::AP) && getRequestInterface(request) == RequestInterface::AP) {
    return false;
  }

  return settings.portal.auth && strlen(settings.portal.password);
}

static AsyncWebServerResponse* setDownloadFilename(AsyncWebServerResponse* response, const char* type, const char* extension) {
  const time_t now = time(nullptr);

  tm localNow {};
  localtime_r(&now, &localNow);

  char localNowValue[20];
  strftime(localNowValue, sizeof(localNowValue), "%Y-%m-%d-%H-%M-%S", &localNow);

  char contentDisposition[96];
  snprintf(
    contentDisposition, sizeof(contentDisposition),
    "attachment; filename=\"%s_%s_%s.%s\"",
    networkSettings.hostname, localNowValue, type, extension
  );
  response->addHeader("Content-Disposition", contentDisposition);

  return response;
}

// Authenticate requests
static AsyncMiddlewareFunction authMiddleware([](AsyncWebServerRequest *request, ArMiddlewareNext next) {
  if (!isAuthenticationRequired(request)) {
    return next();
  }

  if (request->authenticate(settings.portal.login, settings.portal.password, PROJECT_NAME)) {
    return next();
  }

  return request->requestAuthentication(AsyncAuthType::AUTH_BASIC, PROJECT_NAME, "Authentication failed");
});

static constexpr char BEARER_PREFIX[] = "Bearer ";

// Checks "Authorization: Bearer <API token>".
static bool isApiTokenRequest(AsyncWebServerRequest* request) {
  if (!request->hasHeader("Authorization")) {
    return false;
  }

  const String& header = request->getHeader("Authorization")->value();
  const size_t prefixLength = sizeof(BEARER_PREFIX) - 1;
  const char* token = getApiToken();
  const size_t tokenLength = strlen(token);
  if (!tokenLength || header.length() != prefixLength + tokenLength || !header.startsWith(BEARER_PREFIX)) {
    return false;
  }

  // Compare without an early exit.
  uint8_t diff = 0;
  for (size_t i = 0; i < tokenLength; i++) {
    diff |= tolower(static_cast<unsigned char>(header[prefixLength + i])) ^ token[i];
  }

  return diff == 0;
}

// A sensor can have its own token instead of the API token, to isolate a less trusted device.
// The token is HMAC-SHA256(device key, sensor id) truncated to 16 bytes, so tokens need no storage.
// The random device key and the own-token flags are kept in NVS; resetting the key revokes every own token.
static constexpr char SENSOR_TOKEN_NAMESPACE[] = "otgw";
static constexpr char SENSOR_KEY_NAME[] = "sensor_key";
static constexpr char SENSOR_OWN_NAME[] = "sensor_own";
static constexpr size_t SENSOR_KEY_SIZE = 16;
static constexpr size_t SENSOR_TOKEN_SIZE = 16;
static_assert(SENSORS_AMOUNT <= 32, "Own-token flags are stored as a 32-bit mask");

static bool loadSensorKey(uint8_t* key, bool create) {
  nvs_handle_t handle;
  if (nvs_open(SENSOR_TOKEN_NAMESPACE, create ? NVS_READWRITE : NVS_READONLY, &handle) != ESP_OK) {
    return false;
  }

  size_t size = SENSOR_KEY_SIZE;
  bool loaded = nvs_get_blob(handle, SENSOR_KEY_NAME, key, &size) == ESP_OK && size == SENSOR_KEY_SIZE;
  if (!loaded && create) {
    esp_fill_random(key, SENSOR_KEY_SIZE);
    loaded = nvs_set_blob(handle, SENSOR_KEY_NAME, key, SENSOR_KEY_SIZE) == ESP_OK && nvs_commit(handle) == ESP_OK;
  }

  nvs_close(handle);
  return loaded;
}

static bool resetSensorKey() {
  nvs_handle_t handle;
  if (nvs_open(SENSOR_TOKEN_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
    return false;
  }

  // A new key is created on the next token request.
  const esp_err_t result = nvs_erase_key(handle, SENSOR_KEY_NAME);
  const bool reset = (result == ESP_OK || result == ESP_ERR_NVS_NOT_FOUND) && nvs_commit(handle) == ESP_OK;
  nvs_close(handle);

  return reset;
}

static bool makeSensorToken(uint8_t sensorId, bool createKey, char (&token)[SENSOR_TOKEN_SIZE * 2 + 1]) {
  uint8_t key[SENSOR_KEY_SIZE];
  if (!loadSensorKey(key, createKey)) {
    return false;
  }

  uint8_t mac[32];
  size_t length = 0;
  psa_key_id_t keyId = 0;
  psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
  psa_set_key_algorithm(&attributes, PSA_ALG_HMAC(PSA_ALG_SHA_256));
  psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);

  bool computed = psa_crypto_init() == PSA_SUCCESS && psa_import_key(&attributes, key, sizeof(key), &keyId) == PSA_SUCCESS;
  memset(key, 0, sizeof(key));
  if (computed) {
    computed = psa_mac_compute(
      keyId, PSA_ALG_HMAC(PSA_ALG_SHA_256),
      &sensorId, sizeof(sensorId),
      mac, sizeof(mac), &length
    ) == PSA_SUCCESS;
    psa_destroy_key(keyId);
  }

  if (!computed) {
    return false;
  }

  for (size_t i = 0; i < SENSOR_TOKEN_SIZE; i++) {
    snprintf(token + i * 2, 3, "%02x", mac[i]);
  }

  return true;
}

static uint32_t loadOwnTokenMask() {
  uint32_t mask = 0;
  nvs_handle_t handle;
  if (nvs_open(SENSOR_TOKEN_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
    nvs_get_u32(handle, SENSOR_OWN_NAME, &mask);
    nvs_close(handle);
  }

  return mask;
}

static bool hasOwnToken(uint8_t sensorId) {
  return (loadOwnTokenMask() >> sensorId) & 1u;
}

static bool setOwnToken(uint8_t sensorId, bool enabled) {
  uint32_t mask = loadOwnTokenMask();
  mask = enabled ? (mask | (1u << sensorId)) : (mask & ~(1u << sensorId));

  nvs_handle_t handle;
  if (nvs_open(SENSOR_TOKEN_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
    return false;
  }

  const bool stored = nvs_set_u32(handle, SENSOR_OWN_NAME, mask) == ESP_OK && nvs_commit(handle) == ESP_OK;
  nvs_close(handle);

  return stored;
}

static bool isSensorTokenRequest(AsyncWebServerRequest* request, uint8_t sensorId) {
  if (!request->hasHeader("Authorization")) {
    return false;
  }

  const String& header = request->getHeader("Authorization")->value();
  const size_t prefixLength = sizeof(BEARER_PREFIX) - 1;
  if (header.length() != prefixLength + SENSOR_TOKEN_SIZE * 2 || !header.startsWith(BEARER_PREFIX)) {
    return false;
  }

  char token[SENSOR_TOKEN_SIZE * 2 + 1];
  if (!makeSensorToken(sensorId, false, token)) {
    return false;
  }

  // Compare without an early exit.
  uint8_t diff = 0;
  for (size_t i = 0; i < SENSOR_TOKEN_SIZE * 2; i++) {
    diff |= tolower(static_cast<unsigned char>(header[prefixLength + i])) ^ token[i];
  }

  return diff == 0;
}

// A sensor with its own token accepts only that token, otherwise the API token.
static bool isSensorValueTokenRequest(AsyncWebServerRequest* request) {
  if (!request->hasParam("id")) {
    return false;
  }

  const auto sensorId = Sensors::parseId(request->getParam("id")->value().c_str());
  if (!sensorId) {
    return false;
  }

  return hasOwnToken(*sensorId)
    ? isSensorTokenRequest(request, *sensorId)
    : isApiTokenRequest(request);
}

// Setting a sensor value also accepts a token, so a device needs no portal password.
static AsyncMiddlewareFunction sensorValueAuthMiddleware([](AsyncWebServerRequest *request, ArMiddlewareNext next) {
  if (!isAuthenticationRequired(request) || isSensorValueTokenRequest(request)) {
    return next();
  }

  if (request->authenticate(settings.portal.login, settings.portal.password, PROJECT_NAME)) {
    return next();
  }

  return request->requestAuthentication(AsyncAuthType::AUTH_BASIC, PROJECT_NAME, "Authentication failed");
});

static void initWebSerial() {
  // Register before System starts. Unbuffered WebSerial preserves newlines inside each record.
  webSerial = new WebSerial();
  webSerial->begin(webServer, nullptr, "/webserial");

  webServer->addMiddleware([](AsyncWebServerRequest* request, ArMiddlewareNext next) {
    if (request->url().equals("/webserial")) {
      if (!settings.system.webSerial.enabled) {
        request->send(404);
        return;
      }

      // Refresh credentials before each handshake, including after re-enabling.
      if (isAuthenticationRequired(request)) {
        webSerial->setAuthentication(settings.portal.login, settings.portal.password);
      } else {
        webSerial->setAuthentication("", "");
      }
    }
    next();
  });
}

static void routes() {
  // Redirect to index page
  webServer->on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->redirect("/index.html");
  });

  // Serve index page
  webServer->serveStatic("/index.html", LittleFS, "/pages/index.html", PORTAL_CACHE)
    .addMiddleware(&authMiddleware);

  // Serve dashboard page
  webServer->serveStatic("/dashboard.html", LittleFS, "/pages/dashboard.html", PORTAL_CACHE)
    .addMiddleware(&authMiddleware);

  // Serve network settings page
  webServer->serveStatic("/network.html", LittleFS, "/pages/network.html", PORTAL_CACHE)
    .addMiddleware(&authMiddleware);

  // Serve settings page
  webServer->serveStatic("/settings.html", LittleFS, "/pages/settings.html", PORTAL_CACHE)
    .addMiddleware(&authMiddleware);

  // Serve sensors page
  webServer->serveStatic("/sensors.html", LittleFS, "/pages/sensors.html", PORTAL_CACHE)
    .addMiddleware(&authMiddleware);

  // Serve upgrade page
  webServer->serveStatic("/upgrade.html", LittleFS, "/pages/upgrade.html", PORTAL_CACHE)
    .addMiddleware(&authMiddleware);

  // Serve logs page
  webServer->serveStatic("/logs.html", LittleFS, "/pages/logs.html", PORTAL_CACHE)
    .addMiddleware(&authMiddleware);

  // Handle unmatched requests
  webServer->onNotFound([](AsyncWebServerRequest *request) {
    const auto& url = request->url();
    ESP_LOGD(L_PORTAL_WEBSERVER, "Page not found, uri: %s", url.c_str());

    if (url.equals("/index.html")) {
      authMiddleware.run(request, [request]() {
        request->send(200, "text/plain", "The file system is not flashed!");
      });

    } else if (getNetworkState(NetworkMode::AP) == NetworkState::PORTAL_STARTED && getRequestInterface(request) == RequestInterface::AP) {
      onCaptivePortal(request);

    } else {
      request->send(404, "text/plain", "Page not found");
    }
  });

  // Serve static assets
  webServer->serveStatic("/robots.txt", LittleFS, "/static/robots.txt", PORTAL_CACHE);
  webServer->serveStatic("/favicon.ico", LittleFS, "/static/images/favicon.ico", PORTAL_CACHE);
  webServer->serveStatic("/static", LittleFS, "/static", PORTAL_CACHE);
}

static void restApi() {
  // Handle OTA updates
  auto upgradeHandler = (new UpgradeHandler("/api/upgrade"))
    ->setBeforeUpgradeCallback([](AsyncWebServerRequest *request, UpgradeHandler::UpgradeType type) -> bool {
    // Upload callbacks run before middleware; reject before pausing tasks or writing.
    if (isAuthenticationRequired(request) && !request->authenticate(settings.portal.login, settings.portal.password, PROJECT_NAME)) {
      return false;

    } else if (restartTask.scheduled() || restartTask.active()) {
      return false;
    }

    // UpgradeHandler invokes this callback for every upload chunk.
    if (upgrading) {
      return true;
    }

    // Prepare for upgrade and pause App tasks
    upgrading = true;
    appTaskManager.pause();

    // App owns MQTT; finish its current callback before stopping the client.
    if (!appTaskManager.waitForPaused(5000)) {
      upgrading = false;

      if (!restartTask.scheduled() && !restartTask.active()) {
        appTaskManager.resume();
      }

      ESP_LOGW(L_PORTAL_OTA, "App task manager pause not confirmed, upgrade cancelled");
      return false;
    }

    // Stop MQTT after App has paused
    stopMqtt(false);

    // An MQTT command already in flight may have scheduled a restart before end().
    if (restartTask.scheduled() || restartTask.active()) {
      upgrading = false;
      return false;
    }

    // Pause sensor tasks
    sensorsTaskManager.pause();
    if (!sensorsTaskManager.waitForPaused(5000)) {
      requestReconfigureMqtt();
      upgrading = false;

      if (!restartTask.scheduled() && !restartTask.active()) {
        appTaskManager.resume();
        sensorsTaskManager.resume();
      }

      ESP_LOGW(L_PORTAL_OTA, "Sensors task manager pause not confirmed, upgrade cancelled");
      return false;
    }

    // Pause OpenTherm tasks
    openthermTaskManager.pause();
    if (!openthermTaskManager.waitForPaused(5000)) {
      requestReconfigureMqtt();
      upgrading = false;

      if (!restartTask.scheduled() && !restartTask.active()) {
        appTaskManager.resume();
        sensorsTaskManager.resume();
        openthermTaskManager.resume();
      }

      ESP_LOGW(L_PORTAL_OTA, "OpenTherm task manager pause not confirmed, upgrade cancelled");
      return false;
    }

    return true;
  })->setAfterUpgradeCallback([](AsyncWebServerRequest *request, const UpgradeHandler::UpgradeResult& fwResult, const UpgradeHandler::UpgradeResult& fsResult) {
    if (request && isAuthenticationRequired(request) && !request->authenticate(settings.portal.login, settings.portal.password, PROJECT_NAME)) {
      return request->requestAuthentication(AsyncAuthType::AUTH_BASIC, PROJECT_NAME, "Authentication failed");
    }

    // Process upgrade results
    unsigned short status = 406;
    if (fwResult.status == UpgradeHandler::UpgradeStatus::SUCCESS || fsResult.status == UpgradeHandler::UpgradeStatus::SUCCESS) {
      status = 202;

      // Schedule restart after a successful upgrade
      if (!restartTask.scheduled() && !restartTask.active()) {
        restartTask.resume(15000);
      }

    } else {
      requestReconfigureMqtt();
    }

    // Resume tasks after a failed upgrade
    upgrading = false;
    if (status != 202 && !restartTask.scheduled() && !restartTask.active()) {
      appTaskManager.resume();
      sensorsTaskManager.resume();
      openthermTaskManager.resume();
    }

    if (!request) {
      return;
    }

    // Prepare response
    auto *response = new AsyncJsonResponse();
    auto& doc = response->getRoot();

    auto fwDoc = doc["firmware"].to<JsonObject>();
    fwDoc["status"] = static_cast<uint8_t>(fwResult.status);
    fwDoc["error"] = fwResult.error;

    auto fsDoc = doc["filesystem"].to<JsonObject>();
    fsDoc["status"] = static_cast<uint8_t>(fsResult.status);
    fsDoc["error"] = fsResult.error;

    // Send response
    response->setLength();
    response->setCode(status);
    request->send(response);
  });
  upgradeHandler->addMiddleware(&authMiddleware);
  webServer->addHandler(upgradeHandler);


  // Get backup
  webServer->on("/api/backup/save", HTTP_GET, [](AsyncWebServerRequest *request) {
    // Prepare response
    auto *response = new AsyncJsonResponse();
    auto& doc = response->getRoot();

    // Add network settings
    auto networkDoc = doc[S_NETWORK].to<JsonObject>();
    toJson(networkSettings, networkDoc);

    // Add main settings
    auto settingsDoc = doc[S_SETTINGS].to<JsonObject>();
    toJson(settings.system, settingsDoc[S_SYSTEM].to<JsonObject>());
    toJson(settings.portal, settingsDoc[S_PORTAL].to<JsonObject>());
    toJson(settings.opentherm, settingsDoc[S_OPENTHERM].to<JsonObject>());
    toJson(settings.mqtt, settingsDoc[S_MQTT].to<JsonObject>());
    toJson(settings.emergency, settingsDoc[S_EMERGENCY].to<JsonObject>());
    toJson(settings.heating, settingsDoc[S_HEATING].to<JsonObject>());
    toJson(settings.dhw, settingsDoc[S_DHW].to<JsonObject>());
    toJson(settings.equitherm, settingsDoc[S_EQUITHERM].to<JsonObject>());
    toJson(settings.pid, settingsDoc[S_PID].to<JsonObject>());
    toJson(settings.externalPump, settingsDoc[S_EXTERNAL_PUMP].to<JsonObject>());
    toJson(settings.cascadeControl, settingsDoc[S_CASCADE_CONTROL].to<JsonObject>());

    // Add sensor settings
    for (uint8_t sensorId = 0; sensorId <= Sensors::getMaxSensorId(); sensorId++) {
      if (const auto sensor = Sensors::getSettings(sensorId)) {
        auto sensorsettingsDoc = doc[S_SENSORS][sensorId].to<JsonObject>();
        toJson(sensorId, *sensor, sensorsettingsDoc);
      }
    }

    // Send response
    response->setLength();
    request->send(setDownloadFilename(response, "backup", "json"));
  }).addMiddleware(&authMiddleware);


  // Request restart
  webServer->on("/api/restart", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (upgrading || restartTask.scheduled() || restartTask.active()) {
      return request->send(503);
    }

    // Schedule restart
    restartTask.resume(15000);
    request->send(202);
  }).addMiddleware(&authMiddleware);


  // Get network settings
  webServer->on("/api/network/settings", HTTP_GET, [](AsyncWebServerRequest *request) {
    // Prepare response
    auto *response = new AsyncJsonResponse();
    toJson(networkSettings, response->getRoot());

    // Send response
    response->setLength();
    request->send(response);
  }).addMiddleware(&authMiddleware);


  // Set network settings
  auto& networkSettingsHandler = webServer->on("/api/network/settings", HTTP_POST, [](AsyncWebServerRequest *request, JsonVariant &requestDoc) {
    if (upgrading || restartTask.scheduled() || restartTask.active()) {
      return request->send(503);

    } else if (!requestDoc.is<JsonObjectConst>() || !requestDoc.size()) {
      return request->send(400);
    }

    // Apply network settings
    const auto result = fromJson(requestDoc, networkSettings);
    if (result.changed) {
      // Request network settings save
      requestSaveNetworkSettings();
    }
    requestDoc.clear();

    // If the noresponse parameter is provided,
    // simply return HTTP 200/201 with an empty body.
    if (request->hasParam("noresponse")) {
      request->send(result.changed ? 201 : 200);

    } else {
      // Prepare response
      auto *response = new AsyncJsonResponse();

      // Send response
      toJson(networkSettings, response->getRoot());
      response->setLength();
      response->setCode(result.changed ? 201 : 200);
      request->send(response);
    }

    // Reconnect network
    if (result.changed && !request->hasParam("noreconnect")) {
      // Queue the response before a network reset can disconnect this request.
      reconnectNetwork();
    }
  });
  networkSettingsHandler.setMaxContentLength(1024);
  networkSettingsHandler.addMiddleware(&authMiddleware);


  // Scan Wi-Fi
  webServer->on("/api/network/scan", HTTP_GET, [](AsyncWebServerRequest *request) {
    // Ethernet mode must not start the Wi-Fi radio for a scan.
    if (networkSettings.type != NetworkMode::STA) {
      request->send(409);
      return;
    }

    // Read scan status
    auto apCount = WiFi.scanComplete();

    switch (apCount) {
      case WIFI_SCAN_FAILED:
        // Start asynchronous scan
        WiFi.scanNetworks(true, true, true);
        request->send(404);
        break;

      case WIFI_SCAN_RUNNING:
        request->send(202);
        break;

      default:
        // Prepare response
        auto *response = new AsyncJsonResponse(true);
        auto& doc = response->getRoot();
        for (short int i = 0; i < apCount; i++) {
          doc[i][S_SSID] = WiFi.SSID(i);
          doc[i][S_BSSID] = WiFi.BSSIDstr(i);
          doc[i][S_SIGNAL_QUALITY] = rssiToSignalQuality(WiFi.RSSI(i));
          doc[i][S_CHANNEL] = WiFi.channel(i);
          doc[i][S_HIDDEN] = !WiFi.SSID(i).length();
          doc[i][S_AUTH] = WiFi.encryptionType(i);
        }

        // Send response
        response->setLength();
        request->send(response);

        // Release scan results
        WiFi.scanDelete();
    }
  }).addMiddleware(&authMiddleware);


  // Get settings
  webServer->on(AsyncURIMatcher::prefix("/api/settings/"), HTTP_GET, [](AsyncWebServerRequest *request) {
    // Parse settings section
    const auto& url = request->url();
    const auto section = std::string_view(url.c_str(), url.length())
      .substr(sizeof("/api/settings/") - 1);

    // Prepare response
    auto *response = new AsyncJsonResponse();
    auto& doc = response->getRoot();

    // Add section settings
    if (section == S_SYSTEM) {
      toJson(settings.system, doc);

    } else if (section == S_PORTAL) {
      toJson(settings.portal, doc);

    } else if (section == S_OPENTHERM) {
      toJson(settings.opentherm, doc);

    } else if (section == S_MQTT) {
      toJson(settings.mqtt, doc);

    } else if (section == S_EMERGENCY) {
      toJson(settings.emergency, doc);

    } else if (section == S_HEATING) {
      toJson(settings.heating, doc);

    } else if (section == S_DHW) {
      toJson(settings.dhw, doc);

    } else if (section == S_PID) {
      toJson(settings.pid, doc);

    } else if (section == S_EQUITHERM) {
      toJson(settings.equitherm, doc);

    } else if (section == S_EXTERNAL_PUMP) {
      toJson(settings.externalPump, doc);

    } else if (section == S_CASCADE_CONTROL) {
      toJson(settings.cascadeControl, doc);

    } else {
      delete response;
      return request->send(404);
    }

    // Send response
    response->setLength();
    request->send(response);
  }).addMiddleware(&authMiddleware);


  // Set settings
  auto& settingsHandler = webServer->on(AsyncURIMatcher::prefix("/api/settings/"), HTTP_POST, [](AsyncWebServerRequest *request, JsonVariant &requestDoc) {
    if (upgrading || restartTask.scheduled() || restartTask.active()) {
      return request->send(503);

    } else if (!requestDoc.is<JsonObjectConst>() || !requestDoc.size()) {
      return request->send(400);
    }

    // Parse settings section
    const auto& url = request->url();
    const auto section = std::string_view(url.c_str(), url.length())
      .substr(sizeof("/api/settings/") - 1);

    // Apply section settings
    bool mqttChanged = false;
    SettingResult result;
    if (section == S_SYSTEM) {
      result = fromJson(requestDoc, settings.system);

    } else if (section == S_PORTAL) {
      result = fromJson(requestDoc, settings.portal);

    } else if (section == S_OPENTHERM) {
      result = fromJson(requestDoc, settings.opentherm);

    } else if (section == S_MQTT) {
      const auto previousMqtt = settings.mqtt;
      result = fromJson(requestDoc, settings.mqtt);
      mqttChanged = previousMqtt.enabled != settings.mqtt.enabled ||
                    previousMqtt.port != settings.mqtt.port ||
                    previousMqtt.interval != settings.mqtt.interval ||
                    strcmp(previousMqtt.server, settings.mqtt.server) != 0 ||
                    strcmp(previousMqtt.user, settings.mqtt.user) != 0 ||
                    strcmp(previousMqtt.password, settings.mqtt.password) != 0 ||
                    strcmp(previousMqtt.prefix, settings.mqtt.prefix) != 0;

    } else if (section == S_EMERGENCY) {
      result = fromJson(requestDoc, settings.emergency);

    } else if (section == S_HEATING) {
      result = fromJson(requestDoc, settings.heating);

    } else if (section == S_DHW) {
      result = fromJson(requestDoc, settings.dhw);

    } else if (section == S_PID) {
      result = fromJson(requestDoc, settings.pid);

    } else if (section == S_EQUITHERM) {
      result = fromJson(requestDoc, settings.equitherm);

    } else if (section == S_EXTERNAL_PUMP) {
      result = fromJson(requestDoc, settings.externalPump);

    } else if (section == S_CASCADE_CONTROL) {
      result = fromJson(requestDoc, settings.cascadeControl);

    } else {
      return request->send(404);
    }

    // Normalize settings
    result.changed = normalizeSettings(settings) || result.changed;
    if (result.changed) {
      // Request settings save and logging update
      requestSaveSettings();
      configureLoggingTask.resume();

      // Request MQTT reconfiguration
      if (mqttChanged) {
        requestReconfigureMqtt();
      }

      // Request MQTT settings publication
      // If busy, the periodic task will publish the current settings.
      std::unique_lock<std::mutex> lock(mqttMutex, std::try_to_lock);
      if (lock.owns_lock() && mqttPublishSettingsTask) {
        mqttPublishSettingsTask->requestEarlyRun();
      }
    }
    requestDoc.clear();

    // If the noresponse parameter is provided,
    // simply return HTTP 200/201 with an empty body.
    if (request->hasParam("noresponse")) {
      return request->send(result.changed ? 201 : 200);
    }

    // Prepare response
    auto *response = new AsyncJsonResponse();
    auto& responseDoc = response->getRoot();

    // Add section settings
    if (section == S_SYSTEM) {
      toJson(settings.system, responseDoc);

    } else if (section == S_PORTAL) {
      toJson(settings.portal, responseDoc);

    } else if (section == S_OPENTHERM) {
      toJson(settings.opentherm, responseDoc);

    } else if (section == S_MQTT) {
      toJson(settings.mqtt, responseDoc);

    } else if (section == S_EMERGENCY) {
      toJson(settings.emergency, responseDoc);

    } else if (section == S_HEATING) {
      toJson(settings.heating, responseDoc);

    } else if (section == S_DHW) {
      toJson(settings.dhw, responseDoc);

    } else if (section == S_PID) {
      toJson(settings.pid, responseDoc);

    } else if (section == S_EQUITHERM) {
      toJson(settings.equitherm, responseDoc);

    } else if (section == S_EXTERNAL_PUMP) {
      toJson(settings.externalPump, responseDoc);

    } else if (section == S_CASCADE_CONTROL) {
      toJson(settings.cascadeControl, responseDoc);
    }

    // Send response
    response->setLength();
    response->setCode(result.changed ? 201 : 200);
    request->send(response);
  });
  settingsHandler.setMaxContentLength(3072);
  settingsHandler.addMiddleware(&authMiddleware);


  // Get sensors list
  webServer->on("/api/sensors", HTTP_GET, [](AsyncWebServerRequest *request) {
    // Prepare response
    bool detailed = request->hasParam("detailed");
    auto *response = new AsyncJsonResponse(true);
    auto& responseDoc = response->getRoot();

    // Build sensor list
    for (uint8_t sensorId = 0; sensorId <= Sensors::getMaxSensorId(); sensorId++) {
      if (detailed) {
        if (const auto snapshot = Sensors::getSnapshot(sensorId)) {
          responseDoc[sensorId][S_ENABLED] = snapshot->settings.enabled;
          responseDoc[sensorId][S_NAME] = static_cast<const char*>(snapshot->settings.name);
          responseDoc[sensorId][S_SLUG] = static_cast<const char*>(snapshot->settings.slug);
          responseDoc[sensorId][S_PURPOSE] = static_cast<uint8_t>(snapshot->settings.purpose);
          toJson(snapshot->settings, snapshot->result, responseDoc[sensorId]);
        }

      } else if (const auto sensor = Sensors::getSettings(sensorId)) {
        responseDoc[sensorId] = static_cast<const char*>(sensor->name);
      }
    }

    // Send response
    response->setLength();
    request->send(response);
  }).addMiddleware(&authMiddleware);


  // Get sensor settings
  webServer->on(AsyncURIMatcher::exact("/api/sensor"), HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("id")) {
      return request->send(400);
    }

    // Parse sensor ID
    const auto& id = request->getParam("id")->value();
    const auto sensorId = Sensors::parseId(id.c_str());
    if (!sensorId) {
      return request->send(404);
    }

    // Get sensor settings for response
    const auto sensor = Sensors::getSettings(*sensorId);
    if (!sensor) {
      return request->send(404);
    }

    // Prepare response
    auto *response = new AsyncJsonResponse();
    toJson(*sensorId, *sensor, response->getRoot());

    // Send response
    response->setLength();
    request->send(response);
  }).addMiddleware(&authMiddleware);


  // Set sensor settings
  auto& sensorSettingsHandler = webServer->on(AsyncURIMatcher::exact("/api/sensor"), HTTP_POST, [](AsyncWebServerRequest *request, JsonVariant &requestDoc) {
    if (upgrading || restartTask.scheduled() || restartTask.active()) {
      return request->send(503);

    } else if (!requestDoc.is<JsonObjectConst>() || !requestDoc.size()) {
      return request->send(400);

    } else if (!request->hasParam("id")) {
      return request->send(400);
    }

    // Parse sensor ID
    auto& id = request->getParam("id")->value();
    const auto sensorId = Sensors::parseId(id.c_str());
    if (!sensorId) {
      return request->send(404);
    }

    // Apply sensor settings
    Sensors::Settings previousSettings;
    bool isDifferent = false;
    SettingResult result;
    {
      std::lock_guard<std::mutex> lock(Sensors::mutex);
      if (Sensors::settings == nullptr || Sensors::results == nullptr) {
        return request->send(404);
      }

      auto& sensor = Sensors::settings[*sensorId];
      previousSettings = sensor;

      result = fromJson(requestDoc, sensor);
      if (result.changed) {
        isDifferent |= previousSettings.enabled != sensor.enabled;
        isDifferent |= strcmp(previousSettings.name, sensor.name) != 0;
        isDifferent |= strcmp(previousSettings.slug, sensor.slug) != 0;
        isDifferent |= previousSettings.purpose != sensor.purpose;
        isDifferent |= previousSettings.type != sensor.type;

        bool resetResult = previousSettings.enabled != sensor.enabled;
        resetResult |= previousSettings.type != sensor.type;
        resetResult |= previousSettings.gpio != sensor.gpio;
        resetResult |= !Sensors::isEqualAddress(previousSettings.address, sensor.address);

        // A different source must provide its own readings and filter baseline.
        if (resetResult) {
          Sensors::results[*sensorId] = {};
          Sensors::results[*sensorId].updatedAt = millis();
        }
      }
    }

    if (result.changed) {
      // Request MQTT sensor reconfiguration
      if (isDifferent) {
        requestReconfigureMqttSensor(*sensorId, previousSettings);
      }

      // Request sensor settings save
      requestSaveSensorsSettings();
    }
    requestDoc.clear();

    // If the noresponse parameter is provided,
    // simply return HTTP 200/201 with an empty body.
    if (request->hasParam("noresponse")) {
      return request->send(result.changed ? 201 : 200);
    }

    // Prepare response
    auto *response = new AsyncJsonResponse();
    if (const auto sensor = Sensors::getSettings(*sensorId)) {
      toJson(*sensorId, *sensor, response->getRoot());
    }

    // Send response
    response->setLength();
    response->setCode(result.changed ? 201 : 200);
    request->send(response);
  });
  sensorSettingsHandler.setMaxContentLength(1024);
  sensorSettingsHandler.addMiddleware(&authMiddleware);


  // Get sensor measurements
  webServer->on(AsyncURIMatcher::exact("/api/sensor/value"), HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("id")) {
      return request->send(400);
    }

    // Parse sensor ID
    const auto& id = request->getParam("id")->value();
    const auto sensorId = Sensors::parseId(id.c_str());
    if (!sensorId) {
      return request->send(404);
    }

    // Get sensor snapshot for response
    const auto sensor = Sensors::getSnapshot(*sensorId);
    if (!sensor) {
      return request->send(404);
    }

    // Prepare response
    auto *response = new AsyncJsonResponse();
    toJson(sensor->settings, sensor->result, response->getRoot());

    // Send response
    response->setLength();
    request->send(response);
  }).addMiddleware(&authMiddleware);


  // Set sensor value (JSON)
  auto& sensorValueHandler = webServer->on(AsyncURIMatcher::exact("/api/sensor/value"), HTTP_POST, [](AsyncWebServerRequest *request, JsonVariant &requestDoc) {
    if (upgrading || restartTask.scheduled() || restartTask.active()) {
      return request->send(503);

    } else if (!requestDoc.is<JsonObjectConst>() || !requestDoc.size()) {
      return request->send(400);

    } else if (!request->hasParam("id") || !requestDoc[S_VALUE].is<float>()) {
      return request->send(400);
    }

    // Read sensor value
    const auto value = requestDoc[S_VALUE].as<float>();
    requestDoc.clear();

    // Parse sensor ID
    const auto& id = request->getParam("id")->value();
    const auto sensorId = Sensors::parseId(id.c_str());
    if (!sensorId) {
      return request->send(404);
    }

    // Try to set sensor value
    if (!Sensors::setManualValueById(*sensorId, value, settings.system.unitSystem)) {
      return request->send(400);
    }

    // Request MQTT publication
    requestPublishMqttSensor(*sensorId);

    // If the noresponse parameter is provided,
    // simply return HTTP 201 with an empty body.
    if (request->hasParam("noresponse")) {
      return request->send(201);
    }

    // Get sensor snapshot for response
    const auto sensor = Sensors::getSnapshot(*sensorId);
    if (!sensor) {
      return request->send(404);
    }

    // Prepare response
    auto *response = new AsyncJsonResponse();
    toJson(sensor->settings, sensor->result, response->getRoot());

    // Send response
    response->setLength();
    response->setCode(201);
    request->send(response);
  });
  sensorValueHandler.setMaxContentLength(64);
  sensorValueHandler.addMiddleware(&sensorValueAuthMiddleware);


  // Set sensor value (form)
  webServer->on(AsyncURIMatcher::exact("/api/sensor/value"), HTTP_POST, [](AsyncWebServerRequest *request) {
    if (upgrading || restartTask.scheduled() || restartTask.active()) {
      return request->send(503);

    } else if (request->contentLength() > 64) {
      return request->send(413);

    } else if (!request->hasParam("id")) {
      return request->send(400);
    }

    // Parse sensor ID
    const auto& id = request->getParam("id")->value();
    const auto sensorId = Sensors::parseId(id.c_str());
    if (!sensorId) {
      return request->send(404);
    }

    // Read POST payload
    const auto* parameter = request->getParam(S_VALUE, true);
    if (parameter == nullptr) {
      parameter = request->getParam("body", true);
    }

    if (parameter == nullptr) {
      return request->send(400);
    }

    // Validate payload length
    const auto& text = parameter->value();
    const auto payload = trimPayload(std::string_view(text.c_str(), text.length()));
    if (payload.size() > 32) {
      return request->send(400);
    }

    // Parse numeric value
    const auto value = parseNumber(payload.data(), payload.size());
    if (!value) {
      return request->send(400);
    }

    // Try to set sensor value
    if (!Sensors::setManualValueById(*sensorId, *value, settings.system.unitSystem)) {
      return request->send(400);
    }

    // Request MQTT publication
    requestPublishMqttSensor(*sensorId);

    // If the noresponse parameter is provided,
    // simply return HTTP 201 with an empty body.
    if (request->hasParam("noresponse")) {
      return request->send(201);
    }

    // Get sensor snapshot for response
    const auto sensor = Sensors::getSnapshot(*sensorId);
    if (!sensor) {
      return request->send(404);
    }

    // Prepare response
    auto *response = new AsyncJsonResponse();
    toJson(sensor->settings, sensor->result, response->getRoot());

    // Send response
    response->setLength();
    response->setCode(201);
    request->send(response);
  }).addMiddleware(&sensorValueAuthMiddleware);


  // Get the own-token state of a sensor
  webServer->on(AsyncURIMatcher::exact("/api/sensor/token"), HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("id")) {
      return request->send(400);
    }

    const auto sensorId = Sensors::parseId(request->getParam("id")->value().c_str());
    if (!sensorId) {
      return request->send(404);
    }

    auto *response = new AsyncJsonResponse();
    auto& doc = response->getRoot();
    doc[S_OWN] = hasOwnToken(*sensorId);

    char token[SENSOR_TOKEN_SIZE * 2 + 1];
    if (doc[S_OWN].as<bool>() && makeSensorToken(*sensorId, true, token)) {
      doc[S_TOKEN] = token;
    }

    response->setLength();
    request->send(response);
  }).addMiddleware(&authMiddleware);


  // Enable or disable the own token of a sensor: ?id=N&own=true|false
  webServer->on(AsyncURIMatcher::exact("/api/sensor/token"), HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("id") || !request->hasParam(S_OWN)) {
      return request->send(400);
    }

    const auto sensorId = Sensors::parseId(request->getParam("id")->value().c_str());
    if (!sensorId) {
      return request->send(404);
    }

    const bool own = request->getParam(S_OWN)->value().equals(S_TRUE);
    char token[SENSOR_TOKEN_SIZE * 2 + 1];
    if (!setOwnToken(*sensorId, own) || (own && !makeSensorToken(*sensorId, true, token))) {
      return request->send(500);
    }

    auto *response = new AsyncJsonResponse();
    auto& doc = response->getRoot();
    doc[S_OWN] = own;
    if (own) {
      doc[S_TOKEN] = token;
    }

    response->setLength();
    response->setCode(201);
    request->send(response);
  }).addMiddleware(&authMiddleware);


  // Revoke the own tokens of all sensors
  webServer->on(AsyncURIMatcher::exact("/api/sensor/token/reset"), HTTP_POST, [](AsyncWebServerRequest *request) {
    request->send(resetSensorKey() ? 204 : 500);
  }).addMiddleware(&authMiddleware);


  // Regenerate the API token, revoking the old one
  webServer->on(AsyncURIMatcher::exact("/api/portal/token/regenerate"), HTTP_POST, [](AsyncWebServerRequest *request) {
    if (upgrading || restartTask.scheduled() || restartTask.active()) {
      return request->send(503);
    }

    if (!regenerateApiToken()) {
      return request->send(500);
    }

    auto *response = new AsyncJsonResponse();
    response->getRoot()[S_API_TOKEN] = getApiToken();
    response->setLength();
    response->setCode(201);
    request->send(response);
  }).addMiddleware(&authMiddleware);


  // Get vars
  webServer->on("/api/vars", HTTP_GET, [](AsyncWebServerRequest *request) {
    // Prepare response
    auto *response = new AsyncJsonResponse();
    toJson(vars, response->getRoot());

    // Send response
    response->setLength();
    request->send(response);
  }).addMiddleware(&authMiddleware);

  // Set vars
  auto& varsHandler = webServer->on("/api/vars", HTTP_POST, [](AsyncWebServerRequest *request, JsonVariant &requestDoc) {
    if (upgrading || restartTask.scheduled() || restartTask.active()) {
      return request->send(503);

    } else if (!requestDoc.is<JsonObjectConst>() || !requestDoc.size()) {
      return request->send(400);
    }

    // Apply requested actions
    const auto result = fromJson(requestDoc, vars);
    requestDoc.clear();

    // Prepare response
    auto *response = new AsyncJsonResponse();
    toJson(vars, response->getRoot());

    // Send response
    response->setLength();
    response->setCode(result.changed ? 201 : 200);
    request->send(response);

    if (result.changed) {
      // Request MQTT state publication
      // If busy, the periodic task will publish the current state.
      std::unique_lock<std::mutex> lock(mqttMutex, std::try_to_lock);
      if (lock.owns_lock() && mqttPublishStateTask) {
        mqttPublishStateTask->requestEarlyRun();
      }
    }
  });
  varsHandler.setMaxContentLength(1536);
  varsHandler.addMiddleware(&authMiddleware);

  // Get info
  webServer->on("/api/info", HTTP_GET, [](AsyncWebServerRequest *request) {
    // Prepare response
    auto *response = new AsyncJsonResponse();
    auto& doc = response->getRoot();

    #if USE_ETHERNET
    doc[S_FEATURES][S_ETHERNET] = true;
    #endif

    // Add system information
    auto docSystem = doc[S_SYSTEM].to<JsonObject>();
    docSystem[S_RESET_REASON] = getResetReason();
    docSystem[S_UPTIME] = millis() / 1000;

    // Add network information
    const bool isConnected = isNetworkConnected();
    const bool wifiUplink = getNetworkMode() == NetworkMode::STA;
    auto docNetwork = doc[S_NETWORK].to<JsonObject>();
    docNetwork[S_HOSTNAME] = networkSettings.hostname;
    docNetwork[S_MAC] = getNetworkMac();
    docNetwork[S_CONNECTED] = isConnected;
    docNetwork[S_CONNECTION_TYPE] = getNetworkConnectionType();
    docNetwork[S_SSID] = wifiUplink ? WiFi.STA.SSID() : "";
    docNetwork[S_SIGNAL_QUALITY] = wifiUplink ? rssiToSignalQuality(WiFi.STA.RSSI()) : 0;
    docNetwork[S_CHANNEL] = wifiUplink ? WiFi.channel() : 0;
    docNetwork[S_IP] = isConnected ? getNetworkIp().toString() : "";
    docNetwork[S_SUBNET] = isConnected ? getNetworkSubnet().toString() : "";
    docNetwork[S_GATEWAY] = isConnected ? getNetworkGateway().toString() : "";
    docNetwork[S_DNS] = isConnected ? getNetworkDns().toString() : "";

    // Add build information
    auto docBuild = doc[S_BUILD].to<JsonObject>();
    docBuild[S_VERSION] = BUILD_VERSION;
    docBuild[S_COMMIT] = BUILD_COMMIT;
    docBuild[S_DATE] = __DATE__ " " __TIME__;
    docBuild[S_ENV] = BUILD_ENV;
    docBuild[S_CORE] = ESP.getCoreVersion();
    docBuild[S_SDK] = ESP.getSdkVersion();

    // Add memory metrics
    const auto memory = getMemoryMetrics();
    auto docHeap = doc[S_HEAP].to<JsonObject>();
    docHeap[S_TOTAL] = memory.heap.total;
    docHeap[S_FREE] = memory.heap.total_free_bytes;
    docHeap[S_MIN_FREE] = memory.heap.minimum_free_bytes;
    docHeap[S_MAX_FREE_BLOCK] = memory.heap.largest_free_block;
    docHeap[S_MIN_MAX_FREE_BLOCK] = memory.heap.minLargestBlock;

    auto docPsram = doc[S_PSRAM].to<JsonObject>();
    docPsram[S_TOTAL] = memory.psram.total;
    docPsram[S_FREE] = memory.psram.total_free_bytes;
    docPsram[S_MIN_FREE] = memory.psram.minimum_free_bytes;
    docPsram[S_MAX_FREE_BLOCK] = memory.psram.largest_free_block;

    // Add chip information
    auto docChip = doc[S_CHIP].to<JsonObject>();
    docChip[S_MODEL] = ESP.getChipModel();
    docChip[S_REV] = ESP.getChipRevision();
    docChip[S_CORES] = ESP.getChipCores();
    docChip[S_FREQ] = ESP.getCpuFreqMHz();

    // Add flash information
    auto docFlash = doc[S_FLASH].to<JsonObject>();
    docFlash[S_SIZE] = ESP.getFlashChipSize();

    // Send response
    response->setLength();
    request->send(response);
  }).addMiddleware(&authMiddleware);

  // Get coredump
  webServer->on("/api/coredump", HTTP_GET, [](AsyncWebServerRequest* request) {
    // Locate core dump image
    size_t address = 0;
    size_t size = 0;

    const esp_err_t image = esp_core_dump_image_get(&address, &size);
    if (image != ESP_OK) {
      request->send(image == ESP_ERR_NOT_FOUND ? 404 : 500);
      return;
    }

    // Validate core dump image
    if (esp_core_dump_image_check() != ESP_OK) {
      request->send(500);
      return;
    }

    // Validate core dump partition
    const esp_partition_t* partition = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA,
      ESP_PARTITION_SUBTYPE_DATA_COREDUMP,
      nullptr
    );
    if (partition == nullptr || partition->address != address || size > partition->size) {
      request->send(500);
      return;
    }

    // Prepare core dump download
    auto* response = request->beginResponse("application/octet-stream", size,
      [partition, size](uint8_t* buffer, size_t maximum, size_t index) -> size_t {
        if (index >= size) {
          return 0;
        }

        // Read core dump chunk
        const size_t remaining = size - index;
        const size_t count = remaining < maximum ? remaining : maximum;
        if (esp_partition_read(partition, index, buffer, count) != ESP_OK) {
          return 0;
        }

        return count;
      });

    // Send response
    request->send(setDownloadFilename(response, "coredump", "bin"));
  }).addMiddleware(&authMiddleware);
}

// Initialize portal
void initPortal() {
  webServer = new AsyncWebServer(80);
  initWebSerial();
  routes();
  restApi();
}
