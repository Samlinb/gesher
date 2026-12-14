// gesher-base probe (ADR 0045, docs/posix.md): the path calls through the
// path model (other drives as /mnt/<drive>, long and non-ASCII names, rename,
// links, access, fopen, names with characters Windows reserves), /proc/self
// and /etc/timezone, inotify (alone and in epoll), and the process model
// (getppid, kill between processes, resource limits), built against gesher-base's Linux headers like AOSP code.
//
//   posix_probe                 all checks; prints "all passed" and exits 0
//   posix_probe --fork-captures  check private descriptor pins across a clone
//   posix_probe --timezone      prints the content of /etc/timezone
//   posix_probe --child <mode>  a child for the kill checks (below)
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <gesher/file_description.h>
#include <gesher/fork.h>
#include <locale.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/capability.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <windows.h>

#include <initializer_list>
#include <string>
#include <vector>

static int fails = 0;
#define CHECK(c)                                                              \
  do {                                                                        \
    if (!(c)) {                                                               \
      printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno);           \
      ++fails;                                                                \
    }                                                                         \
  } while (0)

static std::string ReadAll(const char* path) {
  std::string s;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return "<" + std::to_string(errno) + ">";
  char buf[4096];
  int n;
  while ((n = read(fd, buf, sizeof(buf))) > 0) s.append(buf, n);
  close(fd);
  return s;
}

static bool PutFile(const std::string& path, const std::string& content) {
  FILE* f = fopen(path.c_str(), "w");
  if (f == nullptr) return false;
  bool ok = fwrite(content.data(), 1, content.size(), f) == content.size();
  return fclose(f) == 0 && ok;
}

static std::string FileContent(const std::string& path) {
  FILE* f = fopen(path.c_str(), "rb");
  if (f == nullptr) return "<none>";
  std::string s;
  char buf[256];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
  fclose(f);
  return s;
}

static bool Exists(const std::string& path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0;
}

static int RemoveTree(const char* path, const struct stat*, int flag, struct FTW*) {
  return flag == FTW_DP ? rmdir(path) : unlink(path);
}

// --- descriptor controls ---------------------------------------------------------------

