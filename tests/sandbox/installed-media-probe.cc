// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include <windows.h>
#include <dirent.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>
#include <gesher/storage_policy.h>
#include <gesher/binder_endpoint.h>
#include <gesher/rooted_storage_wire.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "services_zygote.h"

namespace {
namespace fs = std::filesystem;
namespace launch = gesher::zygote;
namespace wire = gesher::rooted_storage_wire;
constexpr char kPackage[] = "gesher.fixture.media";
constexpr char kInstallation[] = "00000000-0000-0003-0000-000000000000";
constexpr wchar_t kPackagePath[] = L"gesher.fixture.media";
std::u16string U16(const std::wstring& value) { return {value.begin(), value.end()}; }
std::u16string Quote(const fs::path& path) { return u"\"" + U16(path.native()) + u"\""; }
bool Check(bool passed, const char* message) {
  const DWORD native_error = GetLastError();
  const int error = errno;
  std::cout << (passed ? "ok " : "FAIL ") << message << " errno=" << error
            << " win32=" << native_error << std::endl;
  return passed;
}
bool Read(const std::string& path, char expected) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char b = 0;
  const bool result = read(fd, &b, 1) == 1 && b == expected;
  close(fd);
  return result;
}
bool Denied(const std::string& path) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd == -1) return errno == EACCES;
  close(fd);
  return false;
}
bool Write(const std::string& path) {
  const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
  if (fd == -1) return false;
  const bool result = write(fd, "x", 1) == 1;
  close(fd);
  return result;
}
bool List(const std::string& path, const char* expected) {
  DIR* dir = opendir(path.c_str());
  if (!dir) return false;
  bool found = false;
  while (const dirent* next = readdir(dir)) {
    found |= std::string_view(next->d_name) == expected;
  }
  closedir(dir);
  return found;
}

bool ListingDenied(const std::string& path) {
  DIR* dir = opendir(path.c_str());
  if (!dir) return errno == EACCES;
  closedir(dir);
  return false;
}

bool CheckSqliteAccess(const std::string& path, bool expected_write) {
  auto* vfs = sqlite3_vfs_find(nullptr);
  char name[32768]{};
  int readable = 0, writable = -1;
  return vfs && vfs->xFullPathname(vfs, path.c_str(), sizeof(name), name) == SQLITE_OK &&
      vfs->xAccess(vfs, name, SQLITE_ACCESS_READ, &readable) == SQLITE_OK && readable == 1 &&
      vfs->xAccess(vfs, name, SQLITE_ACCESS_READWRITE, &writable) == SQLITE_OK &&
      writable == static_cast<int>(expected_write);
}

template <typename Predicate>
bool WaitFor(Predicate ready, ULONGLONG timeout = 10000) {
  const ULONGLONG deadline = GetTickCount64() + timeout;
  do {
    if (ready()) return true;
    Sleep(10);
  } while (GetTickCount64() < deadline);
  return false;
}

bool LogContains(const fs::path& path, std::string_view marker) {
  std::ifstream input(path);
  for (std::string line; std::getline(input, line);) {
    if (line == marker) return true;
  }
  return false;
}

bool CheckLivePolicy(const std::string& photo) {
  const int held = open(photo.c_str(), O_RDONLY | O_CLOEXEC);
  if (held < 0) return false;
  std::cout << "ready to revoke image grant" << std::endl;
  bool ok = Check(WaitFor([&] { return Denied(photo); }), "fresh opens observe live downgrade");
  char byte = 0;
  ok &= Check(read(held, &byte, 1) == 1 && byte == 'P', "issued file handle retains its original access");
  close(held);
  std::cout << "ready to restore image grant" << std::endl;
  ok &= Check(WaitFor([&] { return Read(photo, 'P'); }), "fresh opens observe restored grant");
  return ok;
}

// What the app's own token gets from the kernel for a directory's attributes,
// with no access to its contents: the direct answer the POSIX layer sees before
// it asks the broker.
DWORD DirectAttributeError(const fs::path& path) {
  const HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return GetLastError();
  CloseHandle(handle);
  return ERROR_SUCCESS;
}

