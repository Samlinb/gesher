// Deterministic native-boundary tests of the complete production broker I/O
// include.  Native handles, the named-pipe peer, and Winsock completions are
// controlled here; all request parsing, framing, queue/counter commits,
// partial-record ownership, shutdown, and retirement are production code.
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>
#include "binder_wire.h"
#include "socket_shared_wire.h"

#define WINAPI
using HANDLE = void*;
using HMODULE = void*;
using DWORD = uint32_t;
using ULONG = uint32_t;
using LONG64 = int64_t;
using PUCHAR = unsigned char*;
constexpr int FALSE = 0;
constexpr DWORD ERROR_SUCCESS = 0, ERROR_TIMEOUT = 1460, ERROR_INVALID_HANDLE = 6;
constexpr DWORD DUPLICATE_SAME_ACCESS = 2;
constexpr ULONG BCRYPT_USE_SYSTEM_PREFERRED_RNG = 2;
#define BCRYPT_SUCCESS(value) ((value) >= 0)
namespace wire = gesher::binder_wire;
namespace socket_shared = gesher::socket_shared;

namespace fixture {
unsigned checks = 0, failures = 0, gate_depth = 0;
uint64_t busy_gate = 0;
DWORD gate_failure = ERROR_TIMEOUT;
void Check(bool value, const char* what) {
  ++checks;
  if (!value) { ++failures; std::fprintf(stderr, "FAIL broker I/O: %s\n", what); }
}
struct Native {
  unsigned id;
  bool datagram = false, read_shutdown = false, write_shutdown = false, closed = false, fin = false;
  bool type_failure = false, short_type = false, linger = false;
  bool linger_get_failure = false, linger_set_failure = false, loopback = true;
  uint16_t family = 2;
  int forced_type = 0;
  int name_error = 0;
  std::string unix_name;
  std::weak_ptr<Native> peer;
  std::vector<uint8_t> stream;
  std::deque<std::vector<uint8_t>> datagrams;
};
enum class Kind { kNative, kCapability, kGate, kFile };
struct Handle { Kind kind; std::shared_ptr<Native> native; uint64_t endpoint = 0; };
std::map<uintptr_t, Handle> handles;
uintptr_t next_handle = 100;
int native_error = 0, fail_send = 0, fail_recv = 0, fail_shutdown = 0;
unsigned native_modes = 0;
uintptr_t last_shutdown = 0;
size_t short_send = SIZE_MAX, short_recv = SIZE_MAX;
unsigned sends = 0, receives = 0, shutdowns = 0, reaps = 0;
unsigned type_queries = 0, linger_queries = 0, linger_sets = 0, pair_closes = 0;
bool expect_group_at_send = false, observed_group = false;
bool named = false;
unsigned fail_close_id = 0;
HANDLE fail_close_handle = nullptr;
HANDLE kill_after_send[3]{};
HANDLE kill_after_recv[3]{};
HANDLE Make(Handle value) { const auto id = ++next_handle; handles.emplace(id, std::move(value)); return reinterpret_cast<HANDLE>(id); }
Handle* Get(HANDLE value) { auto found = handles.find(reinterpret_cast<uintptr_t>(value)); return found == handles.end() ? nullptr : &found->second; }
}

namespace gesher::socket_shared {
uint64_t Read(const volatile uint64_t* word) { return *word; }
void Write(volatile uint64_t* word, uint64_t value) { *word = value; }
uint64_t Add(volatile uint64_t* word, uint64_t value) { const uint64_t next = *word + value; *word = next; return next; }
void ChangeBits(volatile uint64_t* word, uint64_t clear, uint64_t set) { *word = (*word & ~clear) | set; }
class View {
 public:
  State state{};
  State* Data() { return &state; }
  Identity Id() const { return state.endpoint; }
  uint64_t Flags() const { return state.flags; }
};
DWORD SameObject(HANDLE first, HANDLE second, bool* same) {
  const auto* a = fixture::Get(first); const auto* b = fixture::Get(second);
  if (!a || !b) return ERROR_INVALID_HANDLE;
  *same = a->kind == fixture::Kind::kNative && b->kind == fixture::Kind::kNative && a->native == b->native;
  return ERROR_SUCCESS;
}
class Gate {
 public:
  explicit Gate(const std::shared_ptr<View>& view, DWORD) : owned_(view->Id().word[0] != fixture::busy_gate) {
    if (owned_) ++fixture::gate_depth;
  }
  ~Gate() { if (owned_) --fixture::gate_depth; }
  DWORD Error() const { return owned_ ? ERROR_SUCCESS : fixture::gate_failure; }
 private:
  bool owned_;
};
}

HANDLE GetCurrentProcess() { return reinterpret_cast<HANDLE>(1); }
int CloseHandle(HANDLE handle) {
  if (fixture::fail_close_handle == handle) { fixture::fail_close_handle = nullptr; return 0; }
  return fixture::handles.erase(reinterpret_cast<uintptr_t>(handle)) != 0;
}
int DuplicateHandle(HANDLE, HANDLE source, HANDLE, HANDLE* result, DWORD, int, DWORD) {
  auto* found = fixture::Get(source);
  if (!found) return 0;
  *result = fixture::Make(*found);
  return 1;
}
LONG64 InterlockedAdd64(volatile LONG64* value, LONG64 add) { const LONG64 next = *value + add; *value = next; return next; }
int BCryptGenRandom(void*, PUCHAR bytes, ULONG count, ULONG) {
  static uint64_t next = 17;
  std::memset(bytes, 0, count);
  ++next;
  std::memcpy(bytes, &next, std::min<size_t>(count, sizeof(next)));
  return 0;
}

struct SocketHandles { HANDLE native = nullptr, section = nullptr, gate = nullptr; };
bool CloseNativeSocket(HANDLE value) {
  if (!value) return true;
  auto* found = fixture::Get(value);
  if (!found || found->kind != fixture::Kind::kNative) return false;
  auto native = found->native;
  if (fixture::fail_close_id == native->id) { fixture::fail_close_id = 0; return false; }
  fixture::handles.erase(reinterpret_cast<uintptr_t>(value));
  bool more = false;
  for (const auto& [id, handle] : fixture::handles) if (handle.kind == fixture::Kind::kNative && handle.native == native) more = true;
  if (!more) {
    native->closed = true;
    if (auto peer = native->peer.lock()) {
      peer->fin = true;
      // Windows' abortive unread close loses what the peer had not read.
      // The production retirement path must drain before reaching here.
      if (!native->stream.empty()) peer->stream.clear();
    }
  }
  return true;
}
std::mutex g_socket_quarantine_lock;
std::vector<SocketHandles> g_socket_quarantine;
#include "socket_handle_close_production.inc"
struct SocketObserver { std::shared_ptr<socket_shared::View> view; };
std::map<uint64_t, std::shared_ptr<SocketObserver>> fixture_observers;
struct ImportedSocket {
  SocketHandles handles;
  std::shared_ptr<socket_shared::View> view;
  std::shared_ptr<SocketObserver> observer;
  ~ImportedSocket() { CloseSocketHandles(handles); }
};
bool ImportSocket(HANDLE process, uint64_t native, uint64_t section, uint64_t gate, ImportedSocket* result) {
  auto* cap = fixture::Get(reinterpret_cast<HANDLE>(section));
  auto* lock = fixture::Get(reinterpret_cast<HANDLE>(gate));
  auto* socket = fixture::Get(reinterpret_cast<HANDLE>(native));
  if (!cap || cap->kind != fixture::Kind::kCapability || !lock || lock->kind != fixture::Kind::kGate ||
      cap->endpoint != lock->endpoint || !socket || socket->kind != fixture::Kind::kNative) return false;
  auto observer = fixture_observers.find(cap->endpoint);
  if (observer == fixture_observers.end() || observer->second->view->state.phase ==
      static_cast<uint64_t>(socket_shared::Phase::kRetired)) return false;
  result->observer = observer->second;
  result->view = result->observer->view;
  return DuplicateHandle(process, reinterpret_cast<HANDLE>(section), GetCurrentProcess(), &result->handles.section, 0, FALSE, 2) &&
         DuplicateHandle(process, reinterpret_cast<HANDLE>(gate), GetCurrentProcess(), &result->handles.gate, 0, FALSE, 2) &&
         DuplicateHandle(process, reinterpret_cast<HANDLE>(native), GetCurrentProcess(), &result->handles.native, 0, FALSE, 2);
}

