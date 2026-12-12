// SCM_RIGHTS between real separate Gesher processes (roadmap #56 N43, ADR
// 0088), through the production descriptor broker ($GESHER_BINDER, a binderd
// the runner starts): a receiving end that lives in another process gets the
// descriptors queued for it and, when it closes there unread, releases them
// (a pipe whose only writer waited there reaches end of file); the in-flight
// quota (RLIMIT_NOFILE, ETOOMANYREFS) is each sending process's own; and a
// process that holds no end of a stream connection can neither take from,
// inspect nor deposit into its queue. A child gets its end as Gesher passes a
// socket to another process (TransferSocket/AdoptSocket: the handle and its
// description's metadata), inherited by handle. A receiving end whose holder
// is killed stops counting against its sender's quota, and is released when
// its holder's exit ends a rights connection, also when that exit comes
// within a second of another (the broker's deferred sweep). The same holds for
// named (filesystem) AF_UNIX stream connections (N43), between a client and
// a server in different processes; their hidden client name goes with the
// connection.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "../../compat/posix/src/socket_internal.h"

namespace gesher {
bool TransferSocket(int fd, uintptr_t* socket, uint64_t* metadata);
int AdoptSocket(uintptr_t socket, uint64_t metadata);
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
ssize_t ReceiveFd(int socket, char* byte, int* fd) {
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  iovec data = {byte, 1};
  msghdr message = {};
  message.msg_iov = &data;
  message.msg_iovlen = 1;
  message.msg_control = control;
  message.msg_controllen = sizeof(control);
  *fd = -1;
  const ssize_t n = recvmsg(socket, &message, 0);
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
// -1, goes along as an inherited handle with its metadata (argv after mode:
// handle, metadata). Returns the child's exit code, or -1.
struct Child {
  HANDLE process = nullptr;
};

bool StartChild(const char* mode, int socket_fd, const std::string& args, Child* child) {
  wchar_t self[MAX_PATH];
  if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) return false;
  std::string extra = args;
  HANDLE inherited = nullptr;
  if (socket_fd >= 0) {
    uintptr_t handle;
    uint64_t metadata;
    if (!gesher::TransferSocket(socket_fd, &handle, &metadata) ||
        !DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(handle), GetCurrentProcess(),
                         &inherited, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
      return false;
    }
    char text[64];
    snprintf(text, sizeof(text), "%llu %llu", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(inherited)),
             static_cast<unsigned long long>(metadata));
    extra = std::string(text) + (args.empty() ? "" : " " + args);
  }
  std::wstring command = L"\"" + std::wstring(self) + L"\" ";
  for (const char* c = mode; *c; ++c) command += static_cast<wchar_t>(*c);
  command += L' ';
  for (char c : extra) command += static_cast<wchar_t>(c);
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::vector<char> storage(size);
  auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
  STARTUPINFOEXW startup = {};
  startup.StartupInfo.cb = sizeof(startup);
  bool ok = InitializeProcThreadAttributeList(attributes, 1, 0, &size);
  // Exactly the end's handle is inherited (none when there is no end).
  if (ok && inherited != nullptr) {
    ok = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &inherited,
                                   sizeof(inherited), nullptr, nullptr);
    startup.lpAttributeList = attributes;
  }
  PROCESS_INFORMATION info = {};
  ok = ok && CreateProcessW(self, command.data(), nullptr, nullptr, inherited != nullptr,
                            inherited != nullptr ? EXTENDED_STARTUPINFO_PRESENT : 0, nullptr, nullptr,
                            &startup.StartupInfo, &info);
  DeleteProcThreadAttributeList(attributes);
  if (inherited != nullptr) CloseHandle(inherited);
  if (!ok) return false;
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
  return gesher::AdoptSocket(handle, metadata);
}

// A listener at a fresh path in the current directory (children inherit it).
int NamedListener(std::string* path) {
  static int serial = 0;
  *path = "gesher-n43-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++serial) + ".sock";
  unlink(path->c_str());
  sockaddr_un address = {};
  address.sun_family = AF_UNIX;
  strcpy(address.sun_path, path->c_str());
  const int listener = socket(AF_UNIX, SOCK_STREAM, 0);
  if (listener < 0) return -1;
  if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || listen(listener, 4) != 0) {
    close(listener);
    return -1;
  }
  return listener;
}

int NamedConnect(const std::string& path) {
  sockaddr_un address = {};
  address.sun_family = AF_UNIX;
  strcpy(address.sun_path, path.c_str());
  const int client = socket(AF_UNIX, SOCK_STREAM, 0);
  if (client < 0) return -1;
  if (connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    close(client);
    return -1;
  }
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
  if (sv[1] < 0 && sv[0] >= 0) close(sv[0]);
  return sv[1] >= 0;
}

// A stream connection for a case: a socketpair, or a named connection.
bool StreamConnection(bool named, int type, int sv[2]) {
  return named ? NamedPair(sv) : socketpair(AF_UNIX, type, 0, sv) == 0;
}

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