// Use the public two-argument getters alongside real integer setters and
// duplication, through the host POSIX library that ART uses.
static void DescriptorControls() {
  int fd = memfd_create("posix-fcntl", MFD_CLOEXEC);
  CHECK(fd >= 0);
  if (fd >= 0) {
    CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    // A 64-bit Android kernel reports O_LARGEFILE for every regular file description.
    CHECK(fcntl(fd, F_GETFL) == (O_RDWR | O_LARGEFILE));
    CHECK(fcntl(fd, F_GET_SEALS) >= 0);
    CHECK(fcntl(fd, F_SETFD, 0) == 0 && fcntl(fd, F_GETFD) == 0);
    CHECK(fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
          fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(write(fd, "ok", 2) == 2 && lseek(fd, 0, SEEK_SET) == 0);
    int plain = fcntl(fd, F_DUPFD, 32);
    int cloexec = fcntl(fd, F_DUPFD_CLOEXEC, 32);
    CHECK(plain >= 32 && plain != fd);
    CHECK(cloexec >= 32 && cloexec != fd && cloexec != plain);
    CHECK(close(fd) == 0);
    if (plain >= 0) {
      char bytes[2] = {};
      CHECK(fcntl(plain, F_GETFD) == 0);
      CHECK(read(plain, bytes, sizeof(bytes)) == static_cast<ssize_t>(sizeof(bytes)) &&
            memcmp(bytes, "ok", sizeof(bytes)) == 0);
      CHECK(close(plain) == 0);
    }
    if (cloexec >= 0) {
      CHECK(fcntl(cloexec, F_GETFD) == FD_CLOEXEC);
      CHECK(close(cloexec) == 0);
    }
  }

  int event = eventfd(0, EFD_CLOEXEC);
  CHECK(event >= 0);
  if (event >= 0) {
    CHECK(fcntl(event, F_GETFL) == O_RDWR);
    CHECK(fcntl(event, F_SETFL, O_NONBLOCK) == 0);
    CHECK(fcntl(event, F_GETFL) == (O_RDWR | O_NONBLOCK));
    CHECK(fcntl(event, F_SETFL, 0) == 0);
    CHECK(fcntl(event, F_GETFL) == O_RDWR);
    CHECK(close(event) == 0);
  }
}

// --- paths ---------------------------------------------------------------------------

// Compare the public adapters with an independently supplied native directory
// on the same volume. Free space can change between queries; total capacity is
// stable. OtherDrive supplies TEMP's native path rather than the current drive.
static void FilesystemSpace(const std::string& path, const wchar_t* native_directory) {
  ULARGE_INTEGER avail, total, free_bytes;
  bool native_ok = GetDiskFreeSpaceExW(native_directory, &avail, &total, &free_bytes);
  CHECK(native_ok);
  struct statvfs by_path{}, by_fd{};
  int path_result = statvfs(path.c_str(), &by_path);
  CHECK(path_result == 0 && by_path.f_bsize > 0 && by_path.f_frsize > 0);
  CHECK(native_ok && path_result == 0 && by_path.f_frsize > 0 &&
        by_path.f_blocks == total.QuadPart / by_path.f_frsize);
  int fd = open(path.c_str(), O_RDONLY);
  CHECK(fd >= 0);
  if (fd >= 0) {
    int fd_result = fstatvfs(fd, &by_fd);
    CHECK(fd_result == 0 && by_fd.f_bsize == by_path.f_bsize &&
          by_fd.f_frsize == by_path.f_frsize && by_fd.f_blocks == by_path.f_blocks);
    CHECK(close(fd) == 0);
  }
}

static void Paths(const std::string& dir) {
  wchar_t native_directory[32768];
  DWORD native_length = GetCurrentDirectoryW(32768, native_directory);
  CHECK(native_length > 0 && native_length < 32768);
  if (native_length == 0 || native_length >= 32768) return;
  FilesystemSpace(dir, native_directory);
  struct statvfs unavailable;
  memset(&unavailable, 0xa5, sizeof(unavailable));
  struct statvfs unchanged = unavailable;
  errno = 0;
  CHECK(fstatvfs(-1, &unavailable) == -1 && errno == EBADF &&
        memcmp(&unavailable, &unchanged, sizeof(unavailable)) == 0);
  std::string missing = "posix-probe-" + std::to_string(GetCurrentProcessId()) + "/not-created/space";
  errno = 0;
  CHECK(statvfs(missing.c_str(), &unavailable) == -1 && errno == ENOENT &&
        memcmp(&unavailable, &unchanged, sizeof(unavailable)) == 0);
  errno = 0;
  CHECK(statvfs("/mnt/unc/server", &unavailable) == -1 && errno == ENOENT &&
        memcmp(&unavailable, &unchanged, sizeof(unavailable)) == 0);
  struct statvfs data{};
  CHECK(statvfs("/data", &data) == 0 && data.f_bsize > 0 && data.f_blocks > 0);

  // A Hebrew name, and a path past MAX_PATH.
  std::string hebrew = dir + "/\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d.txt";  // shalom
  CHECK(PutFile(hebrew, "hello"));
  CHECK(FileContent(hebrew) == "hello");
  FilesystemSpace(hebrew, native_directory);
  DIR* d = opendir(dir.c_str());
  bool found = false;
  while (d != nullptr) {
    dirent* e = readdir(d);
    if (e == nullptr) break;
    found = found || strcmp(e->d_name, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d.txt") == 0;
    CHECK(e->d_ino != 0);
  }
  if (d != nullptr) closedir(d);
  CHECK(found);
  CHECK(access(hebrew.c_str(), R_OK | W_OK) == 0);
  CHECK(access(hebrew.c_str(), X_OK) == 0);  // no execute permission on Windows: any file runs
  CHECK(access((dir + "/missing").c_str(), F_OK) == -1 && errno == ENOENT);
  CHECK(access("/dev/null", R_OK | W_OK) == 0);
  CHECK(access("/proc/self/status", R_OK) == 0);

  std::string deep = dir;
  for (int i = 0; i < 12; ++i) {
    deep += "/a-rather-long-directory-name-" + std::to_string(i);
    CHECK(mkdir(deep.c_str(), 0755) == 0);
  }
  CHECK(deep.size() > 300);
  std::string deep_file = deep + "/file.txt";
  CHECK(PutFile(deep_file, "deep"));
  CHECK(FileContent(deep_file) == "deep");
  FilesystemSpace(deep, native_directory);
  FilesystemSpace(deep_file, native_directory);
  struct stat st;
  CHECK(stat(deep_file.c_str(), &st) == 0 && st.st_size == 4);
  char* real = realpath(deep_file.c_str(), nullptr);
  CHECK(real != nullptr && strstr(real, "a-rather-long-directory-name-11/file.txt") != nullptr &&
        strchr(real, ':') == nullptr);
  free(real);
  CHECK(rename(deep_file.c_str(), (deep + "/renamed.txt").c_str()) == 0);
  d = opendir(deep.c_str());
  CHECK(d != nullptr);
  if (d != nullptr) closedir(d);
  CHECK(nftw((dir + "/a-rather-long-directory-name-0").c_str(), RemoveTree, 8,
             FTW_DEPTH | FTW_PHYS) == 0);
  CHECK(!Exists(dir + "/a-rather-long-directory-name-0"));

  // rename: replaces atomically, an open file included; a directory replaces
  // an empty one; RENAME_NOREPLACE.
  std::string a = dir + "/a.txt", b = dir + "/b.txt";
  CHECK(PutFile(a, "A") && PutFile(b, "B"));
  int held = open(b.c_str(), O_RDONLY);
  CHECK(held >= 0);
  CHECK(rename(a.c_str(), b.c_str()) == 0);
  CHECK(FileContent(b) == "A" && !Exists(a));
  char c = 0;
  CHECK(read(held, &c, 1) == 1 && c == 'B');  // the old file, still open
  close(held);
  CHECK(PutFile(a, "A2"));
  CHECK(renameat2(AT_FDCWD, a.c_str(), AT_FDCWD, b.c_str(), RENAME_NOREPLACE) == -1 && errno == EEXIST);
  CHECK(rename(b.c_str(), b.c_str()) == 0);
  std::string d1 = dir + "/d1", d2 = dir + "/d2";
  CHECK(mkdir(d1.c_str(), 0755) == 0 && mkdir(d2.c_str(), 0755) == 0);
  CHECK(PutFile(d1 + "/x", "x"));
  CHECK(rename(d1.c_str(), d2.c_str()) == 0 && FileContent(d2 + "/x") == "x");
  CHECK(mkdir(d1.c_str(), 0755) == 0);
  CHECK(rename(d1.c_str(), d2.c_str()) == -1 && errno == ENOTEMPTY);
  CHECK(rename(a.c_str(), d2.c_str()) == -1 && errno == EISDIR);
  CHECK(rename(d1.c_str(), a.c_str()) == -1 && errno == ENOTDIR);
  CHECK(rename(d2.c_str(), (d2 + "/x/inside").c_str()) == -1);
  CHECK(remove(d1.c_str()) == 0 && remove(a.c_str()) == 0 && !Exists(d1) && !Exists(a));
  CHECK(unlinkat(AT_FDCWD, (d2 + "/x").c_str(), 0) == 0 &&
        unlinkat(AT_FDCWD, d2.c_str(), AT_REMOVEDIR) == 0);
  CHECK(rmdir(b.c_str()) == -1 && errno == ENOTDIR);

  // chmod: the owner's write permission is the read-only attribute.
  CHECK(chmod(b.c_str(), 0444) == 0 && stat(b.c_str(), &st) == 0 && (st.st_mode & 0666) == 0444 &&
        (st.st_mode & 0111) == 0111);
  CHECK(access(b.c_str(), W_OK) == -1 && errno == EACCES);
  CHECK(open(b.c_str(), O_WRONLY) == -1 && errno == EACCES);
  CHECK(chmod(b.c_str(), 0644) == 0 && access(b.c_str(), W_OK) == 0);
  int ro = open((dir + "/created-ro").c_str(), O_CREAT | O_WRONLY, 0444);
  CHECK(ro >= 0 && write(ro, "w", 1) == 1);  // the fd may write, as on Linux
  close(ro);
  CHECK(stat((dir + "/created-ro").c_str(), &st) == 0 && (st.st_mode & 0200) == 0);
  CHECK(unlink((dir + "/created-ro").c_str()) == 0);  // read-only files go too

  // fopen modes, with Linux's names.
  FILE* f = fopen((dir + "/f.txt").c_str(), "wx");
  CHECK(f != nullptr);
  if (f != nullptr) fclose(f);
  CHECK(fopen((dir + "/f.txt").c_str(), "wx") == nullptr && errno == EEXIST);
  f = fopen((dir + "/f.txt").c_str(), "a+e");
  CHECK(f != nullptr && fputs("line\r\n", f) >= 0);
  if (f != nullptr) fclose(f);
  CHECK(FileContent(dir + "/f.txt") == "line\r\n");  // binary: no CR translation
  f = fopen("/dev/null", "w");
  CHECK(f != nullptr && fputs("discarded", f) >= 0);
  if (f != nullptr) fclose(f);
  f = fopen("/proc/self/cmdline", "r");
  CHECK(f != nullptr);
  if (f != nullptr) fclose(f);
  CHECK(fopen((dir + "/missing/f").c_str(), "r") == nullptr && errno == ENOENT);

  // Hard and symbolic links.
  CHECK(link(b.c_str(), (dir + "/hard").c_str()) == 0);
  CHECK(stat(b.c_str(), &st) == 0 && st.st_nlink == 2);
  CHECK(unlink((dir + "/hard").c_str()) == 0);
  int sl = symlink("b.txt", (dir + "/link").c_str());
  if (sl == -1 && errno == EPERM) {
    printf("INFO symbolic links: no privilege to create them (EPERM); not checked\n");
  } else {
    CHECK(sl == 0);
    char target[256];
    ssize_t n = readlink((dir + "/link").c_str(), target, sizeof(target));
    CHECK(n == 5 && memcmp(target, "b.txt", 5) == 0);
    CHECK(lstat((dir + "/link").c_str(), &st) == 0 && S_ISLNK(st.st_mode) && st.st_size == 5);
    CHECK(stat((dir + "/link").c_str(), &st) == 0 && S_ISREG(st.st_mode));
    CHECK(FileContent(dir + "/link") == "A");
    CHECK(open((dir + "/link").c_str(), O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP);
    CHECK(readlink(b.c_str(), target, sizeof(target)) == -1 && errno == EINVAL);
    CHECK(symlink((dir + "/d-target").c_str(), (dir + "/dlink").c_str()) == 0);
    n = readlink((dir + "/dlink").c_str(), target, sizeof(target));
    CHECK(n > 0 && std::string(target, n) == dir + "/d-target");
    CHECK(unlink((dir + "/dlink").c_str()) == 0);
    struct stat at;
    CHECK(fstatat(AT_FDCWD, (dir + "/link").c_str(), &at, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(at.st_mode));
    CHECK(unlink((dir + "/link").c_str()) == 0 && Exists(b));
  }

  // mkdtemp, mkstemp.
  std::string templ = dir + "/tmp-XXXXXX";
  CHECK(mkdtemp(templ.data()) != nullptr && templ.find("XXXXXX") == std::string::npos);
  CHECK(Exists(templ) && rmdir(templ.c_str()) == 0);
  std::string ftempl = dir + "/f-XXXXXX.dat";
  int tf = mkstemps(ftempl.data(), 4);
  CHECK(tf >= 0 && ftempl.find("XXXXXX") == std::string::npos);
  close(tf);
  CHECK(unlink(ftempl.c_str()) == 0);

  // chdir and getcwd; fchdir.
  char cwd[4096];
  CHECK(getcwd(cwd, sizeof(cwd)) != nullptr);
  CHECK(chdir(dir.c_str()) == 0);
  CHECK(FileContent("b.txt") == "A");
  FilesystemSpace("b.txt", native_directory);
  int dfd = open(cwd, O_RDONLY | O_DIRECTORY);
  CHECK(dfd >= 0 && fchdir(dfd) == 0);
  close(dfd);
  char back[4096];
  CHECK(getcwd(back, sizeof(back)) != nullptr && strcmp(back, cwd) == 0);
  CHECK(unlink(b.c_str()) == 0 && unlink((dir + "/f.txt").c_str()) == 0 &&
        unlink(hebrew.c_str()) == 0);
}

// /mnt/<drive>: a path on another drive, with no colon.
static void OtherDrive() {
  char cwd[4096];
  getcwd(cwd, sizeof(cwd));
  int current = _getdrive();  // 1 = A:
  wchar_t temp[MAX_PATH];
  GetTempPathW(MAX_PATH, temp);
  wchar_t letter = towupper(temp[0]);
  if (temp[1] != L':' || letter - L'A' + 1 == current) {
    printf("INFO /mnt/<drive>: TEMP is on the current drive; no other drive to check\n");
    // The current drive under /mnt is the same file system.
    std::string self = std::string("/mnt/") + static_cast<char>('a' + current - 1) + cwd;
    struct stat a, b;
    CHECK(stat(self.c_str(), &a) == 0 && stat(cwd, &b) == 0 && a.st_ino == b.st_ino);
    wchar_t native_directory[32768];
    DWORD length = GetCurrentDirectoryW(32768, native_directory);
    CHECK(length > 0 && length < 32768);
    if (length > 0 && length < 32768) FilesystemSpace(self, native_directory);
    return;
  }
  char drive = static_cast<char>(towlower(letter));
  char temp_utf8[MAX_PATH * 3];
  WideCharToMultiByte(CP_UTF8, 0, temp + 2, -1, temp_utf8, sizeof(temp_utf8), nullptr, nullptr);
  std::string dir = std::string("/mnt/") + drive;
  for (char* p = temp_utf8; *p != '\0'; ++p) dir += *p == '\\' ? '/' : *p;
  if (dir.back() == '/') dir.pop_back();
  dir += "/gesher-posix-probe-" + std::to_string(GetCurrentProcessId());
  CHECK(mkdir(dir.c_str(), 0755) == 0);
  CHECK(PutFile(dir + "/x.txt", "other drive"));
  CHECK(FileContent(dir + "/x.txt") == "other drive");
  FilesystemSpace(dir, temp);
  FilesystemSpace(dir + "/x.txt", temp);
  char* real = realpath((dir + "/x.txt").c_str(), nullptr);
  CHECK(real != nullptr && strncmp(real, "/mnt/", 5) == 0 && real[5] == drive &&
        strchr(real, ':') == nullptr);
  free(real);
  CHECK(chdir(dir.c_str()) == 0);
  char now[4096];
  CHECK(getcwd(now, sizeof(now)) != nullptr && strcmp(now, "/") != 0 && strchr(now, ':') == nullptr);
  CHECK(FileContent("x.txt") == "other drive");
  // Back to where we were: a drive-less path now means the other drive, so
  // the way back names the first drive under /mnt.
  std::string home = std::string("/mnt/") + static_cast<char>('a' + current - 1) + cwd;
  CHECK(chdir(home.c_str()) == 0);
  CHECK(getcwd(now, sizeof(now)) != nullptr && strcmp(now, cwd) == 0);
  CHECK(unlink((dir + "/x.txt").c_str()) == 0 && rmdir(dir.c_str()) == 0);
  printf("INFO /mnt/%c: checked\n", drive);
}

// --- thread names ---------------------------------------------------------------------

// The Windows thread description of the calling thread, as UTF-8.
static std::string Description() {
  PWSTR text = nullptr;
  std::string result;
  if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &text)) && text != nullptr) {
    char utf8[256] = {};
    WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, sizeof(utf8), nullptr, nullptr);
    result = utf8;
    LocalFree(text);
  }
  return result;
}

