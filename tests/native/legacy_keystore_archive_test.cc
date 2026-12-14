// Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0
#include "legacy_keystore_archive.h"

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <userenv.h>
#include <winioctl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Bytes = std::vector<unsigned char>;
constexpr wchar_t kStore[] = L".gesher-keystore";
constexpr wchar_t kLock[] = L".gesher-keystore.lock";

void Check(bool result, const char* operation) {
  if (!result) throw std::runtime_error(operation);
}
struct Handle {
  HANDLE value = INVALID_HANDLE_VALUE;
  ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct Local {
  void* value = nullptr;
  ~Local() { if (value) LocalFree(value); }
};

Bytes Read(const fs::path& path) {
  std::ifstream file(path, std::ios::binary);
  Check(file.good(), "open exact fixture file");
  return Bytes(std::istreambuf_iterator<char>(file), {});
}
void Write(const fs::path& path, const Bytes& data) {
  std::ofstream file(path, std::ios::binary);
  Check(file.good(), "create fixture file");
  file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
  file.close();
  Check(file.good(), "write exact fixture bytes");
}
void U32(Bytes& output, uint32_t value) {
  for (int bit : {24, 16, 8, 0}) output.push_back(static_cast<unsigned char>(value >> bit));
}
void Utf(Bytes& output, std::string_view value) {
  output.push_back(0);
  output.push_back(static_cast<unsigned char>(value.size()));
  output.insert(output.end(), value.begin(), value.end());
}
void Blob(Bytes& output, const Bytes& value) {
  U32(output, static_cast<uint32_t>(value.size()));
  output.insert(output.end(), value.begin(), value.end());
}
void Record(Bytes& output, std::string_view alias, unsigned char kind, int flag,
            const Bytes& key, const std::vector<Bytes>& certificates) {
  Utf(output, alias);
  output.push_back(kind);
  U32(output, 0x00010203);
  U32(output, 0x04050607);
  Utf(output, kind == 1 ? "AES" : kind == 2 ? "RSA" : "");
  if (flag >= 0) output.push_back(static_cast<unsigned char>(flag));
  Blob(output, key);
  U32(output, static_cast<uint32_t>(certificates.size()));
  for (const auto& certificate : certificates) Blob(output, certificate);
}
Bytes Store(bool gks1, bool raw, bool malformed = false) {
  // Synthetic key/certificate frames. The JVM fixture separately checks
  // real X.509 decoding and lookup through the production provider.
  Bytes data;
  U32(data, gks1 ? 0x474b5331 : 0x474b5332);
  U32(data, gks1 ? 3 : 4);
  const int legacy = gks1 ? -1 : raw ? 1 : 2;
  Record(data, "old-secret", 1, legacy, raw ? Bytes{0xa1, 0xa2, 0xa3} : Bytes{}, {});
  Record(data, "old-private", 2, legacy, raw ? Bytes{0xb1, 0xb2} : Bytes{}, {{0x31, 0x32}, {0x33}});
  Record(data, "certificate", 3, gks1 ? -1 : 0, malformed ? Bytes{0xc1} : Bytes{}, {{0x41, 0x42}});
  if (!gks1) Record(data, "modern", 1, 0, {0xd1, 0xd2}, {});
  return data;
}
Bytes ScrubbedGks1() {
  Bytes data;
  U32(data, 0x474b4131);
  U32(data, 3);
  Record(data, "old-secret", 1, 2, {}, {});
  Record(data, "old-private", 2, 2, {}, {{0x31, 0x32}, {0x33}});
  Record(data, "certificate", 3, 0, {}, {{0x41, 0x42}});
  return data;
}
Bytes ArchiveStore() {
  Bytes data = Store(false, false);
  data[2] = 0x41; data[3] = 0x31;  // GKA1, unambiguous archival metadata.
  return data;
}
Bytes MainStore(uint32_t magic, bool unknown) {
  Bytes data;
  U32(data, magic);
  if (magic >= 0x474b5333) data.insert(data.end(), 16, 0);
  U32(data, 2);
  Utf(data, unknown ? "unknown" : "authorized"); data.push_back(1);
  U32(data, 1); U32(data, 2); Utf(data, "AES");
  if (magic == 0x474b5336) data.push_back(0);
  Blob(data, unknown ? Bytes{0xf1, 0xe2, 0xd3, 0xc4, 0xb5, 0xa6} : Bytes{1, 2, 3, 4, 5, 6}); U32(data, 0);
  data.push_back(unknown ? 0 : 1);
  if (!unknown) {
    data.insert(data.end(), 16, 0);  // Key ID.
    U32(data, 256); U32(data, 0); U32(data, 3);
    for (unsigned list = 0; list < (magic >= 0x474b5334 ? 5u : 3u); ++list) U32(data, 0);
    data.insert(data.end(), {1, 0, 0, 0});  // Randomized and three absent dates.
    if (magic >= 0x474b5335) U32(data, 0xffffffff);
  }
  Utf(data, "trusted"); data.push_back(3);
  U32(data, 3); U32(data, 4); Utf(data, "");
  if (magic == 0x474b5336) data.push_back(0);
  Blob(data, {}); U32(data, 1); Blob(data, {0x41, 0x42}); data.push_back(0);
  return data;
}
Bytes MainMixedStore(uint32_t magic) {
  auto unknown = MainStore(magic, true);
  const auto known = MainStore(magic, false);
  Bytes marker; Utf(marker, "trusted");
  auto unknown_end = std::search(unknown.begin(), unknown.end(), marker.begin(), marker.end());
  auto known_end = std::search(known.begin(), known.end(), marker.begin(), marker.end());
  Check(unknown_end != unknown.end() && known_end != known.end(), "locate exact trusted fixture entry");
  const size_t header = magic >= 0x474b5333 ? 24 : 8;
  const size_t position = static_cast<size_t>(unknown_end - unknown.begin());
  unknown.insert(unknown.begin() + position, known.begin() + header, known_end);
  unknown[header - 1] = 3;
  return unknown;
}
uint32_t Migrate(const fs::path& data, const fs::path& archive, char16_t tag) {
  const char* phase = "begin";
  const uint32_t result = gesher::keystore::ArchiveLegacy(data.u16string(), archive.u16string(),
      std::u16string(64, tag), &phase);
  if (result != ERROR_SUCCESS) std::printf("ArchiveLegacy phase=%s Win32 %lu\n", phase, static_cast<unsigned long>(result));
  return result;
}
fs::path ExactArchive(const fs::path& archive, wchar_t tag, const Bytes& expected) {
  const fs::path bucket = archive / std::wstring(64, tag);
  fs::path file;
  for (const auto& entry : fs::directory_iterator(bucket)) {
    Check(file.empty(), "one immutable archive for the same original");
    Check(entry.is_regular_file() && entry.path().extension() == L".gks", "only archive payload present");
    file = entry.path();
  }
  Check(!file.empty() && Read(file) == expected, "exact original bytes retained");
  return file;
}
void ArchivedContains(const fs::path& archive, const Bytes& expected) {
  const auto bucket = archive / std::wstring(64, L'0');
  bool found = false;
  for (const auto& item : fs::directory_iterator(bucket)) {
    if (item.path().extension() == L".gks" && Read(item.path()) == expected) found = true;
  }
  Check(found, "family original bytes retained in protected archive");
}
bool HasArchive(const fs::path& archive, wchar_t tag) {
  return fs::exists(archive / std::wstring(64, tag));
}

std::wstring CurrentUserSid() {
  Handle token;
  Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value), "open fixture token");
  DWORD size = 0;
  GetTokenInformation(token.value, TokenUser, nullptr, 0, &size);
  std::vector<unsigned char> info(size);
  Check(GetTokenInformation(token.value, TokenUser, info.data(), size, &size), "read fixture token");
  Local sid;
  Check(ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(info.data())->User.Sid,
      reinterpret_cast<wchar_t**>(&sid.value)), "format fixture SID");
  return static_cast<wchar_t*>(sid.value);
}
class DenyNewFiles {
 public:
  explicit DenyNewFiles(const fs::path& path) : path_(path) {
    const std::wstring user = CurrentUserSid();
    const std::wstring sddl = L"D:P(D;;0x2;;;" + user + L")(A;;FA;;;" + user + L")(A;;FA;;;SY)";
    Local descriptor;
    Check(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
        reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value), nullptr), "build restricted test ACL");
    constexpr SECURITY_INFORMATION query = DACL_SECURITY_INFORMATION;
    DWORD size = 0;
    GetFileSecurityW(path_.c_str(), query, nullptr, 0, &size);
    original_.resize(size);
    Check(GetFileSecurityW(path_.c_str(), query, original_.data(), size, &size), "save fixture ACL");
    Check(SetFileSecurityW(path_.c_str(), query | PROTECTED_DACL_SECURITY_INFORMATION, descriptor.value),
          "deny new files in fixture");
  }
  ~DenyNewFiles() { SetFileSecurityW(path_.c_str(), DACL_SECURITY_INFORMATION, original_.data()); }
 private:
  fs::path path_;
  Bytes original_;
};

