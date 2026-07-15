#include "SessionStorage.h"

#include <esp_err.h>
#include <freertos/task.h>
#include <string.h>

namespace {

constexpr char kPartitionLabel[] = "pqlog";
constexpr uint8_t kPartitionType = 0x40U;
constexpr uint8_t kPartitionSubtype = 0x00U;
constexpr uint32_t kExpectedAddress = 0x00400000U;
constexpr uint32_t kExpectedSize = SESSION_STORAGE_PARTITION_BYTES;
constexpr uint64_t kExpectedEndAddress = 0x01000000ULL;
constexpr uint32_t kEraseSectorBytes = 4096U;
constexpr uint32_t kEraseSectorsPerSegment =
    SESSION_STORAGE_SEGMENT_BYTES / kEraseSectorBytes;

static_assert(SESSION_STORAGE_RESERVED_BYTES +
                      SESSION_STORAGE_DATA_SEGMENTS *
                          SESSION_STORAGE_SEGMENT_BYTES ==
                  SESSION_STORAGE_PARTITION_BYTES,
              "The reserved and data segments must fill pqlog exactly");
static_assert(kEraseSectorsPerSegment == 16U,
              "Each Stage 2C data segment must contain sixteen erase sectors");
static_assert(SESSION_STORAGE_SEGMENT_BYTES % kEraseSectorBytes == 0U,
              "Data segments must be erase-sector aligned");

#if SESSION_STORAGE_DEBUG
void printStartupReport(const SessionStorageStatus& status) {
  Serial.println("Session storage pqlog startup report:");
  Serial.print("  found: ");
  Serial.println(status.found ? "yes" : "no");
  Serial.printf("  address: 0x%08lX\n",
                static_cast<unsigned long>(status.address));
  Serial.printf("  size: 0x%08lX\n",
                static_cast<unsigned long>(status.size));
  Serial.printf("  end address: 0x%08llX\n",
                static_cast<unsigned long long>(status.endAddress));
  Serial.print("  validation passed: ");
  Serial.println(status.available ? "yes" : "no");
}
#endif

}  // namespace