static void* NameDetachedThread(void* done) {
  // ART's threads are detached; winpthreads alone fails these with ESRCH.
  char name[16] = {};
  CHECK(pthread_getname_np(pthread_self(), name, sizeof(name)) == 0 &&
        strcmp(name, "posix_probe") == 0);  // unnamed: the process's name, as on Linux
  CHECK(pthread_setname_np(pthread_self(), "ReferenceQueueD") == 0);
  CHECK(pthread_getname_np(pthread_self(), name, sizeof(name)) == 0 &&
        strcmp(name, "ReferenceQueueD") == 0);
  CHECK(Description() == "ReferenceQueueD");
  CHECK(gettid() != getpid());
  CHECK(syscall(SYS_gettid) == gettid());
  std::string comm = "/proc/self/task/" + std::to_string(gettid()) + "/comm";
  CHECK(ReadAll(comm.c_str()) == "ReferenceQueueD\n");
  CHECK(pthread_setname_np(pthread_self(), "sixteen-bytes-xx") == ERANGE);
  CHECK(pthread_getname_np(pthread_self(), name, 15) == ERANGE);
  CHECK(prctl(PR_SET_NAME, "a-name-longer-than-fifteen") == 0);
  CHECK(prctl(PR_GET_NAME, name) == 0 && strcmp(name, "a-name-longer-t") == 0);
  CHECK(Description() == "a-name-longer-t");
  CHECK(pthread_setname_np(pthread_self(), "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d") == 0);  // Hebrew
  CHECK(pthread_getname_np(pthread_self(), name, sizeof(name)) == 0 &&
        strcmp(name, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d") == 0);
  // A longer description (set by other code) is cut on a character boundary:
  // seven 2-byte letters, not 15 bytes ending in half a letter.
  SetThreadDescription(GetCurrentThread(), L"שלוםשלוםש");
  CHECK(pthread_getname_np(pthread_self(), name, sizeof(name)) == 0 && strlen(name) == 14 &&
        strcmp(name, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d\xd7\xa9\xd7\x9c\xd7\x95") == 0);
  CHECK(ReadAll(comm.c_str()) == "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d\xd7\xa9\xd7\x9c\xd7\x95\n");
  CHECK(prctl(PR_SET_NAME, "12345678901234\xd7\xa9") == 0);
  CHECK(prctl(PR_GET_NAME, name) == 0 && strcmp(name, "12345678901234") == 0);
  CHECK(Description() == "12345678901234");
  CHECK(prctl(PR_SET_NAME, static_cast<const char*>(nullptr)) == -1 && errno == EFAULT);
  CHECK(pthread_setname_np(pthread_self(), "") == 0);
  CHECK(pthread_getname_np(pthread_self(), name, sizeof(name)) == 0 && name[0] == 0);
  CHECK(Description().empty());
  CHECK(SetEvent(static_cast<HANDLE>(done)) != 0);
  return nullptr;
}

// A live peer with event barriers: no timing assumption about scheduler speed.
struct NamePeer {
  HANDLE ready, read, done, release;
  DWORD tid = 0;
  char name[16]{};
  std::string description, locale;
  int result = -1;
  bool cleared = false;
};
static void NameWait(HANDLE event) {
  if (!event || WaitForSingleObject(event, 30000) != WAIT_OBJECT_0) {
    fprintf(stderr, "FAIL thread-name event/timeout\n");
    ExitProcess(1);  // never free state still reachable by a timed-out worker
  }
}
static void* NamedPeer(void* argument) {
  auto* peer = static_cast<NamePeer*>(argument);
  peer->tid = GetCurrentThreadId();
  SetEvent(peer->ready);
  NameWait(peer->read);
  peer->result = pthread_getname_np(pthread_self(), peer->name, sizeof(peer->name));
  peer->description = Description();
  const char* locale = setlocale(LC_CTYPE, nullptr);
  peer->locale = locale ? locale : "<error>";
  SetEvent(peer->done);
  NameWait(peer->release);
  peer->cleared = pthread_getname_np(pthread_self(), peer->name, sizeof(peer->name)) == 0 &&
                  peer->name[0] == 0 && Description().empty();
  return nullptr;
}
static void ThreadNames() {
  HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!done) { CHECK(false); return; }
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) != 0) { CHECK(false); CloseHandle(done); return; }
  CHECK(pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) == 0);
  pthread_t thread;
  int created = pthread_create(&thread, &attr, NameDetachedThread, done);
  CHECK(pthread_attr_destroy(&attr) == 0);
  if (created != 0) { CHECK(false); CloseHandle(done); return; }
  NameWait(done);
  CloseHandle(done);

  NamePeer peer{};
  peer.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  peer.read = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  peer.done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  peer.release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!peer.ready || !peer.read || !peer.done || !peer.release) {
    fprintf(stderr, "FAIL thread-name event creation\n");
    ExitProcess(1);
  }
  pthread_t joinable;
  if (pthread_create(&joinable, nullptr, NamedPeer, &peer) != 0) {
    fprintf(stderr, "FAIL thread-name peer creation\n");
    ExitProcess(1);
  }
  NameWait(peer.ready);
  char name[16]{};
  CHECK(pthread_setname_np(joinable, "joinable") == 0);
  CHECK(pthread_getname_np(joinable, name, sizeof(name)) == 0 && strcmp(name, "joinable") == 0);
  std::string comm = "/proc/self/task/" + std::to_string(peer.tid) + "/comm";
  CHECK(ReadAll(comm.c_str()) == "joinable\n");

  // The default C locale must not corrupt cross-thread UTF-8 descriptions.
  const char* locale = setlocale(LC_CTYPE, nullptr);
  std::string before = locale ? locale : "<error>";
  int mode = _configthreadlocale(0);
  const char* supplementary = "bridge-\xf0\x9f\x8c\x89";
  CHECK(pthread_setname_np(joinable, supplementary) == 0);
  CHECK(ReadAll(comm.c_str()) == std::string(supplementary) + "\n");
  const char* unicode = "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d";
  CHECK(pthread_setname_np(joinable, unicode) == 0);
  CHECK(_configthreadlocale(0) == mode);
  locale = setlocale(LC_CTYPE, nullptr);
  CHECK(locale != nullptr && before == locale);
  CHECK(pthread_getname_np(joinable, name, sizeof(name)) == 0 && strcmp(name, unicode) == 0);
  CHECK(ReadAll(comm.c_str()) == std::string(unicode) + "\n");
  CHECK(SetEvent(peer.read) != 0);
  NameWait(peer.done);
  CHECK(peer.result == 0 && strcmp(peer.name, unicode) == 0);
  CHECK(peer.description == unicode && peer.locale == before);
  CHECK(pthread_setname_np(joinable, "") == 0);
  CHECK(SetEvent(peer.release) != 0);
  CHECK(pthread_join(joinable, nullptr) == 0);
  CHECK(peer.cleared);
  CloseHandle(peer.ready);
  CloseHandle(peer.read);
  CloseHandle(peer.done);
  CloseHandle(peer.release);
}

