// gesher-base: the Linux socket API (<sys/socket.h>), over the Winsock side
// in winsock.cc (see socket_internal.h). Only Linux's constants here.
#include <errno.h>
#include <limits.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <string>
#include <vector>

#include <gesher/inet.h>
#include <gesher/binder_endpoint.h>

#include <atomic>
#include <stdlib.h>

#include "internal.h"
#include "storage_policy.h"
#include "linux_socket.h"
#include "netlink_internal.h"
#include "socket_internal.h"
#include "socket_shared.h"
#include "record_lock_descriptors.h"
#include "../../binder/brokered_network.h"

namespace ws = gesher::ws;
using gesher::SocketFd;
using namespace gesher::sock;

// The credentials this process's AF_UNIX messages carry (ADR 0088): its pid
// (the Windows process id, as getpid) and the uid and gid it runs as.
ws::UnixCredentials gesher::ws::LocalCredentials() {
  UnixCredentials self;
  self.pid = static_cast<int32_t>(GetCurrentProcessId());
  self.uid = static_cast<uint32_t>(getuid());
  self.gid = static_cast<uint32_t>(getgid());
  return self;
}

namespace {

// The socket behind fd, or false with errno EBADF/ENOTSOCK.
bool Lookup(int fd, SocketFd* state) {
  if (gesher::LookupSocket(fd, state)) return true;
  errno = gesher::HandleFromFd(fd) == INVALID_HANDLE_VALUE ? EBADF : ENOTSOCK;
  return false;
}

int RegisterNew(ws::Socket s, bool nonblocking,
                const std::shared_ptr<ws::SocketDescription>& description = {},
                bool relay_eligible = true) {
  // A fresh accept does not inherit O_NONBLOCK on Linux. An imported canonical
  // endpoint already shares its native mode with every holder; replaying a
  // stale option snapshot here would overwrite a concurrent alias setter.
  if (!description && ws::SetNonBlocking(s, nonblocking) < 0) {
    int saved = errno;
    ws::Close(s, description, true);
    errno = saved;
    return -1;
  }
  SocketFd state;
  state.socket = s;
  state.initial_nonblocking = nonblocking;
  state.initial_relay_eligible = relay_eligible;
  state.description = description;
  const int fd = gesher::RegisterSocket(state);
  if (fd < 0 && description) {
    const int saved = errno;
    ws::Close(s, description, true);
    errno = saved;
  }
  return fd;
}

// An end of an AF_UNIX SOCK_SEQPACKET pair (N44): natively nonblocking for
// good, so that winsock.cc reads and writes whole records and waits itself;
// O_NONBLOCK stays the description's logical flag.
int RegisterSeqpacket(ws::Socket s, bool nonblocking) {
  if (ws::SetNonBlocking(s, true) < 0) {
    int saved = errno;
    ws::Close(s);
    errno = saved;
    return -1;
  }
  SocketFd state;
  state.socket = s;
  state.initial_nonblocking = nonblocking;
  state.initial_relay_eligible = false;
  const int fd = gesher::RegisterSocket(state);
  SocketFd end;
  if (fd >= 0 && gesher::LookupSocket(fd, &end)) end.description->native_nonblocking_datagram = true;
  return fd;
}

// Lifecycle controls invalidate a completed-refusal readiness classification
// before native mutation. Their lease is separate from finite poll metadata.
bool BeginControl(int fd, const SocketFd& state) {
  gesher::record_locks::DescriptorGuard descriptor_guard;
  SocketFd current;
  if (!gesher::LookupSocket(fd, &current) || current.description != state.description) return errno = EBADF, false;
  std::lock_guard<std::mutex> lock(state.description->error_mutex);
  if (state.description->connect_operation || state.description->legacy_connect_active) return errno = EALREADY, false;
  state.description->legacy_connect_active = true;
  state.description->refusal_generation = 0;
  return true;
}

int EndControl(const SocketFd& state, int result) {
  const int saved = errno;
  std::lock_guard<std::mutex> lock(state.description->error_mutex);
  state.description->legacy_connect_active = false;
  if (result == 0) state.description->state.store(ws::ConnectState::kInitial);
  errno = saved;
  return result;
}

struct ConnectCallerReferences {
  SocketFd* state;
  std::shared_ptr<ws::ConnectOperation>* operation;
};
void ReleaseCanceledConnectReferences(void* raw) {
  auto& caller = *static_cast<ConnectCallerReferences*>(raw);
  // Winpthreads deferred cancellation need not unwind C++ locals when this
  // target uses -fno-exceptions. Release ONLY the waiting caller's ownership;
  // the independent owner/description retain the issued native operation.
  caller.operation->reset();
  caller.state->description.reset();
}

struct SharedCallerReferences {
  SocketFd* state;
  ws::SocketOperationLease* lease;
};
void ReleaseSharedCaller(void* raw) {
  auto& caller = *static_cast<SharedCallerReferences*>(raw);
  caller.lease->Reset();
  caller.state->description.reset();
}

void ReleaseSocketControlCaller(void* raw) {
  static_cast<SocketFd*>(raw)->description.reset();
}

constexpr int kTypeFlags = SOCK_NONBLOCK | SOCK_CLOEXEC;

// An AF_UNIX name is a path (path.cc): the names under /dev and /proc are
// not files on Windows. Abstract names (a leading NUL) pass unchanged, and
// Winsock rejects them.
bool MapUnixPath(ws::Address* address, bool binding, bool absolute = false) {
  if (address->family != ws::Family::kUnix || address->data_len == 0 || address->data[0] == 0) {
    return true;
  }
  const char* name = reinterpret_cast<const char*>(address->data);
  std::string path(name, strnlen(name, address->data_len));
  std::wstring windows;
  switch (gesher::MapPath(path.c_str(), &windows)) {
    case gesher::PathKind::kFile: break;
    case gesher::PathKind::kMissing:
      return errno = ENOENT, false;
    default:
      return errno = binding ? EADDRINUSE : ECONNREFUSED, false;
  }
  if (absolute) {
    // A broker has a different process cwd. Resolve in the caller before
    // handing the native pathname to it; never change the broker's cwd.
    const DWORD needed = GetFullPathNameW(windows.c_str(), 0, nullptr, nullptr);
    if (!needed) return gesher::FailWithLastError(), false;
    std::wstring full(needed, L'\0');
    const DWORD length = GetFullPathNameW(windows.c_str(), needed, full.data(), nullptr);
    if (!length) return gesher::FailWithLastError(), false;
    if (length >= needed) return errno = ENAMETOOLONG, false;
    full.resize(length);
    windows = std::move(full);
  }
  if (!gesher::CheckExternalStorageAccess(
          windows, binding ? gesher::AccessKind::kWrite : gesher::AccessKind::kRead)) return false;
  std::string mapped = gesher::Narrow(windows.c_str());
  if (mapped.size() >= sizeof(sockaddr_un::sun_path)) return errno = ENAMETOOLONG, false;
  memset(address->data, 0, sizeof(address->data));
  memcpy(address->data, mapped.data(), mapped.size());
  address->data_len = mapped.size() + 1;
  return true;
}

// 1 supplies a canonical name, 0 permits native fallback, -1 is a definitive
// error. A broker operation can update the shared endpoint while a caller's
// duplicated Winsock provider context still reports unbound/unconnected.
int SharedUnixName(const std::shared_ptr<gesher::socket_shared::View>& view, bool peer,
                    ws::Address* address) {
  namespace shared = gesher::socket_shared;
  if (!view || view->Data()->native_family != shared::kNativeUnix) return 0;
  gesher::socket_shared::Gate gate(view);
  if (gate.Error() != ERROR_SUCCESS) return errno = gesher::ErrnoFromWin32(gate.Error()), -1;
  const auto* state = view->Data();
  if (peer) {
    const auto phase = static_cast<shared::Phase>(shared::Read(&state->phase));
    const bool byte_only_connected = phase == shared::Phase::kUnmanaged &&
        (shared::Read(&state->io_flags) & shared::kByteOnlyConnected) != 0;
    // The listener's proposed name is recorded before native connect. It
    // becomes a peer only after the actual connection has been established.
    if (phase != shared::Phase::kConnected && !byte_only_connected)
      return phase == shared::Phase::kUnmanaged ? 0 : (errno = ENOTCONN, -1);
  }
  const uint64_t encoded = gesher::socket_shared::Read(peer ? &state->peer_name_size : &state->local_name_size);
  if (!encoded) return 0;
  if (encoded > sizeof(state->local_name) + 1) return errno = EIO, -1;
  *address = {ws::Family::kUnix};
  address->data_len = static_cast<size_t>(encoded - 1);
  if (address->data_len) memcpy(address->data, peer ? state->peer_name : state->local_name, address->data_len);
  return 1;
}

// An end of an AF_UNIX socketpair (ADR 0088; a SOCK_SEQPACKET end, N44, is
// also a datagram pair): unnamed, whatever its loopback transport is called.
bool IsUnixPairEnd(const ws::SocketDescription& description) {
  return description.unix_datagram_pair.load() || description.unix_stream_pair.load() ||
         description.unix_seqpacket_pair.load();
}

// An end whose SO_LINGER Gesher keeps in its description (unix_linger), never
// on the native socket: Linux records it, and an AF_UNIX close neither
// lingers nor resets. On the native socket it would make the close of any
// one handle of the end (another process's, the descriptor broker's) linger
// or reset the connection for every holder.
bool RecordsLinger(const ws::SocketDescription& description) {
  return (description.shared && (description.shared->Flags() & gesher::socket_shared::kVirtualLinger) != 0) ||
         IsUnixPairEnd(description) || description.unix_named_stream.load();
}

}  // namespace

// Android's INTERNET permission (<gesher/inet.h>): -1 until first asked, then 0 or 1.
static std::atomic<int> g_inet_allowed{-1};
// The kernel token is immutable for this process (including native fork).
// A guest environment flag cannot add an absent Android INTERNET capability.
static std::atomic<int> g_token_inet_allowed{-1};

