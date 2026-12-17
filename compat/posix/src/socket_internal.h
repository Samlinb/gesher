// gesher-base: Winsock behind the Linux socket API.
//
// <winsock2.h> declares socket(), bind(), ... with Windows' types and
// constants, so it cannot share a file with the Linux declarations. The
// Linux side (socket.cc, netdb.cc, fd.cc) sees only gesher-base's headers,
// winsock.cc only Winsock's, and this interface between them uses neither:
// each side translates its own constants to the values here. Failures return
// -1 (or kInvalidSocket) with errno set, in Linux's numbering.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <cstdlib>
#include <memory>
#include <atomic>
#include <mutex>

#include <string>
#include <vector>
#include <utility>
#include "socket_shared_atomic.h"

namespace gesher {
struct NetlinkState;
struct SocketTransferPin;
}  // namespace gesher
namespace gesher::loopback_relay { class Client; class DatagramClient; }

namespace gesher::socket_shared {
class View;
}  // namespace gesher::socket_shared

namespace gesher::ws {

using Socket = uintptr_t;
inline constexpr Socket kInvalidSocket = ~Socket{0};

enum class Family { kUnspec, kInet, kInet6, kUnix, kOther };
enum class Type { kStream, kDgram, kRaw, kSeqpacket, kOther };

// A socket address. Past the family field, Linux's and Winsock's
// sockaddr_in, sockaddr_in6 and sockaddr_un have the same layout, so `data`
// holds those bytes unchanged.
struct Address {
  Family family = Family::kUnspec;
  uint8_t data[126] = {};
  size_t data_len = 0;  // bytes used in `data`
};

// Message flags.
inline constexpr int kMsgOob = 1;
inline constexpr int kMsgPeek = 2;
inline constexpr int kMsgDontRoute = 4;
inline constexpr int kMsgWaitAll = 8;
inline constexpr int kMsgTrunc = 16;
inline constexpr int kMsgCmsgCloexec = 32;
inline constexpr int kMsgControlTrunc = 64;

// Options with an int value. Timeouts are in milliseconds.
enum class Option {
  kReuseAddr, kKeepAlive, kBroadcast, kOobInline, kRcvBuf, kSndBuf, kRcvLowat,
  kSndLowat, kRcvTimeo, kSndTimeo, kError, kType, kAcceptConn, kDontRoute,
  kTcpNoDelay, kTcpKeepIdle, kTcpKeepIntvl, kTcpKeepCnt,
  kIpTos, kIpTtl, kIpMulticastIf, kIpMulticastTtl, kIpMulticastLoop,
  kIpv6UnicastHops, kIpv6MulticastIf, kIpv6MulticastHops, kIpv6MulticastLoop,
  kIpv6V6Only, kIpv6TClass,
};

struct Buffer {
  void* data;
  size_t len;
};

// poll events.
inline constexpr int kPollIn = 1;
inline constexpr int kPollPri = 2;
inline constexpr int kPollOut = 4;
inline constexpr int kPollErr = 8;
inline constexpr int kPollHup = 16;
inline constexpr int kPollNval = 32;
inline constexpr int kPollRdHup = 64;  // POLLRDHUP (reported for AF_UNIX SOCK_SEQPACKET ends)

enum class ConnectState { kInitial, kConnecting, kConnected, kFailed };
enum class Provider { kOther, kNativeIpv4Tcp, kNativeIpv4Udp };
struct ConnectOperation;

// Before publication these use local storage. A canonical socket binds them
// once to its section; every imported description then reads the same words.
class SharedSocketFlag {
 public:
  explicit SharedSocketFlag(bool value = false) : local_(value) {}
  operator bool() const { return load(); }
  bool operator=(bool value) { store(value); return value; }
  bool load(std::memory_order order = std::memory_order_seq_cst) const {
    if (auto* word = word_.load(std::memory_order_acquire)) return (socket_shared::Read(word) & bit_) != 0;
    return local_.load(order);
  }
  void store(bool value, std::memory_order order = std::memory_order_seq_cst) {
    if (auto* word = word_.load(std::memory_order_acquire)) {
      socket_shared::ChangeBits(word, bit_, value ? bit_ : 0);
    } else local_.store(value, order);
  }
  void Bind(volatile uint64_t* word, uint64_t bit) {
    bit_ = bit;
    word_.store(word, std::memory_order_release);
  }
 private:
  std::atomic<bool> local_;
  std::atomic<volatile uint64_t*> word_{nullptr};
  uint64_t bit_ = 0;
};

class SharedSocketWord {
 public:
  explicit SharedSocketWord(uint64_t value = 0) : local_(value) {}
  uint64_t load(std::memory_order order = std::memory_order_seq_cst) const {
    if (auto* word = word_.load(std::memory_order_acquire)) return socket_shared::Read(word);
    return local_.load(order);
  }
  void store(uint64_t value, std::memory_order order = std::memory_order_seq_cst) {
    if (auto* word = word_.load(std::memory_order_acquire)) socket_shared::Write(word, value);
    else local_.store(value, order);
  }
  bool compare_exchange_strong(uint64_t& expected, uint64_t desired) {
    if (auto* word = word_.load(std::memory_order_acquire)) return socket_shared::CompareExchange(word, &expected, desired);
    return local_.compare_exchange_strong(expected, desired);
  }
  void Bind(volatile uint64_t* word) { word_.store(word, std::memory_order_release); }
 private:
  std::atomic<uint64_t> local_;
  std::atomic<volatile uint64_t*> word_{nullptr};
};

struct SocketDescription {
  // Only the PC-local TCP relay uses this backend; the ordinary native socket
  // retains its original AppContainer identity for all other operations.
  std::shared_ptr<gesher::loopback_relay::Client> relay;  // error_mutex
  std::shared_ptr<gesher::loopback_relay::DatagramClient> datagram_relay;  // error_mutex
  std::atomic<bool> broker_stream{false};
  // Confirmed retained-socket mutations survive AF_UNSPEC and native reconnect.
  std::vector<std::pair<Option, int>> relay_option_values;  // native_call_mutex
  bool relay_error_recorded = false;  // error_mutex; SO_ERROR is consumed once
  int relay_connect_timeout = 0;  // captured SO_SNDTIMEO, milliseconds
  bool relay_eligible = true;  // immutable: imported descriptors retain their original native authority
  std::shared_ptr<socket_shared::View> shared;
  // This explicit section handle belongs to the native SOCKET ownership.
  // Physical close commits its release even while inspection snapshots retain
  // the description/view. A failed close keeps it in the native quarantine.
  uintptr_t shared_capability = 0;
  uintptr_t shared_gate_owner = 0;  // incoming gate until its validated view owns a duplicate
  std::shared_ptr<gesher::NetlinkState> netlink;
  int (*netlink_poll)(gesher::NetlinkState&, int) = nullptr;  // non-null only for AF_NETLINK descriptors
  std::atomic<ConnectState> state{ConnectState::kInitial};
  Provider provider = Provider::kOther;  // exact base-provider identity before publication
  bool native_nonblocking_datagram = false;  // immutable after ownership registration
  uint64_t connect_generation = 0;  // error_mutex; never a numeric fd identity
  int connect_result = 0, connect_error = 0;  // completion / caller-unread token
  uint64_t refusal_generation = 0;  // positively completed ConnectEx refusal only
  bool native_closed = false, native_closing = false;  // short native lifetime transaction
  bool legacy_connect_active = false;  // non-owned connect/disconnect serialization
  std::shared_ptr<ConnectOperation> connect_operation;  // cleared after drain
  SharedSocketFlag nonblocking{false};
  std::atomic<bool> reuse_addr{false};
  // Edge-triggered and exclusive epoll registrations (epoll_progress.cc):
  // bytes received (connections accepted on a listener) through this
  // description, and sends that came up short (EAGAIN or partial).
  std::atomic<uint64_t> edge_consumed{0}, edge_short_writes{0};
  std::mutex error_mutex;
  std::mutex status_mutex;
  std::mutex native_call_mutex;  // legacy control call vs physical close, never poll
  Socket quarantined_socket = kInvalidSocket;
  std::shared_ptr<SocketDescription> failed_close_owner;  // explicit failure quarantine
  std::shared_ptr<SocketDescription> failed_close_next;  // retry queue; no allocation on close failure
  bool failed_close_queued = false;  // quarantine queue mutex
  size_t descriptor_refs = 0;  // fd.cc's table mutex; snapshots are not fd refs
  // AF_UNIX socketpair (ADR 0088). Set by socketpair before it returns the fds.
  // A datagram pair (SOCK_SEQPACKET, SOCK_DGRAM) frames each datagram with the
  // sender's credentials (winsock.cc's UnixDatagramHeader); SO_PASSCRED delivers them.
  std::atomic<bool> unix_datagram_pair{false};
  SharedSocketFlag pass_credentials{false};  // SO_PASSCRED
  SharedSocketFlag recv_pktinfo{false};  // IP_PKTINFO: recvmsg delivers in_pktinfo
  // A stream pair (SOCK_STREAM): SCM_RIGHTS goes through the broker's queue for
  // the connection, keyed by both loopback ports (stream_ports: local << 16 |
  // peer, 0 until first needed), at stream positions that SendOwned and
  // RecvOwned keep (binder_wire.h's kStreamPositionsPrefix).
  std::atomic<bool> unix_stream_pair{false};
  std::atomic<uint32_t> stream_ports{0};
  // An end of a named (filesystem) AF_UNIX stream connection whose client
  // bound a hidden name (ADR 0088, N43): SCM_RIGHTS as on a stream pair, by
  // the slots the broker allocated for its ends (named_slots: local << 32 |
  // peer, 0 until first needed).
  SharedSocketFlag unix_named_stream{false};
  SharedSocketWord named_slots{0};
  // SO_LINGER of an AF_UNIX pair end (any of the three): 0 off, else 1 +
  // seconds. Recorded only, as Linux does; never set on the loopback socket.
  std::atomic<int> unix_linger{0};
  bool has_peer_credentials = false;  // SO_PEERCRED: the pair's creator, as on Linux
  int32_t peer_pid = 0;
  uint32_t peer_uid = 0, peer_gid = 0;
  // AF_UNIX SOCK_SEQPACKET socketpair (N44): a loopback TCP connection, kept
  // natively nonblocking (native_nonblocking_datagram), that carries framed
  // records (winsock.cc's UnixRecordHeader). unix_datagram_pair is also set:
  // credentials and SCM_RIGHTS travel in each record's header as in a datagram.
  std::atomic<bool> unix_seqpacket_pair{false};
  // shutdown(SHUT_WR) sent the end-of-records marker; SHUT_RD stops reads.
  std::atomic<bool> seqpacket_write_shutdown{false}, seqpacket_read_shutdown{false};
  // The peer reset the connection (closed with records unread): 1 until a
  // read reports ECONNRESET once, then 2 (reads return 0, writes EPIPE).
  std::atomic<int> seqpacket_reset{0};
  // The peer's reset marker is queued behind records: ECONNRESET was reported
  // first (as Linux reports the pending error), the records are read next.
  std::atomic<bool> seqpacket_reset_early{false};
  // The peer's end arrived and the queue, walked once, held no reset marker:
  // nothing arrives after that end, so the walk is not repeated.
  std::atomic<bool> seqpacket_gone_scanned{false};
  // A read took the peer's end marker (its SHUT_WR): reads return 0 from now on.
  std::atomic<bool> seqpacket_peer_write_shutdown{false};
  // What Windows did not take of the last record sent (send mutex): it goes
  // out before anything else, and the end is not writable meanwhile.
  std::vector<char> seqpacket_tail;
  size_t seqpacket_tail_at = 0;
  std::atomic<bool> seqpacket_tail_pending{false};
  // SO_RCVBUF as the application set it; the native buffer stays large enough
  // for a whole record (winsock.cc's kSeqpacketNativeReceive).
  std::atomic<int> seqpacket_rcvbuf{212992};
  // A record is read (peeked header, then whole) and written as one unit.
  std::mutex seqpacket_send_mutex, seqpacket_recv_mutex;
};

// A group of descriptors deposited with binderd's broker (SCM_RIGHTS, ADR 0088
// section 3): its token, and how many descriptors it holds.
struct RightsToken {
  uint64_t value[2] = {};
  uint32_t count = 0;
  uintptr_t carrier = 0;  // actual receiver-owned socket, never token authority alone
};

// A process's credentials as SCM_CREDENTIALS and SO_PEERCRED carry them.
struct UnixCredentials {
  int32_t pid = 0;
  uint32_t uid = 0, gid = 0;
};
// This process's credentials (socket.cc: the Linux side computes them).
UnixCredentials LocalCredentials();
struct PollEntry {
  Socket socket;
  int events;
  int revents;
  std::shared_ptr<SocketDescription> description;
};

// Starts Winsock once; false (errno set) if it cannot.
bool Startup();
Provider ClassifyProvider(Socket s);  // exact provider identity, never SO_ERROR
int ConfigureOwnedDatagram(Socket s);  // -1 failure, 0 other socket, 1 permanent native NB UDP

Socket Open(Family family, Type type, int protocol, bool process_binding = true);
int StartLoopbackRelay(Socket socket, const Address& target,
                        const std::shared_ptr<SocketDescription>& description);
bool IsLoopbackRelayTarget(const Address& target);
int AwaitLoopbackRelay(const std::shared_ptr<SocketDescription>& description, bool nonblocking);
bool HasLoopbackRelay(const std::shared_ptr<SocketDescription>& description);
bool HasDatagramRelay(const std::shared_ptr<SocketDescription>& description);
bool RelayListening(const std::shared_ptr<SocketDescription>& description);
int StartDatagramRelay(Socket socket, Family family, const std::shared_ptr<SocketDescription>& description,
                       bool stream = false, bool attaching = false);
int AttachDatagramRelay(Socket socket, const std::shared_ptr<SocketDescription>& description);
int AttachLocalRelay(Socket socket, const std::shared_ptr<SocketDescription>& description, bool attaching);
int DatagramConnect(const Address& address, const std::shared_ptr<SocketDescription>& description);
int DatagramBind(const Address& address, const std::shared_ptr<SocketDescription>& description);
int DatagramInterface(bool set, uint32_t* index, const std::shared_ptr<SocketDescription>& description);
int RetainedListen(int backlog, const std::shared_ptr<SocketDescription>& description);
Socket RetainedAccept(Socket socket, Address* peer, const std::shared_ptr<SocketDescription>& description);
int RetainedLinger(bool set, bool* on, int* seconds, const std::shared_ptr<SocketDescription>& description);
int RetainedNonblocking(bool set, bool* on, const std::shared_ptr<SocketDescription>& description);
int RetainedPassCredentials(bool set, bool* on, const std::shared_ptr<SocketDescription>& description);
int LoopbackRelayOption(const std::shared_ptr<SocketDescription>& description,
                        Option option, bool set, int* value);
int PollLoopbackRelay(const std::shared_ptr<SocketDescription>& description, int events);
int DisconnectLoopbackRelay(Socket socket, const std::shared_ptr<SocketDescription>& description);
bool NativeListenerMatches(Socket socket, const Address& target,
                            const std::shared_ptr<SocketDescription>& description);
int Close(Socket s, const std::shared_ptr<SocketDescription>& description = {}, bool retain_failure = false);
bool NativeSocketKind(Socket s, uint32_t* family, uint32_t* type);
bool InitializeSharedSocket(Socket s, SocketDescription& description, bool force = false);
void BindSharedSocket(SocketDescription& description, uintptr_t capability,
                      const std::shared_ptr<socket_shared::View>& view);
bool NativeNonblocking(const SocketDescription& description);
int SetLogicalNonblocking(Socket s, SocketDescription& description, bool on);
int AwaitSharedConnect(Socket s, const std::shared_ptr<SocketDescription>& description, bool nonblocking,
                        uint64_t deadline = 0);
int ConnectShared(Socket s, const Address& address, std::shared_ptr<SocketDescription>& description,
                   bool* managed);
int SharedConnectError(SocketDescription& description, bool consume);
class SocketOperationLease {
 public:
  explicit SocketOperationLease(const std::shared_ptr<SocketDescription>& description);
  ~SocketOperationLease();
  SocketOperationLease(const SocketOperationLease&) = delete;
  SocketOperationLease& operator=(const SocketOperationLease&) = delete;
  int Error() const { return error_; }
  void Reset();
 private:
  std::shared_ptr<SocketDescription> description_;
  std::shared_ptr<SocketDescription> capability_owner_;
  uintptr_t capability_ = 0;
  int error_ = 0;
};
Socket Duplicate(Socket s);  // a second socket for the same endpoint
int SetNonBlocking(Socket s, bool on);
int Bind(Socket s, const Address& address, const std::shared_ptr<SocketDescription>& description = {});
int Connect(Socket s, const Address& address);  // EINPROGRESS when non-blocking
int ConnectLegacy(Socket s, const Address& address, const std::shared_ptr<SocketDescription>& description,
                  void (*before_native)(void*) = nullptr, void* context = nullptr);
// Start under the descriptor transaction, then wait only after releasing it.
// The native operation always uses ConnectEx, independent of FIONBIO mode.
std::shared_ptr<ConnectOperation> StartConnect(Socket s, const Address& address,
    const std::shared_ptr<SocketDescription>& description);
int AwaitConnect(const std::shared_ptr<ConnectOperation>& operation, bool nonblocking);
// Internal lifetime evidence: waits for the actual WinAPI reaper thread exit.
int AwaitConnectRetirement(const std::shared_ptr<ConnectOperation>& operation, int timeout_ms);
struct OwnerCensus { uint32_t handles = 0, threads = 0; };
bool ReadConnectOwnerCensus(OwnerCensus* result);  // read-only HOST lifetime evidence
void RefreshConnect(const std::shared_ptr<SocketDescription>& description);
int Listen(Socket s, int backlog, const std::shared_ptr<SocketDescription>& description = {});
Socket Accept(Socket s, Address* peer);
int GetSockName(Socket s, Address* address, const std::shared_ptr<SocketDescription>& description = {});
int GetPeerName(Socket s, Address* address, const std::shared_ptr<SocketDescription>& description = {});
int Shutdown(Socket s, bool read, bool write, const std::shared_ptr<SocketDescription>& description = {});
int Available(Socket s, int* bytes, const std::shared_ptr<SocketDescription>& description = {});  // FIONREAD
int BindInterface(Socket s, uint32_t ifindex);
int BoundInterface(Socket s, uint32_t* ifindex);
int SetProcessInterface(uint32_t ifindex);
uint32_t ProcessInterface();
int ValidateInterface(uint32_t ifindex);
int DnsServers(uint32_t ifindex, std::vector<Address>* servers, uint32_t* selected = nullptr);
bool RawDnsUsesBroker();
int RawDnsQuery(uint32_t index, const uint8_t* packet, size_t size, uint32_t flags,
                uint32_t budget_ms, const std::atomic<bool>& cancelled, std::vector<uint8_t>* answer);

// Gather/scatter I/O; `to`/`from` may be null.
ptrdiff_t Send(Socket s, const Buffer* buffers, size_t count, int flags, const Address* to);
ptrdiff_t Recv(Socket s, Buffer* buffers, size_t count, int flags, Address* from,
               int* result_flags = nullptr);
bool CopyFromUser(void* destination, const void* source, size_t size);
bool CopyToUser(void* destination, const void* source, size_t size);
// Owned UDP keeps native I/O nonblocking; logical blocking, timeout and caller
// cancellation are implemented without changing the shared native socket mode.
// On an AF_UNIX datagram pair, `rights` (deposited descriptors) travel in the
// datagram's header; RecvOwned stores a received datagram's in `rights`, or,
// when that is null, discards them as Linux does for a reader without control
// data (a peek leaves them).
ptrdiff_t SendOwned(Socket s, const Buffer* buffers, size_t count, int flags, const Address* to,
                    std::shared_ptr<SocketDescription>& description, bool dont_wait = false,
                    const RightsToken* rights = nullptr,
                    const std::vector<int>* descriptors = nullptr, uint64_t limit = UINT64_MAX);
// On an AF_UNIX datagram pair (SocketDescription::unix_datagram_pair) both add
// and remove the framing header: callers see only the payload. RecvOwned
// stores the sender's credentials in `credentials` when it is not null.
// On an AF_UNIX stream pair both keep the end's stream position, and a read
// (not a peek) takes the descriptors sent with the bytes it returns, those whose
// first byte is among them: into `stream_rights`, or, when that is null,
// discards them as Linux does for a reader without control data.
ptrdiff_t RecvOwned(Socket s, Buffer* buffers, size_t count, int flags, Address* from,
                    std::shared_ptr<SocketDescription>& description, bool dont_wait = false,
                    int* result_flags = nullptr, UnixCredentials* credentials = nullptr,
                    RightsToken* rights = nullptr, std::vector<int>* stream_rights = nullptr);
// Bytes of the next datagram's payload on an AF_UNIX datagram pair (FIONREAD).
int UnixDatagramPayload(int available);
// AF_UNIX SOCK_SEQPACKET pairs (N44, SocketDescription::unix_seqpacket_pair).
// Configures a new loopback TCP socket of a pair before it connects: native
// buffers that hold a whole record; nonblocking is set by the caller.
int ConfigureUnixSeqpacket(Socket s);
// FIONREAD: the payload bytes of every complete record queued, as Linux's
// SIOCINQ counts a SOCK_SEQPACKET queue.
int UnixSeqpacketAvailable(Socket s, SocketDescription& description, int* bytes);
// shutdown(2): SHUT_WR queues an end-of-records marker after the records
// already sent (the peer reads them, then 0, and may still write); SHUT_RDWR
// also ends the connection's sending side, so the peer's writes fail (EPIPE).
int UnixSeqpacketShutdown(Socket s, SocketDescription& description, bool read, bool write);
// Poll's result for a seqpacket end (the description's error mutex held):
// adjusts native revents `r` (whole records only, no writable while a tail
// is pending, kSeqpacketPollRdHup for POLLRDHUP, POLLERR until a reset is read).
inline constexpr short kSeqpacketPollRdHup = 0x4000;  // a bit no WSAPOLLFD event uses
short SeqpacketPollAdjust(Socket s, SocketDescription& description, short r, int events, bool* suppressed);
// Do `n` bytes queued at a seqpacket end hold the peer's reset marker? The
// walk stops at a record not wholly inside them (tests: seqpacket_queue_host_test).
bool SeqpacketQueueHoldsReset(const char* queued, size_t n);
// The slots of a stream connection's ends (binder_wire.h): a stream pair
// end's loopback ports (SocketDescription::stream_ports), a named stream end's
// broker slots (named_slots), cached there; false with errno if they cannot
// be known.
bool StreamSlots(Socket s, SocketDescription& description, uint32_t* local, uint32_t* peer);
bool SharedStreamSlots(Socket s, SocketDescription& description, uint32_t* local, uint32_t* peer);
// The queue key of the direction from slot `sender` to slot `receiver`.
inline uint64_t StreamQueue(uint32_t receiver, uint32_t sender) {
  return static_cast<uint64_t>(receiver) << 32 | sender;
}

// IP_PKTINFO of an IPv4 datagram: the interface it arrived on, its
// destination address and the local address it was received at (Linux's
// ipi_spec_dst, fib_compute_spec_dst), each 4 bytes in network order.
struct PacketInfo {
  bool valid = false;
  uint32_t ifindex = 0;
  uint8_t address[4] = {};
  uint8_t local[4] = {};
};
// Asks Windows to report each received IPv4 datagram's packet information.
int SetPacketInfo(Socket s, bool on);
// While set on this thread, a UDP receive (Recv) stores its IPv4 datagram's
// packet information there (a dual-stack IPv6 socket's v4-mapped ones too) (valid = false if there was none). Null: none.
void SetReceivePacketInfo(PacketInfo* info);

int GetOption(Socket s, Option option, int* value);
int SetOption(Socket s, Option option, int value);
int GetLinger(Socket s, bool* on, int* seconds);
int SetLinger(Socket s, bool on, int seconds);
// Joins or leaves a multicast group (any-source when `source` is null).
// IPv4 addresses are 4 bytes, IPv6 16, in network order.
int Membership(Socket s, bool join, Family family, const uint8_t* group, uint32_t ifindex,
               const uint8_t* source, const std::shared_ptr<SocketDescription>& description);

// Returns how many entries have revents set, 0 on timeout (timeout_ms < 0
// waits forever). A `wake` socket (NewWakeSocket) is waited on too; it does
// not count, and *woken says whether it was readable.
using NativePollObserver = void (*)(bool before, int result, int native_error, void*);
int Poll(PollEntry* entries, size_t count, int timeout_ms,
         NativePollObserver observer = nullptr, void* context = nullptr,
         Socket wake = kInvalidSocket, bool* woken = nullptr);

// WSAPoll waits for sockets only. A wake socket is a nonblocking loopback
// datagram socket that Wake(port) makes readable from any thread, so a Poll
// can also return for readiness that has no socket (pipes, eventfds).
Socket NewWakeSocket(uint16_t* port);
void Wake(uint16_t port);
void DrainWakeSocket(Socket s);
void CloseWakeSocket(Socket s);

// --- names --------------------------------------------------------------------

enum class GaiError {
  kOk, kBadFlags, kNoName, kAgain, kFail, kNoData, kFamily, kSocktype, kService,
  kMemory, kSystem, kOverflow,
};

inline constexpr int kAiPassive = 1;
inline constexpr int kAiCanonName = 2;
inline constexpr int kAiNumericHost = 4;
inline constexpr int kAiNumericServ = 8;
inline constexpr int kAiV4Mapped = 16;
inline constexpr int kAiAll = 32;
inline constexpr int kAiAddrConfig = 64;

struct AddrInfo {
  int flags = 0;
  Family family = Family::kUnspec;
  Type type = Type::kOther;  // kOther: any
  int protocol = 0;
  Address address;
  std::string canonname;
};

bool BrokeredNameResolutionAvailable();
GaiError Resolve(const char* node, const char* service, const AddrInfo* hints,
                 std::vector<AddrInfo>* results, uint32_t ifindex = UINT32_MAX);

inline constexpr int kNiNumericHost = 1;
inline constexpr int kNiNumericServ = 2;
inline constexpr int kNiNoFqdn = 4;
inline constexpr int kNiNameReqd = 8;
inline constexpr int kNiDgram = 16;

GaiError ReverseResolve(const Address& address, char* host, size_t host_len, char* serv,
                     size_t serv_len, int flags);

// Legacy database results own every byte. No Winsock pointer or 16-bit host
// field crosses this boundary; netdb.cc publishes Linux-layout TLS objects.
enum class HostError { kOk, kNotFound, kAgain, kNoRecovery, kNoData, kInternal };
struct LegacyHost {
  std::unique_ptr<char, decltype(&std::free)> storage{nullptr, &std::free};
  char* name = nullptr;
  char** aliases = nullptr;
  Family family = Family::kOther;
  size_t length = 0;
  char** addresses = nullptr;
};
struct LegacyService {
  std::unique_ptr<char, decltype(&std::free)> storage{nullptr, &std::free};
  char* name = nullptr;
  char** aliases = nullptr;
  uint16_t port = 0;  // network byte order, without signed-short extension
  char* protocol = nullptr;
};
HostError LegacyHostByName(const char* name, LegacyHost* result);
HostError LegacyHostByAddress(const void* address, size_t length, Family family,
                             LegacyHost* result);
bool LegacyServiceByName(const char* name, const char* protocol, LegacyService* result);
bool LegacyServiceByPort(int port, const char* protocol, LegacyService* result);

// inet_pton/inet_ntop for kInet and kInet6.
int Pton(Family family, const char* text, void* out);
bool Ntop(Family family, const void* in, char* out, size_t out_len);

// --- interfaces -------------------------------------------------------------

inline constexpr unsigned kIfUp = 1;
inline constexpr unsigned kIfRunning = 2;
inline constexpr unsigned kIfLoopback = 4;
inline constexpr unsigned kIfBroadcast = 8;
inline constexpr unsigned kIfMulticast = 16;
inline constexpr unsigned kIfPointToPoint = 32;

struct InterfaceAddress {
  Address address;
  int prefix_len;
};

struct Interface {
  std::string name;
  uint32_t index = 0;
  unsigned flags = 0;
  uint32_t mtu = 0;
  uint8_t hardware[8] = {};
  size_t hardware_len = 0;
  std::vector<InterfaceAddress> addresses;
};

bool ListInterfaces(std::vector<Interface>* interfaces);

}  // namespace gesher::ws

