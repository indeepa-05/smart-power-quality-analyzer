#pragma once

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "RamPacketFifo.h"
#include "SessionStorage.h"
#include "SessionTypes.h"

class SessionLogger {
 public:
  bool begin(SessionStorage& storage);
  bool startSession(uint32_t flushIntervalSeconds);
  bool submitValidatedPacket(const uint8_t* packetBytes,
                             size_t packetLength,
                             uint32_t stm32Sequence,
                             uint64_t captureTimestampUs);
  bool stopSession();

  // Explicitly discards any retained RAM records after a stopped, full, or
  // incomplete Stage 2C session. It never erases flash.
  bool resetStoppedSession();

  bool isActive() const;
  SessionLoggerStatus getStatus() const;

  // Read-only test support. Do not call these while the storage worker is
  // consuming records or while resetStoppedSession() runs.
  bool getRecordMetadata(uint32_t ordinal,
                         RamPacketRecordMetadata& metadata) const;
  bool copyPacketBytes(uint32_t ordinal,
                       uint8_t* destination,
                       size_t destinationLength) const;
  bool packetBytesEqual(uint32_t ordinal,
                        const uint8_t* expected,
                        size_t expectedLength) const;

#if SESSION_LOGGER_DEBUG
  void printDebugSummary() const;
#endif

 private:
  static void workerTaskEntry(void* context);
  void workerTask();
  bool drainRecords(uint32_t recordLimit);
  void finishStopIfDrained();
  void transitionToStorageFull();
  void transitionToStorageError(SessionStorageError error);
  void notifyWorker();
  void releaseWorkerBuffers();
  static bool isSupportedInterval(uint32_t seconds);
  static SessionLoggerError mapStorageError(SessionStorageError error);
  void setError(SessionLoggerError error);
  void clearSessionCountersLocked();

  RamPacketFifo fifo_;
  SessionStorage* storage_ = nullptr;
  TaskHandle_t workerTaskHandle_ = nullptr;
  uint8_t* packetCopyBuffer_ = nullptr;
  uint8_t* encodedRecordBuffer_ = nullptr;
  uint8_t* readbackBuffer_ = nullptr;
  bool initialized_ = false;
  bool psramAvailable_ = false;
  bool stopDrainComplete_ = false;
  bool earlyFlushNotified_ = false;
  SessionLoggerState state_ = SessionLoggerState::Disabled;
  SessionLoggerError lastError_ = SessionLoggerError::NONE;
  uint64_t sessionId_ = 0;
  uint64_t nextSessionId_ = 1;
  uint64_t nextGlobalLogicalRecordIndex_ = 0;
  uint32_t selectedIntervalSeconds_ = 0;
  uint32_t nextFlushDeadlineMs_ = 0;
  uint32_t bootId_ = 0;
  uint64_t validPacketsOffered_ = 0;
  uint64_t acceptedPacketCount_ = 0;
  uint64_t droppedPacketCount_ = 0;
  uint64_t invalidLengthRejectionCount_ = 0;
  uint32_t firstStm32Sequence_ = 0;
  uint32_t lastStm32Sequence_ = 0;
  uint64_t firstLogicalRecordIndex_ = 0;
  uint64_t lastLogicalRecordIndex_ = 0;
  bool hasRecords_ = false;
  mutable portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
};