bool SessionStorage::begin() {
  portENTER_CRITICAL(&mux_);
  if (begun_) {
    const bool available = status_.available;
    portEXIT_CRITICAL(&mux_);
    return available;
  }
  begun_ = true;
  status_ = {};
  status_.maximumRecords = SESSION_STORAGE_MAX_RECORDS;
  status_.nextPartitionRelativeWriteOffset =
      SESSION_STORAGE_RESERVED_BYTES + SESSION_STORAGE_SEGMENT_HEADER_BYTES;
  portEXIT_CRITICAL(&mux_);

  partition_ = esp_partition_find_first(
      static_cast<esp_partition_type_t>(kPartitionType),
      static_cast<esp_partition_subtype_t>(kPartitionSubtype),
      kPartitionLabel);

  if (partition_ == nullptr) {
    portENTER_CRITICAL(&mux_);
    status_.validationError = SessionStorageError::PartitionNotFound;
    status_.lastError = SessionStorageError::PartitionNotFound;
    portEXIT_CRITICAL(&mux_);
    Serial.println("Session storage error: pqlog partition not found");
#if SESSION_STORAGE_DEBUG
    printStartupReport(getStatus());
#endif
    return false;
  }

  SessionStorageStatus discovered = getStatus();
  discovered.found = true;
  strncpy(discovered.partitionLabel,
          partition_->label,
          sizeof(discovered.partitionLabel) - 1U);
  discovered.partitionLabel[sizeof(discovered.partitionLabel) - 1U] = '\0';
  discovered.type = static_cast<uint8_t>(partition_->type);
  discovered.subtype = static_cast<uint8_t>(partition_->subtype);
  discovered.address = partition_->address;
  discovered.size = partition_->size;
  discovered.endAddress =
      static_cast<uint64_t>(partition_->address) + partition_->size;

  const bool addressMatches = discovered.address == kExpectedAddress;
  const bool sizeMatches = discovered.size == kExpectedSize;
  const bool endAddressMatches =
      discovered.endAddress == kExpectedEndAddress;
  const bool encryptionSupported = !partition_->encrypted;

  if (!addressMatches) {
    discovered.validationError = SessionStorageError::AddressMismatch;
    Serial.printf(
        "Session storage error: pqlog address 0x%08lX, expected 0x%08lX\n",
        static_cast<unsigned long>(discovered.address),
        static_cast<unsigned long>(kExpectedAddress));
  }
  if (!sizeMatches) {
    if (discovered.validationError == SessionStorageError::None) {
      discovered.validationError = SessionStorageError::SizeMismatch;
    }
    Serial.printf(
        "Session storage error: pqlog size 0x%08lX, expected 0x%08lX\n",
        static_cast<unsigned long>(discovered.size),
        static_cast<unsigned long>(kExpectedSize));
  }
  if (!endAddressMatches) {
    if (discovered.validationError == SessionStorageError::None) {
      discovered.validationError = SessionStorageError::EndAddressMismatch;
    }
    Serial.printf(
        "Session storage error: pqlog end 0x%08llX, expected 0x%08llX\n",
        static_cast<unsigned long long>(discovered.endAddress),
        static_cast<unsigned long long>(kExpectedEndAddress));
  }
  if (!encryptionSupported) {
    if (discovered.validationError == SessionStorageError::None) {
      discovered.validationError =
          SessionStorageError::EncryptedPartitionUnsupported;
    }
    Serial.println(
        "Session storage error: encrypted pqlog is unsupported by the split commit write");
  }

  discovered.available = addressMatches && sizeMatches &&
                         endAddressMatches && encryptionSupported;
  discovered.lastError = discovered.validationError;

  portENTER_CRITICAL(&mux_);
  status_ = discovered;
  portEXIT_CRITICAL(&mux_);

#if SESSION_STORAGE_DEBUG
  printStartupReport(discovered);
#endif
  return discovered.available;
}

bool SessionStorage::isAvailable() const {
  portENTER_CRITICAL(&mux_);
  const bool available = status_.available;
  portEXIT_CRITICAL(&mux_);
  return available;
}

SessionStorageError SessionStorage::prepareNewSession() {
  portENTER_CRITICAL(&mux_);
  if (!status_.available || partition_ == nullptr) {
    status_.lastError = SessionStorageError::NotPrepared;
    portEXIT_CRITICAL(&mux_);
    return SessionStorageError::NotPrepared;
  }

  // Stage 2C intentionally retains only one session. Starting a new session
  // resets this volatile cursor; old data is overwritten lazily, one complete
  // data segment at a time. The reserved first 64 KiB is never touched.
  memset(segmentErased_, 0, sizeof(segmentErased_));
  status_.prepared = true;
  status_.storageFull = false;
  status_.currentDataSegment = 0U;
  status_.currentSlotInSegment = 0U;
  status_.nextPartitionRelativeWriteOffset =
      recordOffset(0U, 0U);
  status_.erasedSegmentCount = 0U;
  status_.storedRecordCount = 0U;
  status_.bytesWritten = 0U;
  status_.flashEraseFailureCount = 0U;
  status_.flashWriteFailureCount = 0U;
  status_.flashReadFailureCount = 0U;
  status_.codecValidationFailureCount = 0U;
  status_.lastEspError = ESP_OK;
  status_.lastError = SessionStorageError::None;
  status_.lastCodecError = FlashRecordCodecError::Ok;
  portEXIT_CRITICAL(&mux_);

#if SESSION_STORAGE_DEBUG
  Serial.println(
      "Session storage prepared one append-only session; prior data will be lazily overwritten");
#endif
  return SessionStorageError::None;
}

