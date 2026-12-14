// Copyright (C) 2026 The Gesher Authors; All rights reserved.
#pragma once
#include <windows.h>
#include <cstring>
#include <string>

namespace gesher::usb_storage {
// An ephemeral device-state receipt, not an owner journal or application data.
// Retain the actual published object so its FileID cannot be recycled while the
// device runs. Share deletion: the guest may perform its own orderly cleanup.
class PublishedDeviceFile {
 public:
  PublishedDeviceFile() = default;
  PublishedDeviceFile(const PublishedDeviceFile&) = delete;
  PublishedDeviceFile& operator=(const PublishedDeviceFile&) = delete;
  ~PublishedDeviceFile() { if (pin_ != INVALID_HANDLE_VALUE) CloseHandle(pin_); }
  DWORD Remember(const std::wstring& path) {
    if (pin_ != INVALID_HANDLE_VALUE) return ERROR_ALREADY_INITIALIZED;
    path_ = path;
    HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    DWORD status = ERROR_SUCCESS;
    if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
        !GetFileInformationByHandleEx(file, FileIdInfo, &identity_, sizeof(identity_))) status = GetLastError();
    else if (attributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
      status = ERROR_ACCESS_DENIED;
    if (status != ERROR_SUCCESS) { CloseHandle(file); return status; }
    pin_ = file;
    return ERROR_SUCCESS;
  }
  // The owner calls this only after every retained runtime process has stopped.
  // Refuse a replacement at the published name; never delete another session.
  DWORD Retire() {
    if (pin_ == INVALID_HANDLE_VALUE) return ERROR_SUCCESS;
    HANDLE current = CreateFileW(path_.c_str(), DELETE | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    DWORD status = ERROR_SUCCESS;
    if (current == INVALID_HANDLE_VALUE) {
      status = GetLastError();
      if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) status = ERROR_SUCCESS;
      else if (status == ERROR_ACCESS_DENIED) {
        FILE_STANDARD_INFO standard{};
        if (GetFileInformationByHandleEx(pin_, FileStandardInfo, &standard, sizeof(standard)) &&
            standard.DeletePending) status = ERROR_SUCCESS;  // Guest already removed this exact object.
      }
    } else {
      FILE_ID_INFO identity{};
      if (!GetFileInformationByHandleEx(current, FileIdInfo, &identity, sizeof(identity))) status = GetLastError();
      else if (identity.VolumeSerialNumber != identity_.VolumeSerialNumber ||
          std::memcmp(&identity.FileId, &identity_.FileId, sizeof(identity.FileId))) status = ERROR_FILE_INVALID;
      else {
        FILE_DISPOSITION_INFO disposition{TRUE};
        if (!SetFileInformationByHandle(current, FileDispositionInfo, &disposition, sizeof(disposition)))
          status = GetLastError();
      }
      CloseHandle(current);
    }
    CloseHandle(pin_); pin_ = INVALID_HANDLE_VALUE;
    return status;
  }
 private:
  HANDLE pin_ = INVALID_HANDLE_VALUE;
  FILE_ID_INFO identity_{};
  std::wstring path_;
};
}  // namespace gesher::usb_storage
