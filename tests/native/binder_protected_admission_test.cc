// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Exercise the same handlers as binderd's authenticated entry point. This
// standalone fixture gives the registry native child process handles from the
// test launcher and never starts or installs the privileged Windows service.
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <sddl.h>

#include <span>
#include "../../compat/posix/include/gesher/file_description.h"

#define main protected_broker_main
#include "../../compat/binder/binderd.cc"
#undef main

namespace {
using gesher::binder::ProtectedPeers;
using gesher::binder::PeerRole;

constexpr DWORD kWait = 6000;
constexpr uint32_t kUid = 1000;

struct CloseFixtureHandle {
  void operator()(void* h) const {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  }
};
using FixtureHandle = std::unique_ptr<void, CloseFixtureHandle>;

void Require(bool condition, const char* message) {
  if (condition) return;
  std::fprintf(stderr, "protected Binder admission: %s (Windows error %lu)\n",
      message, GetLastError());
  std::exit(1);
}

struct LauncherStdio {
  uint64_t files[3]{}, shared[3]{};
};

void LauncherStdioChild(HANDLE input, HANDLE output) {
  LauncherStdio received{};
  Require(ReadExact(input, &received, sizeof(received)), "receive actual translated stdio handles");
  const auto file = [&](size_t i) { return reinterpret_cast<HANDLE>(received.files[i]); };
  Require(GetFileType(file(0)) == FILE_TYPE_CHAR, "translated stdin remains the real NUL device");
  for (size_t i = 0; i < 3; ++i) {
    auto* metadata = MapViewOfFile(reinterpret_cast<HANDLE>(received.shared[i]), FILE_MAP_READ, 0, 0, sizeof(gesher::OfdShared));
    Require(metadata != nullptr, "translated stdio retains actual OFD metadata");
    Require(static_cast<gesher::OfdShared*>(metadata)->magic == gesher::ofd_transfer::kMagic,
        "translated stdio metadata is the retained source description");
    UnmapViewOfFile(metadata);
  }
  for (size_t i : {size_t{1}, size_t{2}}) {
    char denied = 0; DWORD count = 0;
    Require(!ReadFile(file(i), &denied, 1, &count, nullptr) && GetLastError() == ERROR_ACCESS_DENIED,
        "write-only launcher output gains no file read access");
    constexpr char text[] = "launcher-stdio\n";
    Require(WriteFile(file(i), text, sizeof(text) - 1, &count, nullptr) && count == sizeof(text) - 1,
        "actual system-server receiver writes original output file");
  }
  for (size_t i = 0; i < 3; ++i) {
    CloseHandle(file(i)); CloseHandle(reinterpret_cast<HANDLE>(received.shared[i]));
  }
  const uint32_t result = 1;
  Require(WriteExact(output, &result, sizeof(result)), "acknowledge real stdio use and retirement");
}

void LauncherStdioContracts() {
  gesher::process_identity::Process self;
  Require(gesher::process_identity::ReadLiveProcess(GetCurrentProcess(), &self), "inspect actual launcher identity");
  g_peer_registry = std::make_unique<peer::Registry>(self.principal);
  HANDLE retained = nullptr;
  constexpr DWORD rights = PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_DUP_HANDLE | SYNCHRONIZE;
  Require(DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &retained, rights, FALSE, 0),
      "retain actual launcher process");
  Require(g_peer_registry->Enroll(peer::OwnedHandle(retained), self.pid, self.birth, peer::Role::kLauncher, 2000, {}, nullptr),
      "enroll actual launcher through production authority validation");
  auto source_identity = g_peer_registry->FindGeneration(self.pid, self.birth, peer::Role::kLauncher);
  Require(!!source_identity, "retain authenticated launcher lease");
  const FixtureHandle job(CreateJobObjectW(nullptr, nullptr));
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  Require(job && SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)),
      "own stdio receiver lifetime");
  SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
  HANDLE request_in = nullptr, request_out = nullptr, result_in = nullptr, result_out = nullptr;
  Require(CreatePipe(&request_in, &request_out, &inherit, 0) && CreatePipe(&result_in, &result_out, &inherit, 0),
      "create closed stdio fixture control channels");
  FixtureHandle incoming(request_in), requests(request_out), results(result_in), outgoing(result_out);
  Require(SetHandleInformation(requests.get(), HANDLE_FLAG_INHERIT, 0) &&
      SetHandleInformation(results.get(), HANDLE_FLAG_INHERIT, 0), "keep parent channels private");
  SIZE_T bytes = 0;
  InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes);
  std::vector<BYTE> attributes(bytes);
  STARTUPINFOEXW startup{}; startup.StartupInfo.cb = sizeof(startup);
  startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
  HANDLE handles[]{incoming.get(), outgoing.get()}, owned_job = job.get();
  Require(InitializeProcThreadAttributeList(startup.lpAttributeList, 2, 0, &bytes) &&
      UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr) &&
      UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &owned_job, sizeof(owned_job), nullptr, nullptr),
      "bind receiver job and exact inherited control handles");
  wchar_t image[32768]{};
  const DWORD length = GetModuleFileNameW(nullptr, image, 32768);
  Require(length && length < 32768, "locate real stdio receiver image");
  auto command = std::wstring(L"\"") + image + L"\" --launcher-stdio-child " +
      std::to_wstring(reinterpret_cast<uintptr_t>(incoming.get())) + L" " + std::to_wstring(reinterpret_cast<uintptr_t>(outgoing.get()));
  PROCESS_INFORMATION created{};
  const BOOL started = CreateProcessW(image, command.data(), nullptr, nullptr, TRUE,
      CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &created);
  DeleteProcThreadAttributeList(startup.lpAttributeList);
  Require(started, "create actual system-server stdio receiver");
  FixtureHandle child(created.hProcess), thread(created.hThread);
  incoming.reset(); outgoing.reset();
  gesher::process_identity::Process receiver;
  Require(gesher::process_identity::ReadLiveProcess(child.get(), &receiver) &&
      DuplicateHandle(GetCurrentProcess(), child.get(), GetCurrentProcess(), &retained, rights, FALSE, 0),
      "pin actual receiver generation");
  Require(g_peer_registry->Enroll(peer::OwnedHandle(retained), receiver.pid, receiver.birth,
      peer::Role::kSystemServer, 1000, {}, nullptr), "enroll actual receiver with original system-server rules");
  Proc source, target;
  source.pid = self.pid; source.uid = 2000; source.identity = source_identity;
  target.pid = receiver.pid; target.uid = 1000;
  target.identity = g_peer_registry->FindGeneration(receiver.pid, receiver.birth, peer::Role::kSystemServer);
  wchar_t temporary[32768]{};
  Require(GetTempPathW(32768, temporary) != 0, "locate disposable output file");
  const auto path = std::wstring(temporary) + L"gesher-launcher-stdio-" + std::to_wstring(self.pid) + L".log";
  FixtureHandle log(CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr));
  FixtureHandle nul(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
  Require(log.get() != INVALID_HANDLE_VALUE && nul.get() != INVALID_HANDLE_VALUE, "open actual write-only output and NUL input");
  std::array<FixtureHandle, 3> metadata;
  TransactionData transaction;
  for (size_t i = 0; i < 3; ++i) {
    metadata[i].reset(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(gesher::OfdShared), nullptr));
    auto* mapped = static_cast<gesher::OfdShared*>(MapViewOfFile(metadata[i].get(), FILE_MAP_WRITE, 0, 0, sizeof(gesher::OfdShared)));
    Require(mapped != nullptr, "create exact stdio OFD capability");
    std::memset(mapped, 0, sizeof(*mapped)); mapped->magic = gesher::ofd_transfer::kMagic;
    mapped->version = gesher::ofd_transfer::kVersion;
    UnmapViewOfFile(mapped);
    const uint64_t offset = transaction.data.size();
    flat_binder_object object{}; object.hdr.type = BINDER_TYPE_FD;
    object.binder = reinterpret_cast<uintptr_t>(i ? log.get() : nul.get());
    const auto* object_bytes = reinterpret_cast<const uint8_t*>(&object);
    transaction.data.insert(transaction.data.end(), object_bytes, object_bytes + sizeof(object));
    transaction.offsets.push_back(offset);
    transaction.descriptions.push_back({offset, reinterpret_cast<uintptr_t>(metadata[i].get()), i ? 0u : 1u, 0, 0});
  }
  auto malformed = transaction; malformed.descriptions[1].shared_handle = 0;
  Require(CaptureTransactionFiles({}, source_identity, &transaction),
      "capture all launcher stdio before managed receiver translation");
  log.reset(); nul.reset(); for (auto& mapping : metadata) mapping.reset();
  Buffer buffer; buffer.data = transaction.data; buffer.offsets = transaction.offsets; buffer.descriptions = transaction.descriptions;
  const auto translated = TranslateObjects(&source, nullptr, &target, &buffer, transaction.captured);
  std::printf("Launcher stdio: captured=%zu translated=%08x\n", transaction.captured.size(), translated);
  Require(translated == BR_OK && transaction.captured.size() == 3,
      "translate authenticated launcher FDs to actual managed system-server process");
  Require(!CaptureTransactionFiles({}, source_identity, &malformed), "authenticated launcher cannot send missing OFD metadata");
  LauncherStdio transferred;
  for (size_t i = 0; i < 3; ++i) {
    flat_binder_object object{}; std::memcpy(&object, buffer.data.data() + buffer.offsets[i], sizeof(object));
    transferred.files[i] = object.binder; transferred.shared[i] = buffer.descriptions[i].shared_handle;
  }
  Require(ResumeThread(thread.get()) == 1 && WriteExact(requests.get(), &transferred, sizeof(transferred)), "deliver translated capability values to exact receiver");
  Require(WaitForSingleObject(child.get(), kWait) == WAIT_OBJECT_0, "bounded real stdio receiver exit");
  DWORD exit = STILL_ACTIVE; uint32_t used = 0;
  Require(GetExitCodeProcess(child.get(), &exit) && !exit && ReadExact(results.get(), &used, sizeof(used)) && used == 1,
      "real receiver used write-only stdio and closed every translated handle");
  g_peer_registry->CloseAuthority(); g_peer_registry.reset();
  std::puts("Launcher stdio: actual authenticated launcher to managed server capture, write-only rights and retained ownership passed");
}

