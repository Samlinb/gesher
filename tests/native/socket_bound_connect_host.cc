// Exact producer/classifier/collector code; native sockets and OS ownership
// are controlled boundaries. This is not a claim to execute Windows on Linux.
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include "binder_wire.h"
#include "socket_lifetime_graph.h"

#define WINAPI
#define BCRYPT_SUCCESS(value) ((value) >= 0)
using HANDLE = void*;
using HMODULE = void*;
using DWORD = uint32_t;
using LONG64 = int64_t;
constexpr DWORD ERROR_SUCCESS = 0, ERROR_INVALID_HANDLE = 6, ERROR_ACCESS_DENIED = 5;
constexpr DWORD ERROR_FILE_NOT_FOUND = 2, ERROR_PATH_NOT_FOUND = 3, ERROR_SHARING_VIOLATION = 32;
constexpr DWORD ERROR_TIMEOUT = 1460, DUPLICATE_SAME_ACCESS = 2;
constexpr int FALSE = 0, BCRYPT_USE_SYSTEM_PREFERRED_RNG = 2;
const HANDLE INVALID_HANDLE_VALUE = reinterpret_cast<HANDLE>(~uintptr_t(0));
namespace wire = gesher::binder_wire;
namespace socket_shared = gesher::socket_shared;

namespace fixture {
unsigned checks = 0, failures = 0, connects = 0, sends = 0, receives = 0, aborts = 0, shutdowns = 0;
uintptr_t last_shutdown = 0;
uint64_t now = 100, next_id = 10;
uintptr_t next_handle = 100;
int error = 0, connect_error = 0;
DWORD win_error = 0;
bool fail_file_close = false, fail_random = false, hold_connect = false;
bool replace_before_pin = false;
std::vector<std::string> events;
size_t send_limit = SIZE_MAX, receive_limit = SIZE_MAX;
std::deque<int> accepted_modes;
void Check(bool value, const char* what) {
  ++checks;
  if (!value) { ++failures; std::fprintf(stderr, "FAIL bound-connect: %s\n", what); }
}
struct Native {
  uint64_t id = ++next_id;
  std::string local, remote;
  std::weak_ptr<Native> peer;
  std::deque<uint8_t> bytes;
  std::deque<std::shared_ptr<Native>> accepts;
  bool listening = false, nonblocking = false, reset = false, eof = false, abortive = false;
  int send_error = 0, receive_error = 0, close_error = 0, option_error = 0, shutdown_error = 0;
  uintptr_t provider_owner = 0;
  bool write_shutdown = false, read_shutdown = false;
  std::deque<int> mode_results;
};
enum class Kind { kNative, kCapability, kGate, kFile };
struct Handle {
  Kind kind;
  std::shared_ptr<Native> native;
  socket_shared::Identity id{};
  std::string key;
  bool admission = false;
};
std::map<uintptr_t, Handle> handles;
std::map<std::string, std::pair<std::string, std::weak_ptr<Native>>> files;
std::map<socket_shared::Identity, DWORD> gate_errors;
std::map<socket_shared::Identity, unsigned> gate_depth;
HANDLE Make(Handle value) {
  const uintptr_t id = ++next_handle;
  handles.emplace(id, std::move(value));
  return reinterpret_cast<HANDLE>(id);
}
Handle* Get(HANDLE handle) {
  auto found = handles.find(reinterpret_cast<uintptr_t>(handle));
  return found == handles.end() ? nullptr : &found->second;
}
std::shared_ptr<Native> GetNative(uintptr_t handle) {
  const auto* found = Get(reinterpret_cast<HANDLE>(handle));
  return found && found->kind == Kind::kNative ? found->native : nullptr;
}
int Fail(int value) { error = value; return -1; }
}
bool CloseHandle(HANDLE value) {
  auto* found = fixture::Get(value);
  if (!found) return false;
  if (found->kind == fixture::Kind::kFile) fixture::events.push_back("file_close");
  if (found->kind == fixture::Kind::kFile && found->admission && fixture::fail_file_close) {
    fixture::fail_file_close = false;
    return false;
  }
  return fixture::handles.erase(reinterpret_cast<uintptr_t>(value)) != 0;
}
HANDLE GetCurrentProcess() { return reinterpret_cast<HANDLE>(1); }
bool DuplicateHandle(HANDLE, HANDLE source, HANDLE, HANDLE* out, DWORD, int, DWORD) {
  auto* found = fixture::Get(source);
  if (!found) return false;
  *out = fixture::Make(*found);
  return true;
}
uint64_t GetTickCount64() { return fixture::now; }
DWORD GetLastError() { return fixture::win_error; }
LONG64 InterlockedExchange64(volatile LONG64* value, LONG64 next) {
  const LONG64 old = *value; *value = next; return old;
}
int BCryptGenRandom(void*, unsigned char* bytes, unsigned long count, unsigned long) {
  fixture::events.push_back("random");
  if (fixture::fail_random) return -1;
  static uint8_t generation = 20;
  ++generation;
  for (unsigned long i = 0; i < count; ++i) bytes[i] = static_cast<uint8_t>(generation + 7 * i);
  return 0;
}

namespace gesher::socket_shared {
uint64_t Read(const volatile uint64_t* value) { return *value; }
void Write(volatile uint64_t* value, uint64_t next) { *value = next; }
void ChangeBits(volatile uint64_t* value, uint64_t clear, uint64_t set) { *value = (*value & ~clear) | set; }
struct View {
  State state{};
  HANDLE gate = nullptr;
  State* Data() { return &state; }
  Identity Id() const { return state.endpoint; }
  uint64_t Flags() const { return state.flags; }
  void ChangeFlags(uint64_t clear, uint64_t set) { ChangeBits(&state.flags, clear, set); }
  HANDLE GateHandle() const { return gate; }
  ~View() { if (gate) CloseHandle(gate); }
  static DWORD Create(int family, int type, uint64_t flags, HANDLE* section, std::shared_ptr<View>* out) {
    auto view = std::make_shared<View>();
    view->state.endpoint.word[0] = ++fixture::next_id;
    view->state.native_family = family; view->state.native_type = type; view->state.flags = flags;
    view->gate = fixture::Make({fixture::Kind::kGate, {}, view->Id(), {}});
    *section = fixture::Make({fixture::Kind::kCapability, {}, view->Id(), {}});
    *out = std::move(view);
    return ERROR_SUCCESS;
  }
};
struct Gate {
  Identity id;
  DWORD error;
  Gate(const std::shared_ptr<View>& view, DWORD) : id(view->Id()), error(fixture::gate_errors[id]) {
    fixture::events.push_back("gate");
    if (!error) ++fixture::gate_depth[id];
  }
  ~Gate() { if (!error) --fixture::gate_depth[id]; }
  DWORD Error() const { return error; }
};
DWORD SameObject(HANDLE first, HANDLE second, bool* same) {
  const auto* a = fixture::Get(first); const auto* b = fixture::Get(second);
  if (!a || !b) return ERROR_INVALID_HANDLE;
  *same = a->kind == b->kind && (a->kind == fixture::Kind::kNative ? a->native == b->native : a->id == b->id);
  return ERROR_SUCCESS;
}
DWORD CapabilityHandleCount(HANDLE section, uint32_t* count) {
  const auto* cap = fixture::Get(section);
  if (!cap || cap->kind != fixture::Kind::kCapability) return ERROR_INVALID_HANDLE;
  *count = 0;
  for (const auto& [handle, value] : fixture::handles)
    if (value.kind == fixture::Kind::kCapability && value.id == cap->id) ++*count;
  return ERROR_SUCCESS;
}
}

