// Explicitly bound, byte-only AF_UNIX connection association.
// Included by binderd.cc; registry lock held, all native attempts nonblocking.
constexpr size_t kBoundConnectNonceSize = 32;
constexpr size_t kBoundConnectProbeAllowance = 64;
constexpr uint64_t kBoundConnectDeadline = 5000;
struct BoundNativeIo {
  int (WINAPI* send)(uintptr_t, const char*, int, int) = nullptr;
  int (WINAPI* recv)(uintptr_t, char*, int, int) = nullptr;
  int (WINAPI* shutdown)(uintptr_t, int) = nullptr;
};
const BoundNativeIo& BoundIo() {
  static const BoundNativeIo value = [] {
    BoundNativeIo result;
    const HMODULE module = LoadLibraryW(L"ws2_32.dll");
    if (module) {
      result.send = reinterpret_cast<decltype(result.send)>(reinterpret_cast<void*>(GetProcAddress(module, "send")));
      result.recv = reinterpret_cast<decltype(result.recv)>(reinterpret_cast<void*>(GetProcAddress(module, "recv")));
      result.shutdown = reinterpret_cast<decltype(result.shutdown)>(reinterpret_cast<void*>(GetProcAddress(module, "shutdown")));
    }
    return result;
  }();
  return value;
}
struct BoundConnect {
  std::shared_ptr<ImportedSocket> operation;
  std::shared_ptr<ManagedListener> bound, listener;
  std::weak_ptr<PendingAccepted> accepted;
  std::string native_name;
  std::vector<uint8_t> local_name, peer_name;
  uint8_t nonce[kBoundConnectNonceSize]{};
  size_t sent = 0, consumed = 0;
  uint64_t deadline = 0;
  int32_t failure = 0;
  bool connected = false, complete = false, abort_complete = false;
};
std::map<socket_shared::Identity, std::shared_ptr<BoundConnect>> g_bound_connects;
bool BoundNameSnapshot(const std::shared_ptr<socket_shared::View>& view, std::vector<uint8_t>* name) {
  const auto* state = view->Data();
  const uint64_t size = socket_shared::Read(&state->local_name_size);
  if (size < 2 || size > sizeof(state->local_name) + 1) return false;
  name->assign(state->local_name, state->local_name + size - 1);
  return !name->empty() && name->back() == 0;
}
bool BoundCandidate(const std::shared_ptr<ManagedListener>& listener, const std::string& peer) {
  for (const auto& [id, attempt] : g_bound_connects)
    if (attempt->listener == listener && attempt->native_name == peer && !attempt->complete &&
        !attempt->abort_complete) return true;
  return false;
}
size_t BoundReservations(const std::shared_ptr<ManagedListener>& listener) {
  size_t count = 0;
  for (const auto& [id, attempt] : g_bound_connects)
    if (attempt->listener == listener && !attempt->complete && !attempt->abort_complete) ++count;
  return count;
}
bool NativeAcceptedReady(const std::shared_ptr<PendingAccepted>& accepted) {
  accepted->byte_pending = true;
  if (accepted->peer.size() >= sizeof(BrokerUnixAddress::path)) {
    accepted->byte_error = -ENAMETOOLONG;
    return false;
  }
  unsigned long blocking = 0;
  if (Winsock().ioctl(reinterpret_cast<uintptr_t>(accepted->handles.native),
                      static_cast<long>(0x8004667e), &blocking) != 0) {
    accepted->byte_error = SocketError(Winsock().error());
    return false;
  }
  accepted->view->ChangeFlags(socket_shared::kNativeNonblocking, 0);
  PublishUnixName(accepted->view, true, reinterpret_cast<const uint8_t*>(accepted->peer.data()),
                  accepted->peer.empty() ? 0 : accepted->peer.size() + 1);
  socket_shared::ChangeBits(&accepted->view->Data()->io_flags, 0, socket_shared::kByteOnlyConnected);
  socket_shared::Write(&accepted->view->Data()->phase, static_cast<uint64_t>(socket_shared::Phase::kUnmanaged));
  accepted->byte_error = 0;
  accepted->byte_pending = false;
  return true;
}
void FailBoundConnect(const std::shared_ptr<BoundConnect>& attempt, int32_t error) {
  // SO_ERROR consumes this token. Cleanup retries must not recreate it.
  if (attempt->failure) return;
  attempt->failure = error < 0 ? error : -EIO;
  auto* state = attempt->operation->view->Data();
  socket_shared::ChangeBits(&state->io_flags, socket_shared::kByteOnlyConnected, 0);
  socket_shared::Write(&state->peer_name_size, 0);
  socket_shared::Write(&state->connect_error, static_cast<uint64_t>(-attempt->failure));
  if (socket_shared::Read(&state->phase) != static_cast<uint64_t>(socket_shared::Phase::kRetired))
    socket_shared::Write(&state->phase, static_cast<uint64_t>(socket_shared::Phase::kFailed));
}
// Direct abort is verified with two other native aliases alive. Calling
// shutdown(SD_BOTH) first preserves queued prefix bytes and MUST NOT be used.
// Successful linger {1,0} closesocket resets the circuit immediately; remote
// recv then fails with WSAECONNRESET. Only that success releases association.
bool AbortBoundConnect(const std::shared_ptr<BoundConnect>& attempt) {
  if (attempt->abort_complete) return true;
  if (!attempt->bound->native) return false;
  const uintptr_t native = reinterpret_cast<uintptr_t>(attempt->bound->native);
  const BrokerLinger abortive{1, 0};
  if (Winsock().setopt(native, kSolSocket, kSoLinger, reinterpret_cast<const char*>(&abortive),
                       sizeof(abortive)) != 0 || Winsock().close(native) != 0) return false;
  attempt->bound->native = nullptr;
  attempt->abort_complete = true;
  const BrokerLinger off{0, 0};
  Winsock().setopt(reinterpret_cast<uintptr_t>(attempt->operation->handles.native), kSolSocket, kSoLinger,
                   reinterpret_cast<const char*>(&off), sizeof(off));
  return true;
}

