#include "FirebaseBridge.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#include "FirebaseConfig.h"

#ifndef FIREBASE_VERBOSE_LOGGING
#define FIREBASE_VERBOSE_LOGGING 0
#endif

#ifndef FIREBASE_INSECURE_TLS_TEST
#error "Define FIREBASE_INSECURE_TLS_TEST in FirebaseConfig.h"
#endif

#if !FIREBASE_INSECURE_TLS_TEST && !defined(FIREBASE_ROOT_CA)
#error "Define FIREBASE_ROOT_CA to a trusted PEM certificate when TLS test mode is disabled"
#endif

namespace {

constexpr uint32_t kMinimumPublishIntervalMs = 500;
constexpr uint32_t kInitialRetryDelayMs = 1000;
constexpr uint32_t kMaximumRetryDelayMs = 60000;
constexpr uint32_t kTokenRefreshMarginMs = 300000;
constexpr uint32_t kHttpTimeoutMs = 5000;
constexpr uint32_t kWorkerStackSize = 12288;

void configureTls(WiFiClientSecure& client) {
#if FIREBASE_INSECURE_TLS_TEST
  // TEMPORARY DEVELOPMENT MODE:
  // TLS certificate verification is disabled.
  // Set FIREBASE_INSECURE_TLS_TEST to 0 and configure FIREBASE_ROOT_CA
  // before using the firmware in production.
  client.setInsecure();
#else
  client.setCACert(FIREBASE_ROOT_CA);
#endif
}

void printHttpStatus(int status) {
#if !FIREBASE_VERBOSE_LOGGING
  if (status >= 200 && status < 300) {
    return;
  }
#endif
  Serial.print("Firebase HTTP status: ");
  Serial.println(status);
}

void appendFormUrlEncoded(String& output, const String& value) {
  static const char hex[] = "0123456789ABCDEF";

  for (size_t i = 0; i < value.length(); ++i) {
    const uint8_t c = static_cast<uint8_t>(value[i]);

    if ((c >= 'a' && c <= 'z') ||
        (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      output += static_cast<char>(c);
    } else {
      output += '%';
      output += hex[c >> 4];
      output += hex[c & 0x0F];
    }
  }
}

uint32_t parseLifetimeSeconds(JsonVariantConst value) {
  if (value.is<const char*>()) {
    return static_cast<uint32_t>(
        strtoul(value.as<const char*>(), nullptr, 10));
  }

  return value.as<uint32_t>();
}

void printFirebaseErrorMessage(
    const String& responseBody,
    const char* prefix) {
  JsonDocument response;

  if (deserializeJson(response, responseBody) !=
      DeserializationError::Ok) {
    return;
  }

  const char* message =
      response["error"]["message"].as<const char*>();

  if (message != nullptr) {
    Serial.print(prefix);
    Serial.println(message);
  }
}

}  // namespace

bool FirebaseBridge::begin() {
  if (started_) {
    return true;
  }

  snapshotQueue_ =
      xQueueCreate(1, sizeof(LiveTelemetrySnapshot));

  if (snapshotQueue_ == nullptr) {
    Serial.println("Firebase queue creation failed");
    return false;
  }

  const BaseType_t result = xTaskCreatePinnedToCore(
      workerTaskEntry,
      "FirebaseWorker",
      kWorkerStackSize,
      this,
      1,
      &workerTaskHandle_,
      0);

  if (result != pdPASS) {
    vQueueDelete(snapshotQueue_);
    snapshotQueue_ = nullptr;
    Serial.println("Firebase worker creation failed");
    return false;
  }

  started_ = true;
#if FIREBASE_VERBOSE_LOGGING
  Serial.println("Firebase worker started");
#endif
  return true;
}

void FirebaseBridge::submit(
    const LiveTelemetrySnapshot& snapshot) {
  if (snapshotQueue_ != nullptr) {
    xQueueOverwrite(snapshotQueue_, &snapshot);
  }
}

bool FirebaseBridge::isAuthenticated() {
  return authenticated_;
}

int FirebaseBridge::lastHttpStatus() {
  return lastHttpStatus_;
}

void FirebaseBridge::workerTaskEntry(void* context) {
  static_cast<FirebaseBridge*>(context)->workerTask();
}

void FirebaseBridge::workerTask() {
  LiveTelemetrySnapshot snapshot{};

  for (;;) {
    if (xQueueReceive(
            snapshotQueue_,
            &snapshot,
            portMAX_DELAY) != pdTRUE) {
      continue;
    }

    for (;;) {
      const uint32_t now = millis();
      const uint32_t sinceLastPublish =
          now - lastPublishMs_;

      if (lastPublishMs_ != 0 &&
          sinceLastPublish < kMinimumPublishIntervalMs) {
        waitForLatest(
            snapshot,
            kMinimumPublishIntervalMs - sinceLastPublish);
      }

      if (WiFi.status() != WL_CONNECTED) {
        const uint32_t delayMs = retryDelayMs_;
        noteRetry();
        waitForLatest(snapshot, delayMs);
        continue;
      }

      if (!ensureAuthenticated()) {
        const uint32_t delayMs = retryDelayMs_;
        noteRetry();
        waitForLatest(snapshot, delayMs);
        continue;
      }

      // Replace the local copy with the newest pending snapshot,
      // if one arrived while authentication was in progress.
      xQueueReceive(snapshotQueue_, &snapshot, 0);

      if (publish(snapshot)) {
        lastPublishMs_ = millis();
        resetRetry();
        break;
      }

      const uint32_t delayMs = retryDelayMs_;
      noteRetry();
      waitForLatest(snapshot, delayMs);
    }
  }
}

bool FirebaseBridge::ensureAuthenticated() {
  if (authenticated_ && !tokenNeedsRefresh()) {
    return true;
  }

  bool success = false;

  if (!refreshToken_.isEmpty()) {
    success = refreshIdToken();
  }

  if (!success) {
    success = signInWithPassword();
  }

  authenticated_ = success;

  if (success) {
#if FIREBASE_VERBOSE_LOGGING
    Serial.println("Firebase authentication success");
#endif
  } else {
    Serial.println("Firebase authentication failure");
  }

  return success;
}

bool FirebaseBridge::signInWithPassword() {
  WiFiClientSecure client;
  configureTls(client);

  String url =
      "https://identitytoolkit.googleapis.com/v1/"
      "accounts:signInWithPassword?key=";
  url += FIREBASE_WEB_API_KEY;

  HTTPClient http;

  if (!http.begin(client, url)) {
    lastHttpStatus_ = -1;
    printHttpStatus(lastHttpStatus_);
    return false;
  }

  http.setConnectTimeout(kHttpTimeoutMs);
  http.setTimeout(kHttpTimeoutMs);
  http.setReuse(false);
  http.addHeader("Content-Type", "application/json");

  JsonDocument request;
  request["email"] = FIREBASE_DEVICE_EMAIL;
  request["password"] = FIREBASE_DEVICE_PASSWORD;
  request["returnSecureToken"] = true;

  String payload;
  payload.reserve(256);
  serializeJson(request, payload);

  lastHttpStatus_ = http.POST(payload);
  printHttpStatus(lastHttpStatus_);

  const String responseBody = http.getString();
  bool success = false;

  if (lastHttpStatus_ >= 200 && lastHttpStatus_ < 300) {
    JsonDocument response;
    const DeserializationError error =
        deserializeJson(response, responseBody);

    if (error) {
      Serial.print("Firebase auth JSON parse error: ");
      Serial.println(error.c_str());
    } else {
      const String idToken =
          response["idToken"].as<String>();
      const String refreshToken =
          response["refreshToken"].as<String>();
      const uint32_t lifetime =
          parseLifetimeSeconds(response["expiresIn"]);

      if (!idToken.isEmpty() &&
          !refreshToken.isEmpty() &&
          lifetime > 0) {
        idToken_ = idToken;
        refreshToken_ = refreshToken;
        tokenLifetimeSeconds_ = lifetime;
        tokenIssuedAtMs_ = millis();
        success = true;
      } else if (
          response["mfaPendingCredential"].is<const char*>()) {
        Serial.println("Firebase authentication requires MFA");
      } else {
        Serial.println(
            "Firebase auth response missing required fields");
      }
    }
  } else {
    printFirebaseErrorMessage(
        responseBody,
        "Firebase authentication error: ");
  }

  http.end();
  return success;
}

bool FirebaseBridge::refreshIdToken() {
  WiFiClientSecure client;
  configureTls(client);

  String url =
      "https://securetoken.googleapis.com/v1/token?key=";
  url += FIREBASE_WEB_API_KEY;

  HTTPClient http;

  if (!http.begin(client, url)) {
    lastHttpStatus_ = -1;
    printHttpStatus(lastHttpStatus_);
    return false;
  }

  http.setConnectTimeout(kHttpTimeoutMs);
  http.setTimeout(kHttpTimeoutMs);
  http.setReuse(false);
  http.addHeader(
      "Content-Type",
      "application/x-www-form-urlencoded");

  String payload =
      "grant_type=refresh_token&refresh_token=";

  payload.reserve(
      payload.length() + refreshToken_.length() * 3);

  appendFormUrlEncoded(payload, refreshToken_);

  lastHttpStatus_ = http.POST(payload);
  printHttpStatus(lastHttpStatus_);

  const String responseBody = http.getString();
  bool success = false;

  if (lastHttpStatus_ >= 200 && lastHttpStatus_ < 300) {
    JsonDocument response;
    const DeserializationError error =
        deserializeJson(response, responseBody);

    if (error) {
      Serial.print(
          "Firebase token refresh JSON parse error: ");
      Serial.println(error.c_str());
    } else {
      const String idToken =
          response["id_token"].as<String>();
      const String newRefreshToken =
          response["refresh_token"].as<String>();
      const uint32_t lifetime =
          parseLifetimeSeconds(response["expires_in"]);

      if (!idToken.isEmpty() && lifetime > 0) {
        idToken_ = idToken;

        if (!newRefreshToken.isEmpty()) {
          refreshToken_ = newRefreshToken;
        }

        tokenLifetimeSeconds_ = lifetime;
        tokenIssuedAtMs_ = millis();
        success = true;
      } else {
        Serial.println(
            "Firebase token refresh response missing required fields");
      }
    }
  } else {
    printFirebaseErrorMessage(
        responseBody,
        "Firebase token refresh error: ");
  }

  http.end();
  return success;
}

bool FirebaseBridge::publish(
    const LiveTelemetrySnapshot& snapshot) {
  WiFiClientSecure client;
  configureTls(client);

  String url = FIREBASE_DATABASE_URL;

  while (url.endsWith("/")) {
    url.remove(url.length() - 1);
  }

  url += "/devices/";
  url += FIREBASE_DEVICE_ID;
  url += "/live.json?auth=";
  url += idToken_;

  HTTPClient http;

  if (!http.begin(client, url)) {
    lastHttpStatus_ = -1;
    printHttpStatus(lastHttpStatus_);
    return false;
  }

  http.setConnectTimeout(kHttpTimeoutMs);
  http.setTimeout(kHttpTimeoutMs);
  http.setReuse(false);
  http.addHeader("Content-Type", "application/json");

  JsonDocument document;

  document["deviceId"] = FIREBASE_DEVICE_ID;
  document["seq"] = snapshot.seq;
  document["uptimeMs"] = snapshot.uptimeMs;

  JsonObject metrics =
      document["metrics"].to<JsonObject>();

  metrics["vRms"] = snapshot.vRms;
  metrics["iRms"] = snapshot.iRms;
  metrics["frequency"] = snapshot.frequency;
  metrics["powerFactor"] = snapshot.powerFactor;
  metrics["activePower"] = snapshot.activePower;
  metrics["apparentPower"] = snapshot.apparentPower;
  metrics["reactivePower"] = snapshot.reactivePower;
  metrics["crestFactorV"] = snapshot.crestFactorV;
  metrics["crestFactorI"] = snapshot.crestFactorI;
  metrics["swellFactor"] = snapshot.swellFactor;
  metrics["thdV"] = snapshot.thdV;
  metrics["thdI"] = snapshot.thdI;

  JsonObject status =
      document["status"].to<JsonObject>();

  status["online"] = true;
  status["logging"] = snapshot.logging;
  status["wifiConnected"] = snapshot.wifiConnected;
  status["wifiRssi"] = snapshot.wifiRssi;

  String payload;
  payload.reserve(512);
  serializeJson(document, payload);

  lastHttpStatus_ = http.PUT(payload);
  printHttpStatus(lastHttpStatus_);

  const bool success =
      lastHttpStatus_ >= 200 &&
      lastHttpStatus_ < 300;

  if (success) {
#if FIREBASE_VERBOSE_LOGGING
    Serial.println("Firebase telemetry publish success");
#endif
  } else {
    const String responseBody = http.getString();

    printFirebaseErrorMessage(
        responseBody,
        "Firebase telemetry error: ");

    if (lastHttpStatus_ == 401 ||
        lastHttpStatus_ == 403) {
      authenticated_ = false;
    }
  }

  http.end();
  return success;
}

bool FirebaseBridge::tokenNeedsRefresh() const {
  if (!authenticated_ ||
      tokenLifetimeSeconds_ == 0) {
    return true;
  }

  const uint32_t lifetimeMs =
      tokenLifetimeSeconds_ * 1000UL;

  const uint32_t refreshAtMs =
      lifetimeMs > kTokenRefreshMarginMs
          ? lifetimeMs - kTokenRefreshMarginMs
          : lifetimeMs / 2;

  return millis() - tokenIssuedAtMs_ >= refreshAtMs;
}

void FirebaseBridge::waitForLatest(
    LiveTelemetrySnapshot& snapshot,
    uint32_t delayMs) {
  const uint32_t startedAtMs = millis();
  LiveTelemetrySnapshot latest{};

  for (;;) {
    const uint32_t elapsedMs =
        millis() - startedAtMs;

    if (elapsedMs >= delayMs) {
      break;
    }

    const uint32_t remainingMs =
        delayMs - elapsedMs;

    TickType_t waitTicks =
        pdMS_TO_TICKS(remainingMs);

    if (waitTicks == 0) {
      waitTicks = 1;
    }

    if (xQueueReceive(
            snapshotQueue_,
            &latest,
            waitTicks) == pdTRUE) {
      snapshot = latest;
    }
  }

  while (xQueueReceive(
             snapshotQueue_,
             &latest,
             0) == pdTRUE) {
    snapshot = latest;
  }
}

void FirebaseBridge::noteRetry() {
  Serial.print("Firebase retry delay: ");
  Serial.print(retryDelayMs_);
  Serial.println(" ms");

  retryDelayMs_ = min(
      retryDelayMs_ * 2,
      kMaximumRetryDelayMs);
}

void FirebaseBridge::resetRetry() {
  retryDelayMs_ = kInitialRetryDelayMs;
}