struct BrokerUnixAddress { uint16_t family; char path[108]; };
struct BrokerPollFd { uintptr_t fd; int16_t events, revents; };
struct BrokerLinger { uint16_t onoff, seconds; };
constexpr int kSolSocket = 0xffff, kSoLinger = 0x80;
constexpr int16_t kPollErr = 1, kPollRdNorm = 0x100, kPollWrNorm = 0x10;
int NativeMode(uintptr_t value, long, unsigned long* mode) {
  fixture::events.push_back("mode");
  const auto socket = fixture::GetNative(value);
  if (!socket) return fixture::Fail(10038);
  if (!socket->mode_results.empty()) {
    const int error = socket->mode_results.front(); socket->mode_results.pop_front();
    if (error) return fixture::Fail(error);
  }
  socket->nonblocking = *mode != 0;
  return 0;
}
int NativeOption(uintptr_t value, int, int name, const char* bytes, int length) {
  const auto socket = fixture::GetNative(value);
  if (!socket || name != kSoLinger || length != sizeof(BrokerLinger)) return fixture::Fail(10022);
  if (socket->option_error) return fixture::Fail(socket->option_error);
  BrokerLinger linger{}; std::memcpy(&linger, bytes, sizeof(linger));
  socket->abortive = linger.onoff && linger.seconds == 0;
  return 0;
}
int NativeClose(uintptr_t value) {
  const auto socket = fixture::GetNative(value);
  if (!socket) return fixture::Fail(10038);
  if (socket->close_error) return fixture::Fail(socket->close_error);
  fixture::handles.erase(value);
  if (socket->abortive) {
    ++fixture::aborts;
    if (const auto peer = socket->peer.lock()) { peer->bytes.clear(); peer->reset = true; }
  }
  bool alias = false;
  for (const auto& [id, handle] : fixture::handles)
    if (handle.kind == fixture::Kind::kNative && handle.native == socket) alias = true;
  if (!alias) if (const auto peer = socket->peer.lock()) peer->eof = true;
  return 0;
}
int NativeName(uintptr_t value, void* result, int* length, bool peer) {
  const auto socket = fixture::GetNative(value);
  if (!socket) return fixture::Fail(10038);
  if (peer && socket->peer.expired()) return fixture::Fail(10057);
  const std::string& name = peer ? socket->remote : socket->local;
  BrokerUnixAddress address{}; address.family = 1;
  if (name.size() >= sizeof(address.path)) return fixture::Fail(10022);
  std::memcpy(address.path, name.c_str(), name.size() + 1);
  const int count = std::min(*length, static_cast<int>(sizeof(address)));
  std::memcpy(result, &address, count); *length = static_cast<int>(2 + name.size() + 1);
  return 0;
}
int NativeSockName(uintptr_t value, void* result, int* length) { return NativeName(value, result, length, false); }
int NativePeerName(uintptr_t value, void* result, int* length) { return NativeName(value, result, length, true); }
int NativeConnect(uintptr_t value, const void* bytes, int) {
  fixture::events.push_back("connect");
  ++fixture::connects;
  const auto socket = fixture::GetNative(value);
  if (!socket || !socket->nonblocking) return fixture::Fail(10022);
  if (fixture::connect_error && fixture::connect_error != 10035) return fixture::Fail(fixture::connect_error);
  const auto* address = static_cast<const BrokerUnixAddress*>(bytes);
  const auto found = fixture::files.find(address->path);
  const auto listener = found == fixture::files.end() ? nullptr : found->second.second.lock();
  if (!listener || !listener->listening) return fixture::Fail(10061);
  auto accepted = std::make_shared<fixture::Native>();
  accepted->mode_results = fixture::accepted_modes;
  accepted->local = listener->local; accepted->remote = socket->local; accepted->peer = socket;
  socket->remote = address->path; socket->peer = accepted;
  socket->provider_owner = value;
  listener->accepts.push_back(accepted);
  return fixture::connect_error ? fixture::Fail(fixture::connect_error) : 0;
}
uintptr_t NativeAccept(uintptr_t value, void* bytes, int* length) {
  const auto listener = fixture::GetNative(value);
  if (!listener || listener->accepts.empty()) { fixture::Fail(10035); return UINTPTR_MAX; }
  const auto accepted = listener->accepts.front(); listener->accepts.pop_front();
  HANDLE result = fixture::Make({fixture::Kind::kNative, accepted, {}, {}});
  NativePeerName(reinterpret_cast<uintptr_t>(result), bytes, length);
  return reinterpret_cast<uintptr_t>(result);
}
int NativeSend(uintptr_t value, const char* bytes, int length, int) {
  ++fixture::sends;
  const auto socket = fixture::GetNative(value);
  if (!socket) return fixture::Fail(10038);
  if (socket->write_shutdown) return fixture::Fail(10058);
  if (socket->send_error) return fixture::Fail(socket->send_error);
  const auto peer = socket->peer.lock();
  if (!peer || socket->reset) return fixture::Fail(10054);
  const size_t size = std::min(static_cast<size_t>(length), fixture::send_limit);
  peer->bytes.insert(peer->bytes.end(), bytes, bytes + size);
  return static_cast<int>(size);
}
int NativeReceive(uintptr_t value, char* bytes, int length, int flags) {
  ++fixture::receives;
  const auto socket = fixture::GetNative(value);
  if (!socket) return fixture::Fail(10038);
  if (socket->reset) return fixture::Fail(10054);
  if (socket->receive_error) return fixture::Fail(socket->receive_error);
  if (socket->bytes.empty()) return socket->eof ? 0 : fixture::Fail(10035);
  const size_t size = std::min({socket->bytes.size(), static_cast<size_t>(length),
                               flags & 2 ? SIZE_MAX : fixture::receive_limit});
  for (size_t i = 0; i < size; ++i) bytes[i] = static_cast<char>(socket->bytes[i]);
  if (!(flags & 2)) socket->bytes.erase(socket->bytes.begin(), socket->bytes.begin() + size);
  return static_cast<int>(size);
}
int NativeShutdown(uintptr_t value, int how) {
  ++fixture::shutdowns;
  fixture::last_shutdown = value;
  const auto socket = fixture::GetNative(value);
  if (!socket) return fixture::Fail(10038);
  if (socket->provider_owner != value) return fixture::Fail(10057);
  if (socket->shutdown_error) return fixture::Fail(socket->shutdown_error);
  const auto peer = socket->peer.lock();
  if (!peer) return fixture::Fail(10057);
  if (how != 1) socket->read_shutdown = true;
  if (how != 0) { socket->write_shutdown = true; peer->eof = true; }
  return 0;
}
int NativePoll(BrokerPollFd* poll, unsigned long, int) {
  poll->revents = fixture::hold_connect ? 0 : kPollWrNorm;
  return fixture::hold_connect ? 0 : 1;
}
int NativeGetOption(uintptr_t, int, int, char* bytes, int* length) {
  if (*length < static_cast<int>(sizeof(int))) return fixture::Fail(10022);
  const int zero = 0; std::memcpy(bytes, &zero, sizeof(zero)); *length = sizeof(zero); return 0;
}
struct BrokerWinsock {
  decltype(&NativeMode) ioctl = NativeMode;
  decltype(&NativeOption) setopt = NativeOption;
  decltype(&NativeClose) close = NativeClose;
  decltype(&NativeSockName) sockname = NativeSockName;
  decltype(&NativePeerName) peername = NativePeerName;
  decltype(&NativeConnect) connect = NativeConnect;
  decltype(&NativeAccept) accept = NativeAccept;
  decltype(&NativePoll) poll = NativePoll;
  decltype(&NativeGetOption) getopt = NativeGetOption;
  int (*error)() = [] { return fixture::error; };
};
const BrokerWinsock& Winsock() { static BrokerWinsock value; return value; }
HMODULE LoadLibraryW(const wchar_t*) { return reinterpret_cast<HMODULE>(1); }
void* GetProcAddress(HMODULE, const char* name) {
  return !std::strcmp(name, "send") ? reinterpret_cast<void*>(&NativeSend) :
         !std::strcmp(name, "recv") ? reinterpret_cast<void*>(&NativeReceive) :
         !std::strcmp(name, "shutdown") ? reinterpret_cast<void*>(&NativeShutdown) : nullptr;
}
#include "bound_helpers_production.inc"
struct SocketHandles { HANDLE native = nullptr, section = nullptr, gate = nullptr; };
std::mutex g_socket_quarantine_lock;
std::vector<SocketHandles> g_socket_quarantine;
#include "bound_close_production.inc"
struct SocketObserver {
  HANDLE section = nullptr;
  std::shared_ptr<socket_shared::View> view;
  ~SocketObserver() { if (section) CloseObservedSocketSection(section); }
};
std::map<socket_shared::Identity, std::shared_ptr<SocketObserver>> g_socket_observers;
std::shared_ptr<SocketObserver> ObserveSocket(HANDLE section, const std::shared_ptr<socket_shared::View>& view) {
  auto observer = std::make_shared<SocketObserver>(); observer->view = view;
  if (!DuplicateHandle(GetCurrentProcess(), section, GetCurrentProcess(), &observer->section, 0, FALSE, 2)) return {};
  g_socket_observers.emplace(view->Id(), observer);
  return observer;
}
struct ImportedSocket {
  SocketHandles handles;
  std::shared_ptr<socket_shared::View> view;
  std::shared_ptr<SocketObserver> observer;
  ~ImportedSocket() { CloseSocketHandles(handles); }
};
bool ImportSocket(HANDLE process, uint64_t native, uint64_t section, uint64_t gate, ImportedSocket* out) {
  const auto* cap = fixture::Get(reinterpret_cast<HANDLE>(section));
  if (!cap || !g_socket_observers.count(cap->id)) return false;
  out->observer = g_socket_observers.at(cap->id); out->view = out->observer->view;
  return DuplicateHandle(process, reinterpret_cast<HANDLE>(native), GetCurrentProcess(), &out->handles.native, 0, FALSE, 2) &&
    DuplicateHandle(process, reinterpret_cast<HANDLE>(section), GetCurrentProcess(), &out->handles.section, 0, FALSE, 2) &&
    DuplicateHandle(process, reinterpret_cast<HANDLE>(gate), GetCurrentProcess(), &out->handles.gate, 0, FALSE, 2);
}
#include "bound_pending_production.inc"
#include "bound_names_production.inc"
#include "bound_publish_production.inc"
#include "bound_backlog_production.inc"