namespace gesher {
int ConnectWithObserver(int fd, const void* raw, uint32_t length, ConnectObserver observer, void* context) {
  SocketFd state;
  if (!Lookup(fd, &state)) return -1;
  if (state.description->netlink) {
    return gesher::NetlinkConnect(*state.description->netlink, raw, length);
  }
  ws::Address address;
  if (!ToAddress(static_cast<const sockaddr*>(raw), length, &address)) return -1;
  const bool managed_unix = state.description->shared && address.family == ws::Family::kUnix &&
      address.data_len != 0 && address.data[0] != 0 && gesher::ManagedUnixAvailable();
  if (!MapUnixPath(&address, false, managed_unix)) return -1;
  if (ws::HasDatagramRelay(state.description)) {
    int result, error;
    std::shared_ptr<ws::ConnectOperation> unused;
    ConnectCallerReferences references{&state, &unused};
    pthread_cleanup_push(ReleaseCanceledConnectReferences, &references);
    result = ws::DatagramConnect(address, state.description);
    error = errno;
    pthread_cleanup_pop(0);
    if (observer) observer(state.socket, result, error, context);
    errno = error; return result;
  }
  if (ws::HasLoopbackRelay(state.description)) {
    record_locks::DescriptorGuard descriptor_guard;
    SocketFd current;
    if (!LookupSocket(fd, &current) || current.description != state.description) return errno = EBADF, -1;
    if (address.family == ws::Family::kUnspec) return ws::DisconnectLoopbackRelay(state.socket, state.description);
    const auto connection = state.description->state.load();
    if (connection == ws::ConnectState::kConnecting) return errno = EALREADY, -1;
    if (connection == ws::ConnectState::kConnected) return errno = EISCONN, -1;
    if (ws::DisconnectLoopbackRelay(state.socket, state.description) < 0) return -1;
  }
  // Namespace IPC may wait for a bounded broker response. Do it without any
  // descriptor/native-call lock, then revalidate the exact fd description.
  if (!observer && state.description->relay_eligible && ws::IsLoopbackRelayTarget(address) &&
      !binder_endpoint::LoopbackUsesNativeNamespace()) {
    int admitted;
    {
      record_locks::DescriptorGuard descriptor_guard;
      SocketFd current;
      if (!LookupSocket(fd, &current) || current.description != state.description) return errno = EBADF, -1;
      admitted = ws::StartLoopbackRelay(state.socket, address, state.description);
    }
    if (admitted < 0) return -1;
    if (admitted > 0) {
      int result, saved;
      // Match native connect cancellation: the caller releases its snapshot;
      // the descriptor retains the independently progressing real operation.
      std::shared_ptr<ws::ConnectOperation> unused;
      ConnectCallerReferences references{&state, &unused};
      pthread_cleanup_push(ReleaseCanceledConnectReferences, &references);
      result = ws::AwaitLoopbackRelay(state.description, state.description->nonblocking.load());
      saved = errno;
      pthread_cleanup_pop(0);
      errno = saved;
      return result;
    }
  }
  if (managed_unix) {
    if (observer != nullptr) return errno = EOPNOTSUPP, -1;
    bool managed = false;
    const int result = ws::ConnectShared(state.socket, address, state.description, &managed);
    if (managed || result < 0) {
      return result;
    }
    // External native listener: continue without an untracked hidden bind.
  }
  if (state.description->provider == ws::Provider::kNativeIpv4Tcp && address.family == ws::Family::kInet) {
    std::shared_ptr<ws::ConnectOperation> operation;
    bool nonblocking;
    {
      record_locks::DescriptorGuard descriptor_guard;
      SocketFd current;
      if (!LookupSocket(fd, &current) || current.description != state.description) return errno = EBADF, -1;
      // This transaction fixes logical call behavior, never the native socket
      // mode. ConnectEx itself cannot become blocking during F_SETFL/FIONBIO.
      nonblocking = current.description->nonblocking.load();
      operation = ws::StartConnect(current.socket, address, current.description);
    }
    if (!operation) return -1;
    int answer, final_error;
    ConnectCallerReferences references{&state, &operation};
    pthread_cleanup_push(ReleaseCanceledConnectReferences, &references);
    // The optional private observer sees real submission before a logical
    // blocking caller waits. It owns no native context and holds no locks.
    const int result = ws::AwaitConnect(operation, observer ? true : nonblocking);
    const int saved = errno;
    if (observer) observer(state.socket, result, saved, context);
    if (!nonblocking && result < 0 && saved == EINPROGRESS) {
      answer = ws::AwaitConnect(operation, false);
      final_error = errno;
    } else {
      answer = result;
      final_error = saved;
    }
    pthread_cleanup_pop(0);
    errno = final_error;
    return answer;
  }
  // Non-TCP and AF_UNSPEC retain their native behavior. They do not create
  // an owned TCP completion token or qualify terminal-refusal filtering.
  uint64_t generation;
  ws::ConnectState previous_state;
  {
    record_locks::DescriptorGuard descriptor_guard;
    SocketFd current;
    if (!LookupSocket(fd, &current) || current.description != state.description) return errno = EBADF, -1;
    std::lock_guard<std::mutex> lock(state.description->error_mutex);
    if (state.description->connect_operation || state.description->legacy_connect_active) return errno = EALREADY, -1;
    if (state.description->connect_generation == UINT64_MAX) return errno = EOVERFLOW, -1;
    generation = ++state.description->connect_generation;
    previous_state = state.description->state.load();
    state.description->legacy_connect_active = true;
    state.description->refusal_generation = 0;
    state.description->connect_error = 0;
  }
  struct Observation { ws::Socket socket; ConnectObserver observer; void* context; } observation{state.socket, observer, context};
  void (*before)(void*) = [](void* raw) {
    auto& o = *static_cast<Observation*>(raw);
    o.observer(o.socket, -2, 0, o.context);  // immutable private pre-native dependency
  };
  const int result = ws::ConnectLegacy(state.socket, address, state.description, observer ? before : nullptr, &observation);
  const int saved = errno;
  {
    std::lock_guard<std::mutex> lock(state.description->error_mutex);
    state.description->legacy_connect_active = false;
    if (state.description->connect_generation == generation) {
      const bool pending = saved == EINPROGRESS || saved == EALREADY || saved == EINTR;
      const ws::ConnectState completed = address.family == ws::Family::kUnspec ? ws::ConnectState::kInitial : ws::ConnectState::kConnected;
      state.description->state.store(result == 0 ? completed : pending ? ws::ConnectState::kConnecting : previous_state);
    }
  }
  if (observer) observer(state.socket, result, saved, context);
  errno = saved;
  return result;
}
}  // namespace gesher

extern "C" {

void gesher_set_inet_allowed(int allowed) { g_inet_allowed = allowed ? 1 : 0; }

int gesher_inet_allowed(void) {
  int allowed = g_inet_allowed;
  if (allowed < 0) {
    const char* env = getenv("GESHER_INET");
    allowed = env != nullptr && strcmp(env, "0") == 0 ? 0 : 1;
    int expected = -1;
    g_inet_allowed.compare_exchange_strong(expected, allowed);
    allowed = g_inet_allowed;
  }
  if (!allowed) return 0;
  int kernel = g_token_inet_allowed.load();
  if (kernel < 0) {
    HANDLE token = nullptr;
    DWORD container = 0, bytes = 0;
    bool inspected = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) != FALSE;
    if (inspected) {
      inspected = GetTokenInformation(token, TokenIsAppContainer, &container, sizeof(container), &bytes) != FALSE;
      CloseHandle(token);
    }
    kernel = inspected && (!container || gesher::network_broker::HasInternetCapabilities(GetCurrentProcess())) ? 1 : 0;
    int expected = -1;
    g_token_inet_allowed.compare_exchange_strong(expected, kernel);
    kernel = g_token_inet_allowed.load();
  }
  return kernel;
}

int gesher_bind_socket_interface(int fd, uint32_t if_index) {
  SocketFd state;
  if (!Lookup(fd, &state)) return errno;
  if (state.description->netlink) return EOPNOTSUPP;
  if (ws::HasDatagramRelay(state.description))
    return ws::DatagramInterface(true, &if_index, state.description) == 0 ? 0 : errno;
  if (ws::HasLoopbackRelay(state.description)) return EOPNOTSUPP;
  return ws::BindInterface(state.socket, if_index) == 0 ? 0 : errno;
}

int gesher_socket_interface(int fd, uint32_t* if_index) {
  if (if_index == nullptr) return EINVAL;
  SocketFd state;
  if (!Lookup(fd, &state)) return errno;
  if (state.description->netlink) return EOPNOTSUPP;
  if (ws::HasDatagramRelay(state.description))
    return ws::DatagramInterface(false, if_index, state.description) == 0 ? 0 : errno;
  return ws::BoundInterface(state.socket, if_index) == 0 ? 0 : errno;
}

int gesher_set_process_interface(uint32_t if_index) {
  return ws::SetProcessInterface(if_index) == 0 ? 0 : errno;
}

uint32_t gesher_process_interface(void) { return ws::ProcessInterface(); }

int socket(int domain, int type, int protocol) {
  if (!ws::Startup()) return -1;
  if (domain == AF_NETLINK) {
    const int base_type = type & ~kTypeFlags;
    if (base_type != SOCK_RAW && base_type != SOCK_DGRAM) {
      return errno = (base_type == SOCK_STREAM || base_type == SOCK_SEQPACKET ||
                      base_type == SOCK_RDM || base_type == SOCK_PACKET)
                         ? ESOCKTNOSUPPORT
                         : EINVAL,
             -1;
    }
    if (protocol != NETLINK_ROUTE) return errno = EPROTONOSUPPORT, -1;
    return gesher::RegisterNetlinkSocket((type & SOCK_NONBLOCK) != 0, base_type);
  }
  ws::Family family = ToFamily(domain);
  if (family == ws::Family::kOther || family == ws::Family::kUnspec) {
    return errno = EAFNOSUPPORT, -1;
  }
  if ((family == ws::Family::kInet || family == ws::Family::kInet6) && !gesher_inet_allowed()) {
    return errno = EACCES, -1;  // no INTERNET permission: no inet group
  }
  ws::Type ws_type = ToType(type & ~kTypeFlags);
  if (ws_type == ws::Type::kOther) return errno = EINVAL, -1;
  // Sockets are never inherited by child processes, so SOCK_CLOEXEC holds
  // either way.
  ws::Socket s = ws::Open(family, ws_type, protocol);
  if (s == ws::kInvalidSocket) return -1;
  const int fd = RegisterNew(s, (type & SOCK_NONBLOCK) != 0);
  if (fd >= 0 && (family == ws::Family::kInet || family == ws::Family::kInet6) &&
      ((ws_type == ws::Type::kDgram && (protocol == 0 || protocol == IPPROTO_UDP)) ||
       (ws_type == ws::Type::kStream && (protocol == 0 || protocol == IPPROTO_TCP)))) {
    SocketFd state;
    if (!gesher::LookupSocket(fd, &state) ||
        ws::StartDatagramRelay(s, family, state.description, ws_type == ws::Type::kStream) < 0) {
      const int error = errno; close(fd); return errno = error, -1;
    }
  }
  return fd;
}

// Windows has no socketpair: this connects two loopback TCP (or UDP)
// sockets, as other ports do. The peer must be the socket just connected,
// so another local process cannot slip in between listen and accept.
// An AF_UNIX SOCK_SEQPACKET pair (Android's InputChannel, docs/input.md) is
// a TCP pair too, carrying framed records (winsock.cc's UnixRecordHeader):
// reliable and ordered, a full peer blocks or fails the sender with EAGAIN,
// and a closed peer is end of file and EPIPE.
int socketpair(int domain, int type, int protocol, int fds[2]) {
  if (!ws::Startup()) return -1;
  if (domain != AF_UNIX && domain != AF_INET) return errno = EAFNOSUPPORT, -1;
  if (protocol != 0) return errno = EPROTONOSUPPORT, -1;
  ws::Type ws_type = ToType(type & ~kTypeFlags);
  const bool seqpacket = ws_type == ws::Type::kSeqpacket && domain == AF_UNIX;
  if (seqpacket) ws_type = ws::Type::kStream;
  if (ws_type != ws::Type::kStream && ws_type != ws::Type::kDgram) return errno = EOPNOTSUPP, -1;

  sockaddr_in loopback = {};
  loopback.sin_family = AF_INET;
  loopback.sin_addr.s_addr = __builtin_bswap32(0x7F000001);  // 127.0.0.1
  ws::Address any;
  ToAddress(reinterpret_cast<sockaddr*>(&loopback), sizeof(loopback), &any);

  ws::Socket a = ws::kInvalidSocket, b = ws::kInvalidSocket, listener = ws::kInvalidSocket;
  auto fail = [&]() {
    int saved = errno;
    if (a != ws::kInvalidSocket) ws::Close(a);
    if (b != ws::kInvalidSocket) ws::Close(b);
    if (listener != ws::kInvalidSocket) ws::Close(listener);
    errno = saved;
    return -1;
  };
  ws::Address a_name, b_name;
  const bool protected_pair = domain == AF_UNIX && gesher::binder_endpoint::UsesProtectedIpc();
  if (protected_pair) {
    a = ws::Open(ws::Family::kInet, ws_type, 0, false);
    if (a == ws::kInvalidSocket) return fail();
    b = ws::Open(ws::Family::kInet, ws_type, 0, false);
    if (b == ws::kInvalidSocket) return fail();
    const int error = gesher::binder_endpoint::CreateLocalPair(
        reinterpret_cast<HANDLE>(a), reinterpret_cast<HANDLE>(b),
        seqpacket ? 3u : ws_type == ws::Type::kStream ? 1u : 2u);
    if (error) { errno = error; return fail(); }
  } else if (ws_type == ws::Type::kStream) {
    listener = ws::Open(ws::Family::kInet, ws::Type::kStream, 0, false);
    ws::Address listen_name;
    if (listener == ws::kInvalidSocket ||
        (seqpacket && ws::ConfigureUnixSeqpacket(listener) < 0) || ws::Bind(listener, any) < 0 ||
        ws::Listen(listener, 1) < 0 || ws::GetSockName(listener, &listen_name) < 0) {
      return fail();
    }
    a = ws::Open(ws::Family::kInet, ws::Type::kStream, 0, false);
    if (a == ws::kInvalidSocket || (seqpacket && ws::ConfigureUnixSeqpacket(a) < 0) ||
        ws::Connect(a, listen_name) < 0 ||
        ws::GetSockName(a, &a_name) < 0) {
      return fail();
    }
    // Another local process can connect to the listener first: refuse such a
    // connection and keep accepting until our own socket's arrives (bounded).
    for (int attempt = 0;; ++attempt) {
      ws::Address peer;
      b = ws::Accept(listener, &peer);
      if (b == ws::kInvalidSocket) return fail();
      if (peer.data_len == a_name.data_len && memcmp(peer.data, a_name.data, peer.data_len) == 0) break;
      ws::Close(b);
      b = ws::kInvalidSocket;
      if (attempt == 7) {
        errno = ECONNABORTED;
        return fail();
      }
    }
    if (seqpacket && ws::ConfigureUnixSeqpacket(b) < 0) return fail();
    ws::Close(listener);
    listener = ws::kInvalidSocket;
  } else {
    a = ws::Open(ws::Family::kInet, ws::Type::kDgram, 0, false);
    b = ws::Open(ws::Family::kInet, ws::Type::kDgram, 0, false);
    if (a == ws::kInvalidSocket || b == ws::kInvalidSocket || ws::Bind(a, any) < 0 ||
        ws::Bind(b, any) < 0 || ws::GetSockName(a, &a_name) < 0 ||
        ws::GetSockName(b, &b_name) < 0 || ws::Connect(a, b_name) < 0 ||
        ws::Connect(b, a_name) < 0) {
      return fail();
    }
  }
  bool nonblocking = (type & SOCK_NONBLOCK) != 0;
  int fd_a = seqpacket ? RegisterSeqpacket(a, nonblocking) : RegisterNew(a, nonblocking);
  a = ws::kInvalidSocket;  // owned by the fd table, or closed
  if (fd_a < 0) return fail();
  int fd_b = seqpacket ? RegisterSeqpacket(b, nonblocking) : RegisterNew(b, nonblocking);
  b = ws::kInvalidSocket;
  if (fd_b < 0) {
    int saved = errno;
    close(fd_a);
    errno = saved;
    return -1;
  }
  // AF_UNIX (ADR 0088): SO_PEERCRED of both ends is the process that made the
  // pair, as on Linux; datagram pairs frame each datagram with credentials.
  if (domain == AF_UNIX) {
    const ws::UnixCredentials self = ws::LocalCredentials();
    for (int fd : {fd_a, fd_b}) {
      SocketFd end;
      if (!gesher::LookupSocket(fd, &end)) continue;
      end.description->has_peer_credentials = true;
      end.description->peer_pid = self.pid;
      end.description->peer_uid = self.uid;
      end.description->peer_gid = self.gid;
      end.description->unix_datagram_pair.store(ws_type == ws::Type::kDgram || seqpacket);
      end.description->unix_stream_pair.store(ws_type == ws::Type::kStream && !seqpacket);
      end.description->unix_seqpacket_pair.store(seqpacket);
      if (protected_pair) {
        if (ws::AttachLocalRelay(end.socket, end.description, false) < 0) {
          const int error = errno; close(fd_a); close(fd_b); return errno = error, -1;
        }
      } else if (!ws::InitializeSharedSocket(end.socket, *end.description, true)) {
        const int saved = errno;
        close(fd_a);
        close(fd_b);
        return errno = saved, -1;
      }
    }
    SocketFd first, second;
    if (!protected_pair && gesher::UnixRightsAvailable() &&
        (!gesher::LookupSocket(fd_a, &first) || !gesher::LookupSocket(fd_b, &second) ||
         gesher::RegisterSharedSocketPair(first, second) < 0)) {
      const int saved = errno;
      close(fd_a);
      close(fd_b);
      return errno = saved, -1;
    }
  }
  fds[0] = fd_a;
  fds[1] = fd_b;
  return 0;
}

