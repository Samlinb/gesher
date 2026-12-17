// Copyright (C) 2026 The Gesher Authors
#pragma once

#include "../usb_storage/private_device_control.h"
#include <objbase.h>
#include <cstdlib>
#include <string>
#include <string_view>

namespace gesher::shell::account_reply {
// ShellExecute("runas") conveys the exit code but does not inherit the
// caller's stdout. Only the three account listing forms use this return
// channel. The command still goes through the elevated private authority.
inline bool IsList(const usb_storage::PrivateDeviceRequest& request) {
  const auto& args = request.arguments;
  if (request.operation != usb_storage::PrivateDeviceOperation::kCommand ||
      args.empty() || args[0] != u"accounts") return false;
  return args.size() == 1 || (args.size() == 2 && (args[1] == u"list" || args[1] == u"list-encoded"));
}

struct Handle {
  HANDLE value = INVALID_HANDLE_VALUE;
  ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  explicit Handle(HANDLE h = INVALID_HANDLE_VALUE) : value(h) {}
};

inline constexpr wchar_t kPrefix[] = LR"(\\.\pipe\Gesher.AccountReply.)";
inline constexpr size_t kLimit = usb_storage::kPrivateDeviceMaximumOutputBytes;
// WriteFile plus the handle wait used by GetOverlappedResultEx. In particular,
// do not use FILE_GENERIC_WRITE: FILE_APPEND_DATA is also the named-pipe
// FILE_CREATE_PIPE_INSTANCE right, which a reply writer must never receive.
inline constexpr DWORD kWriterAccess = FILE_WRITE_DATA | SYNCHRONIZE;
// What the Administrators ACE grants. CreateFileW always adds SYNCHRONIZE and
// FILE_READ_ATTRIBUTES to the access it asks for, so a writer that only the
// Administrators ACE admits (another administrator's UAC credentials) is
// refused unless FILE_READ_ATTRIBUTES is granted too. It reads no pipe data.
inline constexpr DWORD kWriterGrant = kWriterAccess | FILE_READ_ATTRIBUTES;

// A PID alone can be reused if the original launcher exits during consent.
inline std::wstring ReaderId(HANDLE process) {
  FILETIME birth{}, exit{}, kernel{}, user{};
  const DWORD pid = GetProcessId(process);
  if (!pid || !GetProcessTimes(process, &birth, &exit, &kernel, &user)) return {};
  return std::to_wstring(pid) + L"." +
      std::to_wstring((ULONGLONG{birth.dwHighDateTime} << 32) | birth.dwLowDateTime);
}

inline bool ValidKey(std::wstring_view key) {
  for (size_t limit : {10u, 20u}) {
    const auto dot = key.find_first_not_of(L"0123456789");
    if (!dot || dot > limit || key.front() == L'0' || key[dot] != L'.') return false;
    key.remove_prefix(dot + 1);
  }
  if (key.size() != 38 || key[0] != L'{' || key[37] != L'}') return false;
  for (size_t i = 1; i < 37; ++i) {
    const bool separator = i == 9 || i == 14 || i == 19 || i == 24;
    if (separator ? key[i] != L'-' :
        std::wstring_view(L"0123456789abcdefABCDEF").find(key[i]) == key.npos) return false;
  }
  return true;
}

// One local message. The first byte distinguishes a successful zero-record
// response from a child that exited without ever connecting.
class Receiver {
 public:
  DWORD Create() {
    GUID id{};
    wchar_t guid[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, guid, 40)) return ERROR_GEN_FAILURE;
    key_ = ReaderId(GetCurrentProcess());
    if (key_.empty()) return ERROR_GEN_FAILURE;
    key_ += L"." + std::wstring(guid);
    // UAC may use another administrator's credentials. Give enabled
    // Administrators only the rights Send needs; a filtered/deny-only admin
    // group grants nothing. Receive still accepts only the held child's PID.
    // Never inherit a default pipe ACL or grant ordinary users/package SIDs.
    Handle token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value)) return GetLastError();
    alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    BYTE administrators[SECURITY_MAX_SID_SIZE]{};
    alignas(ACL) BYTE storage[sizeof(ACL) + 2 * (sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE)]{};
    DWORD size = 0;
    DWORD admin_size = sizeof(administrators);
    auto* acl = reinterpret_cast<ACL*>(storage);
    SECURITY_DESCRIPTOR descriptor{};
    if (!GetTokenInformation(token.value, TokenUser, user, sizeof(user), &size) ||
        !CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, administrators, &admin_size) ||
        !InitializeAcl(acl, sizeof(storage), ACL_REVISION) ||
        !AddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, reinterpret_cast<TOKEN_USER*>(user)->User.Sid) ||
        !AddAccessAllowedAce(acl, ACL_REVISION, kWriterGrant, administrators) ||
        !InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE)) return GetLastError();
    SECURITY_ATTRIBUTES security{sizeof(security), &descriptor, FALSE};
    pipe_.value = CreateNamedPipeW((kPrefix + key_).c_str(),
        PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 0, 65536, 0, &security);
    return pipe_.value == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  }
  const std::wstring& key() const { return key_; }

  DWORD Receive(HANDLE child, std::string* output) {
    output->clear();
    const DWORD pid = GetProcessId(child);
    if (!pid) return GetLastError();
    // One read must fit the complete message, including the framing byte.
    std::string frame(kLimit + 1, '\0');
    bool received = false;
    for (;;) {
      // Drain while the writer is alive, even when the message exceeds the
      // kernel buffer. Also check once after exit for a queued short reply.
      const DWORD wait = WaitForSingleObject(child, received ? INFINITE : 20);
      if (wait == WAIT_FAILED) return GetLastError();
      if (!received) {
        DWORD count = 0;
        if (ReadFile(pipe_.value, frame.data(), static_cast<DWORD>(frame.size()), &count, nullptr)) {
          ULONG actual = 0;
          if (!GetNamedPipeClientProcessId(pipe_.value, &actual) || actual != pid)
            return ERROR_ACCESS_DENIED;
          if (!count || frame[0] != 1) return ERROR_INVALID_DATA;
          frame.resize(count);
          received = true;
        } else {
          const DWORD error = GetLastError();
          if (error != ERROR_PIPE_LISTENING && error != ERROR_NO_DATA && error != ERROR_BROKEN_PIPE)
            return error;
        }
      }
      if (wait != WAIT_OBJECT_0) continue;
      DWORD status = ERROR_PROCESS_ABORTED;
      if (!GetExitCodeProcess(child, &status)) return GetLastError();
      if (status != ERROR_SUCCESS) return status;
      if (!received) return ERROR_BROKEN_PIPE;
      frame.erase(0, 1);
      output->swap(frame);
      return ERROR_SUCCESS;
    }
  }
 private:
  Handle pipe_;
  std::wstring key_;
};