struct NamedConnection {
  std::string hidden, client_server;
  socket_shared::Identity listener{};
  std::shared_ptr<SocketObserver> endpoint[2];
  uint32_t slot[2]{};
  bool retired[2]{};
};
struct ManagedConnect {
  std::shared_ptr<ImportedSocket> operation;
  std::shared_ptr<NamedConnection> connection;
  std::shared_ptr<ManagedListener> listener;
};
std::mutex g_rights_lock, g_socket_reaper_lock, g_socket_observers_lock;
socket_shared::Identity g_socket_broker{{77, 88}};
std::map<socket_shared::Identity, std::shared_ptr<ManagedListener>> g_socket_listeners;
std::map<std::string, std::shared_ptr<ManagedListener>> g_listener_files;
std::map<socket_shared::Identity, ManagedConnect> g_socket_connects;
std::map<std::string, std::shared_ptr<NamedConnection>> g_named;
std::map<uint32_t, std::shared_ptr<NamedConnection>> g_named_slots;
std::map<socket_shared::Identity, std::shared_ptr<NamedConnection>> g_endpoint_connections;
std::map<socket_shared::Identity, uint32_t> g_socket_io_internal;
std::map<socket_shared::Identity, std::vector<socket_shared::Identity>> g_socket_io_edges;
struct RightsEntry {
  HANDLE handle;
  uint64_t metadata;
  HANDLE shared;
  uint32_t kind;
  socket_shared::Identity endpoint{};
};
struct RightsGroup { std::vector<RightsEntry> entries; };
std::map<uint64_t, std::deque<std::shared_ptr<RightsGroup>>> g_rights_queues;
std::vector<wire::StreamPositions> positions(wire::kRightsSlots);
volatile wire::StreamPositions* g_stream_positions = positions.data();
void PublishEndpoint(const std::shared_ptr<NamedConnection>&, int, const std::shared_ptr<SocketObserver>&,
                      socket_shared::Role) { fixture::Check(false, "bound byte-only connections never publish rights slots"); }
