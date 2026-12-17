// gesher-base: the Winsock side of the socket layer (see socket_internal.h).
// Only Windows' headers here, never gesher-base's <sys/socket.h>.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <mstcpip.h>
#include <mswsock.h>
#include <netioapi.h>
#include <windns.h>
#include <tlhelp32.h>
#include <gesher/binder_endpoint.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <pthread.h>

#include <mutex>
#include <algorithm>
#include <atomic>
#include <new>
#include <optional>
#include <vector>

#include "internal.h"
#include "ipv4_broadcast.h"
#include "netlink_internal.h"
#include "socket_internal.h"
#include "socket_shared.h"
#include "socket_user_copy.h"
#include "../../binder/loopback_relay.h"
#include "../../binder/native_name_resolution.h"
#include "../../binder/raw_dns_wire.h"
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif

namespace gesher { void WakePollers(); }

namespace gesher::ws {
#ifdef GESHER_FORK_LOCK
namespace {
// Process-local queues and their owner thread cannot be cloned as a live TCP
// connection. Descriptor locks precede this guard, blocking new publication.
bool RelayForkReady(void*) { return loopback_relay::TryLockForkGate(); }
void RelayForkRelease(void*) { loopback_relay::UnlockForkGate(); }
void RelayForkChild(void*) { loopback_relay::ResetForkGateAfterChild(); }
void* RelayForkIdentity() { static int identity; return &identity; }
const ForkLockOps relay_fork_ops{RelayForkReady, RelayForkRelease, RelayForkChild};
struct RelayForkRegistration {
  RelayForkRegistration() {
    RegisterForkLock(kForkOrderLeaf, "loopback relay workers", RelayForkIdentity, &relay_fork_ops);
  }
} relay_fork_registration;
}  // namespace
#endif
bool CopyFromUser(void* destination, const void* source, size_t size) {
  return usercopy::From(destination, source, size);
}
bool CopyToUser(void* destination, const void* source, size_t size) {
  return usercopy::To(destination, source, size);
}

struct ConnectRetirement {
  HANDLE started, owner;
  HMODULE module;
  bool no_owner, quarantine;
};

// Neither a caller's stack nor its thread owns pending native I/O. The worker
// retains this object, its address and both events until completion is observed.
struct ConnectOperation {
  Socket socket;
  Address address;
  sockaddr_storage native_address{};  // the actual kernel argument lives to drain
  int native_address_length = 0;
  std::shared_ptr<SocketDescription> description;
  uint64_t generation;
  OVERLAPPED overlap{};
  HANDLE submitted = nullptr;
  HANDLE reaper = nullptr;
  ConnectRetirement* retirement = nullptr;  // WinHeap, retained until owner exit
  bool pending = false, issued = false, finished = false;  // error_mutex
  int start_error = 0, result = 0;  // error_mutex, or after submitted/finished
  ULONGLONG deadline = ~ULONGLONG{0};
  std::atomic<bool> audit_close{false};  // set only by private retirement evidence
  ~ConnectOperation() {
    struct Closed { HANDLE handle; BOOL result; DWORD error; };
    auto close = [](HANDLE handle) {
      Closed result{handle, handle ? CloseHandle(handle) : TRUE, 0};
      if (!result.result) result.error = GetLastError();
      return result;
    };
    const Closed a = close(submitted), b = close(overlap.hEvent), c = close(reaper);
    if (audit_close.load()) {
      printf("TCP_PRIORITY_OPERATION_CLOSE submitted=%llu closed=%d error=%lu event=%llu closed=%d error=%lu reaper=%llu closed=%d error=%lu\n",
          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(a.handle)), a.result, a.error,
          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(b.handle)), b.result, b.error,
          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(c.handle)), c.result, c.error); fflush(stdout);
    }
  }
};

namespace {

std::atomic<uint32_t> g_process_interface{0};

// gesher-base defines bind, connect, ... itself, with Linux's types
// (socket.cc, netdb.cc). Linking Winsock's functions of the same names would
// collide with those (an import library member defines both `bind` and
// `__imp_bind`), so they are looked up in ws2_32.dll instead. decltype does
// not reference them.
struct WinsockApi {
  decltype(&::bind) bind;
  decltype(&::connect) connect;
  decltype(&::listen) listen;
  decltype(&::accept) accept;
  decltype(&::getsockname) getsockname;
  decltype(&::getpeername) getpeername;
  decltype(&::getsockopt) getsockopt;
  decltype(&::setsockopt) setsockopt;
  decltype(&::shutdown) shutdown;
  decltype(&::inet_pton) inet_pton;
  decltype(&::inet_ntop) inet_ntop;
  // Exact WinSDK legacy signatures; resolve dynamically like the socket API.
  hostent* (WSAAPI* gethostbyname)(const char*);
  hostent* (WSAAPI* gethostbyaddr)(const char*, int, int);
  servent* (WSAAPI* getservbyname)(const char*, const char*);
  servent* (WSAAPI* getservbyport)(int, const char*);
};

template <typename Fn>
void LoadProc(HMODULE module, const char* name, Fn* fn) {
  FARPROC proc = GetProcAddress(module, name);
  if (proc == nullptr) {
    fprintf(stderr, "gesher-base: ws2_32.dll has no %s\n", name);
    abort();
  }
  *fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(proc));
}

const WinsockApi& Api() {
  static const WinsockApi api = [] {
    WinsockApi a;
    // Loaded already, for the WSA* functions gesher-base imports.
    HMODULE ws2 = GetModuleHandleW(L"ws2_32.dll");
    if (ws2 == nullptr) ws2 = LoadLibraryExW(L"ws2_32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    LoadProc(ws2, "bind", &a.bind);
    LoadProc(ws2, "connect", &a.connect);
    LoadProc(ws2, "listen", &a.listen);
    LoadProc(ws2, "accept", &a.accept);
    LoadProc(ws2, "getsockname", &a.getsockname);
    LoadProc(ws2, "getpeername", &a.getpeername);
    LoadProc(ws2, "getsockopt", &a.getsockopt);
    LoadProc(ws2, "setsockopt", &a.setsockopt);
    LoadProc(ws2, "shutdown", &a.shutdown);
    LoadProc(ws2, "inet_pton", &a.inet_pton);
    LoadProc(ws2, "inet_ntop", &a.inet_ntop);
    LoadProc(ws2, "gethostbyname", &a.gethostbyname);
    LoadProc(ws2, "gethostbyaddr", &a.gethostbyaddr);
    LoadProc(ws2, "getservbyname", &a.getservbyname);
    LoadProc(ws2, "getservbyport", &a.getservbyport);
    return a;
  }();
  return api;
}

int ErrnoFromWsa(int error) {
  switch (error) {
    case WSAEINTR: return EINTR;
    case WSAEBADF:
    case WSAENOTSOCK: return ENOTSOCK;
    case WSAEACCES: return EACCES;
    case WSAEFAULT: return EFAULT;
    case WSAEINVAL: return EINVAL;
    case WSAEMFILE: return EMFILE;
    case WSAEWOULDBLOCK: return EAGAIN;
    case WSAEINPROGRESS: return EINPROGRESS;
    case WSAEALREADY: return EALREADY;
    case WSAEDESTADDRREQ: return EDESTADDRREQ;
    case WSAEMSGSIZE: return EMSGSIZE;
    case WSAEPROTOTYPE: return EPROTOTYPE;
    case WSAENOPROTOOPT: return ENOPROTOOPT;
    case WSAEPROTONOSUPPORT: return EPROTONOSUPPORT;
    case WSAESOCKTNOSUPPORT: return ESOCKTNOSUPPORT;
    case WSAEOPNOTSUPP: return EOPNOTSUPP;
    case WSAEPFNOSUPPORT: return EPFNOSUPPORT;
    case WSAEAFNOSUPPORT: return EAFNOSUPPORT;
    case WSAEADDRINUSE: return EADDRINUSE;
    case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
    case WSAENETDOWN: return ENETDOWN;
    case WSAENETUNREACH: return ENETUNREACH;
    case WSAENETRESET: return ENETRESET;
    case WSAECONNABORTED: return ECONNABORTED;
    case WSAECONNRESET: return ECONNRESET;
    case WSAENOBUFS: return ENOBUFS;
    case WSAEISCONN: return EISCONN;
    case WSAENOTCONN: return ENOTCONN;
    case WSAESHUTDOWN: return EPIPE;  // Linux: writing after shutdown(SHUT_WR)
    case WSAETOOMANYREFS: return ETOOMANYREFS;
    case WSAETIMEDOUT: return ETIMEDOUT;
    case WSAECONNREFUSED: return ECONNREFUSED;
    case WSAELOOP: return ELOOP;
    case WSAENAMETOOLONG: return ENAMETOOLONG;
    case WSAEHOSTDOWN: return EHOSTDOWN;
    case WSAEHOSTUNREACH: return EHOSTUNREACH;
    case WSAENOTEMPTY: return ENOTEMPTY;
    case WSAEUSERS: return EUSERS;
    case WSAEDQUOT: return EDQUOT;
    case WSAESTALE: return ESTALE;
    case WSAEREMOTE: return EREMOTE;
    case WSA_NOT_ENOUGH_MEMORY: return ENOMEM;
    case WSANOTINITIALISED:
    case WSASYSNOTREADY: return ENETDOWN;
    default: return EIO;
  }
}

int Fail() {
  errno = ErrnoFromWsa(WSAGetLastError());
  return -1;
}

// Overlapped, though gesher-base only makes blocking calls: Winsock ignores
// SO_RCVTIMEO and SO_SNDTIMEO on a WSASocket without WSA_FLAG_OVERLAPPED.
// Not inheritable: child processes never see gesher-base's fd table, so an
// inherited socket could not be used there anyway.
constexpr DWORD kSocketFlags = WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT;

// For send and receive: when SO_SNDTIMEO/SO_RCVTIMEO expires, Winsock
// reports WSAETIMEDOUT where Linux reports EAGAIN.
int FailIo() {
  if (WSAGetLastError() == WSAETIMEDOUT) return errno = EAGAIN, -1;
  return Fail();
}

int ToWinFamily(Family family) {
  switch (family) {
    case Family::kUnspec: return AF_UNSPEC;
    case Family::kInet: return AF_INET;
    case Family::kInet6: return AF_INET6;
    case Family::kUnix: return AF_UNIX;
    case Family::kOther: break;
  }
  return -1;
}

Family FromWinFamily(int family) {
  switch (family) {
    case AF_UNSPEC: return Family::kUnspec;
    case AF_INET: return Family::kInet;
    case AF_INET6: return Family::kInet6;
    case AF_UNIX: return Family::kUnix;
    default: return Family::kOther;
  }
}

int ToWinType(Type type) {
  switch (type) {
    case Type::kStream: return SOCK_STREAM;
    case Type::kDgram: return SOCK_DGRAM;
    case Type::kRaw: return SOCK_RAW;
    case Type::kSeqpacket: return SOCK_SEQPACKET;
    case Type::kOther: break;
  }
  return 0;
}

Type FromWinType(int type) {
  switch (type) {
    case SOCK_STREAM: return Type::kStream;
    case SOCK_DGRAM: return Type::kDgram;
    case SOCK_RAW: return Type::kRaw;
    case SOCK_SEQPACKET: return Type::kSeqpacket;
    default: return Type::kOther;
  }
}

// Winsock's sockaddr_storage from an Address; false (errno set) if the family
// has no Winsock equivalent.
bool ToWin(const Address& in, sockaddr_storage* out, int* len) {
  int family = ToWinFamily(in.family);
  if (family < 0 || in.data_len > sizeof(*out) - sizeof(out->ss_family)) {
    errno = EAFNOSUPPORT;
    return false;
  }
  memset(out, 0, sizeof(*out));
  out->ss_family = static_cast<ADDRESS_FAMILY>(family);
  memcpy(reinterpret_cast<char*>(out) + sizeof(out->ss_family), in.data, in.data_len);
  *len = static_cast<int>(sizeof(out->ss_family) + in.data_len);
  return true;
}

void FromWin(const sockaddr* in, int len, Address* out) {
  out->family = FromWinFamily(in->sa_family);
  size_t data_len = len > static_cast<int>(sizeof(in->sa_family))
                        ? static_cast<size_t>(len) - sizeof(in->sa_family) : 0;
  if (data_len > sizeof(out->data)) data_len = sizeof(out->data);
  memcpy(out->data, reinterpret_cast<const char*>(in) + sizeof(in->sa_family), data_len);
  out->data_len = data_len;
}

}  // namespace

bool Startup() {
  static std::once_flag once;
  static int result = 0;
  std::call_once(once, [] {
    WSADATA data;
    result = WSAStartup(MAKEWORD(2, 2), &data);
  });
  if (result != 0) {
    errno = ErrnoFromWsa(result);
    return false;
  }
  return true;
}

namespace {
std::shared_ptr<loopback_relay::DatagramClient> Datagram(const std::shared_ptr<SocketDescription>& description) {
  if (!description) return {};
  std::lock_guard lock(description->error_mutex);
  return description->datagram_relay;
}
std::shared_ptr<loopback_relay::Client> Relay(const std::shared_ptr<SocketDescription>& description) {
  if (!description) return {};
  std::lock_guard lock(description->error_mutex);
  return description->relay;
}
bool RelayEndpoint(const Address& address, loopback_relay::Endpoint* result) {
  sockaddr_storage native{}; int size = 0;
  if (!ToWin(address, &native, &size)) return false;
  *result = {};
  if (native.ss_family == AF_INET) {
    const auto& value = *reinterpret_cast<const sockaddr_in*>(&native);
    result->family = 4; result->port = ntohs(value.sin_port);
    memcpy(result->address, &value.sin_addr, 4);
  } else if (native.ss_family == AF_INET6) {
    const auto& value = *reinterpret_cast<const sockaddr_in6*>(&native);
    result->family = 6; result->port = ntohs(value.sin6_port); result->scope = value.sin6_scope_id;
    memcpy(result->address, &value.sin6_addr, 16);
  } else return false;
  return true;
}
bool RelayAddress(const loopback_relay::Endpoint& endpoint, Address* result) {
  if (endpoint.family == 4) {
    sockaddr_in value{}; value.sin_family = AF_INET; value.sin_port = htons(endpoint.port);
    memcpy(&value.sin_addr, endpoint.address, 4);
    FromWin(reinterpret_cast<const sockaddr*>(&value), sizeof(value), result);
  } else if (endpoint.family == 6) {
    sockaddr_in6 value{}; value.sin6_family = AF_INET6; value.sin6_port = htons(endpoint.port);
    value.sin6_scope_id = endpoint.scope; memcpy(&value.sin6_addr, endpoint.address, 16);
    FromWin(reinterpret_cast<const sockaddr*>(&value), sizeof(value), result);
  } else return errno = ENOTCONN, false;
  return true;
}
void RefreshRelay(const std::shared_ptr<SocketDescription>& description) {
  if (auto datagram = Datagram(description)) {
    const auto state = datagram->State();
    std::lock_guard lock(description->error_mutex);
    if (description->datagram_relay == datagram) {
      if (state.error && description->broker_stream.load()) description->connect_result = ErrnoFromWsa(state.error);
      description->state.store(state.connecting ? ConnectState::kConnecting : state.peer.family ? ConnectState::kConnected :
          description->broker_stream.load() && description->connect_result ? ConnectState::kFailed : ConnectState::kInitial);
    }
    return;
  }
  auto relay = Relay(description);
  if (!relay) return;
  const auto state = relay->State();
  std::lock_guard lock(description->error_mutex);
  if (description->relay != relay || description->native_closing || description->native_closed) return;
  if (state.connecting) description->state.store(ConnectState::kConnecting);
  else {
    description->state.store(state.connected ? ConnectState::kConnected : ConnectState::kFailed);
    if (state.error && !description->relay_error_recorded) {
      description->connect_error = description->connect_result = ErrnoFromWsa(state.error);
      description->relay_error_recorded = true;
    }
  }
}
void ReleaseRelayWait(void* raw) {
  static_cast<std::shared_ptr<loopback_relay::Client>*>(raw)->reset();
}
}  // namespace

bool HasLoopbackRelay(const std::shared_ptr<SocketDescription>& description) {
  return Relay(description) != nullptr || Datagram(description) != nullptr;
}
bool HasDatagramRelay(const std::shared_ptr<SocketDescription>& description) { return Datagram(description) != nullptr; }
bool RelayListening(const std::shared_ptr<SocketDescription>& description) {
  if (auto datagram = Datagram(description)) return datagram->State().listening;
  return false;
}
namespace {
bool RelayOption(Option option, loopback_relay::Option* mapped) {
  using R = loopback_relay::Option;
  switch (option) {
    case Option::kTcpNoDelay: *mapped = R::kNoDelay; return true;
    case Option::kKeepAlive: *mapped = R::kKeepAlive; return true;
    case Option::kOobInline: *mapped = R::kOobInline; return true;
    case Option::kRcvBuf: *mapped = R::kReceiveBuffer; return true;
    case Option::kSndBuf: *mapped = R::kSendBuffer; return true;
    case Option::kRcvLowat: *mapped = R::kReceiveLowWater; return true;
    case Option::kSndLowat: *mapped = R::kSendLowWater; return true;
    case Option::kDontRoute: *mapped = R::kDontRoute; return true;
    case Option::kTcpKeepIdle: *mapped = R::kKeepIdle; return true;
    case Option::kTcpKeepIntvl: *mapped = R::kKeepInterval; return true;
    case Option::kTcpKeepCnt: *mapped = R::kKeepCount; return true;
    case Option::kIpTos: *mapped = R::kIpTos; return true;
    case Option::kIpTtl: *mapped = R::kIpTtl; return true;
    case Option::kIpv6V6Only: *mapped = R::kIpv6Only; return true;
    case Option::kIpv6UnicastHops: *mapped = R::kIpv6Hops; return true;
    case Option::kIpv6TClass: *mapped = R::kIpv6TrafficClass; return true;
    default: return false;
  }
}
}  // namespace

int LoopbackRelayOption(const std::shared_ptr<SocketDescription>& description,
                        Option option, bool set, int* value) {
  if (auto datagram = Datagram(description)) {
    using D = loopback_relay::DatagramOption;
    D mapped;
    switch (option) {
      case Option::kBroadcast: mapped = D::kBroadcast; break;
      case Option::kRcvBuf: mapped = D::kReceiveBuffer; break;
      case Option::kSndBuf: mapped = D::kSendBuffer; break;
      case Option::kIpTtl: mapped = D::kIpTtl; break;
      case Option::kIpTos: mapped = D::kIpTos; break;
      case Option::kIpv6V6Only: mapped = D::kIpv6Only; break;
      case Option::kIpv6UnicastHops: mapped = D::kIpv6Hops; break;
      case Option::kIpv6TClass: mapped = D::kIpv6TrafficClass; break;
      case Option::kError: mapped = D::kError; break;
      case Option::kIpMulticastIf: mapped = D::kMulticastIf; break;
      case Option::kIpMulticastTtl: mapped = D::kMulticastTtl; break;
      case Option::kIpMulticastLoop: mapped = D::kMulticastLoop; break;
      case Option::kIpv6MulticastIf: mapped = D::kIpv6MulticastIf; break;
      case Option::kIpv6MulticastHops: mapped = D::kIpv6MulticastHops; break;
      case Option::kIpv6MulticastLoop: mapped = D::kIpv6MulticastLoop; break;
      case Option::kTcpNoDelay: mapped = D::kNoDelay; break;
      case Option::kKeepAlive: mapped = D::kKeepAlive; break;
      case Option::kOobInline: mapped = D::kOobInline; break;
      case Option::kDontRoute: mapped = D::kDontRoute; break;
      case Option::kRcvLowat: mapped = D::kReceiveLowWater; break;
      case Option::kSndLowat: mapped = D::kSendLowWater; break;
      case Option::kTcpKeepIdle: mapped = D::kKeepIdle; break;
      case Option::kTcpKeepIntvl: mapped = D::kKeepInterval; break;
      case Option::kTcpKeepCnt: mapped = D::kKeepCount; break;
      case Option::kAcceptConn: mapped = D::kAcceptConnection; break;
      default: return errno = EOPNOTSUPP, -1;
    }
    int32_t actual = *value;
    const int error = datagram->Control(mapped, set, &actual);
    if (error) return errno = ErrnoFromWsa(error), -1;
    if (!set && option == Option::kError && actual && description->broker_stream.load()) {
      std::lock_guard lock(description->error_mutex); description->connect_result = ErrnoFromWsa(actual);
    }
    if (!set && option == Option::kError && actual) actual = ErrnoFromWsa(actual);
    *value = actual; return 0;
  }
  std::lock_guard native(description->native_call_mutex);
  auto relay = Relay(description);
  if (!relay) return errno = ENOTCONN, -1;
  {
    std::lock_guard lock(description->error_mutex);
    if (description->native_closed || description->native_closing) return errno = EBADF, -1;
  }
  loopback_relay::Option mapped{};
  if (!RelayOption(option, &mapped)) return errno = EOPNOTSUPP, -1;
  int32_t actual = *value;
  const int error = relay->Control(mapped, set, &actual);
  if (error) return errno = ErrnoFromWsa(error), -1;
  if (set) {
    auto& values = description->relay_option_values;
    auto entry = std::find_if(values.begin(), values.end(),
        [option](const auto& value) { return value.first == option; });
    if (entry == values.end()) values.emplace_back(option, actual);
    else entry->second = actual;
  }
  *value = actual;
  return 0;
}
bool IsLoopbackRelayTarget(const Address& target) {
  loopback_relay::Endpoint endpoint{};
  return RelayEndpoint(target, &endpoint) && loopback_relay::IsLoopback(endpoint) &&
      binder_endpoint::UsesProtectedNetwork();
}

bool NativeListenerMatches(Socket socket, const Address& target,
                            const std::shared_ptr<SocketDescription>& description) {
  std::lock_guard native(description->native_call_mutex);
  {
    std::lock_guard lock(description->error_mutex);
    if (description->native_closed || description->native_closing || description->relay || description->netlink) return false;
  }
  int listening = 0;
  if (GetOption(socket, Option::kAcceptConn, &listening) < 0 || !listening) return false;
  Address local;
  loopback_relay::Endpoint bound{}, destination{};
  if (GetSockName(socket, &local) < 0 || !RelayEndpoint(local, &bound) ||
      !RelayEndpoint(target, &destination) || bound.port != destination.port) return false;
  auto mapped = [](loopback_relay::Endpoint* address) {
    static const uint8_t prefix[12] = {0,0,0,0,0,0,0,0,0,0,255,255};
    if (address->family == 6 && memcmp(address->address, prefix, sizeof(prefix)) == 0) {
      memmove(address->address, address->address + 12, 4);
      memset(address->address + 4, 0, 12);
      address->family = 4; address->scope = 0;
    }
  };
  const bool ipv6_listener = bound.family == 6;
  mapped(&bound); mapped(&destination);
  bool any = true;
  for (size_t i = 0; i < (bound.family == 4 ? 4u : 16u); ++i) any &= bound.address[i] == 0;
  if (bound.family == 6 && any && destination.family == 4 && ipv6_listener) {
    int only = 1;
    if (GetOption(socket, Option::kIpv6V6Only, &only) < 0 || only) return false;
    bound.family = 4;
  }
  return bound.family == destination.family &&
      (any || (bound.scope == destination.scope &&
          memcmp(bound.address, destination.address, bound.family == 4 ? 4 : 16) == 0));
}

int StartLoopbackRelay(Socket socket, const Address& target,
                        const std::shared_ptr<SocketDescription>& description) {
  loopback_relay::Request request{};
  if (!RelayEndpoint(target, &request.target) || !loopback_relay::IsLoopback(request.target) ||
      !description->relay_eligible || !binder_endpoint::UsesProtectedNetwork()) return 0;
  HANDLE token = nullptr; DWORD contained = 0, bytes = 0;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return errno = EACCES, -1;
  const BOOL inspected = GetTokenInformation(token, TokenIsAppContainer, &contained, sizeof(contained), &bytes);
  CloseHandle(token);
  if (!inspected) return errno = EACCES, -1;
  if (!contained) return 0;
  // An app's own native listener is already reachable inside its AppContainer.
  // Keep that real operation in the original namespace, without a host attempt.
  if (gesher::HasNativeListener(target, description)) return 0;
  std::lock_guard native(description->native_call_mutex);
  int type = 0;
  if (GetOption(socket, Option::kType, &type) < 0 || type != static_cast<int>(Type::kStream)) return 0;
  WSAPROTOCOL_INFOW protocol{}; int protocol_bytes = sizeof(protocol);
  if (Api().getsockopt(static_cast<SOCKET>(socket), SOL_SOCKET, SO_PROTOCOL_INFOW,
          reinterpret_cast<char*>(&protocol), &protocol_bytes) != 0 ||
      protocol_bytes != static_cast<int>(sizeof(protocol)) || protocol.iAddressFamily != ToWinFamily(target.family) ||
      protocol.iSocketType != SOCK_STREAM || protocol.iProtocol != IPPROTO_TCP ||
      protocol.ProtocolChain.ChainLen != BASE_PROTOCOL) return 0;
  Address source;
  if (GetSockName(socket, &source) == 0) {
    if (!RelayEndpoint(source, &request.source) || request.source.port) return 0;
  }
  request.source = {};
  if (BoundInterface(socket, &request.interface_index) < 0) return 0;
  // Preserve pre-connect mutations on the actual host endpoint before its
  // bind/connect. Options outside the closed wire set keep their native path.
  const Socket defaults = Open(target.family, Type::kStream, 0, false);
  if (defaults == kInvalidSocket) return 0;
  bool compatible = true;
  for (Option option : {Option::kTcpNoDelay, Option::kKeepAlive, Option::kRcvBuf, Option::kSndBuf,
       Option::kOobInline, Option::kDontRoute, Option::kTcpKeepIdle, Option::kTcpKeepIntvl,
       Option::kTcpKeepCnt, Option::kIpTos, Option::kIpTtl, Option::kIpv6V6Only, Option::kIpv6UnicastHops,
       Option::kIpv6TClass, Option::kBroadcast, Option::kRcvLowat, Option::kSndLowat}) {
    int actual = 0, initial = 0;
    const int a = GetOption(socket, option, &actual), b = GetOption(defaults, option, &initial);
    if (a != b) compatible = false;
    if (a == 0 && actual != initial) {
      loopback_relay::Option mapped{};
      if (!RelayOption(option, &mapped)) compatible = false;
      else {
        const auto index = static_cast<uint32_t>(mapped);
        request.options.mask |= 1u << index;
        request.options.values[index] = actual;
      }
    }
  }
  bool a_on = false, b_on = false; int a_seconds = 0, b_seconds = 0;
  if (GetLinger(socket, &a_on, &a_seconds) != GetLinger(defaults, &b_on, &b_seconds) ||
      a_on != b_on || a_seconds != b_seconds) compatible = false;
  Close(defaults);
  if (!compatible) return 0;
  std::lock_guard lock(description->error_mutex);
  if (description->native_closed || description->native_closing) return errno = EBADF, -1;
  if (description->connect_operation || description->legacy_connect_active || description->relay)
    return errno = EALREADY, -1;
  if (description->connect_generation == UINT64_MAX) return errno = EOVERFLOW, -1;
  auto relay = loopback_relay::Client::Start(request,
      [](const auto& operation) { return binder_endpoint::OpenLoopbackRelay(operation); },
      [] { gesher::WakePollers(); },
#ifdef GESHER_FORK_LOCK
      &gesher::ThreadLeaving
#else
      nullptr
#endif
      );
  if (!relay) return errno = ENOMEM, -1;
  ++description->connect_generation;
  description->connect_error = description->connect_result = 0;
  description->refusal_generation = 0;
  description->relay_error_recorded = false;
  GetOption(socket, Option::kSndTimeo, &description->relay_connect_timeout);
  description->relay = std::move(relay);
  description->state.store(ConnectState::kConnecting);
  return 1;
}

