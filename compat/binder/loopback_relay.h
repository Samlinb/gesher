// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace gesher::loopback_relay {

// Bound network traffic and local IPC independently per installation.
// A busy network pool must not prevent an Android window opening input.
inline constexpr unsigned kLocalEndpointLimit = 64;
// Applications pool connections, and a slot is freed only by the last close.
inline constexpr unsigned kNetworkEndpointLimit = 64;
// The loopback limits that can refuse a socket. ReportFull logs a refusal with
// the limit's use and size, at most once a minute for each limit (#877).
enum class Full : uint32_t {
  kLocalSessions, kNetworkSessions,    // one installation's relay sessions in binderd
  kLocalEndpoints, kNetworkEndpoints,  // one installation's registered endpoints
  kEndpoints, kSessions,               // all installations together
  kCount
};
void ReportFull(Full limit, size_t used, size_t allowed);

// A closed set of TCP controls. Neither a native level/name nor a handle is
// accepted from the application. Values and failures come from the real socket.
enum class Option : uint32_t {
  kNoDelay, kKeepAlive, kOobInline, kReceiveBuffer, kSendBuffer,
  kReceiveLowWater, kSendLowWater, kDontRoute, kKeepIdle, kKeepInterval,
  kKeepCount, kIpTos, kIpTtl, kIpv6Only, kIpv6Hops, kIpv6TrafficClass,
  kCount
};
inline constexpr size_t kOptionCount = static_cast<size_t>(Option::kCount);
struct Options {
  uint32_t mask = 0;
  int32_t values[kOptionCount]{};
};

struct Endpoint {
  uint32_t family = 0;             // 4 or 6
  uint8_t address[16]{};           // network byte order
  uint16_t port = 0;              // host byte order
  uint16_t reserved = 0;
  uint32_t scope = 0;
};

struct Request {
  Endpoint target;
  Endpoint source;
  uint32_t interface_index = 0;
  uint32_t reserved = 0;
  Options options;
};

static_assert(sizeof(Endpoint) == 28 && sizeof(Options) == 68 && sizeof(Request) == 132);

bool IsLoopback(const Endpoint& endpoint);
// Pending and active local Client workers, including a final close drain.
bool HasActiveWorkers();
// Includes idle or failed Client objects still referenced by descriptors.
bool HasProcessLocalState();
// Keep creation blocked from the successful try-lock through fork completion.
bool TryLockForkGate();
void UnlockForkGate();
void ResetForkGateAfterChild();

struct Snapshot {
  bool connecting = true;
  bool connected = false;
  bool read_eof = false;
  bool write_closed = false;
  int error = 0;                  // stable underlying Winsock result
  size_t readable = 0;
  size_t writable = 0;
  Endpoint local;
  Endpoint peer;
  uint64_t revision = 0;
  size_t packets = 0;             // UDP: includes zero-length datagrams
  bool listening = false;
  bool nonblocking = false;
  uint32_t local_kind = 0;
  int32_t peer_pid = 0;
  uint32_t peer_uid = 0, peer_gid = 0;
};

// UDP keeps one real broker endpoint for the entire open description, before
// bind/connect/send. No native socket or arbitrary Winsock option crosses IPC.
inline constexpr uint32_t kDatagramRequest = 0x55445032;
inline constexpr uint32_t kStreamRequest = 0x54435032;
inline constexpr uint32_t kLocalRequest = 0x554e5832;
// In the tagged UDP request only, source.address carries the guest's real
// placeholder socket HANDLE. The broker duplicates it from the authenticated
// caller, and compares kernel objects; the number alone grants no attachment.
void SetDatagramObject(Request* request, uintptr_t socket);
void SetStreamObject(Request* request, uintptr_t socket);
void SetLocalObject(Request* request, uintptr_t socket);
uintptr_t DatagramObject(const Request& request);
bool IsDatagramObject(HANDLE owned_object);
struct SocketIdentity {
  explicit SocketIdentity(HANDLE value) : object(value) {}
  ~SocketIdentity() { if (object) CloseHandle(object); }
  SocketIdentity(const SocketIdentity&) = delete;
  SocketIdentity& operator=(const SocketIdentity&) = delete;
  const HANDLE object;
  mutable std::atomic<uint32_t> lanes{0};
};
std::shared_ptr<const SocketIdentity> FindSocketIdentity(HANDLE owned_object);
uint32_t SocketHandleCount(HANDLE owned_object);  // zero means unavailable; never infer no holders
struct LocalCredentials { int32_t pid = 0; uint32_t uid = 0, gid = 0; };
struct LocalRights { uint64_t value[2]{}; uint32_t count = 0, reserved = 0; };
struct LocalRightsHooks {
  // Called only inside the authenticated broker. A token is bound to the
  // actual receiving kernel object before successful send acknowledgment.
  std::function<bool(const LocalRights&, std::shared_ptr<const SocketIdentity>)> enqueue;
  std::function<bool(const LocalRights&, std::shared_ptr<const SocketIdentity>, bool peek)> receive;
  std::function<void(const LocalRights&)> discard;
  std::function<void(std::shared_ptr<const SocketIdentity>)> retire;
  std::function<void()> collect;
};
// Consumes both duplicates. Kind is 1 stream, 2 datagram, or 3 seqpacket.
// Creator and installation come only from the authenticated peer registry.
int CreateLocalPair(HANDLE first, HANDLE second, uint32_t kind, LocalCredentials creator,
    const std::array<uint8_t, 16>& installation, const std::function<bool()>& owner_live,
    const LocalRightsHooks& lifecycle);
