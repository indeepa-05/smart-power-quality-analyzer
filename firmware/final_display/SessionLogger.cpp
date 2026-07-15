#include "SessionLogger.h"

#include <esp32-hal-psram.h>
#include <esp_heap_caps.h>
#include <esp_system.h>

namespace {

constexpr uint32_t kWorkerStackSizeBytes = 8192U;
constexpr UBaseType_t kWorkerPriority = 1U;
constexpr uint32_t kRecordsPerWorkerBatch = 8U;
constexpr uint32_t kEarlyFlushPercent = 80U;
constexpr uint32_t kEarlyFlushOccupancy =
    (SESSION_FIFO_CAPACITY * kEarlyFlushPercent) / 100U;
constexpr uint16_t kStm32PacketFormatVersion = 1U;
constexpr uint16_t kStage2cRecordFlags = 0U;
constexpr uint32_t kWorkerNotification = 1U;

static_assert(kEarlyFlushOccupancy == 560U,
              "The 80 percent early-flush threshold must be 560 records");
static_assert(SESSION_PACKET_BYTES == FLASH_RECORD_PAYLOAD_BYTES,
              "FIFO packets must exactly match flash-record payloads");

#if SESSION_LOGGER_DEBUG
void printUint64(uint64_t value) {
  Serial.printf("%llu", static_cast<unsigned long long>(value));
}
#endif

}  // namespace

