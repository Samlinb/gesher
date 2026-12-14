// gesher-base probe: the socket layer, the fd overrides (close, read,
// write, dup, dup2, poll) and the path model (open, stat, mkdir, /dev),
// built against gesher-base's Linux headers like AOSP code. Prints "all
// passed" and exits 0 when every check holds.
#include <arpa/inet.h>
#include <direct.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <mntent.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/capability.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <termios.h>
#include <unistd.h>
#include <windows.h>

#include <atomic>
#include <string>
#include <thread>

static int fails = 0;
#define CHECK(c)                                                              \
  do {                                                                        \
    if (!(c)) {                                                               \
      printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno);           \
      ++fails;                                                                \
    }                                                                         \
  } while (0)

static sockaddr_in Loopback(unsigned short port) {
  sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(0x7F000001);
  return a;
}

static void TestInterfaceIoctls() {
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  CHECK(fd >= 0);
  if (fd < 0) return;

  ifconf size = {};
  const int rc = ioctl(fd, SIOCGIFCONF, &size);
  CHECK(rc == 0);
  if (rc != 0) {
    close(fd);
    return;
  }
  CHECK(sizeof(ifreq) == 40 && sizeof(ifconf) == 16);
  CHECK(size.ifc_len >= static_cast<int>(sizeof(ifreq)));
  CHECK(size.ifc_len % sizeof(ifreq) == 0);

  ifreq entries[2];
  memset(entries, 0x5a, sizeof(entries));
  ifreq sentinel;
  memcpy(&sentinel, &entries[1], sizeof(sentinel));
  ifconf list = {};
  list.ifc_len = sizeof(entries) - 1;
  list.ifc_req = entries;
  const bool first_entry = ioctl(fd, SIOCGIFCONF, &list) == 0 &&
                           list.ifc_len == sizeof(ifreq) &&
                           memchr(entries[0].ifr_name, '\0', IFNAMSIZ) != nullptr;
  CHECK(first_entry);
  CHECK(memcmp(&entries[1], &sentinel, sizeof(sentinel)) == 0);
  if (!first_entry) {
    close(fd);
    return;
  }

  ifreq& req = entries[0];
  CHECK(req.ifr_addr.sa_family == AF_INET);
  const sockaddr expected = req.ifr_addr;
  CHECK(ioctl(fd, SIOCGIFADDR, &req) == 0);
  CHECK(memcmp(&req.ifr_addr, &expected, sizeof(expected)) == 0);
  const unsigned index = if_nametoindex(req.ifr_name);
  CHECK(index != 0);
  CHECK(ioctl(fd, SIOCGIFINDEX, &req) == 0);
  CHECK(static_cast<unsigned>(req.ifr_ifindex) == index);
  CHECK(ioctl(fd, SIOCGIFCONF, static_cast<ifconf*>(nullptr)) == -1 && errno == EFAULT);
  list.ifc_req = reinterpret_cast<ifreq*>(1);
  CHECK(ioctl(fd, SIOCGIFCONF, &list) == -1 && errno == EFAULT);
  snprintf(req.ifr_name, sizeof(req.ifr_name), "no-such-if");
  CHECK(ioctl(fd, SIOCGIFADDR, &req) == -1 && errno == ENODEV);
  CHECK(ioctl(fd, SIOCGIFINDEX, &req) == -1 && errno == ENODEV);
  close(fd);
}

