// Isolated desktop routing boundary, with explicit IPC and public-shell helper
// stand-ins. Startup synchronization uses the real launcher, temporary receipt
// files and child processes. Actual SCM authentication, Java shell integration,
// private application execution and consent run in installed CI.
#include "../../compat/shell/private_device_launcher.h"
#include "../../compat/usb_storage/private_device_control.h"
#include "../../compat/usb_storage/private_device_wire.h"
#include "../../compat/usb_storage/protected_process_environment.h"
#include "../../compat/usb_storage/published_device_file.h"
#include "../../compat/usb_storage/confirmed_install_inputs.h"
#include "../../compat/framework/held_installation_code.h"
#include <aclapi.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {
using namespace gesher::usb_storage;
PrivateDeviceRequest captured;
DWORD transport = ERROR_SUCCESS, response = ERROR_ACCESS_DENIED;
std::string response_output;
int calls = 0, checks = 0;
struct SyncReplies {
  bool enabled = false;
  DWORD list_transport = ERROR_SUCCESS, list_status = ERROR_SUCCESS;
  std::string list_output = "package\torg.example.first\tFirst\npackage\torg.example.second\tSecond\n";
  std::u16string failed_package;
  std::vector<PrivateDeviceRequest> requests;
} sync_replies;
void Check(bool value, const char* message) {
  ++checks;
  if (!value) { std::fprintf(stderr, "FAIL private desktop route: %s\n", message); std::exit(1); }
}
std::optional<int> Route(std::initializer_list<const wchar_t*> arguments) {
  std::vector<std::wstring> owned{L"isolated-routing-fixture.exe"};
  for (const auto* argument : arguments) owned.emplace_back(argument);
  std::vector<wchar_t*> argv;
  for (auto& argument : owned) argv.push_back(argument.data());
  return gesher::shell::RoutePrivateDevice(static_cast<int>(argv.size()), argv.data());
}
std::string PublicReceipt(const std::string& package) {
  return "format=Gesher public shell v1\npackage=" + package +
      "\nowner=00000000-0000-0000-0000-000000000001\nlabel=Startup fixture\n"
      "version_code=1\nversion_name=1.0\nlauncher=" +
      (package == "org.example.first" ? "true" : "false") + "\nschemes=\nicon=\n";
}
bool IsFile(const std::wstring& path) {
  const DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}
bool ReadText(const std::wstring& path, std::string* text) {
  // The launcher still owns the receipt with write access while its helper reads it.
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{};
  bool ok = GetFileSizeEx(file, &size) && size.QuadPart >= 0 && size.QuadPart <= 65536;
  if (ok) {
    text->resize(static_cast<size_t>(size.QuadPart));
    DWORD count = 0;
    ok = ReadFile(file, text->data(), static_cast<DWORD>(text->size()), &count, nullptr) &&
        count == text->size();
  }
  CloseHandle(file);
  return ok;
}
bool WriteText(const std::wstring& path, const std::string& text) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  DWORD count = 0;
  const bool ok = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &count, nullptr) &&
      count == text.size();
  CloseHandle(file);
  return ok;
}
bool MakeDirectory(const std::wstring& path) {
  if (CreateDirectoryW(path.c_str(), nullptr)) return true;
  if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
  const DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}