struct In {
  const uint8_t* p;
  const uint8_t* end;
  bool Read(void* out, size_t count) { if (size_t(end - p) < count) return false; if (count) std::memcpy(out, p, count); p += count; return true; }
  template<class T> bool Get(T* out) { return Read(out, sizeof(*out)); }
};
struct Out {
  std::vector<uint8_t> bytes;
  void Write(const void* data, size_t count) { if (!count) return; const auto* first = static_cast<const uint8_t*>(data); bytes.insert(bytes.end(), first, first + count); }
  template<class T> void Put(const T& value) { Write(&value, sizeof(value)); }
};
struct WireReply : Out { WireReply() { bytes.resize(4); } };
struct RightsEntry { HANDLE handle; uint64_t metadata; HANDLE shared; uint32_t kind; socket_shared::Identity endpoint{}; };
struct RightsGroup {
  uint64_t token[2]{}, queue = 0, position = 0, length = 0, sender = 0, deposit = 0;
  std::vector<RightsEntry> entries;
};
std::mutex g_rights_lock;
std::map<std::pair<uint64_t, uint64_t>, std::shared_ptr<RightsGroup>> g_rights_groups;
std::map<uint64_t, std::deque<std::shared_ptr<RightsGroup>>> g_rights_queues;
uint32_t g_rights_in_flight = 0;
std::map<uint64_t, uint64_t> g_rights_sender_in_flight;
uint64_t g_rights_deposits = 0;
std::vector<wire::StreamPositions> fixture_positions(wire::kRightsSlots);
volatile wire::StreamPositions* g_stream_positions = fixture_positions.data();
struct NamedConnection {
  std::string hidden, server, client_server;
  uint32_t slot[2]{};
  bool retired[2]{};
  std::shared_ptr<SocketObserver> endpoint[2];
  socket_shared::Identity identity{}, listener{};
  uint16_t ports[2]{};
  bool pair = false, datagram = false, seqpacket = false;
  uint64_t records_sent[2]{}, records_received[2]{};
};
std::map<uint32_t, std::shared_ptr<NamedConnection>> g_named_slots;
std::map<socket_shared::Identity, std::shared_ptr<NamedConnection>> g_endpoint_connections;
std::map<socket_shared::Identity, uint32_t> g_socket_io_internal;
std::map<socket_shared::Identity, std::vector<socket_shared::Identity>> g_socket_io_edges;
uint64_t QueueOf(uint32_t receiver, uint32_t sender) { return uint64_t(receiver) << 32 | sender; }
bool QueueRetired(uint64_t queue) {
  const auto found = g_named_slots.find(static_cast<uint32_t>(queue >> 32));
  if (found == g_named_slots.end()) return true;
  const int side = found->second->slot[0] == static_cast<uint32_t>(queue >> 32) ? 0 : 1;
  return found->second->retired[side];
}
void RefreshDoorbell(uint64_t) {}
void CloseRightsEntry(const RightsEntry& entry) {
  if (entry.kind == wire::kSocketFileDescription && entry.shared)
    CloseSocketHandles({entry.handle, entry.shared, reinterpret_cast<HANDLE>(entry.metadata)});
  else { CloseHandle(entry.handle); if (entry.shared) CloseHandle(entry.shared); }
}
void ForgetInFlight(RightsGroup* group) {
  fixture::Check(g_rights_in_flight >= group->entries.size(), "only counted descriptor groups decrement in-flight totals");
  g_rights_in_flight -= static_cast<uint32_t>(group->entries.size());
  auto found = g_rights_sender_in_flight.find(group->sender);
  if (found != g_rights_sender_in_flight.end()) {
    found->second -= group->entries.size();
    if (!found->second) g_rights_sender_in_flight.erase(found);
  }
}
void CloseRightsGroup(RightsGroup* group) { for (const auto& entry : group->entries) CloseRightsEntry(entry); ForgetInFlight(group); group->entries.clear(); }
void ReleaseQueue(uint64_t queue) {
  auto found = g_rights_queues.find(queue);
  if (found == g_rights_queues.end()) return;
  for (const auto& group : found->second) { g_rights_groups.erase({group->token[0], group->token[1]}); CloseRightsGroup(group.get()); }
  g_rights_queues.erase(found);
}
void ReapSocketLifetimes() { ++fixture::reaps; fixture::Check(!fixture::gate_depth, "ownership collection runs outside endpoint gates"); }
struct RightsDeliverySession {
  HANDLE process;
  uint64_t next = 0;
  std::map<uint64_t, std::vector<RightsEntry>> deliveries;
  explicit RightsDeliverySession(HANDLE value) : process(value) {}
  uint64_t Begin() { deliveries.emplace(++next, std::vector<RightsEntry>{}); return next; }
  bool Finish(uint64_t id) { auto found = deliveries.find(id); if (found == deliveries.end()) return false; for (const auto& entry : found->second) CloseRightsEntry(entry); deliveries.erase(found); return true; }
  void Clear() { while (!deliveries.empty()) Finish(deliveries.begin()->first); }
  ~RightsDeliverySession() { Clear(); }
};
void DeliverRights(RightsDeliverySession* session, uint64_t delivery, RightsGroup* group, WireReply* reply, bool consume) {
  for (const auto& entry : group->entries) {
    HANDLE native = nullptr, shared = nullptr;
    DuplicateHandle(GetCurrentProcess(), entry.handle, session->process, &native, 0, FALSE, 2);
    if (entry.shared) DuplicateHandle(GetCurrentProcess(), entry.shared, session->process, &shared, 0, FALSE, 2);
    session->deliveries[delivery].push_back({native, entry.metadata, shared, entry.kind, entry.endpoint});
    reply->Put<uint64_t>(reinterpret_cast<uintptr_t>(native));
    reply->Put<uint64_t>(entry.metadata);
    reply->Put<uint64_t>(reinterpret_cast<uintptr_t>(shared));
    reply->Put<uint32_t>(entry.kind);
    reply->Put<uint64_t>(0);  // no pipe gate travels in these fixtures
  }
  if (consume) CloseRightsGroup(group);
}

