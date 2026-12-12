// gesher-base: SCM_RIGHTS on Gesher's AF_UNIX socketpairs and named stream
// connections, through binderd's descriptor broker (ADR 0088 section 3;
// binder_wire.h has the protocol).
//
// A sender deposits the Windows handles behind its descriptors with the broker
// and gets a token; a datagram carries the token in its header
// (winsock.cc). On a stream pair the group also waits in the connection's
// queue at the broker, before the bytes it was sent with are written, at the
// position of their first byte in the stream; the read that returns that byte
// takes it, as Linux delivers descriptors with the first byte sent with them
// (Gecko's IPC closes a channel that has descriptors left over at a message
// boundary). The broker's doorbell tells a read when to look. Received handles
// become new descriptors of the same open files and sockets.
//
// Stream queues are the connection's: a call on one names the caller's handle
// of its end, and the broker checks that end's loopback ports. Each sending
// process may keep at most its RLIMIT_NOFILE descriptors in flight
// (ETOOMANYREFS). When the last handle of a receiving end closes, what waits
// for it is released (RetireStream, and for datagrams winsock.cc's close):
// descriptors a closed socket can never receive do not stay open in binderd.
//
// A stream connection's ends are known by slots: a socketpair end by its
// loopback port, an end of a named (filesystem) connection by a slot the
// broker allocates (NamedStreamSlots). A Gesher client binds a hidden name
// (the broker's prefix, HiddenNamePrefix, and random digits) before it
// connects, which names the connection at both ends.
#include <errno.h>
#include <fcntl.h>
#include <io.h>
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
  else for (int attempt = 0; attempt < 50 && pipe == INVALID_HANDLE_VALUE; ++attempt) {
    pipe = CreateFileW(name.c_str(), wire::kPipeClientAccess, 0, nullptr, OPEN_EXISTING,
                       SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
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
bool Call(Request& request, Reply* reply) {
  const uint32_t len = static_cast<uint32_t>(request.bytes.size() - 4);
  memcpy(request.bytes.data(), &len, 4);
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (g_pipe == INVALID_HANDLE_VALUE) g_pipe = Connect();
    if (g_pipe == INVALID_HANDLE_VALUE) return errno = EOPNOTSUPP, false;
    uint32_t reply_len = 0;
    if (WriteExact(g_pipe, request.bytes.data(), request.bytes.size()) &&
        ReadExact(g_pipe, &reply_len, 4) && reply_len <= (16u << 20)) {
      reply->bytes.resize(reply_len);
      reply->at = 0;
      if (ReadExact(g_pipe, reply->bytes.data(), reply_len)) return true;
    }
    // The broker restarted, or the request was not delivered: a fresh connection.
    CloseHandle(g_pipe);
    g_pipe = INVALID_HANDLE_VALUE;
  }
  return errno = EIO, false;
}

// Staging always remains broker-owned. ACK loss closes this connection and
// leaves our separate captured descriptors intact; no numeric handle is shared
// between two owners. A fixed frame keeps cleanup allocation-free under OOM.
struct RightsDeliveryFinish {
  ~RightsDeliveryFinish(){
    const int saved=errno;
    if(g_pipe!=INVALID_HANDLE_VALUE){
      const uint32_t request[]{sizeof(uint32_t),wire::kRightsFinish};
      uint32_t size=0;int32_t status=-1;
      if(!WriteExact(g_pipe,request,sizeof(request))||!ReadExact(g_pipe,&size,sizeof(size))||
          size!=sizeof(status)||!ReadExact(g_pipe,&status,sizeof(status))||status){
        CloseHandle(g_pipe);g_pipe=INVALID_HANDLE_VALUE;
      }
    }
    errno=saved;
  }
};

// Sockets a discarding receive took (handle, metadata): closed after the
// broker connection's lock is released, as their own close may call the
// broker again (an AF_UNIX end that was in flight releases what waits for it).
using DiscardedSockets = std::vector<std::pair<uintptr_t, uint64_t>>;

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
    DiscardTransferredSocket(socket.first, socket.second);
  }
  t_discard_work = nullptr;
  errno = saved;
}