int AwaitLoopbackRelay(const std::shared_ptr<SocketDescription>& description, bool nonblocking) {
  auto relay = Relay(description);
  if (!relay) return errno = ENOTCONN, -1;
  int timeout = 0;
  { std::lock_guard lock(description->error_mutex); timeout = description->relay_connect_timeout; }
  const ULONGLONG deadline = timeout > 0 ? GetTickCount64() + timeout : ~ULONGLONG{0};
  int result = -1, error = EINPROGRESS;
  pthread_cleanup_push(ReleaseRelayWait, &relay);
  for (;;) {
    const auto state = relay->State();
    if (!state.connecting) {
      RefreshRelay(description);
      result = state.connected && !state.error ? 0 : -1;
      error = state.error ? ErrnoFromWsa(state.error) : ENOTCONN;
      if (!nonblocking) {
        std::lock_guard lock(description->error_mutex);
        description->connect_error = 0;
      }
      break;
    }
    if (nonblocking || GetTickCount64() >= deadline) break;
    pthread_testcancel();
    relay->WaitForChange(state.revision, 10);
  }
  pthread_cleanup_pop(0);
  if (result < 0) errno = error;
  return result;
}

int DisconnectLoopbackRelay(Socket socket, const std::shared_ptr<SocketDescription>& description) {
  std::lock_guard native(description->native_call_mutex);
  {
    std::lock_guard lock(description->error_mutex);
    if (description->native_closed || description->native_closing) return errno = EBADF, -1;
  }
  // Retained host options are the descriptor's options. Restore each confirmed
  // mutation before exposing the original native endpoint again, including a
  // reconnect to a non-loopback destination. A real failure leaves the relay
  // attached, so a failed reset cannot pretend that this state was preserved.
  for (const auto& [option, value] : description->relay_option_values) {
    if (SetOption(socket, option, value) < 0) return -1;
  }
  std::shared_ptr<loopback_relay::Client> relay;
  {
    std::lock_guard lock(description->error_mutex);
    relay = std::move(description->relay);
    description->relay_option_values.clear();
    description->state.store(ConnectState::kInitial);
    description->connect_result = description->connect_error = 0;
    description->relay_error_recorded = false;
  }
  if (relay) relay->Close();
  gesher::WakePollers();
  return 0;
}

int PollLoopbackRelay(const std::shared_ptr<SocketDescription>& description, int events) {
  if (auto datagram = Datagram(description)) {
    RefreshRelay(description);
    const auto state = datagram->State();
    std::lock_guard lock(description->error_mutex);
    if (description->native_closed || description->native_closing) return kPollNval;
    int result = 0;
    if ((events & kPollIn) && (state.packets || state.read_eof || state.error)) result |= kPollIn;
    if ((events & kPollOut) && state.writable) result |= kPollOut;
    if (state.error) result |= kPollErr;
    const bool local = description->unix_stream_pair.load() || description->unix_datagram_pair.load();
    if (description->broker_stream.load() || local) {
      if (state.connecting) return state.error ? kPollErr : 0;
      if (state.read_eof && (events & kPollRdHup)) result |= kPollRdHup;
      if ((events & kPollOut) && state.write_closed) result |= kPollOut;
      if (state.read_eof && state.write_closed) result |= kPollHup;
      if ((description->broker_stream.load() || description->unix_seqpacket_pair.load()) &&
          (state.error || description->state.load() == ConnectState::kFailed)) {
        result |= kPollHup;
        if (events & kPollOut) result |= kPollOut;
      }
    }
    return result;
  }
  auto relay = Relay(description);
  if (!relay) return 0;
  RefreshRelay(description);
  const auto state = relay->State();
  std::lock_guard lock(description->error_mutex);
  if (description->relay != relay) return 0;
  if (description->native_closing || description->native_closed) return kPollNval;
  if (state.connecting) return 0;
  int result = 0;
  if ((events & kPollIn) && (state.readable || state.read_eof || state.error)) result |= kPollIn;
  if ((events & kPollOut) && (state.writable || state.write_closed || state.error)) result |= kPollOut;
  if (description->connect_error) result |= kPollErr;
  if (state.error || (state.read_eof && state.write_closed)) result |= kPollHup;
  return result;
}

Socket Open(Family family, Type type, int protocol, bool process_binding) {
  int win_family = ToWinFamily(family);
  int win_type = ToWinType(type);
  if (win_family < 0) return errno = EAFNOSUPPORT, kInvalidSocket;
  if (win_type == 0) return errno = ESOCKTNOSUPPORT, kInvalidSocket;
  SOCKET s = WSASocketW(win_family, win_type, protocol, nullptr, 0, kSocketFlags);
  if (s == INVALID_SOCKET) return Fail(), kInvalidSocket;
  if (win_family == AF_INET6) {
    // Linux's default (net.ipv6.bindv6only = 0): an IPv6 socket also takes
    // IPv4 peers as v4-mapped addresses. Windows defaults to IPv6 only.
    DWORD v6only = 0;
    Api().setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only),
                     sizeof(v6only));
  }
  if (win_type == SOCK_DGRAM) {
    // Windows fails the next recv with WSAECONNRESET when an ICMP "port
    // unreachable" arrives for an earlier send; Linux ignores it on
    // unconnected sockets.
    BOOL report = FALSE;
    DWORD bytes;
    WSAIoctl(s, SIO_UDP_CONNRESET, &report, sizeof(report), nullptr, 0, &bytes, nullptr, nullptr);
  }
  uint32_t ifindex = ProcessInterface();
  if (process_binding && (win_family == AF_INET || win_family == AF_INET6) && ifindex != 0 &&
      BindInterface(static_cast<Socket>(s), ifindex) != 0) {
    int saved = errno;
    closesocket(s);
    errno = saved;
    return kInvalidSocket;
  }
  return static_cast<Socket>(s);
}

int ValidateInterface(uint32_t ifindex) {
  if (ifindex == 0) return 0;
  MIB_IF_ROW2 row{};
  row.InterfaceIndex = ifindex;
  if (GetIfEntry2(&row) != NO_ERROR) return errno = ENONET, -1;
  if (row.OperStatus != IfOperStatusUp) return errno = ENETDOWN, -1;
  return 0;
}

int SetProcessInterface(uint32_t ifindex) {
  if (ValidateInterface(ifindex) != 0) return -1;
  g_process_interface.store(ifindex);
  return 0;
}

uint32_t ProcessInterface() { return g_process_interface.load(); }

int DnsServers(uint32_t ifindex, std::vector<Address>* servers, uint32_t* selected) {
  if (!Startup()) return -1;
  if (ifindex == 0) ifindex = ProcessInterface();
  if (ifindex == 0) {
    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_addr.s_addr = htonl(0x08080808);
    DWORD best = 0;
    if (GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&destination), &best) != NO_ERROR) {
      return errno = ENONET, -1;
    }
    ifindex = best;
  }
  if (ValidateInterface(ifindex) != 0) return -1;
  if (selected != nullptr) *selected = ifindex;
  ULONG size = 16384;
  std::vector<unsigned char> buffer;
  ULONG status = ERROR_BUFFER_OVERFLOW;
  for (int retry = 0; retry < 4 && status == ERROR_BUFFER_OVERFLOW; ++retry) {
    buffer.resize(size);
    status = GetAdaptersAddresses(AF_UNSPEC, 0, nullptr,
        reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
  }
  if (status != NO_ERROR) return errno = EIO, -1;
  for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter != nullptr;
       adapter = adapter->Next) {
    if (adapter->IfIndex != ifindex && adapter->Ipv6IfIndex != ifindex) continue;
    for (auto* dns = adapter->FirstDnsServerAddress; dns != nullptr; dns = dns->Next) {
      sockaddr_storage address{};
      memcpy(&address, dns->Address.lpSockaddr, dns->Address.iSockaddrLength);
      if (address.ss_family == AF_INET) {
        reinterpret_cast<sockaddr_in*>(&address)->sin_port = htons(53);
      } else if (address.ss_family == AF_INET6) {
        auto* v6 = reinterpret_cast<sockaddr_in6*>(&address);
        // Windows' legacy site-local placeholders are not DNS servers.
        if (v6->sin6_addr.s6_addr[0] == 0xfe && v6->sin6_addr.s6_addr[1] == 0xc0) continue;
        v6->sin6_port = htons(53);
      } else {
        continue;
      }
      Address converted;
      FromWin(reinterpret_cast<sockaddr*>(&address), dns->Address.iSockaddrLength, &converted);
      servers->push_back(converted);
    }
    break;
  }
  return servers->empty() ? (errno = ENONET, -1) : 0;
}

bool RawDnsUsesBroker() {
  return binder_endpoint::UsesProtectedNetwork() &&
      name_resolution::RequiresBrokerForProcess(GetCurrentProcess());
}
int RawDnsQuery(uint32_t index, const uint8_t* packet, size_t size, uint32_t flags,
                uint32_t budget_ms, const std::atomic<bool>& cancelled, std::vector<uint8_t>* answer) {
  raw_dns::Request request;
  request.interface_index = index; request.flags = flags;
  request.length = static_cast<uint32_t>(size); request.budget_ms = budget_ms;
  raw_dns::Reply reply;
  const auto deadline = GetTickCount64() + budget_ms;
  if (!binder_endpoint::ResolveRawDns(request, packet, &reply, answer, [&] { return !cancelled.load(); }))
    return cancelled ? ECANCELED : GetTickCount64() >= deadline ? ETIMEDOUT : EIO;
  if (reply.error == raw_dns::kNoNetwork) return ENONET;
  if (reply.error == raw_dns::kIoError) return EIO;
  if (reply.error == raw_dns::kBadMessage) return EBADMSG;
  if (reply.error == WSATRY_AGAIN) return EAGAIN;
  return reply.error ? ErrnoFromWsa(reply.error) : 0;
}

int SocketFamily(Socket s) {
  WSAPROTOCOL_INFOW info{};
  int length = sizeof(info);
  if (Api().getsockopt(s, SOL_SOCKET, SO_PROTOCOL_INFOW,
                       reinterpret_cast<char*>(&info), &length) != 0) return Fail();
  return info.iAddressFamily;
}

int BoundInterface(Socket s, uint32_t* ifindex) {
  int family = SocketFamily(s);
  if (family < 0) return -1;
  DWORD value = 0;
  int length = sizeof(value);
  int level = family == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP;
  int option = family == AF_INET6 ? IPV6_UNICAST_IF : IP_UNICAST_IF;
  if (family != AF_INET && family != AF_INET6) return errno = EAFNOSUPPORT, -1;
  if (Api().getsockopt(s, level, option, reinterpret_cast<char*>(&value), &length) != 0) return Fail();
  // Both getters return host byte order, including IP_UNICAST_IF.
  *ifindex = value;
  return 0;
}

int BindInterface(Socket s, uint32_t ifindex) {
  if (ValidateInterface(ifindex) != 0) return -1;
  int family = SocketFamily(s);
  if (family < 0) return -1;
  if (family != AF_INET && family != AF_INET6) return errno = EAFNOSUPPORT, -1;
  sockaddr_storage peer{};
  int peer_length = sizeof(peer);
  if (Api().getpeername(s, reinterpret_cast<sockaddr*>(&peer), &peer_length) == 0) {
    return errno = EISCONN, -1;
  }
  if (WSAGetLastError() != WSAENOTCONN && WSAGetLastError() != WSAEINVAL) return Fail();
  DWORD v6only = 1;
  int length = sizeof(v6only);
  if (family == AF_INET6 && Api().getsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY,
      reinterpret_cast<char*>(&v6only), &length) != 0) return Fail();
  // Dual-stack sockets need both options. IPv4's index is in network byte
  // order; IPv6's is in host byte order (Microsoft's UNICAST_IF contract).
  DWORD previous4 = 0;
  bool ipv4 = family == AF_INET || v6only == 0;
  if (ipv4) {
    length = sizeof(previous4);
    if (Api().getsockopt(s, IPPROTO_IP, IP_UNICAST_IF,
        reinterpret_cast<char*>(&previous4), &length) != 0) return Fail();
    DWORD index4 = htonl(ifindex);
    if (Api().setsockopt(s, IPPROTO_IP, IP_UNICAST_IF,
        reinterpret_cast<const char*>(&index4), sizeof(index4)) != 0) return Fail();
  }
  if (family == AF_INET6 && Api().setsockopt(s, IPPROTO_IPV6, IPV6_UNICAST_IF,
      reinterpret_cast<const char*>(&ifindex), sizeof(ifindex)) != 0) {
    int saved = ErrnoFromWsa(WSAGetLastError());
    previous4 = htonl(previous4);
    if (ipv4) Api().setsockopt(s, IPPROTO_IP, IP_UNICAST_IF,
        reinterpret_cast<const char*>(&previous4), sizeof(previous4));
    return errno = saved, -1;
  }
  return 0;
}

namespace {
void SeqpacketBeforeCloseImpl(Socket s, SocketDescription& description);  // AF_UNIX SOCK_SEQPACKET (N44)
bool SeqpacketLastHolder(Socket s);
ULONG HandleCount(Socket s);
void UnixDatagramBeforeClose(Socket s);

// The last handle of an AF_UNIX pair end closes (N43): descriptors queued for
// it can never be received, and Linux releases them with the socket
// (unix_release_sock purges its queue). A stream end retires its queue at the
// broker before the native close (the broker checks the handle); a datagram
// end takes its unread datagrams and releases their groups. Another process
// (or the broker, for an end in flight) holding the end keeps them queued.
// An end of a named stream connection retires as a stream pair's does.
void UnixPairBeforeClose(Socket s, SocketDescription& description) {
  const bool named = description.unix_named_stream.load();
  const bool stream = description.unix_stream_pair.load() || named;
  if (!stream && !description.unix_datagram_pair.load()) return;
  if (!gesher::UnixRightsAvailable()) return;
  ULONG handles = HandleCount(s);
  // A named end's second handle may be the broker's, for the moment a sweep
  // asks about the end (binderd's ReadNamedEnd): asked again shortly, the
  // count is the holders' own. (Should the sweep still hold it, it finds its
  // copy the last one and retires the end itself.)
  for (int i = 0; named && handles == 2 && i < 5; ++i) {
    Sleep(1);
    handles = HandleCount(s);
  }
  if (handles != 1) return;
  if (stream) {
    uint32_t local, peer;
    const int saved = errno;
    if (StreamSlots(s, description, &local, &peer)) {
      gesher::RetireStream(local, StreamQueue(local, peer), s);
    }
    errno = saved;
  } else {
    UnixDatagramBeforeClose(s);
  }
}

std::mutex g_failed_close_mutex;
std::shared_ptr<SocketDescription> g_failed_close_head;
bool g_failed_close_worker = false;

void QueueFailedClose(const std::shared_ptr<SocketDescription>& description);

DWORD WINAPI RetryFailedCloses(void*) {
  for (;;) {
    std::shared_ptr<SocketDescription> batch;
    {
      std::lock_guard<std::mutex> queue(g_failed_close_mutex);
      batch = std::move(g_failed_close_head);
      if (!batch) {
        g_failed_close_worker = false;
        return 0;
      }
    }
    // Retry every retained ownership once per batch. One persistent failure
    // cannot starve other sockets whose close can now complete.
    while (batch) {
      auto description = std::move(batch);
      {
        std::lock_guard<std::mutex> queue(g_failed_close_mutex);
        batch = std::move(description->failed_close_next);
        description->failed_close_queued = false;
      }
      Socket socket;
      {
        std::lock_guard<std::mutex> native(description->error_mutex);
        socket = description->quarantined_socket;
      }
      if (socket != kInvalidSocket && Close(socket, description, false) < 0) QueueFailedClose(description);
    }
    Sleep(10);
  }
}

void QueueFailedClose(const std::shared_ptr<SocketDescription>& description) {
  std::lock_guard<std::mutex> queue(g_failed_close_mutex);
  if (!description->failed_close_queued) {
    description->failed_close_next = std::move(g_failed_close_head);
    g_failed_close_head = description;
    description->failed_close_queued = true;
  }
  if (g_failed_close_worker) return;
  g_failed_close_worker = true;
  HANDLE worker = CreateThread(nullptr, 0, RetryFailedCloses, nullptr, 0, nullptr);
  if (worker != nullptr) CloseHandle(worker);
  else {
    // Ownership remains quarantined even if the OS cannot start a worker.
    // A subsequent failed close retries worker creation without losing it.
    g_failed_close_worker = false;
    fprintf(stderr, "gesher-base: native socket close retry worker unavailable error=%lu; ownership retained\n",
            static_cast<unsigned long>(GetLastError()));
  }
}
}  // namespace

int Close(Socket s, const std::shared_ptr<SocketDescription>& description, bool retain_failure) {
  if (description && description->netlink) {
    gesher::NetlinkClose(*description->netlink);
    return 0;
  }
  if (!description) return closesocket(static_cast<SOCKET>(s)) == 0 ? 0 : Fail();
  const auto keep_alive = description;  // a successful retry may clear its self-quarantine
  (void)keep_alive;
  if (auto relay = Relay(description)) relay->Close();
  auto retained = Datagram(description);
  const bool managed = description->shared && gesher::socket_shared::Read(&description->shared->Data()->phase) !=
      static_cast<uint64_t>(gesher::socket_shared::Phase::kUnmanaged);
  if (!retained && !managed) {
    if (description->unix_seqpacket_pair.load()) SeqpacketBeforeCloseImpl(s, *description);
    else UnixPairBeforeClose(s, *description);
  }
  std::optional<gesher::socket_shared::Gate> gate;
  if (description->shared) {
    gate.emplace(description->shared);
    if (gate->Error() != ERROR_SUCCESS) {
      const int error = gesher::ErrnoFromWin32(gate->Error());
      if (retain_failure) {
        {
          std::lock_guard<std::mutex> native(description->error_mutex);
          description->quarantined_socket = s;
          description->failed_close_owner = description;
        }
        gate.reset();
        QueueFailedClose(description);
      }
      return errno = error, -1;
    }
  }
  bool already_closed;
  {
    std::lock_guard<std::mutex> lock(description->error_mutex);
    already_closed = description->native_closed;
    description->native_closing = true;
  }
  std::unique_lock<std::mutex> native_call(description->native_call_mutex);
  // SO_LINGER may wait. Never make a finite poll wait for this native call
  // while trying to refresh its completion metadata.
  const int physical_result = already_closed || closesocket(static_cast<SOCKET>(s)) == 0 ? 0 : Fail();
  int result = physical_result, saved = errno;
  if (retained) {
    if (!physical_result) {
      const int error = retained->CommitClose();
      if (error) { result = -1; saved = ErrnoFromWsa(error); }
    }
    retained->Close();
  }
  {
    std::lock_guard<std::mutex> lock(description->error_mutex);
    // closesocket cancels pending operations. Its event/OVERLAPPED remain owned
    // by the worker until actual completion, including when the number is reused.
    if (physical_result == 0) {
      description->native_closed = true;
      if (result == 0 && description->shared_gate_owner != 0) {
        if (CloseHandle(reinterpret_cast<HANDLE>(description->shared_gate_owner))) description->shared_gate_owner = 0;
        else { result = -1; saved = gesher::ErrnoFromWin32(GetLastError()); }
      }
      // Keep the counted capability until every owned auxiliary handle has
      // closed. A retry never repeats the already successful native close.
      if (result == 0 && description->shared_capability != 0) {
        if (CloseHandle(reinterpret_cast<HANDLE>(description->shared_capability))) description->shared_capability = 0;
        else { result = -1; saved = gesher::ErrnoFromWin32(GetLastError()); }
      }
    }
    if (result == 0) {
      description->quarantined_socket = kInvalidSocket;
      description->failed_close_owner.reset();
    }
    else if (retain_failure) {
      // No allocation after ownership was removed from the fd table. A failed
      // physical close retains both actual handle and description explicitly.
      description->quarantined_socket = s;
      description->failed_close_owner = description;
    }
    description->native_closing = false;
  }
  native_call.unlock();
  gate.reset();
  if (result == 0 && description->shared && !description->shared->Data()->broker.Empty())
    gesher::socket_shared::RunAfterGates(&gesher::RefreshSocketLifetimes);
  if (result < 0 && retain_failure) {
    QueueFailedClose(description);
    fprintf(stderr, "gesher-base: native socket close failed errno=%d; SOCKET=%llu retained for retry\n", saved,
            static_cast<unsigned long long>(s));
  }
  errno = saved;
  return result;
}

Socket Duplicate(Socket s) {
  WSAPROTOCOL_INFOW info;
  if (WSADuplicateSocketW(static_cast<SOCKET>(s), GetCurrentProcessId(), &info) != 0) {
    return Fail(), kInvalidSocket;
  }
  SOCKET result = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0,
                             kSocketFlags);
  if (result == INVALID_SOCKET) return Fail(), kInvalidSocket;
  return static_cast<Socket>(result);
}

int SetNonBlocking(Socket s, bool on) {
  u_long mode = on ? 1 : 0;
  return ioctlsocket(static_cast<SOCKET>(s), FIONBIO, &mode) == 0 ? 0 : Fail();
}

bool NativeSocketKind(Socket s, uint32_t* family, uint32_t* type) {
  WSAPROTOCOL_INFOW info{};
  int length = sizeof(info);
  if (Api().getsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_PROTOCOL_INFOW,
                      reinterpret_cast<char*>(&info), &length) != 0) return Fail(), false;
  if (length != static_cast<int>(sizeof(info)) || info.iAddressFamily <= 0 || info.iSocketType <= 0)
    return errno = EIO, false;
  *family = static_cast<uint32_t>(info.iAddressFamily);
  *type = static_cast<uint32_t>(info.iSocketType);
  return true;
}

int ConfigureOwnedDatagram(Socket s) {
  WSAPROTOCOL_INFOW info{};
  int length = sizeof(info);
  if (Api().getsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_PROTOCOL_INFOW,
                      reinterpret_cast<char*>(&info), &length) != 0) return Fail();
  if (length != static_cast<int>(sizeof(info))) return errno = EIO, -1;
  if ((info.iAddressFamily != AF_INET && info.iAddressFamily != AF_INET6) ||
      info.iSocketType != SOCK_DGRAM || info.iProtocol != IPPROTO_UDP) return 0;
  // RegisterSocket transfers ownership, including a previously blocking native
  // endpoint. Normalize once BEFORE publication; dup aliases retain this basis.
  return SetNonBlocking(s, true) < 0 ? -1 : 1;
}

int Bind(Socket s, const Address& address, const std::shared_ptr<SocketDescription>& description) {
  std::unique_lock<std::mutex> native_call;
  if (description) {
    native_call = std::unique_lock<std::mutex>(description->native_call_mutex);
    std::lock_guard<std::mutex> lock(description->error_mutex);
    if (description->native_closed || description->native_closing) return errno = EBADF, -1;
    if (description->relay) return errno = EINVAL, -1;
  }
  sockaddr_storage ss;
  int len;
  if (!ToWin(address, &ss, &len)) return -1;
  return Api().bind(static_cast<SOCKET>(s), reinterpret_cast<sockaddr*>(&ss), len) == 0 ? 0 : Fail();
}

int Connect(Socket s, const Address& address) {
  sockaddr_storage ss;
  int len;
  if (!ToWin(address, &ss, &len)) return -1;
  if (Api().connect(static_cast<SOCKET>(s), reinterpret_cast<sockaddr*>(&ss), len) == 0) return 0;
  // A non-blocking connect reports WSAEWOULDBLOCK where Linux says EINPROGRESS.
  if (WSAGetLastError() == WSAEWOULDBLOCK) return errno = EINPROGRESS, -1;
  return Fail();
}

int ConnectLegacy(Socket s, const Address& address, const std::shared_ptr<SocketDescription>& description,
                  void (*before_native)(void*), void* context) {
  // These exact provider paths do not initiate a TCP handshake. Coordination
  // is separate from completion metadata, so poll/getters never wait on it.
  const bool coordinated = description->native_nonblocking_datagram ||
      (description->provider == Provider::kNativeIpv4Tcp && address.family == Family::kUnspec);
  if (!coordinated) {
    if (before_native) return errno = EOPNOTSUPP, -1;
    return Connect(s, address);  // unchanged, unqualified provider/legacy path
  }
  std::lock_guard<std::mutex> native_call(description->native_call_mutex);
  if (before_native) before_native(context);
  {
    std::lock_guard<std::mutex> lock(description->error_mutex);
    if (description->native_closed || description->native_closing) return errno = EBADF, -1;
  }
  return Connect(s, address);
}