struct BrokerInetAddress { uint16_t family; uint8_t port[2], address[4], zero[8]; };
struct BrokerUnixAddress { uint16_t family; char path[108]; };
struct BrokerPollFd { uintptr_t fd; int16_t events, revents; };
constexpr int16_t kPollErr = 1, kPollRdNorm = 0x100, kPollWrNorm = 0x10;
struct SocketIoBuffer;
int NativeSend(uintptr_t, SocketIoBuffer*, DWORD, DWORD*, DWORD, void*, void*);
int NativeRecv(uintptr_t, SocketIoBuffer*, DWORD, DWORD*, DWORD*, void*, void*);
int NativeShutdown(uintptr_t socket, int how) {
  ++fixture::shutdowns;
  fixture::last_shutdown = socket;
  if (fixture::fail_shutdown) { fixture::native_error = fixture::fail_shutdown; return -1; }
  auto* handle = fixture::Get(reinterpret_cast<HANDLE>(socket));
  if (!handle) { fixture::native_error = 10038; return -1; }
  if (how != 1) handle->native->read_shutdown = true;
  if (how != 0) {
    handle->native->write_shutdown = true;
    if (auto peer = handle->native->peer.lock()) peer->fin = true;
  }
  return 0;
}
int NativeGetOption(uintptr_t socket, int, int option, char* data, int* length) {
  auto* handle = fixture::Get(reinterpret_cast<HANDLE>(socket));
  if (!handle || !handle->native) { fixture::native_error = 10038; return -1; }
  auto& native = *handle->native;
  if (option == 0x1008) {
    ++fixture::type_queries;
    if (native.type_failure) { fixture::native_error = 10038; return -1; }
    const int type = native.forced_type ? native.forced_type : native.datagram ? 2 : 1;
    std::memcpy(data, &type, sizeof(type));
    *length = native.short_type ? 2 : sizeof(type);
    return 0;
  }
  if (option == 0x0080) {
    ++fixture::linger_queries;
    // The actual Winsock UDP provider rejects the connection-oriented option.
    if (native.datagram || native.linger_get_failure) { fixture::native_error = 10042; return -1; }
    const uint16_t linger[2] = {uint16_t(native.linger), 0};
    std::memcpy(data, linger, sizeof(linger));
    *length = sizeof(linger);
    return 0;
  }
  const int value = option == 0x1001 ? 212992 : 512 * 1024;
  std::memcpy(data, &value, sizeof(value));
  return 0;
}
int NativeSetOption(uintptr_t socket, int, int option, const char* data, int length) {
  auto* handle = fixture::Get(reinterpret_cast<HANDLE>(socket));
  if (!handle || !handle->native) { fixture::native_error = 10038; return -1; }
  if (option != 0x0080 || length != 4) { fixture::native_error = 10022; return -1; }
  ++fixture::linger_sets;
  if (handle->native->datagram || handle->native->linger_set_failure) { fixture::native_error = 10042; return -1; }
  uint16_t on;
  std::memcpy(&on, data, sizeof(on));
  handle->native->linger = on != 0;
  return 0;
}
int NativeName(const std::shared_ptr<fixture::Native>& native, void* data, int* length) {
  if (!native || *length < int(sizeof(BrokerInetAddress))) { fixture::native_error = 10057; return -1; }
  if (native->name_error) { fixture::native_error = native->name_error; return -1; }
  if (native->family == 1) {
    BrokerUnixAddress name{};
    name.family = 1;
    assert(*length >= int(sizeof(name)) && native->unix_name.size() < sizeof(name.path));
    std::memcpy(name.path, native->unix_name.c_str(), native->unix_name.size() + 1);
    std::memcpy(data, &name, sizeof(name));
    *length = static_cast<int>(2 + native->unix_name.size() + 1);
    return 0;
  }
  BrokerInetAddress name{};
  name.family = native->family;
  name.port[0] = native->id >> 8;
  name.port[1] = native->id;
  name.address[0] = native->loopback ? 127 : 10;
  name.address[3] = 1;
  std::memcpy(data, &name, sizeof(name));
  *length = sizeof(name);
  return 0;
}
int NativeSockName(uintptr_t socket, void* data, int* length) {
  auto* handle = fixture::Get(reinterpret_cast<HANDLE>(socket));
  return NativeName(handle ? handle->native : nullptr, data, length);
}
int NativePeerName(uintptr_t socket, void* data, int* length) {
  auto* handle = fixture::Get(reinterpret_cast<HANDLE>(socket));
  return NativeName(handle && handle->native ? handle->native->peer.lock() : nullptr, data, length);
}
int NativeClose(uintptr_t socket) {
  ++fixture::pair_closes;
  return CloseNativeSocket(reinterpret_cast<HANDLE>(socket)) ? 0 : -1;
}
int NativeIoctl(uintptr_t socket, long option, unsigned long* value) {
  auto* handle = fixture::Get(reinterpret_cast<HANDLE>(socket));
  if (!handle) { fixture::native_error = 10038; return -1; }
  if (static_cast<uint32_t>(option) == 0x4004667f)
    *value = handle->native->datagram ? (handle->native->datagrams.empty() ? 0 : handle->native->datagrams.front().size()) : handle->native->stream.size();
  return 0;
}
int NativePoll(BrokerPollFd* poll, ULONG, int) {
  auto* handle = fixture::Get(reinterpret_cast<HANDLE>(poll->fd));
  if (!handle) return -1;
  poll->revents = handle->native->fin ? 2 : kPollWrNorm;
  return 1;
}
int NativeError() { return fixture::native_error; }
struct BrokerWinsock {
  decltype(&NativeSockName) sockname = NativeSockName;
  decltype(&NativePeerName) peername = NativePeerName;
  decltype(&NativeGetOption) getopt = NativeGetOption;
  decltype(&NativeSetOption) setopt = NativeSetOption;
  decltype(&NativeClose) close = NativeClose;
  decltype(&NativeIoctl) ioctl = NativeIoctl;
  decltype(&NativePoll) poll = NativePoll;
  decltype(&NativeError) error = NativeError;
};
const BrokerWinsock& Winsock() { static BrokerWinsock value; return value; }
bool NativeNonblocking(HANDLE) { ++fixture::native_modes; return true; }
int32_t SocketError(int value) {
  switch (value) { case 10035: return -EAGAIN; case 10054: return -ECONNRESET; case 10058: return -EPIPE; case 10038: return -ENOTSOCK; default: return -EIO; }
}
#include "socket_pair_authentication_production.inc"
#include "socket_unix_name_production.inc"
int32_t ReadNamedEnd(HANDLE, uint64_t native, int* side, std::string* hidden, std::string* server) {
  auto* handle = fixture::Get(reinterpret_cast<HANDLE>(native));
  if (!fixture::named || !handle) return -EOPNOTSUPP;
  *side = handle->native->id == 7000 ? 0 : 1;
  *hidden = "hidden";
  *server = *side == 0 ? "renamed" : "original";
  return 0;
}
HMODULE LoadLibraryW(const wchar_t*) { return reinterpret_cast<HMODULE>(1); }
void* GetProcAddress(HMODULE, const char* name) {
  if (!std::strcmp(name, "WSASend")) return reinterpret_cast<void*>(&NativeSend);
  if (!std::strcmp(name, "WSARecv")) return reinterpret_cast<void*>(&NativeRecv);
  if (!std::strcmp(name, "shutdown")) return reinterpret_cast<void*>(&NativeShutdown);
  return nullptr;
}

struct ManagedListener {
  std::shared_ptr<SocketObserver> observer;
  HANDLE native = nullptr;
  bool listening = false;
};
std::map<socket_shared::Identity, std::shared_ptr<ManagedListener>> g_socket_listeners;
// Declared broker rights-import boundary. Production ImportRightsEntry (with
// its managed-sender policy) is exercised by the binderd rights fixtures; this
// adapter keeps the unmanaged sender's validation and handle duplication.
struct RightsCaller { HANDLE client = nullptr; DWORD pid = 0; bool managed = false; };
int32_t ImportRightsEntry(const RightsCaller& caller, uint64_t handle, uint64_t metadata, uint64_t shared_handle,
                          uint32_t kind, uint64_t gate, RightsGroup* group) {
  if (!handle || handle > UINTPTR_MAX || shared_handle > UINTPTR_MAX || gate ||
      (kind == wire::kSocketFileDescription ? shared_handle != 0 || (metadata & 1) == 0
       : kind == wire::kNativeFenceFileDescription
       ? shared_handle != 0 || metadata != wire::kCompletedNativeFenceMetadata
       : kind > 2 || shared_handle == 0 || metadata != 0)) return -EINVAL;
  HANDLE native = nullptr, shared = nullptr;
  if (shared_handle && !DuplicateHandle(caller.client, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared_handle)),
                                        GetCurrentProcess(), &shared, 0, FALSE, DUPLICATE_SAME_ACCESS)) return -EBADF;
  if (!DuplicateHandle(caller.client, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)), GetCurrentProcess(),
                       &native, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
    if (shared) CloseHandle(shared);
    return -EBADF;
  }
  group->entries.push_back({native, metadata, shared, kind});
  return 0;
}
#include "socket_bound_control_production.inc"
#include "socket_io_broker.inc"