// The delivered handles of a claim or take, as new descriptors (-1 for one the
// broker could not deliver, or this process could not adopt). Without `adopt`
// they are closed, sockets into `discarded`.
bool ReadDelivered(Reply& reply, std::vector<int>* fds, bool adopt, bool close_on_exec,
                   DiscardedSockets* discarded) {
  int32_t status;
  uint32_t count;
  if (!reply.Get(&status) || !reply.Get(&count)) return errno = EIO, false;
  if (status != 0) return errno = -status, false;
  constexpr size_t entry_size = 4 * sizeof(uint64_t) + sizeof(uint32_t);
  if (count > wire::kRightsMaxInFlight || reply.bytes.size() - reply.at != count * entry_size)
    return errno = EIO, false;
  if(fds)fds->reserve(fds->size()+count);
  if(discarded)discarded->reserve(discarded->size()+count);
  for (uint32_t i = 0; i < count; ++i) {
    uint64_t handle,metadata,shared_handle,gate_handle;uint32_t kind;
    if(!reply.Get(&handle)||!reply.Get(&metadata)||!reply.Get(&shared_handle)||!reply.Get(&kind)||!reply.Get(&gate_handle))
      return errno=EIO,false;
    HANDLE h=nullptr,shared=nullptr,gate=nullptr;
    const auto copy=[](uint64_t staging,HANDLE* owned){
      return !staging||(staging<=INTPTR_MAX&&DuplicateHandle(GetCurrentProcess(),
          reinterpret_cast<HANDLE>(static_cast<uintptr_t>(staging)),GetCurrentProcess(),owned,0,FALSE,DUPLICATE_SAME_ACCESS));};
    if(!copy(handle,&h)||!copy(shared_handle,&shared)||!copy(gate_handle,&gate)){
      if(h)CloseHandle(h);if(shared)CloseHandle(shared);if(gate)CloseHandle(gate);
      if(adopt)fds->push_back(-1);
      continue;
    }
    if (!adopt && h != nullptr && kind == wire::kSocketFileDescription && shared == nullptr &&gate==nullptr&&
        (metadata & kTransferredSocket) != 0 && discarded != nullptr) {
      discarded->emplace_back(reinterpret_cast<uintptr_t>(h), metadata);
      continue;
    }
    if (!adopt || h == nullptr) {
      if (h != nullptr) CloseHandle(h);
      if (shared != nullptr) CloseHandle(shared);
      if(gate)CloseHandle(gate);
      if (adopt) fds->push_back(-1);
      continue;
    }
    const bool socket = kind == wire::kSocketFileDescription;
    const bool fence = kind == wire::kNativeFenceFileDescription;
    const bool application_memory = kind == wire::kApplicationSharedMemoryDescription;
    if (handle > UINTPTR_MAX || shared_handle > UINTPTR_MAX ||gate_handle>INTPTR_MAX||
        (socket ? shared != nullptr ||gate|| (metadata & kTransferredSocket) == 0
         : fence ? shared != nullptr ||gate|| metadata != kTransferredCompletedFence
         : application_memory ? !ProtectedBinderEndpoint() || shared != nullptr ||gate|| metadata != 0
                 : kind > static_cast<uint32_t>(DescriptorKind::kRandom) ||
                   shared == nullptr || metadata != 0)) {
      CloseHandle(h);
      if (shared) CloseHandle(shared);
      if(gate)CloseHandle(gate);
      fds->push_back(-1);
      continue;
    }
    if (socket) {
      fds->push_back(AdoptSocket(reinterpret_cast<uintptr_t>(h), metadata));
    } else if (fence) {
      // Adoption consumes the handle and admits only an immutable, signaled,
      // read-only Gesher completion event (native_fence.cc).
      fds->push_back(AdoptNativeFence(h, metadata));
    } else if (application_memory) {
      auto snapshot = CaptureFileHandle(h);
      const int flags = snapshot ? FileDescriptionIoFlags(snapshot) : -1;
      fds->push_back(flags >= 0 && (flags & (O_ACCMODE | O_PATH)) == O_RDONLY
          ? AttachFileDescription(snapshot, close_on_exec) : -1);
      CloseHandle(h);
    } else {
      // Adoption consumes both handles, including on a failed/retired group.
      fds->push_back(AdoptFileDescription(h, shared, static_cast<DescriptorKind>(kind), close_on_exec,gate));
    }
  }
  return true;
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

// A take or retire of a stream queue: its groups below `limit`, into `fds`
// or discarded.
bool TakeQueue(uint32_t op, uint64_t queue, uint64_t limit, uintptr_t socket, std::vector<int>* fds,
               bool close_on_exec) {
  Request request;
  request.Put<uint32_t>(op);
  request.Put<uint64_t>(queue);
  if (op == wire::kRightsTake) request.Put<uint64_t>(limit);
  request.Put<uint64_t>(socket);
  DiscardedSockets discarded;
  bool ok;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    RightsDeliveryFinish finish;
    Reply reply;
    ok = Call(request, &reply) &&
         ReadDelivered(reply, fds, fds != nullptr, close_on_exec, &discarded);
  }
  const int saved = errno;
  CloseDiscardedSockets(discarded);
  errno = saved;
  return ok;
}

}  // namespace

