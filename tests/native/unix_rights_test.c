// SCM_RIGHTS on AF_UNIX socketpairs (ADR 0088 section 3), from an x86-64
// Android library through the bionic shim, with binderd's descriptor broker
// ($GESHER_BINDER): pipes, memfds and sockets sent on SOCK_SEQPACKET and
// SOCK_STREAM pairs arrive as new descriptors of the same open files and
// sockets; MSG_CTRUNC, the SCM_MAX_FD limit, descriptors that cannot travel,
// and a reader without control data behave as on Linux. On a SOCK_STREAM
// pair, descriptors come with the read that returns the first byte sent with
// them, never with bytes sent before them, also after the receiving end moved
// to another descriptor, and a read ends after the bytes sent with them (N43).
// Descriptors queued for an end are released when its last reference closes,
// also while the end itself is in flight; a sender over its RLIMIT_NOFILE of
// descriptors in flight gets ETOOMANYREFS (N43). The stream tests run again
// on named (filesystem) AF_UNIX connections, which carry descriptors the same
// way once Gesher's client bound its hidden name (N43): the client and the
// accepted end report unnamed addresses, as a Linux client that bound none.
// Built by native-libs.yml as unix_rights_test.so; elf_load_test calls
// gesher_selftest().
#define _GNU_SOURCE 1
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int failures;
// Set while the stream tests run on named connections: checks say "named: ".
static int named_streams;

static void check(const char* what, int ok) {
  printf("  %s%-64s %s\n", named_streams ? "named: " : "", what, ok ? "ok" : "FAIL");
  fflush(stdout);
  if (!ok) ++failures;
}

// A connected named (filesystem) AF_UNIX stream connection: sv[0] the client,
// sv[1] the end accepted from a listener at a fresh path in the current
// directory (the listener and its path are gone again on return).
static int named_pair(int sv[2]) {
  static int serial;
  struct sockaddr_un address;
  memset(&address, 0, sizeof(address));
  address.sun_family = AF_UNIX;
  snprintf(address.sun_path, sizeof(address.sun_path), "gesher-rights-%d-%d.sock", (int)getpid(), ++serial);
  unlink(address.sun_path);
  const int listener = socket(AF_UNIX, SOCK_STREAM, 0);
  sv[0] = socket(AF_UNIX, SOCK_STREAM, 0);
  sv[1] = -1;
  if (listener >= 0 && sv[0] >= 0 &&
      bind(listener, (struct sockaddr*)&address, sizeof(address)) == 0 && listen(listener, 4) == 0 &&
      connect(sv[0], (struct sockaddr*)&address, sizeof(address)) == 0) {
    sv[1] = accept(listener, NULL, NULL);
  }
  if (listener >= 0) close(listener);
  unlink(address.sun_path);
  if (sv[1] < 0) {
    if (sv[0] >= 0) close(sv[0]);
    return -1;
  }
  return 0;
}

// A stream connection of `type` for the tests: a socketpair, or while
// named_streams is set, a named connection for SOCK_STREAM.
static int stream_pair(int type, int sv[2]) {
  if (named_streams && type == SOCK_STREAM) return named_pair(sv);
  return socketpair(AF_UNIX, type, 0, sv);
}

static ssize_t send_fds(int fd, const char* data, size_t size, const int* fds, size_t count) {
  char control[CMSG_SPACE(sizeof(int) * 260)];
  memset(control, 0, sizeof(control));
  struct iovec io = {(void*)data, size};
  struct msghdr m;
  memset(&m, 0, sizeof(m));
  m.msg_iov = &io;
  m.msg_iovlen = 1;
  m.msg_control = control;
  m.msg_controllen = CMSG_SPACE(sizeof(int) * count);
  struct cmsghdr* c = CMSG_FIRSTHDR(&m);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int) * count);
  memcpy(CMSG_DATA(c), fds, sizeof(int) * count);
  return sendmsg(fd, &m, 0);
}

// Receives into data and up to `room` descriptors (a control buffer for that
// many) with recvmsg's `how`; returns the byte count, *count the descriptors,
// *flags msg_flags.
static ssize_t recv_fds_how(int fd, char* data, size_t size, int* fds, size_t room,
                            size_t* count, int* flags, int how) {
  char control[CMSG_SPACE(sizeof(int) * 8)];
  memset(control, 0, sizeof(control));
  struct iovec io = {data, size};
  struct msghdr m;
  memset(&m, 0, sizeof(m));
  m.msg_iov = &io;
  m.msg_iovlen = 1;
  m.msg_control = room ? control : NULL;
  m.msg_controllen = room ? CMSG_SPACE(sizeof(int) * room) : 0;
  ssize_t n = recvmsg(fd, &m, how);
  *count = 0;
  *flags = m.msg_flags;
  if (n < 0) return n;
  for (struct cmsghdr* c = CMSG_FIRSTHDR(&m); c != NULL; c = CMSG_NXTHDR(&m, c)) {
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
      size_t k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      memcpy(fds + *count, CMSG_DATA(c), k * sizeof(int));
      *count += k;
    }
  }
  return n;
}

static ssize_t recv_fds(int fd, char* data, size_t size, int* fds, size_t room, size_t* count,
                        int* flags) {
  return recv_fds_how(fd, data, size, fds, room, count, flags, 0);
}

static void close_all(const int* fds, size_t count) {
  for (size_t i = 0; i < count; ++i) close(fds[i]);
}

// One byte with one descriptor, without SIGPIPE (EPIPE only).
static ssize_t sendmsg_nosignal_fd(int fd, int passed) {
  char control[CMSG_SPACE(sizeof(int))];
  memset(control, 0, sizeof(control));
  char byte = 'x';
  struct iovec io = {&byte, 1};
  struct msghdr m;
  memset(&m, 0, sizeof(m));
  m.msg_iov = &io;
  m.msg_iovlen = 1;
  m.msg_control = control;
  m.msg_controllen = sizeof(control);
  struct cmsghdr* c = CMSG_FIRSTHDR(&m);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(c), &passed, sizeof(int));
  return sendmsg(fd, &m, MSG_NOSIGNAL);
}