SessionStorageError SessionStorage::appendRecord(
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
    uint32_t readbackBufferLength) {
  if (packetBytes == nullptr || encodedRecordBuffer == nullptr ||
      readbackBuffer == nullptr) {
    failAppend(SessionStorageError::NullArgument);
    return SessionStorageError::NullArgument;
  }
  if (packetLength != FLASH_RECORD_PAYLOAD_BYTES ||
      encodedRecordBufferLength < FLASH_RECORD_BYTES ||
      readbackBufferLength < FLASH_RECORD_BYTES) {
    failAppend(SessionStorageError::BufferTooShort);
    return SessionStorageError::BufferTooShort;
  }

  portENTER_CRITICAL(&mux_);
  if (!status_.available || !status_.prepared || partition_ == nullptr) {
    status_.lastError = SessionStorageError::NotPrepared;
    portEXIT_CRITICAL(&mux_);
    return SessionStorageError::NotPrepared;
  }
  if (status_.storedRecordCount >= SESSION_STORAGE_MAX_RECORDS ||
      status_.currentDataSegment >= SESSION_STORAGE_DATA_SEGMENTS) {
    status_.storageFull = true;
    status_.prepared = false;
    status_.lastError = SessionStorageError::StorageFull;
    portEXIT_CRITICAL(&mux_);
    return SessionStorageError::StorageFull;
  }

  const uint32_t dataSegmentIndex = status_.currentDataSegment;
  const uint32_t slotInSegment = status_.currentSlotInSegment;
  const uint32_t writeOffset =
      recordOffset(dataSegmentIndex, slotInSegment);
  const bool segmentNeedsErase = !segmentErased_[dataSegmentIndex];
  portEXIT_CRITICAL(&mux_);

  if (!recordRangeInsideSegment(
          dataSegmentIndex, slotInSegment, writeOffset) ||
      !rangeInsidePartition(writeOffset, FLASH_RECORD_BYTES)) {
    failAppend(SessionStorageError::GeometryOutOfBounds);
    return SessionStorageError::GeometryOutOfBounds;
  }

  const FlashRecordCodecError encodeResult = FlashRecordCodec::encode(
      encodedRecordBuffer,
      encodedRecordBufferLength,
      packetBytes,
      packetLength,
      sessionId,
      logicalRecordIndex,
      captureTimestampUs,
      stm32Sequence,
      packetFormatVersion,
      flags,
      bootId);
  if (encodeResult != FlashRecordCodecError::Ok) {
    portENTER_CRITICAL(&mux_);
    ++status_.codecValidationFailureCount;
    status_.prepared = false;
    status_.lastError = SessionStorageError::CodecEncodeFailed;
    status_.lastCodecError = encodeResult;
    portEXIT_CRITICAL(&mux_);
    Serial.println("Session storage error: flash record encoding failed");
    return SessionStorageError::CodecEncodeFailed;
  }

  if (segmentNeedsErase) {
    const uint32_t eraseOffset = segmentOffset(dataSegmentIndex);
    if (eraseOffset < SESSION_STORAGE_RESERVED_BYTES ||
        eraseOffset % SESSION_STORAGE_SEGMENT_BYTES != 0U ||
        !rangeInsidePartition(
            eraseOffset, SESSION_STORAGE_SEGMENT_BYTES)) {
      failAppend(SessionStorageError::GeometryOutOfBounds);
      return SessionStorageError::GeometryOutOfBounds;
    }

    // Erase all sixteen sectors before writing. Yielding between sectors lets
    // the UART/display tasks run; the segment is marked erased only when the
    // complete 64 KiB operation succeeds.
    for (uint32_t sector = 0U;
         sector < kEraseSectorsPerSegment;
         ++sector) {
      const uint32_t sectorOffset =
          eraseOffset + sector * kEraseSectorBytes;
      const esp_err_t eraseResult = esp_partition_erase_range(
          partition_, sectorOffset, kEraseSectorBytes);
      if (eraseResult != ESP_OK) {
        portENTER_CRITICAL(&mux_);
        ++status_.flashEraseFailureCount;
        status_.prepared = false;
        status_.lastError = SessionStorageError::FlashEraseFailed;
        status_.lastEspError = eraseResult;
        portEXIT_CRITICAL(&mux_);
        Serial.print("Session storage error: pqlog erase failed: ");
        Serial.println(esp_err_to_name(eraseResult));
        return SessionStorageError::FlashEraseFailed;
      }
      vTaskDelay(1);
    }

    portENTER_CRITICAL(&mux_);
    segmentErased_[dataSegmentIndex] = true;
    ++status_.erasedSegmentCount;
    portEXIT_CRITICAL(&mux_);
  }

  const esp_err_t bodyWriteResult = esp_partition_write(
      partition_,
      writeOffset,
      encodedRecordBuffer,
      FLASH_RECORD_COMMIT_OFFSET);
  if (bodyWriteResult != ESP_OK) {
    portENTER_CRITICAL(&mux_);
    ++status_.flashWriteFailureCount;
    status_.prepared = false;
    status_.lastError = SessionStorageError::FlashWriteFailed;
    status_.lastEspError = bodyWriteResult;
    portEXIT_CRITICAL(&mux_);
    Serial.print("Session storage error: pqlog record write failed: ");
    Serial.println(esp_err_to_name(bodyWriteResult));
    return SessionStorageError::FlashWriteFailed;
  }

  const uint32_t commitOffset = writeOffset + FLASH_RECORD_COMMIT_OFFSET;
  if (!rangeInsidePartition(commitOffset, 4U)) {
    failAppend(SessionStorageError::GeometryOutOfBounds);
    return SessionStorageError::GeometryOutOfBounds;
  }

  const esp_err_t commitWriteResult = esp_partition_write(
      partition_,
      commitOffset,
      encodedRecordBuffer + FLASH_RECORD_COMMIT_OFFSET,
      4U);
  if (commitWriteResult != ESP_OK) {
    portENTER_CRITICAL(&mux_);
    ++status_.flashWriteFailureCount;
    status_.prepared = false;
    status_.lastError = SessionStorageError::CommitWriteFailed;
    status_.lastEspError = commitWriteResult;
    portEXIT_CRITICAL(&mux_);
    Serial.print("Session storage error: pqlog commit write failed: ");
    Serial.println(esp_err_to_name(commitWriteResult));
    return SessionStorageError::CommitWriteFailed;
  }

  const esp_err_t readResult = esp_partition_read(
      partition_, writeOffset, readbackBuffer, FLASH_RECORD_BYTES);
  if (readResult != ESP_OK) {
    portENTER_CRITICAL(&mux_);
    ++status_.flashReadFailureCount;
    status_.prepared = false;
    status_.lastError = SessionStorageError::FlashReadFailed;
    status_.lastEspError = readResult;
    portEXIT_CRITICAL(&mux_);
    Serial.print("Session storage error: pqlog readback failed: ");
    Serial.println(esp_err_to_name(readResult));
    return SessionStorageError::FlashReadFailed;
  }

  const FlashRecordCodecError validationResult =
      FlashRecordCodec::validate(readbackBuffer, FLASH_RECORD_BYTES);
  if (validationResult != FlashRecordCodecError::Ok ||
      memcmp(encodedRecordBuffer,
             readbackBuffer,
             FLASH_RECORD_BYTES) != 0) {
    portENTER_CRITICAL(&mux_);
    ++status_.codecValidationFailureCount;
    status_.prepared = false;
    status_.lastError = SessionStorageError::ReadbackValidationFailed;
    status_.lastCodecError = validationResult;
    portEXIT_CRITICAL(&mux_);
    Serial.println("Session storage error: pqlog record readback validation failed");
    return SessionStorageError::ReadbackValidationFailed;
  }

  FlashRecordMetadata decoded{};
  const FlashRecordCodecError decodeResult =
      FlashRecordCodec::decodeMetadata(
          readbackBuffer, FLASH_RECORD_BYTES, decoded);
  const bool metadataMatches =
      decodeResult == FlashRecordCodecError::Ok &&
      decoded.recordFormatVersion == FLASH_RECORD_FORMAT_VERSION &&
      decoded.sessionId == sessionId &&
      decoded.logicalRecordIndex == logicalRecordIndex &&
      decoded.captureTimestampUs == captureTimestampUs &&
      decoded.stm32Sequence == stm32Sequence &&
      decoded.packetFormatVersion == packetFormatVersion &&
      decoded.flags == flags && decoded.bootId == bootId;
  if (!metadataMatches) {
    portENTER_CRITICAL(&mux_);
    ++status_.codecValidationFailureCount;
    status_.prepared = false;
    status_.lastError = SessionStorageError::MetadataMismatch;
    status_.lastCodecError = decodeResult;
    portEXIT_CRITICAL(&mux_);
    Serial.println("Session storage error: pqlog record metadata mismatch");
    return SessionStorageError::MetadataMismatch;
  }

  portENTER_CRITICAL(&mux_);
  ++status_.storedRecordCount;
  status_.bytesWritten += FLASH_RECORD_BYTES;
  status_.lastError = SessionStorageError::None;
  status_.lastCodecError = FlashRecordCodecError::Ok;
  status_.lastEspError = ESP_OK;

  ++status_.currentSlotInSegment;
  if (status_.currentSlotInSegment >=
      SESSION_STORAGE_RECORDS_PER_SEGMENT) {
    status_.currentSlotInSegment = 0U;
    ++status_.currentDataSegment;
  }

  if (status_.storedRecordCount >= SESSION_STORAGE_MAX_RECORDS) {
    status_.storageFull = true;
    status_.prepared = false;
    status_.lastError = SessionStorageError::StorageFull;
    status_.currentDataSegment = SESSION_STORAGE_DATA_SEGMENTS;
    status_.currentSlotInSegment = 0U;
    status_.nextPartitionRelativeWriteOffset =
        SESSION_STORAGE_PARTITION_BYTES;
  } else {
    status_.nextPartitionRelativeWriteOffset = recordOffset(
        status_.currentDataSegment, status_.currentSlotInSegment);
  }
  portEXIT_CRITICAL(&mux_);

  return SessionStorageError::None;
}