int NativeSend(uintptr_t socket, SocketIoBuffer* buffers, DWORD count, DWORD* written, DWORD, void*, void*) {
  fixture::Check(fixture::gate_depth != 0, "every native send owns the canonical endpoint gate");
  fixture::Check(count == 1, "native send is one bounded broker attempt");
  ++fixture::sends;
  if (fixture::expect_group_at_send) fixture::observed_group = !g_rights_groups.empty() && g_rights_in_flight != 0;
  if (fixture::fail_send) { fixture::native_error = fixture::fail_send; fixture::fail_send = 0; return -1; }
  auto* handle = fixture::Get(reinterpret_cast<HANDLE>(socket));
  auto peer = handle ? handle->native->peer.lock() : nullptr;
  if (!handle || !peer || peer->closed || peer->read_shutdown || handle->native->write_shutdown) {
    fixture::native_error = 10058; return -1;
  }
  const size_t take = std::min<size_t>(buffers->length, fixture::short_send);
  fixture::short_send = SIZE_MAX;
  const auto* bytes = reinterpret_cast<const uint8_t*>(buffers->data);
  if (peer->datagram) peer->datagrams.emplace_back(bytes, bytes + take);
  else peer->stream.insert(peer->stream.end(), bytes, bytes + take);
  *written = static_cast<DWORD>(take);
  if (fixture::kill_after_send[0]) {
    CloseSocketHandles({fixture::kill_after_send[0], fixture::kill_after_send[1], fixture::kill_after_send[2]});
    std::memset(fixture::kill_after_send, 0, sizeof(fixture::kill_after_send));
  }
  return 0;
}
int NativeRecv(uintptr_t socket, SocketIoBuffer* buffers, DWORD count, DWORD* received, DWORD* flags, void*, void*) {
  fixture::Check(fixture::gate_depth != 0, "every native receive owns the canonical endpoint gate");
  fixture::Check(count == 1, "native receive is a bounded broker attempt");
  ++fixture::receives;
  if (fixture::fail_recv) { fixture::native_error = fixture::fail_recv; fixture::fail_recv = 0; return -1; }
  auto* handle = fixture::Get(reinterpret_cast<HANDLE>(socket));
  if (!handle) { fixture::native_error = 10038; return -1; }
  auto& native = *handle->native;
  if (native.read_shutdown) { fixture::native_error = 10058; return -1; }
  auto* bytes = native.datagram ? (native.datagrams.empty() ? nullptr : &native.datagrams.front()) : &native.stream;
  if (!bytes || bytes->empty()) {
    if (native.fin && !native.datagram) { *received = 0; return 0; }
    fixture::native_error = 10035; return -1;
  }
  const size_t take = std::min({size_t(buffers->length), bytes->size(), fixture::short_recv});
  fixture::short_recv = SIZE_MAX;
  std::memcpy(buffers->data, bytes->data(), take);
  if (!(*flags & 2)) {
    if (native.datagram) native.datagrams.pop_front();
    else bytes->erase(bytes->begin(), bytes->begin() + take);
  }
  *received = static_cast<DWORD>(take);
  if (fixture::kill_after_recv[0] && !(*flags & 2)) {
    CloseSocketHandles({fixture::kill_after_recv[0], fixture::kill_after_recv[1], fixture::kill_after_recv[2]});
    std::memset(fixture::kill_after_recv, 0, sizeof(fixture::kill_after_recv));
  }
  return 0;
}

