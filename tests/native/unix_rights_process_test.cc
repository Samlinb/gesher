// SCM_RIGHTS between real separate Gesher processes (roadmap #56 N43, ADR
// 0088), through the production descriptor broker ($GESHER_BINDER, a binderd
// the runner starts): a receiving end that lives in another process gets the
// descriptors queued for it and, when it closes there unread, releases them
// (a pipe whose only writer waited there reaches end of file); the in-flight
// quota (RLIMIT_NOFILE, ETOOMANYREFS) is each sending process's own; and a
// process that holds no end of a stream connection can neither take from,
// inspect nor deposit into its queue. A child gets its end as Gesher passes a
// socket to another process (TransferSocket/AdoptSocket: its native handle,
// shared section and gate), inherited by handle. A receiving end whose holder
// is killed releases its queued resources automatically before a later quota
// call, and they stop counting against its sender. Byte-only connections need
// no descriptor message or artificial broker hello to be reclaimed. The same holds for
// named (filesystem) AF_UNIX stream connections (N43), between a client and
// a server in different processes; their hidden client name goes with the
// connection.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <string>
#include <map>
#include <set>
#include <vector>

#include "../../compat/posix/src/binder_wire.h"
#include "../../compat/posix/src/socket_internal.h"
#include "../../compat/posix/src/socket_shared.h"

namespace gesher {
bool TransferSocket(int fd, uintptr_t* socket, uint64_t* metadata, uintptr_t* shared);
int AdoptSocket(uintptr_t socket, uint64_t metadata, uintptr_t shared);
}  // namespace gesher

#include <windows.h>

namespace {

int checks = 0, failures = 0;

void Check(const char* what, bool ok) {
  ++checks;
  std::printf("  %-72s %s\n", what, ok ? "ok" : "FAIL");
  std::fflush(stdout);
  if (!ok) ++failures;
}

void ClosePair(int fds[2]) {
  for (size_t i = 0; i < 2; ++i) {
    if (fds[i] >= 0) close(fds[i]);
    fds[i] = -1;
  }
}

ssize_t SendFd(int socket, char byte, int fd, int flags = 0) {
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  iovec data = {&byte, 1};
  msghdr message = {};
  message.msg_iov = &data;
  message.msg_iovlen = 1;
  message.msg_control = control;
  message.msg_controllen = sizeof(control);
  cmsghdr* rights = CMSG_FIRSTHDR(&message);
  rights->cmsg_level = SOL_SOCKET;
  rights->cmsg_type = SCM_RIGHTS;
  rights->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(rights), &fd, sizeof(int));
  return sendmsg(socket, &message, flags);
}

// One byte and at most one descriptor (-1 if none came).
ssize_t ReceiveFd(int socket, char* byte, int* fd, int flags = 0) {
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  iovec data = {byte, 1};
  msghdr message = {};
  message.msg_iov = &data;
  message.msg_iovlen = 1;
  message.msg_control = control;
  message.msg_controllen = sizeof(control);
  *fd = -1;
  const ssize_t n = recvmsg(socket, &message, flags);
  if (n < 0) return n;
  cmsghdr* rights = CMSG_FIRSTHDR(&message);
  if (rights != nullptr && rights->cmsg_level == SOL_SOCKET && rights->cmsg_type == SCM_RIGHTS &&
      rights->cmsg_len == CMSG_LEN(sizeof(int))) {
    memcpy(fd, CMSG_DATA(rights), sizeof(int));
  }
  return n;
}

// -1 (EAGAIN: a writer is alive), 0 (end of file), the byte read, or -2.
int ReadPipe(int reader) {
  unsigned char byte;
  errno = 0;
  const ssize_t n = read(reader, &byte, 1);
  if (n == 1) return byte;
  if (n == 0) return 0;
  return errno == EAGAIN ? -1 : -2;
}

// Runs this program as a child with `mode` and `args`; `socket_fd`, when not
// -1, goes along with the production transfer handles (argv after mode:
// socket, metadata/gate, shared section). The original fd stays open until
// this function returns. No unrelated process handles are inherited.
struct Child {
  HANDLE process = nullptr;
};

// One ready/go exchange for each phase, using real named Windows events.
// The child opens them by name; only the socket's production transfer handles
// are inherited. Auto-reset events allow another phase without timing sleeps.
class Rendezvous {
 public:
  ~Rendezvous() {
    if (ready_ != nullptr) CloseHandle(ready_);
    if (go_ != nullptr) CloseHandle(go_);
  }
  bool Create() {
    static unsigned serial = 0;
    const std::string base = "Local\\gesher-rights-test-" + std::to_string(GetCurrentProcessId()) +
                             "-" + std::to_string(++serial);
    ready_name_ = base + "-ready";
    go_name_ = base + "-go";
    ready_ = CreateEventA(nullptr, FALSE, FALSE, ready_name_.c_str());
    go_ = CreateEventA(nullptr, FALSE, FALSE, go_name_.c_str());
    return ready_ != nullptr && go_ != nullptr;
  }
  bool Open(char** names) {
    ready_ = OpenEventA(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, names[0]);
    go_ = OpenEventA(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, names[1]);
    return ready_ != nullptr && go_ != nullptr;
  }
  std::string Arguments() const { return ready_name_ + " " + go_name_; }
  bool Ready() { return SetEvent(ready_) != FALSE; }
  bool Go() { return SetEvent(go_) != FALSE; }
  bool WaitGo() { return WaitForSingleObject(go_, 10000) == WAIT_OBJECT_0; }
  bool WaitReady(const Child& child) {
    if (child.process == nullptr) return false;
    HANDLE handles[] = {ready_, child.process};
    return WaitForMultipleObjects(2, handles, FALSE, 10000) == WAIT_OBJECT_0;
  }

 private:
  HANDLE ready_ = nullptr;
  HANDLE go_ = nullptr;
  std::string ready_name_, go_name_;
};

// The inherited socket, metadata and section occupy argv[2] through argv[4]. Keep extra
// child arguments in one place as the production transfer contract evolves.
constexpr int kChildArgs = 5;

bool LingerIs(int fd, int on, int seconds) {
  linger value = {};
  socklen_t size = sizeof(value);
  return getsockopt(fd, SOL_SOCKET, SO_LINGER, &value, &size) == 0 && size == sizeof(value) &&
         value.l_onoff == on && value.l_linger == seconds;
}

bool SetLinger(int fd, int on, int seconds) {
  const linger value = {on, seconds};
  return setsockopt(fd, SOL_SOCKET, SO_LINGER, &value, sizeof(value)) == 0;
}

// The broker performs native bind/connect using its own Winsock context.
// The caller's older context need not report its native hidden pathname.
// Observe the actual filesystem change around each isolated connection,
// while its real holders are still alive. No discovery RPC runs after close
// or process death, and observations retain no socket/capability handles.
std::string hidden_prefix;
bool hidden_prefix_read = false;
std::map<gesher::socket_shared::Identity, std::string> observed_hidden;

bool InitializeHiddenWitness() {
  if (!hidden_prefix_read) {
    hidden_prefix_read = true;
    hidden_prefix = gesher::HiddenNamePrefix();
  }
  return !hidden_prefix.empty();
}

bool HiddenFiles(std::set<std::string>* paths) {
  paths->clear();
  const size_t slash = hidden_prefix.find_last_of("\\/");
  if (hidden_prefix.empty() || slash == std::string::npos) return false;
  const std::string directory = hidden_prefix.substr(0, slash + 1);
  WIN32_FIND_DATAA found = {};
  HANDLE search = FindFirstFileA((hidden_prefix + "*").c_str(), &found);
  if (search == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
  do {
    const std::string path = directory + found.cFileName;
    if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        path.size() != hidden_prefix.size() + gesher::binder_wire::kHiddenNameDigits ||
        path.compare(0, hidden_prefix.size(), hidden_prefix) != 0) continue;
    bool hexadecimal = true;
    for (size_t i = hidden_prefix.size(); i < path.size(); ++i)
      hexadecimal &= (path[i] >= '0' && path[i] <= '9') || (path[i] >= 'a' && path[i] <= 'f');
    if (hexadecimal) paths->insert(path);
  } while (FindNextFileA(search, &found));
  const DWORD error = GetLastError();
  const bool closed = FindClose(search) != FALSE;
  return error == ERROR_NO_MORE_FILES && closed;
}

struct HiddenSnapshot {
  std::set<std::string> paths;
  bool valid = false;
  bool Capture() {
    valid = InitializeHiddenWitness() && HiddenFiles(&paths);
    Check("hidden witness: snapshots this broker's real files before connect", valid);
    return valid;
  }
};

bool EndpointIdentity(int fd, gesher::socket_shared::Identity* identity) {
  gesher::SocketFd state;
  if (!gesher::LookupSocket(fd, &state) || !state.description->shared) return false;
  *identity = state.description->shared->Id();
  return !identity->Empty();
}

bool ObserveHiddenFile(int fd, const HiddenSnapshot& before) {
  std::set<std::string> after;
  gesher::socket_shared::Identity identity{};
  std::string added;
  size_t additions = 0;
  bool ok = before.valid && HiddenFiles(&after) && EndpointIdentity(fd, &identity);
  if (ok) for (const std::string& path : after) {
    if (!before.paths.count(path)) { ++additions; added = path; }
  }
  ok = ok && additions == 1;
  if (ok) {
    const auto existing = observed_hidden.find(identity);
    ok = existing == observed_hidden.end() || existing->second == added;
    if (ok) observed_hidden[identity] = added;
  }
  Check("hidden witness: exactly one new actual file identifies this endpoint", ok);
  return ok;
}

std::string HiddenPath(int fd) {
  gesher::socket_shared::Identity identity{};
  if (!EndpointIdentity(fd, &identity)) return {};
  const auto known = observed_hidden.find(identity);
  return known == observed_hidden.end() ? std::string() : known->second;
}