namespace internal {
inline DWORD ReaderFailure() { const DWORD status = GetLastError(); return status ? status : ERROR_ACCESS_DENIED; }
// Test instantiations replace only a failing Windows boundary. Ordinary Send
// always uses these real APIs, without environment or caller-selected switches.
struct ReaderAccess {
  static HANDLE Open(DWORD pid) {
    return OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
  }
  static BOOL Enable(HANDLE token, TOKEN_PRIVILEGES* privilege) {
    return AdjustTokenPrivileges(token, FALSE, privilege, 0, nullptr, nullptr);
  }
  static BOOL Install(HANDLE token) { return SetThreadToken(nullptr, token); }
  static BOOL Restore(HANDLE token) { return SetThreadToken(nullptr, token); }
};

// Ordinary access first. An over-the-shoulder UAC account need not appear on
// the reader's process DACL. Only then use its already-assigned SeDebugPrivilege
// on a disposable clone of the EFFECTIVE token, around this one minimal open.
// Never adjust the process token shared by other threads, drop a restriction,
// or fall back from a restricted thread token to the primary token.
template<class Access>
inline DWORD RetainReader(DWORD pid, Handle* reader) {
  reader->value = Access::Open(pid);
  if (reader->value) return ERROR_SUCCESS;
  DWORD status = GetLastError();
  if (status != ERROR_ACCESS_DENIED) return status ? status : ERROR_ACCESS_DENIED;
  Handle source, temporary;
  bool was_impersonating = true;
  if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_IMPERSONATE,
                       TRUE, &source.value)) {
    status = GetLastError();
    if (status != ERROR_NO_TOKEN) return status ? status : ERROR_ACCESS_DENIED;
    was_impersonating = false;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &source.value)) return ReaderFailure();
  }
  if (!DuplicateTokenEx(source.value, TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES | TOKEN_IMPERSONATE,
      nullptr, SecurityImpersonation, TokenImpersonation, &temporary.value)) return ReaderFailure();
  TOKEN_PRIVILEGES privilege{};
  privilege.PrivilegeCount = 1;
  privilege.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  if (!LookupPrivilegeValueW(nullptr, L"SeDebugPrivilege", &privilege.Privileges[0].Luid)) return ReaderFailure();
  SetLastError(ERROR_SUCCESS);
  const BOOL enabled = Access::Enable(temporary.value, &privilege);
  status = GetLastError();
  // TRUE with ERROR_NOT_ALL_ASSIGNED is not permission to proceed.
  if (!enabled || status != ERROR_SUCCESS) return status ? status : ERROR_PRIVILEGE_NOT_HELD;
  if (!Access::Install(temporary.value)) return ReaderFailure();
  reader->value = Access::Open(pid);
  status = reader->value ? ERROR_SUCCESS : GetLastError();
  // Restore the exact previous token (or no impersonation), immediately after
  // OpenProcess and before examining the reader or writing any account data.
  // Continuing in an unexpected security context is not a recoverable error.
  if (!Access::Restore(was_impersonating ? source.value : nullptr)) {
    TerminateProcess(GetCurrentProcess(), ERROR_ACCESS_DENIED);
    std::abort();
  }
  return status ? status : reader->value ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
}
}  // namespace internal

