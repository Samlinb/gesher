// SCM_RIGHTS and managed Unix socket I/O through binderd (ADR 0088).
//
// Managed listeners, connections and pairs share a canonical section and
// lifetime capability. Every native send/receive attempt and its rights/byte
// position commit runs in the broker. The caller retains exact endpoint and
// descriptor owners across readiness waits; an ambiguous lost reply is never
// replayed. Stream bytes remain unframed. Datagram/sequential-packet framing
// and committed record tails belong to the broker.
//
// Receive replies contain staged handles. Validate the complete frame before
// duplicating section, gate, then native; acknowledge staging only after local
// ownership exists. User copies, descriptor publication and typed closes run
// outside the transport mutex, since their cleanup can contact the broker.
//
// Legacy token/position helpers remain for the ordinary no-broker transport
// and focused compatibility diagnostics. Rights v11 rejects standalone
// deposit: supported public managed I/O uses the transactional operations.
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <bcrypt.h>
#include <gesher/file_description.h>

#include <mutex>
#include <string>
#include <vector>

#include "binder_internal.h"
#include "binder_transport.h"
#include <gesher/binder_endpoint.h>

#include "binder_wire.h"
#include "event_internal.h"
#include "internal.h"
#include "native_fence_internal.h"
#include "socket_internal.h"
#include "record_lock_descriptors.h"
// The fork set (gesher/fork.h); absent where a host test compiles this file alone.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif

namespace gesher {
namespace {

namespace wire = binder_wire;

bool ReadExact(HANDLE pipe, void* buf, size_t n) {
  uint8_t* p = static_cast<uint8_t*>(buf);
  while (n > 0) {
    DWORD got = 0;
    if (!ReadFile(pipe, p, static_cast<DWORD>(n), &got, nullptr) || got == 0) return false;
    p += got;
    n -= got;
  }
  return true;
}

bool WriteExact(HANDLE pipe, const void* buf, size_t n) {
  const uint8_t* p = static_cast<const uint8_t*>(buf);
  while (n > 0) {
    DWORD put = 0;
    if (!WriteFile(pipe, p, static_cast<DWORD>(n), &put, nullptr) || put == 0) return false;
    p += put;
    n -= put;
  }
  return true;
}

struct Request {
  std::vector<uint8_t> bytes = std::vector<uint8_t>(4);
  template <typename T>
  void Put(const T& v) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&v);
    bytes.insert(bytes.end(), b, b + sizeof(T));
  }
};

struct Reply {
  std::vector<uint8_t> bytes;
  size_t at = 0;
  template <typename T>
  bool Get(T* out) {
    if (bytes.size() - at < sizeof(T)) return false;
    memcpy(out, bytes.data() + at, sizeof(T));
    at += sizeof(T);
    return true;
  }
};

std::string Device() {
  const char* device = getenv("GESHER_BINDER");
  return device != nullptr ? device : "";
}

// One connection per process, one request at a time.
std::mutex g_mutex;
HANDLE g_pipe = INVALID_HANDLE_VALUE;
// The prefix of hidden names (the broker's hello); g_mutex held.
std::string g_hidden_prefix;

HANDLE Connect() {
  const std::string device = Device();
  if (device.empty() && !ProtectedBinderEndpoint()) return INVALID_HANDLE_VALUE;
  const std::wstring name = std::wstring(wire::kPipePrefix) + Widen(device.c_str());
  HANDLE pipe = INVALID_HANDLE_VALUE;
  if (const auto* endpoint = ProtectedBinderEndpoint()) pipe = OpenProtectedBinder(*endpoint);
  // The unprotected broker binds, listens and connects managed AF_UNIX
  // endpoints while impersonating this caller, so filesystem names are
  // created and checked as the caller. An identification-level token makes
  // those native Winsock calls fail (WSAENOTSOCK).
  else for (int attempt = 0; attempt < 50 && pipe == INVALID_HANDLE_VALUE; ++attempt) {
    pipe = CreateFileW(name.c_str(), wire::kPipeClientAccess, 0, nullptr, OPEN_EXISTING,
                       SECURITY_SQOS_PRESENT | SECURITY_IMPERSONATION, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
      if (GetLastError() != ERROR_PIPE_BUSY) return INVALID_HANDLE_VALUE;
      WaitNamedPipeW(name.c_str(), 100);
    }
  }
  if (pipe == INVALID_HANDLE_VALUE) return pipe;
  if (!ProtectedBinderEndpoint() && !binder_endpoint::Current().VerifyPipe(pipe)) {
    CloseHandle(pipe);
    return INVALID_HANDLE_VALUE;
  }
  Request hello;
  hello.Put<uint32_t>(wire::kHelloRights);
  hello.Put<uint32_t>(wire::kMagic);
  hello.Put<uint32_t>(wire::kRightsVersion);
  const uint32_t len = static_cast<uint32_t>(hello.bytes.size() - 4);
  memcpy(hello.bytes.data(), &len, 4);
  uint32_t reply_len = 0, prefix_len = 0;
  int32_t status = -1;
  if (!WriteExact(pipe, hello.bytes.data(), hello.bytes.size()) ||
      !ReadExact(pipe, &reply_len, 4) || reply_len < 8 || reply_len > 8 + 4096 ||
      !ReadExact(pipe, &status, 4) || !ReadExact(pipe, &prefix_len, 4) ||
      prefix_len != reply_len - 8 || status != 0) {
    CloseHandle(pipe);
    return INVALID_HANDLE_VALUE;
  }
  std::string prefix(prefix_len, '\0');
  if (prefix_len != 0 && !ReadExact(pipe, prefix.data(), prefix_len)) {
    CloseHandle(pipe);
    return INVALID_HANDLE_VALUE;
  }
  g_hidden_prefix = prefix;
  return pipe;
}

// One request and its reply; false (errno set) if the broker cannot be reached.
// g_mutex held.
// Adopts a protected ApplicationSharedMemory handle (consumed) as a read-only
// file description, or returns -1.
int AdoptApplicationSharedMemory(HANDLE file, bool close_on_exec);