int bind(int fd, const struct sockaddr* addr, socklen_t len) {
  SocketFd state;
  if (!Lookup(fd, &state)) return -1;
  if (state.description->netlink) {
    return gesher::NetlinkBind(*state.description->netlink, addr, len);
  }
  ws::Address address;
  if (!ToAddress(addr, len, &address)) return -1;
  const ws::Address public_name = address;
  const bool managed_unix = state.description->shared && address.family == ws::Family::kUnix &&
      state.description->shared->Data()->native_type == gesher::socket_shared::kNativeStream &&
      address.data_len != 0 && address.data[0] != 0 && gesher::ManagedUnixAvailable();
  if (!MapUnixPath(&address, true, managed_unix)) return -1;
  if (managed_unix) {
    int result;
    pthread_cleanup_push(ReleaseSocketControlCaller, &state);
    result = gesher::ManagedSocketBind(state, address, public_name);
    pthread_cleanup_pop(0);
    return result;
  }
  if (ws::HasDatagramRelay(state.description)) return ws::DatagramBind(address, state.description);
  if (state.description->provider == ws::Provider::kOther) return ws::Bind(state.socket, address);
  if (!BeginControl(fd, state)) return -1;
  return EndControl(state, ws::Bind(state.socket, address, state.description));
}

int connect(int fd, const struct sockaddr* addr, socklen_t len) {
  return gesher::ConnectWithObserver(fd, addr, len, nullptr, nullptr);
}

int listen(int fd, int backlog) {
  SocketFd state;
  if (!Lookup(fd, &state)) return -1;
  if (state.description->netlink) return errno = EOPNOTSUPP, -1;
  if (ws::HasDatagramRelay(state.description)) return ws::RetainedListen(backlog, state.description);
  if (state.description->shared &&
      state.description->shared->Data()->native_family == gesher::socket_shared::kNativeUnix &&
      gesher::ManagedUnixAvailable()) {
    int result;
    pthread_cleanup_push(ReleaseSocketControlCaller, &state);
    result = gesher::ManagedSocketListen(state, backlog);
    pthread_cleanup_pop(0);
    return result;
  }
  if (state.description->provider == ws::Provider::kOther) return ws::Listen(state.socket, backlog);
  if (!BeginControl(fd, state)) return -1;
  return EndControl(state, ws::Listen(state.socket, backlog, state.description));
}

int accept4(int fd, struct sockaddr* addr, socklen_t* len, int flags) {
  if ((flags & ~kTypeFlags) != 0) return errno = EINVAL, -1;
  SocketFd state;
  if (!Lookup(fd, &state)) return -1;
  if (state.description->netlink) return errno = EOPNOTSUPP, -1;
  if (state.description->shared &&
      gesher::socket_shared::Read(&state.description->shared->Data()->role) ==
          static_cast<uint64_t>(gesher::socket_shared::Role::kListener)) {
    ws::SocketOperationLease lease(state.description);
    if (lease.Error() != 0) return errno = lease.Error(), -1;
    const bool nonblocking = state.description->nonblocking.load();
    int timeout = 0;
    if (!nonblocking && ws::GetOption(state.socket, ws::Option::kRcvTimeo, &timeout) < 0) return -1;
    const uint64_t deadline = timeout > 0 ? GetTickCount64() + static_cast<uint64_t>(timeout) : UINT64_MAX;
    uintptr_t accepted = ws::kInvalidSocket, section = 0;
    uint64_t gate = 0;
    ws::Address peer;
    int error = 0;
    SharedCallerReferences references{&state, &lease};
    pthread_cleanup_push(ReleaseSharedCaller, &references);
    for (;;) {
      pthread_testcancel();
      {
        std::lock_guard<std::mutex> native(state.description->error_mutex);
        if (state.description->native_closed || state.description->native_closing) { error = EBADF; break; }
      }
      if (gesher::ManagedSocketAccept(state, &accepted, &gate, &section, &peer) == 0) break;
      error = errno;
      if (error != EAGAIN || nonblocking || GetTickCount64() >= deadline) break;
      ws::PollEntry entry{state.socket, ws::kPollIn, 0, state.description};
      const int wait = static_cast<int>(std::min<uint64_t>(10, deadline - GetTickCount64()));
      if (ws::Poll(&entry, 1, wait) < 0) { error = errno; break; }
    }
    pthread_cleanup_pop(0);
    if (accepted == ws::kInvalidSocket) return errno = error, -1;
    const int result = gesher::AdoptSocket(accepted, gate, section);
    if (result < 0) return -1;
    SocketFd end;
    if (!gesher::LookupSocket(result, &end) ||
        ws::SetLogicalNonblocking(end.socket, *end.description, (flags & SOCK_NONBLOCK) != 0) < 0) {
      const int saved = errno;
      close(result);
      return errno = saved, -1;
    }
    state.description->edge_consumed.fetch_add(1, std::memory_order_relaxed);
    if (gesher::IsHiddenUnixName(peer)) peer = {ws::Family::kUnix};
    FromAddress(peer, addr, len);
    return result;
  }
  ws::Address peer;
  const bool retained = ws::HasDatagramRelay(state.description);
  ws::Socket s;
  std::shared_ptr<ws::ConnectOperation> unused;
  ConnectCallerReferences references{&state, &unused};
  pthread_cleanup_push(ReleaseCanceledConnectReferences, &references);
  s = retained ? ws::RetainedAccept(state.socket, &peer, state.description) : ws::Accept(state.socket, &peer);
  pthread_cleanup_pop(0);
  if (s == ws::kInvalidSocket) return -1;
  // A connection taken off the listener, for edge-triggered epoll (epoll_progress.cc).
  state.description->edge_consumed.fetch_add(1, std::memory_order_relaxed);
  // A Gesher client's hidden name (BindHiddenName): a named stream end whose
  // peer is unnamed, as on Linux.
  const bool named = gesher::IsHiddenUnixName(peer);
  if (named) peer = {ws::Family::kUnix};
  FromAddress(peer, addr, len);
  const int accepted = RegisterNew(s, (flags & SOCK_NONBLOCK) != 0);
  if (accepted >= 0 && retained) {
    SocketFd child;
    if (!gesher::LookupSocket(accepted, &child) || ws::AttachDatagramRelay(s, child.description) < 0) {
      const int error = errno; close(accepted); return errno = error, -1;
    }
    if (flags & SOCK_NONBLOCK) {
      bool on = true;
      if (ws::RetainedNonblocking(true, &on, child.description) < 0) {
        const int error = errno; close(accepted); return errno = error, -1;
      }
    }
  }
  return accepted;
}

int accept(int fd, struct sockaddr* addr, socklen_t* len) { return accept4(fd, addr, len, 0); }

static int NetlinkName(gesher::NetlinkState& state, sockaddr* addr, socklen_t* len, bool peer) {
  if (len == nullptr) return errno = EFAULT, -1;
  socklen_t capacity = 0;
  if (!ws::CopyFromUser(&capacity, len, sizeof(capacity))) return errno = EFAULT, -1;
  uint32_t actual = static_cast<uint32_t>(capacity);
  if (gesher::NetlinkGetName(state, addr, &actual, peer) < 0) return -1;
  const socklen_t out_len = static_cast<socklen_t>(actual);
  return ws::CopyToUser(len, &out_len, sizeof(out_len)) ? 0 : (errno = EFAULT, -1);
}

static int WriteSocketName(const ws::Address& address, sockaddr* addr, socklen_t* len) {
  socklen_t capacity = 0;
  if (!ws::CopyFromUser(&capacity, len, sizeof(capacity))) return errno = EFAULT, -1;
  if (static_cast<int32_t>(capacity) < 0) return errno = EINVAL, -1;
  sockaddr_storage local{};
  socklen_t actual = sizeof(local);
  FromAddress(address, reinterpret_cast<sockaddr*>(&local), &actual);
  const size_t copied = capacity < actual ? capacity : actual;
  if (!ws::CopyToUser(addr, &local, copied) || !ws::CopyToUser(len, &actual, sizeof(actual)))
    return errno = EFAULT, -1;
  return 0;
}

int getsockname(int fd, struct sockaddr* addr, socklen_t* len) {
  SocketFd state;
  if (!Lookup(fd, &state)) return -1;
  if (state.description->netlink) return NetlinkName(*state.description->netlink, addr, len, false);
  {
    std::lock_guard<std::mutex> native(state.description->error_mutex);
    if (state.description->native_closed || state.description->native_closing) return errno = EBADF, -1;
  }
  ws::Address address;
  const int canonical = SharedUnixName(state.description->shared, false, &address);
  if (canonical < 0 || (canonical == 0 && ws::GetSockName(state.socket, &address, state.description) < 0)) return -1;
  // An unnamed AF_UNIX socketpair end (ADR 0088, N44), not its loopback
  // transport; a client's hidden name (BindHiddenName) is no name either.
  if (IsUnixPairEnd(*state.description) || gesher::IsHiddenUnixName(address)) address = {ws::Family::kUnix};
  return WriteSocketName(address, addr, len);
}

int getpeername(int fd, struct sockaddr* addr, socklen_t* len) {
  SocketFd state;
  if (!Lookup(fd, &state)) return -1;
  if (state.description->netlink) return NetlinkName(*state.description->netlink, addr, len, true);
  {
    std::lock_guard<std::mutex> native(state.description->error_mutex);
    if (state.description->native_closed || state.description->native_closing) return errno = EBADF, -1;
  }
  ws::Address address;
  const int canonical = SharedUnixName(state.description->shared, true, &address);
  if (canonical < 0 || (canonical == 0 && ws::GetPeerName(state.socket, &address, state.description) < 0)) return -1;
  if (IsUnixPairEnd(*state.description) || gesher::IsHiddenUnixName(address)) address = {ws::Family::kUnix};
  return WriteSocketName(address, addr, len);
}

