// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Actual lowbox/NPFS/opcode38/configured-DNS contract; no native network caps.
std::wstring raw_dns_profile, raw_dns_image;
FixtureHandle raw_dns_job;
void CleanupRawDnsFixture() {
  if (raw_dns_job) {
    TerminateJobObject(raw_dns_job.get(), 0);
    const auto deadline = GetTickCount64() + 6000;
    for (;;) {
      JOBOBJECT_BASIC_ACCOUNTING_INFORMATION usage{};
      if (!QueryInformationJobObject(raw_dns_job.get(), JobObjectBasicAccountingInformation, &usage, sizeof(usage), nullptr)) return;
      if (!usage.ActiveProcesses) break;
      if (GetTickCount64() >= deadline) return;
      Sleep(2);
    }
  }
  if (raw_dns_profile.empty()) return;
  gesher::appcontainer::Sid sid;
  if (gesher::appcontainer::ContainerSid(raw_dns_profile, &sid) == ERROR_SUCCESS)
    gesher::appcontainer::Revoke(raw_dns_image, sid.value);
  gesher::appcontainer::DeleteContainerProfile(raw_dns_profile);
}
void RawDnsRpcContracts() {
  namespace container = gesher::appcontainer;
  namespace identity = gesher::process_identity;
  identity::Process self; Require(identity::ReadLiveProcess(GetCurrentProcess(), &self), "retain real DNS authority identity");
  wchar_t image[32768]{}; Require(GetModuleFileNameW(nullptr, image, 32768), "actual raw-DNS child image");
  raw_dns_image = image;
  raw_dns_image.resize(raw_dns_image.find_last_of(L"\\") + 1);
  raw_dns_image += L"raw_dns_probe.exe";
  Require(GetFileAttributesW(raw_dns_image.c_str()) != INVALID_FILE_ATTRIBUTES, "actual headless DNS probe executable");
  raw_dns_profile = L"Gesher.RawDns.CI." + std::to_wstring(self.pid) + L"." + std::to_wstring(GetTickCount64());
  Require(!std::atexit(CleanupRawDnsFixture), "register bounded exact DNS fixture cleanup");
  container::Sid package, internet, native, native_lan;
  Require(container::EnsureProfile(raw_dns_profile, raw_dns_profile, &package) == ERROR_SUCCESS &&
      container::CapabilitySid(L"gesherInternet", &internet) == ERROR_SUCCESS &&
      container::CapabilitySid(L"internetClient", &native) == ERROR_SUCCESS &&
      container::CapabilitySid(L"privateNetworkClientServer", &native_lan) == ERROR_SUCCESS &&
      container::Grant(raw_dns_image, package.value, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, false) == ERROR_SUCCESS,
      "isolated real DNS fixture profile/image only");
  raw_dns_job.reset(CreateJobObjectW(nullptr, nullptr));
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  Require(raw_dns_job && SetInformationJobObject(raw_dns_job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)),
      "actual DNS child job owns bounded lifetime");
  uint32_t index = 0; std::vector<gesher::raw_dns::Server> configured;
  Require(gesher::raw_dns::Discover(&index, &configured) == 0 && index && !configured.empty(),
      "actual Windows configured selected-interface DNS exists");
  g_peer_registry = std::make_unique<peer::Registry>(self.principal); g_record_only = false;
  std::array<uint8_t, 16> installation{}; installation[0] = 91;
  for (int mode : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9}) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    Require(container::AppContainerPipeSecurity(&descriptor, package.value) == ERROR_SUCCESS, "exact fixture package pipe ACL");
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
    const std::wstring name = L"\\\\.\\pipe\\gesher-raw-dns-" + std::to_wstring(self.pid) + L"-" + std::to_wstring(mode);
    HANDLE server = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, &attributes);
    LocalFree(descriptor);
    Require(server != INVALID_HANDLE_VALUE, "real raw-DNS NPFS endpoint");
    SID_AND_ATTRIBUTES capability{internet.value, SE_GROUP_ENABLED};
    SECURITY_CAPABILITIES caps{package.value, mode == 1 ? nullptr : &capability, mode == 1 ? 0u : 1u, 0};
    SECURITY_ATTRIBUTES inherited{sizeof(inherited), nullptr, TRUE};
    HANDLE report_read = nullptr, report_write = nullptr;
    Require(CreatePipe(&report_read, &report_write, &inherited, 0), "private raw-DNS child diagnostic pipe");
    FixtureHandle observations(report_read), report(report_write);
    Require(SetHandleInformation(observations.get(), HANDLE_FLAG_INHERIT, 0), "retain diagnostic reader only in controller");
    FixtureHandle null_input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        &inherited, OPEN_EXISTING, 0, nullptr));
    Require(null_input.get() != INVALID_HANDLE_VALUE, "real raw-DNS probe stdin");
    HANDLE handles[]{null_input.get(), report.get()};
    SIZE_T bytes = 0; InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes); std::vector<BYTE> storage(bytes);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    Require(InitializeProcThreadAttributeList(list, 2, 0, &bytes) && UpdateProcThreadAttribute(list, 0,
        PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps, sizeof(caps), nullptr, nullptr) &&
        UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr),
        "actual lowbox DNS token attributes and exact diagnostic handles");
    STARTUPINFOEXW startup{}; startup.StartupInfo.cb = sizeof(startup); startup.lpAttributeList = list;
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = null_input.get();
    startup.StartupInfo.hStdOutput = report.get(); startup.StartupInfo.hStdError = report.get();
    auto command = L"\"" + raw_dns_image + L"\" " + name + L" " + std::to_wstring(index) + L" " + std::to_wstring(mode);
    PROCESS_INFORMATION child{};
    const BOOL created = CreateProcessW(raw_dns_image.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &child);
    DeleteProcThreadAttributeList(list); Require(created != FALSE, "actual custom-only AppContainer DNS client");
    report.reset();
    FixtureHandle process(child.hProcess), thread(child.hThread);
    Require(AssignProcessToJobObject(raw_dns_job.get(), process.get()), "own exact DNS child process");
    identity::Process actual;
    Require(identity::ReadLiveProcess(process.get(), &actual) && actual.principal.container.Matches(package.value) &&
        actual.principal.account == self.principal.account, "actual lowbox user/package birth retained");
    const auto grants = gesher::network_broker::ReadGrants(process.get());
    Require(grants.internet == (mode != 1) && !grants.private_network && !grants.host_loopback,
        "actual INTERNET-only logical token without LAN or localhost consent");
    HANDLE token = nullptr; DWORD token_bytes = 0;
    Require(OpenProcessToken(process.get(), TOKEN_QUERY, &token), "actual token capability handle");
    GetTokenInformation(token, TokenCapabilities, nullptr, 0, &token_bytes);
    Require(token_bytes >= sizeof(DWORD) && token_bytes <= 65536, "bounded actual capabilities");
    std::vector<BYTE> token_caps(token_bytes);
    Require(GetTokenInformation(token, TokenCapabilities, token_caps.data(), token_bytes, &token_bytes), "read actual token capabilities");
    CloseHandle(token);
    const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(token_caps.data());
    Require(groups->GroupCount <= 256 && (!groups->GroupCount ||
        token_bytes >= offsetof(TOKEN_GROUPS, Groups) + groups->GroupCount * sizeof(SID_AND_ATTRIBUTES)), "actual capability group layout");
    for (DWORD i = 0; i < groups->GroupCount; ++i)
      Require(!EqualSid(groups->Groups[i].Sid, native.value) && !EqualSid(groups->Groups[i].Sid, native_lan.value),
          "no native Windows Internet or LAN capability");
    if (mode != 6) {
      HANDLE retained = nullptr;
      Require(DuplicateHandle(GetCurrentProcess(), process.get(), GetCurrentProcess(), &retained,
          PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, 0) &&
          g_peer_registry->Enroll(peer::OwnedHandle(retained), actual.pid, actual.birth, peer::Role::kApplication,
              10001, installation, package.value, "com.gesher.fixture.rawdns"), "exact kernel child admitted before resume");
    }
    std::vector<std::shared_ptr<ResolverPermit>> occupied;
    if (mode == 7) for (int i = 0; i < 8; ++i) {
      auto permit = std::make_shared<ResolverPermit>(installation); Require(permit->acquired, "reserve actual owner quota control");
      occupied.push_back(std::move(permit));
    }
    std::thread serving([server] {
      Require(ConnectNamedPipe(server, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED, "actual lowbox DNS pipe connection");
      Serve(server);
    });
    Require(ResumeThread(thread.get()) == 1, "resume exact enrolled lowbox DNS caller");
    DWORD result = 1;
    const DWORD waited = WaitForSingleObject(process.get(), 25000);
    const BOOL exited = GetExitCodeProcess(process.get(), &result);
    std::printf("Raw DNS actual child receipt: mode=%d pid=%lu birth=%llu wait=0x%08lx exit=0x%08lx inspected=%d\n",
        mode, actual.pid, static_cast<unsigned long long>(actual.birth), waited, result, exited != FALSE);
    if (waited != WAIT_OBJECT_0) {
      TerminateProcess(process.get(), ERROR_TIMEOUT);
      WaitForSingleObject(process.get(), 6000);
    }
    char diagnostic[8193]{}; DWORD available = 0;
    if (PeekNamedPipe(observations.get(), nullptr, 0, nullptr, &available, nullptr) && available) {
      DWORD received = 0;
      Require(ReadFile(observations.get(), diagnostic, (std::min<DWORD>)(available, 8192), &received, nullptr),
          "read bounded actual raw-DNS child stderr");
      diagnostic[received] = 0;
      std::printf("Raw DNS actual child diagnostics: %s\n", diagnostic);
    }
    std::fflush(stdout);
    Require(waited == WAIT_OBJECT_0 && exited && !result,
        "actual opcode38 lowbox configured-DNS result or exact denial");
    serving.join(); occupied.clear();
    if (mode != 6) Require(g_peer_registry->Retire(actual.pid, actual.birth), "retire exact raw-DNS caller generation");
    const auto deadline = GetTickCount64() + 1500;
    for (;;) {
      { std::lock_guard lock(g_resolver_mutex); if (!g_resolver_workers) break; }
      Require(GetTickCount64() < deadline, "actual worker permit returns after response/rejection"); Sleep(2);
    }
    std::printf("Raw DNS actual lowbox opcode38: mode=%d nativeInternet=0 logicalInternet=%d noLAN/noHost; complete\n", mode, mode != 1);
  }
  g_peer_registry.reset();
  Require(container::Revoke(raw_dns_image, package.value) == ERROR_SUCCESS &&
      container::DeleteContainerProfile(raw_dns_profile) == ERROR_SUCCESS, "checked actual DNS fixture ACL/profile cleanup");
  raw_dns_profile.clear(); raw_dns_job.reset();
  std::puts("PASS actual lowbox raw DNS: configured selected-interface wire queries/NXDOMAIN, INTERNET denial, missing-interface no fallback, malformed/oversized refusal, unauthenticated caller, owner quota and pipe-disconnect retirement; no native network capabilities");
}
