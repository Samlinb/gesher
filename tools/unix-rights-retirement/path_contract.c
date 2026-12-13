// Public filesystem Unix socket names, caller cwd and transferred bind state.
// Shared cases run on Linux and the production Windows POSIX component.
// Windows additionally proves interoperability with direct Winsock clients.
#define _POSIX_C_SOURCE 200809L
#ifdef _WIN32
#include <windows.h>
#include <stdint.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static unsigned checks, failures;

static int check(int ok, const char* what) {
  ++checks;
  if (!ok) {
    ++failures;
    fprintf(stderr, "FAIL canonical socket paths: %s (errno=%d)\n", what, errno);
  }
  return ok;
}

static int address_call(int fd, const char* path, int binding) {
  struct sockaddr_un address = {0};
  address.sun_family = AF_UNIX;
  const size_t length = strlen(path);
  if (length >= sizeof(address.sun_path)) return errno = ENAMETOOLONG, -1;
  memcpy(address.sun_path, path, length + 1);
  const socklen_t size = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + length + 1);
  return binding ? bind(fd, (struct sockaddr*)&address, size)
                 : connect(fd, (struct sockaddr*)&address, size);
}

static void name_is(int fd, int peer, const char* expected, const char* what) {
  struct sockaddr_un address;
  memset(&address, 0x5a, sizeof(address));
  socklen_t size = sizeof(address);
  const int result = peer ? getpeername(fd, (struct sockaddr*)&address, &size)
                          : getsockname(fd, (struct sockaddr*)&address, &size);
  const size_t length = expected ? strlen(expected) + 1 : 0;
  check(result == 0 && address.sun_family == AF_UNIX &&
        size == offsetof(struct sockaddr_un, sun_path) + length &&
        (!length || memcmp(address.sun_path, expected, length) == 0), what);
}

static int transfer(int sender, int receiver, int fd) {
  union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(sizeof(int))]; } control;
  memset(&control, 0, sizeof(control));
  char byte = 'T';
  struct iovec vector = {&byte, 1};
  struct msghdr message = {0};
  message.msg_iov = &vector;
  message.msg_iovlen = 1;
  message.msg_control = control.bytes;
  message.msg_controllen = sizeof(control.bytes);
  struct cmsghdr* header = CMSG_FIRSTHDR(&message);
  header->cmsg_level = SOL_SOCKET;
  header->cmsg_type = SCM_RIGHTS;
  header->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(header), &fd, sizeof(fd));
  if (!check(sendmsg(sender, &message, 0) == 1, "send the actual descriptor")) return -1;
  memset(&control, 0, sizeof(control));
  byte = 0;
  message.msg_controllen = sizeof(control.bytes);
  message.msg_flags = 0;
  if (!check(recvmsg(receiver, &message, 0) == 1 && byte == 'T' && !(message.msg_flags & MSG_CTRUNC),
             "receive the descriptor and its actual byte")) return -1;
  header = CMSG_FIRSTHDR(&message);
  if (!check(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
             header->cmsg_len == CMSG_LEN(sizeof(int)), "receive one correctly typed descriptor")) return -1;
  int imported = -1;
  memcpy(&imported, CMSG_DATA(header), sizeof(imported));
  check(imported >= 0, "adopted descriptor is usable");
  return imported;
}

static void close_owned(int* fd) {
  if (*fd >= 0) {
    check(close(*fd) == 0, "close the owned descriptor");
    *fd = -1;
  }
}

static void prove_connection(int client, int listener, const char* expected_name) {
  int accepted = -1, pipe_fds[2] = {-1, -1}, received = -1;
  struct sockaddr_un peer;
  memset(&peer, 0x5a, sizeof(peer));
  socklen_t size = sizeof(peer);
  accepted = accept(listener, (struct sockaddr*)&peer, &size);
  if (!check(accepted >= 0, "accept from the selected filesystem generation")) goto done;
  check(size == sizeof(sa_family_t) && peer.sun_family == AF_UNIX, "accepted client has an unnamed public address");
  name_is(client, 0, NULL, "hidden client binding remains unnamed");
  name_is(client, 1, expected_name, "client peer is the listener's original public name");
  name_is(accepted, 0, expected_name, "accepted local name retains the listener's original spelling");
  name_is(accepted, 1, NULL, "accepted peer name remains unnamed");
  char byte = 0;
  if (check(write(accepted, "B", 1) == 1, "accepted endpoint writes actual data"))
    check(read(client, &byte, 1) == 1 && byte == 'B', "client reads actual reverse data");
  if (!check(pipe(pipe_fds) == 0, "create descriptor ownership witness")) goto done;
  received = transfer(client, accepted, pipe_fds[1]);
  close_owned(&pipe_fds[1]);
  if (received >= 0 && check(write(received, "P", 1) == 1, "transferred pipe writer remains functional"))
    check(read(pipe_fds[0], &byte, 1) == 1 && byte == 'P', "descriptor reaches the intended receiver");
done:
  close_owned(&received);
  close_owned(&pipe_fds[0]);
  close_owned(&pipe_fds[1]);
  close_owned(&accepted);
}