int shutdown(int fd, int how) {
  SocketFd state;
  if (!Lookup(fd, &state)) return -1;
  if (state.description->netlink) return errno = EOPNOTSUPP, -1;
  if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR) return errno = EINVAL, -1;
  if (state.description->shared) {
    bool managed;
    {
      gesher::socket_shared::Gate gate(state.description->shared);
      if (gate.Error() != ERROR_SUCCESS) return errno = gesher::ErrnoFromWin32(gate.Error()), -1;
      std::lock_guard<std::mutex> native(state.description->error_mutex);
      if (state.description->native_closed || state.description->native_closing) return errno = EBADF, -1;
      managed = gesher::socket_shared::Read(&state.description->shared->Data()->phase) !=
          static_cast<uint64_t>(gesher::socket_shared::Phase::kUnmanaged);
      if (managed && gesher::socket_shared::Read(&state.description->shared->Data()->role) ==
            static_cast<uint64_t>(gesher::socket_shared::Role::kBound) &&
          (state.description->shared->Flags() & gesher::socket_shared::kNamedStream) == 0)
        return errno = ENOTCONN, -1;
      const auto* shared = state.description->shared->Data();
      if (!managed && shared->native_family == gesher::socket_shared::kNativeUnix &&
          shared->native_type == gesher::socket_shared::kNativeStream &&
          gesher::socket_shared::Read(&shared->role) ==
              static_cast<uint64_t>(gesher::socket_shared::Role::kBound) &&
          (gesher::socket_shared::Read(&shared->io_flags) & gesher::socket_shared::kByteOnlyConnected) != 0)
        managed = true;
      if (!managed && !state.description->unix_seqpacket_pair.load()) {
        return ws::Shutdown(state.socket, how != SHUT_WR, how != SHUT_RD);
      }
    }
    if (managed) {
      std::shared_ptr<gesher::SocketTransferPin> pin;
      if (gesher::PinSocketTransfer(state, &pin) < 0) return -1;
      struct Caller { SocketFd* state; std::shared_ptr<gesher::SocketTransferPin>* pin; } caller{&state, &pin};
      auto cleanup = [](void* raw) {
        auto& saved = *static_cast<Caller*>(raw);
        saved.pin->reset();
        saved.state->description.reset();
      };
      int result = -1, error = 0;
      pthread_cleanup_push(cleanup, &caller);
      pthread_testcancel();
      {
        std::lock_guard<std::mutex> native(state.description->error_mutex);
        if (state.description->native_closed || state.description->native_closing) error = EBADF;
      }
      if (!error) {
        // Only the private pre-native gate-busy status is retried inside the
        // captured control request. A native EAGAIN or lost reply is final.
        result = gesher::ManagedSocketShutdown(pin, how != SHUT_WR, how != SHUT_RD);
        error = errno;
      }
      pthread_cleanup_pop(0);
      errno = error;
      return result;
    }
  }
  if (state.description->unix_seqpacket_pair.load()) {
    return ws::UnixSeqpacketShutdown(state.socket, *state.description, how != SHUT_WR, how != SHUT_RD);
  }
  return ws::Shutdown(state.socket, how != SHUT_WR, how != SHUT_RD, state.description);
}

}  // extern "C"

namespace {

// Linux message flags to the neutral ones. MSG_NOSIGNAL needs nothing (there
// is no SIGPIPE), and the flags only meaningful to Linux are ignored.
int ToMsgFlags(int flags) {
  int result = 0;
  if (flags & MSG_OOB) result |= ws::kMsgOob;
  if (flags & MSG_PEEK) result |= ws::kMsgPeek;
  if (flags & MSG_DONTROUTE) result |= ws::kMsgDontRoute;
  if (flags & MSG_WAITALL) result |= ws::kMsgWaitAll;
  if (flags & MSG_TRUNC) result |= ws::kMsgTrunc;
  if (flags & MSG_CMSG_CLOEXEC) result |= ws::kMsgCmsgCloexec;
  return result;
}

// MSG_DONTWAIT on a blocking socket: fail with EAGAIN unless the socket is
// ready now. (Another thread may still take the data first.)
bool WouldBlock(const SocketFd& state, int flags, int event) {
  if (ws::NativeNonblocking(*state.description)) return false;
  if ((flags & MSG_DONTWAIT) == 0 || state.description->nonblocking.load()) return false;
  ws::PollEntry entry = {state.socket, event, 0, state.description};
  if (ws::Poll(&entry, 1, 0) > 0) return false;
  errno = EAGAIN;
  return true;
}

ssize_t SendBuffers(int fd, ws::Buffer* buffers, size_t count, int flags,
                    const sockaddr* addr, socklen_t addrlen,
                    const ws::RightsToken* rights = nullptr,
                    const std::vector<int>* descriptors = nullptr, uint64_t limit = UINT64_MAX) {
  SocketFd state;
  if (!Lookup(fd, &state)) return -1;
  if (state.description->netlink) {
    if (rights != nullptr && rights->count != 0) return errno = EOPNOTSUPP, -1;
    return gesher::NetlinkSend(*state.description->netlink, buffers, count, flags, addr,
                               static_cast<uint32_t>(addrlen));
  }
  // A connected SOCK_SEQPACKET pair ignores a destination (unix_seqpacket_sendmsg).
  if (state.description->unix_seqpacket_pair.load()) addr = nullptr;
  ws::Address to;
  if (addr != nullptr && (!ToAddress(addr, addrlen, &to) || !MapUnixPath(&to, false))) return -1;
  if (WouldBlock(state, flags, ws::kPollOut)) return -1;
  return ws::SendOwned(state.socket, buffers, count, ToMsgFlags(flags), addr != nullptr ? &to : nullptr,
                       state.description, (flags & MSG_DONTWAIT) != 0, rights, descriptors, limit);
}

ssize_t RecvBuffers(int fd, ws::Buffer* buffers, size_t count, int flags, sockaddr* addr,
                    socklen_t* addrlen, int* result_flags = nullptr,
                    ws::UnixCredentials* credentials = nullptr, bool* pass_credentials = nullptr,
                    std::vector<int>* rights = nullptr, ws::PacketInfo* packet_info = nullptr) {
  SocketFd state;
  if (!Lookup(fd, &state)) return -1;
  // There is no error queue: Linux reports EAGAIN when it is empty.
  if (flags & MSG_ERRQUEUE) return errno = EAGAIN, -1;
  if (state.description->netlink) {
    if (pass_credentials != nullptr) *pass_credentials = false;
    socklen_t capacity = 0;
    uint32_t actual = 0;
    if (addr != nullptr) {
      if (addrlen == nullptr || !ws::CopyFromUser(&capacity, addrlen, sizeof(capacity))) {
        return errno = EFAULT, -1;
      }
      actual = static_cast<uint32_t>(capacity);
    }
    const ssize_t n = gesher::NetlinkRecv(
        state.description, buffers, count, flags, addr,
        addr != nullptr ? &actual : nullptr, false, result_flags);
    if (n >= 0 && addr != nullptr && addrlen != nullptr) {
      const socklen_t out_len = static_cast<socklen_t>(actual);
      if (!ws::CopyToUser(addrlen, &out_len, sizeof(out_len))) return errno = EFAULT, -1;
    }
    return n;
  }
  if (WouldBlock(state, flags, ws::kPollIn)) return -1;
  if (pass_credentials != nullptr) {
    if (ws::HasDatagramRelay(state.description) && IsUnixPairEnd(*state.description)) {
      bool on = false; if (ws::RetainedPassCredentials(false, &on, state.description) < 0) return -1;
    }
    *pass_credentials = (state.description->unix_datagram_pair.load() ||
                        (ws::HasDatagramRelay(state.description) && state.description->unix_stream_pair.load())) &&
                        state.description->pass_credentials.load();
  }
  ws::Address from = {};
  // An AF_UNIX socketpair end (ADR 0088): its peer is unnamed.
  const bool unnamed_pair = state.description->unix_datagram_pair.load() ||
                            state.description->unix_stream_pair.load() ||
                            state.description->unix_seqpacket_pair.load();
  const auto* shared = state.description->shared ? state.description->shared->Data() : nullptr;
  const bool unix_stream = state.description->unix_named_stream.load() ||
      (shared && shared->native_family == gesher::socket_shared::kNativeUnix &&
       shared->native_type == gesher::socket_shared::kNativeStream);
  ws::RightsToken token;
  // SCM_RIGHTS (ADR 0088): a stream pair's groups come with the read that
  // returns their first byte (RecvOwned), a datagram's with its token.
  // IP_PKTINFO: the receive reports the datagram's packet information.
  const bool want_packet_info = packet_info != nullptr && state.description->recv_pktinfo.load();
  if (packet_info != nullptr) *packet_info = {};
  if (want_packet_info) ws::SetReceivePacketInfo(packet_info);
  ssize_t n = ws::RecvOwned(state.socket, buffers, count, ToMsgFlags(flags),
                       addr != nullptr && !unnamed_pair && !unix_stream ? &from : nullptr, state.description,
                            (flags & MSG_DONTWAIT) != 0, result_flags, credentials,
                            rights != nullptr ? &token : nullptr, rights);
  if (want_packet_info) ws::SetReceivePacketInfo(nullptr);
  if (n >= 0 && pass_credentials && credentials && credentials->pid <= 0 &&
      ws::HasDatagramRelay(state.description) && IsUnixPairEnd(*state.description)) *pass_credentials = false;
  if (n >= 0 && rights != nullptr && token.count != 0) {
    const bool received = (flags & MSG_PEEK) != 0
        ? gesher::PeekRights(token, rights, (flags & MSG_CMSG_CLOEXEC) != 0)
        : gesher::ClaimRights(token, rights, (flags & MSG_CMSG_CLOEXEC) != 0);
    if (!received && result_flags != nullptr) *result_flags |= ws::kMsgControlTrunc;
  }
  if (n >= 0 && addr != nullptr) {
    sockaddr_storage local = {};
    socklen_t actual = sizeof(local), capacity = 0;
    // An AF_UNIX pair's unnamed peer contributes no source address (ADR 0088,
    // N44): a zero name length, the caller's bytes left untouched.
    // A client's hidden name (BindHiddenName) is no name either.
    bool unnamed_source = unnamed_pair;
    if (unix_stream) {
      // WSARecvFrom ignores its address output on streams. Ask the connected
      // endpoint instead; never interpret that untouched native buffer.
      // EOF has no message and therefore no source address. Failure to query
      // a peer after receiving must not replace the payload result or errno.
      const int saved = errno;
      const int canonical = n != 0 ? SharedUnixName(state.description->shared, true, &from) : 0;
      const bool got_peer = n != 0 && (canonical > 0 ||
          (canonical == 0 && ws::GetPeerName(state.socket, &from) == 0));
      unnamed_source = n == 0 || !got_peer || from.data_len == 0 || gesher::IsHiddenUnixName(from);
      errno = saved;
    }
    if (unnamed_source || (!unix_stream && gesher::IsHiddenUnixName(from))) actual = 0;
    else FromAddress(from, reinterpret_cast<sockaddr*>(&local), &actual);
    if (!ws::CopyFromUser(&capacity, addrlen, sizeof(capacity))) return errno = EFAULT, -1;
    size_t copied = capacity < actual ? capacity : actual;
    if (!ws::CopyToUser(addr, &local, copied) ||
        !ws::CopyToUser(addrlen, &actual, sizeof(actual))) return errno = EFAULT, -1;
  }
  return n;
}

bool ToBuffers(const struct msghdr* msg, std::vector<ws::Buffer>* buffers) {
  if (msg->msg_iovlen > 1024) return errno = EMSGSIZE, false;
  for (size_t i = 0; i < msg->msg_iovlen; ++i) {
    iovec io;
    uintptr_t base = reinterpret_cast<uintptr_t>(msg->msg_iov);
    if (base > UINTPTR_MAX - i * sizeof(io) ||
        !ws::CopyFromUser(&io, reinterpret_cast<const void*>(base + i * sizeof(io)), sizeof(io)))
      return errno = EFAULT, false;
    buffers->push_back({io.iov_base, io.iov_len});
  }
  return true;
}

void ReleaseCanceledBuffers(void* raw) {
  std::vector<ws::Buffer> empty;
  empty.swap(*static_cast<std::vector<ws::Buffer>*>(raw));
}

// Ancillary data a message may carry (ADR 0088). SCM_CREDENTIALS is accepted on
// an AF_UNIX datagram pair when it names this process, as Linux allows an
// unprivileged sender (any other credentials are EPERM); every datagram's
// header carries them anyway. SCM_RIGHTS on an AF_UNIX socketpair, or on a
// named stream connection whose client bound a hidden name, gives its
// descriptors in `rights` (at most SCM_MAX_FD, 253, as on Linux). Anything
// else rejects the complete message before its payload is sent, so the peer
// never sees a message without the control data it was sent with.
bool AcceptSendControl(int fd, const msghdr& message, std::vector<int>* rights) {
  if (message.msg_controllen < sizeof(cmsghdr)) return true;  // no complete header: none
  if (message.msg_controllen > 65536) return errno = ENOBUFS, false;
  std::vector<unsigned char> control(message.msg_controllen);
  if (message.msg_control == nullptr ||
      !ws::CopyFromUser(control.data(), message.msg_control, control.size())) {
    return errno = EFAULT, false;
  }
  SocketFd state;
  if (!Lookup(fd, &state)) return false;
  for (size_t at = 0; control.size() - at >= sizeof(cmsghdr);) {
    cmsghdr header;
    memcpy(&header, control.data() + at, sizeof(header));
    if (header.cmsg_len < sizeof(cmsghdr) || header.cmsg_len > control.size() - at) {
      return errno = EINVAL, false;
    }
    if (header.cmsg_level == SOL_SOCKET && header.cmsg_type == SCM_RIGHTS) {
      if (!state.description->unix_datagram_pair.load() &&
          !state.description->unix_stream_pair.load() &&
          !state.description->unix_named_stream.load()) {
        return errno = EOPNOTSUPP, false;
      }
      if (!gesher::UnixRightsAvailable()) return errno = EOPNOTSUPP, false;
      const size_t count = (header.cmsg_len - CMSG_LEN(0)) / sizeof(int);
      if (rights->size() + count > 253) return errno = EINVAL, false;
      for (size_t i = 0; i < count; ++i) {
        int value;
        memcpy(&value, control.data() + at + CMSG_LEN(0) + i * sizeof(int), sizeof(value));
        rights->push_back(value);
      }
      at += CMSG_ALIGN(header.cmsg_len);
      if (at > control.size()) break;
      continue;
    }
    if (header.cmsg_level != SOL_SOCKET || header.cmsg_type != SCM_CREDENTIALS) {
      return errno = EOPNOTSUPP, false;
    }
    if (!state.description->unix_datagram_pair.load()) return errno = EOPNOTSUPP, false;
    if (header.cmsg_len != CMSG_LEN(sizeof(ucred))) return errno = EINVAL, false;
    ucred claimed;
    memcpy(&claimed, control.data() + at + CMSG_ALIGN(sizeof(cmsghdr)), sizeof(claimed));
    const ws::UnixCredentials self = ws::LocalCredentials();
    if (claimed.pid != self.pid || static_cast<uint32_t>(claimed.uid) != self.uid ||
        static_cast<uint32_t>(claimed.gid) != self.gid) {
      return errno = EPERM, false;
    }
    at += CMSG_ALIGN(header.cmsg_len);
    if (at > control.size()) break;
  }
  return true;
}

}  // namespace

