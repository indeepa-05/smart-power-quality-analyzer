#pragma once

#include <Arduino.h>

#ifndef SESSION_STORAGE_DEBUG
#define SESSION_STORAGE_DEBUG 0
#endif

enum class SessionStorageError : uint8_t {
  None = 0,
  PartitionNotFound,
  AddressMismatch,
  SizeMismatch,
  EndAddressMismatch
};

struct SessionStorageStatus {
  bool found;
  bool available;
  char partitionLabel[17];
  uint8_t type;
  uint8_t subtype;
  uint32_t address;
  uint32_t size;
  uint64_t endAddress;
  SessionStorageError validationError;
};

class SessionStorage {
 public:
  bool begin();
  bool isAvailable() const;
  SessionStorageStatus getStatus() const;

 private:
  bool begun_ = false;
  SessionStorageStatus status_{};
};