bool HiddenExists(const std::string& path) {
  return !path.empty() && GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool HiddenGone(const std::string& path) {
  if (path.empty() || GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
  const DWORD error = GetLastError();
  return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

// Automatic process/backlog cleanup may run asynchronously. These bounded
// observations do not send a broker request, open another socket, or trigger
// a quota sweep. Ordinary completed-close assertions below never use them.
bool AwaitHiddenGone(const std::string& path) {
  if (path.empty()) return false;
  const ULONGLONG deadline = GetTickCount64() + 5000;
  do {
    if (HiddenGone(path)) return true;
    Sleep(20);
  } while (GetTickCount64() < deadline);
  return HiddenGone(path);
}

bool AwaitPipeEOF(int reader) {
  const ULONGLONG deadline = GetTickCount64() + 5000;
  do {
    const int result = ReadPipe(reader);
    if (result == 0) return true;
    if (result != -1) return false;
    Sleep(20);
  } while (GetTickCount64() < deadline);
  return ReadPipe(reader) == 0;
}

bool StartChild(const char* mode, int socket_fd, const std::string& args, Child* child) {
  auto failed = [&](DWORD error) {
    std::fprintf(stderr, "unix rights child start: mode=%.48s win32_error=%lu\n",
                 mode, static_cast<unsigned long>(error));
    SetLastError(error);
    return false;
  };
  wchar_t self[MAX_PATH];
  const DWORD length = GetModuleFileNameW(nullptr, self, MAX_PATH);
  if (length == 0) return failed(GetLastError());
  if (length >= MAX_PATH) return failed(ERROR_INSUFFICIENT_BUFFER);
  std::string extra = args;
  std::vector<HANDLE> inherited;
  auto release_inherited = [&] {
    for (auto it = inherited.rbegin(); it != inherited.rend(); ++it) CloseHandle(*it);
  };
  if (socket_fd >= 0) {
    uintptr_t handle = 0, shared = 0;
    uint64_t metadata = 0;
    if (!gesher::TransferSocket(socket_fd, &handle, &metadata, &shared)) return false;
    auto inherit = [&](uintptr_t source, HANDLE* result) {
      if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(source), GetCurrentProcess(),
                           result, 0, TRUE, DUPLICATE_SAME_ACCESS)) return false;
      inherited.push_back(*result);
      return true;
    };
    HANDLE inherited_shared = nullptr, inherited_gate = nullptr, inherited_socket = nullptr;
    // Capability first, then native ownership: the section witnesses every
    // in-flight socket reference, even before the child adopts it.
    if (shared != 0 && (!inherit(shared, &inherited_shared) ||
                       !inherit(static_cast<uintptr_t>(metadata), &inherited_gate))) {
      const DWORD error = GetLastError();
      release_inherited();
      return failed(error);
    }
    if (!inherit(handle, &inherited_socket)) {
      const DWORD error = GetLastError();
      release_inherited();
      return failed(error);
    }
    if (shared != 0) metadata = reinterpret_cast<uintptr_t>(inherited_gate);
    char text[96];
    snprintf(text, sizeof(text), "%llu %llu %llu",
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(inherited_socket)),
             static_cast<unsigned long long>(metadata),
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(inherited_shared)));
    extra = std::string(text) + (args.empty() ? "" : " " + args);
  }
  std::wstring command = L"\"" + std::wstring(self) + L"\" ";
  for (const char* c = mode; *c; ++c) command += static_cast<wchar_t>(*c);
  command += L' ';
  for (char c : extra) command += static_cast<wchar_t>(c);
  std::vector<char> storage;
  LPPROC_THREAD_ATTRIBUTE_LIST attributes = nullptr;
  STARTUPINFOEXW startup = {};
  startup.StartupInfo.cb = inherited.empty() ? sizeof(STARTUPINFOW) : sizeof(startup);
  PROCESS_INFORMATION info = {};
  bool initialized = false;
  const bool ok = [&] {
    if (!inherited.empty()) {
      SIZE_T size = 0;
      InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
      if (size == 0) return false;
      storage.resize(size);
      attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
      initialized = InitializeProcThreadAttributeList(attributes, 1, 0, &size) != FALSE;
      if (!initialized) return false;
      if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
                                     inherited.size() * sizeof(HANDLE), nullptr, nullptr)) return false;
      startup.lpAttributeList = attributes;
    }
    return CreateProcessW(self, command.data(), nullptr, nullptr, !inherited.empty(),
                           !inherited.empty() ? EXTENDED_STARTUPINFO_PRESENT : 0, nullptr, nullptr,
                           &startup.StartupInfo, &info) != FALSE;
  }();
  const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
  if (initialized) DeleteProcThreadAttributeList(attributes);
  // Release the parent's temporary native duplicate before its capability.
  release_inherited();
  if (!ok) return failed(error);
  CloseHandle(info.hThread);
  child->process = info.hProcess;
  return true;
}

int WaitChild(Child* child) {
  if (child->process == nullptr) return -1;
  DWORD code = 127;
  if (WaitForSingleObject(child->process, 20000) != WAIT_OBJECT_0) {
    TerminateProcess(child->process, 127);
    WaitForSingleObject(child->process, 2000);
  }
  GetExitCodeProcess(child->process, &code);
  CloseHandle(child->process);
  child->process = nullptr;
  return static_cast<int>(code);
}

int AdoptArgument(char** argv) {
  const uintptr_t handle = static_cast<uintptr_t>(strtoull(argv[2], nullptr, 10));
  const uint64_t metadata = strtoull(argv[3], nullptr, 10);
  const uintptr_t shared = static_cast<uintptr_t>(strtoull(argv[4], nullptr, 10));
  return gesher::AdoptSocket(handle, metadata, shared);
}

int NamedListenerAt(const std::string& path) {
  sockaddr_un address = {};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path)) return errno = ENAMETOOLONG, -1;
  strcpy(address.sun_path, path.c_str());
  const int listener = socket(AF_UNIX, SOCK_STREAM, 0);
  if (listener < 0) return -1;
  if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || listen(listener, 4) != 0) {
    close(listener);
    return -1;
  }
  return listener;
}

// A listener at a fresh path in the current directory (children inherit it).
int NamedListener(std::string* path) {
  static int serial = 0;
  *path = "gesher-n43-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++serial) + ".sock";
  unlink(path->c_str());
  return NamedListenerAt(*path);
}

int NamedConnect(const std::string& path) {
  sockaddr_un address = {};
  address.sun_family = AF_UNIX;
  strcpy(address.sun_path, path.c_str());
  const int client = socket(AF_UNIX, SOCK_STREAM, 0);
  if (client < 0) return -1;
  HiddenSnapshot before;
  if (!before.Capture()) { close(client); return errno = EIO, -1; }
  if (connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    const int error = errno;
    close(client);
    return errno = error, -1;
  }
  if (!ObserveHiddenFile(client, before)) { close(client); return errno = EIO, -1; }
  return client;
}

// A connected named connection: [0] the client, [1] the accepted end.
bool NamedPair(int sv[2]) {
  std::string path;
  const int listener = NamedListener(&path);
  sv[0] = listener >= 0 ? NamedConnect(path) : -1;
  sv[1] = sv[0] >= 0 ? accept(listener, nullptr, nullptr) : -1;
  if (listener >= 0) close(listener);
  unlink(path.c_str());
  if (sv[1] < 0) ClosePair(sv);
  return sv[1] >= 0;
}

// A stream connection for a case: a socketpair, or a named connection.
bool StreamConnection(bool named, int type, int sv[2]) {
  return named ? NamedPair(sv) : socketpair(AF_UNIX, type, 0, sv) == 0;
}

bool UnixPathIs(int fd, bool peer, const std::string& path) {
  sockaddr_un address = {};
  socklen_t size = sizeof(address);
  const int result = peer ? getpeername(fd, reinterpret_cast<sockaddr*>(&address), &size)
                          : getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size);
  return result == 0 && size > sizeof(sa_family_t) && address.sun_family == AF_UNIX &&
         strcmp(address.sun_path, path.c_str()) == 0;
}

constexpr const char* kTransferredBindName = "before-listen.sock";

// --- children -------------------------------------------------------------------

// Connects to the parent's listener at argv[2] and sends a pipe's writer;
// then checks that the parent wrote through it.
int ChildConnect(char** argv) {
  const int client = NamedConnect(argv[2]);
  int pipefd[2];
  if (client < 0 || pipe(pipefd) != 0) return 10;
  if (SendFd(client, 'n', pipefd[1]) != 1) return 11;
  close(pipefd[1]);
  char byte = 0;
  if (recv(client, &byte, 1, 0) != 1 || byte != 'k') return 12;
  if (read(pipefd[0], &byte, 1) != 1 || byte != 'p') return 13;
  close(pipefd[0]);
  close(client);
  return 0;
}

// Receives the queued descriptor (a pipe's writer) and writes through it.
int ChildReceive(char** argv) {
  const int end = AdoptArgument(argv);
  if (end < 0) return 10;
  char byte = 0;
  int fd = -1;
  if (ReceiveFd(end, &byte, &fd) != 1 || byte != 'w' || fd < 0) return 11;
  if (write(fd, "c", 1) != 1) return 12;
  close(fd);
  close(end);
  return 0;
}

// Closes its end without reading what waits for it.
int ChildClose(char** argv) {
  const int end = AdoptArgument(argv);
  if (end < 0) return 10;
  return close(end) == 0 ? 0 : 11;
}

// Holds its end until it is killed.
int ChildHold(char** argv) {
  const int end = AdoptArgument(argv);
  if (end < 0) return 10;
  Sleep(60000);
  return 0;
}

int ChildCloseTogether(char** argv) {
  const int end = AdoptArgument(argv);
  Rendezvous events;
  if (end < 0 || !events.Open(argv + kChildArgs)) return 10;
  if (!events.Ready() || !events.WaitGo()) return 11;
  return close(end) == 0 ? 0 : 12;
}

// No artificial broker hello: production adoption must preserve the real
// holder's lifetime, including when no SCM_RIGHTS message is ever sent.
int ChildHoldReady(char** argv) {
  const int end = AdoptArgument(argv);
  Rendezvous events;
  if (end < 0 || !events.Open(argv + kChildArgs)) return 10;
  if (!events.Ready()) return 11;
  Sleep(60000);
  return 0;
}

// Prove that the transferred bound client still sends real bytes after every
// parent alias closes, then retain the only application owner for close/death.
int ChildBoundOwner(char** argv) {
  const int end = AdoptArgument(argv);
  Rendezvous events;
  if (end < 0 || !events.Open(argv + kChildArgs)) return 10;
  if (!events.Ready() || !events.WaitGo()) return 11;
  if (send(end, "L", 1, 0) != 1 || !events.Ready() || !events.WaitGo()) return 12;
  return close(end) == 0 ? 0 : 13;
}

// Begin a nonblocking connection, then retain the only child capability
// without any data or descriptor I/O. Record the real result: immediate
// completion is not evidence that a pending native operation was observed.
int ChildConnectWithoutIo(char** argv) {
  const int end = AdoptArgument(argv);
  Rendezvous events;
  if (end < 0 || !events.Open(argv + kChildArgs)) return 10;
  sockaddr_un address = {};
  address.sun_family = AF_UNIX;
  const char* path = argv[kChildArgs + 2];
  if (strlen(path) >= sizeof(address.sun_path)) return 11;
  strcpy(address.sun_path, path);
  if (fcntl(end, F_SETFL, O_NONBLOCK) != 0) return 12;
  errno = 0;
  const int result = connect(end, reinterpret_cast<sockaddr*>(&address), sizeof(address));
  const int error = errno;
  std::printf("NAMED_CONNECT_KILLED result=%d errno=%d\n", result, error);
  std::fflush(stdout);
  if (result != 0 && error != EINPROGRESS && error != EALREADY) return 13;
  if (!events.Ready()) return 14;
  Sleep(60000);
  return 0;
}