static void test_pair(int type, const char* name) {
  char what[128];
  int sv[2];
  snprintf(what, sizeof(what), "%s: socketpair", name);
  check(what, socketpair(AF_UNIX, type, 0, sv) == 0);

  // A pipe and a memfd.
  int pipefd[2];
  check("pipe", pipe(pipefd) == 0);
  int memfd = (int)syscall(SYS_memfd_create, "rights", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  check("memfd_create", memfd >= 0 && write(memfd, "sealed?", 7) == 7);
  check("seal the transferred file", fcntl(memfd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) == 0);
  int out[2] = {pipefd[1], memfd};
  snprintf(what, sizeof(what), "%s: sendmsg with two descriptors", name);
  check(what, send_fds(sv[0], "fds", 3, out, 2) == 3);
  char buf[64];
  int got[8];
  size_t count = 0;
  int flags = 0;
  ssize_t n = recv_fds(sv[1], buf, sizeof(buf), got, 2, &count, &flags);
  snprintf(what, sizeof(what), "%s: recvmsg gets the bytes and both descriptors", name);
  check(what, n == 3 && memcmp(buf, "fds", 3) == 0 && count == 2 && (flags & MSG_CTRUNC) == 0);
  if (count == 2) {
    check("they are new descriptors", got[0] != pipefd[1] && got[1] != memfd && got[0] >= 0 &&
                                          got[1] >= 0);
    check("the received pipe end writes to the same pipe",
          write(got[0], "pipe", 4) == 4 && read(pipefd[0], buf, 4) == 4 &&
              memcmp(buf, "pipe", 4) == 0);
    check("the received memfd is the same file",
          pread(got[1], buf, 7, 0) == 7 && memcmp(buf, "sealed?", 7) == 0);
    errno = 0;
    check("the received description obeys the original write seal",
          pwrite(got[1], "x", 1, 0) == -1 && errno == EPERM);
    close(got[0]);
    close(got[1]);
  }

  // A socket: one end of a SOCK_SEQPACKET pair keeps its datagram framing.
  int inner[2];
  check("inner SOCK_SEQPACKET pair", socketpair(AF_UNIX, SOCK_SEQPACKET, 0, inner) == 0);
  snprintf(what, sizeof(what), "%s: sendmsg with a socket", name);
  check(what, send_fds(sv[0], "s", 1, &inner[1], 1) == 1);
  close(inner[1]);
  n = recv_fds(sv[1], buf, sizeof(buf), got, 1, &count, &flags);
  check("recvmsg gets the socket", n == 1 && count == 1);
  if (count == 1) {
    check("the received socket is the same endpoint",
          send(inner[0], "datagram", 8, 0) == 8 && recv(got[0], buf, sizeof(buf), 0) == 8 &&
              memcmp(buf, "datagram", 8) == 0);
    int type_value = 0;
    socklen_t len = sizeof(type_value);
    check("and still a datagram socket", send(got[0], "back", 4, 0) == 4 &&
                                             recv(inner[0], buf, sizeof(buf), 0) == 4 &&
                                             memcmp(buf, "back", 4) == 0);
    (void)type_value;
    struct ucred peer = {0, 0, 0};
    len = sizeof(peer);
    check("and SO_PEERCRED is still the pair's creator",
          getsockopt(got[0], SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 &&
              len == sizeof(peer) && peer.pid == getpid() && peer.uid == getuid() &&
              peer.gid == getgid());
    close(got[0]);
  }
  close(inner[0]);

  // Room for one descriptor of two: MSG_CTRUNC, the other is closed.
  // A control buffer of CMSG_SPACE(sizeof(int)) (24 bytes) holds two: Linux
  // fits (msg_controllen - sizeof(cmsghdr)) / sizeof(int) descriptors.
  int extra = dup(pipefd[1]);
  int three[3] = {pipefd[1], extra, memfd};
  check("sendmsg with three descriptors", send_fds(sv[0], "t", 1, three, 3) == 1);
  n = recv_fds(sv[1], buf, sizeof(buf), got, 1, &count, &flags);
  snprintf(what, sizeof(what), "%s: room for two of three: two and MSG_CTRUNC", name);
  check(what, n == 1 && count == 2 && (flags & MSG_CTRUNC) != 0);
  for (size_t i = 0; i < count; ++i) close(got[i]);
  close(extra);

  // Descriptors that cannot travel, and an invalid one: nothing is sent.
  int ev = eventfd(0, EFD_CLOEXEC);
  errno = 0;
  snprintf(what, sizeof(what), "%s: an eventfd cannot travel (EINVAL)", name);
  check(what, send_fds(sv[0], "e", 1, &ev, 1) < 0 && errno == EINVAL);
  close(ev);
  int bad = 1000;
  errno = 0;
  snprintf(what, sizeof(what), "%s: a closed descriptor (EBADF)", name);
  check(what, send_fds(sv[0], "b", 1, &bad, 1) < 0 && errno == EBADF);
  int many[254];
  for (int i = 0; i < 254; ++i) many[i] = pipefd[1];
  errno = 0;
  snprintf(what, sizeof(what), "%s: more than SCM_MAX_FD (253) is EINVAL", name);
  check(what, send_fds(sv[0], "m", 1, many, 254) < 0 && errno == EINVAL);
  check("and nothing was sent", recv(sv[1], buf, sizeof(buf), MSG_DONTWAIT) < 0 && errno == EAGAIN);

  close(pipefd[0]);
  close(pipefd[1]);
  close(memfd);
  close(sv[0]);
  close(sv[1]);
}

// A datagram read without control data: its descriptors are discarded, as on
// Linux, and the next message's arrive with that message.
static void test_discard(void) {
  int sv[2];
  check("discard: SOCK_SEQPACKET pair", socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
  int pipefd[2];
  check("pipe", pipe(pipefd) == 0);
  check("first message with a descriptor", send_fds(sv[0], "1", 1, &pipefd[1], 1) == 1);
  check("second message with a descriptor", send_fds(sv[0], "2", 1, &pipefd[1], 1) == 1);
  char buf[8];
  check("recv without control data reads the first", recv(sv[1], buf, sizeof(buf), 0) == 1 &&
                                                          buf[0] == '1');
  int got[8];
  size_t count = 0;
  int flags = 0;
  check("recvmsg reads the second with its descriptor",
        recv_fds(sv[1], buf, sizeof(buf), got, 1, &count, &flags) == 1 && buf[0] == '2' &&
            count == 1);
  if (count == 1) close(got[0]);
  close(pipefd[0]);
  close(pipefd[1]);
  close(sv[0]);
  close(sv[1]);
}

// SOCK_STREAM: Linux attaches descriptors to the first byte sent with them. A
// read that stops before that byte gets none, even when they were sent before
// it began (Gecko's IPC closes a channel that has descriptors left over at a
// message boundary); the read that returns the byte gets them, together with
// bytes before it; a read without control data discards them; and all of this
// holds after the receiving end has moved to another descriptor.
static void test_stream_order(void) {
  int sv[2];
  check("stream order: SOCK_STREAM pair", stream_pair(SOCK_STREAM, sv) == 0);
  int pipefd[2];
  check("pipe", pipe(pipefd) == 0);
  char buf[16];
  int got[8];
  size_t count = 0;
  int flags = 0;

  check("ten bytes without descriptors", send(sv[0], "0123456789", 10, 0) == 10);
  check("then a byte with a descriptor", send_fds(sv[0], "X", 1, &pipefd[1], 1) == 1);
  ssize_t n = recv_fds_how(sv[1], buf, 10, got, 4, &count, &flags, MSG_WAITALL);
  check("a read of the ten bytes gets no descriptor",
        n == 10 && memcmp(buf, "0123456789", 10) == 0 && count == 0 &&
            (flags & MSG_CTRUNC) == 0);
  close_all(got, count);
  n = recv_fds(sv[1], buf, sizeof(buf), got, 4, &count, &flags);
  check("the read of the next byte gets it", n == 1 && buf[0] == 'X' && count == 1);
  close_all(got, count);

  check("two bytes, then a byte with a descriptor",
        send(sv[0], "pq", 2, 0) == 2 && send_fds(sv[0], "R", 1, &pipefd[1], 1) == 1);
  n = recv_fds_how(sv[1], buf, 3, got, 4, &count, &flags, MSG_WAITALL);
  check("one read of all three gets the descriptor",
        n == 3 && memcmp(buf, "pqR", 3) == 0 && count == 1);
  close_all(got, count);

  check("a byte with a descriptor", send_fds(sv[0], "Y", 1, &pipefd[1], 1) == 1);
  check("read() without control data reads it", read(sv[1], buf, 1) == 1 && buf[0] == 'Y');
  check("another byte with a descriptor", send_fds(sv[0], "Z", 1, &pipefd[1], 1) == 1);
  n = recv_fds(sv[1], buf, sizeof(buf), got, 4, &count, &flags);
  check("recvmsg gets that byte's descriptor only (the first was discarded)",
        n == 1 && buf[0] == 'Z' && count == 1);
  close_all(got, count);

  // The receiving end moves (SCM_RIGHTS over another pair) between reads.
  check("two bytes before the move", send(sv[0], "ab", 2, 0) == 2);
  check("one read before the move", recv(sv[1], buf, 1, MSG_WAITALL) == 1 && buf[0] == 'a');
  int carrier[2];
  check("a carrier pair", socketpair(AF_UNIX, SOCK_STREAM, 0, carrier) == 0);
  check("the receiving end travels", send_fds(carrier[0], "c", 1, &sv[1], 1) == 1);
  n = recv_fds(carrier[1], buf, sizeof(buf), got, 1, &count, &flags);
  check("and arrives as a new descriptor", n == 1 && count == 1);
  int moved = count == 1 ? got[0] : -1;
  close(sv[1]);
  check("a byte with a descriptor after the move", send_fds(sv[0], "W", 1, &pipefd[1], 1) == 1);
  n = recv_fds_how(moved, buf, 1, got, 4, &count, &flags, MSG_WAITALL);
  check("the moved end reads the byte before it without a descriptor",
        n == 1 && buf[0] == 'b' && count == 0);
  close_all(got, count);
  n = recv_fds(moved, buf, sizeof(buf), got, 4, &count, &flags);
  check("and the byte sent with it with the descriptor", n == 1 && buf[0] == 'W' && count == 1);
  close_all(got, count);

  close(moved);
  close(carrier[0]);
  close(carrier[1]);
  close(pipefd[0]);
  close(pipefd[1]);
  close(sv[0]);
}

// SOCK_STREAM boundaries (N43): Linux keeps the bytes of a sendmsg that carried
// descriptors as one chunk, and a read ends after such a chunk
// (unix_stream_read_generic): it returns neither bytes sent after it nor a
// second chunk's descriptors, also with MSG_WAITALL; bytes sent before it
// without descriptors join it.
static void test_stream_boundaries(void) {
  int sv[2], pipefd[2];
  check("boundaries: SOCK_STREAM pair", stream_pair(SOCK_STREAM, sv) == 0);
  check("boundaries: pipe", pipe(pipefd) == 0);
  char buf[32];
  int got[8];
  size_t count = 0;
  int flags = 0;

  check("a byte with a descriptor, then two bytes without",
        send_fds(sv[0], "A", 1, &pipefd[1], 1) == 1 && send(sv[0], "BC", 2, 0) == 2);
  ssize_t n = recv_fds(sv[1], buf, sizeof(buf), got, 4, &count, &flags);
  check("the read ends after the byte that carried the descriptor",
        n == 1 && buf[0] == 'A' && count == 1);
  close_all(got, count);
  n = recv_fds(sv[1], buf, sizeof(buf), got, 4, &count, &flags);
  check("the next read gets the bytes after it, without descriptors",
        n == 2 && memcmp(buf, "BC", 2) == 0 && count == 0);
  close_all(got, count);

  check("two messages with a descriptor each",
        send_fds(sv[0], "DE", 2, &pipefd[1], 1) == 2 && send_fds(sv[0], "FG", 2, &pipefd[0], 1) == 2);
  n = recv_fds(sv[1], buf, sizeof(buf), got, 4, &count, &flags);
  check("one read gets the first message and only its descriptor",
        n == 2 && memcmp(buf, "DE", 2) == 0 && count == 1 && (flags & MSG_CTRUNC) == 0);
  close_all(got, count);
  n = recv_fds(sv[1], buf, sizeof(buf), got, 4, &count, &flags);
  check("the next read gets the second message and its descriptor",
        n == 2 && memcmp(buf, "FG", 2) == 0 && count == 1);
  close_all(got, count);

  check("two plain bytes, a byte with a descriptor, a plain byte",
        send(sv[0], "hi", 2, 0) == 2 && send_fds(sv[0], "J", 1, &pipefd[1], 1) == 1 &&
            send(sv[0], "k", 1, 0) == 1);
  n = recv_fds_how(sv[1], buf, 8, got, 4, &count, &flags, MSG_WAITALL);
  check("MSG_WAITALL stops after the chunk with the descriptor",
        n == 3 && memcmp(buf, "hiJ", 3) == 0 && count == 1);
  close_all(got, count);
  n = recv_fds(sv[1], buf, sizeof(buf), got, 4, &count, &flags);
  check("and the plain byte after it is read next", n == 1 && buf[0] == 'k' && count == 0);

  check("a byte with a descriptor, then a plain byte",
        send_fds(sv[0], "L", 1, &pipefd[1], 1) == 1 && send(sv[0], "m", 1, 0) == 1);
  n = recv(sv[1], buf, sizeof(buf), 0);
  check("recv() without control data also ends after that chunk", n == 1 && buf[0] == 'L');
  n = recv(sv[1], buf, sizeof(buf), 0);
  check("and reads the plain byte next", n == 1 && buf[0] == 'm');

  close(pipefd[0]);
  close(pipefd[1]);
  close(sv[0]);
  close(sv[1]);
}

// The sole writer of a nonblocking pipe in flight: reading the pipe is EAGAIN
// while something holds the writer, end of file once nothing does. The
// writer is released before close() returns: no wait.
static int pipe_read_result(int reader) {
  char byte;
  errno = 0;
  const ssize_t n = read(reader, &byte, 1);
  if (n == 0) return 0;
  return n < 0 && errno == EAGAIN ? -1 : -2;
}

// Receiver close (N43, #639): descriptors queued for a socket nobody can read
// any more are released when the last reference to the receiving end closes,
// as Linux purges the queue in unix_release_sock: a pipe whose only writer
// waits there reaches end of file. An alias (dup) keeps them queued.
static void test_receiver_close(int type, const char* name) {
  char what[128];
  int sv[2], pipefd[2];
  snprintf(what, sizeof(what), "receiver close %s: socketpair and pipe", name);
  check(what, stream_pair(type, sv) == 0 && pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) == 0);
  const int alias = dup(sv[1]);
  snprintf(what, sizeof(what), "receiver close %s: queue the pipe's sole writer", name);
  check(what, alias >= 0 && send_fds(sv[0], "q", 1, &pipefd[1], 1) == 1);
  close(pipefd[1]);
  close(sv[1]);
  snprintf(what, sizeof(what), "receiver close %s: an alias of the receiver keeps it queued", name);
  check(what, pipe_read_result(pipefd[0]) == -1);
  close(alias);
  snprintf(what, sizeof(what), "receiver close %s: the last receiver close releases it (EOF)", name);
  check(what, pipe_read_result(pipefd[0]) == 0);
  if (type == SOCK_STREAM) {
    errno = 0;
    int other[2];
    check("receiver close: pipe for a late descriptor", pipe(other) == 0);
    const ssize_t late = sendmsg_nosignal_fd(sv[0], other[1]);
    check("receiver close: descriptors for a closed stream receiver are EPIPE",
          late < 0 && errno == EPIPE);
    close(other[0]);
    close(other[1]);
  }
  close(sv[0]);
  close(pipefd[0]);
}

// The receiving end itself in flight on a carrier: it keeps its queue while in
// transit, and when the carrier's receiver closes with it unread, it is
// released in turn, with what waits for it.
static void test_receiver_in_flight(int type, const char* name) {
  char what[128];
  int sv[2], carrier[2], pipefd[2];
  snprintf(what, sizeof(what), "in flight %s: pairs and pipe", name);
  check(what, stream_pair(type, sv) == 0 &&
                  socketpair(AF_UNIX, SOCK_STREAM, 0, carrier) == 0 &&
                  pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) == 0);
  snprintf(what, sizeof(what), "in flight %s: queue the writer, then send the receiver", name);
  check(what, send_fds(sv[0], "q", 1, &pipefd[1], 1) == 1 &&
                  send_fds(carrier[0], "r", 1, &sv[1], 1) == 1);
  close(pipefd[1]);
  close(sv[1]);
  snprintf(what, sizeof(what), "in flight %s: the receiver in transit keeps it queued", name);
  check(what, pipe_read_result(pipefd[0]) == -1);
  close(carrier[1]);
  snprintf(what, sizeof(what), "in flight %s: the carrier's close releases the receiver and it", name);
  check(what, pipe_read_result(pipefd[0]) == 0);
  close(carrier[0]);
  close(sv[0]);
  close(pipefd[0]);
}

// Per-sender quota (N43): Linux refuses SCM_RIGHTS with ETOOMANYREFS once the
// sender has more than RLIMIT_NOFILE descriptors in flight (too_many_unix_fds);
// a received (or discarded) message makes room again.
static void test_quota(void) {
  int sv[2], pipefd[2];
  check("quota: SOCK_DGRAM pair and pipe",
        socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0 && pipe(pipefd) == 0);
  struct rlimit saved;
  check("quota: getrlimit", getrlimit(RLIMIT_NOFILE, &saved) == 0);
  const rlim_t limit = 48;
  struct rlimit low = {limit, saved.rlim_max};
  check("quota: lower RLIMIT_NOFILE", setrlimit(RLIMIT_NOFILE, &low) == 0);
  size_t sent = 0;
  int error = 0;
  for (size_t i = 0; i < limit + 4; ++i) {
    errno = 0;
    if (send_fds(sv[0], "q", 1, &pipefd[1], 1) != 1) {
      error = errno;
      break;
    }
    ++sent;
  }
  check("quota: a sender may have RLIMIT_NOFILE descriptors in flight", sent == limit + 1);
  check("quota: then sendmsg fails with ETOOMANYREFS", error == ETOOMANYREFS);
  char buf[4];
  check("quota: a read without control data discards one message",
        recv(sv[1], buf, sizeof(buf), 0) == 1);
  check("quota: which makes room for another", send_fds(sv[0], "q", 1, &pipefd[1], 1) == 1);
  setrlimit(RLIMIT_NOFILE, &saved);
  size_t drained = 0;
  while (recv(sv[1], buf, sizeof(buf), MSG_DONTWAIT) == 1) ++drained;
  check("quota: every message arrives once", drained == limit + 1);
  close(pipefd[0]);
  close(pipefd[1]);
  close(sv[0]);
  close(sv[1]);
}

static double now_seconds(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

// SO_LINGER on AF_UNIX pair ends (N43): recorded and reported, as Linux does,
// and it neither resets nor stalls the connection while descriptors pass
// (each pass makes the broker open and close a handle of the end).
static void test_linger(int linger_seconds) {
  char what[128];
  int sv[2], pipefd[2];
  check("linger: SOCK_STREAM pair and pipe", stream_pair(SOCK_STREAM, sv) == 0 && pipe(pipefd) == 0);
  struct linger set = {1, linger_seconds}, got = {0, 0};
  socklen_t len = sizeof(got);
  snprintf(what, sizeof(what), "linger {1,%d}: set on both ends and reported", linger_seconds);
  check(what, setsockopt(sv[0], SOL_SOCKET, SO_LINGER, &set, sizeof(set)) == 0 &&
                  setsockopt(sv[1], SOL_SOCKET, SO_LINGER, &set, sizeof(set)) == 0 &&
                  getsockopt(sv[0], SOL_SOCKET, SO_LINGER, &got, &len) == 0 && got.l_onoff == 1 &&
                  got.l_linger == linger_seconds);
  // Bytes stay unread in both directions while descriptors pass.
  check("linger: unread bytes both ways", send(sv[0], "u", 1, 0) == 1 && send(sv[1], "v", 1, 0) == 1);
  const double start = now_seconds();
  int ok = 1;
  char buf[8];
  int fds[4];
  size_t count = 0;
  int flags = 0;
  for (int i = 0; i < 4 && ok; ++i) {
    ok = send_fds(sv[0], "d", 1, &pipefd[1], 1) == 1 &&
         recv_fds(sv[1], buf, sizeof(buf), fds, 4, &count, &flags) >= 1 && count == 1;
    close_all(fds, count);
  }
  snprintf(what, sizeof(what), "linger {1,%d}: descriptors pass", linger_seconds);
  check(what, ok);
  snprintf(what, sizeof(what), "linger {1,%d}: without a stall", linger_seconds);
  check(what, now_seconds() - start < 1.0);
  errno = 0;
  snprintf(what, sizeof(what), "linger {1,%d}: the connection is intact both ways", linger_seconds);
  check(what, send(sv[0], "x", 1, MSG_NOSIGNAL) == 1 && recv(sv[1], buf, 1, 0) == 1 && buf[0] == 'x' &&
                  recv(sv[0], buf, 1, 0) == 1 && buf[0] == 'v');
  close(pipefd[0]);
  close(pipefd[1]);
  close(sv[0]);
  close(sv[1]);
}

// A chain of receiving ends in flight, each waiting in the previous one's
// queue: closing the first releases them all, without deepening the stack
// per link (N43), and the pipe writer at the end of the chain with them.
static void test_release_chain(void) {
  enum { kLinks = 48 };
  int pairs[kLinks][2], pipefd[2];
  int made = pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) == 0;
  int n = 0;
  for (; made && n < kLinks; ++n) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pairs[n]) != 0) made = 0;
  }
  check("chain: pairs and pipe", made);
  if (!made) return;
  int queued = send_fds(pairs[kLinks - 1][0], "w", 1, &pipefd[1], 1) == 1;
  close(pipefd[1]);
  for (int i = kLinks - 1; i > 0 && queued; --i) {
    queued = send_fds(pairs[i - 1][0], "r", 1, &pairs[i][1], 1) == 1;
    close(pairs[i][1]);
  }
  check("chain: each receiving end waits in the previous one's queue", queued);
  check("chain: the writer is held meanwhile", pipe_read_result(pipefd[0]) == -1);
  close(pairs[0][1]);
  check("chain: closing the first receiver releases the whole chain", pipe_read_result(pipefd[0]) == 0);
  for (int i = 0; i < kLinks; ++i) close(pairs[i][0]);
  close(pipefd[0]);
}