void RightsStagingContracts() {
  // Actual production ServeRights and actual NPFS/kernel objects. This isolated
  // same-process client exercises delivery ownership, not private peer admission.
  HANDLE ends[2]{};Require(CreatePipe(&ends[0],&ends[1],nullptr,0),"create staging pipe capability");
  FixtureHandle reader(ends[0]),writer(ends[1]);
  FixtureHandle shared(CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(gesher::OfdShared),nullptr));
  Require(!!shared,"create staging OFD capability");
  auto* state=static_cast<gesher::OfdShared*>(MapViewOfFile(shared.get(),FILE_MAP_WRITE,0,0,sizeof(gesher::OfdShared)));
  Require(state!=nullptr,"map staging OFD");std::memset(state,0,sizeof(*state));
  state->magic=gesher::ofd_transfer::kMagic;state->version=gesher::ofd_transfer::kVersion;
  std::snprintf(state->pipe_gate,sizeof(state->pipe_gate),"%016llx%016llx",
      static_cast<unsigned long long>(GetCurrentProcessId()),static_cast<unsigned long long>(GetTickCount64()));
  std::wstring gate_name=L"Local\\gesher-pipe-";
  for(size_t i=0;i<32;++i)gate_name+=static_cast<wchar_t>(state->pipe_gate[i]);
  Require(UnmapViewOfFile(state),"publish staging OFD");
  FixtureHandle mutex(CreateMutexW(nullptr,FALSE,gate_name.c_str()));Require(!!mutex,"create actual staging mutex");
  for(bool acknowledge:{true,false}) {
    const auto name=L"\\\\.\\pipe\\gesher-rights-staging-"+std::to_wstring(GetCurrentProcessId())+
        L"-"+std::to_wstring(GetTickCount64())+(acknowledge?L"-ack":L"-cancel");
    FixtureHandle server(CreateNamedPipeW(name.c_str(),PIPE_ACCESS_DUPLEX|FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE|PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS,1,4096,4096,0,nullptr));
    Require(server.get()!=INVALID_HANDLE_VALUE,"create isolated actual rights listener");
    std::thread worker([&]{Require(ConnectNamedPipe(server.get(),nullptr)||GetLastError()==ERROR_PIPE_CONNECTED,
        "connect actual rights listener");uint32_t version=wire::kRightsVersion;
      ServeRights(server.get(),In{reinterpret_cast<uint8_t*>(&version),reinterpret_cast<uint8_t*>(&version)+sizeof(version)});});
    FixtureHandle client(CreateFileW(name.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,0,nullptr));
    Require(client.get()!=INVALID_HANDLE_VALUE,"connect real rights client");
    // Hello: status (i32), hidden-name prefix length (u32), that many prefix bytes.
    std::vector<uint8_t> bytes;int32_t status=-1;uint32_t prefix=0;
    Require(ReadMessage(client.get(),&bytes)&&bytes.size()>=sizeof(status)+sizeof(prefix),"read rights hello");
    std::memcpy(&status,bytes.data(),sizeof(status));std::memcpy(&prefix,bytes.data()+sizeof(status),sizeof(prefix));
    Require(prefix==bytes.size()-sizeof(status)-sizeof(prefix),"rights hello carries exactly its hidden-name prefix");
    Require(status==0,"admit real same-process rights witness");
    WireReply deposit;deposit.Put<uint32_t>(wire::kRightsDeposit);
    for(uint64_t value:{uint64_t{0},uint64_t{0},uint64_t{0},uint64_t{65536},uint64_t{0}})deposit.Put(value);
    deposit.Put<uint32_t>(1);deposit.Put<uint64_t>(reinterpret_cast<uintptr_t>(reader.get()));deposit.Put<uint64_t>(0);
    deposit.Put<uint64_t>(reinterpret_cast<uintptr_t>(shared.get()));deposit.Put<uint32_t>(0);
    deposit.Put<uint64_t>(reinterpret_cast<uintptr_t>(mutex.get()));
    Require(WriteMessage(client.get(),deposit)&&ReadMessage(client.get(),&bytes),"deposit actual pipe/OFD/mutex");
    In deposited{bytes.data(),bytes.data()+bytes.size()};uint64_t token[2]{};
    Require(deposited.Get(&status)&&status==0&&deposited.Get(&token[0])&&deposited.Get(&token[1]),"receive deposited rights token");
    WireReply claim;claim.Put<uint32_t>(wire::kRightsClaim);claim.Put(token[0]);claim.Put(token[1]);claim.Put<uint64_t>(0);
    Require(WriteMessage(client.get(),claim)&&ReadMessage(client.get(),&bytes),"claim actual staged capabilities");
    In delivered{bytes.data(),bytes.data()+bytes.size()};uint32_t count=0,kind=1;uint64_t staging[3]{},metadata=1,delivery=0;
    Require(delivered.Get(&status)&&status==0&&delivered.Get(&delivery)&&delivery!=0&&delivered.Get(&count)&&count==1&&
        delivered.Get(&staging[0])&&delivered.Get(&metadata)&&!metadata&&delivered.Get(&staging[1])&&
        delivered.Get(&kind)&&!kind&&delivered.Get(&staging[2])&&delivered.p==delivered.end,"receive three real staging handles");
    std::array<FixtureHandle,3> captured;
    if(acknowledge){
      for(size_t i=0;i<captured.size();++i){HANDLE own=nullptr;
        Require(DuplicateHandle(GetCurrentProcess(),reinterpret_cast<HANDLE>(static_cast<uintptr_t>(staging[i])),
            GetCurrentProcess(),&own,0,FALSE,DUPLICATE_SAME_ACCESS),"capture separate receiver-owned capability");captured[i].reset(own);}
      WireReply finish;finish.Put<uint32_t>(wire::kRightsFinish);finish.Put<uint64_t>(delivery);
      Require(WriteMessage(client.get(),finish)&&ReadMessage(client.get(),&bytes)&&bytes.size()==sizeof(int32_t),"ack captured rights");
      std::memcpy(&status,bytes.data(),sizeof(status));Require(status==0,"finish closes broker staging");
    }
    client.reset();worker.join();
    for(uint64_t value:staging){DWORD flags=0;
      Require(value&&!GetHandleInformation(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value)),&flags)&&
          GetLastError()==ERROR_INVALID_HANDLE,"ACK/disconnect closes every broker-owned staging handle");}
    if(acknowledge){DWORD done=0;char value=0;
      Require(gesher::binder::ValidProtectedFile(captured[0].get(),captured[1].get(),0,captured[2].get()),
          "ACK preserves independently captured real file/OFD/mutex");
      Require(WriteFile(writer.get(),"A",1,&done,nullptr)&&done==1&&ReadFile(captured[0].get(),&value,1,&done,nullptr)&&
          done==1&&value=='A',"receiver-owned pipe remains usable after staging teardown");}
    Require(g_rights_groups.empty()&&!g_rights_in_flight&&g_rights_sender_in_flight.empty(),"staged delivery leaves no queued rights or quota");
  }
  std::puts("Rights staging: actual NPFS delivery, captured file/OFD/mutex, ACK and cancellation teardown passed");
}