bool FinishBoundConnect(const std::shared_ptr<BoundConnect>& attempt,
                         const std::shared_ptr<PendingAccepted>& accepted = {}) {
  auto view = attempt->operation->view;
  if (!attempt->bound->native || attempt->failure) return false;
  if (attempt->listener && (!accepted || attempt->consumed != kBoundConnectNonceSize)) return false;
  if (!attempt->listener) {
    std::string peer;
    if (!NativeUnixName(attempt->bound->native, &peer, true)) {
      FailBoundConnect(attempt, -EIO);
      return false;
    }
    attempt->peer_name.assign(peer.begin(), peer.end());
    if (!peer.empty()) attempt->peer_name.push_back(0);
  }
  unsigned long mode = (view->Flags() & socket_shared::kNonblocking) != 0;
  if (Winsock().ioctl(reinterpret_cast<uintptr_t>(attempt->bound->native),
                      static_cast<long>(0x8004667e), &mode) != 0) {
    FailBoundConnect(attempt, SocketError(Winsock().error()));
    return false;
  }
  if (accepted && !NativeAcceptedReady(accepted)) {
    FailBoundConnect(attempt, accepted->byte_error);
    return false;
  }
  if (accepted) {
    PublishUnixName(accepted->view, true, attempt->local_name.data(), attempt->local_name.size());
    accepted->peer.assign(reinterpret_cast<const char*>(attempt->local_name.data()), attempt->local_name.size() - 1);
    socket_shared::ChangeBits(&accepted->view->Data()->io_flags, 0, socket_shared::kByteOnlyConnected);
    accepted->byte_pending = false;
  }
  PublishUnixName(view, true, attempt->peer_name.data(), attempt->peer_name.size());
  // The flag is a forced transport mode, not a copy of logical O_NONBLOCK.
  // Byte-only aliases must be free to change the real mode after handoff.
  view->ChangeFlags(socket_shared::kNativeNonblocking, 0);
  auto* state = view->Data();
  socket_shared::Write(&state->connect_error, 0);
  socket_shared::ChangeBits(&state->io_flags, 0, socket_shared::kByteOnlyConnected);
  socket_shared::Write(&state->phase, static_cast<uint64_t>(socket_shared::Phase::kUnmanaged));
  attempt->complete = true;
  return true;
}

