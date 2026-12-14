// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Included only by the disposable LocalSystem/private-identity launch fixture.
// The production headers are included at translation-unit scope by the parent
// fixture, before its anonymous namespace and this fixture-only implementation.

void FileSealIdentity(const storage::ProtectedIdentity& identity,HANDLE desktop) {
  HANDLE raw_desktop=nullptr;
  Require(DuplicateTokenEx(desktop,TOKEN_QUERY|TOKEN_IMPERSONATE,nullptr,SecurityImpersonation,
      TokenImpersonation,&raw_desktop),"seal-desktop-impersonation-token");
  Handle desktop_token(raw_desktop);
  alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER)+SECURITY_MAX_SID_SIZE]{};DWORD bytes=0;
  Require(GetTokenInformation(desktop,TokenUser,user,sizeof(user),&bytes),"seal-desktop-token-user");
  Require(!EqualSid(reinterpret_cast<TOKEN_USER*>(user)->User.Sid,identity.sid()),"seal-real-distinct-user-identities");
  PWSTR local=nullptr;
  Require(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData,KF_FLAG_DONT_VERIFY,desktop,&local)),"seal-desktop-local-folder");
  std::wstring directory=std::wstring(local)+L"\\Temp";CoTaskMemFree(local);
  struct Temp {
    HANDLE desktop;
    std::wstring path;
    ~Temp(){
      if(path.empty())return;
      if(!ImpersonateLoggedOnUser(desktop))std::abort();
      const BOOL deleted=DeleteFileW(path.c_str());const DWORD error=GetLastError();
      if(!RevertToSelf())std::abort();
      Require(deleted,"seal-remove-user-only-fixture-file",error);
    }
  } temporary{desktop_token.get(),{}};
  Require(ImpersonateLoggedOnUser(desktop_token.get()),"seal-enter-desktop-user");
  wchar_t path[MAX_PATH]{};
  const BOOL made=GetTempFileNameW(directory.c_str(),L"gse",0,path);
  const DWORD make_error=GetLastError();
  if(!RevertToSelf())std::abort();
  Require(made,"seal-create-real-desktop-file",make_error);temporary.path=path;
  Require(ImpersonateLoggedOnUser(desktop_token.get()),"seal-enter-desktop-open");
  Handle original(CreateFileW(path,GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
      nullptr,OPEN_EXISTING,0,nullptr));
  Handle reader(original.get()!=INVALID_HANDLE_VALUE?ReOpenFile(original.get(),GENERIC_READ,
      FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,0):INVALID_HANDLE_VALUE);
  Handle writer(original.get()!=INVALID_HANDLE_VALUE?ReOpenFile(original.get(),FILE_WRITE_DATA|FILE_APPEND_DATA|FILE_READ_ATTRIBUTES|SYNCHRONIZE,
      FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,0):INVALID_HANDLE_VALUE);
  const DWORD open_error=GetLastError();
  if(!RevertToSelf())std::abort();
  Require(original.get()!=INVALID_HANDLE_VALUE&&reader.get()!=INVALID_HANDLE_VALUE&&writer.get()!=INVALID_HANDLE_VALUE,
      "seal-desktop-file-handles",open_error);
  Handle ofd(CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(gesher::OfdShared),nullptr));
  Require(static_cast<bool>(ofd),"seal-ofd-section");
  auto* view=static_cast<gesher::OfdShared*>(MapViewOfFile(ofd.get(),FILE_MAP_WRITE,0,0,sizeof(gesher::OfdShared)));
  Require(view!=nullptr,"seal-ofd-view");std::memset(view,0,sizeof(*view));
  view->magic=gesher::ofd_transfer::kMagic;view->version=gesher::ofd_transfer::kVersion;
  Require(UnmapViewOfFile(view),"seal-ofd-publish");
  struct Private {
    explicit Private(HANDLE token){Require(ImpersonateLoggedOnUser(token),"seal-enter-real-private-identity");}
    ~Private(){if(!RevertToSelf())std::abort();}
  };
  unsigned inspections=0;
  const gesher::binder::FileSealInspector authority=[&](HANDLE pinned,uint32_t* seals) {
    ++inspections;
    // Explicit fixture boundary for the authenticated private IPC: the real
    // authority implementation still duplicates the exact pinned object and
    // uses SYSTEM/WTS only inside its metadata inspection. No mock files/EA.
    if(!RevertToSelf())std::abort();
    const DWORD status=storage::InspectBrokerFileSeals(GetCurrentProcess(),reinterpret_cast<uintptr_t>(pinned),desktop_token.get(),seals);
    if(!ImpersonateLoggedOnUser(identity.token()))std::abort();
    return status;
  };
  {
    Private private_user(identity.token());uint32_t seals=0;
    Check(gesher::binder::InspectFileSeals(reader.get(),&seals),"seal-reader-uses-existing-EA-capability");
    Require(!seals,"seal-ordinary-reader-unsealed");
    Require(gesher::binder::InspectFileSeals(writer.get(),&seals)==ERROR_ACCESS_DENIED,
        "seal-private-identity-cannot-reopen-desktop-EA",ERROR_INVALID_DATA);
    gesher::binder::ProtectedFileTransfer transfer;
    Check(gesher::binder::CaptureManagedFile(GetCurrentProcess(),reinterpret_cast<uintptr_t>(writer.get()),
        reinterpret_cast<uintptr_t>(ofd.get()),0,0,&transfer,authority),"seal-authority-preserves-write-only-transfer");
    Handle file(reinterpret_cast<HANDLE>(transfer.file)),shared(reinterpret_cast<HANDLE>(transfer.shared));
    DWORD written=0;Require(WriteFile(file.get(),"data",4,&written,nullptr)&&written==4,"seal-delegated-write-still-real");
    char value=0;Require(!ReadFile(file.get(),&value,1,&written,nullptr)&&GetLastError()==ERROR_ACCESS_DENIED,
        "seal-authority-does-not-add-data-read",ERROR_INVALID_DATA);
    HANDLE reduced=nullptr;
    Require(gesher::binder::ReduceSealedProtectedFile(writer.get(),&reduced,
        [](HANDLE,uint32_t*){return ERROR_ACCESS_DENIED;})==ERROR_ACCESS_DENIED&&!reduced,
        "seal-inspection-refusal-never-becomes-unsealed-success",ERROR_INVALID_DATA);
  }
  // Make the exact fixture file genuinely inaccessible to SYSTEM as well as
  // the private user. Its desktop owner alone can reopen metadata; the
  // production fallback must impersonate that real WTS identity to succeed.
  alignas(ACL) std::array<BYTE,256> user_only{};
  auto* acl=reinterpret_cast<PACL>(user_only.data());
  Require(InitializeAcl(acl,static_cast<DWORD>(user_only.size()),ACL_REVISION)&&
      AddAccessAllowedAceEx(acl,ACL_REVISION,0,FILE_ALL_ACCESS,
          reinterpret_cast<TOKEN_USER*>(user)->User.Sid),"seal-build-desktop-only-dacl");
  Require(ImpersonateLoggedOnUser(desktop_token.get()),"seal-enter-desktop-set-dacl");
  const DWORD secured=SetNamedSecurityInfoW(temporary.path.data(),SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION|PROTECTED_DACL_SECURITY_INFORMATION,nullptr,nullptr,acl,nullptr);
  if(!RevertToSelf())std::abort();
  Check(secured,"seal-protect-desktop-only-dacl");
  uint32_t fallback_seals=0;
  Require(gesher::binder::InspectFileSeals(writer.get(),&fallback_seals)==ERROR_ACCESS_DENIED,
      "seal-system-cannot-reopen-user-only-EA",ERROR_INVALID_DATA);
  Check(storage::InspectBrokerFileSeals(GetCurrentProcess(),reinterpret_cast<uintptr_t>(writer.get()),
      desktop_token.get(),&fallback_seals),"seal-real-WTS-fallback-reads-user-only-EA");
  Require(!fallback_seals,"seal-WTS-fallback-observes-unsealed-file",ERROR_INVALID_DATA);
  HANDLE unexpected_token=nullptr;
  const BOOL still_impersonating=OpenThreadToken(GetCurrentThread(),TOKEN_QUERY,TRUE,&unexpected_token);
  const DWORD impersonation_error=GetLastError();
  if(unexpected_token)CloseHandle(unexpected_token);
  Require(!still_impersonating&&impersonation_error==ERROR_NO_TOKEN,
      "seal-WTS-fallback-restores-service-identity",ERROR_INVALID_DATA);
  using SetEa=LONG(NTAPI*)(HANDLE,IO_STATUS_BLOCK*,void*,ULONG);
  const auto set=reinterpret_cast<SetEa>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"NtSetEaFile"));
  std::array<BYTE,32> attribute{};constexpr char name[]="GESHER.SEALS";attribute[5]=sizeof(name)-1;
  const USHORT length=4;std::memcpy(attribute.data()+6,&length,2);std::memcpy(attribute.data()+8,name,sizeof(name));
  const uint32_t future_write=16;std::memcpy(attribute.data()+8+sizeof(name),&future_write,4);IO_STATUS_BLOCK io{};
  Require(set&&set(original.get(),&io,attribute.data(),static_cast<ULONG>(attribute.size()))>=0,"seal-set-real-desktop-EA");
  {
    Private private_user(identity.token());HANDLE raw=nullptr;
    Check(gesher::binder::ReduceSealedProtectedFile(writer.get(),&raw,authority),"seal-authority-reduces-real-sealed-writer");
    Handle reduced(raw);Require(static_cast<bool>(reduced),"seal-read-only-reduction-returned");DWORD written=0;
    Require(!WriteFile(raw,"x",1,&written,nullptr)&&GetLastError()==ERROR_ACCESS_DENIED,
        "seal-reduced-kernel-handle-cannot-write",ERROR_INVALID_DATA);
    Handle mapping(CreateFileMappingW(raw,nullptr,PAGE_READWRITE,0,0,nullptr));
    Require(!mapping,"seal-reduced-kernel-handle-cannot-map-write",ERROR_INVALID_DATA);
  }
  Require(inspections>=2,"seal-authority-boundary-was-exercised",ERROR_INVALID_DATA);
  Handle event(CreateEventW(nullptr,TRUE,TRUE,nullptr));uint32_t seals=0;
  Require(storage::InspectBrokerFileSeals(GetCurrentProcess(),reinterpret_cast<uintptr_t>(event.get()),desktop_token.get(),&seals)==ERROR_INVALID_HANDLE,
      "seal-authority-rejects-non-file-control-object",ERROR_INVALID_DATA);
  std::puts("PASS: actual WTS/private identity EA boundary, original readable capability, write-only delegation, SYSTEM-denied WTS fallback, authority seal reduction and refusal; IPC authentication is a separate contract");
}