// Receives an unconnected socket, connects it, and changes its option twice.
// Parent and child remain aliases throughout; only the parent reads the
// connected socket until the final phase, where the child receives a writer.
int ChildConnectShared(char** argv) {
  const int end = AdoptArgument(argv);
  Rendezvous events;
  if (end < 0 || !events.Open(argv + kChildArgs) || !LingerIs(end, 1, 7)) return 10;
  sockaddr_un address = {};
  address.sun_family = AF_UNIX;
  const char* path = argv[kChildArgs + 2];
  if (strlen(path) >= sizeof(address.sun_path)) return 11;
  strcpy(address.sun_path, path);
  if (connect(end, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) return 12;
  if (!SetLinger(end, 1, 11) || !events.Ready() || !events.WaitGo()) return 13;
  if (!LingerIs(end, 1, 23) || !SetLinger(end, 0, 31) || !LingerIs(end, 0, 23)) return 14;
  if (!events.Ready() || !events.WaitGo()) return 15;
  char byte = 0;
  int fd = -1;
  if (ReceiveFd(end, &byte, &fd, MSG_DONTWAIT) != 1 || byte != 'f' || fd < 0) return 16;
  const bool wrote = write(fd, "k", 1) == 1;
  const bool writer_closed = close(fd) == 0;
  const bool end_closed = close(end) == 0;
  return wrote && writer_closed && end_closed ? 0 : 17;
}

// The inherited descriptor is only a carrier. The bound, not-yet-listening
// endpoint arrives through real SCM_RIGHTS after this process changes cwd.
int ChildListenTransferredBind(char** argv) {
  const int carrier = AdoptArgument(argv);
  Rendezvous events;
  if (carrier < 0 || !events.Open(argv + kChildArgs) || chdir(argv[kChildArgs + 2]) != 0) return 10;
  pollfd waiting = {carrier, POLLIN, 0};
  if (poll(&waiting, 1, 10000) != 1 || !(waiting.revents & POLLIN)) return 11;
  char byte = 0;
  int listener = -1;
  if (ReceiveFd(carrier, &byte, &listener, MSG_DONTWAIT) != 1 || byte != 'b' || listener < 0) return 12;
  if (!UnixPathIs(listener, false, kTransferredBindName)) return 13;
  if (!events.Ready() || !events.WaitGo()) return 22;
  errno = 0;
  const int result = listen(listener, 4);
  const int error = errno;
  std::printf("NAMED_BIND_TRANSFER_CHILD pid=%lu listen=%d errno=%d\n",
              static_cast<unsigned long>(GetCurrentProcessId()), result, error);
  std::fflush(stdout);
  if (result != 0 || !UnixPathIs(listener, false, kTransferredBindName)) return 14;
  errno = 0;
  if (access(kTransferredBindName, F_OK) != -1 || errno != ENOENT || !events.Ready()) return 15;
  waiting = {listener, POLLIN, 0};
  if (poll(&waiting, 1, 10000) != 1 || !(waiting.revents & POLLIN)) return 16;
  const int server = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK);
  if (server < 0 || !UnixPathIs(server, false, kTransferredBindName)) return 17;
  if (send(server, "r", 1, MSG_DONTWAIT) != 1) return 18;
  waiting = {server, POLLIN, 0};
  if (poll(&waiting, 1, 10000) != 1 || !(waiting.revents & POLLIN)) return 19;
  int writer = -1;
  if (ReceiveFd(server, &byte, &writer, MSG_DONTWAIT) != 1 || byte != 'p' || writer < 0) return 20;
  const bool wrote = write(writer, "c", 1) == 1;
  const bool writer_closed = close(writer) == 0;
  const bool server_closed = close(server) == 0;
  const bool listener_closed = close(listener) == 0;
  const bool carrier_closed = close(carrier) == 0;
  return wrote && writer_closed && server_closed && listener_closed && carrier_closed ? 0 : 21;
}

// Holds its end with a rights connection of its own (the broker's hello),
// until it is killed: its exit ends that connection.
int ChildHoldConnected(char** argv) {
  const int end = AdoptArgument(argv);
  if (end < 0) return 10;
  gesher::HiddenNamePrefix();
  Sleep(60000);
  return 0;
}

// Sends a descriptor of its own while the parent is over its quota.
int ChildQuota() {
  int sv[2], pipefd[2];
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0 || pipe(pipefd) != 0) return 10;
  if (SendFd(sv[0], 'q', pipefd[1]) != 1) return 11;
  char byte = 0;
  int fd = -1;
  if (ReceiveFd(sv[1], &byte, &fd) != 1 || fd < 0) return 12;
  close(fd);
  return 0;
}

// Holds no end of the parent's connection: active queue calls are refused,
// and the retired split deposit operation remains unavailable in version 10.
int ChildSteal(char** argv) {
  const uint64_t queue = strtoull(argv[2], nullptr, 10);
  int own[2], pipefd[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, own) != 0 || pipe(pipefd) != 0) return 10;
  gesher::SocketFd state;
  if (!gesher::LookupSocket(own[1], &state)) return 11;
  std::vector<int> fds;
  errno = 0;
  if (gesher::TakeRights(queue, UINT64_MAX, state.socket, &fds) || errno != EPERM || !fds.empty())
    return 12;
  errno = 0;
  if (gesher::TakeRights(queue, UINT64_MAX, 0, &fds) || errno != EPERM || !fds.empty()) return 13;
  uint64_t position = 0, end = 0;
  errno = 0;
  if (gesher::BoundRights(queue, state.socket, &position, &end) || errno != EPERM) return 14;
  gesher::ws::RightsToken token;
  gesher::SocketFd sender;
  if (!gesher::LookupSocket(own[0], &sender)) return 15;
  // Version 10 refuses split deposits without importing any descriptor.
  const uint64_t forged = queue;
  errno = 0;
  if (gesher::DepositRights({pipefd[1]}, forged, 0, 1, RLIM_INFINITY, sender.socket, &token) ||
      errno != EOPNOTSUPP || token.value[0] != 0 || token.value[1] != 0) {
    return 16;
  }
  return 0;
}

// --- the parent's cases ------------------------------------------------------------

void ReceiverInChild(bool named) {
  const std::string tag = named ? "named child receiver: " : "child receiver: ";
  int sv[2] = {-1, -1}, pipefd[2] = {-1, -1};
  const bool made = StreamConnection(named, SOCK_STREAM, sv) && pipe2(pipefd, O_NONBLOCK) == 0;
  Check((tag + "stream connection and nonblocking pipe").c_str(), made);
  if (!made) { ClosePair(sv); ClosePair(pipefd); return; }
  Check((tag + "the pipe's sole writer is queued").c_str(), SendFd(sv[0], 'w', pipefd[1]) == 1);
  close(pipefd[1]);
  Child child;
  Check((tag + "the receiving end goes to a child").c_str(), StartChild("--receive", sv[1], "", &child));
  close(sv[1]);
  const int code = WaitChild(&child);
  Check((tag + "the child received the writer and wrote through it").c_str(), code == 0);
  Check((tag + "its byte arrived").c_str(), ReadPipe(pipefd[0]) == 'c');
  Check((tag + "and with the child's close, end of file").c_str(), ReadPipe(pipefd[0]) == 0);
  close(pipefd[0]);
  close(sv[0]);
}

void ReceiverClosedInChild(int type, const char* name, bool named = false) {
  char what[128];
  int sv[2] = {-1, -1}, pipefd[2] = {-1, -1};
  snprintf(what, sizeof(what), "child close %s: pair and nonblocking pipe", name);
  const bool made = StreamConnection(named, type, sv) && pipe2(pipefd, O_NONBLOCK) == 0;
  Check(what, made);
  if (!made) { ClosePair(sv); ClosePair(pipefd); return; }
  snprintf(what, sizeof(what), "child close %s: the pipe's sole writer is queued", name);
  Check(what, SendFd(sv[0], 'w', pipefd[1]) == 1);
  close(pipefd[1]);
  Child child;
  snprintf(what, sizeof(what), "child close %s: the receiving end goes to a child", name);
  Check(what, StartChild("--close", sv[1], "", &child));
  close(sv[1]);
  const int code = WaitChild(&child);
  snprintf(what, sizeof(what), "child close %s: the child closed its end unread", name);
  Check(what, code == 0);
  snprintf(what, sizeof(what), "child close %s: the writer was released (end of file)", name);
  Check(what, ReadPipe(pipefd[0]) == 0);
  if (type == SOCK_STREAM) {
    int other[2] = {-1, -1};
    errno = 0;
    const bool refused = pipe(other) == 0 && SendFd(sv[0], 'x', other[1], MSG_NOSIGNAL) < 0 && errno == EPIPE;
    snprintf(what, sizeof(what), "child close %s: descriptors for the closed receiver are EPIPE", name);
    Check(what, refused);
    ClosePair(other);
  }
  close(pipefd[0]);
  close(sv[0]);
}

// Both holders have adopted the endpoint before either closes. Every round
// is required; a failed round is never retried or hidden by a later success.
// The production boundary harness supplies deterministic interleavings; this
// separately exercises actual Windows cross-process close and queue release.
void ConcurrentFinalCloses(bool named) {
  constexpr int kRounds = 32;
  for (int round = 0; round < kRounds; ++round) {
    const std::string tag = std::string(named ? "named concurrent close " : "pair concurrent close ") +
                            std::to_string(round + 1) + "/" + std::to_string(kRounds) + ": ";
    int sv[2] = {-1, -1}, pipefd[2] = {-1, -1};
    Rendezvous events;
    Child child;
    [&] {
      const bool made = StreamConnection(named, SOCK_STREAM, sv) && pipe2(pipefd, O_NONBLOCK) == 0 &&
                        events.Create();
      Check((tag + "connection, writer and rendezvous").c_str(), made);
      if (!made) return;
      const bool queued = SendFd(sv[0], 'w', pipefd[1]) == 1;
      close(pipefd[1]);
      pipefd[1] = -1;
      const bool ready = queued && StartChild("--close-together", sv[1], events.Arguments(), &child) &&
                         events.WaitReady(child);
      Check((tag + "both real holders are ready, with the sole writer queued").c_str(),
            ready && ReadPipe(pipefd[0]) == -1);
      if (!ready) return;
      const bool released = events.Go();
      const bool parent_closed = close(sv[1]) == 0;
      sv[1] = -1;
      const int code = WaitChild(&child);
      Check((tag + "both closes completed").c_str(), released && parent_closed && code == 0);
      Check((tag + "completed closes released the writer immediately").c_str(), ReadPipe(pipefd[0]) == 0);
      errno = 0;
      Check((tag + "the closed receiver rejects later descriptors with EPIPE").c_str(),
            SendFd(sv[0], 'x', pipefd[0], MSG_NOSIGNAL) < 0 && errno == EPIPE);
    }();
    if (child.process != nullptr) { TerminateProcess(child.process, 127); WaitChild(&child); }
    for (size_t i = 0; i < 2; ++i) {
      if (sv[i] >= 0) close(sv[i]);
      if (pipefd[i] >= 0) close(pipefd[i]);
    }
  }
}