bool Call(Request& request, Reply* reply) {
  const uint32_t len = static_cast<uint32_t>(request.bytes.size() - 4);
  memcpy(request.bytes.data(), &len, 4);
  if (g_pipe == INVALID_HANDLE_VALUE) g_pipe = Connect();
  if (g_pipe == INVALID_HANDLE_VALUE) return errno = EOPNOTSUPP, false;
  uint32_t reply_len = 0;
  if (WriteExact(g_pipe, request.bytes.data(), request.bytes.size()) &&
      ReadExact(g_pipe, &reply_len, 4) && reply_len <= (16u << 20)) {
    reply->bytes.resize(reply_len);
    reply->at = 0;
    if (ReadExact(g_pipe, reply->bytes.data(), reply_len)) return true;
  }
  // A request may already have changed broker state when its reply is lost.
  // Never replay a deposit, connect or accept. Pipe retirement reclaims its
  // unacknowledged staging; the next independent call can open a new pipe.
  CloseHandle(g_pipe);
  g_pipe = INVALID_HANDLE_VALUE;
  return errno = EIO, false;
}

// Sockets a discarding receive took (handle, metadata): closed after the
// broker connection's lock is released, as their own close may call the
// broker again (an AF_UNIX end that was in flight releases what waits for it).
struct DeliveredHandle {
  uint64_t native = 0, metadata = 0, section = 0;
  uint32_t kind = 0;
  uint64_t gate = 0;  // a pipe description's exact synchronization capability
};
using DiscardedSockets = std::vector<DeliveredHandle>;

// A discarded end's close may release ends that waited for it, whose closes
// may release more: the thread's outermost call closes them all from a work
// list, so a chain of ends nested in flight never deepens the stack.
thread_local DiscardedSockets* t_discard_work = nullptr;

void CloseDiscardedSockets(const DiscardedSockets& sockets) {
  if (sockets.empty()) return;
  if (t_discard_work != nullptr) {
    t_discard_work->insert(t_discard_work->end(), sockets.begin(), sockets.end());
    return;
  }
  const int saved = errno;
  DiscardedSockets work(sockets);
  t_discard_work = &work;
  while (!work.empty()) {
    const auto socket = work.back();
    work.pop_back();
    DiscardTransferredSocket(static_cast<uintptr_t>(socket.native), socket.metadata,
                             static_cast<uintptr_t>(socket.section));
  }
  t_discard_work = nullptr;
  errno = saved;
}

// g_mutex held. A malformed/lost delivery closes its pipe, which releases
// only the broker-owned staging. Never close a handle value from an untrusted
// or incomplete reply as though this process had adopted it.
bool BadReply() {
  if (g_pipe != INVALID_HANDLE_VALUE) CloseHandle(g_pipe);
  g_pipe = INVALID_HANDLE_VALUE;
  return errno = EIO, false;
}

bool FinishDelivery(uint32_t operation, uint64_t delivery) {
  if (delivery == 0) return true;
  Request request;
  request.Put<uint32_t>(operation);
  request.Put<uint64_t>(delivery);
  Reply reply;
  int32_t status = -EIO;
  if (!Call(request, &reply)) return false;
  if (!reply.Get(&status) || reply.at != reply.bytes.size() || status > 0 || status < -4095) return BadReply();
  if (status != 0) {
    if (g_pipe != INVALID_HANDLE_VALUE) CloseHandle(g_pipe);
    g_pipe = INVALID_HANDLE_VALUE;
    return errno = -status, false;
  }
  return true;
}

bool ValidDelivery(const DeliveredHandle& entry) {
  if (entry.native > UINTPTR_MAX || entry.section > UINTPTR_MAX || entry.gate > INTPTR_MAX) return false;
  if (entry.native == 0) return entry.section == 0 && entry.metadata == 0 && entry.gate == 0;
  if (entry.native == UINTPTR_MAX || entry.section == UINTPTR_MAX) return false;
  if (entry.kind == wire::kSocketFileDescription) {
    return entry.gate == 0 && (entry.section != 0
        ? entry.metadata != 0 && entry.metadata < UINTPTR_MAX
        : (entry.metadata & kTransferredSocket) != 0);
  }
  if (entry.kind == wire::kNativeFenceFileDescription)
    return entry.section == 0 && entry.gate == 0 && entry.metadata == kTransferredCompletedFence;
  if (entry.kind == wire::kApplicationSharedMemoryDescription)
    return ProtectedBinderEndpoint() && entry.section == 0 && entry.gate == 0 && entry.metadata == 0;
  return entry.kind <= static_cast<uint32_t>(DescriptorKind::kRandom) &&
         entry.section != 0 && entry.metadata == 0;
}

// Make a separate local owner, capability first and native last. Staging is
// still broker-owned throughout; a failed partial duplication has no socket
// to close and cannot retire the broker's endpoint.
bool DuplicateDelivered(const DeliveredHandle& staging, DeliveredHandle* owned) {
  *owned = {};
  SocketCapabilityOwner capability;
  HANDLE native = nullptr, gate = nullptr;
  const bool socket = staging.kind == wire::kSocketFileDescription;
  auto duplicate = [](uint64_t value, HANDLE* out) {
    return DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value)),
                           GetCurrentProcess(), out, 0, FALSE, DUPLICATE_SAME_ACCESS) != 0;
  };
  if ((staging.section == 0 || duplicate(staging.section, &capability.section)) &&
      (!socket || staging.section == 0 || duplicate(staging.metadata, &capability.gate)) &&
      (staging.gate == 0 || duplicate(staging.gate, &gate))) {
    if (!duplicate(staging.native, &native)) {
      if (gate) CloseHandle(gate);
      return false;
    }
    owned->native = reinterpret_cast<uintptr_t>(native);
    owned->gate = reinterpret_cast<uintptr_t>(gate);
    owned->section = reinterpret_cast<uintptr_t>(capability.section);
    owned->metadata = socket && capability.section ? reinterpret_cast<uintptr_t>(capability.gate) : staging.metadata;
    owned->kind = staging.kind;
    capability.Release();
    return true;
  }
  return false;
}