bool UnixRightsAvailable() {
  return ProtectedBinderEndpoint() || (Doorbell() != nullptr && Positions() != nullptr);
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
  std::vector<DescriptorSnapshotPtr> pins;
  pins.reserve(fds.size());
  for (int fd : fds) {
    uintptr_t handle;
    uint64_t metadata;
    bool socket_descriptor = false, fence = false;
    DescriptorSnapshotPtr snapshot;
    {
      record_locks::DescriptorGuard guard;
      SocketFd socket_state;
      const bool datagram = LookupSocket(fd, &socket_state) && ws::HasDatagramRelay(socket_state.description);
      if ((ws::HasLoopbackRelay(socket_state.description) && !datagram) ||
          (ProtectedBinderEndpoint() && !datagram))
        return errno = EOPNOTSUPP, false;
      // A completed native fence travels as its typed read-only event, not as
      // the NUL reservation behind its descriptor (which cannot be shared).
      fence = TransferNativeFence(fd, &handle, &metadata);
      socket_descriptor = !fence && TransferSocket(fd, &handle, &metadata);
      if (socket_descriptor || fence) {
        snapshot = std::make_shared<DescriptorSnapshot>();
        if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(handle),
                             GetCurrentProcess(), &snapshot->handle, 0, FALSE, DUPLICATE_SAME_ACCESS))
          return FailWithLastError(), false;
      } else {
        snapshot = CaptureDescriptor(fd);
      }
    }
    if (!snapshot) return false;
    const bool typed = socket_descriptor || fence;
    if (!typed && snapshot->kind == DescriptorKind::kUnshareable) return errno = EINVAL, false;
    HANDLE shared = typed ? nullptr : ShareFileDescription(snapshot);
    if (!typed && !shared) return false;
    request.Put<uint64_t>(reinterpret_cast<uintptr_t>(snapshot->handle));
    request.Put<uint64_t>(typed ? metadata : 0);
    request.Put<uint64_t>(reinterpret_cast<uintptr_t>(shared));
    request.Put<uint32_t>(socket_descriptor ? wire::kSocketFileDescription
                          : fence ? wire::kNativeFenceFileDescription
                                  : static_cast<uint32_t>(snapshot->kind));
    request.Put<uint64_t>(typed?0:reinterpret_cast<uintptr_t>(ShareFileDescriptionGate(snapshot)));
    pins.push_back(std::move(snapshot));
  }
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
  DiscardedSockets discarded;
  bool ok;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    RightsDeliveryFinish finish;
    Reply reply;
    ok = Call(request, &reply) &&
         ReadDelivered(reply, fds, fds != nullptr, close_on_exec, &discarded);
  }
  const int saved = errno;
  CloseDiscardedSockets(discarded);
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

bool NamedStreamSlots(uintptr_t socket, uint32_t* local, uint32_t* peer) {
  Request request;
  request.Put<uint32_t>(wire::kRightsNamed);
  request.Put<uint64_t>(socket);
  std::lock_guard<std::mutex> lock(g_mutex);
  Reply reply;
  int32_t status;
  if (!Call(request, &reply)) return false;
  if (!reply.Get(&status) || !reply.Get(local) || !reply.Get(peer)) return errno = EIO, false;
  if (status != 0) return errno = -status, false;
  if (*local < wire::kNamedSlotBase || *local >= wire::kRightsSlots || *peer < wire::kNamedSlotBase ||
      *peer >= wire::kRightsSlots || *local == *peer) {
    return errno = EIO, false;
  }
  return true;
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