// A receiving end whose only holder is killed (no close runs) releases its
// queue automatically. The observation must succeed before any quota call;
// released groups also stop counting against the sender's in-flight quota.
void ReceiverKilled(bool named) {
  const std::string tag = named ? "named killed receiver: " : "killed receiver: ";
  int sv[2] = {-1, -1}, pipefd[2] = {-1, -1}, other[2] = {-1, -1}, spare[2] = {-1, -1};
  Child child;
  Rendezvous events;
  [&] {
    const bool made = StreamConnection(named, SOCK_STREAM, sv) && pipe2(pipefd, O_NONBLOCK) == 0 &&
                      pipe(spare) == 0 && socketpair(AF_UNIX, SOCK_DGRAM, 0, other) == 0 && events.Create();
    Check((tag + "stream connection, pipes, datagram pair and rendezvous").c_str(), made);
    if (!made) return;
    const bool queued = SendFd(sv[0], 'w', pipefd[1]) == 1;
    Check((tag + "the pipe's sole writer is queued").c_str(), queued);
    close(pipefd[1]);
    pipefd[1] = -1;
    if (!queued) return;
    const bool started = StartChild("--hold-ready", sv[1], events.Arguments(), &child) && events.WaitReady(child);
    Check((tag + "the receiving end goes to a ready child").c_str(), started);
    if (!started) return;
    Check((tag + "the original receiving descriptor closes").c_str(), close(sv[1]) == 0);
    sv[1] = -1;
    Check((tag + "the child holds it").c_str(), ReadPipe(pipefd[0]) == -1);
    const bool killed = TerminateProcess(child.process, 9) != 0;
    const int child_code = WaitChild(&child);
    Check((tag + "the sole remaining holder was killed").c_str(), killed && child_code == 9);
    Check((tag + "the writer is released automatically, without a quota trigger").c_str(),
          AwaitPipeEOF(pipefd[0]));
    rlimit saved = {};
    const bool got_limit = getrlimit(RLIMIT_NOFILE, &saved) == 0;
    rlimit none = {0, saved.rlim_max};
    const bool limited = got_limit && setrlimit(RLIMIT_NOFILE, &none) == 0;
    // At a limit of zero, an already in-flight descriptor would prevent this
    // first new group. Autonomous collection must have removed that charge.
    const bool sent = limited && SendFd(other[0], 'q', spare[1]) == 1;
    const bool restored = !limited || setrlimit(RLIMIT_NOFILE, &saved) == 0;
    Check((tag + "its queue no longer counts against the sender").c_str(), sent && restored);
    Check((tag + "the writer remains released (end of file)").c_str(), ReadPipe(pipefd[0]) == 0);
  }();
  if (child.process != nullptr) { TerminateProcess(child.process, 127); WaitChild(&child); }
  for (size_t i = 0; i < 2; ++i) {
    if (sv[i] >= 0) close(sv[i]);
    if (pipefd[i] >= 0) close(pipefd[i]);
    if (other[i] >= 0) close(other[i]);
    if (spare[i] >= 0) close(spare[i]);
  }
}

// Both ends shut down their sending side, the receiver's first: its
// connection is in TIME_WAIT while the end is open, its byte and descriptor
// still readable. A sweep for dead receivers (this sender over its quota)
// must leave its queue alone.
void ReceiverHalfClosed() {
  int sv[2] = {-1, -1}, pipefd[2] = {-1, -1}, other[2] = {-1, -1}, spare[2] = {-1, -1};
  const bool made = socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && pipe2(pipefd, O_NONBLOCK) == 0 &&
                    pipe(spare) == 0 && socketpair(AF_UNIX, SOCK_DGRAM, 0, other) == 0;
  Check("half-closed receiver: stream pair, pipes and a datagram pair", made);
  if (!made) { ClosePair(sv); ClosePair(pipefd); ClosePair(other); ClosePair(spare); return; }
  Check("half-closed receiver: a writer is queued", SendFd(sv[0], 'w', pipefd[1]) == 1);
  close(pipefd[1]);
  bool shut = shutdown(sv[1], SHUT_WR) == 0;
  Sleep(100);
  shut = shut && shutdown(sv[0], SHUT_WR) == 0;
  Check("half-closed receiver: both ends shut down writing, the receiver first", shut);
  Sleep(200);
  rlimit saved = {};
  getrlimit(RLIMIT_NOFILE, &saved);
  rlimit none = {0, saved.rlim_max};
  setrlimit(RLIMIT_NOFILE, &none);
  errno = 0;
  const bool refused = SendFd(other[0], 'q', spare[1]) < 0 && errno == ETOOMANYREFS;
  setrlimit(RLIMIT_NOFILE, &saved);
  Check("half-closed receiver: its queue still counts (the sweep left it)", refused);
  char byte = 0;
  int fd = -1;
  Check("half-closed receiver: it still gets the byte and its descriptor",
        ReceiveFd(sv[1], &byte, &fd) == 1 && byte == 'w' && fd >= 0);
  if (fd >= 0) close(fd);
  Check("half-closed receiver: then end of file", recv(sv[1], &byte, 1, 0) == 0);
  Check("half-closed receiver: and the writer is released", ReadPipe(pipefd[0]) == 0);
  close(pipefd[0]);
  close(spare[0]);
  close(spare[1]);
  close(other[0]);
  close(other[1]);
  close(sv[0]);
  close(sv[1]);
}

void QuotaPerSender() {
  int sv[2] = {-1, -1}, pipefd[2] = {-1, -1};
  const bool made = socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0 && pipe(pipefd) == 0;
  Check("quota: datagram pair and pipe", made);
  if (!made) { ClosePair(sv); ClosePair(pipefd); return; }
  rlimit saved = {};
  getrlimit(RLIMIT_NOFILE, &saved);
  const rlim_t limit = 16;
  rlimit low = {limit, saved.rlim_max};
  Check("quota: lower RLIMIT_NOFILE", setrlimit(RLIMIT_NOFILE, &low) == 0);
  size_t sent = 0;
  while (sent < limit + 4 && SendFd(sv[0], 'q', pipefd[1]) == 1) ++sent;
  const int error = errno;
  Check("quota: RLIMIT_NOFILE + 1 messages, then ETOOMANYREFS", sent == limit + 1 && error == ETOOMANYREFS);
  Child child;
  Check("quota: another process starts", StartChild("--quota", -1, "", &child));
  Check("quota: it is not held to this sender's quota", WaitChild(&child) == 0);
  errno = 0;
  Check("quota: this sender still is", SendFd(sv[0], 'q', pipefd[1]) < 0 && errno == ETOOMANYREFS);
  setrlimit(RLIMIT_NOFILE, &saved);
  char byte;
  size_t drained = 0;
  while (recv(sv[1], &byte, 1, MSG_DONTWAIT) == 1) ++drained;
  Check("quota: every message sent arrives", drained == limit + 1);
  close(pipefd[0]);
  close(pipefd[1]);
  close(sv[0]);
  close(sv[1]);
}

void QueueAuthenticated(bool named) {
  const std::string tag = named ? "named queue: " : "queue: ";
  int sv[2] = {-1, -1}, pipefd[2] = {-1, -1};
  const bool made = StreamConnection(named, SOCK_STREAM, sv) && pipe2(pipefd, O_NONBLOCK) == 0;
  Check((tag + "stream connection and nonblocking pipe").c_str(), made);
  if (!made) { ClosePair(sv); ClosePair(pipefd); return; }
  Check((tag + "a descriptor waits in the connection's queue").c_str(), SendFd(sv[0], 'a', pipefd[1]) == 1);
  gesher::SocketFd state;
  uint32_t local = 0, peer = 0;
  Check((tag + "the receiving end's slots").c_str(),
        gesher::LookupSocket(sv[1], &state) && gesher::ws::StreamSlots(state.socket, *state.description, &local, &peer));
  const uint64_t queue = gesher::ws::StreamQueue(local, peer);
  Child child;
  Check((tag + "a process without an end of the connection starts").c_str(),
        StartChild("--steal", -1, std::to_string(queue), &child));
  Check((tag + "foreign queues deny access; split deposits are unsupported").c_str(), WaitChild(&child) == 0);
  char byte = 0;
  int fd = -1;
  Check((tag + "the receiver still gets the descriptor").c_str(),
        ReceiveFd(sv[1], &byte, &fd) == 1 && byte == 'a' && fd >= 0);
  if (fd >= 0) close(fd);
  close(pipefd[1]);
  Check((tag + "and nothing else holds the writer").c_str(), ReadPipe(pipefd[0]) == 0);
  close(pipefd[0]);
  close(sv[0]);
  close(sv[1]);
}

// Two receiving ends, each held by a process with a rights connection, are
// killed one right after the other. Each exit ends a rights connection, and
// the broker sweeps for receivers that are gone then, at most once a second:
// the second exit's sweep is due within that second, and the broker runs it
// once it may (no sender goes over its quota here to trigger one).
void ReceiversKilledTogether() {
  int first[2] = {-1, -1}, second[2] = {-1, -1}, pipe_a[2] = {-1, -1}, pipe_b[2] = {-1, -1};
  const bool made = socketpair(AF_UNIX, SOCK_STREAM, 0, first) == 0 &&
                    socketpair(AF_UNIX, SOCK_STREAM, 0, second) == 0 &&
                    pipe2(pipe_a, O_NONBLOCK) == 0 && pipe2(pipe_b, O_NONBLOCK) == 0;
  Check("killed together: two stream pairs and two nonblocking pipes", made);
  if (!made) { ClosePair(first); ClosePair(second); ClosePair(pipe_a); ClosePair(pipe_b); return; }
  Check("killed together: each pipe's sole writer is queued",
        SendFd(first[0], 'a', pipe_a[1]) == 1 && SendFd(second[0], 'b', pipe_b[1]) == 1);
  close(pipe_a[1]);
  close(pipe_b[1]);
  Child a, b;
  Check("killed together: each receiving end goes to a child of its own",
        StartChild("--hold-connected", first[1], "", &a) && StartChild("--hold-connected", second[1], "", &b));
  close(first[1]);
  close(second[1]);
  Sleep(500);
  Check("killed together: the children hold them",
        ReadPipe(pipe_a[0]) == -1 && ReadPipe(pipe_b[0]) == -1);
  TerminateProcess(a.process, 9);
  WaitChild(&a);
  TerminateProcess(b.process, 9);
  WaitChild(&b);
  int released_a = -1, released_b = -1;
  for (int i = 0; i < 40 && (released_a != 0 || released_b != 0); ++i) {
    Sleep(100);
    if (released_a != 0) released_a = ReadPipe(pipe_a[0]);
    if (released_b != 0) released_b = ReadPipe(pipe_b[0]);
  }
  Check("killed together: the first one's writer is released (end of file)", released_a == 0);
  Check("killed together: so is the second one's, by the sweep due after it", released_b == 0);
  close(pipe_a[0]);
  close(pipe_b[0]);
  close(first[0]);
  close(second[0]);
}

// A client in another process connects to this process's listener and sends
// a descriptor; the accepted end gets it, and its writes reach the client.
// The hidden client name exists while the connection does and goes with it.
void NamedConnectFromChild() {
  std::string path;
  const int listener = NamedListener(&path);
  Check("named connect: a listener", listener >= 0);
  if (listener < 0) { unlink(path.c_str()); return; }
  HiddenSnapshot before;
  if (!before.Capture()) { close(listener); unlink(path.c_str()); return; }
  Child child;
  const bool started = StartChild("--connect", -1, path, &child);
  Check("named connect: a client process starts", started);
  if (!started) { close(listener); unlink(path.c_str()); return; }
  const int server = accept(listener, nullptr, nullptr);
  Check("named connect: the connection is accepted", server >= 0);
  const bool named = server >= 0 && ObserveHiddenFile(server, before);
  const std::string name = named ? HiddenPath(server) : std::string();
  char byte = 0;
  int fd = -1;
  Check("named connect: the client's byte and descriptor arrive",
        server >= 0 && ReceiveFd(server, &byte, &fd) == 1 && byte == 'n' && fd >= 0);
  Check("named connect: writing through it reaches the client",
        fd >= 0 && write(fd, "p", 1) == 1 && send(server, "k", 1, 0) == 1);
  if (fd >= 0) close(fd);
  Check("named connect: the client saw it", WaitChild(&child) == 0);
  Check("named connect: the client end bound a hidden name", named);
  Check("named connect: its file exists while the connection is known",
        named && GetFileAttributesA(name.c_str()) != INVALID_FILE_ATTRIBUTES);
  if (server >= 0) close(server);
  Sleep(100);
  Check("named connect: and goes once both ends closed",
        named && HiddenGone(name));
  if (listener >= 0) close(listener);
  unlink(path.c_str());
}

