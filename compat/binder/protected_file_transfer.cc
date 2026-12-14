// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "protected_file_transfer.h"
#include "file_seal_inspection.h"
#include "../posix/include/gesher/pipe_gate.h"
#include "../posix/include/gesher/file_description.h"
#include "../posix/include/gesher/ofd_shared.h"
#include "../posix/src/binder_wire.h"
#include <winternl.h>
#include <array>
#include <cstring>
#include <string_view>
namespace gesher::binder {
namespace {
struct Owned { HANDLE handle = nullptr; ~Owned() { if (handle) CloseHandle(handle); } };
bool Capability(const char (&name)[33]) {
  if (!name[0]) { for (char c : name) if (c) return false; return true; }
  if (name[32]) return false;
  for (size_t i = 0; i < 32; ++i) if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return false;
  return true;
}
bool NullDevice(HANDLE file) {
  using Query = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
  const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  alignas(UNICODE_STRING) std::array<BYTE, 1024> bytes{};
  if (!query || query(file, 1, bytes.data(), static_cast<ULONG>(bytes.size()), nullptr) < 0) return false;
  const auto* name = reinterpret_cast<const UNICODE_STRING*>(bytes.data());
  return name->Buffer && name->Length == 12 * sizeof(wchar_t) && std::wstring_view(name->Buffer, 12) == L"\\Device\\Null";
}
bool CompletedFence(HANDLE file) {
  struct Object { ULONG attributes, access, handles, pointers; ULONG reserved[10]; } object{};
  struct Event { ULONG type; LONG state; } event{};
  using Query = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
  const auto object_query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  const auto event_query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryEvent"));
  alignas(UNICODE_STRING) std::array<BYTE, 2048> buffer{};
  if (!object_query || !event_query || object_query(file, 0, &object, sizeof(object), nullptr) < 0 || object.access != (SYNCHRONIZE | 1u) ||
      event_query(file, 0, &event, sizeof(event), nullptr) < 0 || event.type != 0 || event.state == 0 ||
      object_query(file, 1, buffer.data(), static_cast<ULONG>(buffer.size()), nullptr) < 0) return false;
  const auto* name = reinterpret_cast<const UNICODE_STRING*>(buffer.data());
  if (!name->Buffer || name->Length % 2) return false;
  std::wstring_view text(name->Buffer, name->Length / 2); const auto slash = text.rfind(L'\\'); if (slash != text.npos) text.remove_prefix(slash + 1);
  return text.size() == std::wstring_view(L"Gesher.NativeFence.v1.").size() + 32 && text.starts_with(L"Gesher.NativeFence.v1.");
}
}
DWORD ReduceSealedProtectedFile(HANDLE file, HANDLE* reduced, const FileSealInspector& inspect) {
  if (!reduced || *reduced) return ERROR_INVALID_PARAMETER;
  if (GetFileType(file) != FILE_TYPE_DISK) return ERROR_SUCCESS;
  FILE_STANDARD_INFO standard{};
  if (!GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard))) return GetLastError();
  if (standard.Directory) return ERROR_SUCCESS;
  uint32_t seals = 0;
  DWORD inspected = InspectFileSeals(file, &seals);
  if (inspected != ERROR_SUCCESS && inspect) inspected = inspect(file, &seals);
  if (inspected != ERROR_SUCCESS) return inspected;
  using QueryObject = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
  const auto object_query = reinterpret_cast<QueryObject>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  if (!object_query) return ERROR_NOT_SUPPORTED;
  if (!(seals & (8u | 16u))) return ERROR_SUCCESS; // F_SEAL_WRITE / F_SEAL_FUTURE_WRITE
  struct Object { ULONG attributes, access, handles, pointers; ULONG reserved[10]; } object{};
  if (object_query(file, 0, &object, sizeof(object), nullptr) < 0) return ERROR_INVALID_HANDLE;
  const DWORD rights = object.access & ~(FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | WRITE_DAC | WRITE_OWNER | DELETE);
  if (!DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), reduced, rights, FALSE, 0)) return GetLastError();
  return ERROR_SUCCESS;
}

