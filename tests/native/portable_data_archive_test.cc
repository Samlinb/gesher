// Isolated archive/NTFS/DPAPI contracts. This does not enroll a private account
// or qualify cross-PC lifecycle. The production entry points still require SYS.
#include "../../compat/usb_storage/private_data_migration.cc"
#include <cstdio>
#include <source_location>

using namespace gesher::usb_storage;
namespace {
int checks = 0;
const char* phase = "privilege-token-and-owned-root";
size_t phase_index = 0;
void Phase(const char* name, size_t index = 0) { phase = name; phase_index = index; }
void Check(bool okay, const std::source_location& where = std::source_location::current()) {
  ++checks;
  if (!okay) std::fprintf(stderr, "Archive assertion: line %u, check %d\n", where.line(), checks);
  Need(okay, ERROR_ASSERTION_FAILURE);
}
void Success(DWORD status, const std::source_location& where = std::source_location::current()) {
  if (status != ERROR_SUCCESS) std::fprintf(stderr, "Archive operation: line %u, win32 %lu\n", where.line(), status);
  Check(status == ERROR_SUCCESS, where);
}
struct RestorePrivilege {
  Handle token;
  TOKEN_PRIVILEGES previous{};
  bool adjusted = false;
  RestorePrivilege() {
    HANDLE raw = nullptr; Win(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES, &raw)); token = Handle(raw);
    TOKEN_PRIVILEGES request{}; request.PrivilegeCount = 1;
    Win(LookupPrivilegeValueW(nullptr, L"SeRestorePrivilege", &request.Privileges[0].Luid));
    request.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    DWORD size = sizeof(previous); SetLastError(ERROR_SUCCESS);
    Win(AdjustTokenPrivileges(token.value, FALSE, &request, size, &previous, &size));
    Need(GetLastError() != ERROR_NOT_ALL_ASSIGNED, ERROR_PRIVILEGE_NOT_HELD); adjusted = true;
  }
  ~RestorePrivilege() { if (adjusted) AdjustTokenPrivileges(token.value, FALSE, &previous, 0, nullptr, nullptr); }
};
Handle Directory(const std::wstring& path, const Security& security) {
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), security.sd.value, FALSE};
  Win(CreateDirectoryW(path.c_str(), &attributes));
  Handle file(CreateFileW(path.c_str(), FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  Win(file.value != INVALID_HANDLE_VALUE); security.Verify(file.value); return file;
}
void Put(HANDLE parent, const std::wstring& name, std::span<const BYTE> bytes, const Security& security) {
  Handle file(Open(parent, name, FILE_ALL_ACCESS, FILE_CREATE, false, FILE_SHARE_READ | FILE_SHARE_WRITE, security.sd.value));
  Write(file.value, bytes);
}
std::vector<BYTE> Protected(const char* magic, const std::vector<BYTE>& plain) {
  const char* purpose = !std::memcmp(magic, "GKP1", 4) ? "Gesher AndroidKeyStore GKP1" : "Gesher account store v1";
  DATA_BLOB input{static_cast<DWORD>(plain.size()), const_cast<BYTE*>(plain.data())};
  DATA_BLOB entropy{static_cast<DWORD>(std::strlen(purpose)), reinterpret_cast<BYTE*>(const_cast<char*>(purpose))};
  Secret encrypted; Win(CryptProtectData(&input, L"synthetic archive fixture", &entropy, nullptr, nullptr,
      CRYPTPROTECT_UI_FORBIDDEN, &encrypted.blob));
  std::vector<BYTE> result(magic, magic + 4); result.insert(result.end(), encrypted.blob.pbData, encrypted.blob.pbData + encrypted.blob.cbData);
  return result;
}
void FifoTreeCopy(const std::wstring& base, HANDLE token, const Security& security) {
  Phase("fifo-copy-setup");
  const auto source_path = base + L"\\fifo-source", recovery_path = base + L"\\fifo-recovery",
      target_path = base + L"\\fifo-target";
  auto source = Directory(source_path, security), recovery = Directory(recovery_path, security),
      target = Directory(target_path, security);
  const std::vector<BYTE> payload{0, 19, 255, 61};
  Put(source.value, L"ordinary", payload, security);
  Put(source.value, L"ordinary:named:$DATA", payload, security);
  {
    Handle ordinary(Open(source.value, L"ordinary", FILE_ALL_ACCESS, FILE_OPEN, false));
    const char name[] = "GESHER.USER.XATTR", value[] = "fifo-copy-companion";
    std::vector<BYTE> bytes(8 + sizeof(name) + sizeof(value));
    bytes[5] = static_cast<BYTE>(sizeof(name) - 1);
    const USHORT size = sizeof(value);
    std::memcpy(bytes.data() + 6, &size, 2); std::memcpy(bytes.data() + 8, name, sizeof(name));
    std::memcpy(bytes.data() + 8 + sizeof(name), value, sizeof(value));
    using SetEa = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG);
    const auto set = reinterpret_cast<SetEa>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetEaFile"));
    IO_STATUS_BLOCK io{};
    Check(set && set(ordinary.value, &io, bytes.data(), static_cast<ULONG>(bytes.size())) >= 0);
    Check(!Eas(ordinary.value).empty());
  }
  FILE_BASIC_INFO expected{};
  {
    Handle fifo(Open(source.value, L"Lokalise.note", FILE_ALL_ACCESS, FILE_CREATE, false,
        FILE_SHARE_READ | FILE_SHARE_WRITE, security.sd.value));
    SetFifo(fifo.value);
    Win(GetFileInformationByHandleEx(fifo.value, FileBasicInfo, &expected, sizeof(expected)));
    // A tag-only FIFO has no settable attributes. CopyTree must still clear a
    // newly created destination's ARCHIVE attribute instead of publishing zero.
    expected.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    expected.CreationTime.QuadPart = 132537600000000000LL;
    expected.LastWriteTime.QuadPart = 132537600100000000LL;
    Win(SetFileInformationByHandle(fifo.value, FileBasicInfo, &expected, sizeof(expected)));
    Win(GetFileInformationByHandleEx(fifo.value, FileBasicInfo, &expected, sizeof(expected)));
    Check(expected.FileAttributes == FILE_ATTRIBUTE_REPARSE_POINT && IsFifo(fifo.value));
  }
  PrivateDataMigration migration;
  migration.desktop_token = token; migration.private_token = token; migration.diagnostic_stage = &phase;
  {
    const auto input = Inventory(source.value);
    Check(input.size() == 3 && input[1].relative == L"Lokalise.note" && input[1].fifo);
    const auto verify = [&](HANDLE copied) {
      const auto output = Inventory(copied);
      Check(output.size() == input.size() && output[1].fifo && IsFifo(output[1].file.value));
      Check(Size(output[1].file.value) == 0);
      Check(InventoryDigest(input, false) == InventoryDigest(output, false));
      Check(ReadSmall(output[2].file.value) == payload && !Eas(output[2].file.value).empty());
      Check(output[2].streams.size() == 1 && ReadSmall(output[2].streams[0].file.value) == payload);
      FILE_BASIC_INFO actual{};
      Win(GetFileInformationByHandleEx(output[1].file.value, FileBasicInfo, &actual, sizeof(actual)));
      Check(actual.FileAttributes == FILE_ATTRIBUTE_REPARSE_POINT);
      Check(actual.CreationTime.QuadPart == expected.CreationTime.QuadPart &&
          actual.LastWriteTime.QuadPart == expected.LastWriteTime.QuadPart);
      security.Verify(output[1].file.value);
      return output[1].id;
    };
    Phase("fifo-fresh-copy");
    CopyTree(input, recovery.value, security, migration, false);
    const auto identity = verify(recovery.value);
    {
      // Model an interrupted copy after read-only metadata publication, with
      // no ARCHIVE bit left to conceal a zero-attribute ClearReadOnly update.
      Handle fifo(Open(recovery.value, L"Lokalise.note", FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
          FILE_OPEN, false));
      FILE_BASIC_INFO basic{}; basic.FileAttributes = FILE_ATTRIBUTE_READONLY;
      Win(SetFileInformationByHandle(fifo.value, FileBasicInfo, &basic, sizeof(basic)));
      Win(GetFileInformationByHandleEx(fifo.value, FileBasicInfo, &basic, sizeof(basic)));
      Check(basic.FileAttributes == (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY));
    }
    Phase("fifo-resumed-copy");
    CopyTree(input, recovery.value, security, migration, false);
    Check(Same(identity, verify(recovery.value)));
    {
      const auto saved = Inventory(recovery.value);
      Phase("fifo-target-copy");
      CopyTree(saved, target.value, security, migration, true);
    }
    verify(target.value);
  }
  {
    // The portable archive format has no FIFO entry kind. It must reject this
    // tree explicitly, never serialize the FIFO as an ordinary empty file.
    Phase("fifo-archive-refusal");
    PortableTreeSource encoder(Inventory(source.value, {}, false, {}, nullptr, true), token);
    std::array<std::byte, 137> buffer{}; DWORD status = ERROR_SUCCESS;
    for (;;) {
      size_t count = 0; status = encoder.Read(buffer, &count);
      if (status != ERROR_SUCCESS || !count) break;
    }
    Check(status == ERROR_NOT_SUPPORTED);
  }
  Phase("fifo-copy-cleanup");
  source.close(); recovery.close(); target.close();
  for (const auto& path : {source_path, recovery_path, target_path}) {
    Win(DeleteFileW((path + L"\\Lokalise.note").c_str()));
    Win(DeleteFileW((path + L"\\ordinary").c_str()));
    Win(RemoveDirectoryW(path.c_str()));
  }
  std::puts("PASS: FIFO CopyTree fresh/resumed/rewrap, NTFS attributes, ADS/EA, portable refusal");
}
void PinnedPackageTransition(const std::wstring& base, HANDLE token, const Security& security) {
  const auto root = base + L"\\package-identity";
  PrivatePackageTransition spec;
  spec.data_root = root + L"\\data"; spec.journal_directory = root + L"\\journal";
  spec.package = L"com.gesher.archivefixture"; spec.owner = L"01234567-89ab-cdef-0123-456789abcdef";
  spec.private_token = token; spec.desktop_token = token;
  const auto ce = spec.data_root + L"\\data", de = spec.data_root + L"\\user_de";
  size_t index = 0;
  for (const auto& path : {root, spec.data_root, spec.journal_directory, ce, de, de + L"\\0",
                          ce + L"\\" + spec.package, de + L"\\0\\" + spec.package}) {
    Phase("pinned-create-directory", ++index);
    auto directory = Directory(path, security);
  }
  std::wstring journal_leaf;
  PackageState state;
  {
    // This isolated fixture seals a committed journal with the real objects'
    // identities. Distinct-user DPAPI approval remains the installed test's job.
    Phase("pinned-create-journal");
    PackageTransaction transaction(spec, true);
    state.generation = 1; state.desktop = 1; state.target_desktop = 1;
    for (size_t i = 0; i < 2; ++i) {
      Phase("pinned-capture-published-directory", i);
      Chain parent(transaction.ParentPath(i), FILE_LIST_DIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES);
      auto directory = transaction.Directory(parent.get(), spec.package);
      state.published[i] = Id(directory.value); state.step[i] = 3;
    }
    Phase("pinned-write-journal");
    PackageSave(transaction.journal.value, state);
    journal_leaf = L"package-identity-" + transaction.suffix + L".journal";
  }
  PrivatePackageMode mode{};
  Phase("pinned-query-before-snapshot");
  Success(QueryPrivatePackageTransition(spec, &mode)); Check(mode == PrivatePackageMode::kDesktop);
  {
    Phase("pinned-open-snapshot-root");
    Chain data(spec.data_root, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA | READ_CONTROL);
    Phase("pinned-inventory");
    const auto pinned = Inventory(data.get(), {}, false, {}, nullptr, true);
    Check(!pinned.empty());
    Phase("pinned-query-with-snapshot");
    Success(QueryPrivatePackageTransition(spec, &mode)); Check(mode == PrivatePackageMode::kDesktop);
    {
      Phase("pinned-open-negative-journal");
      PackageTransaction transaction(spec, false);
      Phase("pinned-open-negative-parent");
      Chain parent(transaction.ParentPath(0), FILE_LIST_DIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES);
      Phase("pinned-refuse-mutating-open");
      try { auto writer = transaction.Directory(parent.get(), spec.package); Check(false); }
      catch (const Failure& failure) { Check(failure.code == ERROR_SHARING_VIOLATION); }
      Phase("pinned-change-recorded-fileid");
      auto wrong = state; wrong.published[0].FileId.Identifier[0] ^= 1;
      PackageSave(transaction.journal.value, wrong);
    }
    Phase("pinned-reject-recorded-fileid");
    Check(QueryPrivatePackageTransition(spec, &mode) == ERROR_NOT_SAME_OBJECT);
  }
  Phase("pinned-remove-journal");
  Win(DeleteFileW((spec.journal_directory + L"\\" + journal_leaf).c_str()));
  index = 0;
  for (const auto& path : {ce + L"\\" + spec.package, de + L"\\0\\" + spec.package,
                          ce, de + L"\\0", de, spec.data_root, spec.journal_directory, root}) {
    Phase("pinned-remove-directory", ++index);
    Win(RemoveDirectoryW(path.c_str()));
  }
}
}
int wmain() try {
  RestorePrivilege privilege; // Existing elevated CI privilege, restored on exit.
  HANDLE raw = nullptr; Win(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_IMPERSONATE, &raw));
  Handle token(raw); const auto user = User(raw); Security security(reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid);
  wchar_t temporary[32768]{}; Win(GetTempPathW(static_cast<DWORD>(std::size(temporary)), temporary));
  const auto base = std::wstring(temporary) + L"gesher-portable-archive-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
  auto root = Directory(base, security), source = Directory(base + L"\\source", security);
  FifoTreeCopy(base, raw, security);
  {
    Phase("consent-context");
    // The real consent-metadata operation needs to create/replace its child,
    // never delete the containing system directory. Retained readers must
    // continue to pin that directory against replacement during the operation.
    auto context = Directory(base + L"\\context", security);
    auto system = Directory(base + L"\\context\\system", security); system.close();
    Handle reader(Open(context.value, L"system", FILE_LIST_DIRECTORY | READ_CONTROL, FILE_OPEN, true,
        FILE_SHARE_READ | FILE_SHARE_WRITE));
    alignas(SID) BYTE system_sid[SECURITY_MAX_SID_SIZE]{}; DWORD size = sizeof(system_sid);
    Win(CreateWellKnownSid(WinLocalSystemSid, nullptr, system_sid, &size)); Security authority(system_sid);
    const auto first = PortableConsentContext(context.value, true, true, security, authority);
    Check(first.first.size() == 32 && first.second);
    Check(PortableConsentContext(context.value, false, false, security, authority) == first);
    const auto imported = PortableConsentContext(context.value, true, false, security, authority);
    Check(imported.first.size() == 32 && imported.first != first.first && !imported.second);
    reader.close(); context.close();
    Win(DeleteFileW((base + L"\\context\\system\\portable-context").c_str()));
    Win(RemoveDirectoryW((base + L"\\context\\system").c_str()));
    Win(RemoveDirectoryW((base + L"\\context").c_str()));
  }
  {
    Phase("immutable-pin-controls");
    auto created = Directory(base + L"\\pin-contract", security); created.close();
    {
      Handle parent(Open(root.value, L"pin-contract", kPortableParentAccess, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE));
      Handle reader(Open(root.value, L"pin-contract", FILE_LIST_DIRECTORY | READ_CONTROL, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE));
      Check(Same(Id(parent.value), Id(reader.value)));
      try { Handle replacement(Open(root.value, L"pin-contract", DELETE, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE)); Check(false); }
      catch (const Failure& failure) { Check(failure.code == ERROR_SHARING_VIOLATION); }
    }
    {
      Handle excessive(Open(root.value, L"pin-contract", FILE_ALL_ACCESS, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE));
      try { Handle reader(Open(root.value, L"pin-contract", FILE_LIST_DIRECTORY, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE)); Check(false); }
      catch (const Failure& failure) { Check(failure.code == ERROR_SHARING_VIOLATION); }
    }
    Check(RemoveDirectoryW((base + L"\\pin-contract").c_str()) != FALSE);
  }
  Phase("synthetic-stores");
  auto system = Directory(base + L"\\source\\system", security);
  const std::vector<BYTE> payload{0, 1, 255, 17, 19};
  Put(source.value, L"ordinary", payload, security); Put(source.value, L"ordinary:named:$DATA", payload, security);
  Put(source.value, L".GESHER-KEYSTORE", Protected("GKP1", payload), security);
  Put(system.value, L"accounts.sealed", Protected("GAC2", payload), security); system.close();
  std::vector<BYTE> archive;
  {
    Phase("private-identity-archive");
    bool identity_requested = false;
    PortableTreeSource encoder(Inventory(source.value, {}, false, {}, nullptr, true), raw,
        [&](std::wstring_view, HANDLE*) {
          identity_requested = true; return DWORD(ERROR_ACCESS_DENIED);
        });
    std::array<std::byte, 137> buffer{};
    for (;;) { size_t count = 0; Success(encoder.Read(buffer, &count));
      if (!count) break;
      const auto* at = reinterpret_cast<const BYTE*>(buffer.data()); archive.insert(archive.end(), at, at + count);
    }
    Check(!identity_requested); // Private GKP1/GAC2 success never tries another identity.
  }
  {
    Phase("invalid-token-control");
    // An actual impersonation failure must not be treated as a wrong-user
    // DPAPI result or consult the authority's alternate-identity resolver.
    bool identity_requested = false;
    PortableTreeSource encoder(Inventory(source.value, {}, false, {}, nullptr, true), nullptr,
        [&](std::wstring_view, HANDLE*) {
          identity_requested = true; return DWORD(ERROR_ACCESS_DENIED);
        });
    std::array<std::byte, 137> buffer{}; DWORD status = ERROR_SUCCESS;
    for (;;) {
      size_t count = 0; status = encoder.Read(buffer, &count);
      if (status != ERROR_SUCCESS || !count) break;
    }
    Check(status == ERROR_INVALID_HANDLE && !identity_requested);
  }
  {
    Phase("archive-roundtrip");
    auto target = Directory(base + L"\\target", security);
    {
      PortableTreeSink decoder(target.value, raw, security);
      for (BYTE byte : archive) Success(decoder.Feed({reinterpret_cast<const std::byte*>(&byte), 1}));
      decoder.Finish();
    } // The verifier's immutable readers must not overlap the import writers.
    auto restored = Inventory(target.value, {}, false, {}, nullptr, true);
    Check(restored.size() == 5);
    for (const auto& node : restored) {
      if (node.directory) continue;
      if (CryptoName(node.relative)) { Secret plain; Unprotect(raw, ReadSmall(node.file.value), &plain);
        Check(plain.blob.cbData == payload.size() && !std::memcmp(plain.blob.pbData, payload.data(), payload.size()));
      } else { Check(ReadSmall(node.file.value) == payload); Check(node.streams.size() == 1 && ReadSmall(node.streams[0].file.value) == payload); }
    }
  }
  {
    Phase("incomplete-control");
    auto target = Directory(base + L"\\incomplete", security); PortableTreeSink decoder(target.value, raw, security);
    Success(decoder.Feed({reinterpret_cast<const std::byte*>(archive.data()), archive.size() - 12}));
    bool rejected = false; try { decoder.Finish(); } catch (const Failure&) { rejected = true; }
    Check(rejected);
  }
  {
    Phase("invalid-parent-control");
    auto target = Directory(base + L"\\invalid-parent", security); PortableTreeSink decoder(target.value, raw, security);
    auto corrupt = archive; const size_t second = 20 + static_cast<size_t>(ArchiveValue(archive, 16, 4));
    Check(second + 8 < corrupt.size()); std::fill_n(corrupt.data() + second + 4, 4, BYTE(255));
    Check(decoder.Feed({reinterpret_cast<const std::byte*>(corrupt.data()), corrupt.size()}) != ERROR_SUCCESS);
  }
  // This host fixture does not weaken the role check to exercise the public API.
  Phase("public-role-control");
  std::unique_ptr<PortableDataKey> key;
  const char password[] = "synthetic fixture password";
  Check(CreatePortableDataKey({reinterpret_cast<const std::byte*>(password), sizeof(password) - 1}, &key) == ERROR_SUCCESS);
  Check(ReadPortablePrivateData(INVALID_HANDLE_VALUE, *key, raw, nullptr, base + L"\\absent") == ERROR_ACCESS_DENIED);
  // All paths above are exclusively-created children of this one owned temp
  // root. Remove known leaves only; never enumerate or delete another profile.
  source.close(); root.close();
  PinnedPackageTransition(base, raw, security);
  Phase("archive-cleanup");
  for (const auto* directory : {L"source", L"target", L"incomplete", L"invalid-parent"}) {
    const auto path = base + L"\\" + directory;
    for (const auto* leaf : {L"ordinary", L".gesher-keystore", L"system\\accounts.sealed"}) DeleteFileW((path + L"\\" + leaf).c_str());
    RemoveDirectoryW((path + L"\\system").c_str()); Check(RemoveDirectoryW(path.c_str()) != FALSE);
  }
  Check(RemoveDirectoryW(base.c_str()) != FALSE);
  std::printf("PASS: %d archive checks; real NTFS/DPAPI, byte fragmentation, incomplete/footer/parent refusal, SYS role boundary\n", checks);
  return 0;
} catch (const Failure& failure) {
  std::fprintf(stderr, "Portable archive fixture failed: %lu (phase=%s index=%zu checks=%d)\n",
      failure.code, phase, phase_index, checks);
  return 1;
}