void LocalRightsContracts() {
  using gesher::loopback_relay::LocalRights;
  using gesher::loopback_relay::SocketIdentity;
  WSADATA startup{};
  Require(WSAStartup(MAKEWORD(2, 2), &startup) == 0, "initialize actual socket identity controls");
  auto endpoint = [] {
    SOCKET socket = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    Require(socket != INVALID_SOCKET, "create real unbound guest placeholder");
    return reinterpret_cast<HANDLE>(socket);
  };
  auto duplicate = [](HANDLE handle) {
    HANDLE copy = nullptr;
    Require(DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS),
        "duplicate exact carrier kernel object");
    return copy;
  };
  auto first = std::make_shared<SocketIdentity>(endpoint());
  auto second = std::make_shared<SocketIdentity>(endpoint());
  Require(gesher::loopback_relay::SocketHandleCount(first->object) == 1, "real placeholder has one identity pin");
  bool sender_live = true, receiver_live = true;
  constexpr DWORD sender = 101, receiver = 202;
  auto source = LocalRightsForCaller(sender, [&] { return sender_live; });
  auto target = LocalRightsForCaller(receiver, [&] { return receiver_live; });
  auto outsider = LocalRightsForCaller(303, [] { return true; });
  auto group = std::make_shared<RightsGroup>();
  group->token[0] = 31; group->token[1] = 47; group->sender = 1; group->sender_pid = sender;
  group->sender_live = [&] { return sender_live; }; group->managed = true;
  group->entries.push_back({duplicate(second->object), 0, nullptr, 2, {}, second});
  g_rights_groups[{31,47}] = group; g_rights_in_flight = 1; g_rights_sender_in_flight[1] = 1;
  LocalRights token{{31,47},1,0};
  Require(!outsider.enqueue(token, first), "another authenticated sender cannot bind a stolen group token");
  auto wrong_count = token; ++wrong_count.count;
  Require(!source.enqueue(wrong_count, first), "carrier binding verifies exact descriptor count");
  Require(source.enqueue(token, first) && !source.enqueue(token, second), "only one carrier can bind a group");
  Require(!target.receive(token, second, true), "another held endpoint cannot reserve rights");
  Require(target.receive(token, first, true) && target.receive(token, first, true), "concurrent peeks reserve independent permits");
  Require(group->peek_readers.at(receiver).count == 2, "peek permits are counted instead of overwritten");
  Require(!AuthorizeLocalRightsClaim(*group, receiver, second->object, true) && group->peek_readers.at(receiver).count == 2,
      "forged carrier proof does not consume a valid peek permit");
  Require(!AuthorizeLocalRightsClaim(*group, 303, first->object, true), "carrier possession alone does not grant another reader's reservation");
  receiver_live = false;
  auto replacement = LocalRightsForCaller(receiver, [] { return true; });
  Require(replacement.receive(token, first, true) && group->peek_readers.at(receiver).count == 1,
      "recycled PID never inherits the exited process's earlier peek permits");
  Require(AuthorizeLocalRightsClaim(*group, receiver, first->object, true), "replacement reader claims only its own new permit");
  receiver_live = true;
  Require(target.receive(token, first, true) && target.receive(token, first, true), "reserve fresh concurrent peeks for retained live reader");
  Require(target.receive(token, first, false), "authenticated receiver reserves normal delivery");
  Require(!AuthorizeLocalRightsClaim(*group, receiver, nullptr, false), "token-only delivery is denied");
  Require(AuthorizeLocalRightsClaim(*group, receiver, first->object, false), "exact endpoint and retained receiver permit actual claim");
  group->delivered = true;
  Require(!AuthorizeLocalRightsClaim(*group, receiver, first->object, false), "normal delivery cannot repeat");
  Require(AuthorizeLocalRightsClaim(*group, receiver, first->object, true) &&
          AuthorizeLocalRightsClaim(*group, receiver, first->object, true) &&
          !AuthorizeLocalRightsClaim(*group, receiver, first->object, true),
      "both earlier concurrent peeks remain claimable after normal receive exactly once");
  CollectLocalRightsLocked();
  Require(g_rights_groups.empty() && g_rights_in_flight == 0, "completed delivery releases all broker descriptor pins");

  // A closed cycle has only the single identity pins and in-flight entries.
  // An active authenticated lane is a real root until its close acknowledgement.
  auto cycle = [&](uint64_t key, auto carrier, auto carried) {
    auto value = std::make_shared<RightsGroup>(); value->token[0] = key; value->sender = key;
    value->carrier = carrier; value->managed = true;
    value->entries.push_back({duplicate(carried->object),0,nullptr,2,{},carried});
    g_rights_groups[{key,0}] = value; ++g_rights_in_flight; g_rights_sender_in_flight[key] = 1;
  };
  cycle(51, first, second); cycle(52, second, first);
  first->lanes.store(1);
  CollectLocalRightsLocked();
  Require(g_rights_groups.size() == 2, "active authenticated lane keeps reachable rights cycle alive");
  first->lanes.store(0);
  CollectLocalRightsLocked();
  Require(g_rights_groups.empty() && g_rights_in_flight == 0 && g_rights_sender_in_flight.empty(),
      "last external close collects socket descriptor cycles without host lock lookup");
  first.reset(); second.reset(); group.reset(); WSACleanup();
  std::puts("Local rights: actual carrier proof, concurrent peeks, active-lane roots and cycle collection passed");
}
void NetworkRegistryContracts() {
  std::array<uint8_t, 16> owner{}, other{}; owner[0] = 1; other[0] = 2;
  gesher::loopback_relay::Endpoint endpoint; endpoint.family = 4;
  endpoint.address[0] = 127; endpoint.address[3] = 2; endpoint.port = 45678;
  bool first_live = true, second_live = true;
  const auto first = [&] { return first_live; };
  const auto second = [&] { return second_live; };
  ObserveNetworkBinding(owner, 1, first, endpoint, true, true, false);
  Require(OwnNetworkEndpoint(owner, endpoint, true, false), "actual owned TCP source admits inbound peer identity");
  Require(!OwnNetworkEndpoint(owner, endpoint, true, true), "TCP source bind never enrolls a destination listener");
  Require(!OwnNetworkEndpoint(owner, endpoint, false, false), "owned TCP endpoint never authorizes native PC UDP service on same port");
  ObserveNetworkBinding(owner, 1, first, endpoint, true, true, true);
  Require(OwnNetworkEndpoint(owner, endpoint, true, true), "actual TCP listener enrolls outbound own-app destination");
  Require(!OwnNetworkEndpoint(other, endpoint, true, true), "another installation cannot borrow owned listener");
  first_live = false;
  Require(!OwnNetworkEndpoint(owner, endpoint, true, true), "retired installation epoch immediately removes own-host authority");
  ObserveNetworkBinding(owner, 2, second, endpoint, true, false, true);
  ObserveNetworkBinding(owner, 1, first, endpoint, false, true, true);
  ObserveNetworkBinding(owner, 1, first, endpoint, false, true, false);
  Require(OwnNetworkEndpoint(owner, endpoint, false, true) && !OwnNetworkEndpoint(owner, endpoint, true, true),
      "old TCP epoch teardown cannot retire replacement UDP endpoint or grant cross-protocol access");
  gesher::network_policy::Grants grants{true, false, false};
  Require(!gesher::network_policy::Allow(grants, endpoint), "INTERNET alone does not exempt host-loopback services");
  Require(gesher::network_policy::Allow(grants, endpoint, false, true), "exact own-app endpoint is admitted without broad host access");
  grants.internet = false;
  Require(!gesher::network_policy::Allow(grants, endpoint, false, true), "own endpoint does not grant missing INTERNET authority");
  grants.internet = grants.host_loopback = true;
  Require(gesher::network_policy::Allow(grants, endpoint), "explicit host consent admits real PC loopback service");
  second_live = false;
  Require(!OwnNetworkEndpoint(owner, endpoint, false, true), "replacement epoch retirement removes current endpoint");
  ObserveNetworkBinding(owner, 2, second, endpoint, false, false, true);
  std::puts("Protected network registry: protocol, listener/source, installation and epoch boundaries passed");
}
void NativeResolutionContracts() {
  namespace dns = gesher::name_resolution;
  dns::Request request{}; request.kind = dns::Kind::kForward;
  request.node_present = request.service_present = request.hints_present = 1;
  request.flags = AI_NUMERICHOST | AI_NUMERICSERV; request.family = AF_INET;
  request.type = SOCK_STREAM; request.protocol = IPPROTO_TCP;
  std::strcpy(request.node.data(), "127.0.0.2"); std::strcpy(request.service.data(), "443");
  auto reply = std::make_unique<dns::Reply>();
  dns::Execute(request, reply.get(), false);
  Require(!reply->error && reply->count == 1 && reply->entries[0].family == AF_INET &&
      reply->entries[0].type == SOCK_STREAM && reply->entries[0].protocol == IPPROTO_TCP,
      "native resolver preserves actual requested family/type/protocol");
  const auto address = reinterpret_cast<const sockaddr_in&>(reply->entries[0].address);
  Require(address.sin_family == AF_INET && ntohs(address.sin_port) == 443 && ntohl(address.sin_addr.s_addr) == 0x7f000002,
      "native numeric resolver returns exact real address and service");
  dns::Request reverse{}; reverse.kind = dns::Kind::kReverse;
  reverse.node_present = reverse.service_present = 1; reverse.flags = NI_NUMERICHOST | NI_NUMERICSERV;
  reverse.address_size = sizeof(address); std::memcpy(&reverse.address, &address, sizeof(address));
  dns::Execute(reverse, reply.get(), false);
  Require(!reply->error && std::string_view(reply->host.data()) == "127.0.0.2" && std::string_view(reply->service.data()) == "443",
      "native reverse numeric lookup preserves actual host and service");
  Require(dns::PtrName(&address.sin_addr, AF_INET) == L"2.0.0.127.in-addr.arpa",
      "restricted reverse DNS uses exact requested address in PTR namespace");
  request.node.back() = 'x';
  Require(!dns::Valid(request), "resolver rejects hidden trailing name bytes");
  request.node.back() = 0; request.type = 999;
  Require(!dns::Valid(request), "resolver rejects arbitrary native socket kinds");
  std::vector<std::shared_ptr<ResolverPermit>> permits;
  std::array<uint8_t, 16> owner{}; owner[0] = 73;
  for (unsigned i = 0; i < 8; ++i) {
    auto permit = std::make_shared<ResolverPermit>(owner);
    Require(permit->acquired, "bounded per-owner resolver worker permit"); permits.push_back(std::move(permit));
  }
  Require(!ResolverPermit(owner).acquired, "one owner cannot retain unbounded timed-out native DNS workers");
  permits.clear();
  { ResolverPermit permit(owner); Require(permit.acquired, "a retired worker returns capacity to its owner"); }
  Require(g_resolver_workers == 0, "actual worker retirement returns its permit");
  std::puts("Native resolver: actual numeric forward/reverse values, closed metadata and bounded owner work passed");
}