namespace {

// Called with error_mutex held. Only a signaled native completion can retire
// an issued OVERLAPPED; cancellation or closing its socket alone is not enough.
void FinishConnect(const std::shared_ptr<ConnectOperation>& operation) {
  auto& op = *operation;
  auto& description = *op.description;
  if (op.finished) return;
  if (description.native_closing) return;
  if (op.pending && WaitForSingleObject(op.overlap.hEvent, 0) != WAIT_OBJECT_0) return;
  int result = op.start_error;
  if (op.pending) {
    if (description.native_closed) {
      // Do not query a numeric SOCKET after last-close: it may name a new
      // endpoint now. The signaled event is the operation's completion proof.
      result = ECANCELED;
    } else {
      DWORD bytes = 0, flags = 0;
      if (!WSAGetOverlappedResult(static_cast<SOCKET>(op.socket), &op.overlap, &bytes, FALSE, &flags)) {
        const int error = WSAGetLastError();
        if (error == WSA_IO_INCOMPLETE) return;
        result = error == ERROR_OPERATION_ABORTED ? ECANCELED : ErrnoFromWsa(error);
      } else result = 0;
    }
  }
  if (result == 0 && !description.native_closed &&
      Api().setsockopt(static_cast<SOCKET>(op.socket), SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0) != 0) result = ErrnoFromWsa(WSAGetLastError());
  op.result = result;
  op.finished = true;
  if (description.connect_generation == op.generation && description.connect_operation == operation) {
    if (!description.native_closed) {
      description.connect_result = result;
      description.connect_error = result;
      description.refusal_generation = op.issued && result == ECONNREFUSED ? op.generation : 0;
      description.state.store(result == 0 || result == EISCONN ? ConnectState::kConnected : ConnectState::kFailed);
    }
    description.connect_operation.reset();  // break the description/operation cycle
  }
}

DWORD WINAPI ConnectReaper(void* raw) {
  // Only WinAPI and trivial values. This thread never enters pthread/CRT/C++
  // ownership. Its actual owner HANDLE, not a TID or early event, proves exit.
  auto* retirement = static_cast<ConnectRetirement*>(raw);
  if (WaitForSingleObject(retirement->started, INFINITE) != WAIT_OBJECT_0 ||
      retirement->quarantine || (!retirement->owner && !retirement->no_owner) ||
      (retirement->owner && WaitForSingleObject(retirement->owner, INFINITE) != WAIT_OBJECT_0)) {
    OutputDebugStringW(L"gesher-base: connect owner retirement quarantined; module and native lifetime records retained\n");
    for (;;) Sleep(INFINITE);
  }
  if ((retirement->owner && !CloseHandle(retirement->owner)) || !CloseHandle(retirement->started)) {
    OutputDebugStringW(L"gesher-base: connect owner handle retirement quarantined; module retained\n");
    for (;;) Sleep(INFINITE);
  }
  HMODULE module = retirement->module;
  if (!HeapFree(GetProcessHeap(), 0, retirement)) {
    OutputDebugStringW(L"gesher-base: connect owner ticket retirement quarantined; module retained\n");
    for (;;) Sleep(INFINITE);
  }
  if (module) FreeLibraryAndExitThread(module, 0);
  return 0;
}

void* ConnectOwner(void* raw) {
  {
    std::unique_ptr<std::shared_ptr<ConnectOperation>> transfer(static_cast<std::shared_ptr<ConnectOperation>*>(raw));
    auto operation = *transfer;
    transfer.reset();
    auto& op = *operation;
    // Capture the actual self thread object without numeric TID lookup. The
    // detached pthread record may retire normally; the reaper retains this
    // separate noninherited HANDLE until the entire owning wrapper has exited.
    const bool captured = DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                                         &op.retirement->owner, SYNCHRONIZE, FALSE, 0) != FALSE;
    if (!captured) op.retirement->quarantine = true;
    if (!SetEvent(op.retirement->started)) op.retirement->quarantine = true;
    {
      std::lock_guard<std::mutex> lock(op.description->error_mutex);
      if (!captured) op.start_error = EIO;
      else if (op.description->native_closed || op.description->native_closing || op.description->connect_generation != op.generation) {
        op.start_error = EBADF;
      } else {
        WSAPROTOCOL_INFOW protocol{}; int length = sizeof(protocol);
        GUID id = WSAID_CONNECTEX; LPFN_CONNECTEX connect_ex = nullptr; DWORD bytes = 0;
        if (!ToWin(op.address, &op.native_address, &op.native_address_length)) op.start_error = errno;
        else if (Api().getsockopt(static_cast<SOCKET>(op.socket), SOL_SOCKET, SO_PROTOCOL_INFOW, reinterpret_cast<char*>(&protocol), &length) != 0 ||
                 WSAIoctl(static_cast<SOCKET>(op.socket), SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof(id), &connect_ex, sizeof(connect_ex), &bytes, nullptr, nullptr) != 0) op.start_error = ErrnoFromWsa(WSAGetLastError());
        else {
          sockaddr_storage local{}; length = sizeof(local);
          if (Api().getsockname(static_cast<SOCKET>(op.socket), reinterpret_cast<sockaddr*>(&local), &length) != 0) {
            if (WSAGetLastError() != WSAEINVAL) op.start_error = ErrnoFromWsa(WSAGetLastError());
            else {
              local.ss_family = static_cast<ADDRESS_FAMILY>(protocol.iAddressFamily);
              const int bind_length = protocol.iAddressFamily == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
              if (Api().bind(static_cast<SOCKET>(op.socket), reinterpret_cast<sockaddr*>(&local), bind_length) != 0) op.start_error = ErrnoFromWsa(WSAGetLastError());
            }
          }
          if (op.start_error == 0) {
            op.issued = true;
            if (!connect_ex(static_cast<SOCKET>(op.socket), reinterpret_cast<sockaddr*>(&op.native_address), op.native_address_length, nullptr, 0, nullptr, &op.overlap)) {
              const int error = WSAGetLastError();
              op.pending = error == ERROR_IO_PENDING;
              op.start_error = op.pending ? 0 : ErrnoFromWsa(error);
            }
          }
        }
      }
      if (!op.pending) FinishConnect(operation);
      SetEvent(op.submitted);
    }
    if (op.pending) {
      // A failed wait is not permission to free live native context. Retain
      // the owner/module and continue looking for actual kernel completion.
      while (WaitForSingleObject(op.overlap.hEvent, INFINITE) != WAIT_OBJECT_0) Sleep(100);
    }
    for (;;) {
      bool finished;
      { std::lock_guard<std::mutex> lock(op.description->error_mutex); FinishConnect(operation); finished = op.finished; }
      if (finished) break;
      Sleep(10);  // native close publication may still be in progress
    }
  }  // destroy C++ context, then return through the normal pthread/TLS wrapper
  return nullptr;
}

}  // namespace

std::shared_ptr<ConnectOperation> StartConnect(Socket s, const Address& address,
    const std::shared_ptr<SocketDescription>& description) {
  std::lock_guard<std::mutex> lock(description->error_mutex);
  if (description->provider != Provider::kNativeIpv4Tcp || address.family != Family::kInet) return errno = EOPNOTSUPP, nullptr;
  if (description->native_closed || description->native_closing) return errno = EBADF, nullptr;
  if (description->connect_operation || description->legacy_connect_active) return errno = EALREADY, nullptr;
  if (description->state.load() == ConnectState::kConnected) return errno = EISCONN, nullptr;
  const ConnectState previous_state = description->state.load();
  if (description->connect_generation == UINT64_MAX) return errno = EOVERFLOW, nullptr;
  auto operation = std::make_shared<ConnectOperation>();
  auto& op = *operation;
  op.socket = s; op.address = address; op.description = description;
  op.generation = ++description->connect_generation;
  int send_timeout = 0;
  if (GetOption(s, Option::kSndTimeo, &send_timeout) < 0) return nullptr;
  if (send_timeout > 0) op.deadline = DeadlineAfter(send_timeout);
  op.overlap.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  op.submitted = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!op.overlap.hEvent || !op.submitted) return FailWithLastError(), nullptr;
  // No C++ allocation may throw after the reaper has started waiting for its
  // owner publication. Reserve the exact transfer before pin/thread creation.
  std::unique_ptr<std::shared_ptr<ConnectOperation>> transfer(new (std::nothrow) std::shared_ptr<ConnectOperation>(operation));
  if (!transfer) return errno = ENOMEM, nullptr;
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(&ConnectOwner), &module)) return FailWithLastError(), nullptr;
  auto* retirement = static_cast<ConnectRetirement*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(ConnectRetirement)));
  if (!retirement) return errno = ENOMEM, nullptr;
  retirement->started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!retirement->started) { const int saved = ErrnoFromWin32(GetLastError()); HeapFree(GetProcessHeap(), 0, retirement); return errno = saved, nullptr; }
  // Pin before either thread can start. The WinAPI-only reaper releases it
  // only after observing the actual owning pthread wrapper's native exit.
  if (module != GetModuleHandleW(nullptr)) {
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&ConnectOwner), &retirement->module)) {
      const int saved = ErrnoFromWin32(GetLastError()); CloseHandle(retirement->started); HeapFree(GetProcessHeap(), 0, retirement); return errno = saved, nullptr;
    }
  }
  op.retirement = retirement;
  op.reaper = CreateThread(nullptr, 0, ConnectReaper, retirement, 0, nullptr);
  if (!op.reaper) {
    const int saved = ErrnoFromWin32(GetLastError());
    if (retirement->module) FreeLibrary(retirement->module);
    CloseHandle(retirement->started); HeapFree(GetProcessHeap(), 0, retirement);
    return errno = saved, nullptr;
  }
  description->connect_result = description->connect_error = 0;
  description->refusal_generation = 0;
  description->connect_operation = operation;
  description->state.store(ConnectState::kConnecting);
  pthread_attr_t attributes;
  int created = pthread_attr_init(&attributes);
  const bool initialized = created == 0;
  if (created == 0) created = pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
  pthread_t thread;
  if (created == 0) created = pthread_create(&thread, &attributes, ConnectOwner, transfer.get());
  if (initialized) pthread_attr_destroy(&attributes);
  if (created != 0) {
    description->connect_operation.reset();
    description->state.store(previous_state);
    retirement->no_owner = true;
    // A failed creation has no running owner. The pre-reserved reaper still
    // owns ticket/pin cleanup. A failed publication keeps that owner quarantined.
    if (!SetEvent(retirement->started)) retirement->quarantine = true;
    return errno = gesher_errno_from_crt(created), nullptr;
  }
  transfer.release();  // ownership transferred even if the worker already began
  return operation;
}

int AwaitConnectRetirement(const std::shared_ptr<ConnectOperation>& operation, int timeout_ms) {
  const DWORD wait = WaitForSingleObject(operation->reaper, timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms));
  if (wait == WAIT_OBJECT_0) {
    operation->audit_close.store(true);
    HMODULE image = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(&ConnectOwner), &image)) {
      wchar_t path[1024]{}; const DWORD size = GetModuleFileNameW(image, path, 1024);
      if (size > 0 && size < 1024) {
        const wchar_t* name = wcsrchr(path, L'\\'); name = name ? name + 1 : path;
        printf("TCP_PRIORITY_OWNER_CODE module=%ls owner_rva=%llu reaper_rva=%llu\n", name,
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&ConnectOwner) - reinterpret_cast<uintptr_t>(image)),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&ConnectReaper) - reinterpret_cast<uintptr_t>(image)));
      }
    }
    printf("TCP_PRIORITY_OPERATION_HANDLES submitted=%llu event=%llu reaper=%llu native_retired=1\n",
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(operation->submitted)),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(operation->overlap.hEvent)),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(operation->reaper))); fflush(stdout);
  }
  return wait == WAIT_OBJECT_0 ? 0 : (errno = wait == WAIT_TIMEOUT ? ETIMEDOUT : EIO, -1);
}

bool ReadConnectOwnerCensus(OwnerCensus* result) {
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return FailWithLastError(), false;
  THREADENTRY32 entry{}; entry.dwSize = sizeof(entry); uint32_t count = 0;
  if (!Thread32First(snapshot, &entry)) { const DWORD saved = GetLastError(); CloseHandle(snapshot); return errno = ErrnoFromWin32(saved), false; }
  do {
    if (entry.th32OwnerProcessID == GetCurrentProcessId()) ++count;
    entry.dwSize = sizeof(entry);
  } while (Thread32Next(snapshot, &entry));
  const DWORD enumeration = GetLastError();
  if (!CloseHandle(snapshot)) return FailWithLastError(), false;
  if (enumeration != ERROR_NO_MORE_FILES) return errno = ErrnoFromWin32(enumeration), false;
  DWORD handles = 0;
  if (!GetProcessHandleCount(GetCurrentProcess(), &handles)) return FailWithLastError(), false;
  result->handles = handles; result->threads = count;
  return true;
}

void RefreshConnect(const std::shared_ptr<SocketDescription>& description) {
  RefreshRelay(description);
  std::lock_guard<std::mutex> lock(description->error_mutex);
  auto operation = description->connect_operation;
  if (operation && WaitForSingleObject(operation->submitted, 0) == WAIT_OBJECT_0) FinishConnect(operation);
}

namespace {
int WaitConnectEvent(HANDLE event, ULONGLONG deadline) {
  int result = 0;
  for (;;) {
    // Linux cancels the waiting caller, not the socket's TCP attempt. The
    // independent owner retains all context until completion or last-close.
    pthread_testcancel();
    int remaining = deadline == ~ULONGLONG{0} ? 10 : MillisUntil(deadline);
    const DWORD wait = WaitForSingleObject(event, static_cast<DWORD>(remaining > 10 ? 10 : remaining));
    if (wait == WAIT_OBJECT_0) break;
    if (wait == WAIT_FAILED) { result = -1; break; }
    if (deadline != ~ULONGLONG{0} && MonotonicMicros() >= deadline) { result = 1; break; }
  }
  return result;
}
}  // namespace

int AwaitConnect(const std::shared_ptr<ConnectOperation>& operation, bool nonblocking) {
  if (WaitConnectEvent(operation->submitted, ~ULONGLONG{0}) != 0) return errno = EIO, -1;
  if (nonblocking && operation->pending) return errno = EINPROGRESS, -1;
  if (operation->pending) {
    const int wait = WaitConnectEvent(operation->overlap.hEvent, operation->deadline);
    // Linux's SO_SNDTIMEO returns EINPROGRESS and leaves the attempt alive.
    if (wait != 0) return errno = wait > 0 ? EINPROGRESS : EIO, -1;
  }
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(operation->description->error_mutex);
      FinishConnect(operation);
      if (operation->finished) {
        if (operation->description->connect_generation == operation->generation) operation->description->connect_error = 0;
        return operation->result == 0 ? 0 : (errno = operation->result, -1);
      }
    }
    pthread_testcancel();
    if (operation->deadline != ~ULONGLONG{0} && MonotonicMicros() >= operation->deadline) return errno = EINPROGRESS, -1;
    Sleep(1);  // wait for close publication without spinning on its signaled I/O event
  }
}

namespace {
bool HasSharedConnection(const SocketDescription& description) {
  if (!description.shared) return false;
  namespace shared = gesher::socket_shared;
  const auto* data = description.shared->Data();
  const auto phase = static_cast<shared::Phase>(shared::Read(&data->phase));
  return phase == shared::Phase::kConnected ||
      (phase == shared::Phase::kUnmanaged && (shared::Read(&data->io_flags) & shared::kByteOnlyConnected) != 0);
}
}  // namespace

int AwaitSharedConnect(Socket s, const std::shared_ptr<SocketDescription>& description, bool nonblocking,
                        uint64_t original_deadline) {
  namespace shared = gesher::socket_shared;
  // The broker already reported a pending native attempt. Preserve that
  // nonblocking submission result even if completion wins the return race.
  if (nonblocking) return errno = EINPROGRESS, -1;
  SocketOperationLease lease(description);
  if (lease.Error() != 0) return errno = lease.Error(), -1;
  ULONGLONG deadline = original_deadline;
  if (deadline == 0) {
    int timeout = 0;
    if (GetOption(s, Option::kSndTimeo, &timeout) < 0) return -1;
    deadline = timeout > 0 ? DeadlineAfter(timeout) : ~ULONGLONG{0};
  }
  int result = -1, error = EINPROGRESS;
  auto cleanup = [](void* raw) { static_cast<SocketOperationLease*>(raw)->Reset(); };
  pthread_cleanup_push(cleanup, &lease);
  for (;;) {
    pthread_testcancel();
    {
      std::lock_guard<std::mutex> native(description->error_mutex);
      if (description->native_closed || description->native_closing) { error = EBADF; break; }
    }
    const auto phase = static_cast<shared::Phase>(shared::Read(&description->shared->Data()->phase));
    if (HasSharedConnection(*description)) { result = 0; break; }
    if (phase == shared::Phase::kFailed || phase == shared::Phase::kRetired) {
      error = SharedConnectError(*description, true);
      if (error == 0) error = phase == shared::Phase::kRetired ? EPIPE : EIO;
      break;
    }
    if (nonblocking || (deadline != ~ULONGLONG{0} && MillisUntil(deadline) == 0)) break;
    PollEntry entry{s, kPollOut, 0, description};
    const int wait = deadline == ~ULONGLONG{0} ? 10 : std::min(10, MillisUntil(deadline));
    if (Poll(&entry, 1, wait) < 0) { error = errno; break; }
    gesher::RefreshSocketLifetimes();
  }
  pthread_cleanup_pop(0);
  if (result < 0) errno = error;
  return result;
}

int ConnectShared(Socket s, const Address& address, std::shared_ptr<SocketDescription>& description,
                   bool* managed) {
  *managed = false;
  bool nonblocking;
  int timeout = 0;
  {
    std::lock_guard<std::mutex> native(description->error_mutex);
    if (description->native_closed || description->native_closing) return errno = EBADF, -1;
    nonblocking = description->nonblocking.load();
    if (!nonblocking && GetOption(s, Option::kSndTimeo, &timeout) < 0) return -1;
  }
  const ULONGLONG deadline = timeout > 0 ? DeadlineAfter(timeout) : ~ULONGLONG{0};
  gesher::SocketFd state;
  state.socket = s;
  state.description = description;
  std::shared_ptr<gesher::SocketTransferPin> pin;
  if (gesher::PinSocketTransfer(state, &pin) < 0) return -1;
  struct Caller {
    std::shared_ptr<SocketDescription>* description;
    gesher::SocketFd* state;
    std::shared_ptr<gesher::SocketTransferPin>* pin;
  } caller{&description, &state, &pin};
  auto cleanup = [](void* raw) {
    auto& owner = *static_cast<Caller*>(raw);
    owner.pin->reset();
    owner.state->description.reset();
    owner.description->reset();
  };
  int result = -1, error = 0;
  pthread_cleanup_push(cleanup, &caller);
  for (;;) {
    pthread_testcancel();
    {
      std::lock_guard<std::mutex> native(description->error_mutex);
      if (description->native_closed || description->native_closing) { error = EBADF; break; }
    }
    result = gesher::ManagedSocketConnect(pin, address, managed);
    error = errno;
    if (*managed && result < 0 && error == EINPROGRESS) {
      result = AwaitSharedConnect(s, description, nonblocking, deadline);
      error = errno;
      break;
    }
    if (result == 0 || !*managed || error != EAGAIN || nonblocking) break;
    int wait = 10;
    if (deadline != ~ULONGLONG{0}) {
      const int remaining = MillisUntil(deadline);
      if (remaining == 0) break;
      wait = std::min(wait, remaining);
    }
    // There is no connected native endpoint to poll until admission succeeds.
    // Recheck the real listener/gate after a bounded cancellation slice.
    Sleep(static_cast<DWORD>(wait));
  }
  pthread_cleanup_pop(0);
  errno = error;
  return result;
}

int Listen(Socket s, int backlog, const std::shared_ptr<SocketDescription>& description) {
  std::unique_lock<std::mutex> native_call;
  if (description) {
    native_call = std::unique_lock<std::mutex>(description->native_call_mutex);
    std::lock_guard<std::mutex> lock(description->error_mutex);
    if (description->native_closed || description->native_closing) return errno = EBADF, -1;
    if (description->relay) return errno = EINVAL, -1;
  }
  return Api().listen(static_cast<SOCKET>(s), backlog) == 0 ? 0 : Fail();
}

Socket Accept(Socket s, Address* peer) {
  sockaddr_storage ss;
  int len = sizeof(ss);
  SOCKET result = Api().accept(static_cast<SOCKET>(s), reinterpret_cast<sockaddr*>(&ss), &len);
  if (result == INVALID_SOCKET) return Fail(), kInvalidSocket;
  // Accepted sockets inherit the listener's (non-)blocking mode in Winsock,
  // but are always blocking on Linux.
  u_long mode = 0;
  ioctlsocket(result, FIONBIO, &mode);
  SetHandleInformation(reinterpret_cast<HANDLE>(result), HANDLE_FLAG_INHERIT, 0);
  if (peer != nullptr) FromWin(reinterpret_cast<sockaddr*>(&ss), len, peer);
  return static_cast<Socket>(result);
}

int GetSockName(Socket s, Address* address, const std::shared_ptr<SocketDescription>& description) {
  if (auto datagram = Datagram(description)) return RelayAddress(datagram->State().local, address) ? 0 : -1;
  if (auto relay = Relay(description)) {
    auto state = relay->State();
    const ULONGLONG deadline = GetTickCount64() + 5000;
    int cancel_state = 0;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
    // Wait only for the control handshake's real native bind. The source
    // phase precedes connect, so a remote timeout never delays getsockname.
    while (!state.local.family && state.connecting && GetTickCount64() < deadline) {
      relay->WaitForChange(state.revision, 10);
      state = relay->State();
    }
    const int result = RelayAddress(state.local, address) ? 0 : -1;
    const int saved = result < 0 && state.error ? ErrnoFromWsa(state.error) : errno;
    relay.reset();
    pthread_setcancelstate(cancel_state, nullptr);
    errno = saved;
    return result;
  }
  sockaddr_storage ss;
  int len = sizeof(ss);
  if (Api().getsockname(static_cast<SOCKET>(s), reinterpret_cast<sockaddr*>(&ss), &len) != 0) {
    return Fail();
  }
  FromWin(reinterpret_cast<sockaddr*>(&ss), len, address);
  return 0;
}

int GetPeerName(Socket s, Address* address, const std::shared_ptr<SocketDescription>& description) {
  if (auto datagram = Datagram(description)) return RelayAddress(datagram->State().peer, address) ? 0 : -1;
  if (auto relay = Relay(description)) {
    const auto state = relay->State();
    if (!state.connected) return errno = ENOTCONN, -1;
    return RelayAddress(state.peer, address) ? 0 : -1;
  }
  sockaddr_storage ss;
  int len = sizeof(ss);
  if (Api().getpeername(static_cast<SOCKET>(s), reinterpret_cast<sockaddr*>(&ss), &len) != 0) {
    return Fail();
  }
  FromWin(reinterpret_cast<sockaddr*>(&ss), len, address);
  return 0;
}

int Shutdown(Socket s, bool read, bool write, const std::shared_ptr<SocketDescription>& description) {
  if (auto datagram = Datagram(description)) {
    const int error = datagram->Shutdown(read, write); return error ? (errno = ErrnoFromWsa(error), -1) : 0;
  }
  if (auto relay = Relay(description)) {
    const int error = relay->Shutdown(read, write);
    return error ? (errno = ErrnoFromWsa(error), -1) : 0;
  }
  int how = read && write ? SD_BOTH : read ? SD_RECEIVE : SD_SEND;
  return Api().shutdown(static_cast<SOCKET>(s), how) == 0 ? 0 : Fail();
}

int Available(Socket s, int* bytes, const std::shared_ptr<SocketDescription>& description) {
  if (auto datagram = Datagram(description)) { *bytes = static_cast<int>(datagram->State().readable); return 0; }
  if (auto relay = Relay(description)) {
    *bytes = static_cast<int>(std::min<size_t>(relay->State().readable, INT_MAX));
    return 0;
  }
  u_long n = 0;
  if (ioctlsocket(static_cast<SOCKET>(s), FIONREAD, &n) != 0) return Fail();
  *bytes = static_cast<int>(n);
  return 0;
}

namespace {

DWORD ToWinMsgFlags(int flags) {
  DWORD result = 0;
  if (flags & kMsgOob) result |= MSG_OOB;
  if (flags & kMsgPeek) result |= MSG_PEEK;
  if (flags & kMsgDontRoute) result |= MSG_DONTROUTE;
  if (flags & kMsgWaitAll) result |= MSG_WAITALL;
  return result;
}

constexpr size_t kMaxBuffers = 64;

bool ToWsaBufs(const Buffer* buffers, size_t count, WSABUF* out) {
  if (count > kMaxBuffers) return errno = EMSGSIZE, false;
  for (size_t i = 0; i < count; ++i) {
    if (buffers[i].len > 0xFFFFFFFFu) return errno = EINVAL, false;
    out[i].buf = static_cast<char*>(buffers[i].data);
    out[i].len = static_cast<ULONG>(buffers[i].len);
  }
  return true;
}

}  // namespace

ptrdiff_t Send(Socket s, const Buffer* buffers, size_t count, int flags, const Address* to) {
  WSABUF bufs[kMaxBuffers];
  if (!ToWsaBufs(buffers, count, bufs)) return -1;
  sockaddr_storage ss;
  int len = 0;
  if (to != nullptr && !ToWin(*to, &ss, &len)) return -1;
  DWORD sent = 0;
  if (WSASendTo(static_cast<SOCKET>(s), bufs, static_cast<DWORD>(count), &sent,
                ToWinMsgFlags(flags), to != nullptr ? reinterpret_cast<sockaddr*>(&ss) : nullptr,
                len, nullptr, nullptr) != 0) {
    return FailIo();
  }
  return static_cast<ptrdiff_t>(sent);
}

namespace {
thread_local PacketInfo* t_packet_info = nullptr;

LPFN_WSARECVMSG RecvMsgFunction(SOCKET s) {
  static std::atomic<LPFN_WSARECVMSG> function{nullptr};
  LPFN_WSARECVMSG f = function.load(std::memory_order_acquire);
  if (f != nullptr) return f;
  GUID id = WSAID_WSARECVMSG;
  DWORD bytes = 0;
  if (WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof(id), &f, sizeof(f), &bytes,
               nullptr, nullptr) != 0) {
    return nullptr;
  }
  function.store(f, std::memory_order_release);
  return f;
}

// The host's IPv4 unicast addresses (host byte order), and the local address
// recently chosen toward a few senders, kept for a second: a broadcast or
// multicast receive asks for them per datagram (a unicast one never does).
// `broadcasts` republishes the subnets' broadcast addresses for the unicast
// check, which reads them without the mutex.
struct LocalIpv4 {
  uint32_t address, mask, ifindex;
};
struct SpecificDestinationCache {
  std::mutex mutex;
  ULONGLONG loaded = 0;
  bool valid = false;
  std::vector<LocalIpv4> addresses;
  struct Route {
    uint32_t source = 0, local = 0;
  } routes[8];
  size_t next_route = 0;
  gesher::net::DirectedBroadcastSet broadcasts;
  std::atomic<ULONGLONG> published{0};  // GetTickCount64 of the last refresh attempt
};
constexpr ULONGLONG kLocalAddressLifetimeMs = 1000;

SpecificDestinationCache& LocalAddressCache() {
  static SpecificDestinationCache* cache = new SpecificDestinationCache;
  return *cache;
}

// Refreshes the cache (its mutex held) once it is older than its lifetime.
void RefreshLocalAddresses(SpecificDestinationCache& cache) {
  const ULONGLONG now = GetTickCount64();
  if (cache.valid && now - cache.loaded < kLocalAddressLifetimeMs) return;
  cache.valid = false;
  cache.addresses.clear();
  for (auto& route : cache.routes) route = {};
  cache.published.store(now, std::memory_order_relaxed);
  MIB_UNICASTIPADDRESS_TABLE* table = nullptr;
  if (GetUnicastIpAddressTable(AF_INET, &table) != NO_ERROR) {
    cache.broadcasts.Invalidate();
    return;
  }
  for (ULONG i = 0; i < table->NumEntries; ++i) {
    const MIB_UNICASTIPADDRESS_ROW& row = table->Table[i];
    // Linux selects among usable (not tentative or duplicate) addresses.
    if (row.DadState != IpDadStatePreferred) continue;
    const uint8_t prefix = row.OnLinkPrefixLength > 32 ? 32 : row.OnLinkPrefixLength;
    LocalIpv4 entry;
    entry.address = ntohl(row.Address.Ipv4.sin_addr.s_addr);
    entry.mask = prefix == 0 ? 0 : 0xffffffffu << (32 - prefix);
    entry.ifindex = row.InterfaceIndex;
    cache.addresses.push_back(entry);
  }
  FreeMibTable(table);
  cache.loaded = now;
  cache.valid = true;
  std::vector<gesher::net::Ipv4Interface> interfaces;
  interfaces.reserve(cache.addresses.size());
  for (const LocalIpv4& local : cache.addresses) interfaces.push_back({local.address, local.mask});
  cache.broadcasts.Publish(interfaces.data(), interfaces.size());
}