// Under the transport mutex, validate the entire frame, then duplicate the
// staging handles. Adoption/typed close runs later, outside that mutex: both
// may themselves contact the broker when a socket is finally released.
bool ReadDelivered(Reply& reply, std::vector<DeliveredHandle>* delivered, bool adopt) {
  int32_t status;
  uint64_t delivery;
  uint32_t count;
  if (!reply.Get(&status) || !reply.Get(&delivery) || !reply.Get(&count) || status > 0 || status < -4095)
    return BadReply();
  constexpr size_t entry_size = 4 * sizeof(uint64_t) + sizeof(uint32_t);
  if (count > wire::kRightsMaxInFlight || reply.bytes.size() - reply.at != count * entry_size ||
      (count != 0 && delivery == 0) || (status != 0 && (delivery != 0 || count != 0)))
    return BadReply();
  if (status != 0) return errno = -status, false;
  std::vector<DeliveredHandle> staging(count);
  for (auto& entry : staging) {
    if (!reply.Get(&entry.native) || !reply.Get(&entry.metadata) ||
        !reply.Get(&entry.section) || !reply.Get(&entry.kind) || !reply.Get(&entry.gate) ||
        !ValidDelivery(entry))
      return BadReply();
  }
  delivered->resize(count);
  for (size_t i = 0; i != staging.size(); ++i) {
    // A discarded socket still gets a local owner so its typed close can
    // drain datagram records and cascading rights after the transport unlock.
    if (staging[i].native && (adopt || staging[i].kind == wire::kSocketFileDescription))
      DuplicateDelivered(staging[i], &(*delivered)[i]);
  }
  return FinishDelivery(wire::kRightsFinish, delivery);
}

void ConsumeDelivered(std::vector<DeliveredHandle>& delivered, std::vector<int>* fds,
                       bool close_on_exec) {
  DiscardedSockets discarded;
  for (auto& entry : delivered) {
    if (!fds || entry.native == 0) {
      if (entry.native && entry.kind == wire::kSocketFileDescription) {
        discarded.push_back(entry);
      } else {
        if (entry.native) CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.native)));
        if (entry.section) CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.section)));
        if (entry.gate) CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.gate)));
      }
      if (fds) fds->push_back(-1);
    } else if (entry.kind == wire::kSocketFileDescription) {
      fds->push_back(AdoptSocket(static_cast<uintptr_t>(entry.native), entry.metadata,
                                 static_cast<uintptr_t>(entry.section)));
    } else if (entry.kind == wire::kNativeFenceFileDescription) {
      fds->push_back(AdoptNativeFence(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.native)),
                                     entry.metadata));
    } else if (entry.kind == wire::kApplicationSharedMemoryDescription) {
      // Only the kernel read-only file handle is admitted; it carries no OFD.
      fds->push_back(AdoptApplicationSharedMemory(
          reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.native)), close_on_exec));
    } else {
      // Adoption consumes every handle, including on a failed/retired group.
      fds->push_back(AdoptFileDescription(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.native)),
                      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.section)),
                      static_cast<DescriptorKind>(entry.kind), close_on_exec,
                      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.gate))));
    }
    entry = {};
  }
  CloseDiscardedSockets(discarded);
}

// A view of one of the broker's sections (binder_wire.h), or null.
void* MapBrokerSection(const wchar_t* prefix, DWORD access, size_t size) {
  if (ProtectedBinderEndpoint()) return nullptr;
  const std::string device = Device();
  if (device.empty()) return nullptr;
  const std::wstring name = std::wstring(prefix) + Widen(device.c_str());
  HANDLE section = OpenFileMappingW(access, FALSE, name.c_str());
  if (section == nullptr) return nullptr;
  void* view = MapViewOfFile(section, access, 0, 0, size);
  CloseHandle(section);  // the view keeps the section
  return view;
}

volatile LONG64* Doorbell() {
  static volatile LONG64* doorbell = static_cast<volatile LONG64*>(MapBrokerSection(
      wire::kRightsDoorbellPrefix, FILE_MAP_READ, wire::kRightsSlots * sizeof(LONG64)));
  return doorbell;
}

volatile wire::StreamPositions* Positions() {
  static volatile wire::StreamPositions* positions =
      static_cast<volatile wire::StreamPositions*>(MapBrokerSection(
          wire::kStreamPositionsPrefix, FILE_MAP_READ | FILE_MAP_WRITE,
          wire::kRightsSlots * sizeof(wire::StreamPositions)));
  return positions;
}

volatile LONG64* PositionOf(uint32_t slot, bool sent) {
  volatile wire::StreamPositions* positions = Positions();
  if (positions == nullptr || slot >= wire::kRightsSlots) return nullptr;
  return reinterpret_cast<volatile LONG64*>(sent ? &positions[slot].sent
                                                 : &positions[slot].received);
}

volatile LONG64* RetiredOf(uint32_t slot) {
  volatile wire::StreamPositions* positions = Positions();
  return positions != nullptr && slot < wire::kRightsSlots
             ? reinterpret_cast<volatile LONG64*>(&positions[slot].retired)
             : nullptr;
}

int AdoptApplicationSharedMemory(HANDLE file, bool close_on_exec) {
  auto snapshot = CaptureFileHandle(file);
  const int flags = snapshot ? FileDescriptionIoFlags(snapshot) : -1;
  const int fd = flags >= 0 && (flags & (O_ACCMODE | O_PATH)) == O_RDONLY
      ? AttachFileDescription(snapshot, close_on_exec) : -1;
  CloseHandle(file);
  return fd;
}

// A take or retire of a stream queue: its groups below `limit`, into `fds`
// or discarded.
bool TakeQueue(uint32_t op, uint64_t queue, uint64_t limit, uintptr_t socket, std::vector<int>* fds,
               bool close_on_exec) {
  Request request;
  request.Put<uint32_t>(op);
  request.Put<uint64_t>(queue);
  if (op == wire::kRightsTake) request.Put<uint64_t>(limit);
  request.Put<uint64_t>(socket);
  std::vector<DeliveredHandle> delivered;
  bool ok;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    Reply reply;
    ok = Call(request, &reply) && ReadDelivered(reply, &delivered, fds != nullptr);
  }
  const int saved = errno;
  ConsumeDelivered(delivered, ok ? fds : nullptr, close_on_exec);
  errno = saved;
  return ok;
}