void SendBoundNonce(const std::shared_ptr<BoundConnect>& attempt) {
  if (attempt->failure || attempt->complete || !attempt->bound->native) return;
  if (GetTickCount64() >= attempt->deadline) { FailBoundConnect(attempt, -ETIMEDOUT); return; }
  const uintptr_t native = reinterpret_cast<uintptr_t>(attempt->bound->native);
  if (!attempt->connected) {
    BrokerPollFd poll{native, static_cast<int16_t>(kPollWrNorm | kPollRdNorm), 0};
    const int ready = Winsock().poll(&poll, 1, 0);
    if (ready < 0) { FailBoundConnect(attempt, SocketError(Winsock().error())); return; }
    if (!ready || !(poll.revents & (kPollWrNorm | kPollErr | 2))) return;
    int error = 0, length = sizeof(error);
    if (Winsock().getopt(native, kSolSocket, 0x1007, reinterpret_cast<char*>(&error), &length) != 0) {
      FailBoundConnect(attempt, SocketError(Winsock().error())); return;
    }
    if (error) { FailBoundConnect(attempt, SocketError(error)); return; }
    std::string peer;
    if (!NativeUnixName(attempt->bound->native, &peer, true)) return;
    attempt->connected = true;
  }
  if (!attempt->listener) { FinishBoundConnect(attempt); return; }
  if (attempt->sent == kBoundConnectNonceSize) return;
  if (!NativeNonblocking(attempt->bound->native)) {
    FailBoundConnect(attempt, SocketError(Winsock().error())); return;
  }
  const int count = BoundIo().send(native, reinterpret_cast<const char*>(attempt->nonce + attempt->sent),
                                    static_cast<int>(kBoundConnectNonceSize - attempt->sent), 0);
  if (count < 0) {
    const int error = Winsock().error();
    if (error != 10035 && error != 10036 && error != 10037) FailBoundConnect(attempt, SocketError(error));
    return;
  }
  if (!count || static_cast<size_t>(count) > kBoundConnectNonceSize - attempt->sent) {
    FailBoundConnect(attempt, -EIO); return;
  }
  attempt->sent += static_cast<size_t>(count);
}

