// Closed, bounded failure receipts. No filenames or caller-supplied text.
#pragma once
#include <windows.h>
#include <io.h>
#include <cerrno>
#include <cstdio>

namespace gesher::record_locks::diagnostics {
enum class Phase : unsigned {
  kClientPrepare = 1, kClientBroker = 2, kClientLocal = 3,
  kClientSelector = 10, kClientLocator = 11, kClientConnect = 12,
  kClientSend = 13, kClientReply = 14,
  kBrokerAuthentication = 20, kBrokerDuplicate = 21, kBrokerLiveness = 22,
  kBrokerEngine = 23,
  kRegistryDescriptor = 30, kRegistryKnownFolder = 31, kRegistryMutex = 32,
  kRegistryWait = 33, kRegistryFile = 34, kRegistryInformation = 35,
  kRegistryResize = 36, kRegistryMapping = 37, kRegistryView = 38,
  kRegistryOperation = 39, kRegistryCanonical = 40,
  kRegistryDirectoryCreate = 41, kRegistryDirectoryOpen = 42,
  kRegistryDirectoryInformation = 43,
};

// Report can hold DescriptorGuard. Stdio takes the FILE lock before that
// guard, so never acquire it here. Pin the current stderr destination for a
// single write and fail closed if the CRT and Windows no longer agree.
inline void WriteClientReceipt(const char* record, DWORD length) {
  const HANDLE target = GetStdHandle(STD_ERROR_HANDLE);
  if (!target || target == INVALID_HANDLE_VALUE || target == GetCurrentThread()) return;
  HANDLE output = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), target, GetCurrentProcess(), &output,
                       0, FALSE, DUPLICATE_SAME_ACCESS)) return;
  // A redirected pipe may need the descriptor lock in its reader. The
  // runtime supplies a log file, and interactive clients can use a console.
  const DWORD type = GetFileType(output);
  if ((type == FILE_TYPE_DISK || type == FILE_TYPE_CHAR) &&
      target == reinterpret_cast<HANDLE>(_get_osfhandle(2))) {
    DWORD written = 0;
    WriteFile(output, record, length, &written, nullptr);
  }
  CloseHandle(output);
}

inline void Report(Phase phase, int error, DWORD native_error = 0) {
  const DWORD saved_native = GetLastError();
  const int saved_errno = errno;
  static volatile LONG count = 0;
  LONG observed = InterlockedCompareExchange(&count, 0, 0);
  bool admitted = false;
  while (observed < 32) {
    const LONG actual = InterlockedCompareExchange(&count, observed + 1, observed);
    if (actual == observed) { admitted = true; break; }
    observed = actual;
  }
  if (admitted) {
    char record[160]{};
    const int used = std::snprintf(record, sizeof(record),
        "Gesher record lock failure: pid=%lu phase=%u errno=%d win32=%lu\n",
        GetCurrentProcessId(), static_cast<unsigned>(phase), error, native_error);
    if (used > 0 && static_cast<size_t>(used) < sizeof(record)) {
      // Only the authority-created native broker receives this retained host
      // path. Other clients use their existing stderr (system_server.log).
      wchar_t path[32768]{};
      const DWORD length = GetEnvironmentVariableW(L"GESHER_ANDROID_DATA_HOST_PATH", path, 32768);
      if (!length && GetLastError() == ERROR_ENVVAR_NOT_FOUND) {
        WriteClientReceipt(record, static_cast<DWORD>(used));
      } else if (length < 32768 && length > 8 && path[1] == L':' && path[2] == L'\\' &&
          CompareStringOrdinal(path + length - 5, 5, L"\\data", 5, TRUE) == CSTR_EQUAL &&
          length + 32 < 32768) {
        constexpr wchar_t suffix[] = L"\\logs\\record-locks.log";
        for (size_t i = 0; i < sizeof(suffix) / sizeof(wchar_t); ++i) path[length - 5 + i] = suffix[i];
        const HANDLE file = CreateFileW(path, FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
          BY_HANDLE_FILE_INFORMATION info{};
          LARGE_INTEGER size{};
          if (GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) &&
              info.nNumberOfLinks == 1 && !(info.dwFileAttributes &
                  (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) &&
              GetFileSizeEx(file, &size) && size.QuadPart <= 65536 - used) {
            DWORD written = 0;
            WriteFile(file, record, static_cast<DWORD>(used), &written, nullptr);
          }
          CloseHandle(file);
        }
      }
    }
  }
  errno = saved_errno;
  SetLastError(saved_native);
}
}  // namespace gesher::record_locks::diagnostics