bool AppendRightsDescriptors(Request& request, const std::vector<int>& fds,
                              std::vector<std::shared_ptr<void>>* pins) {
  pins->reserve(fds.size());
  for (int fd : fds) {
    {
      // A relay-backed stream (and, at the protected endpoint, anything but a
      // datagram relay socket) cannot carry its native authority to a peer.
      record_locks::DescriptorGuard guard;
      SocketFd socket_state;
      const bool datagram = LookupSocket(fd, &socket_state) && ws::HasDatagramRelay(socket_state.description);
      if ((ws::HasLoopbackRelay(socket_state.description) && !datagram) ||
          (ProtectedBinderEndpoint() && !datagram))
        return errno = EOPNOTSUPP, false;
    }
    std::shared_ptr<SocketTransferPin> socket_pin;
    const int captured = CaptureSocketTransfer(fd, &socket_pin);
    if (captured < 0) return false;
    if (captured != 0) {
      request.Put<uint64_t>(socket_pin->socket);
      request.Put<uint64_t>(socket_pin->metadata);
      request.Put<uint64_t>(socket_pin->shared);
      request.Put<uint32_t>(wire::kSocketFileDescription);
      request.Put<uint64_t>(0);
      pins->push_back(std::move(socket_pin));
      continue;
    }
    uintptr_t handle = 0;
    uint64_t metadata = 0;
    bool fence = false;
    DescriptorSnapshotPtr snapshot;
    {
      record_locks::DescriptorGuard guard;
      fence = TransferNativeFence(fd, &handle, &metadata);
      if (fence) {
        snapshot = std::make_shared<DescriptorSnapshot>();
        if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(handle),
                             GetCurrentProcess(), &snapshot->handle, 0, FALSE, DUPLICATE_SAME_ACCESS))
          return FailWithLastError(), false;
      } else {
        snapshot = CaptureDescriptor(fd);
      }
    }
    if (!snapshot) return false;
    if (!fence && snapshot->kind == DescriptorKind::kUnshareable) return errno = EINVAL, false;
    HANDLE shared = fence ? nullptr : ShareFileDescription(snapshot);
    if (!fence && !shared) return false;
    request.Put<uint64_t>(reinterpret_cast<uintptr_t>(snapshot->handle));
    request.Put<uint64_t>(fence ? metadata : 0);
    request.Put<uint64_t>(reinterpret_cast<uintptr_t>(shared));
    request.Put<uint32_t>(fence ? wire::kNativeFenceFileDescription
                              : static_cast<uint32_t>(snapshot->kind));
    request.Put<uint64_t>(fence ? 0 : reinterpret_cast<uintptr_t>(ShareFileDescriptionGate(snapshot)));
    pins->push_back(std::move(snapshot));
  }
  return true;
}

}  // namespace

bool UnixRightsAvailable() {
  return ProtectedBinderEndpoint() || (Doorbell() != nullptr && Positions() != nullptr);
}

bool ManagedUnixAvailable() {
  return !ProtectedBinderEndpoint() && Doorbell() != nullptr && Positions() != nullptr;
}

void StartStream(uint16_t port) {
  for (bool sent : {true, false}) {
    if (volatile LONG64* p = PositionOf(port, sent)) InterlockedExchange64(p, 0);
  }
  if (volatile LONG64* retired = RetiredOf(port)) InterlockedExchange64(retired, 0);
}

uint64_t StreamPosition(uint32_t slot, bool sent) {
  volatile LONG64* p = PositionOf(slot, sent);
  return p != nullptr ? static_cast<uint64_t>(*p) : 0;
}

uint64_t AdvanceStream(uint32_t slot, bool sent, uint64_t bytes) {
  volatile LONG64* p = PositionOf(slot, sent);
  if (p == nullptr) return 0;
  return static_cast<uint64_t>(InterlockedExchangeAdd64(p, static_cast<LONG64>(bytes))) + bytes;
}

// Only an unqueued datagram-relay group uses this split deposit; the broker
// rejects any queued group (op 8). Every managed native send uses the
// transactional kSocketSend path.
bool DepositRights(const std::vector<int>& fds, uint64_t queue, uint64_t position,
                   uint64_t length, uint64_t limit, uintptr_t socket, ws::RightsToken* token) {
  // Datagram groups have no shared stream-position authority. Private stream
  // groups remain unsupported until their positions are broker-owned.
  if (ProtectedBinderEndpoint() && queue) return errno = EOPNOTSUPP, false;
  if (fds.empty() || fds.size() > wire::kRightsMaxPerMessage) return errno = EINVAL, false;
  Request request;
  request.Put<uint32_t>(wire::kRightsDeposit);
  request.Put<uint64_t>(queue);
  request.Put<uint64_t>(position);
  request.Put<uint64_t>(length);
  request.Put<uint64_t>(limit);
  request.Put<uint64_t>(socket);
  request.Put<uint32_t>(static_cast<uint32_t>(fds.size()));
  std::vector<std::shared_ptr<void>> pins;
  if (!AppendRightsDescriptors(request, fds, &pins)) return false;
  std::lock_guard<std::mutex> lock(g_mutex);
  Reply reply;
  if (!Call(request, &reply)) return false;
  int32_t status;
  if (!reply.Get(&status) || !reply.Get(&token->value[0]) || !reply.Get(&token->value[1])) {
    return errno = EIO, false;
  }
  if (status != 0) return errno = -status, false;
  token->count = static_cast<uint32_t>(fds.size());
  return true;
}

static bool ReceiveDatagramRights(const ws::RightsToken& token, uint32_t op, std::vector<int>* fds,
                                  bool close_on_exec) {
  Request request;
  request.Put<uint32_t>(op);
  request.Put<uint64_t>(token.value[0]);
  request.Put<uint64_t>(token.value[1]);
  request.Put<uint64_t>(token.carrier);
  std::vector<DeliveredHandle> delivered;
  bool ok;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    Reply reply;
    ok = Call(request, &reply) && ReadDelivered(reply, &delivered, fds != nullptr);
  }
  const int saved = errno;
  ConsumeDelivered(delivered, ok ? fds : nullptr, close_on_exec);
  errno = saved;
  return ok;
}