// 1: public accept is ready, 0: private classification, -1: proven/reset peer.
int ClassifyBoundAccepted(const std::shared_ptr<ManagedListener>& listener,
                           const std::shared_ptr<PendingAccepted>& accepted) {
  if (!accepted->byte_pending) return 1;
  accepted->byte_error = 0;
  if (!accepted->byte_client.Empty()) {
    const auto matched = g_bound_connects.find(accepted->byte_client);
    if (matched == g_bound_connects.end()) return -1;
    const auto attempt = matched->second;
    socket_shared::Gate source_gate(attempt->operation->view, 0);
    if (source_gate.Error() != ERROR_SUCCESS) {
      if (source_gate.Error() != ERROR_TIMEOUT) accepted->byte_error = -EIO;
      return 0;
    }
    if (attempt->failure) return attempt->abort_complete ? -1 : 0;
    if (attempt->consumed == kBoundConnectNonceSize)
      return FinishBoundConnect(attempt, accepted) ? 1 : 0;
    uint8_t bytes[kBoundConnectNonceSize]{};
    const int count = BoundIo().recv(reinterpret_cast<uintptr_t>(accepted->handles.native),
        reinterpret_cast<char*>(bytes), static_cast<int>(kBoundConnectNonceSize - attempt->consumed), 0);
    if (count < 0) {
      const int error = Winsock().error();
      if (error != 10035) FailBoundConnect(attempt, SocketError(error));
      return 0;
    }
    if (!count || static_cast<size_t>(count) > kBoundConnectNonceSize - attempt->consumed ||
        memcmp(bytes, attempt->nonce + attempt->consumed, static_cast<size_t>(count)) != 0) {
      FailBoundConnect(attempt, -ECONNABORTED); return 0;
    }
    attempt->consumed += static_cast<size_t>(count);
    return attempt->consumed == kBoundConnectNonceSize && FinishBoundConnect(attempt, accepted) ? 1 : 0;
  }
  uint8_t peek[kBoundConnectNonceSize]{};
  const int count = BoundIo().recv(reinterpret_cast<uintptr_t>(accepted->handles.native),
                                    reinterpret_cast<char*>(peek), sizeof(peek), 2 /* MSG_PEEK */);
  if (count < 0) {
    const int error = Winsock().error();
    if (error == 10054 || error == 10053) return -1;
    if (error != 10035) { accepted->byte_error = SocketError(error); return 0; }
    return BoundCandidate(listener, accepted->peer) ? 0 : (NativeAcceptedReady(accepted) ? 1 : 0);
  }
  if (!count) return NativeAcceptedReady(accepted) ? 1 : 0;
  if (static_cast<size_t>(count) > sizeof(peek)) { accepted->byte_error = -EIO; return 0; }
  bool prefix = false;
  for (const auto& [id, attempt] : g_bound_connects) {
    if (attempt->listener != listener || attempt->native_name != accepted->peer ||
        attempt->complete || attempt->abort_complete) continue;
    if (memcmp(peek, attempt->nonce, static_cast<size_t>(count)) != 0) continue;
    prefix = true;
    if (count != static_cast<int>(kBoundConnectNonceSize) || attempt->sent != kBoundConnectNonceSize ||
        attempt->failure) continue;
    if (!attempt->accepted.expired()) {
      socket_shared::Gate source_gate(attempt->operation->view, 0);
      if (source_gate.Error() == ERROR_SUCCESS) FailBoundConnect(attempt, -EIO);
      else if (source_gate.Error() != ERROR_TIMEOUT) accepted->byte_error = -EIO;
      return 0;
    }
    attempt->accepted = accepted;
    accepted->byte_client = id;
    return ClassifyBoundAccepted(listener, accepted);
  }
  return prefix ? 0 : (NativeAcceptedReady(accepted) ? 1 : 0);
}
void ClassifyBoundListener(const std::shared_ptr<ManagedListener>& listener) {
  for (auto it = listener->pending.begin(); it != listener->pending.end();) {
    if (ClassifyBoundAccepted(listener, *it) < 0) it = listener->pending.erase(it);
    else ++it;
  }
  PublishBacklog(listener);
}
bool IsBoundSocketControl(const ImportedSocket& socket) {
  const auto* state = socket.view->Data();
  return state->native_family == socket_shared::kNativeUnix &&
      state->native_type == socket_shared::kNativeStream &&
      socket_shared::Read(&state->role) == static_cast<uint64_t>(socket_shared::Role::kBound) &&
      socket_shared::Read(&state->phase) == static_cast<uint64_t>(socket_shared::Phase::kUnmanaged) &&
      (socket_shared::Read(&state->io_flags) & socket_shared::kByteOnlyConnected) != 0;
}

// The endpoint gate is held. Control uses the same native provider descriptor
// that performed bind/connect; a fresh duplicate of a caller's pre-bind alias
// does not reliably carry that context. The registry owner is retired by the
// existing canonical capability graph, never treated as an application root.
int32_t ShutdownBoundSocketIo(const ImportedSocket& socket, int how) {
  if (how < 0 || how > 2) return -EINVAL;
  if (!IsBoundSocketControl(socket)) return -ENOTCONN;
  std::lock_guard<std::mutex> lock(g_rights_lock);
  const auto found = g_socket_listeners.find(socket.view->Id());
  if (found == g_socket_listeners.end() || !found->second->native) return -ENOTCONN;
  const auto& owner = found->second;
  bool same = false;
  if (owner->observer != socket.observer || owner->listening ||
      socket_shared::SameObject(socket.handles.native, owner->native, &same) != ERROR_SUCCESS || !same)
    return -EPERM;
  if (!BoundIo().shutdown) return -EOPNOTSUPP;
  const int result = BoundIo().shutdown(reinterpret_cast<uintptr_t>(owner->native), how);
  return result == 0 ? 0 : SocketError(Winsock().error());
}

size_t BoundProbeCapacity(const std::shared_ptr<ManagedListener>& listener) {
  const size_t extra = BoundReservations(listener) ? kBoundConnectProbeAllowance : 0;
  return listener->backlog > SIZE_MAX - extra ? SIZE_MAX : listener->backlog + extra;
}

