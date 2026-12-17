// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Included in the relay's native owner: UDP shares its fork gate, worker/module
// lifetime and global host-session limit, but never its byte-stream semantics.
namespace {
constexpr uint32_t kUdpPayload = 65535, kUdpPackets = 32, kUdpBytes = 262144;
constexpr uint32_t kLocalBytes = 524288, kLocalPayload = 425984 - 32;
enum UdpKind : uint32_t { kUdpReady = 1, kUdpCommand, kUdpAck, kUdpStatus };
struct UdpHeader {
  uint32_t kind = 0, sequence = 0, operation = 0, flags = 0;
  int32_t error = 0, value = 0;
  Endpoint local{}, peer{};
  uint32_t interface_index = 0, size = 0;
  uint32_t readable = 0, packets = 0, status = 0;
  int32_t pending_error = 0;
  uint64_t handle = 0;
  uint32_t local_kind = 0;
  LocalCredentials credentials;
  LocalRights rights;
  uint32_t boundary = 0, reserved = 0;
};
static_assert(sizeof(UdpHeader) == 160);
struct UdpFrame { UdpHeader header; std::array<std::byte, kLocalPayload> data{}; };
bool UdpEndpoint(const Endpoint& endpoint, bool empty = false) {
  if (!endpoint.family) return empty && SourceEmpty(endpoint);
  return !endpoint.reserved && (endpoint.family == 4
      ? !endpoint.scope && BytesZero(endpoint.address + 4, 12) : endpoint.family == 6);
}
bool UdpHeaderValid(const UdpHeader& h) {
  if (h.kind < kUdpReady || h.kind > kUdpStatus || h.size > kLocalPayload ||
      !UdpEndpoint(h.local, true) || !UdpEndpoint(h.peer, true) ||
      (h.error && !WsaError(h.error)) || (h.pending_error && !WsaError(h.pending_error)) ||
      h.readable > kLocalBytes || h.packets > kUdpPackets || h.status > 127 || h.local_kind > 3 ||
      h.rights.count > 253 || h.rights.reserved || h.reserved || h.boundary > 1 ||
      (h.rights.count ? !(h.rights.value[0] | h.rights.value[1]) : h.rights.value[0] || h.rights.value[1])) return false;
  if (h.kind == kUdpCommand)
    return h.sequence && h.operation >= 1 && h.operation <= static_cast<uint32_t>(DatagramOperation::kClose) &&
        (!h.handle || (h.operation == static_cast<uint32_t>(DatagramOperation::kAccept) && h.handle <= INTPTR_MAX)) &&
        !h.local_kind && !h.boundary &&
        ((!h.credentials.pid && !h.credentials.uid && !h.credentials.gid) ||
         (h.operation == static_cast<uint32_t>(DatagramOperation::kReceive) && (h.flags & 4) && h.credentials.pid > 0)) &&
        (!h.rights.count || h.operation == static_cast<uint32_t>(DatagramOperation::kSend)) &&
        !h.error && !h.pending_error && !h.readable && !h.packets && !h.status && (h.operation == static_cast<uint32_t>(DatagramOperation::kSend) || !h.size);
  return h.kind == kUdpAck || !h.size;
}
// A transaction can require several pipe-buffer turns. A normal Sleep(1)
// may take a full Windows timer tick on every turn. Poll briefly at higher
// resolution after progress, without changing the system timer resolution.
struct TransactionWait {
  PipeOwner timer{CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_MODIFY_STATE | SYNCHRONIZE)};
  unsigned remaining = 0;
  void Active() { remaining = 8; }
  void Pause() {
    if (remaining && timer.value) {
      --remaining;
      LARGE_INTEGER due{};
      due.QuadPart = -10000;  // 1 ms
      if (SetWaitableTimer(timer.value, &due, 0, nullptr, nullptr, FALSE) &&
          WaitForSingleObject(timer.value, kPollMs) != WAIT_FAILED) return;
    }
    Sleep(kPollMs);
  }
};
struct UdpChannel {
  explicit UdpChannel(HANDLE p) : pipe(p) {}
  HANDLE pipe;
  UdpFrame incoming, outgoing;
  size_t read = 0, written = 0;
  bool received = false, sending = false;
  bool Transfer(UdpFrame& frame, size_t end, size_t* at, bool write, bool* progress) {
    DWORD moved = 0;
    auto* bytes = reinterpret_cast<std::byte*>(&frame);
    const DWORD count = static_cast<DWORD>(std::min<size_t>(2048, end - *at));
    const BOOL ok = write ? WriteFile(pipe, bytes + *at, count, &moved, nullptr)
                         : ReadFile(pipe, bytes + *at, count, &moved, nullptr);
    if (!ok) return GetLastError() == ERROR_NO_DATA;
    *at += moved;
    *progress |= moved != 0;
    return true;
  }
  bool Step(bool* progress) {
    if (sending) {
      const size_t end = sizeof(UdpHeader) + outgoing.header.size;
      if (!Transfer(outgoing, end, &written, true, progress)) return false;
      if (written == end) sending = false;
    }
    if (received) return true;
    if (read < sizeof(UdpHeader)) {
      if (!Transfer(incoming, sizeof(UdpHeader), &read, false, progress)) return false;
      if (read != sizeof(UdpHeader)) return true;
      if (!UdpHeaderValid(incoming.header)) return false;
    }
    const size_t end = sizeof(UdpHeader) + incoming.header.size;
    if (read < end && !Transfer(incoming, end, &read, false, progress)) return false;
    received = read == end;
    return true;
  }
  void Pop() { read = 0; received = false; }
  void Offer(UdpHeader header, std::span<const std::byte> bytes = {}) {
    outgoing.header = header;
    outgoing.header.size = static_cast<uint32_t>(bytes.size());
    if (!bytes.empty()) std::memcpy(outgoing.data.data(), bytes.data(), bytes.size());
    written = 0; sending = true;
  }
};
Endpoint UdpName(const sockaddr_storage& native, int size) {
  Endpoint endpoint;
  if (native.ss_family == AF_INET && size >= static_cast<int>(sizeof(sockaddr_in))) {
    const auto& ip = reinterpret_cast<const sockaddr_in&>(native);
    endpoint.family = 4; endpoint.port = Net().ntohs(ip.sin_port);
    std::memcpy(endpoint.address, &ip.sin_addr, 4);
  } else if (native.ss_family == AF_INET6 && size >= static_cast<int>(sizeof(sockaddr_in6))) {
    const auto& ip = reinterpret_cast<const sockaddr_in6&>(native);
    endpoint.family = 6; endpoint.port = Net().ntohs(ip.sin6_port); endpoint.scope = ip.sin6_scope_id;
    std::memcpy(endpoint.address, &ip.sin6_addr, 16);
  }
  return endpoint;
}
int UdpOption(SOCKET socket, DatagramOption option, bool set, int32_t* value) {
  int level = SOL_SOCKET, name = 0;
  switch (option) {
    case DatagramOption::kBroadcast: name = SO_BROADCAST; break;
    case DatagramOption::kReceiveBuffer: name = SO_RCVBUF; break;
    case DatagramOption::kSendBuffer: name = SO_SNDBUF; break;
    case DatagramOption::kIpTtl: level = IPPROTO_IP; name = IP_TTL; break;
    case DatagramOption::kIpTos: level = IPPROTO_IP; name = IP_TOS; break;
    case DatagramOption::kIpv6Only: level = IPPROTO_IPV6; name = IPV6_V6ONLY; break;
    case DatagramOption::kIpv6Hops: level = IPPROTO_IPV6; name = IPV6_UNICAST_HOPS; break;
    case DatagramOption::kIpv6TrafficClass: level = IPPROTO_IPV6; name = IPV6_TCLASS; break;
    case DatagramOption::kError: if (set) return WSAEINVAL; name = SO_ERROR; break;
    case DatagramOption::kMulticastIf: level = IPPROTO_IP; name = IP_MULTICAST_IF; break;
    case DatagramOption::kMulticastTtl: level = IPPROTO_IP; name = IP_MULTICAST_TTL; break;
    case DatagramOption::kMulticastLoop: level = IPPROTO_IP; name = IP_MULTICAST_LOOP; break;
    case DatagramOption::kIpv6MulticastIf: level = IPPROTO_IPV6; name = IPV6_MULTICAST_IF; break;
    case DatagramOption::kIpv6MulticastHops: level = IPPROTO_IPV6; name = IPV6_MULTICAST_HOPS; break;
    case DatagramOption::kIpv6MulticastLoop: level = IPPROTO_IPV6; name = IPV6_MULTICAST_LOOP; break;
    case DatagramOption::kNoDelay: level = IPPROTO_TCP; name = TCP_NODELAY; break;
    case DatagramOption::kKeepAlive: name = SO_KEEPALIVE; break;
    case DatagramOption::kOobInline: name = SO_OOBINLINE; break;
    case DatagramOption::kDontRoute: name = SO_DONTROUTE; break;
    case DatagramOption::kReceiveLowWater: name = SO_RCVLOWAT; break;
    case DatagramOption::kSendLowWater: name = SO_SNDLOWAT; break;
    case DatagramOption::kKeepIdle: level = IPPROTO_TCP; name = TCP_KEEPIDLE; break;
    case DatagramOption::kKeepInterval: level = IPPROTO_TCP; name = TCP_KEEPINTVL; break;
    case DatagramOption::kKeepCount: level = IPPROTO_TCP; name = TCP_KEEPCNT; break;
    case DatagramOption::kAcceptConnection: if (set) return WSAENOPROTOOPT; name = SO_ACCEPTCONN; break;
    default: return WSAENOPROTOOPT;
  }
  if (set && Net().setsockopt(socket, level, name, reinterpret_cast<const char*>(value), sizeof(*value)) != 0)
    return WSAGetLastError();
  *value = 0;
  int size = sizeof(*value);
  if (Net().getsockopt(socket, level, name, reinterpret_cast<char*>(value), &size) != 0)
    return WSAGetLastError();
  const bool boolean = option == DatagramOption::kBroadcast || option == DatagramOption::kNoDelay ||
      option == DatagramOption::kKeepAlive || option == DatagramOption::kOobInline ||
      option == DatagramOption::kDontRoute || option == DatagramOption::kIpv6Only ||
      option == DatagramOption::kMulticastLoop || option == DatagramOption::kIpv6MulticastLoop ||
      option == DatagramOption::kAcceptConnection;
  return size == sizeof(*value) || (size == 1 && boolean) ? 0 : WSAEINVAL;
}
int UdpInterface(SOCKET socket, uint32_t family, uint32_t index) {
  if (index) return SelectInterface(socket, family, index);
  DWORD zero = 0, v6only = 1;
  int size = sizeof(v6only);
  if (family == 6 && Net().getsockopt(socket, IPPROTO_IPV6, IPV6_V6ONLY,
      reinterpret_cast<char*>(&v6only), &size) != 0) return WSAGetLastError();
  if ((family == 4 || !v6only) && Net().setsockopt(socket, IPPROTO_IP, IP_UNICAST_IF,
      reinterpret_cast<const char*>(&zero), sizeof(zero)) != 0) return WSAGetLastError();
  if (family == 6 && Net().setsockopt(socket, IPPROTO_IPV6, IPV6_UNICAST_IF,
      reinterpret_cast<const char*>(&zero), sizeof(zero)) != 0) return WSAGetLastError();
  return 0;
}
}  // namespace