struct Ticket {
  uint64_t key = 0;
  uint32_t id = 0;
};

FixtureHandle Connect(const wchar_t* name) {
  const ULONGLONG deadline = GetTickCount64() + kWait;
  do {
    HANDLE pipe = CreateFileW(name, wire::kPipeClientAccess, 0, nullptr, OPEN_EXISTING,
        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe != INVALID_HANDLE_VALUE) return FixtureHandle(pipe);
    if (GetLastError() != ERROR_PIPE_BUSY && GetLastError() != ERROR_FILE_NOT_FOUND) break;
    Sleep(10);
  } while (GetTickCount64() < deadline);
  Require(false, "connect to isolated protected listener");
  return {};
}

bool ReadStatus(HANDLE pipe, int32_t* status) {
  std::vector<uint8_t> reply;
  if (!ReadMessage(pipe, &reply) || reply.size() < sizeof(*status)) return false;
  std::memcpy(status, reply.data(), sizeof(*status));
  return true;
}

void ProcHello(HANDLE pipe, uint32_t pid, uint32_t uid) {
  WireReply hello;
  hello.Put<uint32_t>(wire::kHelloProc);
  hello.Put<uint32_t>(wire::kMagic);
  hello.Put<uint32_t>(wire::kVersion);
  hello.Put<uint32_t>(pid);
  hello.Put<uint32_t>(uid);
  Require(WriteMessage(pipe, hello), "send process hello");
}

void ThreadHello(HANDLE pipe, const Ticket& ticket) {
  WireReply hello;
  hello.Put<uint32_t>(wire::kHelloThread);
  hello.Put<uint32_t>(wire::kMagic);
  hello.Put<uint32_t>(wire::kVersion);
  hello.Put<uint32_t>(ticket.id);
  hello.Put<uint64_t>(ticket.key);
  hello.Put<uint32_t>(GetCurrentThreadId());
  Require(WriteMessage(pipe, hello), "send thread hello");
}

Ticket OpenProcessTicket(HANDLE pipe) {
  ProcHello(pipe, GetCurrentProcessId(), kUid);
  std::vector<uint8_t> reply;
  Require(ReadMessage(pipe, &reply), "open Binder on registered process");
  In reader{reply.data(), reply.data() + reply.size()};
  int32_t result = 0;
  Ticket ticket;
  Require(reader.Get(&result) && result == 0 && reader.Get(&ticket.id) &&
      reader.Get(&ticket.key) && reader.p == reader.end, "receive exact registered process reply");
  return ticket;
}

int32_t Ioctl(HANDLE pipe, uint32_t request) {
  WireReply message;
  message.Put<uint32_t>(wire::kIoctl);
  message.Put<uint32_t>(request);
  if (request == BINDER_SET_MAX_THREADS) message.Put<uint32_t>(4);
  if (request == BINDER_SET_CONTEXT_MGR_EXT) message.Put(flat_binder_object{});
  Require(WriteMessage(pipe, message), "send thread ioctl");
  int32_t result = 0;
  Require(ReadStatus(pipe, &result), "receive thread ioctl result");
  return result;
}