static void source_is(int fd, char expected_byte, const char* expected_name, const char* what) {
  char byte = 0;
  struct sockaddr_un source;
  memset(&source, 0x5a, sizeof(source));
  socklen_t size = sizeof(source);
  const ssize_t received = recvfrom(fd, &byte, 1, 0, (struct sockaddr*)&source, &size);
  const size_t length = strlen(expected_name) + 1;
  check(received == 1 && byte == expected_byte && source.sun_family == AF_UNIX &&
        size == offsetof(struct sockaddr_un, sun_path) + length &&
        memcmp(source.sun_path, expected_name, length) == 0, what);
}

static void prove_bound_generations(int listener) {
  int clients[2] = {-1, -1}, accepted[2] = {-1, -1}, alias = -1;
  const char* names[2] = {"./client", "client"};
  clients[0] = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(clients[0] >= 0 && fcntl(clients[0], F_SETFL, O_NONBLOCK) == 0,
             "first explicit client starts logically and natively nonblocking") ||
      !check(address_call(clients[0], names[0], 1) == 0,
             "bind first client using its explicit relative spelling") ||
      !check(rename("client", "client-moved") == 0,
             "move the first client file before connect")) goto done;
  clients[1] = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(clients[1] >= 0 && address_call(clients[1], names[1], 1) == 0,
             "bind replacement client at the same original native pathname")) goto done;
  // Both native client addresses identify the same absolute pathname, while
  // their public spellings and filesystem generations differ. Accepting only
  // after both connect prevents a later pathname lookup from identifying the
  // older endpoint. Only the actual connected generation supplies its name.
  for (int i = 0; i < 2; ++i) {
    const int connected = address_call(clients[i], "../a/old", 0);
    if (!check(connected == 0 || (i == 0 && connected == -1 && errno == EINPROGRESS),
               "connect an explicitly bound client to the real listener")) goto done;
    if (i == 0) {
      struct pollfd ready = {clients[i], POLLOUT, 0};
      int error = -1;
      socklen_t error_size = sizeof(error);
      if (!check(poll(&ready, 1, 5000) == 1 && (ready.revents & POLLOUT) != 0 &&
                 (ready.revents & (POLLHUP | POLLERR | POLLNVAL)) == 0 &&
                 getsockopt(clients[i], SOL_SOCKET, SO_ERROR, &error, &error_size) == 0 && error == 0,
                 "nonblocking bound client completes with actual writable readiness")) goto done;
      alias = dup(clients[i]);
      if (!check(alias >= 0 && (fcntl(alias, F_GETFL) & O_NONBLOCK) != 0 &&
                 fcntl(alias, F_SETFL, 0) == 0 && (fcntl(clients[i], F_GETFL) & O_NONBLOCK) == 0,
                 "a duplicated bound-client handle clears shared nonblocking mode")) goto done;
      close_owned(&alias);
      const struct timeval timeout = {0, 100000};
      struct timespec before, after;
      char absent;
      if (!check(setsockopt(clients[i], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
                 clock_gettime(CLOCK_MONOTONIC, &before) == 0,
                 "set a finite empty receive after returning the bound client to blocking mode")) goto done;
      const ssize_t received = recv(clients[i], &absent, 1, 0);
      const int received_error = errno;
      const int sampled = clock_gettime(CLOCK_MONOTONIC, &after) == 0;
      const double waited = sampled ? (double)(after.tv_sec - before.tv_sec) +
          (double)(after.tv_nsec - before.tv_nsec) / 1000000000.0 : 0;
      check(sampled && received == -1 && received_error == EAGAIN && waited >= 0.05,
            "clearing nonblocking mode really waits for the receive timeout instead of immediate EAGAIN");
      const struct timeval infinite = {0, 0};
      if (!check(setsockopt(clients[i], SOL_SOCKET, SO_RCVTIMEO, &infinite, sizeof(infinite)) == 0,
                 "restore the bound client's ordinary blocking receive")) goto done;
    }
    name_is(clients[i], 0, names[i], "client local name retains its bind spelling");
    name_is(clients[i], 1, "old", "bound client peer retains listener bind spelling");
    const char request = (char)('A' + i);
    if (!check(write(clients[i], &request, 1) == 1,
               "bound client queues its first application byte before either accept")) goto done;
  }
  for (int i = 0; i < 2; ++i) {
    struct sockaddr_un peer;
    memset(&peer, 0x5a, sizeof(peer));
    socklen_t size = sizeof(peer);
    accepted[i] = accept(listener, (struct sockaddr*)&peer, &size);
    if (!check(accepted[i] >= 0, "accept explicitly bound clients in connection order")) goto done;
    const size_t length = strlen(names[i]) + 1;
    check(peer.sun_family == AF_UNIX && size == offsetof(struct sockaddr_un, sun_path) + length &&
          memcmp(peer.sun_path, names[i], length) == 0,
          "accept reports the exact connected client generation's original name");
    name_is(accepted[i], 0, "old", "accepted local address keeps listener public spelling");
    name_is(accepted[i], 1, names[i], "accepted peer keeps the connected generation's spelling");
    const char request = (char)('A' + i), reply = (char)('a' + i);
    source_is(accepted[i], request, names[i], "accepted first byte and source belong to that client generation");
    if (check(write(accepted[i], &reply, 1) == 1, "accepted endpoint writes its actual first application byte"))
      source_is(clients[i], reply, "old", "bound client receives listener data and original public source");
    const struct timeval timeout = {2, 0};
    if (!check(setsockopt(clients[i], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
               setsockopt(accepted[i], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
               "bound-client half-close checks have finite receive deadlines")) goto done;
    char eof;
    const int source_shutdown = shutdown(clients[i], SHUT_WR);
    const int source_shutdown_error = source_shutdown < 0 ? errno : 0;
    printf("path_half_close client=%d stage=source_shutdown result=%d error=%d\n",
           i, source_shutdown, source_shutdown_error);
    if (!check(source_shutdown == 0, "bound client's native write shutdown succeeds")) goto done;
    const ssize_t accepted_eof = recv(accepted[i], &eof, 1, 0);
    const int accepted_eof_error = accepted_eof < 0 ? errno : 0;
    printf("path_half_close client=%d stage=accepted_eof result=%lld error=%d\n",
           i, (long long)accepted_eof, accepted_eof_error);
    if (!check(accepted_eof == 0, "bound client's native write shutdown reaches the real accepted peer")) goto done;
    if (check(write(accepted[i], "z", 1) == 1,
              "bound-client write shutdown preserves reverse application data"))
      source_is(clients[i], 'z', "old", "half-closed bound client receives its listener's actual byte");
    const int accepted_shutdown = shutdown(accepted[i], SHUT_WR);
    const int accepted_shutdown_error = accepted_shutdown < 0 ? errno : 0;
    printf("path_half_close client=%d stage=accepted_shutdown result=%d error=%d\n",
           i, accepted_shutdown, accepted_shutdown_error);
    if (!check(accepted_shutdown == 0, "accepted native write shutdown succeeds")) goto done;
    const ssize_t source_eof = recv(clients[i], &eof, 1, 0);
    const int source_eof_error = source_eof < 0 ? errno : 0;
    printf("path_half_close client=%d stage=source_eof result=%lld error=%d\n",
           i, (long long)source_eof, source_eof_error);
    check(source_eof == 0, "accepted native write shutdown reaches the original bound-client handle");
  }
done:
  close_owned(&alias);
  for (int i = 0; i < 2; ++i) { close_owned(&accepted[i]); close_owned(&clients[i]); }
  unlink("client");
  unlink("client-moved");
}

#ifdef _WIN32
// Resolve the native entry points directly: the client half must bypass the
// linked POSIX library. The listener and accepted fds use production Gesher.
struct native_unix_api {
  HMODULE module;
  uintptr_t (WINAPI *make_socket)(int, int, int);
  int (WINAPI *bind_socket)(uintptr_t, const void*, int);
  int (WINAPI *connect_socket)(uintptr_t, const void*, int);
  int (WINAPI *send_bytes)(uintptr_t, const char*, int, int);
  int (WINAPI *receive_bytes)(uintptr_t, char*, int, int);
  int (WINAPI *set_mode)(uintptr_t, long, unsigned long*);
  int (WINAPI *close_socket)(uintptr_t);
  int (WINAPI *error)(void);
};

static int native_api(struct native_unix_api* api) {
  memset(api, 0, sizeof(*api));
  api->module = LoadLibraryW(L"ws2_32.dll");
  if (!api->module) return 0;
#define NATIVE_ENTRY(member, name) do { \
  FARPROC entry = GetProcAddress(api->module, name); \
  _Static_assert(sizeof(api->member) == sizeof(entry), "native function pointer width"); \
  if (!entry) return 0; \
  memcpy(&api->member, &entry, sizeof(entry)); \
} while (0)
  NATIVE_ENTRY(make_socket, "socket");
  NATIVE_ENTRY(bind_socket, "bind");
  NATIVE_ENTRY(connect_socket, "connect");
  NATIVE_ENTRY(send_bytes, "send");
  NATIVE_ENTRY(receive_bytes, "recv");
  NATIVE_ENTRY(set_mode, "ioctlsocket");
  NATIVE_ENTRY(close_socket, "closesocket");
  NATIVE_ENTRY(error, "WSAGetLastError");
#undef NATIVE_ENTRY
  return 1;
}

static int absolute_address(const char* path, struct sockaddr_un* address) {
  memset(address, 0, sizeof(*address));
  address->sun_family = AF_UNIX;
  const DWORD length = GetFullPathNameA(path, sizeof(address->sun_path), address->sun_path, NULL);
  return length != 0 && length < sizeof(address->sun_path);
}

static int native_reply(struct native_unix_api* api, uintptr_t socket, char expected) {
  unsigned long nonblocking = 1;
  if (api->set_mode(socket, (long)0x8004667e, &nonblocking) != 0) return 0;
  const ULONGLONG deadline = GetTickCount64() + 2000;
  do {
    char byte = 0;
    const int got = api->receive_bytes(socket, &byte, 1, 0);
    if (got >= 0) return got == 1 && byte == expected;
    if (api->error() != 10035) return 0;
    Sleep(1);
  } while (GetTickCount64() < deadline);
  return 0;
}

static int prove_external_payload(int accepted, const char* expected_name,
                                   const unsigned char* expected, size_t length) {
  struct timeval timeout = {2, 0};
  if (!check(setsockopt(accepted, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
             "bound the real external receive wait")) return 0;
  name_is(accepted, 0, "old", "external accepted endpoint keeps original listener name");
  name_is(accepted, 1, expected_name, "external accepted endpoint reports its actual peer name");
  struct pollfd ready = {accepted, POLLIN, 0};
  if (!check(poll(&ready, 1, 2000) == 1 && (ready.revents & POLLIN) != 0 &&
             (ready.revents & (POLLHUP | POLLERR | POLLNVAL)) == 0,
             "real external payload is readable without a false provider-context HUP")) return 0;
  unsigned char received[64];
  if (length > sizeof(received)) return 0;
  return check(recv(accepted, received, length, MSG_WAITALL) == (ssize_t)length &&
               memcmp(received, expected, length) == 0,
               "external application bytes survive classification without a private prefix");
}

static void prove_native_clients(int listener) {
  struct native_unix_api api;
  uintptr_t raw = UINTPTR_MAX;
  int runtime = -1, accepted[2] = {-1, -1}, pipe_fds[2] = {-1, -1};
  struct sockaddr_un target, native_name;
  unsigned char payload[64];
  for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = (unsigned char)(i + 17);
  if (!check(native_api(&api), "load direct Winsock client functions")) goto done;
  if (!check(absolute_address("../a/old", &target) && absolute_address("native-client", &native_name),
             "resolve actual native interoperability paths")) goto done;
  raw = api.make_socket(1, 1, 0);
  if (!check(raw != UINTPTR_MAX && api.connect_socket(raw, &target, sizeof(target)) == 0,
             "an unnamed raw Winsock client connects to the managed listener") ||
      !check(api.send_bytes(raw, (const char*)payload, sizeof(payload), 0) == sizeof(payload),
             "raw client queues ordinary application bytes")) goto done;
  accepted[0] = accept(listener, NULL, NULL);
  if (!check(accepted[0] >= 0, "public accept admits the ordinary native client") ||
      !prove_external_payload(accepted[0], NULL, payload, sizeof(payload))) goto done;
  if (!check(write(accepted[0], "u", 1) == 1 && native_reply(&api, raw, 'u'),
             "ordinary native client receives an actual reverse byte")) goto done;
  if (!check(pipe(pipe_fds) == 0, "create a descriptor for explicit unsupported native ancillary I/O")) goto done;
  union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(sizeof(int))]; } control;
  memset(&control, 0, sizeof(control));
  char byte = 'X';
  struct iovec vector = {&byte, 1};
  struct msghdr message = {0};
  message.msg_iov = &vector; message.msg_iovlen = 1;
  message.msg_control = control.bytes; message.msg_controllen = sizeof(control.bytes);
  struct cmsghdr* header = CMSG_FIRSTHDR(&message);
  header->cmsg_level = SOL_SOCKET; header->cmsg_type = SCM_RIGHTS; header->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(header), &pipe_fds[1], sizeof(int));
  errno = 0;
  check(sendmsg(accepted[0], &message, 0) == -1 && errno == EOPNOTSUPP,
        "ordinary native connection explicitly refuses descriptor passing");
  check(api.receive_bytes(raw, &byte, 1, 2) == -1 && api.error() == 10035,
        "rejected descriptor passing did not send an application byte");
  check(write(accepted[0], "v", 1) == 1 && native_reply(&api, raw, 'v'),
        "the next ordered byte is the ordinary sentinel, not rejected ancillary payload");
  close_owned(&accepted[0]);
  check(api.close_socket(raw) == 0, "close the ordinary native client"); raw = UINTPTR_MAX;

  // The external bind and later runtime bind have the SAME native pathname.
  // Distinct actual connections, not that path string, identify their peers.
  raw = api.make_socket(1, 1, 0);
  if (!check(raw != UINTPTR_MAX && api.bind_socket(raw, &native_name, sizeof(native_name)) == 0 &&
             rename("native-client", "native-moved") == 0,
             "bind and rename a real external client before replacing its path")) goto done;
  runtime = socket(AF_UNIX, SOCK_STREAM, 0);
  struct timeval timeout = {5, 0};
  if (!check(runtime >= 0 && address_call(runtime, "native-client", 1) == 0,
             "runtime client binds the external client's previous native path") ||
      !check(setsockopt(runtime, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0 &&
             setsockopt(runtime, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
             "bound the runtime replacement's real connection and receive waits") ||
      !check(api.connect_socket(raw, &target, sizeof(target)) == 0,
             "external generation connects first without sending any data") ||
      !check(address_call(runtime, "../a/old", 0) == 0,
             "runtime replacement connects while the earlier external client remains idle") ||
      !check(api.send_bytes(raw, (const char*)payload, sizeof(payload), 0) == sizeof(payload) &&
             write(runtime, "R", 1) == 1,
             "external and runtime clients queue their first application bytes before accept")) goto done;
  struct pollfd listening = {listener, POLLIN, 0};
  if (!check(poll(&listening, 1, 2000) == 1 && (listening.revents & POLLIN) != 0 &&
             (listening.revents & (POLLHUP | POLLERR | POLLNVAL)) == 0,
             "listener becomes readable after classifying an idle earlier external generation")) goto done;
  accepted[0] = accept(listener, NULL, NULL);
  if (!check(accepted[0] >= 0, "accept preserves native connection order before runtime replacement") ||
      !prove_external_payload(accepted[0], native_name.sun_path, payload, sizeof(payload))) goto done;
  if (!check(write(accepted[0], "e", 1) == 1 && native_reply(&api, raw, 'e'),
             "external generation retains its own reverse data channel")) goto done;
  accepted[1] = accept(listener, NULL, NULL);
  if (!check(accepted[1] >= 0, "accept obtains the distinct runtime replacement")) goto done;
  if (!check(setsockopt(accepted[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
             "bound the runtime accepted endpoint's real receive wait")) goto done;
  name_is(accepted[1], 1, "native-client", "runtime replacement keeps its original public peer spelling");
  source_is(accepted[1], 'R', "native-client", "runtime first byte is not consumed by external classification");
  if (check(write(accepted[1], "r", 1) == 1, "runtime accepted endpoint writes a reverse byte"))
    source_is(runtime, 'r', "old", "runtime peer retains its real byte and public source after external accept");
done:
  close_owned(&accepted[0]); close_owned(&accepted[1]); close_owned(&runtime);
  close_owned(&pipe_fds[0]); close_owned(&pipe_fds[1]);
  if (raw != UINTPTR_MAX) check(api.close_socket(raw) == 0, "close the owned native client");
  if (api.module) FreeLibrary(api.module);
  unlink("native-client"); unlink("native-moved");
}
#endif

int main(void) {
  char original[4096], directory[48];
  int bound = -1, transferred = -1, replacement = -1, client = -1;
  int carrier[2] = {-1, -1};
  int entered = 0, created = 0;
  if (!check(getcwd(original, sizeof(original)) != NULL, "capture original working directory")) goto done;
  snprintf(directory, sizeof(directory), "paths-%lu", (unsigned long)getpid());
  if (!check(mkdir(directory, 0700) == 0, "create private path fixture")) goto done;
  created = 1;
  if (!check(chdir(directory) == 0, "enter private path fixture")) goto done;
  entered = 1;
  if (!check(mkdir("a", 0700) == 0 && mkdir("b", 0700) == 0, "create distinct caller directories") ||
      !check(chdir("a") == 0, "bind in caller directory a")) goto done;
  bound = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(bound >= 0 && address_call(bound, "old", 1) == 0, "bind a real relative filesystem name")) goto done;
  name_is(bound, 0, "old", "bound name preserves original relative spelling");
  if (!check(socketpair(AF_UNIX, SOCK_STREAM, 0, carrier) == 0, "create an actual transfer carrier")) goto done;
  transferred = transfer(carrier[0], carrier[1], bound);
  if (transferred < 0) goto done;
  close_owned(&bound);
  if (!check(rename("old", "moved") == 0, "rename the bound file before listen")) goto done;
  replacement = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(replacement >= 0 && address_call(replacement, "old", 1) == 0 && listen(replacement, 2) == 0,
             "bind a separate replacement generation to the old name")) goto done;
  if (!check(chdir("../b") == 0, "change caller cwd before listening on the transferred descriptor") ||
      !check(listen(transferred, 2) == 0, "listen uses the captured bind identity after transfer and rename")) goto done;
  name_is(transferred, 0, "old", "transferred listener name survives cwd and filename changes");
  client = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(client >= 0 && address_call(client, "../a/moved", 0) == 0,
             "resolve connect relative to caller b, independently of broker cwd")) goto done;
  prove_connection(client, transferred, "old");
  close_owned(&client);
  client = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(client >= 0 && address_call(client, "../a/old", 0) == 0,
             "old pathname now selects its real replacement generation")) goto done;
  prove_connection(client, replacement, "old");
  close_owned(&client);
  prove_bound_generations(replacement);
