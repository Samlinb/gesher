// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// This isolated fixture enrolls an actual ordinary Windows child as a legacy
// application. It neither starts the privileged service nor grants capabilities.
#define main legacy_resolver_broker_main
#include "../../compat/binder/binderd.cc"
#undef main

namespace {
using Handle = peer::OwnedHandle;
namespace dns = gesher::name_resolution;
constexpr DWORD kFixtureDeadline = 15000;

void Check(bool okay, const char* operation) {
  if (okay) return;
  std::fprintf(stderr, "Legacy resolver: %s failed (Win32 %lu)\n", operation, GetLastError());
  std::exit(1);
}

dns::Request Query(unsigned kind) {
  dns::Request request{};
  if (!kind) {
    request.kind = dns::Kind::kHostName;
    request.node_present = 1;
    std::strcpy(request.node.data(), "localhost");
  } else {
    request.kind = dns::Kind::kHostAddress;
    request.family = kind == 1 ? AF_INET : AF_INET6;
    request.address_size = kind == 1 ? 4 : 16;
    if (kind == 1) {
      const uint8_t address[]{127, 0, 0, 1};
      std::memcpy(&request.address, address, sizeof(address));
    } else reinterpret_cast<uint8_t*>(&request.address)[15] = 1;
  }
  return request;
}

int Client(const wchar_t* path) {
  Check(!dns::RequiresBrokerForProcess(GetCurrentProcess()), "actual native token selects original Windows resolver");
  Check(dns::RequiresBrokerForProcess(nullptr), "unreadable process token never selects direct resolver");
  for (unsigned kind = 0; kind < 3; ++kind) {
    auto direct = std::make_unique<dns::Reply>();
    dns::Execute(Query(kind), direct.get(), false);
    Check(!direct->error && direct->count && direct->host[0], "actual Windows local resolver");
    Handle pipe;
    const auto deadline = GetTickCount64() + 6000;
    while (GetTickCount64() < deadline) {
      HANDLE opened = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
      if (opened != INVALID_HANDLE_VALUE) { pipe.reset(opened); break; }
      Sleep(1);
    }
    Check(!!pipe, "connect actual legacy resolver lane");
    DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
    Check(SetNamedPipeHandleState(pipe.get(), &mode, nullptr, nullptr), "bound actual client lane");
    WireReply frame;
    frame.Put<uint32_t>(wire::kResolveName);
    frame.Put<uint32_t>(wire::kMagic);
    frame.Put<uint32_t>(wire::kVersion);
    frame.Put(Query(kind));
    const uint32_t bytes = static_cast<uint32_t>(frame.bytes.size() - sizeof(uint32_t));
    std::memcpy(frame.bytes.data(), &bytes, sizeof(bytes));
    Check(launch::Transfer(pipe.get(), frame.bytes.data(), static_cast<DWORD>(frame.bytes.size()), true, deadline),
        "send actual opcode36 request");
    auto brokered = std::make_unique<dns::Reply>();
    uint32_t size = 0;
    Check(launch::Transfer(pipe.get(), &size, sizeof(size), false, deadline), "receive opcode36 reply prefix");
    Check(size == sizeof(*brokered), "actual opcode36 reply has exact size");
    const bool received = launch::Transfer(pipe.get(), brokered.get(), sizeof(*brokered), false, deadline);
    std::printf("Legacy resolver: reply-size=%u received=%d reply-error=%d\n", size, received, brokered->error);
    Check(received, "receive complete actual opcode36 reply");
    uint32_t receipt = 0x44534e31;
    Check(launch::Transfer(pipe.get(), &receipt, sizeof(receipt), true, deadline), "acknowledge actual reply");
    Check(brokered->error == WSAEACCES && !brokered->count, "empty native capabilities deny actual broker grant");
    std::printf("Legacy resolver: kind=%u Windows-error=%d Windows-count=%u actual-opcode36-error=%d\n",
        kind, direct->error, direct->count, brokered->error);
  }
  return 0;
}

Handle Listener(const std::wstring& name) {
  Handle result(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr));
  Check(result.get() != INVALID_HANDLE_VALUE, "create exact fixture listener");
  return result;
}