SessionStorageError SessionStorage::readRecord(
    uint32_t sessionRecordIndex,
    uint8_t* destination,
    uint32_t destinationLength) {
  if (destination == nullptr) {
    setLastError(SessionStorageError::NullArgument);
    return SessionStorageError::NullArgument;
  }
  if (destinationLength < FLASH_RECORD_BYTES) {
    setLastError(SessionStorageError::BufferTooShort);
    return SessionStorageError::BufferTooShort;
  }

  portENTER_CRITICAL(&mux_);
  const uint64_t storedRecords = status_.storedRecordCount;
  const bool available = status_.available;
  portEXIT_CRITICAL(&mux_);
  if (!available || partition_ == nullptr ||
      sessionRecordIndex >= storedRecords) {
    setLastError(SessionStorageError::GeometryOutOfBounds);
    return SessionStorageError::GeometryOutOfBounds;
  }

  const uint32_t dataSegmentIndex =
      sessionRecordIndex / SESSION_STORAGE_RECORDS_PER_SEGMENT;
  const uint32_t slotInSegment =
      sessionRecordIndex % SESSION_STORAGE_RECORDS_PER_SEGMENT;
  const uint32_t offset =
      recordOffset(dataSegmentIndex, slotInSegment);
  if (!recordRangeInsideSegment(
          dataSegmentIndex, slotInSegment, offset) ||
      !rangeInsidePartition(offset, FLASH_RECORD_BYTES)) {
    setLastError(SessionStorageError::GeometryOutOfBounds);
    return SessionStorageError::GeometryOutOfBounds;
  }

  const esp_err_t readResult = esp_partition_read(
      partition_, offset, destination, FLASH_RECORD_BYTES);
  if (readResult != ESP_OK) {
    portENTER_CRITICAL(&mux_);
    ++status_.flashReadFailureCount;
    status_.lastError = SessionStorageError::FlashReadFailed;
    status_.lastEspError = readResult;
    portEXIT_CRITICAL(&mux_);
    return SessionStorageError::FlashReadFailed;
  }

  const FlashRecordCodecError validationResult =
      FlashRecordCodec::validate(destination, FLASH_RECORD_BYTES);
  if (validationResult != FlashRecordCodecError::Ok) {
    portENTER_CRITICAL(&mux_);
    ++status_.codecValidationFailureCount;
    status_.lastError = SessionStorageError::ReadbackValidationFailed;
    status_.lastCodecError = validationResult;
    portEXIT_CRITICAL(&mux_);
    return SessionStorageError::ReadbackValidationFailed;
  }

  return SessionStorageError::None;
}