// A peek installs fresh descriptors but the next read still owns the message.
static void test_peek_rights(int type, const char* name) {
  int sv[2], pipefd[2];
  const int paired = socketpair(AF_UNIX, type, 0, sv) == 0;
  check(name, paired);
  if (!paired) return;
  const int piped = pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) == 0;
  check("peek: nonblocking pipe", piped);
  if (!piped) { close(sv[0]); close(sv[1]); return; }
  const int sent = send_fds(sv[0], "f", 1, &pipefd[1], 1) == 1;
  check("peek: send one descriptor", sent);
  close(pipefd[1]);
  if (sent) {
    char byte;
    int got[8], first = -1, second = -1;
    size_t count = 0;
    int flags = 0;
    check("peek: no control buffer sets MSG_CTRUNC without consuming",
          recv_fds_how(sv[1], &byte, 1, got, 0, &count, &flags, MSG_PEEK | MSG_DONTWAIT) == 1 &&
          byte == 'f' && count == 0 && (flags & MSG_CTRUNC) != 0);
    check("peek: installs the first descriptor with CLOEXEC",
          recv_fds_how(sv[1], &byte, 1, got, 1, &count, &flags,
                       MSG_PEEK | MSG_DONTWAIT | MSG_CMSG_CLOEXEC) == 1 &&
          byte == 'f' && count == 1 && (flags & MSG_CTRUNC) == 0 && fcntl(got[0], F_GETFD) == FD_CLOEXEC);
    if (count == 1) first = got[0];
    check("peek: installs a separate descriptor without CLOEXEC",
          recv_fds_how(sv[1], &byte, 1, got, 1, &count, &flags, MSG_PEEK | MSG_DONTWAIT) == 1 &&
          byte == 'f' && count == 1 && got[0] != first && (flags & MSG_CTRUNC) == 0 &&
          fcntl(got[0], F_GETFD) == 0);
    if (count == 1) second = got[0];
    check("receive after peeking: same bytes and a fresh descriptor",
          recv_fds_how(sv[1], &byte, 1, got, 1, &count, &flags, MSG_DONTWAIT) == 1 &&
          byte == 'f' && count == 1 && got[0] != first && got[0] != second && (flags & MSG_CTRUNC) == 0);
    if (count == 1) close(got[0]);
    check("peek copies own the same pipe after the initial message is consumed",
          first >= 0 && second >= 0 && write(first, "1", 1) == 1 && write(second, "2", 1) == 1 &&
          read(pipefd[0], &byte, 1) == 1 && byte == '1' && read(pipefd[0], &byte, 1) == 1 && byte == '2');
    if (first >= 0) close(first);
    if (second >= 0) close(second);
    check("closing all received copies releases the pipe writer", read(pipefd[0], &byte, 1) == 0);
    check("receive consumes the message exactly once", recv(sv[1], &byte, 1, MSG_DONTWAIT) == -1 &&
          (errno == EAGAIN || errno == EWOULDBLOCK));
  }
  close(pipefd[0]);
  close(sv[0]);
  close(sv[1]);
}