// --- socket fds (fd.cc; Linux side only) ------------------------------------
//
// A socket's fd is a CRT fd open on NUL, which reserves the number in the
// CRT's table, mapped here to its socket. close, read, write, dup and dup2
// (fd.cc) check the map before the CRT; CRT functions that do not see a
// socket's fd as an empty device.
namespace gesher {

struct SocketFd {
  ws::Socket socket = ws::kInvalidSocket;
  bool initial_nonblocking = false;  // registration hint; live flags are shared
  // Open-description lifetime: dup/dup2 retain the same connect lifecycle.
  std::shared_ptr<ws::SocketDescription> description;
  bool initial_relay_eligible = true;
};

// Immutable operation dependencies for real CI barriers. The POSIX entries
// pass nullptr; no global mutable hook or guest symbol exists. Connect result
// -2 identifies a held legacy lease before its native call; other observations
// follow actual submission. Poll observes the held production snapshots.
using ConnectObserver = void (*)(ws::Socket, int, int, void*);
int ConnectWithObserver(int fd, const void* address, uint32_t length, ConnectObserver observer, void* context);
using PollObserver = void (*)(void*);
int PollWithObserver(void* records, size_t count, int timeout_ms, PollObserver observer, void* context,
                     ws::NativePollObserver native_observer = nullptr, void* native_context = nullptr);

// SCM_RIGHTS through binderd's descriptor broker (unix_rights.cc). Each
// returns false with errno set; EOPNOTSUPP when there is no broker.
bool UnixRightsAvailable();
// Broker-managed AF_UNIX endpoints (bind/listen/connect/pair registration).
// The protected endpoint keeps its relay sockets and has no such broker.
bool ManagedUnixAvailable();
// Compatibility probe for the process regression fixture only. Rights v11
// refuses this retired split deposit with EOPNOTSUPP and zero token words.
// Production sendmsg uses PrepareSocketSend/SendPreparedSocket so descriptors
// and native payload commit together, including when an RPC reply is lost.
bool DepositRights(const std::vector<int>& fds, uint64_t queue, uint64_t position,
                   uint64_t length, uint64_t limit, uintptr_t socket, ws::RightsToken* token);
// The deposited descriptors as new fds here (-1 for one that could not be
// adopted). With `fds` null, the descriptors are discarded. close_on_exec
// belongs to this receive, not to the sender's descriptor or the shared OFD.
bool ClaimRights(const ws::RightsToken& token, std::vector<int>* fds, bool close_on_exec = false);
// A datagram peek installs independent descriptors and leaves its group queued.
bool PeekRights(const ws::RightsToken& token, std::vector<int>* fds, bool close_on_exec);
// The groups of a stream connection's queue whose position is below `limit`;
// `socket` is the caller's handle of the receiving end.
bool TakeRights(uint64_t queue, uint64_t limit, uintptr_t socket, std::vector<int>* fds,
                bool close_on_exec = false);
// The first group waiting in a stream connection's queue: where its bytes
// begin and where a read that takes it must end (the end of the bytes sent
// with it, or the next group's first byte). False with ENOENT if none waits.
bool BoundRights(uint64_t queue, uintptr_t socket, uint64_t* position, uint64_t* end);
// The last handle of the stream connection end at `slot` closes: what waits
// in its queue is released, and deposits for it fail with EPIPE.
void RetireStream(uint32_t slot, uint64_t queue, uintptr_t socket);
// A sender's deposit whose message was not sent: discarded, if still queued.
void CancelRights(const ws::RightsToken& token);
// Whether a group waits in the queue of a connection whose receiving end is
// at `slot` at a position below `end` (the broker's doorbell): a cheap check
// before TakeRights.
bool RightsDue(uint32_t slot, uint64_t end);
// Stream positions (binder_wire.h): the bytes the stream connection end at
// `slot` has sent (`sent`) or received. StartStream sets both to 0 for a new
// pair (at its loopback port); AdvanceStream adds `bytes` and returns the new
// position. Without a broker they are 0 and stay so.
void StartStream(uint16_t port);
uint64_t StreamPosition(uint32_t slot, bool sent);
uint64_t AdvanceStream(uint32_t slot, bool sent, uint64_t bytes);
// Named stream connections (binder_wire.h's kRightsNamed): the broker's
// prefix of hidden names ("" without a broker, or one without it), and the
// slots of the connection whose end `socket` is (EOPNOTSUPP if it is not an
// end of a connection whose client bound a hidden name).
std::string HiddenNamePrefix();
bool NamedStreamSlots(uintptr_t socket, uint32_t* local, uint32_t* peer);
bool NamedStreamSlots(uintptr_t socket, uintptr_t section, uint64_t gate,
                      uint32_t* local, uint32_t* peer);
// Does the AF_UNIX `address` name a hidden name (that prefix)? Gesher
// reports such a name as an unnamed address, as Linux reports a client that
// bound none.
bool IsHiddenUnixName(const ws::Address& address);
// A new random hidden name, for a client to bind; the
// file of one whose connect was refused.
bool NewHiddenName(ws::Address* address);
void RemoveHiddenName(const ws::Address& address);

// Managed native AF_UNIX operations. Wrappers pin the exact native/section/
// gate triplet before RPC and release it after leaving the transport mutex.
// Connect managed=false means the caller performs its ordinary native connect
// without a hidden bind. Accept returns owned handles, after staging ACK.
int ManagedSocketBind(const SocketFd& state, const ws::Address& actual, const ws::Address& public_name);
int ManagedSocketListen(const SocketFd& state, int backlog);
int ManagedSocketConnect(const SocketFd& state, const ws::Address& address, bool* managed);
int ManagedSocketConnect(const std::shared_ptr<SocketTransferPin>& pin,
                          const ws::Address& address, bool* managed);
int ManagedSocketAccept(const SocketFd& state, uintptr_t* socket, uint64_t* gate,
                        uintptr_t* section, ws::Address* peer);
int RegisterSharedSocketPair(const SocketFd& first, const SocketFd& second);
int ManagedSocketShutdown(const std::shared_ptr<SocketTransferPin>& pin, bool read, bool write);
// Best-effort synchronous collection after releasing a capability. Preserves
// errno and runs with neither endpoint gate nor transport mutex held.
void RefreshSocketLifetimes();

// Prepared managed I/O retains the exact endpoint and outgoing descriptors
// through all readiness waits. One submission is one nonblocking broker-owned
// native operation; a lost reply is never replayed. No caller gate is held.
struct PreparedSocketSend;
int PrepareSocketSend(const SocketFd& state, const ws::Buffer* buffers, size_t count,
                       int flags, const std::vector<int>& rights, uint64_t limit,
                       std::shared_ptr<PreparedSocketSend>* prepared);
ptrdiff_t SendPreparedSocket(const std::shared_ptr<PreparedSocketSend>& prepared);
struct PreparedSocketReceive;
int PrepareSocketReceive(const SocketFd& state, std::shared_ptr<PreparedSocketReceive>* prepared);
ptrdiff_t ReceivePreparedSocket(const std::shared_ptr<PreparedSocketReceive>& prepared,
                                ws::Buffer* buffers, size_t count, int flags, int* result_flags,
                                ws::UnixCredentials* credentials, std::vector<int>* rights,
                                bool* boundary);

// Takes ownership of `state.socket`: returns its new fd, or -1 with errno set
// (the socket is then closed).
int RegisterSocket(const SocketFd& state);
// Registers an in-process AF_NETLINK descriptor backed by `netlink`.
int RegisterNetlinkSocket(bool nonblocking, int sock_type);
// False if fd is not a socket.
bool LookupSocket(int fd, SocketFd* state);
bool HasNativeListener(const ws::Address& target, const std::shared_ptr<ws::SocketDescription>& exclude);
// Another fd than `except` on the same socket description, or -1: an epoll
// registration outlives the closed number while the socket stays open.
int FindSocketAlias(const void* description, int except);
// A send that came up short may end an edge-triggered epoll registration's
// reported writability: wakes waits once such a registration exists (epoll.cc).
void WakeEdgeWaiters();

}  // namespace gesher
