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
  std::puts("exclusive ADS snapshot passed");
  const auto identities = ReadManifest(Manifest(nodes)); Retire(&nodes, identities, saved_nodes);
  // A metadata handle can retain a visible delete-pending tombstone. It must
  // never permit a fresh read, even after the holder resets its DACL.
  Handle reopened(ReOpenFile(metadata.value, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0));
  if (reopened.value != INVALID_HANDLE_VALUE) Check(Size(reopened.value) == 0 && Eas(reopened.value).empty(), "old WRITE_DAC reopen exposes zero original primary/EA bytes");
  reopened.close();
  metadata.close(); nodes.clear(); root.close(); saved_nodes.clear(); backup.close();
  Check(DeleteFileW(saved.c_str()), "delete backup"); Check(RemoveDirectoryW(source.c_str()), "remove source"); Check(RemoveDirectoryW(recovery.c_str()), "remove recovery");
  std::puts("private data primitives passed: real DPAPI purposes/tamper, exclusive read denial, ADS snapshot, scrubbed metadata-handle retirement"); return 0;
}

catch (const Failure& failure) { std::fprintf(stderr, "production primitive failure (%s): %lu\n", primitive_phase, failure.code); return 1; }