// Linux read shutdown prevents future peer writes but retains already queued
// payload and SCM_RIGHTS. Windows SD_RECEIVE cannot discard those records.
static void test_shutdown_retains_rights(int type, const char* name) {
  int sv[2] = {-1, -1}, pipefd[2] = {-1, -1};
  int received = -1;
  const int made = stream_pair(type, sv) == 0 && pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) == 0;
  check(name, made);
  if (!made) goto done;
  const int sent = send_fds(sv[0], "q", 1, &pipefd[1], 1) == 1;
  check("read shutdown: queues actual payload and a pipe writer", sent);
  close(pipefd[1]);
  pipefd[1] = -1;
  if (!sent) goto done;
  struct pollfd ready = {sv[1], POLLIN, 0};
  check("read shutdown: the original message is readable", poll(&ready, 1, 1000) == 1 && (ready.revents & POLLIN));
  check("read shutdown: succeeds while a message is queued", shutdown(sv[1], SHUT_RD) == 0);
  check("read shutdown: retains the queued descriptor", pipe_read_result(pipefd[0]) == -1);
  errno = 0;
  check("read shutdown: rejects future peer writes with EPIPE", send(sv[0], "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
  char byte = 0;
  int got[8];
  size_t count = 0;
  int flags = 0;
  const int read_message = recv_fds_how(sv[1], &byte, 1, got, 1, &count, &flags, MSG_DONTWAIT) == 1 &&
                           byte == 'q' && count == 1 && (flags & MSG_CTRUNC) == 0;
  check("read shutdown: receives the original bytes and right", read_message);
  if (!read_message) { close_all(got, count); goto done; }
  received = got[0];
  check("read shutdown: the retained descriptor still operates", write(received, "p", 1) == 1 &&
        read(pipefd[0], &byte, 1) == 1 && byte == 'p');
  close(received);
  received = -1;
  check("read shutdown: received close releases its final owner", read(pipefd[0], &byte, 1) == 0);
  errno = 0;
  const ssize_t empty = recv(sv[1], &byte, 1, MSG_DONTWAIT);
  check("read shutdown: empty nonblocking result follows the socket type",
        type == SOCK_DGRAM ? empty == -1 && (errno == EAGAIN || errno == EWOULDBLOCK) : empty == 0);
done:
  if (received >= 0) close(received);
  for (size_t i = 0; i < 2; ++i) {
    if (sv[i] >= 0) close(sv[i]);
    if (pipefd[i] >= 0) close(pipefd[i]);
  }
}

static int linger_is(int fd, int on, int seconds) {
  struct linger value = {0, 0};
  socklen_t size = sizeof(value);
  return getsockopt(fd, SOL_SOCKET, SO_LINGER, &value, &size) == 0 && size == sizeof(value) &&
         value.l_onoff == on && value.l_linger == seconds;
}

// The socket itself travels, including through MSG_PEEK. A queued snapshot of
// SO_LINGER is insufficient: every later setter belongs to that same socket.
// Discarding the original message must not retire the endpoint while either
// installed peek copy remains. The sole pipe writer witnesses actual release.
static void test_linger_in_flight(int carrier_type, const char* name) {
  int sv[2] = {-1, -1}, carrier[2] = {-1, -1}, pipefd[2] = {-1, -1};
  int first = -1, second = -1;
  const int made = stream_pair(SOCK_STREAM, sv) == 0 &&
                   socketpair(AF_UNIX, carrier_type, 0, carrier) == 0 &&
                   pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) == 0;
  check(name, made);
  if (!made) goto done;
  struct linger value = {1, 3};
  const int queued = setsockopt(sv[1], SOL_SOCKET, SO_LINGER, &value, sizeof(value)) == 0 &&
                     send_fds(sv[0], "w", 1, &pipefd[1], 1) == 1 &&
                     send_fds(carrier[0], "s", 1, &sv[1], 1) == 1;
  check("linger in flight: queues a writer and then its receiving socket", queued);
  close(pipefd[1]);
  pipefd[1] = -1;
  if (!queued) goto done;
  value.l_linger = 7;
  check("linger in flight: a setter after send changes the same socket",
        setsockopt(sv[1], SOL_SOCKET, SO_LINGER, &value, sizeof(value)) == 0);
  char byte = 0;
  int got[8];
  size_t count = 0;
  int flags = 0;
  const int peeked_first = recv_fds_how(carrier[1], &byte, 1, got, 1, &count, &flags,
                                       MSG_PEEK | MSG_DONTWAIT | MSG_CMSG_CLOEXEC) == 1 &&
                            byte == 's' && count == 1 && (flags & MSG_CTRUNC) == 0;
  check("linger in flight: first peek installs a real socket alias", peeked_first);
  if (!peeked_first) { close_all(got, count); goto done; }
  first = got[0];
  check("linger in flight: first peek sees the later setter, not a send-time value",
        linger_is(first, 1, 7) && fcntl(first, F_GETFD) == FD_CLOEXEC);
  value.l_linger = 11;
  check("linger in flight: a setter on the received alias reaches the original",
        setsockopt(first, SOL_SOCKET, SO_LINGER, &value, sizeof(value)) == 0 && linger_is(sv[1], 1, 11));
  const int peeked_second = recv_fds_how(carrier[1], &byte, 1, got, 1, &count, &flags,
                                        MSG_PEEK | MSG_DONTWAIT) == 1 &&
                             byte == 's' && count == 1 && (flags & MSG_CTRUNC) == 0;
  check("linger in flight: second peek installs a separate socket alias", peeked_second);
  if (!peeked_second) { close_all(got, count); goto done; }
  second = got[0];
  check("linger in flight: the second peek also sees the current option",
        second != first && linger_is(second, 1, 11));
  value.l_onoff = 0;
  value.l_linger = 17;
  check("linger in flight: disabling retains the prior duration for all aliases",
        setsockopt(first, SOL_SOCKET, SO_LINGER, &value, sizeof(value)) == 0 &&
            linger_is(second, 0, 11) && linger_is(sv[1], 0, 11));
  value.l_onoff = 1;
  value.l_linger = INT_MAX;
  check("linger in flight: INT_MAX survives transfer and subsequent setters exactly",
        setsockopt(second, SOL_SOCKET, SO_LINGER, &value, sizeof(value)) == 0 &&
            linger_is(first, 1, INT_MAX) && linger_is(sv[1], 1, INT_MAX));
  value.l_linger = 0;
  check("linger in flight: later linger-zero changes are shared",
        setsockopt(first, SOL_SOCKET, SO_LINGER, &value, sizeof(value)) == 0 && linger_is(second, 1, 0));
  check("linger in flight: closes the original receiving descriptor", close(sv[1]) == 0);
  sv[1] = -1;
  check("linger in flight: the writer remains queued through aliases and transit",
        pipe_read_result(pipefd[0]) == -1);
  check("linger in flight: ordinary receive discards the queued socket reference",
        recv(carrier[1], &byte, 1, MSG_DONTWAIT) == 1 && byte == 's');
  check("linger in flight: discarding the message leaves both peek aliases live",
        pipe_read_result(pipefd[0]) == -1 && linger_is(first, 1, 0) && linger_is(second, 1, 0));
  check("linger in flight: closes the first peek alias", close(first) == 0);
  first = -1;
  check("linger in flight: the remaining peek alias still holds the queue",
        pipe_read_result(pipefd[0]) == -1);
  check("linger in flight: closes the last peek alias", close(second) == 0);
  second = -1;
  check("linger in flight: the completed last close releases the writer immediately",
        pipe_read_result(pipefd[0]) == 0);
  errno = 0;
  check("linger in flight: later descriptors for the retired receiver fail with EPIPE",
        sendmsg_nosignal_fd(sv[0], pipefd[0]) < 0 && errno == EPIPE);
done:
  if (first >= 0) close(first);
  if (second >= 0) close(second);
  for (size_t i = 0; i < 2; ++i) {
    if (carrier[i] >= 0) close(carrier[i]);
    if (sv[i] >= 0) close(sv[i]);
    if (pipefd[i] >= 0) close(pipefd[i]);
  }
}

