// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Disposable actual-SCM fixture only. The retained desktop-process capability
// given to the tiny native witness is an isolated test boundary, not an app RPC.
#include "usb_crosssession_file_evidence.h"
namespace crosssession_file {
constexpr char kPayload[]="actual-WTS-file-through-session-zero";
struct Config {
  uint64_t process=0,receipt=0;
  DWORD peer_pid=0, desktop_session=0;
  wchar_t pipe[160]{}, desktop_sid[192]{}, file[MAX_PATH]{}, admin_only_file[MAX_PATH]{};
};
struct Offer {uint64_t file=0;DWORD pid=0,session=0;};
struct Diagnostic {DWORD magic=0,pid=0,status=ERROR_NOT_READY;char stage[96]{};};
void Report(const Config& input,DWORD status,const char* stage) noexcept {
  if(!input.receipt||input.receipt>INTPTR_MAX)return;
  Handle section(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(input.receipt)));
  auto* frame=static_cast<Diagnostic*>(MapViewOfFile(section.get(),FILE_MAP_WRITE,0,0,sizeof(Diagnostic)));
  if(!frame)return;
  frame->pid=GetCurrentProcessId();frame->status=status;
  std::snprintf(frame->stage,sizeof(frame->stage),"%s",stage);
  MemoryBarrier();frame->magic=0x31445343;
  UnmapViewOfFile(frame);
}
template<class T> void Transfer(HANDLE pipe,T* object,bool write) {
  DWORD done=0;
  Require((write?WriteFile(pipe,object,sizeof(*object),&done,nullptr):
      ReadFile(pipe,object,sizeof(*object),&done,nullptr))&&done==sizeof(*object),
      "crosssession-fixed-frame");
}
DWORD HeldSession(HANDLE process) {
  using Query=LONG(NTAPI*)(HANDLE,int,PVOID,ULONG,PULONG);
  using Error=ULONG(NTAPI*)(LONG);
  const HMODULE native=GetModuleHandleW(L"ntdll.dll");
  const auto query=reinterpret_cast<Query>(GetProcAddress(native,"NtQueryInformationProcess"));
  const auto error=reinterpret_cast<Error>(GetProcAddress(native,"RtlNtStatusToDosError"));
  Require(query&&error,"crosssession-held-session-exports",ERROR_PROC_NOT_FOUND);
  DWORD session=MAXDWORD;ULONG returned=0;
  const LONG status=query(process,24,&session,sizeof(session),&returned);
  Require(status>=0,"crosssession-held-peer-session",status<0?error(status):ERROR_SUCCESS);
  Require(returned==sizeof(session),"crosssession-held-peer-session-size",ERROR_INVALID_DATA);
  return session;
}
DWORD Broker(const wchar_t* control,const wchar_t* authority) {
  wchar_t* end=nullptr;const unsigned long authority_pid=std::wcstoul(authority,&end,10);
  Require(authority_pid&&authority_pid<MAXDWORD&&end&&!*end&&std::wcslen(control)<160,
      "crosssession-fixed-authority-argument",ERROR_INVALID_PARAMETER);
  Handle configuration(CreateFileW(control,GENERIC_READ,0,nullptr,OPEN_EXISTING,0,nullptr));
  Require(configuration.get()!=INVALID_HANDLE_VALUE,"crosssession-open-authority-config");
  ULONG config_pid=0;Require(GetNamedPipeServerProcessId(configuration.get(),&config_pid)&&config_pid==authority_pid,
      "crosssession-authenticate-authority-config",ERROR_ACCESS_DENIED);
  Config input;Transfer(configuration.get(),&input,false);configuration.reset();
  try {
  DWORD session=MAXDWORD;
  Require(ProcessIdToSessionId(GetCurrentProcessId(),&session)&&!session,
      "crosssession-broker-actually-session-zero",ERROR_ACCESS_DENIED);
  Require(input.process&&input.process<=INTPTR_MAX&&input.desktop_session&&input.peer_pid&&
      !input.file[0]&&!input.admin_only_file[0]&&input.pipe[159]==0&&input.desktop_sid[191]==0,
      "crosssession-broker-closed-config",ERROR_INVALID_DATA);
  Handle peer(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(input.process)));
  Require(GetProcessId(peer.get())==input.peer_pid&&
      HeldSession(peer.get())==input.desktop_session&&
      WaitForSingleObject(peer.get(),0)==WAIT_TIMEOUT,"crosssession-retained-live-desktop-peer");
  PSID expected_desktop=nullptr;
  Require(ConvertStringSidToSidW(input.desktop_sid,&expected_desktop),"crosssession-desktop-peer-account");
  Local release_desktop(expected_desktop);
  gesher::process_identity::Process generation;
  Require(gesher::process_identity::ReadLiveProcess(peer.get(),&generation)&&
      generation.pid==input.peer_pid&&generation.principal.session==input.desktop_session&&
      generation.principal.account.Matches(expected_desktop)&&!generation.principal.container.size,
      "crosssession-query-desktop-peer-token");
  constexpr DWORD forbidden_access[]={TOKEN_QUERY|TOKEN_DUPLICATE,TOKEN_QUERY|TOKEN_ASSIGN_PRIMARY,
      TOKEN_QUERY|TOKEN_ADJUST_PRIVILEGES,TOKEN_QUERY|TOKEN_ADJUST_DEFAULT,
      TOKEN_QUERY|READ_CONTROL,TOKEN_QUERY|WRITE_DAC,TOKEN_QUERY|WRITE_OWNER};
  for(DWORD access:forbidden_access) {
    HANDLE raw=nullptr;
    const BOOL opened=OpenProcessToken(peer.get(),access,&raw);
    const DWORD error=GetLastError();Handle forbidden(raw);
    Require(!opened&&error==ERROR_ACCESS_DENIED,"crosssession-token-query-does-not-grant-control",error);
  }
  auto own=RuntimeSid();
  wchar_t* own_sid=nullptr;Require(ConvertSidToStringSidW(own.data(),&own_sid),"crosssession-private-sid");
  Local release_sid(own_sid);
  const std::wstring policy=std::wstring(L"D:P(A;;GA;;;SY)(A;;GA;;;")+own_sid+
      L")(A;;GRGW;;;"+input.desktop_sid+L")";
  PSECURITY_DESCRIPTOR raw=nullptr;
  Require(ConvertStringSecurityDescriptorToSecurityDescriptorW(policy.c_str(),SDDL_REVISION_1,&raw,nullptr),
      "crosssession-closed-pipe-dacl");Local release_descriptor(raw);
  SECURITY_ATTRIBUTES security{sizeof(security),raw,FALSE};
  Handle server(CreateNamedPipeW(input.pipe,PIPE_ACCESS_DUPLEX|FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_MESSAGE|PIPE_READMODE_MESSAGE|PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS,1,1024,1024,0,&security));
  Require(server.get()!=INVALID_HANDLE_VALUE,"crosssession-create-NPFS");
  Require(ConnectNamedPipe(server.get(),nullptr)||GetLastError()==ERROR_PIPE_CONNECTED,"crosssession-connect-NPFS");
  ULONG actual_pid=0;
  Require(GetNamedPipeClientProcessId(server.get(),&actual_pid)&&actual_pid==input.peer_pid&&
      WaitForSingleObject(peer.get(),0)==WAIT_TIMEOUT,"crosssession-actual-NPFS-client-identity");
  Offer offer;Transfer(server.get(),&offer,false);
  Require(gesher::process_identity::MatchPipeSender(server.get(),peer.get(),generation),
      "crosssession-match-real-desktop-pipe-principal");
  Require(offer.file&&offer.file<=INTPTR_MAX&&offer.pid==input.peer_pid&&offer.session==input.desktop_session,
      "crosssession-bounded-file-offer",ERROR_INVALID_DATA);
  HANDLE captured=nullptr;
  Require(DuplicateHandle(peer.get(),reinterpret_cast<HANDLE>(static_cast<uintptr_t>(offer.file)),
      GetCurrentProcess(),&captured,0,FALSE,DUPLICATE_SAME_ACCESS),"crosssession-capture-exact-file-object");
  Handle file(captured);FILE_STANDARD_INFO standard{};
  Require(GetFileType(file.get())==FILE_TYPE_DISK&&
      GetFileInformationByHandleEx(file.get(),FileStandardInfo,&standard,sizeof(standard))&&!standard.Directory,
      "crosssession-actual-disk-capability");
  char payload[sizeof(kPayload)]{};DWORD done=0;
  Require(ReadFile(file.get(),payload,sizeof(payload),&done,nullptr)&&done==sizeof(payload)&&
      std::memcmp(payload,kPayload,sizeof(payload))==0,"crosssession-original-file-payload",ERROR_INVALID_DATA);
  Require(!WriteFile(file.get(),"x",1,&done,nullptr)&&GetLastError()==ERROR_ACCESS_DENIED,
      "crosssession-no-added-write-access",ERROR_INVALID_DATA);
  Handle mapping(CreateFileMappingW(file.get(),nullptr,PAGE_READWRITE,0,0,nullptr));
  Require(!mapping,"crosssession-no-added-writable-map",ERROR_INVALID_DATA);
  Require(WaitForSingleObject(peer.get(),0)==WAIT_TIMEOUT,"crosssession-source-retained-until-ack");
  DWORD ack=0x31465343;Transfer(server.get(),&ack,true);
  Report(input,ERROR_SUCCESS,"complete");return ERROR_SUCCESS;
  }catch(const Failure& failure){Report(input,failure.status,failure.stage);return failure.status;}
  catch(...){Report(input,ERROR_NOT_ENOUGH_MEMORY,"broker-exception");return ERROR_NOT_ENOUGH_MEMORY;}
}
DWORD Client() {
  Config input;Transfer(GetStdHandle(STD_INPUT_HANDLE),&input,false);
  try {
  DWORD session=0;Require(ProcessIdToSessionId(GetCurrentProcessId(),&session)&&session&&
      session==input.desktop_session&&input.peer_pid&&input.file[MAX_PATH-1]==0&&
      input.admin_only_file[MAX_PATH-1]==0&&input.pipe[159]==0,
      "crosssession-client-actually-WTS",ERROR_ACCESS_DENIED);
  // Exercise the derived token's real kernel access check, not just its
  // reported elevation/integrity fields. This leaf permits only SYSTEM/admins.
  SetLastError(ERROR_SUCCESS);
  Handle privileged(CreateFileW(input.admin_only_file,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,
      nullptr,OPEN_EXISTING,0,nullptr));
  const DWORD privileged_error=GetLastError();
  Require(privileged.get()==INVALID_HANDLE_VALUE&&privileged_error==ERROR_ACCESS_DENIED,
      "crosssession-ordinary-client-cannot-use-admin-ACL",ERROR_INVALID_DATA);
  Handle file(CreateFileW(input.file,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
      nullptr,OPEN_EXISTING,0,nullptr));Require(file.get()!=INVALID_HANDLE_VALUE,"crosssession-open-original-desktop-file");
  Handle pipe;const ULONGLONG deadline=GetTickCount64()+8000;
  do {
    pipe.reset(CreateFileW(input.pipe,GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,
        SECURITY_SQOS_PRESENT|SECURITY_IDENTIFICATION,nullptr));
    if(pipe.get()!=INVALID_HANDLE_VALUE)break;
    const DWORD error=GetLastError();
    Require(error==ERROR_FILE_NOT_FOUND||error==ERROR_PIPE_BUSY,"crosssession-client-connect",error);
    Sleep(10);
  }while(GetTickCount64()<deadline);
  Require(pipe.get()!=INVALID_HANDLE_VALUE,"crosssession-client-bounded-connect",ERROR_TIMEOUT);
  ULONG server_pid=0;Require(GetNamedPipeServerProcessId(pipe.get(),&server_pid)&&server_pid==input.peer_pid,
      "crosssession-actual-NPFS-server-identity",ERROR_ACCESS_DENIED);
  Offer offer{reinterpret_cast<uintptr_t>(file.get()),GetCurrentProcessId(),session};Transfer(pipe.get(),&offer,true);
  DWORD ack=0;Transfer(pipe.get(),&ack,false);
  Require(ack==0x31465343,"crosssession-original-file-ack",ERROR_INVALID_DATA);
  Report(input,ERROR_SUCCESS,"complete");return ERROR_SUCCESS;
  }catch(const Failure& failure){Report(input,failure.status,failure.stage);return failure.status;}
  catch(...){Report(input,ERROR_NOT_ENOUGH_MEMORY,"client-exception");return ERROR_NOT_ENOUGH_MEMORY;}
}
}
DWORD CrossSessionFileBroker(const wchar_t* control,const wchar_t* authority){return crosssession_file::Broker(control,authority);}
DWORD CrossSessionFileClient(){return crosssession_file::Client();}
void CrossSessionFileRpc(const storage::ProtectedIdentity& identity,HANDLE desktop,HANDLE desktop_job,
    CrossSessionFileEvidence* observation=nullptr) {
  namespace rpc=crosssession_file;
  HANDLE raw_job=nullptr;Check(storage::CreateProtectedOwnerJob(&raw_job),"crosssession-private-broker-job");
  Handle broker_job(raw_job);
  const auto admin_probe=config.directory+L"\\crosssession-admin-only.bin";
  WriteNew(admin_probe,rpc::kPayload,sizeof(rpc::kPayload));
  struct AdminProbe {std::wstring path;~AdminProbe(){DeleteFileW(path.c_str());}} admin_cleanup{admin_probe};
  HANDLE raw_input[2]{};
  Require(CreatePipe(&raw_input[0],&raw_input[1],nullptr,0),"crosssession-client-config-pipe");
  Handle client_input(raw_input[0]),client_writer(raw_input[1]);
  Handle null(CreateFileW(L"NUL",GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,
      nullptr,OPEN_EXISTING,0,nullptr));Require(null.get()!=INVALID_HANDLE_VALUE,"crosssession-null-stdio");
  alignas(TOKEN_USER) BYTE desktop_user[sizeof(TOKEN_USER)+SECURITY_MAX_SID_SIZE]{};DWORD bytes=0;
  Require(GetTokenInformation(desktop,TokenUser,desktop_user,sizeof(desktop_user),&bytes),"crosssession-desktop-user");
  const PSID sid=reinterpret_cast<TOKEN_USER*>(desktop_user)->User.Sid;
  Require(!EqualSid(identity.sid(),sid),"crosssession-genuinely-different-identities",ERROR_ACCESS_DENIED);
  wchar_t* sid_text=nullptr;Require(ConvertSidToStringSidW(sid,&sid_text),"crosssession-desktop-sid-text");Local release_sid(sid_text);
  HANDLE raw_token=nullptr;Require(DuplicateTokenEx(desktop,TOKEN_QUERY|TOKEN_IMPERSONATE,nullptr,
      SecurityImpersonation,TokenImpersonation,&raw_token),"crosssession-desktop-impersonation");Handle token(raw_token);
  PWSTR local=nullptr;Require(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData,KF_FLAG_DONT_VERIFY,desktop,&local)),
      "crosssession-desktop-temp");const std::wstring directory=std::wstring(local)+L"\\Temp";CoTaskMemFree(local);
  struct Temp {HANDLE token;std::wstring path;~Temp(){if(path.empty())return;
    if(!ImpersonateLoggedOnUser(token))std::abort();const BOOL removed=DeleteFileW(path.c_str());
    if(!RevertToSelf()||!removed)std::abort();}} temporary{token.get(),{}};
  Require(ImpersonateLoggedOnUser(token.get()),"crosssession-create-as-real-desktop-user");
  wchar_t path[MAX_PATH]{};const BOOL made=GetTempFileNameW(directory.c_str(),L"gcs",0,path);
  const DWORD made_error=GetLastError();
  if(!RevertToSelf())std::abort();Require(made,"crosssession-real-temp-file",made_error);temporary.path=path;
  Require(ImpersonateLoggedOnUser(token.get()),"crosssession-write-as-desktop-user");
  Handle initial(CreateFileW(path,GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
      nullptr,OPEN_EXISTING,0,nullptr));DWORD written=0;
  const BOOL wrote=initial.get()!=INVALID_HANDLE_VALUE&&WriteFile(initial.get(),rpc::kPayload,sizeof(rpc::kPayload),&written,nullptr);
  const DWORD write_error=GetLastError();initial.reset();if(!RevertToSelf())std::abort();
  Require(wrote&&written==sizeof(rpc::kPayload),"crosssession-write-original-payload",write_error);
  wchar_t windows[MAX_PATH]{};Require(GetWindowsDirectoryW(windows,MAX_PATH)!=0,"crosssession-Windows");
  std::wstring environment=L"SystemRoot="+std::wstring(windows);environment.append(2,L'\0');
  const std::wstring config_path=L"\\\\.\\pipe\\gesher-crosssession-config-"+
      std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64());
  const std::wstring config_policy=L"D:P(A;;GA;;;SY)(A;;GR;;;"+SidText(identity.sid())+L")";
  PSECURITY_DESCRIPTOR config_raw=nullptr;
  Require(ConvertStringSecurityDescriptorToSecurityDescriptorW(config_policy.c_str(),SDDL_REVISION_1,&config_raw,nullptr),
      "crosssession-authority-config-dacl");Local release_config(config_raw);
  SECURITY_ATTRIBUTES config_security{sizeof(config_security),config_raw,FALSE};
  Handle broker_input(CreateNamedPipeW(config_path.c_str(),PIPE_ACCESS_OUTBOUND|FILE_FLAG_OVERLAPPED|FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_MESSAGE|PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS,1,4096,4096,0,&config_security));
  Require(broker_input.get()!=INVALID_HANDLE_VALUE,"crosssession-create-authority-config");
  storage::AuthorityLaunchSpec app_spec{config.image.c_str(),config.directory.c_str(),L"--crosssession-file-client",
      environment,{},sid,identity.session(),nullptr,desktop_job};
  app_spec.standard_handles={client_input.get(),null.get(),null.get()};
  app_spec.token_query_reader=identity.sid();
  std::unique_ptr<storage::AuthorityLaunch> app,broker;
  alignas(DWORD) BYTE everyone[SECURITY_MAX_SID_SIZE]{};DWORD everyone_size=sizeof(everyone);
  Require(CreateWellKnownSid(WinWorldSid,nullptr,everyone,&everyone_size),"crosssession-broad-reader-SID");
  auto invalid_reader=app_spec;invalid_reader.token_query_reader=everyone;
  Require(storage::AuthorityLaunch::CreateDesktop(desktop,invalid_reader,&app,nullptr,true)==ERROR_INVALID_PARAMETER&&!app,
      "crosssession-reject-broad-token-query-reader",ERROR_INVALID_DATA);
  PSID all_services=nullptr;
  Require(ConvertStringSidToSidW(L"S-1-5-80-0",&all_services),"crosssession-all-services-SID");
  Local release_all_services(all_services);
  invalid_reader.token_query_reader=all_services;
  Require(storage::AuthorityLaunch::CreateDesktop(desktop,invalid_reader,&app,nullptr,true)==ERROR_INVALID_PARAMETER&&!app,
      "crosssession-reject-all-services-token-query-reader",ERROR_INVALID_DATA);
  invalid_reader.token_query_reader=sid;
  Require(storage::AuthorityLaunch::CreateDesktop(desktop,invalid_reader,&app,nullptr,true)==ERROR_INVALID_PARAMETER&&!app,
      "crosssession-reject-desktop-account-as-broker-reader",ERROR_INVALID_DATA);
  const char* desktop_stage="crosssession-create-WTS-client";
  const DWORD desktop_created=storage::AuthorityLaunch::CreateDesktop(desktop,app_spec,&app,&desktop_stage,true);
  Check(desktop_created,desktop_stage?desktop_stage:"crosssession-create-WTS-client");
  const std::wstring broker_arguments=L"--crosssession-file-broker "+Quote(config_path)+L" "+std::to_wstring(GetCurrentProcessId());
  auto broker_spec=app_spec;broker_spec.arguments=broker_arguments;
  broker_spec.desktop_user=identity.sid();broker_spec.job=broker_job.get();
  broker_spec.standard_handles={};broker_spec.token_query_reader=nullptr;
  PSID other_service=nullptr;
  Require(ConvertStringSidToSidW(L"S-1-5-80-1-2-3-4-5",&other_service),"crosssession-distinct-service-SID");
  Local release_other_service(other_service);
  Require(!EqualSid(other_service,identity.sid()),"crosssession-distinct-service-reader",ERROR_INVALID_DATA);
  auto invalid_broker=broker_spec;invalid_broker.token_query_reader=other_service;
  Require(storage::AuthorityLaunch::CreatePrivateBroker(identity,invalid_broker,&broker)==ERROR_INVALID_PARAMETER&&!broker,
      "crosssession-reject-reader-on-private-broker-launch",ERROR_INVALID_DATA);
  Check(storage::AuthorityLaunch::CreatePrivateBroker(identity,broker_spec,&broker),"crosssession-create-native-broker");
  rpc::Config app_config,broker_config;
  Handle broker_receipt(CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(rpc::Diagnostic),nullptr));
  Handle client_receipt(CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(rpc::Diagnostic),nullptr));
  Require(broker_receipt&&client_receipt,"crosssession-anonymous-diagnostic-sections");
  const auto offer_receipt=[](HANDLE section,HANDLE process){HANDLE offered=nullptr;
    Require(DuplicateHandle(GetCurrentProcess(),section,process,&offered,FILE_MAP_WRITE,FALSE,0),
        "crosssession-exact-diagnostic-capability");return reinterpret_cast<uintptr_t>(offered);};
  broker_config.receipt=offer_receipt(broker_receipt.get(),broker->process());
  app_config.receipt=offer_receipt(client_receipt.get(),app->process());
  app_config.peer_pid=broker->pid();broker_config.peer_pid=app->pid();
  app_config.desktop_session=broker_config.desktop_session=identity.session();
  Require(std::swprintf(app_config.pipe,std::size(app_config.pipe),L"\\\\.\\pipe\\gesher-crosssession-%lu-%lu-%llu",
      GetCurrentProcessId(),broker->pid(),static_cast<unsigned long long>(GetTickCount64()))>0,"crosssession-unique-pipe");
  Require(std::wcslen(sid_text)<std::size(broker_config.desktop_sid),"crosssession-bounded-desktop-sid");
  std::wmemcpy(broker_config.pipe,app_config.pipe,std::wcslen(app_config.pipe)+1);
  std::wmemcpy(broker_config.desktop_sid,sid_text,std::wcslen(sid_text)+1);
  std::wmemcpy(app_config.file,path,std::wcslen(path)+1);
  Require(admin_probe.size()<std::size(app_config.admin_only_file),"crosssession-admin-probe-bound");
  std::wmemcpy(app_config.admin_only_file,admin_probe.c_str(),admin_probe.size()+1);
  HANDLE peer_in_broker=nullptr;
  Require(DuplicateHandle(GetCurrentProcess(),app->process(),broker->process(),&peer_in_broker,
      PROCESS_DUP_HANDLE|PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,0),"crosssession-isolated-retained-peer-capability");
  broker_config.process=reinterpret_cast<uintptr_t>(peer_in_broker);
  rpc::Transfer(client_writer.get(),&app_config,true);client_writer.reset();
  Handle connected(CreateEventW(nullptr,TRUE,FALSE,nullptr));Require(!!connected,"crosssession-config-event");
  OVERLAPPED operation{};operation.hEvent=connected.get();
  const BOOL immediate=ConnectNamedPipe(broker_input.get(),&operation);const DWORD connecting=GetLastError();
  Require(immediate||connecting==ERROR_IO_PENDING||connecting==ERROR_PIPE_CONNECTED,"crosssession-config-connect");
  Check(broker->Resume(),"crosssession-resume-broker");
  if(!immediate&&connecting==ERROR_IO_PENDING){
    HANDLE waits[]{connected.get(),broker->process()};
    const DWORD waited=WaitForMultipleObjects(2,waits,FALSE,8000);
    if(waited!=WAIT_OBJECT_0){CancelIoEx(broker_input.get(),&operation);DWORD ignored=0;
      GetOverlappedResult(broker_input.get(),&operation,&ignored,TRUE);}
    Require(waited==WAIT_OBJECT_0,"crosssession-config-bounded-connect",ERROR_TIMEOUT);
    DWORD ignored=0;Require(GetOverlappedResult(broker_input.get(),&operation,&ignored,FALSE),"crosssession-config-connected");
  }
  ULONG actual_broker=0;Require(GetNamedPipeClientProcessId(broker_input.get(),&actual_broker)&&actual_broker==broker->pid()&&
      WaitForSingleObject(broker->process(),0)==WAIT_TIMEOUT,"crosssession-authenticate-broker-config");
  ResetEvent(connected.get());operation={};operation.hEvent=connected.get();DWORD configured=0;
  const BOOL sent=WriteFile(broker_input.get(),&broker_config,sizeof(broker_config),&configured,&operation);
  if(!sent){Require(GetLastError()==ERROR_IO_PENDING,"crosssession-config-write");
    const DWORD waited=WaitForSingleObject(connected.get(),8000);
    if(waited!=WAIT_OBJECT_0){CancelIoEx(broker_input.get(),&operation);GetOverlappedResult(broker_input.get(),&operation,&configured,TRUE);}
    Require(waited==WAIT_OBJECT_0&&GetOverlappedResult(broker_input.get(),&operation,&configured,FALSE),
        "crosssession-config-bounded-write",ERROR_TIMEOUT);}
  Require(configured==sizeof(broker_config),"crosssession-config-exact-frame",ERROR_INVALID_DATA);
  broker_input.reset();Check(app->Resume(),"crosssession-resume-WTS-client");
  HANDLE processes[]{broker->process(),app->process()};
  const DWORD completed=WaitForMultipleObjects(2,processes,TRUE,10000);
  DWORD exits[2]{ERROR_NOT_READY,ERROR_NOT_READY};
  for(size_t i=0;i<2;++i)Require(GetExitCodeProcess(processes[i],&exits[i]),"crosssession-child-exit");
  if(observation){
    observation->broker_exit=exits[0];observation->client_exit=exits[1];
    const auto collect=[](HANDLE section,DWORD expected,DWORD exit,DWORD* valid,char (&stage)[96]){
      auto* frame=static_cast<const rpc::Diagnostic*>(MapViewOfFile(section,FILE_MAP_READ,0,0,sizeof(rpc::Diagnostic)));
      if(!frame)return;
      if(frame->magic==0x31445343&&frame->pid==expected&&frame->status==exit&&
          std::memchr(frame->stage,0,sizeof(frame->stage))){std::memcpy(stage,frame->stage,sizeof(stage));*valid=1;}
      UnmapViewOfFile(frame);};
    collect(broker_receipt.get(),broker->pid(),exits[0],&observation->broker_receipt,observation->broker_stage);
    collect(client_receipt.get(),app->pid(),exits[1],&observation->client_receipt,observation->client_stage);
  }
  Require(completed==WAIT_OBJECT_0,"crosssession-bounded-RPC-completion",ERROR_TIMEOUT);
  Check(exits[0],"crosssession-broker-real-file-RPC");
  Check(exits[1],"crosssession-client-real-file-RPC");
  Check(storage::StopProtectedOwnerJob(broker_job.get()),"crosssession-private-job-empty");
  std::puts("PASS: actual session-zero private native broker and different-SID WTS client, authenticated NPFS peer PIDs, retained exact file capability, original payload and read-only kernel rights; isolated process-capability fixture");
}