// ipi_spec_dst of an IPv4 datagram (host byte order), as Linux's
// fib_compute_spec_dst: the destination itself when it is one of this host's
// addresses. For a broadcast (limited or a local subnet's directed broadcast)
// or multicast destination, the preferred source address of the route back to
// the sender, or with no sender address (0.0.0.0) an address of the interface
// it arrived on. `received_flags` are WSARecvMsg's: Windows marks a datagram
// received as a link-layer broadcast (MSG_BCAST) or multicast (MSG_MCAST),
// but a subnet-directed broadcast this host sent to itself carries no
// MSG_BCAST, so the destination is also compared with the local subnets'
// broadcast addresses. That comparison reads a lock-free snapshot, refreshed
// at most once a second by whichever receive finds the mutex free, so a
// unicast datagram, the common case, never waits for the mutex.
uint32_t SpecificDestination(uint32_t ifindex, uint32_t destination, uint32_t source, DWORD received_flags) {
  auto& cache = LocalAddressCache();
  if (GetTickCount64() - cache.published.load(std::memory_order_relaxed) >= kLocalAddressLifetimeMs) {
    std::unique_lock<std::mutex> lock(cache.mutex, std::try_to_lock);
    if (lock.owns_lock()) RefreshLocalAddresses(cache);
  }
  if (gesher::net::ClassifyIpv4Destination(destination, (received_flags & MSG_BCAST) != 0,
                                           (received_flags & MSG_MCAST) != 0, cache.broadcasts) ==
      gesher::net::Ipv4DestinationKind::kUnicast) {
    return destination;
  }
  const bool multicast = (destination >> 28) == 0xe;
  bool broadcast = destination == 0xffffffffu;
  uint32_t on_interface = 0, on_sender_subnet = 0;
  {
    std::lock_guard<std::mutex> lock(cache.mutex);
    RefreshLocalAddresses(cache);
    for (const LocalIpv4& local : cache.addresses) {
      // A /31 or /32 has no broadcast address (RFC 3021).
      if (!multicast && !broadcast && local.mask < 0xfffffffeu && destination == (local.address | ~local.mask))
        broadcast = true;
      if (local.ifindex != ifindex) continue;
      if (on_interface == 0) on_interface = local.address;
      // inet_select_addr prefers an address on the sender's subnet.
      if (on_sender_subnet == 0 && source != 0 && (source & local.mask) == (local.address & local.mask))
        on_sender_subnet = local.address;
    }
    if (on_sender_subnet != 0) on_interface = on_sender_subnet;
    if (!multicast && !broadcast) return destination;
    if (source != 0) {
      for (const auto& route : cache.routes) {
        if (route.source == source && route.local != 0) return route.local;
      }
    }
  }
  if (source != 0) {
    SOCKADDR_INET to{};
    to.Ipv4.sin_family = AF_INET;
    to.Ipv4.sin_addr.s_addr = htonl(source);
    MIB_IPFORWARD_ROW2 route{};
    SOCKADDR_INET chosen{};
    if (GetBestRoute2(nullptr, 0, nullptr, &to, 0, &route, &chosen) == NO_ERROR &&
        chosen.si_family == AF_INET && chosen.Ipv4.sin_addr.s_addr != 0) {
      const uint32_t local = ntohl(chosen.Ipv4.sin_addr.s_addr);
      std::lock_guard<std::mutex> lock(cache.mutex);
      auto& slot = cache.routes[cache.next_route++ % (sizeof(cache.routes) / sizeof(cache.routes[0]))];
      slot.source = source;
      slot.local = local;
      return local;
    }
  }
  return on_interface != 0 ? on_interface : destination;
}

// The IPv4 sender of a datagram, also from a dual-stack socket's v4-mapped
// IPv6 address (host byte order); 0 if none.
uint32_t Ipv4Source(const sockaddr_storage& peer) {
  if (peer.ss_family == AF_INET) return ntohl(reinterpret_cast<const sockaddr_in&>(peer).sin_addr.s_addr);
  if (peer.ss_family != AF_INET6) return 0;
  const auto& v6 = reinterpret_cast<const sockaddr_in6&>(peer);
  if (!IN6_IS_ADDR_V4MAPPED(&v6.sin6_addr)) return 0;
  uint32_t address;
  std::memcpy(&address, &v6.sin6_addr.s6_addr[12], sizeof(address));
  return ntohl(address);
}
}  // namespace

void SetReceivePacketInfo(PacketInfo* info) { t_packet_info = info; }

int SetPacketInfo(Socket s, bool on) {
  DWORD value = on ? 1 : 0;
  if (Api().setsockopt(static_cast<SOCKET>(s), IPPROTO_IP, IP_PKTINFO,
                       reinterpret_cast<const char*>(&value), sizeof(value)) != 0) {
    return FailIo();
  }
  return 0;
}

ptrdiff_t Recv(Socket s, Buffer* buffers, size_t count, int flags, Address* from,
               int* result_flags) {
  int type = 0;
  int type_len = sizeof(type);
  if (Api().getsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_TYPE,
                       reinterpret_cast<char*>(&type), &type_len) != 0) return FailIo();
  WSAPROTOCOL_INFOW protocol = {};
  int protocol_len = sizeof(protocol);
  if (type == SOCK_DGRAM &&
      Api().getsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_PROTOCOL_INFOW,
                       reinterpret_cast<char*>(&protocol), &protocol_len) != 0) return FailIo();
  if (type == SOCK_DGRAM && protocol.iProtocol == IPPROTO_UDP &&
      (protocol.iAddressFamily == AF_INET || protocol.iAddressFamily == AF_INET6)) {
    // Windows discards the tail on WSAEMSGSIZE. Receive an entire ordinary IP
    // datagram in ONE operation instead of FIONREAD/peek followed by consume:
    // another receiver (including a duplicated handle) can take the head packet
    // between those operations. No endpoint lock or cached packet is needed.
    // 65536 exceeds the maximum UDP payload on Windows for both IP families.
    if (count > 1024) return errno = EMSGSIZE, -1;
    for (size_t i = 0; i < count; ++i) {
      if (buffers[i].len > PTRDIFF_MAX) return errno = EINVAL, -1;
    }
    std::unique_ptr<char, decltype(&std::free)> packet(
        static_cast<char*>(std::malloc(65536)), &std::free);
    if (!packet) return errno = ENOMEM, -1;
    WSABUF whole = {65536, packet.get()};
    sockaddr_storage peer = {};
    int peer_len = sizeof(peer);
    DWORD received = 0;
    // Actual Linux UDP receives ignore OOB and WAITALL; Winsock may reject them.
    DWORD win_flags = ToWinMsgFlags(flags & ~(kMsgWaitAll | kMsgOob));
    PacketInfo* packet_info = t_packet_info;
    if (packet_info != nullptr) *packet_info = {};
    if (packet_info != nullptr) {
      // IP_PKTINFO: WSARecvMsg returns the datagram's IN_PKTINFO (enabled on
      // the socket by SetPacketInfo) with it, in the same single operation.
      // A dual-stack IPv6 socket reports it for its IPv4 (v4-mapped) datagrams.
      LPFN_WSARECVMSG recv_msg = RecvMsgFunction(static_cast<SOCKET>(s));
      if (recv_msg == nullptr) return FailIo();
      alignas(WSACMSGHDR) char control[256] = {};
      WSAMSG message = {};
      // The sender is needed for ipi_spec_dst even if the caller does not ask.
      message.name = reinterpret_cast<sockaddr*>(&peer);
      message.namelen = peer_len;
      message.lpBuffers = &whole;
      message.dwBufferCount = 1;
      message.Control.buf = control;
      message.Control.len = sizeof(control);
      message.dwFlags = win_flags;
      if (recv_msg(static_cast<SOCKET>(s), &message, &received, nullptr, nullptr) != 0) return FailIo();
      peer_len = message.namelen;
      for (WSACMSGHDR* c = WSA_CMSG_FIRSTHDR(&message); c != nullptr; c = WSA_CMSG_NXTHDR(&message, c)) {
        if (c->cmsg_level != IPPROTO_IP || c->cmsg_type != IP_PKTINFO) continue;
        IN_PKTINFO info;
        std::memcpy(&info, WSA_CMSG_DATA(c), sizeof(info));
        packet_info->valid = true;
        packet_info->ifindex = info.ipi_ifindex;
        std::memcpy(packet_info->address, &info.ipi_addr, sizeof(packet_info->address));
        const uint32_t local = htonl(SpecificDestination(info.ipi_ifindex, ntohl(info.ipi_addr.s_addr),
                                                         Ipv4Source(peer), message.dwFlags));
        std::memcpy(packet_info->local, &local, sizeof(packet_info->local));
      }
    } else if (WSARecvFrom(static_cast<SOCKET>(s), &whole, 1, &received, &win_flags,
                           from != nullptr ? reinterpret_cast<sockaddr*>(&peer) : nullptr,
                           from != nullptr ? &peer_len : nullptr, nullptr, nullptr) != 0) {
      return FailIo();
    }
    size_t copied = 0;
    for (size_t i = 0; i < count; ++i) {
      size_t n = buffers[i].len < received - copied ? buffers[i].len : received - copied;
      if (!CopyToUser(buffers[i].data, packet.get() + copied, n)) return errno = EFAULT, -1;
      copied += n;
    }
    if (from != nullptr) FromWin(reinterpret_cast<sockaddr*>(&peer), peer_len, from);
    if (result_flags != nullptr) *result_flags = copied < received ? kMsgTrunc : 0;
    return static_cast<ptrdiff_t>((flags & kMsgTrunc) ? received : copied);
  }
  WSABUF bufs[kMaxBuffers];
  if (!ToWsaBufs(buffers, count, bufs)) return -1;
  sockaddr_storage ss;
  int len = sizeof(ss);
  DWORD received = 0;
  DWORD win_flags = ToWinMsgFlags(flags);
  // Streams without a requested native address use the connected receive
  // entry. Public Unix source names are supplied from their canonical state.
  // Choose before receiving; an error must never replay a consuming call.
  const int result = type == SOCK_STREAM && from == nullptr
      ? WSARecv(static_cast<SOCKET>(s), bufs, static_cast<DWORD>(count), &received, &win_flags, nullptr, nullptr)
      : WSARecvFrom(static_cast<SOCKET>(s), bufs, static_cast<DWORD>(count), &received, &win_flags,
                     from != nullptr ? reinterpret_cast<sockaddr*>(&ss) : nullptr,
                     from != nullptr ? &len : nullptr, nullptr, nullptr);
  if (result != 0) {
    if (WSAGetLastError() != WSAEMSGSIZE) return FailIo();
    // A datagram larger than the buffers: Linux returns the part that fit.
    received = 0;
    for (size_t i = 0; i < count; ++i) received += bufs[i].len;
  }
  if (from != nullptr) FromWin(reinterpret_cast<sockaddr*>(&ss), len, from);
  if (result_flags != nullptr) *result_flags = 0;
  return static_cast<ptrdiff_t>(received);
}