bool SessionLogger::begin(SessionStorage& storage) {
  portENTER_CRITICAL(&mux_);
  if (initialized_) {
    const bool sameStorage = storage_ == &storage;
    portEXIT_CRITICAL(&mux_);
    return sameStorage;
  }
  storage_ = &storage;
  portEXIT_CRITICAL(&mux_);

  if (!storage.isAvailable()) {
    portENTER_CRITICAL(&mux_);
    state_ = SessionLoggerState::Error;
    lastError_ = SessionLoggerError::STORAGE_NOT_AVAILABLE;
    portEXIT_CRITICAL(&mux_);
    Serial.println("Session logger error: pqlog storage is unavailable");
    return false;
  }

  const bool psramAvailable = psramFound();
  portENTER_CRITICAL(&mux_);
  psramAvailable_ = psramAvailable;
  portEXIT_CRITICAL(&mux_);

  if (!psramAvailable) {
    portENTER_CRITICAL(&mux_);
    state_ = SessionLoggerState::Error;
    lastError_ = SessionLoggerError::PSRAM_NOT_AVAILABLE;
    portEXIT_CRITICAL(&mux_);
    Serial.println("Session logger error: PSRAM is unavailable");
    return false;
  }

  if (!fifo_.begin(SESSION_FIFO_CAPACITY)) {
    portENTER_CRITICAL(&mux_);
    state_ = SessionLoggerState::Error;
    lastError_ = SessionLoggerError::PSRAM_ALLOCATION_FAILED;
    portEXIT_CRITICAL(&mux_);
    Serial.println("Session logger error: PSRAM FIFO allocation failed");
    return false;
  }

  packetCopyBuffer_ = static_cast<uint8_t*>(heap_caps_malloc(
      SESSION_PACKET_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  encodedRecordBuffer_ = static_cast<uint8_t*>(heap_caps_malloc(
      FLASH_RECORD_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  readbackBuffer_ = static_cast<uint8_t*>(heap_caps_malloc(
      FLASH_RECORD_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

  if (packetCopyBuffer_ == nullptr || encodedRecordBuffer_ == nullptr ||
      readbackBuffer_ == nullptr) {
    releaseWorkerBuffers();
    portENTER_CRITICAL(&mux_);
    state_ = SessionLoggerState::Error;
    lastError_ = SessionLoggerError::WORKER_BUFFER_ALLOCATION_FAILED;
    portEXIT_CRITICAL(&mux_);
    Serial.println("Session logger error: storage worker buffer allocation failed");
    return false;
  }

  uint32_t bootId = esp_random();
  if (bootId == 0U) {
    bootId = 1U;
  }

  portENTER_CRITICAL(&mux_);
  clearSessionCountersLocked();
  bootId_ = bootId;
  state_ = SessionLoggerState::Idle;
  lastError_ = SessionLoggerError::NONE;
  portEXIT_CRITICAL(&mux_);

  BaseType_t workerCore = tskNO_AFFINITY;
#if !CONFIG_FREERTOS_UNICORE
  const BaseType_t setupCore = xPortGetCoreID();
  workerCore = setupCore == 0 ? 1 : 0;
#endif

  const BaseType_t taskResult = xTaskCreatePinnedToCore(
      workerTaskEntry,
      "StorageWorker",
      kWorkerStackSizeBytes,
      this,
      kWorkerPriority,
      &workerTaskHandle_,
      workerCore);
  if (taskResult != pdPASS) {
    workerTaskHandle_ = nullptr;
    releaseWorkerBuffers();
    portENTER_CRITICAL(&mux_);
    state_ = SessionLoggerState::Error;
    lastError_ = SessionLoggerError::WORKER_TASK_CREATION_FAILED;
    portEXIT_CRITICAL(&mux_);
    Serial.println("Session logger error: storage worker creation failed");
    return false;
  }

  portENTER_CRITICAL(&mux_);
  initialized_ = true;
  portEXIT_CRITICAL(&mux_);

#if SESSION_LOGGER_DEBUG
  Serial.printf(
      "Session logger initialized: FIFO %u, worker stack %u, priority %u, core %d\n",
      static_cast<unsigned>(SESSION_FIFO_CAPACITY),
      static_cast<unsigned>(kWorkerStackSizeBytes),
      static_cast<unsigned>(kWorkerPriority),
      static_cast<int>(workerCore));
#endif
  return true;
}

bool SessionLogger::startSession(uint32_t flushIntervalSeconds) {
  if (!isSupportedInterval(flushIntervalSeconds)) {
    setError(SessionLoggerError::INVALID_INTERVAL);
    return false;
  }

  portENTER_CRITICAL(&mux_);
  const bool canStart = initialized_ && storage_ != nullptr &&
      (state_ == SessionLoggerState::Idle ||
       state_ == SessionLoggerState::StoppedStored ||
       state_ == SessionLoggerState::StorageFull);
  portEXIT_CRITICAL(&mux_);

  if (!canStart) {
    setError(SessionLoggerError::INVALID_STATE);
    return false;
  }
  if (!storage_->isAvailable()) {
    setError(SessionLoggerError::STORAGE_NOT_AVAILABLE);
    return false;
  }

  // Starting a new Stage 2C session explicitly discards any retained RAM
  // records from the prior stopped/full session. Flash is not touched here.
  if (!fifo_.reset()) {
    setError(SessionLoggerError::FIFO_BUSY);
    return false;
  }

  const SessionStorageError prepareResult =
      storage_->prepareNewSession();
  if (prepareResult != SessionStorageError::None) {
    setError(SessionLoggerError::STORAGE_PREPARE_FAILED);
    return false;
  }

  portENTER_CRITICAL(&mux_);
  clearSessionCountersLocked();
  sessionId_ = nextSessionId_++;
  selectedIntervalSeconds_ = flushIntervalSeconds;
  nextFlushDeadlineMs_ =
      millis() + flushIntervalSeconds * 1000U;
  state_ = SessionLoggerState::Active;
  stopDrainComplete_ = false;
  earlyFlushNotified_ = false;
  lastError_ = SessionLoggerError::NONE;
  portEXIT_CRITICAL(&mux_);

  notifyWorker();

#if SESSION_LOGGER_DEBUG
  Serial.print("Session logger started append-only session ");
  printUint64(sessionId_);
  Serial.printf(" with flush interval %u seconds\n",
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

  if (state_ == SessionLoggerState::StorageFull ||
      state_ == SessionLoggerState::ErrorIncomplete) {
    // These packets were not offered while ACTIVE, but count them as dropped
    // so post-terminal data loss remains visible without changing the
    // historical meaning of validPacketsOffered.
    ++droppedPacketCount_;
    lastError_ = state_ == SessionLoggerState::StorageFull
                     ? SessionLoggerError::STORAGE_FULL
                     : lastError_;
    portEXIT_CRITICAL(&mux_);
    return false;
  }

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
  const uint64_t logicalRecordIndex =
      nextGlobalLogicalRecordIndex_;
  portEXIT_CRITICAL(&mux_);

  const RamPacketFifo::PushResult result = fifo_.push(
      packetBytes,
      packetLength,
      captureTimestampUs,
      logicalRecordIndex,
      stm32Sequence);

  bool accepted = false;
  portENTER_CRITICAL(&mux_);
  const bool terminalState =
      state_ == SessionLoggerState::StorageFull ||
      state_ == SessionLoggerState::ErrorIncomplete;
  if (result == RamPacketFifo::PushResult::ACCEPTED) {
    ++acceptedPacketCount_;
    ++nextGlobalLogicalRecordIndex_;
    accepted = true;

    if (!hasRecords_) {
      hasRecords_ = true;
      firstStm32Sequence_ = stm32Sequence;
      firstLogicalRecordIndex_ = logicalRecordIndex;
    }
    lastStm32Sequence_ = stm32Sequence;
    lastLogicalRecordIndex_ = logicalRecordIndex;
  } else if (result == RamPacketFifo::PushResult::FULL) {
    ++droppedPacketCount_;
    if (!terminalState) {
      lastError_ = SessionLoggerError::FIFO_FULL;
    }
  } else if (result == RamPacketFifo::PushResult::BUSY) {
    ++droppedPacketCount_;
    if (!terminalState) {
      lastError_ = SessionLoggerError::FIFO_BUSY;
    }
  } else {
    if (!terminalState) {
      lastError_ = SessionLoggerError::NULL_PACKET;
    }
  }
  portEXIT_CRITICAL(&mux_);

  if (!accepted) {
    return false;
  }

  const RamPacketFifo::Status fifoStatus = fifo_.getStatus();
  if (fifoStatus.occupancy >= kEarlyFlushOccupancy) {
    bool shouldNotify = false;
    portENTER_CRITICAL(&mux_);
    if (state_ == SessionLoggerState::Active &&
        !earlyFlushNotified_) {
      earlyFlushNotified_ = true;
      shouldNotify = true;
    }
    portEXIT_CRITICAL(&mux_);
    if (shouldNotify) {
      notifyWorker();
    }
  }
  return true;
}

bool SessionLogger::stopSession() {
  portENTER_CRITICAL(&mux_);
  if (state_ != SessionLoggerState::Active) {
    lastError_ = SessionLoggerError::INVALID_STATE;
    portEXIT_CRITICAL(&mux_);
    return false;
  }

  // Stop accepting immediately. The UI returns now; the worker owns the drain.
  state_ = SessionLoggerState::Stopping;
  stopDrainComplete_ = false;
  portEXIT_CRITICAL(&mux_);
  notifyWorker();
  return true;
}

bool SessionLogger::resetStoppedSession() {
  portENTER_CRITICAL(&mux_);
  const bool canReset = initialized_ &&
      (state_ == SessionLoggerState::StoppedStored ||
       state_ == SessionLoggerState::StorageFull ||
       state_ == SessionLoggerState::ErrorIncomplete);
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
  selectedIntervalSeconds_ = 0U;
  state_ = SessionLoggerState::Idle;
  stopDrainComplete_ = false;
  earlyFlushNotified_ = false;
  lastError_ = SessionLoggerError::NONE;
  portEXIT_CRITICAL(&mux_);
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
  status.stopDrainComplete = stopDrainComplete_;
  status.lastError = lastError_;
  portEXIT_CRITICAL(&mux_);

  const RamPacketFifo::Status fifoStatus = fifo_.getStatus();
  status.fifoCapacity = fifoStatus.capacity;
  status.fifoOccupancy = fifoStatus.occupancy;
  status.fifoHighWaterMark = fifoStatus.highWaterMark;

  if (storage_ != nullptr) {
    const SessionStorageStatus storageStatus = storage_->getStatus();
    status.storageAvailable = storageStatus.available;
    status.storageFull = storageStatus.storageFull;
    status.storedRecordCount = storageStatus.storedRecordCount;
    status.unstoredPacketCount =
        status.acceptedPacketCount >= status.storedRecordCount
            ? status.acceptedPacketCount - status.storedRecordCount
            : 0U;
    status.flashEraseFailureCount =
        storageStatus.flashEraseFailureCount;
    status.flashWriteFailureCount =
        storageStatus.flashWriteFailureCount;
    status.flashReadFailureCount =
        storageStatus.flashReadFailureCount;
    status.codecValidationFailureCount =
        storageStatus.codecValidationFailureCount;
    status.currentDataSegment = storageStatus.currentDataSegment;
    status.currentSlotInSegment = storageStatus.currentSlotInSegment;
    status.nextPartitionRelativeWriteOffset =
        storageStatus.nextPartitionRelativeWriteOffset;
    status.bytesWritten = storageStatus.bytesWritten;
    status.maximumRecords = storageStatus.maximumRecords;
  }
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
  return fifo_.copyPacketBytes(ordinal, destination, destinationLength);
}

bool SessionLogger::packetBytesEqual(
    uint32_t ordinal,
    const uint8_t* expected,
    size_t expectedLength) const {
  return fifo_.packetBytesEqual(ordinal, expected, expectedLength);
}

void SessionLogger::workerTaskEntry(void* context) {
  static_cast<SessionLogger*>(context)->workerTask();
}

void SessionLogger::workerTask() {
  for (;;) {
    SessionLoggerState state;
    uint32_t deadlineMs;

    portENTER_CRITICAL(&mux_);
    state = state_;
    deadlineMs = nextFlushDeadlineMs_;
    portEXIT_CRITICAL(&mux_);

    TickType_t waitTicks = portMAX_DELAY;
    if (state == SessionLoggerState::Active) {
      const int32_t remainingMs =
          static_cast<int32_t>(deadlineMs - millis());
      if (remainingMs <= 0) {
        waitTicks = 0;
      } else {
        waitTicks = pdMS_TO_TICKS(static_cast<uint32_t>(remainingMs));
        if (waitTicks == 0) {
          waitTicks = 1;
        }
      }
    } else if (state == SessionLoggerState::Stopping) {
      waitTicks = 0;
    }

    uint32_t notificationValue = 0U;
    xTaskNotifyWait(0U,
                    UINT32_MAX,
                    &notificationValue,
                    waitTicks);

    portENTER_CRITICAL(&mux_);
    state = state_;
    deadlineMs = nextFlushDeadlineMs_;
    portEXIT_CRITICAL(&mux_);

    if (state == SessionLoggerState::Active) {
      const RamPacketFifo::Status fifoStatus = fifo_.getStatus();
      const bool deadlineReached =
          static_cast<int32_t>(millis() - deadlineMs) >= 0;
      if (!deadlineReached &&
          fifoStatus.occupancy < kEarlyFlushOccupancy) {
        continue;
      }

      if (!drainRecords(fifoStatus.occupancy)) {
        continue;
      }

      portENTER_CRITICAL(&mux_);
      if (state_ == SessionLoggerState::Active) {
        nextFlushDeadlineMs_ =
            millis() + selectedIntervalSeconds_ * 1000U;
        earlyFlushNotified_ = false;
      }
      portEXIT_CRITICAL(&mux_);
      continue;
    }

    if (state == SessionLoggerState::Stopping) {
      const RamPacketFifo::Status fifoStatus = fifo_.getStatus();
      if (fifoStatus.occupancy > 0U &&
          !drainRecords(fifoStatus.occupancy)) {
        continue;
      }
      finishStopIfDrained();
    }
  }
}

bool SessionLogger::drainRecords(uint32_t recordLimit) {
  for (uint32_t processed = 0U; processed < recordLimit; ++processed) {
    RamPacketRecordMetadata metadata{};
    RamPacketFifo::ConsumerToken token{};
    const RamPacketFifo::ConsumeResult copyResult = fifo_.copyOldest(
        packetCopyBuffer_, SESSION_PACKET_BYTES, metadata, token);

    if (copyResult == RamPacketFifo::ConsumeResult::Empty) {
      return true;
    }
    if (copyResult != RamPacketFifo::ConsumeResult::Copied) {
      portENTER_CRITICAL(&mux_);
      state_ = SessionLoggerState::ErrorIncomplete;
      stopDrainComplete_ = false;
      lastError_ = SessionLoggerError::FIFO_CONSUMER_ERROR;
      portEXIT_CRITICAL(&mux_);
      Serial.println("Session logger error: FIFO consumer reservation failed");
      return false;
    }

    uint64_t sessionId;
    uint32_t bootId;
    portENTER_CRITICAL(&mux_);
    sessionId = sessionId_;
    bootId = bootId_;
    portEXIT_CRITICAL(&mux_);

    const SessionStorageError storageResult = storage_->appendRecord(
        packetCopyBuffer_,
        SESSION_PACKET_BYTES,
        sessionId,
        metadata.logicalRecordIndex,
        metadata.captureTimestampUs,
        metadata.stm32Sequence,
        kStm32PacketFormatVersion,
        kStage2cRecordFlags,
        bootId,
        encodedRecordBuffer_,
        FLASH_RECORD_BYTES,
        readbackBuffer_,
        FLASH_RECORD_BYTES);

    if (storageResult != SessionStorageError::None) {
      bool leaseRecovered = fifo_.cancelOldest(token);
      if (!leaseRecovered) {
        leaseRecovered = fifo_.recoverOldestLease();
      }
      if (!leaseRecovered) {
        portENTER_CRITICAL(&mux_);
        state_ = SessionLoggerState::ErrorIncomplete;
        stopDrainComplete_ = false;
        lastError_ = SessionLoggerError::FIFO_CONSUMER_ERROR;
        portEXIT_CRITICAL(&mux_);
        Serial.println(
            "Session logger error: FIFO lease recovery failed after storage error");
        return false;
      }
      if (storageResult == SessionStorageError::StorageFull) {
        transitionToStorageFull();
      } else {
        transitionToStorageError(storageResult);
      }
      return false;
    }

    if (!fifo_.commitOldest(token)) {
      const bool leaseRecovered = fifo_.recoverOldestLease();
      portENTER_CRITICAL(&mux_);
      state_ = SessionLoggerState::ErrorIncomplete;
      stopDrainComplete_ = false;
      lastError_ = SessionLoggerError::FIFO_CONSUMER_ERROR;
      portEXIT_CRITICAL(&mux_);
      Serial.println(
          "Session logger error: durable record could not be removed from FIFO");
      if (!leaseRecovered) {
        Serial.println(
            "Session logger error: FIFO consumer lease recovery failed");
      }
      return false;
    }

    if (storage_->getStatus().storageFull) {
      transitionToStorageFull();
      return false;
    }

    if ((processed + 1U) % kRecordsPerWorkerBatch == 0U) {
      vTaskDelay(1);
    }
  }
  return true;
}

void SessionLogger::finishStopIfDrained() {
  if (fifo_.getStatus().occupancy != 0U) {
    return;
  }

  if (!storage_->flush()) {
    transitionToStorageError(storage_->getStatus().lastError);
    return;
  }

  portENTER_CRITICAL(&mux_);
  if (state_ == SessionLoggerState::Stopping) {
    state_ = SessionLoggerState::StoppedStored;
    stopDrainComplete_ = true;
    earlyFlushNotified_ = false;
    lastError_ = SessionLoggerError::NONE;
  }
  portEXIT_CRITICAL(&mux_);
}

void SessionLogger::transitionToStorageFull() {
  portENTER_CRITICAL(&mux_);
  state_ = SessionLoggerState::StorageFull;
  // Storage-full is terminal but is not a successfully completed Stop drain.
  // An already-reserved producer may also publish one final RAM record.
  stopDrainComplete_ = false;
  earlyFlushNotified_ = false;
  lastError_ = SessionLoggerError::STORAGE_FULL;
  portEXIT_CRITICAL(&mux_);
  Serial.println("Session logger stopped: pqlog append area is full");
}

void SessionLogger::transitionToStorageError(SessionStorageError error) {
  portENTER_CRITICAL(&mux_);
  state_ = SessionLoggerState::ErrorIncomplete;
  stopDrainComplete_ = false;
  earlyFlushNotified_ = false;
  lastError_ = mapStorageError(error);
  portEXIT_CRITICAL(&mux_);
}

void SessionLogger::notifyWorker() {
  if (workerTaskHandle_ != nullptr) {
    xTaskNotify(workerTaskHandle_, kWorkerNotification, eSetBits);
  }
}

void SessionLogger::releaseWorkerBuffers() {
  if (packetCopyBuffer_ != nullptr) {
    heap_caps_free(packetCopyBuffer_);
    packetCopyBuffer_ = nullptr;
  }
  if (encodedRecordBuffer_ != nullptr) {
    heap_caps_free(encodedRecordBuffer_);
    encodedRecordBuffer_ = nullptr;
  }
  if (readbackBuffer_ != nullptr) {
    heap_caps_free(readbackBuffer_);
    readbackBuffer_ = nullptr;
  }
}

bool SessionLogger::isSupportedInterval(uint32_t seconds) {
  return seconds == 1U || seconds == 5U ||
         seconds == 10U || seconds == 60U;
}

SessionLoggerError SessionLogger::mapStorageError(
    SessionStorageError error) {
  switch (error) {
    case SessionStorageError::StorageFull:
      return SessionLoggerError::STORAGE_FULL;
    case SessionStorageError::FlashEraseFailed:
      return SessionLoggerError::FLASH_ERASE_FAILED;
    case SessionStorageError::FlashWriteFailed:
    case SessionStorageError::CommitWriteFailed:
      return SessionLoggerError::FLASH_WRITE_FAILED;
    case SessionStorageError::FlashReadFailed:
      return SessionLoggerError::FLASH_READ_FAILED;
    case SessionStorageError::CodecEncodeFailed:
      return SessionLoggerError::CODEC_ENCODE_FAILED;
    case SessionStorageError::ReadbackValidationFailed:
      return SessionLoggerError::CODEC_VALIDATION_FAILED;
    case SessionStorageError::MetadataMismatch:
      return SessionLoggerError::STORAGE_METADATA_MISMATCH;
    case SessionStorageError::None:
      return SessionLoggerError::NONE;
    default:
      return SessionLoggerError::STORAGE_PREPARE_FAILED;
  }
}

void SessionLogger::setError(SessionLoggerError error) {
  portENTER_CRITICAL(&mux_);
  lastError_ = error;
  portEXIT_CRITICAL(&mux_);
}

void SessionLogger::clearSessionCountersLocked() {
  validPacketsOffered_ = 0U;
  acceptedPacketCount_ = 0U;
  droppedPacketCount_ = 0U;
  invalidLengthRejectionCount_ = 0U;
  firstStm32Sequence_ = 0U;
  lastStm32Sequence_ = 0U;
  firstLogicalRecordIndex_ = 0U;
  lastLogicalRecordIndex_ = 0U;
  hasRecords_ = false;
}

#if SESSION_LOGGER_DEBUG
void SessionLogger::printDebugSummary() const {
  const SessionLoggerStatus status = getStatus();
  Serial.print("Session logger session: ");
  printUint64(status.sessionId);
  Serial.print(", accepted/stored/dropped: ");
  printUint64(status.acceptedPacketCount);
  Serial.print("/");
  printUint64(status.storedRecordCount);
  Serial.print("/");
  printUint64(status.droppedPacketCount);
  Serial.printf(", FIFO %u/%u, state %u, error %u\n",
                static_cast<unsigned>(status.fifoOccupancy),
                static_cast<unsigned>(status.fifoCapacity),
                static_cast<unsigned>(status.state),
                static_cast<unsigned>(status.lastError));
}
#endif
