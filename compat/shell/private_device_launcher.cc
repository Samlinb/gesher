// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "private_device_launcher.h"
#include "account_reply.h"
#include "portable_password_dialog.h"
#include "../usb_storage/private_device_control.h"
#include "../usb_storage/private_device_wire.h"
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

namespace gesher::shell {
#ifdef GESHER_TEST_PRIVATE_ELEVATION
BOOL ExecuteElevationFixture(SHELLEXECUTEINFOW* run);
#endif
namespace {
std::wstring Lower(std::wstring value) {
  for (auto& ch : value) ch = static_cast<wchar_t>(std::towlower(ch));
  return value;
}
std::wstring Quote(const std::wstring& value) {
  std::wstring result = L"\""; size_t slashes = 0;
  for (wchar_t ch : value) {
    if (ch == L'\\') { ++slashes; continue; }
    result.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
    slashes = 0; result += ch;
  }
  result.append(slashes * 2, L'\\'); return result + L'"';
}
DWORD ElevatedRun(const std::wstring& executable, const std::wstring& arguments,
                  account_reply::Receiver* accounts = nullptr, std::string* output = nullptr) {
  SHELLEXECUTEINFOW run{}; run.cbSize = sizeof(run);
  run.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
  run.lpVerb = L"runas"; run.lpFile = executable.c_str();
  run.lpParameters = arguments.c_str(); run.nShow = SW_HIDE;
#ifdef GESHER_TEST_PRIVATE_ELEVATION
  if (!ExecuteElevationFixture(&run)) return GetLastError();
#else
  if (!ShellExecuteExW(&run)) return GetLastError();
#endif
  if (!run.hProcess) return ERROR_INVALID_HANDLE;
  account_reply::Handle child(run.hProcess);
  if (accounts) return accounts->Receive(child.value, output);
  DWORD status = ERROR_PROCESS_ABORTED;
  if (WaitForSingleObject(run.hProcess, INFINITE) == WAIT_OBJECT_0)
    if (!GetExitCodeProcess(run.hProcess, &status)) status = GetLastError();
  return status;
}
DWORD StartAuthority() {
  PWSTR directory = nullptr;
  const HRESULT result = SHGetKnownFolderPath(FOLDERID_ProgramFilesX64,
      KF_FLAG_DONT_VERIFY, nullptr, &directory);
  if (FAILED(result)) return HRESULT_CODE(result);
  const std::wstring executable = std::wstring(directory) +
      L"\\Gesher Raw USB Broker\\gesher-usb-authority.exe";
  CoTaskMemFree(directory);
  return ElevatedRun(executable, L"start-service");
}
bool AnyOf(const std::wstring& value, std::initializer_list<const wchar_t*> candidates) {
  for (const auto* candidate : candidates) if (value == candidate) return true;
  return false;
}
std::wstring Profile() {
  wchar_t buffer[32768]{};
  const DWORD length = GetEnvironmentVariableW(L"GESHER_PROFILE", buffer, 32768);
  if (!length || length >= 32768) return {};
  std::wstring selected = Lower(buffer);
  std::replace(selected.begin(), selected.end(), L'/', L'\\');
  while (selected.size() > 3 && selected.back() == L'\\') selected.pop_back();
  PWSTR local = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, nullptr, &local))) {
    const std::wstring standard = Lower(std::wstring(local) + L"\\Gesher");
    CoTaskMemFree(local);
    if (selected == standard) return {};
  }
  return selected;
}
std::u16string FullPath(const std::u16string& value) {
  const std::wstring path(value.begin(), value.end());
  const DWORD size = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
  if (!size || size > 32768) return {};
  std::vector<wchar_t> resolved(size);
  const DWORD copied = GetFullPathNameW(path.c_str(), size, resolved.data(), nullptr);
  if (!copied || copied >= size) return {};
  return std::u16string(reinterpret_cast<const char16_t*>(resolved.data()), copied);
}
bool ApkPath(const std::u16string& value) {
  const auto path = Lower(std::wstring(value.begin(), value.end()));
  const auto dot = path.find_last_of(L'.');
  return dot != std::wstring::npos && AnyOf(path.substr(dot), {L".apk", L".apks", L".apkm", L".xapk", L".apk+"});
}
std::wstring PublicShellCachePath(const std::wstring& selected_profile) {
  if (!selected_profile.empty()) return selected_profile + L"\\public-shell";
  PWSTR local = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, nullptr, &local)))
    return {};
  const std::wstring cache = std::wstring(local) + L"\\Gesher\\public-shell";
  CoTaskMemFree(local);
  return cache;
}
constexpr wchar_t kPublicShellSynced[] = L"\\.packages-synced-v1";
constexpr char kPublicShellSyncReceipt[] = "Gesher public shell bootstrap v1\n";
bool PublicShellSynced(const std::wstring& cache) {
  HANDLE file = CreateFileW((cache + kPublicShellSynced).c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION info{};
  char receipt[sizeof(kPublicShellSyncReceipt) - 1]{};
  DWORD read = 0;
  const bool complete = GetFileInformationByHandle(file, &info) &&
      !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
      !info.nFileSizeHigh && info.nFileSizeLow == sizeof(receipt) &&
      ReadFile(file, receipt, sizeof(receipt), &read, nullptr) && read == sizeof(receipt) &&
      std::string_view(receipt, sizeof(receipt)) == kPublicShellSyncReceipt;
  CloseHandle(file);
  return complete;
}
DWORD MarkPublicShellSynced(const std::wstring& cache) {
  if (!CreateDirectoryW(cache.c_str(), nullptr)) {
    const DWORD status = GetLastError();
    if (status != ERROR_ALREADY_EXISTS) return status;
  }
  wchar_t temporary[32768]{};
  if (!GetTempFileNameW(cache.c_str(), L"gsp", 0, temporary)) return GetLastError();
  HANDLE file = CreateFileW(temporary, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    const DWORD status = GetLastError(); DeleteFileW(temporary); return status;
  }
  DWORD written = 0;
  DWORD status = ERROR_SUCCESS;
  if (!WriteFile(file, kPublicShellSyncReceipt, sizeof(kPublicShellSyncReceipt) - 1, &written, nullptr) ||
      written != sizeof(kPublicShellSyncReceipt) - 1 || !FlushFileBuffers(file)) status = ERROR_WRITE_FAULT;
  CloseHandle(file);
  // Publish only after every helper succeeds and this receipt is durable. A
  // partial cache, helper failure or interrupted write must remain retryable.
  if (status == ERROR_SUCCESS && !MoveFileExW(temporary, (cache + kPublicShellSynced).c_str(),
      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) status = GetLastError();
  DeleteFileW(temporary);
  return status;
}
DWORD DesktopShell(const std::wstring& selected_profile, const std::wstring& operation,
                   const std::wstring& value, bool desktop,
                   const std::wstring& receipt = {}) {
  std::vector<wchar_t> module(32768);
  const DWORD count = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
  if (!count || count >= module.size()) return ERROR_INVALID_NAME;
  const std::wstring cache = PublicShellCachePath(selected_profile);
  if (cache.empty()) return ERROR_PATH_NOT_FOUND;
  const std::wstring executable(module.data(), count);
  std::wstring command = Quote(executable) + L" public-shell-helper " + operation + L" " +
      Quote(value) + L" " + Quote(cache) + (desktop ? L" --desktop-shortcut" : L"");
  if (!receipt.empty()) command += L" " + Quote(receipt);
  STARTUPINFOW startup{}; startup.cb = sizeof(startup);
  const HANDLE standard_output = GetStdHandle(STD_OUTPUT_HANDLE);
  const HANDLE standard_error = GetStdHandle(STD_ERROR_HANDLE);
  if (standard_output && standard_output != INVALID_HANDLE_VALUE &&
      standard_error && standard_error != INVALID_HANDLE_VALUE) {
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = standard_output;
    startup.hStdError = standard_error;
  }
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
      GetConsoleWindow() ? 0 : CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) return GetLastError();
  CloseHandle(process.hThread);
  DWORD status = ERROR_PROCESS_ABORTED;
  if (WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0)
    if (!GetExitCodeProcess(process.hProcess, &status)) status = GetLastError();
  CloseHandle(process.hProcess); return status;
}
DWORD CallDesktop(usb_storage::PrivateDeviceRequest& request, usb_storage::PrivateDeviceReply* reply) {
  using usb_storage::PortableUnlockPrompt;
  for (unsigned attempt = 0;; ++attempt) {
    *reply = {};
    const DWORD status = usb_storage::CallPrivateDevice(request, reply);
    if (status != ERROR_SUCCESS || reply->portable_prompt == PortableUnlockPrompt::kNone) return status;
    const bool setup = reply->portable_prompt == PortableUnlockPrompt::kSetup;
    if (reply->status != (setup ? ERROR_PASSWORD_RESTRICTION : ERROR_INVALID_PASSWORD)) return ERROR_INVALID_DATA;
    if (attempt == 3) return ERROR_INVALID_PASSWORD;
    request.portable_unlock.reset();
    const DWORD prompted = PromptPortablePassword(setup, attempt != 0,
        std::wstring(request.profile.begin(), request.profile.end()), &request.portable_unlock);
    if (prompted != ERROR_SUCCESS) return prompted;
  }
}
DWORD SyncPublicPackage(const usb_storage::PrivateDeviceRequest& operation, const std::u16string& package,
                        bool desktop) {
  usb_storage::PrivateDeviceRequest request;
  request.operation = usb_storage::PrivateDeviceOperation::kPublicShell;
  request.profile = operation.profile; request.arguments.push_back(package);
  usb_storage::PrivateDeviceReply reply;
  DWORD status = CallDesktop(request, &reply);
  if (status != ERROR_SUCCESS) return status;
  if (reply.status) return reply.status;
  wchar_t directory[32768]{}, path[32768]{};
  if (!GetTempPathW(32768, directory) || !GetTempFileNameW(directory, L"gsp", 0, path)) return GetLastError();
  HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_TEMPORARY, nullptr);
  if (file == INVALID_HANDLE_VALUE) { status = GetLastError(); DeleteFileW(path); return status; }
  DWORD written = 0;
  if (!WriteFile(file, reply.output.data(), static_cast<DWORD>(reply.output.size()), &written, nullptr) ||
      written != reply.output.size() || !FlushFileBuffers(file)) status = ERROR_WRITE_FAULT;
  else status = DesktopShell(std::wstring(operation.profile.begin(), operation.profile.end()), L"sync", path, desktop);
  CloseHandle(file); DeleteFileW(path); return status;
}
std::vector<std::u16string> ReceiptPackages(const std::string& output) {
  std::vector<std::u16string> packages;
  for (size_t at = 0; at < output.size();) {
    const size_t end = output.find('\n', at);
    const auto line = output.substr(at, end == std::string::npos ? end : end - at);
    at = end == std::string::npos ? output.size() : end + 1;
    if (line.starts_with("installed\t") || line.starts_with("launched\t") || line.starts_with("package\t")) {
      const auto start = line.find('\t') + 1, stop = line.find('\t', start);
      const auto name = line.substr(start, stop == std::string::npos ? stop : stop - start);
      if (name.empty() || name.size() > 255 || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") != std::string::npos) continue;
      const std::u16string package(name.begin(), name.end());
      if (std::find(packages.begin(), packages.end(), package) == packages.end()) packages.push_back(package);
    }
  }
  return packages;
}
DWORD SyncPublicPackagesOnStart(const usb_storage::PrivateDeviceRequest& operation) {
  const auto cache = PublicShellCachePath(std::wstring(operation.profile.begin(), operation.profile.end()));
  if (cache.empty()) return ERROR_PATH_NOT_FOUND;
  if (PublicShellSynced(cache)) return ERROR_SUCCESS;
  usb_storage::PrivateDeviceRequest request;
  request.operation = usb_storage::PrivateDeviceOperation::kList;
  request.profile = operation.profile;
  usb_storage::PrivateDeviceReply reply;
  DWORD status = CallDesktop(request, &reply);
  if (status != ERROR_SUCCESS) return status;
  if (reply.status != ERROR_SUCCESS) return reply.status;
  // One existing package does not prove the upgrade's cache is complete: an
  // earlier launch or an interrupted bootstrap may have published only it.
  for (const auto& package : ReceiptPackages(reply.output)) {
    const DWORD result = SyncPublicPackage(operation, package, false);
    if (result != ERROR_SUCCESS) status = result;
  }
  return status == ERROR_SUCCESS ? MarkPublicShellSynced(cache) : status;
}
bool PrintObservedExit(const std::string& output, DWORD status) {
  bool observed = false;
  for (size_t at = 0; at < output.size();) {
    const auto end = output.find('\n', at);
    const auto line = output.substr(at, end == output.npos ? end : end - at);
    at = end == output.npos ? output.size() : end + 1;
    if (!line.starts_with("exited\t")) continue;
    const auto separator = line.find('\t', 7);
    if (separator == line.npos) continue;
    const auto package = line.substr(7, separator - 7), code = line.substr(separator + 1);
    if (package.empty() || package.size() > 255 ||
        package.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") != package.npos) continue;
    int32_t exited = 0;
    const auto parsed = std::from_chars(code.data(), code.data() + code.size(), exited);
    if (parsed.ec != std::errc{} || parsed.ptr != code.data() + code.size() || static_cast<DWORD>(exited) != status) continue;
    std::printf("the process of %s ended (exit code %d)\n", package.c_str(), exited);
    observed = true;
  }
  return observed;
}
// A hidden gesher-launch (Explorer, the Control Panel) reads no output; it shows
// only the text in the file named by GESHER_LAUNCH_ERROR_FILE. Without this, a
// failed protected launch exits silently. The operator's own message stays in
// the private log (see PrivateDeviceOperator), so report the actual status and
// where to find details. Fill only an existing empty caller-supplied file; keep
// any more specific reason. The elevated retry never calls this function.
void WriteLaunchFailureFile(DWORD status, std::string_view output = {}) {
  wchar_t path[32768]{};
  const DWORD length = GetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", path, 32768);
  if (!length || length >= 32768) return;
  // Every protected operation needs the machine runtime's services. A missing
  // registration (portable extraction, a portable update or an interrupted
  // elevated runtime Setup) is a setup step, not an app failure.
  const char* key = status == ERROR_SERVICE_DOES_NOT_EXIST ? "protected_launch_runtime_missing"
                                                           : "protected_launch_failed";
  // A launch by file can have an install receipt before the failure.
  while (!output.empty()) {
    const auto end = output.find('\n');
    if (end == output.npos) break;
    auto line = output.substr(0, end);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line == "launch-failed\tmissing-package") key = "protected_launch_missing";
    if (line == "launch-failed\tnot-ready") key = "protected_launch_not_ready";
    output.remove_prefix(end + 1);
  }
  std::wstring message = GesherUiText(GesherUiCurrentLanguage(), key);
  const auto marker = message.find(L"{0}");
  if (marker != std::wstring::npos) message.replace(marker, 3, std::to_wstring(static_cast<unsigned long>(status)));
  const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, message.data(),
      static_cast<int>(message.size()), nullptr, 0, nullptr, nullptr);
  if (size <= 0) return;
  std::string text(static_cast<size_t>(size), '\0');
  if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, message.data(),
      static_cast<int>(message.size()), text.data(), size, nullptr, nullptr) != size) return;
  HANDLE file = CreateFileW(path, GENERIC_WRITE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
      nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  BY_HANDLE_FILE_INFORMATION info{};
  if (GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) &&
      !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
      info.nNumberOfLinks == 1 && !info.nFileSizeHigh && !info.nFileSizeLow) {
    DWORD written = 0;
    if (!WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) ||
        written != text.size()) {
      // Do not leave a truncated UTF-8 reason if the write could not finish.
      LARGE_INTEGER beginning{};
      if (SetFilePointerEx(file, beginning, nullptr, FILE_BEGIN)) SetEndOfFile(file);
    }
  }
  CloseHandle(file);
}
}
int CompletePrivateApkInfo(const std::wstring& report) {
  HANDLE input = CreateFileW(report.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (input == INVALID_HANDLE_VALUE) return static_cast<int>(GetLastError());
  BY_HANDLE_FILE_INFORMATION info{}; DWORD count = 0;
  std::string contents;
  DWORD status = ERROR_INVALID_DATA;
  if (GetFileInformationByHandle(input, &info) &&
      !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
      info.nNumberOfLinks == 1 && !info.nFileSizeHigh && info.nFileSizeLow && info.nFileSizeLow <= 65536) {
    contents.resize(info.nFileSizeLow);
    if (ReadFile(input, contents.data(), info.nFileSizeLow, &count, nullptr) && count == info.nFileSizeLow)
      status = ERROR_SUCCESS;
  }
  CloseHandle(input);
  if (status) return static_cast<int>(status);
  std::string package; bool identified = false;
  for (size_t at = 0; at < contents.size();) {
    const auto end = contents.find('\n', at);
    const auto line = contents.substr(at, end == contents.npos ? end : end - at);
    at = end == contents.npos ? contents.size() : end + 1;
    if (!line.starts_with("package=")) continue;
    if (identified) return ERROR_INVALID_DATA;
    package = line.substr(8); identified = true;
  }
  if (package.empty() || package.size() > 255 || package.find_first_not_of(
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") != package.npos) return ERROR_INVALID_DATA;
  usb_storage::PrivateDeviceRequest request;
  request.operation = usb_storage::PrivateDeviceOperation::kList;
  const auto profile = Profile(); request.profile.assign(profile.begin(), profile.end());
  usb_storage::PrivateDeviceReply reply;
  status = CallDesktop(request, &reply);
  if (status == ERROR_SERVICE_NOT_ACTIVE) {
    status = StartAuthority();
    if (!status) status = CallDesktop(request, &reply);
  }
  if (!status) status = reply.status;
  if (status == ERROR_ELEVATION_REQUIRED) {
    std::vector<wchar_t> executable(32768);
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size()) return ERROR_INVALID_NAME;
    status = ElevatedRun(std::wstring(executable.data(), length),
        L"--private-elevated --private-profile " + Quote(profile) + L" start");
    if (!status) {
      reply = {}; status = CallDesktop(request, &reply);
      if (!status) status = reply.status;
    }
  }
  if (status) return static_cast<int>(status);
  const auto packages = ReceiptPackages(reply.output);
  const std::u16string name(package.begin(), package.end());
  const bool installed = std::find(packages.begin(), packages.end(), name) != packages.end();
  std::string metadata = "format=Gesher public shell v1\npackage=" + package + "\ninstalled=false\n";
  if (installed) {
    request.operation = usb_storage::PrivateDeviceOperation::kPublicShell;
    request.arguments = {name}; reply = {};
    status = CallDesktop(request, &reply);
    if (!status) status = reply.status;
    if (status) return static_cast<int>(status);
    metadata = std::move(reply.output);
  }
  wchar_t temporary[32768]{}, path[32768]{};
  if (!GetTempPathW(32768, temporary) || !GetTempFileNameW(temporary, L"gsi", 0, path))
    return static_cast<int>(GetLastError());
  HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) { status = GetLastError(); DeleteFileW(path); return static_cast<int>(status); }
  DWORD written = 0;
  if (!WriteFile(file, metadata.data(), static_cast<DWORD>(metadata.size()), &written, nullptr) ||
      written != metadata.size() || !FlushFileBuffers(file)) status = ERROR_WRITE_FAULT;
  else status = DesktopShell(profile, L"report-installed", report, false, path);
  CloseHandle(file); DeleteFileW(path);
  return static_cast<int>(status);
}
std::optional<int> RoutePrivateDevice(int argc, wchar_t** argv) {
  if (argc <= 1) return std::nullopt;
  bool elevated_retry = std::wstring(argv[1]) == L"--private-elevated";
  int start = elevated_retry ? 2 : 1;
  std::wstring profile;
  if (start + 1 < argc && std::wstring(argv[start]) == L"--private-profile") {
    profile = argv[start + 1]; start += 2;
  } else profile = Profile();
  std::wstring account_key;
  if (elevated_retry && start < argc && std::wstring_view(argv[start]) == L"--account-reply") {
    if (start + 2 >= argc || !account_reply::ValidKey(argv[start + 1])) return ERROR_INVALID_PARAMETER;
    account_key = argv[start + 1];
    start += 2;
    if (std::wstring_view(argv[start]) != L"accounts") return ERROR_INVALID_PARAMETER;
  }
  if (start >= argc) return ERROR_INVALID_PARAMETER;
  const auto command = Lower(argv[start]);
  if ((elevated_retry || IsUserAnAdmin()) && command == L"app-isolation" && argc == start + 3 &&
      Lower(argv[start + 2]) == L"unisolated") {
    const std::wstring warning = L"Run " + std::wstring(argv[start + 1]) +
        L" without AppContainer isolation?\n\nThe application can access this Windows user's files, "
        L"network and programs. Its own installed data and software keys will be exposed to other "
        L"programs running as this Windows user. Other isolated applications remain private.\n\n"
        L"Only continue if you trust this application. Re-enabling isolation cannot erase copies already made.";
    if (MessageBoxW(nullptr, warning.c_str(), L"Gesher app isolation", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
      return ERROR_CANCELLED;
  }
  if (AnyOf(command, {L"apk-info", L"apk-icon", L"cameras", L"control-panel", L"settings",
                     L"dashboard", L"gui", L"protected-launch"})) return std::nullopt;
  // Explicit standalone modes retain their isolated supervisor. They cannot
  // attach to or read the installed private device's data.
  for (int i = start + 1; i < argc; ++i)
    if (AnyOf(Lower(argv[i]), {L"--single-process", L"--system-server"})) return std::nullopt;
  using usb_storage::PrivateDeviceOperation;
  usb_storage::PrivateDeviceRequest request;
  request.profile.assign(reinterpret_cast<const char16_t*>(profile.data()), profile.size());
  wchar_t display[25]{};
  const DWORD display_length = GetEnvironmentVariableW(L"GESHER_DISPLAY", display, std::size(display));
  if (display_length < std::size(display))
    request.presentation.display.assign(reinterpret_cast<const char16_t*>(display), display_length);
  if (display_length >= std::size(display) ||
      !usb_storage::private_device_wire::ValidDisplay(request.presentation.display)) {
    if (!elevated_retry && (command == L"launch" || ApkPath(std::u16string(command.begin(), command.end()))))
      WriteLaunchFailureFile(ERROR_INVALID_PARAMETER);
    return ERROR_INVALID_PARAMETER;
  }
  request.presentation.surface_trace = GetEnvironmentVariableW(L"GESHER_SURFACE_TRACE_INVALIDATION", nullptr, 0) != 0;
  request.presentation.window_debug = GetEnvironmentVariableW(L"GESHER_WINDOW_DEBUG", nullptr, 0) != 0;
  int first_argument = start + 1;
  if (command == L"start") request.operation = PrivateDeviceOperation::kEnsureDevice;
  else if (command == L"logs-location") request.operation = PrivateDeviceOperation::kLogsLocation;
  else if (command == L"export-logs") request.operation = PrivateDeviceOperation::kExportLogs;
  else if (command == L"status") request.operation = PrivateDeviceOperation::kStatus;
  else if (command == L"list") request.operation = PrivateDeviceOperation::kList;
  // Only the single-package status query returns on the caller's console.
  // Revocation and every other device-admin form remain sensitive commands.
  else if (command == L"device-admin" && argc == start + 2)
    request.operation = PrivateDeviceOperation::kDeviceAdminStatus;
  else if (command == L"app-isolation" && (argc == start + 2 ||
      (argc == start + 3 && std::wstring_view(argv[start + 2]) == L"status"))) {
    request.operation = PrivateDeviceOperation::kIsolationStatus;
    argc = start + 2;
  }
  else if (command == L"desktop-state") {
    request.operation = PrivateDeviceOperation::kPublicShell;
    if (argc == first_argument) request.arguments.push_back(u"@desktop");
    else if (argc == first_argument + 2 && std::wstring(argv[first_argument]) == L"claim") {
      const std::wstring value = L"@panel-claim:" + std::wstring(argv[first_argument + 1]);
      request.arguments.emplace_back(value.begin(), value.end());
    } else return ERROR_INVALID_PARAMETER;
    first_argument = argc;
  }
  else if (command == L"shutdown") request.operation = PrivateDeviceOperation::kShutdown;
  else if (command == L"install") request.operation = PrivateDeviceOperation::kInstall;
  else if (command == L"uninstall") request.operation = PrivateDeviceOperation::kUninstall;
  else if (command == L"clear-data") request.operation = PrivateDeviceOperation::kClearData;
  else if (command == L"backup") request.operation = PrivateDeviceOperation::kBackup;
  else if (command == L"sync-shortcuts") request.operation = PrivateDeviceOperation::kList;
  else if (command == L"launch") request.operation = PrivateDeviceOperation::kLaunch;
  else if (AnyOf(command, {L"proxy", L"windows", L"special-access", L"device-admin", L"accounts",
      L"settings-closed", L"settings-shown", L"spell-checker", L"mobile-data", L"app-isolation",
      L"view", L"toast-activated", L"network-access", L"desktop-settings", L"sync-shortcuts"})) {
    request.operation = PrivateDeviceOperation::kCommand; first_argument = start;
  } else {
    const auto dot = command.find_last_of(L'.');
    if (dot == std::wstring::npos || !AnyOf(command.substr(dot), {L".apk", L".apks", L".apkm", L".xapk", L".apk+"}))
      return std::nullopt;
    request.operation = PrivateDeviceOperation::kLaunch; first_argument = start;
  }
  for (int i = first_argument; i < argc; ++i) {
    const std::wstring argument(argv[i]);
    request.arguments.emplace_back(reinterpret_cast<const char16_t*>(argument.data()), argument.size());
  }
  if (request.operation == PrivateDeviceOperation::kEnsureDevice && request.arguments.size() == 2 &&
      request.arguments[0] == u"--legacy-documents-drive" && request.arguments[1].size() == 1) {
    const wchar_t drive = static_cast<wchar_t>(towupper(request.arguments[1][0]));
    if (drive < L'A' || drive > L'Z') return ERROR_INVALID_PARAMETER;
    request.legacy_documents_drive = static_cast<char16_t>(drive); request.arguments.clear();
  }
  if (request.operation == PrivateDeviceOperation::kInstall) {
    for (auto& argument : request.arguments) {
      if (argument == u"--confirmed") break;
      if (!argument.empty() && argument[0] != u'-') {
        argument = FullPath(argument);
        if (argument.empty()) return ERROR_INVALID_NAME;
      }
    }
  } else if (request.operation == PrivateDeviceOperation::kLaunch && !request.arguments.empty()) {
    if (ApkPath(request.arguments[0])) request.arguments[0] = FullPath(request.arguments[0]);
    const bool explicit_window = std::any_of(request.arguments.begin(), request.arguments.end(), [](const auto& argument) {
      return argument == u"--window" || argument == u"--hidden-window" || argument == u"--headless";
    });
    if (!explicit_window) {
      wchar_t window[32]{};
      GetEnvironmentVariableW(L"GESHER_APP_WINDOW", window, 32);
      if (std::wstring_view(window) == L"headless") request.arguments.push_back(u"--headless");
      else if (std::wstring_view(window) == L"hidden") request.arguments.push_back(u"--hidden-window");
    }
    const bool explicit_wait = std::find(request.arguments.begin(), request.arguments.end(), u"--wait") != request.arguments.end();
    const bool explicit_detach = std::find(request.arguments.begin(), request.arguments.end(), u"--detach") != request.arguments.end();
    wchar_t detach[8]{};
    GetEnvironmentVariableW(L"GESHER_LAUNCH_DETACH", detach, 8);
    if (!explicit_wait && !explicit_detach) request.arguments.push_back(detach[0] == L'1' ? u"--detach" : u"--wait");
  } else if (request.operation == PrivateDeviceOperation::kExportLogs && request.arguments.size() == 1) {
    request.arguments[0] = FullPath(request.arguments[0]);
    if (request.arguments[0].empty()) return ERROR_INVALID_NAME;
  } else if (request.operation == PrivateDeviceOperation::kBackup && request.arguments.size() == 2) {
    request.arguments[1] = FullPath(request.arguments[1]);
    if (request.arguments[1].empty()) return ERROR_INVALID_NAME;
  }
  const bool list_accounts = account_reply::IsList(request);
  if (!account_key.empty() && !list_accounts) return ERROR_INVALID_PARAMETER;
  usb_storage::PrivateDeviceReply reply;
  DWORD status = CallDesktop(request, &reply);
  if (!elevated_retry && status == ERROR_SERVICE_NOT_ACTIVE) {
    status = StartAuthority();
    if (status == ERROR_SUCCESS) status = CallDesktop(request, &reply);
  }
  if (status == ERROR_SUCCESS) status = reply.status;
  if (!elevated_retry && status == ERROR_ELEVATION_REQUIRED) {
    std::vector<wchar_t> path(32768);
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) status = ERROR_INVALID_NAME;
    else {
      std::wstring arguments = L"--private-elevated --private-profile " + Quote(profile);
      account_reply::Receiver receiver;
      if (list_accounts) {
        status = receiver.Create();
        if (status != ERROR_SUCCESS) {
          std::fprintf(stderr, "Gesher private device operation failed (status %lu).\n",
                       static_cast<unsigned long>(status));
          return static_cast<int>(status);
        }
        arguments += L" --account-reply " + receiver.key();
      }
      const bool prepare_only = !usb_storage::private_device_wire::Sensitive(request.operation);
      if (prepare_only) {
        arguments += L" start";
        if (request.legacy_documents_drive) arguments += L" --legacy-documents-drive " + std::wstring(1, request.legacy_documents_drive);
      }
      else for (int i = start; i < argc; ++i) arguments += L" " + Quote(argv[i]);
      status = ElevatedRun(std::wstring(path.data(), length), arguments,
                           list_accounts ? &receiver : nullptr, &reply.output);
      // Only data that crossed the elevated return channel is a list. A failed
      // launch leaves the first reply's output behind, which is not one.
      if (list_accounts && status != ERROR_SUCCESS) reply.output.clear();
      if (status == ERROR_SUCCESS && prepare_only) {
        status = CallDesktop(request, &reply);
        if (status == ERROR_SUCCESS) status = reply.status;
      }
    }
  }
  // A failed direct call keeps the output the authority returned with its
  // status, as every other command does. The sentinel is only for success.
  if (list_accounts && status == ERROR_SUCCESS) {
    if (!account_key.empty()) return static_cast<int>(account_reply::Send(account_key, reply.output));
    if (request.arguments.back() == u"list-encoded" && reply.output.empty())
      reply.output = "accounts-empty\n";
  }
  const bool confirmed_install = std::find(request.arguments.begin(), request.arguments.end(), u"--confirmed")
      != request.arguments.end();
  if (status == ERROR_SUCCESS && request.operation == PrivateDeviceOperation::kInstall &&
      reply.output.starts_with("installed\t")) {
    // Preserve the readable CLI/portable confirmation. Confirmed GUI callers
    // also receive the actual bounded receipt for machine integration.
    if (confirmed_install) std::fwrite(reply.output.data(), 1, reply.output.size(), stdout);
    for (const auto& package : ReceiptPackages(reply.output))
      std::printf("installed %s\n", std::string(package.begin(), package.end()).c_str());
  } else if (!reply.output.empty()) std::fwrite(reply.output.data(), 1, reply.output.size(), stdout);
  if (status == ERROR_SUCCESS && !elevated_retry) {
    DWORD integrated = ERROR_SUCCESS;
    if (request.operation == PrivateDeviceOperation::kUninstall && request.arguments.size() == 1) {
      integrated = DesktopShell(profile, L"remove", std::wstring(request.arguments[0].begin(), request.arguments[0].end()), false);
    } else if (request.operation == PrivateDeviceOperation::kInstall || request.operation == PrivateDeviceOperation::kLaunch || command == L"sync-shortcuts") {
      const bool desktop = std::find(request.arguments.begin(), request.arguments.end(), u"--desktop-shortcut") != request.arguments.end();
      for (const auto& package : ReceiptPackages(reply.output)) {
        const DWORD result = SyncPublicPackage(request, package, desktop);
        if (result != ERROR_SUCCESS) integrated = result;
      }
    } else if (request.operation == PrivateDeviceOperation::kEnsureDevice)
      integrated = SyncPublicPackagesOnStart(request);
    if (integrated != ERROR_SUCCESS) std::fprintf(stderr, "Gesher desktop integration failed (Windows error %lu).\n", static_cast<unsigned long>(integrated));
  }
  const bool application_exit = request.operation == PrivateDeviceOperation::kLaunch && PrintObservedExit(reply.output, status);
  if (status != ERROR_SUCCESS && !application_exit && !elevated_retry && status != ERROR_CANCELLED &&
      request.operation == PrivateDeviceOperation::kLaunch) WriteLaunchFailureFile(status, reply.output);
  if (status != ERROR_SUCCESS && !application_exit) std::fprintf(stderr,
      "Gesher private device operation failed (status %lu).\n",
      static_cast<unsigned long>(status));
  if (status == ERROR_SERVICE_DOES_NOT_EXIST && !application_exit) std::fputs(
      "The protected Android runtime is not installed on this PC. Run protected-runtime-setup.exe from the folder that contains gesher-app.exe as administrator, then retry.\n", stderr);
  if (status == ERROR_INVALID_DRIVE) std::fputs(
      "Saved drive-relative document grants need their original Windows drive. Before first import, run gesher-app start --legacy-documents-drive D with the original drive letter.\n", stderr);
  return static_cast<int>(status);
}
}