// Gesher guarantees bounded resource retirement for unreachable cyclic
// SCM_RIGHTS ownership. The five-second bound exercises its automatic
// collector; it is not a Linux GC scheduling ABI. These observations touch
// only the ordinary pipe: no socket operation, broker hello or quota request
// can accidentally trigger cleanup. A failed observation is final.
static int pipe_stays_held(int reader) {
  const double deadline = now_seconds() + 1.5;
  const struct timespec tick = {0, 20000000};
  do {
    if (pipe_read_result(reader) != -1) return 0;
    nanosleep(&tick, NULL);
  } while (now_seconds() < deadline);
  return pipe_read_result(reader) == -1;
}

static int pipe_eventually_released(int reader) {
  const double deadline = now_seconds() + 5.0;
  const struct timespec tick = {0, 20000000};
  do {
    const int result = pipe_read_result(reader);
    if (result == 0) return 1;
    if (result != -1) return 0;
    nanosleep(&tick, NULL);
  } while (now_seconds() < deadline);
  return pipe_read_result(reader) == 0;
}

// The receiving socket is queued in its own receive queue together with an
// unrelated writer. A live alias is a root; the still-open sending peer is
// not a way to read that queue and cannot keep this cycle alive by itself.
static void test_self_cycle(void) {
  int sv[2] = {-1, -1}, pipefd[2] = {-1, -1};
  int alias = -1;
  const int made = stream_pair(SOCK_STREAM, sv) == 0 && pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) == 0;
  check("self cycle: stream endpoints and ordinary nonblocking pipe", made);
  if (!made) goto done;
  alias = dup(sv[1]);
  int payload[2] = {sv[1], pipefd[1]};
  const int queued = alias >= 0 && send_fds(sv[0], "s", 1, payload, 2) == 1;
  check("self cycle: receiver and sole writer wait in that receiver's queue", queued);
  close(pipefd[1]);
  pipefd[1] = -1;
  if (!queued) goto done;
  check("self cycle: closes the original receiver descriptor", close(sv[1]) == 0);
  sv[1] = -1;
  check("self cycle: an external alias preserves the queue through background collection",
        pipe_stays_held(pipefd[0]));
  check("self cycle: closes the last external receiver alias", close(alias) == 0);
  alias = -1;
  check("self cycle: unreachable queued ownership releases the writer automatically",
        pipe_eventually_released(pipefd[0]));
  errno = 0;
  check("self cycle: the retained sending peer gets EPIPE for later descriptors",
        sendmsg_nosignal_fd(sv[0], pipefd[0]) < 0 && errno == EPIPE);