void NamedConnectThroughTransferredAlias() {
  std::string path;
  std::string hidden;
  int listener = NamedListener(&path);
  int client = socket(AF_UNIX, SOCK_STREAM, 0);
  int server = -1;
  int pipefd[2] = {-1, -1};
  Child child;
  Rendezvous events;
  [&] {
    const bool made = listener >= 0 && client >= 0 && pipe2(pipefd, O_NONBLOCK) == 0 && events.Create();
    Check("pre-connect transfer: listener, unconnected socket, pipe and rendezvous", made);
    if (!made) return;
    HiddenSnapshot before;
    if (!before.Capture()) return;
    const bool started = SetLinger(client, 1, 7) &&
                         StartChild("--connect-shared", client, events.Arguments() + " " + path, &child);
    Check("pre-connect transfer: the unconnected socket goes to a real child", started);
    const bool connected = started && events.WaitReady(child);
    Check("pre-connect transfer: the child connected and changed SO_LINGER", connected);
    if (!connected) return;
    if (!ObserveHiddenFile(client, before)) return;
    hidden = HiddenPath(client);
    server = accept(listener, nullptr, nullptr);
    Check("pre-connect transfer: the connection is accepted", server >= 0);
    if (server < 0) return;
    Check("pre-connect transfer: original parent alias sees the child's later option", LingerIs(client, 1, 11));
    sockaddr_un address = {};
    socklen_t size = sizeof(address);
    Check("pre-connect transfer: the original alias still reports an unnamed client",
          getsockname(client, reinterpret_cast<sockaddr*>(&address), &size) == 0 &&
              size == sizeof(sa_family_t) && address.sun_family == AF_UNIX);
    size = sizeof(address);
    Check("pre-connect transfer: the original alias now reports the actual listener peer",
          getpeername(client, reinterpret_cast<sockaddr*>(&address), &size) == 0 &&
              size > sizeof(sa_family_t) && strcmp(address.sun_path, path.c_str()) == 0);
    char byte = 0;
    int received = -1;
    const bool sent = SendFd(server, 's', pipefd[1]) == 1;
    const bool got = sent && ReceiveFd(client, &byte, &received, MSG_DONTWAIT) == 1 &&
                     byte == 's' && received >= 0;
    Check("pre-connect transfer: the parent's original alias receives real SCM_RIGHTS", got);
    Check("pre-connect transfer: its received descriptor reaches the same pipe",
          got && write(received, "s", 1) == 1 && ReadPipe(pipefd[0]) == 's');
    if (received >= 0) close(received);
    received = -1;
    const bool sent_back = SendFd(client, 'c', pipefd[1]) == 1;
    const bool got_back = sent_back && ReceiveFd(server, &byte, &received, MSG_DONTWAIT) == 1 &&
                          byte == 'c' && received >= 0;
    Check("pre-connect transfer: descriptors also travel from the original alias", got_back);
    Check("pre-connect transfer: the reverse descriptor reaches the same pipe",
          got_back && write(received, "c", 1) == 1 && ReadPipe(pipefd[0]) == 'c');
    if (received >= 0) close(received);
    const bool changed = SetLinger(client, 1, 23) && events.Go() && events.WaitReady(child);
    Check("pre-connect transfer: the child saw the parent's subsequent setter", changed);
    if (!changed) return;
    Check("pre-connect transfer: the child's disable retains the shared duration", LingerIs(client, 0, 23));
    const bool queued = SendFd(server, 'f', pipefd[1]) == 1;
    close(pipefd[1]);
    pipefd[1] = -1;
    Check("pre-connect transfer: queues a sole writer for the remaining child", queued);
    if (!queued) return;
    Check("pre-connect transfer: closes the original parent alias", close(client) == 0);
    client = -1;
    Check("pre-connect transfer: the child keeps the queued writer alive", ReadPipe(pipefd[0]) == -1);
    Check("pre-connect transfer: the transferred holder keeps its real hidden file alive", HiddenExists(hidden));
    const bool released = events.Go();
    const int code = WaitChild(&child);
    Check("pre-connect transfer: the child received and used that writer", released && code == 0);
    Check("pre-connect transfer: the child's real write arrived", ReadPipe(pipefd[0]) == 'k');
    Check("pre-connect transfer: the child's completed close released it", ReadPipe(pipefd[0]) == 0);
  }();
  if (child.process != nullptr) { TerminateProcess(child.process, 127); WaitChild(&child); }
  if (server >= 0) close(server);
  if (client >= 0) close(client);
  if (listener >= 0) close(listener);
  if (!hidden.empty()) Check("pre-connect transfer: final closes reclaim the observed hidden file", HiddenGone(hidden));
  for (int fd : pipefd) if (fd >= 0) close(fd);
  unlink(path.c_str());
}

void NamedBoundTransferAcrossDirectories() {
  const std::string base = "n43-bound-" + std::to_string(GetCurrentProcessId());
  const std::string directory_a = base + "-a", directory_b = base + "-b";
  const std::string original_path = directory_a + "/" + kTransferredBindName;
  const std::string moved_path = directory_a + "/moved.sock";
  char original_cwd[4096] = {};
  bool have_cwd = false, made_a = false, made_b = false;
  int bound = -1, client = -1, carrier[2] = {-1, -1}, pipefd[2] = {-1, -1};
  Child child;
  Rendezvous events;
  [&] {
    have_cwd = getcwd(original_cwd, sizeof(original_cwd)) != nullptr;
    Check("bound transfer cwd: captures the parent's original directory", have_cwd);
    if (!have_cwd) return;
    made_a = mkdir(directory_a.c_str(), 0700) == 0;
    made_b = mkdir(directory_b.c_str(), 0700) == 0;
    Check("bound transfer cwd: creates distinct private parent and child directories", made_a && made_b);
    if (!made_a || !made_b) return;
    const bool entered = chdir(directory_a.c_str()) == 0;
    Check("bound transfer cwd: parent enters its binding directory", entered);
    if (!entered) return;
    bound = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, kTransferredBindName);
    const auto size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + strlen(kTransferredBindName) + 1);
    const bool bound_ok = bound >= 0 && bind(bound, reinterpret_cast<sockaddr*>(&address), size) == 0;
    Check("bound transfer cwd: binds a relative pathname before any listen", bound_ok);
    Check("bound transfer cwd: source reports the original relative spelling",
          bound_ok && UnixPathIs(bound, false, kTransferredBindName));
    const bool restored = chdir(original_cwd) == 0;
    Check("bound transfer cwd: restores the parent's directory before creating its child", restored);
    if (!bound_ok || !restored) return;
    const bool renamed = rename(original_path.c_str(), moved_path.c_str()) == 0;
    Check("bound transfer cwd: renames the bound filesystem generation before listen", renamed);
    if (!renamed) return;
    const bool ready = socketpair(AF_UNIX, SOCK_STREAM, 0, carrier) == 0 &&
                       pipe2(pipefd, O_NONBLOCK) == 0 && events.Create();
    Check("bound transfer cwd: creates the actual rights carrier and pipe witness", ready);
    if (!ready) return;
    const bool started = StartChild("--listen-bound-relative", carrier[1],
                                   events.Arguments() + " " + directory_b, &child);
    Check("bound transfer cwd: starts a separate receiver process", started);
    if (!started) return;
    close(carrier[1]);
    carrier[1] = -1;
    const bool transferred = SendFd(carrier[0], 'b', bound, MSG_DONTWAIT) == 1;
    Check("bound transfer cwd: sends the bound endpoint over real SCM_RIGHTS", transferred);
    if (!transferred) return;
    const bool adopted = events.WaitReady(child);
    Check("bound transfer cwd: child adopts the bound endpoint before starting listen", adopted);
    if (!adopted) return;
    const bool source_closed = close(bound) == 0;
    bound = -1;
    close(carrier[0]);
    carrier[0] = -1;
    Check("bound transfer cwd: drops the original endpoint before child listen", source_closed);
    const bool listening = events.Go() && events.WaitReady(child);
    Check("bound transfer cwd: child listens from its different directory with the original name", listening);
    if (!listening) return;
    errno = 0;
    Check("bound transfer cwd: old pathname remains absent after transferred listen",
          access(original_path.c_str(), F_OK) == -1 && errno == ENOENT);
    client = NamedConnect(moved_path);
    Check("bound transfer cwd: connects to the renamed original filesystem generation", client >= 0);
    if (client < 0) return;
    Check("bound transfer cwd: client peer preserves the original relative bound name",
          UnixPathIs(client, true, kTransferredBindName));
    pollfd waiting = {client, POLLIN, 0};
    char byte = 0;
    const bool got_byte = poll(&waiting, 1, 10000) == 1 && (waiting.revents & POLLIN) &&
                          recv(client, &byte, 1, MSG_DONTWAIT) == 1 && byte == 'r';
    Check("bound transfer cwd: child accepted endpoint returns a real byte", got_byte);
    if (!got_byte) return;
    const bool sent_writer = SendFd(client, 'p', pipefd[1], MSG_DONTWAIT) == 1;
    close(pipefd[1]);
    pipefd[1] = -1;
    Check("bound transfer cwd: sends a functional descriptor on the connected endpoint", sent_writer);
    if (!sent_writer) return;
    const int code = WaitChild(&child);
    std::printf("NAMED_BIND_TRANSFER_PARENT child_exit=%d\n", code);
    Check("bound transfer cwd: child verified names, data, descriptor use and closes", code == 0);
    Check("bound transfer cwd: the child's received descriptor reaches the original pipe", ReadPipe(pipefd[0]) == 'c');
    Check("bound transfer cwd: the received writer is fully released", ReadPipe(pipefd[0]) == 0);
  }();
  if (child.process != nullptr) {
    TerminateProcess(child.process, 127);
    const int code = WaitChild(&child);
    std::printf("NAMED_BIND_TRANSFER_PARENT cleanup_exit=%d\n", code);
  }
  if (client >= 0) close(client);
  if (bound >= 0) close(bound);
  for (int fd : carrier) if (fd >= 0) close(fd);
  for (int fd : pipefd) if (fd >= 0) close(fd);
  if (have_cwd) Check("bound transfer cwd: restores directory during cleanup", chdir(original_cwd) == 0);
  if (made_a) {
    unlink(original_path.c_str());
    unlink(moved_path.c_str());
    Check("bound transfer cwd: removes private binding directory", rmdir(directory_a.c_str()) == 0);
  }
  if (made_b) Check("bound transfer cwd: removes private child directory", rmdir(directory_b.c_str()) == 0);
}