extern "C" {

ssize_t send(int fd, const void* buf, size_t len, int flags) {
  ws::Buffer buffer = {const_cast<void*>(buf), len};
  return SendBuffers(fd, &buffer, 1, flags, nullptr, 0);
}

ssize_t sendto(int fd, const void* buf, size_t len, int flags, const struct sockaddr* addr,
               socklen_t addrlen) {
  ws::Buffer buffer = {const_cast<void*>(buf), len};
  return SendBuffers(fd, &buffer, 1, flags, addr, addrlen);
}

ssize_t sendmsg(int fd, const struct msghdr* msg, int flags) {
  msghdr local;
  if (!ws::CopyFromUser(&local, msg, sizeof(local))) return errno = EFAULT, -1;
  std::vector<int> rights;
  if (!AcceptSendControl(fd, local, &rights)) return -1;
  std::vector<ws::Buffer> buffers;
  if (!ToBuffers(&local, &buffers)) return -1;
  // The broker commits descriptor ownership and the real native byte send in
  // one endpoint transaction. A lost reply therefore cannot leave a descriptor
  // group waiting for a later, unrelated write. Prepared I/O captures each fd
  // once and preserves that exact ownership through readiness retries.
  struct rlimit files = {RLIM_INFINITY, RLIM_INFINITY};
  if (!rights.empty()) getrlimit(RLIMIT_NOFILE, &files);
  // A relay datagram carries its group's token; the broker binds that group to
  // the receiving relay socket (its carrier). Every other send commits its
  // descriptors with the native payload in the broker (above).
  ws::RightsToken token;
  if (!rights.empty()) {
    SocketFd state;
    if (!Lookup(fd, &state)) return -1;
    if (ws::HasDatagramRelay(state.description)) {
      size_t total = 0;
      for (const ws::Buffer& b : buffers) total += b.len;
      if (!gesher::DepositRights(rights, 0, 0, total, files.rlim_cur, 0, &token)) return -1;
    }
  }
  ssize_t result;
  pthread_cleanup_push(ReleaseCanceledBuffers, &buffers);
  result = SendBuffers(fd, buffers.data(), buffers.size(), flags,
                       static_cast<const sockaddr*>(local.msg_name), local.msg_namelen,
                       token.count != 0 ? &token : nullptr, token.count != 0 ? nullptr : &rights,
                       files.rlim_cur);
  pthread_cleanup_pop(0);
  if (result < 0 && token.count != 0) {
    const int saved = errno;
    gesher::CancelRights(token);
    errno = saved;
  }
  return result;
}

ssize_t recv(int fd, void* buf, size_t len, int flags) {
  ws::Buffer buffer = {buf, len};
  return RecvBuffers(fd, &buffer, 1, flags, nullptr, nullptr);
}

ssize_t recvfrom(int fd, void* buf, size_t len, int flags, struct sockaddr* addr,
                 socklen_t* addrlen) {
  ws::Buffer buffer = {buf, len};
  return RecvBuffers(fd, &buffer, 1, flags, addr, addrlen);
}

ssize_t recvmsg(int fd, struct msghdr* msg, int flags) {
  msghdr local;
  if (!ws::CopyFromUser(&local, msg, sizeof(local))) return errno = EFAULT, -1;
  std::vector<ws::Buffer> buffers;
  if (!ToBuffers(&local, &buffers)) return -1;
  int result_flags = 0;
  ws::UnixCredentials credentials;
  bool pass_credentials = false;
  // The descriptors that came with the bytes read go into the control buffer,
  // as many as fit; the others are closed and the message is MSG_CTRUNC, as on
  // Linux (also with no control buffer at all).
  const size_t capacity = local.msg_control != nullptr ? local.msg_controllen : 0;
  std::vector<int> rights;
  ws::PacketInfo packet_info;
  ssize_t n;
  pthread_cleanup_push(ReleaseCanceledBuffers, &buffers);
  n = RecvBuffers(fd, buffers.data(), buffers.size(), flags,
                 static_cast<sockaddr*>(local.msg_name),
                 local.msg_name != nullptr ? &local.msg_namelen : nullptr, &result_flags,
                 &credentials, &pass_credentials, &rights, &packet_info);
  pthread_cleanup_pop(0);
  auto close_rights = [&]() {
    for (int received : rights) {
      if (received >= 0) close(received);
    }
  };
  if (n >= 0) {
    local.msg_flags = (result_flags & ws::kMsgTrunc) ? MSG_TRUNC : 0;
    if (result_flags & ws::kMsgControlTrunc) local.msg_flags |= MSG_CTRUNC;
    std::vector<unsigned char> control;
    // Appends one control message, as much of it as fits, as Linux's put_cmsg:
    // nothing if not even its header fits, else the header with cmsg_len
    // cut to the room left and as much of the data. False if it did not all
    // fit (the caller's MSG_CTRUNC).
    auto append = [&](int type, const void* data, size_t size, int level = SOL_SOCKET) -> bool {
      const size_t at = control.size();
      const size_t room = capacity - at;
      if (room < sizeof(cmsghdr)) return false;
      const size_t length = CMSG_LEN(size) < room ? CMSG_LEN(size) : room;
      cmsghdr header = {};
      header.cmsg_len = length;
      header.cmsg_level = level;
      header.cmsg_type = type;
      const size_t space = CMSG_SPACE(size) < room ? CMSG_SPACE(size) : room;
      control.resize(at + space, 0);
      memcpy(control.data() + at, &header, sizeof(header));
      if (length > CMSG_LEN(0)) memcpy(control.data() + at + CMSG_LEN(0), data, length - CMSG_LEN(0));
      return length == CMSG_LEN(size);
    };
    if (packet_info.valid) {
      // IP_PKTINFO: the interface and the datagram's destination; ipi_spec_dst
      // is the local address it was received at (winsock.cc's
      // SpecificDestination, Linux's fib_compute_spec_dst).
      in_pktinfo value = {};
      value.ipi_ifindex = static_cast<int>(packet_info.ifindex);
      memcpy(&value.ipi_addr, packet_info.address, sizeof(value.ipi_addr));
      memcpy(&value.ipi_spec_dst, packet_info.local, sizeof(value.ipi_spec_dst));
      if (!append(IP_PKTINFO, &value, sizeof(value), IPPROTO_IP)) local.msg_flags |= MSG_CTRUNC;
    }
    if (pass_credentials) {
      // SO_PASSCRED (ADR 0088): the sender's credentials, from the datagram's
      // header. A control buffer too small for them is MSG_CTRUNC, as on Linux.
      ucred value = {};
      value.pid = credentials.pid;
      value.uid = credentials.uid;
      value.gid = credentials.gid;
      if (!append(SCM_CREDENTIALS, &value, sizeof(value))) local.msg_flags |= MSG_CTRUNC;
    }
    if (!rights.empty()) {
      // SCM_RIGHTS: as many descriptors as fit; the others are closed and the
      // message is MSG_CTRUNC, as Linux does (scm_detach_fds).
      size_t fit = 0;
      const size_t room = capacity - control.size();
      if (room >= CMSG_LEN(sizeof(int))) fit = (room - CMSG_LEN(0)) / sizeof(int);
      std::vector<int> delivered;
      for (int& received : rights) {
        if (received < 0) continue;  // could not be adopted here
        if (delivered.size() < fit) {
          delivered.push_back(received);
        } else {
          close(received);
          received = -1;
        }
      }
      if (delivered.size() < rights.size()) local.msg_flags |= MSG_CTRUNC;
      if (!delivered.empty()) append(SCM_RIGHTS, delivered.data(), delivered.size() * sizeof(int));
    }
    if (!control.empty() && !ws::CopyToUser(local.msg_control, control.data(), control.size())) {
      close_rights();
      return errno = EFAULT, -1;
    }
    local.msg_controllen = control.size();
    uintptr_t base = reinterpret_cast<uintptr_t>(msg);
    if (!ws::CopyToUser(reinterpret_cast<void*>(base + offsetof(msghdr, msg_namelen)),
                        &local.msg_namelen, sizeof(local.msg_namelen)) ||
        !ws::CopyToUser(reinterpret_cast<void*>(base + offsetof(msghdr, msg_controllen)),
                        &local.msg_controllen, sizeof(local.msg_controllen)) ||
        !ws::CopyToUser(reinterpret_cast<void*>(base + offsetof(msghdr, msg_flags)),
                        &local.msg_flags, sizeof(local.msg_flags))) {
      close_rights();
      return errno = EFAULT, -1;
    }
  } else {
    const int saved = errno;
    close_rights();
    errno = saved;
  }
  return n;
}

struct cmsghdr* __cmsg_nxthdr(struct msghdr* mhdr, struct cmsghdr* cmsg) {
  if (mhdr == nullptr || mhdr->msg_control == nullptr || cmsg == nullptr) return nullptr;
  uintptr_t begin = reinterpret_cast<uintptr_t>(mhdr->msg_control);
  uintptr_t current = reinterpret_cast<uintptr_t>(cmsg);
  if (current < begin || current - begin > mhdr->msg_controllen) return nullptr;
  size_t left = mhdr->msg_controllen - (current - begin);
  if (left < sizeof(cmsghdr) || cmsg->cmsg_len < sizeof(cmsghdr) ||
      cmsg->cmsg_len > left || cmsg->cmsg_len > SIZE_MAX - sizeof(size_t) + 1) return nullptr;
  size_t step = CMSG_ALIGN(cmsg->cmsg_len);
  if (step > left || left - step < sizeof(cmsghdr)) return nullptr;
  auto* next = reinterpret_cast<cmsghdr*>(static_cast<unsigned char*>(mhdr->msg_control) +
                                         (current - begin) + step);
  if (next->cmsg_len < sizeof(cmsghdr) || next->cmsg_len > left - step) return nullptr;
  return next;
}

}  // extern "C"

// --- socket options -------------------------------------------------------------