// --- /proc and /etc/timezone -------------------------------------------------------------

static void Proc(const std::string& dir) {
  std::string status = ReadAll("/proc/self/status");
  CHECK(status.find("Pid:\t" + std::to_string(GetCurrentProcessId()) + "\n") != std::string::npos);
  CHECK(status.find("PPid:\t" + std::to_string(getppid()) + "\n") != std::string::npos);
  CHECK(status.find("VmRSS:") != std::string::npos && status.find("Threads:\t") != std::string::npos);
  CHECK(status.find("Uid:\t" + std::to_string(getuid())) != std::string::npos);
  CHECK(ReadAll("/proc/self/comm") == "posix_probe\n");
  std::string stat_line = ReadAll("/proc/self/stat");
  CHECK(stat_line.rfind(std::to_string(GetCurrentProcessId()) + " (posix_probe) R ", 0) == 0);
  int fields = 0;
  for (char c : stat_line) fields += c == ' ';
  CHECK(fields == 51);
  void* mapping = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  CHECK(mapping != nullptr);
  std::string maps = ReadAll("/proc/self/maps");
  CHECK(maps.find("posix_probe.exe") != std::string::npos && maps.find(" r-xp ") != std::string::npos);
  CHECK(maps.find("[stack]") != std::string::npos);
  std::string pid_str = std::to_string(GetCurrentProcessId());
  // Separate opens take independent snapshots; reading one can grow the heap.
  // Check both aliases against a live allocation and a real protection change.
  auto describesMapping = [mapping](const std::string& snapshot, const char* expected) {
    size_t at = 0;
    while (at < snapshot.size()) {
      unsigned long long lo = 0, hi = 0;
      char permissions[5] = {};
      if (sscanf(snapshot.c_str() + at, "%llx-%llx %4s", &lo, &hi, permissions) == 3 &&
          lo <= reinterpret_cast<uintptr_t>(mapping) &&
          reinterpret_cast<uintptr_t>(mapping) < hi && strcmp(permissions, expected) == 0) {
        return true;
      }
      size_t next = snapshot.find('\n', at);
      if (next == std::string::npos) break;
      at = next + 1;
    }
    return false;
  };
  if (mapping) {
    CHECK(describesMapping(maps, "rw-p"));
    CHECK(describesMapping(ReadAll(("/proc/" + pid_str + "/maps").c_str()), "rw-p"));
    DWORD previousProtection = 0;
    CHECK(VirtualProtect(mapping, 4096, PAGE_READONLY, &previousProtection));
    CHECK(describesMapping(ReadAll("/proc/self/maps"), "r--p"));
    CHECK(describesMapping(ReadAll(("/proc/" + pid_str + "/maps").c_str()), "r--p"));
    CHECK(VirtualFree(mapping, 0, MEM_RELEASE));
  }

  // /proc/self/auxv and /proc/<pid>/auxv: ELF auxiliary vectors.
  std::string auxv = ReadAll("/proc/self/auxv");
  CHECK(auxv.size() >= 32 && (auxv.size() % 16) == 0);
  CHECK(ReadAll(("/proc/" + pid_str + "/auxv").c_str()) == auxv);
  const auto* pairs = reinterpret_cast<const uint64_t*>(auxv.data());
  size_t count = auxv.size() / 16;
  bool found_pagesz = false, found_clktck = false, found_uid = false, found_random = false;
  bool found_platform = false, found_null = false;
  for (size_t i = 0; i < count; ++i) {
    uint64_t type = pairs[2 * i];
    uint64_t val = pairs[2 * i + 1];
    if (type == 6 && val == 4096) found_pagesz = true;
    if (type == 17 && val == 100) found_clktck = true;
    if (type == 11 && val == static_cast<uint64_t>(getuid())) found_uid = true;
    if (type == 25 && val != 0) found_random = true;
    if (type == 15 && val != 0) found_platform = true;
    if (type == 0 && val == 0 && i == count - 1) found_null = true;
  }
  CHECK(found_pagesz && found_clktck && found_uid && found_random && found_platform && found_null);

  std::string meminfo = ReadAll("/proc/meminfo");
  CHECK(meminfo.rfind("MemTotal:", 0) == 0 && meminfo.find("MemAvailable:") != std::string::npos &&
        meminfo.find("Cached:") != std::string::npos);
  std::string cpuinfo = ReadAll("/proc/cpuinfo");
  CHECK(cpuinfo.find("processor\t: 0\n") != std::string::npos);
  std::string cmdline = ReadAll("/proc/self/cmdline");
  CHECK(cmdline.find("posix_probe") != std::string::npos);
  CHECK(ReadAll(("/proc/" + pid_str + "/cmdline").c_str()) == cmdline);

  // /sys/devices/system/cpu/{online,present,possible}:
  std::string online = ReadAll("/sys/devices/system/cpu/online");
  std::string present = ReadAll("/sys/devices/system/cpu/present");
  std::string possible = ReadAll("/sys/devices/system/cpu/possible");
  CHECK(online.rfind("0", 0) == 0 && online.back() == '\n');
  CHECK(present.rfind("0", 0) == 0 && present.back() == '\n');
  CHECK(possible.rfind("0", 0) == 0 && possible.back() == '\n');
  struct stat sys_st;
  CHECK(stat("/sys/devices/system/cpu/online", &sys_st) == 0 && S_ISREG(sys_st.st_mode));
  CHECK(stat("/sys/devices/system/cpu/present", &sys_st) == 0 && S_ISREG(sys_st.st_mode));
  CHECK(stat("/sys/devices/system/cpu/possible", &sys_st) == 0 && S_ISREG(sys_st.st_mode));

  // /proc/self/fd: the open fds, as links.
  int fd = open((dir + "/fd.txt").c_str(), O_CREAT | O_RDWR, 0644);
  CHECK(fd >= 0);
  bool listed = false;
  DIR* d = opendir("/proc/self/fd");
  CHECK(d != nullptr);
  while (d != nullptr) {
    dirent* e = readdir(d);
    if (e == nullptr) break;
    listed = listed || (atoi(e->d_name) == fd && e->d_type == DT_LNK);
  }
  if (d != nullptr) closedir(d);
  CHECK(listed);
  char target[1024];
  std::string link = "/proc/self/fd/" + std::to_string(fd);
  ssize_t n = readlink(link.c_str(), target, sizeof(target));
  char* real = realpath((dir + "/fd.txt").c_str(), nullptr);
  CHECK(n > 0 && real != nullptr && std::string(target, n) == real);
  free(real);
  struct stat st, fst;
  CHECK(stat(link.c_str(), &st) == 0 && fstat(fd, &fst) == 0 && st.st_ino == fst.st_ino);
  CHECK(lstat(link.c_str(), &st) == 0 && S_ISLNK(st.st_mode));
  close(fd);
  CHECK(readlink(link.c_str(), target, sizeof(target)) == -1 && errno == ENOENT);
  unlink((dir + "/fd.txt").c_str());

  n = readlink("/proc/self/exe", target, sizeof(target));
  CHECK(n > 0 && std::string(target, n).find("posix_probe.exe") != std::string::npos &&
        memchr(target, ':', n) == nullptr);

  // /proc/self/task: the threads; a thread's name.
  // Linux gettid(2): the main thread (thread group leader) has tid == pid.
  CHECK(gettid() == getpid());
  CHECK(syscall(SYS_gettid) == getpid());
  CHECK(tgkill(getpid(), gettid(), 0) == 0);
  // PRIO_PROCESS names a thread: the leader's TID (== pid) is this thread, and
  // its raw Windows thread ID names no Linux thread.
  CHECK(setpriority(PRIO_PROCESS, static_cast<id_t>(getpid()), 10) == 0);
  CHECK(getpriority(PRIO_PROCESS, 0) == 10);
  CHECK(setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 0) == 0);
  errno = 0;
  CHECK(getpriority(PRIO_PROCESS, static_cast<id_t>(getpid())) == 0 && errno == 0);
  CHECK(getpriority(PRIO_PROCESS, static_cast<id_t>(GetCurrentThreadId())) == -1 && errno == ESRCH);
  std::string tid = std::to_string(gettid());
  std::string raw_win_tid = std::to_string(GetCurrentThreadId());
  CHECK(tid != raw_win_tid);
  CHECK(Exists("/proc/self/task/" + tid));
  CHECK(!Exists("/proc/self/task/" + raw_win_tid));
  CHECK(ReadAll(("/proc/self/task/" + tid + "/stat").c_str()).rfind(tid + " (", 0) == 0);
  std::string task_status = ReadAll(("/proc/self/task/" + tid + "/status").c_str());
  CHECK(task_status.find("Pid:\t" + tid + "\n") != std::string::npos);
  CHECK(task_status.find("Tgid:\t" + tid + "\n") != std::string::npos);
  bool own_thread = false;
  bool raw_win_listed = false;
  d = opendir("/proc/self/task");
  while (d != nullptr) {
    dirent* e = readdir(d);
    if (e == nullptr) break;
    own_thread = own_thread || tid == e->d_name;
    raw_win_listed = raw_win_listed || raw_win_tid == e->d_name;
  }
  if (d != nullptr) closedir(d);
  CHECK(own_thread);
  CHECK(!raw_win_listed);
  CHECK(open("/proc/self/status", O_WRONLY) == -1 && errno == EACCES);
  CHECK(unlink("/proc/self/status") == -1);
  CHECK(lstat("/proc/self", &st) == 0 && S_ISLNK(st.st_mode));
  CHECK(stat("/proc/self", &st) == 0 && S_ISDIR(st.st_mode));

  // /etc/timezone: Windows' zone as an IANA id.
  std::string tz = ReadAll("/etc/timezone");
  CHECK(!tz.empty() && tz.find('\n') == std::string::npos && tz[0] != '<');
  CHECK(stat("/etc/timezone", &st) == 0 && S_ISREG(st.st_mode));
}