// Holds no end of the parent's connection: every queue call on it is refused.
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
  // The key's low half is the sending end's port: the parent's, not ours.
  const uint64_t forged = queue;
  errno = 0;
  if (gesher::DepositRights({pipefd[1]}, forged, 0, 1, RLIM_INFINITY, sender.socket, &token) ||
      errno != EPERM) {
    return 16;
  }
  return 0;
}

// --- the parent's cases ------------------------------------------------------------

void ReceiverInChild(bool named) {
  const std::string tag = named ? "named child receiver: " : "child receiver: ";
  int sv[2], pipefd[2];
  Check((tag + "stream connection and nonblocking pipe").c_str(),
        StreamConnection(named, SOCK_STREAM, sv) && pipe2(pipefd, O_NONBLOCK) == 0);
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
  int sv[2], pipefd[2];
  snprintf(what, sizeof(what), "child close %s: pair and nonblocking pipe", name);
  Check(what, StreamConnection(named, type, sv) && pipe2(pipefd, O_NONBLOCK) == 0);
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
    int other[2];
    errno = 0;
    const bool refused = pipe(other) == 0 && SendFd(sv[0], 'x', other[1], MSG_NOSIGNAL) < 0 && errno == EPIPE;
    snprintf(what, sizeof(what), "child close %s: descriptors for the closed receiver are EPIPE", name);
    Check(what, refused);
    close(other[0]);
    close(other[1]);
  }
  close(pipefd[0]);
  close(sv[0]);
}

// A receiving end whose only holder is killed (no close runs): the broker
// releases its queue once the connection is gone, here when this sender
// next goes over its quota, so the groups stop counting against it.
// On a named connection the sending end reports the reset (the end the
// broker asks, through the holder it saw: this process).
void ReceiverKilled(bool named) {
  const std::string tag = named ? "named killed receiver: " : "killed receiver: ";
  int sv[2], pipefd[2], other[2], spare[2];
  Check((tag + "stream connection, pipes and a datagram pair").c_str(),
        StreamConnection(named, SOCK_STREAM, sv) && pipe2(pipefd, O_NONBLOCK) == 0 &&
            pipe(spare) == 0 && socketpair(AF_UNIX, SOCK_DGRAM, 0, other) == 0);
  Check((tag + "the pipe's sole writer is queued").c_str(), SendFd(sv[0], 'w', pipefd[1]) == 1);
  close(pipefd[1]);
  Child child;
  Check((tag + "the receiving end goes to a child").c_str(), StartChild("--hold", sv[1], "", &child));
  close(sv[1]);
  Sleep(300);
  Check((tag + "the child holds it").c_str(), ReadPipe(pipefd[0]) == -1);
  TerminateProcess(child.process, 9);
  WaitChild(&child);
  Sleep(200);
  Check((tag + "still queued after the kill").c_str(), ReadPipe(pipefd[0]) == -1);
  rlimit saved = {};
  getrlimit(RLIMIT_NOFILE, &saved);
  rlimit none = {0, saved.rlim_max};
  setrlimit(RLIMIT_NOFILE, &none);
  // One descriptor in flight is over a limit of 0: the broker first releases
  // the dead receiver's queue, and then this one fits.
  const bool sent = SendFd(other[0], 'q', spare[1]) == 1;
  setrlimit(RLIMIT_NOFILE, &saved);
  Check((tag + "its queue no longer counts against the sender").c_str(), sent);
  Check((tag + "and the writer was released (end of file)").c_str(), ReadPipe(pipefd[0]) == 0);
  close(pipefd[0]);
  close(spare[0]);
  close(spare[1]);
  close(other[0]);
  close(other[1]);
  close(sv[0]);
}

