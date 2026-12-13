// Public AF_UNIX SO_LINGER contracts, on Linux or the real Gesher POSIX layer.
// No broker metadata or implementation state is inspected here. Linux creates
// a fresh accepted Unix socket (net/unix/af_unix.c, unix_stream_connect), so
// unlike TCP it does not inherit the listener's linger option. Disabling the
// option preserves its stored duration (net/core/sock.c, sock_setsockopt).
// Negative durations are printed as oracle observations: Linux's conversion
// has changed over time and its saturated value depends on kernel HZ. Their
// sharing and retention are still testable without assuming a kernel build.
#define _GNU_SOURCE 1
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int checks;
static int failures;

static void check(const char* what, int ok) {
  ++checks;
  printf("  %-72s %s\n", what, ok ? "ok" : "FAIL");
  fflush(stdout);
  if (!ok) ++failures;
}

static int set_linger(int fd, int on, int seconds) {
  const struct linger value = {on, seconds};
  return setsockopt(fd, SOL_SOCKET, SO_LINGER, &value, sizeof(value)) == 0;
}

static int get_linger(int fd, struct linger* value) {
  socklen_t size = sizeof(*value);
  memset(value, 0, sizeof(*value));
  return getsockopt(fd, SOL_SOCKET, SO_LINGER, value, &size) == 0 && size == sizeof(*value);
}

static int has_linger(int fd, int on, int seconds) {
  struct linger value;
  return get_linger(fd, &value) && value.l_onoff == on && value.l_linger == seconds;
}

static int has_address(int fd, int peer, const char* path) {
  struct sockaddr_un address;
  memset(&address, 0, sizeof(address));
  socklen_t size = sizeof(address);
  const int result = peer ? getpeername(fd, (struct sockaddr*)&address, &size)
                          : getsockname(fd, (struct sockaddr*)&address, &size);
  return result == 0 && size > sizeof(sa_family_t) && address.sun_family == AF_UNIX &&
         strcmp(address.sun_path, path) == 0;
}

static void value_contracts(int fd, int type) {
  const int alias = dup(fd);
  check("linger values: duplicate shares the socket", alias >= 0);
  if (alias < 0) return;
  check("linger values: positive duration is exact through the alias",
        set_linger(fd, 1, 7) && has_linger(alias, 1, 7));
  check("linger values: disabling retains the prior duration",
        set_linger(alias, 0, 13) && has_linger(fd, 0, 7));
  check("linger values: any nonzero enable value is reported as one",
        set_linger(fd, 2, 9) && has_linger(alias, 1, 9));
  check("linger values: INT_MAX is exact, without a one-second loss",
        set_linger(alias, 1, INT_MAX) && has_linger(fd, 1, INT_MAX));
  check("linger values: disabling also retains INT_MAX",
        set_linger(fd, 0, 0) && has_linger(alias, 0, INT_MAX));
  const int negatives[] = {-1, INT_MIN};
  for (size_t i = 0; i < sizeof(negatives) / sizeof(negatives[0]); ++i) {
    struct linger observed;
    const int set = set_linger(fd, 1, negatives[i]);
    const int got = set && get_linger(fd, &observed);
    char what[128];
    snprintf(what, sizeof(what), "linger values: negative %d is accepted and enabled", negatives[i]);
    check(what, got && observed.l_onoff == 1);
    if (got) {
      printf("LINGER_ORACLE type=%d input=%d on=%d seconds=%d\n", type, negatives[i],
             observed.l_onoff, observed.l_linger);
      snprintf(what, sizeof(what), "linger values: negative %d is shared exactly", negatives[i]);
      check(what, has_linger(alias, observed.l_onoff, observed.l_linger));
      snprintf(what, sizeof(what), "linger values: disabling retains negative %d's result", negatives[i]);
      check(what, set_linger(alias, 0, 3) && has_linger(fd, 0, observed.l_linger));
    }
  }
  check("linger values: a later zero duration replaces the old value",
        set_linger(alias, 1, 0) && has_linger(fd, 1, 0));
  check("linger values: closing one alias leaves the other usable", close(alias) == 0);
}

static void pair_contracts(int type, const char* name) {
  int sv[2] = {-1, -1};
  const int made = socketpair(AF_UNIX, type, 0, sv) == 0;
  check(name, made);
  if (!made) return;
  check("linger pair: both endpoints start disabled with zero duration",
        has_linger(sv[0], 0, 0) && has_linger(sv[1], 0, 0));
  value_contracts(sv[0], type);
  check("linger pair: the peer's option is independent", has_linger(sv[1], 0, 0));
  char byte = 0;
  check("linger pair: closing a linger-zero alias did not reset the stream",
        send(sv[0], "p", 1, MSG_NOSIGNAL) == 1 && recv(sv[1], &byte, 1, 0) == 1 && byte == 'p');
  close(sv[0]);
  close(sv[1]);
}