void Junction(const fs::path& link, const fs::path& target) {
  Check(fs::create_directory(link), "create owned junction directory");
  Handle file{CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
  Check(file.value != INVALID_HANDLE_VALUE, "open owned junction directory");
  const std::wstring native = L"\\??\\" + target.wstring(), print = target.wstring();
  struct Header {
    DWORD tag;
    WORD length, reserved, substitute_offset, substitute_length, print_offset, print_length;
  } header{IO_REPARSE_TAG_MOUNT_POINT, 0, 0, 0, static_cast<WORD>(native.size() * sizeof(wchar_t)),
      static_cast<WORD>((native.size() + 1) * sizeof(wchar_t)),
      static_cast<WORD>(print.size() * sizeof(wchar_t))};
  const size_t bytes = sizeof(header) + (native.size() + print.size() + 2) * sizeof(wchar_t);
  header.length = static_cast<WORD>(bytes - 8);
  Bytes buffer(bytes);
  std::memcpy(buffer.data(), &header, sizeof(header));
  auto names = std::span(buffer).subspan(sizeof(header));
  std::memcpy(names.data(), native.c_str(), header.substitute_length);
  std::memcpy(names.subspan(header.print_offset).data(), print.c_str(), header.print_length);
  DWORD returned = 0;
  Check(DeviceIoControl(file.value, FSCTL_SET_REPARSE_POINT, buffer.data(),
      static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr), "create actual junction");
}

struct Profile {
  std::wstring name;
  PSID sid = nullptr;
  explicit Profile(wchar_t role) : name(L"Gesher.KeyArchiveTest." + std::to_wstring(GetCurrentProcessId()) +
      L"." + std::to_wstring(GetTickCount64()) + role) {
    Check(SUCCEEDED(CreateAppContainerProfile(name.c_str(), name.c_str(), name.c_str(), nullptr, 0, &sid)) && sid,
          "create disposable AppContainer profile");
  }
  ~Profile() { FreeSid(sid); DeleteAppContainerProfile(name.c_str()); }
};

struct LowboxProcess {
  Handle process, thread;
  LowboxProcess(const Profile& profile, const fs::path& image, std::wstring arguments = {}) {
    SECURITY_CAPABILITIES capabilities{profile.sid, nullptr, 0, 0};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    Bytes attributes(size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    Check(InitializeProcThreadAttributeList(list, 1, 0, &size), "prepare lowbox process attributes");
    struct AttributeList {
      LPPROC_THREAD_ATTRIBUTE_LIST value;
      ~AttributeList() { DeleteProcThreadAttributeList(value); }
    } release{list};
    Check(UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
        &capabilities, sizeof(capabilities), nullptr, nullptr), "set actual AppContainer SID");
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = list;
    PROCESS_INFORMATION child{};
    std::wstring command = L"\"" + image.wstring() + L"\" " + arguments;
    Check(CreateProcessW(image.c_str(), command.data(), nullptr, nullptr, FALSE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, nullptr, nullptr, &startup.StartupInfo, &child),
        "create actual suspended AppContainer");
    process.value = child.hProcess;
    thread.value = child.hThread;
  }
  ~LowboxProcess() {
    TerminateProcess(process.value, 0);
    WaitForSingleObject(process.value, 2000);
  }
};

void LowboxDenied(const fs::path& image, const fs::path& archive) {
  const Profile other(L'R');
  const LowboxProcess child(other, image);
  Handle primary, tested;
  Check(OpenProcessToken(child.process.value, TOKEN_QUERY | TOKEN_DUPLICATE, &primary.value),
        "own exact lowbox token");
  DWORD lowbox = 0, used = 0;
  Check(GetTokenInformation(primary.value, TokenIsAppContainer, &lowbox, sizeof(lowbox), &used) &&
      lowbox == 1, "verify actual AppContainer token");
  Check(DuplicateTokenEx(primary.value, TOKEN_QUERY | TOKEN_IMPERSONATE, nullptr,
      SecurityImpersonation, TokenImpersonation, &tested.value), "duplicate exact lowbox token for access test");
  Check(SetThreadToken(nullptr, tested.value), "apply exact lowbox token to archive open");
  const HANDLE read = CreateFileW(archive.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  const DWORD read_error = GetLastError();
  const HANDLE write_dacl = CreateFileW(archive.c_str(), WRITE_DAC, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  const DWORD dacl_error = GetLastError();
  const bool reverted = RevertToSelf() != FALSE;
  Handle received_read{read}, received_dacl{write_dacl};
  Check(reverted, "restore test owner token");
  Check(read == INVALID_HANDLE_VALUE && read_error == ERROR_ACCESS_DENIED, "lowbox cannot read legacy archive");
  Check(write_dacl == INVALID_HANDLE_VALUE && dacl_error == ERROR_ACCESS_DENIED, "same-user lowbox cannot change archive DACL");
  Check(!Read(archive).empty(), "actual trusted host can still read archived bytes");
}

void Grant(const fs::path& path, PSID sid, DWORD access, DWORD inheritance = NO_INHERITANCE) {
  Local descriptor;
  PACL current = nullptr;
  std::wstring native = path.wstring();
  Check(GetNamedSecurityInfoW(native.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
      &current, nullptr, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value)) == ERROR_SUCCESS,
      "read owned fixture ACL");
  EXPLICIT_ACCESSW entry{};
  entry.grfAccessPermissions = access;
  entry.grfAccessMode = GRANT_ACCESS;
  entry.grfInheritance = inheritance;
  BuildTrusteeWithSidW(&entry.Trustee, sid);
  Local dacl;
  Check(SetEntriesInAclW(1, &entry, current, reinterpret_cast<PACL*>(&dacl.value)) == ERROR_SUCCESS,
        "prepare explicit test lowbox grant");
  Check(SetNamedSecurityInfoW(native.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
      static_cast<PACL>(dacl.value), nullptr) == ERROR_SUCCESS, "grant fixture lowbox");
}

void PrivateLowboxCannotMigrateDirectly(const fs::path& image, const fs::path& test_root,
                                        const Bytes& original) {
  const Profile writer(L'W');
  Local label;
  Check(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"S:(ML;OICI;NW;;;LW)",
      SDDL_REVISION_1, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&label.value), nullptr),
      "prepare same low mandatory label as private runtime");
  SECURITY_ATTRIBUTES security{sizeof(security), label.value, FALSE};
  Check(CreateDirectoryW(test_root.c_str(), &security), "create private host's low-labeled tree");
  using fs::path;
  const path data = test_root / L"data", system = test_root / L"system", archive = system / L"archive";
  fs::create_directory(data);
  fs::create_directory(system);
  Write(data / kStore, original);
  Grant(image, writer.sid, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE);
  Grant(test_root.parent_path(), writer.sid, FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE);
  Grant(test_root, writer.sid, FILE_ALL_ACCESS, SUB_CONTAINERS_AND_OBJECTS_INHERIT);
  const LowboxProcess child(writer, image,
      L"--private-direct-probe \"" + data.wstring() + L"\" \"" + archive.wstring() + L"\"");
  Check(ResumeThread(child.thread.value) != DWORD(-1), "start actual private lowbox probe");
  Check(WaitForSingleObject(child.process.value, 15000) == WAIT_OBJECT_0,
        "wait for bounded private lowbox probe");
  DWORD code = 0;
  Check(GetExitCodeProcess(child.process.value, &code), "read exact private lowbox exit");
  Check(code == ERROR_ACCESS_DENIED && Read(data / kStore) == original && !fs::exists(archive),
        "private lowbox cannot migrate directly or alter original records");
  std::puts("PASS actual same-user lowbox can open its granted data and cannot migrate directly");
}
}  // namespace