done:
  if (alias >= 0) close(alias);
  for (size_t i = 0; i < 2; ++i) {
    if (sv[i] >= 0) close(sv[i]);
    if (pipefd[i] >= 0) close(pipefd[i]);
  }
}

// Each receiver waits in the other's queue. Reachability from an external
// alias must traverse both queues; once it closes, neither sending peer is
// a root for them and their ordinary pipe writer becomes unreachable too.
static void test_two_node_cycle(void) {
  int first[2] = {-1, -1}, second[2] = {-1, -1}, pipefd[2] = {-1, -1};
  int alias = -1;
  const int made = stream_pair(SOCK_STREAM, first) == 0 && stream_pair(SOCK_STREAM, second) == 0 &&
                   pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) == 0;
  check("two-node cycle: two stream connections and an ordinary pipe", made);
  if (!made) goto done;
  alias = dup(first[1]);
  int payload[2] = {first[1], pipefd[1]};
  const int queued = alias >= 0 && send_fds(first[0], "b", 1, &second[1], 1) == 1 &&
                     send_fds(second[0], "a", 1, payload, 2) == 1;
  check("two-node cycle: receivers own each other through queued SCM_RIGHTS", queued);
  close(pipefd[1]);
  pipefd[1] = -1;
  if (!queued) goto done;
  const int first_closed = close(first[1]) == 0;
  first[1] = -1;
  const int second_closed = close(second[1]) == 0;
  second[1] = -1;
  check("two-node cycle: closes both original receiving descriptors", first_closed && second_closed);
  check("two-node cycle: one external alias keeps both queues and the writer reachable",
        pipe_stays_held(pipefd[0]));
  check("two-node cycle: closes the last external receiver alias", close(alias) == 0);
  alias = -1;
  check("two-node cycle: the now-unreachable graph releases the writer automatically",
        pipe_eventually_released(pipefd[0]));
  errno = 0;
  check("two-node cycle: the first retained sending peer gets EPIPE",
        sendmsg_nosignal_fd(first[0], pipefd[0]) < 0 && errno == EPIPE);
  errno = 0;
  check("two-node cycle: the second retained sending peer gets EPIPE",
        sendmsg_nosignal_fd(second[0], pipefd[0]) < 0 && errno == EPIPE);
