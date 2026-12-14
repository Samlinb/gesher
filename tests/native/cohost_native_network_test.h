// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Included inside the native admission fixture namespace. No ART/Chromium claim.
struct CohostNetworkCleanup {
  std::wstring profile, image;
  FixtureHandle job;
};
CohostNetworkCleanup cohost_network_cleanup;
void CleanupCohostNetwork() {
  auto& state = cohost_network_cleanup;
  if (state.profile.empty()) return;
  if (state.job) {
    TerminateJobObject(state.job.get(), 0);
    const ULONGLONG deadline = GetTickCount64() + kWait;
    for (;;) {
      JOBOBJECT_BASIC_ACCOUNTING_INFORMATION count{};
      if (!QueryInformationJobObject(state.job.get(), JobObjectBasicAccountingInformation, &count, sizeof(count), nullptr)) return;
      if (!count.ActiveProcesses) break;
      if (GetTickCount64() >= deadline) return;
      Sleep(2);
    }
  }
  gesher::appcontainer::Sid sid;
  if (gesher::appcontainer::ContainerSid(state.profile, &sid) == ERROR_SUCCESS) {
    gesher::usb_storage::NativeNetworkPolicy::Retire(sid.value);
    gesher::appcontainer::Revoke(state.image, sid.value);
  }
  gesher::appcontainer::DeleteContainerProfile(state.profile);
  state.profile.clear();
}
bool CohostLoopbackExemption(PSID package) {
  const HMODULE module = LoadLibraryExW(L"FirewallAPI.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  Require(module != nullptr, "load actual firewall configuration API");
  using Get = DWORD(WINAPI*)(DWORD*, SID_AND_ATTRIBUTES**);
  const auto get = reinterpret_cast<Get>(GetProcAddress(module, "NetworkIsolationGetAppContainerConfig"));
  Require(get != nullptr, "actual loopback exemption enumeration API");
  DWORD count = 0; SID_AND_ATTRIBUTES* entries = nullptr;
  const DWORD error = get(&count, &entries); SetLastError(error);
  Require(error == ERROR_SUCCESS && count <= 65536, "read bounded actual loopback exemptions");
  bool found = false;
  for (DWORD i = 0; i < count; ++i) {
    found |= EqualSid(entries[i].Sid, package) != FALSE;
    HeapFree(GetProcessHeap(), 0, entries[i].Sid);
  }
  HeapFree(GetProcessHeap(), 0, entries); FreeLibrary(module);
  return found;
}
void CohostNetworkContracts() {
  namespace launch = gesher::binder_launch;
  namespace identity = gesher::process_identity;
  namespace container = gesher::appcontainer;
  WSADATA winsock{};
  Require(!WSAStartup(MAKEWORD(2, 2), &winsock), "start actual cohost Winsock fixture");
  identity::Process self;
  Require(identity::ReadLiveProcess(GetCurrentProcess(), &self), "retain exact cohost authority identity");
  wchar_t executable[32768]{};
  Require(GetModuleFileNameW(nullptr, executable, 32768) != 0, "read actual native fixture image");
  auto probe_image = std::wstring(executable);
  probe_image.resize(probe_image.find_last_of(L"\\") + 1);
  probe_image += L"native_network_policy_test.exe";
  Require(GetFileAttributesW(probe_image.c_str()) != INVALID_FILE_ATTRIBUTES, "matching actual Winsock probe executable exists");
  auto& cleanup = cohost_network_cleanup;
  cleanup.profile = L"Gesher.CohostNative.CI." + std::to_wstring(self.pid) + L"." + std::to_wstring(GetTickCount64());
  cleanup.image = probe_image;
  Require(std::atexit(CleanupCohostNetwork) == 0, "register exact cohost fixture cleanup");
  container::Sid package, logical, native, native_lan, host;
  Require(container::EnsureProfile(cleanup.profile, cleanup.profile, &package) == ERROR_SUCCESS &&
      container::CapabilitySid(L"gesherInternet", &logical) == ERROR_SUCCESS &&
      container::CapabilitySid(L"internetClient", &native) == ERROR_SUCCESS &&
      container::CapabilitySid(L"privateNetworkClientServer", &native_lan) == ERROR_SUCCESS &&
      container::CapabilitySid(L"gesherHostLoopback", &host) == ERROR_SUCCESS,
      "prepare actual isolated fixture package and capabilities");
  Require(container::Grant(probe_image, package.value, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, false) == ERROR_SUCCESS,
      "grant only the actual probe image to fixture package");
  Require(!CohostLoopbackExemption(package.value), "fresh native baseline has no loopback exemption");
  const auto new_job = [] {
    FixtureHandle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    Require(job && SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)),
        "exact installation kill-on-close fixture job");
    return job;
  };
  cleanup.job = new_job();
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  Require(listener != INVALID_SOCKET, "real native cohost receiver socket");
  BOOL exclusive = TRUE;
  sockaddr_in local{}; local.sin_family = AF_INET; local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  Require(!setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<char*>(&exclusive), sizeof(exclusive)) &&
      !bind(listener, reinterpret_cast<sockaddr*>(&local), sizeof(local)) && !listen(listener, 8), "real cohost loopback listener");
  int local_size = sizeof(local);
  Require(!getsockname(listener, reinterpret_cast<sockaddr*>(&local), &local_size), "actual cohost receiver port");
  struct Child {
    FixtureHandle process, thread, observations;
    identity::Process generation;
    bool windows_capability, host_grant, android_internet;
  };
  const auto child = [&](bool windows_capability, bool host_grant, bool expected, bool android_internet = true,
                         bool isolation_baseline = false) {
    SID_AND_ATTRIBUTES caps[3]{};
    DWORD count = 0;
    if (android_internet) caps[count++] = {logical.value, SE_GROUP_ENABLED};
    if (windows_capability) caps[count++] = {native.value, SE_GROUP_ENABLED};
    if (host_grant) caps[count++] = {host.value, SE_GROUP_ENABLED};
    SECURITY_CAPABILITIES security{package.value, caps, count, 0};
    SECURITY_ATTRIBUTES inherited{sizeof(inherited), nullptr, TRUE};
    HANDLE report_read = nullptr, report_write = nullptr;
    Require(CreatePipe(&report_read, &report_write, &inherited, 0), "private cohost child diagnostic pipe");
    FixtureHandle observations(report_read), report(report_write);
    Require(SetHandleInformation(observations.get(), HANDLE_FLAG_INHERIT, 0), "retain cohost diagnostic reader only in controller");
    FixtureHandle null_input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        &inherited, OPEN_EXISTING, 0, nullptr));
    Require(null_input.get() != INVALID_HANDLE_VALUE, "real cohost probe stdin");
    HANDLE handles[]{null_input.get(), report.get()};
    SIZE_T bytes = 0; InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes);
    std::vector<BYTE> storage(bytes);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    Require(InitializeProcThreadAttributeList(list, 2, 0, &bytes) &&
        UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &security, sizeof(security), nullptr, nullptr) &&
        UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr),
        "actual child AppContainer capability and exact diagnostic handle attributes");
    STARTUPINFOEXW startup{}; startup.StartupInfo.cb = sizeof(startup); startup.lpAttributeList = list;
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = null_input.get();
    startup.StartupInfo.hStdOutput = report.get(); startup.StartupInfo.hStdError = report.get();
    auto command = L"\"" + probe_image + (isolation_baseline ? L"\" --isolation-baseline " : L"\" --probe ") +
        std::to_wstring(ntohs(local.sin_port)) + (expected ? L" 1" : L" 0");
    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessW(probe_image.c_str(), command.data(), nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup.StartupInfo, &process);
    DeleteProcThreadAttributeList(list);
    Require(created != FALSE, "create real suspended AppContainer native client");
    report.reset();
    Child result{FixtureHandle(process.hProcess), FixtureHandle(process.hThread), std::move(observations), {},
        windows_capability, host_grant, android_internet};
    Require(AssignProcessToJobObject(cleanup.job.get(), result.process.get()) &&
        identity::ReadLiveProcess(result.process.get(), &result.generation) &&
        result.generation.principal.container.Matches(package.value) &&
        result.generation.principal.account == self.principal.account, "actual retained child package/user/job proof");
    std::vector<BYTE> actual_capabilities;
    Require(identity::ReadCapabilities(result.process.get(), &actual_capabilities), "read retained actual child capabilities");
    const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(actual_capabilities.data());
    Require(groups->GroupCount <= 256 && actual_capabilities.size() >= offsetof(TOKEN_GROUPS, Groups) +
        groups->GroupCount * sizeof(SID_AND_ATTRIBUTES), "bounded actual child capability layout");
    bool native_internet = false, native_private = false;
    for (DWORD i = 0; i < groups->GroupCount; ++i) {
      const auto& group = groups->Groups[i];
      if (!(group.Attributes & SE_GROUP_ENABLED) || (group.Attributes & SE_GROUP_USE_FOR_DENY_ONLY)) continue;
      Require(IsValidSid(group.Sid), "actual native capability SID");
      native_internet |= EqualSid(group.Sid, native.value) != FALSE;
      native_private |= EqualSid(group.Sid, native_lan.value) != FALSE;
    }
    Require(native_internet == windows_capability && !native_private, "actual child Windows Internet/LAN capability premise");
    const auto grants = gesher::network_broker::ReadGrants(result.process.get());
    Require(grants.internet == android_internet && grants.host_loopback == host_grant && !grants.private_network,
        "actual retained child logical Internet/host/LAN grants match fixture premise");
    return result;
  };
  const auto complete = [&](Child& process, bool expected) {
    Require(ResumeThread(process.thread.get()) == 1, "resume only after actual admission result");
    const ULONGLONG stop_deadline = GetTickCount64() + kWait;
    DWORD result = 1;
    const DWORD waited = WaitForSingleObject(process.process.get(), kWait);
    const BOOL inspected = GetExitCodeProcess(process.process.get(), &result);
    std::printf("Cohost native actual child receipt: pid=%lu birth=%llu native=%d host=%d internet=%d expected=%d wait=0x%08lx exit=0x%08lx inspected=%d\n",
        process.generation.pid, static_cast<unsigned long long>(process.generation.birth),
        process.windows_capability, process.host_grant, process.android_internet, expected, waited, result, inspected != FALSE);
    if (waited != WAIT_OBJECT_0) {
      TerminateProcess(process.process.get(), ERROR_TIMEOUT);
      WaitForSingleObject(process.process.get(), kWait);
    }
    char diagnostic[8193]{}; DWORD available = 0;
    if (PeekNamedPipe(process.observations.get(), nullptr, 0, nullptr, &available, nullptr) && available) {
      DWORD received = 0;
      Require(ReadFile(process.observations.get(), diagnostic, (std::min<DWORD>)(available, 8192), &received, nullptr),
          "read bounded actual cohost child stdout and stderr");
      diagnostic[received] = 0;
      std::printf("Cohost native actual child diagnostics: %s\n", diagnostic);
    }
    std::fflush(stdout);
    Require(waited == WAIT_OBJECT_0 && inspected && result == 0, "actual cohost native Winsock policy result");
    if (expected) {
      fd_set ready; FD_ZERO(&ready); FD_SET(listener, &ready); timeval timeout{5, 0};
      Require(select(0, &ready, nullptr, nullptr, &timeout) == 1, "bounded actual cohost payload arrival");
      SOCKET accepted = accept(listener, nullptr, nullptr);
      Require(accepted != INVALID_SOCKET, "accept actual cohost native payload");
      DWORD milliseconds = 5000;
      Require(!setsockopt(accepted, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&milliseconds), sizeof(milliseconds)), "bound actual cohost payload receive");
      char value = 0;
      Require(recv(accepted, &value, 1, 0) == 1 && value == 'N', "original actual native payload survives");
      Require(!closesocket(accepted), "close native cohost accepted socket");
    }
    return stop_deadline;
  };
  const auto stopped_job = [&](ULONGLONG stop_deadline) {
    for (;;) {
      Require(GetTickCount64() <= stop_deadline, "job retirement uses original child completion deadline");
      JOBOBJECT_BASIC_ACCOUNTING_INFORMATION usage{};
      Require(QueryInformationJobObject(cleanup.job.get(), JobObjectBasicAccountingInformation,
          &usage, sizeof(usage), nullptr), "query actual job retirement accounting");
      if (!usage.ActiveProcesses) {
        Require(GetTickCount64() <= stop_deadline, "zero job accounting observed within original completion budget");
        break;
      }
      Sleep(2);
    }
    std::puts("Cohost native actual stopped-job receipt: ActiveProcesses=0 within original completion budget");
  };
  auto baseline = child(true, false, false, true, true);
  complete(baseline, false);
  fd_set queued; FD_ZERO(&queued); FD_SET(listener, &queued); timeval immediate{};
  Require(select(0, &queued, nullptr, nullptr, &immediate) == 0,
      "unconfigured bounded baseline produced no actual listener arrival");
  std::puts("Cohost native network: bounded unconfigured Windows-capability baseline observed no connection or listener arrival; no universal WSAEACCES claim");

  gesher::binder_peer::OwnedHandle server, client;
  Require(launch::PrivatePipe(&server, &client), "real authenticated launch authority pipe");
  g_peer_registry = std::make_unique<peer::Registry>(self.principal);
  g_record_only = false;
  std::thread authority(ServeLaunchAuthority, server.release(), self.pid, self.principal);
  const auto duplicate = [](HANDLE source, DWORD access) {
    HANDLE copy = nullptr;
    Require(DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &copy, access, FALSE, 0),
        "offer only narrowed receiver-owned authority capability");
    return launch::EncodeHandle(copy);
  };
  const auto exchange = [&](launch::Request request) {
    uint32_t status = ERROR_GEN_FAILURE;
    const ULONGLONG deadline = GetTickCount64() + kWait;
    Require(launch::Transfer(client.get(), &request, sizeof(request), true, deadline) &&
        launch::Transfer(client.get(), &status, sizeof(status), false, deadline), "actual closed-channel admission ACK");
    return status;
  };
  launch::Request system; system.action = launch::Action::kEnroll; system.role = peer::Role::kSystemServer;
  system.pid = self.pid; system.birth = self.birth; system.uid = 1000;
  system.process = duplicate(GetCurrentProcess(), SYNCHRONIZE | PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION);
  Require(exchange(system) == ERROR_SUCCESS, "actual retained system-server enrollment");
  system = {}; system.action = launch::Action::kHandoff; system.pid = self.pid; system.birth = self.birth;
  Require(exchange(system) == ERROR_SUCCESS, "actual authority handoff before application enrollment");
  std::array<uint8_t, 16> installation{}; installation[0] = 61;
  const auto enroll = [&](Child& process, HANDLE job) {
    launch::Request request; request.action = launch::Action::kEnroll; request.role = peer::Role::kApplication;
    request.uid = 10001; request.pid = process.generation.pid; request.birth = process.generation.birth;
    request.installation = installation;
    Require(request.container.CopyFrom(package.value), "exact offered package SID");
    constexpr char name[] = "com.gesher.fixture.cohostnative";
    std::copy(std::begin(name), std::end(name), request.package.begin());
    request.process = duplicate(process.process.get(), SYNCHRONIZE | PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION);
    if (job) request.network_job = duplicate(job, JOB_OBJECT_QUERY | JOB_OBJECT_TERMINATE);
    return exchange(request);
  };
  auto invalid = child(true, false, false);
  Require(enroll(invalid, nullptr) == ERROR_ACCESS_DENIED &&
      !g_peer_registry->FindGeneration(invalid.generation.pid, invalid.generation.birth, peer::Role::kApplication),
      "actual native capability denied without job and retired after failed admission");
  auto wrong_job = new_job();
  Require(enroll(invalid, wrong_job.get()) == ERROR_ACCESS_DENIED &&
      !g_peer_registry->FindGeneration(invalid.generation.pid, invalid.generation.birth, peer::Role::kApplication),
      "foreign job rejected by actual child membership and admission retired");
  Require(TerminateProcess(invalid.process.get(), 0) && WaitForSingleObject(invalid.process.get(), kWait) == WAIT_OBJECT_0,
      "rejected native child stopped without resume");
  auto no_android_permission = child(true, false, false, false);
  Require(enroll(no_android_permission, cleanup.job.get()) == ERROR_ACCESS_DENIED &&
      !g_peer_registry->FindGeneration(no_android_permission.generation.pid, no_android_permission.generation.birth, peer::Role::kApplication),
      "native Windows capability cannot replace actual Android INTERNET custom grant");
  Require(TerminateProcess(no_android_permission.process.get(), 0) &&
      WaitForSingleObject(no_android_permission.process.get(), kWait) == WAIT_OBJECT_0,
      "unauthorized native token stopped before resume");
  auto denied = child(true, false, false);
  Require(enroll(denied, cleanup.job.get()) == ERROR_SUCCESS, "actual WFP policy commits before child admission ACK");
  complete(denied, false);
  unsigned retirement_sequence = 0;
  const auto retire = [&] {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION before{}, after{};
    const BOOL before_read = QueryInformationJobObject(cleanup.job.get(), JobObjectBasicAccountingInformation,
        &before, sizeof(before), nullptr);
    const DWORD before_error = before_read ? ERROR_SUCCESS : GetLastError();
    launch::Request request; request.action = launch::Action::kRetireNativeNetworkInstallation;
    request.installation = installation;
    const auto status = exchange(request);
    const BOOL after_read = QueryInformationJobObject(cleanup.job.get(), JobObjectBasicAccountingInformation,
        &after, sizeof(after), nullptr);
    const DWORD after_error = after_read ? ERROR_SUCCESS : GetLastError();
    identity::Sid observed_package;
    Require(observed_package.CopyFrom(package.value), "retain exact retirement diagnostic package");
    const bool exemption = CohostLoopbackExemption(package.value);
    const bool contained = g_cohost_native_networks.Contains(observed_package, installation);
    std::printf("Cohost native actual retirement receipt: sequence=%u wire=%lu before_read=%d before_error=%lu before_active=%lu after_read=%d after_error=%lu after_active=%lu exemption=%d contains=%d\n",
        ++retirement_sequence, static_cast<unsigned long>(status), before_read != FALSE, before_error, before.ActiveProcesses,
        after_read != FALSE, after_error, after.ActiveProcesses, exemption, contained);
    std::fflush(stdout);
    return status;
  };
  auto owned = child(true, false, true);
  Require(enroll(owned, cleanup.job.get()) == ERROR_SUCCESS, "same exact job and package policy readmitted");
  gesher::loopback_relay::Endpoint endpoint{}; endpoint.family = 4; endpoint.port = ntohs(local.sin_port);
  endpoint.address[0] = 127; endpoint.address[3] = 1;
  identity::Sid package_copy; Require(package_copy.CopyFrom(package.value), "retain exact endpoint package");
  Require(retire() == ERROR_ACCESS_DENIED && g_cohost_native_networks.Contains(package_copy, installation),
      "live exact installation cannot retire native restrictions before stop");
  Require(g_cohost_native_networks.OwnEndpoint(package_copy, endpoint, true, true, installation) == ERROR_SUCCESS,
      "actual cohost broker publishes exact owned endpoint in same policy state");
  complete(owned, true);
  Require(g_cohost_native_networks.OwnEndpoint(package_copy, endpoint, true, false, installation) == ERROR_SUCCESS,
      "exact cohost native endpoint grant revoked");
  auto consented = child(true, true, true);
  Require(enroll(consented, cleanup.job.get()) == ERROR_SUCCESS, "actual explicit custom localhost grant selects native policy");
  const auto consented_stop_deadline = complete(consented, true);
  Require(CohostLoopbackExemption(package.value), "actual opt-in package exemption exists before retirement");
  // No new app admission and no enablement field: the trusted stop wire
  // cleans the prior generation independently of a caller's current flag.
  stopped_job(consented_stop_deadline);
  Require(retire() == ERROR_SUCCESS && !CohostLoopbackExemption(package.value) &&
      !g_cohost_native_networks.Contains(package_copy, installation),
      "trusted stop without enablement metadata retires old opt-in policy with no subsequent admission");
  auto prior_natural_exit = child(true, true, true);
  Require(enroll(prior_natural_exit, cleanup.job.get()) == ERROR_SUCCESS, "restore opt-in generation for independent fallback cleanup");
  const auto natural_stop_deadline = complete(prior_natural_exit, true);
  Require(CohostLoopbackExemption(package.value), "actual prior natural-exit exemption before fallback cleanup");
  stopped_job(natural_stop_deadline);
  cleanup.job = new_job();
  auto ordinary = child(false, false, false, true, true);
  Require(enroll(ordinary, nullptr) == ERROR_SUCCESS &&
      !g_cohost_native_networks.Contains(package_copy, installation) && !CohostLoopbackExemption(package.value),
      "default no-native admission retires stopped prior opt-in host grant and exemption");
  complete(ordinary, false);
  FD_ZERO(&queued); FD_SET(listener, &queued);
  Require(select(0, &queued, nullptr, nullptr, &immediate) == 0,
      "retired default no-native policy produced no actual listener arrival");
  std::puts("Cohost native default downgrade: actual nativeInternet=0 nativeLAN=0, no policy/exemption, bounded no-connection/noarrival observation; no explicit WFP denial claim");
  client.reset(); authority.join(); g_peer_registry.reset();
  Require(!closesocket(listener), "close exact native cohost listener");
  Require(gesher::usb_storage::NativeNetworkPolicy::Retire(package.value) == ERROR_SUCCESS &&
      container::Revoke(probe_image, package.value) == ERROR_SUCCESS &&
      container::DeleteContainerProfile(cleanup.profile) == ERROR_SUCCESS, "checked policy/exemption/ACL/profile retirement");
  cleanup.profile.clear(); cleanup.job.reset(); WSACleanup();
  std::puts("PASS cohost native network: bounded unconfigured/default lowbox no-connection controls, explicit active-policy WFP WSAEACCES denial, authenticated pending-child/job/WFP ACK, unauthorized denial, owned native payload, consent, stopped-job retirement and default downgrade. Chromium is a separate gate.");
}
