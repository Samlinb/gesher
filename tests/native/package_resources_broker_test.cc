// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Isolated host qualification of the actual broker and rooted Windows operations.
// ART widgets and cross-AppContainer Binder admission remain separate CI gates.
#include "../../compat/binder/package_resources_broker.h"
#include "../../compat/binder/protected_bootstrap_wire.h"
#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace resource = gesher::package_resources_broker;
namespace rooted = gesher::rooted_storage;
namespace wire = gesher::rooted_storage_wire;
namespace peers = gesher::binder_peer;
using Handle = peers::OwnedHandle;
constexpr DWORD kShare = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr char kReader[] = "com.gesher.resources.reader", kSource[] = "com.gesher.resources.provider";
constexpr char kSourceOwner[] = "22222222-2222-4222-8222-222222222222";
constexpr char kGeneration[] = "33333333-3333-4333-8333-333333333333";
constexpr char kAuth[] = "44444444-4444-4444-8444-444444444444";
constexpr char kOther[] = "55555555-5555-4555-8555-555555555555";
void Require(bool okay, const char* operation) {
  if (!okay) throw std::runtime_error(std::string(operation) + " Win32=" + std::to_string(GetLastError()));
}
std::wstring Wide(std::string_view text) { return {text.begin(), text.end()}; }
std::string Hex(std::wstring_view text) {
  std::string result;
  constexpr char digits[] = "0123456789abcdef";
  for (wchar_t c : text) { Require(c < 128, "fixture ASCII name"); result += digits[c >> 4]; result += digits[c & 15]; }
  return result;
}
void Write(const std::wstring& path, std::string_view bytes) {
  Handle file(CreateFileW(path.c_str(), GENERIC_WRITE, kShare, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  Require(file.get() != INVALID_HANDLE_VALUE, "create fixture file");
  DWORD written = 0;
  Require(WriteFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size(), "write fixture file");
  Require(FlushFileBuffers(file.get()), "flush fixture file");
}
std::string Read(HANDLE file) {
  LARGE_INTEGER zero{};
  Require(SetFilePointerEx(file, zero, nullptr, FILE_BEGIN), "rewind retained resource");
  char bytes[128]{}; DWORD count = 0;
  Require(ReadFile(file, bytes, sizeof(bytes), &count, nullptr), "read actual resource");
  return {bytes, count};
}
std::string Hash(std::string_view bytes) {
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  Require(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0, "fixture SHA provider");
  BYTE digest[32]{};
  const auto status = BCryptHash(algorithm, nullptr, 0,
      reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())), static_cast<ULONG>(bytes.size()), digest, sizeof(digest));
  BCryptCloseAlgorithmProvider(algorithm, 0);
  Require(status >= 0, "fixture SHA actual bytes");
  std::string result; constexpr char digits[] = "0123456789abcdef";
  for (BYTE value : digest) { result += digits[value >> 4]; result += digits[value & 15]; }
  return result;
}
struct Fixture {
  std::wstring root;
  std::vector<std::wstring> files, directories, directory_links;
  Fixture() {
    wchar_t temporary[32768]{};
    Require(GetTempPathW(static_cast<DWORD>(std::size(temporary)), temporary) != 0, "fixture temp path");
    root = temporary + std::wstring(L"gesher-resource-") + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    Directory(L""); Directory(L"system"); Directory(L"system/package-resources"); Directory(L"system/package-enabled-owners");
    Directory(L"app");
  }
  ~Fixture() {
    for (const auto& path : directory_links) RemoveDirectoryW(path.c_str());
    for (auto item = files.rbegin(); item != files.rend(); ++item) DeleteFileW(item->c_str());
    for (auto item = directories.rbegin(); item != directories.rend(); ++item) RemoveDirectoryW(item->c_str());
  }
  std::wstring Path(std::wstring_view relative) const {
    std::wstring result = root + (relative.empty() ? L"" : L"/") + std::wstring(relative);
    std::replace(result.begin(), result.end(), L'/', L'\\'); return result;
  }
  void Directory(std::wstring_view relative) {
    auto path = Path(relative); Require(CreateDirectoryW(path.c_str(), nullptr), "create owned fixture directory"); directories.push_back(path);
  }
  std::wstring File(std::wstring_view relative, std::string_view bytes) {
    auto path = Path(relative); files.push_back(path); Write(path, bytes); return path;
  }
  void Replace(std::wstring_view relative, std::string_view bytes) {
    auto path = Path(relative), next = path + L".next"; files.push_back(next); files.push_back(path);
    Write(next, bytes);
    Require(MoveFileExW(next.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH), "atomic policy publication");
  }
};
std::string ArchiveRow(std::wstring_view leaf, const std::wstring& path) {
  Handle file(CreateFileW(path.c_str(), GENERIC_READ, kShare, nullptr, OPEN_EXISTING, 0, nullptr));
  Require(file.get() != INVALID_HANDLE_VALUE, "inspect archive fixture");
  BY_HANDLE_FILE_INFORMATION info{};
  Require(GetFileInformationByHandle(file.get(), &info), "archive actual kernel identity");
  return "archive=" + Hex(leaf) + "|" + std::to_string(info.dwVolumeSerialNumber) + "|" +
      std::to_string((uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow) + "|" +
      std::to_string((uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow) + "|" + Hash(Read(file.get())) + "\n";
}
std::string Policy(std::string_view package, std::string_view owner, std::string_view generation,
                   std::string_view auth, const std::string& archives, std::wstring_view directory = {}) {
  return "GESHER-PACKAGE-RESOURCES 1\npackage=" + std::string(package) + "\nuid=10000\nowner=" + std::string(owner) +
      "\ngeneration=" + std::string(generation) + "\nauthorization=" + std::string(auth) +
      "\ndirectory=" + Hex(directory.empty() ? Wide(package) + L"-1" : std::wstring(directory)) + "\n" + archives;
}
int Run() {
  Fixture fixture;
  const std::wstring reader_dir = L"app/" + Wide(kReader) + L"-1", source_dir = L"app/" + Wide(kSource) + L"-1";
  fixture.Directory(reader_dir); fixture.Directory(source_dir); fixture.Directory(L"outside");
  auto reader_file = fixture.File(reader_dir + L"/base.apk", "reader-resource");
  auto source_file = fixture.File(source_dir + L"/base.apk", "provider-resource-v1");
  auto split_file = fixture.File(source_dir + L"/split_config.en.apk", "provider-split");
  fixture.File(source_dir + L"/app.metadata", "private-installer-metadata");
  auto private_file = fixture.File(L"outside/secret", "private-not-an-APK");
  constexpr char owner[] = "01234567-89ab-4cde-8fed-cba987654321";
  gesher::binder::bootstrap_wire::Installation authority_owner{};
  Require(gesher::binder::bootstrap_wire::ParseInstallation(Wide(owner), &authority_owner), "parse actual native authority owner");
  const auto installation = gesher::shared_storage_broker::InstallationFromAuthority(authority_owner);
  Require(gesher::shared_storage_broker::InstallationString(installation) == owner,
      "authenticated authority identity matches the independent canonical package owner");
  fixture.File(L"system/package-enabled-owners/" + Wide(kReader), owner);
  fixture.File(L"system/package-enabled-owners/" + Wide(kSource), kSourceOwner);
  const auto reader_archive = ArchiveRow(L"base.apk", reader_file);
  auto source_archives = ArchiveRow(L"base.apk", source_file) + ArchiveRow(L"split_config.en.apk", split_file);
  const auto reader_policy = Policy(kReader, owner, kGeneration, kAuth, reader_archive);
  fixture.Replace(L"system/package-resources/" + Wide(kReader), reader_policy);
  fixture.Replace(L"system/package-resources/" + Wide(kSource), Policy(kSource, kSourceOwner, kGeneration, kAuth, source_archives));

  gesher::process_identity::Process live;
  Require(gesher::process_identity::ReadLiveProcess(GetCurrentProcess(), &live), "inspect actual reader generation");
  peers::Registry registry(live.principal);
  Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, live.pid));
  Require(registry.Enroll(std::move(process), live.pid, live.birth, peers::Role::kUnisolatedApplication, 10000, installation, nullptr, kReader), "enroll actual closed developer reader");
  auto peer = registry.FindGeneration(live.pid, live.birth, peers::Role::kApplication);
  Require(static_cast<bool>(peer), "retained enrolled reader identity");
  wire::Request request; request.operation = wire::Op::kOpen; request.source_area = resource::kArea; request.flags = wire::kRead;
  const std::wstring relative = Wide(kSource) + L"-1/base.apk";
  const auto open = [&](const std::wstring& path, uint32_t flags, Handle* result) {
    auto operation = request; operation.path_units = static_cast<uint32_t>(path.size()); operation.flags = flags;
    bool created = true;
    const int error = resource::Dispatch(fixture.root.c_str(), *peer, operation, path, L"", result, &created,
        [&] { return registry.Live(peer); });
    Require(!created, "resource open never creates code"); return error;
  };
  Handle retained;
  Require(open(relative, wire::kRead, &retained) == 0 && Read(retained.get()) == "provider-resource-v1", "actual readonly provider bytes");
  Handle metadata;
  Require(open(relative, wire::kMetadata, &metadata) == 0, "actual metadata-only resource handle");
  char metadata_byte = 0; DWORD metadata_count = 0;
  Require(!ReadFile(metadata.get(), &metadata_byte, 1, &metadata_count, nullptr) && GetLastError() == ERROR_ACCESS_DENIED,
      "metadata handle cannot read APK bytes");
  DWORD written = 0;
  Require(!WriteFile(retained.get(), "X", 1, &written, nullptr) && GetLastError() == ERROR_ACCESS_DENIED, "kernel readonly write denial");
  Handle writable(CreateFileMappingW(retained.get(), nullptr, PAGE_READWRITE, 0, 0, nullptr));
  Require(!writable && GetLastError() == ERROR_ACCESS_DENIED, "kernel writable mapping denial");
  Handle mapping(CreateFileMappingW(retained.get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
  Require(static_cast<bool>(mapping), "actual readonly resource mapping");
  void* view = MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0);
  Require(view && !std::memcmp(view, "provider-resource-v1", 20), "mapped provider resource bytes");
  Handle rejected;
  Require(open(relative, wire::kReadWrite, &rejected) != 0 && !rejected, "write-capability request denied");
  Require(open(relative, wire::kRead | wire::kShareOverride | (FILE_SHARE_READ << wire::kShareShift), &rejected) != 0, "delete-blocking share request denied");
  Require(open(Wide(kSource) + L"-1/../outside/secret", wire::kRead, &rejected) != 0, "traversal denied");
  Require(open(Wide(kSource) + L"-1/native.dll", wire::kRead, &rejected) != 0, "native library denied");
  Require(open(Wide(kSource) + L"-1/base.odex", wire::kRead, &rejected) != 0, "compiler output denied");
  Require(open(Wide(kSource) + L"-1/app.metadata", wire::kRead, &rejected) != 0 && !rejected, "existing sensitive install metadata denied");
  Handle split;
  Require(open(Wide(kSource) + L"-1/split_config.en.apk", wire::kRead, &split) == 0 && Read(split.get()) == "provider-split", "actual indexed split resource");
  Require(DeleteFileW(fixture.Path(L"system/package-resources/" + Wide(kReader)).c_str()), "revoke actual reader index");
  Require(open(relative, wire::kRead, &rejected) != 0 && Read(retained.get()) == "provider-resource-v1", "new opens revoked while retained resource survives");
  fixture.Replace(L"system/package-resources/" + Wide(kReader), reader_policy);
  fixture.Replace(L"system/package-enabled-owners/" + Wide(kSource), kOther);
  Require(open(relative, wire::kRead, &rejected) != 0, "source installation replacement denied");
  fixture.Replace(L"system/package-enabled-owners/" + Wide(kSource), kSourceOwner);
  const auto source2_dir = Wide(kSource) + L"-2";
  fixture.Directory(L"app/" + source2_dir);
  auto source2_file = fixture.File(L"app/" + source2_dir + L"/base.apk", "next-code-generation");
  fixture.Replace(L"system/package-resources/" + Wide(kSource), Policy(kSource, kSourceOwner, kOther, kAuth,
      ArchiveRow(L"base.apk", source2_file), source2_dir));
  Require(open(relative, wire::kRead, &rejected) != 0, "old code path denied after current source generation changes");
  Handle public_source;
  Require(open(source2_dir + L"/base.apk", wire::kRead, &public_source) == 0
      && Read(public_source.get()) == "next-code-generation", "known current public source opens without metadata discovery or pair grant");
  fixture.Replace(L"system/package-resources/" + Wide(kSource), Policy(kSource, kSourceOwner, kGeneration, kAuth, source_archives));
  fixture.Replace(L"system/package-enabled-owners/" + Wide(kReader), kOther);
  Require(open(relative, wire::kRead, &rejected) != 0, "reader installation replacement denied");
  fixture.Replace(L"system/package-enabled-owners/" + Wide(kReader), owner);

  // Production rooted deletion must work even with the foreign resource FD and
  // real read-only section still retained; neither can pin the provider install.
  Handle root(CreateFileW(fixture.root.c_str(), FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShare, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  rooted::Roots roots{root.get(), INVALID_HANDLE_VALUE};
  Require(rooted::Remove(roots, rooted::Area::kCredential, source_dir + L"/base.apk", false) == 0, "production unlink with foreign FD and mapping alive");
  Write(source_file, "provider-resource-v2");
  Require(open(relative, wire::kRead, &rejected) != 0, "replacement file ID denied under old source index");
  Require(Read(retained.get()) == "provider-resource-v1" && !std::memcmp(view, "provider-resource-v1", 20), "retained original generation after replacement");
  UnmapViewOfFile(view); mapping.reset();
  source_archives = ArchiveRow(L"base.apk", source_file) + ArchiveRow(L"split_config.en.apk", split_file);
  fixture.Replace(L"system/package-resources/" + Wide(kSource), Policy(kSource, kSourceOwner, kOther, kOther, source_archives));
  fixture.Replace(L"system/package-resources/" + Wide(kReader), Policy(kReader, owner, kGeneration, kOther, reader_archive));
  Handle replacement;
  Require(open(relative, wire::kRead, &replacement) == 0 && Read(replacement.get()) == "provider-resource-v2", "reauthorized replacement actual bytes");
  resource::Snapshot before_tamper, after_tamper;
  Require(resource::Inspect(replacement.get(), &before_tamper), "inspect pre-tamper file object");
  Write(source_file, "provider-resource-X2");
  Require(resource::Inspect(replacement.get(), &after_tamper) &&
      !std::memcmp(before_tamper.id.FileId.Identifier, after_tamper.id.FileId.Identifier, sizeof(before_tamper.id.FileId.Identifier)) &&
      before_tamper.info.nFileSizeLow == after_tamper.info.nFileSizeLow, "tamper retained identical file ID and length");
  Require(open(relative, wire::kRead, &rejected) != 0, "same-object same-size digest tamper rejected");
  Write(source_file, "provider-resource-v2");
  Handle restored;
  Require(open(relative, wire::kRead, &restored) == 0 && Read(restored.get()) == "provider-resource-v2", "verified archive bytes restored");
  auto hardlink = fixture.Path(L"outside/hardlink"); fixture.files.push_back(hardlink);
  Require(CreateHardLinkW(hardlink.c_str(), source_file.c_str(), nullptr), "actual hardlink control");
  Require(open(relative, wire::kRead, &rejected) != 0, "hardlinked archive rejected");
  Require(DeleteFileW(hardlink.c_str()), "remove owned hardlink control");
  auto alias = fixture.Path(source_dir + L"/split_alias.apk"); fixture.files.push_back(alias);
  Require(CreateSymbolicLinkW(alias.c_str(), private_file.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE), "actual file reparse control");
  auto alias_policy = Policy(kSource, kSourceOwner, kOther, kOther, source_archives + ArchiveRow(L"split_alias.apk", private_file));
  fixture.Replace(L"system/package-resources/" + Wide(kSource), alias_policy);
  Require(open(Wide(kSource) + L"-1/split_alias.apk", wire::kRead, &rejected) != 0, "indexed reparse archive rejected");
  auto root_link = fixture.root + L"-link"; fixture.directory_links.push_back(root_link);
  Require(CreateSymbolicLinkW(root_link.c_str(), fixture.root.c_str(), SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE), "actual root reparse control");
  auto operation = request; operation.path_units = static_cast<uint32_t>(relative.size()); bool created = false;
  Require(resource::Dispatch(root_link.c_str(), *peer, operation, relative, L"", &rejected, &created,
      [&] { return registry.Live(peer); }) != 0, "redirected data root rejected");
  unsigned cancel_checks = 0;
  Require(resource::Dispatch(fixture.root.c_str(), *peer, operation, relative, L"", &rejected, &created,
      [&] { return registry.Live(peer) && ++cancel_checks < 3; }) != 0 && cancel_checks >= 3 && !rejected,
      "cancellation during actual chunked archive hashing delivers no handle");
  peers::Registry control_registry(live.principal);
  Handle control_process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, live.pid));
  Require(control_registry.Enroll(std::move(control_process), live.pid, live.birth, peers::Role::kLauncher, 2000, {}, nullptr),
      "enroll actual native control role");
  auto control = control_registry.FindGeneration(live.pid, live.birth, peers::Role::kLauncher);
  Require(control && resource::Dispatch(fixture.root.c_str(), *control, operation, relative, L"", &rejected, &created,
      [&] { return control_registry.Live(control); }) != 0 && !rejected, "non-application control role cannot obtain resource capability");
  Require(registry.RevokeInstallation(installation) && !registry.Live(peer), "revoke actual reader enrollment");
  Require(open(relative, wire::kRead, &rejected) != 0 && !rejected && Read(restored.get()) == "provider-resource-v2",
      "revoked enrollment cannot reopen while retained readonly bytes remain valid");
  resource::Policy parsed;
  Require(!resource::Parse(reader_policy + "uid=10000\n", &parsed), "duplicate field rejected");
  Require(!resource::Parse(reader_policy + "unknown=value\n", &parsed), "unknown policy field rejected");
  auto bad_uid = reader_policy;
  bad_uid.replace(bad_uid.find("uid=10000\n"), std::strlen("uid=10000\n"), "uid=9999\n");
  Require(!resource::Parse(bad_uid, &parsed), "non-application policy UID rejected");
  Require(!resource::Parse(Policy(kSource, kSourceOwner, kOther, kAuth,
      source_archives + ArchiveRow(L"split_CONFIG.en.apk", split_file)), &parsed), "case-colliding archive index rejected");
  std::puts("PASS package resources: actual enrolled reader and rooted Windows files; readonly/share-delete, mapped replacement, owner/generation revocation, digest tamper, split, hardlink/reparse. ART widgets and cross-AppContainer IPC are separate gates.");
  return 0;
}
}
int main() {
  try { return Run(); }
  catch (const std::exception& failure) { std::fprintf(stderr, "FAIL package resources: %s\n", failure.what()); return 1; }
}