// --- inotify ---------------------------------------------------------------------

static void route_check(const char* label, bool ok) {
  if (!ok) printf("  inotify routing: %s\n", label);
  CHECK(ok);
}
#include "../../tests/native/inotify_write_routing_test.inc"

struct Event {
  int wd;
  uint32_t mask;
  uint32_t cookie;
  std::string name;
};

// Reads events until `want` is seen (or 3 s pass), appending all to `seen`.
static bool WaitFor(int in, uint32_t want, const std::string& name, std::vector<Event>* seen,
                    int wd = -1, size_t* cursor = nullptr) {
  size_t start = cursor != nullptr ? *cursor : 0;
  for (int i = 0; i < 60; ++i) {
    for (size_t j = start; j < seen->size(); ++j) {
      const Event& e = (*seen)[j];
      if ((wd == -1 || e.wd == wd) && (e.mask & want) == want && e.name == name) {
        if (cursor != nullptr) *cursor = j + 1;
        return true;
      }
    }
    start = seen->size();
    pollfd p = {in, POLLIN, 0};
    if (poll(&p, 1, 50) != 1) continue;
    alignas(8) char buf[4096];
    int n = read(in, buf, sizeof(buf));
    for (int off = 0; n > 0 && off < n;) {
      auto* e = reinterpret_cast<inotify_event*>(buf + off);
      seen->push_back({e->wd, e->mask, e->cookie, e->len > 0 ? std::string(e->name) : ""});
      off += sizeof(inotify_event) + e->len;
    }
  }
  printf("  waiting for 0x%x '%s', saw:", static_cast<unsigned>(want), name.c_str());
  for (const Event& e : *seen) printf(" [%d 0x%x %u '%s']", e.wd, static_cast<unsigned>(e.mask), e.cookie, e.name.c_str());
  printf("\n");
  return false;
}

struct RenameStep {
  size_t destination;
  bool write;
};

static void InotifyRenameBurst(const std::string& dir, std::initializer_list<RenameStep> steps,
                               std::initializer_list<uint32_t> expected) {
  const std::string paths[] = {dir + "/inotify-burst-a", dir + "/inotify-burst-b",
                               dir + "/inotify-burst-c"};
  CHECK(PutFile(paths[0], "original"));
  int fd = open(paths[0].c_str(), O_WRONLY);
  CHECK(fd >= 0);
  int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  CHECK(in >= 0);
  int wd = inotify_add_watch(in, paths[0].c_str(), IN_MOVE_SELF | IN_MODIFY | IN_DELETE_SELF);
  CHECK(wd > 0);
  size_t at = 0;
  for (RenameStep step : steps) {
    CHECK(rename(paths[at].c_str(), paths[step.destination].c_str()) == 0);
    at = step.destination;
    // Keep this originally opened descriptor alive throughout the burst.
    if (step.write) CHECK(pwrite(fd, "x", 1, 0) == 1);
  }
  std::vector<Event> seen;
  size_t cursor = 0;
  for (uint32_t mask : expected) CHECK(WaitFor(in, mask, "", &seen, wd, &cursor));
  size_t i = 0;
  for (uint32_t mask : expected) {
    CHECK(i < seen.size() && seen[i].wd == wd && seen[i].mask == mask && seen[i].name.empty());
    ++i;
  }
  CHECK(close(fd) == 0);
  CHECK(unlink(paths[at].c_str()) == 0);
  CHECK(WaitFor(in, IN_DELETE_SELF, "", &seen, wd, &cursor));
  CHECK(WaitFor(in, IN_IGNORED, "", &seen, wd, &cursor));
  CHECK(inotify_rm_watch(in, wd) == -1 && errno == EINVAL);
  close(in);
}

static void InotifyFileRename(const std::string& dir) {
  InotifyRenameBurst(dir, {{1, true}, {0, true}},
                    {IN_MOVE_SELF, IN_MODIFY, IN_MOVE_SELF, IN_MODIFY});
  InotifyRenameBurst(dir, {{1, true}, {2, true}, {1, true}},
                    {IN_MOVE_SELF, IN_MODIFY, IN_MOVE_SELF, IN_MODIFY, IN_MOVE_SELF, IN_MODIFY});
  // Two identical unread move notifications coalesce, but both precede the write.
  InotifyRenameBurst(dir, {{1, false}, {0, true}}, {IN_MOVE_SELF, IN_MODIFY});

  // Run with and without requesting IN_MOVE_SELF. Masking it out must not
  // stop the watch or keep the old name as its notification source.
  for (uint32_t move_mask : {0u, static_cast<uint32_t>(IN_MOVE_SELF)}) {
    int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(in >= 0);
    std::string old_path = dir + "/inotify-old.txt";
    std::string new_path = dir + "/inotify-new.txt";
    CHECK(PutFile(old_path, "original"));
    uint32_t mask = IN_MODIFY | IN_DELETE_SELF | move_mask;
    int wd = inotify_add_watch(in, old_path.c_str(), mask);
    CHECK(wd > 0);
    CHECK(rename(old_path.c_str(), new_path.c_str()) == 0);

    std::vector<Event> seen;
    if (move_mask != 0) CHECK(WaitFor(in, IN_MOVE_SELF, "", &seen, wd));

    CHECK(PutFile(old_path, "replacement"));
    int replacement_wd = inotify_add_watch(in, old_path.c_str(), IN_MODIFY);
    CHECK(replacement_wd > 0 && replacement_wd != wd);
    CHECK(PutFile(old_path, "replacement changed"));
    CHECK(WaitFor(in, IN_MODIFY, "", &seen, replacement_wd));
    for (const Event& event : seen) {
      if (event.wd == wd) CHECK(event.mask == move_mask && event.name.empty());
    }
    CHECK(inotify_rm_watch(in, replacement_wd) == 0);

    CHECK(PutFile(new_path, "original changed"));
    CHECK(WaitFor(in, IN_MODIFY, "", &seen, wd));
    CHECK(inotify_add_watch(in, new_path.c_str(), mask) == wd);
    for (const Event& event : seen) {
      if (event.wd == wd) CHECK((event.mask & (IN_MOVE_SELF | IN_MODIFY)) != 0);
    }
    CHECK(unlink(new_path.c_str()) == 0);
    CHECK(WaitFor(in, IN_DELETE_SELF, "", &seen, wd));
    CHECK(WaitFor(in, IN_IGNORED, "", &seen, wd));
    CHECK(unlink(old_path.c_str()) == 0);
    close(in);
  }

  // An immediate write to the destination must be visible before closing
  // the descriptor, even if the directory worker is still processing rename.
  {
    int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(in >= 0);
    std::string old_path = dir + "/inotify-open-old.txt";
    std::string new_path = dir + "/inotify-open-new.txt";
    CHECK(PutFile(old_path, "original"));
    int wd = inotify_add_watch(in, old_path.c_str(), IN_MOVE_SELF | IN_MODIFY);
    CHECK(wd > 0);
    CHECK(rename(old_path.c_str(), new_path.c_str()) == 0);
    int fd = open(new_path.c_str(), O_WRONLY | O_APPEND);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1);
    std::vector<Event> seen;
    CHECK(WaitFor(in, IN_MODIFY, "", &seen, wd));
    CHECK(seen.size() >= 2 && seen[0].wd == wd && seen[0].mask == IN_MOVE_SELF);
    CHECK(close(fd) == 0);
    CHECK(unlink(new_path.c_str()) == 0);
    close(in);
  }

  // Preserve writes at both destinations if the two renames reach the
  // worker together. A case-only rename still precedes its destination write.
  {
    int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(in >= 0);
    std::string old_path = dir + "/inotify-chain.txt";
    std::string middle_path = dir + "/INOTIFY-chain.txt";
    std::string new_path = dir + "/inotify-chain-new.txt";
    CHECK(PutFile(old_path, "original"));
    int wd = inotify_add_watch(in, old_path.c_str(), IN_MOVE_SELF | IN_MODIFY | IN_CLOSE_WRITE);
    CHECK(wd > 0);
    CHECK(rename(old_path.c_str(), middle_path.c_str()) == 0);
    int first = open(middle_path.c_str(), O_WRONLY | O_APPEND);
    CHECK(first >= 0 && write(first, "x", 1) == 1);
    CHECK(rename(middle_path.c_str(), new_path.c_str()) == 0);
    int second = open(new_path.c_str(), O_WRONLY | O_APPEND);
    CHECK(second >= 0 && write(second, "y", 1) == 1);

    std::vector<Event> seen;
    size_t cursor = 0;
    for (int rename_count = 0; rename_count < 2; ++rename_count) {
      CHECK(WaitFor(in, IN_MOVE_SELF, "", &seen, wd, &cursor));
      CHECK(WaitFor(in, IN_MODIFY, "", &seen, wd, &cursor));
    }
    CHECK(!seen.empty() && seen.front().wd == wd && seen.front().mask == IN_MOVE_SELF);
    for (const Event& event : seen) CHECK(event.mask != IN_CLOSE_WRITE);
    CHECK(close(first) == 0);
    CHECK(close(second) == 0);
    CHECK(WaitFor(in, IN_CLOSE_WRITE, "", &seen, wd, &cursor));
    CHECK(unlink(new_path.c_str()) == 0);
    close(in);
  }

  int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  CHECK(in >= 0);
  std::string old_path = dir + "/inotify-oneshot-old.txt";
  std::string new_path = dir + "/inotify-oneshot-new.txt";
  CHECK(PutFile(old_path, "original"));
  int wd = inotify_add_watch(in, old_path.c_str(), IN_MOVE_SELF | IN_ONESHOT);
  CHECK(wd > 0);
  CHECK(rename(old_path.c_str(), new_path.c_str()) == 0);
  std::vector<Event> seen;
  CHECK(WaitFor(in, IN_MOVE_SELF, "", &seen, wd));
  CHECK(WaitFor(in, IN_IGNORED, "", &seen, wd));
  CHECK(inotify_rm_watch(in, wd) == -1 && errno == EINVAL);
  CHECK(unlink(new_path.c_str()) == 0);
  close(in);
}