done:
  if (alias >= 0) close(alias);
  for (size_t i = 0; i < 2; ++i) {
    if (first[i] >= 0) close(first[i]);
    if (second[i] >= 0) close(second[i]);
    if (pipefd[i] >= 0) close(pipefd[i]);
  }
}

// Named connections (N43): the client's hidden name is no name (getsockname of
// the client, getpeername and accept's address of the accepted end report an
// unnamed AF_UNIX address, as Linux does for a client that bound none);
// descriptors travel both ways; a client that bound a name of its own keeps
// it, and its connection still refuses SCM_RIGHTS (EOPNOTSUPP).
static void test_named_connection(void) {
  struct sockaddr_un address, name;
  int server = -1, self = -1, accepted = -1, pipefd[2] = {-1, -1};
  char own[64] = {0};
  memset(&address, 0, sizeof(address));
  address.sun_family = AF_UNIX;
  snprintf(address.sun_path, sizeof(address.sun_path), "gesher-named-%d.sock", (int)getpid());
  unlink(address.sun_path);
  int listener = socket(AF_UNIX, SOCK_STREAM, 0);
  int client = socket(AF_UNIX, SOCK_STREAM, 0);
  const int listening = listener >= 0 && client >= 0 &&
      bind(listener, (struct sockaddr*)&address, sizeof(address)) == 0 && listen(listener, 4) == 0;
  check("named: listener and client", listening);
  if (!listening) goto done;
  const int connected = connect(client, (struct sockaddr*)&address, sizeof(address)) == 0;
  check("named: connect", connected);
  if (!connected) goto done;
  memset(&name, 0x55, sizeof(name));
  socklen_t len = sizeof(name);
  server = accept(listener, (struct sockaddr*)&name, &len);
  check("named: accept reports an unnamed peer",
        server >= 0 && len == sizeof(sa_family_t) && name.sun_family == AF_UNIX);
  if (server < 0) goto done;
  len = sizeof(name);
  check("named: the client is unnamed (getsockname)",
        getsockname(client, (struct sockaddr*)&name, &len) == 0 && len == sizeof(sa_family_t) &&
            name.sun_family == AF_UNIX);
  len = sizeof(name);
  check("named: so is the accepted end's peer (getpeername)",
        getpeername(server, (struct sockaddr*)&name, &len) == 0 && len == sizeof(sa_family_t));
  len = sizeof(name);
  memset(&name, 0, sizeof(name));
  check("named: the client's peer is the listener's path",
        getpeername(client, (struct sockaddr*)&name, &len) == 0 && len > sizeof(sa_family_t) &&
            strcmp(name.sun_path, address.sun_path) == 0);
  // An unbound sender contributes no source address to a received message
  // (Linux unix_copy_addr); its hidden Windows name must not become one.
  struct sockaddr_un unchanged;
  memset(&name, 0x55, sizeof(name));
  memcpy(&unchanged, &name, sizeof(name));
  len = sizeof(name);
  char byte = 0;
  check("named: recvfrom has no source address and leaves its buffer untouched",
        send(client, "a", 1, 0) == 1 &&
            recvfrom(server, &byte, 1, 0, (struct sockaddr*)&name, &len) == 1 && byte == 'a' && len == 0 &&
            memcmp(&name, &unchanged, sizeof(name)) == 0);
  memset(&name, 0, sizeof(name));
  len = sizeof(name);
  check("named: recvfrom at the client reports the listener's source path",
        send(server, "b", 1, 0) == 1 &&
            recvfrom(client, &byte, 1, 0, (struct sockaddr*)&name, &len) == 1 && byte == 'b' &&
            len > sizeof(sa_family_t) && name.sun_family == AF_UNIX &&
            strcmp(name.sun_path, address.sun_path) == 0);
  const int piped = pipe(pipefd) == 0;
  check("named: pipe", piped);
  if (!piped) goto done;
  char buf[8];
  int got[4];
  size_t count = 0;
  int flags = 0;
  const int sent_client = send_fds(client, "c", 1, &pipefd[1], 1) == 1;
  check("named: client to server, a byte with a descriptor", sent_client);
  if (!sent_client) goto done;
  ssize_t n = recv_fds(server, buf, sizeof(buf), got, 4, &count, &flags);
  check("named: the server gets the byte and the descriptor", n == 1 && buf[0] == 'c' && count == 1);
  check("named: the received writer writes to the same pipe",
        count == 1 && write(got[0], "1", 1) == 1 && read(pipefd[0], buf, 1) == 1 && buf[0] == '1');
  close_all(got, count);
  const int sent_server = send_fds(server, "s", 1, &pipefd[1], 1) == 1;
  check("named: server to client, a byte with a descriptor", sent_server);
  if (!sent_server) goto done;
  n = recv_fds(client, buf, sizeof(buf), got, 4, &count, &flags);
  check("named: the client gets the byte and the descriptor", n == 1 && buf[0] == 's' && count == 1);
  close_all(got, count);
  memset(&name, 0x55, sizeof(name));
  memcpy(&unchanged, &name, sizeof(name));
  len = sizeof(name);
  check("named: recvfrom at EOF has no source address and leaves its buffer untouched",
        shutdown(server, SHUT_WR) == 0 &&
            recvfrom(client, &byte, 1, 0, (struct sockaddr*)&name, &len) == 0 && len == 0 &&
            memcmp(&name, &unchanged, sizeof(name)) == 0);
  close(server);
  close(client);
  server = client = -1;

  // A client bound to a name of its own: that name is its, and the
  // connection carries no descriptors.
  snprintf(own, sizeof(own), "gesher-named-own-%d.sock", (int)getpid());
  struct sockaddr_un bound;
  memset(&bound, 0, sizeof(bound));
  bound.sun_family = AF_UNIX;
  strcpy(bound.sun_path, own);
  unlink(own);
  self = socket(AF_UNIX, SOCK_STREAM, 0);
  const int bound_connected = self >= 0 && bind(self, (struct sockaddr*)&bound, sizeof(bound)) == 0 &&
      connect(self, (struct sockaddr*)&address, sizeof(address)) == 0;
  check("named: a client bound to its own name connects", bound_connected);
  if (!bound_connected) goto done;
  accepted = accept(listener, NULL, NULL);
  len = sizeof(name);
  memset(&name, 0, sizeof(name));
  check("named: its accepted end's peer is that name",
        accepted >= 0 && getpeername(accepted, (struct sockaddr*)&name, &len) == 0 &&
            strcmp(name.sun_path, own) == 0);
  if (accepted < 0) goto done;
  errno = 0;
  check("named: SCM_RIGHTS on its connection is EOPNOTSUPP",
        send_fds(self, "o", 1, &pipefd[1], 1) < 0 && errno == EOPNOTSUPP);
done:
  if (accepted >= 0) close(accepted);
  if (self >= 0) close(self);
  if (own[0]) unlink(own);
  if (pipefd[0] >= 0) close(pipefd[0]);
  if (pipefd[1] >= 0) close(pipefd[1]);
  if (server >= 0) close(server);
  if (client >= 0) close(client);
  if (listener >= 0) close(listener);
  unlink(address.sun_path);
}