bool ClaimRights(const ws::RightsToken& token, std::vector<int>* fds, bool close_on_exec) {
  return ReceiveDatagramRights(token, wire::kRightsClaim, fds, close_on_exec);
}

bool PeekRights(const ws::RightsToken& token, std::vector<int>* fds, bool close_on_exec) {
  return ReceiveDatagramRights(token, wire::kRightsPeek, fds, close_on_exec);
}

bool TakeRights(uint64_t queue, uint64_t limit, uintptr_t socket, std::vector<int>* fds,
                bool close_on_exec) {
  return TakeQueue(wire::kRightsTake, queue, limit, socket, fds, close_on_exec);
}

bool BoundRights(uint64_t queue, uintptr_t socket, uint64_t* position, uint64_t* end) {
  Request request;
  request.Put<uint32_t>(wire::kRightsBound);
  request.Put<uint64_t>(queue);
  request.Put<uint64_t>(socket);
  std::lock_guard<std::mutex> lock(g_mutex);
  Reply reply;
  int32_t status;
  uint32_t waiting;
  if (!Call(request, &reply)) return false;
  if (!reply.Get(&status) || !reply.Get(&waiting) || !reply.Get(position) || !reply.Get(end))
    return errno = EIO, false;
  if (status != 0) return errno = -status, false;
  if (waiting == 0) return errno = ENOENT, false;
  return true;
}

void RetireStream(uint32_t slot, uint64_t queue, uintptr_t socket) {
  const int saved = errno;
  volatile LONG64* retired = RetiredOf(slot);
  if (retired != nullptr) {
    // First the mark, which the broker reads under its queue lock: a deposit
    // it accepts after this retire would otherwise wait forever.
    InterlockedExchange64(retired, 1);
    TakeQueue(wire::kRightsRetire, queue, UINT64_MAX, socket, nullptr, false);
  }
  errno = saved;
}

void CancelRights(const ws::RightsToken& token) {
  Request request;
  request.Put<uint32_t>(wire::kRightsCancel);
  request.Put<uint64_t>(token.value[0]);
  request.Put<uint64_t>(token.value[1]);
  request.Put<uint64_t>(token.carrier);
  std::lock_guard<std::mutex> lock(g_mutex);
  Reply reply;
  Call(request, &reply);
}

bool RightsDue(uint32_t slot, uint64_t end) {
  volatile LONG64* doorbell = Doorbell();
  if (doorbell == nullptr || slot >= wire::kRightsSlots) return false;
  const uint64_t lowest = static_cast<uint64_t>(doorbell[slot]);
  return lowest != 0 && lowest - 1 < end;
}

std::string HiddenNamePrefix() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_pipe == INVALID_HANDLE_VALUE) g_pipe = Connect();
  return g_pipe != INVALID_HANDLE_VALUE ? g_hidden_prefix : std::string();
}

bool NamedStreamSlots(uintptr_t socket, uintptr_t section, uint64_t gate,
                      uint32_t* local, uint32_t* peer) {
  Request request;
  request.Put<uint32_t>(wire::kRightsNamed);
  request.Put<uint64_t>(socket);
  request.Put<uint64_t>(section);
  request.Put<uint64_t>(gate);
  std::lock_guard<std::mutex> lock(g_mutex);
  Reply reply;
  int32_t status;
  if (!Call(request, &reply)) return false;
  if (!reply.Get(&status) || !reply.Get(local) || !reply.Get(peer) || reply.at != reply.bytes.size() ||
      status > 0 || status < -4095) return BadReply();
  if (status != 0) return errno = -status, false;
  if (*local < wire::kNamedSlotBase || *local >= wire::kRightsSlots || *peer < wire::kNamedSlotBase ||
      *peer >= wire::kRightsSlots || *local == *peer) {
    return errno = EIO, false;
  }
  return true;
}

// Legacy callers cannot register a canonical endpoint without its lifetime
// capability. They get an explicit unsupported result rather than a private
// shadow registration with incomplete ownership.
bool NamedStreamSlots(uintptr_t, uint32_t*, uint32_t*) {
  return errno = EOPNOTSUPP, false;
}

namespace {
bool PutSocketPin(Request& request, const std::shared_ptr<SocketTransferPin>& pin) {
  if (!pin || pin->socket == ws::kInvalidSocket || pin->shared == 0 || pin->metadata == 0)
    return errno = EOPNOTSUPP, false;
  request.Put<uint64_t>(pin->socket);
  request.Put<uint64_t>(pin->shared);
  request.Put<uint64_t>(pin->metadata);
  return true;
}

int ReadStatus(Reply& reply) {
  int32_t status;
  if (!reply.Get(&status) || reply.at != reply.bytes.size() || status > 0 || status < -4095) {
    BadReply();
    return -1;
  }
  return status == 0 ? 0 : (errno = -status, -1);
}

// Bind/listen/shutdown serialize with the exact endpoint's other operations. Only the
// broker's private busy status proves no native attempt ran; ordinary errno or
// an ambiguous reply must never replay a control operation.
int CallSocketControl(Request& request, std::shared_ptr<SocketTransferPin>& pin) {
  struct Caller {
    Request* request;
    std::shared_ptr<SocketTransferPin>* pin;
  } caller{&request, &pin};
  auto cleanup = [](void* raw) {
    auto& owner = *static_cast<Caller*>(raw);
    // Winpthreads cancellation need not unwind C++ locals under -fno-exceptions.
    // The mutex and reply are already gone at every cancellation point.
    std::vector<uint8_t>().swap(owner.request->bytes);
    owner.pin->reset();
  };
  int result = -1, error = errno;
  pthread_cleanup_push(cleanup, &caller);
  for (;;) {
    pthread_testcancel();
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      Reply reply;
      if (!Call(request, &reply)) { error = errno; break; }
      int32_t status;
      if (!reply.Get(&status) || reply.at != reply.bytes.size() ||
          status < -4095 || status > wire::kSocketControlBusy) {
        BadReply();
        error = errno;
        break;
      }
      if (status != wire::kSocketControlBusy) {
        result = status == 0 ? 0 : -1;
        error = status == 0 ? errno : -status;
        break;
      }
    }
    // The captured triplet and request stay unchanged even if the caller's fd
    // is closed/reused while another holder owns the canonical endpoint gate.
    Sleep(10);
  }
  pthread_cleanup_pop(0);
  errno = error;
  return result;
}
}  // namespace