namespace {

void ReleaseDatagramCaller(void* raw) {
  // The normal caller owns this SocketFd reference. Deferred cancellation in
  // the pinned -fno-exceptions build need not run its C++ destructor.
  static_cast<std::shared_ptr<SocketDescription>*>(raw)->reset();
}

ptrdiff_t DatagramIo(Socket s, Buffer* buffers, size_t count, int flags,
                     Address* from, const Address* to, bool writing,
                     std::shared_ptr<SocketDescription>& description, bool dont_wait,
                     int* result_flags) {
  const bool nonblocking = dont_wait || description->nonblocking.load();
  int timeout = 0;
  {
    std::lock_guard<std::mutex> lock(description->error_mutex);
    if (description->native_closed || description->native_closing) return errno = EBADF, -1;
    if (GetOption(s, writing ? Option::kSndTimeo : Option::kRcvTimeo, &timeout) < 0) return -1;
  }
  const ULONGLONG deadline = timeout > 0 ? DeadlineAfter(timeout) : ~ULONGLONG{0};
  ptrdiff_t result = -1;
  int saved = 0;
  pthread_cleanup_push(ReleaseDatagramCaller, &description);
  for (;;) {
    pthread_testcancel();  // no lock or temporary owning poll snapshot survives
    {
      std::lock_guard<std::mutex> lock(description->error_mutex);
      if (description->native_closed || description->native_closing) {
        result = -1; saved = EBADF;
      } else {
        // Permanent native nonblocking mode bounds this call even if another
        // reader consumed readiness or an alias changed logical O_NONBLOCK.
        result = writing ? Send(s, buffers, count, flags, to)
                         : Recv(s, buffers, count, flags, from, result_flags);
        saved = errno;
      }
    }
    if (result >= 0 || saved != EAGAIN || nonblocking) break;
    int wait = 10;
    if (deadline != ~ULONGLONG{0}) {
      const int remaining = MillisUntil(deadline);
      if (remaining == 0) { saved = EAGAIN; break; }
      if (remaining < wait) wait = remaining;
    }
    {
      PollEntry entry{s, writing ? kPollOut : kPollIn, 0, description};
      if (Poll(&entry, 1, wait) < 0) { saved = errno; break; }
    }  // release the snapshot before the next cancellation point
  }
  pthread_cleanup_pop(0);
  errno = saved;
  return result;
}

ptrdiff_t SendOwnedRaw(Socket s, const Buffer* buffers, size_t count, int flags, const Address* to,
                       std::shared_ptr<SocketDescription>& description, bool dont_wait) {
  if (!description->native_nonblocking_datagram) return Send(s, buffers, count, flags, to);
  return DatagramIo(s, const_cast<Buffer*>(buffers), count, flags, nullptr, to, true,
                    description, dont_wait, nullptr);
}

ptrdiff_t RecvOwnedRaw(Socket s, Buffer* buffers, size_t count, int flags, Address* from,
                       std::shared_ptr<SocketDescription>& description, bool dont_wait,
                       int* result_flags) {
  if (!description->native_nonblocking_datagram) return Recv(s, buffers, count, flags, from, result_flags);
  return DatagramIo(s, buffers, count, flags, from, nullptr, false, description, dont_wait, result_flags);
}

// ADR 0088: every datagram on a Gesher AF_UNIX datagram socketpair (a connected
// loopback UDP pair) starts with this header. Both ends are Gesher's; callers
// see only the payload, and SO_PASSCRED the credentials.
struct UnixDatagramHeader {
  uint32_t magic;
  uint16_t version;
  uint16_t size;
  int32_t pid;
  uint32_t uid;
  uint32_t gid;
  uint32_t descriptors;  // SCM_RIGHTS: descriptors in the broker group whose token follows
};
static_assert(sizeof(UnixDatagramHeader) == 24, "header layout");
constexpr uint32_t kUnixMagic = 0x58554747;  // "GGUX"
constexpr uint16_t kUnixVersion = 1;
constexpr size_t kUnixHeader = sizeof(UnixDatagramHeader);
// With descriptors, the header is followed by their group's token (two u64),
// and `size` covers both.
constexpr size_t kUnixRightsHeader = kUnixHeader + 2 * sizeof(uint64_t);
constexpr size_t kLoopbackDatagram = 65507;  // the largest IPv4 UDP payload
constexpr size_t kReceiveBuffer = 65536;

ptrdiff_t SendUnixDatagram(Socket s, const Buffer* buffers, size_t count, int flags, const Address* to,
                           std::shared_ptr<SocketDescription>& description, bool dont_wait,
                           const RightsToken* rights) {
  const bool with_rights = rights != nullptr && rights->count != 0;
  const size_t header_size = with_rights ? kUnixRightsHeader : kUnixHeader;
  size_t total = 0;
  for (size_t i = 0; i < count; ++i) {
    if (buffers[i].len > kLoopbackDatagram - header_size - total) return errno = EMSGSIZE, -1;
    total += buffers[i].len;
  }
  std::unique_ptr<char, decltype(&std::free)> packet(
      static_cast<char*>(std::malloc(header_size + total)), &std::free);
  if (!packet) return errno = ENOMEM, -1;
  const UnixCredentials self = LocalCredentials();
  UnixDatagramHeader header = {kUnixMagic, kUnixVersion, static_cast<uint16_t>(header_size),
                               self.pid, self.uid, self.gid, with_rights ? rights->count : 0};
  memcpy(packet.get(), &header, kUnixHeader);
  if (with_rights) memcpy(packet.get() + kUnixHeader, rights->value, sizeof(rights->value));
  size_t at = header_size;
  for (size_t i = 0; i < count; ++i) {
    if (!CopyFromUser(packet.get() + at, buffers[i].data, buffers[i].len)) return errno = EFAULT, -1;
    at += buffers[i].len;
  }
  Buffer whole = {packet.get(), at};
  const ptrdiff_t sent = SendOwnedRaw(s, &whole, 1, flags, to, description, dont_wait);
  if (sent < 0) return sent;
  // A datagram is sent whole or not at all.
  const ptrdiff_t header_bytes = static_cast<ptrdiff_t>(header_size);
  return sent >= header_bytes ? sent - header_bytes : 0;
}

ptrdiff_t RecvUnixDatagram(Socket s, Buffer* buffers, size_t count, int flags, Address* from,
                           std::shared_ptr<SocketDescription>& description, bool dont_wait,
                           int* result_flags, UnixCredentials* credentials, RightsToken* rights) {
  std::unique_ptr<char, decltype(&std::free)> packet(
      static_cast<char*>(std::malloc(kReceiveBuffer)), &std::free);
  if (!packet) return errno = ENOMEM, -1;
  for (;;) {
    Buffer whole = {packet.get(), kReceiveBuffer};
    const ptrdiff_t n = RecvOwnedRaw(s, &whole, 1, flags & ~kMsgTrunc, from, description,
                                     dont_wait, nullptr);
    if (n < 0) return n;
    UnixDatagramHeader header = {};
    if (static_cast<size_t>(n) >= kUnixHeader) memcpy(&header, packet.get(), kUnixHeader);
    const size_t header_size = header.descriptors != 0 ? kUnixRightsHeader : kUnixHeader;
    if (static_cast<size_t>(n) < header_size || header.magic != kUnixMagic ||
        header.version != kUnixVersion || header.size != header_size) {
      // Not from a Gesher AF_UNIX endpoint (another local process wrote to the
      // loopback port): no socketpair on Linux could receive it. Drop it; a
      // peek still has to consume it.
      if ((flags & kMsgPeek) != 0) {
        Buffer drop = {packet.get(), kReceiveBuffer};
        RecvOwnedRaw(s, &drop, 1, flags & ~(kMsgPeek | kMsgTrunc), nullptr, description, true,
                     nullptr);
      }
      continue;
    }
    RightsToken carried;
    if (header.descriptors != 0) {
      memcpy(carried.value, packet.get() + kUnixHeader, sizeof(carried.value));
      carried.count = header.descriptors;
    }
    // recvmsg can claim the group's descriptors or duplicate them for a peek.
    // An ordinary read consumes the group without delivering descriptors.
    const bool peek = (flags & kMsgPeek) != 0;
    if (rights != nullptr) *rights = carried;
    else if (!peek && carried.count != 0) gesher::ClaimRights(carried, nullptr);
    const size_t payload = static_cast<size_t>(n) - header_size;
    size_t copied = 0;
    for (size_t i = 0; i < count && copied < payload; ++i) {
      const size_t part = buffers[i].len < payload - copied ? buffers[i].len : payload - copied;
      if (!CopyToUser(buffers[i].data, packet.get() + header_size + copied, part)) {
        if (!peek && rights != nullptr && carried.count != 0) gesher::ClaimRights(carried, nullptr);
        return errno = EFAULT, -1;
      }
      copied += part;
    }
    if (result_flags != nullptr) *result_flags = copied < payload ? kMsgTrunc : 0;
    if (credentials != nullptr) *credentials = {header.pid, header.uid, header.gid};
    return static_cast<ptrdiff_t>((flags & kMsgTrunc) != 0 ? payload : copied);
  }
}

// The last handle of a datagram pair end closes (UnixPairBeforeClose): its
// unread datagrams are taken off the queue, and the descriptor groups they
// carry released. Nothing else reads the end any more, so the native socket
// is made nonblocking for the drain.
void UnixDatagramBeforeClose(Socket s) {
  std::unique_ptr<char, decltype(&std::free)> packet(
      static_cast<char*>(std::malloc(kReceiveBuffer)), &std::free);
  if (!packet) return;
  const int saved = errno;
  u_long nonblocking = 1;
  ioctlsocket(static_cast<SOCKET>(s), FIONBIO, &nonblocking);
  std::vector<RightsToken> discarded;
  for (int i = 0; i < 4096; ++i) {
    WSABUF buffer = {static_cast<ULONG>(kReceiveBuffer), packet.get()};
    DWORD received = 0, flags = 0;
    if (WSARecv(static_cast<SOCKET>(s), &buffer, 1, &received, &flags, nullptr, nullptr) != 0) {
      // An ICMP port unreachable from an earlier send is reported once.
      if (WSAGetLastError() == WSAECONNRESET || WSAGetLastError() == WSAEMSGSIZE) continue;
      break;
    }
    const size_t n = received;
    UnixDatagramHeader header = {};
    if (n < kUnixRightsHeader) continue;
    memcpy(&header, packet.get(), kUnixHeader);
    if (header.magic != kUnixMagic || header.version != kUnixVersion || header.descriptors == 0 ||
        header.size != kUnixRightsHeader) {
      continue;
    }
    RightsToken carried;
    memcpy(carried.value, packet.get() + kUnixHeader, sizeof(carried.value));
    carried.count = header.descriptors;
    discarded.push_back(carried);
  }
  for (const RightsToken& token : discarded) gesher::ClaimRights(token, nullptr);
  errno = saved;
}

// AF_UNIX SOCK_SEQPACKET pairs (N44): a loopback TCP connection carries the
// records, so they are reliable and ordered, a full peer blocks the sender
// (or EAGAIN), and a closed peer ends the connection. Each record starts with
// this header; a read takes exactly one record. Both ends are Gesher's.
// Everything seqpacket-specific lives in this block (Seqpacket*/Record*
// functions); the shared paths call into it.
struct UnixRecordHeader {
  uint32_t magic;
  uint16_t version;
  uint16_t size;  // this header, and the descriptors' token when present
  int32_t pid;
  uint32_t uid;
  uint32_t gid;
  uint32_t descriptors;  // SCM_RIGHTS: descriptors in the broker group whose token follows
  uint32_t payload;      // payload bytes after the header
  uint32_t kind;         // kRecordData, or kRecordEnd: shutdown(SHUT_WR)'s marker
};
static_assert(sizeof(UnixRecordHeader) == 32, "record header layout");
constexpr uint32_t kRecordMagic = 0x51534747;  // "GGSQ"
constexpr uint16_t kRecordVersion = 1;
constexpr uint32_t kRecordData = 0, kRecordEnd = 1, kRecordReset = 2;  // kRecordReset: a close over unread records
constexpr size_t kRecordHeader = sizeof(UnixRecordHeader);
constexpr size_t kRecordRightsHeader = kRecordHeader + 2 * sizeof(uint64_t);
// The largest record any SO_SNDBUF allows: Linux limits a record to the
// sender's SO_SNDBUF less 32 bytes, and SO_SNDBUF to 2 * wmem_max (425984).
constexpr size_t kSeqpacketMaxPayload = 425984 - 32;
// The native receive buffer (TCP window) holds the largest record, so once a
// record is at the head of the queue its remaining bytes arrive without the
// reader: a read never has to keep part of a record. What a writer can queue
// is bounded by its SO_SNDBUF (Windows' send buffer holds back the rest).
constexpr int kSeqpacketNativeReceive = 512 * 1024;
constexpr int kSeqpacketDefaultSend = 212992;  // Linux's wmem_default
// TryRecvRecord: the head record is queued only in part; its rest is in flight.
constexpr ptrdiff_t kRecordIncomplete = -2;
// Poll: a private revents bit for POLLRDHUP, translated to kPollRdHup.
constexpr SHORT kSeqpacketRdHup = kSeqpacketPollRdHup;

bool ValidRecord(const UnixRecordHeader& header) {
  const size_t size = header.descriptors != 0 ? kRecordRightsHeader : kRecordHeader;
  return header.magic == kRecordMagic && header.version == kRecordVersion &&
         header.size == size && header.payload <= kSeqpacketMaxPayload &&
         (header.kind == kRecordData || ((header.kind == kRecordEnd || header.kind == kRecordReset) && header.payload == 0 &&
                                         header.descriptors == 0));
}

// One nonblocking native receive (or peek) of up to `len` bytes.
int RecordRecv(Socket s, char* data, size_t len, bool peek) {
  WSABUF buffer = {static_cast<ULONG>(len), data};
  DWORD received = 0, flags = peek ? MSG_PEEK : 0;
  if (WSARecv(static_cast<SOCKET>(s), &buffer, 1, &received, &flags, nullptr, nullptr) != 0) {
    return Fail();
  }
  return static_cast<int>(received);
}

// One nonblocking native send: the bytes Windows took, or SOCKET_ERROR with
// WSAGetLastError set (gesher-base's own send(2) is not Winsock's).
int RecordSend(SOCKET s, const char* data, size_t len) {
  WSABUF buffer = {static_cast<ULONG>(len), const_cast<char*>(data)};
  DWORD sent = 0;
  if (WSASend(s, &buffer, 1, &sent, 0, nullptr, nullptr) != 0) return SOCKET_ERROR;
  return static_cast<int>(sent);
}

// What is at the head of the receive queue. Peeks only: callable without the
// receive mutex (poll), where it is a snapshot.
enum class RecordHead { kEmpty, kEof, kReset, kPartial, kRecord, kEnd, kResetMarker, kBroken, kError };
RecordHead PeekHead(Socket s, UnixRecordHeader* header, size_t* total) {
  char head[kRecordRightsHeader];
  const int n = RecordRecv(s, head, sizeof(head), true);
  if (n < 0) {
    if (errno == EAGAIN) return RecordHead::kEmpty;
    if (errno == ECONNRESET || errno == ECONNABORTED || errno == ENETRESET) return RecordHead::kReset;
    return RecordHead::kError;
  }
  if (n == 0) return RecordHead::kEof;  // the peer closed, or shut both directions down
  if (static_cast<size_t>(n) < kRecordHeader) return RecordHead::kPartial;
  memcpy(header, head, kRecordHeader);
  // Only Gesher writes this connection; anything else is a broken stream.
  if (!ValidRecord(*header)) return RecordHead::kBroken;
  if (header->kind == kRecordEnd) return RecordHead::kEnd;
  if (header->kind == kRecordReset) return RecordHead::kResetMarker;
  *total = header->size + static_cast<size_t>(header->payload);
  u_long queued = 0;
  if (ioctlsocket(static_cast<SOCKET>(s), FIONREAD, &queued) != 0) return Fail(), RecordHead::kError;
  return queued >= *total ? RecordHead::kRecord : RecordHead::kPartial;
}

// The peer reset the connection: ECONNRESET for the first read that sees it,
// end of file afterwards (Linux reports the pending error once).
ptrdiff_t SeqpacketReset(SocketDescription& description) {
  int expected = 0;
  description.seqpacket_reset.compare_exchange_strong(expected, 1);
  expected = 1;
  if (description.seqpacket_reset.compare_exchange_strong(expected, 2)) return errno = ECONNRESET, -1;
  return 0;
}

// Takes the peer's end marker off the queue (the receive mutex held), so that
// closing this end later never resets the connection over it.
void ConsumeEndMarker(Socket s, SocketDescription& description) {
  char marker[kRecordHeader];
  if (RecordRecv(s, marker, sizeof(marker), false) == static_cast<int>(sizeof(marker))) {
    description.seqpacket_peer_write_shutdown.store(true);
  }
}

bool SeqpacketPeerGone(Socket s);

// Walks `n` queued bytes record by record: is the peer's reset marker among
// them? The queue may end inside a record (the peer died in the send, or its
// close gave up on a record tail): the walk stops at the first header that
// is not wholly inside the bytes.
bool RecordsHoldReset(const char* data, size_t n) {
  for (size_t at = 0; at <= n && n - at >= kRecordHeader;) {
    UnixRecordHeader header;
    memcpy(&header, data + at, kRecordHeader);
    if (!ValidRecord(header)) return false;
    if (header.kind == kRecordReset) return true;
    at += header.size + static_cast<size_t>(header.payload);
  }
  return false;
}

// Does the queue hold the peer's reset marker (behind records)? Looked for
// only once the peer's end has arrived (`peer_gone`, or asked of Winsock):
// the marker always precedes it, and nothing arrives after it, so the queue
// is walked once; a walk that finds no marker is not repeated.
bool QueueHoldsReset(Socket s, SocketDescription& description, bool peer_gone) {
  if (description.seqpacket_reset_early.load() || description.seqpacket_gone_scanned.load()) return false;
  if (!peer_gone && !SeqpacketPeerGone(s)) return false;
  u_long queued = 0;
  if (ioctlsocket(static_cast<SOCKET>(s), FIONREAD, &queued) != 0) return false;
  if (queued < kRecordHeader) {
    description.seqpacket_gone_scanned.store(true);
    return false;
  }
  std::unique_ptr<char, decltype(&std::free)> data(static_cast<char*>(std::malloc(queued)), &std::free);
  if (!data) return false;
  const int n = RecordRecv(s, data.get(), queued, true);
  if (n <= 0) return false;
  const bool found = RecordsHoldReset(data.get(), static_cast<size_t>(n));
  if (!found) description.seqpacket_gone_scanned.store(true);
  return found;
}

// One attempt to read a whole record (the receive and error mutexes held):
// its size; -1 with errno (EAGAIN when no record is queued); or
// kRecordIncomplete. Descriptors a reader without control data discards are
// returned in `discard`, for the caller to release outside the locks.
ptrdiff_t TryRecvRecord(Socket s, Buffer* buffers, size_t count, int flags,
                        SocketDescription& description, int* result_flags,
                        UnixCredentials* credentials, RightsToken* rights, RightsToken* discard) {
  if (description.seqpacket_reset.load() != 0) return SeqpacketReset(description);
  // After the peer's shutdown(SHUT_WR) nothing follows its marker.
  if (description.seqpacket_peer_write_shutdown.load()) return 0;
  const bool peek = (flags & kMsgPeek) != 0;
  UnixRecordHeader header{};
  size_t total = 0;
  switch (PeekHead(s, &header, &total)) {
    case RecordHead::kEmpty: return errno = EAGAIN, -1;
    case RecordHead::kEof: return 0;
    case RecordHead::kReset:
    case RecordHead::kBroken: return SeqpacketReset(description);
    case RecordHead::kError: return -1;
    case RecordHead::kPartial:
      // The peer is gone with a record half sent (its process died in the
      // send): nothing will complete it.
      if (SeqpacketPeerGone(s)) return SeqpacketReset(description);
      return kRecordIncomplete;
    case RecordHead::kEnd:
      // The peer shut down its writing side, then closed over unread
      // records: the reset marker follows its end marker.
      if (QueueHoldsReset(s, description, false)) {
        description.seqpacket_reset_early.store(true);
        return errno = ECONNRESET, -1;
      }
      if (!peek) ConsumeEndMarker(s, description);
      return 0;
    case RecordHead::kResetMarker: {
      // The peer closed over records it never read (SeqpacketBeforeCloseImpl):
      // ECONNRESET once, after the records it had sent, then end of file.
      char marker[kRecordHeader];
      RecordRecv(s, marker, sizeof(marker), false);
      if (description.seqpacket_reset_early.load()) {
        description.seqpacket_reset.store(2);  // already reported: end of file
        return 0;
      }
      return SeqpacketReset(description);
    }
    case RecordHead::kRecord: break;
  }
  // The peer closed over unread records: ECONNRESET first, as Linux reports
  // the pending error before the records still queued, which follow.
  if (QueueHoldsReset(s, description, false)) {
    description.seqpacket_reset_early.store(true);
    return errno = ECONNRESET, -1;
  }
  std::unique_ptr<char, decltype(&std::free)> record(static_cast<char*>(std::malloc(total)), &std::free);
  if (!record) return errno = ENOMEM, -1;
  if (peek) {
    const int got = RecordRecv(s, record.get(), total, true);
    if (got < 0) return -1;
    if (static_cast<size_t>(got) < total) return kRecordIncomplete;
  } else {
    // The whole record is queued and this thread holds the receive mutex.
    for (size_t at = 0, tries = 0; at < total; ++tries) {
      const int got = RecordRecv(s, record.get() + at, total - at, false);
      if (got > 0) { at += static_cast<size_t>(got); continue; }
      // Another process holding this end took bytes of the record.
      if (got == 0 || errno != EAGAIN || tries > 1000) return SeqpacketReset(description);
      Sleep(0);
    }
  }
  RightsToken carried;
  if (header.descriptors != 0) {
    memcpy(carried.value, record.get() + kRecordHeader, sizeof(carried.value));
    carried.count = header.descriptors;
  }
  // The descriptors leave the broker with their record: to the caller, or
  // discarded for a reader without control data, as Linux discards them. A
  // peek leaves the record, and them, in place: recvmsg delivers duplicates
  // (PeekRights), as Linux's scm_fp_dup does for MSG_PEEK.
  if (rights != nullptr) *rights = carried;
  else if (!peek) *discard = carried;
  const size_t payload = header.payload;
  size_t copied = 0;
  for (size_t i = 0; i < count && copied < payload; ++i) {
    const size_t part = buffers[i].len < payload - copied ? buffers[i].len : payload - copied;
    if (!CopyToUser(buffers[i].data, record.get() + header.size + copied, part)) {
      if (rights != nullptr) {
        if (!peek) *discard = carried;
        *rights = {};
      }
      return errno = EFAULT, -1;
    }
    copied += part;
  }
  if (result_flags != nullptr) *result_flags = copied < payload ? kMsgTrunc : 0;
  if (credentials != nullptr) *credentials = {header.pid, header.uid, header.gid};
  return static_cast<ptrdiff_t>((flags & kMsgTrunc) != 0 ? payload : copied);
}

void ReleaseSeqpacketCaller(void* raw) {
  static_cast<std::shared_ptr<SocketDescription>*>(raw)->reset();
}

// Waits for readiness of a blocking seqpacket operation: 0 to retry, -1 with
// errno (EAGAIN at the SO_RCVTIMEO/SO_SNDTIMEO deadline). No lock is held.
int AwaitSeqpacket(Socket s, int event, ULONGLONG deadline,
                   const std::shared_ptr<SocketDescription>& description, int wait = 50) {
  if (deadline != ~ULONGLONG{0}) {
    const int remaining = MillisUntil(deadline);
    if (remaining == 0) return errno = EAGAIN, -1;
    if (remaining < wait) wait = remaining;
  }
  if (event == 0) {
    Sleep(static_cast<DWORD>(wait));
    return 0;
  }
  PollEntry entry{s, event, 0, description};
  return Poll(&entry, 1, wait) < 0 ? -1 : 0;
}

ptrdiff_t RecvUnixSeqpacket(Socket s, Buffer* buffers, size_t count, int flags,
                            std::shared_ptr<SocketDescription>& description, bool dont_wait,
                            int* result_flags, UnixCredentials* credentials, RightsToken* rights) {
  if (rights != nullptr) *rights = {};
  if ((flags & kMsgOob) != 0) return errno = EOPNOTSUPP, -1;  // as Linux's unix_seqpacket_recvmsg
  if (count > kMaxBuffers) return errno = EMSGSIZE, -1;
  const bool nonblocking = dont_wait || description->nonblocking.load();
  int timeout = 0;
  if (!nonblocking && GetOption(s, Option::kRcvTimeo, &timeout) < 0) return -1;
  const ULONGLONG deadline = timeout > 0 ? DeadlineAfter(timeout) : ~ULONGLONG{0};
  ptrdiff_t result = -1;
  int saved = 0;
  pthread_cleanup_push(ReleaseSeqpacketCaller, &description);
  for (;;) {
    pthread_testcancel();
    RightsToken discard;
    {
      std::lock_guard<std::mutex> lock(description->seqpacket_recv_mutex);
      std::lock_guard<std::mutex> state(description->error_mutex);
      if (description->native_closed || description->native_closing) {
        result = -1; saved = EBADF;
      } else {
        result = TryRecvRecord(s, buffers, count, flags, *description, result_flags, credentials, rights,
                               &discard);
        saved = errno;
      }
    }
    // An IPC round trip to the broker: never under the description's locks.
    if (discard.count != 0) gesher::ClaimRights(discard, nullptr);
    if (result >= 0) break;
    if (result == kRecordIncomplete) {
      // The rest of the head record is in flight: poll reports the socket
      // readable only once it is whole, so a nonblocking reader gets EAGAIN.
      result = -1;
      saved = EAGAIN;
      if (nonblocking) break;
      if (AwaitSeqpacket(s, 0, deadline, description, 1) < 0) { saved = errno; break; }
      continue;
    }
    if (saved != EAGAIN) break;
    // After shutdown(SHUT_RD) an empty queue reads as end of file.
    if (description->seqpacket_read_shutdown.load()) { result = 0; break; }
    if (nonblocking) break;
    if (AwaitSeqpacket(s, kPollIn, deadline, description) < 0) { saved = errno; break; }
  }
  pthread_cleanup_pop(0);
  errno = saved;
  return result;
}

// Has the peer ended the connection (closed, or shut down both directions)?
// Winsock reports its FIN as POLLHUP even while records remain to be read.
bool SeqpacketPeerGone(Socket s) {
  WSAPOLLFD fd = {static_cast<SOCKET>(s), POLLWRNORM, 0};
  return WSAPoll(&fd, 1, 0) > 0 && (fd.revents & (POLLHUP | POLLERR)) != 0;
}

void DropTail(SocketDescription& description) {
  description.seqpacket_tail.clear();
  description.seqpacket_tail_at = 0;
  description.seqpacket_tail_pending.store(false);
}

// Queues `length` more bytes after a pending tail (the send mutex held).
void AppendTail(SocketDescription& description, const void* data, size_t length) {
  const size_t at = description.seqpacket_tail.size();
  description.seqpacket_tail.resize(at + length);
  memcpy(description.seqpacket_tail.data() + at, data, length);
  description.seqpacket_tail_pending.store(true);
}

// Sends what Windows did not take of the last record (the send mutex held):
// 0 once nothing is pending, EAGAIN while some still is, EPIPE.
int FlushTail(SOCKET s, SocketDescription& description) {
  while (description.seqpacket_tail_at < description.seqpacket_tail.size()) {
    const size_t at = description.seqpacket_tail_at;
    const int sent = RecordSend(s, description.seqpacket_tail.data() + at, description.seqpacket_tail.size() - at);
    if (sent == SOCKET_ERROR) {
      if (WSAGetLastError() == WSAEWOULDBLOCK) return EAGAIN;
      DropTail(description);
      return EPIPE;
    }
    description.seqpacket_tail_at += static_cast<size_t>(sent);
  }
  DropTail(description);
  return 0;
}

// Sends one whole record (the send and error mutexes held): its bytes, or -1
// with errno (EAGAIN when the connection holds no more for now). Never waits.
ptrdiff_t TrySendRecord(Socket s, const char* record, size_t total, SocketDescription& description) {
  if (description.seqpacket_write_shutdown.load()) return errno = EPIPE, -1;
  if (description.seqpacket_reset.load() != 0 || SeqpacketPeerGone(s)) {
    DropTail(description);
    return errno = EPIPE, -1;
  }
  // A committed record's tail goes first; until it is out the pair is full.
  if (const int error = FlushTail(static_cast<SOCKET>(s), description)) return errno = error, -1;
  // Windows takes a nonblocking send whole or not at all while its send
  // buffer is below SO_SNDBUF (a send may exceed it), so records stay whole.
  const int sent = RecordSend(static_cast<SOCKET>(s), record, total);
  if (sent == SOCKET_ERROR) {
    Fail();
    if (errno == ECONNRESET || errno == ECONNABORTED || errno == ENETRESET || errno == ENOTCONN) {
      errno = EPIPE;
    }
    return -1;
  }
  // Should Windows take part of it, the record is committed: its tail is kept
  // and sent before anything else (FlushTail), and poll reports the end not
  // writable until then. No lock is held while it waits.
  if (static_cast<size_t>(sent) < total) {
    description.seqpacket_tail.assign(record + sent, record + total);
    description.seqpacket_tail_at = 0;
    description.seqpacket_tail_pending.store(true);
  }
  return static_cast<ptrdiff_t>(total);
}

ptrdiff_t SendRecord(Socket s, const char* record, size_t total,
                     std::shared_ptr<SocketDescription>& description, bool dont_wait) {
  const bool nonblocking = dont_wait || description->nonblocking.load();
  int timeout = 0;
  if (!nonblocking && GetOption(s, Option::kSndTimeo, &timeout) < 0) return -1;
  const ULONGLONG deadline = timeout > 0 ? DeadlineAfter(timeout) : ~ULONGLONG{0};
  ptrdiff_t result = -1;
  int saved = 0;
  pthread_cleanup_push(ReleaseSeqpacketCaller, &description);
  for (;;) {
    pthread_testcancel();
    {
      std::lock_guard<std::mutex> lock(description->seqpacket_send_mutex);
      std::lock_guard<std::mutex> state(description->error_mutex);
      if (description->native_closed || description->native_closing) {
        result = -1; saved = EBADF;
      } else {
        result = TrySendRecord(s, record, total, *description);
        saved = errno;
      }
    }
    if (result >= 0 || saved != EAGAIN || nonblocking) break;
    if (AwaitSeqpacket(s, kPollOut, deadline, description) < 0) { saved = errno; break; }
  }
  pthread_cleanup_pop(0);
  errno = saved;
  return result;
}

// The largest payload this end may send now: Linux's SO_SNDBUF - 32.
size_t SeqpacketPayloadLimit(Socket s) {
  int send_buffer = kSeqpacketDefaultSend, length = sizeof(send_buffer);
  if (Api().getsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&send_buffer),
                       &length) != 0 || send_buffer <= 32) {
    return 0;
  }
  const size_t limit = static_cast<size_t>(send_buffer) - 32;
  return limit < kSeqpacketMaxPayload ? limit : kSeqpacketMaxPayload;
}

ptrdiff_t SendUnixSeqpacket(Socket s, const Buffer* buffers, size_t count, int flags,
                            std::shared_ptr<SocketDescription>& description, bool dont_wait,
                            const RightsToken* rights) {
  // As Linux's unix_seqpacket_sendmsg: no out-of-band data; a destination
  // address on the connected pair is ignored (SendOwned does not pass it).
  if ((flags & kMsgOob) != 0) return errno = EOPNOTSUPP, -1;
  const bool with_rights = rights != nullptr && rights->count != 0;
  const size_t header_size = with_rights ? kRecordRightsHeader : kRecordHeader;
  const size_t limit = SeqpacketPayloadLimit(s);
  size_t total = 0;
  for (size_t i = 0; i < count; ++i) {
    if (buffers[i].len > limit - total) return errno = EMSGSIZE, -1;
    total += buffers[i].len;
  }
  std::unique_ptr<char, decltype(&std::free)> record(
      static_cast<char*>(std::malloc(header_size + total)), &std::free);
  if (!record) return errno = ENOMEM, -1;
  const UnixCredentials self = LocalCredentials();
  UnixRecordHeader header = {kRecordMagic, kRecordVersion, static_cast<uint16_t>(header_size),
                             self.pid, self.uid, self.gid, with_rights ? rights->count : 0,
                             static_cast<uint32_t>(total), kRecordData};
  memcpy(record.get(), &header, kRecordHeader);
  if (with_rights) memcpy(record.get() + kRecordHeader, rights->value, sizeof(rights->value));
  size_t at = header_size;
  for (size_t i = 0; i < count; ++i) {
    if (!CopyFromUser(record.get() + at, buffers[i].data, buffers[i].len)) return errno = EFAULT, -1;
    at += buffers[i].len;
  }
  const ptrdiff_t sent = SendRecord(s, record.get(), at, description, dont_wait);
  return sent < 0 ? sent : static_cast<ptrdiff_t>(total);
}

// Poll's view of a seqpacket end (the description's error mutex held, no
// other lock). Readable means a whole record, the peer's end marker, end of
// file or a pending error; writable is false while a record's tail waits;
// POLLRDHUP after the peer's SHUT_WR or close and after this end's SHUT_RD;
// POLLERR only until the reset has been reported.
SHORT SeqpacketPollAdjustImpl(Socket s, SocketDescription& description, SHORT r, int events, bool* suppressed) {
  if (description.seqpacket_tail_pending.load()) {
    std::unique_lock<std::mutex> send(description.seqpacket_send_mutex, std::try_to_lock);
    if (send.owns_lock()) FlushTail(static_cast<SOCKET>(s), description);
    if (description.seqpacket_tail_pending.load()) r = static_cast<SHORT>(r & ~POLLWRNORM);
  }
  bool rdhup = description.seqpacket_read_shutdown.load() || description.seqpacket_peer_write_shutdown.load();
  if (description.seqpacket_reset.load() == 2) {
    r = static_cast<SHORT>((r & ~POLLERR) | POLLHUP | POLLRDNORM);
    rdhup = true;
  } else if (rdhup) {
    r = static_cast<SHORT>(r | POLLRDNORM);
  } else {
    UnixRecordHeader header{};
    size_t total = 0;
    switch (PeekHead(s, &header, &total)) {
      case RecordHead::kRecord: r = static_cast<SHORT>(r | POLLRDNORM); break;
      case RecordHead::kEnd:
      case RecordHead::kEof: r = static_cast<SHORT>(r | POLLRDNORM); rdhup = true; break;
      case RecordHead::kResetMarker:
        // Reported early (ECONNRESET before the records): now only the end.
        if (description.seqpacket_reset_early.load()) {
          r = static_cast<SHORT>((r & ~POLLERR) | POLLHUP | POLLRDNORM);
          rdhup = true;
          break;
        }
        [[fallthrough]];
      case RecordHead::kReset:
      case RecordHead::kBroken: r = static_cast<SHORT>(r | POLLERR | POLLHUP | POLLRDNORM); rdhup = true; break;
      case RecordHead::kEmpty:
      case RecordHead::kPartial:
        if (r & POLLRDNORM) *suppressed = true;  // re-sampled until the record is whole
        r = static_cast<SHORT>(r & ~POLLRDNORM);
        break;
      case RecordHead::kError: break;
    }
    // A reset marker behind queued records: the error is pending until read.
    // Winsock reports the peer's end (its FIN) as POLLHUP in this sample.
    if (!(r & POLLERR) && (r & POLLHUP) && QueueHoldsReset(s, description, true)) {
      r = static_cast<SHORT>(r | POLLERR | POLLHUP | POLLRDNORM);
      rdhup = true;
    }
  }
  if (rdhup) r = static_cast<SHORT>(r | kSeqpacketRdHup);
  // Readable data nobody asked for must not make the native wait spin.
  if ((r & POLLRDNORM) && !(events & kPollIn)) *suppressed = true;
  return r;
}

// Before the last close of an end (no lock held): the peer's end marker is
// taken off the queue, so that unread markers alone never make Windows reset
// the connection, and a pending record tail gets a bounded chance to go out.
// Is this process's handle the endpoint's only one (no duplicate in another
// process)? Unknown counts as "no": nothing is taken off the queue then.
// HandleCount is the endpoint's number of handles (0 if unknown).
ULONG HandleCount(Socket s) {
  struct BasicInformation {
    ULONG attributes;
    ACCESS_MASK granted_access;
    ULONG handle_count, pointer_count;
    ULONG reserved[10];
  } information{};
  using Query = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
  static const auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject")));
  ULONG length = 0;
  return query != nullptr &&
                 query(reinterpret_cast<HANDLE>(s), 0 /* ObjectBasicInformation */, &information,
                       sizeof(information), &length) >= 0
             ? information.handle_count
             : 0;
}

bool SeqpacketLastHolder(Socket s) { return HandleCount(s) == 1; }

// Queues a header-only record (the send mutex held): after a pending tail,
// else at once, raising SO_SNDBUF for this one send when the buffer is full
// (Windows takes a send whole while its buffer is below SO_SNDBUF).
bool SendMarkerRecord(SOCKET native, SocketDescription& description, const UnixRecordHeader& marker) {
  if (FlushTail(native, description) == EAGAIN) {
    AppendTail(description, &marker, sizeof(marker));
    return true;
  }
  int sent = RecordSend(native, reinterpret_cast<const char*>(&marker), sizeof(marker));
  if (sent == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
    int previous = 0, length = sizeof(previous);
    if (Api().getsockopt(native, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&previous), &length) == 0) {
      const int raised = previous < 0x3fffffff ? previous + (1 << 21) : previous;
      Api().setsockopt(native, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&raised), sizeof(raised));
      sent = RecordSend(native, reinterpret_cast<const char*>(&marker), sizeof(marker));
      Api().setsockopt(native, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&previous), sizeof(previous));
    }
  }
  return sent == static_cast<int>(sizeof(marker));
}

// Takes every complete record (and marker) off the queue (the receive mutex
// held), keeping the descriptor groups to release; true if any record was
// taken.
bool DrainUnread(Socket s, SocketDescription& description, std::vector<RightsToken>* discarded) {
  bool unread = false;
  UnixRecordHeader header{};
  size_t total = 0;
  for (;;) {
    const RecordHead head = PeekHead(s, &header, &total);
    if (head == RecordHead::kEnd || head == RecordHead::kResetMarker) {
      ConsumeEndMarker(s, description);
      continue;
    }
    if (head != RecordHead::kRecord) break;
    std::unique_ptr<char, decltype(&std::free)> record(static_cast<char*>(std::malloc(total)), &std::free);
    if (!record || RecordRecv(s, record.get(), total, false) != static_cast<int>(total)) break;
    unread = true;
    if (header.descriptors != 0) {
      RightsToken carried;
      memcpy(carried.value, record.get() + kRecordHeader, sizeof(carried.value));
      carried.count = header.descriptors;
      discarded->push_back(carried);
    }
  }
  return unread;
}

void SeqpacketBeforeCloseImpl(Socket s, SocketDescription& description) {
  {
    std::lock_guard<std::mutex> lock(description.seqpacket_send_mutex);
    const ULONGLONG deadline = GetTickCount64() + 200;
    while (description.seqpacket_tail_pending.load() &&
           FlushTail(static_cast<SOCKET>(s), description) == EAGAIN && GetTickCount64() < deadline) {
      WSAPOLLFD fd = {static_cast<SOCKET>(s), POLLWRNORM, 0};
      WSAPoll(&fd, 1, 10);
    }
  }
  std::vector<RightsToken> discarded;
  {
    std::lock_guard<std::mutex> lock(description.seqpacket_recv_mutex);
    UnixRecordHeader header{};
    size_t total = 0;
    // Only the last holder of the endpoint may take what is queued: another
    // process holding a duplicate (SCM_RIGHTS, Binder) reads on after us.
    if (!SeqpacketLastHolder(s)) {
      while (PeekHead(s, &header, &total) == RecordHead::kEnd) ConsumeEndMarker(s, description);
      return;
    }
    // Records left unread: Windows would answer the close with a reset that
    // also discards what the peer had not read yet. Take them off the queue
    // so the close is an orderly end, and tell the peer in band: it reports
    // ECONNRESET first, then reads its queued records, then 0.
    const bool unread = DrainUnread(s, description, &discarded);
    if (unread && !SeqpacketPeerGone(s)) {
      std::lock_guard<std::mutex> send(description.seqpacket_send_mutex);
      const UnixCredentials self = LocalCredentials();
      const UnixRecordHeader marker = {kRecordMagic, kRecordVersion, static_cast<uint16_t>(kRecordHeader),
                                       self.pid, self.uid, self.gid, 0, 0, kRecordReset};
      // The marker cannot go out after this end's own shutdown(SHUT_RDWR)
      // (its sending side is already ended): the close stays orderly, and the
      // peer reads its records, then 0, without ECONNRESET (ADR 0088). Should
      // the marker's tail not leave within the bound, the cut record and the
      // end that follows it read as ECONNRESET at the peer (RecordHead::kPartial).
      // An abortive close is never used: it would discard every record still
      // queued for the peer, and the descriptors they carry.
      if (SendMarkerRecord(static_cast<SOCKET>(s), description, marker)) {
        const ULONGLONG deadline = GetTickCount64() + 200;
        while (description.seqpacket_tail_pending.load() &&
               FlushTail(static_cast<SOCKET>(s), description) == EAGAIN && GetTickCount64() < deadline) {
          WSAPOLLFD fd = {static_cast<SOCKET>(s), POLLWRNORM, 0};
          WSAPoll(&fd, 1, 10);
        }
      }
    }
    if (unread) {
      // End the sending side now, then take what arrived meanwhile: the peer
      // learns of the close at once, so little can still arrive between this
      // last drain and closesocket (which would turn the close into a reset).
      // Whether or not the marker went out, closesocket would end it in order
      // anyway; ending it here only comes earlier.
      Api().shutdown(static_cast<SOCKET>(s), SD_SEND);
      DrainUnread(s, description, &discarded);
    }
  }
  // Releasing descriptors is a round trip to the broker: not under the mutex.
  for (const RightsToken& token : discarded) gesher::ClaimRights(token, nullptr);
}