// Both ends shut down their sending side, the receiver's first: its
// connection is in TIME_WAIT while the end is open, its byte and descriptor
// still readable. A sweep for dead receivers (this sender over its quota)
// must leave its queue alone.
void ReceiverHalfClosed() {
  int sv[2], pipefd[2], other[2], spare[2];
  Check("half-closed receiver: stream pair, pipes and a datagram pair",
        socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && pipe2(pipefd, O_NONBLOCK) == 0 &&
            pipe(spare) == 0 && socketpair(AF_UNIX, SOCK_DGRAM, 0, other) == 0);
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
  int sv[2], pipefd[2];
  Check("quota: datagram pair and pipe", socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0 && pipe(pipefd) == 0);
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
  int sv[2], pipefd[2];
  Check((tag + "stream connection and nonblocking pipe").c_str(),
        StreamConnection(named, SOCK_STREAM, sv) && pipe2(pipefd, O_NONBLOCK) == 0);
  Check((tag + "a descriptor waits in the connection's queue").c_str(), SendFd(sv[0], 'a', pipefd[1]) == 1);
  gesher::SocketFd state;
  uint32_t local = 0, peer = 0;
  Check((tag + "the receiving end's slots").c_str(),
        gesher::LookupSocket(sv[1], &state) && gesher::ws::StreamSlots(state.socket, *state.description, &local, &peer));
  const uint64_t queue = gesher::ws::StreamQueue(local, peer);
  Child child;
  Check((tag + "a process without an end of the connection starts").c_str(),
        StartChild("--steal", -1, std::to_string(queue), &child));
  Check((tag + "it can neither take, bound nor deposit (EPERM)").c_str(), WaitChild(&child) == 0);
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
  int first[2], second[2], pipe_a[2], pipe_b[2];
  Check("killed together: two stream pairs and two nonblocking pipes",
        socketpair(AF_UNIX, SOCK_STREAM, 0, first) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, second) == 0 &&
            pipe2(pipe_a, O_NONBLOCK) == 0 && pipe2(pipe_b, O_NONBLOCK) == 0);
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
  Child child;
  Check("named connect: a client process starts", StartChild("--connect", -1, path, &child));
  const int server = listener >= 0 ? accept(listener, nullptr, nullptr) : -1;
  Check("named connect: the connection is accepted", server >= 0);
  char byte = 0;
  int fd = -1;
  Check("named connect: the client's byte and descriptor arrive",
        server >= 0 && ReceiveFd(server, &byte, &fd) == 1 && byte == 'n' && fd >= 0);
  Check("named connect: writing through it reaches the client",
        fd >= 0 && write(fd, "p", 1) == 1 && send(server, "k", 1, 0) == 1);
  if (fd >= 0) close(fd);
  Check("named connect: the client saw it", WaitChild(&child) == 0);
  // The accepted end's peer is the client's hidden name (natively).
  gesher::SocketFd state;
  gesher::ws::Address hidden;
  const bool named = server >= 0 && gesher::LookupSocket(server, &state) &&
                     gesher::ws::GetPeerName(state.socket, &hidden) == 0 && gesher::IsHiddenUnixName(hidden);
  Check("named connect: the client end bound a hidden name", named);
  const std::string name = named ? reinterpret_cast<const char*>(hidden.data) : "";
  Check("named connect: its file exists while the connection is known",
        named && GetFileAttributesA(name.c_str()) != INVALID_FILE_ATTRIBUTES);
  if (server >= 0) close(server);
  Sleep(100);
  Check("named connect: and goes once both ends closed",
        named && GetFileAttributesA(name.c_str()) == INVALID_FILE_ATTRIBUTES);
  if (listener >= 0) close(listener);
  unlink(path.c_str());
}

// A second broker for an already-served device exits before cleaning hidden
// names. The existing connection must keep its file and descriptor transport.
void DuplicateBrokerKeepsNamedConnection() {
  int sv[2] = {-1, -1};
  const bool connected = NamedPair(sv);
  Check("duplicate broker: a named connection", connected);
  if (!connected) return;
  gesher::SocketFd state;
  gesher::ws::Address hidden;
  const bool named = gesher::LookupSocket(sv[0], &state) &&
                     gesher::ws::GetSockName(state.socket, &hidden) == 0 && gesher::IsHiddenUnixName(hidden);
  const std::string name = named ? reinterpret_cast<const char*>(hidden.data) : "";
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
        named && GetFileAttributesA(name.c_str()) == INVALID_FILE_ATTRIBUTES);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && strcmp(argv[1], "--receive") == 0 && argc >= 4) return ChildReceive(argv);
  if (argc >= 2 && strcmp(argv[1], "--close") == 0 && argc >= 4) return ChildClose(argv);
  if (argc >= 2 && strcmp(argv[1], "--quota") == 0) return ChildQuota();
  if (argc >= 2 && strcmp(argv[1], "--hold") == 0 && argc >= 4) return ChildHold(argv);
  if (argc >= 2 && strcmp(argv[1], "--steal") == 0 && argc >= 3) return ChildSteal(argv);
  if (argc >= 2 && strcmp(argv[1], "--connect") == 0 && argc >= 3) return ChildConnect(argv);
  if (argc >= 2 && strcmp(argv[1], "--hold-connected") == 0 && argc >= 4) return ChildHoldConnected(argv);
  const char* device = getenv("GESHER_BINDER");
  if (device == nullptr || device[0] == '\0' || !gesher::UnixRightsAvailable()) {
    std::printf("unix rights processes: no descriptor broker ($GESHER_BINDER)\n");
    return 2;
  }
  std::printf("unix rights processes: SCM_RIGHTS between separate processes\n");
  ReceiverInChild(false);
  ReceiverClosedInChild(SOCK_STREAM, "SOCK_STREAM");
  ReceiverClosedInChild(SOCK_DGRAM, "SOCK_DGRAM");
  ReceiverClosedInChild(SOCK_SEQPACKET, "SOCK_SEQPACKET");
  QuotaPerSender();
  QueueAuthenticated(false);
  ReceiverHalfClosed();
  ReceiverKilled(false);
  ReceiversKilledTogether();
  // Named (filesystem) connections (N43).
  ReceiverInChild(true);
  ReceiverClosedInChild(SOCK_STREAM, "named SOCK_STREAM", true);
  QueueAuthenticated(true);
  NamedConnectFromChild();
  DuplicateBrokerKeepsNamedConnection();
  ReceiverKilled(true);
  std::printf("unix rights processes: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