bool SessionStorage::flush() const {
  portENTER_CRITICAL(&mux_);
  const bool usable = status_.available &&
                      status_.lastError == SessionStorageError::None;
  portEXIT_CRITICAL(&mux_);
  return usable;
}

SessionStorageStatus SessionStorage::getStatus() const {
  portENTER_CRITICAL(&mux_);
  const SessionStorageStatus snapshot = status_;
  portEXIT_CRITICAL(&mux_);
  return snapshot;
}

uint32_t SessionStorage::segmentOffset(uint32_t dataSegmentIndex) {
  return SESSION_STORAGE_RESERVED_BYTES +
         dataSegmentIndex * SESSION_STORAGE_SEGMENT_BYTES;
}

uint32_t SessionStorage::recordOffset(uint32_t dataSegmentIndex,
                                      uint32_t slotInSegment) {
  return segmentOffset(dataSegmentIndex) +
         SESSION_STORAGE_SEGMENT_HEADER_BYTES +
         slotInSegment * FLASH_RECORD_BYTES;
}

bool SessionStorage::rangeInsidePartition(uint32_t offset,
                                          uint32_t length) const {
  const uint64_t end =
      static_cast<uint64_t>(offset) + static_cast<uint64_t>(length);
  return length > 0U && offset >= SESSION_STORAGE_RESERVED_BYTES &&
         end <= SESSION_STORAGE_PARTITION_BYTES &&
         end <= static_cast<uint64_t>(partition_->size);
}