bool ValidProtectedFile(HANDLE file, HANDLE shared, uint32_t kind,HANDLE gate) {
  if (!file || file == INVALID_HANDLE_VALUE) return false;
  if (kind == binder_wire::kNativeFenceFileDescription) return !shared && !gate && CompletedFence(file);
  if (kind > 2 || !shared) return false;
  const DWORD type = GetFileType(file);
  if (kind == 0) {
    if (type == FILE_TYPE_DISK) { FILE_STANDARD_INFO info{}; if (!GetFileInformationByHandleEx(file, FileStandardInfo, &info, sizeof(info))) return false; }
    else if (type == FILE_TYPE_PIPE) { DWORD flags = 0; if (!GetNamedPipeInfo(file, &flags, nullptr, nullptr, nullptr)) return false; }
    else return false;
  } else if (type != FILE_TYPE_CHAR || !NullDevice(file)) return false;
  // Runtime OFDs are small anonymous committed sections. Reject reserved,
  // image and file-backed mappings before reading attacker-controlled memory.
  struct Section { void* base; ULONG attributes; LARGE_INTEGER size; } section{};
  using QuerySection = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
  const auto query = reinterpret_cast<QuerySection>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySection"));
  if (!query || query(shared, 0, &section, sizeof(section), nullptr) < 0 ||
      !(section.attributes & SEC_COMMIT) || (section.attributes & (SEC_RESERVE | SEC_IMAGE | SEC_FILE)) ||
      section.size.QuadPart < static_cast<LONGLONG>(sizeof(OfdShared)) || section.size.QuadPart > 4096) return false;
  void* view = MapViewOfFile(shared, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(OfdShared)); if (!view) return false;
  OfdShared header{}; SIZE_T copied = 0;
  const bool readable = ReadProcessMemory(GetCurrentProcess(), view, &header, sizeof(header), &copied) && copied == sizeof(header);
  UnmapViewOfFile(view); if (!readable) return false;
  return header.magic == ofd_transfer::kMagic && header.version == ofd_transfer::kVersion &&
      Capability(header.pipe_gate) && Capability(header.revocation) &&
      (!header.pipe_gate[0] || (kind==0&&type==FILE_TYPE_PIPE)) && pipe_gate::Valid(gate,header.pipe_gate) &&
      (header.pipe_native == 0 || header.pipe_native == 1) && (header.pipe_transition == 0 || header.pipe_transition == 1);
}
DWORD CaptureProtectedPipeGate(HANDLE sender,HANDLE file,HANDLE shared,uint32_t kind,uint64_t gate,HANDLE* captured) {
  return pipe_gate::Capture(sender,file,shared,kind,gate,captured);
}
DWORD DuplicateManagedFile(HANDLE sender_process, HANDLE consumer_process, uint64_t file, uint64_t shared,
    uint32_t kind, uint32_t flags, ProtectedFileTransfer* result, const FileSealInspector& inspect,uint64_t gate) {
  if (!sender_process || !consumer_process || !file || file > INTPTR_MAX || shared > INTPTR_MAX || !result || result->file || result->shared || result->gate ||
      kind == binder_wire::kApplicationSharedMemoryDescription || (kind == binder_wire::kNativeFenceFileDescription ? flags != binder_wire::kCompletedNativeFenceMetadata : flags != 0)) return ERROR_INVALID_PARAMETER;
  Owned source, metadata, sealed,owned_gate;
  if (!DuplicateHandle(sender_process, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(file)), GetCurrentProcess(), &source.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  if (shared && !DuplicateHandle(sender_process, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared)), GetCurrentProcess(), &metadata.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  const DWORD gate_status=CaptureProtectedPipeGate(sender_process,source.handle,metadata.handle,kind,gate,&owned_gate.handle);
  if(gate_status)return gate_status;
  if (!ValidProtectedFile(source.handle, metadata.handle, kind,owned_gate.handle)) return ERROR_INVALID_DATA;
  if (kind == 0) { const auto status = ReduceSealedProtectedFile(source.handle, &sealed.handle, inspect); if (status) return status; }
  HANDLE remote_file = nullptr, remote_shared = nullptr,remote_gate=nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), sealed.handle ? sealed.handle : source.handle, consumer_process, &remote_file, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  if (metadata.handle && !DuplicateHandle(GetCurrentProcess(), metadata.handle, consumer_process, &remote_shared, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
    const DWORD status = GetLastError(); DuplicateHandle(consumer_process, remote_file, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE); return status;
  }
  if(owned_gate.handle&&!DuplicateHandle(GetCurrentProcess(),owned_gate.handle,consumer_process,&remote_gate,0,FALSE,DUPLICATE_SAME_ACCESS)){
    const DWORD status=GetLastError();DuplicateHandle(consumer_process,remote_file,nullptr,nullptr,0,FALSE,DUPLICATE_CLOSE_SOURCE);
    if(remote_shared)DuplicateHandle(consumer_process,remote_shared,nullptr,nullptr,0,FALSE,DUPLICATE_CLOSE_SOURCE);return status;
  }
  *result = {reinterpret_cast<uintptr_t>(remote_file), reinterpret_cast<uintptr_t>(remote_shared), kind,reinterpret_cast<uintptr_t>(remote_gate)}; return ERROR_SUCCESS;
}

DWORD DuplicateProtectedFile(const ProtectedPeers::Peer& sender, const ProtectedPeers::Peer& consumer,
    uint64_t file, uint64_t shared, uint32_t kind, uint32_t flags,
    ProtectedSharedMemory& application_memory, ProtectedFileTransfer* result, const FileSealInspector& inspect,uint64_t gate) {
  if (!sender || !consumer || !sender->live() || !consumer->live() || !result || result->file || result->shared || result->gate ||
      !file || file > INTPTR_MAX || shared > INTPTR_MAX) return ERROR_ACCESS_DENIED;
  Owned source;
  if (!DuplicateHandle(sender->process(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(file)), GetCurrentProcess(), &source.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  bool reduced = false; uint64_t read_only = 0;
  DWORD status = application_memory.TryReducePinned(sender, consumer, source.handle, &read_only, &reduced);
  if (status != ERROR_SUCCESS) return status;
  if (reduced) {
    if(gate){DuplicateHandle(consumer->process(),reinterpret_cast<HANDLE>(static_cast<uintptr_t>(read_only)),nullptr,nullptr,0,FALSE,DUPLICATE_CLOSE_SOURCE);return ERROR_ACCESS_DENIED;}
    *result = {read_only, 0, binder_wire::kApplicationSharedMemoryDescription}; return ERROR_SUCCESS;
  }
  if (kind == binder_wire::kApplicationSharedMemoryDescription ||
      (kind == binder_wire::kNativeFenceFileDescription ? flags != binder_wire::kCompletedNativeFenceMetadata : flags != 0)) return ERROR_ACCESS_DENIED;
  Owned metadata,owned_gate;
  if (shared && !DuplicateHandle(sender->process(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared)), GetCurrentProcess(), &metadata.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  const DWORD gate_status=CaptureProtectedPipeGate(sender->process(),source.handle,metadata.handle,kind,gate,&owned_gate.handle);
  if(gate_status)return gate_status;
  if (!ValidProtectedFile(source.handle, metadata.handle, kind,owned_gate.handle)) return ERROR_INVALID_DATA;
  Owned sealed;
  if (kind == 0) { status = ReduceSealedProtectedFile(source.handle, &sealed.handle, inspect); if (status != ERROR_SUCCESS) return status; }
  HANDLE remote_file = nullptr, remote_shared = nullptr,remote_gate=nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), sealed.handle ? sealed.handle : source.handle, consumer->process(), &remote_file, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  if (metadata.handle && !DuplicateHandle(GetCurrentProcess(), metadata.handle, consumer->process(), &remote_shared, 0, FALSE, DUPLICATE_SAME_ACCESS)) status = GetLastError();
  if(status==ERROR_SUCCESS&&owned_gate.handle&&!DuplicateHandle(GetCurrentProcess(),owned_gate.handle,consumer->process(),&remote_gate,0,FALSE,DUPLICATE_SAME_ACCESS))status=GetLastError();
  if (!sender->live() || !consumer->live()) status = ERROR_PROCESS_ABORTED;
  if (status != ERROR_SUCCESS) {
    DuplicateHandle(consumer->process(), remote_file, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    if (remote_shared) DuplicateHandle(consumer->process(), remote_shared, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    if (remote_gate) DuplicateHandle(consumer->process(), remote_gate, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    return status;
  }
  *result = {reinterpret_cast<uintptr_t>(remote_file), reinterpret_cast<uintptr_t>(remote_shared), kind,reinterpret_cast<uintptr_t>(remote_gate)}; return ERROR_SUCCESS;
}

DWORD CaptureManagedFile(HANDLE sender_process, uint64_t file, uint64_t shared,
    uint32_t kind, uint32_t flags, ProtectedFileTransfer* result, const FileSealInspector& inspect,uint64_t gate) {
  return DuplicateManagedFile(sender_process, GetCurrentProcess(), file, shared, kind, flags, result, inspect,gate);
}

DWORD CaptureProtectedFile(const ProtectedPeers::Peer& sender, uint64_t file,
    uint64_t shared, uint32_t kind, uint32_t flags,
    ProtectedSharedMemory& application_memory, ProtectedFileTransfer* result, const FileSealInspector& inspect,uint64_t gate) {
  if (!sender || !sender->live() || !file || file > INTPTR_MAX || shared > INTPTR_MAX ||
      !result || result->file || result->shared || result->gate) return ERROR_ACCESS_DENIED;
  Owned source, metadata, reduced,owned_gate;
  if (!DuplicateHandle(sender->process(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(file)),
      GetCurrentProcess(), &source.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  bool matched = false;
  DWORD status = application_memory.ReduceOwned(sender, source.handle, &reduced.handle, &matched);
  if (status != ERROR_SUCCESS) return status;
  if (matched) {
    if(gate)return ERROR_ACCESS_DENIED;
    *result = {reinterpret_cast<uintptr_t>(reduced.handle), 0, binder_wire::kApplicationSharedMemoryDescription};
    reduced.handle = nullptr; return ERROR_SUCCESS;
  }
  if (shared && !DuplicateHandle(sender->process(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared)),
      GetCurrentProcess(), &metadata.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  status=CaptureProtectedPipeGate(sender->process(),source.handle,metadata.handle,kind,gate,&owned_gate.handle);
  if(status)return status;
  status = CaptureManagedFile(GetCurrentProcess(), reinterpret_cast<uintptr_t>(source.handle),
      reinterpret_cast<uintptr_t>(metadata.handle), kind, flags, result, inspect,reinterpret_cast<uintptr_t>(owned_gate.handle));
  if (!sender->live() && status == ERROR_SUCCESS) {
    CloseHandle(reinterpret_cast<HANDLE>(result->file));
    if (result->shared) CloseHandle(reinterpret_cast<HANDLE>(result->shared));
    if (result->gate) CloseHandle(reinterpret_cast<HANDLE>(result->gate));
    *result = {}; return ERROR_PROCESS_ABORTED;
  }
  return status;
}
}