// SCM_RIGHTS on an AF_UNIX stream pair (ADR 0088): after `bytes` were read at
// this end, the descriptor groups whose first byte was among them, into
// `rights` or discarded. Every read, from any process holding the end, keeps
// its position, so that a group is never delivered with bytes sent before it.
void StreamReceived(Socket s, SocketDescription& description, size_t bytes,
                    std::vector<int>* rights, bool close_on_exec) {
  const int saved = errno;
  uint32_t local, peer;
  if (StreamSlots(s, description, &local, &peer)) {
    const uint64_t end = gesher::AdvanceStream(local, false, bytes);
    if (gesher::RightsDue(local, end)) {
      gesher::TakeRights(StreamQueue(local, peer), end, s, rights, close_on_exec);
    }
  }
  errno = saved;
}

// The first `limit` bytes of `buffers` (into `out`).
void FirstBytes(const Buffer* buffers, size_t count, size_t limit, std::vector<Buffer>* out) {
  out->clear();
  for (size_t i = 0; i < count && limit != 0; ++i) {
    const size_t part = buffers[i].len < limit ? buffers[i].len : limit;
    if (part != 0) out->push_back({buffers[i].data, part});
    limit -= part;
  }
}

// A read on an AF_UNIX stream pair or named stream connection (ADR 0088,
// N43). Linux keeps the bytes of
// a sendmsg that carried descriptors as one chunk of the stream, and a read
// ends after such a chunk (unix_stream_read_generic): it never returns bytes
// sent after it, nor a second chunk's descriptors. Only bytes already queued
// are read at a time: their groups were deposited before they were written,
// so the broker's doorbell already shows any that begins among them, and the
// read is cut at that chunk's end (kRightsBound). MSG_WAITALL goes on reading
// until a chunk with descriptors ends the read.
ptrdiff_t RecvUnixStream(Socket s, Buffer* buffers, size_t count, int flags, Address* from,
                         std::shared_ptr<SocketDescription>& description, bool dont_wait,
                         int* result_flags, std::vector<int>* stream_rights) {
  const bool peek = (flags & kMsgPeek) != 0;
  const bool close_on_exec = (flags & kMsgCmsgCloexec) != 0;
  size_t total = 0;
  for (size_t i = 0; i < count; ++i) total += buffers[i].len;
  uint32_t local = 0, peer = 0;
  const bool broker = total != 0 && gesher::UnixRightsAvailable();
  const bool positioned = broker && StreamSlots(s, *description, &local, &peer);
  if (total != 0 && description->unix_named_stream.load() && !positioned) {
    // A later registration starts at position zero. Consuming bytes before
    // it succeeds would attach subsequently queued descriptors to the wrong
    // bytes, so a named end must retry without consuming any payload.
    if (!broker) errno = EOPNOTSUPP;
    return -1;
  }
  if (total == 0 || !positioned) {
    const ptrdiff_t n = RecvOwnedRaw(s, buffers, count, flags, from, description, dont_wait, result_flags);
    if (n > 0 && !peek) StreamReceived(s, *description, static_cast<size_t>(n), stream_rights, close_on_exec);
    return n;
  }
  const uint64_t queue = StreamQueue(local, peer);
  const bool wait_all = (flags & kMsgWaitAll) != 0 && !peek;
  std::vector<Buffer> rest(buffers, buffers + count), part;
  size_t got = 0;
  for (;;) {
    int available = 0;
    if (Available(s, &available) < 0) available = 0;
    if (available <= 0) {
      // Nothing queued: wait for a byte, the end or an error as this read would.
      char byte;
      Buffer one = {&byte, 1};
      const ptrdiff_t n = RecvOwnedRaw(s, &one, 1, (flags | kMsgPeek) & ~kMsgWaitAll, nullptr,
                                       description, dont_wait, nullptr);
      if (n <= 0) return got != 0 ? static_cast<ptrdiff_t>(got) : n;
      if (Available(s, &available) < 0 || available <= 0) available = 1;
    }
    size_t limit = total - got < static_cast<size_t>(available) ? total - got : static_cast<size_t>(available);
    bool chunk = false;
    const uint64_t received = gesher::StreamPosition(local, false);
    if (gesher::RightsDue(local, received + limit)) {
      uint64_t first = 0, end = 0;
      if (gesher::BoundRights(queue, s, &first, &end) && first < received + limit && end > received) {
        if (end - received < limit) limit = static_cast<size_t>(end - received);
        chunk = true;  // these bytes carry descriptors: the read ends with them
      }
    }
    FirstBytes(rest.data(), rest.size(), limit, &part);
    const ptrdiff_t n = RecvOwnedRaw(s, part.data(), part.size(), flags & ~kMsgWaitAll, from,
                                     description, dont_wait, result_flags);
    if (n <= 0) return got != 0 ? static_cast<ptrdiff_t>(got) : n;
    if (!peek) StreamReceived(s, *description, static_cast<size_t>(n), stream_rights, close_on_exec);
    got += static_cast<size_t>(n);
    if (!wait_all || got == total || chunk) break;
    // Past the bytes read: the rest of the caller's buffers.
    size_t skip = static_cast<size_t>(n);
    std::vector<Buffer> next;
    for (const Buffer& b : rest) {
      if (skip >= b.len) { skip -= b.len; continue; }
      next.push_back({static_cast<char*>(b.data) + skip, b.len - skip});
      skip = 0;
    }
    rest.swap(next);
  }
  return static_cast<ptrdiff_t>(got);
}

}  // namespace

bool StreamSlots(Socket s, SocketDescription& description, uint32_t* local, uint32_t* peer) {
  if (description.shared) return SharedStreamSlots(s, description, local, peer);
  if (description.unix_named_stream.load()) {
    // The broker's slots for the connection's ends (kRightsNamed), asked
    // once per description; a definitive refusal is kept too (all ones),
    // while transport errors and temporary slot exhaustion remain retryable.
    uint64_t slots = description.named_slots.load();
    if (slots == 0) {
      // A nonblocking named connect is marked before it finishes. A read or
      // sendmsg while it is still pending must not turn the broker's
      // temporary lack of a peer name into a permanent refusal.
      Address connected_peer;
      if (GetPeerName(s, &connected_peer) < 0) return false;
      uint32_t mine = 0, other = 0;
      if (gesher::NamedStreamSlots(s, &mine, &other)) {
        slots = static_cast<uint64_t>(mine) << 32 | other;
      } else {
        const int saved = errno;
        if (saved != EIO && saved != ENOBUFS) {
          uint64_t expected = 0;
          description.named_slots.compare_exchange_strong(expected, UINT64_MAX);
        }
        return errno = saved, false;
      }
      uint64_t expected = 0;
      // A completed registration wins over a concurrent refusal. Preserve
      // an already published valid pair, however: every holder of this
      // description must continue counting bytes in the same slots.
      while (!description.named_slots.compare_exchange_strong(expected, slots)) {
        if (expected != 0 && expected != UINT64_MAX) {
          slots = expected;
          break;
        }
      }
    }
    if (slots == UINT64_MAX) return errno = EOPNOTSUPP, false;
    *local = static_cast<uint32_t>(slots >> 32);
    *peer = static_cast<uint32_t>(slots);
    return true;
  }
  uint32_t ports = description.stream_ports.load();
  if (ports == 0) {
    Address self, other;
    if (GetSockName(s, &self) < 0 || GetPeerName(s, &other) < 0) return false;
    if (self.family != Family::kInet || other.family != Family::kInet || self.data_len < 2 ||
        other.data_len < 2) {
      return errno = EOPNOTSUPP, false;
    }
    // The port of sockaddr_in, in network order, follows the family field.
    ports = static_cast<uint32_t>((self.data[0] << 8) | self.data[1]) << 16 |
            static_cast<uint32_t>((other.data[0] << 8) | other.data[1]);
    description.stream_ports.store(ports);
  }
  *local = ports >> 16;
  *peer = ports & 0xffffu;
  return true;
}

#include "winsock_datagram.inc"

namespace {
struct RelayIoReferences {
  std::shared_ptr<loopback_relay::Client>* relay;
  std::vector<std::byte>* bytes;
  std::shared_ptr<SocketDescription>* description;
};
void ReleaseRelayIo(void* raw) {
  auto& references = *static_cast<RelayIoReferences*>(raw);
  references.relay->reset();
  std::vector<std::byte>().swap(*references.bytes);
  references.description->reset();
}
ptrdiff_t RelayIo(Socket socket, Buffer* buffers, size_t count, int flags, bool writing,
                  std::shared_ptr<SocketDescription>& description, bool dont_wait) {
  if (count > kMaxBuffers) return errno = EMSGSIZE, -1;
  if (flags & ~(writing ? 0 : (kMsgPeek | kMsgWaitAll))) return errno = EOPNOTSUPP, -1;
  size_t requested = 0;
  for (size_t i = 0; i < count; ++i) {
    if (buffers[i].len > SIZE_MAX - requested) return errno = EINVAL, -1;
    requested += buffers[i].len;
  }
  auto relay = Relay(description);
  if (!relay) return errno = ENOTCONN, -1;
  if (requested == 0) {
    size_t transferred = 0;
    const int error = writing ? relay->Send({}, &transferred) : relay->Recv({}, &transferred);
    return error ? (errno = ErrnoFromWsa(error), -1) : 0;
  }
  std::vector<std::byte> bytes(std::min<size_t>(requested, 64 * 1024));
  if (writing) {
    size_t offset = 0;
    for (size_t i = 0; i < count && offset < bytes.size(); ++i) {
      const size_t copied = std::min(buffers[i].len, bytes.size() - offset);
      if (!CopyFromUser(bytes.data() + offset, buffers[i].data, copied)) return errno = EFAULT, -1;
      offset += copied;
    }
  }
  int timeout = 0;
  GetOption(socket, writing ? Option::kSndTimeo : Option::kRcvTimeo, &timeout);
  const ULONGLONG deadline = timeout > 0 ? GetTickCount64() + timeout : ~ULONGLONG{0};
  size_t completed = 0;
  ptrdiff_t result = -1;
  int error = EAGAIN;
  RelayIoReferences references{&relay, &bytes, &description};
  pthread_cleanup_push(ReleaseRelayIo, &references);
  for (;;) {
    const auto state = relay->State();
    size_t transferred = 0;
    const bool peek = (flags & kMsgPeek) != 0;
    const int status = writing
        ? relay->Send(bytes, &transferred)
        : relay->Recv(std::span(bytes).first(std::min(bytes.size(), requested - completed)), &transferred, peek);
    if (status == 0) {
      if (!writing && transferred) {
        size_t skip = completed, offset = 0;
        for (size_t i = 0; i < count && offset < transferred; ++i) {
          if (skip >= buffers[i].len) { skip -= buffers[i].len; continue; }
          const size_t copied = std::min(buffers[i].len - skip, transferred - offset);
          if (!CopyToUser(static_cast<std::byte*>(buffers[i].data) + skip, bytes.data() + offset, copied)) {
            error = EFAULT; break;
          }
          offset += copied; skip = 0;
        }
        if (offset != transferred) { result = completed ? static_cast<ptrdiff_t>(completed) : -1; break; }
      }
      completed += transferred;
      if (writing || !transferred || peek || !(flags & kMsgWaitAll) || completed == requested ||
          dont_wait || description->nonblocking.load()) {
        result = static_cast<ptrdiff_t>(completed); break;
      }
      continue;
    }
    if (status != WSAEWOULDBLOCK) {
      error = ErrnoFromWsa(status);
      result = completed ? static_cast<ptrdiff_t>(completed) : -1;
      break;
    }
    if (dont_wait || description->nonblocking.load() || GetTickCount64() >= deadline) {
      result = completed ? static_cast<ptrdiff_t>(completed) : -1; break;
    }
    pthread_testcancel();
    relay->WaitForChange(state.revision, 10);
  }
  pthread_cleanup_pop(0);
  if (result < 0) errno = error;
  return result;
}
}  // namespace

static ptrdiff_t SendOwnedBody(Socket s, const Buffer* buffers, size_t count, int flags, const Address* to,
                               std::shared_ptr<SocketDescription>& description, bool dont_wait,
                               const RightsToken* rights) {
  if (description && description->netlink) {
    if (rights != nullptr && rights->count != 0) return errno = EOPNOTSUPP, -1;
    return gesher::NetlinkSend(*description->netlink, buffers, count, 0, nullptr, 0);
  }
  if (Datagram(description)) {
    return DatagramIoOwned(s, const_cast<Buffer*>(buffers), count, flags, true, to,
        nullptr, description, dont_wait, nullptr, nullptr, nullptr, rights);
  }
  if (HasLoopbackRelay(description)) {
    if (to || (rights && rights->count)) return errno = EOPNOTSUPP, -1;
    return RelayIo(s, const_cast<Buffer*>(buffers), count, flags, true, description, dont_wait);
  }
  if (description->unix_seqpacket_pair.load()) {
    // A destination address on the connected pair is ignored, as on Linux.
    return SendUnixSeqpacket(s, buffers, count, flags, description, dont_wait, rights);
  }
  if (description->unix_datagram_pair.load()) {
    return SendUnixDatagram(s, buffers, count, flags, to, description, dont_wait, rights);
  }
  const bool named = description->unix_named_stream.load();
  uint32_t local = 0, peer = 0;
  if (named) {
    bool has_bytes = false;
    for (size_t i = 0; i < count; ++i) has_bytes = has_bytes || buffers[i].len != 0;
    if (has_bytes) {
      // Register before writing: bytes accepted without a position cannot be
      // reconciled with the peer's stream position on a later successful retry.
      if (!gesher::UnixRightsAvailable()) return errno = EOPNOTSUPP, -1;
      if (!StreamSlots(s, *description, &local, &peer)) return -1;
    }
  }
  const ptrdiff_t sent = SendOwnedRaw(s, buffers, count, flags, to, description, dont_wait);
  if (sent > 0 && (description->unix_stream_pair.load() || named)) {
    const int saved = errno;
    if (named || StreamSlots(s, *description, &local, &peer)) {
      gesher::AdvanceStream(local, true, static_cast<uint64_t>(sent));
    }
    errno = saved;
  }
  return sent;
}

static ptrdiff_t RecvOwnedBody(Socket s, Buffer* buffers, size_t count, int flags, Address* from,
                               std::shared_ptr<SocketDescription>& description, bool dont_wait,
                               int* result_flags, UnixCredentials* credentials, RightsToken* rights,
                               std::vector<int>* stream_rights) {
  if (description && description->netlink) {
    if (rights != nullptr) *rights = {};
    if (credentials != nullptr) *credentials = {};
    return gesher::NetlinkRecv(description, buffers, count, 0, nullptr, nullptr,
                               dont_wait, result_flags);
  }
  if (Datagram(description)) {
    if (rights) *rights = {};
    if (credentials) *credentials = {};
    return DatagramIoOwned(s, buffers, count, flags, false, nullptr, from,
        description, dont_wait, result_flags, credentials, rights);
  }
  if (HasLoopbackRelay(description)) {
    if (rights) *rights = {};
    if (credentials) *credentials = {};
    if (result_flags) *result_flags = 0;
    const ptrdiff_t result = RelayIo(s, buffers, count, flags, false, description, dont_wait);
    if (result >= 0 && from) GetPeerName(s, from, description);
    return result;
  }
  if (description->unix_seqpacket_pair.load()) {
    // The unnamed peer has no source address (socket.cc reports length 0).
    return RecvUnixSeqpacket(s, buffers, count, flags, description, dont_wait, result_flags,
                             credentials, rights);
  }
  if (description->unix_datagram_pair.load()) {
    return RecvUnixDatagram(s, buffers, count, flags, from, description, dont_wait, result_flags,
                            credentials, rights);
  }
  if (rights != nullptr) *rights = {};
  if (credentials != nullptr) *credentials = {};
  if (description->unix_stream_pair.load() || description->unix_named_stream.load()) {
    return RecvUnixStream(s, buffers, count, flags, from, description, dont_wait, result_flags,
                          stream_rights);
  }
  return RecvOwnedRaw(s, buffers, count, flags, from, description, dont_wait, result_flags);
}

namespace {
// A newly created native AF_UNIX endpoint can be connected by an imported
// alias. Select the transport under its gate so a pre-connect snapshot cannot
// send uncounted bytes just as another process publishes managed state.
int SocketIoMode(Socket s, const std::shared_ptr<SocketDescription>& description, bool receive = false) {
  if (!description || !description->shared) return 0;
  gesher::socket_shared::Gate gate(description->shared);
  if (gate.Error() != ERROR_SUCCESS) return errno = gesher::ErrnoFromWin32(gate.Error()), -1;
  std::lock_guard<std::mutex> native(description->error_mutex);
  if (description->native_closed || description->native_closing) return errno = EBADF, -1;
  const auto* data = description->shared->Data();
  if (gesher::socket_shared::Read(&data->phase) !=
      static_cast<uint64_t>(gesher::socket_shared::Phase::kUnmanaged)) {
    // A bound byte-only connection is private until its association finishes.
    // It has no descriptor transport to dispatch to, even if a broker sweep
    // completes the connection before a wrongly selected I/O RPC arrives.
    // Report the current unconnected state; every later call selects again
    // under this same endpoint gate and uses native I/O after publication.
    if (gesher::socket_shared::Read(&data->role) ==
          static_cast<uint64_t>(gesher::socket_shared::Role::kBound) &&
        (description->shared->Flags() & gesher::socket_shared::kNamedStream) == 0)
      return errno = receive ? EINVAL : ENOTCONN, -1;
    return 1;
  }
  if (data->native_family == gesher::socket_shared::kNativeUnix &&
      data->native_type == gesher::socket_shared::kNativeStream && !HasSharedConnection(*description)) {
    Address peer;
    if (GetPeerName(s, &peer) < 0) return -1;
  }
  return 0;
}

struct ManagedIoCaller {
  std::shared_ptr<SocketDescription>* description;
  gesher::SocketFd* state;
  std::shared_ptr<gesher::PreparedSocketSend>* send;
  std::shared_ptr<gesher::PreparedSocketReceive>* receive;
  std::vector<Buffer>* remaining;
};

void ReleaseManagedIoCaller(void* raw) {
  auto& caller = *static_cast<ManagedIoCaller*>(raw);
  if (caller.send != nullptr) caller.send->reset();
  if (caller.receive != nullptr) caller.receive->reset();
  if (caller.remaining != nullptr) std::vector<Buffer>().swap(*caller.remaining);
  caller.state->description.reset();
  caller.description->reset();
}

bool ManagedIoDeadline(Socket s, SocketDescription& description, bool writing, ULONGLONG* deadline) {
  std::lock_guard<std::mutex> native(description.error_mutex);
  if (description.native_closed || description.native_closing) return errno = EBADF, false;
  int timeout = 0;
  if (GetOption(s, writing ? Option::kSndTimeo : Option::kRcvTimeo, &timeout) < 0) return false;
  *deadline = timeout > 0 ? DeadlineAfter(timeout) : ~ULONGLONG{0};
  return true;
}

int WaitManagedIo(Socket s, const std::shared_ptr<SocketDescription>& description,
                   bool writing, ULONGLONG deadline) {
  int wait = 10;
  if (deadline != ~ULONGLONG{0}) {
    const int remaining = MillisUntil(deadline);
    if (remaining == 0) return errno = EAGAIN, -1;
    wait = std::min(wait, remaining);
  }
  PollEntry entry{s, writing ? kPollOut : kPollIn, 0, description};
  return Poll(&entry, 1, wait) < 0 ? -1 : 0;
}

ptrdiff_t SendManagedSocket(Socket s, const Buffer* buffers, size_t count, int flags, const Address* to,
                            std::shared_ptr<SocketDescription>& description, bool dont_wait,
                            const std::vector<int>* descriptors, uint64_t limit) {
  if (to != nullptr && !description->unix_seqpacket_pair.load())
    return errno = description->unix_datagram_pair.load() ? EOPNOTSUPP : EISCONN, -1;
  const bool nonblocking = dont_wait || description->nonblocking.load();
  ULONGLONG deadline;
  if (!ManagedIoDeadline(s, *description, true, &deadline)) return -1;
  gesher::SocketFd state;
  state.socket = s;
  state.description = description;
  std::shared_ptr<gesher::PreparedSocketSend> prepared;
  const std::vector<int> empty;
  if (gesher::PrepareSocketSend(state, buffers, count, flags,
        descriptors != nullptr ? *descriptors : empty, limit, &prepared) < 0) return -1;
  ptrdiff_t result = -1;
  int error = 0;
  ManagedIoCaller caller{&description, &state, &prepared, nullptr, nullptr};
  pthread_cleanup_push(ReleaseManagedIoCaller, &caller);
  for (;;) {
    pthread_testcancel();
    {
      std::lock_guard<std::mutex> native(description->error_mutex);
      if (description->native_closed || description->native_closing) { error = EBADF; break; }
    }
    result = gesher::SendPreparedSocket(prepared);
    error = errno;
    if (result >= 0 || error != EAGAIN || nonblocking) break;
    if (WaitManagedIo(s, description, true, deadline) < 0) { error = errno; break; }
  }
  pthread_cleanup_pop(0);
  errno = error;
  return result;
}

ptrdiff_t ReceiveManagedSocket(Socket s, Buffer* buffers, size_t count, int flags, Address* from,
                               std::shared_ptr<SocketDescription>& description, bool dont_wait,
                               int* result_flags, UnixCredentials* credentials, std::vector<int>* rights) {
  const bool nonblocking = dont_wait || description->nonblocking.load();
  const bool record = description->unix_datagram_pair.load();
  const bool wait_all = !record && (flags & kMsgWaitAll) != 0 && (flags & kMsgPeek) == 0;
  size_t total = 0;
  for (size_t i = 0; i < count; ++i) {
    if (buffers[i].len > static_cast<size_t>(PTRDIFF_MAX) - total) return errno = EINVAL, -1;
    total += buffers[i].len;
  }
  ULONGLONG deadline;
  if (!ManagedIoDeadline(s, *description, false, &deadline)) return -1;
  gesher::SocketFd state;
  state.socket = s;
  state.description = description;
  std::shared_ptr<gesher::PreparedSocketReceive> prepared;
  if (gesher::PrepareSocketReceive(state, &prepared) < 0) return -1;
  std::vector<Buffer> remaining;
  if (count != 0) remaining.assign(buffers, buffers + count);
  ptrdiff_t result = -1;
  size_t got = 0;
  int error = 0, output_flags = 0;
  ManagedIoCaller caller{&description, &state, nullptr, &prepared, &remaining};
  pthread_cleanup_push(ReleaseManagedIoCaller, &caller);
  for (;;) {
    pthread_testcancel();
    {
      std::lock_guard<std::mutex> native(description->error_mutex);
      if (description->native_closed || description->native_closing) { error = EBADF; break; }
    }
    bool boundary = false;
    int attempt_flags = 0;
    result = gesher::ReceivePreparedSocket(prepared, remaining.data(), remaining.size(), flags,
                                           &attempt_flags, credentials, rights, &boundary);
    error = errno;
    output_flags |= attempt_flags;
    if (result >= 0) {
      got += static_cast<size_t>(result);
      if (result == 0 || !wait_all || got >= total || boundary || nonblocking) break;
      size_t skip = static_cast<size_t>(result);
      for (Buffer& buffer : remaining) {
        const size_t part = std::min(skip, buffer.len);
        if (part != 0) buffer.data = static_cast<char*>(buffer.data) + part;
        buffer.len -= part;
        skip -= part;
      }
      continue;
    }
    if (error != EAGAIN || nonblocking) break;
    if (description->unix_datagram_pair.load() && !description->unix_seqpacket_pair.load() &&
        (gesher::socket_shared::Read(&description->shared->Data()->io_flags) &
         gesher::socket_shared::kReadShutdown) != 0) {
      // Linux's empty read-shut datagram endpoint returns EOF to a blocking
      // reader; a nonblocking reader still gets EAGAIN. Queued records were
      // given the first opportunity to return above.
      result = 0;
      break;
    }
    if (WaitManagedIo(s, description, false, deadline) < 0) { error = errno; break; }
  }
  pthread_cleanup_pop(0);
  if (result_flags != nullptr) *result_flags = output_flags;
  if ((result >= 0 || got != 0) && from != nullptr) *from = {Family::kUnix};
  errno = error;
  return got != 0 ? static_cast<ptrdiff_t>(got) : result;
}
}  // namespace

// Progress for edge-triggered and exclusive epoll registrations.
ptrdiff_t SendOwned(Socket s, const Buffer* buffers, size_t count, int flags, const Address* to,
                    std::shared_ptr<SocketDescription>& description, bool dont_wait,
                    const RightsToken* rights, const std::vector<int>* descriptors, uint64_t limit) {
  const int mode = SocketIoMode(s, description);
  if (mode < 0) return -1;
  const ptrdiff_t sent = mode != 0
      ? SendManagedSocket(s, buffers, count, flags, to, description, dont_wait, descriptors, limit)
      : descriptors != nullptr && !descriptors->empty() ? (errno = EOPNOTSUPP, -1)
      : SendOwnedBody(s, buffers, count, flags, to, description, dont_wait, rights);
  if (description) {
    size_t total = 0;
    for (size_t i = 0; i < count; ++i) total += buffers[i].len;
    if (sent < 0 ? errno == EAGAIN : static_cast<size_t>(sent) < total) {
      description->edge_short_writes.fetch_add(1, std::memory_order_relaxed);
      const int saved = errno;
      gesher::WakeEdgeWaiters();
      errno = saved;
    }
  }
  return sent;
}

ptrdiff_t RecvOwned(Socket s, Buffer* buffers, size_t count, int flags, Address* from,
                    std::shared_ptr<SocketDescription>& description, bool dont_wait,
                    int* result_flags, UnixCredentials* credentials, RightsToken* rights,
                    std::vector<int>* stream_rights) {
  const int mode = SocketIoMode(s, description, true);
  if (mode < 0) return -1;
  if (mode != 0 && rights != nullptr) *rights = {};
  const ptrdiff_t n = mode != 0
      ? ReceiveManagedSocket(s, buffers, count, flags, from, description, dont_wait,
                              result_flags, credentials, stream_rights)
      : RecvOwnedBody(s, buffers, count, flags, from, description, dont_wait,
                       result_flags, credentials, rights, stream_rights);
  if (n > 0 && (flags & kMsgPeek) == 0 && description) {
    description->edge_consumed.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
  }
  return n;
}

int UnixDatagramPayload(int available) {
  return available >= static_cast<int>(kUnixHeader) ? available - static_cast<int>(kUnixHeader) : 0;
}