void RetireSocketIo(const socket_shared::Identity&) { fixture::Check(false, "bound byte-only connections have no framed native owner"); }
uint64_t QueueOf(uint32_t receiver, uint32_t sender) { return uint64_t(receiver) << 32 | sender; }
void DetachQueue(uint64_t, std::vector<RightsEntry>*) { fixture::Check(false, "bound byte-only connections own no rights queues"); }
void CloseRightsEntry(const RightsEntry&) { fixture::Check(false, "bound byte-only fixture has no queued rights"); }
bool IsHiddenName(const std::string&) { return false; }
bool DeleteFileA(const char*) { fixture::Check(false, "bound public path is never deleted by lifetime collection"); return false; }
HANDLE OpenUnixIdentity(const std::string& path, bool admission = false) {
  fixture::events.push_back(admission ? "pin" : "identity");
  const auto found = fixture::files.find(path);
  if (found == fixture::files.end()) { fixture::win_error = ERROR_FILE_NOT_FOUND; return INVALID_HANDLE_VALUE; }
  return fixture::Make({fixture::Kind::kFile, {}, {},
      found->second.first + (admission && fixture::replace_before_pin ? "replacement" : ""), admission});
}
std::string FileIdentity(HANDLE handle) {
  fixture::events.push_back("file_id");
  const auto* found = fixture::Get(handle);
  return found ? found->key : std::string();
}
int32_t DrainListener(const std::shared_ptr<ManagedListener>& listener, size_t limit);
#include "socket_bound_connect_broker.inc"
#include "bound_accept_production.inc"

bool ExportSocket(HANDLE process, const SocketHandles& source, SocketHandles* out) {
  return DuplicateHandle(GetCurrentProcess(), source.native, process, &out->native, 0, FALSE, 2) &&
         DuplicateHandle(GetCurrentProcess(), source.section, process, &out->section, 0, FALSE, 2) &&
         DuplicateHandle(GetCurrentProcess(), source.gate, process, &out->gate, 0, FALSE, 2);
}
struct RightsDeliverySession {
  uint64_t next = 0;
  std::map<uint64_t, std::vector<RightsEntry>> deliveries;
  uint64_t Begin() { deliveries.emplace(++next, std::vector<RightsEntry>{}); return next; }
  ~RightsDeliverySession() {
    for (const auto& [id, entries] : deliveries) for (const auto& entry : entries)
      CloseSocketHandles({entry.handle, entry.shared, reinterpret_cast<HANDLE>(entry.metadata)});
  }
};
#include "bound_deliver_production.inc"
bool ProgressManagedConnects(std::vector<std::shared_ptr<ImportedSocket>>* release) {
  return ProgressBoundConnects(release);
}
#include "bound_reaper_production.inc"

namespace fixture {
struct Endpoint {
  SocketHandles app;
  std::shared_ptr<Native> native;
  std::shared_ptr<socket_shared::View> view;
  std::shared_ptr<ManagedListener> owner;
  ~Endpoint() { CloseSocketHandles(app); }
  void CloseApp() { CloseSocketHandles(app); app = {}; }
};
std::shared_ptr<Endpoint> EndpointAt(const std::string& native_name, const std::string& public_name,
                                     bool listener = false, size_t backlog = 8) {
  auto endpoint = std::make_shared<Endpoint>();
  endpoint->native = std::make_shared<Native>();
  endpoint->native->local = native_name; endpoint->native->listening = listener;
  endpoint->native->nonblocking = listener;
  socket_shared::View::Create(1, 1, socket_shared::kVirtualLinger, &endpoint->app.section, &endpoint->view);
  endpoint->app.native = Make({Kind::kNative, endpoint->native, endpoint->view->Id(), {}});
  DuplicateHandle(GetCurrentProcess(), endpoint->view->GateHandle(), GetCurrentProcess(),
                   &endpoint->app.gate, 0, FALSE, 2);
  auto observer = ObserveSocket(endpoint->app.section, endpoint->view);
  auto owner = std::make_shared<ManagedListener>();
  owner->observer = observer; owner->name = native_name;
  owner->file_key = "generation-" + std::to_string(endpoint->view->Id().word[0]);
  owner->file = Make({Kind::kFile, {}, {}, owner->file_key});
  owner->listening = listener; owner->backlog = backlog;
  DuplicateHandle(GetCurrentProcess(), endpoint->app.native, GetCurrentProcess(), &owner->native, 0, FALSE, 2);
  g_socket_listeners.emplace(endpoint->view->Id(), owner);
  if (listener) g_listener_files.emplace(owner->file_key, owner);
  endpoint->owner = owner;
  files[native_name] = {owner->file_key, endpoint->native};
  PublishUnixName(endpoint->view, false, reinterpret_cast<const uint8_t*>(public_name.c_str()), public_name.size() + 1);
  socket_shared::Write(&endpoint->view->Data()->role, static_cast<uint64_t>(listener ? socket_shared::Role::kListener : socket_shared::Role::kBound));
  socket_shared::Write(&endpoint->view->Data()->phase, static_cast<uint64_t>(listener ? socket_shared::Phase::kConnected : socket_shared::Phase::kUnmanaged));
  return endpoint;
}
int32_t Begin(const std::shared_ptr<Endpoint>& source, const std::string& target) {
  auto operation = std::make_shared<ImportedSocket>();
  if (!ImportSocket(GetCurrentProcess(), reinterpret_cast<uintptr_t>(source->app.native),
                    reinterpret_cast<uintptr_t>(source->app.section), reinterpret_cast<uintptr_t>(source->app.gate),
                    operation.get())) return -EPERM;
  socket_shared::Gate gate(source->view, 0);
  std::lock_guard<std::mutex> lock(g_rights_lock);
  return BeginBoundConnect(operation, source->owner, target);
}
int32_t Shutdown(const std::shared_ptr<Endpoint>& source, int how, HANDLE native = nullptr) {
  ImportedSocket operation;
  if (!ImportSocket(GetCurrentProcess(), reinterpret_cast<uintptr_t>(native ? native : source->app.native),
                    reinterpret_cast<uintptr_t>(source->app.section), reinterpret_cast<uintptr_t>(source->app.gate),
                    &operation)) return -EPERM;
  socket_shared::Gate gate(source->view, 0);
  if (gate.Error() != ERROR_SUCCESS) return -EIO;
  return ShutdownBoundSocketIo(operation, how);
}
int32_t Accept(const std::shared_ptr<Endpoint>& listener, RightsDeliverySession* deliveries,
                SocketHandles* staging, std::string* peer) {
  uint64_t delivery = 0;
  return ManagedAccept(GetCurrentProcess(), reinterpret_cast<uintptr_t>(listener->app.native),
      reinterpret_cast<uintptr_t>(listener->app.section), reinterpret_cast<uintptr_t>(listener->app.gate),
      deliveries, &delivery, staging, peer);
}
std::string PublicName(const std::shared_ptr<socket_shared::View>& view, bool peer) {
  const auto* state = view->Data();
  const uint64_t size = peer ? state->peer_name_size : state->local_name_size;
  if (!size) return "<unknown>";
  if (size == 1) return {};
  return std::string(reinterpret_cast<const char*>(peer ? state->peer_name : state->local_name), size - 2);
}
std::shared_ptr<socket_shared::View> ExportedView(const SocketHandles& handles) {
  const auto* cap = Get(handles.section);
  return cap && g_socket_observers.count(cap->id) ? g_socket_observers.at(cap->id)->view : nullptr;
}
void Reset() {
  g_bound_connects.clear(); g_socket_connects.clear(); g_listener_files.clear(); g_socket_listeners.clear();
  g_socket_observers.clear(); RetryQuarantinedSocketHandles();
  Check(g_socket_quarantine.empty(), "cleanup retains no failed handle after retry succeeds");
  Check(handles.empty(), "completed scenario leaves no kernel handle owner behind");
  handles.clear(); files.clear(); gate_errors.clear(); gate_depth.clear();
  connect_error = 0; hold_connect = false; fail_file_close = false; fail_random = false;
  send_limit = receive_limit = SIZE_MAX; now += 10000;
  accepted_modes.clear();
  events.clear(); replace_before_pin = false;
}
}