int wmain(int argc, wchar_t** argv) try {
  if (argc == 4 && std::wstring_view(argv[1]) == L"--private-direct-probe") {
    Handle token;
    Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value), "private writer token");
    DWORD lowbox = 0, used = 0;
    Check(GetTokenInformation(token.value, TokenIsAppContainer, &lowbox, sizeof(lowbox), &used) &&
        lowbox == 1, "private writer really is an AppContainer");
    const fs::path data = argv[2];
    Check(Read(data / kStore) == Store(true, true), "private lowbox can read exact granted fixture file");
    return static_cast<int>(Migrate(data, argv[3], u'9'));
  }
  Check(argc == 2, "pass one owned scratch directory");
  const fs::path root = fs::absolute(argv[1]);
  const fs::path system = root / L"system";
  fs::create_directories(system);
  const fs::path archive = system / L"legacy-key-archive";
  auto data = [&](std::wstring_view name) {
    const fs::path path = root / name;
    Check(fs::create_directory(path), "create isolated fixture data directory");
    return path;
  };

  const Bytes old = Store(true, true), mixed = Store(false, true);
  const fs::path first = data(L"gks1");
  Write(first / kStore, old);
  Check(Migrate(first, archive, u'1') == ERROR_SUCCESS, "archive GKS1");
  Check(Read(first / kStore) == ScrubbedGks1(), "GKS1 preserves exact aliases and certificate frames");
  const fs::path original = ExactArchive(archive, L'1', old);
  Check(Migrate(first, archive, u'1') == ERROR_SUCCESS, "GKS1 migration is idempotent");
  Check(ExactArchive(archive, L'1', old) == original, "idempotent run retains existing archive entry");
  std::puts("PASS GKS1 exact history and idempotent scrub");

  const fs::path second = data(L"mixed");
  Write(second / kStore, mixed);
  Check(Migrate(second, archive, u'2') == ERROR_SUCCESS, "archive legacy flag in GKS2");
  Check(Read(second / kStore) == ArchiveStore(), "mixed store preserves modern raw and old metadata");
  ExactArchive(archive, L'2', mixed);
  std::puts("PASS mixed GKS2 legacy and modern isolation");

  const fs::path modern = data(L"modern"), missing = data(L"missing");
  const fs::path modern_file = modern / kStore;
  Write(modern_file, ArchiveStore());
  Check(SetFileAttributesW(modern_file.c_str(), FILE_ATTRIBUTE_READONLY), "create real read-only store");
  uint32_t status = Migrate(modern, archive, u'3');
  Check(SetFileAttributesW(modern_file.c_str(), FILE_ATTRIBUTE_NORMAL), "restore fixture write attribute");
  Check(status == ERROR_SUCCESS && !fs::exists(modern / kLock) && !HasArchive(archive, L'3') &&
      Read(modern_file) == ArchiveStore(), "modern read-only store incurs no writes");
  {
    const DenyNewFiles read_only(missing);
    Check(Migrate(missing, archive, u'4') == ERROR_SUCCESS && !fs::exists(missing / kLock),
          "missing store incurs no writes in directory that denies file creation");
  }
  std::puts("PASS modern read-only and absent store no-op");

  const fs::path encrypted = data(L"encrypted");
  // The migration service does not possess or authenticate the app's DPAPI
  // identity. It must leave opaque envelopes for the provider to authenticate.
  const Bytes envelope{0x47, 0x4b, 0x50, 0x31, 1, 2, 3, 4};
  Write(encrypted / kStore, envelope);
  Check(Migrate(encrypted, archive, u'9') == ERROR_SUCCESS &&
      Read(encrypted / kStore) == envelope && !fs::exists(encrypted / kLock),
      "GKP1 remains opaque to legacy archival");
  const Bytes empty_envelope{0x47, 0x4b, 0x50, 0x31};
  Write(encrypted / kStore, empty_envelope);
  Check(Migrate(encrypted, archive, u'9') != ERROR_SUCCESS &&
      Read(encrypted / kStore) == empty_envelope, "reject empty GKP1 envelope");

  for (uint32_t magic = 0x474b5332; magic <= 0x474b5336; ++magic) {
    const char16_t tag = static_cast<char16_t>(u'a' + magic - 0x474b5332);
    const auto valid = data((L"main-known-" + std::to_wstring(magic)).c_str());
    const auto known = MainStore(magic, false);
    Write(valid / kStore, known);
    Check(Migrate(valid, archive, u'a') == ERROR_SUCCESS && Read(valid / kStore) == known &&
        !fs::exists(valid / kLock), "modern explicit authorizations remain unchanged");
    const auto legacy = data((L"main-unknown-" + std::to_wstring(magic)).c_str());
    const auto raw = MainMixedStore(magic);
    Write(legacy / kStore, raw);
    Check(Migrate(legacy, archive, tag) == ERROR_SUCCESS, "archive unknown modern authorization");
    const auto scrubbed = Read(legacy / kStore);
    Check(scrubbed.size() > 24 && scrubbed[0] == 0x47 && scrubbed[1] == 0x4b &&
        scrubbed[2] == 0x53 && scrubbed[3] == 0x36, "modern unknown becomes GKS6 metadata");
    const Bytes raw_key{0xf1, 0xe2, 0xd3, 0xc4, 0xb5, 0xa6};
    Check(std::search(scrubbed.begin(), scrubbed.end(), raw_key.begin(), raw_key.end()) == scrubbed.end(),
        "unknown key bytes removed from visible modern store");
    const Bytes authorized_key{1, 2, 3, 4, 5, 6};
    Check(std::search(scrubbed.begin(), scrubbed.end(), authorized_key.begin(), authorized_key.end()) != scrubbed.end(),
        "explicitly authorized sibling key survives modern archival");
    ExactArchive(archive, static_cast<wchar_t>(tag), raw);
    Check(Migrate(legacy, archive, tag) == ERROR_SUCCESS && Read(legacy / kStore) == scrubbed,
        "modern archived metadata migration is idempotent");
  }
  const auto ambiguous = data(L"ambiguous-gks2");
  Bytes empty_gks2; U32(empty_gks2, 0x474b5332); U32(empty_gks2, 0);
  Write(ambiguous / kStore, empty_gks2);
  Bytes empty_archive; U32(empty_archive, 0x474b4131); U32(empty_archive, 0);
  Check(Migrate(ambiguous, archive, u'c') == ERROR_SUCCESS &&
      Read(ambiguous / kStore) == empty_archive, "empty overlapping GKS2 has no authorization ambiguity");
  const auto invalid_modern = data(L"invalid-modern");
  Bytes truncated = MainStore(0x474b5335, false); truncated.pop_back();
  Write(invalid_modern / kStore, truncated);
  Check(Migrate(invalid_modern, archive, u'd') != ERROR_SUCCESS && Read(invalid_modern / kStore) == truncated,
      "truncated modern authorization store is preserved and rejected");
  std::puts("PASS exact main GKS2 through GKS6 authorization schemas and draft collision rejection");

  const fs::path malformed = data(L"malformed");
  const Bytes bad = Store(true, true, true);
  Write(malformed / kStore, bad);
  Check(Migrate(malformed, archive, u'5') != ERROR_SUCCESS && Read(malformed / kStore) == bad &&
      !HasArchive(archive, L'5'), "malformed trusted record cannot retain hidden key bytes");
  const fs::path linked = data(L"hardlinked");
  Write(linked / L"other-file", old);
  fs::create_hard_link(linked / L"other-file", linked / kStore);
  Check(Migrate(linked, archive, u'6') != ERROR_SUCCESS && Read(linked / L"other-file") == old &&
      !HasArchive(archive, L'6'), "reject hardlink without writing to the other name");
  const fs::path other = data(L"root-for-junction"), outer = root / L"junction";
  const fs::path real_data = other / L"app";
  fs::create_directory(real_data);
  Write(real_data / kStore, old);
  Junction(outer, other);
  status = Migrate(outer / L"app", archive, u'7');
  Check(RemoveDirectoryW(outer.c_str()), "remove only the test junction");
  Check(status != ERROR_SUCCESS && Read(real_data / kStore) == old && !HasArchive(archive, L'7'),
        "deny traversing a reparse ancestor");
  const fs::path archive_alias = root / L"archive-junction";
  Junction(archive_alias, system);
  status = Migrate(real_data, archive_alias / archive.filename(), u'7');
  Check(RemoveDirectoryW(archive_alias.c_str()), "remove only the test archive junction");
  Check(status != ERROR_SUCCESS && Read(real_data / kStore) == old && !HasArchive(archive, L'7'),
        "deny traversing a reparse archive ancestor");
  std::puts("PASS malformed trusted, hardlink and intermediate junction");

  const fs::path rollback = data(L"rollback");
  Write(rollback / kStore, old);
  Write(rollback / kLock, {});
  {
    const DenyNewFiles reject_replacement(rollback);
    Check(Migrate(rollback, archive, u'8') != ERROR_SUCCESS && Read(rollback / kStore) == old,
          "failed scrub preserves original visible bytes");
    ExactArchive(archive, L'8', old);
  }
  Check(Migrate(rollback, archive, u'8') == ERROR_SUCCESS && Read(rollback / kStore) == ScrubbedGks1(),
      "retry reuses durable archive and scrubs only original");
  ExactArchive(archive, L'8', old);
  std::puts("PASS archive before failed scrub and subsequent recovery");

  const auto recovery_only = data(L"only-fixed-temporary");
  Write(recovery_only / L".gesher-keystore.tmp", old);
  Check(Migrate(recovery_only, archive, u'0') == ERROR_SUCCESS &&
      Read(recovery_only / kStore) == ScrubbedGks1() &&
      !fs::exists(recovery_only / L".gesher-keystore.tmp"),
      "fixed temporary-only store recovers sanitized aliases before admission");
  ArchivedContains(archive, old);

  const auto sidecars = data(L"encrypted-active-raw-sidecars");
  Write(sidecars / kStore, envelope);
  const auto known_side = MainStore(0x474b5335, false);
  const Bytes corrupt_side{0xde, 0xad, 0xfa, 0xce};
  Write(sidecars / L".gesher-keystore.preserved-old", known_side);
  Write(sidecars / L".gesher-keystore.unreadable-old", corrupt_side);
  Write(sidecars / L".gesher-keystore.abandoned-old", old);
  Write(sidecars / L".gesher-keystore-orphan.tmp", mixed);
  Write(sidecars / L".gesher-keystore.preserved-sealed", envelope);
  const auto native_crash = sidecars / L".gesher-key-0123456789abcdef0123456789abcdef.tmp";
  const auto unrelated_temporary = sidecars / L".gesher-key-not-a-production-id.tmp";
  Write(native_crash, known_side); Write(unrelated_temporary, corrupt_side);
  Check(Migrate(sidecars, archive, u'0') == ERROR_SUCCESS && Read(sidecars / kStore) == envelope &&
      Read(sidecars / L".gesher-keystore.preserved-sealed") == envelope &&
      !fs::exists(sidecars / L".gesher-keystore.preserved-old") &&
      !fs::exists(sidecars / L".gesher-keystore.unreadable-old") &&
      !fs::exists(sidecars / L".gesher-keystore.abandoned-old") &&
      !fs::exists(sidecars / L".gesher-keystore-orphan.tmp") &&
      !fs::exists(native_crash) && Read(unrelated_temporary) == corrupt_side,
      "current encrypted active archives Java/native crash families; sealed/unrelated leaves stay exact");
  ArchivedContains(archive, known_side); ArchivedContains(archive, corrupt_side);
  ArchivedContains(archive, mixed);

  const auto corrupt_recovery = data(L"opaque-fixed-recovery");
  Write(corrupt_recovery / L".gesher-keystore.tmp", corrupt_side);
  Check(Migrate(corrupt_recovery, archive, u'0') != ERROR_SUCCESS &&
      !fs::exists(corrupt_recovery / kStore) &&
      Read(corrupt_recovery / L".gesher-keystore.tmp") == corrupt_side,
      "opaque recovery is preserved in archive and refuses admission without inventing a store");
  ArchivedContains(archive, corrupt_side);

  const auto recovery_rollback = data(L"temporary-recovery-rollback");
  Write(recovery_rollback / L".gesher-keystore.tmp", old); Write(recovery_rollback / kLock, {});
  {
    const DenyNewFiles reject_recovery(recovery_rollback);
    Check(Migrate(recovery_rollback, archive, u'0') != ERROR_SUCCESS &&
        !fs::exists(recovery_rollback / kStore) &&
        Read(recovery_rollback / L".gesher-keystore.tmp") == old,
        "failed recovery publication preserves exact original temporary");
    ArchivedContains(archive, old);
  }
  Check(Migrate(recovery_rollback, archive, u'0') == ERROR_SUCCESS &&
      Read(recovery_rollback / kStore) == ScrubbedGks1() &&
      !fs::exists(recovery_rollback / L".gesher-keystore.tmp"), "recovery retry publishes sanitized metadata");

  const auto side_linked = data(L"hardlinked-sidecar");
  Write(side_linked / kStore, envelope); Write(side_linked / L"other", old);
  fs::create_hard_link(side_linked / L"other", side_linked / L".gesher-keystore.preserved-link");
  Check(Migrate(side_linked, archive, u'0') != ERROR_SUCCESS &&
      Read(side_linked / L"other") == old && Read(side_linked / kStore) == envelope,
      "hardlinked recovery artifact refuses admission without changing other name");
  const auto side_reparse = data(L"reparse-sidecar");
  Write(side_reparse / kStore, envelope);
  const auto side_alias = side_reparse / L".gesher-keystore.unreadable-link";
  Junction(side_alias, sidecars);
  Check(Migrate(side_reparse, archive, u'0') != ERROR_SUCCESS &&
      Read(side_reparse / kStore) == envelope && Read(sidecars / kStore) == envelope,
      "reparse recovery artifact is not traversed and refuses admission");
  Check(RemoveDirectoryW(side_alias.c_str()), "remove only owned recovery junction");
  std::puts("PASS bounded store family archival, fixed-temp recovery, exact sealed sidecar, opaque refusal, rollback and link denials");

  LowboxDenied(fs::absolute(argv[0]), original);
  std::puts("PASS actual same-user AppContainer denied archive read and DACL mutation");
  PrivateLowboxCannotMigrateDirectly(fs::absolute(argv[0]), root / L"private-host", old);
  return 0;
} catch (const std::exception& failure) {
  std::fprintf(stderr, "legacy keystore fixture: %s (last Win32 %lu)\n", failure.what(), GetLastError());
  return 1;
}