bool SessionStorage::recordRangeInsideSegment(
    uint32_t dataSegmentIndex,
    uint32_t slotInSegment,
    uint32_t offset) const {
  if (dataSegmentIndex >= SESSION_STORAGE_DATA_SEGMENTS ||
      slotInSegment >= SESSION_STORAGE_RECORDS_PER_SEGMENT) {
    return false;
  }

  const uint64_t start = segmentOffset(dataSegmentIndex);
  const uint64_t recordStart =
      start + SESSION_STORAGE_SEGMENT_HEADER_BYTES;
  const uint64_t recordEnd =
      static_cast<uint64_t>(offset) + FLASH_RECORD_BYTES;
  const uint64_t segmentEnd = start + SESSION_STORAGE_SEGMENT_BYTES;
  return offset == recordOffset(dataSegmentIndex, slotInSegment) &&
         offset >= recordStart && recordEnd <= segmentEnd;
}

void SessionStorage::setLastError(
    SessionStorageError error,
    FlashRecordCodecError codecError) {
  portENTER_CRITICAL(&mux_);
  status_.lastError = error;
  status_.lastCodecError = codecError;
  if (error == SessionStorageError::None) {
    status_.lastEspError = ESP_OK;
  }
  portEXIT_CRITICAL(&mux_);
}

void SessionStorage::failAppend(
    SessionStorageError error,
    FlashRecordCodecError codecError) {
  portENTER_CRITICAL(&mux_);
  status_.prepared = false;
  status_.lastError = error;
  status_.lastCodecError = codecError;
  status_.lastEspError = ESP_OK;
  portEXIT_CRITICAL(&mux_);
}
