// Actual Windows primitives used by the production migration, without private
// service enrollment. Full distinct-identity migration remains installed QA.
#include "../../compat/usb_storage/private_data_migration.cc"
#include <cstdio>
using namespace gesher::usb_storage;
const char* primitive_phase = "DPAPI rewrap";
namespace {
void Check(bool ok, const char* message) { if (!ok) { std::fprintf(stderr, "%s (%lu)\n", message, GetLastError()); std::exit(1); } }
Handle File(const std::wstring& path, DWORD access, DWORD share, DWORD create = OPEN_EXISTING, DWORD flags = 0) {
  Handle file(CreateFileW(path.c_str(), access, share, nullptr, create, flags, nullptr)); Check(file.value != INVALID_HANDLE_VALUE, "open"); return file;
}
void Put(const std::wstring& path, const std::vector<BYTE>& bytes) { auto file = File(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS); Write(file.value, bytes); }
void PutEa(const std::wstring& path) {
  auto file = File(path, GENERIC_READ | GENERIC_WRITE, 0);
  const char name[] = "GESHER.USER.XATTR", value[] = "private-xattr";
  std::vector<BYTE> bytes(8 + sizeof(name) + sizeof(value)); bytes[5] = sizeof(name) - 1;
  const USHORT size = sizeof(value); std::memcpy(bytes.data() + 6, &size, 2); std::memcpy(bytes.data() + 8, name, sizeof(name)); std::memcpy(bytes.data() + 8 + sizeof(name), value, sizeof(value));
  using Set = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG); auto set = reinterpret_cast<Set>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetEaFile")); IO_STATUS_BLOCK io{};
  Check(set && set(file.value, &io, bytes.data(), static_cast<ULONG>(bytes.size())) >= 0, "real EA setup"); Check(!Eas(file.value).empty(), "real EA exists");
}
void CheckSourceResume(const std::wstring& base, HANDLE token) {
  const auto source = base + L"-original", replacement = base + L"-replacement", path = base + L".journal";
  Check(CreateDirectoryW(source.c_str(), nullptr) && CreateDirectoryW(replacement.c_str(), nullptr), "resume roots");
  const auto leaf = source + L"\\record", other = replacement + L"\\record";
  Put(leaf, {1}); Put(other, {1});
  Check(SetFileAttributesW(other.c_str(), FILE_ATTRIBUTE_READONLY), "replacement marker");
  {
    auto root = File(source, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    auto replaced = File(replacement, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    auto journal = File(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_NEW);
    const char* stage = "";
    PrivateDataMigration migration;
    migration.desktop_token = token;
    migration.diagnostic_stage = &stage;
    Journal state;
    bool inspected = false;
    const auto intent = [&](HANDLE parent, std::wstring_view name, std::wstring_view) {
      inspected = true;
      Handle metadata(Open(parent, name, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, FILE_OPEN, false, 0));
      ClearReadOnly(metadata.value);
      return false;
    };
    const auto scan = [&](HANDLE directory, bool fresh) {
      inspected = false;
      try {
        const auto nodes = InventoryMigrationSource(migration, directory, journal.value, state, fresh, intent);
        Check(nodes.size() == 2, "resume source contains one file");
        return DWORD(ERROR_SUCCESS);
      } catch (const Failure& failure) { return failure.code; }
    };
    Check(scan(root.value, true) == ERROR_SUCCESS && inspected, "fresh source inventory");
    const auto original = ReadSmall(journal.value);
    Check(original.size() == sizeof(state), "durable source journal");
    std::memcpy(&state, original.data(), sizeof(state));
    Check(state.version == 2 && state.phase == 1 && Same(state.source, Id(root.value)), "source journal binding");
    Check(scan(root.value, false) == ERROR_SUCCESS && inspected, "unchanged source resumes");
    Check(scan(replaced.value, false) == ERROR_RETRY && !inspected &&
        !std::strcmp(stage, "data.private-migration.source-root-mismatch"), "reject replacement before metadata callback");
    const DWORD attributes = GetFileAttributesW(other.c_str());
    Check(attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY), "replacement kept read-only");
    const auto rewrite = [&](BYTE value) {
      auto file = File(leaf, GENERIC_READ | GENERIC_WRITE, 0);
      Write(file.value, {&value, 1});
    };
    rewrite(2);
    Check(scan(root.value, false) == ERROR_RETRY && inspected &&
        !std::strcmp(stage, "data.private-migration.source-inventory-mismatch"), "reject changed contents");
    Check(ReadSmall(journal.value) == original && !std::memcmp(&state, original.data(), sizeof(state)),
        "failed resume never advances or replaces journal");
    rewrite(1);
    Check(scan(root.value, false) == ERROR_SUCCESS, "original source can still resume");
  }
  Check(SetFileAttributesW(other.c_str(), FILE_ATTRIBUTE_NORMAL), "clear replacement marker");
  Check(DeleteFileW(other.c_str()) && DeleteFileW(leaf.c_str()) && DeleteFileW(path.c_str()), "delete resume files");
  Check(RemoveDirectoryW(source.c_str()) && RemoveDirectoryW(replacement.c_str()), "delete resume roots");
}
}
int wmain() try {
  HANDLE raw_token = nullptr; Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_IMPERSONATE, &raw_token), "token"); Handle token(raw_token);
  for (const char* marker : {"GKP1", "GAC2"}) {
    const char* purpose = !std::memcmp(marker, "GKP1", 4) ? "Gesher AndroidKeyStore GKP1" : "Gesher account store v1";
    std::vector<BYTE> plain{0, 1, 2, 255, 65}; DATA_BLOB input{static_cast<DWORD>(plain.size()), plain.data()};
    DATA_BLOB entropy{static_cast<DWORD>(std::strlen(purpose)), reinterpret_cast<BYTE*>(const_cast<char*>(purpose))}; Secret encrypted;
    Check(CryptProtectData(&input, L"migration test", &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &encrypted.blob), "protect");
    std::vector<BYTE> record(marker, marker + 4); record.insert(record.end(), encrypted.blob.pbData, encrypted.blob.pbData + encrypted.blob.cbData);
    std::vector<BYTE> result; Check(RewrapPrivateDataBlob(token.value, token.value, record, &result) == 0, "real DPAPI rewrap");
    Secret decrypted; Unprotect(token.value, result, &decrypted); Check(decrypted.blob.cbData == plain.size() && !std::memcmp(decrypted.blob.pbData, plain.data(), plain.size()), "roundtrip");
    record.back() ^= 1; result.clear(); Check(RewrapPrivateDataBlob(token.value, token.value, record, &result) != 0 && result.empty(), "tamper rejected");
  }
  wchar_t temp[MAX_PATH]; Check(GetTempPathW(MAX_PATH, temp) != 0, "temp");
  primitive_phase = "retained-parent publication";
  const std::wstring base = std::wstring(temp) + L"gesher-migration-" + std::to_wstring(GetCurrentProcessId());
  // Publication must stay relative to the retained parent and refuse to replace
  // an existing generation. Exercise the production directory rename itself.
  const auto publish_parent = base + L"-publish";
  Check(CreateDirectoryW(publish_parent.c_str(), nullptr), "publication parent");
  {
    auto parent = File(publish_parent, FILE_LIST_DIRECTORY | FILE_ADD_SUBDIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL,
                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    Handle stage(Open(parent.value, L"stage", FILE_ALL_ACCESS, FILE_CREATE, true,
                      FILE_SHARE_READ | FILE_SHARE_WRITE));
    const auto identity = Id(stage.value);
    Rename(stage.value, parent.value, L"published");
    stage.close();
    Handle published(Open(parent.value, L"published", FILE_READ_ATTRIBUTES, FILE_OPEN, true,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE));
    Check(Same(identity, Id(published.value)), "publication retains directory identity");
    Handle other(Open(parent.value, L"other", FILE_ALL_ACCESS, FILE_CREATE, true,
                      FILE_SHARE_READ | FILE_SHARE_WRITE));
    bool collision = false;
    try { Rename(other.value, parent.value, L"published"); }
    catch (const Failure& failure) { collision = failure.code == ERROR_ALREADY_EXISTS || failure.code == ERROR_FILE_EXISTS; }
    Check(collision && Same(identity, Id(published.value)), "publication refuses replacement");
  }
  Check(RemoveDirectoryW((publish_parent + L"\\published").c_str()), "remove published");
  Check(RemoveDirectoryW((publish_parent + L"\\other").c_str()), "remove other generation");
  Check(RemoveDirectoryW(publish_parent.c_str()), "remove publication parent");
  std::puts("retained-parent publication, stable FileID and nonreplacement passed");
  primitive_phase = "source inventory journal resume";
  CheckSourceResume(base, token.value);
  const auto source = base + L"-source", recovery = base + L"-recovery";
  primitive_phase = "data inventory and retirement";
  Check(CreateDirectoryW(source.c_str(), nullptr), "source dir"); Check(CreateDirectoryW(recovery.c_str(), nullptr), "recovery dir");
  const std::vector<BYTE> original{1, 20, 30, 0, 255}; const auto leaf = source + L"\\secret", saved = recovery + L"\\secret";
  Put(leaf, original); Put(saved, original); PutEa(leaf); PutEa(saved); Put(leaf + L":named", original); Put(saved + L":named", original);
  Put(source + L":root-secret", original);
  auto root = File(source, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  auto backup = File(recovery, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  {
    bool denied = false; try { auto nodes = Inventory(root.value); } catch (const Failure& failure) { denied = failure.code == ERROR_NOT_SUPPORTED; }
    Check(denied, "unsupported root directory ADS refuses migration before data exposure");
  }
  root.close(); Check(DeleteFileW((source + L":root-secret").c_str()), "remove unsupported root ADS control");
  root = File(source, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  {
    auto reader = File(leaf, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
    bool denied = false; try { auto nodes = Inventory(root.value); } catch (const Failure& failure) { denied = failure.code == ERROR_SHARING_VIOLATION; }
    Check(denied, "existing read handle refuses migration");
  }
  std::puts("DPAPI and retained-reader control passed");
  auto metadata = File(leaf, WRITE_DAC | READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
  auto nodes = Inventory(root.value, {}, true); std::puts("source inventory passed"); auto saved_nodes = Inventory(backup.value); std::puts("backup inventory passed");
  Check(InventoryDigest(nodes, false) == InventoryDigest(saved_nodes, false), "ADS and content preserved");
  {
    // Model a stale stream listing against the real retained NTFS file.
    Check(nodes.size() == 2 && nodes[1].streams.size() == 1, "named stream present");
    auto streams = std::move(nodes[1].streams);
    nodes[1].streams.clear();
    const char* stage = "";
    bool retry = false;
    try { InventoryDigest(nodes, true, &stage); }
    catch (const Failure& failure) { retry = failure.code == ERROR_RETRY; }
    Check(retry && !std::strcmp(stage, "data.private-migration.source-streams-changed"), "stream count mismatch reason");
    nodes[1].streams = std::move(streams);
  }
  std::puts("exclusive ADS snapshot passed");
  const auto identities = ReadManifest(Manifest(nodes)); Retire(&nodes, identities, saved_nodes);
  // A metadata handle can retain a visible delete-pending tombstone. It must
  // never permit a fresh read, even after the holder resets its DACL.
  Handle reopened(ReOpenFile(metadata.value, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0));
  if (reopened.value != INVALID_HANDLE_VALUE) Check(Size(reopened.value) == 0 && Eas(reopened.value).empty(), "old WRITE_DAC reopen exposes zero original primary/EA bytes");
  reopened.close();
  metadata.close(); nodes.clear(); root.close(); saved_nodes.clear(); backup.close();
  Check(DeleteFileW(saved.c_str()), "delete backup"); Check(RemoveDirectoryW(source.c_str()), "remove source"); Check(RemoveDirectoryW(recovery.c_str()), "remove recovery");

  primitive_phase = "LX FIFO inventory and retirement";
  const auto fifo_source = base + L"-fifo-source", fifo_recovery = base + L"-fifo-recovery", fifo_regular = base + L"-fifo-regular";
  Check(CreateDirectoryW(fifo_source.c_str(), nullptr), "fifo source dir");
  Check(CreateDirectoryW(fifo_recovery.c_str(), nullptr), "fifo recovery dir");
  Check(CreateDirectoryW(fifo_regular.c_str(), nullptr), "fifo regular dir");
  const auto fifo_src_leaf = fifo_source + L"\\Lokalise.note", fifo_rec_leaf = fifo_recovery + L"\\Lokalise.note", fifo_reg_leaf = fifo_regular + L"\\Lokalise.note";
  Put(fifo_src_leaf, {}); Put(fifo_rec_leaf, {}); Put(fifo_reg_leaf, {});
  {
    auto f1 = File(fifo_src_leaf, GENERIC_READ | GENERIC_WRITE, 0); SetFifo(f1.value); Check(IsFifo(f1.value), "source tagged as LX FIFO");
    auto f2 = File(fifo_rec_leaf, GENERIC_READ | GENERIC_WRITE, 0); SetFifo(f2.value); Check(IsFifo(f2.value), "recovery tagged as LX FIFO");
  }
  {
    Handle raw_fifo(CreateFileW(fifo_src_leaf.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    Check(raw_fifo.value != INVALID_HANDLE_VALUE, "open raw fifo");
    bool denied = false; try { Info(raw_fifo.value, false); } catch (const Failure& failure) { denied = failure.code == ERROR_CANT_ACCESS_FILE; }
    Check(denied, "Info rejects FIFO when allow_fifo is false");
  }
  {
    auto froot = File(fifo_source, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    auto fbackup = File(fifo_recovery, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    auto fregular = File(fifo_regular, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    auto fnodes = Inventory(froot.value, {}, true);
    auto fsaved = Inventory(fbackup.value);
    auto fplain = Inventory(fregular.value);
    Check(fnodes.size() == 2 && fnodes[1].fifo && fsaved.size() == 2 && fsaved[1].fifo, "Inventory marks LX FIFO nodes");
    Check(InventoryDigest(fnodes, false) == InventoryDigest(fsaved, false), "LX FIFO digest matches");
    Check(InventoryDigest(fnodes, false) != InventoryDigest(fplain, false), "LX FIFO digest differs from regular empty file");
    // Fixed version-2 journal digests from before FIFO support. The fixture is
    // an empty root and empty Lokalise.note, without EAs or alternate streams.
    // Use zero FileIDs only for this digest fixture so the identity-bound value
    // is independent of the volume and of the actual temporary-file allocation.
    static_assert(sizeof(FILE_ID_INFO) == 24);
    for (auto& node : fplain) node.id = {};
    const auto legacy_content = InventoryDigest(fplain, false), legacy_inventory = InventoryDigest(fplain);
    Check(Hex(legacy_content.data(), legacy_content.size()) == L"90698345ee79054318aa0d641c936bf06fc4f2b2b769e77c4a2240ca1f3028e4",
        "version-2 recovery content digest remains compatible");
    Check(Hex(legacy_inventory.data(), legacy_inventory.size()) == L"27764adc81863e114830bffa22d2b3ab9826ee68658682b2d3b6ccf60d799cc7",
        "version-2 source inventory digest remains compatible");
    {
      const auto copy_leaf = base + L"-fifo-copy";
      auto fcopy = File(copy_leaf, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
      CopyStream(fnodes[1].file.value, fcopy.value);
      SetFifo(fcopy.value);
      Check(IsFifo(fcopy.value), "CopyStream + SetFifo preserves LX FIFO");
      fcopy.close();
      Check(DeleteFileW(copy_leaf.c_str()), "delete fifo copy control");
    }
    FILE_BASIC_INFO basic{}; Check(GetFileInformationByHandleEx(fnodes[1].file.value, FileBasicInfo, &basic, sizeof(basic)) != 0, "query FIFO basic info");
    basic.FileAttributes &= ~FILE_ATTRIBUTE_REPARSE_POINT;
    Check(SetFileInformationByHandle(fsaved[1].file.value, FileBasicInfo, &basic, sizeof(basic)) != 0, "publish FIFO basic info");
    Check(IsFifo(fsaved[1].file.value), "FIFO tag preserved after basic info publish");
    const auto fids = ReadManifest(Manifest(fnodes));
    Retire(&fnodes, fids, fsaved);
  }
  Check(DeleteFileW(fifo_rec_leaf.c_str()), "delete fifo backup");
  Check(DeleteFileW(fifo_reg_leaf.c_str()), "delete regular control");
  Check(RemoveDirectoryW(fifo_source.c_str()), "remove fifo source");
  Check(RemoveDirectoryW(fifo_recovery.c_str()), "remove fifo recovery");
  Check(RemoveDirectoryW(fifo_regular.c_str()), "remove fifo regular");

  primitive_phase = "non-FIFO reparse point rejection";
  const auto junc_base = base + L"-junction", junc_target = junc_base + L"\\target", junc_scan = junc_base + L"\\scan", junc_link = junc_scan + L"\\link";
  Check(CreateDirectoryW(junc_base.c_str(), nullptr), "junction base");
  Check(CreateDirectoryW(junc_target.c_str(), nullptr), "junction target");
  Check(CreateDirectoryW(junc_scan.c_str(), nullptr), "junction scan");
  {
    std::wstring cmd = L"cmd.exe /c mklink /J \"" + junc_link + L"\" \"" + junc_target + L"\" >nul 2>&1";
    STARTUPINFOW si{}; si.cb = sizeof(si); PROCESS_INFORMATION pi{};
    Check(CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0, "mklink /J launch");
    WaitForSingleObject(pi.hProcess, INFINITE); DWORD exit_code = 1; GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess); Check(exit_code == 0, "mklink /J exit");
  }
  {
    auto jroot = File(junc_scan, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    bool denied = false; try { auto jnodes = Inventory(jroot.value); } catch (const Failure& failure) { denied = failure.code == ERROR_CANT_ACCESS_FILE; }
    Check(denied, "directory junction reparse point still rejected");
  }
  Check(RemoveDirectoryW(junc_link.c_str()), "remove junction link");
  Check(RemoveDirectoryW(junc_scan.c_str()), "remove junction scan");
  Check(RemoveDirectoryW(junc_target.c_str()), "remove junction target");
  Check(RemoveDirectoryW(junc_base.c_str()), "remove junction base");

  // Desktop-to-private package migration authorizes the source as the desktop
  // user, who is deliberately not allowed into the private parent of the package
  // directory. Reproduce the two distinct identities without privileges: the
  // service is this process, the desktop user is the same account with its
  // logon-session group deny-only, and only that group may enter the realm.
  primitive_phase = "source authorization below a private parent";
  {
    DWORD size = 0; GetTokenInformation(token.value, TokenLogonSid, nullptr, 0, &size);
    Check(GetLastError() == ERROR_INSUFFICIENT_BUFFER && size != 0, "logon group size");
    std::vector<BYTE> logon(size); Check(GetTokenInformation(token.value, TokenLogonSid, logon.data(), size, &size), "logon group");
    auto* groups = reinterpret_cast<TOKEN_GROUPS*>(logon.data()); Check(groups->GroupCount == 1, "one logon group");
    const auto service = SidText(groups->Groups[0].Sid);
    const auto user_sid = User(token.value);
    const auto desktop = SidText(reinterpret_cast<const TOKEN_USER*>(user_sid.data())->User.Sid);
    HANDLE raw_full = nullptr; Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY, &raw_full), "full token"); Handle full(raw_full);
    SID_AND_ATTRIBUTES disable{groups->Groups[0].Sid, 0}; HANDLE raw_desktop = nullptr;
    Check(CreateRestrictedToken(full.value, 0, 1, &disable, 0, nullptr, 0, nullptr, &raw_desktop), "desktop-like token"); Handle desktop_token(raw_desktop);
    const auto make = [](const std::wstring& path, const std::wstring& sddl) {
      Local descriptor; Check(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
          reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value), nullptr), "protected descriptor");
      SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor.value, FALSE};
      Check(CreateDirectoryW(path.c_str(), &attributes), "protected directory");
    };
    const auto realm = base + L"-realm", readable_leaf = realm + L"\\package", denied_leaf = realm + L"\\denied", other_leaf = realm + L"\\other";
    const auto private_only = L"D:P(A;OICI;FA;;;" + service + L")";
    const auto desktop_grant = L"D:P(A;OICI;FA;;;" + service + L")(A;OICI;FR;;;" + desktop + L")";
    make(realm, private_only); make(readable_leaf, desktop_grant); make(denied_leaf, private_only); make(other_leaf, desktop_grant);
    const auto source_access = FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA | READ_CONTROL | WRITE_DAC | WRITE_OWNER | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | DELETE;
    const auto fails = [](const auto& call, DWORD code) { try { call(); } catch (const Failure& failure) { return failure.code == code; } return false; };
    const auto reverted = [] { HANDLE impersonation = nullptr; const bool open = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &impersonation) != 0; if (open) CloseHandle(impersonation); return !open; };
    {
      Chain pinned(readable_leaf, source_access);
      // The default chain check, unchanged, cannot pass: the desktop identity may not enter the realm.
      Check(fails([&] { AuthorizeSource(pinned, readable_leaf, desktop_token.value, false); }, ERROR_ACCESS_DENIED) && reverted(), "desktop identity cannot traverse the private parent");
      // The package directory itself, relative to the pinned parent, is authorized.
      AuthorizeSource(pinned, readable_leaf, desktop_token.value, true); Check(reverted(), "impersonation reverted");
      AuthorizeSource(pinned, readable_leaf, token.value, true);
      // Wrong object: the same name under the pinned parent must be the pinned directory.
      Chain other(other_leaf, source_access); pinned.pins.back() = std::move(other.pins.back());
      Check(fails([&] { AuthorizeSource(pinned, readable_leaf, desktop_token.value, true); }, ERROR_NOT_SAME_OBJECT) && reverted(), "substituted source object refused");
    }
    {
      Chain pinned(denied_leaf, source_access);
      // Relaxing the traversal proof must not relax the read proof.
      Check(fails([&] { AuthorizeSource(pinned, denied_leaf, desktop_token.value, true); }, ERROR_ACCESS_DENIED) && reverted(), "unreadable source directory refused");
      AuthorizeSource(pinned, denied_leaf, token.value, true);
    }
    for (const auto* path : {&readable_leaf, &denied_leaf, &other_leaf}) Check(RemoveDirectoryW(path->c_str()), "remove realm leaf");
    Check(RemoveDirectoryW(realm.c_str()), "remove realm");
    std::puts("source authorization below a private parent passed: leaf read proven, traversal not required, wrong object and unreadable leaf refused");
  }

  std::puts("private data primitives passed: real DPAPI purposes/tamper, exclusive read denial, ADS snapshot, scrubbed metadata-handle retirement"); return 0;
}

catch (const Failure& failure) { std::fprintf(stderr, "production primitive failure (%s): %lu\n", primitive_phase, failure.code); return 1; }