#ifdef GESHER_BINDER_PEER_FIXTURE
// Isolated native fixture observation; ordinary builds expose no test API.
size_t LocalPairEndpointCountForFixture();
#endif
bool IsLocalSocket(HANDLE owned_object);
bool CanonicalLocalMetadata(HANDLE owned_object, uint64_t requested, uint64_t* canonical);
enum class DatagramOperation : uint32_t { kSend = 1, kBind, kConnect, kShutdown, kOption, kInterface, kMembership, kReceive, kListen, kAccept, kLinger, kStatusFlags, kClose };
enum class DatagramOption : uint32_t {
  kBroadcast, kReceiveBuffer, kSendBuffer, kIpTtl, kIpTos, kIpv6Only,
  kIpv6Hops, kIpv6TrafficClass, kError, kMulticastIf, kMulticastTtl, kMulticastLoop,
  kIpv6MulticastIf, kIpv6MulticastHops, kIpv6MulticastLoop, kNoDelay, kKeepAlive,
  kOobInline, kDontRoute, kReceiveLowWater, kSendLowWater, kKeepIdle, kKeepInterval, kKeepCount, kAcceptConnection, kPassCredentials, kCount
};
struct DatagramPacket {
  Endpoint peer, local;
  uint32_t interface_index = 0;
  std::vector<std::byte> bytes;
  LocalCredentials sender;
  LocalRights rights;
  bool boundary = false;
  size_t offset = 0;  // broker-owned stream queue cursor; never a guest address
};
class DatagramClient {
 public:
  struct Session;
  static std::shared_ptr<DatagramClient> Start(Request request,
      std::function<HANDLE(const Request&)> open, std::function<void()> wake,
      void (*thread_leaving)());
  ~DatagramClient();
  Snapshot State() const;
  bool WaitForChange(uint64_t revision, DWORD milliseconds);
  int Ready();
  int Send(std::span<const std::byte> bytes, const Endpoint* target, bool dont_route = false);
  int Write(std::span<const std::byte> bytes, size_t* sent, bool dont_route = false);
  int SendLocal(std::span<const std::byte> bytes, const LocalRights* rights, size_t* sent);
  int Recv(std::span<std::byte> bytes, DatagramPacket* metadata, size_t* copied,
      size_t* complete, bool peek, bool want_rights = false,
      const LocalCredentials* previous_sender = nullptr);
  int Bind(const Endpoint& endpoint);
  int Connect(const Endpoint& endpoint);  // family 0 disconnects the retained endpoint
  int Shutdown(bool read, bool write);
  int Control(DatagramOption option, bool set, int32_t* value);
  int Interface(bool set, uint32_t* index);
  int Membership(bool join, const Endpoint& group, uint32_t index, const Endpoint* source);
  int Listen(int backlog);
  int Accept(uintptr_t owned_placeholder, Endpoint* peer);
  int Linger(bool set, bool* on, int* seconds);
  int Nonblocking(bool set, bool* on);
  int CommitClose();  // Call after closing the holder's actual placeholder.
  void Close();
 private:
  explicit DatagramClient(std::shared_ptr<Session> session);
  std::shared_ptr<Session> session_;
};
void ServeDatagram(HANDLE pipe, const Request& request, const std::function<bool()>& live,
    const std::function<bool(const Endpoint&, bool binding)>& authorize,
    const std::function<void(const Endpoint&, bool acquired)>& observe = {},
    HANDLE owned_identity = nullptr, const std::function<bool()>& owner_live = {},
    const std::function<HANDLE(uintptr_t)>& duplicate_placeholder = {},
    const std::array<uint8_t, 16>& installation = {},
    LocalCredentials sender = {}, const LocalRightsHooks& rights = {},
    const std::function<bool(const Endpoint&)>& authorize_incoming = {},
    const std::function<void(const Endpoint&, bool acquired)>& observe_receiving = {});

class Client {
 public:
  struct Session;
  // open must authenticate the broker, send the fixed Request, and return an
  // owned pipe. open and wake run on a worker; wake must outlive the Client.
  // thread_leaving registers the actual thread with its native fork exit gate,
  // after all captured callbacks are destroyed but before Windows TLS teardown.
  // Pass nullptr explicitly only when the caller has no native fork facility.
  static std::shared_ptr<Client> Start(Request request,
      std::function<HANDLE(const Request&)> open, std::function<void()> wake,
      void (*thread_leaving)());
  ~Client();
  Snapshot State() const;
  bool WaitForChange(uint64_t revision, DWORD milliseconds);
  // Queue operations never block. Return a Winsock error or zero, with count
  // set on success (including a zero-sized operation, or a read at EOF).
  int Send(std::span<const std::byte> data, size_t* count);
  int Recv(std::span<std::byte> data, size_t* count, bool peek = false);
  int Shutdown(bool read, bool write);
  // Synchronous bounded control on the retained socket; WSA errors are returned
  // unchanged. A timeout retires the session so a late mutation cannot be used.
  int Control(Option option, bool set, int32_t* value);
  void Close();

 private:
  explicit Client(std::shared_ptr<Session> session);
  std::shared_ptr<Session> session_;
};

// The caller owns pipe and must authorize the exact process before dispatch.
// live must check the same enrolled generation and is rechecked during relay.
// Host Winsock endpoints never cross the transport.
void Serve(HANDLE pipe, const Request& request, const std::function<bool()>& live);

}  // namespace gesher::loopback_relay