// Native backlog ownership precedes an accepted Gesher descriptor. Closing
// the client cannot discard what a later accept may read; closing the last
// listener without accepting must release those same resources automatically.
void NamedPendingClose(bool accept_connection, bool with_rights) {
  const std::string tag = std::string("named pending ") + (with_rights ? "rights " : "bytes ") +
                          (accept_connection ? "accepted: " : "abandoned: ");
  std::string path;
  int listener = NamedListener(&path);
  int client = listener >= 0 ? NamedConnect(path) : -1;
  int server = -1;
  int pipefd[2] = {-1, -1};
  std::string hidden;
  [&] {
    const bool made = listener >= 0 && client >= 0 && (!with_rights || pipe2(pipefd, O_NONBLOCK) == 0);
    Check((tag + "connects before anyone accepts").c_str(), made);
    if (!made) return;
    hidden = HiddenPath(client);
    Check((tag + "observes its actual hidden client file").c_str(), HiddenExists(hidden));
    const bool sent = with_rights ? SendFd(client, 'q', pipefd[1]) == 1 : send(client, "pending", 7, 0) == 7;
    Check((tag + "queues real application data").c_str(), sent);
    if (with_rights) { close(pipefd[1]); pipefd[1] = -1; }
    if (!sent) return;
    Check((tag + "closes the client before accept").c_str(), close(client) == 0);
    client = -1;
    if (with_rights) {
      Check((tag + "the pending receiver still owns the queued writer").c_str(), ReadPipe(pipefd[0]) == -1);
    }
    if (accept_connection) {
      server = accept(listener, nullptr, nullptr);
      Check((tag + "later accept still succeeds").c_str(), server >= 0);
      if (server < 0) return;
      if (with_rights) {
        char byte = 0;
        int received = -1;
        const bool got = ReceiveFd(server, &byte, &received, MSG_DONTWAIT) == 1 && byte == 'q' && received >= 0;
        Check((tag + "later accept receives the original descriptor").c_str(), got);
        Check((tag + "that descriptor reaches the same pipe").c_str(),
              got && write(received, "p", 1) == 1 && ReadPipe(pipefd[0]) == 'p');
        if (received >= 0) close(received);
        Check((tag + "the received writer is released on close").c_str(), ReadPipe(pipefd[0]) == 0);
      } else {
        char bytes[8] = {};
        Check((tag + "later accept receives every queued byte").c_str(),
              recv(server, bytes, sizeof(bytes), 0) == 7 && memcmp(bytes, "pending", 7) == 0);
        Check((tag + "the closed client then reports EOF").c_str(), recv(server, bytes, 1, 0) == 0);
      }
      Check((tag + "closes the accepted endpoint").c_str(), close(server) == 0);
      server = -1;
    }
    Check((tag + "closes the listener").c_str(), close(listener) == 0);
    listener = -1;
    if (with_rights && !accept_connection) {
      Check((tag + "the unaccepted queue releases its writer without a trigger").c_str(), AwaitPipeEOF(pipefd[0]));
    }
    Check((tag + "its hidden client file is reclaimed automatically").c_str(), AwaitHiddenGone(hidden));
  }();
  if (server >= 0) close(server);
  if (client >= 0) close(client);
  if (listener >= 0) close(listener);
  for (int fd : pipefd) if (fd >= 0) close(fd);
  unlink(path.c_str());
}

// No bytes and no rights request are needed to arrange lifetime ownership.
// A nonblocking result is recorded honestly: a synchronous native connect
// does not count as evidence for a pending-connect interleaving.
void NamedCloseWithoutIo(bool nonblocking) {
  const std::string tag = nonblocking ? "named nonblocking close without I/O: " : "named close without I/O: ";
  std::string path;
  int listener = NamedListener(&path);
  int client = socket(AF_UNIX, SOCK_STREAM, 0);
  [&] {
    const bool made = listener >= 0 && client >= 0 &&
                      (!nonblocking || fcntl(client, F_SETFL, O_NONBLOCK) == 0);
    Check((tag + "listener and client").c_str(), made);
    if (!made) return;
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, path.c_str());
    HiddenSnapshot before;
    if (!before.Capture()) return;
    errno = 0;
    const int result = connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    const int error = errno;
    const bool connected = result == 0 || (nonblocking && result < 0 &&
                                          (error == EINPROGRESS || error == EALREADY || error == EINTR));
    std::printf("NAMED_CONNECT_NO_IO nonblocking=%d result=%d errno=%d\n", nonblocking ? 1 : 0, result, error);
    Check((tag + "connect started or completed").c_str(), connected);
    if (!connected) return;
    if (!ObserveHiddenFile(client, before)) return;
    const std::string hidden = HiddenPath(client);
    Check((tag + "observes the native hidden name").c_str(), HiddenExists(hidden));
    Check((tag + "closes the client immediately").c_str(), close(client) == 0);
    client = -1;
    Check((tag + "closes the listener without accepting").c_str(), close(listener) == 0);
    listener = -1;
    Check((tag + "reclaims the hidden file without byte or rights activity").c_str(), AwaitHiddenGone(hidden));
  }();
  if (client >= 0) close(client);
  if (listener >= 0) close(listener);
  unlink(path.c_str());
}

void NamedByteOnlyHoldersKilled() {
  int sv[2] = {-1, -1};
  Child first, second;
  Rendezvous first_events, second_events;
  [&] {
    const bool made = NamedPair(sv) && first_events.Create() && second_events.Create();
    Check("named byte-only death: connection and rendezvous", made);
    if (!made) return;
    const std::string hidden = HiddenPath(sv[0]);
    Check("named byte-only death: observes the actual hidden client file", HiddenExists(hidden));
    char byte = 0;
    Check("named byte-only death: only ordinary bytes travel in either direction",
          send(sv[0], "a", 1, 0) == 1 && recv(sv[1], &byte, 1, 0) == 1 && byte == 'a' &&
              send(sv[1], "b", 1, 0) == 1 && recv(sv[0], &byte, 1, 0) == 1 && byte == 'b');
    const bool ready = StartChild("--hold-ready", sv[0], first_events.Arguments(), &first) &&
                       StartChild("--hold-ready", sv[1], second_events.Arguments(), &second) &&
                       first_events.WaitReady(first) && second_events.WaitReady(second);
    Check("named byte-only death: separate real children hold both endpoints", ready);
    if (!ready) return;
    const bool first_closed = close(sv[0]) == 0;
    const bool second_closed = close(sv[1]) == 0;
    Check("named byte-only death: closes both original parent descriptors", first_closed && second_closed);
    sv[0] = sv[1] = -1;
    Check("named byte-only death: live children retain the connection's file", HiddenExists(hidden));
    const bool first_killed = TerminateProcess(first.process, 9) != FALSE;
    const int first_code = WaitChild(&first);
    const bool second_killed = TerminateProcess(second.process, 9) != FALSE;
    const int second_code = WaitChild(&second);
    Check("named byte-only death: both holders exited without running close",
          first_killed && second_killed && first_code == 9 && second_code == 9);
    Check("named byte-only death: automatic cleanup needs no rights queue or later request", AwaitHiddenGone(hidden));
  }();
  if (first.process != nullptr) { TerminateProcess(first.process, 127); WaitChild(&first); }
  if (second.process != nullptr) { TerminateProcess(second.process, 127); WaitChild(&second); }
  for (int fd : sv) if (fd >= 0) close(fd);
}