bool ProgressBoundConnects(std::vector<std::shared_ptr<ImportedSocket>>* release) {
  bool changed = false;
  std::set<std::shared_ptr<ManagedListener>> listeners;
  for (const auto& [id, listener] : g_socket_listeners) {
    for (const auto& accepted : listener->pending) {
      if (accepted->byte_pending) { listeners.insert(listener); break; }
    }
  }
  for (const auto& [id, attempt] : g_bound_connects) {
    socket_shared::Gate gate(attempt->operation->view, 0);
    if (gate.Error() != ERROR_SUCCESS) continue;
    if (!attempt->complete && attempt->listener && (!attempt->listener->native || !attempt->listener->listening))
      FailBoundConnect(attempt, -ECONNREFUSED);
    if (!attempt->failure) SendBoundNonce(attempt);
    if (attempt->failure) AbortBoundConnect(attempt);
    if (attempt->listener) listeners.insert(attempt->listener);
  }
  for (const auto& listener : listeners) {
    socket_shared::Gate gate(listener->observer->view, 0);
    if (gate.Error() != ERROR_SUCCESS) continue;
    if (listener->native) DrainListener(listener, kBoundConnectProbeAllowance);
    ClassifyBoundListener(listener);
    if (listener->pending.size() >= BoundProbeCapacity(listener)) {
      for (const auto& [id, attempt] : g_bound_connects) {
        if (attempt->listener != listener || attempt->complete || attempt->failure) continue;
        socket_shared::Gate source_gate(attempt->operation->view, 0);
        if (source_gate.Error() == ERROR_SUCCESS) FailBoundConnect(attempt, -ENOBUFS);
      }
    }
  }
  for (auto it = g_bound_connects.begin(); it != g_bound_connects.end();) {
    const auto attempt = it->second;
    socket_shared::Gate gate(attempt->operation->view, 0);
    if (gate.Error() != ERROR_SUCCESS) { ++it; continue; }
    if (attempt->failure) AbortBoundConnect(attempt);
    if (attempt->complete || attempt->abort_complete) {
      // Completed byte-only connections keep their actual bind/connect native
      // context in g_socket_listeners. Only the operation pin is released here.
      release->push_back(std::move(attempt->operation));
      it = g_bound_connects.erase(it);
      changed = true;
    } else ++it;
  }
  for (const auto& listener : listeners) {
    socket_shared::Gate gate(listener->observer->view, 0);
    if (gate.Error() == ERROR_SUCCESS) ClassifyBoundListener(listener);
  }
  return changed;
}

