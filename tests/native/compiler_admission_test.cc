// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "../../compat/usb_storage/compiler_admission.h"
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <filesystem>
using namespace gesher::usb_storage;
int main() {
  const std::wstring runtime=L"C:\\Gesher\\runtime", data=L"C:\\Private\\data", base=L"C:\\Private\\data\\app\\fixture.app-1\\base.apk";
  const std::wstring guest=L"/mnt/c/Private/data/app/fixture.app-1", ref=L"/mnt/c/Private/data/misc/profiles/ref/fixture.app";
  std::vector<std::wstring> dex={L"--dex-file="+guest+L"/base.apk",L"--dex-location="+guest+L"/base.apk",L"--oat-file="+guest+L"/oat.new/x86_64/base.odex",L"--instruction-set=x86_64",L"--compiler-filter=verify",L"--compilation-reason=install",L"--class-loader-context=PCL[]{PCL[/mnt/c/Gesher/runtime/shared.jar]}",L"--boot-image=/mnt/c/Gesher/runtime/framework/boot.art:/mnt/c/Gesher/runtime/framework/*",L"--runtime-arg",L"-Xbootclasspath:/mnt/c/Gesher/runtime/core-oj.jar:/mnt/c/Gesher/runtime/framework.jar",L"--runtime-arg",L"-Xms64m",L"--runtime-arg",L"-Xmx512m",L"--runtime-arg",L"-XX:LargeObjectSpace=map",L"--no-watch-dog",L"-j4"};
  unsigned count=0;
  auto check=[&](const std::wstring& tool,const std::vector<std::wstring>& args,bool allow) { CompilerAdmission plan; const auto status=AdmitCompiler(runtime,data,L"fixture.app",base,tool,args,&plan); if ((status==0)!=allow) { std::fprintf(stderr,"compiler admission case %u status %lu\n",count,status);std::exit(1); } if (allow && (plan.writable_directories.size()!=1 || plan.read_only_files.empty())) std::exit(2); ++count; };
  check(L"dex2oat",dex,true);
  // Materialize the actual supplier layout, not paths copied from the plan.
  // A logical framework/boot.art does not exist in the installed package.
  wchar_t temporary[MAX_PATH]{};
  if (!GetTempPathW(MAX_PATH, temporary)) std::exit(3);
  const auto fixture = std::filesystem::path(temporary) /
      (L"gesher-compiler-layout-" + std::to_wstring(GetCurrentProcessId()));
  if (!std::filesystem::create_directory(fixture)) std::exit(3);
  const auto materialize = [&](const wchar_t* name) {
    auto file = fixture / name;
    std::filesystem::create_directories(file.parent_path());
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) std::exit(3);
    CloseHandle(handle);
  };
  for (const auto* file : {L"runtime/core-oj.jar", L"runtime/framework.jar", L"runtime/shared.jar",
                           L"runtime/framework/x86_64/boot.art", L"data/app/fixture.app-1/base.apk"})
    materialize(file);
  auto actual = dex;
  auto guest_root = fixture.generic_wstring();
  // Unix same-drive spelling, as emitted by the real compiler caller.
  guest_root.erase(0, 2);
  for (auto& arg : actual) {
    for (const auto& pair : {std::pair{std::wstring(L"/mnt/c/Gesher/runtime"), guest_root + L"/runtime"},
                             std::pair{std::wstring(L"/mnt/c/Private/data"), guest_root + L"/data"}}) {
      size_t at = 0;
      while ((at = arg.find(pair.first, at)) != arg.npos) {
        arg.replace(at, pair.first.size(), pair.second); at += pair.second.size();
      }
    }
  }
  CompilerAdmission physical;
  if (AdmitCompiler((fixture / L"runtime").wstring(), (fixture / L"data").wstring(),
      L"fixture.app", (fixture / L"data/app/fixture.app-1/base.apk").wstring(),
      L"dex2oat", actual, &physical) != ERROR_SUCCESS) std::exit(4);
  for (const auto& file : physical.read_only_files) {
    HANDLE handle = CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      std::fprintf(stderr, "compiler plan names a missing supplier file: %lu\n", GetLastError());
      std::exit(5);
    }
    CloseHandle(handle);
  }
  // Remove only this freshly created, uniquely owned fixture.
  std::filesystem::remove_all(fixture);
  ++count;

  auto native_drive = dex;
  for (auto& arg : native_drive) { size_t at = 0; while ((at = arg.find(L"/mnt/c/", at)) != arg.npos) arg.replace(at, 7, L"/"); }
  check(L"dex2oat",native_drive,true);
  auto bad=dex; bad[2]=L"--oat-file=/mnt/c/Private/data/user/0/other.app/key";check(L"dex2oat",bad,false);
  bad=dex;bad.push_back(L"--oat-file="+guest+L"/oat.new/x86_64/base.odex");check(L"dex2oat",bad,false);
  bad=dex;bad[6]=L"--class-loader-context=PCL[]{PCL[/mnt/c/Private/data/user/0/other.app/secret.apk]}";check(L"dex2oat",bad,false);
  bad=dex;bad[9]=L"-Xbootclasspath:/mnt/c/Private/data/system/secret.jar";check(L"dex2oat",bad,false);
  bad=dex;bad[11]=L"-Xplugin:/mnt/c/Private/data/data/other.app/plugin.dll";check(L"dex2oat",bad,false);
  bad=dex;bad[0]=L"--dex-file="+guest+L"/../other.app/base.apk";check(L"dex2oat",bad,false);
  bad=dex;bad[2]+=L":secret";check(L"dex2oat",bad,false);
  std::vector<std::wstring> prof={L"--apk="+guest+L"/base.apk",L"--dex-location="+guest+L"/base.apk",L"--profile-file="+ref+L"/current-123.prof",L"--reference-profile-file="+ref+L"/primary-456.prof",L"--force-merge-and-analyze"};
  check(L"profman",prof,true);bad=prof;bad[3]=L"--reference-profile-file="+ref+L"/primary.prof";check(L"profman",bad,false);
  bad=prof;bad[2]=L"--profile-file=/mnt/c/Private/data/misc/profiles/ref/other.app/primary.prof";check(L"profman",bad,false);
  prof[2]=L"--profile-file="+guest+L"/base.dm";prof[3]=L"--reference-profile-file="+ref+L"/primary.prof.cloud";prof[4]=L"--copy-and-update-profile-key";check(L"profman",prof,true);
  std::printf("compiler admission: %u actual production-argv/escape cases passed\n",count);return 0;
}
