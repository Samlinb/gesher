// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Included only by the disposable actual-SCM launch fixture.
struct BrokerProgramDataEvidence {
  HRESULT verified = E_UNEXPECTED, located = E_UNEXPECTED;
  DWORD volume = 0, index_high = 0, index_low = 0, directory = 0;
  DWORD phase = 0, matches = 0, percent = 0, machine_environment = 0;
};

DWORD WriteBrokerProgramDataEvidence(const BrokerProgramDataEvidence& evidence) {
  const auto image = Image();
  const auto report = image.substr(0, image.find_last_of(L'\\')) + L"\\private-broker-programdata.bin";
  Handle output(CreateFileW(report.c_str(), FILE_WRITE_DATA | SYNCHRONIZE, 0, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (output.get() == INVALID_HANDLE_VALUE) return GetLastError();
  DWORD written = 0;
  if (!WriteFile(output.get(), &evidence, sizeof(evidence), &written, nullptr)) return GetLastError();
  return written == sizeof(evidence) ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
}

DWORD PrivateBrokerNetworkProbe(const wchar_t* expected_program_data) {
  HANDLE raw = nullptr;
  Require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw), "private-broker-self-token-query");
  Handle token(raw);
  DWORD contained = TRUE, bytes = 0;
  Require(GetTokenInformation(raw, TokenIsAppContainer, &contained, sizeof(contained), &bytes) && !contained,
      "private-broker-native-token", ERROR_ACCESS_DENIED);
  auto expected = RuntimeSid(), actual = User(raw);
  Require(EqualSid(expected.data(), actual.data()), "private-broker-private-identity", ERROR_ACCESS_DENIED);
  DWORD session = MAXDWORD;
  TOKEN_STATISTICS statistics{};
  Require(GetTokenInformation(raw, TokenSessionId, &session, sizeof(session), &bytes) && session == 0 &&
      GetTokenInformation(raw, TokenStatistics, &statistics, sizeof(statistics), &bytes),
      "private-broker-service-session", ERROR_ACCESS_DENIED);
  wchar_t expected_station[80]{}, actual_station[80]{};
  Require(std::swprintf(expected_station, std::size(expected_station), L"Service-0x%lx-%lx$",
      static_cast<DWORD>(statistics.AuthenticationId.HighPart), statistics.AuthenticationId.LowPart) > 0,
      "private-broker-station-name");
  const HWINSTA station = GetProcessWindowStation();
  USEROBJECTFLAGS flags{};
  Require(station && GetUserObjectInformationW(station, UOI_NAME, actual_station, sizeof(actual_station), &bytes) &&
      CompareStringOrdinal(actual_station, -1, expected_station, -1, TRUE) == CSTR_EQUAL &&
      GetUserObjectInformationW(station, UOI_FLAGS, &flags, sizeof(flags), &bytes) && !(flags.dwFlags & WSF_VISIBLE),
      "private-broker-private-noninteractive-station", ERROR_ACCESS_DENIED);
  BrokerProgramDataEvidence program_data;
  PWSTR verified = nullptr, located = nullptr;
  program_data.verified = SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DEFAULT, nullptr, &verified);
  CoTaskMemFree(verified);
  program_data.located = SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DONT_VERIFY, nullptr, &located);
  program_data.phase = 1;
  program_data.matches = located && expected_program_data &&
      CompareStringOrdinal(located, -1, expected_program_data, -1, TRUE) == CSTR_EQUAL;
  program_data.percent = located && std::wcschr(located, L'%');
  program_data.machine_environment =
      (GetEnvironmentVariableW(L"ProgramData", nullptr, 0) ? 1u : 0u) |
      (GetEnvironmentVariableW(L"ALLUSERSPROFILE", nullptr, 0) ? 2u : 0u) |
      (GetEnvironmentVariableW(L"SystemDrive", nullptr, 0) ? 4u : 0u);
  const DWORD location_receipt = WriteBrokerProgramDataEvidence(program_data);
  Require(SUCCEEDED(program_data.located) && program_data.matches,
      "private-broker-global-programdata-location",
      FAILED(program_data.located) ? HRESULT_CODE(program_data.located) : ERROR_INVALID_DATA);
  Check(location_receipt, "private-broker-programdata-location-evidence");
  Handle shared(CreateFileW(located, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  CoTaskMemFree(located);
  BY_HANDLE_FILE_INFORMATION info{};
  Require(shared.get() != INVALID_HANDLE_VALUE && GetFileInformationByHandle(shared.get(), &info) &&
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT),
      "private-broker-existing-programdata-pin");
  program_data.volume = info.dwVolumeSerialNumber;
  program_data.index_high = info.nFileIndexHigh;
  program_data.index_low = info.nFileIndexLow;
  program_data.directory = 1;
  program_data.phase = 2;
  Check(WriteBrokerProgramDataEvidence(program_data), "private-broker-programdata-evidence");
  HMODULE sockets = LoadLibraryW(L"ws2_32.dll");
  Require(sockets != nullptr, "private-broker-load-winsock");
#define BROKER_SOCKET_API(name) \
  const auto name = reinterpret_cast<decltype(&::name)>(GetProcAddress(sockets, #name)); \
  Require(name != nullptr, "private-broker-api-" #name, ERROR_PROC_NOT_FOUND)
  BROKER_SOCKET_API(WSAStartup); BROKER_SOCKET_API(WSACleanup);
  BROKER_SOCKET_API(socket); BROKER_SOCKET_API(closesocket); BROKER_SOCKET_API(bind);
  BROKER_SOCKET_API(listen); BROKER_SOCKET_API(connect); BROKER_SOCKET_API(accept);
  BROKER_SOCKET_API(getsockname); BROKER_SOCKET_API(send); BROKER_SOCKET_API(recv);
  BROKER_SOCKET_API(sendto); BROKER_SOCKET_API(recvfrom); BROKER_SOCKET_API(setsockopt);
#undef BROKER_SOCKET_API
  WSADATA data{};
  Require(WSAStartup(MAKEWORD(2, 2), &data) == 0, "private-broker-winsock-start");
  const DWORD timeout = 2000;
  for (int type : {SOCK_STREAM, SOCK_DGRAM}) {
    SOCKET server = socket(AF_INET, type, 0), client = socket(AF_INET, type, 0);
    Require(server != INVALID_SOCKET && client != INVALID_SOCKET, "private-broker-native-sockets");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    // Network-order 127.0.0.1, without an imported byte-order helper.
    reinterpret_cast<BYTE*>(&address.sin_addr)[0] = 127;
    reinterpret_cast<BYTE*>(&address.sin_addr)[3] = 1;
    Require(bind(server, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
        "private-broker-loopback-bind");
    int length = sizeof(address);
    Require(getsockname(server, reinterpret_cast<sockaddr*>(&address), &length) == 0,
        "private-broker-loopback-name");
    SOCKET reader = server;
    if (type == SOCK_STREAM) {
      Require(listen(server, 1) == 0 &&
          connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
          "private-broker-loopback-tcp-connect");
      reader = accept(server, nullptr, nullptr);
      Require(reader != INVALID_SOCKET, "private-broker-loopback-tcp-accept");
    }
    Require(setsockopt(reader, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0,
        "private-broker-receive-timeout");
    const char payload[] = "native-private-network";
    char received[sizeof(payload)]{};
    const int sent = type == SOCK_STREAM ? send(client, payload, sizeof(payload), 0) :
        sendto(client, payload, sizeof(payload), 0, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    Require(sent == static_cast<int>(sizeof(payload)), "private-broker-loopback-send");
    size_t offset = 0;
    do {
      const int got = type == SOCK_STREAM ? recv(reader, received + offset, static_cast<int>(sizeof(received) - offset), 0) :
          recvfrom(reader, received, sizeof(received), 0, nullptr, nullptr);
      Require(got > 0, "private-broker-loopback-receive");
      offset += static_cast<size_t>(got);
    } while (type == SOCK_STREAM && offset < sizeof(received));
    Require(offset == sizeof(payload) && std::memcmp(received, payload, sizeof(payload)) == 0,
        "private-broker-loopback-real-payload", ERROR_INVALID_DATA);
    if (reader != server) closesocket(reader);
    closesocket(client); closesocket(server);
  }
  WSACleanup(); FreeLibrary(sockets);
  return ERROR_SUCCESS;
}

void AppendBrokerDiagnostic(GuestLoaderTrace* trace, std::string_view line) {
  if (line.size() > sizeof(trace->tail) || trace->bytes > sizeof(trace->tail)) return;
  size_t discard = trace->bytes + line.size() > sizeof(trace->tail) ?
      trace->bytes + line.size() - sizeof(trace->tail) : 0;
  while (discard && discard < trace->bytes && trace->tail[discard - 1] != '\n') ++discard;
  const size_t kept = trace->bytes - discard;
  std::memmove(trace->tail, trace->tail + discard, kept);
  std::memcpy(trace->tail + kept, line.data(), line.size());
  trace->bytes = static_cast<DWORD>(kept + line.size());
}

void ObservePrivateBrokerQueryControls(const storage::ProtectedIdentity& identity,
    const storage::AuthorityLaunchSpec& original, GuestLoaderTrace* trace) {
  // Disposable diagnostic clones only. Retain the exact production token,
  // desktop, mitigations and default DACL; vary only explicit self access to
  // the process/initial thread/token. Full-access variants are isolated tests,
  // never admission policy or a fallback. The original result remains authoritative.
  const auto image = config.directory + L"\\guest-user32.exe";
  constexpr DWORD process_query = READ_CONTROL | PROCESS_QUERY_LIMITED_INFORMATION;
  constexpr DWORD thread_query = READ_CONTROL | THREAD_QUERY_LIMITED_INFORMATION;
  constexpr struct { const char* name; DWORD process, thread, token; } variants[] = {
      {"process-query", process_query, 0, 0}, {"thread-query", 0, thread_query, 0},
      {"both-query", process_query, thread_query, 0},
      {"process-all", PROCESS_ALL_ACCESS, 0, 0}, {"thread-all", 0, THREAD_ALL_ACCESS, 0},
      {"both-all", PROCESS_ALL_ACCESS, THREAD_ALL_ACCESS, 0},
      {"all-self", PROCESS_ALL_ACCESS, THREAD_ALL_ACCESS, TOKEN_ALL_ACCESS}};
  for (const auto& variant : variants) {
    DWORD status = ERROR_NOT_READY, exit = ERROR_NOT_READY, stopped = ERROR_NOT_READY;
    std::unique_ptr<storage::AuthorityLaunch> clone;
    try {
      auto spec = original;
      spec.executable = image.c_str(); spec.arguments = L"--private-broker-station";
      Check(storage::AuthorityLaunch::CreatePrivateBroker(identity, spec, &clone), "broker-query-control-create");
      const auto grant = [&](HANDLE object, DWORD mask) {
        PACL original_acl = nullptr;
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        Check(GetSecurityInfo(object, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION,
            nullptr, nullptr, &original_acl, nullptr, &descriptor), "broker-query-control-read");
        const Local release(descriptor);
        EXPLICIT_ACCESSW entry{};
        entry.grfAccessPermissions = mask;
        entry.grfAccessMode = GRANT_ACCESS;
        entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        entry.Trustee.ptstrName = static_cast<LPWSTR>(identity.sid());
        PACL updated = nullptr;
        Check(SetEntriesInAclW(1, &entry, original_acl, &updated), "broker-query-control-merge");
        const Local release_acl(updated);
        Check(SetSecurityInfo(object, SE_KERNEL_OBJECT,
            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
            nullptr, nullptr, updated, nullptr), "broker-query-control-write");
      };
      if (variant.process) grant(clone->process(), variant.process);
      if (variant.thread) {
        const Handle thread(OpenThread(READ_CONTROL | WRITE_DAC, FALSE, clone->main_thread_id()));
        Require(!!thread, "broker-query-control-thread");
        grant(thread.get(), variant.thread);
      }
      if (variant.token) {
        HANDLE raw = nullptr;
        Require(OpenProcessToken(clone->process(), READ_CONTROL | WRITE_DAC, &raw),
            "broker-query-control-token");
        const Handle token(raw);
        grant(token.get(), variant.token);
      }
      Check(clone->Resume(), "broker-query-control-resume");
      const ULONGLONG now = GetTickCount64();
      const DWORD remaining = now < config.worker_deadline ?
          static_cast<DWORD>(std::min<ULONGLONG>(3000, config.worker_deadline - now)) : 0;
      Require(WaitForSingleObject(clone->process(), remaining) == WAIT_OBJECT_0,
          "broker-query-control-wait", ERROR_TIMEOUT);
      Require(GetExitCodeProcess(clone->process(), &exit), "broker-query-control-exit");
      status = ERROR_SUCCESS;
    } catch (const Failure& failure) { status = failure.status; }
    catch (...) { status = ERROR_NOT_ENOUGH_MEMORY; }
    if (clone) stopped = clone->Stop(500);
    char line[192]{};
    const int length = std::snprintf(line, sizeof(line),
        "BROKER query control: variant=%s setup=%lu exit=0x%08lx stop=%lu\n",
        variant.name, status, exit, stopped);
    if (length > 0 && static_cast<size_t>(length) < sizeof(line))
      AppendBrokerDiagnostic(trace, {line, static_cast<size_t>(length)});
  }
}

struct BrokerNamespaceLease {
  Handle object;
  Local original;
  std::vector<std::vector<BYTE>> expected;
  bool dirty = false;

  static PACL Dacl(PSECURITY_DESCRIPTOR descriptor) {
    PACL acl = nullptr; BOOL present = FALSE, defaulted = FALSE;
    Require(GetSecurityDescriptorDacl(descriptor, &present, &acl, &defaulted) && present && acl,
        "broker-namespace-control-dacl", ERROR_INVALID_ACL);
    return acl;
  }
  static std::wstring Text(PSECURITY_DESCRIPTOR descriptor) {
    LPWSTR text = nullptr;
    Require(ConvertSecurityDescriptorToStringSecurityDescriptorW(descriptor, SDDL_REVISION_1,
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION |
        LABEL_SECURITY_INFORMATION, &text, nullptr), "broker-namespace-control-text");
    const Local release(text);
    return text;
  }
  void Grant(const storage::ProtectedIdentity& identity, DWORD mask) {
    const auto path = L"\\Sessions\\" + std::to_wstring(identity.session()) + L"\\BaseNamedObjects";
    DWORD opened = 0;
    object = OpenSessionDirectory(path, READ_CONTROL | WRITE_DAC | 0x0003, nullptr, &opened);
    Require(opened == 0 && object &&
        SessionObjectText(object.get(), ObjectTypeInformation) == L"Directory" &&
        SessionObjectText(object.get(), static_cast<OBJECT_INFORMATION_CLASS>(1)) == path,
        "broker-namespace-control-pin", ERROR_NOT_SAME_OBJECT);
    original = SessionObjectSecurity(object.get());
    PACL before = Dacl(original.get());
    ACL_SIZE_INFORMATION information{};
    Require(GetAclInformation(before, &information, sizeof(information), AclSizeInformation) &&
        information.AclBytesInUse <= 16384 && before->AceCount < 128,
        "broker-namespace-control-size", ERROR_INVALID_ACL);
    const DWORD capacity = information.AclBytesInUse +
        static_cast<DWORD>(offsetof(ACCESS_ALLOWED_ACE, SidStart)) + GetLengthSid(identity.sid());
    std::vector<DWORD> storage((capacity + sizeof(DWORD) - 1) / sizeof(DWORD));
    PACL updated = reinterpret_cast<PACL>(storage.data());
    Require(InitializeAcl(updated, capacity, before->AclRevision), "broker-namespace-control-initialize");
    for (DWORD i = 0; i < before->AceCount; ++i) {
      void* ace = nullptr;
      Require(GetAce(before, i, &ace) && AddAce(updated, before->AclRevision, MAXDWORD,
          ace, static_cast<ACE_HEADER*>(ace)->AceSize), "broker-namespace-control-copy");
    }
    Require(AddAccessAllowedAceEx(updated, before->AclRevision, 0, mask, identity.sid()),
        "broker-namespace-control-append");
    expected = SessionAclBytes(updated);
    const auto current = SessionObjectSecurity(object.get());
    Require(Text(current.get()) == Text(original.get()), "broker-namespace-control-recheck", ERROR_RETRY);
    SECURITY_DESCRIPTOR descriptor{};
    SECURITY_DESCRIPTOR_CONTROL control{}; DWORD revision = 0;
    constexpr WORD flags = SE_DACL_PROTECTED | SE_DACL_AUTO_INHERITED | SE_DACL_AUTO_INHERIT_REQ;
    Require(GetSecurityDescriptorControl(original.get(), &control, &revision) &&
        InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) &&
        SetSecurityDescriptorDacl(&descriptor, TRUE, updated, (control & SE_DACL_DEFAULTED) != 0) &&
        SetSecurityDescriptorControl(&descriptor, flags, static_cast<WORD>(control & flags)),
        "broker-namespace-control-descriptor");
    Require(SecuritySetter()(object.get(), DACL_SECURITY_INFORMATION, &descriptor) >= 0,
        "broker-namespace-control-grant", ERROR_ACCESS_DENIED);
    dirty = true;
    const auto installed = SessionObjectSecurity(object.get());
    Require(SessionAclBytes(Dacl(installed.get())) == expected,
        "broker-namespace-control-readback", ERROR_INVALID_ACL);
  }
  DWORD Restore() noexcept {
    if (!dirty) return ERROR_SUCCESS;
    try {
      const auto current = SessionObjectSecurity(object.get());
      // Never overwrite an independently changed shared namespace descriptor.
      if (SessionAclBytes(Dacl(current.get())) != expected) return ERROR_RETRY;
      if (SecuritySetter()(object.get(), DACL_SECURITY_INFORMATION, original.get()) < 0)
        return ERROR_ACCESS_DENIED;
      dirty = false;
      const auto restored = SessionObjectSecurity(object.get());
      return Text(restored.get()) == Text(original.get()) ? ERROR_SUCCESS : ERROR_INVALID_SECURITY_DESCR;
    } catch (const Failure& failure) { return failure.status; }
    catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
  }
  ~BrokerNamespaceLease() { if (dirty && Restore() != ERROR_SUCCESS) std::abort(); }
};

DWORD BrokerNamespaceProbe(const storage::ProtectedIdentity& identity,
    const storage::AuthorityLaunchSpec& original, bool mutex, bool logon_default = false) {
  const auto image = config.directory + (mutex ? L"\\guest-user32-late.exe" : L"\\guest-user32.exe");
  std::wstring arguments;
  if (mutex) {
    GUID unique{}; wchar_t text[40]{};
    Require(SUCCEEDED(CoCreateGuid(&unique)) && StringFromGUID2(unique, text, 40) > 0,
        "broker-namespace-probe-name", ERROR_GEN_FAILURE);
    arguments = L"--namespace-control=Local\\GesherBrokerNamespace-" + std::wstring(text);
  } else arguments = L"--private-broker-station";
  auto spec = original;
  spec.executable = image.c_str(); spec.arguments = arguments;
  std::unique_ptr<storage::AuthorityLaunch> clone;
  Check(storage::AuthorityLaunch::CreatePrivateBroker(identity, spec, &clone), "broker-namespace-probe-create");
  if (logon_default) {
    HANDLE raw = nullptr;
    Require(OpenProcessToken(clone->process(), TOKEN_QUERY | TOKEN_ADJUST_DEFAULT, &raw),
        "broker-logon-default-token");
    const Handle token(raw);
    struct { TOKEN_GROUPS groups; BYTE sid[SECURITY_MAX_SID_SIZE]; } logon{};
    DWORD bytes = 0;
    Require(GetTokenInformation(raw, TokenLogonSid, &logon, sizeof(logon), &bytes) &&
        logon.groups.GroupCount == 1 && bytes <= sizeof(logon) &&
        (logon.groups.Groups[0].Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID &&
        IsValidSid(logon.groups.Groups[0].Sid), "broker-logon-default-identity", ERROR_INVALID_SID);
    GetTokenInformation(raw, TokenDefaultDacl, nullptr, 0, &bytes);
    Require(bytes && bytes <= 65536, "broker-logon-default-dacl-size", ERROR_INVALID_DATA);
    std::vector<BYTE> storage(bytes);
    Require(GetTokenInformation(raw, TokenDefaultDacl, storage.data(), bytes, &bytes),
        "broker-logon-default-dacl");
    const auto* current = reinterpret_cast<const TOKEN_DEFAULT_DACL*>(storage.data());
    EXPLICIT_ACCESSW entry{};
    entry.grfAccessPermissions = GENERIC_ALL;
    entry.grfAccessMode = GRANT_ACCESS;
    entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entry.Trustee.ptstrName = static_cast<LPWSTR>(logon.groups.Groups[0].Sid);
    PACL updated = nullptr;
    Check(SetEntriesInAclW(1, &entry, current->DefaultDacl, &updated), "broker-logon-default-merge");
    const Local release(updated);
    TOKEN_DEFAULT_DACL replacement{updated};
    Require(SetTokenInformation(raw, TokenDefaultDacl, &replacement, sizeof(replacement)),
        "broker-logon-default-install");
  }
  Check(clone->Resume(), "broker-namespace-probe-resume");
  const ULONGLONG now = GetTickCount64();
  const DWORD remaining = now < config.worker_deadline ?
      static_cast<DWORD>(std::min<ULONGLONG>(3000, config.worker_deadline - now)) : 0;
  Require(WaitForSingleObject(clone->process(), remaining) == WAIT_OBJECT_0,
      "broker-namespace-probe-wait", ERROR_TIMEOUT);
  DWORD exit = ERROR_NOT_READY;
  Require(GetExitCodeProcess(clone->process(), &exit), "broker-namespace-probe-exit");
  Check(clone->Stop(500), "broker-namespace-probe-stop");
  return exit;
}

void ObservePrivateBrokerDefaults(const storage::ProtectedIdentity& identity,
    const storage::AuthorityLaunchSpec& original, GuestLoaderTrace* trace) {
  DWORD status = ERROR_NOT_READY, profile = ERROR_NOT_READY, logon = ERROR_NOT_READY;
  DWORD profile_logon = ERROR_NOT_READY, combined = ERROR_NOT_READY, restored = ERROR_NOT_READY;
  DWORD profile_create = ERROR_NOT_READY, profile_logon_create = ERROR_NOT_READY;
  DWORD temporary_cleanup = ERROR_NOT_READY;
  const auto temporary = config.directory + L"\\broker-profile-tmp";
  bool temporary_created = false;
  BrokerNamespaceLease lease;
  try {
    wchar_t windows[MAX_PATH]{};
    Require(GetWindowsDirectoryW(windows, MAX_PATH) != 0, "broker-profile-environment-windows");
    // An authority-owned fixture directory, never the interactive user's TEMP.
    PrivateDirectory(temporary, true);
    temporary_created = true;
    Check(container::Grant(temporary, identity.sid(), FILE_ALL_ACCESS, true),
        "broker-profile-environment-private-temp");
    std::vector<std::wstring> entries{L"SystemRoot=" + std::wstring(windows),
        L"WINDIR=" + std::wstring(windows), L"PATH=" + std::wstring(windows) + L"\\System32",
        L"TEMP=" + temporary, L"TMP=" + temporary};
    Check(identity.AppendProfileEnvironment(&entries), "broker-profile-environment");
    std::wstring environment;
    for (const auto& entry : entries) { environment += entry; environment.push_back(L'\0'); }
    environment.push_back(L'\0');
    auto profile_spec = original;
    profile_spec.environment = environment;
    profile = BrokerNamespaceProbe(identity, profile_spec, false);
    logon = BrokerNamespaceProbe(identity, original, false, true);
    profile_logon = BrokerNamespaceProbe(identity, profile_spec, false, true);
    if (profile != ERROR_SUCCESS || logon != ERROR_SUCCESS || profile_logon != ERROR_SUCCESS) {
      lease.Grant(identity, 0x000c);
      combined = BrokerNamespaceProbe(identity, original, false, true);
      profile_create = BrokerNamespaceProbe(identity, profile_spec, false);
      profile_logon_create = BrokerNamespaceProbe(identity, profile_spec, false, true);
      restored = lease.Restore();
      Check(restored, "broker-logon-namespace-restore");
    }
    status = ERROR_SUCCESS;
  } catch (const Failure& failure) { status = failure.status; }
  catch (...) { status = ERROR_NOT_ENOUGH_MEMORY; }
  if (lease.dirty) restored = lease.Restore();
  if (temporary_created)
    temporary_cleanup = RemoveDirectoryW(temporary.c_str()) ? ERROR_SUCCESS : GetLastError();
  char line[384]{};
  const int length = std::snprintf(line, sizeof(line),
      "BROKER default control: setup=%lu profile-env=0x%08lx logon-default=0x%08lx "
      "profile-plus-logon=0x%08lx logon-plus-create=0x%08lx profile-plus-create=0x%08lx "
      "profile-logon-create=0x%08lx restore=%lu temp-cleanup=%lu\n", status, profile, logon,
      profile_logon, combined, profile_create, profile_logon_create, restored, temporary_cleanup);
  if (length > 0 && static_cast<size_t>(length) < sizeof(line))
    AppendBrokerDiagnostic(trace, {line, static_cast<size_t>(length)});
}

void ObservePrivateBrokerNamespace(const storage::ProtectedIdentity& identity,
    const storage::AuthorityLaunchSpec& original, GuestLoaderTrace* trace) {
  for (DWORD mask : {0x0004u, 0x000cu}) {
    DWORD status = ERROR_NOT_READY, before = ERROR_NOT_READY, after = ERROR_NOT_READY;
    DWORD user32 = ERROR_NOT_READY, restored = ERROR_NOT_READY, final_mutex = ERROR_NOT_READY;
    BrokerNamespaceLease lease;
    try {
      before = BrokerNamespaceProbe(identity, original, true);
      lease.Grant(identity, mask);
      after = BrokerNamespaceProbe(identity, original, true);
      user32 = BrokerNamespaceProbe(identity, original, false);
      restored = lease.Restore();
      Check(restored, "broker-namespace-control-restore");
      final_mutex = BrokerNamespaceProbe(identity, original, true);
      status = ERROR_SUCCESS;
    } catch (const Failure& failure) { status = failure.status; }
    catch (...) { status = ERROR_NOT_ENOUGH_MEMORY; }
    if (lease.dirty) restored = lease.Restore();
    char line[256]{};
    const int length = std::snprintf(line, sizeof(line),
        "BROKER namespace control: grant=0x%08lx setup=%lu mutex-before=%lu mutex-after=%lu "
        "user32=0x%08lx restore=%lu mutex-restored=%lu\n",
        mask, status, before, after, user32, restored, final_mutex);
    if (length > 0 && static_cast<size_t>(length) < sizeof(line))
      AppendBrokerDiagnostic(trace, {line, static_cast<size_t>(length)});
    if (status != ERROR_SUCCESS || user32 == ERROR_SUCCESS) break;
  }
}

void PrivateBrokerNetwork(const storage::ProtectedIdentity& identity, PSID capability,
                          PSID desktop_user, GuestLoaderTrace* trace) {
  HANDLE raw_job = nullptr;
  Check(storage::CreateProtectedOwnerJob(&raw_job), "private-broker-owned-session-zero-job");
  const Handle broker_job(raw_job);
  wchar_t windows[MAX_PATH]{};
  Require(GetWindowsDirectoryW(windows, MAX_PATH) != 0, "private-broker-windows-directory");
  std::vector<std::wstring> machine_environment{L"SystemRoot=" + std::wstring(windows)};
  Check(storage::AppendWindowsMachineEnvironment(&machine_environment), "private-broker-machine-environment");
  std::wstring environment;
  for (const auto& entry : machine_environment) { environment += entry; environment.push_back(L'\0'); }
  environment.push_back(L'\0');
  PWSTR program_data = nullptr;
  const HRESULT located = SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DONT_VERIFY, nullptr, &program_data);
  Require(SUCCEEDED(located) && program_data, "system-global-programdata-location",
      FAILED(located) ? HRESULT_CODE(located) : ERROR_INVALID_DATA);
  const std::wstring expected_program_data(program_data);
  CoTaskMemFree(program_data);
  Handle shared(CreateFileW(expected_program_data.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  BY_HANDLE_FILE_INFORMATION expected{};
  Require(shared.get() != INVALID_HANDLE_VALUE && GetFileInformationByHandle(shared.get(), &expected) &&
      (expected.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(expected.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT),
      "system-existing-programdata-pin");
  BrokerProgramDataEvidence initial;
  const auto report = config.directory + L"\\private-broker-programdata.bin";
  {
    const Local descriptor = Security(true);
    SECURITY_ATTRIBUTES security{sizeof(security), descriptor.get(), FALSE};
    Handle output(CreateFileW(report.c_str(), FILE_WRITE_DATA, FILE_SHARE_READ, &security,
        CREATE_NEW, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    DWORD written = 0;
    Require(output.get() != INVALID_HANDLE_VALUE && WriteFile(output.get(), &initial, sizeof(initial), &written, nullptr) &&
        written == sizeof(initial), "system-programdata-evidence-create");
  }
  Check(container::Grant(report, identity.sid(), FILE_WRITE_DATA | SYNCHRONIZE, false),
      "private-broker-programdata-evidence-only-write");
  const std::wstring broker_arguments = L"--private-broker-network-probe " + Quote(expected_program_data);
  storage::AuthorityLaunchSpec spec{config.image.c_str(), config.directory.c_str(),
      broker_arguments, environment, {}, identity.sid(), identity.session(),
      nullptr, broker_job.get()};
  // Exercise the identical production private-broker launch with tiny native
  // controls before the MSVC fixture. These images have no CRT dependency,
  // distinguishing Windows DLL startup from the witness's own C++ startup.
  for (const auto* name : {L"guest-kernel32.exe", L"guest-user32.exe"}) {
    const auto image = config.directory + L"\\" + name;
    auto loader_spec = spec;
    loader_spec.executable = image.c_str(); loader_spec.arguments = L"--private-broker-station";
    Check(container::Grant(image, identity.sid(), FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, false),
        "private-broker-loader-image-access");
    std::unique_ptr<storage::AuthorityLaunch> loader;
    const char* loader_stage = nullptr;
    Check(storage::AuthorityLaunch::CreatePrivateBroker(identity, loader_spec, &loader, &loader_stage),
        loader_stage ? loader_stage : "private-broker-loader-create");
    Check(loader->Resume(), "private-broker-loader-resume");
    Require(WaitForSingleObject(loader->process(), 10000) == WAIT_OBJECT_0,
        "private-broker-loader-wait", ERROR_TIMEOUT);
    DWORD code = ERROR_INVALID_DATA;
    Require(GetExitCodeProcess(loader->process(), &code), "private-broker-loader-exit");
    if (code == 0xc0000142 && config.lowbox_iat_trace &&
        std::wstring_view(name) == L"guest-user32.exe") {
      // Diagnose only disposable copies through the unchanged native broker
      // launch. Preserve the failed eager-import result as the contract result.
      // In particular, the debugger and late import are never a launch fallback.
      ObserveGuestLoaderTrace(identity.token(), spec, *loader, identity.sid(), capability,
          desktop_user, trace, false, &identity);
      GuestLoaderTrace gdi{};
      ObserveGuestLoaderTrace(identity.token(), spec, *loader, identity.sid(), capability,
          desktop_user, &gdi, true, &identity);
      AppendGdiTrace(gdi, trace);
      ObservePrivateBrokerQueryControls(identity, spec, trace);
      ObservePrivateBrokerNamespace(identity, spec, trace);
      ObservePrivateBrokerDefaults(identity, spec, trace);
    }
    Check(code, std::wstring_view(name) == L"guest-kernel32.exe" ?
        "private-broker-kernel32-initialization" : "private-broker-user32-initialization");
  }
  std::unique_ptr<storage::AuthorityLaunch> broker;
  const char* stage = nullptr;
  Check(storage::AuthorityLaunch::CreatePrivateBroker(identity, spec, &broker, &stage), stage ? stage : "private-broker-create");
  DWORD broker_session = MAXDWORD, unchanged_session = 0, token_bytes = 0;
  Require(ProcessIdToSessionId(broker->pid(), &broker_session) && broker_session == 0 &&
      GetTokenInformation(identity.token(), TokenSessionId, &unchanged_session, sizeof(unchanged_session), &token_bytes) &&
      unchanged_session == config.session && unchanged_session != broker_session,
      "private-broker-only-copied-token-moves-session", ERROR_ACCESS_DENIED);
  BOOL own_job = FALSE, desktop_job = TRUE;
  Require(IsProcessInJob(broker->process(), broker_job.get(), &own_job) && own_job &&
      IsProcessInJob(broker->process(), service_job.get(), &desktop_job) && !desktop_job,
      "private-broker-separate-closed-job", ERROR_ACCESS_DENIED);
  // Verify the production process object is closed to ordinary desktop control.
  HANDLE desktop_raw = nullptr;
  Require(WTSQueryUserToken(identity.session(), &desktop_raw), "private-broker-desktop-token");
  Handle desktop(desktop_raw);
  HANDLE ordinary_raw = nullptr;
  Require(CreateRestrictedToken(desktop_raw, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr,
      0, nullptr, &ordinary_raw), "private-broker-desktop-disable-privileges");
  Handle ordinary(ordinary_raw);
  Require(ImpersonateLoggedOnUser(ordinary_raw), "private-broker-desktop-impersonation");
  HANDLE opened = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_VM_WRITE, FALSE, broker->pid());
  const DWORD denied = GetLastError();
  if (!RevertToSelf()) std::abort();
  if (opened) CloseHandle(opened);
  Require(!opened && denied == ERROR_ACCESS_DENIED, "private-broker-desktop-control-denied", denied);
  Check(broker->Resume(), "private-broker-resume");
  Require(WaitForSingleObject(broker->process(), 10000) == WAIT_OBJECT_0, "private-broker-network-probe-wait", ERROR_TIMEOUT);
  DWORD exit = ERROR_INVALID_DATA;
  Require(GetExitCodeProcess(broker->process(), &exit), "private-broker-network-probe-exit");
  Check(storage::StopProtectedOwnerJob(broker_job.get()), "private-broker-job-fully-stopped");
  const auto captured = Read(report, sizeof(BrokerProgramDataEvidence));
  Require(captured.size() == sizeof(BrokerProgramDataEvidence), "private-broker-programdata-evidence-size");
  BrokerProgramDataEvidence evidence;
  std::memcpy(&evidence, captured.data(), sizeof(evidence));
  char receipt[256]{};
  const int used = std::snprintf(receipt, sizeof(receipt),
      "Private broker ProgramData: exit=%lu phase=%lu default=0x%08lx dont_verify=0x%08lx match=%lu percent=%lu machine_env=%lu directory=%lu\n",
      exit, evidence.phase, static_cast<DWORD>(evidence.verified), static_cast<DWORD>(evidence.located),
      evidence.matches, evidence.percent, evidence.machine_environment, evidence.directory);
  Require(used > 0 && static_cast<size_t>(used) < sizeof(receipt), "private-broker-programdata-receipt");
  AppendBrokerDiagnostic(trace, std::string_view(receipt, static_cast<size_t>(used)));
  std::fputs(receipt, stdout);
  Check(exit, "private-broker-network-probe");
  Require(SUCCEEDED(evidence.located) && evidence.phase == 2 && evidence.matches == 1 &&
      evidence.machine_environment == 7 && evidence.directory == 1 &&
      evidence.volume == expected.dwVolumeSerialNumber && evidence.index_high == expected.nFileIndexHigh &&
      evidence.index_low == expected.nFileIndexLow,
      "private-broker-same-system-global-programdata-object", ERROR_INVALID_DATA);
  std::puts("PASS: actual session-zero private broker station/job and native TCP/UDP payloads; apps retain selected WTS session");
}
