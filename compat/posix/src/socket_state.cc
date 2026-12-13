// Runtime ownership and canonical socket state. The shared primitive itself
// (socket_shared.cc) has no runtime dependency and is also used by binderd.
#include "internal.h"
#include "socket_internal.h"
#include "socket_shared.h"

#include <errno.h>

namespace gesher {
SocketCapabilityOwner::SocketCapabilityOwner() : retirement_(std::make_shared<ws::SocketDescription>()) {
  retirement_->native_closed = true;
}

SocketCapabilityOwner::~SocketCapabilityOwner() {
  if (!section && !gate) return;
  const int saved_errno = errno;
  const DWORD saved_error = GetLastError();
  retirement_->shared_capability = reinterpret_cast<uintptr_t>(section);
  retirement_->shared_gate_owner = reinterpret_cast<uintptr_t>(gate);
  // No native handle or mapped view was acquired. Close can only retire the
  // exact auxiliary handles, or retain them in its preallocated retry owner.
  // In particular this is safe while a delivery transport mutex is held.
  ws::Close(0, retirement_, true);
  errno = saved_errno;
  SetLastError(saved_error);
}
}  // namespace gesher

namespace gesher::ws {
namespace shared = gesher::socket_shared;

void BindSharedSocket(SocketDescription& d, uintptr_t capability, const std::shared_ptr<shared::View>& view) {
  d.shared = view;
  d.shared_capability = capability;
  auto* data = view->Data();
  d.nonblocking.Bind(&data->flags, shared::kNonblocking);
  d.pass_credentials.Bind(&data->flags, shared::kPassCredentials);
  d.recv_pktinfo.Bind(&data->flags, shared::kReceivePacketInfo);
  d.unix_named_stream.Bind(&data->flags, shared::kNamedStream);
  d.named_slots.Bind(&data->slots);
  const uint64_t flags = view->Flags();
  d.unix_datagram_pair.store((flags & shared::kUnixDatagramPair) != 0);
  d.unix_stream_pair.store((flags & shared::kUnixStreamPair) != 0);
  d.unix_seqpacket_pair.store((flags & shared::kUnixSeqpacketPair) != 0);
  d.native_nonblocking_datagram = (flags & shared::kNativeNonblocking) != 0 &&
      ((data->native_family != shared::kNativeUnix && data->native_type == 2) ||
       (flags & shared::kUnixSeqpacketPair) != 0);
  d.has_peer_credentials = data->peer_credentials != 0;
  d.peer_pid = data->peer_pid;
  d.peer_uid = data->peer_uid;
  d.peer_gid = data->peer_gid;
}

bool InitializeSharedSocket(Socket s, SocketDescription& d, bool force) {
  if (d.shared) return true;
  uint32_t family = 0, type = 0;
  if (!NativeSocketKind(s, &family, &type)) return false;
  if (!force && (family != shared::kNativeUnix || type != shared::kNativeStream)) return true;
  uint64_t flags = shared::kVirtualLinger;
  if (d.nonblocking.load()) flags |= shared::kNonblocking;
  if (d.unix_datagram_pair.load()) flags |= shared::kUnixDatagramPair;
  if (d.unix_stream_pair.load()) flags |= shared::kUnixStreamPair;
  if (d.unix_seqpacket_pair.load()) flags |= shared::kUnixSeqpacketPair;
  if (d.pass_credentials.load()) flags |= shared::kPassCredentials;
  if (d.recv_pktinfo.load()) flags |= shared::kReceivePacketInfo;
  if (d.native_nonblocking_datagram) flags |= shared::kNativeNonblocking;
  gesher::SocketCapabilityOwner capability;
  std::shared_ptr<shared::View> view;
  const DWORD error = shared::View::Create(family, type, flags, &capability.section, &view);
  if (error != ERROR_SUCCESS) return errno = gesher::ErrnoFromWin32(error), false;
  // Linux AF_UNIX records SO_LINGER without applying native TCP reset/linger.
  // This invariant begins before an unconnected endpoint can be transferred.
  if (type == shared::kNativeStream) {
    const int saved = errno;
    if (SetLinger(s, false, 0) < 0 &&
        !(family == shared::kNativeUnix && (errno == ENOPROTOOPT || errno == EOPNOTSUPP))) {
      const int error = errno;
      view.reset();
      return errno = error, false;
    }
    // Providers without AF_UNIX SO_LINGER cannot enable it either. Creation
    // starts with native linger disabled, and all later setters are virtual.
    // Real native errors and TCP pair failures still reject registration.
    errno = saved;
  }
  auto* data = view->Data();
  data->peer_credentials = d.has_peer_credentials ? 1 : 0;
  data->peer_pid = d.peer_pid;
  data->peer_uid = d.peer_uid;
  data->peer_gid = d.peer_gid;
  data->seqpacket_rcvbuf = static_cast<uint64_t>(d.seqpacket_rcvbuf.load());
  BindSharedSocket(d, reinterpret_cast<uintptr_t>(capability.section), view);
  capability.Release();
  return true;
}

bool NativeNonblocking(const SocketDescription& d) {
  return d.native_nonblocking_datagram || (d.shared && (d.shared->Flags() & shared::kNativeNonblocking) != 0);
}

bool SharedStreamSlots(Socket s, SocketDescription& d, uint32_t* local, uint32_t* peer) {
  auto* data = d.shared->Data();
  if (shared::Read(&data->phase) == static_cast<uint64_t>(shared::Phase::kRetired))
    return errno = EPIPE, false;
  uint64_t slots = shared::Read(&data->slots);
  if (slots == 0) {
    if (d.shared_capability == 0) return errno = EBADF, false;
    uint32_t mine = 0, other = 0;
    if (!gesher::NamedStreamSlots(s, d.shared_capability,
          reinterpret_cast<uintptr_t>(d.shared->GateHandle()), &mine, &other)) return false;
    slots = static_cast<uint64_t>(mine) << 32 | other;
    uint64_t expected = 0;
    if (!shared::CompareExchange(&data->slots, &expected, slots)) slots = expected;
  }
  if (slots == 0 || slots == UINT64_MAX) return errno = EOPNOTSUPP, false;
  *local = static_cast<uint32_t>(slots >> 32);
  *peer = static_cast<uint32_t>(slots);
  return true;
}

int SharedConnectError(SocketDescription& d, bool consume) {
  auto* word = &d.shared->Data()->connect_error;
  uint64_t value = shared::Read(word);
  if (consume) while (!shared::CompareExchange(word, &value, 0)) {}
  return static_cast<int32_t>(value);
}

int SetLogicalNonblocking(Socket s, SocketDescription& d, bool on) {
  if (!d.shared) {
    if (!d.native_nonblocking_datagram && SetNonBlocking(s, on) < 0) return -1;
    d.nonblocking.store(on);
    return 0;
  }
  shared::Gate gate(d.shared);
  if (gate.Error() != ERROR_SUCCESS) return errno = gesher::ErrnoFromWin32(gate.Error()), -1;
  std::lock_guard<std::mutex> native(d.error_mutex);
  if (d.native_closed || d.native_closing || d.shared_capability == 0) return errno = EBADF, -1;
  if (!NativeNonblocking(d) && SetNonBlocking(s, on) < 0) return -1;
  d.nonblocking.store(on);
  return 0;
}

SocketOperationLease::SocketOperationLease(const std::shared_ptr<SocketDescription>& description)
    : description_(description) {
  if (!description_ || !description_->shared) return;
  // Reserve the retry owner before acquiring another capability. A later
  // CloseHandle failure must not require allocation or lose the only handle.
  capability_owner_ = std::make_shared<SocketDescription>();
  capability_owner_->shared = description_->shared;
  capability_owner_->native_closed = true;
  std::lock_guard<std::mutex> native(description_->error_mutex);
  if (description_->native_closed || description_->native_closing || description_->shared_capability == 0) {
    error_ = EBADF;
    return;
  }
  HANDLE copy = nullptr;
  const DWORD error = shared::DuplicateCapability(reinterpret_cast<HANDLE>(description_->shared_capability),
                                                    GetCurrentProcess(), &copy);
  if (error != ERROR_SUCCESS) error_ = gesher::ErrnoFromWin32(error);
  else {
    capability_ = reinterpret_cast<uintptr_t>(copy);
    capability_owner_->shared_capability = capability_;
  }
}

void SocketOperationLease::Reset() {
  auto description = std::move(description_);
  auto owner = std::move(capability_owner_);
  if (capability_ == 0) return;
  const int saved = errno;
  bool closed = false;
  {
    std::lock_guard<std::mutex> native(description->error_mutex);
    closed = description->shared_capability == 0;
  }
  if (!CloseHandle(reinterpret_cast<HANDLE>(capability_))) {
    // This owner has no native SOCKET. Close retries just its section handle;
    // on failure it enters the same allocation-free automatic quarantine.
    Close(0, owner, true);
    capability_ = 0;
    errno = saved;
    return;
  }
  owner->shared_capability = 0;
  capability_ = 0;
  // Normal byte I/O needs no collection RPC. A lease that outlived its native
  // owner closes the final accounting window and promptly releases queues.
  if (closed && !description->shared->Data()->broker.Empty())
    shared::RunAfterGates(&gesher::RefreshSocketLifetimes);
  errno = saved;
}

SocketOperationLease::~SocketOperationLease() { Reset(); }
}  // namespace gesher::ws
