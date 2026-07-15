#pragma once

#include <Arduino.h>

#ifndef SESSION_LOGGER_DEBUG
#define SESSION_LOGGER_DEBUG 0
#endif

constexpr size_t SESSION_PACKET_BYTES = 4354;
constexpr uint32_t SESSION_FIFO_CAPACITY = 700;
constexpr size_t SESSION_FIFO_SLOT_BYTES = 4376;
constexpr size_t SESSION_FIFO_ALLOCATION_BYTES =
    SESSION_FIFO_CAPACITY * SESSION_FIFO_SLOT_BYTES;

enum class SessionLoggerState : uint8_t {
  Disabled = 0,
  Idle,
  Active,
  Stopping,
  StoppedStored,
  StorageFull,
  ErrorIncomplete,
  Error
};

enum class SessionLoggerError : uint8_t {
  NONE = 0,
  PSRAM_NOT_AVAILABLE,
  PSRAM_ALLOCATION_FAILED,
  INVALID_STATE,
  INVALID_INTERVAL,
  NULL_PACKET,
  INVALID_PACKET_LENGTH,
  FIFO_FULL,
  FIFO_BUSY,
  STORAGE_NOT_AVAILABLE,
  STORAGE_PREPARE_FAILED,
  WORKER_BUFFER_ALLOCATION_FAILED,
  WORKER_TASK_CREATION_FAILED,
  FIFO_CONSUMER_ERROR,
  STORAGE_FULL,
  FLASH_ERASE_FAILED,
  FLASH_WRITE_FAILED,
  FLASH_READ_FAILED,
  CODEC_ENCODE_FAILED,
  CODEC_VALIDATION_FAILED,
  STORAGE_METADATA_MISMATCH
};

struct SessionLoggerStatus {
  bool initialized;
  bool psramAvailable;
  bool storageAvailable;
  bool hasRecords;
  bool storageFull;
  bool stopDrainComplete;
  SessionLoggerState state;
  uint64_t sessionId;
  uint32_t selectedIntervalSeconds;
  uint32_t fifoCapacity;
  uint32_t fifoOccupancy;
  uint32_t fifoHighWaterMark;
  uint64_t validPacketsOffered;
  uint64_t acceptedPacketCount;
  uint64_t droppedPacketCount;
  uint64_t invalidLengthRejectionCount;
  uint64_t storedRecordCount;
  uint64_t unstoredPacketCount;
  uint64_t flashEraseFailureCount;
  uint64_t flashWriteFailureCount;
  uint64_t flashReadFailureCount;
  uint64_t codecValidationFailureCount;
  uint32_t currentDataSegment;
  uint32_t currentSlotInSegment;
  uint32_t nextPartitionRelativeWriteOffset;
  uint64_t bytesWritten;
  uint32_t maximumRecords;
  uint32_t firstStm32Sequence;
  uint32_t lastStm32Sequence;
  uint64_t firstLogicalRecordIndex;
  uint64_t lastLogicalRecordIndex;
  SessionLoggerError lastError;
};

struct RamPacketRecordMetadata {
  uint64_t captureTimestampUs;
  uint64_t logicalRecordIndex;
  uint32_t stm32Sequence;
};

static_assert(sizeof(uint8_t) == 1, "A byte must be 8 bits");
static_assert(sizeof(uint32_t) == 4, "uint32_t must be 32 bits");
static_assert(sizeof(uint64_t) == 8, "uint64_t must be 64 bits");
static_assert(SESSION_FIFO_ALLOCATION_BYTES == 3063200,
              "The 700-slot PSRAM allocation size must remain explicit");