int ManagedSocketBind(const SocketFd& state, const ws::Address& actual, const ws::Address& public_name) {
  if (actual.family != ws::Family::kUnix || public_name.family != ws::Family::kUnix ||
      actual.data_len > sizeof(actual.data) || public_name.data_len > sizeof(public_name.data))
    return errno = EINVAL, -1;
  const size_t actual_length = strnlen(reinterpret_cast<const char*>(actual.data), actual.data_len);
  const size_t public_length = strnlen(reinterpret_cast<const char*>(public_name.data), public_name.data_len);
  if (!actual_length || actual_length >= 108 || !public_length || public_length >= 108)
    return errno = ENAMETOOLONG, -1;
  std::shared_ptr<SocketTransferPin> pin;
  if (PinSocketTransfer(state, &pin) < 0) return -1;
  Request request;
  request.Put<uint32_t>(wire::kSocketBind);
  if (!PutSocketPin(request, pin)) return -1;
  request.Put<uint32_t>(static_cast<uint32_t>(actual_length));
  request.bytes.insert(request.bytes.end(), actual.data, actual.data + actual_length);
  request.Put<uint32_t>(static_cast<uint32_t>(public_length + 1));
  request.bytes.insert(request.bytes.end(), public_name.data, public_name.data + public_length);
  request.Put<uint8_t>(0);
  return CallSocketControl(request, pin);
}

int ManagedSocketListen(const SocketFd& state, int backlog) {
  std::shared_ptr<SocketTransferPin> pin;
  if (PinSocketTransfer(state, &pin) < 0) return -1;
  Request request;
  request.Put<uint32_t>(wire::kSocketListen);
  if (!PutSocketPin(request, pin)) return -1;
  request.Put<int32_t>(backlog);
  return CallSocketControl(request, pin);
}

int ManagedSocketConnect(const SocketFd& state, const ws::Address& address, bool* managed) {
  std::shared_ptr<SocketTransferPin> pin;
  if (PinSocketTransfer(state, &pin) < 0) return -1;
  return ManagedSocketConnect(pin, address, managed);
}

int ManagedSocketConnect(const std::shared_ptr<SocketTransferPin>& pin,
                          const ws::Address& address, bool* managed) {
  *managed = false;
  if (address.family != ws::Family::kUnix || address.data_len > sizeof(address.data))
    return errno = EINVAL, -1;
  const char* path = reinterpret_cast<const char*>(address.data);
  const size_t length = strnlen(path, address.data_len);
  if (length == 0 || length >= 108) return errno = EINVAL, -1;
  Request request;
  request.Put<uint32_t>(wire::kSocketConnect);
  if (!PutSocketPin(request, pin)) return -1;
  request.Put<uint32_t>(static_cast<uint32_t>(length));
  request.bytes.insert(request.bytes.end(), address.data, address.data + length);
  std::lock_guard<std::mutex> lock(g_mutex);
  Reply reply;
  if (!Call(request, &reply)) return -1;
  int32_t status;
  uint32_t answered;
  if (!reply.Get(&status) || !reply.Get(&answered) || reply.at != reply.bytes.size() ||
      status > 0 || status < -4095 || answered > 1) {
    BadReply();
    return -1;
  }
  *managed = answered != 0;
  return status == 0 ? 0 : (errno = -status, -1);
}

int ManagedSocketAccept(const SocketFd& state, uintptr_t* socket, uint64_t* gate,
                        uintptr_t* section, ws::Address* peer) {
  *socket = ws::kInvalidSocket;
  *gate = 0;
  *section = 0;
  if (peer) *peer = {};
  std::shared_ptr<SocketTransferPin> pin;
  if (PinSocketTransfer(state, &pin) < 0) return -1;
  Request request;
  request.Put<uint32_t>(wire::kSocketAccept);
  if (!PutSocketPin(request, pin)) return -1;
  DeliveredHandle owned;
  bool ok = false;
  int error = EIO;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    Reply reply;
    if (!Call(request, &reply)) return -1;
    int32_t status;
    uint64_t delivery;
    uint32_t length;
    DeliveredHandle staging;
    staging.kind = wire::kSocketFileDescription;
    if (!reply.Get(&status) || !reply.Get(&delivery) || !reply.Get(&staging.native) ||
        !reply.Get(&staging.section) || !reply.Get(&staging.metadata) || !reply.Get(&length) ||
        status > 0 || status < -4095 || length >= 108 || reply.bytes.size() - reply.at != length ||
        (status != 0 && (delivery || staging.native || staging.section || staging.metadata || length)) ||
        (status == 0 && (!delivery || !staging.native || !staging.section || !ValidDelivery(staging))) ||
        (length && memchr(reply.bytes.data() + reply.at, 0, length))) {
      BadReply();
      return -1;
    }
    if (status != 0) return errno = -status, -1;
    const bool duplicated = DuplicateDelivered(staging, &owned);
    if (!duplicated) { FailWithLastError(); error = errno; }
    // Finish even after a local allocation/duplication failure. A dropped
    // acknowledgment is harmless: its staging handles are distinct from ours.
    const bool finished = FinishDelivery(wire::kSocketAcceptFinish, delivery);
    if (!finished) error = errno;
    ok = duplicated && finished;
    if (ok && peer) {
      peer->family = ws::Family::kUnix;
      if (length) {
        memcpy(peer->data, reply.bytes.data() + reply.at, length);
        peer->data_len = length + 1;
      }
    }
  }
  if (!ok) {
    if (owned.native) DiscardTransferredSocket(static_cast<uintptr_t>(owned.native), owned.metadata,
                                               static_cast<uintptr_t>(owned.section));
    return errno = error, -1;
  }
  *socket = static_cast<uintptr_t>(owned.native);
  *gate = owned.metadata;
  *section = static_cast<uintptr_t>(owned.section);
  return 0;
}

