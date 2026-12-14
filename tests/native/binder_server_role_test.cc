// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Real Windows tokens and inherited records; not a broker admission fixture.
#include "../../compat/posix/include/gesher/binder_endpoint.h"
#include <userenv.h>
#include <aclapi.h>
#include <cstdio>
#include <string>
#include <vector>

namespace {
DWORD Grant(const wchar_t* path, PSID sid, DWORD inheritance) {
  PACL old_acl = nullptr, replacement = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  DWORD status = GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
      nullptr, nullptr, &old_acl, nullptr, &descriptor);
  EXPLICIT_ACCESSW access{};
  access.grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
  access.grfAccessMode = GRANT_ACCESS;
  access.grfInheritance = inheritance;
  access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  access.Trustee.ptstrName = static_cast<LPWSTR>(sid);
  if (status == ERROR_SUCCESS) status = SetEntriesInAclW(1, &access, old_acl, &replacement);
  if (status == ERROR_SUCCESS) status = SetNamedSecurityInfoW(const_cast<wchar_t*>(path), SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION, nullptr, nullptr, replacement, nullptr);
  if (replacement) LocalFree(replacement);
  if (descriptor) LocalFree(descriptor);
  return status;
}
int Child(bool expect_lowbox) {
  gesher::process_identity::Process self;
  if (!gesher::process_identity::ReadLiveProcess(GetCurrentProcess(), &self) ||
      (self.principal.container.size != 0) != expect_lowbox) return 10;
  gesher::binder_endpoint::Binding binding;
  binding.Initialize();
  const int role = binding.SystemServerRole();
  std::printf("Actual Windows token lowbox=%d startup-server role=%d\n", expect_lowbox, role);
  return role == (expect_lowbox ? 0 : 1) ? 0 : 11;
}
bool Run(const std::wstring& executable, const std::wstring& directory, PSID sid) {
  HANDLE broker = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &broker,
      PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, TRUE, 0)) return false;
  struct Close { HANDLE h; ~Close() { CloseHandle(h); } } close_broker{broker};
  SIZE_T bytes = 0;
  const DWORD attributes_count = sid ? 2 : 1;
  InitializeProcThreadAttributeList(nullptr, attributes_count, 0, &bytes);
  std::vector<BYTE> memory(bytes);
  auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory.data());
  if (!InitializeProcThreadAttributeList(attributes, attributes_count, 0, &bytes)) return false;
  struct Release { LPPROC_THREAD_ATTRIBUTE_LIST p; ~Release() { DeleteProcThreadAttributeList(p); } } release{attributes};
  if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &broker, sizeof(broker), nullptr, nullptr)) return false;
  SECURITY_CAPABILITIES caps{sid, nullptr, 0, 0};
  if (sid && !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps, sizeof(caps), nullptr, nullptr)) return false;
  gesher::binder_bootstrap::Startup record;
  // Deliberately assert server in an inherited record. The lowbox must not
  // gain server authority from that assertion, even with a real live pin.
  record.endpoint = gesher::binder_bootstrap::Endpoint::kSystemServer;
  record.uid = 1000;
  record.broker = gesher::binder_bootstrap::EncodeHandle(broker);
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.cbReserved2 = sizeof(record);
  startup.StartupInfo.lpReserved2 = reinterpret_cast<BYTE*>(&record);
  startup.lpAttributeList = attributes;
  std::wstring command = L"\"" + executable + (sid ? L"\" --lowbox" : L"\" --server");
  PROCESS_INFORMATION child{};
  if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
      EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, directory.c_str(), &startup.StartupInfo, &child)) {
    std::printf("Role child launch Win32=%lu\n", GetLastError()); return false;
  }
  CloseHandle(child.hThread);
  const DWORD wait = WaitForSingleObject(child.hProcess, 15000);
  bool stopped = wait == WAIT_OBJECT_0;
  if (!stopped) stopped = TerminateProcess(child.hProcess, 12) && WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0;
  DWORD code = 255;
  const bool result = stopped && GetExitCodeProcess(child.hProcess, &code) && wait == WAIT_OBJECT_0 && code == 0;
  CloseHandle(child.hProcess);
  std::printf("Role child lowbox=%d wait=%lu exit=%lu stopped=%d\n", sid != nullptr, wait, code, stopped);
  return result;
}
}
int wmain(int argc, wchar_t** argv) {
  if (argc == 2) return Child(std::wstring(argv[1]) == L"--lowbox");
  wchar_t path[32768]{};
  const DWORD size = GetModuleFileNameW(nullptr, path, 32768);
  if (!size || size >= 32768) return 2;
  const std::wstring executable(path, size), directory = executable.substr(0, executable.find_last_of(L"\\/"));
  const std::wstring profile = L"Gesher.BinderRole.Test." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
  PSID sid = nullptr;
  if (FAILED(CreateAppContainerProfile(profile.c_str(), profile.c_str(), L"Isolated native role guard fixture", nullptr, 0, &sid))) return 3;
  const bool granted = Grant(directory.c_str(), sid, SUB_CONTAINERS_AND_OBJECTS_INHERIT) == ERROR_SUCCESS &&
      Grant(executable.c_str(), sid, NO_INHERITANCE) == ERROR_SUCCESS;
  const bool medium = granted && Run(executable, directory, nullptr);
  const bool lowbox = granted && Run(executable, directory, sid);
  FreeSid(sid);
  const bool retired = SUCCEEDED(DeleteAppContainerProfile(profile.c_str()));
  if (!medium || !lowbox || !retired) return 1;
  std::puts("PASS actual medium server and forged lowbox startup role, bounded child exit/profile cleanup");
  return 0;
}