template<class ReaderAccess = internal::ReaderAccess>
inline DWORD Send(const std::wstring& key, std::string_view output) {
  if (output.size() > kLimit) return ERROR_BUFFER_OVERFLOW;
  if (!ValidKey(key)) return ERROR_INVALID_PARAMETER;
  // The desktop reader must never be able to impersonate the elevated writer.
  Handle pipe(CreateFileW((kPrefix + key).c_str(), kWriterAccess, 0, nullptr, OPEN_EXISTING,
      FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr));
  if (pipe.value == INVALID_HANDLE_VALUE) return GetLastError();
  ULONG pid = 0, session = 0;
  DWORD own_session = 0;
  if (!GetNamedPipeServerProcessId(pipe.value, &pid) ||
      !GetNamedPipeServerSessionId(pipe.value, &session) ||
      !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) || session != own_session)
    return ERROR_ACCESS_DENIED;
  const std::wstring identity = key.substr(0, key.rfind(L'.'));
  // Bind even the privileged open to the pipe's actual server and the key's PID.
  if (identity.substr(0, identity.find(L'.')) != std::to_wstring(pid)) return ERROR_ACCESS_DENIED;
  Handle reader;
  const DWORD retained = internal::RetainReader<ReaderAccess>(pid, &reader);
  if (retained != ERROR_SUCCESS) return retained;
  if (!reader.value || ReaderId(reader.value) != identity ||
      WaitForSingleObject(reader.value, 0) != WAIT_TIMEOUT) return ERROR_ACCESS_DENIED;
  std::string frame(1, '\1');
  frame.append(output);
  OVERLAPPED pending{};
  DWORD written = 0;
  if (!WriteFile(pipe.value, frame.data(), static_cast<DWORD>(frame.size()), &written, &pending)) {
    DWORD error = GetLastError();
    if (error != ERROR_IO_PENDING) return error;
    if (!GetOverlappedResultEx(pipe.value, &pending, &written, 10000, FALSE)) {
      error = GetLastError();
      CancelIoEx(pipe.value, &pending);
      GetOverlappedResult(pipe.value, &pending, &written, TRUE);
      return error;
    }
  }
  return written == frame.size() ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
}
}  // namespace gesher::shell::account_reply
