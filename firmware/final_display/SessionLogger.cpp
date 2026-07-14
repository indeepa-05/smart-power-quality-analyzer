#include "SessionLogger.h"

#include <esp32-hal-psram.h>
#include <esp_heap_caps.h>

namespace {

#if SESSION_LOGGER_DEBUG
void printUint64(uint64_t value) {
  Serial.printf("%llu", static_cast<unsigned long long>(value));
}
#endif

}  // namespace

bool SessionLogger::begin() {
  portENTER_CRITICAL(&mux_);
  if (initialized_) {
    portEXIT_CRITICAL(&mux_);
    return true;
  }
  portEXIT_CRITICAL(&mux_);

  const bool available = psramFound();

  portENTER_CRITICAL(&mux_);
  psramAvailable_ = available;
  portEXIT_CRITICAL(&mux_);

#if SESSION_LOGGER_DEBUG
  Serial.printf("Session logger PSRAM: %s\n",
                available ? "available" : "not available");
  Serial.printf("Session logger PSRAM total/free: %u/%u bytes\n",
                static_cast<unsigned>(
                    heap_caps_get_total_size(MALLOC_CAP_SPIRAM)),
                static_cast<unsigned>(
                    heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
#endif

  if (!available) {
    setError(SessionLoggerError::PSRAM_NOT_AVAILABLE);
    portENTER_CRITICAL(&mux_);
    state_ = SessionLoggerState::Error;
    portEXIT_CRITICAL(&mux_);
    return false;
  }

  if (!fifo_.begin(SESSION_FIFO_CAPACITY)) {
    setError(SessionLoggerError::PSRAM_ALLOCATION_FAILED);
    portENTER_CRITICAL(&mux_);
    state_ = SessionLoggerState::Error;
    portEXIT_CRITICAL(&mux_);
#if SESSION_LOGGER_DEBUG
    Serial.printf("Session logger PSRAM allocation failed: %u slots, %u bytes\n",
                  static_cast<unsigned>(SESSION_FIFO_CAPACITY),
                  static_cast<unsigned>(SESSION_FIFO_ALLOCATION_BYTES));
#endif
    return false;
  }

  portENTER_CRITICAL(&mux_);
  clearSessionCountersLocked();
  initialized_ = true;
  state_ = SessionLoggerState::Idle;
  lastError_ = SessionLoggerError::NONE;
  portEXIT_CRITICAL(&mux_);

#if SESSION_LOGGER_DEBUG
  Serial.printf("Session logger initialized: %u slots, %u bytes\n",
                static_cast<unsigned>(SESSION_FIFO_CAPACITY),
                static_cast<unsigned>(fifo_.allocatedBytes()));
  Serial.printf("Session logger PSRAM free after allocation: %u bytes\n",
                static_cast<unsigned>(
                    heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
#endif
  return true;
}

bool SessionLogger::startSession(uint32_t flushIntervalSeconds) {
  if (!isSupportedInterval(flushIntervalSeconds)) {
    setError(SessionLoggerError::INVALID_INTERVAL);
    return false;
  }

  portENTER_CRITICAL(&mux_);
  const bool canStart =
      initialized_ && state_ == SessionLoggerState::Idle;
  portEXIT_CRITICAL(&mux_);

  if (!canStart) {
    setError(SessionLoggerError::INVALID_STATE);
    return false;
  }

  if (!fifo_.reset()) {
    setError(SessionLoggerError::FIFO_BUSY);
    return false;
  }

  portENTER_CRITICAL(&mux_);
  clearSessionCountersLocked();
  sessionId_ = nextSessionId_++;
  selectedIntervalSeconds_ = flushIntervalSeconds;
  state_ = SessionLoggerState::Active;
  lastError_ = SessionLoggerError::NONE;
  portEXIT_CRITICAL(&mux_);

#if SESSION_LOGGER_DEBUG
  Serial.print("Session logger started RAM-only session ");
  printUint64(sessionId_);
  Serial.printf(" with interval %u seconds\n",
                static_cast<unsigned>(flushIntervalSeconds));
#endif
  return true;
}

bool SessionLogger::submitValidatedPacket(
    const uint8_t* packetBytes,
    size_t packetLength,
    uint32_t stm32Sequence,
    uint64_t captureTimestampUs) {
  portENTER_CRITICAL(&mux_);
  if (state_ != SessionLoggerState::Active) {
    portEXIT_CRITICAL(&mux_);
    return false;
  }

  if (packetBytes == nullptr) {
    lastError_ = SessionLoggerError::NULL_PACKET;
    portEXIT_CRITICAL(&mux_);
    return false;
  }

  if (packetLength != SESSION_PACKET_BYTES) {
    ++invalidLengthRejectionCount_;
    lastError_ = SessionLoggerError::INVALID_PACKET_LENGTH;
    portEXIT_CRITICAL(&mux_);
    return false;
  }

  ++validPacketsOffered_;
  const uint64_t logicalRecordIndex = nextLogicalRecordIndex_;
  portEXIT_CRITICAL(&mux_);

  const RamPacketFifo::PushResult result = fifo_.push(
      packetBytes,
      packetLength,
      captureTimestampUs,
      logicalRecordIndex,
      stm32Sequence);

  portENTER_CRITICAL(&mux_);

  if (result == RamPacketFifo::PushResult::ACCEPTED) {
    ++acceptedPacketCount_;
    ++nextLogicalRecordIndex_;

    if (!hasRecords_) {
      hasRecords_ = true;
      firstStm32Sequence_ = stm32Sequence;
      firstLogicalRecordIndex_ = logicalRecordIndex;
    }

    lastStm32Sequence_ = stm32Sequence;
    lastLogicalRecordIndex_ = logicalRecordIndex;
    portEXIT_CRITICAL(&mux_);
    return true;
  }

  if (result == RamPacketFifo::PushResult::FULL) {
    ++droppedPacketCount_;
    lastError_ = SessionLoggerError::FIFO_FULL;
  } else if (result == RamPacketFifo::PushResult::BUSY) {
    ++droppedPacketCount_;
    lastError_ = SessionLoggerError::FIFO_BUSY;
  } else {
    lastError_ = SessionLoggerError::NULL_PACKET;
  }

  const uint64_t dropped = droppedPacketCount_;
  portEXIT_CRITICAL(&mux_);

#if SESSION_LOGGER_DEBUG
  // Bound overflow diagnostics: first drop, then powers of two only.
  if (dropped == 1 || (dropped & (dropped - 1)) == 0) {
    const RamPacketFifo::Status fifoStatus = fifo_.getStatus();
    Serial.print("Session logger dropped packets: ");
    printUint64(dropped);
    Serial.printf(", FIFO %u/%u\n",
                  static_cast<unsigned>(fifoStatus.occupancy),
                  static_cast<unsigned>(fifoStatus.capacity));
  }
#endif
  return false;
}

bool SessionLogger::stopSession() {
  portENTER_CRITICAL(&mux_);

  if (state_ != SessionLoggerState::Active) {
    lastError_ = SessionLoggerError::INVALID_STATE;
    portEXIT_CRITICAL(&mux_);
    return false;
  }

  state_ = SessionLoggerState::StoppedRamOnly;
  portEXIT_CRITICAL(&mux_);

#if SESSION_LOGGER_DEBUG
  Serial.println("Session logger stopped; data remains RAM-only");
  printDebugSummary();
#endif
  return true;
}

bool SessionLogger::resetStoppedSession() {
  portENTER_CRITICAL(&mux_);
  const bool canReset =
      initialized_ && state_ == SessionLoggerState::StoppedRamOnly;
  portEXIT_CRITICAL(&mux_);

  if (!canReset) {
    setError(SessionLoggerError::INVALID_STATE);
    return false;
  }

  if (!fifo_.reset()) {
    setError(SessionLoggerError::FIFO_BUSY);
    return false;
  }

  portENTER_CRITICAL(&mux_);
  clearSessionCountersLocked();
  selectedIntervalSeconds_ = 0;
  state_ = SessionLoggerState::Idle;
  lastError_ = SessionLoggerError::NONE;
  portEXIT_CRITICAL(&mux_);

#if SESSION_LOGGER_DEBUG
  Serial.println("Session logger discarded stopped RAM-only session data");
#endif
  return true;
}

bool SessionLogger::isActive() const {
  portENTER_CRITICAL(&mux_);
  const bool active = state_ == SessionLoggerState::Active;
  portEXIT_CRITICAL(&mux_);
  return active;
}

SessionLoggerStatus SessionLogger::getStatus() const {
  SessionLoggerStatus status{};

  portENTER_CRITICAL(&mux_);
  status.initialized = initialized_;
  status.psramAvailable = psramAvailable_;
  status.hasRecords = hasRecords_;
  status.state = state_;
  status.sessionId = sessionId_;
  status.selectedIntervalSeconds = selectedIntervalSeconds_;
  status.validPacketsOffered = validPacketsOffered_;
  status.acceptedPacketCount = acceptedPacketCount_;
  status.droppedPacketCount = droppedPacketCount_;
  status.invalidLengthRejectionCount = invalidLengthRejectionCount_;
  status.firstStm32Sequence = firstStm32Sequence_;
  status.lastStm32Sequence = lastStm32Sequence_;
  status.firstLogicalRecordIndex = firstLogicalRecordIndex_;
  status.lastLogicalRecordIndex = lastLogicalRecordIndex_;
  status.lastError = lastError_;
  portEXIT_CRITICAL(&mux_);

  const RamPacketFifo::Status fifoStatus = fifo_.getStatus();
  status.fifoCapacity = fifoStatus.capacity;
  status.fifoOccupancy = fifoStatus.occupancy;
  status.fifoHighWaterMark = fifoStatus.highWaterMark;
  return status;
}

bool SessionLogger::getRecordMetadata(
    uint32_t ordinal,
    RamPacketRecordMetadata& metadata) const {
  return fifo_.getRecordMetadata(ordinal, metadata);
}

bool SessionLogger::copyPacketBytes(
    uint32_t ordinal,
    uint8_t* destination,
    size_t destinationLength) const {
  return fifo_.copyPacketBytes(
      ordinal, destination, destinationLength);
}

bool SessionLogger::packetBytesEqual(
    uint32_t ordinal,
    const uint8_t* expected,
    size_t expectedLength) const {
  return fifo_.packetBytesEqual(ordinal, expected, expectedLength);
}

#if SESSION_LOGGER_DEBUG
void SessionLogger::printDebugSummary() const {
  const SessionLoggerStatus status = getStatus();
  Serial.print("Session logger session: ");
  printUint64(status.sessionId);
  Serial.print(", accepted: ");
  printUint64(status.acceptedPacketCount);
  Serial.print(", dropped: ");
  printUint64(status.droppedPacketCount);
  Serial.printf(", FIFO %u/%u, high-water %u, error %u\n",
                static_cast<unsigned>(status.fifoOccupancy),
                static_cast<unsigned>(status.fifoCapacity),
                static_cast<unsigned>(status.fifoHighWaterMark),
                static_cast<unsigned>(status.lastError));
}
#endif

bool SessionLogger::isSupportedInterval(uint32_t seconds) {
  return seconds == 1 || seconds == 5 || seconds == 10 || seconds == 60;
}

void SessionLogger::setError(SessionLoggerError error) {
  portENTER_CRITICAL(&mux_);
  lastError_ = error;
  portEXIT_CRITICAL(&mux_);
}

void SessionLogger::clearSessionCountersLocked() {
  nextLogicalRecordIndex_ = 0;
  validPacketsOffered_ = 0;
  acceptedPacketCount_ = 0;
  droppedPacketCount_ = 0;
  invalidLengthRejectionCount_ = 0;
  firstStm32Sequence_ = 0;
  lastStm32Sequence_ = 0;
  firstLogicalRecordIndex_ = 0;
  lastLogicalRecordIndex_ = 0;
  hasRecords_ = false;
}