void LocalPairClient(const wchar_t *name, int mode, HANDLE diagnostic) {
  namespace relay = gesher::loopback_relay;
  const auto observe = [&](const char *stage, int32_t detail) {
    struct Record {
      char stage[96];
      int32_t detail;
      DWORD error;
    } record{};
    std::snprintf(record.stage, sizeof(record.stage), "%s", stage);
    record.detail = detail;
    record.error = GetLastError();
    if (diagnostic)
      WriteExact(diagnostic, &record, sizeof(record));
  };
  const auto check = [&](bool value, const char *stage) {
    observe(stage, value ? 0 : -1);
    Require(value, stage);
  };
  WSADATA data{};
  check(WSAStartup(MAKEWORD(2, 2), &data) == 0,
        "start actual local-pair caller");
  SOCKET left = WSASocketW(AF_INET, SOCK_STREAM, 0, nullptr, 0,
                           WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
  SOCKET right = WSASocketW(AF_INET, SOCK_STREAM, 0, nullptr, 0,
                            WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
  check(left != INVALID_SOCKET && right != INVALID_SOCKET,
        "create real seqpacket placeholders");
  auto pipe = Connect(name);
  WireReply message;
  message.Put<uint32_t>(wire::kCreateLocalPair);
  message.Put<uint32_t>(wire::kMagic);
  message.Put<uint32_t>(wire::kVersion);
  message.Put<uint32_t>(3);
  message.Put<uint64_t>(left);
  message.Put<uint64_t>(right);
  check(WriteMessage(pipe.get(), message),
        "send actual authenticated local-pair opcode");
  // The real caller can be descheduled after writing. Delay only this fixture.
  Sleep(50);
  if (mode != 1) {
    int32_t status = -1;
    const bool read = ReadStatus(pipe.get(), &status);
    observe("opcode35-status",
            read ? status : -static_cast<int32_t>(GetLastError()));
    check(read && status == 0,
          "delayed client receives actual local-pair creation status");
    if (mode == 0) {
      WireReply captured;
      captured.Put<uint32_t>(1);
      check(WriteMessage(pipe.get(), captured),
            "acknowledge complete local-pair status");
    }
  }
  if (mode == 2) {
    const ULONGLONG began = GetTickCount64(), deadline = began + 5500;
    DWORD available = 0;
    bool connected = true;
    while ((connected = PeekNamedPipe(pipe.get(), nullptr, 0, nullptr, &available, nullptr) != FALSE) &&
           GetTickCount64() < deadline) Sleep(1);
    const DWORD pipe_error = GetLastError();
    check(!connected && GetTickCount64() < deadline &&
              (pipe_error == ERROR_BROKEN_PIPE || pipe_error == ERROR_PIPE_NOT_CONNECTED),
          "unacknowledged live client is retired within bounded deadline");
  }
  pipe.reset();
  if (mode == 0) {
    const std::wstring endpoint(name);
    const auto attach = [&](SOCKET socket) {
      relay::Request request;
      relay::SetLocalObject(&request, socket);
      auto client = relay::DatagramClient::Start(
          request,
          [endpoint, observe](const auto &operation) {
            auto lane = Connect(endpoint.c_str());
            DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
            const bool prepared =
                SetNamedPipeHandleState(lane.get(), &mode, nullptr, nullptr) !=
                FALSE;
            observe("attach-pipe-prepare",
                    prepared ? 0 : static_cast<int32_t>(GetLastError()));
            WireReply begin;
            begin.Put<uint32_t>(wire::kLoopbackConnect);
            begin.Put<uint32_t>(wire::kMagic);
            begin.Put<uint32_t>(wire::kVersion);
            begin.Put(operation);
            Require(WriteMessage(lane.get(), begin),
                    "send actual authenticated local attach opcode");
            return lane.release();
          },
          [] {}, nullptr);
      const int ready = client ? client->Ready() : WSAENOBUFS;
      observe("attach-ready", ready);
      check(client && ready == 0, "actual protected local relay attaches");
      check(client->State().local_kind == 3 &&
                client->State().peer_pid ==
                    static_cast<int32_t>(GetCurrentProcessId()),
            "actual seqpacket attachment preserves creator identity");
      return client;
    };
    auto sender = attach(left), receiver = attach(right);
    constexpr char payload[] = "actual-opcode35-seqpacket";
    size_t sent = 0;
    check(sender->SendLocal(
              {reinterpret_cast<const std::byte *>(payload), sizeof(payload)},
              nullptr, &sent) == 0 &&
              sent == sizeof(payload),
          "actual seqpacket sends original payload");
    std::array<std::byte, 64> received{};
    relay::DatagramPacket packet;
    size_t copied = 0, complete = 0;
    check(receiver->Recv(received, &packet, &copied, &complete, false) == 0 &&
              copied == sizeof(payload) && complete == sizeof(payload) &&
              packet.boundary &&
              !std::memcmp(received.data(), payload, sizeof(payload)),
          "actual seqpacket receives complete original record");
    closesocket(left);
    left = INVALID_SOCKET;
    sender->CommitClose();
    sender->Close();
    closesocket(right);
    right = INVALID_SOCKET;
    receiver->CommitClose();
    receiver->Close();
  }
  if (left != INVALID_SOCKET)
    closesocket(left);
  if (right != INVALID_SOCKET)
    closesocket(right);
  WSACleanup();
}

void RegisteredClient(const wchar_t *name, HANDLE ticket_pipe, HANDLE resume) {
  int32_t result = 0;
  const DWORD pid = GetCurrentProcessId();
  {
    const auto pipe = Connect(name);
    ProcHello(pipe.get(), pid, kUid + 1);
    Require(!ReadStatus(pipe.get(), &result), "reject forged Android UID");
  }
  {
    const auto pipe = Connect(name);
    ProcHello(pipe.get(), pid ^ 0x80000000u, kUid);
    Require(!ReadStatus(pipe.get(), &result), "reject forged PID on genuine connection");
  }
  {
    const auto pipe = Connect(name);
    const uint32_t oversize = 64*1024+1;
    Require(WriteExact(pipe.get(), &oversize, sizeof(oversize)), "send oversized hello header");
    Require(!ReadStatus(pipe.get(), &result), "close before reading oversized hello body");
  }
  {
    const auto pipe = Connect(name);
    WireReply message;
    message.Put<uint32_t>(wire::kHelloRights);
    message.Put<uint32_t>(wire::kMagic);
    message.Put<uint32_t>(wire::kRightsVersion);
    Require(WriteMessage(pipe.get(), message), "request authenticated rights from protected pipe");
    Require(ReadStatus(pipe.get(), &result) && result == 0,
            "live selected peer opens the managed descriptor transport");
    // Managed SCM_RIGHTS is supported. Its legacy TCP queue addressing must
    // still be unavailable to a protected peer; that caller uses retained
    // authenticated AF_UNIX carrier capabilities instead.
    const FixtureHandle fence(CreateEventW(nullptr, TRUE, TRUE, nullptr));
    Require(fence != nullptr, "create actual completed fence offer");
    WireReply deposit;
    deposit.Put<uint32_t>(wire::kRightsDeposit);
    deposit.Put<uint64_t>(1);  // legacy stream queue, never a managed carrier
    deposit.Put<uint64_t>(0);
    deposit.Put<uint64_t>(1);
    deposit.Put<uint64_t>(100);
    deposit.Put<uint64_t>(0);
    deposit.Put<uint32_t>(1);
    deposit.Put<uint64_t>(reinterpret_cast<uintptr_t>(fence.get()));
    deposit.Put<uint64_t>(wire::kCompletedNativeFenceMetadata);
    deposit.Put<uint64_t>(0);
    deposit.Put<uint32_t>(wire::kNativeFenceFileDescription);
    deposit.Put<uint64_t>(0);
    Require(WriteMessage(pipe.get(), deposit), "attempt legacy queue addressing on managed rights transport");
    std::vector<uint8_t> response;
    Require(ReadMessage(pipe.get(), &response), "receive protected legacy queue denial");
    In reply{response.data(), response.data() + response.size()};
    uint64_t first = 1, second = 1;
    Require(reply.Get(&result) && result == -EOPNOTSUPP && reply.Get(&first) && reply.Get(&second)
            && first == 0 && second == 0 && reply.p == reply.end,
            "protected peer cannot publish a legacy queue or receive capability tokens");
  }
  {
    const auto pipe = Connect(name);
    const FixtureHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    Require(event != nullptr, "create publication impersonation fixture");
    WireReply message;
    message.Put<uint32_t>(wire::kPublishApplicationSharedMemory);
    message.Put<uint32_t>(wire::kMagic);
    message.Put<uint32_t>(wire::kVersion);
    message.Put<uint64_t>(reinterpret_cast<uintptr_t>(event.get()));
    message.Put<uint64_t>(4096);
    Require(WriteMessage(pipe.get(), message), "request producer-only memory publication");
    Require(ReadStatus(pipe.get(), &result) && result == ERROR_ACCESS_DENIED,
            "system UID without producer role cannot publish a resource");
  }

  const auto process = Connect(name);
  const Ticket ticket = OpenProcessTicket(process.get());
  const auto thread = Connect(name);
  ThreadHello(thread.get(), ticket);
  Require(ReadStatus(thread.get(), &result) && result == 0, "join thread of exact process");
  Require(Ioctl(thread.get(), BINDER_SET_MAX_THREADS) == 0,
          "ordinary Binder ioctl works for selected peer");
  Require(Ioctl(thread.get(), BINDER_SET_CONTEXT_MGR) == -EPERM &&
      Ioctl(thread.get(), BINDER_SET_CONTEXT_MGR_EXT) == -EPERM,
      "trusted UID without an explicit authority role cannot become context manager");
  WireReply polling;
  polling.Put<uint32_t>(wire::kWriteRead);
  polling.Put<uint64_t>(4096);
  polling.Put<uint32_t>(0);  // first read
  polling.Put<uint32_t>(0);  // blocking
  Require(WriteMessage(thread.get(), polling), "start a blocking Binder read");
  Require(WriteExact(ticket_pipe, &ticket, sizeof(ticket)), "show ticket to fixture parent");
  CloseHandle(ticket_pipe);
  Require(WaitForSingleObject(resume, kWait) == WAIT_OBJECT_0, "wait for authority revocation");
  CloseHandle(resume);
  Require(ReadStatus(thread.get(), &result) && result == -EBADF,
          "revocation wakes an existing blocked Binder read");
  Require(Ioctl(thread.get(), BINDER_SET_MAX_THREADS) == -EBADF,
          "revoked peer cannot use existing thread");
  const auto reopened = Connect(name);
  Require(!ReadStatus(reopened.get(), &result), "reject revoked live process before reading hello");
}

void ContextManager(const wchar_t* name) {
  const auto process = Connect(name);
  const Ticket ticket = OpenProcessTicket(process.get());
  const auto thread = Connect(name);
  ThreadHello(thread.get(), ticket);
  int32_t status = 0;
  Require(ReadStatus(thread.get(), &status) && status == 0, "join context manager thread");
  Require(Ioctl(thread.get(), BINDER_SET_CONTEXT_MGR_EXT) == 0,
          "explicit authority role can become context manager at the same Android UID");
  Require(Ioctl(thread.get(), BINDER_SET_CONTEXT_MGR) == -EBUSY,
          "only one context manager can be active");
}

void SameUidSibling(const wchar_t* name, const Ticket& found) {
  const auto pipe = Connect(name);
  ThreadHello(pipe.get(), found);
  int32_t status = 0;
  Require(!ReadStatus(pipe.get(), &status) || status == -ESRCH,
          "different retained process cannot reuse another proc's correct id and key");
}

struct UserPolicy {
  alignas(TOKEN_USER) BYTE data[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  SECURITY_ATTRIBUTES security{sizeof(security), nullptr, FALSE};
  UserPolicy() {
    HANDLE raw = nullptr;
    Require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw), "open fixture user");
    const FixtureHandle owner(raw);
    DWORD bytes = 0;
    Require(GetTokenInformation(raw, TokenUser, data, sizeof(data), &bytes), "read fixture owner SID");
    wchar_t* name = nullptr;
    Require(ConvertSidToStringSidW(Sid(), &name), "format owner SID");
    std::wstring policy = std::wstring(L"O:") + name + L"D:P(A;;0x001fffff;;;" + name + L")";
    LocalFree(name);
    Require(ConvertStringSecurityDescriptorToSecurityDescriptorW(policy.c_str(), SDDL_REVISION_1,
        &security.lpSecurityDescriptor, nullptr), "build fixture owner-only descriptor");
  }
  ~UserPolicy() { LocalFree(security.lpSecurityDescriptor); }
  PSID Sid() const { return reinterpret_cast<const TOKEN_USER*>(data)->User.Sid; }
};

bool ObserveSealedRegistration(HANDLE job, UserPolicy& owner, PSID fixture_sid,
                               bool* opened_by_pid, bool* cleaned) {
  struct SuspendedProcess {
    PROCESS_INFORMATION child{};
    bool Close() {
      if (!child.hProcess) return true;
      if (WaitForSingleObject(child.hProcess, 0) != WAIT_OBJECT_0)
        TerminateProcess(child.hProcess, 0);
      const bool exited = WaitForSingleObject(child.hProcess, kWait) == WAIT_OBJECT_0;
      const bool thread_closed = CloseHandle(child.hThread) != FALSE;
      const bool process_closed = CloseHandle(child.hProcess) != FALSE;
      child = {};
      return exited && thread_closed && process_closed;
    }
    ~SuspendedProcess() { Close(); }
  } caller, target;
  const auto observe = [&]() -> bool {
  wchar_t windows[MAX_PATH]{};
  const UINT length = GetSystemDirectoryW(windows, MAX_PATH);
  if (!length || length >= MAX_PATH) return false;
  const std::wstring image = std::wstring(windows) + L"\\cmd.exe";
  SECURITY_CAPABILITIES capabilities{fixture_sid, nullptr, 0, 0};
  const auto create = [&](SECURITY_ATTRIBUTES* security, bool lowbox, PROCESS_INFORMATION* child) {
    const DWORD attributes = lowbox ? 2 : 1;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, attributes, 0, &size);
    std::vector<std::byte> storage(size);
    STARTUPINFOEXW setup{};
    setup.StartupInfo.cb = sizeof(setup);
    setup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(setup.lpAttributeList, attributes, 0, &size)) return false;
    // Both never-resumed children belong to the existing kill-on-close test
    // job at creation, including early-return and abnormal parent-exit paths.
    const bool created = UpdateProcThreadAttribute(setup.lpAttributeList, 0,
        PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof(job), nullptr, nullptr) &&
        (!lowbox || UpdateProcThreadAttribute(setup.lpAttributeList, 0,
            PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &capabilities, sizeof(capabilities), nullptr, nullptr)) &&
        CreateProcessW(image.c_str(), nullptr, security, security, FALSE,
          EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED,
          nullptr, nullptr, &setup.StartupInfo, child);
    DeleteProcThreadAttributeList(setup.lpAttributeList);
    BOOL bound = FALSE;
    return created && IsProcessInJob(child->hProcess, job, &bound) && bound;
  };
  if (!create(&owner.security, false, &target.child) || !create(nullptr, true, &caller.child)) return false;
  if (!gesher::name_resolution::RequiresBrokerForProcess(caller.child.hProcess) ||
      gesher::name_resolution::RequiresBrokerForProcess(target.child.hProcess) ||
      !gesher::name_resolution::RequiresBrokerForProcess(nullptr)) return false;
  HANDLE raw = nullptr;
  if (!OpenProcessToken(caller.child.hProcess, TOKEN_QUERY | TOKEN_DUPLICATE, &raw)) return false;
  const FixtureHandle lowbox(raw);
  DWORD is_container = 0, written = 0;
  if (!GetTokenInformation(lowbox.get(), TokenIsAppContainer, &is_container,
          sizeof(is_container), &written) || !is_container ||
      !DuplicateTokenEx(lowbox.get(), TOKEN_QUERY | TOKEN_IMPERSONATE, nullptr,
          SecurityImpersonation, TokenImpersonation, &raw)) return false;
  const FixtureHandle impersonation(raw);
  constexpr DWORD access = PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE;
  const HANDLE self = GetCurrentProcess();
  if (!DuplicateHandle(self, target.child.hProcess, self, &raw, access | READ_CONTROL, FALSE, 0)) return false;
  const FixtureHandle offered(raw);
  if (!DuplicateHandle(self, target.child.hProcess, self, &raw, access, FALSE, 0)) return false;
  const FixtureHandle no_acl_read(raw);
  DWORD session = 0;
  FILETIME birth{}, exit{}, kernel{}, user{};
  if (!ProcessIdToSessionId(target.child.dwProcessId, &session) ||
      !GetProcessTimes(target.child.hProcess, &birth, &exit, &kernel, &user)) return false;

  ProtectedPeers peers;
  ProtectedIdentity accepted, denied;
  if (!SetThreadToken(nullptr, impersonation.get())) return false;
  const FixtureHandle opened(OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, target.child.dwProcessId));
  const DWORD open_error = GetLastError();
  *opened_by_pid = opened != nullptr;
  const DWORD denied_status = peers.RegisterForFixture(no_acl_read.get(), kUid,
      PeerRole::kContextManager, owner.Sid(), &denied);
  const DWORD status = peers.RegisterForFixture(offered.get(), kUid,
      PeerRole::kContextManager, owner.Sid(), &accepted);
  if (!RevertToSelf()) std::abort();
  std::printf("Protected Binder sealed peer: native PID open=%lu ACL read absent=%lu register=%lu\n",
              opened ? ERROR_SUCCESS : open_error, denied_status, status);
  return !opened && open_error == ERROR_ACCESS_DENIED && denied_status == ERROR_ACCESS_DENIED && !denied &&
      status == ERROR_SUCCESS && accepted && accepted->pid() == target.child.dwProcessId &&
      accepted->session() == session && accepted->creation_time() ==
          ((uint64_t{birth.dwHighDateTime} << 32) | birth.dwLowDateTime);
  };
  const bool observed = observe();
  const bool target_closed = target.Close();
  const bool caller_closed = caller.Close();
  *cleaned = target_closed && caller_closed;
  std::printf("Protected Binder sealed cleanup: target=%d caller=%d\n", target_closed, caller_closed);
  return observed && *cleaned;
}