namespace {
// One socket and receive queue per real kernel open object, shared by every
// authenticated holder. A private pipe is only a command/readiness lane.
struct DatagramHost;
struct LocalPair;
void LocalRetire(DatagramHost& host);
void LocalNames(DatagramHost& host, UdpHeader* header);
void LocalPump(DatagramHost& host);
bool LocalExecute(DatagramHost& host, const UdpFrame& command, UdpFrame* response,
    LocalCredentials sender, const LocalRightsHooks& rights);
int PublishAcceptedDatagramHost(HANDLE identity, SOCKET accepted, const DatagramHost& listener);
bool LastDatagramHandle(HANDLE identity);
struct DatagramHost {
  std::mutex mutex;
  HANDLE identity = nullptr;
  std::shared_ptr<const SocketIdentity> identity_owner;
  std::shared_ptr<LocalPair> local;
  uint32_t local_side = 0;
  std::array<uint8_t, 16> installation{};
  SocketOwner socket{INVALID_SOCKET};
  uint32_t family = 0;
  bool stream = false, accepted = false, listening = false, connecting = false, peer_eof = false;
  bool nonblocking = false;
  unsigned lanes = 0;
  ULONGLONG closing_deadline = 0;
  bool startup = false, retired = false, read_shutdown = false, write_shutdown = false;
  int error = 0, asynchronous_error = 0;
  LPFN_WSARECVMSG recvmsg = nullptr;
  std::function<bool()> owner_live;
  std::function<bool(const Endpoint&, bool)> authorize;
  std::function<bool(const Endpoint&)> authorize_incoming;
  std::function<void(const Endpoint&, bool)> observe;
  std::function<void(const Endpoint&, bool)> observe_receiving;
  Endpoint observed, observed4;
  Endpoint receiving, receiving4;
  size_t bytes = 0;
  std::deque<DatagramPacket> packets;
  ~DatagramHost() {
    if (observe && observed.port) observe(observed, false);
    if (observe && observed4.port) observe(observed4, false);
    if (observe_receiving && receiving.port) observe_receiving(receiving, false);
    if (observe_receiving && receiving4.port) observe_receiving(receiving4, false);
    identity_owner.reset(); identity = nullptr;
    if (socket.value != INVALID_SOCKET) { Net().closesocket(socket.value); socket.value = INVALID_SOCKET; }
    if (startup) WSACleanup();
  }
  void Retire() {
    if (local) LocalRetire(*this);
    retired = true; error = WSAEACCES; packets.clear(); bytes = 0;
    UnpublishReceiving();
    if (socket.value != INVALID_SOCKET) {
      // Authority retirement is immediate and cannot be delayed by a guest's
      // positive linger setting. The exact endpoint stops before any reuse.
      linger abort{1, 0}; Net().setsockopt(socket.value, SOL_SOCKET, SO_LINGER,
          reinterpret_cast<const char*>(&abort), sizeof(abort));
      if (!Net().closesocket(socket.value)) socket.value = INVALID_SOCKET;
    }
    if (observe && observed.port) observe(observed, false);
    if (observe && observed4.port) observe(observed4, false);
    observed = {}; observed4 = {};
    if (observe_receiving && receiving.port) observe_receiving(receiving, false);
    if (observe_receiving && receiving4.port) observe_receiving(receiving4, false);
    receiving = {}; receiving4 = {};
  }
  void UnpublishReceiving() {
    if (observe_receiving && receiving.port) observe_receiving(receiving, false);
    if (observe_receiving && receiving4.port) observe_receiving(receiving4, false);
    receiving = {}; receiving4 = {};
  }
  void DiscardBeforeAdmission() {
    // The socket becomes reachable between bind/listen and its WFP ownership
    // transaction. Reject anything queued in that window before acknowledging
    // admission. Implicit UDP binds use this before their first send/connect,
    // so actual replies to that operation cannot be discarded here.
    std::array<char, 65536> discard{};
    for (unsigned count = 0; count < 4096; ++count) {
      if (stream) {
        SOCKET pending = Net().accept(socket.value, nullptr, nullptr);
        if (pending == INVALID_SOCKET) return;
        Net().closesocket(pending);
      } else {
        const int received = Net().recvfrom(socket.value, discard.data(), static_cast<int>(discard.size()), 0, nullptr, nullptr);
        if (received == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) return;
        if (received == SOCKET_ERROR && WSAGetLastError() != WSAEMSGSIZE) return;
      }
    }
    asynchronous_error = WSAENOBUFS; Retire();
  }
  int PrepareImplicitDatagram() {
    if (stream || Name(socket.value, false).port) return 0;
    Endpoint local{}; local.family = family;
    sockaddr_storage address{};
    if (Net().bind(socket.value, reinterpret_cast<sockaddr*>(&address), Pack(local, &address))) return WSAGetLastError();
    UdpHeader ignored{}; Names(&ignored);
    return socket.value == INVALID_SOCKET ? WSAENOBUFS : 0;
  }
  bool Inbound(const Endpoint& peer) const { return authorize_incoming ? authorize_incoming(peer) : authorize(peer, false); }
  bool PeerAllowed(const Endpoint& peer) const { return accepted ? Inbound(peer) : authorize(peer, false); }
  bool ReapLastHolder() {
    if (lanes) return false;  // A normal close commits over this retained lane.
    if (socket.value == INVALID_SOCKET) { if (local) LocalRetire(*this); return true; }
    if (!stream) {
      // UDP has no SO_LINGER. Querying that TCP-only option would leave every
      // last-closed datagram endpoint pinned forever on WSAENOPROTOOPT.
      UnpublishReceiving();
      if (Net().closesocket(socket.value)) return false;
      socket.value = INVALID_SOCKET; Retire(); return true;
    }
    if (!closing_deadline) {
      linger value{}; int size = sizeof(value);
      if (Net().getsockopt(socket.value, SOL_SOCKET, SO_LINGER, reinterpret_cast<char*>(&value), &size)) return false;
      closing_deadline = GetTickCount64() + (value.l_onoff ? static_cast<ULONGLONG>(value.l_linger) * 1000 : 0) + 1;
    }
    // An exited holder cannot wait for close. Let its real nonblocking socket
    // drain in the background, and honor the actual linger deadline before an
    // abort; never drop a SOCKET whose closesocket returned WSAEWOULDBLOCK.
    if (GetTickCount64() >= closing_deadline) {
      linger abort{1, 0}; Net().setsockopt(socket.value, SOL_SOCKET, SO_LINGER,
          reinterpret_cast<const char*>(&abort), sizeof(abort));
    }
    UnpublishReceiving();
    if (Net().closesocket(socket.value)) return false;
    socket.value = INVALID_SOCKET; Retire(); return true;
  }
  void Names(UdpHeader* h, bool addresses = true) {
    if (local) { LocalNames(*this, h); return; }
    if (addresses) {
      h->local = socket.value != INVALID_SOCKET ? Name(socket.value, false) : Endpoint{};
      h->peer = socket.value != INVALID_SOCKET ? Name(socket.value, true) : Endpoint{};
      if (!h->local.family) h->local.family = family;
      if (!Same(h->local, observed)) {
        if (observe && observed.port) observe(observed, false);
        observed = h->local;
        if (observe && observed.port) observe(observed, true);
      }
      Endpoint ipv4;
      if (h->local.family == 6 && h->local.port && BytesZero(h->local.address, 16)) {
        DWORD only = 1; int size = sizeof(only);
        if (!Net().getsockopt(socket.value, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char*>(&only), &size) && !only) {
          ipv4.family = 4; ipv4.port = h->local.port;
        }
      }
      if (!Same(ipv4, observed4)) {
        if (observe && observed4.port) observe(observed4, false);
        observed4 = ipv4;
        if (observe && observed4.port) observe(observed4, true);
      }
      const Endpoint receiver = !stream || listening ? h->local : Endpoint{};
      const Endpoint receiver4 = !stream || listening ? ipv4 : Endpoint{};
      const auto covers = [](const Endpoint& previous, const Endpoint& next) {
        return previous.port && previous.port == next.port && previous.family == next.family &&
            (BytesZero(previous.address, 16) || Same(previous, next));
      };
      const bool newly_reachable = (receiver.port && !covers(receiving, receiver)) ||
          (receiver4.port && !covers(receiving4, receiver4));
      bool receiver_changed = false;
      if (!Same(receiver, receiving)) {
        if (observe_receiving && receiving.port) observe_receiving(receiving, false);
        receiving = receiver;
        if (observe_receiving && receiving.port) observe_receiving(receiving, true);
        receiver_changed = true;
      }
      if (!Same(receiver4, receiving4)) {
        if (observe_receiving && receiving4.port) observe_receiving(receiving4, false);
        receiving4 = receiver4;
        if (observe_receiving && receiving4.port) observe_receiving(receiving4, true);
        receiver_changed = true;
      }
      if (observe_receiving && receiver_changed && newly_reachable) DiscardBeforeAdmission();
    }
    h->packets = static_cast<uint32_t>(packets.size());
    h->readable = stream ? static_cast<uint32_t>(bytes) : packets.empty() ? 0 : static_cast<uint32_t>(packets.front().bytes.size());
    h->pending_error = asynchronous_error;
    h->status = ((read_shutdown || peer_eof) ? 2u : 0u) | (write_shutdown ? 4u : 0u) |
        (listening ? 8u : 0u) | (connecting ? 16u : 0u) |
        ((!stream || Name(socket.value, true).family) ? 32u : 0u) | (nonblocking ? 64u : 0u);
    if (listening) {
      fd_set readable; FD_ZERO(&readable); FD_SET(socket.value, &readable); timeval immediate{};
      h->packets = Net().select(0, &readable, nullptr, nullptr, &immediate) > 0 ? 1 : 0;
    }
    if (!retired && !error && !write_shutdown) {
      fd_set writable; FD_ZERO(&writable); FD_SET(socket.value, &writable); timeval immediate{};
      if (Net().select(0, nullptr, &writable, nullptr, &immediate) > 0) h->status |= 1;
    }
  }
  void Initialize() {
    WSADATA data;
    error = WSAStartup(MAKEWORD(2, 2), &data); startup = !error;
    if (error) return;
    socket.value = WSASocketW(family == 4 ? AF_INET : AF_INET6,
        stream ? SOCK_STREAM : SOCK_DGRAM, stream ? IPPROTO_TCP : IPPROTO_UDP,
        nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    u_long nonblocking = 1; DWORD enabled = 1, disabled = 0, transferred = 0;
    GUID extension = WSAID_WSARECVMSG;
    if (socket.value == INVALID_SOCKET || !Net().ready || Net().ioctlsocket(socket.value, FIONBIO, &nonblocking) != 0 ||
        (family == 6 && Net().setsockopt(socket.value, IPPROTO_IPV6, IPV6_V6ONLY,
            reinterpret_cast<const char*>(&disabled), sizeof(disabled)) != 0) ||
        (!stream && Net().setsockopt(socket.value, IPPROTO_IP, IP_PKTINFO,
            reinterpret_cast<const char*>(&enabled), sizeof(enabled)) != 0) ||
        (!stream && family == 6 && Net().setsockopt(socket.value, IPPROTO_IPV6, IPV6_PKTINFO,
            reinterpret_cast<const char*>(&enabled), sizeof(enabled)) != 0) ||
        (!stream && Net().ioctl(socket.value, SIO_GET_EXTENSION_FUNCTION_POINTER, &extension, sizeof(extension),
            &recvmsg, sizeof(recvmsg), &transferred, nullptr, nullptr) != 0)) error = WSAGetLastError();
    // A real Windows service cannot share this endpoint behind an
    // application-owned registry entry, even if that service set REUSEADDR.
    const BOOL exclusive = TRUE;
    if (!error && Net().setsockopt(socket.value, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
        reinterpret_cast<const char*>(&exclusive), sizeof(exclusive))) error = WSAGetLastError();
  }
  void Pump(bool command = false) {
    if (retired || error) return;
    if (!owner_live || !owner_live()) { Retire(); return; }
    if (local) { LocalPump(*this); return; }
    if (stream) {
      if (connecting) {
        fd_set write, except; FD_ZERO(&write); FD_ZERO(&except);
        FD_SET(socket.value, &write); FD_SET(socket.value, &except); timeval immediate{};
        if (Net().select(0, nullptr, &write, &except, &immediate) > 0) {
          int status = 0, size = sizeof(status);
          if (Net().getsockopt(socket.value, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&status), &size)) status = WSAGetLastError();
          if (status) { asynchronous_error = status; connecting = false; }
          else if (Name(socket.value, true).family) connecting = false;
        }
      }
      if (listening || connecting || peer_eof || read_shutdown || bytes >= kUdpBytes) return;
      // Empty polling turns need no route or interface queries. Keep the
      // full checks before every command, receive, EOF or socket error.
      if (!command) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(socket.value, &readable);
        timeval immediate{};
        if (Net().select(0, &readable, nullptr, nullptr, &immediate) == 0) return;
      }
      const auto peer = Name(socket.value, true), local = Name(socket.value, false);
      if (!peer.family) return;
      if (!PeerAllowed(peer) || !authorize(local, true)) { Retire(); return; }
      std::array<std::byte, kUdpPayload> payload;
      while (packets.size() < kUdpPackets && bytes < kUdpBytes) {
        const int capacity = static_cast<int>(std::min<size_t>(payload.size(), kUdpBytes - bytes));
        const int count = Net().recv(socket.value, reinterpret_cast<char*>(payload.data()), capacity, 0);
        if (count == 0) { peer_eof = true; break; }
        if (count < 0) { const int failure = WSAGetLastError(); if (failure != WSAEWOULDBLOCK) asynchronous_error = failure; break; }
        if (!owner_live()) { Retire(); return; }
        DatagramPacket part; part.peer = peer; part.local = local;
        part.bytes.assign(payload.begin(), payload.begin() + count); bytes += count; packets.push_back(std::move(part));
      }
      return;
    }
    if (read_shutdown) return;
    std::array<std::byte, kUdpPayload> payload;
    for (unsigned iteration = 0; iteration < kUdpPackets && packets.size() < kUdpPackets &&
        kUdpBytes - bytes >= kUdpPayload; ++iteration) {
      sockaddr_storage source{}; std::array<char, 256> control{};
      WSABUF buffer{static_cast<ULONG>(payload.size()), reinterpret_cast<char*>(payload.data())};
      WSAMSG message{}; message.name = reinterpret_cast<sockaddr*>(&source); message.namelen = sizeof(source);
      message.lpBuffers = &buffer; message.dwBufferCount = 1;
      message.Control = {static_cast<ULONG>(control.size()), control.data()};
      DWORD received = 0;
      if (recvmsg(socket.value, &message, &received, nullptr, nullptr)) {
        const int failure = WSAGetLastError();
        if (failure != WSAEWOULDBLOCK && failure != WSAEINVAL) asynchronous_error = failure;
        break;
      }
      DatagramPacket packet;
      packet.peer = UdpName(source, message.namelen); packet.local = Name(socket.value, false);
      for (auto* c = WSA_CMSG_FIRSTHDR(&message); c; c = WSA_CMSG_NXTHDR(&message, c)) {
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO && c->cmsg_len >= WSA_CMSG_LEN(sizeof(IN_PKTINFO))) {
          const auto* info = reinterpret_cast<const IN_PKTINFO*>(WSA_CMSG_DATA(c));
          packet.local.family = 4; packet.local.scope = 0; std::memset(packet.local.address, 0, 16);
          std::memcpy(packet.local.address, &info->ipi_addr, 4); packet.interface_index = info->ipi_ifindex;
        } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO && c->cmsg_len >= WSA_CMSG_LEN(sizeof(IN6_PKTINFO))) {
          const auto* info = reinterpret_cast<const IN6_PKTINFO*>(WSA_CMSG_DATA(c));
          packet.local.family = 6; std::memcpy(packet.local.address, &info->ipi6_addr, 16);
          packet.interface_index = info->ipi6_ifindex;
        }
      }
      if (!UdpEndpoint(packet.peer) || !UdpEndpoint(packet.local) || received > kUdpPayload || (message.dwFlags & MSG_TRUNC)) {
        Retire(); return;
      }
      if (!owner_live()) { Retire(); return; }
      if (!Inbound(packet.peer) || !authorize(packet.local, true)) continue;
      packet.bytes.assign(payload.begin(), payload.begin() + received);
      bytes += received; packets.push_back(std::move(packet));
    }
  }
  bool Execute(const UdpFrame& command, UdpFrame* response,
      const std::function<HANDLE(uintptr_t)>& duplicate_placeholder,
      LocalCredentials sender, const LocalRightsHooks& rights) {
    if (local) return LocalExecute(*this, command, response, sender, rights);
    if (command.header.rights.count || command.header.size > kUdpPayload) return false;
    const auto& h = command.header;
    auto& ack = response->header;
    ack = {}; ack.kind = kUdpAck; ack.sequence = h.sequence; ack.operation = h.operation;
    const auto operation = static_cast<DatagramOperation>(h.operation);
    sockaddr_storage address{};
    const Endpoint current_peer = Name(socket.value, true);
    if (operation == DatagramOperation::kSend) {
      const Endpoint target = stream ? current_peer : h.peer.family ? h.peer : current_peer;
      if (h.flags > 1 || h.local.family || h.interface_index || h.value) return false;
      if (!target.family || !target.port) ack.error = stream ? WSAENOTCONN : WSAEDESTADDRREQ;
      else if (!(stream ? PeerAllowed(target) : authorize(target, false))) ack.error = WSAEACCES;
      else if (!stream && (ack.error = PrepareImplicitDatagram()) != 0) {}
      else {
        const int length = Pack(target, &address);
        const int sent = stream ? Net().send(socket.value, reinterpret_cast<const char*>(command.data.data()),
            static_cast<int>(h.size), h.flags ? MSG_DONTROUTE : 0) :
            Net().sendto(socket.value, reinterpret_cast<const char*>(command.data.data()),
            static_cast<int>(h.size), h.flags ? MSG_DONTROUTE : 0, reinterpret_cast<sockaddr*>(&address), length);
        if (sent == SOCKET_ERROR) ack.error = WSAGetLastError();
        else if (!stream && sent != static_cast<int>(h.size)) ack.error = WSAEMSGSIZE;
        else ack.value = sent;
      }
    } else if (operation == DatagramOperation::kBind) {
      if (h.flags || h.peer.family || h.interface_index || h.value || !h.local.family) return false;
      if (!authorize(h.local, true)) ack.error = WSAEACCES;
      else if (Net().bind(socket.value, reinterpret_cast<sockaddr*>(&address), Pack(h.local, &address))) ack.error = WSAGetLastError();
    } else if (operation == DatagramOperation::kConnect) {
      if (h.flags || h.local.family || h.interface_index || h.value) return false;
      if (h.peer.family && !authorize(h.peer, false)) ack.error = WSAEACCES;
      else if (!stream && h.peer.family && (ack.error = PrepareImplicitDatagram()) != 0) {}
      else {
        int size = sizeof(sockaddr);
        if (h.peer.family) size = Pack(h.peer, &address); else address.ss_family = AF_UNSPEC;
        if (Net().connect(socket.value, reinterpret_cast<sockaddr*>(&address), size)) {
          ack.error = WSAGetLastError();
          if (stream && ack.error == WSAEWOULDBLOCK) connecting = true;
        } else { connecting = false; peer_eof = false; }
      }
    } else if (operation == DatagramOperation::kShutdown) {
      if (!h.flags || h.flags > 3 || h.local.family || h.peer.family || h.interface_index || h.value) return false;
      const int how = h.flags == 3 ? SD_BOTH : h.flags == 1 ? SD_RECEIVE : SD_SEND;
      if (Net().shutdown(socket.value, how)) ack.error = WSAGetLastError();
      else {
        read_shutdown |= (h.flags & 1) != 0; write_shutdown |= (h.flags & 2) != 0;
        if (read_shutdown) { packets.clear(); bytes = 0; }
      }
    } else if (operation == DatagramOperation::kOption) {
      if (h.flags > 1 || h.local.family || h.peer.family || (!h.flags && h.value)) return false;
      ack.value = h.value;
      if (!h.flags && h.interface_index == static_cast<uint32_t>(DatagramOption::kError) && asynchronous_error) {
        ack.value = asynchronous_error; asynchronous_error = 0;
      } else ack.error = UdpOption(socket.value, static_cast<DatagramOption>(h.interface_index), h.flags != 0, &ack.value);
    } else if (operation == DatagramOperation::kInterface) {
      if (h.flags > 1 || h.local.family || h.peer.family || h.value || (!h.flags && h.interface_index)) return false;
      if (h.flags && current_peer.family) ack.error = WSAEISCONN;
      if (h.flags && !ack.error) ack.error = UdpInterface(socket.value, family, h.interface_index);
      DWORD index = 0; int size = sizeof(index);
      const int level = family == 4 ? IPPROTO_IP : IPPROTO_IPV6;
      const int option = family == 4 ? IP_UNICAST_IF : IPV6_UNICAST_IF;
      if (!ack.error && Net().getsockopt(socket.value, level, option, reinterpret_cast<char*>(&index), &size)) ack.error = WSAGetLastError();
      ack.interface_index = index;
    } else if (operation == DatagramOperation::kMembership) {
      if (h.flags > 3 || h.value || !h.peer.family || h.peer.port || h.local.port ||
          (((h.flags & 2) != 0) != (h.local.family != 0)) || (h.local.family && h.local.family != h.peer.family)) return false;
      if (!authorize(h.peer, false) || (h.local.family && !authorize(h.local, false))) ack.error = WSAEACCES;
      else {
        const bool join = (h.flags & 1) != 0;
        const int level = h.peer.family == 4 ? IPPROTO_IP : IPPROTO_IPV6;
        int result;
        if (h.local.family) {
          GROUP_SOURCE_REQ membership{}; membership.gsr_interface = h.interface_index;
          Pack(h.peer, &membership.gsr_group); Pack(h.local, &membership.gsr_source);
          result = Net().setsockopt(socket.value, level, join ? MCAST_JOIN_SOURCE_GROUP : MCAST_LEAVE_SOURCE_GROUP,
              reinterpret_cast<const char*>(&membership), sizeof(membership));
        } else {
          GROUP_REQ membership{}; membership.gr_interface = h.interface_index;
          Pack(h.peer, &membership.gr_group);
          result = Net().setsockopt(socket.value, level, join ? MCAST_JOIN_GROUP : MCAST_LEAVE_GROUP,
              reinterpret_cast<const char*>(&membership), sizeof(membership));
        }
        if (result) ack.error = WSAGetLastError();
      }
    } else if (operation == DatagramOperation::kReceive) {
      if (h.flags > 1 || h.local.family || h.peer.family || h.interface_index || h.value < 0 ||
          static_cast<uint32_t>(h.value) > kUdpPayload) return false;
      if (stream && !current_peer.family && !connecting) ack.error = WSAENOTCONN;
      else if (asynchronous_error) { ack.error = asynchronous_error; asynchronous_error = 0; }
      else if (stream && !h.value) { /* A zero-byte stream read consumes no data. */ }
      else {
        // Recheck queued packets under the creating owner's current policy.
        while (!packets.empty() && (!(stream ? PeerAllowed(packets.front().peer) : Inbound(packets.front().peer)) || !authorize(packets.front().local, true))) {
          bytes -= packets.front().bytes.size(); packets.pop_front();
        }
        if (packets.empty()) { if (!read_shutdown && !peer_eof) ack.error = WSAEWOULDBLOCK; }
        else if (stream) {
          ack.local = Name(socket.value, false); ack.peer = current_peer;
          size_t remaining = static_cast<size_t>(h.value), copied = 0;
          for (const auto& part : packets) {
            const size_t size = std::min(remaining, part.bytes.size() - part.offset);
            if (size) std::memcpy(response->data.data() + copied, part.bytes.data() + part.offset, size);
            copied += size; remaining -= size;
            if (!remaining) break;
          }
          ack.size = static_cast<uint32_t>(copied);
          if (!h.flags) {
            bytes -= copied;
            while (copied) {
              auto& part = packets.front();
              const size_t available = part.bytes.size() - part.offset;
              if (copied >= available) { copied -= available; packets.pop_front(); }
              else { part.offset += copied; copied = 0; }
            }
          }
        }
        else {
          const auto& packet = packets.front();
          ack.local = packet.local; ack.peer = packet.peer; ack.interface_index = packet.interface_index;
          ack.size = static_cast<uint32_t>(packet.bytes.size());
          if (ack.size) std::memcpy(response->data.data(), packet.bytes.data(), ack.size);
          if (!h.flags) { bytes -= packet.bytes.size(); packets.pop_front(); }
        }
      }
    } else if (operation == DatagramOperation::kListen) {
      if (h.flags || h.local.family || h.peer.family || h.interface_index || h.handle || !stream) return false;
      if (Net().listen(socket.value, h.value)) ack.error = WSAGetLastError();
      else listening = true;
    } else if (operation == DatagramOperation::kAccept) {
      if (h.flags || h.local.family || h.peer.family || h.interface_index || h.value || !h.handle || !stream) return false;
      if (!listening) ack.error = WSAEINVAL;
      else if (!duplicate_placeholder) ack.error = WSAEACCES;
      else {
        PipeOwner target{duplicate_placeholder(static_cast<uintptr_t>(h.handle))};
        if (!target.value || target.value == INVALID_HANDLE_VALUE) ack.error = WSAEACCES;
        else {
          sockaddr_storage remote{}; int size = sizeof(remote);
          SocketOwner accepted{Net().accept(socket.value, reinterpret_cast<sockaddr*>(&remote), &size)};
          if (accepted.value == INVALID_SOCKET) ack.error = WSAGetLastError();
          else {
            ack.peer = UdpName(remote, size); ack.local = Name(accepted.value, false);
            if (!Inbound(ack.peer)) ack.error = WSAEACCES;
            else {
              ack.error = PublishAcceptedDatagramHost(target.value, accepted.value, *this);
              target.value = nullptr; accepted.value = INVALID_SOCKET;
            }
          }
        }
      }
    } else if (operation == DatagramOperation::kLinger) {
      if (h.flags > 1 || h.local.family || h.peer.family || h.interface_index > 1 ||
          (!h.flags && (h.interface_index || h.value)) || h.value < 0 || h.value > 65535) return false;
      linger value{static_cast<u_short>(h.interface_index), static_cast<u_short>(h.value)};
      if (h.flags && Net().setsockopt(socket.value, SOL_SOCKET, SO_LINGER,
          reinterpret_cast<const char*>(&value), sizeof(value))) ack.error = WSAGetLastError();
      int size = sizeof(value);
      if (!ack.error && Net().getsockopt(socket.value, SOL_SOCKET, SO_LINGER,
          reinterpret_cast<char*>(&value), &size)) ack.error = WSAGetLastError();
      ack.interface_index = value.l_onoff ? 1 : 0; ack.value = value.l_linger;
    } else if (operation == DatagramOperation::kStatusFlags) {
      if (h.flags > 1 || h.local.family || h.peer.family || h.interface_index || h.handle ||
          h.value < 0 || h.value > 1 || (!h.flags && h.value)) return false;
      if (h.flags) nonblocking = h.value != 0;
      ack.value = nonblocking ? 1 : 0;
    } else if (operation == DatagramOperation::kClose) {
      if (h.flags || h.local.family || h.peer.family || h.interface_index || h.handle || h.value) return false;
      if (!identity || LastDatagramHandle(identity)) {
        UnpublishReceiving();
        u_long blocking = 0;
        if (Net().ioctlsocket(socket.value, FIONBIO, &blocking)) ack.error = WSAGetLastError();
        else if (Net().closesocket(socket.value)) ack.error = WSAGetLastError();
        else {
          socket.value = INVALID_SOCKET;
          if (observe && observed.port) observe(observed, false);
          if (observe && observed4.port) observe(observed4, false);
          observed = {}; observed4 = {}; packets.clear(); bytes = 0;
          if (observe_receiving && receiving.port) observe_receiving(receiving, false);
          if (observe_receiving && receiving4.port) observe_receiving(receiving4, false);
          receiving = {}; receiving4 = {};
          retired = true;
        }
      }
    } else return false;
    if (!owner_live()) { Retire(); return false; }
    Names(&ack, operation != DatagramOperation::kReceive && operation != DatagramOperation::kAccept);
    return true;
  }
};
std::mutex udp_hosts_mutex;
std::vector<std::shared_ptr<DatagramHost>> udp_hosts;
bool udp_monitor_running = false;
bool SameObject(HANDLE first, HANDLE second) {
  using Compare = BOOL(WINAPI*)(HANDLE, HANDLE);
  static const auto compare = reinterpret_cast<Compare>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles"));
  return compare && compare(first, second);
}
uint32_t DatagramHandleCount(HANDLE identity) {
  using Query = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
  static const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  // ObjectBasicInformation includes real kernel HANDLE references, including
  // staged rights groups, explicit dup, inherited fork handles and recipients.
  struct Basic { ULONG attributes, granted_access, handle_count, pointer_count; ULONG reserved[10]; } basic{};
  return query && query(identity, 0, &basic, sizeof(basic), nullptr) >= 0 ? basic.handle_count : 0;
}
bool LastDatagramHandle(HANDLE identity) { return DatagramHandleCount(identity) == 1; }
struct LocalPair {
  struct End {
    std::deque<DatagramPacket> packets;
    size_t bytes = 0;
    uint32_t receive_limit = 212992, send_limit = 212992;
    bool closed = false, read_shutdown = false, write_shutdown = false, nonblocking = false;
    bool linger_on = false, pass_credentials = false;
    int linger_seconds = 0, error = 0;
    std::shared_ptr<const SocketIdentity> identity;
  } end[2];
  std::mutex mutex;
  uint32_t kind = 0;
  LocalCredentials creator;
  LocalRightsHooks lifecycle;
};
void DiscardLocalQueue(LocalPair& pair, LocalPair::End& end) {
  for (const auto& packet : end.packets)
    if (packet.rights.count && pair.lifecycle.discard) pair.lifecycle.discard(packet.rights);
  end.packets.clear(); end.bytes = 0;
}
void LocalRetireLocked(DatagramHost& host) {
  auto& pair = *host.local;
  auto& own = pair.end[host.local_side]; auto& peer = pair.end[1 - host.local_side];
  if (own.closed) return;
  own.closed = own.read_shutdown = own.write_shutdown = true;
  if (pair.kind != 2) {
    if (!own.packets.empty()) peer.error = WSAECONNRESET;
    peer.read_shutdown = peer.write_shutdown = true;
  }
  DiscardLocalQueue(pair, own);
  if (pair.lifecycle.retire) pair.lifecycle.retire(own.identity);
}
void LocalRetire(DatagramHost& host) {
  std::lock_guard lock(host.local->mutex); LocalRetireLocked(host);
}
void LocalPump(DatagramHost& host) {
  // Collection never looks up/locks a transport host while holding rights
  // state. Its graph is made from already retained kernel identity witnesses.
  if (host.local->lifecycle.collect) host.local->lifecycle.collect();
}
void LocalNames(DatagramHost& host, UdpHeader* header) {
  auto& pair = *host.local;
  std::lock_guard lock(pair.mutex);
  const auto& own = pair.end[host.local_side]; const auto& peer = pair.end[1 - host.local_side];
  header->local_kind = pair.kind; header->credentials = pair.creator;
  header->packets = static_cast<uint32_t>(own.packets.size());
  header->readable = pair.kind != 2 ? static_cast<uint32_t>(own.bytes) : own.packets.empty() ? 0 :
      static_cast<uint32_t>(own.packets.front().bytes.size());
  header->pending_error = own.error;
  header->status = (own.read_shutdown ? 2u : 0u) | (own.write_shutdown ? 4u : 0u) |
      (own.nonblocking ? 64u : 0u) | 32u;
  // An immediately reportable send error must wake writers too. Otherwise
  // poll(POLLOUT) could sleep forever after the peer closed or shut reads.
  if (!own.closed && (own.write_shutdown || peer.closed || peer.read_shutdown ||
      (peer.packets.size() < kUdpPackets && peer.bytes < std::min(kLocalBytes, own.send_limit)))) header->status |= 1;
}
bool LocalExecute(DatagramHost& host, const UdpFrame& command, UdpFrame* response,
    LocalCredentials sender, const LocalRightsHooks& rights) {
  const auto& h = command.header;
  auto& ack = response->header; ack = {}; ack.kind = kUdpAck; ack.sequence = h.sequence; ack.operation = h.operation;
  if (h.local.family || h.peer.family || h.handle) return false;
  const auto op = static_cast<DatagramOperation>(h.operation);
  auto& pair = *host.local;
  {
    std::lock_guard lock(pair.mutex);
    auto& own = pair.end[host.local_side]; auto& peer = pair.end[1 - host.local_side];
    if (own.closed) { ack.error = WSAENOTSOCK; return true; }
    if (op == DatagramOperation::kSend) {
      if (h.flags || h.value || h.interface_index || sender.pid <= 0) return false;
      if (own.write_shutdown) ack.error = WSAESHUTDOWN;
      else if (peer.closed) ack.error = pair.kind == 2 ? WSAECONNREFUSED : WSAESHUTDOWN;
      else if (peer.read_shutdown) ack.error = WSAESHUTDOWN;
      else if (pair.kind == 1 && !h.size) { /* A stream sends no empty record or ancillary group. */ }
      else {
        // AF_UNIX SO_RCVBUF is recorded but does not limit the peer's
        // messages. SO_SNDBUF bounds this sending open description's queued
        // storage; packet credits additionally bound empty-message overhead.
        const size_t capacity = std::min(kLocalBytes, own.send_limit);
        const size_t available = capacity > peer.bytes ? capacity - peer.bytes : 0;
        size_t size = h.size;
        if (pair.kind != 1 && (size > capacity || size > own.send_limit - 32)) ack.error = WSAEMSGSIZE;
        else if (peer.packets.size() >= kUdpPackets || !available || (pair.kind != 1 && size > available)) ack.error = WSAEWOULDBLOCK;
        else {
          if (pair.kind == 1) size = std::min(size, available);
          DatagramPacket packet; packet.sender = sender; packet.rights = h.rights;
          packet.bytes.assign(command.data.begin(), command.data.begin() + size);
          // Reserve queue storage before binding rights. A failed allocation
          // cannot strand a token bound to a message which was never queued.
          peer.packets.push_back(std::move(packet));
          if (h.rights.count && (!rights.enqueue || !rights.enqueue(h.rights, peer.identity))) {
            peer.packets.pop_back(); ack.error = WSAEACCES;
          } else { peer.bytes += size; ack.value = static_cast<int32_t>(size); }
        }
      }
    } else if (op == DatagramOperation::kReceive) {
      if (h.flags > 7 || h.interface_index || h.value < 0 || static_cast<uint32_t>(h.value) > kLocalPayload) return false;
      const bool peek = (h.flags & 1) != 0, want_rights = (h.flags & 2) != 0;
      if (own.error && own.packets.empty()) { ack.error = own.error; own.error = 0; }
      else if (pair.kind == 1 && !h.value) { /* Zero-byte stream reads consume nothing. */ }
      else if (own.packets.empty()) { if (!own.read_shutdown) ack.error = WSAEWOULDBLOCK; }
      else {
        auto& packet = own.packets.front();
        const auto same_sender = [](const LocalCredentials& a, const LocalCredentials& b) {
          return a.pid == b.pid && a.uid == b.uid && a.gid == b.gid;
        };
        if (pair.kind == 1 && own.pass_credentials && (h.flags & 4) && !same_sender(packet.sender, h.credentials)) {
          // MSG_WAITALL may span several queue records, but one recvmsg
          // cannot attribute earlier bytes to a later, different sender.
          // The supplied identity is only a read boundary, never authority.
          ack.boundary = 1;
        } else {
        const size_t available = packet.bytes.size() - packet.offset;
        const size_t size = pair.kind == 1 ? std::min<size_t>(available, h.value) : available;
        ack.credentials = packet.sender; ack.boundary = packet.rights.count || pair.kind != 1 ? 1 : 0;
        if (pair.kind == 1 && own.pass_credentials && size == available && own.packets.size() > 1 &&
            !same_sender(packet.sender, own.packets[1].sender)) ack.boundary = 1;
        if (size) std::memcpy(response->data.data(), packet.bytes.data() + packet.offset, size);
        ack.size = static_cast<uint32_t>(size);
        if (packet.rights.count && want_rights) {
          if (!rights.receive || !rights.receive(packet.rights, own.identity, peek)) {
            ack.error = WSAEACCES; ack.size = 0;
          } else ack.rights = packet.rights;
        }
        if (!ack.error && !peek) {
          if (packet.rights.count && !want_rights && pair.lifecycle.discard) pair.lifecycle.discard(packet.rights);
          packet.rights = {}; own.bytes -= size;
          if (pair.kind == 1 && size < available) packet.offset += size;
          else own.packets.pop_front();
        }
        }
      }
    } else if (op == DatagramOperation::kShutdown) {
      if (!h.flags || h.flags > 3 || h.value || h.interface_index) return false;
      own.read_shutdown |= (h.flags & 1) != 0; own.write_shutdown |= (h.flags & 2) != 0;
      if (pair.kind != 2) {
        peer.write_shutdown |= (h.flags & 1) != 0; peer.read_shutdown |= (h.flags & 2) != 0;
      }
    } else if (op == DatagramOperation::kStatusFlags) {
      if (h.flags > 1 || h.interface_index || h.value < 0 || h.value > 1 || (!h.flags && h.value)) return false;
      if (h.flags) own.nonblocking = h.value != 0;
      ack.value = own.nonblocking ? 1 : 0;
    } else if (op == DatagramOperation::kLinger) {
      if (h.flags > 1 || h.interface_index > 1 || h.value < 0 || h.value > 65535 || (!h.flags && (h.interface_index || h.value))) return false;
      if (h.flags) { own.linger_on = h.interface_index != 0; own.linger_seconds = h.value; }
      ack.interface_index = own.linger_on ? 1 : 0; ack.value = own.linger_seconds;
    } else if (op == DatagramOperation::kOption) {
      if (h.flags > 1 || (!h.flags && h.value)) return false;
      const auto option = static_cast<DatagramOption>(h.interface_index);
      if (option == DatagramOption::kReceiveBuffer || option == DatagramOption::kSendBuffer) {
        auto& limit = option == DatagramOption::kReceiveBuffer ? own.receive_limit : own.send_limit;
        if (h.flags) {
          const uint32_t requested = h.value <= 0 ? 0 : std::min<uint32_t>(static_cast<uint32_t>(h.value), 212992);
          limit = std::clamp<uint32_t>(requested * 2, option == DatagramOption::kReceiveBuffer ? 2304 : 4608, 425984);
        }
        ack.value = static_cast<int32_t>(limit);
      } else if (option == DatagramOption::kPassCredentials) {
        if (h.flags) own.pass_credentials = h.value != 0;
        ack.value = own.pass_credentials ? 1 : 0;
      } else if (option == DatagramOption::kError && !h.flags) { ack.value = own.error; own.error = 0; }
      else if (option == DatagramOption::kAcceptConnection && !h.flags) ack.value = 0;
      else ack.error = WSAENOPROTOOPT;
    } else if (op == DatagramOperation::kClose) {
      if (h.flags || h.value || h.interface_index) return false;
      if (LastDatagramHandle(host.identity)) { LocalRetireLocked(host); host.retired = true; }
    } else ack.error = WSAEOPNOTSUPP;
  }
  if (!host.owner_live()) { host.Retire(); return false; }
  const auto credentials = ack.credentials;
  LocalNames(host, &ack);
  if (op == DatagramOperation::kReceive) ack.credentials = credentials;
  return true;
}
DWORD WINAPI MonitorDatagramHosts(void* module_pointer) {
  const HMODULE module = static_cast<HMODULE>(module_pointer);
  for (;;) {
    std::vector<std::shared_ptr<DatagramHost>> snapshot;
    { std::lock_guard registry_lock(udp_hosts_mutex); snapshot = udp_hosts; }
    for (const auto& host : snapshot) {
      bool last = false;
      {
        std::lock_guard host_lock(host->mutex);
        last = LastDatagramHandle(host->identity);
        if (last) last = host->ReapLastHolder(); else host->Pump();
      }
      if (last) { std::lock_guard registry_lock(udp_hosts_mutex); std::erase(udp_hosts, host); }
    }
    {
      std::lock_guard registry_lock(udp_hosts_mutex);
      if (udp_hosts.empty()) { udp_monitor_running = false; break; }
    }
    Sleep(kPollMs);
  }
  FreeLibraryAndExitThread(module, 0);
}
bool StartDatagramMonitorLocked() {
  if (udp_monitor_running) return true;
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
      reinterpret_cast<LPCWSTR>(&MonitorDatagramHosts), &module)) return false;
  HANDLE thread = CreateThread(nullptr, 0, MonitorDatagramHosts, module, 0, nullptr);
  if (!thread) { FreeLibrary(module); return false; }
  udp_monitor_running = true; CloseHandle(thread); return true;
}
bool ValidSocketPlaceholder(HANDLE identity, uint32_t, bool) {
  // This is an actual retained kernel identity, not a Winsock socket owned by
  // this process's provider. Calling Winsock on a raw DuplicateHandle creates
  // provider bookkeeping which CloseHandle cannot retire and can corrupt
  // later socket-handle reuse. Never issue native socket I/O on this pin.
  // The closed request chooses the new broker-owned socket's family/type;
  // placeholder traffic/protocol state carries no authority or host data.
  if (!identity || GetFileType(identity) != FILE_TYPE_PIPE ||
      GetNamedPipeInfo(identity, nullptr, nullptr, nullptr, nullptr)) return false;
  using Query = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
  static const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  struct Name { USHORT length, maximum; wchar_t* buffer; };
  alignas(8) std::array<std::byte, 128> storage{}; ULONG returned = 0;
  if (!query || query(identity, 1, storage.data(), static_cast<ULONG>(storage.size()), &returned) < 0) return false;
  const auto& name = *reinterpret_cast<const Name*>(storage.data());
  constexpr wchar_t afd[] = L"\\Device\\Afd";
  const uintptr_t begin = reinterpret_cast<uintptr_t>(storage.data()), text = reinterpret_cast<uintptr_t>(name.buffer);
  return name.length == sizeof(afd) - sizeof(wchar_t) && text >= begin + sizeof(Name) &&
      text <= begin + storage.size() - name.length && !std::memcmp(name.buffer, afd, name.length);
}
// Registered endpoints in one installation's local or network lane. Call with
// udp_hosts_mutex held.
size_t InstallationEndpoints(const std::array<uint8_t, 16>& installation, bool local) {
  return static_cast<size_t>(std::count_if(udp_hosts.begin(), udp_hosts.end(), [&](const auto& host) {
    return static_cast<bool>(host->local) == local && host->installation == installation;
  }));
}
int PublishAcceptedDatagramHost(HANDLE identity, SOCKET accepted, const DatagramHost& listener) {
  PipeOwner identity_owner{identity}; SocketOwner accepted_owner{accepted};
  std::lock_guard registry_lock(udp_hosts_mutex);
  if (udp_hosts.size() >= kMaxSessions) {
    ReportFull(Full::kEndpoints, udp_hosts.size(), kMaxSessions);
    return WSAENOBUFS;
  }
  if (std::count_if(udp_hosts.begin(), udp_hosts.end(), [&](const auto& host) {
        return !host->local && host->installation == listener.installation;
      }) >= kNetworkEndpointLimit) {
    ReportFull(Full::kNetworkEndpoints, InstallationEndpoints(listener.installation, false), kNetworkEndpointLimit);
    return WSAENOBUFS;
  }
  for (const auto& host : udp_hosts) if (SameObject(identity, host->identity)) return WSAEINVAL;
  if (!ValidSocketPlaceholder(identity, listener.family, true)) return WSAENOTSOCK;
  auto host = std::make_shared<DatagramHost>();
  host->family = listener.family; host->stream = true; host->accepted = true; host->owner_live = listener.owner_live;
  host->installation = listener.installation;
  host->authorize = listener.authorize; host->observe = listener.observe;
  host->authorize_incoming = listener.authorize_incoming; host->observe_receiving = listener.observe_receiving;
  WSADATA data{}; const int startup = WSAStartup(MAKEWORD(2, 2), &data);
  if (startup) return startup;
  host->startup = true; host->socket.value = accepted; accepted_owner.value = INVALID_SOCKET;
  host->identity_owner = std::make_shared<SocketIdentity>(identity);
  host->identity = identity; identity_owner.value = nullptr;
  u_long nonblocking = 1;
  if (Net().ioctlsocket(host->socket.value, FIONBIO, &nonblocking)) return WSAGetLastError();
  udp_hosts.push_back(host);
  if (!StartDatagramMonitorLocked()) { udp_hosts.pop_back(); return WSAENOBUFS; }
  return 0;
}
std::shared_ptr<DatagramHost> OpenDatagramHost(HANDLE identity, uint32_t family,
    const std::function<bool()>& owner_live, const std::function<bool(const Endpoint&, bool)>& authorize,
    const std::function<void(const Endpoint&, bool)>& observe, bool stream,
    const std::array<uint8_t, 16>& installation, bool local, int* failure,
    const std::function<bool(const Endpoint&)>& incoming,
    const std::function<void(const Endpoint&, bool)>& receiving) {
  PipeOwner transferred{identity};  // The root adapter transfers exactly one duplicate.
  std::unique_lock registry_lock(udp_hosts_mutex);
  if (identity) {
    for (const auto& host : udp_hosts) if (SameObject(identity, host->identity)) {
      *failure = WSAEINVAL;
      return local ? (host->local ? host : nullptr) :
          (!host->local && host->family == family && host->stream == stream ? host : nullptr);
    }
    if (local) { *failure = WSAENOTSOCK; return {}; }
    if (udp_hosts.size() >= kMaxSessions) {
      ReportFull(Full::kEndpoints, udp_hosts.size(), kMaxSessions);
      return {};
    }
    if (std::count_if(udp_hosts.begin(), udp_hosts.end(), [&](const auto& host) {
          return !host->local && host->installation == installation;
        }) >= kNetworkEndpointLimit) {
      ReportFull(Full::kNetworkEndpoints, InstallationEndpoints(installation, false), kNetworkEndpointLimit);
      return {};
    }
    WSADATA data{};
    if (const int error = WSAStartup(MAKEWORD(2, 2), &data)) { *failure = error; return {}; }
    struct WsaScope { ~WsaScope() { WSACleanup(); } } wsa;
    if (!ValidSocketPlaceholder(identity, family, stream)) { *failure = WSAENOTSOCK; return {}; }
  }
  auto host = std::make_shared<DatagramHost>();
  host->family = family; host->stream = stream; host->owner_live = owner_live; host->authorize = authorize; host->observe = observe;
  host->authorize_incoming = incoming; host->observe_receiving = receiving;
  host->installation = installation;
  if (identity) host->identity_owner = std::make_shared<SocketIdentity>(identity);
  host->identity = identity; transferred.value = nullptr;
  host->Initialize();
  if (!identity || host->error) return host;
  udp_hosts.push_back(host);
  if (!StartDatagramMonitorLocked()) { udp_hosts.pop_back(); return {}; }
  return host;
}
}  // namespace