static void listener_contracts(int native_peer_name) {
  struct sockaddr_un address;
  memset(&address, 0, sizeof(address));
  address.sun_family = AF_UNIX;
  char bound[64], renamed[80];
  snprintf(bound, sizeof(bound), "gesher-linger-%ld.sock", (long)getpid());
  snprintf(renamed, sizeof(renamed), "%s.renamed", bound);
  strcpy(address.sun_path, bound);
  unlink(bound);
  unlink(renamed);
  int listener = socket(AF_UNIX, SOCK_STREAM, 0);
  int client = socket(AF_UNIX, SOCK_STREAM, 0);
  int accepted = -1;
  int alias = -1;
  const int made = listener >= 0 && client >= 0;
  check("linger listener: creates unconnected Unix sockets", made);
  if (!made) goto done;
  check("linger listener: pre-connect client and listener options are recorded",
        set_linger(listener, 1, 7) && set_linger(client, 1, 11));
  const int listening = bind(listener, (struct sockaddr*)&address, sizeof(address)) == 0 &&
                        listen(listener, 4) == 0;
  check("linger listener: binds and listens", listening);
  if (!listening) goto done;
  const int moved = rename(bound, renamed) == 0;
  check("linger listener: a live listener's path can be renamed", moved);
  if (!moved) goto done;
  strcpy(address.sun_path, renamed);
  const int connected = connect(client, (struct sockaddr*)&address, sizeof(address)) == 0;
  check("linger listener: connects through the renamed pathname before accept", connected);
  if (!connected) goto done;
  check("linger listener: its option can change while a connection is pending",
        set_linger(listener, 1, 9));
  accepted = accept(listener, NULL, NULL);
  check("linger listener: accepts the connection", accepted >= 0);
  if (accepted < 0) goto done;
  check("linger listener: listener retains its original bound address",
        has_address(listener, 0, bound));
  check("linger listener: accepted address retains the original bound name",
        has_address(accepted, 0, bound));
  check(native_peer_name ? "linger listener: native peer retains the renamed connect target"
                         : "linger listener: client peer retains the original bound name",
        has_address(client, 1, native_peer_name ? renamed : bound));
  check("linger listener: accepted Unix socket has fresh default linger",
        has_linger(accepted, 0, 0));
  check("linger listener: client retains its own pre-connect duration",
        has_linger(client, 1, 11));
  check("linger listener: accepted, listening and client options are independent",
        set_linger(accepted, 1, 13) && set_linger(listener, 0, 17) &&
            has_linger(accepted, 1, 13) && has_linger(listener, 0, 9) && has_linger(client, 1, 11));
  alias = dup(accepted);
  check("linger listener: an accepted alias shares subsequent changes",
        alias >= 0 && set_linger(alias, 1, 0) && has_linger(accepted, 1, 0));
  if (alias >= 0) {
    check("linger listener: closes an accepted alias", close(alias) == 0);
    alias = -1;
  }
  char byte = 0;
  check("linger listener: alias close preserves real bytes in both directions",
        send(client, "c", 1, MSG_NOSIGNAL) == 1 && recv(accepted, &byte, 1, 0) == 1 && byte == 'c' &&
            send(accepted, "a", 1, MSG_NOSIGNAL) == 1 && recv(client, &byte, 1, 0) == 1 && byte == 'a');
done:
  if (alias >= 0) close(alias);
  if (accepted >= 0) close(accepted);
  if (client >= 0) close(client);
  if (listener >= 0) close(listener);
  unlink(bound);
  unlink(renamed);
}

int main(int argc, char** argv) {
  const int pairs_only = argc == 2 && strcmp(argv[1], "--pairs-only") == 0;
  const int native_peer_name = argc == 2 && strcmp(argv[1], "--windows-native-peer-name") == 0;
#ifndef _WIN32
  if (native_peer_name) return 2;
#endif
  const char* broker = getenv("GESHER_BINDER");
  if (native_peer_name && broker != NULL && broker[0] != '\0') return 2;
  if (argc > 1 && !pairs_only && !native_peer_name) return 2;
  if (native_peer_name) puts("linger oracle: explicitly selected brokerless Windows native peer name");
  pair_contracts(SOCK_STREAM, "linger pair: creates a real AF_UNIX stream pair");
  pair_contracts(SOCK_DGRAM, "linger pair: creates a real AF_UNIX datagram pair");
  pair_contracts(SOCK_SEQPACKET, "linger pair: creates a real AF_UNIX sequenced pair");
  if (!pairs_only) listener_contracts(native_peer_name);
  printf("linger contracts%s: %d checks, %d failures\n", pairs_only ? " (socketpair only)" : "", checks, failures);
  return failures == 0 ? 0 : 1;
}
