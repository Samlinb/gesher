// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Isolated actual-lowbox namespace observation. No production gate workaround.
#include "usb_pipe_gate_pair_evidence.h"
namespace pipe_gate_pair {
struct Config {char gate[33]{};};
struct Receipt {uint64_t handle=0,file=0,shared=0;DWORD pid=0,session=0,wait=MAXDWORD,created=0;wchar_t name[512]{};};
struct Control {uint64_t handle=0,file=0,shared=0;};
constexpr const wchar_t* kLeaves[]={L"config",L"a.ready",L"b.ready",L"control",L"b.held",L"release.a",L"a.done",L"release.b",L"b.done"};
std::wstring Path(const std::wstring& directory,const wchar_t* leaf){return directory+L"\\"+leaf;}
template<class T> void Publish(const std::wstring& directory,const wchar_t* leaf,const T& value) {
  const auto target=Path(directory,leaf),temporary=target+L".tmp";
  Handle file(CreateFileW(temporary.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_NEW,
      FILE_FLAG_OPEN_REPARSE_POINT,nullptr));Require(file.get()!=INVALID_HANDLE_VALUE,"gate-pair-publish-create");
  DWORD written=0;Require(WriteFile(file.get(),&value,sizeof(value),&written,nullptr)&&written==sizeof(value),
      "gate-pair-publish-fixed-frame");file.reset();
  Require(MoveFileExW(temporary.c_str(),target.c_str(),MOVEFILE_WRITE_THROUGH),"gate-pair-publish-atomic");
}
template<class T> T Await(const std::wstring& directory,const wchar_t* leaf,ULONGLONG deadline,HANDLE peer=nullptr) {
  const auto path=Path(directory,leaf);
  while(GetFileAttributesW(path.c_str())==INVALID_FILE_ATTRIBUTES){
    const DWORD error=GetLastError();Require(error==ERROR_FILE_NOT_FOUND,"gate-pair-receipt-path",error);
    if(peer&&WaitForSingleObject(peer,0)!=WAIT_TIMEOUT){DWORD code=ERROR_NOT_READY;
      Require(GetExitCodeProcess(peer,&code),"gate-pair-peer-exit-query");Check(code,"gate-pair-peer-exited-before-receipt");
      throw Failure{ERROR_BROKEN_PIPE,"gate-pair-missing-final-receipt"};}
    Require(GetTickCount64()<deadline,"gate-pair-bounded-receipt",ERROR_TIMEOUT);Sleep(10);
  }
  const auto bytes=Read(path,sizeof(T));Require(bytes.size()==sizeof(T),"gate-pair-fixed-receipt-size",ERROR_INVALID_DATA);
  T value{};std::memcpy(&value,bytes.data(),sizeof(T));return value;
}
void Name(HANDLE gate,wchar_t (&output)[512]) {
  const auto name=SessionObjectText(gate,static_cast<OBJECT_INFORMATION_CLASS>(1));
  Require(!name.empty()&&name.size()<std::size(output),"gate-pair-kernel-object-name",ERROR_INVALID_DATA);
  std::wmemcpy(output,name.data(),name.size());
}
DWORD Child(const wchar_t* role,const wchar_t* path) {
  Require((std::wstring_view(role)==L"A"||std::wstring_view(role)==L"B")&&std::wcslen(path)<MAX_PATH,
      "gate-pair-fixed-child-mode",ERROR_INVALID_PARAMETER);
  Handle token;HANDLE raw=nullptr;Require(OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&raw),"gate-pair-child-token");token.reset(raw);
  DWORD contained=0,bytes=0,session=0;
  Require(GetTokenInformation(raw,TokenIsAppContainer,&contained,sizeof(contained),&bytes)&&contained&&
      ProcessIdToSessionId(GetCurrentProcessId(),&session)&&session,"gate-pair-actual-WTS-lowbox",ERROR_ACCESS_DENIED);
  const std::wstring directory(path);const ULONGLONG deadline=GetTickCount64()+15000;
  const auto gate_config=Await<Config>(directory,L"config",deadline);
  Require(!gate_config.gate[32],"gate-pair-GUID-terminator",ERROR_INVALID_DATA);
  std::wstring name=L"Local\\gesher-pipe-";
  for(unsigned i=0;i<32;++i){const char digit=gate_config.gate[i];
    Require((digit>='0'&&digit<='9')||(digit>='a'&&digit<='f'),"gate-pair-GUID-digit",ERROR_INVALID_DATA);
    name+=static_cast<wchar_t>(digit);}
  const bool source=*role==L'A';
  // These are the production creator/Adopt calls, including their default ACL
  // and relative namespace. Never create the gate in the service first.
  SetLastError(ERROR_SUCCESS);
  Handle gate(source?CreateMutexW(nullptr,TRUE,name.c_str()):
      CreateMutexExW(nullptr,name.c_str(),0,SYNCHRONIZE|MUTEX_MODIFY_STATE));
  const DWORD created=GetLastError();Require(!!gate,"gate-pair-production-relative-create",created);
  Receipt receipt;receipt.handle=reinterpret_cast<uintptr_t>(gate.get());receipt.pid=GetCurrentProcessId();
  receipt.session=session;receipt.created=created;Name(gate.get(),receipt.name);
  if(source){
    Require(created!=ERROR_ALREADY_EXISTS,"gate-pair-source-is-app-created",ERROR_ALREADY_EXISTS);
    HANDLE ends[2]{};Require(CreatePipe(&ends[0],&ends[1],nullptr,0),"gate-pair-source-real-pipe");
    Handle reader(ends[0]),writer(ends[1]);
    Handle shared(CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(gesher::OfdShared),nullptr));
    Require(!!shared,"gate-pair-source-real-OFD");
    auto* state=static_cast<gesher::OfdShared*>(MapViewOfFile(shared.get(),FILE_MAP_WRITE,0,0,sizeof(gesher::OfdShared)));
    Require(state!=nullptr,"gate-pair-map-source-OFD");std::memset(state,0,sizeof(*state));
    state->magic=gesher::ofd_transfer::kMagic;state->version=gesher::ofd_transfer::kVersion;
    std::memcpy(state->pipe_gate,gate_config.gate,sizeof(state->pipe_gate));
    Require(UnmapViewOfFile(state),"gate-pair-publish-source-OFD");
    DWORD sent=0;Require(WriteFile(writer.get(),"G",1,&sent,nullptr)&&sent==1,"gate-pair-source-original-payload");
    receipt.file=reinterpret_cast<uintptr_t>(reader.get());receipt.shared=reinterpret_cast<uintptr_t>(shared.get());
    Publish(directory,L"a.ready",receipt);Await<DWORD>(directory,L"release.a",deadline);
    Require(ReleaseMutex(gate.get()),"gate-pair-source-release");Publish(directory,L"a.done",DWORD{1});
  }else{
    receipt.wait=WaitForSingleObject(gate.get(),0);
    Require(receipt.wait==WAIT_TIMEOUT||receipt.wait==WAIT_OBJECT_0||receipt.wait==WAIT_ABANDONED,
        "gate-pair-relative-wait-result");
    if(receipt.wait!=WAIT_TIMEOUT)Require(ReleaseMutex(gate.get()),"gate-pair-relative-release");
    Publish(directory,L"b.ready",receipt);
    const auto offered=Await<Control>(directory,L"control",deadline);
    Require(offered.handle&&offered.handle<=INTPTR_MAX&&offered.file&&offered.file<=INTPTR_MAX&&
        offered.shared&&offered.shared<=INTPTR_MAX,"gate-pair-control-handles",ERROR_INVALID_DATA);
    Handle actual(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(offered.handle)));
    Handle actual_file(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(offered.file))),
        actual_shared(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(offered.shared)));
    Require(GetFileType(actual_file.get())==FILE_TYPE_PIPE&&
        gesher::binder::ValidProtectedFile(actual_file.get(),actual_shared.get(),0,actual.get()),
        "gate-pair-target-validates-production-file-OFD-mutex-capabilities",ERROR_INVALID_DATA);
    const DWORD held=WaitForSingleObject(actual.get(),0);
    Require(held==WAIT_TIMEOUT,"gate-pair-exact-duplicate-is-held",ERROR_INVALID_DATA);
    Publish(directory,L"b.held",held);Await<DWORD>(directory,L"release.b",deadline);
    const DWORD released=WaitForSingleObject(actual.get(),1000);
    Require(released==WAIT_OBJECT_0,"gate-pair-exact-duplicate-acquires-after-release",ERROR_INVALID_DATA);
    char payload=0;DWORD received=0;
    Require(ReadFile(actual_file.get(),&payload,1,&received,nullptr)&&received==1&&payload=='G',
        "gate-pair-target-retains-original-pipe-payload",ERROR_INVALID_DATA);
    Require(ReleaseMutex(actual.get()),"gate-pair-exact-duplicate-release");Publish(directory,L"b.done",released);
  }
  return ERROR_SUCCESS;
}
}
DWORD PipeGatePairChild(const wchar_t* role,const wchar_t* directory){return pipe_gate_pair::Child(role,directory);}
void ObservePipeGatePair(HANDLE private_token,const storage::AuthorityLaunchSpec& prototype_a,
    const storage::AuthorityLaunchSpec& prototype_b,PipeGatePairEvidence* evidence) {
  namespace pair=pipe_gate_pair;
  Require(evidence&&private_token&&prototype_a.capabilities.AppContainerSid&&prototype_b.capabilities.AppContainerSid&&
      prototype_a.desktop_session&&prototype_a.desktop_session==prototype_b.desktop_session&&
      EqualSid(prototype_a.desktop_user,prototype_b.desktop_user)&&
      !EqualSid(prototype_a.capabilities.AppContainerSid,prototype_b.capabilities.AppContainerSid),
      "gate-pair-same-private-user-session-distinct-packages",ERROR_INVALID_PARAMETER);
  evidence->attempted=1;evidence->session=prototype_a.desktop_session;
  GUID nonce{};Require(SUCCEEDED(CoCreateGuid(&nonce)),"gate-pair-random-GUID");
  pair::Config gate_config;constexpr char hex[]="0123456789abcdef";
  const auto* random=reinterpret_cast<const BYTE*>(&nonce);
  for(unsigned i=0;i<16;++i){gate_config.gate[i*2]=hex[random[i]>>4];gate_config.gate[i*2+1]=hex[random[i]&15];}
  const auto directory=std::wstring(prototype_a.directory)+L"\\gate-pair-"+std::to_wstring(GetCurrentProcessId())+
      L"-"+std::to_wstring(GetTickCount64());
  PrivateDirectory(directory,true);
  struct Cleanup {std::wstring directory;~Cleanup(){for(const auto* leaf:pair::kLeaves){
    const auto path=pair::Path(directory,leaf);DeleteFileW(path.c_str());DeleteFileW((path+L".tmp").c_str());}
    if(!RemoveDirectoryW(directory.c_str()))std::abort();}} cleanup{directory};
  Check(container::Grant(directory,prototype_a.desktop_user,FILE_ALL_ACCESS,true),"gate-pair-private-user-files");
  Check(container::Grant(directory,prototype_a.capabilities.AppContainerSid,FILE_ALL_ACCESS,true),"gate-pair-package-A-files");
  Check(container::Grant(directory,prototype_b.capabilities.AppContainerSid,FILE_ALL_ACCESS,true),"gate-pair-package-B-files");
  pair::Publish(directory,L"config",gate_config);
  const std::wstring arguments_a=L"--pipe-gate-pair A "+Quote(directory),arguments_b=L"--pipe-gate-pair B "+Quote(directory);
  auto spec_a=prototype_a,spec_b=prototype_b;spec_a.arguments=arguments_a;spec_b.arguments=arguments_b;
  spec_a.standard_handles={};spec_b.standard_handles={};
  // Diagnostic clones never write through outputs borrowed by the original
  // production launch or claim its expected retained package directory.
  spec_a.namespace_create_result=nullptr;spec_b.namespace_create_result=nullptr;
  spec_a.expected_package_objects=nullptr;spec_b.expected_package_objects=nullptr;
  std::unique_ptr<storage::AuthorityLaunch> source,target;const char* stage=nullptr;
  Check(storage::AuthorityLaunch::Create(private_token,spec_a,&source,&stage),stage?stage:"gate-pair-launch-A");
  Check(storage::AuthorityLaunch::Create(private_token,spec_b,&target,&stage),stage?stage:"gate-pair-launch-B");
  const auto verify=[&](const storage::AuthorityLaunch& child,const storage::AuthorityLaunchSpec& spec){
    HANDLE raw=nullptr;Require(OpenProcessToken(child.process(),TOKEN_QUERY,&raw),"gate-pair-retained-child-token");Handle token(raw);
    VerifyNamespaceToken(raw,private_token,spec);DWORD session=0;
    Require(ProcessIdToSessionId(child.pid(),&session)&&session==spec.desktop_session&&
        WaitForSingleObject(child.process(),0)==WAIT_TIMEOUT,"gate-pair-retained-child-session-liveness");};
  verify(*source,spec_a);verify(*target,spec_b);
  const ULONGLONG deadline=GetTickCount64()+15000;Check(source->Resume(),"gate-pair-start-A");
  const auto first=pair::Await<pair::Receipt>(directory,L"a.ready",deadline,source->process());
  Require(first.pid==source->pid()&&first.session==spec_a.desktop_session&&first.handle&&first.handle<=INTPTR_MAX&&
      first.file&&first.file<=INTPTR_MAX&&first.shared&&first.shared<=INTPTR_MAX,
      "gate-pair-source-exact-receipt",ERROR_INVALID_DATA);
  Check(target->Resume(),"gate-pair-start-B");
  const auto second=pair::Await<pair::Receipt>(directory,L"b.ready",deadline,target->process());
  Require(second.pid==target->pid()&&second.session==spec_b.desktop_session&&second.handle&&second.handle<=INTPTR_MAX&&
      WaitForSingleObject(source->process(),0)==WAIT_TIMEOUT&&WaitForSingleObject(target->process(),0)==WAIT_TIMEOUT,
      "gate-pair-target-exact-receipt",ERROR_INVALID_DATA);
  const auto capture=[](HANDLE process,uint64_t value){HANDLE file=nullptr;
    Require(DuplicateHandle(process,reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value)),GetCurrentProcess(),&file,
        SYNCHRONIZE|MUTEX_MODIFY_STATE,FALSE,0),"gate-pair-pin-exact-mutex");return Handle(file);};
  gesher::binder::ProtectedFileTransfer prepared;
  Check(gesher::binder::CaptureManagedFile(source->process(),first.file,first.shared,0,0,&prepared,{},first.handle),
      "gate-pair-production-capture-actual-source-capabilities");
  Handle first_gate(reinterpret_cast<HANDLE>(prepared.gate)),first_file(reinterpret_cast<HANDLE>(prepared.file)),
      first_shared(reinterpret_cast<HANDLE>(prepared.shared)),second_gate=capture(target->process(),second.handle);
  Require(SessionObjectText(first_gate.get(),ObjectTypeInformation)==L"Mutant"&&
      SessionObjectText(second_gate.get(),ObjectTypeInformation)==L"Mutant","gate-pair-actual-mutant-types",ERROR_INVALID_DATA);
  evidence->same_object=SameSessionObject(first_gate.get(),second_gate.get())?1:0;
  evidence->source_pid=first.pid;evidence->target_pid=second.pid;evidence->relative_wait=second.wait;
  pair::Name(first_gate.get(),evidence->source_name);pair::Name(second_gate.get(),evidence->target_name);
  HANDLE transferred=nullptr;Require(DuplicateHandle(GetCurrentProcess(),first_gate.get(),target->process(),&transferred,
      SYNCHRONIZE|MUTEX_MODIFY_STATE,FALSE,0),"gate-pair-duplicate-source-capability-to-target");
  HANDLE transferred_file=nullptr,transferred_shared=nullptr;
  Require(DuplicateHandle(GetCurrentProcess(),first_file.get(),target->process(),&transferred_file,0,FALSE,DUPLICATE_SAME_ACCESS)&&
      DuplicateHandle(GetCurrentProcess(),first_shared.get(),target->process(),&transferred_shared,0,FALSE,DUPLICATE_SAME_ACCESS),
      "gate-pair-duplicate-source-file-OFD-to-target");
  pair::Publish(directory,L"control",pair::Control{reinterpret_cast<uintptr_t>(transferred),
      reinterpret_cast<uintptr_t>(transferred_file),reinterpret_cast<uintptr_t>(transferred_shared)});
  evidence->control_held_wait=pair::Await<DWORD>(directory,L"b.held",deadline,target->process());
  pair::Publish(directory,L"release.a",DWORD{1});pair::Await<DWORD>(directory,L"a.done",deadline,source->process());
  const ULONGLONG retired_at=GetTickCount64();
  const DWORD retirement_wait=retired_at<deadline?static_cast<DWORD>(deadline-retired_at):0;
  Require(WaitForSingleObject(source->process(),retirement_wait)==WAIT_OBJECT_0,
      "gate-pair-source-exits-before-target-uses-capabilities",ERROR_TIMEOUT);
  DWORD source_exit=ERROR_NOT_READY;
  Require(GetExitCodeProcess(source->process(),&source_exit),"gate-pair-retired-source-exit");
  Check(source_exit,"gate-pair-retired-source-result");
  pair::Publish(directory,L"release.b",DWORD{1});
  evidence->control_released_wait=pair::Await<DWORD>(directory,L"b.done",deadline,target->process());
  HANDLE children[]{source->process(),target->process()};
  const ULONGLONG now=GetTickCount64();const DWORD remaining=now<deadline?static_cast<DWORD>(deadline-now):0;
  Require(WaitForMultipleObjects(2,children,TRUE,remaining)==WAIT_OBJECT_0,"gate-pair-bounded-child-exit",ERROR_TIMEOUT);
  for(HANDLE child:children){DWORD exit=ERROR_NOT_READY;Require(GetExitCodeProcess(child,&exit),"gate-pair-child-exit");Check(exit,"gate-pair-child-result");}
  evidence->completed=1;
  std::printf("OBSERVED: actual lowbox pipe gates A=%lu B=%lu session=%lu same-object=%lu relative-wait=%lu exact-held=%lu exact-released=%lu\n",
      evidence->source_pid,evidence->target_pid,evidence->session,evidence->same_object,evidence->relative_wait,
      evidence->control_held_wait,evidence->control_released_wait);
}