// Source gate and registry lock held. EAGAIN can only precede native connect.
int32_t BeginBoundConnect(const std::shared_ptr<ImportedSocket>& operation,
                           const std::shared_ptr<ManagedListener>& bound, const std::string& target) {
  auto* state = operation->view->Data();
  if (socket_shared::Read(&state->io_flags) & socket_shared::kByteOnlyConnected) return -EISCONN;
  if (g_bound_connects.count(operation->view->Id())) return -EALREADY;
  if (socket_shared::Read(&state->phase) == static_cast<uint64_t>(socket_shared::Phase::kFailed) ||
      !bound->native) return -ECONNABORTED;
  bool same = false;
  if (bound->observer != operation->observer || bound->listening ||
      socket_shared::SameObject(operation->handles.native, bound->native, &same) != ERROR_SUCCESS || !same)
    return -EPERM;
  if (!BoundIo().send || !BoundIo().recv) return -EOPNOTSUPP;
  std::string connected_peer;
  if (NativeUnixName(bound->native, &connected_peer, true)) return -EISCONN;
  auto attempt = std::make_shared<BoundConnect>();
  attempt->operation = operation;
  attempt->bound = bound;
  attempt->native_name = bound->name;
  if (!BoundNameSnapshot(operation->view, &attempt->local_name)) return -EIO;
  const HANDLE identity = OpenUnixIdentity(target);
  if (identity == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return -ENOENT;
    return error == ERROR_SHARING_VIOLATION ? -EAGAIN : error == ERROR_ACCESS_DENIED ? -EACCES : -EIO;
  }
  const std::string target_key = FileIdentity(identity);
  CloseUnixIdentity(identity);
  if (target_key.empty()) return -EIO;
  const auto known = g_listener_files.find(target_key);
  if (known != g_listener_files.end()) attempt->listener = known->second;
  std::unique_ptr<socket_shared::Gate> listener_gate;
  if (attempt->listener) {
    listener_gate = std::make_unique<socket_shared::Gate>(attempt->listener->observer->view, 0);
    if (listener_gate->Error() != ERROR_SUCCESS)
      return listener_gate->Error() == ERROR_TIMEOUT ? -EAGAIN : -EIO;
    uint32_t owners = 0;
    if (!attempt->listener->native || socket_shared::CapabilityHandleCount(attempt->listener->observer->section,
                                                                          &owners) != ERROR_SUCCESS) return -EIO;
    if (owners == 1) return -ECONNREFUSED;
    if (attempt->listener->pending.size() + BoundReservations(attempt->listener) >= attempt->listener->backlog)
      return -EAGAIN;
    if (!BoundNameSnapshot(attempt->listener->observer->view, &attempt->peer_name)) return -EIO;
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, attempt->nonce, sizeof(attempt->nonce),
                                        BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return -EIO;
  }
  if (!NativeNonblocking(bound->native)) return SocketError(Winsock().error());
  operation->view->ChangeFlags(0, socket_shared::kNativeNonblocking);
  socket_shared::Write(&state->peer_name_size, 0);
  socket_shared::Write(&state->phase, static_cast<uint64_t>(socket_shared::Phase::kPreparing));
  const auto restore_before_connect = [&] {
    unsigned long mode = (operation->view->Flags() & socket_shared::kNonblocking) != 0;
    const bool restored = Winsock().ioctl(reinterpret_cast<uintptr_t>(bound->native),
                                          static_cast<long>(0x8004667e), &mode) == 0;
    if (restored) operation->view->ChangeFlags(socket_shared::kNativeNonblocking, 0);
    else socket_shared::Write(&state->connect_error, EIO);
    socket_shared::Write(&state->phase, static_cast<uint64_t>(restored
        ? socket_shared::Phase::kUnmanaged : socket_shared::Phase::kFailed));
    return restored;
  };
  BrokerUnixAddress address{};
  address.family = 1;
  memcpy(address.path, target.c_str(), target.size() + 1);
  // All gates, authentication and native-mode preparation precede the short
  // deny-delete pin. It guards only final generation verification and connect.
  struct Admission {
    HANDLE handle;
    ~Admission() { CloseUnixIdentity(handle); }
  } pin{OpenUnixIdentity(target, true)};
  if (pin.handle == INVALID_HANDLE_VALUE) {
    const DWORD open_error = GetLastError();
    const int32_t failure = open_error == ERROR_FILE_NOT_FOUND || open_error == ERROR_PATH_NOT_FOUND
        ? -ENOENT : open_error == ERROR_SHARING_VIOLATION ? -EAGAIN :
          open_error == ERROR_ACCESS_DENIED ? -EACCES : -EIO;
    return restore_before_connect() ? failure : -EIO;
  }
  if (FileIdentity(pin.handle) != target_key) {
    CloseUnixIdentity(pin.handle);
    pin.handle = INVALID_HANDLE_VALUE;
    return restore_before_connect() ? -EAGAIN : -EIO;
  }
  const int result = Winsock().connect(reinterpret_cast<uintptr_t>(bound->native), &address,
                                      static_cast<int>(2 + target.size() + 1));
  const int error = result == 0 ? 0 : Winsock().error();
  CloseUnixIdentity(pin.handle);
  pin.handle = INVALID_HANDLE_VALUE;
  if (result != 0 && error != 10035 && error != 10036 && error != 10037) {
    return restore_before_connect() ? SocketError(error) : -EIO;
  }
  attempt->connected = result == 0;
  attempt->deadline = GetTickCount64() + kBoundConnectDeadline;
  socket_shared::Write(&state->connect_error, 0);
  socket_shared::Write(&state->phase, static_cast<uint64_t>(socket_shared::Phase::kConnecting));
  g_bound_connects.emplace(operation->view->Id(), attempt);
  SendBoundNonce(attempt);
  if (attempt->listener) {
    DrainListener(attempt->listener, kBoundConnectProbeAllowance);
    ClassifyBoundListener(attempt->listener);
  }
  if (attempt->failure) { AbortBoundConnect(attempt); return attempt->failure; }
  if (attempt->complete) {
    g_bound_connects.erase(operation->view->Id());
    return 0;
  }
  return -EINPROGRESS;
}
