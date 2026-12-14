// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Full production property mapping, actual lowbox tokens and Windows ACLs.
// Only authenticated role publication is injected; no service/ART claim.
#include <gesher/system_properties.h>
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <userenv.h>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace props = gesher::properties;
namespace {
bool authenticated = false;
HANDLE writer_mutex = nullptr;
HANDLE owned_child = nullptr;
PSID owned_sid = nullptr;
std::wstring owned_profile;
void CleanupOwned() {
  bool stopped = true;
  if (owned_child) {
    if (WaitForSingleObject(owned_child, 0) != WAIT_OBJECT_0) {
      TerminateProcess(owned_child, 1);
      stopped = WaitForSingleObject(owned_child, 5000) == WAIT_OBJECT_0;
    }
    CloseHandle(owned_child);
    owned_child = nullptr;
  }
  if (owned_sid) { FreeSid(owned_sid); owned_sid = nullptr; }
  if (!owned_profile.empty() && stopped) {
    if (FAILED(DeleteAppContainerProfile(owned_profile.c_str())))
      std::fprintf(stderr, "Could not remove owned property fixture profile\n");
    owned_profile.clear();
  }
}
void Check(bool ok, const char* description) {
  if (!ok) {
    std::fprintf(stderr, "FAIL mapped property role: %s (Win32=%lu)\n", description, GetLastError());
    std::exit(1);
  }
}
void Grant(const std::wstring& path, PSID sid, DWORD rights, DWORD inheritance = NO_INHERITANCE) {
  PACL old = nullptr, replacement = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  Check(GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
      nullptr, nullptr, &old, nullptr, &descriptor) == ERROR_SUCCESS, "read owned fixture ACL");
  EXPLICIT_ACCESSW access{};
  access.grfAccessPermissions = rights;
  access.grfAccessMode = GRANT_ACCESS;
  access.grfInheritance = inheritance;
  access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  access.Trustee.ptstrName = static_cast<LPWSTR>(sid);
  Check(SetEntriesInAclW(1, &access, old, &replacement) == ERROR_SUCCESS &&
      SetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
          DACL_SECURITY_INFORMATION, nullptr, nullptr, replacement, nullptr) == ERROR_SUCCESS,
      "grant exact fixture rights");
  LocalFree(replacement);
  LocalFree(descriptor);
}
int Child(bool allowed) {
  HANDLE token = nullptr;
  DWORD contained = 0, bytes = 0;
  Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) &&
      GetTokenInformation(token, TokenIsAppContainer, &contained, sizeof(contained), &bytes) && contained,
      "actual child AppContainer token");
  CloseHandle(token);
  std::string value;
  Check(props::Initialize() && props::Get("debug.gesher.late_role", &value) && value == "before",
      "map existing area before role authentication");
  const auto before = props::CurrentRevision();
  Check(before.area && !props::Set("debug.gesher.late_role", "unauthorized"),
      "unauthenticated lowbox writer refused");
  authenticated = true;
  if (allowed) {
    Check(props::Set("debug.gesher.late_role", "after"), "late authentication upgrades existing mapping");
    const auto after = props::CurrentRevision();
    Check(after.area == before.area && after.generation != before.generation &&
        props::Get("debug.gesher.late_role", &value) && value == "after",
        "preserve area identity and publish real mapped generation");
  } else {
    Check(!props::Set("debug.gesher.late_role", "denied"), "role cannot bypass readonly Windows file ACL");
  }
  authenticated = false;
  Check(!props::Set("debug.gesher.late_role", "unauthorized") &&
      props::CurrentRevision().area == before.area &&
      props::Get("debug.gesher.late_role", &value) && value == (allowed ? "after" : "before"),
      "failed or successful promotion preserves reader identity and values");
  return 0;
}
}  // namespace

extern "C" __declspec(dllexport) bool gesher_protected_runtime_system_server() { return authenticated; }
extern "C" __declspec(dllexport) uint32_t gesher_protected_property_mutex(uint64_t* result) {
  if (!authenticated || !result) return ERROR_ACCESS_DENIED;
  if (!writer_mutex) writer_mutex = CreateMutexW(nullptr, FALSE, nullptr);
  HANDLE duplicate = nullptr;
  if (!writer_mutex || !DuplicateHandle(GetCurrentProcess(), writer_mutex, GetCurrentProcess(),
      &duplicate, SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, 0)) return GetLastError();
  *result = reinterpret_cast<uintptr_t>(duplicate);
  return ERROR_SUCCESS;
}