void SealedSessionRegistration(HANDLE job, UserPolicy& owner) {
  GUID random{};
  wchar_t text[39]{};
  Require(SUCCEEDED(CoCreateGuid(&random)) && StringFromGUID2(random, text, 39) == 39,
          "create a unique lowbox fixture name");
  const std::wstring name = L"Gesher.BinderFixture." + std::wstring(text + 1, 36);
  gesher::appcontainer::Sid sid;
  Require(gesher::appcontainer::EnsureProfile(name, name, &sid) == ERROR_SUCCESS,
          "create disposable lowbox profile");
  bool opened_by_pid = false, cleaned = false;
  const bool observed = ObserveSealedRegistration(job, owner, sid.value, &opened_by_pid, &cleaned);
  Require(cleaned, "both owned sealed fixture children exited and handles closed");
  Require(gesher::appcontainer::DeleteContainerProfile(name) == ERROR_SUCCESS,
          "remove disposable lowbox profile");
  Require(!opened_by_pid && observed, "bound session from sealed peer's exact limited handle");
}

FixtureHandle StartChild(HANDLE job, const std::wstring& args, UserPolicy& owner,
                         ProtectedPeers* peers = nullptr, ProtectedIdentity* peer = nullptr,
                         std::span<HANDLE> inherited = {}, PeerRole role = PeerRole::kClient,
                         bool capture_error = false) {
  wchar_t image[MAX_PATH]{};
  const DWORD size = GetModuleFileNameW(nullptr, image, MAX_PATH);
  Require(size && size < MAX_PATH, "get test executable");
  std::wstring command = std::wstring(L"\"") + image + L"\" " + args;

  FixtureHandle error, null_input, null_output;
  std::vector<HANDLE> child_handles(inherited.begin(), inherited.end());
  if (capture_error) {
    HANDLE raw_error = nullptr;
    Require(DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_ERROR_HANDLE),
        GetCurrentProcess(), &raw_error, 0, TRUE, DUPLICATE_SAME_ACCESS),
        "duplicate only the selected child's diagnostic stream");
    error.reset(raw_error);
    SECURITY_ATTRIBUTES inherit_stdio{sizeof(inherit_stdio), nullptr, TRUE};
    null_input.reset(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        &inherit_stdio, OPEN_EXISTING, 0, nullptr));
    null_output.reset(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
        &inherit_stdio, OPEN_EXISTING, 0, nullptr));
    Require(null_input.get() != INVALID_HANDLE_VALUE && null_output.get() != INVALID_HANDLE_VALUE,
        "open only the selected child's unused standard streams");
    child_handles.push_back(null_input.get());
    child_handles.push_back(null_output.get());
    child_handles.push_back(error.get());
  }
  STARTUPINFOEXW setup{};
  setup.StartupInfo.cb = child_handles.empty() ? sizeof(STARTUPINFOW) : sizeof(setup);
  if (capture_error) {
    setup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    setup.StartupInfo.hStdInput = null_input.get();
    setup.StartupInfo.hStdOutput = null_output.get();
    setup.StartupInfo.hStdError = error.get();
  }
  DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
  std::vector<std::byte> storage;
  if (!child_handles.empty()) {
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    storage.resize(bytes);
    setup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    Require(InitializeProcThreadAttributeList(setup.lpAttributeList, 1, 0, &bytes),
            "initialize explicit fixture handle inheritance");
    Require(UpdateProcThreadAttribute(setup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        child_handles.data(), child_handles.size() * sizeof(HANDLE), nullptr, nullptr), "allow fixture handles only");
    flags |= EXTENDED_STARTUPINFO_PRESENT;
  }
  PROCESS_INFORMATION child{};
  const BOOL created = CreateProcessW(image, command.data(), &owner.security, &owner.security,
      !child_handles.empty(), flags, nullptr, nullptr, &setup.StartupInfo, &child);
  if (setup.lpAttributeList) DeleteProcThreadAttributeList(setup.lpAttributeList);
  Require(created, "start actual separate client process");
  FixtureHandle process(child.hProcess), thread(child.hThread);
  Require(AssignProcessToJobObject(job, process.get()), "own fixture child lifetime");
  if (peers) {
    Require(peers->RegisterForFixture(process.get(), kUid, role, owner.Sid(), peer) == ERROR_SUCCESS,
            "register exact child object before resume");
  }
  Require(ResumeThread(thread.get()) == 1, "resume fixture child");
  return process;
}

