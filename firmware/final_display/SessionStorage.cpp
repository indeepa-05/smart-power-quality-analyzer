#include "SessionStorage.h"

#include <esp_partition.h>
#include <string.h>

namespace {

constexpr char kPartitionLabel[] = "pqlog";
constexpr uint8_t kPartitionType = 0x40;
constexpr uint8_t kPartitionSubtype = 0x00;
constexpr uint32_t kExpectedAddress = 0x00400000;
constexpr uint32_t kExpectedSize = 0x00C00000;
constexpr uint64_t kExpectedEndAddress = 0x01000000ULL;

#if SESSION_STORAGE_DEBUG
void printStartupReport(const SessionStorageStatus& status) {
  Serial.println("Session storage pqlog startup report:");
  Serial.print("  found: ");
  Serial.println(status.found ? "yes" : "no");
  Serial.print("  address: 0x");
  Serial.println(static_cast<unsigned long>(status.address), HEX);
  Serial.print("  size: 0x");
  Serial.println(static_cast<unsigned long>(status.size), HEX);
  Serial.printf("  end address: 0x%08llX\n",
                static_cast<unsigned long long>(status.endAddress));
  Serial.print("  validation passed: ");
  Serial.println(status.available ? "yes" : "no");
}
#endif

}  // namespace

bool SessionStorage::begin() {
  if (begun_) {
    return status_.available;
  }

  begun_ = true;
  status_ = {};

  const esp_partition_t* partition = esp_partition_find_first(
      static_cast<esp_partition_type_t>(kPartitionType),
      static_cast<esp_partition_subtype_t>(kPartitionSubtype),
      kPartitionLabel);

  if (partition == nullptr) {
    status_.validationError = SessionStorageError::PartitionNotFound;
    Serial.println("Session storage error: pqlog partition not found");
#if SESSION_STORAGE_DEBUG
    printStartupReport(status_);
#endif
    return false;
  }

  status_.found = true;
  strncpy(status_.partitionLabel,
          partition->label,
          sizeof(status_.partitionLabel) - 1);
  status_.partitionLabel[sizeof(status_.partitionLabel) - 1] = '\0';
  status_.type = static_cast<uint8_t>(partition->type);
  status_.subtype = static_cast<uint8_t>(partition->subtype);
  status_.address = partition->address;
  status_.size = partition->size;
  status_.endAddress =
      static_cast<uint64_t>(partition->address) + partition->size;

  const bool addressMatches = status_.address == kExpectedAddress;
  const bool sizeMatches = status_.size == kExpectedSize;
  const bool endAddressMatches =
      status_.endAddress == kExpectedEndAddress;

  if (!addressMatches) {
    status_.validationError = SessionStorageError::AddressMismatch;
    Serial.printf(
        "Session storage error: pqlog address 0x%08lX, expected 0x%08lX\n",
        static_cast<unsigned long>(status_.address),
        static_cast<unsigned long>(kExpectedAddress));
  }

  if (!sizeMatches) {
    if (status_.validationError == SessionStorageError::None) {
      status_.validationError = SessionStorageError::SizeMismatch;
    }
    Serial.printf(
        "Session storage error: pqlog size 0x%08lX, expected 0x%08lX\n",
        static_cast<unsigned long>(status_.size),
        static_cast<unsigned long>(kExpectedSize));
  }

  if (!endAddressMatches) {
    if (status_.validationError == SessionStorageError::None) {
      status_.validationError = SessionStorageError::EndAddressMismatch;
    }
    Serial.printf(
        "Session storage error: pqlog end 0x%08llX, expected 0x%08llX\n",
        static_cast<unsigned long long>(status_.endAddress),
        static_cast<unsigned long long>(kExpectedEndAddress));
  }

  status_.available =
      addressMatches && sizeMatches && endAddressMatches;

#if SESSION_STORAGE_DEBUG
  printStartupReport(status_);
#endif
  return status_.available;
}

bool SessionStorage::isAvailable() const {
  return status_.available;
}

SessionStorageStatus SessionStorage::getStatus() const {
  return status_;
}