int main(int argc, char** argv) {
  if (argc == 2) return Child(std::string(argv[1]) == "--writer");
  Check(std::atexit(CleanupOwned) == 0, "register exact owned child/profile cleanup");
  wchar_t temporary[32768]{}, executable[32768]{};
  Check(GetTempPathW(32768, temporary) && GetModuleFileNameW(nullptr, executable, 32768), "fixture paths");
  const auto identity = std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
  const auto root = std::wstring(temporary) + L"Gesher.PropertyMapping." + identity;
  Check(CreateDirectoryW(root.c_str(), nullptr), "fresh owned fixture directory");
  Check(SetEnvironmentVariableW(L"ANDROID_DATA", root.c_str()) &&
      SetEnvironmentVariableW(L"ANDROID_ROOT", root.c_str()) &&
      SetEnvironmentVariableW(L"GESHER_BINDER", identity.c_str()) &&
      SetEnvironmentVariableW(L"GESHER_PROPERTY_ROOT_SESSION", nullptr) &&
      SetEnvironmentVariableW(L"GESHER_PROPERTY_ROOT", nullptr) &&
      props::Set("debug.gesher.late_role", "before"), "create real shared property area");
  const auto area_path = props::ReadOnlyAreaPath();
  Check(!area_path.empty(), "actual area path");
  PSECURITY_DESCRIPTOR label = nullptr;
  Check(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"S:(ML;;NW;;;LW)",
      SDDL_REVISION_1, &label, nullptr), "owned low-integrity label");
  PACL sacl = nullptr;
  BOOL present = FALSE, defaulted = FALSE;
  Check(GetSecurityDescriptorSacl(label, &present, &sacl, &defaulted) && present &&
      SetNamedSecurityInfoW(const_cast<LPWSTR>(area_path.c_str()), SE_FILE_OBJECT,
          LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, sacl) == ERROR_SUCCESS,
      "permit low-integrity writes only to exact owned area");
  LocalFree(label);
  for (bool allowed : {false, true}) {
    const auto profile = L"Gesher.PropertyMapping." + identity + (allowed ? L".writer" : L".denied");
    PSID sid = nullptr;
    Check(SUCCEEDED(CreateAppContainerProfile(profile.c_str(), profile.c_str(), L"Property mapping fixture",
        nullptr, 0, &sid)), "fresh profile");
    owned_profile = profile;
    owned_sid = sid;
    const auto guest = root + (allowed ? L"\\writer.exe" : L"\\denied.exe");
    Check(CopyFileW(executable, guest.c_str(), TRUE), "copy child executable");
    Grant(root, sid, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, SUB_CONTAINERS_AND_OBJECTS_INHERIT);
    Grant(area_path, sid, FILE_GENERIC_READ | (allowed ? FILE_GENERIC_WRITE : 0));
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<BYTE> storage(size);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    Check(InitializeProcThreadAttributeList(attributes, 1, 0, &size), "attribute list");
    SECURITY_CAPABILITIES capabilities{sid, nullptr, 0, 0};
    Check(UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
        &capabilities, sizeof(capabilities), nullptr, nullptr), "real lowbox creation attribute");
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION child{};
    auto command = L"\"" + guest + (allowed ? L"\" --writer" : L"\" --denied");
    Check(CreateProcessW(guest.c_str(), command.data(), nullptr, nullptr, FALSE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, root.c_str(), &startup.StartupInfo, &child),
        "launch actual AppContainer child");
    owned_child = child.hProcess;
    DeleteProcThreadAttributeList(attributes);
    CloseHandle(child.hThread);
    const auto wait = WaitForSingleObject(child.hProcess, 15000);
    if (wait != WAIT_OBJECT_0) {
      Check(TerminateProcess(child.hProcess, 1) ||
          WaitForSingleObject(child.hProcess, 0) == WAIT_OBJECT_0, "stop child after unsuccessful wait");
      Check(WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0, "join timed-out child");
    }
    DWORD code = 255;
    Check(GetExitCodeProcess(child.hProcess, &code), "child exit status");
    CloseHandle(child.hProcess);
    owned_child = nullptr;
    FreeSid(sid);
    owned_sid = nullptr;
    Check(SUCCEEDED(DeleteAppContainerProfile(profile.c_str())), "remove owned profile");
    owned_profile.clear();
    Check(wait == WAIT_OBJECT_0 && code == 0, "mapping child contracts");
  }
  std::string value;
  Check(props::Get("debug.gesher.late_role", &value) && value == "after", "parent observes child's real publication");
  // The production property map intentionally lives until process exit; its open
  // mapped file can retain this explicit temporary evidence directory on Windows.
  std::puts("PASS full property mapping: actual lowbox denial, late authentication, ACL denial, retained identity and publication");
  return 0;
}
