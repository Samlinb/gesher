// Isolated desktop routing boundary, with an explicit IPC stand-in. Actual SCM
// authentication, private application execution and consent run in installed CI.
#include "../../compat/shell/private_device_launcher.h"
#include "../../compat/usb_storage/private_device_control.h"
#include "../../compat/usb_storage/protected_process_environment.h"
#include "../../compat/usb_storage/published_device_file.h"
#include "../../compat/usb_storage/confirmed_install_inputs.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {
using namespace gesher::usb_storage;
PrivateDeviceRequest captured;
DWORD transport = ERROR_SUCCESS, response = ERROR_ACCESS_DENIED;
int calls = 0, checks = 0;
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
}
namespace gesher::usb_storage {
DWORD CallPrivateDevice(const PrivateDeviceRequest& request, PrivateDeviceReply* reply) {
  ++calls; captured = request; reply->status = response; return transport;
}
}
int wmain() {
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
       L"GESHER_APP_WINDOW", L"GESHER_LAUNCH_DETACH"}) SetEnvironmentVariableW(key, nullptr);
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
  std::printf("PASS: %d private desktop routing boundary checks (IPC stand-in only)\n", checks);
  return 0;
}
