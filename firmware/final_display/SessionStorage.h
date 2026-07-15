#pragma once

#include <Arduino.h>
#include <esp_partition.h>
#include <freertos/FreeRTOS.h>

#include "FlashRecordCodec.h"

#ifndef SESSION_STORAGE_DEBUG
#define SESSION_STORAGE_DEBUG 0
#endif

constexpr uint32_t SESSION_STORAGE_PARTITION_BYTES = 0x00C00000U;
constexpr uint32_t SESSION_STORAGE_RESERVED_BYTES = 0x00010000U;
constexpr uint32_t SESSION_STORAGE_SEGMENT_BYTES = 0x00010000U;
constexpr uint32_t SESSION_STORAGE_SEGMENT_HEADER_BYTES = 128U;
constexpr uint32_t SESSION_STORAGE_RECORDS_PER_SEGMENT = 14U;
constexpr uint32_t SESSION_STORAGE_DATA_SEGMENTS = 191U;
constexpr uint32_t SESSION_STORAGE_MAX_RECORDS = 2674U;

static_assert(SESSION_STORAGE_RESERVED_BYTES == SESSION_STORAGE_SEGMENT_BYTES,
              "The first 64 KiB pqlog segment is reserved for metadata");
static_assert(
    (SESSION_STORAGE_PARTITION_BYTES / SESSION_STORAGE_SEGMENT_BYTES) - 1U ==
        SESSION_STORAGE_DATA_SEGMENTS,
    "pqlog must contain exactly 191 Stage 2C data segments");
static_assert(SESSION_STORAGE_SEGMENT_HEADER_BYTES +
                      SESSION_STORAGE_RECORDS_PER_SEGMENT *
                          FLASH_RECORD_BYTES ==
                  0x0000F2E0U,
              "Fourteen records must end at segment offset 0xF2E0");
static_assert(SESSION_STORAGE_SEGMENT_HEADER_BYTES +
                      (SESSION_STORAGE_RECORDS_PER_SEGMENT + 1U) *
                          FLASH_RECORD_BYTES >
                  SESSION_STORAGE_SEGMENT_BYTES,
              "A fifteenth record must not fit in a data segment");
static_assert(SESSION_STORAGE_DATA_SEGMENTS *
                      SESSION_STORAGE_RECORDS_PER_SEGMENT ==
                  SESSION_STORAGE_MAX_RECORDS,
              "Stage 2C maximum record count must be 2674");
static_assert(FLASH_RECORD_COMMIT_OFFSET + 4U == FLASH_RECORD_BYTES,
              "The commit marker must be the final four record bytes");

enum class SessionStorageError : uint8_t {
  None = 0,
  PartitionNotFound,
  AddressMismatch,
  SizeMismatch,
  EndAddressMismatch,
  EncryptedPartitionUnsupported,
  NotPrepared,
  NullArgument,
  BufferTooShort,
  GeometryOutOfBounds,
  StorageFull,
  CodecEncodeFailed,
  FlashEraseFailed,
  FlashWriteFailed,
  CommitWriteFailed,
  FlashReadFailed,
  ReadbackValidationFailed,
  MetadataMismatch
};

struct SessionStorageStatus {
  bool found;
  bool available;
  bool prepared;
  bool storageFull;
  char partitionLabel[17];
  uint8_t type;
  uint8_t subtype;
  uint32_t address;
  uint32_t size;
  uint64_t endAddress;
  uint32_t currentDataSegment;
  uint32_t currentSlotInSegment;
  uint32_t nextPartitionRelativeWriteOffset;
  uint32_t maximumRecords;
  uint32_t erasedSegmentCount;
  uint64_t storedRecordCount;
  uint64_t bytesWritten;
  uint64_t flashEraseFailureCount;
  uint64_t flashWriteFailureCount;
  uint64_t flashReadFailureCount;
  uint64_t codecValidationFailureCount;
  int32_t lastEspError;
  SessionStorageError validationError;
  SessionStorageError lastError;
  FlashRecordCodecError lastCodecError;
};

class SessionStorage {
 public:
  // Stage 2C limitations: this backend retains one append-only session only.
  // A new prepare lazily overwrites the previous test session by erasing data
  // segments as they are reused. There is no circular overwrite, persistent
  // metadata journal, reboot recovery, Push Sync, or power-loss guarantee yet.
  bool begin();
  bool isAvailable() const;
  SessionStorageError prepareNewSession();

  SessionStorageError appendRecord(
      const uint8_t* packetBytes,
      uint32_t packetLength,
      uint64_t sessionId,
      uint64_t logicalRecordIndex,
      uint64_t captureTimestampUs,
      uint32_t stm32Sequence,
      uint16_t packetFormatVersion,
      uint16_t flags,
      uint32_t bootId,
      uint8_t* encodedRecordBuffer,
      uint32_t encodedRecordBufferLength,
      uint8_t* readbackBuffer,
      uint32_t readbackBufferLength);

  SessionStorageError readRecord(uint32_t sessionRecordIndex,
                                 uint8_t* destination,
                                 uint32_t destinationLength);

  // esp_partition_* operations are synchronous in Stage 2C, so there is no
  // additional write cache to flush. This reports whether the append state is
  // still usable without touching flash.
  bool flush() const;

  SessionStorageStatus getStatus() const;

 private:
  static uint32_t segmentOffset(uint32_t dataSegmentIndex);
  static uint32_t recordOffset(uint32_t dataSegmentIndex,
                               uint32_t slotInSegment);
  bool rangeInsidePartition(uint32_t offset, uint32_t length) const;
  bool recordRangeInsideSegment(uint32_t dataSegmentIndex,
                                uint32_t slotInSegment,
                                uint32_t offset) const;
  void setLastError(SessionStorageError error,
                    FlashRecordCodecError codecError =
                        FlashRecordCodecError::Ok);
  void failAppend(SessionStorageError error,
                  FlashRecordCodecError codecError =
                      FlashRecordCodecError::Ok);

  const esp_partition_t* partition_ = nullptr;
  bool begun_ = false;
  bool segmentErased_[SESSION_STORAGE_DATA_SEGMENTS]{};
  SessionStorageStatus status_{};
  mutable portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
};