#ifdef _WIN32
  // Keep native interoperability independent of an earlier failed accept:
  // a pending connection from that case must not become this case's peer.
  close_owned(&replacement);
  if (!check(chdir("../a") == 0 && unlink("old") == 0,
             "retire the bound-generation listener before native interoperability")) goto done;
  replacement = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(replacement >= 0 && address_call(replacement, "old", 1) == 0 && listen(replacement, 2) == 0 &&
             chdir("../b") == 0, "create an independent native-interoperability listener")) goto done;
  prove_native_clients(replacement);
#endif
  close_owned(&transferred);
  close_owned(&replacement);
  if (!check(chdir("../a") == 0, "return to original caller directory")) goto done;
  check(unlink("moved") == 0 && unlink("old") == 0, "remove the fixture's two socket files");
  bound = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(bound >= 0 && address_call(bound, "gone", 1) == 0 && unlink("gone") == 0,
             "unlink a real bound name before listen")) goto done;
  if (!check(chdir("../b") == 0, "change cwd after unlink") ||
      !check(listen(bound, 1) == 0, "unlinked bound socket can still become a listener")) goto done;
  name_is(bound, 0, "gone", "unlinked listener keeps the name it actually bound");
done:
  close_owned(&client);
  close_owned(&bound);
  close_owned(&transferred);
  close_owned(&replacement);
  close_owned(&carrier[0]);
  close_owned(&carrier[1]);
  if (entered) {
    check(chdir(original) == 0, "restore original cwd");
    char path[80];
    snprintf(path, sizeof(path), "%s/a/moved", directory); unlink(path);
    snprintf(path, sizeof(path), "%s/a/old", directory); unlink(path);
    snprintf(path, sizeof(path), "%s/a/gone", directory); unlink(path);
    snprintf(path, sizeof(path), "%s/a", directory); check(rmdir(path) == 0, "remove private directory a");
    snprintf(path, sizeof(path), "%s/b", directory); check(rmdir(path) == 0, "remove private directory b");
  }
  if (created) check(rmdir(directory) == 0, "remove private fixture directory");
  printf("canonical socket paths: %u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