void Run() {
  gesher::process_identity::Process authority;
  Check(gesher::process_identity::ReadLiveProcess(GetCurrentProcess(), &authority) &&
      !authority.principal.container.size, "ordinary noncontainer fixture authority");
  g_peer_registry = std::make_unique<peer::Registry>(authority.principal);
  const auto path = L"\\\\.\\pipe\\gesher-legacy-name-fixture-" + std::to_wstring(GetCurrentProcessId()) +
      L"-" + std::to_wstring(GetTickCount64());
  Handle listener = Listener(path);
  Handle job(CreateJobObjectW(nullptr, nullptr));
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  Check(job && SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)),
      "own bounded actual child lifetime");
  wchar_t image[32768]{};
  const DWORD length = GetModuleFileNameW(nullptr, image, 32768);
  Check(length && length < 32768, "locate fixture image");
  auto command = std::wstring(L"\"") + image + L"\" --client \"" + path + L"\"";
  HANDLE inherited_output = nullptr;
  Check(DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_ERROR_HANDLE), GetCurrentProcess(),
      &inherited_output, 0, TRUE, DUPLICATE_SAME_ACCESS), "retain bounded child diagnostics");
  Handle output(inherited_output);
  SIZE_T attribute_bytes = 0;
  InitializeProcThreadAttributeList(nullptr, 2, 0, &attribute_bytes);
  std::vector<BYTE> attributes(attribute_bytes);
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
  HANDLE owned_job = job.get();
  Check(InitializeProcThreadAttributeList(startup.lpAttributeList, 2, 0, &attribute_bytes) &&
      UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
          &inherited_output, sizeof(inherited_output), nullptr, nullptr) &&
      UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
          &owned_job, sizeof(owned_job), nullptr, nullptr), "own child at creation and inherit only diagnostic output");
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = inherited_output;
  startup.StartupInfo.hStdOutput = inherited_output;
  startup.StartupInfo.hStdError = inherited_output;
  PROCESS_INFORMATION created{};
  const BOOL started = CreateProcessW(image, command.data(), nullptr, nullptr, TRUE,
      CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
      nullptr, nullptr, &startup.StartupInfo, &created);
  DeleteProcThreadAttributeList(startup.lpAttributeList);
  Check(started, "create actual native caller");
  Handle child(created.hProcess), thread(created.hThread);
  BOOL bound = FALSE;
  Check(IsProcessInJob(child.get(), job.get(), &bound) && bound, "retain actual native caller in owned job");
  gesher::process_identity::Process identity;
  std::vector<BYTE> capabilities;
  Check(gesher::process_identity::ReadLiveProcess(child.get(), &identity) && !identity.principal.container.size &&
      gesher::process_identity::ReadCapabilities(child.get(), &capabilities) &&
      reinterpret_cast<const TOKEN_GROUPS*>(capabilities.data())->GroupCount == 0,
      "actual ordinary child has no AppContainer or capability grants");
  Check(!dns::RequiresBrokerForProcess(child.get()), "retained actual native caller selects direct resolver");
  HANDLE retained = nullptr;
  Check(DuplicateHandle(GetCurrentProcess(), child.get(), GetCurrentProcess(), &retained,
      PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0), "retain exact caller identity handle");
  std::array<uint8_t, 16> installation{};
  installation[0] = 19;
  Check(g_peer_registry->Enroll(Handle(retained), identity.pid, identity.birth,
      peer::Role::kUnisolatedApplication, 10001, installation, nullptr, "gesher.fixture.resolver"),
      "enroll exact legacy application through production registry");
  std::thread worker([&] {
    for (unsigned kind = 0; kind < 3; ++kind) {
      if (kind) listener = Listener(path);
      Check(ConnectNamedPipe(listener.get(), nullptr) || GetLastError() == ERROR_PIPE_CONNECTED,
          "accept actual caller connection");
      Serve(listener.release());
    }
  });
  Check(ResumeThread(thread.get()) == 1, "resume enrolled actual native caller");
  const DWORD wait = WaitForSingleObject(child.get(), kFixtureDeadline);
  if (wait != WAIT_OBJECT_0) {
    TerminateJobObject(job.get(), ERROR_TIMEOUT);
    WaitForSingleObject(child.get(), 5000);
  }
  DWORD child_exit = STILL_ACTIVE;
  const bool read_exit = GetExitCodeProcess(child.get(), &child_exit) != FALSE;
  std::printf("Legacy resolver: actual child wait=%lu exit=%lu\n", wait, child_exit);
  Check(wait == WAIT_OBJECT_0 && read_exit && !child_exit,
      "actual registered caller completed opcode36 proof");
  worker.join();
  g_peer_registry->CloseAuthority();
  g_peer_registry.reset();
  std::puts("PASS legacy resolver: actual empty-capability application denied opcode36; real Windows local lookup succeeds");
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc == 3 && std::wstring_view(argv[1]) == L"--client") return Client(argv[2]);
  if (argc != 1) return 2;
  Run();
  return 0;
}