static void CheckXattrPaths() {
  // Own the parent so the negative case has exactly one invalid condition:
  // a missing child, with a valid user.* name and output buffer.
  char root[] = "socket-probe-xattr-XXXXXX";
  char* created = mkdtemp(root);
  CHECK(created != nullptr);
  if (!created) return;
  const std::string missing = std::string(root) + "/missing";
  char value[16] = {};
  errno = 0;
  ssize_t result = getxattr(missing.c_str(), "user.a", value, sizeof(value));
  int error = errno;
  if (result != -1 || error != ENOENT)
    printf("FAIL missing-path xattr: result=%lld errno=%d expected=-1/ENOENT\n",
           static_cast<long long>(result), error);
  CHECK(result == -1 && error == ENOENT);

  // Namespace support is a separate check on an existing, owned file.
  const std::string present = std::string(root) + "/present";
  int fd = open(present.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
  CHECK(fd >= 0);
  if (fd >= 0) {
    errno = 0;
    result = getxattr(present.c_str(), "security.selinux", value, sizeof(value));
    error = errno;
    if (result != -1 || error != ENOTSUP)
      printf("FAIL unsupported-namespace xattr: result=%lld errno=%d expected=-1/ENOTSUP\n",
             static_cast<long long>(result), error);
    CHECK(result == -1 && error == ENOTSUP);
    CHECK(close(fd) == 0);
    CHECK(unlink(present.c_str()) == 0);
  }
  CHECK(rmdir(root) == 0);
}

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  TestInterfaceIoctls();
  if (argc == 2 && strcmp(argv[1], "--interface-ioctl") == 0) {
    if (fails == 0) puts("interface ioctl checks passed");
    return fails == 0 ? 0 : 1;
  }
  // Bad fds fail instead of ending the process.
  CHECK(close(-1) == -1 && errno == EBADF);
  CHECK(close(12345) == -1 && errno == EBADF);

  // socketpair, read/write/close on socket fds.
  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  CHECK(gesher_is_socket(sv[0]) == 1 && gesher_is_socket(0) == 0);
  CHECK(write(sv[0], "ping", 4) == 4);
  char buf[64] = {};
  CHECK(read(sv[1], buf, sizeof(buf)) == 4 && memcmp(buf, "ping", 4) == 0);

  // poll: times out, then sees data and FIONREAD counts it.
  pollfd p = {sv[1], POLLIN, 0};
  DWORD t0 = GetTickCount();
  CHECK(poll(&p, 1, 50) == 0 && p.revents == 0);
  CHECK(GetTickCount() - t0 >= 40);
  CHECK(send(sv[0], "hello", 5, 0) == 5);
  CHECK(poll(&p, 1, 1000) == 1 && (p.revents & POLLIN) != 0);
  int avail = -1;
  CHECK(ioctl(sv[1], FIONREAD, &avail) == 0 && avail == 5);
  iovec iov[2] = {{buf, 2}, {buf + 2, 3}};
  CHECK(readv(sv[1], iov, 2) == 5 && memcmp(buf, "hello", 5) == 0);

  // Non-blocking via fcntl, and MSG_DONTWAIT on a blocking socket.
  CHECK(recv(sv[1], buf, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
  int fl = fcntl(sv[1], F_GETFL);
  CHECK(fcntl(sv[1], F_SETFL, fl | O_NONBLOCK) == 0);
  CHECK((fcntl(sv[1], F_GETFL) & O_NONBLOCK) != 0);
  CHECK(read(sv[1], buf, 1) == -1 && errno == EAGAIN);
  CHECK(fcntl(sv[1], F_SETFL, fl) == 0);

  // dup: the duplicate reaches the same peer.
  int d = dup(sv[0]);
  CHECK(d >= 0 && gesher_is_socket(d) == 1);
  CHECK(write(d, "dup", 3) == 3);
  CHECK(recv(sv[1], buf, sizeof(buf), 0) == 3 && memcmp(buf, "dup", 3) == 0);
  CHECK(close(d) == 0);

  // SO_REUSEADDR is recorded; SO_TYPE, SO_DOMAIN are Linux values: the pair is
  // AF_UNIX to the application, whatever transport carries it.
  int one = 1, v = 0;
  socklen_t vl = sizeof(v);
  CHECK(setsockopt(sv[0], SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
  CHECK(getsockopt(sv[0], SOL_SOCKET, SO_REUSEADDR, &v, &vl) == 0 && v == 1);
  vl = sizeof(v);
  CHECK(getsockopt(sv[0], SOL_SOCKET, SO_TYPE, &v, &vl) == 0 && v == SOCK_STREAM);
  vl = sizeof(v);
  CHECK(getsockopt(sv[0], SOL_SOCKET, SO_DOMAIN, &v, &vl) == 0 && v == AF_UNIX);
  vl = sizeof(v);
  CHECK(setsockopt(sv[0], IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0);
  CHECK(getsockopt(sv[0], IPPROTO_TCP, TCP_NODELAY, &v, &vl) == 0 && v != 0);
  // A socketpair's SO_PEERCRED is its creator (ADR 0088); a 4-byte buffer gets
  // its first field, the pid, as on Linux.
  vl = sizeof(v);
  CHECK(getsockopt(sv[0], SOL_SOCKET, SO_PEERCRED, &v, &vl) == 0 && vl == sizeof(v) &&
        v == static_cast<int>(GetCurrentProcessId()));

  // SO_RCVTIMEO expires with EAGAIN, as on Linux.
  timeval tv = {0, 100000};
  CHECK(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
  timeval tv2 = {};
  socklen_t tl = sizeof(tv2);
  CHECK(getsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &tv2, &tl) == 0 && tv2.tv_usec == 100000);
  t0 = GetTickCount();
  CHECK(recv(sv[1], buf, 1, 0) == -1 && errno == EAGAIN);
  CHECK(GetTickCount() - t0 >= 80);
  CHECK(close(sv[0]) == 0 && close(sv[1]) == 0);
  CHECK(close(sv[0]) == -1 && errno == EBADF);

  // TCP: non-blocking connect, accept, names.
  int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  sockaddr_in a = Loopback(0);
  CHECK(bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
  CHECK(listen(ls, 4) == 0);
  socklen_t al = sizeof(a);
  CHECK(getsockname(ls, reinterpret_cast<sockaddr*>(&a), &al) == 0 && a.sin_family == AF_INET &&
        a.sin_port != 0);
  int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
  int rc = connect(c, reinterpret_cast<sockaddr*>(&a), sizeof(a));
  CHECK(rc == 0 || errno == EINPROGRESS);
  pollfd cp = {c, POLLOUT, 0};
  CHECK(poll(&cp, 1, 2000) == 1 && (cp.revents & POLLOUT) != 0);
  int err = -1;
  vl = sizeof(err);
  CHECK(getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &vl) == 0 && err == 0);
  sockaddr_in peer = {};
  socklen_t pl = sizeof(peer);
  int s = accept(ls, reinterpret_cast<sockaddr*>(&peer), &pl);
  CHECK(s >= 0 && pl == sizeof(sockaddr_in) && peer.sin_family == AF_INET);
  sockaddr_in cname = {};
  socklen_t cl = sizeof(cname);
  CHECK(getsockname(c, reinterpret_cast<sockaddr*>(&cname), &cl) == 0 &&
        cname.sin_port == peer.sin_port);
  // An accepted socket is blocking, whatever the listener.
  CHECK((fcntl(s, F_GETFL) & O_NONBLOCK) == 0);
  // Shutdown: the peer sees end of stream, and poll reports it readable.
  CHECK(shutdown(c, SHUT_WR) == 0);
  pollfd sp = {s, POLLIN, 0};
  CHECK(poll(&sp, 1, 2000) == 1 && (sp.revents & POLLIN) != 0);
  CHECK(read(s, buf, sizeof(buf)) == 0);
  close(c);
  close(s);

  // A refused connection.
  sockaddr_in closed = a;
  close(ls);
  c = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(connect(c, reinterpret_cast<sockaddr*>(&closed), sizeof(closed)) == -1 &&
        errno == ECONNREFUSED);
  close(c);

  // libcore's preClose0: dup2 onto a socket wakes a thread blocked on it.
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  std::atomic<int> result{1}, error{0};
  std::thread reader([&] {
    char b;
    int n = static_cast<int>(recv(sv[1], &b, 1, 0));
    error = errno;
    result = n;
  });
  Sleep(100);
  int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
  CHECK(null_fd >= 0);
  CHECK(dup2(null_fd, sv[1]) == sv[1]);
  CHECK(gesher_is_socket(sv[1]) == 0);
  reader.join();
  CHECK(result == -1 || result == 0);
  CHECK(read(sv[1], buf, sizeof(buf)) == 0);  // now /dev/null
  close(null_fd);
  close(sv[1]);
  close(sv[0]);

  // Datagram pair, sendto/recvfrom with addresses.
  CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
  CHECK(send(sv[0], "dgram", 5, 0) == 5);
  sockaddr_storage from = {};
  socklen_t fl2 = sizeof(from);
  // Truncated datagram: the part that fit. The sender of an unnamed pair has
  // no address: Linux returns a zero name length and leaves the buffer alone.
  CHECK(recvfrom(sv[1], buf, 2, 0, reinterpret_cast<sockaddr*>(&from), &fl2) == 2 &&
        fl2 == 0 && from.ss_family == 0);
  close(sv[0]);
  close(sv[1]);

  // Names.
  addrinfo hints = {}, *res = nullptr;
  hints.ai_socktype = SOCK_STREAM;
  CHECK(getaddrinfo("localhost", "80", &hints, &res) == 0 && res != nullptr);
  for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
    CHECK(ai->ai_family == AF_INET || ai->ai_family == AF_INET6);
    CHECK(ai->ai_socktype == SOCK_STREAM && ai->ai_addr->sa_family == ai->ai_family);
    if (ai->ai_family == AF_INET6) CHECK(ai->ai_addrlen == sizeof(sockaddr_in6));
  }
  freeaddrinfo(res);
  hints.ai_flags = AI_NUMERICHOST;
  CHECK(getaddrinfo("not an address", nullptr, &hints, &res) == EAI_NONAME);
  CHECK(strcmp(gai_strerror(EAI_NONAME), "Name or service not known") == 0);
  sockaddr_in lb = Loopback(443);
  char host[NI_MAXHOST], serv[NI_MAXSERV];
  CHECK(getnameinfo(reinterpret_cast<sockaddr*>(&lb), sizeof(lb), host, sizeof(host), serv,
                    sizeof(serv), NI_NUMERICHOST | NI_NUMERICSERV) == 0 &&
        strcmp(host, "127.0.0.1") == 0 && strcmp(serv, "443") == 0);

  in6_addr a6;
  char text[INET6_ADDRSTRLEN];
  CHECK(inet_pton(AF_INET6, "::1", &a6) == 1 && inet_ntop(AF_INET6, &a6, text, sizeof(text)) &&
        strcmp(text, "::1") == 0);
  CHECK(inet_pton(AF_INET, "1.2.3", &a6) == 0);
  CHECK(inet_pton(12345, "1.2.3.4", &a6) == -1 && errno == EAFNOSUPPORT);
  in_addr a4;
  CHECK(inet_aton("127.1", &a4) == 1 && a4.s_addr == htonl(0x7F000001));
  CHECK(inet_aton("0x7f.0.0.1", &a4) == 1 && a4.s_addr == htonl(0x7F000001));
  CHECK(inet_aton("256.0.0.1", &a4) == 0 && inet_aton(" 1.2.3.4", &a4) == 0);
  CHECK(inet_aton("4294967296", &a4) == 0 && inet_aton("4294967295", &a4) == 1);
  CHECK(inet_addr("bad") == INADDR_NONE);
  a4.s_addr = htonl(0x0A000102);
  CHECK(strcmp(inet_ntoa(a4), "10.0.1.2") == 0);

  // Interfaces: loopback with an AF_PACKET entry; names round-trip.
  ifaddrs* ifs = nullptr;
  CHECK(getifaddrs(&ifs) == 0 && ifs != nullptr);
  bool loopback_packet = false, loopback_v4 = false;
  for (ifaddrs* i = ifs; i != nullptr; i = i->ifa_next) {
    CHECK(strlen(i->ifa_name) < IFNAMSIZ);
    if ((i->ifa_flags & IFF_LOOPBACK) == 0 || i->ifa_addr == nullptr) continue;
    if (i->ifa_addr->sa_family == AF_PACKET) loopback_packet = true;
    if (i->ifa_addr->sa_family == AF_INET) {
      auto* in = reinterpret_cast<sockaddr_in*>(i->ifa_addr);
      auto* mask = reinterpret_cast<sockaddr_in*>(i->ifa_netmask);
      if (in->sin_addr.s_addr == htonl(0x7F000001)) {
        loopback_v4 = true;
        CHECK(mask != nullptr && mask->sin_addr.s_addr == htonl(0xFF000000));
        unsigned idx = if_nametoindex(i->ifa_name);
        char name[IFNAMSIZ];
        CHECK(idx != 0 && if_indextoname(idx, name) && strcmp(name, i->ifa_name) == 0);
      }
    }
  }
  CHECK(loopback_packet && loopback_v4);
  freeifaddrs(ifs);
  CHECK(if_nametoindex("no-such-if") == 0);
  struct if_nameindex* ni = if_nameindex();
  CHECK(ni != nullptr && ni[0].if_name != nullptr);
  if_freenameindex(ni);

  // FIONREAD and poll on a pipe, FIONREAD on a file.
  int pp[2];
  CHECK(pipe(pp) == 0);
  pollfd pipe_poll = {pp[0], POLLIN, 0};
  CHECK(poll(&pipe_poll, 1, 30) == 0);
  CHECK(write(pp[1], "abc", 3) == 3);
  CHECK(poll(&pipe_poll, 1, 1000) == 1 && (pipe_poll.revents & POLLIN) != 0);
  CHECK(ioctl(pp[0], FIONREAD, &avail) == 0 && avail == 3);
  close(pp[0]);
  close(pp[1]);
  int f = open(argv[0], O_RDONLY);
  char head[10];
  CHECK(f >= 0 && read(f, head, 10) == 10);
  CHECK(ioctl(f, FIONREAD, &avail) == 0 && avail > 0);
  CHECK(ioctl(f, 0x5401 /* TCGETS */, &avail) == -1 && errno == ENOTTY);
  close(f);

  // isatty: neither a socket nor NUL is a terminal.
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  CHECK(isatty(sv[0]) == 0 && errno == ENOTTY);
  null_fd = open("/dev/null", O_RDWR);
  CHECK(isatty(null_fd) == 0);
  termios tio;
  CHECK(tcgetattr(null_fd, &tio) == -1 && errno == ENOTTY);

  // sendfile from a file at an offset, into a socket.
  f = open(argv[0], O_RDONLY);
  off_t off = 2;
  CHECK(sendfile(sv[0], f, &off, 8) == 8 && off == 10);
  CHECK(recv(sv[1], buf, 8, MSG_WAITALL) == 8 && memcmp(buf, head + 2, 8) == 0);
  close(f);
  close(null_fd);
  close(sv[0]);
  close(sv[1]);

  // Users, prctl, capabilities, xattr, mount table.
  passwd* pw = getpwuid(getuid());
  CHECK(pw != nullptr && strcmp(pw->pw_name, "u0_a0") == 0 && pw->pw_uid == getuid());
  CHECK(getpwnam("nobody-here") == nullptr);
  passwd pwd;
  passwd* pr;
  char small[8];
  CHECK(getpwuid_r(getuid(), &pwd, small, sizeof(small), &pr) == ERANGE && pr == nullptr);
  group* gr = getgrgid(getgid());
  CHECK(gr != nullptr && gr->gr_mem != nullptr && gr->gr_mem[0] == nullptr);
  CHECK(prctl(PR_SET_NAME, "gesher-probe-thread-name") == 0);
  char tname[16] = {};
  CHECK(prctl(PR_GET_NAME, tname) == 0 && strcmp(tname, "gesher-probe-th") == 0);
  __user_cap_header_struct ch = {_LINUX_CAPABILITY_VERSION_3, 0};
  __user_cap_data_struct cd[2];
  memset(cd, 0xFF, sizeof(cd));
  CHECK(capget(&ch, cd) == 0 && cd[0].effective == 0 && cd[1].permitted == 0);
  CheckXattrPaths();
  FILE* mounts = setmntent("/proc/mounts", "r");
  CHECK(mounts != nullptr && getmntent(mounts) == nullptr);
  endmntent(mounts);

  // Paths (docs/decisions/0010-paths.md). /dev and /proc names.
  null_fd = open("/dev/null", O_WRONLY);
  CHECK(null_fd >= 0 && write(null_fd, "x", 1) == 1);
  close(null_fd);
  struct stat st;
  CHECK(stat("/dev/null", &st) == 0 && S_ISCHR(st.st_mode));
  CHECK(open("/dev/no-such-device", O_RDONLY) == -1 && errno == ENOENT);
  // /proc/self (procfs.cc, ADR 0045; posix_probe tests its files).
  CHECK(stat("/proc/self/maps", &st) == 0 && S_ISREG(st.st_mode));
  CHECK(stat("/proc/self/no-such-file", &st) == -1 && errno == ENOENT);
  DIR* task = opendir("/proc/self/task");
  CHECK(task != nullptr);
  if (task != nullptr) closedir(task);
  int zero = open("/dev/zero", O_RDONLY);
  memset(buf, 1, sizeof(buf));
  CHECK(zero >= 0 && read(zero, buf, 16) == 16 && buf[0] == 0 && buf[15] == 0);
  int zero2 = dup(zero);
  memset(buf, 1, sizeof(buf));
  CHECK(zero2 >= 0 && read(zero2, buf, 8) == 8 && buf[7] == 0);
  close(zero2);
  close(zero);
  int rnd = open("/dev/urandom", O_RDONLY);
  unsigned char bytes[32] = {};
  CHECK(rnd >= 0 && read(rnd, bytes, sizeof(bytes)) == static_cast<int>(sizeof(bytes)));
  bool any = false;
  for (unsigned char b : bytes) any = any || b != 0;
  CHECK(any);
  close(rnd);
  int cmdline = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
  char args[4096] = {};
  CHECK(cmdline >= 0 && read(cmdline, args, sizeof(args) - 1) > 0 &&
        strstr(args, "socket_probe") != nullptr);
  close(cmdline);
  char* real = realpath("/dev/null", nullptr);
  CHECK(real != nullptr && strcmp(real, "/dev/null") == 0);
  free(real);

  // Linux paths without a drive are on the current drive, and getcwd gives
  // them so.
  char temp[MAX_PATH];
  CHECK(GetTempPathA(MAX_PATH, temp) > 0 && _chdir(temp) == 0);
  char cwd[1024];
  CHECK(getcwd(cwd, sizeof(cwd)) == cwd && cwd[0] == '/' && strchr(cwd, '\\') == nullptr);
  real = realpath(".", nullptr);
  CHECK(real != nullptr && real[0] == '/');
  free(real);
  std::string dir = std::string(cwd) + "/gesher-probe-" + std::to_string(GetCurrentProcessId());
  CHECK(mkdir(dir.c_str(), 0755) == 0);
  CHECK(mkdir(dir.c_str(), 0755) == -1 && errno == EEXIST);
  CHECK(stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode));

  // open takes Linux's O_* values. (Linux's O_CREAT is the CRT's
  // _O_TEMPORARY: the file must outlive its fd.)
  std::string file = dir + "/f";
  f = open(file.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
  CHECK(f >= 0 && write(f, "abc", 3) == 3 && close(f) == 0);
  CHECK(stat(file.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 3);
  CHECK(open(file.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644) == -1 && errno == EEXIST);
  f = open(file.c_str(), O_WRONLY | O_APPEND);
  CHECK(f >= 0 && write(f, "de", 2) == 2 && close(f) == 0);
  CHECK(open(file.c_str(), O_RDONLY | O_DIRECTORY) == -1 && errno == ENOTDIR);
  CHECK(open(dir.c_str(), O_WRONLY) == -1 && errno == EISDIR);

  // The *at calls, relative to a directory fd.
  int dir_fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
  CHECK(dir_fd >= 0);
  f = openat(dir_fd, "f", O_RDONLY);
  CHECK(f >= 0 && read(f, buf, sizeof(buf)) == 5 && memcmp(buf, "abcde", 5) == 0);
  CHECK(fstatat(dir_fd, "f", &st, 0) == 0 && st.st_size == 5);
  CHECK(openat(f, "x", O_RDONLY) == -1 && errno == ENOTDIR);
  close(f);
  CHECK(openat(dir_fd, "missing", O_RDONLY) == -1 && errno == ENOENT);
  CHECK(mkdirat(dir_fd, "sub", 0755) == 0 && rmdir((dir + "/sub").c_str()) == 0);
  close(dir_fd);
  CHECK(rmdir(dir.c_str()) == -1 && errno == ENOTEMPTY);
  CHECK(rmdir("/dev/null") == -1 && errno == ENOTDIR);

  // AF_UNIX names are paths too. Android's /dev/socket does not exist here.
  int us = socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un un = {};
  un.sun_family = AF_UNIX;
  strcpy(un.sun_path, "/dev/socket/logdw");
  CHECK(us >= 0 && connect(us, reinterpret_cast<sockaddr*>(&un), sizeof(un)) == -1 &&
        errno == ENOENT);
  close(us);
  std::string sock_path = dir + "/s";
  CHECK(sock_path.size() < sizeof(un.sun_path));
  snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock_path.c_str());
  int ul = socket(AF_UNIX, SOCK_STREAM, 0);
  CHECK(ul >= 0 && bind(ul, reinterpret_cast<sockaddr*>(&un), sizeof(un)) == 0 &&
        listen(ul, 1) == 0);
  us = socket(AF_UNIX, SOCK_STREAM, 0);
  CHECK(us >= 0 && connect(us, reinterpret_cast<sockaddr*>(&un), sizeof(un)) == 0);
  int ua = accept(ul, nullptr, nullptr);
  CHECK(ua >= 0 && write(us, "un", 2) == 2 && read(ua, buf, 2) == 2 && memcmp(buf, "un", 2) == 0);
  close(ua);
  close(us);
  close(ul);

  // Unlinking an open file, as Linux allows.
  f = open(file.c_str(), O_RDONLY);
  CHECK(f >= 0 && unlink(file.c_str()) == 0);
  close(f);
  CHECK(unlink(sock_path.c_str()) == 0);
  CHECK(rmdir(dir.c_str()) == 0);
  CHECK(stat(dir.c_str(), &st) == -1 && errno == ENOENT);

  // stat: Linux's struct, with nanoseconds, inode and blocks; fstat knows
  // sockets, pipes and devices.
  {
    struct stat by_path, by_fd;
    CHECK(stat(argv[0], &by_path) == 0 && S_ISREG(by_path.st_mode) && by_path.st_size > 0);
    CHECK(by_path.st_ino != 0 && by_path.st_blocks > 0 && by_path.st_mtime > 1600000000);
    CHECK(by_path.st_mtim.tv_nsec >= 0 && by_path.st_mtim.tv_nsec < 1000000000);
    int self = open(argv[0], O_RDONLY);
    CHECK(fstat(self, &by_fd) == 0 && by_fd.st_ino == by_path.st_ino &&
          by_fd.st_size == by_path.st_size && by_fd.st_dev == by_path.st_dev);
    close(self);
    CHECK(stat(".", &by_path) == 0 && S_ISDIR(by_path.st_mode));
    CHECK(stat("no-such-file-here", &by_path) == -1 && errno == ENOENT);
    CHECK(stat("/dev/null", &by_path) == 0 && S_ISCHR(by_path.st_mode));
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(fstat(sv[0], &by_fd) == 0 && S_ISSOCK(by_fd.st_mode));
    close(sv[0]);
    close(sv[1]);
    CHECK(pipe(pp) == 0);
    CHECK(fstat(pp[0], &by_fd) == 0 && S_ISFIFO(by_fd.st_mode));
    close(pp[0]);
    close(pp[1]);
    CHECK(fstat(-1, &by_fd) == -1 && errno == EBADF);
  }

  // getline, file times, owners, limits, interface ioctls.
  {
    const char* tmp = "gesher_probe_tmp.txt";
    FILE* out = fopen(tmp, "w");
    CHECK(out != nullptr && fputs("one\r\ntwo\x1a" "three", out) >= 0 && fclose(out) == 0);
    FILE* in = fopen(tmp, "r");  // binary by default: CRs and Ctrl-Z come back
    char* line = nullptr;
    size_t cap = 0;
    CHECK(in != nullptr && getline(&line, &cap, in) == 5 && strcmp(line, "one\r\n") == 0);
    CHECK(getline(&line, &cap, in) == 9 && memcmp(line, "two\x1a" "three", 9) == 0);
    CHECK(getline(&line, &cap, in) == -1);
    free(line);
    fclose(in);

    timeval tv[2] = {{1000000000, 0}, {1200000000, 500000}};
    struct stat st;
    CHECK(utimes(tmp, tv) == 0 && stat(tmp, &st) == 0 && st.st_mtime == 1200000000 &&
          st.st_mtim.tv_nsec == 500000000);
    int ro = open(tmp, O_RDONLY);  // Linux sets times through a read-only fd too
    timespec ts[2] = {{0, UTIME_OMIT}, {1300000000, 0}};
    CHECK(futimens(ro, ts) == 0 && fstat(ro, &st) == 0 && st.st_mtime == 1300000000);
    close(ro);
    CHECK(chown(tmp, static_cast<uid_t>(-1), getgid()) == 0);
    CHECK(chown(tmp, 0, 0) == -1 && errno == EPERM);
    CHECK(chown("no-such-file-here", 0, 0) == -1 && errno == ENOENT);
    CHECK(pathconf(tmp, _PC_NAME_MAX) == 255 && sysconf(_SC_IOV_MAX) == 1024);
    CHECK(sysconf(12345) == -1 && errno == EINVAL);
    CHECK(unlink(tmp) == 0);

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    ifreq req = {};
    ifaddrs* all = nullptr;
    CHECK(getifaddrs(&all) == 0 && all != nullptr);
    snprintf(req.ifr_name, sizeof(req.ifr_name), "%s", all->ifa_name);
    unsigned expected_flags = all->ifa_flags;
    freeifaddrs(all);
    CHECK(ioctl(s, SIOCGIFFLAGS, &req) == 0 &&
          static_cast<unsigned short>(req.ifr_flags) == (expected_flags & 0xFFFF));
    CHECK(ioctl(s, SIOCGIFMTU, &req) == 0 && req.ifr_mtu > 0);
    snprintf(req.ifr_name, sizeof(req.ifr_name), "no-such-if");
    CHECK(ioctl(s, SIOCGIFMTU, &req) == -1 && errno == ENODEV);
    close(s);
  }

  // mremap, as ART's CMC collector uses it without userfaultfd.
  {
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t size = 4 * page;
    auto fill = [](void* p, size_t n, unsigned char v) { memset(p, v, n); };
    auto all = [](const void* p, size_t n, unsigned char v) {
      const unsigned char* b = static_cast<const unsigned char*>(p);
      for (size_t i = 0; i < n; ++i) {
        if (b[i] != v) return false;
      }
      return true;
    };
    void* from = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void* to = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(from != MAP_FAILED && to != MAP_FAILED);
    fill(from, size, 0x5a);
    // Moved onto another mapping, the source unmapped.
    CHECK(mremap(from, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, to) == to && all(to, size, 0x5a));
    unsigned char vec[4] = {1, 1, 1, 1};
    // An unmapped source is an error, not a mapped range with nonresident pages.
    errno = 0;
    CHECK(mincore(from, size, vec) == -1 && errno == ENOMEM);
    CHECK(mincore(to, size, vec) == 0);
    // Moved back with MREMAP_DONTUNMAP: the source stays, as zero pages.
    from = mmap(from, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(from != MAP_FAILED);
    CHECK(mremap(to, size, size, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP, from) == from);
    CHECK(mincore(from, size, vec) == 0);
    CHECK(mincore(to, size, vec) == 0);
    CHECK(all(from, size, 0x5a) && all(to, size, 0));
    static_cast<unsigned char*>(to)[0] = 1;  // still writable
    // ART's probe: MREMAP_DONTUNMAP without MREMAP_FIXED moves somewhere else.
    void* moved = mremap(from, size, size, MREMAP_MAYMOVE | MREMAP_DONTUNMAP, nullptr);
    CHECK(moved != MAP_FAILED && moved != from && all(moved, size, 0x5a) && all(from, size, 0));
    // Growing moves (the extra pages are zero); shrinking stays.
    void* grown = mremap(moved, size, 2 * size, MREMAP_MAYMOVE);
    CHECK(grown != MAP_FAILED && all(grown, size, 0x5a) &&
          all(static_cast<char*>(grown) + size, size, 0));
    CHECK(mremap(grown, 2 * size, size, 0) == grown && all(grown, size, 0x5a));
    CHECK(mremap(grown, size, 2 * size, 0) == MAP_FAILED && errno == ENOMEM);
    CHECK(mremap(grown, size, size, MREMAP_FIXED, from) == MAP_FAILED && errno == EINVAL);
    CHECK(mremap(grown, 2 * page, 2 * page, MREMAP_MAYMOVE | MREMAP_FIXED,
                 static_cast<char*>(grown) + page) == MAP_FAILED &&
          errno == EINVAL);  // overlapping ranges
    CHECK(all(grown, size, 0x5a));  // and nothing moved
    munmap(grown, size);
    munmap(from, size);
    munmap(to, size);
  }

  // Signals sent to the process wait for sigwait, as ART's signal catcher
  // takes SIGQUIT and SIGUSR1.
  {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGQUIT);
    sigaddset(&set, SIGUSR1);
    CHECK(pthread_sigmask(SIG_BLOCK, &set, nullptr) == 0);
    std::atomic<int> got{0};
    std::atomic<int> code{1};
    std::thread catcher([&] {
      siginfo_t info = {};
      got = sigwaitinfo(&set, &info);
      code = info.si_code;
    });
    Sleep(50);
    CHECK(got == 0);  // still waiting
    CHECK(kill(getpid(), SIGUSR1) == 0);
    catcher.join();
    CHECK(got == SIGUSR1 && code == SI_USER);
    // Pending until taken; sent twice, still one.
    CHECK(kill(getpid(), SIGQUIT) == 0 && kill(getpid(), SIGQUIT) == 0);
    sigset_t pending;
    CHECK(sigpending(&pending) == 0 && sigismember(&pending, SIGQUIT) == 1);
    int sig = 0;
    CHECK(sigwait(&set, &sig) == 0 && sig == SIGQUIT);
    timespec wait = {0, 50 * 1000 * 1000};
    DWORD start = GetTickCount();
    CHECK(sigtimedwait(&set, nullptr, &wait) == -1 && errno == EAGAIN);
    CHECK(GetTickCount() - start >= 40);
    union sigval value;
    value.sival_int = 42;
    siginfo_t info = {};
    CHECK(sigqueue(getpid(), SIGUSR1, value) == 0);
    CHECK(sigtimedwait(&set, &info, &wait) == SIGUSR1 && info.si_code == SI_QUEUE &&
          info.si_value.sival_int == 42);
    CHECK(kill(getpid(), 0) == 0 && kill(getpid(), 12345) == -1 && errno == EINVAL);
    // ART stops its signal catcher with pthread_kill(SIGQUIT), then joins it.
    static sigset_t wait_set;
    static int woke = 0;
    wait_set = set;
    pthread_t waiter;
    CHECK(pthread_create(&waiter, nullptr, [](void*) -> void* {
            int s = 0;
            if (sigwait(&wait_set, &s) == 0) woke = s;
            return nullptr;
          }, nullptr) == 0);
    Sleep(50);
    CHECK(pthread_kill(waiter, SIGQUIT) == 0 && pthread_join(waiter, nullptr) == 0);
    CHECK(woke == SIGQUIT);
  }

  // Key destructors run only for non-NULL values, as ART's thread-exit check
  // expects of a thread that detached (and so cleared its key).
  {
    static std::atomic<int> calls{0}, nulls{0};
    static pthread_key_t key;
    CHECK(pthread_key_create(&key, [](void* v) { ++(v == nullptr ? nulls : calls); }) == 0);
    std::thread cleared([] {
      pthread_setspecific(key, &key);
      pthread_setspecific(key, nullptr);
    });
    cleared.join();
    std::thread kept([] { pthread_setspecific(key, &key); });
    kept.join();
    CHECK(calls == 1 && nulls == 0);
    CHECK(pthread_key_delete(key) == 0);
  }

  printf(fails != 0 ? "%d failures\n" : "all passed\n", fails);
  return fails != 0;
}