static void Inotify(const std::string& dir) {
  int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  CHECK(in >= 0);
  char buf[256];
  CHECK(read(in, buf, sizeof(buf)) == -1 && errno == EAGAIN);
  std::string watched = dir + "/watched";
  CHECK(mkdir(watched.c_str(), 0755) == 0);
  int wd = inotify_add_watch(in, watched.c_str(), IN_ALL_EVENTS);
  CHECK(wd > 0);
  CHECK(inotify_add_watch(in, watched.c_str(), IN_MODIFY) == wd);  // the same inode
  CHECK(inotify_add_watch(in, watched.c_str(), IN_ALL_EVENTS) == wd);
  CHECK(inotify_add_watch(in, (dir + "/nowhere").c_str(), IN_ALL_EVENTS) == -1 && errno == ENOENT);

  // In an epoll, as Looper and FileObserver wait.
  int ep = epoll_create1(EPOLL_CLOEXEC);
  epoll_event ev = {};
  ev.events = EPOLLIN;
  ev.data.u64 = 42;
  CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, in, &ev) == 0);
  CHECK(epoll_wait(ep, &ev, 1, 0) == 0);

  std::vector<Event> seen;
  std::string file = watched + "/new.txt";
  int fd = open(file.c_str(), O_CREAT | O_WRONLY, 0644);
  CHECK(fd >= 0);
  epoll_event out = {};
  CHECK(epoll_wait(ep, &out, 1, 3000) == 1 && out.data.u64 == 42 && (out.events & EPOLLIN) != 0);
  CHECK(WaitFor(in, IN_CREATE, "new.txt", &seen));
  // NTFS reports a write when it updates the directory entry, which may
  // wait until the file is closed (docs/posix.md).
  CHECK(write(fd, "data", 4) == 4);
  close(fd);
  CHECK(WaitFor(in, IN_MODIFY, "new.txt", &seen));
  CHECK(WaitFor(in, IN_CLOSE_WRITE, "new.txt", &seen));
  CHECK(rename(file.c_str(), (watched + "/moved.txt").c_str()) == 0);
  CHECK(WaitFor(in, IN_MOVED_FROM, "new.txt", &seen) && WaitFor(in, IN_MOVED_TO, "moved.txt", &seen));
  uint32_t from_cookie = 0, to_cookie = 1;
  for (const Event& e : seen) {
    if (e.mask & IN_MOVED_FROM) from_cookie = e.cookie;
    if (e.mask & IN_MOVED_TO) to_cookie = e.cookie;
  }
  CHECK(from_cookie != 0 && from_cookie == to_cookie);
  CHECK(chmod((watched + "/moved.txt").c_str(), 0444) == 0);
  CHECK(WaitFor(in, IN_ATTRIB, "moved.txt", &seen));
  CHECK(unlink((watched + "/moved.txt").c_str()) == 0);
  CHECK(WaitFor(in, IN_DELETE, "moved.txt", &seen));
  CHECK(mkdir((watched + "/sub").c_str(), 0755) == 0);
  CHECK(WaitFor(in, IN_CREATE | IN_ISDIR, "sub", &seen));
  CHECK(rmdir((watched + "/sub").c_str()) == 0);
  CHECK(WaitFor(in, IN_DELETE | IN_ISDIR, "sub", &seen));
  for (const Event& e : seen) CHECK(e.wd == wd);

  // A watched file: its own events, without a name; IN_ONESHOT.
  std::string single = watched + "/single.txt";
  CHECK(PutFile(single, "1"));
  int fwd = inotify_add_watch(in, single.c_str(), IN_MODIFY | IN_ONESHOT);
  CHECK(fwd > 0 && fwd != wd);
  seen.clear();
  CHECK(PutFile(single, "22"));
  CHECK(WaitFor(in, IN_MODIFY, "", &seen));
  CHECK(WaitFor(in, IN_IGNORED, "", &seen));
  CHECK(inotify_rm_watch(in, fwd) == -1 && errno == EINVAL);
  CHECK(unlink(single.c_str()) == 0);

  // inotify_rm_watch: IN_IGNORED; then the watched directory goes.
  seen.clear();
  CHECK(inotify_rm_watch(in, wd) == 0);
  CHECK(WaitFor(in, IN_IGNORED, "", &seen));
  int wd2 = inotify_add_watch(in, watched.c_str(), IN_DELETE_SELF | IN_ONLYDIR);
  CHECK(wd2 > 0);
  CHECK(inotify_add_watch(in, (dir + "/probe.txt").c_str(), IN_MODIFY | IN_ONLYDIR) == -1);
  seen.clear();
  CHECK(rmdir(watched.c_str()) == 0);
  CHECK(WaitFor(in, IN_DELETE_SELF, "", &seen));
  CHECK(WaitFor(in, IN_IGNORED, "", &seen));
  close(ep);
  close(in);
  InotifyFileRename(dir);

  // A blocking read waits for an event.
  in = inotify_init();
  CHECK(in >= 0 && inotify_add_watch(in, dir.c_str(), IN_CREATE) > 0);
  HANDLE writer = CreateThread(
      nullptr, 0,
      [](void* arg) -> DWORD {
        Sleep(200);
        PutFile(*static_cast<std::string*>(arg) + "/late.txt", "x");
        return 0;
      },
      const_cast<std::string*>(&dir), 0, nullptr);
  alignas(8) char ebuf[512];
  int n = read(in, ebuf, sizeof(ebuf));
  CHECK(n > 0 && strcmp(reinterpret_cast<inotify_event*>(ebuf)->name, "late.txt") == 0);
  WaitForSingleObject(writer, INFINITE);
  CloseHandle(writer);
  close(in);
  unlink((dir + "/late.txt").c_str());
}

// Names with characters Windows reserves (gesher/reserved_names.h): Firebase's
// "frc_<n>:<project>:android:<id>_..._settings.xml", Play Store's
// "<package>:<process>" directories. They are stored as U+F000 + c and read
// back as given; a ':' must never reach NTFS, where it names a data stream.
static bool Listed(const std::string& dir, const char* name) {
  DIR* d = opendir(dir.c_str());
  if (d == nullptr) return false;
  bool found = false;
  while (struct dirent* e = readdir(d)) found = found || strcmp(e->d_name, name) == 0;
  closedir(d);
  return found;
}