void SetDatagramObject(Request* request, uintptr_t socket) {
  request->reserved = kDatagramRequest; request->source = {};
  const uint64_t value = socket;
  std::memcpy(request->source.address, &value, sizeof(value));
}
void SetStreamObject(Request* request, uintptr_t socket) {
  SetDatagramObject(request, socket); request->reserved = kStreamRequest;
}
void SetLocalObject(Request* request, uintptr_t socket) {
  SetDatagramObject(request, socket); request->reserved = kLocalRequest;
}
uintptr_t DatagramObject(const Request& request) {
  if ((request.reserved != kDatagramRequest && request.reserved != kStreamRequest && request.reserved != kLocalRequest) || request.source.family || request.source.port ||
      request.source.scope || request.source.reserved || !BytesZero(request.source.address + 8, 8)) return 0;
  uint64_t value = 0; std::memcpy(&value, request.source.address, sizeof(value));
  return value && value <= INTPTR_MAX ? static_cast<uintptr_t>(value) : 0;
}
bool IsDatagramObject(HANDLE object) {
  if (!object || object == INVALID_HANDLE_VALUE) return false;
  std::shared_ptr<DatagramHost> found;
  { std::lock_guard lock(udp_hosts_mutex);
    for (const auto& host : udp_hosts) if (SameObject(object, host->identity)) { found = host; break; } }
  if (found) {
    const auto& host = found;
    std::lock_guard host_lock(host->mutex);
    return !host->retired && !host->error && host->owner_live && host->owner_live();
  }
  return false;
}
std::shared_ptr<const SocketIdentity> FindSocketIdentity(HANDLE object) {
  if (!object || object == INVALID_HANDLE_VALUE) return {};
  std::lock_guard lock(udp_hosts_mutex);
  for (const auto& host : udp_hosts) if (SameObject(object, host->identity)) return host->identity_owner;
  return {};
}
uint32_t SocketHandleCount(HANDLE object) { return DatagramHandleCount(object); }
int CreateLocalPair(HANDLE first, HANDLE second, uint32_t kind, LocalCredentials creator,
    const std::array<uint8_t, 16>& installation, const std::function<bool()>& owner_live,
    const LocalRightsHooks& lifecycle) {
  PipeOwner first_owner{first}, second_owner{second};
  if (!first || !second || kind < 1 || kind > 3 || creator.pid <= 0 || !owner_live || !owner_live()) return WSAEACCES;
  WSADATA data{}; const int startup = WSAStartup(MAKEWORD(2, 2), &data);
  if (startup) return startup;
  struct Scope { ~Scope() { WSACleanup(); } } cleanup;
  if (!ValidSocketPlaceholder(first, 4, kind != 2) || !ValidSocketPlaceholder(second, 4, kind != 2) || SameObject(first, second)) return WSAENOTSOCK;
  auto pair = std::make_shared<LocalPair>(); pair->kind = kind; pair->creator = creator; pair->lifecycle = lifecycle;
  auto left = std::make_shared<DatagramHost>(), right = std::make_shared<DatagramHost>();
  left->identity_owner = std::make_shared<SocketIdentity>(first); first_owner.value = nullptr;
  right->identity_owner = std::make_shared<SocketIdentity>(second); second_owner.value = nullptr;
  left->identity = first; right->identity = second;
  left->local = right->local = pair; right->local_side = 1;
  // Local IPC carries no Internet, desktop or installation capability. Once
  // transferred, its kernel open description belongs to all actual holders,
  // including another UID. Creator exit/uninstall must not invalidate that
  // holder's already-received endpoint. Every command lane still authenticates
  // its own current principal, and last kernel close retires both queues.
  left->owner_live = right->owner_live = [] { return true; };
  left->installation = right->installation = installation;
  pair->end[0].identity = left->identity_owner; pair->end[1].identity = right->identity_owner;
  std::lock_guard lock(udp_hosts_mutex);
  if (udp_hosts.size() + 2 > kMaxSessions) {
    ReportFull(Full::kEndpoints, udp_hosts.size(), kMaxSessions);
    return WSAENOBUFS;
  }
  if (std::count_if(udp_hosts.begin(), udp_hosts.end(), [&](const auto& host) {
        return host->local && host->installation == installation;
      }) + 2 > kLocalEndpointLimit) {
    ReportFull(Full::kLocalEndpoints, InstallationEndpoints(installation, true), kLocalEndpointLimit);
    return WSAENOBUFS;
  }
  for (const auto& host : udp_hosts) if (SameObject(first, host->identity) || SameObject(second, host->identity)) return WSAEINVAL;
  udp_hosts.reserve(udp_hosts.size() + 2);
  udp_hosts.push_back(left); udp_hosts.push_back(right);
  if (!StartDatagramMonitorLocked()) { udp_hosts.pop_back(); udp_hosts.pop_back(); return WSAENOBUFS; }
  return 0;
}
#ifdef GESHER_BINDER_PEER_FIXTURE
size_t LocalPairEndpointCountForFixture() {
  std::lock_guard lock(udp_hosts_mutex);
  return static_cast<size_t>(std::count_if(udp_hosts.begin(),udp_hosts.end(),[](const auto& host){return bool(host->local);}));
}
#endif
bool IsLocalSocket(HANDLE object) {
  std::shared_ptr<DatagramHost> found;
  { std::lock_guard lock(udp_hosts_mutex); for (const auto& host : udp_hosts)
      if (SameObject(object, host->identity)) { found = host; break; } }
  if (!found || !found->local) return false;
  std::lock_guard lock(found->mutex);
  return !found->retired && found->owner_live && found->owner_live();
}
bool CanonicalLocalMetadata(HANDLE object, uint64_t requested, uint64_t* canonical) {
  if (!canonical) return false;
  std::shared_ptr<DatagramHost> found;
  { std::lock_guard lock(udp_hosts_mutex); for (const auto& host : udp_hosts)
      if (SameObject(object, host->identity)) { found = host; break; } }
  if (!found || !found->local) return false;
  std::lock_guard host_lock(found->mutex);
  if (found->retired || !found->owner_live()) return false;
  const auto& pair = *found->local;
  constexpr uint64_t brokered = uint64_t{1} << 63;
  const uint32_t pid = static_cast<uint32_t>(pair.creator.pid);
  if ((pid & 3) || (pid >> 2) >= (1u << 25) || pair.creator.uid > INT32_MAX || pair.creator.uid != pair.creator.gid) return false;
  *canonical = brokered | 1u | 16u | (requested & (4u | 8u)) |
      (pair.kind == 1 ? 32u : pair.kind == 2 ? 2u : 34u) |
      (uint64_t{pid >> 2} << 7) | (uint64_t{pair.creator.uid} << 32);
  return true;
}

