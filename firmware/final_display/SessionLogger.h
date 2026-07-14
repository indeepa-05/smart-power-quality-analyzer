#pragma once

#include <Arduino.h>
#include <freertos/FreeRTOS.h>

#include "RamPacketFifo.h"
#include "SessionTypes.h"

class SessionLogger {
 public:
  bool begin();
  bool startSession(uint32_t flushIntervalSeconds);
  bool submitValidatedPacket(const uint8_t* packetBytes,
                             size_t packetLength,
                             uint32_t stm32Sequence,
                             uint64_t captureTimestampUs);
  bool stopSession();

  // Stage 1 intentionally preserves stopped RAM data. This explicit call is
  // required before another session may start.
  bool resetStoppedSession();

  bool isActive() const;
  SessionLoggerStatus getStatus() const;

  // Read-only Stage 1 test support. Do not call concurrently with reset.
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
  static bool isSupportedInterval(uint32_t seconds);
  void setError(SessionLoggerError error);
  void clearSessionCountersLocked();

  RamPacketFifo fifo_;
  bool initialized_ = false;
  bool psramAvailable_ = false;
  SessionLoggerState state_ = SessionLoggerState::Disabled;
  SessionLoggerError lastError_ = SessionLoggerError::NONE;
  uint64_t sessionId_ = 0;
  uint64_t nextSessionId_ = 1;
  uint32_t selectedIntervalSeconds_ = 0;
  uint64_t nextLogicalRecordIndex_ = 0;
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