static void ReservedNames(const std::string& dir) {
  std::string sub = dir + "/com.example:background";
  CHECK(mkdir(sub.c_str(), 0755) == 0);
  CHECK(Listed(dir, "com.example:background"));
  const char* prefs = "frc_1:4:android:fb5_fireperf_settings.xml";
  std::string file = sub + "/" + prefs;
  CHECK(PutFile(file, "settings"));
  CHECK(FileContent(file) == "settings");
  CHECK(Listed(sub, prefs));
  struct stat st;
  CHECK(stat(file.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 8);
  CHECK(access(file.c_str(), R_OK | W_OK) == 0);

  // A single-letter colon name stays relative to dirfd, not a Windows drive.
  int dfd = open(sub.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  CHECK(dfd >= 0);
  int relative = openat(dfd, "x:cfg", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  CHECK(relative >= 0 && write(relative, "relative", 8) == 8);
  if (relative >= 0) CHECK(close(relative) == 0);
  CHECK(FileContent(sub + "/x:cfg") == "relative");
  CHECK(fstatat(dfd, "x:cfg", &st, 0) == 0 && st.st_size == 8);
  CHECK(renameat(dfd, "x:cfg", dfd, "y:cfg") == 0);
  CHECK(FileContent(sub + "/y:cfg") == "relative");
  CHECK(mkdirat(dfd, "x:dir", 0755) == 0 && Listed(sub, "x:dir"));
  CHECK(unlinkat(dfd, "x:dir", AT_REMOVEDIR) == 0);
  int relative_link = symlinkat("y:cfg", dfd, "z:link");
  if (relative_link == -1 && errno == EPERM) {
    printf("INFO reserved relative names: no privilege to create symbolic links; not checked\n");
  } else {
    CHECK(relative_link == 0);
    char target[32];
    ssize_t n = readlinkat(dfd, "z:link", target, sizeof(target));
    CHECK(n == 5 && memcmp(target, "y:cfg", 5) == 0);
    CHECK(FileContent(sub + "/z:link") == "relative");
    CHECK(unlinkat(dfd, "z:link", 0) == 0);
  }
  CHECK(unlinkat(dfd, "y:cfg", 0) == 0);
  if (dfd >= 0) CHECK(close(dfd) == 0);

  // Virtual font paths must encode the configured root just like ordinary paths.
  CHECK(mkdir((sub + "/etc").c_str(), 0755) == 0);
  CHECK(mkdir((sub + "/fonts").c_str(), 0755) == 0);
  CHECK(PutFile(sub + "/etc/fonts.xml", "reserved-root font config"));
  CHECK(PutFile(sub + "/fonts/reserved.ttf", "reserved-root font data"));
  const char* old_root = getenv("ANDROID_ROOT");
  bool had_root = old_root != nullptr;
  std::string saved_root = old_root ? old_root : "";
  CHECK(setenv("ANDROID_ROOT", sub.c_str(), 1) == 0);
  CHECK(FileContent("/system/etc/fonts.xml") == "reserved-root font config");
  CHECK(FileContent("/system/fonts/reserved.ttf") == "reserved-root font data");
  if (had_root) CHECK(setenv("ANDROID_ROOT", saved_root.c_str(), 1) == 0);
  else CHECK(unsetenv("ANDROID_ROOT") == 0);
  CHECK(unlink((sub + "/etc/fonts.xml").c_str()) == 0);
  CHECK(unlink((sub + "/fonts/reserved.ttf").c_str()) == 0);
  CHECK(rmdir((sub + "/etc").c_str()) == 0);
  CHECK(rmdir((sub + "/fonts").c_str()) == 0);

  // On the disk: the encoded name, and no stream of a file "frc_1".
  std::wstring windows(sub.begin(), sub.end());
  for (wchar_t& c : windows) c = c == L'/' ? L'\\' : c == L':' ? 0xF03A : c;
  CHECK(GetFileAttributesW(windows.c_str()) != INVALID_FILE_ATTRIBUTES);
  CHECK(GetFileAttributesW((windows + L"\\frc_1\xF03A" L"4\xF03A" L"android\xF03A"
                            L"fb5_fireperf_settings.xml").c_str()) != INVALID_FILE_ATTRIBUTES);
  CHECK(GetFileAttributesW((windows + L"\\frc_1").c_str()) == INVALID_FILE_ATTRIBUTES);

  // Every reserved character, renamed in and out; O_EXCL sees the name.
  std::string odd = sub + "/a?b*c<d>e|f\"g";
  CHECK(rename(file.c_str(), odd.c_str()) == 0);
  CHECK(Listed(sub, "a?b*c<d>e|f\"g") && !Listed(sub, prefs));
  CHECK(open(odd.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644) == -1 && errno == EEXIST);
  CHECK(FileContent(odd) == "settings");

  // A relative symbolic link to such a name reads back as it was given.
  int sl = symlink("a?b*c<d>e|f\"g", (sub + "/x:link").c_str());
  if (sl == -1 && errno == EPERM) {
    printf("INFO reserved names: no privilege to create symbolic links; not checked\n");
  } else {
    CHECK(sl == 0);
    char target[256];
    ssize_t n = readlink((sub + "/x:link").c_str(), target, sizeof(target));
    CHECK(n == 13 && memcmp(target, "a?b*c<d>e|f\"g", 13) == 0);
    CHECK(FileContent(sub + "/x:link") == "settings");
    CHECK(unlink((sub + "/x:link").c_str()) == 0);
  }

  // The current directory, and inotify's names.
  char cwd[4096];
  CHECK(getcwd(cwd, sizeof(cwd)) != nullptr);
  CHECK(chdir(sub.c_str()) == 0);
  char inside[4096];
  CHECK(getcwd(inside, sizeof(inside)) != nullptr &&
        strstr(inside, "/com.example:background") != nullptr);
  CHECK(FileContent("a?b*c<d>e|f\"g") == "settings");
  CHECK(chdir(cwd) == 0);
  int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  CHECK(in >= 0 && inotify_add_watch(in, sub.c_str(), IN_CREATE) > 0);
  CHECK(PutFile(sub + "/new:file", "n"));
  std::vector<Event> seen;
  CHECK(WaitFor(in, IN_CREATE, "new:file", &seen));
  close(in);

  CHECK(unlink((sub + "/new:file").c_str()) == 0);
  CHECK(unlink(odd.c_str()) == 0 && !Exists(odd));
  CHECK(rmdir(sub.c_str()) == 0 && !Exists(sub));
}

// --- process model --------------------------------------------------------------------

static int RunChild(const char* mode) {
  if (strcmp(mode, "sigwait") == 0) {
    // Takes SIGUSR1 as ART's signal catcher does; exits 7.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
    printf("ready\n");
    fflush(stdout);
    int sig = 0;
    sigwait(&set, &sig);
    return sig == SIGUSR1 ? 7 : 1;
  }
  if (strcmp(mode, "ignore") == 0) {
    struct sigaction ignore = {};
    ignore.sa_handler = SIG_IGN;
    gesher_sigaction_raw(SIGTERM, &ignore, nullptr);  // sigaction, without a signal chain
    printf("ready\n");
    fflush(stdout);
    Sleep(1500);  // SIGTERM is ignored: still running at the end
    return 9;
  }
  if (strcmp(mode, "uid") == 0) return static_cast<int>(getuid() % 256);
  if (strcmp(mode, "ppid") == 0) return getppid() == atoi(getenv("PROBE_PARENT")) ? 0 : 1;
  printf("ready\n");
  fflush(stdout);
  Sleep(30000);  // "sleep": killed before this ends
  return 0;
}

struct Child {
  HANDLE process = nullptr;
  HANDLE out = nullptr;
  DWORD pid = 0;
};

static Child Start(const char* mode, const wchar_t* env_uid = nullptr) {
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --child ";
  for (const char* p = mode; *p != '\0'; ++p) cmd += static_cast<wchar_t>(*p);
  SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
  HANDLE read_end, write_end;
  CreatePipe(&read_end, &write_end, &sa, 0);
  SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = write_end;
  si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  PROCESS_INFORMATION pi = {};
  SetEnvironmentVariableW(L"PROBE_PARENT", std::to_wstring(GetCurrentProcessId()).c_str());
  SetEnvironmentVariableW(L"GESHER_UID", env_uid);
  Child c;
  if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
    CloseHandle(pi.hThread);
    c.process = pi.hProcess;
    c.pid = pi.dwProcessId;
  }
  SetEnvironmentVariableW(L"GESHER_UID", nullptr);
  CloseHandle(write_end);
  c.out = read_end;
  return c;
}

static bool WaitReady(const Child& c) {
  std::string line;
  char ch;
  DWORD n = 0;
  while (line.size() < 16 && ReadFile(c.out, &ch, 1, &n, nullptr) && n == 1 && ch != '\n') line += ch;
  if (line.rfind("ready", 0) == 0) return true;
  printf("  child said '%s' (error %lu)\n", line.c_str(), GetLastError());
  return false;
}

static DWORD Finish(Child& c, DWORD timeout_ms = 10000) {
  DWORD code = 0xDEAD;
  if (WaitForSingleObject(c.process, timeout_ms) == WAIT_OBJECT_0) GetExitCodeProcess(c.process, &code);
  else TerminateProcess(c.process, 1);
  CloseHandle(c.process);
  CloseHandle(c.out);
  return code;
}

static void Processes() {
  // getppid: the process that started this one (a child checks it).
  Child c = Start("ppid");
  CHECK(c.process != nullptr && Finish(c) == 0);
  // GESHER_UID: a process's uid, when its starter gives one.
  c = Start("uid", L"1000");
  CHECK(Finish(c) == 1000 % 256);
  c = Start("uid");
  CHECK(Finish(c) == 10000 % 256);

  // kill to another Gesher process: SIGUSR1 to a sigwait, SIGTERM's default
  // and SIG_IGN, SIGKILL, signal 0, SIGSTOP/SIGCONT.
  c = Start("sigwait");
  CHECK(WaitReady(c));
  CHECK(kill(static_cast<pid_t>(c.pid), 0) == 0);
  CHECK(kill(static_cast<pid_t>(c.pid), SIGUSR1) == 0);
  CHECK(Finish(c) == 7);
  c = Start("sleep");
  CHECK(WaitReady(c));
  CHECK(kill(static_cast<pid_t>(c.pid), SIGTERM) == 0);
  CHECK(Finish(c) == 128 + SIGTERM);
  c = Start("ignore");
  CHECK(WaitReady(c));
  CHECK(kill(static_cast<pid_t>(c.pid), SIGTERM) == 0);
  CHECK(Finish(c) == 9);
  c = Start("sleep");
  CHECK(WaitReady(c));
  CHECK(kill(static_cast<pid_t>(c.pid), SIGSTOP) == 0 && kill(static_cast<pid_t>(c.pid), SIGCONT) == 0);
  CHECK(kill(static_cast<pid_t>(c.pid), SIGKILL) == 0);
  CHECK(Finish(c) == 128 + SIGKILL);
  CHECK(kill(static_cast<pid_t>(c.pid), 0) == -1 && errno == ESRCH);
  CHECK(kill(-1, SIGTERM) == -1 && errno == EPERM);

  // Resource limits agree with sysconf, and lower and rise within the hard limit.
  rlimit rl;
  CHECK(getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur == static_cast<rlim_t>(sysconf(_SC_OPEN_MAX)));
  CHECK(getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur >= 1024 * 1024);
  CHECK(getrlimit(RLIMIT_CORE, &rl) == 0 && rl.rlim_cur == 0);
  CHECK(getrlimit(99, &rl) == -1 && errno == EINVAL);
  rlimit lower = {1024, 8192};
  CHECK(setrlimit(RLIMIT_NOFILE, &lower) == 0 && getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur == 1024);
  rlimit higher = {8192, 100000};
  CHECK(setrlimit(RLIMIT_NOFILE, &higher) == -1 && errno == EPERM);
  rlimit bad = {9000, 8192};
  CHECK(setrlimit(RLIMIT_NOFILE, &bad) == -1 && errno == EINVAL);
  rlimit back = {8192, 8192};
  CHECK(setrlimit(RLIMIT_NOFILE, &back) == 0);
  rusage ru;
  CHECK(getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 0);
  CHECK(getrusage(42, &ru) == -1 && errno == EINVAL);
  CHECK(sysconf(_SC_PAGESIZE) == 4096 && sysconf(_SC_NPROCESSORS_ONLN) >= 1);
  CHECK(sysconf(_SC_PHYS_PAGES) > 0 && sysconf(_SC_CLK_TCK) == 100);

  // libcap: no capabilities.
  cap_t caps = cap_get_proc();
  cap_flag_value_t value = CAP_SET;
  CHECK(caps != nullptr && cap_get_flag(caps, CAP_SYS_ADMIN, CAP_EFFECTIVE, &value) == 0 &&
        value == CAP_CLEAR);
  CHECK(cap_set_proc(caps) == 0);
  cap_value_t admin = CAP_SYS_ADMIN;
  CHECK(cap_set_flag(caps, CAP_EFFECTIVE, 1, &admin, CAP_SET) == 0 && cap_set_proc(caps) == -1 &&
        errno == EPERM);
  cap_free(caps);
}

static bool IsOpenHandle(HANDLE handle) {
  DWORD flags = 0;
  return GetHandleInformation(handle, &flags) != 0;
}

static int CheckForkCapturesInChild(int fd, HANDLE own_pin, HANDLE worker_pin) {
  if (IsOpenHandle(worker_pin)) return 1;
  if (!IsOpenHandle(own_pin)) return 2;
  char byte = 0;
  return read(fd, &byte, 1) == 0 ? 0 : 3;
}

static int ForkCaptures() {
  int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 1;
  auto own_capture = gesher::CaptureDescriptor(fd);
  HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!own_capture || !ready || !done) return 1;

  struct Worker {
    int fd;
    HANDLE ready, done, pin = nullptr;
  } worker{fd, ready, done};
  HANDLE thread = CreateThread(nullptr, 0, +[](void* raw) -> DWORD {
    auto& worker = *static_cast<Worker*>(raw);
    auto capture = gesher::CaptureDescriptor(worker.fd);
    if (capture) worker.pin = capture->handle;
    SetEvent(worker.ready);
    if (WaitForSingleObject(worker.done, 30000) != WAIT_OBJECT_0) return 1;
    return capture && IsOpenHandle(capture->handle) ? 0 : 1;
  }, &worker, 0, nullptr);
  if (!thread) return 1;

  if (WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0 &&
      worker.pin && IsOpenHandle(worker.pin)) {
    gesher::PrepareFork();
    if (gesher::AcquireForkLocks(nullptr, nullptr, 2000) == 0) {
      HANDLE process = nullptr;
      DWORD pid = 0;
      const int cloned = gesher::CloneProcess(&process, &pid);
      gesher::ReleaseForkLocks(cloned == 0);
      if (cloned == 0) {
        TerminateProcess(GetCurrentProcess(), CheckForkCapturesInChild(fd, own_capture->handle, worker.pin));
      }
      CHECK(cloned == 1);
      if (cloned == 1) {
        DWORD status = STILL_ACTIVE;
        if (WaitForSingleObject(process, 5000) != WAIT_OBJECT_0) TerminateProcess(process, 4);
        CHECK(GetExitCodeProcess(process, &status) && status == 0);
        if (status != 0) printf("fork capture child status: %lu\n", status);
        CloseHandle(process);
        gesher::ForgetChildMailbox(pid);
      }
    } else {
      CHECK(false && "could not acquire the fork lock set");
    }
  } else {
    CHECK(false && "the worker did not acquire a private descriptor pin");
  }
  SetEvent(done);
  DWORD worker_status = STILL_ACTIVE;
  if (WaitForSingleObject(thread, 5000) != WAIT_OBJECT_0) TerminateProcess(GetCurrentProcess(), 5);
  CHECK(GetExitCodeThread(thread, &worker_status) && worker_status == 0);
  CHECK(!IsOpenHandle(worker.pin));
  CloseHandle(thread);
  CloseHandle(ready);
  CloseHandle(done);
  close(fd);
  if (fails == 0) puts("fork descriptor captures passed");
  return fails != 0;
}

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc == 3 && strcmp(argv[1], "--child") == 0) return RunChild(argv[2]);
  if (argc == 2 && strcmp(argv[1], "--fork-captures") == 0) return ForkCaptures();
  if (argc == 2 && strcmp(argv[1], "--timezone") == 0) {
    printf("%s\n", ReadAll("/etc/timezone").c_str());
    return 0;
  }
  char cwd[4096];
  CHECK(getcwd(cwd, sizeof(cwd)) != nullptr);
  std::string dir = std::string(cwd) + "/posix-probe-" + std::to_string(GetCurrentProcessId());
  CHECK(mkdir(dir.c_str(), 0755) == 0);
  fprintf(stderr, "-- %s\n", "DescriptorControls");
  DescriptorControls();
  fprintf(stderr, "-- %s\n", "Paths");
  Paths(dir);
  fprintf(stderr, "-- %s\n", "OtherDrive");
  OtherDrive();
  fprintf(stderr, "-- %s\n", "Proc");
  Proc(dir);
  fprintf(stderr, "-- %s\n", "ThreadNames");
  ThreadNames();
  fprintf(stderr, "-- %s\n", "Inotify");
  Inotify(dir);
  fprintf(stderr, "-- %s\n", "InotifyWriteRouting");
  InotifyWriteRouting(dir);
  fprintf(stderr, "-- %s\n", "ReservedNames");
  ReservedNames(dir);
  fprintf(stderr, "-- %s\n", "Processes");
  Processes();
  CHECK(nftw(dir.c_str(), RemoveTree, 8, FTW_DEPTH | FTW_PHYS) == 0 && !Exists(dir));
  if (fails == 0) {
    printf("all passed\n");
    return 0;
  }
  printf("%d failures\n", fails);
  return 1;
}