void Finished(HANDLE child, const char* operation) {
  DWORD result = 0;
  Require(WaitForSingleObject(child, kWait) == WAIT_OBJECT_0 &&
      GetExitCodeProcess(child, &result) && result == 0, operation);
}

#include "cohost_native_network_test.h"
#include "binder_raw_dns_test.h"

void LocalPairRpcContracts() {
  namespace relay = gesher::loopback_relay;
  const FixtureHandle job(CreateJobObjectW(nullptr, nullptr));
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  Require(job && SetInformationJobObject(job.get(),
                                         JobObjectExtendedLimitInformation,
                                         &limits, sizeof(limits)),
          "bound local-pair child lifetime");
  UserPolicy owner;
  for (int mode : {0, 1, 2}) {
    ProtectedPeers peers;
    ProtectedIdentity selected;
    const std::wstring name = L"\\\\.\\pipe\\gesher-pair-RPC-" +
                              std::to_wstring(GetCurrentProcessId()) + L"-" +
                              std::to_wstring(mode);
    std::thread server([&] {
      std::vector<std::thread> workers;
      for (int i = 0; i < (mode == 0 ? 3 : 1); ++i) {
        HANDLE listener =
            CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX,
                             PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                 PIPE_REJECT_REMOTE_CLIENTS,
                             PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0, nullptr);
        Require(listener != INVALID_HANDLE_VALUE,
                "create isolated local-pair listener");
        Require(ConnectNamedPipe(listener, nullptr) ||
                    GetLastError() == ERROR_PIPE_CONNECTED,
                "accept actual local-pair peer");
        auto peer = AdmitProtected(listener, peers);
        Require(!!peer, "authenticate retained actual local-pair process");
        workers.emplace_back(ServeUsbProtectedConnection, listener,
                             std::move(peer));
      }
      for (auto &worker : workers)
        worker.join();
    });
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE incoming = nullptr, outgoing = nullptr;
    Require(CreatePipe(&incoming, &outgoing, &inherit, 0) &&
                SetHandleInformation(incoming, HANDLE_FLAG_INHERIT, 0),
            "create bounded local-pair observations");
    FixtureHandle observations(incoming), report(outgoing);
    HANDLE inherited[]{report.get()};
    auto child = StartChild(
        job.get(),
        L"--pair-rpc-client " + name + L" " + std::to_wstring(mode) + L" " +
            std::to_wstring(reinterpret_cast<uintptr_t>(report.get())),
        owner, &peers, &selected, inherited);
    report.reset();
    DWORD exit = ERROR_NOT_READY;
    Require(WaitForSingleObject(child.get(), kWait) == WAIT_OBJECT_0 &&
                GetExitCodeProcess(child.get(), &exit),
            "bounded local-pair process completion");
    struct Record {
      char stage[96];
      int32_t detail;
      DWORD error;
    } record{};
    while (ReadExact(observations.get(), &record, sizeof(record))) {
      Require(record.stage[95] == 0, "bounded local-pair observation text");
      std::printf("Local-pair actual: mode=%d stage=%s result=%ld win32=%lu\n",
                  mode, record.stage, static_cast<long>(record.detail),
                  static_cast<unsigned long>(record.error));
    }
    Require(exit == 0,
            "actual opcode35 create/attach/payload or disconnect completed");
    server.join();
    peers.Revoke(selected);
    const ULONGLONG deadline = GetTickCount64() + kWait;
    while (relay::LocalPairEndpointCountForFixture() &&
           GetTickCount64() < deadline)
      Sleep(1);
    Require(!relay::LocalPairEndpointCountForFixture(),
            "ACK/disconnect leaves no orphaned local-pair endpoints");
  }
  std::puts(
      "Local-pair RPC: authenticated opcode35 delayed reply, both relay "
      "attachments, seqpacket payload and no-ACK/disconnect retirement passed");
}