// An explicitly bound client's real provider owner remains in the broker for
// control operations. It must follow canonical capability reachability: a
// transferred holder keeps it live, and final close/death releases it. After
// the last release, observe only native peer receive; no POSIX poll, socket
// request or metadata discovery may trigger the broker's retirement sweep.
void BoundOwnerRetirement(bool killed) {
  const std::string tag = killed ? "bound control owner death: " : "bound control owner close: ";
  std::string listener_path;
  int listener = NamedListener(&listener_path);
  const std::string client_path = listener_path + "-client";
  int client = socket(AF_UNIX, SOCK_STREAM, 0), alias = -1, server = -1;
  Child holder;
  Rendezvous events;
  [&] {
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    const bool made = listener >= 0 && client >= 0 && client_path.size() < sizeof(address.sun_path) &&
                      events.Create();
    Check((tag + "creates a fresh listener, explicit client and rendezvous").c_str(), made);
    if (!made) return;
    strcpy(address.sun_path, client_path.c_str());
    const bool bound = bind(client, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    Check((tag + "binds the client's own filesystem name").c_str(), bound);
    if (!bound) return;
    strcpy(address.sun_path, listener_path.c_str());
    const bool connected = connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    Check((tag + "completes the real bound-client connection").c_str(), connected);
    if (!connected) return;
    server = accept(listener, nullptr, nullptr);
    const timeval timeout = {2, 0};
    const bool accepted = server >= 0 &&
        setsockopt(server, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0;
    Check((tag + "accepts with finite data deadlines").c_str(), accepted);
    if (!accepted) return;
    char byte = 0;
    const bool bytes = send(client, "C", 1, 0) == 1 && recv(server, &byte, 1, 0) == 1 && byte == 'C' &&
        send(server, "S", 1, 0) == 1 && recv(client, &byte, 1, 0) == 1 && byte == 'S';
    Check((tag + "exchanges actual application bytes in both directions").c_str(), bytes);
    if (!bytes) return;
    alias = dup(client);
    const bool ready = alias >= 0 && StartChild("--bound-owner", client, events.Arguments(), &holder) &&
                       events.WaitReady(holder);
    Check((tag + "retains a duplicate and an adopted owner in a real child").c_str(), ready);
    if (!ready) return;
    gesher::SocketFd native_peer;
    const bool observing = gesher::LookupSocket(server, &native_peer) &&
                           gesher::ws::SetNonBlocking(native_peer.socket, true) == 0;
    Check((tag + "prepares native peer observation without a broker request").c_str(), observing);
    if (!observing) return;
    auto native_receive = [&]() {
      gesher::ws::Buffer buffer{&byte, 1};
      errno = 0;
      return gesher::ws::Recv(native_peer.socket, &buffer, 1, 0, nullptr);
    };
    auto await_native_receive = [&]() {
      const ULONGLONG deadline = GetTickCount64() + 5000;
      ptrdiff_t received;
      do {
        received = native_receive();
        if (received != -1 || errno != EAGAIN) break;
        Sleep(20);
      } while (GetTickCount64() < deadline);
      return received;
    };
    const bool first_closed = close(client) == 0;
    client = -1;
    Check((tag + "closing the original leaves its aliases connected").c_str(),
          first_closed && native_receive() == -1 && errno == EAGAIN);
    const bool alias_closed = close(alias) == 0;
    alias = -1;
    Check((tag + "closing the final parent alias leaves the child connected").c_str(),
          alias_closed && native_receive() == -1 && errno == EAGAIN);
    const bool child_sent = events.Go() && events.WaitReady(holder) && await_native_receive() == 1 && byte == 'L';
    Check((tag + "the sole child owner sends a real byte after both parent closes").c_str(), child_sent);
    if (!child_sent) return;
    Check((tag + "the live child still prevents peer EOF").c_str(),
          native_receive() == -1 && errno == EAGAIN);
    const bool released = killed ? TerminateProcess(holder.process, 9) != FALSE : events.Go();
    const int code = WaitChild(&holder);
    Check((tag + (killed ? "the last holder dies without close" : "the last holder closes normally")).c_str(),
          released && code == (killed ? 9 : 0));
    const ptrdiff_t received = await_native_receive();
    const int receive_error = errno;
    std::printf("BOUND_OWNER_RETIREMENT killed=%d native_receive=%lld error=%d\n",
                killed ? 1 : 0, static_cast<long long>(received), received < 0 ? receive_error : 0);
    Check((tag + "native EOF proves retirement without a later socket request").c_str(), received == 0);
  }();
  if (holder.process != nullptr) { TerminateProcess(holder.process, 127); WaitChild(&holder); }
  for (int fd : {alias, client, server, listener}) if (fd >= 0) close(fd);
  unlink(client_path.c_str());
  unlink(listener_path.c_str());
}

// Neither process runs a completed close for the client or listener. The
// only observation after both deaths is the original hidden file; no accept,
// payload, rights request, new socket, or quota retry can trigger retirement.
void NamedUnacceptedHoldersKilled() {
  std::string path;
  int listener = NamedListener(&path);
  int client = socket(AF_UNIX, SOCK_STREAM, 0);
  Child listening, connecting;
  Rendezvous listen_events, connect_events;
  [&] {
    const bool made = listener >= 0 && client >= 0 && listen_events.Create() && connect_events.Create();
    Check("named unaccepted death: listener, client and rendezvous", made);
    if (!made) return;
    HiddenSnapshot before;
    if (!before.Capture()) return;
    const bool ready = StartChild("--hold-ready", listener, listen_events.Arguments(), &listening) &&
        listen_events.WaitReady(listening) &&
        StartChild("--connect-no-io", client, connect_events.Arguments() + " " + path, &connecting) &&
        connect_events.WaitReady(connecting);
    Check("named unaccepted death: separate children own listener and initiated client", ready);
    if (!ready) return;
    if (!ObserveHiddenFile(client, before)) return;
    const std::string hidden = HiddenPath(client);
    Check("named unaccepted death: observes the native hidden client name", HiddenExists(hidden));
    const bool client_closed = close(client) == 0;
    const bool listener_closed = close(listener) == 0;
    client = listener = -1;
    Check("named unaccepted death: closes only the original parent aliases", client_closed && listener_closed);
    Check("named unaccepted death: live children retain the hidden name", HiddenExists(hidden));
    const bool client_killed = TerminateProcess(connecting.process, 9) != FALSE;
    const int client_code = WaitChild(&connecting);
    const bool listener_killed = TerminateProcess(listening.process, 9) != FALSE;
    const int listener_code = WaitChild(&listening);
    Check("named unaccepted death: both child holders exit without close or accept",
          client_killed && listener_killed && client_code == 9 && listener_code == 9);
    Check("named unaccepted death: automatic cleanup needs no later socket request", AwaitHiddenGone(hidden));
  }();
  if (connecting.process != nullptr) { TerminateProcess(connecting.process, 127); WaitChild(&connecting); }
  if (listening.process != nullptr) { TerminateProcess(listening.process, 127); WaitChild(&listening); }
  if (client >= 0) close(client);
  if (listener >= 0) close(listener);
  unlink(path.c_str());
}

void NamedListenerAliases(bool accept_connection) {
  const std::string tag = accept_connection ? "listener alias accepted: " : "listener alias abandoned: ";
  std::string path;
  int listener = NamedListener(&path);
  int alias = listener >= 0 ? dup(listener) : -1;
  int client = alias >= 0 ? NamedConnect(path) : -1;
  int server = -1;
  int pipefd[2] = {-1, -1};
  [&] {
    const bool made = listener >= 0 && alias >= 0 && client >= 0 && pipe2(pipefd, O_NONBLOCK) == 0;
    Check((tag + "listener alias, pending connection and pipe").c_str(), made);
    if (!made) return;
    const std::string hidden = HiddenPath(client);
    const bool queued = SendFd(client, 'l', pipefd[1]) == 1;
    close(pipefd[1]);
    pipefd[1] = -1;
    Check((tag + "queues the sole writer before accept").c_str(), queued);
    if (!queued) return;
    Check((tag + "closes the client").c_str(), close(client) == 0);
    client = -1;
    Check((tag + "closes the original listener descriptor").c_str(), close(listener) == 0);
    listener = -1;
    Check((tag + "the listener alias still preserves its pending receiver").c_str(), ReadPipe(pipefd[0]) == -1);
    if (accept_connection) {
      server = accept(alias, nullptr, nullptr);
      Check((tag + "the remaining alias can still accept").c_str(), server >= 0);
      if (server < 0) return;
      char byte = 0;
      int received = -1;
      const bool got = ReceiveFd(server, &byte, &received, MSG_DONTWAIT) == 1 && byte == 'l' && received >= 0;
      Check((tag + "the pending descriptor still arrives").c_str(), got);
      Check((tag + "it reaches the same pipe").c_str(),
            got && write(received, "l", 1) == 1 && ReadPipe(pipefd[0]) == 'l');
      if (received >= 0) close(received);
      Check((tag + "closing the received writer releases it immediately").c_str(), ReadPipe(pipefd[0]) == 0);
      Check((tag + "closes the accepted endpoint").c_str(), close(server) == 0);
      server = -1;
    }
    Check((tag + "closes the final listener alias").c_str(), close(alias) == 0);
    alias = -1;
    if (!accept_connection) {
      Check((tag + "the last alias close releases the pending writer automatically").c_str(), AwaitPipeEOF(pipefd[0]));
    }
    Check((tag + "the hidden file is reclaimed").c_str(), AwaitHiddenGone(hidden));
  }();
  if (server >= 0) close(server);
  if (client >= 0) close(client);
  if (alias >= 0) close(alias);
  if (listener >= 0) close(listener);
  for (int fd : pipefd) if (fd >= 0) close(fd);
  unlink(path.c_str());
}

void NamedListenerRenamed() {
  std::string path;
  int listener = NamedListener(&path);
  const std::string renamed = path + ".renamed";
  unlink(renamed.c_str());
  int client = -1, server = -1;
  int pipefd[2] = {-1, -1};
  [&] {
    Check("listener rename: a real listening endpoint", listener >= 0);
    if (listener < 0) return;
    const bool moved = rename(path.c_str(), renamed.c_str()) == 0;
    Check("listener rename: the lifetime identity permits pathname rename", moved);
    if (!moved) return;
    client = NamedConnect(renamed);
    Check("listener rename: connect resolves the renamed file", client >= 0);
    if (client < 0) return;
    server = accept(listener, nullptr, nullptr);
    Check("listener rename: the original listener accepts that connection", server >= 0);
    if (server < 0) return;
    // Linux's unix_getname uses the stored bound address, not the current
    // directory entry. The standalone Linux oracle checks the same calls.
    Check("listener rename: getsockname retains the listener's original bound address", UnixPathIs(listener, false, path));
    Check("listener rename: the accepted endpoint retains that bound address", UnixPathIs(server, false, path));
    Check("listener rename: the client's peer is that original bound address", UnixPathIs(client, true, path));
    const std::string hidden = HiddenPath(client);
    const bool queued = pipe2(pipefd, O_NONBLOCK) == 0 && SendFd(client, 'r', pipefd[1]) == 1;
    Check("listener rename: descriptors travel through the renamed connection", queued);
    if (!queued) return;
    close(pipefd[1]);
    pipefd[1] = -1;
    char byte = 0;
    int received = -1;
    const bool got = ReceiveFd(server, &byte, &received, MSG_DONTWAIT) == 1 && byte == 'r' && received >= 0;
    Check("listener rename: the accepted endpoint receives the descriptor", got);
    Check("listener rename: the descriptor reaches the same pipe",
          got && write(received, "r", 1) == 1 && ReadPipe(pipefd[0]) == 'r');
    if (received >= 0) close(received);
    Check("listener rename: the received writer is released immediately", ReadPipe(pipefd[0]) == 0);
    const bool client_closed = close(client) == 0;
    client = -1;
    const bool server_closed = close(server) == 0;
    server = -1;
    Check("listener rename: both connected ends close", client_closed && server_closed);
    Check("listener rename: completed closes remove the hidden client file", HiddenGone(hidden));
  }();
  if (server >= 0) close(server);
  if (client >= 0) close(client);
  if (listener >= 0) close(listener);
  for (int fd : pipefd) if (fd >= 0) close(fd);
  unlink(path.c_str());
  unlink(renamed.c_str());
}

// A nonblocking connect may complete asynchronously. Readiness and SO_ERROR
// establish its result; a failed observation is not retried as a new connect.
bool FinishNonblockingConnect(int fd, int result, int error) {
  if (result == 0) return true;
  if (error != EINPROGRESS) return false;
  pollfd waiting = {fd, POLLOUT, 0};
  int pending_error = -1;
  socklen_t size = sizeof(pending_error);
  return poll(&waiting, 1, 5000) == 1 && (waiting.revents & POLLOUT) != 0 &&
         getsockopt(fd, SOL_SOCKET, SO_ERROR, &pending_error, &size) == 0 &&
         size == sizeof(pending_error) && pending_error == 0;
}

void NamedNonblockingBacklog() {
  std::string path;
  int listener = NamedListener(&path);
  const std::string renamed = path + ".backlog";
  unlink(renamed.c_str());
  std::vector<int> clients;
  int refused = -1, accepted = -1;
  int pipefd[2] = {-1, -1};
  std::string retried_hidden;
  HiddenSnapshot refused_before;
  [&] {
    const bool ready = listener >= 0 && listen(listener, 1) == 0;
    Check("named backlog: a listener with a small backlog", ready);
    if (!ready) return;
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, path.c_str());
    // The exact backlog+1 convention is not this test's assertion. Only a
    // few owned clients are needed to reach the public full-backlog result.
    for (unsigned attempt = 0; attempt != 8; ++attempt) {
      const int client = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
      Check("named backlog: creates a nonblocking client", client >= 0);
      if (client < 0) return;
      HiddenSnapshot before;
      if (!before.Capture()) { close(client); return; }
      const int result = connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address));
      const int error = errno;
      if (result < 0 && (error == EAGAIN || error == EWOULDBLOCK)) {
        refused = client;
        // A refused attempt may already own its hidden bind. Retain the
        // original baseline across retry; do not require a second new file.
        refused_before = std::move(before);
        break;
      }
      clients.push_back(client);
      const bool connected = FinishNonblockingConnect(client, result, error);
      Check("named backlog: an admitted client really connects", connected);
      if (!connected) return;
      if (!ObserveHiddenFile(client, before)) return;
    }
    std::printf("NAMED_BACKLOG admitted=%zu refused=%d\n", clients.size(), refused >= 0);
    Check("named backlog: a full backlog returns EAGAIN within eight ordinary clients",
          refused >= 0 && !clients.empty());
    if (refused < 0 || clients.empty()) return;
    const bool moved = rename(path.c_str(), renamed.c_str()) == 0;
    Check("named backlog: pathname rename succeeds while the backlog is full", moved);
    if (!moved) return;
    accepted = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK);
    Check("named backlog: accepting one connection frees admission capacity", accepted >= 0);
    if (accepted < 0) return;
    close(accepted);
    accepted = -1;
    strcpy(address.sun_path, renamed.c_str());
    const int result = connect(refused, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    const int error = errno;
    const bool connected = FinishNonblockingConnect(refused, result, error);
    Check("named backlog: the same refused client can retry at the renamed path", connected);
    if (!connected) return;
    if (!ObserveHiddenFile(refused, refused_before)) return;
    Check("named backlog: the retried client reports the original bound peer name", UnixPathIs(refused, true, path));
    retried_hidden = HiddenPath(refused);
    const bool queued = pipe2(pipefd, O_NONBLOCK) == 0 && SendFd(refused, 'b', pipefd[1]) == 1;
    Check("named backlog: the retried connection can queue a real pipe writer", queued);
    if (!queued) return;
    close(pipefd[1]);
    pipefd[1] = -1;
    unsigned deliveries = 0;
    for (size_t remaining = 0; remaining != clients.size(); ++remaining) {
      accepted = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK);
      Check("named backlog: each remaining admission can be accepted", accepted >= 0);
      if (accepted < 0) return;
      char byte = 0;
      int received = -1;
      const ssize_t count = ReceiveFd(accepted, &byte, &received, MSG_DONTWAIT);
      const int receive_error = errno;
      if (count == 1 && byte == 'b' && received >= 0) {
        ++deliveries;
        Check("named backlog: the retried descriptor reaches the same pipe",
              write(received, "b", 1) == 1 && ReadPipe(pipefd[0]) == 'b');
      } else {
        Check("named backlog: other admitted connections have no descriptor or byte",
              count < 0 && receive_error == EAGAIN && received < 0);
      }
      if (received >= 0) close(received);
      close(accepted);
      accepted = -1;
    }
    Check("named backlog: the retried message arrives exactly once", deliveries == 1);
    Check("named backlog: closing its received writer releases the pipe immediately", ReadPipe(pipefd[0]) == 0);
  }();
  if (accepted >= 0) close(accepted);
  if (refused >= 0) close(refused);
  for (int fd : clients) close(fd);
  if (listener >= 0) close(listener);
  for (int fd : pipefd) if (fd >= 0) close(fd);
  if (!retried_hidden.empty()) Check("named backlog: completed connection closes reclaim the hidden name", HiddenGone(retried_hidden));
  unlink(path.c_str());
  unlink(renamed.c_str());
}