namespace {

// Options whose value is an int on both sides.
bool ToIntOption(int level, int name, ws::Option* option) {
  if (level == SOL_SOCKET) {
    switch (name) {
      case SO_KEEPALIVE: *option = ws::Option::kKeepAlive; return true;
      case SO_BROADCAST: *option = ws::Option::kBroadcast; return true;
      case SO_OOBINLINE: *option = ws::Option::kOobInline; return true;
      case SO_RCVBUF: *option = ws::Option::kRcvBuf; return true;
      case SO_SNDBUF: *option = ws::Option::kSndBuf; return true;
      case SO_RCVLOWAT: *option = ws::Option::kRcvLowat; return true;
      case SO_SNDLOWAT: *option = ws::Option::kSndLowat; return true;
      case SO_ERROR: *option = ws::Option::kError; return true;
      case SO_ACCEPTCONN: *option = ws::Option::kAcceptConn; return true;
      case SO_DONTROUTE: *option = ws::Option::kDontRoute; return true;
    }
  } else if (level == IPPROTO_TCP) {
    switch (name) {
      case TCP_NODELAY: *option = ws::Option::kTcpNoDelay; return true;
      case TCP_KEEPIDLE: *option = ws::Option::kTcpKeepIdle; return true;
      case TCP_KEEPINTVL: *option = ws::Option::kTcpKeepIntvl; return true;
      case TCP_KEEPCNT: *option = ws::Option::kTcpKeepCnt; return true;
    }
  } else if (level == IPPROTO_IP) {
    switch (name) {
      case IP_TOS: *option = ws::Option::kIpTos; return true;
      case IP_TTL: *option = ws::Option::kIpTtl; return true;
      case IP_MULTICAST_TTL: *option = ws::Option::kIpMulticastTtl; return true;
      case IP_MULTICAST_LOOP: *option = ws::Option::kIpMulticastLoop; return true;
    }
  } else if (level == IPPROTO_IPV6) {
    switch (name) {
      case IPV6_UNICAST_HOPS: *option = ws::Option::kIpv6UnicastHops; return true;
      case IPV6_MULTICAST_IF: *option = ws::Option::kIpv6MulticastIf; return true;
      case IPV6_MULTICAST_HOPS: *option = ws::Option::kIpv6MulticastHops; return true;
      case IPV6_MULTICAST_LOOP: *option = ws::Option::kIpv6MulticastLoop; return true;
      case IPV6_V6ONLY: *option = ws::Option::kIpv6V6Only; return true;
      case IPV6_TCLASS: *option = ws::Option::kIpv6TClass; return true;
    }
  }
  return false;
}

// Linux takes an int, or a single byte for the IPv4 multicast options.
bool ReadInt(const void* value, socklen_t len, int* out) {
  if (value == nullptr) return errno = EFAULT, false;
  if (len >= sizeof(int)) {
    memcpy(out, value, sizeof(int));
    return true;
  }
  if (len == 1) {
    *out = *static_cast<const unsigned char*>(value);
    return true;
  }
  return errno = EINVAL, false;
}

bool WriteInt(int v, void* value, socklen_t* len) {
  if (*len >= sizeof(int)) {
    memcpy(value, &v, sizeof(int));
    *len = sizeof(int);
    return true;
  }
  if (*len >= 1) {
    *static_cast<unsigned char*>(value) = static_cast<unsigned char>(v);
    *len = 1;
    return true;
  }
  return errno = EINVAL, false;
}

// An AF_UNIX socketpair (ADR 0088): loopback sockets underneath, but Linux's
// AF_UNIX has no IP options (EOPNOTSUPP for their levels).
bool IsUnixPair(const ws::SocketDescription& description) {
  return description.unix_datagram_pair.load() || description.unix_stream_pair.load();
}

// The index of the interface with this IPv4 address; 0 for INADDR_ANY.
bool IndexForAddress(in_addr address, uint32_t* index) {
  *index = 0;
  if (address.s_addr == 0) return true;
  std::vector<ws::Interface> interfaces;
  if (!ws::ListInterfaces(&interfaces)) return false;
  for (const ws::Interface& iface : interfaces) {
    for (const ws::InterfaceAddress& a : iface.addresses) {
      sockaddr_in sin = {};
      size_t tail = sizeof(sin) - sizeof(sa_family_t);
      if (a.address.family != ws::Family::kInet || a.address.data_len < tail) continue;
      memcpy(reinterpret_cast<char*>(&sin) + sizeof(sa_family_t), a.address.data, tail);
      if (sin.sin_addr.s_addr == address.s_addr) {
        *index = iface.index;
        return true;
      }
    }
  }
  return errno = ENODEV, false;
}

// The address bytes of a sockaddr_storage holding AF_INET or AF_INET6.
bool GroupAddress(const sockaddr_storage& ss, ws::Family* family, const uint8_t** bytes) {
  if (ss.ss_family == AF_INET) {
    *family = ws::Family::kInet;
    *bytes = reinterpret_cast<const uint8_t*>(&reinterpret_cast<const sockaddr_in*>(&ss)->sin_addr);
    return true;
  }
  if (ss.ss_family == AF_INET6) {
    *family = ws::Family::kInet6;
    *bytes =
        reinterpret_cast<const uint8_t*>(&reinterpret_cast<const sockaddr_in6*>(&ss)->sin6_addr);
    return true;
  }
  return errno = EAFNOSUPPORT, false;
}

// Multicast membership in any of the Linux forms. Returns 1 if `name` is not
// a membership option.
int SetMembership(const SocketFd& state, int level, int name, const void* value, socklen_t len) {
  const bool membership =
      (level == IPPROTO_IP && (name == IP_ADD_MEMBERSHIP || name == IP_DROP_MEMBERSHIP ||
          name == IP_ADD_SOURCE_MEMBERSHIP || name == IP_DROP_SOURCE_MEMBERSHIP)) ||
      (level == IPPROTO_IPV6 && (name == IPV6_JOIN_GROUP || name == IPV6_LEAVE_GROUP)) ||
      ((level == IPPROTO_IP || level == IPPROTO_IPV6) &&
          (name == MCAST_JOIN_GROUP || name == MCAST_LEAVE_GROUP ||
           name == MCAST_JOIN_SOURCE_GROUP || name == MCAST_LEAVE_SOURCE_GROUP));
  if (!membership) return 1;
  if (value == nullptr) return errno = EFAULT, -1;
  if (level == IPPROTO_IP && (name == IP_ADD_MEMBERSHIP || name == IP_DROP_MEMBERSHIP)) {
    ip_mreqn req = {};
    if (len >= sizeof(ip_mreqn)) {
      memcpy(&req, value, sizeof(req));
    } else if (len >= sizeof(ip_mreq)) {
      memcpy(&req, value, sizeof(ip_mreq));  // imr_interface lands in imr_address
    } else {
      return errno = EINVAL, -1;
    }
    uint32_t index = static_cast<uint32_t>(req.imr_ifindex);
    if (index == 0 && !IndexForAddress(req.imr_address, &index)) return -1;
    return ws::Membership(state.socket, name == IP_ADD_MEMBERSHIP, ws::Family::kInet,
                          reinterpret_cast<const uint8_t*>(&req.imr_multiaddr), index, nullptr, state.description);
  }
  if (level == IPPROTO_IP &&
      (name == IP_ADD_SOURCE_MEMBERSHIP || name == IP_DROP_SOURCE_MEMBERSHIP)) {
    if (len < sizeof(ip_mreq_source)) return errno = EINVAL, -1;
    ip_mreq_source req;
    memcpy(&req, value, sizeof(req));
    uint32_t index;
    if (!IndexForAddress(req.imr_interface, &index)) return -1;
    return ws::Membership(state.socket, name == IP_ADD_SOURCE_MEMBERSHIP, ws::Family::kInet,
                          reinterpret_cast<const uint8_t*>(&req.imr_multiaddr), index,
                          reinterpret_cast<const uint8_t*>(&req.imr_sourceaddr), state.description);
  }
  if (level == IPPROTO_IPV6 && (name == IPV6_JOIN_GROUP || name == IPV6_LEAVE_GROUP)) {
    if (len < sizeof(ipv6_mreq)) return errno = EINVAL, -1;
    ipv6_mreq req;
    memcpy(&req, value, sizeof(req));
    return ws::Membership(state.socket, name == IPV6_JOIN_GROUP, ws::Family::kInet6,
                          reinterpret_cast<const uint8_t*>(&req.ipv6mr_multiaddr),
                          req.ipv6mr_interface, nullptr, state.description);
  }
  if ((level == IPPROTO_IP || level == IPPROTO_IPV6) &&
      (name == MCAST_JOIN_GROUP || name == MCAST_LEAVE_GROUP)) {
    if (len < sizeof(group_req)) return errno = EINVAL, -1;
    group_req req;
    memcpy(&req, value, sizeof(req));
    ws::Family family;
    const uint8_t* group;
    if (!GroupAddress(req.gr_group, &family, &group)) return -1;
    return ws::Membership(state.socket, name == MCAST_JOIN_GROUP, family, group, req.gr_interface, nullptr, state.description);
  }
  if ((level == IPPROTO_IP || level == IPPROTO_IPV6) &&
      (name == MCAST_JOIN_SOURCE_GROUP || name == MCAST_LEAVE_SOURCE_GROUP)) {
    if (len < sizeof(group_source_req)) return errno = EINVAL, -1;
    group_source_req req;
    memcpy(&req, value, sizeof(req));
    ws::Family family, source_family;
    const uint8_t* group;
    const uint8_t* source;
    if (!GroupAddress(req.gsr_group, &family, &group) ||
        !GroupAddress(req.gsr_source, &source_family, &source)) {
      return -1;
    }
    if (family != source_family) return errno = EINVAL, -1;
    return ws::Membership(state.socket, name == MCAST_JOIN_SOURCE_GROUP, family, group, req.gsr_interface,
                          source, state.description);
  }
  return 1;
}

}  // namespace

extern "C" {

int setsockopt(int fd, int level, int name, const void* value, socklen_t len) {
  SocketFd state;
  if (!Lookup(fd, &state)) return -1;
  ws::Option option;
  if (state.description->netlink) {
    return gesher::NetlinkSetSockOpt(*state.description->netlink, level, name, value,
                                     static_cast<uint32_t>(len));
  }
  if (ws::HasDatagramRelay(state.description)) {
    const int membership = SetMembership(state, level, name, value, len);
    if (membership != 1) return membership;
  }
  if (ws::HasLoopbackRelay(state.description) &&
      !(level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO || name == SO_REUSEADDR)) &&
      !(ws::HasDatagramRelay(state.description) && level == SOL_SOCKET && name == SO_LINGER) &&
      !(ws::HasDatagramRelay(state.description) && IsUnixPair(*state.description) && level == SOL_SOCKET && name == SO_PASSCRED) &&
      !(ws::HasDatagramRelay(state.description) && level == IPPROTO_IP &&
          (name == IP_PKTINFO || name == IP_MULTICAST_IF || name == IP_MULTICAST_ALL))) {
    int relay_value = 0;
    if (ToIntOption(level, name, &option)) {
      if (!ReadInt(value, len, &relay_value)) return -1;
      return ws::LoopbackRelayOption(state.description, option, true, &relay_value);
    }
    return errno = EOPNOTSUPP, -1;
  }
  int v;
  if (level == SOL_SOCKET && name == SO_RCVBUF && state.description->unix_seqpacket_pair.load() && !ws::HasDatagramRelay(state.description)) {
    // A SOCK_SEQPACKET pair (N44) keeps a native buffer that holds a whole
    // record; the value is kept as Linux's sock_setsockopt keeps it: doubled,
    // within net.core.rmem_max (212992) and SOCK_MIN_RCVBUF.
    if (!ReadInt(value, len, &v)) return -1;
    const int capped = v < 0 ? 0 : v > 212992 ? 212992 : v;
    const int normalized = capped * 2 < 2304 ? 2304 : capped * 2;
    if (state.description->shared)
      gesher::socket_shared::Write(&state.description->shared->Data()->seqpacket_rcvbuf,
                                   static_cast<uint64_t>(normalized));
    else state.description->seqpacket_rcvbuf.store(normalized);
    return 0;
  }
  if (level == SOL_SOCKET && name == SO_SNDBUF && state.description->unix_seqpacket_pair.load() && !ws::HasDatagramRelay(state.description)) {
    // The native send buffer bounds what the pair holds before the sender
    // blocks; it takes Linux's value: doubled, within wmem_max and SOCK_MIN_SNDBUF.
    if (!ReadInt(value, len, &v)) return -1;
    const int capped = v < 0 ? 0 : v > 212992 ? 212992 : v;
    return ws::SetOption(state.socket, ws::Option::kSndBuf, capped * 2 < 4608 ? 4608 : capped * 2);
  }
  if (ToIntOption(level, name, &option)) {
    if (!ReadInt(value, len, &v)) return -1;
    return ws::SetOption(state.socket, option, v);
  }
  if (level == SOL_SOCKET && name == SO_REUSEADDR) {
    // On Windows SO_REUSEADDR lets a second socket bind a port that is in
    // use. On Linux it only allows ports in TIME_WAIT, which Windows allows
    // without it. So the value is only recorded, for getsockopt.
    if (!ReadInt(value, len, &v)) return -1;
    state.description->reuse_addr.store(v != 0);
    return 0;
  }
  if (level == IPPROTO_IP && name == IP_PKTINFO) {
    // recvmsg then delivers each IPv4 datagram's in_pktinfo, also a dual-stack
    // IPv6 socket's IPv4 ones. Windows reports it once asked (SetPacketInfo);
    // a stream socket accepts the option as on Linux, which has nothing to
    // deliver there. An AF_UNIX pair is not an IP socket (EOPNOTSUPP).
    if (IsUnixPair(*state.description)) return errno = EOPNOTSUPP, -1;
    // As Linux's do_ip_setsockopt: an int, else a byte, else (optlen 0) off.
    v = 0;
    if (len >= 1) {
      if (!ReadInt(value, len >= sizeof(int) ? sizeof(int) : 1, &v)) return -1;
    }
    if (ws::SetPacketInfo(state.socket, v != 0) < 0 && errno != ENOPROTOOPT && errno != EINVAL) return -1;
    state.description->recv_pktinfo.store(v != 0);
    return 0;
  }
  if (level == SOL_SOCKET && name == SO_PASSCRED) {
    // ADR 0088: an AF_UNIX datagram pair carries its senders' credentials and
    // delivers them as SCM_CREDENTIALS. Other sockets cannot carry them yet,
    // so the option is not accepted there instead of being ignored.
    if (!state.description->unix_datagram_pair.load() &&
        !(ws::HasDatagramRelay(state.description) && state.description->unix_stream_pair.load())) return errno = ENOPROTOOPT, -1;
    if (!ReadInt(value, len, &v)) return -1;
    if (ws::HasDatagramRelay(state.description)) {
      bool on = v != 0; return ws::RetainedPassCredentials(true, &on, state.description);
    }
    state.description->pass_credentials.store(v != 0);
    return 0;
  }
  if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
    if (value == nullptr || len < sizeof(timeval)) return errno = EINVAL, -1;
    timeval tv;
    memcpy(&tv, value, sizeof(tv));
    if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000) return errno = EDOM, -1;
    long long ms = static_cast<long long>(tv.tv_sec) * 1000 + (tv.tv_usec + 999) / 1000;
    if (ms > 0x7FFFFFFF) ms = 0x7FFFFFFF;  // 0 means no timeout, on both sides
    return ws::SetOption(state.socket,
                         name == SO_RCVTIMEO ? ws::Option::kRcvTimeo : ws::Option::kSndTimeo,
                         static_cast<int>(ms));
  }
  if (level == SOL_SOCKET && name == SO_LINGER) {
    if (value == nullptr || len < sizeof(linger)) return errno = EINVAL, -1;
    linger l;
    memcpy(&l, value, sizeof(l));
    if (ws::HasDatagramRelay(state.description)) {
      bool on = l.l_onoff != 0; int seconds = l.l_linger;
      return ws::RetainedLinger(true, &on, &seconds, state.description);
    }
    // An AF_UNIX pair end or named stream end (N43): Linux records SO_LINGER,
    // and an AF_UNIX close never lingers or resets on it (RecordsLinger). Kept
    // in the description, not on the loopback socket: there it would make the
    // close of any one handle of the end (another process's, the descriptor
    // broker's) linger or reset the connection for every holder.
    if (RecordsLinger(*state.description)) {
      if (state.description->shared) {
        state.description->shared->SetLinger(l.l_onoff != 0, l.l_linger < 0 ? 0 : l.l_linger);
        return 0;
      }
      state.description->unix_linger.store(
          l.l_onoff == 0 ? 0 : l.l_linger < 0 ? 1 : l.l_linger == INT_MAX ? INT_MAX : l.l_linger + 1);
      return 0;
    }
    return ws::SetLinger(state.socket, l.l_onoff != 0, l.l_linger);
  }
  if (level == IPPROTO_IP && name == IP_MULTICAST_IF) {
    // An in_addr, or an ip_mreqn whose index takes precedence over its
    // address. Winsock takes an index as the address 0.0.0.index.
    if (value == nullptr) return errno = EFAULT, -1;
    in_addr address;
    if (len >= sizeof(ip_mreqn)) {
      ip_mreqn req;
      memcpy(&req, value, sizeof(req));
      address = req.imr_address;
      if (req.imr_ifindex != 0) {
        address.s_addr = __builtin_bswap32(static_cast<uint32_t>(req.imr_ifindex));
      }
    } else if (len >= sizeof(in_addr)) {
      memcpy(&address, value, sizeof(address));
    } else {
      return errno = EINVAL, -1;
    }
    int selected = static_cast<int>(address.s_addr);
    if (ws::HasDatagramRelay(state.description))
      return ws::LoopbackRelayOption(state.description, ws::Option::kIpMulticastIf, true, &selected);
    return ws::SetOption(state.socket, ws::Option::kIpMulticastIf, selected);
  }
  if (level == IPPROTO_IP && name == IP_MULTICAST_ALL) {
    // Linux-only. Android's DatagramSocket turns it off (0): a socket then
    // receives only the multicast groups it joined itself, which is how
    // Winsock always behaves. Accepted; getsockopt reports Winsock's 0.
    if (!ReadInt(value, len, &v)) return -1;
    return 0;
  }
  int rc = SetMembership(state, level, name, value, len);
  if (rc != 1) return rc;
  return errno = ENOPROTOOPT, -1;
}