bool IsWaiting(const Ticket &ticket) {
  std::lock_guard lock(g_lock);
  const auto proc = g_procs.find(ticket.id);
  if (proc == g_procs.end() || proc->second->key != ticket.key) return false;
  for (const Thread* thread : proc->second->threads) {
    if (thread->looper & kLooperWaiting) return true;
  }
  return false;
}

void Test() {
  char executable[] = "binderd";
  char flag[] = "--gesher-protected-binder";
  char bogus[] = "invalid-locator";
  char* refused[] = {executable, flag, bogus, bogus, bogus};
  Require(protected_broker_main(5, refused) == 1,
          "invalid authenticated startup does not fall back to ordinary pipe discovery");
  const FixtureHandle job(CreateJobObjectW(nullptr, nullptr));
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  Require(job && SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
      &limits, sizeof(limits)), "bound test child lifetime");
  UserPolicy owner;
  SealedSessionRegistration(job.get(), owner);
  ProtectedPeers peers;
  ProtectedIdentity selected, sibling, manager;
  const std::wstring name = L"\\\\.\\pipe\\gesher-protected-admission-fixture-" +
      std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
  // Seven initial opens from the selected process, plus outsider, sibling,
  // manager process/thread, and the selected process after revocation.
  unsigned accepted = 0, rejected = 0;
  std::thread server([&] {
    std::vector<std::thread> workers;
    for (unsigned i = 0; i < 12; ++i) {
      HANDLE listener = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX,
          PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
          PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, nullptr);
      Require(listener != INVALID_HANDLE_VALUE, "create isolated native listener");
      Require(ConnectNamedPipe(listener, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED,
          "accept real native client");
      auto identity = AdmitProtected(listener, peers);
      if (identity) {
        ++accepted;
        workers.emplace_back(ServeUsbProtectedConnection, listener, std::move(identity));
      } else {
        ++rejected;
      }
    }
    for (auto& worker : workers) worker.join();
  });
  SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
  HANDLE incoming = nullptr, outgoing = nullptr;
  Require(CreatePipe(&incoming, &outgoing, &inherit, 0), "create child test ticket stream");
  FixtureHandle reader(incoming), writer(outgoing);
  const FixtureHandle proceed(CreateEventW(&inherit, TRUE, FALSE, nullptr));
  Require(proceed && SetHandleInformation(reader.get(), HANDLE_FLAG_INHERIT, 0),
          "prepare private fixture signals");
  HANDLE inherited[] = {writer.get(), proceed.get()};
  auto child = StartChild(job.get(), L"--selected " + name + L" " +
      std::to_wstring(reinterpret_cast<uintptr_t>(writer.get())) + L" " +
      std::to_wstring(reinterpret_cast<uintptr_t>(proceed.get())),
      owner, &peers, &selected, inherited, PeerRole::kClient, true);
  writer.reset();
  Ticket found;
  Require(ReadExact(reader.get(), &found, sizeof(found)), "selected child exercised allowed operations");
  auto outsider = StartChild(job.get(), L"--outsider " + name, owner);
  Finished(outsider.get(), "unregistered process rejected before a guest hello");
  auto second = StartChild(job.get(), L"--sibling " + name + L" " +
      std::to_wstring(found.id) + L" " + std::to_wstring(found.key), owner, &peers, &sibling);
  Finished(second.get(), "same-UID sibling could not join another process");
  auto context = StartChild(job.get(), L"--manager " + name, owner, &peers, &manager,
                            {}, PeerRole::kContextManager);
  Finished(context.get(), "authority-tagged system peer became context manager");
  const ULONGLONG wait_deadline = GetTickCount64() + kWait;
  while (!IsWaiting(found) && GetTickCount64() < wait_deadline) Sleep(10);
  Require(IsWaiting(found), "observe the native broker's blocked read before revocation");
  peers.Revoke(selected);
  Require(SetEvent(proceed.get()), "let selected child verify revocation");
  Finished(child.get(), "selected connection accepted then revoked");
  server.join();
  Require(accepted == 10 && rejected == 2, "only the registered live identities reached decoding");
  std::puts("Protected Binder admission: exact peer, UID, role, rights and revoke checks passed");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--raw-dns-only") { RawDnsRpcContracts(); return 0; }
  if (argc == 2 && std::string_view(argv[1]) == "--cohost-native-network-only") { CohostNetworkContracts(); return 0; }
  if (argc == 4 && std::string_view(argv[1]) == "--launcher-stdio-child") {
    LauncherStdioChild(reinterpret_cast<HANDLE>(std::strtoull(argv[2], nullptr, 10)),
        reinterpret_cast<HANDLE>(std::strtoull(argv[3], nullptr, 10))); return 0;
  }
  if (argc == 2 && std::string_view(argv[1]) == "--launcher-stdio-only") { LauncherStdioContracts(); return 0; }
  if(argc==2&&std::string_view(argv[1])=="--local-pair-only") {LocalPairRpcContracts();return 0;}
  if(argc==5&&std::string_view(argv[1])=="--pair-rpc-client") {
    const std::wstring name(argv[2],argv[2]+std::strlen(argv[2]));LocalPairClient(name.c_str(),std::atoi(argv[3]),reinterpret_cast<HANDLE>(std::strtoull(argv[4],nullptr,10)));return 0;
  }
  if (argc == 1 || (argc == 2 && std::string_view(argv[1]) == "--contracts-only")) {
    LauncherStdioContracts();
    LocalPairRpcContracts();
    LocalRightsContracts();
    RightsStagingContracts();
    NetworkRegistryContracts();
    NativeResolutionContracts();
    if (argc == 1) { CohostNetworkContracts(); Test(); }
  } else if (argc >= 3) {
    std::wstring path(argv[2], argv[2] + std::strlen(argv[2]));
    const std::string_view mode(argv[1]);
    if (mode == "--selected" && argc == 5) {
      RegisteredClient(path.c_str(),
          reinterpret_cast<HANDLE>(std::strtoull(argv[3], nullptr, 10)),
          reinterpret_cast<HANDLE>(std::strtoull(argv[4], nullptr, 10)));
    } else if (mode == "--sibling" && argc == 5) {
      Ticket found{std::strtoull(argv[4], nullptr, 10),
                   static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 10))};
      SameUidSibling(path.c_str(), found);
    } else if (mode == "--outsider" && argc == 3) {
      const auto pipe = Connect(path.c_str());
      int32_t result = 0;
      Require(!ReadStatus(pipe.get(), &result), "client rejected without sending any bytes");
    } else if (mode == "--manager" && argc == 3) {
      ContextManager(path.c_str());
    } else {
      return 2;
    }
  } else {
    return 2;
  }
  return 0;
}