int ConfigureUnixSeqpacket(Socket s) {
  const int receive = kSeqpacketNativeReceive, send = kSeqpacketDefaultSend;
  if (Api().setsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_RCVBUF,
                       reinterpret_cast<const char*>(&receive), sizeof(receive)) != 0 ||
      Api().setsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_SNDBUF,
                       reinterpret_cast<const char*>(&send), sizeof(send)) != 0) {
    return Fail();
  }
  // Records are small and latency matters (input events): no Nagle delay.
  const BOOL on = TRUE;
  if (Api().setsockopt(static_cast<SOCKET>(s), IPPROTO_TCP, TCP_NODELAY,
                       reinterpret_cast<const char*>(&on), sizeof(on)) != 0) {
    return Fail();
  }
  return 0;
}

int UnixSeqpacketAvailable(Socket s, SocketDescription& description, int* bytes) {
  std::lock_guard<std::mutex> lock(description.seqpacket_recv_mutex);
  u_long queued = 0;
  if (ioctlsocket(static_cast<SOCKET>(s), FIONREAD, &queued) != 0) return Fail();
  *bytes = 0;
  if (queued == 0) return 0;
  std::unique_ptr<char, decltype(&std::free)> data(static_cast<char*>(std::malloc(queued)), &std::free);
  if (!data) return errno = ENOMEM, -1;
  const int n = RecordRecv(s, data.get(), queued, true);
  if (n < 0) return errno == ECONNRESET || errno == ECONNABORTED ? 0 : -1;
  size_t total = 0;
  for (size_t at = 0; static_cast<size_t>(n) - at >= kRecordHeader;) {
    UnixRecordHeader header;
    memcpy(&header, data.get() + at, kRecordHeader);
    if (!ValidRecord(header) || header.kind != kRecordData) break;
    const size_t size = header.size + static_cast<size_t>(header.payload);
    if (static_cast<size_t>(n) - at < size) break;  // the rest is still in flight
    total += header.payload;
    at += size;
  }
  *bytes = total > 0x7fffffff ? 0x7fffffff : static_cast<int>(total);
  return 0;
}

bool SeqpacketQueueHoldsReset(const char* queued, size_t n) { return RecordsHoldReset(queued, n); }

short SeqpacketPollAdjust(Socket s, SocketDescription& description, short r, int events, bool* suppressed) {
  return SeqpacketPollAdjustImpl(s, description, r, events, suppressed);
}

int UnixSeqpacketShutdown(Socket s, SocketDescription& description, bool read, bool write) {
  if (read) description.seqpacket_read_shutdown.store(true);
  if (!write) return 0;
  std::lock_guard<std::mutex> lock(description.seqpacket_send_mutex);
  if (!description.seqpacket_write_shutdown.exchange(true)) {
    // The marker follows every record sent before it. It is sent even when
    // the send buffer is full: SO_SNDBUF is raised for this one send (Windows
    // takes a send whole while its buffer is below SO_SNDBUF).
    const UnixCredentials self = LocalCredentials();
    const UnixRecordHeader marker = {kRecordMagic, kRecordVersion, static_cast<uint16_t>(kRecordHeader),
                                     self.pid, self.uid, self.gid, 0, 0, kRecordEnd};
    const SOCKET native = static_cast<SOCKET>(s);
    int sent = SOCKET_ERROR;
    if (FlushTail(native, description) == EAGAIN) {
      // A record's tail still waits: the marker goes out right after it.
      AppendTail(description, &marker, sizeof(marker));
      sent = static_cast<int>(sizeof(marker));
    } else {
      sent = RecordSend(native, reinterpret_cast<const char*>(&marker), sizeof(marker));
    }
    if (sent == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
      int previous = 0, length = sizeof(previous);
      if (Api().getsockopt(native, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&previous),
                           &length) == 0) {
        // More than the buffer can hold now: below SO_SNDBUF plus one record.
        const int raised = previous < 0x3fffffff ? previous + (1 << 21) : previous;
        Api().setsockopt(native, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&raised),
                         sizeof(raised));
        sent = RecordSend(native, reinterpret_cast<const char*>(&marker), sizeof(marker));
        Api().setsockopt(native, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&previous),
                         sizeof(previous));
      }
    }
    if (sent != static_cast<int>(sizeof(marker))) {
      // The peer is gone (or the marker cannot be queued): end the
      // connection's sending side instead, so the peer still reads 0.
      Api().shutdown(native, SD_SEND);
    }
  }
  // Both directions: the peer's writes fail as after Linux's SHUT_RDWR. A
  // pending record tail (and the marker after it) gets a bounded chance first.
  const ULONGLONG deadline = GetTickCount64() + 200;
  while (read && description.seqpacket_tail_pending.load() &&
         FlushTail(static_cast<SOCKET>(s), description) == EAGAIN && GetTickCount64() < deadline) {
    WSAPOLLFD fd = {static_cast<SOCKET>(s), POLLWRNORM, 0};
    WSAPoll(&fd, 1, 10);
  }
  if (read) return Api().shutdown(static_cast<SOCKET>(s), SD_SEND) == 0 || WSAGetLastError() == WSAENOTCONN ? 0 : Fail();
  return 0;
}

namespace {

bool ToWinOption(Option option, int* level, int* name) {
  switch (option) {
    case Option::kReuseAddr: *level = SOL_SOCKET; *name = SO_REUSEADDR; return true;
    case Option::kKeepAlive: *level = SOL_SOCKET; *name = SO_KEEPALIVE; return true;
    case Option::kBroadcast: *level = SOL_SOCKET; *name = SO_BROADCAST; return true;
    case Option::kOobInline: *level = SOL_SOCKET; *name = SO_OOBINLINE; return true;
    case Option::kRcvBuf: *level = SOL_SOCKET; *name = SO_RCVBUF; return true;
    case Option::kSndBuf: *level = SOL_SOCKET; *name = SO_SNDBUF; return true;
    case Option::kRcvLowat: *level = SOL_SOCKET; *name = SO_RCVLOWAT; return true;
    case Option::kSndLowat: *level = SOL_SOCKET; *name = SO_SNDLOWAT; return true;
    case Option::kRcvTimeo: *level = SOL_SOCKET; *name = SO_RCVTIMEO; return true;
    case Option::kSndTimeo: *level = SOL_SOCKET; *name = SO_SNDTIMEO; return true;
    case Option::kError: *level = SOL_SOCKET; *name = SO_ERROR; return true;
    case Option::kType: *level = SOL_SOCKET; *name = SO_TYPE; return true;
    case Option::kAcceptConn: *level = SOL_SOCKET; *name = SO_ACCEPTCONN; return true;
    case Option::kDontRoute: *level = SOL_SOCKET; *name = SO_DONTROUTE; return true;
    case Option::kTcpNoDelay: *level = IPPROTO_TCP; *name = TCP_NODELAY; return true;
    case Option::kTcpKeepIdle: *level = IPPROTO_TCP; *name = TCP_KEEPIDLE; return true;
    case Option::kTcpKeepIntvl: *level = IPPROTO_TCP; *name = TCP_KEEPINTVL; return true;
    case Option::kTcpKeepCnt: *level = IPPROTO_TCP; *name = TCP_KEEPCNT; return true;
    case Option::kIpTos: *level = IPPROTO_IP; *name = IP_TOS; return true;
    case Option::kIpTtl: *level = IPPROTO_IP; *name = IP_TTL; return true;
    case Option::kIpMulticastIf: *level = IPPROTO_IP; *name = IP_MULTICAST_IF; return true;
    case Option::kIpMulticastTtl: *level = IPPROTO_IP; *name = IP_MULTICAST_TTL; return true;
    case Option::kIpMulticastLoop: *level = IPPROTO_IP; *name = IP_MULTICAST_LOOP; return true;
    case Option::kIpv6UnicastHops: *level = IPPROTO_IPV6; *name = IPV6_UNICAST_HOPS; return true;
    case Option::kIpv6MulticastIf: *level = IPPROTO_IPV6; *name = IPV6_MULTICAST_IF; return true;
    case Option::kIpv6MulticastHops: *level = IPPROTO_IPV6; *name = IPV6_MULTICAST_HOPS; return true;
    case Option::kIpv6MulticastLoop: *level = IPPROTO_IPV6; *name = IPV6_MULTICAST_LOOP; return true;
    case Option::kIpv6V6Only: *level = IPPROTO_IPV6; *name = IPV6_V6ONLY; return true;
    case Option::kIpv6TClass: *level = IPPROTO_IPV6; *name = IPV6_TCLASS; return true;
  }
  return false;
}

}  // namespace

int GetOption(Socket s, Option option, int* value) {
  int level, name;
  if (!ToWinOption(option, &level, &name)) return errno = ENOPROTOOPT, -1;
  DWORD result = 0;
  int len = sizeof(result);
  if (Api().getsockopt(static_cast<SOCKET>(s), level, name, reinterpret_cast<char*>(&result), &len) != 0) {
    return Fail();
  }
  *value = static_cast<int>(result);
  // These two hold Winsock constants.
  if (option == Option::kError && result != 0) *value = ErrnoFromWsa(static_cast<int>(result));
  if (option == Option::kType) *value = static_cast<int>(FromWinType(static_cast<int>(result)));
  return 0;
}

int SetOption(Socket s, Option option, int value) {
  int level, name;
  if (!ToWinOption(option, &level, &name)) return errno = ENOPROTOOPT, -1;
  DWORD v = static_cast<DWORD>(value);
  return Api().setsockopt(static_cast<SOCKET>(s), level, name, reinterpret_cast<const char*>(&v),
                    sizeof(v)) == 0 ? 0 : Fail();
}

int GetLinger(Socket s, bool* on, int* seconds) {
  linger l = {};
  int len = sizeof(l);
  if (Api().getsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_LINGER, reinterpret_cast<char*>(&l),
                 &len) != 0) {
    return Fail();
  }
  *on = l.l_onoff != 0;
  *seconds = l.l_linger;
  return 0;
}

int SetLinger(Socket s, bool on, int seconds) {
  if (seconds < 0 || seconds > 0xFFFF) return errno = EINVAL, -1;
  linger l = {static_cast<u_short>(on ? 1 : 0), static_cast<u_short>(seconds)};
  return Api().setsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_LINGER,
                    reinterpret_cast<const char*>(&l), sizeof(l)) == 0 ? 0 : Fail();
}

int Membership(Socket s, bool join, Family family, const uint8_t* group, uint32_t ifindex,
               const uint8_t* source, const std::shared_ptr<SocketDescription>& description) {
  if (family != Family::kInet && family != Family::kInet6) return errno = EAFNOSUPPORT, -1;
  if (auto datagram = Datagram(description)) {
    loopback_relay::Endpoint group_endpoint, source_endpoint;
    group_endpoint.family = family == Family::kInet ? 4 : 6;
    source_endpoint.family = group_endpoint.family;
    const size_t size = family == Family::kInet ? 4 : 16;
    memcpy(group_endpoint.address, group, size);
    if (source) memcpy(source_endpoint.address, source, size);
    const int error = datagram->Membership(join, group_endpoint, ifindex, source ? &source_endpoint : nullptr);
    return error ? (errno = ErrnoFromWsa(error), -1) : 0;
  }
  auto fill = [family](const uint8_t* address, SOCKADDR_STORAGE* out) {
    memset(out, 0, sizeof(*out));
    if (family == Family::kInet) {
      auto* in = reinterpret_cast<sockaddr_in*>(out);
      in->sin_family = AF_INET;
      memcpy(&in->sin_addr, address, 4);
    } else {
      auto* in6 = reinterpret_cast<sockaddr_in6*>(out);
      in6->sin6_family = AF_INET6;
      memcpy(&in6->sin6_addr, address, 16);
    }
  };
  int level = family == Family::kInet ? IPPROTO_IP : IPPROTO_IPV6;
  int rc;
  if (source == nullptr) {
    GROUP_REQ req = {};
    req.gr_interface = ifindex;
    fill(group, &req.gr_group);
    rc = Api().setsockopt(static_cast<SOCKET>(s), level, join ? MCAST_JOIN_GROUP : MCAST_LEAVE_GROUP,
                    reinterpret_cast<const char*>(&req), sizeof(req));
  } else {
    GROUP_SOURCE_REQ req = {};
    req.gsr_interface = ifindex;
    fill(group, &req.gsr_group);
    fill(source, &req.gsr_source);
    rc = Api().setsockopt(static_cast<SOCKET>(s), level,
                    join ? MCAST_JOIN_SOURCE_GROUP : MCAST_LEAVE_SOURCE_GROUP,
                    reinterpret_cast<const char*>(&req), sizeof(req));
  }
  return rc == 0 ? 0 : Fail();
}

Provider ClassifyProvider(Socket s) {
  WSAPROTOCOL_INFOW info{}; int length = sizeof(info);
  static constexpr GUID native = {0xe70f1aa0, 0xab8b, 0x11cf, {0x8c, 0xa3, 0x00, 0x80, 0x5f, 0x48, 0xa1, 0x92}};
  if (Api().getsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_PROTOCOL_INFOW,
                      reinterpret_cast<char*>(&info), &length) != 0 || length != static_cast<int>(sizeof(info)) || info.iAddressFamily != AF_INET ||
      info.ProtocolChain.ChainLen != BASE_PROTOCOL || !IsEqualGUID(info.ProviderId, native)) return Provider::kOther;
  if (info.iSocketType == SOCK_STREAM && info.iProtocol == IPPROTO_TCP) return Provider::kNativeIpv4Tcp;
  if (info.iSocketType == SOCK_DGRAM && info.iProtocol == IPPROTO_UDP) return Provider::kNativeIpv4Udp;
  return Provider::kOther;
}

Socket NewWakeSocket(uint16_t* port) {
  if (!Startup()) return kInvalidSocket;
  SOCKET s = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, kSocketFlags);
  if (s == INVALID_SOCKET) return Fail(), kInvalidSocket;
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int length = sizeof(address);
  u_long nonblocking = 1;
  if (Api().bind(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
      Api().getsockname(s, reinterpret_cast<sockaddr*>(&address), &length) != 0 ||
      ioctlsocket(s, FIONBIO, &nonblocking) != 0) {
    Fail();
    closesocket(s);
    return kInvalidSocket;
  }
  *port = ntohs(address.sin_port);
  return static_cast<Socket>(s);
}

void Wake(uint16_t port) {
  // One unbound sender for every wake; sendto is safe from any thread.
  static const SOCKET sender = [] {
    return Startup() ? WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, kSocketFlags)
                     : INVALID_SOCKET;
  }();
  if (sender == INVALID_SOCKET) return;
  sockaddr_in to = {};
  to.sin_family = AF_INET;
  to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  to.sin_port = htons(port);
  char byte = 0;
  WSABUF buffer = {1, &byte};
  DWORD sent = 0;
  WSASendTo(sender, &buffer, 1, &sent, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to), nullptr, nullptr);
}

void DrainWakeSocket(Socket s) {
  char bytes[64];
  WSABUF buffer = {sizeof(bytes), bytes};
  DWORD received = 0, flags = 0;
  while (WSARecv(static_cast<SOCKET>(s), &buffer, 1, &received, &flags, nullptr, nullptr) == 0) flags = 0;
}

void CloseWakeSocket(Socket s) { closesocket(static_cast<SOCKET>(s)); }

namespace {
bool SharedPollSource(const SocketDescription& description, int events, bool* ready) {
  if (!description.shared) return false;
  const auto* data = description.shared->Data();
  const auto phase = static_cast<gesher::socket_shared::Phase>(gesher::socket_shared::Read(&data->phase));
  const uint64_t io = gesher::socket_shared::Read(&data->io_flags);
  *ready |= (io & gesher::socket_shared::kResetPending) != 0 ||
      ((io & gesher::socket_shared::kReadShutdown) != 0 && (events & kPollIn) != 0) ||
      (io & (gesher::socket_shared::kReadShutdown | gesher::socket_shared::kWriteShutdown)) ==
          (gesher::socket_shared::kReadShutdown | gesher::socket_shared::kWriteShutdown);
  const bool listener = gesher::socket_shared::Read(&data->role) ==
      static_cast<uint64_t>(gesher::socket_shared::Role::kListener);
  if (!listener && phase != gesher::socket_shared::Phase::kPreparing &&
      phase != gesher::socket_shared::Phase::kConnecting && phase != gesher::socket_shared::Phase::kFailed &&
      phase != gesher::socket_shared::Phase::kRetired) return false;
  *ready |= (listener && gesher::socket_shared::Read(&data->pending_accepts) != 0 && (events & kPollIn) != 0) ||
      phase == gesher::socket_shared::Phase::kFailed || phase == gesher::socket_shared::Phase::kRetired;
  return true;
}

SHORT SharedPollEvents(Socket s, SocketDescription& description, SHORT native, int events,
                        bool* handled, bool* suppressed) {
  if (!description.shared) return native;
  namespace shared = gesher::socket_shared;
  const auto* data = description.shared->Data();
  const auto phase = static_cast<shared::Phase>(shared::Read(&data->phase));
  if (shared::Read(&data->role) == static_cast<uint64_t>(shared::Role::kListener)) {
    *handled = true;
    return static_cast<SHORT>((shared::Read(&data->pending_accepts) != 0 ? POLLRDNORM : 0) |
                              (phase == shared::Phase::kRetired ? POLLHUP : 0));
  }
  if (phase == shared::Phase::kPreparing || phase == shared::Phase::kConnecting) {
    *handled = true;
    return 0;
  }
  if (phase == shared::Phase::kFailed || phase == shared::Phase::kRetired) {
    *handled = true;
    return static_cast<SHORT>(POLLHUP | POLLWRNORM | (SharedConnectError(description, false) != 0 ? POLLERR : 0));
  }
  if (phase == shared::Phase::kUnmanaged) return native;
  if (!description.unix_seqpacket_pair.load()) {
    const uint64_t io = shared::Read(&data->io_flags);
    if ((io & (shared::kReadShutdown | shared::kWriteShutdown | shared::kResetPending | shared::kResetConsumed)) == 0)
      return native;
    *handled = true;
    if ((io & shared::kReadShutdown) != 0) native |= POLLRDNORM | kSeqpacketPollRdHup;
    if ((io & (shared::kReadShutdown | shared::kWriteShutdown)) == (shared::kReadShutdown | shared::kWriteShutdown))
      native |= POLLHUP;
    if ((io & shared::kResetPending) != 0) native |= POLLERR;
    else if ((io & shared::kResetConsumed) != 0) native &= ~POLLERR;
    return native;
  }
  *handled = true;
  SHORT result = native;
  const uint64_t flags = shared::Read(&data->io_flags);
  if ((flags & (shared::kReadShutdown | shared::kWriteShutdown)) ==
          (shared::kReadShutdown | shared::kWriteShutdown) ||
      (flags & (shared::kPeerReadShutdown | shared::kPeerEof)) ==
          (shared::kPeerReadShutdown | shared::kPeerEof)) result |= POLLHUP;
  else result &= ~POLLHUP;  // a native FIN alone is only the peer's write-half shutdown
  if ((flags & shared::kTailPending) != 0) result &= ~POLLWRNORM;
  bool eof = (flags & (shared::kReadShutdown | shared::kPeerEof | shared::kResetConsumed)) != 0;
  if ((flags & shared::kResetPending) != 0) {
    result |= POLLERR | POLLHUP | POLLRDNORM;
    eof = true;
  } else if ((flags & shared::kResetConsumed) != 0) {
    result = static_cast<SHORT>((result & ~POLLERR) | POLLHUP | POLLRDNORM);
  } else if (eof) result |= POLLRDNORM;
  else {
    // Readiness observes only a complete queued record. The native peek is
    // nonblocking and never advances broker positions or claims descriptors.
    UnixRecordHeader header{};
    size_t length = 0;
    switch (PeekHead(s, &header, &length)) {
      case RecordHead::kRecord: result |= POLLRDNORM; break;
      case RecordHead::kEnd:
      case RecordHead::kEof: result |= POLLRDNORM; eof = true; break;
      case RecordHead::kResetMarker:
      case RecordHead::kReset:
      case RecordHead::kBroken: result |= POLLERR | POLLHUP | POLLRDNORM; eof = true; break;
      case RecordHead::kEmpty:
      case RecordHead::kPartial:
        if ((result & POLLRDNORM) != 0) *suppressed = true;
        result &= ~POLLRDNORM;
        break;
      case RecordHead::kError: break;
    }
  }
  if (eof) result |= kSeqpacketPollRdHup;
  if ((result & POLLRDNORM) != 0 && (events & kPollIn) == 0) *suppressed = true;
  return result;
}

}  // namespace

namespace {
// Winsock's WSAPOLLFD is itself named `struct pollfd` (a SOCKET-wide one),
// as is gesher-base's (an int fd). std::vector members of either would share
// mangled names, and the linker keeps one copy for both: a vector of the
// other's size then corrupts select's and epoll's. A type of this file's own
// keeps its instantiations apart.
struct NativePollFd : WSAPOLLFD {};
static_assert(sizeof(NativePollFd) == sizeof(WSAPOLLFD));

struct PollScratch {
  std::vector<NativePollFd> fds, active;
  std::vector<bool> lifecycle_hup, owned_pending, closed;
  std::vector<size_t> active_index;
  bool busy = false;
};

// Cache only small POD scratch arrays, never socket descriptions or readiness.
// Large calls and reentrant observers use per-invocation storage. The common
// case retains roughly 11 KiB at most per polling thread, released at exit.
class PollScratchLease {
 public:
  explicit PollScratchLease(size_t count) {
    thread_local PollScratch cache;
    if (count <= 256 && !cache.busy) {
      cache.busy = true;
      cached_ = &cache;
      scratch_ = &cache;
    }
  }
  ~PollScratchLease() { Release(); }
  PollScratchLease(const PollScratchLease&) = delete;
  PollScratchLease& operator=(const PollScratchLease&) = delete;
  PollScratch& get() { return *scratch_; }
  void Release() {
    if (cached_ != nullptr) cached_->busy = false;
    cached_ = nullptr;
  }

 private:
  PollScratch local_;
  PollScratch* scratch_ = &local_;
  PollScratch* cached_ = nullptr;
};
}  // namespace