void NamedListenerGeneration() {
  std::string path;
  int old_listener = NamedListener(&path);
  int old_client = old_listener >= 0 ? NamedConnect(path) : -1;
  int new_listener = -1, new_client = -1, new_server = -1;
  int old_pipe[2] = {-1, -1}, new_pipe[2] = {-1, -1};
  [&] {
    const bool made = old_listener >= 0 && old_client >= 0 && pipe2(old_pipe, O_NONBLOCK) == 0;
    Check("listener generation: original listener, pending connection and pipe", made);
    if (!made) return;
    const std::string old_hidden = HiddenPath(old_client);
    const bool old_queued = SendFd(old_client, 'o', old_pipe[1]) == 1;
    close(old_pipe[1]);
    old_pipe[1] = -1;
    Check("listener generation: the old pending receiver owns its sole writer", old_queued);
    if (!old_queued) return;
    Check("listener generation: closes the old client before accept", close(old_client) == 0);
    old_client = -1;
    const bool unlinked = unlink(path.c_str()) == 0;
    Check("listener generation: the live listener identity permits unlink", unlinked);
    if (!unlinked) return;
    new_listener = NamedListenerAt(path);
    Check("listener generation: a new listener binds the identical pathname", new_listener >= 0);
    if (new_listener < 0) return;
    new_client = NamedConnect(path);
    Check("listener generation: a new client connects to the replacement", new_client >= 0);
    if (new_client < 0) return;
    new_server = accept(new_listener, nullptr, nullptr);
    Check("listener generation: the replacement accepts its own connection", new_server >= 0);
    if (new_server < 0) return;
    const std::string new_hidden = HiddenPath(new_client);
    const bool new_queued = pipe2(new_pipe, O_NONBLOCK) == 0 && SendFd(new_client, 'n', new_pipe[1]) == 1;
    Check("listener generation: the new receiver owns a separate queued writer", new_queued);
    if (!new_queued) return;
    close(new_pipe[1]);
    new_pipe[1] = -1;
    Check("listener generation: both queues remain live before old listener close",
          ReadPipe(old_pipe[0]) == -1 && ReadPipe(new_pipe[0]) == -1);
    Check("listener generation: closes the old unaccepted listener", close(old_listener) == 0);
    old_listener = -1;
    Check("listener generation: only the old backlog's writer is released automatically", AwaitPipeEOF(old_pipe[0]));
    Check("listener generation: the old hidden file is reclaimed", AwaitHiddenGone(old_hidden));
    Check("listener generation: the new queue and hidden name remain live",
          ReadPipe(new_pipe[0]) == -1 && HiddenExists(new_hidden));
    Check("listener generation: the replacement's pathname still exists", GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES);
    char byte = 0;
    int received = -1;
    const bool got = ReceiveFd(new_server, &byte, &received, MSG_DONTWAIT) == 1 && byte == 'n' && received >= 0;
    Check("listener generation: the replacement still receives its original descriptor", got);
    Check("listener generation: it reaches the replacement's own pipe",
          got && write(received, "n", 1) == 1 && ReadPipe(new_pipe[0]) == 'n');
    if (received >= 0) close(received);
    Check("listener generation: that received writer is released immediately", ReadPipe(new_pipe[0]) == 0);
    received = -1;
    const bool later = SendFd(new_client, 'x', old_pipe[0]) == 1 &&
                       ReceiveFd(new_server, &byte, &received, MSG_DONTWAIT) == 1 && byte == 'x' && received >= 0;
    Check("listener generation: later descriptor sends on the replacement still work", later);
    Check("listener generation: the later descriptor is the old pipe's live reader", later && ReadPipe(received) == 0);
    if (received >= 0) close(received);
  }();
  if (old_client >= 0) close(old_client);
  if (old_listener >= 0) close(old_listener);
  if (new_server >= 0) close(new_server);
  if (new_client >= 0) close(new_client);
  if (new_listener >= 0) close(new_listener);
  for (size_t i = 0; i < 2; ++i) {
    if (old_pipe[i] >= 0) close(old_pipe[i]);
    if (new_pipe[i] >= 0) close(new_pipe[i]);
  }
  unlink(path.c_str());
}

// A second broker for an already-served device exits before cleaning hidden
// names. The existing connection must keep its file and descriptor transport.
void DuplicateBrokerKeepsNamedConnection() {
  int sv[2] = {-1, -1};
  const bool connected = NamedPair(sv);
  Check("duplicate broker: a named connection", connected);
  if (!connected) return;
  const std::string name = HiddenPath(sv[0]);
  const bool named = !name.empty();
  Check("duplicate broker: its hidden file exists",
        named && GetFileAttributesA(name.c_str()) != INVALID_FILE_ATTRIBUTES);

  wchar_t self[MAX_PATH];
  const DWORD length = GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring broker = length > 0 && length < MAX_PATH ? std::wstring(self, length) : std::wstring();
  const size_t slash = broker.find_last_of(L"\\/");
  const bool located = slash != std::wstring::npos;
  if (located) broker = broker.substr(0, slash + 1) + L"binderd.exe";
  std::wstring command = L"\"" + broker + L"\"";
  STARTUPINFOW startup = {};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION info = {};
  const bool started = located && CreateProcessW(broker.c_str(), command.data(), nullptr, nullptr, FALSE,
                                                0, nullptr, nullptr, &startup, &info);
  Check("duplicate broker: another broker starts for the same device", started);
  Child duplicate;
  if (started) {
    CloseHandle(info.hThread);
    duplicate.process = info.hProcess;
  }
  Check("duplicate broker: the existing owner rejects it", started && WaitChild(&duplicate) == 2);
  Check("duplicate broker: the live connection's file remains",
        named && GetFileAttributesA(name.c_str()) != INVALID_FILE_ATTRIBUTES);

  int pipefd[2] = {-1, -1};
  const bool pipe_ready = pipe2(pipefd, O_NONBLOCK) == 0;
  const bool sent = pipe_ready && SendFd(sv[0], 'd', pipefd[1]) == 1;
  Check("duplicate broker: descriptor send still succeeds", sent);
  char byte = 0;
  int received = -1;
  Check("duplicate broker: the receiver still gets the descriptor",
        sent && ReceiveFd(sv[1], &byte, &received) == 1 && byte == 'd' && received >= 0);
  Check("duplicate broker: the descriptor still reaches the same pipe",
        received >= 0 && write(received, "d", 1) == 1 && ReadPipe(pipefd[0]) == 'd');
  if (received >= 0) close(received);
  if (pipefd[0] >= 0) close(pipefd[0]);
  if (pipefd[1] >= 0) close(pipefd[1]);
  close(sv[0]);
  close(sv[1]);
  Check("duplicate broker: normal close still removes the hidden file",
        named && HiddenGone(name));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == kChildArgs && strcmp(argv[1], "--receive") == 0) return ChildReceive(argv);
  if (argc == kChildArgs && strcmp(argv[1], "--close") == 0) return ChildClose(argv);
  if (argc == 2 && strcmp(argv[1], "--quota") == 0) return ChildQuota();
  if (argc == kChildArgs && strcmp(argv[1], "--hold") == 0) return ChildHold(argv);
  if (argc == 3 && strcmp(argv[1], "--steal") == 0) return ChildSteal(argv);
  if (argc == 3 && strcmp(argv[1], "--connect") == 0) return ChildConnect(argv);
  if (argc == kChildArgs && strcmp(argv[1], "--hold-connected") == 0) return ChildHoldConnected(argv);
  if (argc == kChildArgs + 2 && strcmp(argv[1], "--close-together") == 0) return ChildCloseTogether(argv);
  if (argc == kChildArgs + 2 && strcmp(argv[1], "--hold-ready") == 0) return ChildHoldReady(argv);
  if (argc == kChildArgs + 2 && strcmp(argv[1], "--bound-owner") == 0) return ChildBoundOwner(argv);
  if (argc == kChildArgs + 3 && strcmp(argv[1], "--connect-shared") == 0) return ChildConnectShared(argv);
  if (argc == kChildArgs + 3 && strcmp(argv[1], "--connect-no-io") == 0) return ChildConnectWithoutIo(argv);
  if (argc == kChildArgs + 3 && strcmp(argv[1], "--listen-bound-relative") == 0) return ChildListenTransferredBind(argv);
  // A failed setup must never turn an incomplete child invocation into a
  // fresh parent suite. Report only the bounded mode and count, not handles.
  if (argc != 1) {
    std::fprintf(stderr, "unix rights processes: invalid child command mode=%.48s argc=%d\n",
                 argc > 1 ? argv[1] : "", argc);
    return 2;
  }
  const char* device = getenv("GESHER_BINDER");
  if (device == nullptr || device[0] == '\0' || !gesher::UnixRightsAvailable()) {
    std::printf("unix rights processes: no descriptor broker ($GESHER_BINDER)\n");
    return 2;
  }
  std::printf("unix rights processes: SCM_RIGHTS between separate processes\n");
  Check("hidden witness: captures this broker's prefix before lifecycle cases", InitializeHiddenWitness());
  if (hidden_prefix.empty()) return 1;
  ReceiverInChild(false);
  ReceiverClosedInChild(SOCK_STREAM, "SOCK_STREAM");
  ReceiverClosedInChild(SOCK_DGRAM, "SOCK_DGRAM");
  ReceiverClosedInChild(SOCK_SEQPACKET, "SOCK_SEQPACKET");
  ConcurrentFinalCloses(false);
  QuotaPerSender();
  QueueAuthenticated(false);
  ReceiverHalfClosed();
  ReceiverKilled(false);
  ReceiversKilledTogether();
  // Named (filesystem) connections (N43).
  ReceiverInChild(true);
  ReceiverClosedInChild(SOCK_STREAM, "named SOCK_STREAM", true);
  ConcurrentFinalCloses(true);
  QueueAuthenticated(true);
  NamedConnectFromChild();
  NamedConnectThroughTransferredAlias();
  NamedBoundTransferAcrossDirectories();
  NamedPendingClose(true, true);
  NamedPendingClose(false, true);
  NamedPendingClose(true, false);
  NamedPendingClose(false, false);
  NamedCloseWithoutIo(false);
  NamedCloseWithoutIo(true);
  NamedByteOnlyHoldersKilled();
  BoundOwnerRetirement(false);
  BoundOwnerRetirement(true);
  NamedUnacceptedHoldersKilled();
  NamedListenerAliases(true);
  NamedListenerAliases(false);
  NamedListenerRenamed();
  NamedNonblockingBacklog();
  NamedListenerGeneration();
  DuplicateBrokerKeepsNamedConnection();
  ReceiverKilled(true);
  std::printf("unix rights processes: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