int RegisterSharedSocketPair(const SocketFd& first, const SocketFd& second) {
  std::shared_ptr<SocketTransferPin> first_pin, second_pin;
  if (PinSocketTransfer(first, &first_pin) < 0 || PinSocketTransfer(second, &second_pin) < 0) return -1;
  Request request;
  request.Put<uint32_t>(wire::kSocketPair);
  if (!PutSocketPin(request, first_pin) || !PutSocketPin(request, second_pin)) return -1;
  std::lock_guard<std::mutex> lock(g_mutex);
  Reply reply;
  return Call(request, &reply) ? ReadStatus(reply) : -1;
}

int ManagedSocketShutdown(const std::shared_ptr<SocketTransferPin>& pin, bool read, bool write) {
  if (!read && !write) return errno = EINVAL, -1;
  Request request;
  request.Put<uint32_t>(wire::kSocketShutdown);
  if (!PutSocketPin(request, pin)) return -1;
  request.Put<int32_t>(read && write ? 2 : write ? 1 : 0);
  auto captured = pin;
  return CallSocketControl(request, captured);
}

void RefreshSocketLifetimes() {
  const int saved = errno;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    // An inherited endpoint may close in a child which has never contacted
    // its broker. Open that child's pipe too: explicit close must promptly
    // retire queues rather than depending on the periodic process-death sweep.
    Request request;
    request.Put<uint32_t>(wire::kSocketRefresh);
    Reply reply;
    if (Call(request, &reply)) ReadStatus(reply);
  }
  errno = saved;
}

constexpr size_t kSocketIoChunk = 4u << 20;
constexpr uint32_t kSocketIoBoundary = 1u << 16;

struct PreparedSocketSend {
  Request request;
  std::vector<std::shared_ptr<void>> descriptor_pins;
  std::shared_ptr<SocketTransferPin> endpoint;
  size_t payload = 0;
};
struct PreparedSocketReceive {
  std::shared_ptr<SocketTransferPin> endpoint;
};

int PrepareSocketSend(const SocketFd& state, const ws::Buffer* buffers, size_t count,
                       int flags, const std::vector<int>& rights, uint64_t limit,
                       std::shared_ptr<PreparedSocketSend>* prepared) {
  prepared->reset();
  if (rights.size() > wire::kRightsMaxPerMessage) return errno = EINVAL, -1;
  size_t total = 0;
  for (size_t i = 0; i != count; ++i) {
    if (buffers[i].len > static_cast<size_t>(PTRDIFF_MAX) - total) return errno = EINVAL, -1;
    total += buffers[i].len;
  }
  const bool record = state.description->unix_datagram_pair.load() ||
                      state.description->unix_seqpacket_pair.load();
  if (record && total > kSocketIoChunk) return errno = EMSGSIZE, -1;
  auto owned = std::make_shared<PreparedSocketSend>();
  if (PinSocketTransfer(state, &owned->endpoint) < 0) return -1;
  owned->request.Put<uint32_t>(wire::kSocketSend);
  if (!PutSocketPin(owned->request, owned->endpoint)) return -1;
  owned->request.Put<uint64_t>(limit);
  owned->request.Put<uint32_t>(static_cast<uint32_t>(flags));
  const auto credentials = ws::LocalCredentials();
  owned->request.Put<uint32_t>(credentials.uid);
  owned->request.Put<uint32_t>(credentials.gid);
  owned->request.Put<uint32_t>(static_cast<uint32_t>(rights.size()));
  if (!AppendRightsDescriptors(owned->request, rights, &owned->descriptor_pins)) return -1;
  owned->payload = total < kSocketIoChunk ? total : kSocketIoChunk;
  owned->request.Put<uint32_t>(static_cast<uint32_t>(owned->payload));
  const size_t begin = owned->request.bytes.size();
  owned->request.bytes.resize(begin + owned->payload);
  size_t copied = 0;
  for (size_t i = 0; i != count && copied < owned->payload; ++i) {
    const size_t take = buffers[i].len < owned->payload - copied
        ? buffers[i].len : owned->payload - copied;
    if (!ws::CopyFromUser(owned->request.bytes.data() + begin + copied, buffers[i].data, take))
      return errno = EFAULT, -1;
    copied += take;
  }
  *prepared = std::move(owned);
  return 0;
}

ptrdiff_t SendPreparedSocket(const std::shared_ptr<PreparedSocketSend>& prepared) {
  if (!prepared) return errno = EINVAL, -1;
  std::lock_guard<std::mutex> lock(g_mutex);
  Reply reply;
  if (!Call(prepared->request, &reply)) return -1;
  int32_t status;
  int64_t result;
  if (!reply.Get(&status) || !reply.Get(&result) || reply.at != reply.bytes.size() ||
      status > 0 || status < -4095 || (status != 0 && result != -1) ||
      (status == 0 && (result < 0 || static_cast<uint64_t>(result) > prepared->payload))) {
    BadReply();
    return -1;
  }
  return status == 0 ? static_cast<ptrdiff_t>(result) : (errno = -status, -1);
}

int PrepareSocketReceive(const SocketFd& state, std::shared_ptr<PreparedSocketReceive>* prepared) {
  prepared->reset();
  auto owned = std::make_shared<PreparedSocketReceive>();
  if (PinSocketTransfer(state, &owned->endpoint) < 0) return -1;
  if (owned->endpoint->shared == 0) return errno = EOPNOTSUPP, -1;
  *prepared = std::move(owned);
  return 0;
}