namespace {
std::vector<DatagramClient::Session*> udp_sessions;  // fork_creation_gate
std::array<DatagramClient::Session*, 8192> udp_fork_locked{};
size_t udp_fork_count = 0;
}
struct DatagramClient::Session : std::enable_shared_from_this<DatagramClient::Session> {
  Session(Request r, std::function<HANDLE(const Request&)> o, std::function<void()> w)
      : request(r), open(std::move(o)), wake(std::move(w)) {}
  Request request;
  std::function<HANDLE(const Request&)> open;
  std::function<void()> wake;
  std::mutex mutex;
  std::mutex iteration;
  std::condition_variable changed;
  Snapshot state;
  bool closed = false, started = false, pending = false, sent = false, done = false;
  int asynchronous_error = 0;
  uint32_t sequence = 0;
  UdpHeader command, reply;
  std::vector<std::byte> output, reply_data;
  std::unique_ptr<UdpChannel> channel;
  std::shared_ptr<Session> worker_reference;
  HANDLE worker_handle = nullptr, pipe_handle = nullptr;
  HMODULE worker_module = nullptr, orphaned_module = nullptr;
  void (*thread_leaving)() = nullptr;
  bool worker_running = false, orphaned = false;
  ~Session() {
    std::lock_guard creation(fork_creation_gate);
    std::erase(udp_sessions, this);
    if (worker_handle) CloseHandle(worker_handle);
    if (orphaned_module) FreeLibrary(orphaned_module);
  }
  static DWORD WINAPI Worker(void* raw) {
    auto* session = static_cast<Session*>(raw);
    const HMODULE module = session->worker_module;
    const auto leaving = session->thread_leaving;
    session->Run();
    {
      std::shared_ptr<Session> retained;
      { std::lock_guard cycle(session->iteration); std::lock_guard lock(session->mutex);
        session->worker_running = false; session->pipe_handle = nullptr; session->channel.reset();
        retained = std::move(session->worker_reference); }
    }
    if (leaving) leaving();
    datagram_worker_count.fetch_sub(1, std::memory_order_release);
    worker_count.fetch_sub(1, std::memory_order_release);
    FreeLibraryAndExitThread(module, 0);
  }
  bool StartWorker() {  // creation gate held; caller owns this Session
    if (worker_handle) { CloseHandle(worker_handle); worker_handle = nullptr; }
    if (orphaned_module) { FreeLibrary(orphaned_module); orphaned_module = nullptr; }
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCWSTR>(&Worker), &worker_module)) return false;
    worker_reference = shared_from_this(); worker_running = true;
    worker_count.fetch_add(1, std::memory_order_release);
    datagram_worker_count.fetch_add(1, std::memory_order_release);
    worker_handle = CreateThread(nullptr, 0, Worker, this, 0, nullptr);
    if (worker_handle) return true;
    worker_reference.reset(); worker_running = false;
    datagram_worker_count.fetch_sub(1, std::memory_order_release);
    worker_count.fetch_sub(1, std::memory_order_release); FreeLibrary(worker_module);
    worker_module = nullptr; return false;
  }
  void EnsureRunning() {
    { std::lock_guard lock(mutex); if (!orphaned) return; }
    std::lock_guard creation(fork_creation_gate);
    std::lock_guard lock(mutex);
    if (!orphaned) return;
    orphaned = false; state = {}; started = false; asynchronous_error = 0; sequence = 0;
    if (!StartWorker()) { state.error = WSAENOBUFS; state.connecting = false; ++state.revision; }
  }
  void Notify() { changed.notify_all(); if (wake) wake(); }
  void Fail(int error) {
    { std::lock_guard lock(mutex); if (closed) return;
      if (!state.error) state.error = error;
      state.connecting = false; state.writable = state.packets = state.readable = 0; ++state.revision; }
    Notify();
  }
  int Command(UdpHeader operation, std::span<const std::byte> data, UdpHeader* result,
      std::vector<std::byte>* result_data = nullptr, DWORD milliseconds = 5000) {
    EnsureRunning();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    std::unique_lock lock(mutex);
    const auto terminal = [&] { return closed || state.error; };
    if (!changed.wait_until(lock, deadline, [&] { return terminal() || (started && !pending); })) return WSAEWOULDBLOCK;
    if (closed) return WSAENOTSOCK;
    if (state.error) return state.error;
    if (sequence == UINT32_MAX) return WSAENOBUFS;
    operation.kind = kUdpCommand; operation.sequence = ++sequence;
    command = operation; output.assign(data.begin(), data.end());
    pending = true; sent = done = false; ++state.revision;
    lock.unlock(); Notify(); lock.lock();
    if (!changed.wait_until(lock, deadline, [&] { return terminal() || done; })) {
      closed = true; ++state.revision; lock.unlock(); Notify(); return WSAETIMEDOUT;
    }
    const int error = closed ? WSAENOTSOCK : state.error ? state.error : reply.error;
    if (!error && result) *result = reply;
    if (!error && result_data) result_data->swap(reply_data);
    pending = sent = done = false; output.clear(); reply_data.clear();
    lock.unlock(); Notify(); return error;
  }
  void Run() {
    std::unique_lock cycle(iteration);
    PipeOwner pipe{open(request)};
    if (!pipe.value || pipe.value == INVALID_HANDLE_VALUE || !Prepare(pipe.value)) { Fail(WSAEACCES); return; }
    pipe_handle = pipe.value;
    channel = std::make_unique<UdpChannel>(pipe.value);
    TransactionWait wait;
    wait.Active();  // Ready also arrives over the pipe, not via changed.
    const auto deadline = GetTickCount64() + 5000;
    for (;;) {
      if (!cycle.owns_lock()) cycle.lock();
      bool progress = false, notify = false;
      if (!channel->Step(&progress)) { Fail(WSAECONNRESET); return; }
      {
        std::unique_lock lock(mutex);
        if (closed) return;
        if (!started && GetTickCount64() >= deadline) { lock.unlock(); Fail(WSAETIMEDOUT); return; }
        if (channel->received) {
          const auto& h = channel->incoming.header;
          bool names = true;
          if (h.kind == kUdpReady && !started && !h.sequence && !h.operation && !h.flags && !h.value) {
            state.connecting = false; state.connected = !h.error; state.error = h.error; started = true;
          } else if (h.kind == kUdpAck && started && pending && sent && !done &&
              h.sequence == command.sequence && h.operation == command.operation) {
            if (h.size && (h.operation != static_cast<uint32_t>(DatagramOperation::kReceive) || h.error)) {
              lock.unlock(); Fail(WSAECONNABORTED); return;
            }
            reply = h; reply_data.assign(channel->incoming.data.begin(), channel->incoming.data.begin() + h.size); done = true;
            names = h.operation != static_cast<uint32_t>(DatagramOperation::kReceive) &&
                h.operation != static_cast<uint32_t>(DatagramOperation::kAccept);
          } else if (h.kind == kUdpStatus && started && !h.sequence && !h.operation && !h.flags && !h.error && !h.value) {
          } else { lock.unlock(); Fail(WSAECONNABORTED); return; }
          if (names) { state.local = h.local; state.peer = h.peer;
            state.local_kind = h.local_kind; state.peer_pid = h.credentials.pid;
            state.peer_uid = h.credentials.uid; state.peer_gid = h.credentials.gid; }
          state.packets = h.packets; state.readable = h.readable; state.writable = h.status & 1 ? kUdpPayload : 0;
          state.read_eof = (h.status & 2) != 0; state.write_closed = (h.status & 4) != 0;
          state.listening = (h.status & 8) != 0;
          state.nonblocking = (h.status & 64) != 0;
          state.connecting = (h.status & 16) != 0; state.connected = (h.status & 32) != 0;
          asynchronous_error = h.pending_error;
          channel->Pop(); ++state.revision; notify = true;
        }
        if (!channel->sending && started && pending && !sent) {
          channel->Offer(command, output); sent = true; progress = true;
        }
      }
      if (notify) Notify();
      cycle.unlock();
      if (progress) {
        wait.Active();
      } else {
        // Command() already notifies changed. Do not charge an idle poll
        // interval to every new send or receive, including nonblocking I/O.
        std::unique_lock lock(mutex);
        if (!started || (pending && sent && !done)) {
          lock.unlock();
          wait.Pause();
        } else {
          changed.wait_for(lock, std::chrono::milliseconds(kPollMs),
                           [&] { return closed || (started && pending && !sent); });
        }
      }
    }
  }
};
DatagramClient::DatagramClient(std::shared_ptr<Session> session) : session_(std::move(session)) {
  client_count.fetch_add(1, std::memory_order_release);
  datagram_client_count.fetch_add(1, std::memory_order_release);
}
DatagramClient::~DatagramClient() {
  Close(); session_.reset();
  std::lock_guard creation(fork_creation_gate);
  datagram_client_count.fetch_sub(1, std::memory_order_release);
  client_count.fetch_sub(1, std::memory_order_release);
}
std::shared_ptr<DatagramClient> DatagramClient::Start(Request request,
    std::function<HANDLE(const Request&)> open, std::function<void()> wake, void (*thread_leaving)()) {
  std::unique_lock creation(fork_creation_gate);
  if (request.reserved != kStreamRequest && request.reserved != kLocalRequest) request.reserved = kDatagramRequest;
  auto session = std::make_shared<Session>(request, std::move(open), std::move(wake));
  auto client = std::shared_ptr<DatagramClient>(new DatagramClient(session));
  session->thread_leaving = thread_leaving;
  udp_sessions.push_back(session.get());
  const bool running = session->StartWorker();
  creation.unlock();
  if (!running) session->Fail(WSAENOBUFS);
  return client;
}
Snapshot DatagramClient::State() const {
  session_->EnsureRunning();
  std::lock_guard lock(session_->mutex); auto result = session_->state;
  if (!result.error) result.error = session_->asynchronous_error;
  if (session_->pending || session_->closed) result.writable = 0;
  return result;
}
bool DatagramClient::WaitForChange(uint64_t revision, DWORD milliseconds) {
  session_->EnsureRunning();
  std::unique_lock lock(session_->mutex);
  return session_->changed.wait_for(lock, std::chrono::milliseconds(milliseconds),
      [&] { return session_->closed || session_->state.revision != revision; });
}
int DatagramClient::Ready() {
  session_->EnsureRunning();
  std::unique_lock lock(session_->mutex);
  if (!session_->changed.wait_for(lock, std::chrono::seconds(5),
      [&] { return session_->started || session_->closed || session_->state.error; })) return WSAETIMEDOUT;
  return session_->closed ? WSAENOTSOCK : session_->state.error;
}
int DatagramClient::Send(std::span<const std::byte> bytes, const Endpoint* target, bool dont_route) {
  if (bytes.size() > kUdpPayload) return WSAEMSGSIZE;
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kSend);
  h.flags = dont_route ? 1 : 0; if (target) h.peer = *target;
  return session_->Command(h, bytes, nullptr);
}
int DatagramClient::Write(std::span<const std::byte> bytes, size_t* sent, bool dont_route) {
  *sent = 0;
  if (bytes.size() > kUdpPayload) return WSAEMSGSIZE;
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kSend); h.flags = dont_route ? 1 : 0;
  UdpHeader reply; const int error = session_->Command(h, bytes, &reply);
  if (!error) {
    if (reply.value < 0 || static_cast<size_t>(reply.value) > bytes.size()) return WSAECONNABORTED;
    *sent = static_cast<size_t>(reply.value);
  }
  return error;
}
int DatagramClient::SendLocal(std::span<const std::byte> bytes, const LocalRights* rights, size_t* sent) {
  *sent = 0;
  if (bytes.size() > kLocalPayload) return WSAEMSGSIZE;
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kSend);
  if (rights) h.rights = *rights;
  UdpHeader reply; const int error = session_->Command(h, bytes, &reply);
  if (!error) {
    if (reply.value < 0 || static_cast<size_t>(reply.value) > bytes.size()) return WSAECONNABORTED;
    *sent = static_cast<size_t>(reply.value);
  }
  return error;
}
int DatagramClient::Recv(std::span<std::byte> bytes, DatagramPacket* metadata, size_t* copied,
    size_t* complete, bool peek, bool want_rights, const LocalCredentials* previous_sender) {
  *copied = *complete = 0;
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kReceive);
  h.flags = (peek ? 1u : 0u) | (want_rights ? 2u : 0u);
  if (previous_sender) { h.flags |= 4; h.credentials = *previous_sender; }
  h.value = static_cast<int32_t>(std::min<size_t>(bytes.size(), session_->request.reserved == kLocalRequest ? kLocalPayload : kUdpPayload));
  UdpHeader reply; std::vector<std::byte> payload;
  const int error = session_->Command(h, {}, &reply, &payload);
  if (error) return error;
  *complete = payload.size(); *copied = std::min(bytes.size(), *complete);
  if (*copied) std::memcpy(bytes.data(), payload.data(), *copied);
  metadata->peer = reply.peer; metadata->local = reply.local; metadata->interface_index = reply.interface_index;
  metadata->sender = reply.credentials; metadata->rights = reply.rights; metadata->boundary = reply.boundary != 0;
  return 0;
}
int DatagramClient::Bind(const Endpoint& endpoint) {
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kBind); h.local = endpoint;
  return session_->Command(h, {}, nullptr);
}
int DatagramClient::Connect(const Endpoint& endpoint) {
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kConnect); h.peer = endpoint;
  return session_->Command(h, {}, nullptr);
}
int DatagramClient::Shutdown(bool read, bool write) {
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kShutdown);
  h.flags = (read ? 1u : 0u) | (write ? 2u : 0u); return session_->Command(h, {}, nullptr);
}
int DatagramClient::Control(DatagramOption option, bool set, int32_t* value) {
  if (!value || option >= DatagramOption::kCount) return WSAEINVAL;
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kOption);
  h.flags = set ? 1 : 0; h.interface_index = static_cast<uint32_t>(option); h.value = set ? *value : 0;
  UdpHeader result; const int error = session_->Command(h, {}, &result); if (!error) *value = result.value; return error;
}
int DatagramClient::Interface(bool set, uint32_t* index) {
  if (!index) return WSAEINVAL;
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kInterface);
  h.flags = set ? 1 : 0; h.interface_index = set ? *index : 0;
  UdpHeader result; const int error = session_->Command(h, {}, &result); if (!error) *index = result.interface_index; return error;
}
int DatagramClient::Membership(bool join, const Endpoint& group, uint32_t index, const Endpoint* source) {
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kMembership);
  h.flags = join ? 1 : 0; h.peer = group; h.interface_index = index;
  if (source) { h.flags |= 2; h.local = *source; }
  return session_->Command(h, {}, nullptr);
}
int DatagramClient::Listen(int backlog) {
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kListen); h.value = backlog;
  return session_->Command(h, {}, nullptr);
}
int DatagramClient::Accept(uintptr_t placeholder, Endpoint* peer) {
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kAccept); h.handle = placeholder;
  UdpHeader reply; const int error = session_->Command(h, {}, &reply);
  if (!error && peer) *peer = reply.peer;
  return error;
}
int DatagramClient::Linger(bool set, bool* on, int* seconds) {
  if (!on || !seconds || (set && (*seconds < 0 || *seconds > 65535))) return WSAEINVAL;
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kLinger);
  h.flags = set ? 1 : 0; h.interface_index = set && *on ? 1 : 0; h.value = set ? *seconds : 0;
  UdpHeader reply; const int error = session_->Command(h, {}, &reply);
  if (!error) { *on = reply.interface_index != 0; *seconds = reply.value; }
  return error;
}
int DatagramClient::Nonblocking(bool set, bool* on) {
  if (!on) return WSAEINVAL;
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kStatusFlags);
  h.flags = set ? 1 : 0; h.value = set && *on ? 1 : 0;
  UdpHeader reply; const int error = session_->Command(h, {}, &reply);
  if (!error) *on = reply.value != 0;
  return error;
}
int DatagramClient::CommitClose() {
  if (State().error) return 0;  // Failed/retired endpoints need no foreground drain; the reaper releases the handle.
  bool on = false; int seconds = 0;
  if (session_->request.reserved == kStreamRequest) {
    const int option = Linger(false, &on, &seconds);
    if (option) return option;
  }
  UdpHeader h; h.operation = static_cast<uint32_t>(DatagramOperation::kClose);
  return session_->Command(h, {}, nullptr, nullptr,
      static_cast<DWORD>((on ? static_cast<uint32_t>(seconds) * 1000 : 0) + 5000));
}
void DatagramClient::Close() {
  { std::lock_guard lock(session_->mutex); if (session_->closed) return;
    session_->closed = true; ++session_->state.revision; }
  session_->Notify();
}
namespace {
void UnlockDatagramsForFork() {
  while (udp_fork_count) {
    auto* session = udp_fork_locked[--udp_fork_count];
    session->mutex.unlock(); session->iteration.unlock();
  }
}
bool TryLockDatagramsForFork() {
  unsigned active = 0;
  if (udp_sessions.size() > udp_fork_locked.size()) return false;
  for (auto* session : udp_sessions) {
    if (!session->iteration.try_lock()) { UnlockDatagramsForFork(); return false; }
    if (!session->mutex.try_lock()) {
      session->iteration.unlock(); UnlockDatagramsForFork(); return false;
    }
    udp_fork_locked[udp_fork_count++] = session;
    if (session->pending || (session->worker_running &&
        (!session->started || session->closed || session->state.error))) {
      UnlockDatagramsForFork(); return false;
    }
    active += session->worker_running ? 1 : 0;
  }
  // A worker finishing through the native exit gate must not be cloned while
  // its captured references/TLS are being destroyed. Let that fork retry.
  if (active != datagram_worker_count.load(std::memory_order_acquire)) {
    UnlockDatagramsForFork(); return false;
  }
  return true;
}
void ResetDatagramsAfterFork() {
  while (udp_fork_count) {
    auto* session = udp_fork_locked[--udp_fork_count];
    if (session->worker_running) {
      // These are the child's inherited references to a parent's private
      // command pipe and worker. The actual endpoint/queue remain in binderd;
      // the child attaches with its inherited real placeholder at first use.
      if (session->pipe_handle) CloseHandle(session->pipe_handle);
      if (session->worker_handle) CloseHandle(session->worker_handle);
      session->pipe_handle = session->worker_handle = nullptr;
      session->orphaned_module = session->worker_module; session->worker_module = nullptr;
      session->channel.reset(); session->worker_running = false; session->orphaned = true;
      session->worker_reference.reset();
    }
    new (&session->mutex) std::mutex;
    new (&session->iteration) std::mutex;
    new (&session->changed) std::condition_variable;
  }
  worker_count.fetch_sub(datagram_worker_count.exchange(0, std::memory_order_acq_rel), std::memory_order_release);
}
}  // namespace
void ServeDatagram(HANDLE pipe, const Request& request, const std::function<bool()>& live,
    const std::function<bool(const Endpoint&, bool)>& authorize,
    const std::function<void(const Endpoint&, bool)>& observe, HANDLE owned_identity,
    const std::function<bool()>& owner_live, const std::function<HANDLE(uintptr_t)>& duplicate_placeholder,
    const std::array<uint8_t, 16>& installation, LocalCredentials sender, const LocalRightsHooks& rights,
    const std::function<bool(const Endpoint&)>& authorize_incoming,
    const std::function<void(const Endpoint&, bool)>& observe_receiving) {
  PipeOwner identity_owner{owned_identity};
  if (!Prepare(pipe)) return;
  if (const unsigned sessions = server_sessions.fetch_add(1); sessions >= kMaxSessions) {
    server_sessions.fetch_sub(1);
    ReportFull(Full::kSessions, sessions, kMaxSessions);
    return;
  }
  struct Slot { ~Slot() { server_sessions.fetch_sub(1); } } slot;
  auto channel = std::make_unique<UdpChannel>(pipe);
  TransactionWait wait;
  UdpHeader ready; ready.kind = kUdpReady;
  std::shared_ptr<DatagramHost> host;
  struct LaneLease {
    std::shared_ptr<DatagramHost>& host; bool retained = false;
    ~LaneLease() { if (retained) { std::lock_guard lock(host->mutex); --host->lanes;
        if (host->identity_owner) host->identity_owner->lanes.fetch_sub(1, std::memory_order_release); } }
  } lane{host};
  const bool local = request.reserved == kLocalRequest;
  if (!live || !authorize || !live() || (request.reserved != kDatagramRequest && request.reserved != kStreamRequest && !local) ||
      !(local ? SourceEmpty(request.target) : UdpEndpoint(request.target)) || request.target.port || request.target.scope ||
      !BytesZero(request.target.address, 16) || request.interface_index || request.options.mask ||
      !ValidOptions(request.options) || (owned_identity ? !DatagramObject(request) : !SourceEmpty(request.source))) ready.error = WSAEACCES;
  if (!ready.error) {
    identity_owner.value = nullptr;
    int failure = WSAENOBUFS;
    host = OpenDatagramHost(owned_identity, request.target.family, owner_live ? owner_live : live, authorize, observe,
        request.reserved == kStreamRequest, installation, local, &failure, authorize_incoming, observe_receiving);
    if (!host) ready.error = failure;
    else { std::lock_guard lock(host->mutex); ++host->lanes; lane.retained = true;
      if (host->identity_owner) host->identity_owner->lanes.fetch_add(1, std::memory_order_release);
      host->Pump(); ready.error = host->error; host->Names(&ready); }
  }
  channel->Offer(ready);
  auto rejected_deadline = GetTickCount64() + 5000;
  UdpHeader last_status = ready; last_status.kind = kUdpStatus;
  uint32_t sequence = 0;
  bool closed_reply = false;
  for (;;) {
    if (!ready.error && !live()) return;
    bool progress = false;
    if (!channel->Step(&progress)) return;
    if (ready.error || closed_reply) {
      // DisconnectNamedPipe discards unread bytes. Keep this bounded rejection
      // lane until its client reads the error and closes, or the deadline,
      // rather than racing the Ready error against pipe disconnection.
      if (channel->received || GetTickCount64() >= rejected_deadline) return;
      if (!progress) Sleep(kPollMs);
      continue;
    }
    if (channel->received && !channel->sending) {
      const auto& h = channel->incoming.header;
      if (h.kind != kUdpCommand || sequence == UINT32_MAX || h.sequence != sequence + 1) return;
      sequence = h.sequence;
      std::lock_guard lock(host->mutex);
      host->Pump(true); if (host->retired || host->error) return;
      if (!host->Execute(channel->incoming, &channel->outgoing, duplicate_placeholder, sender, rights)) return;
      if (!live()) return;
      // The ACK also publishes queue state. A new packet can restore the
      // previous notification's count immediately after the ACK consumed one;
      // it must still produce a fresh readiness notification for this lane.
      last_status = {};
      closed_reply = host->retired && !channel->outgoing.header.error;
      if (closed_reply) rejected_deadline = GetTickCount64() + 5000;
      channel->written = 0; channel->sending = true; channel->Pop(); progress = true;
    }
    if (!channel->sending) {
      UdpHeader status; status.kind = kUdpStatus;
      { std::lock_guard lock(host->mutex);
        host->Pump(); if (host->retired || host->error) return;
        host->Names(&status); }
      if (std::memcmp(&status, &last_status, sizeof(status))) {
        channel->Offer(status); last_status = status; progress = true;
      }
    }
    if (progress) wait.Active();
    else wait.Pause();
  }
}