namespace fixture {
struct Pair { SocketHandles handles[2]; std::shared_ptr<Native> native[2]; std::shared_ptr<NamedConnection> connection; };
Pair MakePair(int type) {
  Pair pair;
  pair.connection = std::make_shared<NamedConnection>();
  pair.connection->pair = true;
  pair.connection->datagram = type != 1;
  pair.connection->seqpacket = type == 5;
  for (int side = 0; side < 2; ++side) {
    pair.native[side] = std::make_shared<Native>();
    pair.native[side]->id = 7000 + side;
    pair.native[side]->datagram = type == 2;
    auto view = std::make_shared<socket_shared::View>();
    view->state.endpoint = {{uint64_t(side + 1), 1}};
    view->state.phase = static_cast<uint64_t>(socket_shared::Phase::kConnected);
    auto observer = std::make_shared<SocketObserver>(); observer->view = view;
    fixture_observers[side + 1] = observer;
    pair.connection->endpoint[side] = observer;
    pair.connection->slot[side] = wire::kNamedSlotBase + side;
    pair.connection->ports[side] = 7000 + side;
    pair.handles[side].native = Make({Kind::kNative, pair.native[side], uint64_t(side + 1)});
    pair.handles[side].section = Make({Kind::kCapability, {}, uint64_t(side + 1)});
    pair.handles[side].gate = Make({Kind::kGate, {}, uint64_t(side + 1)});
    g_named_slots[pair.connection->slot[side]] = pair.connection;
    g_endpoint_connections[view->Id()] = pair.connection;
  }
  pair.native[0]->peer = pair.native[1]; pair.native[1]->peer = pair.native[0];
  if (type == 5) for (int side = 0; side < 2; ++side) {
    ImportedSocket imported;
    const auto h = pair.handles[side];
    Check(ImportSocket(GetCurrentProcess(), uintptr_t(h.native), uintptr_t(h.section), uintptr_t(h.gate), &imported), "pair registration imports exact socket tuple");
    Check(TrackSocketIo(imported, pair.connection, side), "pair registration installs durable internal seqpacket ownership");
  }
  return pair;
}
void Reset() {
  std::vector<uint64_t> queues;
  for (const auto& [queue, groups] : g_rights_queues) queues.push_back(queue);
  for (auto queue : queues) ReleaseQueue(queue);
  g_socket_io_records.clear(); g_socket_io_internal.clear(); g_socket_io_edges.clear();
  RetryQuarantinedSocketHandles();
  Check(g_socket_quarantine.empty(), "the fixture retains no uncompleted paired-close quarantine");
  g_rights_groups.clear(); g_rights_sender_in_flight.clear(); g_rights_in_flight = 0;
  g_endpoint_connections.clear(); g_named_slots.clear(); fixture_observers.clear(); g_socket_listeners.clear();
  handles.clear(); fixture_positions.assign(wire::kRightsSlots, {}); g_stream_positions = fixture_positions.data();
  busy_gate = 0; gate_failure = ERROR_TIMEOUT; fail_send = fail_recv = fail_shutdown = 0;
  native_modes = 0; last_shutdown = 0; short_send = short_recv = SIZE_MAX;
  sends = receives = shutdowns = reaps = 0; expect_group_at_send = observed_group = false;
  type_queries = linger_queries = linger_sets = pair_closes = 0;
  named = false; fail_close_id = 0; fail_close_handle = nullptr;
  std::memset(kill_after_send, 0, sizeof(kill_after_send)); std::memset(kill_after_recv, 0, sizeof(kill_after_recv));
}
template<class T> T Read(const std::vector<uint8_t>& data, size_t at) { T value{}; Check(at + sizeof(T) <= data.size(), "reply field is in bounds"); if (at + sizeof(T) <= data.size()) std::memcpy(&value, data.data() + at, sizeof(value)); return value; }
void PutSocket(Out& request, SocketHandles h) { request.Put<uint64_t>(uintptr_t(h.native)); request.Put<uint64_t>(uintptr_t(h.section)); request.Put<uint64_t>(uintptr_t(h.gate)); }
WireReply Call(uint32_t op, Out& request, RightsDeliverySession& session) {
  In in{request.bytes.data(), request.bytes.data() + request.bytes.size()};
  WireReply reply;
  const RightsCaller caller{reinterpret_cast<HANDLE>(2), 402, false};
  Check(ProcessSocketIo(op, in, &reply, reinterpret_cast<HANDLE>(2), 402, 77, &session, caller),
        "valid request parsed by production dispatcher");
  return reply;
}
WireReply Send(SocketHandles socket, const std::string& payload, RightsDeliverySession& session, bool rights = false,
               uint32_t flags = 0) {
  Out request; PutSocket(request, socket);
  request.Put<uint64_t>(1024); request.Put<uint32_t>(flags); request.Put<uint32_t>(100); request.Put<uint32_t>(101);
  request.Put<uint32_t>(rights ? 1 : 0);
  HANDLE file = nullptr, section = nullptr;
  if (rights) {
    file = Make({Kind::kFile, {}, 0}); section = Make({Kind::kCapability, {}, 0});
    request.Put<uint64_t>(uintptr_t(file)); request.Put<uint64_t>(0); request.Put<uint64_t>(uintptr_t(section)); request.Put<uint32_t>(0);
    request.Put<uint64_t>(0);  // no pipe gate
  }
  request.Put<uint32_t>(payload.size()); request.Write(payload.data(), payload.size());
  auto reply = Call(wire::kSocketSend, request, session);
  if (file) CloseHandle(file);
  if (section) CloseHandle(section);
  return reply;
}
struct Received { int32_t status; int64_t result; uint32_t flags; int32_t pid; uint32_t uid, gid, count; uint64_t delivery; std::string payload; };
Received Receive(SocketHandles socket, uint32_t capacity, RightsDeliverySession& session, uint32_t flags = 0) {
  Out request; PutSocket(request, socket); request.Put<uint32_t>(flags); request.Put<uint32_t>(capacity);
  auto reply = Call(wire::kSocketRecv, request, session);
  Received result{Read<int32_t>(reply.bytes, 4), Read<int64_t>(reply.bytes, 8), Read<uint32_t>(reply.bytes, 16),
                  Read<int32_t>(reply.bytes, 20), Read<uint32_t>(reply.bytes, 24), Read<uint32_t>(reply.bytes, 28),
                  Read<uint32_t>(reply.bytes, 40), Read<uint64_t>(reply.bytes, 32), {}};
  const size_t at = 44 + 36 * result.count;
  const auto length = Read<uint32_t>(reply.bytes, at);
  Check(at + 4 + length == reply.bytes.size(), "receive reply exactly frames its entries and payload");
  if (at + 4 + length == reply.bytes.size()) result.payload.assign(reinterpret_cast<const char*>(reply.bytes.data() + at + 4), length);
  return result;
}
int32_t Shutdown(SocketHandles socket, int how, RightsDeliverySession& session) {
  Out request; PutSocket(request, socket); request.Put<int32_t>(how);
  return Read<int32_t>(Call(wire::kSocketShutdown, request, session).bytes, 4);
}
uint64_t Sent(const Pair& pair, int side = 0) { return pair.connection->endpoint[side]->view->state.sent; }
uint64_t Got(const Pair& pair, int side = 1) { return pair.connection->endpoint[side]->view->state.received; }
uint64_t Flags(const Pair& pair, int side) { return pair.connection->endpoint[side]->view->state.io_flags; }

void BoundOwnerControl() {
  Reset(); auto pair = MakePair(1);
  g_named_slots.clear(); g_endpoint_connections.clear();
  auto observer = pair.connection->endpoint[0];
  auto* state = observer->view->Data();
  state->native_family = socket_shared::kNativeUnix;
  state->native_type = socket_shared::kNativeStream;
  state->role = static_cast<uint64_t>(socket_shared::Role::kBound);
  state->phase = static_cast<uint64_t>(socket_shared::Phase::kUnmanaged);
  state->io_flags = socket_shared::kByteOnlyConnected;
  auto owner = std::make_shared<ManagedListener>(); owner->observer = observer;
  owner->native = Make({Kind::kNative, pair.native[0], 1});
  g_socket_listeners.emplace(observer->view->Id(), owner);
  RightsDeliverySession session(GetCurrentProcess());
  busy_gate = 1;
  Check(Shutdown(pair.handles[0], 1, session) == wire::kSocketControlBusy && shutdowns == 0,
        "shutdown contention returns private pre-native busy proof");
  gate_failure = ERROR_INVALID_HANDLE;
  Check(Shutdown(pair.handles[0], 1, session) == -EIO && shutdowns == 0,
        "a broken shutdown gate is a definitive error, never busy proof");
  busy_gate = 0;
  SocketHandles foreign = pair.handles[0]; foreign.native = pair.handles[1].native;
  Check(Shutdown(foreign, 1, session) == -EPERM && shutdowns == 0 && native_modes == 0,
        "op25 rejects mismatched native ownership before changing native mode or control state");
  fail_shutdown = 10035;
  Check(Shutdown(pair.handles[0], 1, session) == -EAGAIN && shutdowns == 1 && !pair.native[1]->fin,
        "native shutdown EAGAIN remains distinct from pre-native gate contention");
  fail_shutdown = 10054;
  Check(Shutdown(pair.handles[0], 1, session) == -ECONNRESET && shutdowns == 2,
        "op25 reports the one actual owner native failure");
  fail_shutdown = 0;
  Check(Shutdown(pair.handles[0], 1, session) == 0 && shutdowns == 3 &&
        last_shutdown == reinterpret_cast<uintptr_t>(owner->native) && pair.native[1]->fin,
        "op25 invokes actual shutdown on the authenticated retained provider owner");
  Check(native_modes == 0 && g_rights_queues.empty() && !state->sent && !state->received &&
        state->phase == static_cast<uint64_t>(socket_shared::Phase::kUnmanaged) &&
        state->io_flags == socket_shared::kByteOnlyConnected,
        "bound byte-only control bypasses framed I/O authentication, forced nonblocking and counters");
  Check(Read<int32_t>(Send(pair.handles[0], "x", session).bytes, 4) == -EOPNOTSUPP,
        "bound control authorization never enables descriptor byte transport");
  CloseNativeSocket(owner->native); owner->native = nullptr;
}

void NativeUnixNames() {
  Reset(); auto pair = MakePair(1);
  pair.native[0]->family = pair.native[1]->family = 1;
  pair.native[0]->name_error = 10022;
  pair.native[1]->name_error = 10022;
  std::string name = "unchanged";
  Check(!NativeUnixName(pair.handles[0].native, &name) && name == "unchanged",
        "ordinary local name queries retain Winsock's unbound failure");
  Check(NativeUnixName(pair.handles[0].native, &name, false, true) && name.empty(),
        "authenticated connect preparation accepts native WSAEINVAL as an unbound local endpoint");
  Check(!NativeUnixName(pair.handles[0].native, &name, true, true),
        "unbound permission never fabricates a connected peer");
  for (int error : {10038, 10050, 10057}) {
    pair.native[0]->name_error = error;
    Check(!NativeUnixName(pair.handles[0].native, &name, false, true),
          "non-socket, network and connection failures are not unbound success");
  }
  pair.native[0]->name_error = 0;
  pair.native[0]->unix_name = "actual-bound-name";
  Check(NativeUnixName(pair.handles[0].native, &name, false, true) && name == "actual-bound-name",
        "an existing native bind retains its exact pathname");
  pair.native[0]->family = 2;
  native_error = 10022;
  Check(!NativeUnixName(pair.handles[0].native, &name, false, true),
        "a successful wrong-family query cannot borrow a stale unbound error");
}

void NativePairAuthentication() {
  for (int kind : {1, 2, 5}) {
    Reset(); auto pair = MakePair(kind);
    const size_t owners = handles.size();
    const int type = kind == 2 ? 2 : 1;
    for (int side = 0; side < 2; ++side) {
      Check(CheckPairEnd(GetCurrentProcess(), uintptr_t(pair.handles[side].native),
                         7000 + side, 7001 - side, type) == 0,
            "production pair authentication accepts the exact native type and both reciprocal loopback ports");
    }
    Check(type_queries == 2 && pair_closes == 2 && handles.size() == owners &&
          !pair.native[0]->closed && !pair.native[1]->closed,
          "each pair check independently reads native type and closes only its temporary duplicate");
    Check(kind == 2 ? linger_queries == 0 && linger_sets == 0 : linger_queries == 2,
          "only verified native datagrams bypass unsupported SO_LINGER; TCP-backed types retain the safeguard");
    Check(CheckPairEnd(GetCurrentProcess(), uintptr_t(pair.handles[0].native), 7000, 7001) == 0,
          "unspecified expected type still authenticates the actual socket before choosing cleanup");
    Check(CheckPairEnd(GetCurrentProcess(), uintptr_t(pair.handles[0].native), 7001, 7000, type) == -EPERM &&
          CheckPairEnd(GetCurrentProcess(), uintptr_t(pair.handles[0].native), 7000, 7001, type == 2 ? 1 : 2) == -EPERM,
          "wrong ports and expected socket type remain rejected");
    pair.native[0]->loopback = false;
    Check(CheckPairEnd(GetCurrentProcess(), uintptr_t(pair.handles[0].native), 7000, 7001, type) == -EPERM,
          "datagram support never admits a non-loopback endpoint");
    pair.native[0]->loopback = true;
    pair.native[1]->family = 23;
    Check(CheckPairEnd(GetCurrentProcess(), uintptr_t(pair.handles[0].native), 7000, 7001, type) == -EPERM &&
          handles.size() == owners, "wrong native peer family is rejected without leaking the temporary duplicate");
  }
  Reset(); auto pair = MakePair(1);
  const auto native = uintptr_t(pair.handles[0].native);
  const size_t owners = handles.size();
  pair.native[0]->linger = true;
  Check(CheckPairEnd(GetCurrentProcess(), native, 7000, 7001, 2) == -EPERM &&
        linger_queries == 1 && linger_sets == 1 && !pair.native[0]->linger,
        "a caller cannot bypass stream linger cleanup by claiming its native TCP handle is a datagram");
  pair.native[0]->linger = true;
  pair.native[0]->linger_set_failure = true;
  const unsigned closed_before = pair_closes;
  Check(CheckPairEnd(GetCurrentProcess(), native, 7000, 7001, 1) == -EPERM &&
        pair_closes == closed_before && handles.size() == owners && !pair.native[0]->closed,
        "failed stream linger normalization rejects the handle without an abortive closesocket");
  pair.native[0]->linger = false;
  pair.native[0]->linger_set_failure = false;
  pair.native[0]->type_failure = true;
  Check(CheckPairEnd(GetCurrentProcess(), native, 7000, 7001, 2) == -EPERM,
        "native type query failure cannot authorize datagram cleanup");
  pair.native[0]->type_failure = false;
  pair.native[0]->short_type = true;
  Check(CheckPairEnd(GetCurrentProcess(), native, 7000, 7001, 1) == -EPERM,
        "a truncated native type response cannot authenticate a pair");
  pair.native[0]->short_type = false;
  pair.native[0]->forced_type = 3;
  Check(CheckPairEnd(GetCurrentProcess(), native, 7000, 7001) == -EPERM,
        "unsupported native socket kinds remain rejected even without a caller type hint");
  Check(handles.size() == owners && Get(pair.handles[0].native) && !pair.native[0]->closed,
        "all rejected type cases preserve the caller's exact live socket");
}

void SendFailureAndPartial() {
  Reset(); auto pair = MakePair(1); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
  expect_group_at_send = true; fail_send = 10035;
  auto failed = Send(pair.handles[0], "failed", session, true);
  Check(Read<int32_t>(failed.bytes, 4) == -EAGAIN && Read<int64_t>(failed.bytes, 8) == -1, "native EAGAIN is returned without fake success");
  Check(observed_group && !g_rights_in_flight && g_rights_groups.empty() && Sent(pair) == 0, "failed native send rolls tentative descriptors back before unlock");
  expect_group_at_send = false;
  Send(pair.handles[0], "ordinary", session);
  auto plain = Receive(pair.handles[1], 100, session);
  Check(plain.payload == "ordinary" && plain.count == 0, "later ordinary send cannot acquire a failed deposit's descriptors");
  short_send = 3;
  auto partial = Send(pair.handles[0], "abcdef", session, true);
  Check(Read<int64_t>(partial.bytes, 8) == 3 && Sent(pair) == 11, "partial native send commits its exact canonical byte count");
  Check(g_rights_groups.begin()->second->length == 3, "rights bound is reduced to the actual short native send");
  Send(pair.handles[0], "tail", session);
  auto first = Receive(pair.handles[1], 100, session, kIoMsgWaitAll);
  Check(first.payload == "abc" && first.count == 1 && (first.flags & wire::kSocketIoBoundary), "MSG_WAITALL ends at one actual descriptor chunk");
  session.Finish(first.delivery);
  auto last = Receive(pair.handles[1], 100, session);
  Check(last.payload == "tail" && last.count == 0 && Got(pair) == 15, "next stream read starts after committed rights chunk");
  Check(fixture_positions[pair.connection->slot[0]].sent == Sent(pair) &&
        fixture_positions[pair.connection->slot[1]].received == Got(pair), "legacy and canonical stream positions commit together");
}

void LostRepliesAndPeek() {
  Reset(); auto pair = MakePair(1); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
  const auto dying = pair.handles[0];
  kill_after_send[0] = dying.native; kill_after_send[1] = dying.section; kill_after_send[2] = dying.gate;
  Send(dying, "committed", session, true);  // its successful reply is deliberately lost
  Check(Sent(pair) == 9 && g_rights_in_flight == 1, "caller death inside native send cannot interrupt broker commit");
  auto value = Receive(pair.handles[1], 100, session);
  Check(value.payload == "committed" && value.count == 1, "lost send reply leaves descriptors attached to actual committed bytes");
  session.Finish(value.delivery);

  Reset(); pair = MakePair(1);
  Send(pair.handles[0], "peeked", session, true);
  auto peek = Receive(pair.handles[1], 3, session, kIoMsgPeek);
  Check(peek.payload == "pee" && peek.count == 1 && Got(pair) == 0 && g_rights_in_flight == 1, "stream MSG_PEEK duplicates rights without consuming bytes or accounting");
  session.Finish(peek.delivery);
  const auto receiver = pair.handles[1];
  kill_after_recv[0] = receiver.native; kill_after_recv[1] = receiver.section; kill_after_recv[2] = receiver.gate;
  auto lost = Receive(receiver, 100, session);  // discard response and close pipe staging
  Check(lost.payload == "peeked" && Got(pair) == 6 && g_rights_in_flight == 0 && g_rights_groups.empty(),
        "caller death after native receive cannot strand position or queue ownership");
  session.Clear();
  Check(session.deliveries.empty(), "lost receive reply releases broker-owned staging on pipe teardown");
}

void DatagramRecords() {
  Reset(); auto pair = MakePair(2); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
  auto empty = Send(pair.handles[0], "", session, true);
  Check(Read<int64_t>(empty.bytes, 8) == 0 && g_rights_in_flight == 1, "zero-byte datagram commits its descriptor-bearing record");
  auto got = Receive(pair.handles[1], 0, session);
  Check(got.result == 0 && got.count == 1 && g_rights_in_flight == 0, "zero-capacity datagram receive consumes the record and its rights");
  session.Finish(got.delivery);
  Send(pair.handles[0], "abcdef", session, true);
  auto peek = Receive(pair.handles[1], 2, session, kIoMsgPeek | kIoMsgTrunc);
  Check(peek.result == 6 && peek.payload == "ab" && (peek.flags & kIoMsgTrunc) && peek.count == 1,
        "datagram MSG_PEEK and MSG_TRUNC preserve full length and duplicate rights");
  Check(peek.pid == 402 && peek.uid == 100 && peek.gid == 101, "record credentials use authenticated process id and captured caller credentials");
  session.Finish(peek.delivery);
  got = Receive(pair.handles[1], 100, session);
  Check(got.payload == "abcdef" && got.count == 1 && g_rights_in_flight == 0, "ordinary datagram receive follows peek without descriptor loss");
  session.Finish(got.delivery);
}

void SeqpacketTailsAndShutdown() {
  Reset(); auto pair = MakePair(5); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
  short_send = 7;
  auto sent = Send(pair.handles[0], "whole-record", session, true);
  Check(Read<int64_t>(sent.bytes, 8) == 12 && (Flags(pair, 0) & socket_shared::kTailPending), "partial native record retains a durable broker-owned tail");
  Check(g_socket_io_edges[pair.connection->endpoint[1]->view->Id()].size() == 1,
        "pending record is a receiver-to-sender lifetime edge, not a graph root");
  fail_send = 10035;
  Check(Shutdown(pair.handles[0], 1, session) == 0 && shutdowns == 0 &&
        (Flags(pair, 0) & socket_shared::kWriteShutdown), "shutdown durably queues native half-close behind an accepted partial record");
  Check(!(Flags(pair, 1) & socket_shared::kPeerEof), "queued native FIN does not publish premature peer EOF readiness");
  Check(Shutdown(pair.handles[0], 1, session) == 0 && shutdowns == 0 &&
        !(Flags(pair, 1) & socket_shared::kPeerEof), "repeated shutdown preserves the pending native FIN");
  auto incomplete = Receive(pair.handles[1], 100, session);
  Check(incomplete.status == -EAGAIN && incomplete.payload.empty() && incomplete.count == 0,
        "incomplete committed record exposes neither EOF nor descriptors before the pump finishes");
  auto denied = Send(pair.handles[0], "after-shutdown", session);
  Check(Read<int32_t>(denied.bytes, 4) == -EPIPE, "queued write shutdown immediately rejects subsequent alias writes");
  CloseSocketHandles(pair.handles[0]);
  PumpSocketIo();
  Check(!(Flags(pair, 0) & socket_shared::kTailPending) && g_socket_io_edges.empty() && shutdowns == 1 &&
        (Flags(pair, 1) & socket_shared::kPeerEof),
        "background broker pump finishes data and actual native FIN after sender process death");
  auto received = Receive(pair.handles[1], 100, session);
  Check(received.payload == "whole-record" && received.count == 1, "receiver gets full record and its descriptors after original sender vanishes");
  session.Finish(received.delivery);

  Reset(); pair = MakePair(5);
  Send(pair.handles[0], "before-fin", session);
  Check(Shutdown(pair.handles[0], 1, session) == 0 && shutdowns == 1 &&
        (Flags(pair, 0) & socket_shared::kWriteShutdown) && (Flags(pair, 1) & socket_shared::kPeerEof),
        "successful shared shutdown follows the actual native half-close");
  received = Receive(pair.handles[1], 100, session);
  Check(received.payload == "before-fin", "data queued before SHUT_WR is received before EOF");
  received = Receive(pair.handles[1], 100, session);
  Check(received.status == 0 && received.result == 0, "native EOF follows complete queued records");
  sent = Send(pair.handles[0], "later", session);
  Check(Read<int32_t>(sent.bytes, 4) == -EPIPE, "shared write shutdown rejects all later alias writes");
}

void SeqpacketUnreadClose() {
  Reset(); auto pair = MakePair(5); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
  Send(pair.handles[0], "preserved", session, true);
  Send(pair.handles[1], "unread", session, true);
  CloseSocketHandles(pair.handles[0]);
  const auto id = pair.connection->endpoint[0]->view->Id();
  pair.connection->retired[0] = true;
  socket_shared::Write(&pair.connection->endpoint[0]->view->Data()->phase, static_cast<uint64_t>(socket_shared::Phase::kRetired));
  ReleaseQueue(QueueOf(pair.connection->slot[0], pair.connection->slot[1]));
  RetireSocketIo(id);
  Check(pair.native[0]->closed && pair.native[0]->stream.empty() && !g_socket_io_internal.count(id),
        "last external owner triggers actual unread drain before native close and capability release");
  auto reset = Receive(pair.handles[1], 100, session);
  Check(reset.status == -ECONNRESET && reset.result == -1 && !reset.count && reset.payload.empty(),
        "unread close reports one pending reset before intact queued records");
  auto preserved = Receive(pair.handles[1], 100, session);
  Check(preserved.payload == "preserved" && preserved.count == 1, "unread-close reset does not discard peer queued payload or rights");
  session.Finish(preserved.delivery);
  auto end = Receive(pair.handles[1], 100, session);
  Check(end.status == 0 && end.result == 0, "unread-close error is consumed once, then records and EOF");
}

void ValidationAndZero() {
  Reset(); auto pair = MakePair(1); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
  auto zero = Send(pair.handles[0], "", session, true);
  Check(Read<int64_t>(zero.bytes, 8) == 0 && g_rights_groups.empty() && g_rights_in_flight == 0 && sends == 0,
        "zero-length stream validates captured descriptors but publishes no orphan group");
  SocketHandles forged{pair.handles[1].native, pair.handles[0].section, pair.handles[0].gate};
  auto denied = Send(forged, "wrong", session, true);
  Check(Read<int32_t>(denied.bytes, 4) == -EPERM && sends == 0 && g_rights_groups.empty(),
        "actual imported native endpoint must match its exact registered capability");
  auto allowed = Send(pair.handles[0], "valid", session);
  auto valid = Receive(pair.handles[1], 20, session);
  Check(Read<int64_t>(allowed.bytes, 8) == 5 && valid.payload == "valid", "rejected tuple cannot damage the legitimate owned connection");
  const unsigned before_busy = sends;
  busy_gate = 1;
  denied = Send(pair.handles[0], "busy", session, true);
  Check(Read<int32_t>(denied.bytes, 4) == -EAGAIN && sends == before_busy && g_rights_groups.empty(),
        "busy endpoint returns EAGAIN without native I/O or descriptor publication");
  busy_gate = 0;
  Check(Shutdown(pair.handles[1], 0, session) == 0, "native SHUT_RD succeeds before shared publication");
  denied = Send(pair.handles[0], "closed-input", session);
  Check(Read<int32_t>(denied.bytes, 4) == -EPIPE && sends == before_busy, "peer SHUT_RD is enforced before native send");
  auto error = Receive(pair.handles[0], 20, session);
  Check(error.status == -EAGAIN && error.result == -1 && error.flags == 0 && error.pid == 0 &&
        error.uid == 0 && error.gid == 0 && error.count == 0 && !error.delivery && error.payload.empty(),
        "receive error uses the complete zero-valued wire header");
}

void UnsupportedUrgentAndListenerIo() {
  for (int kind : {1, 2, 5}) {
    Reset(); auto pair = MakePair(kind); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
    const size_t owners = handles.size();
    auto urgent_send = Send(pair.handles[0], "urgent", session, true, kIoMsgOob);
    auto urgent_recv = Receive(pair.handles[1], 100, session, kIoMsgOob);
    Check(Read<int32_t>(urgent_send.bytes, 4) == -EOPNOTSUPP && urgent_recv.status == -EOPNOTSUPP,
          "unsupported urgent channel returns an explicit error for send and receive");
    Check(!sends && !receives && !Sent(pair) && !Got(pair) && g_rights_groups.empty() &&
          !g_rights_in_flight && handles.size() == owners,
          "urgent rejection changes no native data, positions, rights ownership or counters");
    Send(pair.handles[0], "ordinary", session, true);
    auto ordinary = Receive(pair.handles[1], 100, session);
    Check(ordinary.payload == "ordinary" && ordinary.count == 1,
          "ordinary descriptor-bearing data retains its exact position after urgent rejection");
    session.Finish(ordinary.delivery);
  }
  Reset(); auto listener = MakePair(1); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
  auto view = listener.connection->endpoint[0]->view;
  socket_shared::Write(&view->Data()->role, static_cast<uint64_t>(socket_shared::Role::kListener));
  g_endpoint_connections.erase(view->Id());
  auto sent = Send(listener.handles[0], "unconnected", session, true);
  auto received = Receive(listener.handles[0], 100, session);
  Check(Read<int32_t>(sent.bytes, 4) == -ENOTCONN && received.status == -EINVAL,
        "listener send and receive preserve Linux's distinct unconnected errors");
  Check(!sends && !receives && !g_rights_in_flight && g_rights_groups.empty(),
        "listener errors perform no native byte I/O and publish no descriptors");
}

void ReadShutdownPreservesInput() {
  for (int kind : {1, 2, 5}) {
    Reset(); auto pair = MakePair(kind); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
    Send(pair.handles[0], "queued", session, true);
    Check(Shutdown(pair.handles[1], 0, session) == 0 && shutdowns == 0 && g_rights_in_flight == 1,
          "read shutdown retains already committed native input and descriptor ownership");
    auto denied = Send(pair.handles[0], "later", session);
    Check(Read<int32_t>(denied.bytes, 4) == -EPIPE, "read shutdown rejects only future peer writes");
    auto queued = Receive(pair.handles[1], 100, session);
    Check(queued.payload == "queued" && queued.count == 1 && shutdowns == 1 &&
          (Flags(pair, 1) & socket_shared::kNativeReadShutdown),
          "queued data and rights are delivered before the actual native receive half-close");
    session.Finish(queued.delivery);
    auto empty = Receive(pair.handles[1], 100, session);
    Check(kind == 2 ? empty.status == -EAGAIN : empty.status == 0 && empty.result == 0,
          "empty read-shutdown result follows Linux stream/record versus datagram semantics");
  }
  for (int kind : {2, 5}) {
    Reset(); auto pair = MakePair(kind); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
    Send(pair.handles[0], "", session, true);
    Check(Shutdown(pair.handles[1], 0, session) == 0 && shutdowns == 0,
          "record counters preserve a zero-payload packet across read shutdown");
    auto empty_record = Receive(pair.handles[1], 0, session);
    Check(empty_record.count == 1 && empty_record.result == 0 && shutdowns == 1,
          "zero-payload input keeps rights until its record is consumed");
    session.Finish(empty_record.delivery);
  }
}

void FailedRecordTail() {
  Reset(); auto pair = MakePair(5); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
  Send(pair.handles[0], "before", session);
  short_send = 5;
  Send(pair.handles[0], "unfinished", session, true);
  Check(g_rights_in_flight == 1 && (Flags(pair, 0) & socket_shared::kTailPending),
        "accepted partial record owns its descriptors until completion or native failure");
  fail_send = 10054;
  PumpSocketIo();
  Check(g_rights_in_flight == 0 && g_rights_groups.empty() && g_socket_io_edges.empty() &&
        !(Flags(pair, 0) & socket_shared::kTailPending) && pair.native[1]->fin,
        "failed native tail cancels only its rights and actually ends the broken native direction");
  auto reset = Receive(pair.handles[1], 100, session);
  auto before = Receive(pair.handles[1], 100, session);
  auto end = Receive(pair.handles[1], 100, session);
  Check(reset.status == -ECONNRESET && before.payload == "before" && !before.count &&
        end.status == 0 && end.result == 0,
        "one failed record reports one reset while preserving earlier complete records before EOF");
  auto denied = Send(pair.handles[0], "replacement", session);
  Check(Read<int32_t>(denied.bytes, 4) == -EPIPE, "broken record cannot be replaced by a later ordinary write");
}

void RenamedAuthenticationAndRetirementRetry() {
  Reset(); auto pair = MakePair(1); RightsDeliverySession session{reinterpret_cast<HANDLE>(2)};
  named = true; pair.connection->pair = false;
  pair.connection->hidden = "hidden"; pair.connection->server = "original"; pair.connection->client_server = "renamed";
  auto send = Send(pair.handles[0], "renamed-path", session);
  auto receive = Receive(pair.handles[1], 100, session);
  Check(Read<int64_t>(send.bytes, 8) == 12 && receive.payload == "renamed-path",
        "named authentication respects the client's actual peer path after listener rename");

  Reset(); pair = MakePair(5);
  Send(pair.handles[0], "kept", session);
  pair.native[0]->stream.assign(kSocketIoMaximum + 1, 'u');
  CloseSocketHandles(pair.handles[0]);
  const auto id = pair.connection->endpoint[0]->view->Id();
  pair.connection->retired[0] = true;
  socket_shared::Write(&pair.connection->endpoint[0]->view->Data()->phase, static_cast<uint64_t>(socket_shared::Phase::kRetired));
  RetireSocketIo(id);
  Check(g_socket_io_records.at(id)->unread_seen && !pair.native[0]->closed,
        "bounded retirement persists its unread observation while more native input remains");
  // Model the final queued byte disappearing in the next native boundary.
  pair.native[0]->stream.clear();
  fail_close_id = pair.native[0]->id;
  RetireSocketIo(id);
  Check(!pair.native[0]->closed && g_socket_io_internal.count(id) &&
        (Flags(pair, 1) & socket_shared::kResetPending),
        "failed actual native close retains capability and unread-reset observation for retry");
  RetireSocketIo(id);
  Check(pair.native[0]->closed && !g_socket_io_internal.count(id), "retirement retry releases capability only after actual native close succeeds");
  auto reset = Receive(pair.handles[1], 100, session);
  auto kept = Receive(pair.handles[1], 100, session);
  Check(reset.status == -ECONNRESET && kept.payload == "kept", "retirement retries preserve exactly one reset and already queued peer data");
}

void RetiredCapabilityCloseRetry() {
  for (bool fail_gate : {false, true}) {
    Reset(); auto pair = MakePair(5);
    const auto id = pair.connection->endpoint[0]->view->Id();
    const auto record = g_socket_io_records.at(id);
    const HANDLE native = record->endpoint.socket->handles.native;
    const HANDLE section = record->endpoint.socket->handles.section;
    const HANDLE gate = record->endpoint.socket->handles.gate;
    CloseSocketHandles(pair.handles[0]);
    pair.connection->retired[0] = true;
    socket_shared::Write(&pair.connection->endpoint[0]->view->Data()->phase,
                         static_cast<uint64_t>(socket_shared::Phase::kRetired));
    fail_close_handle = fail_gate ? gate : section;
    RetireSocketIo(id);
    Check(pair.native[0]->closed && record->endpoint.socket->handles.native == nullptr &&
          record->endpoint.socket->handles.section == section && Get(section),
          "successful native retirement preserves only unfinished section/gate ownership on close failure");
    Check(g_socket_io_internal.count(id) && g_socket_io_records.count(id) && g_socket_quarantine.empty(),
          "a partial protocol close remains internal and retains its exact generation");
    auto replacement = std::make_shared<Native>();
    replacement->id = 99;
    handles.emplace(reinterpret_cast<uintptr_t>(native), Handle{Kind::kNative, replacement, 99});
    const unsigned before = receives;
    RetireSocketIo(id);
    Check(Get(native) && !replacement->closed && receives == before,
          "capability-only protocol retry performs no native I/O or close on a reused handle value");
    Check(!g_socket_io_internal.count(id) && !g_socket_io_records.count(id) && !Get(section) && !Get(gate),
          "protocol ownership ends only after its last paired CloseHandle succeeds");
    CloseNativeSocket(native);
  }
}
}

int main() {
  fixture::BoundOwnerControl();
  fixture::NativeUnixNames();
  fixture::NativePairAuthentication();
  fixture::SendFailureAndPartial();
  fixture::LostRepliesAndPeek();
  fixture::DatagramRecords();
  fixture::SeqpacketTailsAndShutdown();
  fixture::SeqpacketUnreadClose();
  fixture::ValidationAndZero();
  fixture::UnsupportedUrgentAndListenerIo();
  fixture::ReadShutdownPreservesInput();
  fixture::FailedRecordTail();
  fixture::RenamedAuthenticationAndRetirementRetry();
  fixture::RetiredCapabilityCloseRetry();
  fixture::Reset();
  std::printf("production broker I/O: %u checks, %u failures\n", fixture::checks, fixture::failures);
  return fixture::failures ? 1 : 0;
}
