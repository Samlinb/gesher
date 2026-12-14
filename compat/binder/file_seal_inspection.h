// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <winternl.h>
#include <array>
#include <cstdint>
#include <cstring>

namespace gesher::binder {
// Reads only the seal EA of an exact existing object. It never requests file
// data access and never changes a DACL or the caller's privileges. A delegated
// READ_EA capability remains usable even when this identity cannot reopen its
// pathname. Async descriptions use a separate synchronous metadata handle so
// a pending native request can never outlive these stack-owned buffers.
inline DWORD InspectFileSeals(HANDLE file, uint32_t* seals) {
  if (!seals) return ERROR_INVALID_PARAMETER;
  *seals = 0;
  FILE_STANDARD_INFO standard{};
  if (GetFileType(file) != FILE_TYPE_DISK ||
      !GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)) || standard.Directory)
    return ERROR_INVALID_HANDLE;
  using QueryObject = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
  using QueryFile = LONG(NTAPI*)(HANDLE, IO_STATUS_BLOCK*, void*, ULONG, ULONG);
  using QueryEa = LONG(NTAPI*)(HANDLE, IO_STATUS_BLOCK*, void*, ULONG, BOOLEAN, void*, ULONG, ULONG*, BOOLEAN);
  const HMODULE module = GetModuleHandleW(L"ntdll.dll");
  const auto object_query = reinterpret_cast<QueryObject>(GetProcAddress(module, "NtQueryObject"));
  const auto file_query = reinterpret_cast<QueryFile>(GetProcAddress(module, "NtQueryInformationFile"));
  const auto query = reinterpret_cast<QueryEa>(GetProcAddress(module, "NtQueryEaFile"));
  if (!object_query || !file_query || !query) return ERROR_NOT_SUPPORTED;
  struct Basic { ULONG attributes, access, handles, pointers; ULONG reserved[10]; } basic{};
  struct Mode { ULONG value; } mode{};
  IO_STATUS_BLOCK mode_io{};
  HANDLE metadata = file;
  const bool readable = object_query(file, 0, &basic, sizeof(basic), nullptr) >= 0 &&
      (basic.access & FILE_READ_EA) && file_query(file, &mode_io, &mode, sizeof(mode), 16) >= 0 &&
      (mode.value & (0x10u | 0x20u)); // FILE_SYNCHRONOUS_IO_ALERT / NONALERT
  struct Close { HANDLE value = nullptr; ~Close() { if (value) CloseHandle(value); } } owned;
  if (!readable) {
    metadata = ReOpenFile(file, FILE_READ_EA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
    if (metadata == INVALID_HANDLE_VALUE) return GetLastError();
    owned.value = metadata;
  }
  constexpr char name[] = "GESHER.SEALS";
  struct GetEa { ULONG next = 0; UCHAR length = sizeof(name)-1; char name[sizeof("GESHER.SEALS")]{}; } selected;
  std::memcpy(selected.name, name, sizeof(name));
  alignas(8) std::array<BYTE,64> bytes{}; IO_STATUS_BLOCK io{};
  const LONG status = query(metadata, &io, bytes.data(), static_cast<ULONG>(bytes.size()), TRUE,
      &selected, sizeof(selected), nullptr, TRUE);
  // No EAs, missing named EA, and an EA-unsupported filesystem have no seal.
  if (status == static_cast<LONG>(0xc0000052u) || status == static_cast<LONG>(0xc000004fu) ||
      status == static_cast<LONG>(0xc00000bbu)) return ERROR_SUCCESS;
  if (status < 0 || io.Information < 8 || io.Information > bytes.size()) return ERROR_INVALID_DATA;
  USHORT size = 0; std::memcpy(&size, bytes.data()+6, sizeof(size));
  if (!size) return ERROR_SUCCESS;
  const size_t length=bytes[5], value=8+length+1;
  if (size!=4 || length!=sizeof(name)-1 || value+size>io.Information ||
      std::memcmp(bytes.data()+8,name,sizeof(name))) return ERROR_INVALID_DATA;
  std::memcpy(seals, bytes.data()+value, sizeof(*seals));
  return ERROR_SUCCESS;
}
}