int gesher_selftest(void) {
  printf("unix_rights: SCM_RIGHTS through the descriptor broker\n");
  const char* device = getenv("GESHER_BINDER");
  if (device == NULL || device[0] == '\0') {
    // No broker: SCM_RIGHTS fails explicitly, and nothing is sent.
    int sv[2], pipefd[2];
    char buf[8];
    check("no broker: socketpair and pipe",
          socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && pipe(pipefd) == 0);
    errno = 0;
    check("no broker: SCM_RIGHTS fails with EOPNOTSUPP",
          send_fds(sv[0], "x", 1, &pipefd[1], 1) < 0 && errno == EOPNOTSUPP);
    check("no broker: nothing was sent",
          recv(sv[1], buf, sizeof(buf), MSG_DONTWAIT) < 0 && errno == EAGAIN);
    int named[2];
    check("no broker: a named connection", named_pair(named) == 0);
    errno = 0;
    check("no broker: SCM_RIGHTS on it fails with EOPNOTSUPP",
          send_fds(named[0], "x", 1, &pipefd[1], 1) < 0 && errno == EOPNOTSUPP);
    check("no broker: bytes still pass on it",
          send(named[0], "y", 1, 0) == 1 && recv(named[1], buf, sizeof(buf), 0) == 1 && buf[0] == 'y');
    close(named[0]);
    close(named[1]);
    if (failures == 0) printf("unix_rights: all passed (without a broker)\n");
    else printf("unix_rights: %d check(s) failed\n", failures);
    fflush(stdout);
    return failures;
  }
  test_pair(SOCK_SEQPACKET, "SOCK_SEQPACKET");
  test_pair(SOCK_STREAM, "SOCK_STREAM");
  test_discard();
  test_peek_rights(SOCK_DGRAM, "peek: SOCK_DGRAM socketpair");
  test_peek_rights(SOCK_SEQPACKET, "peek: SOCK_SEQPACKET socketpair");
  test_peek_rights(SOCK_STREAM, "peek: SOCK_STREAM socketpair");
  test_shutdown_retains_rights(SOCK_STREAM, "read shutdown: stream pair");
  test_shutdown_retains_rights(SOCK_DGRAM, "read shutdown: datagram pair");
  test_shutdown_retains_rights(SOCK_SEQPACKET, "read shutdown: sequential-packet pair");
  test_stream_order();
  test_stream_boundaries();
  test_receiver_close(SOCK_STREAM, "SOCK_STREAM");
  test_receiver_close(SOCK_DGRAM, "SOCK_DGRAM");
  test_receiver_close(SOCK_SEQPACKET, "SOCK_SEQPACKET");
  test_receiver_in_flight(SOCK_STREAM, "SOCK_STREAM");
  test_receiver_in_flight(SOCK_DGRAM, "SOCK_DGRAM");
  test_receiver_in_flight(SOCK_SEQPACKET, "SOCK_SEQPACKET");
  test_quota();
  test_linger(0);
  test_linger(5);
  test_linger_in_flight(SOCK_DGRAM, "linger in flight: datagram carrier");
  test_linger_in_flight(SOCK_SEQPACKET, "linger in flight: sequenced carrier");
  test_release_chain();
  test_self_cycle();
  test_two_node_cycle();
  test_named_connection();
  named_streams = 1;
  test_shutdown_retains_rights(SOCK_STREAM, "read shutdown: named stream");
  test_stream_order();
  test_stream_boundaries();
  test_receiver_close(SOCK_STREAM, "SOCK_STREAM");
  test_receiver_in_flight(SOCK_STREAM, "SOCK_STREAM");
  test_linger(0);
  test_linger(5);
  test_linger_in_flight(SOCK_DGRAM, "linger in flight: datagram carrier");
  test_linger_in_flight(SOCK_SEQPACKET, "linger in flight: sequenced carrier");
  test_self_cycle();
  test_two_node_cycle();
  named_streams = 0;
  if (failures == 0) printf("unix_rights: all passed\n");
  else printf("unix_rights: %d check(s) failed\n", failures);
  fflush(stdout);
  return failures;
}