int getsockopt(int fd, int level, int name, void* value, socklen_t* len) {
  SocketFd state;
  if (!Lookup(fd, &state)) return -1;
  if (value == nullptr || len == nullptr) return errno = EFAULT, -1;
  ws::Option option;
  if (state.description->netlink) {
    socklen_t capacity = 0;
    if (!ws::CopyFromUser(&capacity, len, sizeof(capacity))) return errno = EFAULT, -1;
    uint32_t actual = static_cast<uint32_t>(capacity);
    if (gesher::NetlinkGetSockOpt(*state.description->netlink, level, name, value, &actual) < 0) {
      return -1;
    }
    const socklen_t out_len = static_cast<socklen_t>(actual);
    if (!ws::CopyToUser(len, &out_len, sizeof(out_len))) return errno = EFAULT, -1;
    return 0;
  }
  int v;
  if (level == SOL_SOCKET && name == SO_RCVBUF && state.description->unix_seqpacket_pair.load() &&
      !ws::HasDatagramRelay(state.description)) {
    const int size = state.description->shared
        ? static_cast<int>(gesher::socket_shared::Read(&state.description->shared->Data()->seqpacket_rcvbuf))
        : state.description->seqpacket_rcvbuf.load();
    return WriteInt(size, value, len) ? 0 : -1;
  }
  if (ToIntOption(level, name, &option)) {
    if (option == ws::Option::kError) {
      if (ws::HasDatagramRelay(state.description)) {
        v = 0;
        if (ws::LoopbackRelayOption(state.description, option, false, &v) < 0) return -1;
        return WriteInt(v, value, len) ? 0 : -1;
      }
      if (state.description->shared) {
        auto& description = *state.description;
        gesher::socket_shared::Gate gate(description.shared);
        if (gate.Error() != ERROR_SUCCESS) return errno = gesher::ErrnoFromWin32(gate.Error()), -1;
        std::lock_guard<std::mutex> native(description.error_mutex);
        if (description.native_closed || description.native_closing) return errno = EBADF, -1;
        const auto phase = static_cast<gesher::socket_shared::Phase>(
            gesher::socket_shared::Read(&description.shared->Data()->phase));
        if ((gesher::socket_shared::Read(&description.shared->Data()->io_flags) &
             gesher::socket_shared::kResetPending) != 0) {
          if (!WriteInt(ECONNRESET, value, len)) return -1;
          gesher::socket_shared::ChangeBits(&description.shared->Data()->io_flags,
              gesher::socket_shared::kResetPending, gesher::socket_shared::kResetConsumed);
          return 0;
        }
        if (phase == gesher::socket_shared::Phase::kPreparing ||
            phase == gesher::socket_shared::Phase::kConnecting ||
            phase == gesher::socket_shared::Phase::kFailed || phase == gesher::socket_shared::Phase::kRetired) {
          // A native pending-connect error belongs to the broker until the
          // matching listener has confirmed this exact connection. Every
          // alias consumes the same published completion token once.
          v = ws::SharedConnectError(description, false);
          if (!WriteInt(v, value, len)) return -1;
          if (v != 0) ws::SharedConnectError(description, true);
          return 0;
        }
      }
      gesher::record_locks::DescriptorGuard descriptor_guard;
      SocketFd current;
      if (!gesher::LookupSocket(fd, &current) || current.description != state.description) return errno = EBADF, -1;
      ws::RefreshConnect(state.description);
      std::lock_guard<std::mutex> lock(state.description->error_mutex);
      // ConnectEx reports its failure on the owned completion channel. Always
      // read native SO_ERROR as well, including identical later native codes.
      v = 0;
      if (!state.description->relay && ws::GetOption(state.socket, option, &v) < 0) return -1;
      if (!WriteInt(v != 0 ? v : state.description->connect_error, value, len)) return -1;
      if (v == 0) state.description->connect_error = 0;
      return 0;
    }
    v = 0;
    if (ws::HasLoopbackRelay(state.description) && option != ws::Option::kType &&
        (option != ws::Option::kAcceptConn || ws::HasDatagramRelay(state.description))) {
      if (ws::LoopbackRelayOption(state.description, option, false, &v) < 0) return -1;
    } else if (ws::GetOption(state.socket, option, &v) < 0) return -1;
    return WriteInt(v, value, len) ? 0 : -1;
  }
  if (level == SOL_SOCKET && name == SO_REUSEADDR) {
    return WriteInt(state.description->reuse_addr.load() ? 1 : 0, value, len) ? 0 : -1;
  }
  if (level == IPPROTO_IP && name == IP_PKTINFO) {
    if (IsUnixPair(*state.description)) return errno = EOPNOTSUPP, -1;
    return WriteInt(state.description->recv_pktinfo.load() ? 1 : 0, value, len) ? 0 : -1;
  }
  if (level == SOL_SOCKET && name == SO_PASSCRED && (state.description->unix_datagram_pair.load() ||
      (ws::HasDatagramRelay(state.description) && state.description->unix_stream_pair.load()))) {
    if (ws::HasDatagramRelay(state.description)) {
      bool on = false; if (ws::RetainedPassCredentials(false, &on, state.description) < 0) return -1;
    }
    return WriteInt(state.description->pass_credentials.load() ? 1 : 0, value, len) ? 0 : -1;
  }
  if (level == SOL_SOCKET && name == SO_PEERCRED && state.description->has_peer_credentials) {
    // A socketpair's peer credentials are its creator's (ADR 0088), as on Linux.
    ucred peer = {};
    peer.pid = state.description->peer_pid;
    peer.uid = state.description->peer_uid;
    peer.gid = state.description->peer_gid;
    socklen_t capacity = 0;
    if (!ws::CopyFromUser(&capacity, len, sizeof(capacity))) return errno = EFAULT, -1;
    const socklen_t copied = capacity < sizeof(peer) ? capacity : static_cast<socklen_t>(sizeof(peer));
    if (!ws::CopyToUser(value, &peer, copied) || !ws::CopyToUser(len, &copied, sizeof(copied))) {
      return errno = EFAULT, -1;
    }
    return 0;
  }
  if (level == SOL_SOCKET && name == SO_TYPE) {
    if (state.description->unix_seqpacket_pair.load()) return WriteInt(SOCK_SEQPACKET, value, len) ? 0 : -1;
    if (ws::HasDatagramRelay(state.description) && IsUnixPairEnd(*state.description))
      return WriteInt(state.description->unix_stream_pair.load() ? SOCK_STREAM : SOCK_DGRAM, value, len) ? 0 : -1;
    if (ws::GetOption(state.socket, ws::Option::kType, &v) < 0) return -1;
    return WriteInt(FromType(static_cast<ws::Type>(v)), value, len) ? 0 : -1;
  }
  if (level == SOL_SOCKET && name == SO_DOMAIN) {
    if (IsUnixPair(*state.description)) return WriteInt(AF_UNIX, value, len) ? 0 : -1;
    ws::Address address;
    if (ws::GetSockName(state.socket, &address) < 0) return -1;
    return WriteInt(FromFamily(address.family), value, len) ? 0 : -1;
  }
  if (level == SOL_SOCKET && name == SO_PROTOCOL) {
    if (IsUnixPair(*state.description)) return WriteInt(0, value, len) ? 0 : -1;
    if (ws::GetOption(state.socket, ws::Option::kType, &v) < 0) return -1;
    ws::Type type = static_cast<ws::Type>(v);
    int protocol = type == ws::Type::kStream ? IPPROTO_TCP
                   : type == ws::Type::kDgram ? IPPROTO_UDP : 0;
    return WriteInt(protocol, value, len) ? 0 : -1;
  }
  if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
    if (*len < sizeof(timeval)) return errno = EINVAL, -1;
    if (ws::GetOption(state.socket,
                      name == SO_RCVTIMEO ? ws::Option::kRcvTimeo : ws::Option::kSndTimeo,
                      &v) < 0) {
      return -1;
    }
    timeval tv = {};
    tv.tv_sec = v / 1000;
    tv.tv_usec = (v % 1000) * 1000;
    memcpy(value, &tv, sizeof(tv));
    *len = sizeof(tv);
    return 0;
  }
  if (level == SOL_SOCKET && name == SO_LINGER) {
    if (*len < sizeof(linger)) return errno = EINVAL, -1;
    bool on;
    int seconds;
    if (ws::HasDatagramRelay(state.description)) {
      if (ws::RetainedLinger(false, &on, &seconds, state.description) < 0) return -1;
    } else if (RecordsLinger(*state.description)) {
      if (state.description->shared) {
        const auto stored = state.description->shared->GetLinger();
        on = stored.enabled;
        seconds = stored.seconds;
      } else {
        const int stored = state.description->unix_linger.load();
        on = stored != 0;
        seconds = stored != 0 ? stored - 1 : 0;
      }
    } else if (ws::GetLinger(state.socket, &on, &seconds) < 0) {
      return -1;
    }
    linger l = {on ? 1 : 0, seconds};
    memcpy(value, &l, sizeof(l));
    *len = sizeof(l);
    return 0;
  }
  if (level == IPPROTO_IP && name == IP_MULTICAST_IF) {
    if (*len < sizeof(in_addr)) return errno = EINVAL, -1;
    if (ws::HasDatagramRelay(state.description)) {
      if (ws::LoopbackRelayOption(state.description, ws::Option::kIpMulticastIf, false, &v) < 0) return -1;
    } else if (ws::GetOption(state.socket, ws::Option::kIpMulticastIf, &v) < 0) return -1;
    in_addr address;
    address.s_addr = static_cast<in_addr_t>(v);
    memcpy(value, &address, sizeof(address));
    *len = sizeof(address);
    return 0;
  }
  if (level == IPPROTO_IP && name == IP_MULTICAST_ALL) {
    return WriteInt(0, value, len) ? 0 : -1;  // see setsockopt
  }
  return errno = ENOPROTOOPT, -1;
}

}  // extern "C"