int main() {
  using namespace fixture;
  {
    auto listener = EndpointAt("C:\\listener", "./listener", true);
    auto source = EndpointAt("C:\\client", "./client");
    Check(Begin(source, "C:\\listener") == 0, "bound connect completes only after accepted nonce proof");
    const auto pin = std::find(events.begin(), events.end(), "pin");
    Check(pin != events.end() && events.end() - pin >= 4 &&
          std::vector<std::string>(pin, pin + 4) == std::vector<std::string>{"pin", "file_id", "connect", "file_close"},
          "deny-delete admission contains only final identity verification and one native connect");
    Check(PublicName(source->view, true) == "./listener", "client sees original listener spelling");
    Check((source->view->Flags() & socket_shared::kNamedStream) == 0 && g_endpoint_connections.empty(),
          "byte-only association never enables descriptor framing");
    Check((source->view->Flags() & socket_shared::kNativeNonblocking) == 0 && !source->native->nonblocking,
          "completed blocking handoff restores native mode and clears force bit");
    Check(NativeSend(reinterpret_cast<uintptr_t>(source->app.native), "X", 1, 0) == 1,
          "application byte can queue before public accept");
    RightsDeliverySession deliveries;
    SocketHandles accepted;
    std::string peer;
    Check(Accept(listener, &deliveries, &accepted, &peer) == 0 && peer == "./client",
          "accepted endpoint reports the positively associated source spelling");
    char byte = 0;
    Check(NativeReceive(reinterpret_cast<uintptr_t>(accepted.native), &byte, 1, 0) == 1 && byte == 'X',
          "first application byte is intact and no nonce leaks");
    Check(PublicName(ExportedView(accepted), false) == "./listener" &&
          PublicName(ExportedView(accepted), true) == "./client", "accepted canonical local and peer names are exact");
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "./client");
    send_limit = 7;
    const unsigned before = connects;
    Check(Begin(source, "C:\\listener") == -EINPROGRESS && g_bound_connects.size() == 1,
          "partial native nonce remains a broker-owned pending operation");
    const auto attempt = g_bound_connects.begin()->second;
    Check(attempt->sent == 7 && attempt->consumed == 0 && source->native->nonblocking,
          "partial prefix is never consumed or exposed before full proof");
    Check(Begin(source, "C:\\listener") == -EALREADY && connects == before + 1,
          "repeated connect while pending never replays the native operation");
    source->view->ChangeFlags(0, socket_shared::kNonblocking);
    for (unsigned i = 0; i < 8 && !g_bound_connects.empty(); ++i) ReapSocketLifetimes();
    Check(g_bound_connects.empty() && source->native->nonblocking &&
          (source->view->Flags() & socket_shared::kNativeNonblocking) == 0,
          "handoff uses the current logical mode and clears the force-mode bit even when nonblocking");
    Check((source->view->Data()->io_flags & socket_shared::kByteOnlyConnected) &&
          source->view->Data()->phase == static_cast<uint64_t>(socket_shared::Phase::kUnmanaged),
          "public byte-only completion is published only after the private nonce drains");
    Check(Begin(source, "C:\\listener") == -EISCONN && connects == before + 1,
          "a lost successful reply cannot resend nonce or reconnect");
    Check(listener->owner->pending.size() == 1 &&
          GetNative(reinterpret_cast<uintptr_t>(listener->owner->pending.front()->handles.native))->bytes.empty(),
          "all partial sends produce exactly one invisible protocol prefix");
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    receive_limit = 3;
    Check(Begin(source, "C:\\listener") == -EINPROGRESS && g_bound_connects.size() == 1,
          "partial native nonce consumption retains the proven accepted endpoint");
    const auto attempt = g_bound_connects.begin()->second;
    Check(attempt->sent == 32 && attempt->consumed > 0 && attempt->consumed < 32 &&
          listener->view->Data()->pending_accepts == 0,
          "partial receive cannot make an accept visible");
    for (unsigned i = 0; i < 32 && !g_bound_connects.empty(); ++i) ReapSocketLifetimes();
    Check(g_bound_connects.empty() && listener->view->Data()->pending_accepts == 1,
          "automatic progress completes a partially consumed prefix without a caller retry");
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\listener", "./listener", true);
    auto first = EndpointAt("C:\\same", "./client");
    auto replacement = EndpointAt("C:\\same", "client");
    Check(Begin(first, "C:\\listener") == 0 && Begin(replacement, "C:\\listener") == 0,
          "two different bind generations with the same native spelling both connect");
    Check(NativeSend(reinterpret_cast<uintptr_t>(first->app.native), "A", 1, 0) == 1 &&
          NativeSend(reinterpret_cast<uintptr_t>(replacement->app.native), "B", 1, 0) == 1,
          "generation tags are application bytes sent after each authenticated connect");
    RightsDeliverySession deliveries;
    for (const auto& expected : {std::pair{"./client", 'A'}, std::pair{"client", 'B'}}) {
      SocketHandles accepted;
      std::string peer;
      char tag = 0;
      Check(Accept(listener, &deliveries, &accepted, &peer) == 0 && peer == expected.first,
            "accept maps a source spelling by nonce proof rather than native pathname equality");
      Check(NativeReceive(reinterpret_cast<uintptr_t>(accepted.native), &tag, 1, 0) == 1 && tag == expected.second,
            "generation association preserves native accept ordering and first application bytes");
    }
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\listener", "./listener", true);
    auto runtime = EndpointAt("C:\\collision", "./runtime");
    auto external = std::make_shared<Native>();
    external->local = "C:\\collision"; external->nonblocking = true;
    HANDLE raw = Make({Kind::kNative, external, {}, {}});
    BrokerUnixAddress target{1, {}};
    std::strcpy(target.path, "C:\\listener");
    Check(NativeConnect(reinterpret_cast<uintptr_t>(raw), &target, sizeof(target)) == 0,
          "an ordinary external generation connects first and remains idle");
    Check(Begin(runtime, "C:\\listener") == 0,
          "idle external same-path connection does not block runtime nonce association behind it");
    ReapSocketLifetimes();
    Check(listener->view->Data()->pending_accepts == 2 && g_bound_connects.empty(),
          "periodic listener classification advances after the final runtime attempt disappears");
    Check(NativeSend(reinterpret_cast<uintptr_t>(raw), "E", 1, 0) == 1 &&
          NativeSend(reinterpret_cast<uintptr_t>(runtime->app.native), "R", 1, 0) == 1,
          "both external and runtime bytes remain usable after classification");
    RightsDeliverySession deliveries;
    for (const auto& expected : {std::pair{"C:\\collision", 'E'}, std::pair{"./runtime", 'R'}}) {
      SocketHandles accepted;
      std::string peer;
      char tag = 0;
      Check(Accept(listener, &deliveries, &accepted, &peer) == 0 && peer == expected.first,
            "external accepted spelling is preserved without a pathname ownership guess");
      Check((ExportedView(accepted)->Data()->io_flags & socket_shared::kByteOnlyConnected) != 0,
            "actual external accept also publishes positive byte-only connection state");
      Check(NativeReceive(reinterpret_cast<uintptr_t>(accepted.native), &tag, 1, 0) == 1 && tag == expected.second,
            "same-path external coexistence preserves accept order and byte order");
    }
    Check(CloseNativeSocket(raw), "external native handle is closed exactly once");
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\external", "native-server", true);
    g_listener_files.erase(listener->owner->file_key);
    auto source = EndpointAt("C:\\client", "client");
    const unsigned before = sends;
    Check(Begin(source, "C:\\external") == 0 && sends == before,
          "an external target gets a real native connect without any nonce bytes");
    Check(PublicName(source->view, true) == "C:\\external",
          "external peer spelling comes from the actual native connection");
  }
  Reset();
  for (DWORD gate_error : {ERROR_TIMEOUT, ERROR_INVALID_HANDLE}) {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    gate_errors[listener->view->Id()] = gate_error;
    const unsigned before = connects;
    Check(Begin(source, "C:\\listener") == (gate_error == ERROR_TIMEOUT ? -EAGAIN : -EIO),
          "only an actual busy gate is a retryable pre-connect result");
    Check(connects == before && g_bound_connects.empty() &&
          std::find(events.begin(), events.end(), "pin") == events.end(),
          "gate errors neither initiate native connect nor acquire a deny-delete admission pin");
    gate_errors.clear();
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    replace_before_pin = true;
    const unsigned before = connects;
    Check(Begin(source, "C:\\listener") == -EAGAIN && connects == before && g_bound_connects.empty(),
          "replacement between identity discovery and final admission never connects the wrong generation");
    Check(!source->native->nonblocking && !(source->view->Flags() & socket_shared::kNativeNonblocking) &&
          source->view->Data()->phase == static_cast<uint64_t>(socket_shared::Phase::kUnmanaged),
          "pre-connect generation rejection restores native mode and leaves a natural retry");
    replace_before_pin = false;
    Check(Begin(source, "C:\\listener") == 0, "a rejected generation leaves the owned bound endpoint usable");
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    fail_file_close = true;
    Check(Begin(source, "C:\\listener") == 0 && g_socket_quarantine.size() == 1,
          "failed admission close transfers the exact deny-delete owner to retry storage");
    const HANDLE pin = g_socket_quarantine.empty() ? nullptr : g_socket_quarantine.front().section;
    Check(Get(pin) && Get(pin)->kind == Kind::kFile && Get(pin)->admission,
          "quarantine keeps the actual admission handle rather than a reconstructed path");
    RetryQuarantinedSocketHandles();
    Check(!Get(pin) && g_socket_quarantine.empty(), "automatic close retry releases the deny-delete pin");
  }
  Reset();
  for (bool restore_fails : {false, true}) {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    source->view->ChangeFlags(0, socket_shared::kNonblocking);
    source->native->mode_results = {0, restore_fails ? 10022 : 0};
    connect_error = 10061;
    const unsigned before = sends;
    Check(Begin(source, "C:\\listener") == (restore_fails ? -EIO : -ECONNREFUSED) && sends == before,
          "definitive native connect failure never sends a nonce");
    Check(source->view->Data()->phase == static_cast<uint64_t>(restore_fails
              ? socket_shared::Phase::kFailed : socket_shared::Phase::kUnmanaged),
          "mode restoration failure remains definitive instead of publishing native fallback");
    Check(restore_fails || !(source->view->Flags() & socket_shared::kNativeNonblocking),
          "restored nonblocking logical mode still clears the forced-native flag");
    connect_error = 0;
  }
  Reset();
  for (bool fail_close : {false, true}) {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    send_limit = 4;
    Check(Begin(source, "C:\\listener") == -EINPROGRESS, "abort scenario begins with a real partial native prefix");
    const auto attempt = g_bound_connects.at(source->view->Id());
    const SocketHandles operation = attempt->operation->handles;
    const HANDLE owner = source->owner->native;
    if (fail_close) source->native->close_error = 10035;
    else source->native->option_error = 10022;
    now += kBoundConnectDeadline;
    ReapSocketLifetimes();
    Check(attempt->failure == -ETIMEDOUT && !attempt->abort_complete && source->owner->native == owner,
          "setopt or abort-close failure leaves the exact native protocol owner retained");
    Check(Get(owner) && Get(operation.native) && Get(operation.section) && Get(operation.gate),
          "failed abort keeps the complete authenticated operation tuple for retry");
    Check(source->view->Data()->connect_error == ETIMEDOUT &&
          source->view->Data()->phase == static_cast<uint64_t>(socket_shared::Phase::kFailed),
          "bounded handshake expiry publishes one definitive error");
    socket_shared::Write(&source->view->Data()->connect_error, 0);
    listener->owner->listening = false;
    ReapSocketLifetimes();
    Check(source->view->Data()->connect_error == 0 && attempt->failure == -ETIMEDOUT,
          "cleanup and listener-loss retries do not recreate a consumed SO_ERROR token");
    listener->owner->listening = true;
    source->native->option_error = source->native->close_error = 0;
    ReapSocketLifetimes();
    Check(g_bound_connects.empty() && source->owner->native == nullptr && !Get(owner),
          "a later successful direct abort releases its retained native owner exactly once");
    Check(!Get(operation.native) && !Get(operation.section) && !Get(operation.gate) &&
          listener->owner->pending.empty(), "successful immediate reset discards the private accepted prefix and operation ownership");
    Check(Get(source->app.native) && source->view->Data()->connect_error == 0,
          "abort cleanup preserves the caller alias and the consumed error token");
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\same", "./runtime");
    auto external = std::make_shared<Native>();
    external->local = "C:\\same"; external->nonblocking = true;
    const HANDLE raw = Make({Kind::kNative, external, {}, {}});
    BrokerUnixAddress target{1, {}}; std::strcpy(target.path, "C:\\listener");
    Check(NativeConnect(reinterpret_cast<uintptr_t>(raw), &target, sizeof(target)) == 0,
          "last-close regression starts with an older idle external generation");
    send_limit = 4;
    Check(Begin(source, "C:\\listener") == -EINPROGRESS && listener->owner->pending.size() == 2,
          "both same-path accepted candidates stay private while runtime prefix is partial");
    const auto id = source->view->Id();
    const unsigned abort_before = aborts;
    source->CloseApp();
    ReapSocketLifetimes();
    Check(!g_bound_connects.count(id) && !g_socket_observers.count(id) && !g_socket_listeners.count(id),
          "production graph collector counts bound pending capabilities as internal and retires source death");
    Check(aborts == abort_before + 1 && source->view->Data()->phase == static_cast<uint64_t>(socket_shared::Phase::kRetired),
          "last external source close performs real abort before releasing its protocol ownership");
    Check(listener->owner->pending.size() == 1 && listener->view->Data()->pending_accepts == 1,
          "periodic progress classifies listener candidates after retirement erased the final attempt");
    Check(NativeSend(reinterpret_cast<uintptr_t>(raw), "E", 1, 0) == 1,
          "unrelated same-path external generation remains a functioning connection");
    RightsDeliverySession deliveries;
    SocketHandles accepted;
    std::string peer;
    char tag = 0;
    Check(Accept(listener, &deliveries, &accepted, &peer) == 0 && peer == "C:\\same" &&
          NativeReceive(reinterpret_cast<uintptr_t>(accepted.native), &tag, 1, 0) == 1 && tag == 'E',
          "retirement neither closes an external prefix candidate nor leaks the aborted runtime nonce");
    Check(CloseNativeSocket(raw), "raw external generation cleanup succeeds");
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    source->native->send_error = 10035;
    Check(Begin(source, "C:\\listener") == -EINPROGRESS, "classifier error scenario retains a pending native connection");
    const auto accepted = listener->owner->pending.front();
    const auto native = GetNative(reinterpret_cast<uintptr_t>(accepted->handles.native));
    native->receive_error = 10014;
    RightsDeliverySession deliveries;
    SocketHandles staging;
    std::string peer;
    Check(Accept(listener, &deliveries, &staging, &peer) == -EFAULT && !staging.native,
          "unexpected native classifier error is surfaced instead of becoming an endless hidden wait");
    Check(listener->view->Data()->pending_accepts == 1 && accepted->byte_pending && accepted->byte_error == -EFAULT,
          "classification error has public readiness while the private accepted owner stays retained");
    native->receive_error = 0;
    source->native->send_error = 0;
    ReapSocketLifetimes();
    Check(g_bound_connects.empty() && Accept(listener, &deliveries, &staging, &peer) == 0 && peer == "client",
          "a transient native classification failure preserves the endpoint for real recovery");
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    source->native->mode_results = {0, 0, 10022};
    Check(Begin(source, "C:\\listener") == -EINVAL &&
          !(source->view->Data()->io_flags & socket_shared::kByteOnlyConnected),
          "failed source-mode handoff cannot publish a successful byte-only connection");
    Check(source->view->Data()->peer_name_size == 0 &&
          source->view->Data()->phase == static_cast<uint64_t>(socket_shared::Phase::kFailed),
          "failed handoff exposes neither canonical peer success nor native fallback");
    ReapSocketLifetimes();
    Check(g_bound_connects.empty() && listener->owner->pending.empty(),
          "failed handoff aborts actual endpoint and retires its consumed private nonce");
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    accepted_modes = {0, 10022};
    Check(Begin(source, "C:\\listener") == -EINVAL,
          "accepted-mode handoff failure propagates through the real producer");
    Check(!(source->view->Data()->io_flags & socket_shared::kByteOnlyConnected),
          "accepted-mode failure does not publish source connected state early");
    ReapSocketLifetimes();
    Check(g_bound_connects.empty() && listener->owner->pending.empty(),
          "failed accepted mode never releases a prefix-bearing endpoint to the application");
  }
  Reset();
  {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    send_limit = 4;
    Check(Begin(source, "C:\\listener") == -EINPROGRESS, "listener death starts during a partial private handshake");
    const auto listener_id = listener->view->Id();
    listener->CloseApp();
    ReapSocketLifetimes();
    Check(g_bound_connects.empty() && !g_socket_listeners.count(listener_id) && !g_socket_observers.count(listener_id),
          "production collector retires a listener and its pending accepted ownership after last close");
    Check(source->view->Data()->connect_error == ECONNREFUSED &&
          source->view->Data()->phase == static_cast<uint64_t>(socket_shared::Phase::kFailed),
          "listener retirement reports a definitive failure to the live pending source");
    Check(!listener->owner->native && listener->owner->pending.empty() && !source->owner->native,
          "listener death leaves no native listener, private accepted socket or source protocol owner");
  }
  Reset();
  for (bool nonblocking : {false, true}) {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    if (nonblocking) source->view->ChangeFlags(0, socket_shared::kNonblocking);
    const unsigned calls = shutdowns;
    Check(Shutdown(source, 1) == -ENOTCONN && shutdowns == calls,
          "unconnected bound ownership cannot authorize a control operation");
    Check(Begin(source, "C:\\listener") == 0 && g_bound_connects.empty(),
          "completed association releases its asynchronous operation pin");
    uint32_t capabilities = 0;
    Check(socket_shared::CapabilityHandleCount(source->app.section, &capabilities) == ERROR_SUCCESS &&
          capabilities == 2 && source->owner->native &&
          reinterpret_cast<uintptr_t>(source->owner->native) == source->native->provider_owner,
          "only the application and observer capabilities remain while actual native context is retained");
    RightsDeliverySession deliveries;
    SocketHandles accepted;
    std::string peer;
    Check(Accept(listener, &deliveries, &accepted, &peer) == 0, "control test accepts the proven native connection");
    auto foreign = EndpointAt("C:\\foreign", "foreign");
    Check(Shutdown(source, 1, foreign->app.native) == -EPERM && shutdowns == calls,
          "a foreign native handle cannot borrow the bound source capability");
    Check(Shutdown(source, -1) == -EINVAL && Shutdown(source, 3) == -EINVAL && shutdowns == calls,
          "invalid shutdown modes fail before the native boundary");
    for (int error : {10035, 10054, 10057}) {
      source->native->shutdown_error = error;
      const unsigned before = shutdowns;
      Check(Shutdown(source, 1) == SocketError(error) && shutdowns == before + 1 &&
            !GetNative(reinterpret_cast<uintptr_t>(accepted.native))->eof,
            "the actual owner error propagates without successful half-close or internal retry");
    }
    source->native->shutdown_error = 0;
    const auto native_mode_calls = std::count(events.begin(), events.end(), "mode");
    Check(Shutdown(source, 1) == 0 && last_shutdown == reinterpret_cast<uintptr_t>(source->owner->native) &&
          source->native->nonblocking == nonblocking &&
          std::count(events.begin(), events.end(), "mode") == native_mode_calls,
          "shutdown targets the original provider owner without changing logical or native mode");
    char byte = 0;
    Check(NativeReceive(reinterpret_cast<uintptr_t>(accepted.native), &byte, 1, 0) == 0 &&
          NativeSend(reinterpret_cast<uintptr_t>(accepted.native), "R", 1, 0) == 1 &&
          NativeReceive(reinterpret_cast<uintptr_t>(source->app.native), &byte, 1, 0) == 1 && byte == 'R',
          "real modeled EOF reaches the peer while the original alias retains reverse byte I/O");
    Check(source->view->Data()->phase == static_cast<uint64_t>(socket_shared::Phase::kUnmanaged) &&
          (source->view->Data()->io_flags & socket_shared::kByteOnlyConnected) &&
          !(source->view->Flags() & socket_shared::kNamedStream),
          "control preserves the byte-only connected state without inventing descriptor framing");
  }
  Reset();
  for (bool fail_close : {false, true}) {
    auto listener = EndpointAt("C:\\listener", "listener", true);
    auto source = EndpointAt("C:\\client", "client");
    Check(Begin(source, "C:\\listener") == 0, "owner retirement starts after completed association");
    RightsDeliverySession deliveries;
    SocketHandles accepted, alias;
    std::string peer;
    Check(Accept(listener, &deliveries, &accepted, &peer) == 0 &&
          ExportSocket(GetCurrentProcess(), source->app, &alias),
          "retirement holds a second real native/capability/gate alias");
    const auto endpoint = source->view->Id();
    const HANDLE owner = source->owner->native, file = source->owner->file;
    source->owner.reset();
    source->CloseApp();
    ReapSocketLifetimes();
    const auto receiver = GetNative(reinterpret_cast<uintptr_t>(accepted.native));
    Check(Get(owner) && Get(file) && g_socket_listeners.count(endpoint) && !receiver->eof,
          "closing one application alias cannot retire the bound native owner or captured file identity");
    CloseSocketHandles(alias); alias = {};
    if (fail_close) source->native->close_error = 10035;
    ReapSocketLifetimes();
    Check(!g_socket_listeners.count(endpoint) && !g_socket_observers.count(endpoint) && !Get(file),
          "final external capability loss removes the registered owner and captured file identity");
    if (fail_close) {
      const auto retained = std::find_if(g_socket_quarantine.begin(), g_socket_quarantine.end(),
          [&](const SocketHandles& value) { return value.native == owner && value.section && value.gate; });
      Check(retained != g_socket_quarantine.end() && Get(owner) && !receiver->eof &&
            Get(retained->section) && Get(retained->gate),
            "failed final owner close retains its exact native and auxiliary ownership tuple");
      source->native->close_error = 0;
      ReapSocketLifetimes();
    }
    Check(!Get(owner) && receiver->eof && g_socket_quarantine.empty() &&
          source->view->Data()->phase == static_cast<uint64_t>(socket_shared::Phase::kRetired),
          "automatic final retirement closes the real native owner and exposes peer EOF");
  }
  Reset();
  std::printf("bound-connect boundary: %u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