// A Unix SQLite VFS (and SQLCipher's) lstat()s every parent of an absolute
// database path. This checks that walk with the real POSIX calls through the
// app's own package and databases directories. It does not run that VFS:
// the SQLite linked here is the Win32 one, so the database round trip at the
// end is only an ordinary private-database smoke test.
//
// The Server makes `dir` and `dir/data` unreadable to the AppContainer (no
// package ACE) and grants it only its own package directory, so the direct
// kernel check fails for those ancestors and the broker fallback is what must
// answer. Above `dir` the host's own ACLs decide; they are reported, not forced.
bool CheckDataAncestors(const fs::path& dir) {
  const fs::path data = dir / L"data";
  const fs::path package = data / kPackagePath;
  const fs::path databases = package / L"databases";
  const auto sibling = data / L"other.app";
  std::vector<fs::path> parents;  // every non-root parent, outermost first
  for (fs::path at = databases; at.has_relative_path(); at = at.parent_path()) {
    parents.insert(parents.begin(), at);
  }
  bool ok = Check(parents.size() >= 4 && parents.back() == databases,
      "database path has a real chain of parents below the drive root");

  // 1. The direct kernel answer comes first, before any POSIX call below.
  for (const auto& ancestor : parents) {
    const DWORD direct = DirectAttributeError(ancestor);
    std::cout << "info direct READ_ATTRIBUTES " << ancestor.generic_string() << " win32=" << direct << std::endl;
    if (ancestor == dir || ancestor == data) {
      ok &= Check(direct == ERROR_ACCESS_DENIED,
          "direct READ_ATTRIBUTES of a host-owned ancestor is denied to the AppContainer");
    } else if (ancestor == package || ancestor == databases) {
      ok &= Check(direct == ERROR_SUCCESS, "the app's own package directories are granted directly");
    }
  }
  ok &= Check(DirectAttributeError(sibling) == ERROR_ACCESS_DENIED,
      "direct READ_ATTRIBUTES of a sibling package directory is denied");

  // 2. Real POSIX lstat, stat and access(F_OK) on every parent, outermost
  // first. Where the broker is the authority, its answer must be the same
  // directory, with the same identity and times.
  wire::DataAncestor info{};
  std::set<std::pair<uint64_t, uint64_t>> identities;
  const time_t now = time(nullptr);
  for (const auto& ancestor : parents) {
    const std::string path = ancestor.generic_string();
    struct stat record{}, target{};
    bool passed = lstat(path.c_str(), &record) == 0 && stat(path.c_str(), &target) == 0 &&
        access(path.c_str(), F_OK) == 0 && S_ISDIR(record.st_mode) && S_ISDIR(target.st_mode) &&
        record.st_ino == target.st_ino && record.st_dev == target.st_dev &&
        record.st_ino != 0 && record.st_dev != 0 && record.st_nlink >= 1 &&
        record.st_mtim.tv_sec >= 946684800 && record.st_mtim.tv_sec <= now + 86400 &&
        identities.insert({record.st_dev, record.st_ino}).second;
    const bool selector = ancestor != package && ancestor != databases;
    if (passed && selector) {
      passed = gesher::binder_endpoint::QueryDataAncestor(ancestor.native(), &info) == 0 &&
          record.st_ino == info.inode && record.st_dev == info.volume && record.st_nlink == info.links;
      // Shared runner parents may legitimately change between the two calls.
      // Compare modification time only on directories this fixture controls.
      if (passed && (ancestor == dir || ancestor == data)) {
        passed = llabs(static_cast<long long>(record.st_mtim.tv_sec) -
            (info.modified / 10000000 - 11644473600LL)) <= 2;
      }
    } else if (passed) {
      // The package and databases directories are not selectors: the broker
      // must refuse them even though the app can see them itself.
      passed = gesher::binder_endpoint::QueryDataAncestor(ancestor.native(), &info) != 0;
    }
    ok &= Check(passed, ("real POSIX lstat, stat and F_OK walk parent " + path).c_str());
  }
  ok &= Check(ListingDenied(data.generic_string()) &&
      access(data.generic_string().c_str(), R_OK) != 0 && access(data.generic_string().c_str(), W_OK) != 0,
      "ancestor metadata does not confer list, read or write access");
  struct stat denied{};
  ok &= Check(lstat(sibling.generic_string().c_str(), &denied) != 0 &&
      gesher::binder_endpoint::QueryDataAncestor(sibling.native(), &info) != 0 &&
      gesher::binder_endpoint::QueryDataAncestor((data / L"..").native(), &info) != 0 &&
      gesher::binder_endpoint::QueryDataAncestor((dir / L"dat").native(), &info) != 0,
      "sibling, traversal and partial component are denied by the authority");

  // 3. Ordinary Win32-VFS SQLite in the app's own private directory: smoke
  // only (create, commit, read back). Not the Unix VFS and not SQLCipher.
  const fs::path file = databases / L"canonical.db";
  const std::string database = file.generic_string();
  sqlite3* db = nullptr;
  bool committed = sqlite3_open_v2(database.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK &&
      sqlite3_exec(db, "CREATE TABLE sample(id INTEGER PRIMARY KEY, value TEXT)", nullptr, nullptr, nullptr) == SQLITE_OK &&
      sqlite3_exec(db, "INSERT INTO sample(value) VALUES ('committed')", nullptr, nullptr, nullptr) == SQLITE_OK;
  if (db) sqlite3_close(db);
  db = nullptr;
  std::string value;
  if (committed && sqlite3_open_v2(database.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
    const auto read = [](void* out, int, char** values, char**) {
      if (values[0]) static_cast<std::string*>(out)->assign(values[0]);
      return 0;
    };
    committed = sqlite3_exec(db, "SELECT value FROM sample", read, &value, nullptr) == SQLITE_OK && value == "committed";
  } else {
    committed = false;
  }
  if (db) sqlite3_close(db);
  struct stat created{};
  ok &= Check(committed && lstat(database.c_str(), &created) == 0 && S_ISREG(created.st_mode),
      "ordinary Win32-VFS SQLite creates, commits and reads a private database (smoke only)");
  return ok;
}

int Guest(const fs::path& dir, const std::wstring& mode) {
  gesher::InitializeExternalStoragePolicy();
  gesher::process_identity::Process process;
  if (!Check(gesher::process_identity::ReadLiveProcess(GetCurrentProcess(), &process) &&
      process.principal.container.size != 0 && gesher::binder_endpoint::Current().IsGuest(),
      "actual installed lowbox private Binder admission")) return 1;
  const auto media = dir / L"media" / L"0";
  const std::string root = media.generic_string();
  const std::string photo = root + "/DCIM/photo.jpg";
  const std::string movie = root + "/DCIM/movie.mp4";
  const std::string secret = root + "/Android/data/other.app/secret.jpg";
  const std::string own = root + "/Android/data/" + kPackage + "/own.txt";
  const auto runtime_data = dir / L"runtime-data";
  const HANDLE safe_raw = CreateFileW(runtime_data.c_str(), GENERIC_READ, FILE_SHARE_READ,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  bool ok = Check(safe_raw != INVALID_HANDLE_VALUE, "kernel grants a host-approved runtime file");
  if (safe_raw != INVALID_HANDLE_VALUE) CloseHandle(safe_raw);
  ok &= Check(Read(runtime_data.generic_string(), 'R'), "POSIX reads a host-approved runtime file");
  const HANDLE raw = CreateFileW((media / L"DCIM" / L"photo.jpg").c_str(), GENERIC_READ,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (raw != INVALID_HANDLE_VALUE) CloseHandle(raw);
  ok &= Check(raw == INVALID_HANDLE_VALUE, "no raw native ACL grant for shared media");
  if (mode == L"stale") return !(ok && Check(Denied(photo) && Denied(own), "stale installation cannot use snapshot"));
  ok &= Check(Denied(secret) && Read(own, 'O'), "other private rejected and own external allowed");
  wire::Request request;
  request.operation = wire::Op::kOpen;
  request.source_area = wire::kInstalledMedia;
  std::wstring escaping = L"DCIM/../DCIM/photo.jpg";
  request.path_units = escaping.size();
  wire::Reply reply;
  ok &= Check(gesher::binder_endpoint::InstalledMedia(request, escaping, L"", &reply) != 0 &&
      reply.handle == 0, "wire relative traversal refused");
  if (mode == L"media") {
    ok &= CheckDataAncestors(dir);
    ok &= Check(Read(photo, 'P') && Denied(movie), "exact installed grant allows images only");
    ok &= Check(List(root + "/DCIM", "photo.jpg") && !List(root + "/Android/data", "other.app"), "shared directory traversal only");
    struct stat info{};
    ok &= Check(stat(photo.c_str(), &info) == 0 && info.st_size == 1 &&
        access(photo.c_str(), R_OK) == 0 && access(photo.c_str(), W_OK) == -1,
        "metadata and access follow host media authorization");
    ok &= Check(CheckSqliteAccess(photo, false) && CheckSqliteAccess(root + "/DCIM", false),
        "SQLite reports the real read-only media grant for a file and directory");
    const int fd = open((root + "/DCIM").c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const int child = fd < 0 ? -1 : openat(fd, "photo.jpg", O_RDONLY | O_CLOEXEC);
    if (child >= 0) close(child);
    if (fd >= 0) close(fd);
    ok &= Check(child >= 0, "relative directory descriptor opens right file");
    ok &= Check(!Write(photo), "image permission does not grant write");
    std::array<bool, 8> simultaneous{};
    std::array<std::thread, simultaneous.size()> requests;
    for (size_t index = 0; index < requests.size(); ++index) {
      requests[index] = std::thread([&, index] {
        simultaneous[index] = Read(photo, 'P') && List(root + "/DCIM", "photo.jpg");
      });
    }
    for (auto& request : requests) request.join();
    bool completed = true;
    for (const bool success : simultaneous) completed &= success;
    ok &= Check(completed, "simultaneous authorised opens and directory cursors complete");
    ok &= CheckLivePolicy(photo);
  } else if (mode == L"scoped") {
    ok &= Check(Denied(photo) && Denied(movie), "scoped grants are mediated through providers");
    ok &= Check(ListingDenied(root), "scoped caller cannot list the shared root");
  } else {
    const auto made = root + "/new";
    const auto first = made + "/first.txt";
    const auto second = made + "/second.txt";
    ok &= Check(CheckSqliteAccess(photo, true) && CheckSqliteAccess(root + "/DCIM", true),
        "SQLite reports the authenticated manager write grant for a file and directory");
    ok &= Check(Read(movie, 'V') && mkdir(made.c_str(), 0755) == 0 && Write(first),
        "manager creates a shared directory and child");
    ok &= Check(List(root, "new") && List(made, "first.txt") && List(root, "new"),
        "manager lists the new directory on fresh root cursors and can list the child");
    ok &= Check(ListingDenied(root + "/Android/data"), "manager cannot list private siblings");
    ok &= Check(rename(first.c_str(), second.c_str()) == 0 && Read(second, 'x') &&
        unlink(second.c_str()) == 0 && rmdir(made.c_str()) == 0,
        "manager reads and writes through actual rooted file operations");
  }
  return !ok;
}

int Wait(int pid, ULONGLONG timeout = 10000) {
  if (pid <= 0) return pid;
  const ULONGLONG deadline = GetTickCount64() + timeout;
  while (GetTickCount64() < deadline) {
    const int exit = launch::ExitCode(pid);
    if (exit != STILL_ACTIVE) return exit;
    Sleep(10);
  }
  launch::KillChild(pid, launch::ChildStartTime(pid));
  return -1;
}

bool Publish(const fs::path& snapshot, const char* mode, const char* installation) {
  auto staged = snapshot;
  staged += L".tmp";
  {
    std::ofstream output(staged, std::ios::binary | std::ios::trunc);
    if (!output) {
      const DWORD native_error = GetLastError();
      const int error = errno;
      const auto state = output.rdstate();
      std::cout << "policy publication failure phase=open mode=" << mode
                << " stream_state=" << state << " errno=" << error
                << " win32=" << native_error << std::endl;
      return false;
    }
    output << "v=1\npkg=" << kPackage << "\nuid=11007\ninstallation=" << installation
           << "\nmode=" << mode << "\nmedia_mask=1\n";
    output.close();
    if (!output) {
      const DWORD native_error = GetLastError();
      const int error = errno;
      const auto state = output.rdstate();
      std::cout << "policy publication failure phase=write-close mode=" << mode
                << " stream_state=" << state << " errno=" << error
                << " win32=" << native_error << std::endl;
      return false;
    }
  }
  // Match ExternalStorageAccess's production POSIX atomic replacement. The
  // legacy Win32 replacement rejects an open target even when its legitimate
  // policy reader shares deletion; the existing POSIX rename preserves it.
  const auto from = staged.generic_string(), to = snapshot.generic_string();
  if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), 0) == 0) return true;
  const DWORD native_error = GetLastError();
  const int error = errno;
  std::cout << "policy publication failure phase=replace mode=" << mode
            << " errno=" << error << " win32=" << native_error << std::endl;
  return false;
}

int Server(const fs::path& dir) {
  if (!launch::HasProtectedLaunchAuthority()) return 1;
  const auto exe = fs::path(launch::ExePath());
  const std::u16string profile = U16(dir.filename().native());
  if (launch::EnsureAppContainer(profile, profile) ||
      // The app's own package directory (and so its databases): what the real
      // installer grants it. Nothing above it and no sibling is granted.
      launch::GrantToAppContainer(U16((dir / L"data" / kPackagePath).native()),
          profile, FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE | DELETE | FILE_DELETE_CHILD, true) ||
      launch::GrantToAppContainer(U16(exe.native()), profile, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, false) ||
      launch::GrantToAppContainer(U16((dir / L"runtime-data").native()), profile, FILE_GENERIC_READ, false)) return 1;
  bool ok = true;
  uint64_t sequence = 0;
  const auto snapshot = dir / L"system" / L"storage-policy" / kPackagePath;
  for (const wchar_t* operation : {L"media", L"manager", L"scoped", L"stale"}) {
    const std::wstring_view mode(operation);
    const char* access = mode == L"manager" ? "MANAGER" : mode == L"scoped" ? "SCOPED" : "MEDIA_RO";
    if (!Publish(snapshot, access, mode == L"stale" ? "stale" : kInstallation)) {
      ok = false;
      break;
    }
    const auto log = dir / (std::wstring(operation) + L".log");
    std::array<uint8_t, 16> installation{};
    installation[0] = 3;
    const int pid = launch::SpawnProtectedApp(Quote(exe) + u" --guest " + Quote(dir) + u" " + U16(operation),
        {u"GESHER_APP_PACKAGE=gesher.fixture.media", u"GESHER_UID=11007"}, {},
        U16(log.native()),
        {profile, U16(kPackagePath), {u"gesherBinderClient"}}, 11007, installation, ++sequence, 0, false);
    if (mode == L"media" && pid > 0) {
      // Readiness includes guest startup and its concurrent file checks. It
      // must not share the shorter permission-observation deadline.
      // CheckLivePolicy still requires each real grant change within 10s.
      const bool revoke_ready = WaitFor([&] { return LogContains(log, "ready to revoke image grant"); }, 30000);
      std::cout << "policy publication readiness phase=revoke observed=" << revoke_ready << std::endl;
      HANDLE policy_reader = CreateFileW(snapshot.c_str(), GENERIC_READ,
          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      ok &= Check(revoke_ready &&
          Publish(snapshot, "SCOPED", kInstallation), "publish an atomic downgrade while the guest runs");
      std::array<char, 512> original{};
      DWORD original_bytes = 0;
      const bool retained = policy_reader != INVALID_HANDLE_VALUE &&
          ReadFile(policy_reader, original.data(), static_cast<DWORD>(original.size()), &original_bytes, nullptr) &&
          std::string_view(original.data(), original_bytes).find("\nmode=MEDIA_RO\n") != std::string_view::npos;
      if (policy_reader != INVALID_HANDLE_VALUE) CloseHandle(policy_reader);
      ok &= Check(retained, "in-flight policy reader retains its original snapshot across the atomic downgrade");
      const bool restore_ready = WaitFor([&] { return LogContains(log, "ready to restore image grant"); }, 30000);
      std::cout << "policy publication readiness phase=restore observed=" << restore_ready << std::endl;
      ok &= Check(restore_ready &&
          Publish(snapshot, "MEDIA_RO", kInstallation), "restore the same installation's live grants");
    }
    ok &= Check(pid > 0 && Wait(pid) == 0, "guest scenario");
  }
  launch::DeleteAppContainer(profile);
  return !ok;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc == 4 && std::wstring_view(argv[1]) == L"--guest") return Guest(argv[2], argv[3]);
  if (argc == 3 && std::wstring_view(argv[1]) == L"--server") return Server(argv[2]);
  if (argc != 3) {
    std::puts("Usage: appcontainer_installed_media_probe <runtime dir> <scratch parent>");
    return 2;
  }
  const fs::path runtime = fs::absolute(argv[1]);
  const auto device = L"media-qa-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
  const fs::path dir = fs::absolute(argv[2]) / device;
  const auto private_dir = dir / L"media" / L"0" / L"Android" / L"data";
  // The fixture's host-owned root has no package ACE, so the AppContainer is
  // denied its attributes directly (ancestor metadata must come from the broker).
  // Everything below inherits that; only the package directory is granted later.
  fs::create_directories(dir);
  if (const auto error = launch::ProtectPrivateStorage(U16(dir.native()))) {
    std::cout << "FAIL protect the fixture root from package ACEs win32=" << error << std::endl;
    return 1;
  }
  fs::create_directories(dir / L"data" / kPackagePath / L"databases");
  fs::create_directories(dir / L"data" / L"other.app");
  fs::create_directories(private_dir / L"other.app");
  fs::create_directories(private_dir / kPackagePath);
  fs::create_directories(dir / L"media" / L"0" / L"DCIM");
  fs::create_directories(dir / L"system" / L"storage-policy");
  std::ofstream(dir / L"media" / L"0" / L"DCIM" / L"photo.jpg", std::ios::binary) << 'P';
  std::ofstream(dir / L"media" / L"0" / L"DCIM" / L"movie.mp4", std::ios::binary) << 'V';
  std::ofstream(private_dir / L"other.app" / L"secret.jpg", std::ios::binary) << 'S';
  std::ofstream(private_dir / kPackagePath / L"own.txt", std::ios::binary) << 'O';
  std::ofstream(dir / L"runtime-data", std::ios::binary) << 'R';
  const fs::path probe = dir / L"media-probe.exe";
  fs::copy_file(fs::path(launch::ExePath()), probe);
  const auto pids = launch::StartProtectedDevice(U16(device),
      {Quote(runtime / L"binderd.exe"), Quote(runtime / L"servicemanager.exe"), Quote(probe) + u" --server " + Quote(dir)},
      {U16((dir / L"binder.log").native()), U16((dir / L"manager.log").native()), U16((dir / L"server.log").native())},
      {u"GESHER_BINDER=" + U16(device), u"GESHER_SANDBOX=appcontainer-trusted",
       u"ANDROID_DATA=" + U16(dir.native()), u"GESHER_ANDROID_DATA_HOST_PATH=" + U16(dir.native())});
  std::wcout << dir << std::endl;
  // The server runs four children, including both live-policy handshakes.
  // Do not kill it at one child's 10s observation deadline.
  if (pids.size() != 3 || Wait(pids[2], 120000) != 0) {
    for (const auto* log : {L"server.log", L"media.log", L"manager.log", L"scoped.log", L"stale.log"}) {
      std::ifstream input(dir / log);
      if (input.peek() != std::ifstream::traits_type::eof()) std::cout << input.rdbuf();
    }
    return 1;
  }
  // The media guest's report, so the run shows which ancestors the kernel
  // denied directly and what the POSIX walk then observed.
  std::ifstream media(dir / L"media.log");
  if (media.peek() != std::ifstream::traits_type::eof()) std::cout << media.rdbuf() << std::flush;
  std::puts("installed media probe all passed");
  return 0;
}