// --- sockets in Binder transactions (ADR 0088 phase 3) -------------------------
//
// Metadata bits after kTransferredSocket; the creator's pid (SO_PEERCRED of a
// socketpair) fills the rest of the low 32 bits, divided by 4: Windows process
// ids are multiples of 4 below 2^26. The creator's uid is the high 32 bits: the
// receiver may run as another uid ($GESHER_UID), and SO_PEERCRED reports the
// creator's. Gesher's gid is its uid (getgid), so credentials whose gid differs
// do not travel, and the received end then has none, as one Linux never knew.
namespace {
constexpr uint32_t kTransferUnixDatagram = 0x2;
constexpr uint32_t kTransferPassCredentials = 0x4;
constexpr uint32_t kTransferNonBlocking = 0x8;
constexpr uint32_t kTransferPeerCredentials = 0x10;
constexpr uint32_t kTransferUnixStream = 0x20;
constexpr uint32_t kTransferPacketInfo = 0x40;  // IP_PKTINFO
constexpr uint64_t kTransferBrokeredDatagram = uint64_t{1} << 63;
constexpr uint32_t kTransferUnixNamed = 0x80;  // a named stream end (unix_named_stream)
// The pid fills bits 8..31: pid / 4 < 2^24, pids below 2^26.
constexpr int kTransferPidShift = 8;
static_assert((uint64_t{1} << kTransferPidShift) > kTransferUnixNamed, "bits overlap");
uint64_t LegacySocketMetadata(const ws::SocketDescription& d, bool brokered_datagram) {
  uint64_t m = gesher::kTransferredSocket;
  if (brokered_datagram) m |= kTransferBrokeredDatagram;
  if (d.unix_datagram_pair.load()) m |= kTransferUnixDatagram;
  if (d.unix_stream_pair.load()) m |= kTransferUnixStream;
  // A SOCK_SEQPACKET end (N44) sets both formerly exclusive pair bits.
  if (d.unix_seqpacket_pair.load()) m |= kTransferUnixDatagram | kTransferUnixStream;
  if (d.pass_credentials.load()) m |= kTransferPassCredentials;
  if (d.nonblocking.load()) m |= kTransferNonBlocking;
  if (d.recv_pktinfo.load()) m |= kTransferPacketInfo;
  if (d.unix_named_stream.load()) m |= kTransferUnixNamed;
  if (d.has_peer_credentials && d.peer_pid > 0 && d.peer_pid % 4 == 0 &&
      (static_cast<uint32_t>(d.peer_pid) >> 2) < (1u << (32 - kTransferPidShift)) &&
      d.peer_gid == d.peer_uid) {
    m |= kTransferPeerCredentials |
         uint64_t{static_cast<uint32_t>(d.peer_pid) >> 2} << kTransferPidShift |
         uint64_t{d.peer_uid} << 32;
  }
  return m;
}

int PrepareSharedSocket(uintptr_t socket, uint64_t gate, uintptr_t capability,
                        std::shared_ptr<ws::SocketDescription>* description) {
  gesher::SocketCapabilityOwner redundant_gate;
  auto d = std::make_shared<ws::SocketDescription>();
  d->shared_capability = capability;
  d->shared_gate_owner = static_cast<uintptr_t>(gate);
  *description = d;  // failures still have an owner for cleanup/quarantine
  if (!ws::Startup()) return -1;
  if (gate == 0 || gate > UINTPTR_MAX || capability == 0) return errno = EINVAL, -1;
  std::shared_ptr<gesher::socket_shared::View> view;
  const DWORD error = gesher::socket_shared::View::Map(reinterpret_cast<HANDLE>(capability),
      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(gate)), &view);
  if (error != ERROR_SUCCESS) return errno = gesher::ErrnoFromWin32(error), -1;
  d->shared = view;
  uint32_t family = 0, type = 0;
  if (!ws::NativeSocketKind(socket, &family, &type)) return -1;
  if (family != view->Data()->native_family || type != view->Data()->native_type) return errno = EINVAL, -1;
  ws::BindSharedSocket(*d, capability, view);
  redundant_gate.gate = reinterpret_cast<HANDLE>(d->shared_gate_owner);
  d->shared_gate_owner = 0;
  d->provider = ws::ClassifyProvider(socket);
  return 0;
}
}  // namespace

bool gesher::TransferSocket(int fd, uintptr_t* socket, uint64_t* metadata, uintptr_t* shared) {
  SocketFd state;
  if (!gesher::LookupSocket(fd, &state)) return false;
  auto& d = *state.description;
  const bool datagram = ws::HasDatagramRelay(state.description);
  if (d.netlink || (ws::HasLoopbackRelay(state.description) && !datagram)) return errno = EOPNOTSUPP, false;
  std::lock_guard<std::mutex> native(d.error_mutex);
  if (d.native_closing || d.native_closed) return errno = EBADF, false;
  if (d.shared) {
    if (shared == nullptr) return errno = EOPNOTSUPP, false;
    if (d.shared_capability == 0) return errno = EBADF, false;
    *shared = d.shared_capability;
    *metadata = reinterpret_cast<uintptr_t>(d.shared->GateHandle());
  } else {
    if (shared) *shared = 0;
    *metadata = LegacySocketMetadata(d, datagram);
  }
  *socket = state.socket;
  return true;
}

bool gesher::TransferSocket(int fd, uintptr_t* socket, uint64_t* metadata) {
  return TransferSocket(fd, socket, metadata, nullptr);
}

int gesher::PinSocketTransfer(const SocketFd& state, std::shared_ptr<SocketTransferPin>* out) {
  out->reset();
  auto pin = std::make_shared<SocketTransferPin>();
  SocketCapabilityOwner capability;
  auto& d = *state.description;
  // A loopback TCP relay's native socket carries none of its authority.
  const bool datagram = ws::HasDatagramRelay(state.description);
  if (d.netlink || (ws::HasLoopbackRelay(state.description) && !datagram)) return errno = EOPNOTSUPP, -1;
  // The original capability stays live while this process's ownership guard
  // prevents native close. No nested carrier/transferred-end gates are needed.
  std::lock_guard<std::mutex> native(d.error_mutex);
  if (d.native_closing || d.native_closed || (d.shared && d.shared_capability == 0)) return errno = EBADF, -1;
  HANDLE socket = nullptr;
  bool ok = true;
  if (d.shared) {
    ok = DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(d.shared_capability),
                         GetCurrentProcess(), &capability.section, 0, FALSE, DUPLICATE_SAME_ACCESS) &&
         DuplicateHandle(GetCurrentProcess(), d.shared->GateHandle(), GetCurrentProcess(),
                         &capability.gate, 0, FALSE, DUPLICATE_SAME_ACCESS);
  }
  ok = ok && DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(state.socket),
                             GetCurrentProcess(), &socket, 0, FALSE, DUPLICATE_SAME_ACCESS);
  if (!ok) {
    const int saved = gesher::ErrnoFromWin32(GetLastError());
    return errno = saved, -1;
  }
  pin->socket = reinterpret_cast<uintptr_t>(socket);
  pin->shared = reinterpret_cast<uintptr_t>(capability.section);
  pin->metadata = d.shared ? reinterpret_cast<uintptr_t>(capability.gate) : LegacySocketMetadata(d, datagram);
  capability.Release();
  *out = std::move(pin);
  return 0;
}

int gesher::CaptureSocketTransfer(int fd, std::shared_ptr<SocketTransferPin>* out) {
  SocketFd state;
  if (!gesher::LookupSocket(fd, &state)) return 0;
  return PinSocketTransfer(state, out) < 0 ? -1 : 1;
}

gesher::SocketTransferPin::~SocketTransferPin() {
  if (socket == ws::kInvalidSocket) return;
  const int saved = errno;
  DiscardTransferredSocket(socket, metadata, shared);
  errno = saved;
}

void gesher::DiscardTransferredSocket(uintptr_t socket, uint64_t metadata, uintptr_t shared) {
  if (shared != 0) {
    std::shared_ptr<ws::SocketDescription> description;
    PrepareSharedSocket(socket, metadata, shared, &description);
    ws::Close(socket, description, true);
    return;
  }
  // Retained IPC/network queues are owned centrally. Closing this actual
  // in-flight placeholder releases its kernel reference; the monitor retires
  // only after every real holder and staged descriptor has gone.
  if (metadata & kTransferBrokeredDatagram) { ws::Close(socket); return; }
  const uint64_t pair_bits = kTransferUnixDatagram | kTransferUnixStream;
  if ((metadata & (pair_bits | kTransferUnixNamed)) == 0 || !ws::Startup()) {
    ws::Close(socket);
    return;
  }
  // The description its close needs: an AF_UNIX pair end's kind (ws::Close
  // releases what waits for it when this was its last handle).
  auto description = std::make_shared<ws::SocketDescription>();
  const bool seqpacket = (metadata & pair_bits) == pair_bits;
  description->unix_seqpacket_pair.store(seqpacket);
  description->unix_datagram_pair.store((metadata & kTransferUnixDatagram) != 0);
  description->unix_stream_pair.store(!seqpacket && (metadata & kTransferUnixStream) != 0);
  description->unix_named_stream.store((metadata & kTransferUnixNamed) != 0);
  description->native_nonblocking_datagram = seqpacket;
  ws::Close(socket, description, true);
}

void gesher::DiscardTransferredSocket(uintptr_t socket, uint64_t metadata) {
  DiscardTransferredSocket(socket, metadata, 0);
}

int gesher::AdoptSocket(uintptr_t socket, uint64_t metadata, uintptr_t shared) {
  if (shared != 0) {
    std::shared_ptr<ws::SocketDescription> description;
    if (PrepareSharedSocket(socket, metadata, shared, &description) < 0) {
      const int saved = errno;
      ws::Close(socket, description, true);
      return errno = saved, -1;
    }
    return RegisterNew(socket, description->nonblocking.load(), description);
  }
  if (!ws::Startup()) {
    int saved = errno;
    ws::Close(socket);
    return errno = saved, -1;
  }
  const uint64_t seqpacket_bits = kTransferUnixDatagram | kTransferUnixStream;
  const bool seqpacket = (metadata & seqpacket_bits) == seqpacket_bits;
  int fd = seqpacket ? RegisterSeqpacket(socket, (metadata & kTransferNonBlocking) != 0)
                     : RegisterNew(socket, (metadata & kTransferNonBlocking) != 0, {}, false);
  if (fd < 0) return -1;
  SocketFd end;
  if (gesher::LookupSocket(fd, &end)) {
    ws::SocketDescription& d = *end.description;
    d.unix_datagram_pair.store((metadata & kTransferUnixDatagram) != 0);
    d.unix_stream_pair.store(!seqpacket && (metadata & kTransferUnixStream) != 0);
    d.unix_seqpacket_pair.store(seqpacket);
    d.unix_named_stream.store((metadata & kTransferUnixNamed) != 0);
    d.pass_credentials.store((metadata & kTransferPassCredentials) != 0);
    // The Winsock option travels with the socket itself (SetPacketInfo).
    d.recv_pktinfo.store((metadata & kTransferPacketInfo) != 0);
    if (metadata & kTransferBrokeredDatagram) {
      if (ws::AttachDatagramRelay(socket, end.description) < 0) {
        const int error = errno; close(fd); return errno = error ? error : EINVAL, -1;
      }
    }
    if ((metadata & kTransferPeerCredentials) != 0) {
      d.has_peer_credentials = true;
      d.peer_pid = static_cast<int32_t>(((metadata & 0xffffffffu) >> kTransferPidShift) << 2);
      d.peer_uid = static_cast<uint32_t>(metadata >> 32);
      d.peer_gid = d.peer_uid;
    }
  }
  return fd;
}

int gesher::AdoptSocket(uintptr_t socket, uint64_t metadata) {
  return AdoptSocket(socket, metadata, 0);
}