ptrdiff_t ReceivePreparedSocket(const std::shared_ptr<PreparedSocketReceive>& prepared,
                                ws::Buffer* buffers, size_t count, int flags, int* result_flags,
                                ws::UnixCredentials* credentials, std::vector<int>* rights,
                                bool* boundary) {
  if (result_flags) *result_flags = 0;
  if (credentials) *credentials = {};
  if (boundary) *boundary = false;
  if (!prepared) return errno = EINVAL, -1;
  size_t capacity = 0;
  for (size_t i = 0; i != count; ++i) {
    if (buffers[i].len > static_cast<size_t>(PTRDIFF_MAX) - capacity) return errno = EINVAL, -1;
    capacity += buffers[i].len;
  }
  capacity = capacity < kSocketIoChunk ? capacity : kSocketIoChunk;
  Request request;
  request.Put<uint32_t>(wire::kSocketRecv);
  if (!PutSocketPin(request, prepared->endpoint)) return -1;
  request.Put<uint32_t>(static_cast<uint32_t>(flags));
  request.Put<uint32_t>(static_cast<uint32_t>(capacity));
  Reply reply;
  std::vector<DeliveredHandle> delivered;
  ws::UnixCredentials received_credentials;
  int64_t result = -1;
  uint32_t output_flags = 0, payload = 0;
  size_t payload_at = 0;
  bool ok = false;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!Call(request, &reply)) return -1;
    int32_t status;
    uint64_t delivery;
    uint32_t entries;
    if (!reply.Get(&status) || !reply.Get(&result) || !reply.Get(&output_flags) ||
        !reply.Get(&received_credentials.pid) || !reply.Get(&received_credentials.uid) ||
        !reply.Get(&received_credentials.gid) || !reply.Get(&delivery) || !reply.Get(&entries)) {
      BadReply();
      return -1;
    }
    constexpr size_t entry_size = 4 * sizeof(uint64_t) + sizeof(uint32_t);
    constexpr uint32_t allowed_flags = ws::kMsgTrunc | ws::kMsgControlTrunc | kSocketIoBoundary;
    if (status > 0 || status < -4095 || entries > wire::kRightsMaxInFlight ||
        reply.bytes.size() - reply.at < static_cast<size_t>(entries) * entry_size + sizeof(uint32_t)) {
      BadReply();
      return -1;
    }
    const size_t entries_at = reply.at;
    reply.at += static_cast<size_t>(entries) * entry_size;
    if (!reply.Get(&payload) || payload != reply.bytes.size() - reply.at || payload > capacity ||
        (output_flags & ~allowed_flags) != 0 ||
        (status != 0 && (result != -1 || output_flags || received_credentials.pid ||
                         received_credentials.uid || received_credentials.gid || delivery || entries || payload)) ||
        (status == 0 && (result < 0 || static_cast<uint64_t>(result) > kSocketIoChunk ||
                        static_cast<uint64_t>(result) < payload ||
                        ((flags & ws::kMsgTrunc) == 0 && static_cast<uint64_t>(result) != payload)))) {
      BadReply();
      return -1;
    }
    if (status != 0) return errno = -status, -1;
    payload_at = reply.at;
    // Reuse the staged-delivery validator only after the complete I/O reply
    // is known to be well formed. It duplicates our owners before ACK; the
    // following user copies and adoption run outside the transport mutex.
    Reply descriptors;
    descriptors.bytes.resize(sizeof(status) + sizeof(delivery) + sizeof(entries));
    memcpy(descriptors.bytes.data(), &status, sizeof(status));
    memcpy(descriptors.bytes.data() + sizeof(status), &delivery, sizeof(delivery));
    memcpy(descriptors.bytes.data() + sizeof(status) + sizeof(delivery), &entries, sizeof(entries));
    descriptors.bytes.insert(descriptors.bytes.end(), reply.bytes.begin() + entries_at,
                              reply.bytes.begin() + entries_at + static_cast<size_t>(entries) * entry_size);
    ok = ReadDelivered(descriptors, &delivered, rights != nullptr);
  }
  int error = errno;
  size_t copied = 0;
  for (size_t i = 0; ok && i != count && copied < payload; ++i) {
    const size_t take = buffers[i].len < payload - copied ? buffers[i].len : payload - copied;
    if (!ws::CopyToUser(buffers[i].data, reply.bytes.data() + payload_at + copied, take)) {
      ok = false;
      error = EFAULT;
      break;
    }
    copied += take;
  }
  ConsumeDelivered(delivered, ok ? rights : nullptr, (flags & ws::kMsgCmsgCloexec) != 0);
  errno = error;
  if (!ok) return -1;
  if (result_flags) *result_flags = static_cast<int>(output_flags & ~kSocketIoBoundary);
  if (credentials) *credentials = received_credentials;
  if (boundary) *boundary = (output_flags & kSocketIoBoundary) != 0;
  return static_cast<ptrdiff_t>(result);
}

bool IsHiddenUnixName(const ws::Address& address) {
  if (address.family != ws::Family::kUnix || address.data_len == 0) return false;
  const char* path = reinterpret_cast<const char*>(address.data);
  const size_t length = strnlen(path, address.data_len);
  if (length <= wire::kHiddenNameDigits) return false;
  const size_t prefix = length - wire::kHiddenNameDigits;
  for (size_t i = prefix; i < length; ++i) {
    const char c = path[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  const std::string hidden = HiddenNamePrefix();
  return !hidden.empty() && hidden.size() == prefix && memcmp(hidden.data(), path, prefix) == 0;
}

bool NewHiddenName(ws::Address* address) {
  std::string path = HiddenNamePrefix();
  if (path.empty()) return errno = EOPNOTSUPP, false;
  uint8_t random[wire::kHiddenNameDigits / 2];
  if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
    return errno = EIO, false;
  static const char kDigits[] = "0123456789abcdef";
  for (uint8_t b : random) {
    path += kDigits[b >> 4];
    path += kDigits[b & 15];
  }
  if (path.size() + 1 > sizeof(address->data) || path.size() >= 108) return errno = ENAMETOOLONG, false;
  *address = {};
  address->family = ws::Family::kUnix;
  memcpy(address->data, path.data(), path.size());
  address->data_len = path.size() + 1;
  return true;
}

void RemoveHiddenName(const ws::Address& address) {
  if (!IsHiddenUnixName(address)) return;
  const int saved = errno;
  const char* path = reinterpret_cast<const char*>(address.data);
  DeleteFileA(std::string(path, strnlen(path, address.data_len)).c_str());
  errno = saved;
}

}  // namespace gesher

#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h).
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::g_mutex);
#endif
