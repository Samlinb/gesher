// Host regression for the record-lock error path. Use the real UCRT FILE
// lock, and release it on timeout so a regressed worker can still exit.
#include "../../compat/posix/src/record_lock_diagnostics.h"
#include <cstring>
#include <cwchar>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>

namespace {
using gesher::record_locks::diagnostics::Phase;
using gesher::record_locks::diagnostics::Report;

DWORD WINAPI Worker(void* start) {
  if (WaitForSingleObject(start, 5000) != WAIT_OBJECT_0) return 1;
  errno = EBUSY;
  SetLastError(ERROR_SHARING_VIOLATION);
  Report(Phase::kRegistryDirectoryOpen, EACCES, ERROR_ACCESS_DENIED);
  return GetLastError() == ERROR_SHARING_VIOLATION && errno == EBUSY ? 0 : 2;
}

bool RedirectStderr() {
  wchar_t directory[MAX_PATH]{}, path[MAX_PATH]{};
  const DWORD length = GetTempPathW(MAX_PATH, directory);
  if (!length || length >= MAX_PATH ||
      std::swprintf(path, MAX_PATH, L"%lsgesher-lock-%lu.tmp", directory, GetCurrentProcessId()) < 0)
    return false;
  const int file = _wopen(path, _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY | _O_TEMPORARY,
                          _S_IREAD | _S_IWRITE);
  if (file < 0) return false;
  if (file != 2 && (_dup2(file, 2) != 0 || _close(file) != 0)) return false;
  return SetStdHandle(STD_ERROR_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(2)));
}
}  // namespace

int main() {
  if (!SetEnvironmentVariableW(L"GESHER_ANDROID_DATA_HOST_PATH", nullptr) &&
      GetLastError() != ERROR_ENVVAR_NOT_FOUND) return 1;
  if (!RedirectStderr()) return 2;
  HANDLE start = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!start) return 3;
  HANDLE worker = CreateThread(nullptr, 0, Worker, start, 0, nullptr);
  if (!worker) return 4;
  _lock_file(stderr);
  const bool completed = SetEvent(start) && WaitForSingleObject(worker, 3000) == WAIT_OBJECT_0;
  _unlock_file(stderr);
  if (WaitForSingleObject(worker, 5000) != WAIT_OBJECT_0) return 5;
  DWORD result = 0;
  const bool preserved = GetExitCodeThread(worker, &result) && result == 0;
  CloseHandle(worker);
  CloseHandle(start);
  if (!completed) {
    std::puts("FAIL: record lock diagnostics waited for stderr");
    return 6;
  }
  if (!preserved) return 7;
  char expected[160]{}, received[160]{};
  const int length = std::snprintf(expected, sizeof(expected),
      "Gesher record lock failure: pid=%lu phase=42 errno=%d win32=5\n", GetCurrentProcessId(), EACCES);
  if (length <= 0 || _lseek(2, 0, SEEK_SET) != 0 || _read(2, received, sizeof(received)) != length ||
      std::memcmp(received, expected, length) != 0) return 8;

  // A stale Win32 slot must not receive diagnostics after CRT redirection.
  HANDLE original = GetStdHandle(STD_ERROR_HANDLE), other = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), original, GetCurrentProcess(), &other,
                       0, FALSE, DUPLICATE_SAME_ACCESS) || !SetStdHandle(STD_ERROR_HANDLE, other)) return 9;
  Report(Phase::kClientLocal, EACCES);
  if (!SetStdHandle(STD_ERROR_HANDLE, original)) return 10;
  CloseHandle(other);
  if (_filelength(2) != length) return 11;
  if (!SetEnvironmentVariableW(L"GESHER_ANDROID_DATA_HOST_PATH", L"invalid")) return 12;
  Report(Phase::kBrokerEngine, EACCES);
  if (_filelength(2) != length) return 13;
  std::puts("PASS: independent stderr receipt, preserved errors and isolated destinations");
  return 0;
}