int PublicShellHelper(int argc, wchar_t** argv) {
  // Reject an unexpected --desktop-shortcut as well as any other operation.
  if (argc != 5 || std::wstring(argv[2]) != L"sync") return ERROR_INVALID_PARAMETER;
  wchar_t expected[32768]{};
  const DWORD length = GetEnvironmentVariableW(L"GESHER_TEST_PUBLIC_SHELL_CACHE", expected, std::size(expected));
  if (!length || length >= std::size(expected) ||
      CompareStringOrdinal(expected, -1, argv[4], -1, TRUE) != CSTR_EQUAL)
    return ERROR_INVALID_PARAMETER;
  std::string receipt;
  if (!ReadText(argv[3], &receipt)) return ERROR_READ_FAULT;
  std::wstring package;
  if (receipt == PublicReceipt("org.example.first")) package = L"org.example.first";
  else if (receipt == PublicReceipt("org.example.second")) package = L"org.example.second";
  else return ERROR_INVALID_DATA;
  const std::wstring cache(argv[4]);
  if (package == L"org.example.second" && IsFile(cache + L"\\.fail-helper-second"))
    return ERROR_WRITE_FAULT;
  if (!MakeDirectory(cache) || !MakeDirectory(cache + L"\\" + package)) return ERROR_CANNOT_MAKE;
  return WriteText(cache + L"\\" + package + L"\\metadata.properties", receipt)
      ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
}
struct SyncFixture {
  std::wstring profile, cache, marker;
  explicit SyncFixture(const wchar_t* name) {
    wchar_t temp[32768]{};
    Check(GetTempPathW(static_cast<DWORD>(std::size(temp)), temp) != 0, "startup fixture temporary root");
    profile = std::wstring(temp) + L"gesher start sync " + std::to_wstring(GetCurrentProcessId()) + L" " + name;
    cache = profile + L"\\public-shell";
    marker = cache + L"\\.packages-synced-v1";
    Check(CreateDirectoryW(profile.c_str(), nullptr), "create fresh owned startup profile");
    Check(SetEnvironmentVariableW(L"GESHER_PROFILE", profile.c_str()) &&
        SetEnvironmentVariableW(L"GESHER_TEST_PUBLIC_SHELL_CACHE", cache.c_str()), "select isolated startup profile");
    sync_replies = {}; sync_replies.enabled = true;
    transport = response = ERROR_SUCCESS;
  }
  ~SyncFixture() {
    for (const auto* package : {L"org.example.first", L"org.example.second"}) {
      const auto directory = cache + L"\\" + package;
      const auto metadata = directory + L"\\metadata.properties";
      if (IsFile(metadata)) Check(DeleteFileW(metadata.c_str()), "remove owned helper metadata");
      if (GetFileAttributesW(directory.c_str()) != INVALID_FILE_ATTRIBUTES)
        Check(RemoveDirectoryW(directory.c_str()), "remove owned package directory");
    }
    for (const auto& path : {marker, cache + L"\\.fail-helper-second"})
      if (IsFile(path)) Check(DeleteFileW(path.c_str()), "remove owned startup fixture state");
    if (GetFileAttributesW(cache.c_str()) != INVALID_FILE_ATTRIBUTES)
      Check(RemoveDirectoryW(cache.c_str()), "remove empty public cache");
    Check(RemoveDirectoryW(profile.c_str()), "remove owned startup profile");
    SetEnvironmentVariableW(L"GESHER_PROFILE", nullptr);
    SetEnvironmentVariableW(L"GESHER_TEST_PUBLIC_SHELL_CACHE", nullptr);
    sync_replies.enabled = false;
  }
  void Requests(std::initializer_list<PrivateDeviceOperation> expected) const {
    Check(sync_replies.requests.size() == expected.size() &&
        std::equal(expected.begin(), expected.end(), sync_replies.requests.begin(),
            [](auto operation, const auto& request) { return operation == request.operation; }),
        "startup makes exactly the expected IPC calls");
    for (const auto& request : sync_replies.requests) {
      const std::wstring selected(request.profile.begin(), request.profile.end());
      Check(CompareStringOrdinal(selected.c_str(), -1, profile.c_str(), -1, TRUE) == CSTR_EQUAL,
          "all startup requests keep the selected profile");
    }
    sync_replies.requests.clear();
  }
  bool Metadata(const wchar_t* package) const {
    std::string text;
    const std::wstring name(package);
    return ReadText(cache + L"\\" + name + L"\\metadata.properties", &text) &&
        text == PublicReceipt(std::string(name.begin(), name.end()));
  }
};
void StartSynchronization() {
  using Op = PrivateDeviceOperation;
  {
    SyncFixture fixture(L"partial");
    Check(MakeDirectory(fixture.cache) && MakeDirectory(fixture.cache + L"\\org.example.first") &&
        WriteText(fixture.cache + L"\\org.example.first\\metadata.properties", ""),
        "seed one incomplete package entry from an earlier launch");
    sync_replies.failed_package = u"org.example.second";
    Check(Route({L"start"}) == ERROR_SUCCESS, "package sync failure does not undo a successful start");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && !fixture.Metadata(L"org.example.second") &&
        !IsFile(fixture.marker), "partial cache is repaired but incomplete synchronization is not committed");
    sync_replies.failed_package.clear();
    Check(Route({L"start"}) == ERROR_SUCCESS, "next start retries incomplete package synchronization");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && fixture.Metadata(L"org.example.second") &&
        IsFile(fixture.marker), "both launchable and non-launchable packages are published before completion");
    Check(Route({L"start"}) == ERROR_SUCCESS, "completed synchronization keeps the fast startup path");
    fixture.Requests({Op::kEnsureDevice});
    Check(WriteText(fixture.marker, ""), "simulate a truncated completion record");
    Check(Route({L"start"}) == ERROR_SUCCESS, "a truncated completion record does not suppress recovery");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(Route({L"start"}) == ERROR_SUCCESS, "recovery writes a usable completion record");
    fixture.Requests({Op::kEnsureDevice});
  }
  {
    SyncFixture fixture(L"list errors");
    sync_replies.list_transport = ERROR_TIMEOUT;
    Check(Route({L"start"}) == ERROR_SUCCESS, "list transport failure preserves the successful start");
    fixture.Requests({Op::kEnsureDevice, Op::kList});
    Check(!IsFile(fixture.marker), "transport failure cannot mark synchronization complete");
    sync_replies.list_transport = ERROR_SUCCESS; sync_replies.list_status = ERROR_ACCESS_DENIED;
    Check(Route({L"start"}) == ERROR_SUCCESS, "list service failure preserves the successful start");
    fixture.Requests({Op::kEnsureDevice, Op::kList});
    Check(!IsFile(fixture.marker), "service failure cannot mark synchronization complete");
    sync_replies.list_status = ERROR_SUCCESS;
    Check(Route({L"start"}) == ERROR_SUCCESS, "list failure is retried on the following start");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && fixture.Metadata(L"org.example.second") &&
        IsFile(fixture.marker), "list recovery publishes every package");
  }
  {
    SyncFixture fixture(L"helper failure");
    const auto blocker = fixture.cache + L"\\.fail-helper-second";
    Check(MakeDirectory(fixture.cache) && WriteText(blocker, ""), "arrange an isolated helper write failure");
    Check(Route({L"start"}) == ERROR_SUCCESS, "helper failure does not undo a successful start");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && !fixture.Metadata(L"org.example.second") &&
        !IsFile(fixture.marker), "a failed child helper cannot complete synchronization");
    Check(DeleteFileW(blocker.c_str()), "remove the isolated helper failure");
    Check(Route({L"start"}) == ERROR_SUCCESS, "next start retries after a child helper failure");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.second") && IsFile(fixture.marker), "helper recovery commits the complete cache");
  }
  {
    SyncFixture fixture(L"empty");
    sync_replies.list_output.clear();
    Check(Route({L"start"}) == ERROR_SUCCESS, "start with no installed packages succeeds");
    fixture.Requests({Op::kEnsureDevice, Op::kList});
    Check(IsFile(fixture.marker) && !fixture.Metadata(L"org.example.first"),
        "a successfully enumerated empty device completes without a package helper");
    Check(Route({L"start"}) == ERROR_SUCCESS, "an empty device does not repeat enumeration on every start");
    fixture.Requests({Op::kEnsureDevice});
  }
  {
    SyncFixture fixture(L"profile selection");
    response = ERROR_ACCESS_DENIED;
    Check(Route({L"start"}) == ERROR_ACCESS_DENIED, "a refused start does not attempt public synchronization");
    fixture.Requests({Op::kEnsureDevice});
    response = ERROR_SUCCESS;
    Check(Route({L"--private-elevated", L"--private-profile", fixture.profile.c_str(), L"start"}) == ERROR_SUCCESS,
        "the elevated preparation child does not integrate the desktop");
    fixture.Requests({Op::kEnsureDevice});
    Check(!IsFile(fixture.marker), "refused and elevated-only starts do not create completion records");
    const auto unselected = fixture.profile + L"\\unselected";
    Check(CreateDirectoryW(unselected.c_str(), nullptr) &&
        SetEnvironmentVariableW(L"GESHER_PROFILE", unselected.c_str()), "select a different environment profile");
    Check(Route({L"--private-profile", fixture.profile.c_str(), L"start"}) == ERROR_SUCCESS,
        "an explicit profile overrides the environment for public synchronization");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && fixture.Metadata(L"org.example.second") &&
        IsFile(fixture.marker) &&
        GetFileAttributesW((unselected + L"\\public-shell").c_str()) == INVALID_FILE_ATTRIBUTES,
        "metadata and completion record belong to the requested profile only");
    Check(RemoveDirectoryW(unselected.c_str()), "remove unused environment profile");
  }
  std::puts("PASS startup synchronization: real routing, receipt files and child processes; IPC and helper stand-ins");
}
void ConfirmedInputs() {
  wchar_t temp[32768]{};
  Check(GetTempPathW(static_cast<DWORD>(std::size(temp)), temp) != 0, "snapshot fixture root");
  const auto root = std::wstring(temp) + L"gesher-confirmed-inputs-" + std::to_wstring(GetCurrentProcessId());
  Check(CreateDirectoryW(root.c_str(), nullptr), "fresh owned input directory");
  const std::vector<std::wstring> names{L"base.apk", L"base.dm", L"split_feature.core.apk",
      L"split_feature.core.dm", L"config.en.apk", L"unrelated.apk", L"unrelated.dm", L"split_foreign.apk"};
  for (const auto& name : names) {
    HANDLE file = CreateFileW((root + L"\\" + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    Check(file != INVALID_HANDLE_VALUE, "create actual disposable input");
    CloseHandle(file);
  }
  Check(CreateDirectoryW((root + L"\\split_foreign.dm").c_str(), nullptr), "foreign invalid metadata");
  std::vector<std::wstring> paths;
  Check(ConfirmedInstallCompanions(root + L"\\base.apk", &paths) == ERROR_SUCCESS, "enumerate full selected snapshot");
  std::sort(paths.begin(), paths.end());
  std::vector<std::wstring> expected;
  for (const auto* name : {L"base.dm", L"split_feature.core.apk", L"split_feature.core.dm", L"config.en.apk", L"split_foreign.apk"})
    expected.push_back(root + L"\\" + name);
  std::sort(expected.begin(), expected.end());
  Check(paths == expected, "preserve split APKs and matching dex metadata without unrelated inputs");
  Check(ConfirmedInstallCompanions(root + L"\\bundle.apks", &paths) == ERROR_SUCCESS && paths.empty(),
      "an archive keeps its own input set");
  Check(CreateDirectoryW((root + L"\\split_invalid.apk").c_str(), nullptr), "invalid APK directory");
  Check(ConfirmedInstallCompanions(root + L"\\base.apk", &paths) == ERROR_ACCESS_DENIED,
      "a directory cannot become an APK companion");
  Check(RemoveDirectoryW((root + L"\\split_invalid.apk").c_str()), "remove owned invalid APK");
  Check(RemoveDirectoryW((root + L"\\split_foreign.dm").c_str()), "remove owned metadata directory");
  for (const auto& name : names) Check(DeleteFileW((root + L"\\" + name).c_str()), "remove owned input");
  Check(RemoveDirectoryW(root.c_str()), "remove empty owned input root");
  std::puts("PASS actual NTFS confirmed input set: split APKs, dex metadata and bounded selection");
}
void PublishedFiles() {
  wchar_t temp[32768]{};
  Check(GetTempPathW(static_cast<DWORD>(std::size(temp)), temp) != 0, "owned fixture temporary root");
  const auto root = std::wstring(temp) + L"gesher-device-receipt-" + std::to_wstring(GetCurrentProcessId());
  Check(CreateDirectoryW(root.c_str(), nullptr), "fresh owned receipt directory");
  const auto state = root + L"\\state", old = root + L"\\old";
  const auto create = [&] {
    HANDLE file = CreateFileW(state.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    Check(file != INVALID_HANDLE_VALUE, "create actual disposable state object");
    CloseHandle(file);
  };
  for (int mode = 0; mode < 3; ++mode) {
    create();
    PublishedDeviceFile receipt;
    Check(receipt.Remember(state) == ERROR_SUCCESS, "retain actual published FileID");
    if (mode == 1) Check(DeleteFileW(state.c_str()), "guest performs orderly exact-object deletion");
    if (mode == 2) {
      Check(MoveFileW(state.c_str(), old.c_str()), "retain displaced original at owned name");
      create();
    }
    Check(receipt.Retire() == (mode == 2 ? ERROR_FILE_INVALID : ERROR_SUCCESS),
        "retire own publication but reject a different FileID at its name");
    if (mode == 2) {
      Check(GetFileAttributesW(state.c_str()) != INVALID_FILE_ATTRIBUTES, "replacement was not deleted");
      Check(DeleteFileW(state.c_str()) && DeleteFileW(old.c_str()), "clean only the owned replacement fixtures");
    } else Check(GetFileAttributesW(state.c_str()) == INVALID_FILE_ATTRIBUTES, "own stopped-device receipt is gone");
  }
  Check(RemoveDirectoryW(root.c_str()), "remove empty owned receipt directory");
  std::puts("PASS actual NTFS device receipts: exact identity, guest deletion and replacement refusal");
}
// A hidden gesher-launch shows only what a failed protected launch wrote to
// GESHER_LAUNCH_ERROR_FILE. Real files, IPC stand-in.
void LaunchFailureFile() {
  wchar_t temp[32768]{}, path[32768]{};
  Check(GetTempPathW(static_cast<DWORD>(std::size(temp)), temp) != 0, "launch error fixture root");
  Check(GetTempFileNameW(temp, L"gle", 0, path) != 0, "launch error fixture file");
  const auto contents = [&] {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(file != INVALID_HANDLE_VALUE, "open launch error fixture");
    char bytes[4096]{};
    DWORD count = 0;
    Check(ReadFile(file, bytes, sizeof(bytes) - 1, &count, nullptr), "read launch error fixture");
    CloseHandle(file);
    return std::string(bytes, count);
  };
  const auto fill = [&](const char* text) {
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING, 0, nullptr);
    Check(file != INVALID_HANDLE_VALUE, "reset launch error fixture");
    DWORD count = 0;
    Check(WriteFile(file, text, static_cast<DWORD>(std::strlen(text)), &count, nullptr) &&
        count == std::strlen(text), "seed complete launch error fixture");
    CloseHandle(file);
  };
  wchar_t previous_locales[32768]{};
  const DWORD previous_length = GetEnvironmentVariableW(L"GESHER_LOCALES", previous_locales,
      static_cast<DWORD>(std::size(previous_locales)));
  Check(previous_length < std::size(previous_locales), "bounded original UI language");
  Check(SetEnvironmentVariableW(L"GESHER_LOCALES", L"en-US"), "select English launch failure text");
  transport = ERROR_SUCCESS; response = 1;
  response_output.clear();
  Check(SetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", path), "select owned launch error file");
  Check(Route({L"launch", L"com.google.android.gms"}) == 1, "failed protected launch keeps its status");
  const auto reason = contents();
  Check(reason.find("status 1") != std::string::npos && reason.find("protected") != std::string::npos,
      "failed protected launch tells the hidden launcher why");
  fill("");
  response_output = "launch-failed\tmissing-package\r\n";
  Check(Route({L"launch", L"com.google.android.gms"}) == 1 &&
      contents().find("not installed") != std::string::npos, "specific missing package receipt");
  fill("");
  response_output = "installed\torg.example.app\nlaunch-failed\tnot-ready\n";
  Check(Route({L"launch", L"org.example.app"}) == 1 &&
      contents().find("did not finish starting") != std::string::npos, "startup failure after installation");
  fill("");
  response_output = "launch-failed\tmissing-package-extra\n";
  Check(Route({L"launch", L"org.example.app"}) == 1 && contents() == reason,
        "an unknown receipt gives only the numeric status");
  response_output.clear();
  fill("Detailed reason already supplied by this launch");
  Check(Route({L"launch", L"org.example.app"}) == 1 &&
      contents() == "Detailed reason already supplied by this launch",
      "a generic protected failure preserves an existing detailed reason");

  fill("");
  transport = ERROR_BROKEN_PIPE;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_BROKEN_PIPE &&
      contents().find("status " + std::to_string(ERROR_BROKEN_PIPE)) != std::string::npos,
      "a transport failure reports its actual error without changing the exit code");
  transport = ERROR_SUCCESS;

  fill("");
  response = 42; response_output = "launched\torg.example.app\t1\nexited\torg.example.app\t42\n";
  Check(Route({L"launch", L"org.example.app", L"--wait"}) == 42 && contents().empty(),
      "an observed nonzero application exit is not a failure to launch");
  response = static_cast<DWORD>(-7); response_output = "exited\torg.example.app\t-7\n";
  Check(Route({L"launch", L"org.example.app", L"--wait"}) == -7 && contents().empty(),
      "a signed application exit retains its identity and does not create a false launch error");
  response = 42;
  for (const auto* output : {"exited\torg.example.app\t41\n", "exited\torg.example.app\t42extra\n",
      "exited\torg.example.app\n", "exited\t\t42\n", "exited\torg example.app\t42\n",
      "exited\torg.example.app\t999999999999\n"}) {
    fill(""); response_output = output;
    Check(Route({L"launch", L"org.example.app", L"--wait"}) == 42 &&
        contents().find("status 42") != std::string::npos,
        "a malformed or mismatched exit record cannot hide a real launch failure");
  }
  response_output.clear(); response = 1;

  // These calls must leave even an empty error file empty. A nonempty seed by
  // itself would only prove the writer's preserve-existing-message guard.
  fill("");
  Check(Route({L"list"}) == 1 && contents().empty(), "a failed non-launch command writes no launch reason");
  Check(Route({L"--private-elevated", L"launch", L"org.example.app"}) == 1 && contents().empty(),
      "the elevated retry does not fill an empty environment-selected file");
  response = ERROR_CANCELLED;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_CANCELLED && contents().empty(),
      "a cancelled launch creates no failure reason");
  response = ERROR_SUCCESS;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_SUCCESS && contents().empty(),
      "a successful launch creates no failure reason");

  response = 1;
  fill("");
  Check(SetFileAttributesW(path, FILE_ATTRIBUTE_READONLY), "make owned error file read-only");
  Check(Route({L"launch", L"org.example.app"}) == 1 && contents().empty() &&
      (GetFileAttributesW(path) & FILE_ATTRIBUTE_READONLY),
      "a read-only error destination is neither changed nor made writable");
  Check(SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL), "restore owned error file for cleanup");
  HANDLE locked = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  Check(locked != INVALID_HANDLE_VALUE, "hold owned error file without write sharing");
  Check(Route({L"launch", L"org.example.app"}) == 1 && contents().empty(),
      "a sharing refusal preserves the launch status and empty destination");
  Check(CloseHandle(locked), "release owned error file lock");

  const auto alias = std::wstring(path) + L".owned-link";
  Check(CreateHardLinkW(alias.c_str(), path, nullptr), "create second name for owned disposable error file");
  Check(Route({L"launch", L"org.example.app"}) == 1 && contents().empty(),
      "an error destination with another file name is not modified");
  std::string alias_contents;
  Check(ReadText(alias, &alias_contents) && alias_contents.empty(), "the second owned name stays unchanged");
  Check(DeleteFileW(alias.c_str()), "remove only the owned extra name");
  Check(Route({L"launch", L"org.example.app"}) == 1 &&
      contents().find("status 1") != std::string::npos,
      "the existing single-link empty destination remains usable after the extra name is removed");

  fill("");
  Check(SetEnvironmentVariableW(L"GESHER_LOCALES", L"he-IL"), "select Hebrew launch failure text");
  Check(Route({L"launch", L"org.example.app"}) == 1, "Hebrew reporting retains the failure status");
  const auto hebrew = contents();
  const int wide_size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, hebrew.data(),
      static_cast<int>(hebrew.size()), nullptr, 0);
  Check(wide_size > 0, "Hebrew launch failure is valid nonempty UTF-8");
  std::wstring decoded(static_cast<size_t>(wide_size), L'\0');
  Check(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, hebrew.data(),
      static_cast<int>(hebrew.size()), decoded.data(), wide_size) == wide_size &&
      decoded.find(L"\u05d2\u05e9\u05e8") != std::wstring::npos &&
      decoded.find(L"1") != std::wstring::npos && decoded.find(L"{0}") == std::wstring::npos,
      "the localized native catalog supplies a complete Hebrew reason with its actual error number");
  Check(SetEnvironmentVariableW(L"GESHER_LOCALES", L"en-US"), "restore English for numeric error assertions");

  for (const auto* display : {L"bad-display", L"800x400@160-value-too-long-for-the-wire"}) {
    fill("");
    Check(SetEnvironmentVariableW(L"GESHER_DISPLAY", display), "select malformed isolated presentation");
    const int before = calls;
    Check(Route({L"launch", L"org.example.app"}) == ERROR_INVALID_PARAMETER && calls == before &&
        contents().find("status " + std::to_string(ERROR_INVALID_PARAMETER)) != std::string::npos,
        "early display validation reports a launch failure before making any IPC call");
    fill("");
    Check(Route({L"owned-input.apk"}) == ERROR_INVALID_PARAMETER && calls == before && !contents().empty(),
        "early display validation reports a bare APK launch failure too");
    fill("");
    Check(Route({L"list"}) == ERROR_INVALID_PARAMETER && calls == before && contents().empty(),
        "early validation of a non-launch command leaves the error file empty");
    Check(Route({L"--private-elevated", L"launch", L"org.example.app"}) == ERROR_INVALID_PARAMETER &&
        calls == before && contents().empty(), "early elevated validation cannot write the caller's file");
  }
  Check(SetEnvironmentVariableW(L"GESHER_DISPLAY", nullptr), "clear isolated invalid presentation");

  fill("seed");
  response = 1;
  Check(Route({L"list"}) == 1 && contents() == "seed", "only a launch writes the launcher's error file");
  Check(Route({L"--private-elevated", L"launch", L"org.example.app"}) == 1 && contents() == "seed",
      "the elevated retry never writes to an environment-chosen path");
  response = ERROR_CANCELLED;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_CANCELLED && contents() == "seed",
      "a cancelled launch has nothing to report");
  response = ERROR_SUCCESS;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_SUCCESS && contents() == "seed",
      "a successful launch leaves the file alone");
  const auto directory = std::wstring(path) + L".owned-directory";
  Check(CreateDirectoryW(directory.c_str(), nullptr), "create owned directory destination");
  Check(SetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", directory.c_str()), "select directory destination");
  response = 1;
  Check(Route({L"launch", L"org.example.app"}) == 1 &&
      (GetFileAttributesW(directory.c_str()) & FILE_ATTRIBUTE_DIRECTORY),
      "a directory destination remains a directory and does not replace the failure status");
  Check(RemoveDirectoryW(directory.c_str()), "directory destination stayed empty and can be removed");
  Check(SetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", path), "restore owned file destination");
  Check(DeleteFileW(path), "remove launch error fixture");
  response = 1;
  Check(Route({L"launch", L"org.example.app"}) == 1 && GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES,
      "a launch error file that is not there is not created");
  Check(SetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", nullptr), "clear launch error destination");
  Check(Route({L"launch", L"org.example.app"}) == 1, "no launch error file is still a plain failure");
  response = ERROR_SUCCESS;
  response_output.clear();
  Check(SetEnvironmentVariableW(L"GESHER_LOCALES", previous_length ? previous_locales : nullptr),
      "restore original UI language after isolated error reporting checks");
  std::puts("PASS protected launch failure: actual routing, localized UTF-8, preserved reasons, file guards and exit classification");
}
}
namespace gesher::usb_storage {
DWORD CallPrivateDevice(const PrivateDeviceRequest& request, PrivateDeviceReply* reply) {
  ++calls; captured = request; reply->status = response; reply->output = response_output;
  if (sync_replies.enabled) {
    sync_replies.requests.push_back(request);
    if (transport != ERROR_SUCCESS || response != ERROR_SUCCESS) return transport;
    if (request.operation == PrivateDeviceOperation::kList) {
      reply->status = sync_replies.list_status;
      reply->output = sync_replies.list_output;
      return sync_replies.list_transport;
    }
    if (request.operation == PrivateDeviceOperation::kPublicShell) {
      if (request.arguments.size() != 1) return ERROR_INVALID_PARAMETER;
      const auto& package = request.arguments[0];
      if (package == sync_replies.failed_package) reply->status = ERROR_READ_FAULT;
      else reply->output = PublicReceipt(std::string(package.begin(), package.end()));
    }
  }
  return transport;
}
}
void HeldCodeCheck() {
  wchar_t temp[MAX_PATH];
  Check(GetTempPathW(MAX_PATH, temp) != 0, "code fixture temporary root");
  const auto base = std::wstring(temp) + L"gesher-held-" + std::to_wstring(GetCurrentProcessId())
      + L"-" + std::to_wstring(GetTickCount64());
  using gesher::zygote::HeldInstallationCode;
  auto code = base + L"-code", trash = base + L"-trash";
  const auto apk = code + L"\\base.apk", split = code + L"\\split_config.apk";
  Check(CreateDirectoryW(code.c_str(), nullptr) && CreateDirectoryW(trash.c_str(), nullptr), "code move fixture");
  for (const auto& file : {apk, split}) {
    Check(WriteText(file, "apk"), "write fixture APK");
    Check(SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_READONLY), "published code");
  }
  Check(!HeldInstallationCode(code, trash).held, "no lock without a reader");
  {
    HANDLE reader = CreateFileW(split.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(reader != INVALID_HANDLE_VALUE, "open split for reading");
    Check(HeldInstallationCode(code, trash).held, "read-only split has a real reader");
    // Keep that same reader open while denying the destination's required
    // directory-create permission. An unrelated denial must still fail.
    PSECURITY_DESCRIPTOR security = nullptr;
    PACL current = nullptr, restricted = nullptr;
    Check(GetNamedSecurityInfoW(trash.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &current, nullptr, &security) == ERROR_SUCCESS, "read fixture DACL");
    BYTE sid[SECURITY_MAX_SID_SIZE]{}; DWORD size = sizeof(sid);
    Check(CreateWellKnownSid(WinWorldSid, nullptr, sid, &size), "fixture SID");
    EXPLICIT_ACCESSW deny{};
    deny.grfAccessMode = DENY_ACCESS;
    deny.grfAccessPermissions = FILE_ADD_SUBDIRECTORY;
    BuildTrusteeWithSidW(&deny.Trustee, sid);
    Check(SetEntriesInAclW(1, &deny, current, &restricted) == ERROR_SUCCESS &&
        SetNamedSecurityInfoW(trash.data(), SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION, nullptr, nullptr, restricted, nullptr) == ERROR_SUCCESS, "deny destination create");
    LocalFree(restricted); LocalFree(security);
    const auto result = HeldInstallationCode(code, trash);
    Check(!result.held && result.error == ERROR_ACCESS_DENIED &&
          std::strcmp(result.reason, "target-create") == 0, "denied quarantine cannot be deferred even with a reader");
    CloseHandle(reader);
  }
  for (const auto& file : {apk, split})
    Check(SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_NORMAL) && DeleteFileW(file.c_str()), "release probe handles");
  Check(RemoveDirectoryW(code.c_str()) && RemoveDirectoryW(trash.c_str()), "remove code move fixture");
}
int wmain(int argc, wchar_t** argv) {
  if (argc > 1) {
    if (std::wstring(argv[1]) == L"public-shell-helper") return PublicShellHelper(argc, argv);
    return ERROR_INVALID_PARAMETER;
  }
  HeldCodeCheck();
  PublishedFiles();
  ConfirmedInputs();
  const auto block = [](std::initializer_list<const wchar_t*> entries) {
    std::wstring value;
    for (const auto* entry : entries) { value += entry; value.push_back(L'\0'); }
    return value;
  };
  const auto base = block({L"ANDROID_DATA=authority-private", L"GESHER_DISPLAY=800x400", L"SystemRoot=C:\\Windows"});
  Check(PrivateProcessEnvironmentBase(base, {}) == base, "server and compiler retain the initial realm display");
  Check(PrivateProcessEnvironmentBase(base, {L"GESHER_DISPLAY=800x400@160"}) ==
      block({L"ANDROID_DATA=authority-private", L"SystemRoot=C:\\Windows"}),
      "the app's actual display replaces its inherited presentation without a duplicate name");
  Check(PrivateProcessEnvironmentBase(base, {L"ANDROID_DATA=caller-selected"}) == base,
      "process additions cannot replace trusted filesystem identity");
  // Child-process-only environment; no service, real profile, VM or app is used.
  SetEnvironmentVariableW(L"GESHER_PROFILE", L"C:\\Isolated Route Fixture");
  for (const auto* key : {L"GESHER_DISPLAY", L"GESHER_SURFACE_TRACE_INVALIDATION", L"GESHER_WINDOW_DEBUG",
       L"GESHER_APP_WINDOW", L"GESHER_LAUNCH_DETACH", L"GESHER_LAUNCH_ERROR_FILE"})
    SetEnvironmentVariableW(key, nullptr);
  for (const auto* command : {L"start", L"status", L"list", L"shutdown", L"install", L"uninstall", L"clear-data",
       L"backup", L"launch", L"proxy", L"windows", L"special-access", L"device-admin", L"accounts",
       L"settings-closed", L"settings-shown", L"spell-checker", L"mobile-data", L"app-isolation", L"view",
       L"toast-activated", L"network-access", L"desktop-settings", L"sync-shortcuts"}) {
    const int before = calls;
    const auto result = Route({command});
    Check(result && *result == ERROR_ACCESS_DENIED && calls == before + 1,
        "private service refusal must not fall through to the ordinary VM");
    Check(captured.profile == u"c:\\isolated route fixture", "explicit profile identity survives routing");
  }
  transport = ERROR_INVALID_DATA;
  Check(Route({L"list"}) == ERROR_INVALID_DATA, "invalid IPC reply cannot become a legacy launch");
  transport = ERROR_SUCCESS; response = ERROR_SUCCESS;
  Check(Route({L"list"}) == ERROR_SUCCESS, "actual service success is preserved");
  for (bool explicit_status : {false, true}) {
    const auto status = explicit_status ? Route({L"app-isolation", L"org.example.app", L"status"})
                                        : Route({L"app-isolation", L"org.example.app"});
    Check(status == ERROR_SUCCESS && captured.operation == PrivateDeviceOperation::kIsolationStatus &&
        captured.arguments == std::vector<std::u16string>{u"org.example.app"},
        "read-only isolation query returns on the original console");
  }
  Check(Route({L"app-isolation", L"org.example.app", L"isolated"}) == ERROR_SUCCESS &&
      captured.operation == PrivateDeviceOperation::kCommand, "changing isolation remains sensitive");
  constexpr auto admin = PrivateDeviceOperation::kDeviceAdminStatus;
  Check(static_cast<uint32_t>(admin) == 16 && private_device_wire::Valid(admin, 1) &&
      !private_device_wire::Valid(admin, 0) && !private_device_wire::Valid(admin, 2) &&
      !private_device_wire::Sensitive(admin), "the status wire accepts exactly one package for operator case 16");
  Check(Route({L"device-admin", L"org.example.app"}) == ERROR_SUCCESS && captured.operation == admin &&
      captured.arguments == std::vector<std::u16string>{u"org.example.app"},
      "device admin status stays on the original authenticated connection");
  response = ERROR_ACCESS_DENIED;
  Check(Route({L"device-admin", L"org.example.app"}) == ERROR_ACCESS_DENIED && captured.operation == admin,
      "a denied device admin query cannot become an inactive result");
  for (const auto* action : {L"revoke", L"other"}) {
    Check(Route({L"device-admin", L"org.example.app", action}) == ERROR_ACCESS_DENIED &&
        captured.operation == PrivateDeviceOperation::kCommand && private_device_wire::Sensitive(captured.operation),
        "device admin mutations and extra arguments still require elevation");
  }
  Check(Route({L"uninstall", L"org.example.app"}) == ERROR_ACCESS_DENIED &&
      captured.operation == PrivateDeviceOperation::kUninstall && private_device_wire::Sensitive(captured.operation),
      "uninstall still requires elevation");
  response = ERROR_SUCCESS;
  SetEnvironmentVariableW(L"GESHER_DISPLAY", L"800x400@160");
  SetEnvironmentVariableW(L"GESHER_SURFACE_TRACE_INVALIDATION", L"1");
  SetEnvironmentVariableW(L"GESHER_APP_WINDOW", L"hidden");
  SetEnvironmentVariableW(L"GESHER_LAUNCH_DETACH", L"1");
  Check(Route({L"launch", L"org.example.app"}) == ERROR_SUCCESS, "installed launch reaches private transport");
  Check(captured.presentation.display == u"800x400@160" && captured.presentation.surface_trace,
      "explicit desktop presentation reaches the private realm");
  Check(captured.arguments == std::vector<std::u16string>{u"org.example.app", u"--hidden-window", u"--detach"},
      "desktop window and detach choices survive private routing");
  Check(Route({L"launch", L"org.example.app", L"--window", L"--wait"}) == ERROR_SUCCESS &&
      captured.arguments == std::vector<std::u16string>{u"org.example.app", u"--window", u"--wait"},
      "explicit launch choices override environment defaults");
  const int before = calls;
  SetEnvironmentVariableW(L"GESHER_DISPLAY", L"800x400;injected");
  Check(Route({L"list"}) == ERROR_INVALID_PARAMETER && calls == before,
      "malformed presentation is rejected before IPC");
  SetEnvironmentVariableW(L"GESHER_DISPLAY", nullptr);
  Check(!Route({L"apk-icon", L"input.apk"}) && calls == before, "public APK resources keep their desktop supervisor");
  Check(!Route({L"input.apk", L"--single-process"}) && calls == before, "explicit cohost mode stays separately supervised");
  Check(!Route({L"input.apk", L"--Single-Process"}) && calls == before, "existing case-insensitive cohost flag stays separately supervised");
  Check(!Route({L"input.apk", L"--system-server"}) && calls == before, "explicit scoped mode stays separately supervised");
  StartSynchronization();
  LaunchFailureFile();
  std::printf("PASS: %d private desktop routing checks (IPC and public-shell helper stand-ins)\n", checks);
  return 0;
}
