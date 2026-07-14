#pragma once

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

struct LiveTelemetrySnapshot {
  uint32_t seq;
  uint32_t uptimeMs;
  float vRms;
  float iRms;
  float frequency;
  float powerFactor;
  float activePower;
  float apparentPower;
  float reactivePower;
  float crestFactorV;
  float crestFactorI;
  float swellFactor;
  float thdV;
  float thdI;
  bool logging;
  bool wifiConnected;
  int32_t wifiRssi;
};

class FirebaseBridge {
 public:
  bool begin();
  void submit(const LiveTelemetrySnapshot& snapshot);
  bool isAuthenticated();
  int lastHttpStatus();

 private:
  static void workerTaskEntry(void* context);
  void workerTask();

  bool ensureAuthenticated();
  bool signInWithPassword();
  bool refreshIdToken();
  bool publish(const LiveTelemetrySnapshot& snapshot);
  bool tokenNeedsRefresh() const;
  void waitForLatest(LiveTelemetrySnapshot& snapshot, uint32_t delayMs);
  void noteRetry();
  void resetRetry();

  QueueHandle_t snapshotQueue_ = nullptr;
  TaskHandle_t workerTaskHandle_ = nullptr;
  volatile bool started_ = false;
  volatile bool authenticated_ = false;
  volatile int lastHttpStatus_ = 0;

  String idToken_;
  String refreshToken_;
  uint32_t tokenIssuedAtMs_ = 0;
  uint32_t tokenLifetimeSeconds_ = 0;
  uint32_t lastPublishMs_ = 0;
  uint32_t retryDelayMs_ = 1000;
};