int Poll(PollEntry* entries, size_t count, int timeout_ms, NativePollObserver observer, void* context,
         Socket wake, bool* woken) {
  if (woken != nullptr) *woken = false;
  const ULONGLONG sample_started = GetTickCount64();
  PollScratchLease lease(count);
  auto& scratch = lease.get();
  auto& fds = scratch.fds;
  auto& lifecycle_hup = scratch.lifecycle_hup;
  auto& owned_pending = scratch.owned_pending;
  auto& closed = scratch.closed;
  fds.reserve(count);
  fds.assign(count, NativePollFd{});
  lifecycle_hup.assign(count, false);
  owned_pending.assign(count, false);
  closed.assign(count, false);
  bool has_lifecycle_hup = false;
  bool has_owned_pending = false;
  bool has_netlink = false;
  bool has_netlink_ready = false;
  bool has_relay = false, has_relay_ready = false;
  bool has_shared_source = false;
  bool has_shared_ready = false;
  for (size_t i = 0; i < count; ++i) {
    if (HasLoopbackRelay(entries[i].description)) {
      has_relay = true;
      fds[i].fd = INVALID_SOCKET;
      has_relay_ready |= PollLoopbackRelay(entries[i].description, entries[i].events) != 0;
      continue;
    }
    if (entries[i].description && entries[i].description->netlink) {
      has_netlink = true;
      fds[i].fd = INVALID_SOCKET;
      const auto& description = *entries[i].description;
      has_netlink_ready |= description.netlink_poll(*description.netlink, entries[i].events) != 0;
      continue;
    }
    if (entries[i].description) {
      RefreshConnect(entries[i].description);
      std::lock_guard<std::mutex> lock(entries[i].description->error_mutex);
      owned_pending[i] = entries[i].description->connect_operation != nullptr;
      closed[i] = entries[i].description->native_closed || entries[i].description->native_closing;
      if (SharedPollSource(*entries[i].description, entries[i].events, &has_shared_ready)) {
        // Broker publication is authoritative for backlog and connect.
        owned_pending[i] = true;
        has_shared_source = true;
      }
      has_owned_pending |= owned_pending[i];
    }
    fds[i].fd = static_cast<SOCKET>(entries[i].socket);
    // Winsock rejects its POLLPRI, but supports POLLRDBAND for TCP OOB.
    // Keep this distinct from normal-read readiness and from connect errors.
    fds[i].events = static_cast<SHORT>(((entries[i].events & kPollIn) != 0 ? POLLRDNORM : 0) |
                                       ((entries[i].events & kPollOut) != 0 ? POLLWRNORM : 0) |
                                       ((entries[i].events & kPollPri) != 0 ? POLLRDBAND : 0));
    // Native UDP reports an unread reset as ordinary readability. Observe that
    // channel even with no read interest: POSIX errors are unconditional.
    if (entries[i].description && entries[i].description->native_nonblocking_datagram)
      fds[i].events |= POLLRDNORM;
    if (closed[i]) { fds[i].revents = POLLNVAL; continue; }
    if (owned_pending[i] && entries[i].description && entries[i].description->shared) continue;
    // Windows gates failed-connect ERR/HUP on normal interest, even though
    // those errors are unconditional in Linux poll. Arm write interest only
    // for connecting, non-listening streams. Connected writable sockets and
    // unconnected datagrams must not cause an unrequested-write busy loop.
    // Broker-owned connect can leave this alias's provider name context
    // stale. Its authoritative completion still uses native WSAPoll for
    // actual data readiness; a stale name query must not synthesize HUP.
    const bool shared_connected = entries[i].description && HasSharedConnection(*entries[i].description);
    if (!shared_connected && ((fds[i].events & POLLWRNORM) == 0 || entries[i].description)) {
      int type = 0, accepting = 0, length = sizeof(type);
      if (Api().getsockopt(fds[i].fd, SOL_SOCKET, SO_TYPE,
                           reinterpret_cast<char*>(&type), &length) == 0 && type == SOCK_STREAM) {
        length = sizeof(accepting);
        if (Api().getsockopt(fds[i].fd, SOL_SOCKET, SO_ACCEPTCONN,
                             reinterpret_cast<char*>(&accepting), &length) == 0 && !accepting) {
          const ConnectState state = entries[i].description ? entries[i].description->state.load() : ConnectState::kConnecting;
          sockaddr_storage peer{}; length = sizeof(peer);
          const int peer_result = Api().getpeername(fds[i].fd, reinterpret_cast<sockaddr*>(&peer), &length);
          if (peer_result == 0) {
            if (entries[i].description) entries[i].description->state.store(ConnectState::kConnected);
          } else if (WSAGetLastError() == WSAENOTCONN) {
            if (state != ConnectState::kConnecting) {
              // Linux's unconnected TCP_CLOSE socket has HUP. Native Winsock
              // reports neither that state nor a connecting socket as HUP.
              // The shared lifecycle distinguishes them without SO_ERROR.
              lifecycle_hup[i] = true;
              has_lifecycle_hup = true;
            }
            // Completed failures retain write interest so unread native ERR
            // survives until the caller consumes SO_ERROR, alongside HUP.
            if (state != ConnectState::kInitial) fds[i].events |= POLLWRNORM;
          }
        }
      }
    }
    fds[i].revents = 0;
  }
  // Band-only WSAPoll never wakes for failed ConnectEx. Sample its owned
  // completion on the same bounded slices already used for mixed poll sources.
  const int wait = (has_lifecycle_hup || has_netlink_ready || has_relay_ready || has_shared_ready)
                       ? 0
                       : (has_owned_pending || has_netlink || has_relay) &&
                                 (timeout_ms < 0 || timeout_ms > 10)
                             ? 10
                             : timeout_ms;
  // An owned pending connection has no usable connected context yet. Its
  // completion is the readiness source; a native write wake could precede
  // context publication and otherwise spin or expose a premature success.
  auto& active = scratch.active;
  auto& active_index = scratch.active_index;
  active.clear();
  active_index.clear();
  active.reserve(count + (wake != kInvalidSocket ? 1 : 0));
  active_index.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    if (!owned_pending[i] && !closed[i] && !HasLoopbackRelay(entries[i].description) &&
        !(entries[i].description && entries[i].description->netlink)) {
      active.push_back(fds[i]);
      active_index.push_back(i);
    }
  }
  if (!active.empty() || wake != kInvalidSocket) {
    if (observer) observer(true, 0, 0, context);  // finalized real native inputs; no locks
    int sample_wait = wait;
    for (;;) {
      // The wake socket rides last and leaves before the entries are read.
      if (wake != kInvalidSocket) active.push_back({{static_cast<SOCKET>(wake), POLLRDNORM, 0}});
      const int result = WSAPoll(active.data(), static_cast<ULONG>(active.size()), sample_wait);
      const int native_error = result == SOCKET_ERROR ? WSAGetLastError() : 0;
      if (wake != kInvalidSocket) {
        if (result != SOCKET_ERROR && active.back().revents != 0 && woken != nullptr) *woken = true;
        active.pop_back();
      }
      if (observer) { observer(false, result, native_error, context); observer = nullptr; }
      if (result != SOCKET_ERROR) {
        // A waited Winsock OOB notification can precede the readable byte.
        // Confirm the current level once without waiting before publishing
        // POLLPRI. The outer poll keeps its original deadline if it is absent.
        bool confirm_priority = false;
        if (sample_wait != 0 && result > 0) {
          for (const auto& fd : active)
            confirm_priority |= (fd.revents & fd.events & POLLRDBAND) != 0;
        }
        if (confirm_priority) { sample_wait = 0; continue; }
        break;
      }
      if (native_error != WSAEINVAL && native_error != WSAENOTSOCK) return errno = ErrnoFromWsa(native_error), -1;
      // An invalid sentinel or a positively closed SOCKET can produce global
      // WSAEINVAL/WSAENOTSOCK rather than counted POLLNVAL. Recover only endpoints
      // positively retired by their original description; arbitrary native
      // errors retain their original failure. Every retry removes an entry,
      // takes no further wait and never extends the caller's finite deadline.
      size_t kept = 0;
      for (size_t k = 0; k < active.size(); ++k) {
        const size_t i = active_index[k];
        bool retired = false;
        if (entries[i].description) {
          std::lock_guard<std::mutex> lock(entries[i].description->error_mutex);
          retired = entries[i].description->native_closed || entries[i].description->native_closing;
        }
        if (retired) { fds[i].revents = POLLNVAL; closed[i] = true; }
        else { active[kept] = active[k]; active_index[kept++] = i; }
      }
      if (kept == active.size()) return errno = ErrnoFromWsa(native_error), -1;
      active.resize(kept);
      active_index.resize(kept);
      if (active.empty()) break;
      sample_wait = 0;
    }
    for (size_t k = 0; k < active.size(); ++k) fds[active_index[k]].revents = active[k].revents;
  } else if (wait > 0) Sleep(static_cast<DWORD>(wait));
  for (size_t i = 0; !has_shared_source && i < count; ++i)
    has_shared_source = entries[i].description && entries[i].description->shared &&
        (fds[i].revents & (POLLHUP | POLLERR)) != 0;
  if (has_shared_source) gesher::RefreshSocketLifetimes();
  int ready = 0;
  bool suppressed_datagram_read = false;
  for (size_t i = 0; i < count; ++i) {
    SHORT r = fds[i].revents;
    if (HasLoopbackRelay(entries[i].description)) {
      entries[i].revents = PollLoopbackRelay(entries[i].description, entries[i].events);
      if (entries[i].revents) ++ready;
      continue;
    }
    if (entries[i].description && entries[i].description->netlink) {
      const auto& description = *entries[i].description;
      entries[i].revents = description.netlink_poll(*description.netlink, entries[i].events);
      if (entries[i].revents != 0) ++ready;
      continue;
    }
    if (entries[i].description) {
      RefreshConnect(entries[i].description);
      auto& description = *entries[i].description;
      std::lock_guard<std::mutex> lock(description.error_mutex);
      bool shared_handled = false;
      if (!description.native_closed && !description.native_closing)
        r = SharedPollEvents(entries[i].socket, description, r, entries[i].events,
                              &shared_handled, &suppressed_datagram_read);
      if (description.native_closed || description.native_closing) r = POLLNVAL;
      else if (shared_handled) {}
      else if (description.unix_seqpacket_pair.load())
        r = SeqpacketPollAdjust(entries[i].socket, description, r, entries[i].events, &suppressed_datagram_read);
      else if (description.native_nonblocking_datagram && (r & POLLRDNORM)) {
        // A non-overlapped MSG_PEEK is supported here because registration
        // fixed native UDP mode permanently nonblocking. The short closure
        // transaction prevents a recycled numeric SOCKET from being queried.
        // It never changes alias mode, reads SO_ERROR, or consumes a datagram.
        char byte = 0;
        Buffer buffer{&byte, 1};
        const int saved = errno;
        const ptrdiff_t peeked = Recv(entries[i].socket, &buffer, 1, kMsgPeek, nullptr);
        const int error = errno;
        errno = saved;
        if (peeked < 0 && error == ECONNRESET) r = static_cast<SHORT>((r & ~POLLRDNORM) | POLLERR);
        else if (peeked < 0 && error == EAGAIN) r = static_cast<SHORT>(r & ~POLLRDNORM);
        if ((r & POLLRDNORM) && !(entries[i].events & kPollIn)) suppressed_datagram_read = true;
      }
      else if (description.provider == Provider::kNativeIpv4Tcp && description.refusal_generation != 0 &&
               description.refusal_generation == description.connect_generation &&
               description.connect_result == ECONNREFUSED &&
               !description.connect_operation && !description.legacy_connect_active &&
               description.state.load() == ConnectState::kFailed) {
        // This generation completed without ever establishing a transport.
        // Its raw ERR|HUP|WRNORM residue is distinct from its caller token.
        // A new connect invalidates this classification before native submit;
        // successful transports and all other native masks remain untouched.
        if (r == (POLLERR | POLLHUP | POLLWRNORM)) r &= ~POLLERR;
        r |= POLLHUP;
        if (description.connect_error != 0) r |= POLLERR;
      } else if ((r & (POLLERR | POLLHUP)) && !description.connect_operation) {
        ConnectState expected = ConnectState::kConnecting;
        description.state.compare_exchange_strong(expected, ConnectState::kFailed);
      }
    }
    if (lifecycle_hup[i]) r |= POLLHUP;
    int out = 0;
    if ((r & POLLRDNORM) && (entries[i].events & kPollIn)) out |= kPollIn;
    if ((r & POLLRDBAND) && (entries[i].events & kPollPri)) out |= kPollPri;
    if ((r & POLLWRNORM) && (entries[i].events & kPollOut)) out |= kPollOut;
    if (r & POLLERR) out |= kPollErr;
    if (r & POLLHUP) out |= kPollHup;
    if (r & POLLNVAL) out |= kPollNval;
    if ((r & kSeqpacketPollRdHup) && (entries[i].events & kPollRdHup)) out |= kPollRdHup;
    // At end of stream Linux reports the socket readable (read returns 0);
    // WSAPoll may report only POLLHUP.
    if ((out & kPollHup) != 0 && (entries[i].events & kPollIn) != 0) out |= kPollIn;
    entries[i].revents = out;
    if (out != 0) ++ready;
  }
  if (ready == 0 && suppressed_datagram_read && timeout_ms != 0) {
    // Queued unrequested data must not spin, delay a different requested fd
    // for the whole timeout, or return an old zero after sleeping past a new
    // event. Re-sample every bounded slice, including at the final deadline.
    // This invocation has finished using its scratch. Recursive samples can
    // borrow the cache instead of allocating fresh local fallback arrays.
    lease.Release();
    for (;;) {
      const ULONGLONG elapsed = GetTickCount64() - sample_started;
      DWORD pause = 10;
      if (timeout_ms >= 0) {
        const ULONGLONG budget = static_cast<ULONGLONG>(timeout_ms);
        if (elapsed >= budget) return Poll(entries, count, 0, nullptr, nullptr);
        if (budget - elapsed < pause) pause = static_cast<DWORD>(budget - elapsed);
      }
      Sleep(pause);
      const int sampled = Poll(entries, count, 0, nullptr, nullptr);
      if (sampled != 0) return sampled;
      if (timeout_ms >= 0 && GetTickCount64() - sample_started >= static_cast<ULONGLONG>(timeout_ms)) return 0;
    }
  }
  return ready;
}

// --- names --------------------------------------------------------------------

namespace {

static_assert(sizeof(void*) == 8 && sizeof(hostent) == 32);
static_assert(offsetof(hostent, h_addrtype) == 16 && sizeof(hostent::h_addrtype) == 2);
static_assert(offsetof(hostent, h_length) == 18 && sizeof(hostent::h_length) == 2);
static_assert(offsetof(hostent, h_addr_list) == 24);
static_assert(sizeof(servent) == 32 && offsetof(servent, s_proto) == 16);
static_assert(offsetof(servent, s_port) == 24 && sizeof(servent::s_port) == 2);

HostError FromLegacyError(int error) {
  switch (error) {
    case WSAHOST_NOT_FOUND: return HostError::kNotFound;
    case WSATRY_AGAIN: return HostError::kAgain;
    case WSANO_RECOVERY: return HostError::kNoRecovery;
    case WSANO_DATA: return HostError::kNoData;
    default: errno = ErrnoFromWsa(error); return HostError::kInternal;
  }
}

size_t LegacyCount(char* const* values) {
  size_t count = 0;
  if (values != nullptr) while (values[count] != nullptr) ++count;
  return count;
}

bool LegacySize(size_t amount, size_t* total) {
  if (amount > SIZE_MAX - *total) { errno = EOVERFLOW; return false; }
  *total += amount;
  return true;
}

char* CopyLegacyString(const char* source, char** cursor) {
  char* result = *cursor;
  const size_t length = strlen(source) + 1;
  memcpy(result, source, length);
  *cursor += length;
  return result;
}

HostError CopyLegacyHost(const hostent* source, LegacyHost* result) {
  if (source == nullptr) return FromLegacyError(WSAGetLastError());
  result->family = FromWinFamily(source->h_addrtype);
  const int length = result->family == Family::kInet ? 4
      : result->family == Family::kInet6 ? 16 : 0;
  if (length == 0 || source->h_length != length || source->h_name == nullptr
      || source->h_addr_list == nullptr) {
    errno = EIO;
    return HostError::kInternal;
  }
  const size_t aliases = LegacyCount(source->h_aliases);
  const size_t addresses = LegacyCount(source->h_addr_list);
  if (addresses == 0) return HostError::kNoData;
  if (addresses > SIZE_MAX / sizeof(char*) - 2
      || aliases > SIZE_MAX / sizeof(char*) - 2 - addresses
      || addresses > SIZE_MAX / static_cast<size_t>(length)) {
    errno = EOVERFLOW;
    return HostError::kInternal;
  }
  size_t bytes = (aliases + addresses + 2) * sizeof(char*);
  if (!LegacySize(strlen(source->h_name) + 1, &bytes)
      || !LegacySize(addresses * length, &bytes)) return HostError::kInternal;
  for (size_t i = 0; i < aliases; ++i) {
    if (!LegacySize(strlen(source->h_aliases[i]) + 1, &bytes)) return HostError::kInternal;
  }
  result->storage.reset(static_cast<char*>(malloc(bytes)));
  if (!result->storage) { errno = ENOMEM; return HostError::kInternal; }
  result->aliases = reinterpret_cast<char**>(result->storage.get());
  result->addresses = result->aliases + aliases + 1;
  char* cursor = reinterpret_cast<char*>(result->addresses + addresses + 1);
  result->name = CopyLegacyString(source->h_name, &cursor);
  for (size_t i = 0; i < aliases; ++i) {
    result->aliases[i] = CopyLegacyString(source->h_aliases[i], &cursor);
  }
  result->aliases[aliases] = nullptr;
  for (size_t i = 0; i < addresses; ++i) {
    result->addresses[i] = cursor;
    memcpy(cursor, source->h_addr_list[i], length);
    cursor += length;
  }
  result->addresses[addresses] = nullptr;
  result->length = length;
  return HostError::kOk;
}

bool CopyLegacyService(const servent* source, LegacyService* result) {
  if (source == nullptr) return false;
  if (source->s_name == nullptr || source->s_proto == nullptr) return false;
  const size_t aliases = LegacyCount(source->s_aliases);
  if (aliases > SIZE_MAX / sizeof(char*) - 1) { errno = EOVERFLOW; return false; }
  size_t bytes = (aliases + 1) * sizeof(char*);
  if (!LegacySize(strlen(source->s_name) + 1, &bytes)
      || !LegacySize(strlen(source->s_proto) + 1, &bytes)) return false;
  for (size_t i = 0; i < aliases; ++i) {
    if (!LegacySize(strlen(source->s_aliases[i]) + 1, &bytes)) return false;
  }
  result->storage.reset(static_cast<char*>(malloc(bytes)));
  if (!result->storage) { errno = ENOMEM; return false; }
  result->aliases = reinterpret_cast<char**>(result->storage.get());
  char* cursor = reinterpret_cast<char*>(result->aliases + aliases + 1);
  result->name = CopyLegacyString(source->s_name, &cursor);
  result->protocol = CopyLegacyString(source->s_proto, &cursor);
  result->port = static_cast<uint16_t>(source->s_port);
  for (size_t i = 0; i < aliases; ++i) {
    result->aliases[i] = CopyLegacyString(source->s_aliases[i], &cursor);
  }
  result->aliases[aliases] = nullptr;
  return true;
}

GaiError FromWinGai(int error) {
  switch (error) {
    case 0: return GaiError::kOk;
    case name_resolution::kOverflow: return GaiError::kOverflow;
    case WSATRY_AGAIN: return GaiError::kAgain;
    case WSAEINVAL: return GaiError::kBadFlags;
    case WSANO_RECOVERY: return GaiError::kFail;
    case WSAEAFNOSUPPORT: return GaiError::kFamily;
    case WSA_NOT_ENOUGH_MEMORY: return GaiError::kMemory;
    case WSAHOST_NOT_FOUND: return GaiError::kNoName;
    case WSANO_DATA: return GaiError::kNoData;
    case WSATYPE_NOT_FOUND: return GaiError::kService;
    case WSAESOCKTNOSUPPORT: return GaiError::kSocktype;
    default: errno = ErrnoFromWsa(error); return GaiError::kSystem;
  }
}

int ToWinAiFlags(int flags) {
  int result = 0;
  if (flags & kAiPassive) result |= AI_PASSIVE;
  if (flags & kAiCanonName) result |= AI_CANONNAME;
  if (flags & kAiNumericHost) result |= AI_NUMERICHOST;
  if (flags & kAiNumericServ) result |= AI_NUMERICSERV;
  if (flags & kAiV4Mapped) result |= AI_V4MAPPED;
  if (flags & kAiAll) result |= AI_ALL;
  if (flags & kAiAddrConfig) result |= AI_ADDRCONFIG;
  return result;
}

}  // namespace

namespace {
template<size_t N> bool ResolverText(const char* source, std::array<char, N>* destination) {
  if (!source) return true;
  const size_t size = strnlen(source, N);
  if (size == N) return false;
  memcpy(destination->data(), source, size + 1); return true;
}
bool ExecuteNameQuery(const name_resolution::Request& request, name_resolution::Reply* reply, bool network) {
  if (network && BrokeredNameResolutionAvailable()) {
    if (!binder_endpoint::ResolveName(request, reply)) { errno = EIO; return false; }
  } else name_resolution::Execute(request, reply);
  return true;
}
HostError BrokeredLegacyHost(const name_resolution::Request& request, LegacyHost* result) {
  auto reply = std::make_unique<name_resolution::Reply>();
  if (!ExecuteNameQuery(request, reply.get(), true)) return HostError::kInternal;
  if (reply->error == name_resolution::kOverflow) { errno = EOVERFLOW; return HostError::kInternal; }
  if (reply->error) return FromLegacyError(reply->error);
  if (!reply->count) return HostError::kNoData;
  std::array<char*, name_resolution::kAliases + 1> aliases{};
  std::array<char*, name_resolution::kResults + 1> addresses{};
  for (uint32_t i = 0; i < reply->alias_count; ++i) {
    if (!name_resolution::Text(reply->aliases[i])) return HostError::kNoRecovery;
    aliases[i] = reply->aliases[i].data();
  }
  const int family = reply->entries[0].family;
  const int length = family == AF_INET ? 4 : family == AF_INET6 ? 16 : 0;
  if (!length) return HostError::kNoRecovery;
  for (uint32_t i = 0; i < reply->count; ++i) {
    if (reply->entries[i].family != family || reply->entries[i].address_size != static_cast<uint32_t>(length))
      return HostError::kNoRecovery;
    addresses[i] = reinterpret_cast<char*>(&reply->entries[i].address);
  }
  hostent host{reply->host.data(), aliases.data(), static_cast<short>(family), static_cast<short>(length), addresses.data()};
  return CopyLegacyHost(&host, result);
}
}  // namespace
bool BrokeredNameResolutionAvailable() {
  return binder_endpoint::UsesProtectedNetwork() &&
      name_resolution::RequiresBrokerForProcess(GetCurrentProcess());
}
HostError LegacyHostByName(const char* name, LegacyHost* result) {
  if (!Startup()) return HostError::kInternal;
  unsigned char numeric[16];
  if (!BrokeredNameResolutionAvailable() || Pton(Family::kInet, name, numeric) == 1 || Pton(Family::kInet6, name, numeric) == 1)
    return CopyLegacyHost(Api().gethostbyname(name), result);
  name_resolution::Request request{}; request.kind = name_resolution::Kind::kHostName; request.node_present = 1;
  if (!ResolverText(name, &request.node)) { errno = EOVERFLOW; return HostError::kInternal; }
  return BrokeredLegacyHost(request, result);
}
HostError LegacyHostByAddress(const void* address, size_t length, Family family, LegacyHost* result) {
  if (!Startup()) return HostError::kInternal;
  if (!BrokeredNameResolutionAvailable()) return CopyLegacyHost(Api().gethostbyaddr(static_cast<const char*>(address),
      static_cast<int>(length), ToWinFamily(family)), result);
  name_resolution::Request request{}; request.kind = name_resolution::Kind::kHostAddress;
  request.family = ToWinFamily(family); request.address_size = static_cast<uint32_t>(length);
  if (length > sizeof(request.address)) { errno = EINVAL; return HostError::kInternal; }
  memcpy(&request.address, address, length);
  return BrokeredLegacyHost(request, result);
}

bool LegacyServiceByName(const char* name, const char* protocol, LegacyService* result) {
  if (!Startup()) return false;
  return CopyLegacyService(Api().getservbyname(name, protocol), result);
}

bool LegacyServiceByPort(int port, const char* protocol, LegacyService* result) {
  if (!Startup()) return false;
  return CopyLegacyService(Api().getservbyport(port, protocol), result);
}

GaiError Resolve(const char* node, const char* service, const AddrInfo* hints,
                 std::vector<AddrInfo>* results, uint32_t ifindex) {
  if (!Startup()) return GaiError::kSystem;
  if (ifindex == UINT32_MAX) ifindex = ProcessInterface();
  if (ifindex && ValidateInterface(ifindex)) return GaiError::kSystem;
  name_resolution::Request request{}; request.kind = name_resolution::Kind::kForward;
  request.node_present = node != nullptr; request.service_present = service != nullptr;
  request.hints_present = hints != nullptr; request.interface_index = ifindex;
  if (!ResolverText(node, &request.node) || !ResolverText(service, &request.service)) return GaiError::kOverflow;
  if (hints) {
    request.flags = ToWinAiFlags(hints->flags); request.family = ToWinFamily(hints->family);
    if (request.family < 0) return GaiError::kFamily;
    request.type = hints->type == Type::kOther ? 0 : ToWinType(hints->type); request.protocol = hints->protocol;
  }
  unsigned char numeric[16];
  const bool network = node && !(hints && (hints->flags & kAiNumericHost)) &&
      Pton(Family::kInet, node, numeric) != 1 && Pton(Family::kInet6, node, numeric) != 1;
  auto reply = std::make_unique<name_resolution::Reply>();
  if (!ExecuteNameQuery(request, reply.get(), network)) return GaiError::kSystem;
  if (reply->error) return FromWinGai(reply->error);
  for (uint32_t i = 0; i < reply->count; ++i) {
    const auto& entry = reply->entries[i];
    const int size = entry.family == AF_INET ? sizeof(sockaddr_in) : entry.family == AF_INET6 ? sizeof(sockaddr_in6) : 0;
    if (!size || entry.address_size != static_cast<uint32_t>(size) || !name_resolution::Text(entry.canonical))
      return errno = EIO, GaiError::kSystem;
    AddrInfo info; info.flags = hints ? hints->flags : 0; info.family = FromWinFamily(entry.family);
    info.type = FromWinType(entry.type); info.protocol = entry.protocol;
    FromWin(reinterpret_cast<const sockaddr*>(&entry.address), size, &info.address);
    info.canonname = entry.canonical.data(); results->push_back(std::move(info));
  }
  return results->empty() ? GaiError::kNoData : GaiError::kOk;
}
GaiError ReverseResolve(const Address& address, char* host, size_t host_len, char* serv,
                       size_t serv_len, int flags) {
  if (!Startup()) return GaiError::kSystem;
  name_resolution::Request request{}; request.kind = name_resolution::Kind::kReverse;
  sockaddr_storage native{}; int size = 0;
  if (!ToWin(address, &native, &size)) return GaiError::kFamily;
  memcpy(&request.address, &native, static_cast<size_t>(size)); request.address_size = static_cast<uint32_t>(size);
  request.node_present = host != nullptr; request.service_present = serv != nullptr;
  if (flags & kNiNumericHost) request.flags |= NI_NUMERICHOST;
  if (flags & kNiNumericServ) request.flags |= NI_NUMERICSERV;
  if (flags & kNiNoFqdn) request.flags |= NI_NOFQDN;
  if (flags & kNiNameReqd) request.flags |= NI_NAMEREQD;
  if (flags & kNiDgram) request.flags |= NI_DGRAM;
  auto reply = std::make_unique<name_resolution::Reply>();
  if (!ExecuteNameQuery(request, reply.get(), host && !(flags & kNiNumericHost))) return GaiError::kSystem;
  if (reply->error) return FromWinGai(reply->error);
  if ((host && strlen(reply->host.data()) >= host_len) || (serv && strlen(reply->service.data()) >= serv_len)) return GaiError::kOverflow;
  if (host) strcpy(host, reply->host.data());
  if (serv) strcpy(serv, reply->service.data());
  return GaiError::kOk;
}

int Pton(Family family, const char* text, void* out) {
  int win_family = family == Family::kInet ? AF_INET : family == Family::kInet6 ? AF_INET6 : -1;
  if (win_family < 0) return errno = EAFNOSUPPORT, -1;
  return Api().inet_pton(win_family, text, out);
}

bool Ntop(Family family, const void* in, char* out, size_t out_len) {
  int win_family = family == Family::kInet ? AF_INET : family == Family::kInet6 ? AF_INET6 : -1;
  if (win_family < 0) return errno = EAFNOSUPPORT, false;
  if (Api().inet_ntop(win_family, in, out, out_len) == nullptr) return errno = ENOSPC, false;
  return true;
}

// --- interfaces -------------------------------------------------------------

bool ListInterfaces(std::vector<Interface>* interfaces) {
  ULONG size = 16 * 1024;
  std::vector<unsigned char> buffer;
  ULONG rc;
  do {
    buffer.resize(size);
    rc = GetAdaptersAddresses(AF_UNSPEC,
                              GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                  GAA_FLAG_SKIP_DNS_SERVER,
                              nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()),
                              &size);
  } while (rc == ERROR_BUFFER_OVERFLOW);
  if (rc == ERROR_NO_DATA) return true;
  if (rc != ERROR_SUCCESS) return errno = ENOBUFS, false;
  for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); a != nullptr;
       a = a->Next) {
    Interface iface;
    char name[IF_MAX_STRING_SIZE + 1];
    if (ConvertInterfaceLuidToNameA(&a->Luid, name, sizeof(name)) != NO_ERROR) continue;
    iface.name = name;
    iface.index = a->IfIndex != 0 ? a->IfIndex : a->Ipv6IfIndex;
    iface.mtu = a->Mtu;
    if (a->OperStatus == IfOperStatusUp) iface.flags |= kIfUp | kIfRunning;
    if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) iface.flags |= kIfLoopback;
    if ((a->Flags & IP_ADAPTER_NO_MULTICAST) == 0) iface.flags |= kIfMulticast;
    if (a->IfType == IF_TYPE_ETHERNET_CSMACD || a->IfType == IF_TYPE_IEEE80211) {
      iface.flags |= kIfBroadcast;
    }
    if (a->IfType == IF_TYPE_PPP || a->IfType == IF_TYPE_TUNNEL) iface.flags |= kIfPointToPoint;
    iface.hardware_len = a->PhysicalAddressLength <= sizeof(iface.hardware)
                             ? a->PhysicalAddressLength : 0;
    memcpy(iface.hardware, a->PhysicalAddress, iface.hardware_len);
    for (auto* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
      InterfaceAddress address;
      FromWin(u->Address.lpSockaddr, u->Address.iSockaddrLength, &address.address);
      address.prefix_len = u->OnLinkPrefixLength;
      if (address.address.family != Family::kOther) iface.addresses.push_back(address);
    }
    interfaces->push_back(std::move(iface));
  }
  return true;
}

}  // namespace gesher::ws

// The fork set (gesher/fork.h); absent where a host test compiles this file alone.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif
#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h): the local IPv4 address cache recvmsg's IP_PKTINFO reads.
GESHER_FORK_LOCK(gesher::kForkOrderLeaf, std::mutex, gesher::ws::LocalAddressCache().mutex);
#endif
