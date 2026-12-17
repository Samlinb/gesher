// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Included in winsock.cc after its native helpers and packet-info owner.
namespace {
void ReleaseRetainedWait(void* raw) {
  static_cast<std::shared_ptr<loopback_relay::DatagramClient>*>(raw)->reset();
}
struct RetainedAcceptReferences {
  std::shared_ptr<loopback_relay::DatagramClient>* client;
  Socket socket;
};
void ReleaseRetainedAccept(void* raw) {
  auto& refs = *static_cast<RetainedAcceptReferences*>(raw);
  Close(refs.socket); refs.client->reset();
}
}
int StartDatagramRelay(Socket socket, Family family, const std::shared_ptr<SocketDescription>& description, bool stream, bool attaching) {
  if (!binder_endpoint::UsesProtectedNetwork()) return 0;
  HANDLE token = nullptr; DWORD contained = 0, bytes = 0;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return errno = EACCES, -1;
  const BOOL read = GetTokenInformation(token, TokenIsAppContainer, &contained, sizeof(contained), &bytes);
  CloseHandle(token);
  if (!read) return errno = EACCES, -1;
  if (!contained) return 0;  // An explicitly approved unisolated process retains its own token.
  loopback_relay::Request request;
  request.target.family = family == Family::kInet ? 4 : 6;
  if (stream) loopback_relay::SetStreamObject(&request, socket);
  else loopback_relay::SetDatagramObject(&request, socket);
  auto client = loopback_relay::DatagramClient::Start(request,
      [](const auto& operation) { return binder_endpoint::OpenLoopbackRelay(operation); },
      [] { gesher::WakePollers(); },
#ifdef GESHER_FORK_LOCK
      &gesher::ThreadLeaving
#else
      nullptr
#endif
      );
  int error = client ? client->Ready() : WSAENOBUFS;
  bool nonblocking = description->nonblocking.load();
  if (!error && !attaching && nonblocking) error = client->Nonblocking(true, &nonblocking);
  uint32_t interface_index = 0;
  if (!error && BoundInterface(socket, &interface_index) < 0) error = WSAEINVAL;
  if (!error && interface_index) error = client->Interface(true, &interface_index);
  if (error) { if (client) client->Close(); return errno = ErrnoFromWsa(error), -1; }
  {
    std::lock_guard lock(description->error_mutex);
    if (description->native_closed || description->native_closing) { client->Close(); return errno = EBADF, -1; }
    description->datagram_relay = std::move(client);
    description->broker_stream.store(stream);
    description->nonblocking.store(description->datagram_relay->State().nonblocking);
  }
  return 1;
}
int AttachDatagramRelay(Socket socket, const std::shared_ptr<SocketDescription>& description) {
  if (description->unix_datagram_pair.load() || description->unix_stream_pair.load() || description->unix_seqpacket_pair.load())
    return AttachLocalRelay(socket, description, true);
  const int family = SocketFamily(socket);
  if (family < 0) return -1;
  if (family != AF_INET && family != AF_INET6) return errno = EAFNOSUPPORT, -1;
  int type = 0;
  if (GetOption(socket, Option::kType, &type) < 0) return -1;
  if (type != SOCK_STREAM && type != SOCK_DGRAM) return errno = EPROTOTYPE, -1;
  const int attached = StartDatagramRelay(socket, family == AF_INET ? Family::kInet : Family::kInet6, description,
      type == SOCK_STREAM, true);
  return attached > 0 ? 0 : attached < 0 ? -1 : (errno = EACCES, -1);
}
int AttachLocalRelay(Socket socket, const std::shared_ptr<SocketDescription>& description, bool attaching) {
  if (!binder_endpoint::UsesProtectedIpc()) return errno = EACCES, -1;
  loopback_relay::Request request; loopback_relay::SetLocalObject(&request, socket);
  auto client = loopback_relay::DatagramClient::Start(request,
      [](const auto& operation) { return binder_endpoint::OpenLoopbackRelay(operation); },
      [] { gesher::WakePollers(); },
#ifdef GESHER_FORK_LOCK
      &gesher::ThreadLeaving
#else
      nullptr
#endif
      );
  int error = client ? client->Ready() : WSAENOBUFS;
  bool mode = description->nonblocking.load();
  if (!error && !attaching && mode) error = client->Nonblocking(true, &mode);
  if (error) { if (client) client->Close(); return errno = ErrnoFromWsa(error), -1; }
  const auto state = client->State();
  if (!state.local_kind || state.local_kind > 3 || state.peer_pid <= 0) { client->Close(); return errno = EACCES, -1; }
  std::lock_guard lock(description->error_mutex);
  description->has_peer_credentials = true;
  description->peer_pid = state.peer_pid; description->peer_uid = state.peer_uid; description->peer_gid = state.peer_gid;
  description->unix_stream_pair.store(state.local_kind == 1);
  description->unix_datagram_pair.store(state.local_kind != 1);
  description->unix_seqpacket_pair.store(state.local_kind == 3);
  description->broker_stream.store(state.local_kind == 1);
  description->nonblocking.store(state.nonblocking); description->datagram_relay = std::move(client);
  return 0;
}
int DatagramConnect(const Address& address, const std::shared_ptr<SocketDescription>& description) {
  auto datagram = Datagram(description);
  if (!datagram) return errno = ENOTSOCK, -1;
  loopback_relay::Endpoint endpoint;
  if (address.family != Family::kUnspec && !RelayEndpoint(address, &endpoint)) return errno = EAFNOSUPPORT, -1;
  const bool stream = description->broker_stream.load();
  if (stream) {
    const auto state = datagram->State();
    if (state.connecting) return errno = EALREADY, -1;
    if (state.connected && endpoint.family) return errno = EISCONN, -1;
    std::lock_guard lock(description->error_mutex); description->connect_result = 0;
  }
  const int error = datagram->Connect(endpoint);
  description->nonblocking.store(datagram->State().nonblocking);
  RefreshRelay(description);
  if (stream && error == WSAEWOULDBLOCK) {
    if (description->nonblocking.load()) return errno = EINPROGRESS, -1;
    int result = -1, final_error = ENOTCONN;
    pthread_cleanup_push(ReleaseRetainedWait, &datagram);
    for (;;) {
      pthread_testcancel();
      const auto state = datagram->State();
      if (state.error) { final_error = ErrnoFromWsa(state.error); break; }
      if (!state.connecting) { if (state.connected) result = 0; break; }
      datagram->WaitForChange(state.revision, 10);
    }
    pthread_cleanup_pop(0);
    if (result < 0) errno = final_error;
    return result;
  }
  return error ? (errno = ErrnoFromWsa(error), -1) : 0;
}
int DatagramBind(const Address& address, const std::shared_ptr<SocketDescription>& description) {
  auto datagram = Datagram(description);
  if (!datagram) return errno = ENOTSOCK, -1;
  loopback_relay::Endpoint endpoint;
  if (!RelayEndpoint(address, &endpoint)) return errno = EAFNOSUPPORT, -1;
  const int error = datagram->Bind(endpoint);
  return error ? (errno = ErrnoFromWsa(error), -1) : 0;
}
int DatagramInterface(bool set, uint32_t* index, const std::shared_ptr<SocketDescription>& description) {
  auto datagram = Datagram(description);
  if (!datagram) return errno = ENOTSOCK, -1;
  const int error = datagram->Interface(set, index);
  return error ? (errno = ErrnoFromWsa(error), -1) : 0;
}
int RetainedListen(int backlog, const std::shared_ptr<SocketDescription>& description) {
  auto client = Datagram(description);
  if (!client || !description->broker_stream.load()) return errno = EOPNOTSUPP, -1;
  const int error = client->Listen(backlog);
  return error ? (errno = ErrnoFromWsa(error), -1) : 0;
}
Socket RetainedAccept(Socket socket, Address* peer, const std::shared_ptr<SocketDescription>& description) {
  auto client = Datagram(description);
  if (!client || !description->broker_stream.load()) return errno = EOPNOTSUPP, kInvalidSocket;
  const int family = SocketFamily(socket);
  if (family < 0) return kInvalidSocket;
  const Socket child = Open(family == AF_INET ? Family::kInet : Family::kInet6, Type::kStream, IPPROTO_TCP, false);
  if (child == kInvalidSocket) return child;
  int timeout = 0; GetOption(socket, Option::kRcvTimeo, &timeout);
  const ULONGLONG deadline = timeout > 0 ? GetTickCount64() + timeout : ~ULONGLONG{0};
  Socket result = kInvalidSocket; int final_error = EAGAIN;
  RetainedAcceptReferences references{&client, child};
  pthread_cleanup_push(ReleaseRetainedAccept, &references);
  for (;;) {
    pthread_testcancel();
    const auto state = client->State();
    loopback_relay::Endpoint accepted;
    const int error = client->Accept(child, &accepted);
    description->nonblocking.store(client->State().nonblocking);
    pthread_testcancel();
    if (!error) {
      if (RelayAddress(accepted, peer)) result = child;
      else final_error = errno;
      break;
    }
    if (error != WSAEWOULDBLOCK || description->nonblocking.load() || GetTickCount64() >= deadline) {
      final_error = ErrnoFromWsa(error); break;
    }
    client->WaitForChange(state.revision, 10);
  }
  pthread_cleanup_pop(0);
  if (result == kInvalidSocket) { Close(child); errno = final_error; }
  return result;
}
int RetainedLinger(bool set, bool* on, int* seconds, const std::shared_ptr<SocketDescription>& description) {
  auto client = Datagram(description);
  if (!client) return errno = ENOTSOCK, -1;
  const int error = client->Linger(set, on, seconds);
  return error ? (errno = ErrnoFromWsa(error), -1) : 0;
}
int RetainedNonblocking(bool set, bool* on, const std::shared_ptr<SocketDescription>& description) {
  auto client = Datagram(description);
  if (!client) return errno = ENOTSOCK, -1;
  const int error = client->Nonblocking(set, on);
  if (error) return errno = ErrnoFromWsa(error), -1;
  description->nonblocking.store(*on); return 0;
}
int RetainedPassCredentials(bool set, bool* on, const std::shared_ptr<SocketDescription>& description) {
  auto client = Datagram(description); if (!client) return errno = ENOTSOCK, -1;
  int32_t value = *on ? 1 : 0;
  const int error = client->Control(loopback_relay::DatagramOption::kPassCredentials, set, &value);
  if (error) return errno = ErrnoFromWsa(error), -1;
  *on = value != 0; description->pass_credentials.store(*on); return 0;
}
namespace {
struct DatagramIoReferences {
  std::shared_ptr<loopback_relay::DatagramClient>* client;
  std::vector<std::byte>* bytes;
  std::shared_ptr<SocketDescription>* description;
};
void ReleaseDatagramIo(void* raw) {
  auto& references = *static_cast<DatagramIoReferences*>(raw);
  references.client->reset(); std::vector<std::byte>().swap(*references.bytes); references.description->reset();
}
ptrdiff_t DatagramIoOwned(Socket socket, Buffer* buffers, size_t count, int flags, bool writing,
    const Address* to, Address* from, std::shared_ptr<SocketDescription>& description,
    bool dont_wait, int* result_flags, UnixCredentials* credentials = nullptr,
    RightsToken* received_rights = nullptr, const RightsToken* sent_rights = nullptr) {
  if (count > kMaxBuffers) return errno = EMSGSIZE, -1;
  const bool stream = description->broker_stream.load();
  const bool local = description->unix_datagram_pair.load() || description->unix_stream_pair.load() || description->unix_seqpacket_pair.load();
  if (received_rights) *received_rights = {};
  if (credentials) *credentials = {};
  if (!local && sent_rights && sent_rights->count) return errno = EOPNOTSUPP, -1;
  if (flags & ~(writing ? kMsgDontRoute : (kMsgPeek | kMsgTrunc | kMsgWaitAll | kMsgCmsgCloexec))) return errno = EOPNOTSUPP, -1;
  size_t requested = 0;
  for (size_t i = 0; i < count; ++i) {
    if (buffers[i].len > SIZE_MAX - requested) return errno = EINVAL, -1;
    requested += buffers[i].len;
  }
  const size_t payload_limit = local ? 425984 - 32 : 65535;
  if (writing && !stream && requested > payload_limit) return errno = EMSGSIZE, -1;
  auto client = Datagram(description);
  if (!client) return errno = ENOTSOCK, -1;
  // Both pooled connection peeks and the final nonblocking read of a
  // drained connection can avoid a synchronous broker transaction.
  // Use the same snapshot as poll; a later arrival wakes the poller. Never
  // short-circuit data, EOF, errors or a zero-length read.
  if (!writing && stream && !local && requested) {
    const auto state = client->State();
    if ((dont_wait || state.nonblocking) && state.connected && !state.connecting &&
        !state.error && !state.read_eof && !state.packets && !state.readable) {
      return errno = EAGAIN, -1;
    }
  }
  std::vector<std::byte> bytes(std::min(requested, payload_limit));
  if (writing) {
    size_t offset = 0;
    for (size_t i = 0; i < count && offset < bytes.size(); ++i) {
      const size_t size = std::min(buffers[i].len, bytes.size() - offset);
      if (size && !CopyFromUser(bytes.data() + offset, buffers[i].data, size)) return errno = EFAULT, -1;
      offset += size;
    }
  }
  loopback_relay::Endpoint target;
  if (to && !local && !RelayEndpoint(*to, &target)) return errno = EAFNOSUPPORT, -1;
  loopback_relay::LocalRights carried;
  if (sent_rights) { carried.value[0] = sent_rights->value[0]; carried.value[1] = sent_rights->value[1]; carried.count = sent_rights->count; }
  int timeout = 0;
  GetOption(socket, writing ? Option::kSndTimeo : Option::kRcvTimeo, &timeout);
  const ULONGLONG deadline = timeout > 0 ? GetTickCount64() + timeout : ~ULONGLONG{0};
  ptrdiff_t result = -1; int error = EAGAIN; size_t completed = 0;
  bool copy_failed = false;
  loopback_relay::LocalCredentials previous_sender;
  DatagramIoReferences references{&client, &bytes, &description};
  pthread_cleanup_push(ReleaseDatagramIo, &references);
  for (;;) {
    pthread_testcancel();
    const auto state = client->State();
    loopback_relay::DatagramPacket packet;
    size_t copied = 0, complete = 0;
    size_t sent = 0;
    const int status = writing ? (local ? client->SendLocal(bytes, &carried, &sent) : stream ? client->Write(bytes, &sent, (flags & kMsgDontRoute) != 0) :
        client->Send(bytes, to ? &target : nullptr, (flags & kMsgDontRoute) != 0))
        : client->Recv(std::span(bytes).first(std::min(bytes.size(), requested - completed)),
            &packet, &copied, &complete, (flags & kMsgPeek) != 0, local && received_rights != nullptr,
            local && completed && credentials && description->pass_credentials.load() ? &previous_sender : nullptr);
    description->nonblocking.store(client->State().nonblocking);
    if (!status) {
      if (writing) result = static_cast<ptrdiff_t>(stream || local ? sent : requested);
      else {
        if (local) {
          if (received_rights) {
            received_rights->value[0] = packet.rights.value[0]; received_rights->value[1] = packet.rights.value[1];
            received_rights->count = packet.rights.count;
            received_rights->carrier = socket;
          }
        }
        size_t offset = 0, skip = completed;
        for (size_t i = 0; i < count && offset < copied; ++i) {
          if (skip >= buffers[i].len) { skip -= buffers[i].len; continue; }
          const auto part = std::min(buffers[i].len - skip, copied - offset);
          if (!CopyToUser(static_cast<std::byte*>(buffers[i].data) + skip, bytes.data() + offset, part)) { error = EFAULT; break; }
          offset += part; skip = 0;
        }
        if (offset != copied) { copy_failed = true; break; }
        if (local && packet.sender.pid > 0) {
          previous_sender = packet.sender;
          if (credentials) *credentials = {packet.sender.pid, packet.sender.uid, packet.sender.gid};
        }
        if (from && packet.peer.family && !RelayAddress(packet.peer, from)) { error = errno; break; }
        if (result_flags) *result_flags = complete > copied ? kMsgTrunc : 0;
        if (t_packet_info && !stream) {
          t_packet_info->valid = false;
          const auto* ip = packet.local.address;
          const bool mapped = packet.local.family == 6 &&
              std::all_of(ip, ip + 10, [](uint8_t value) { return !value; }) && ip[10] == 255 && ip[11] == 255;
          if (packet.local.family == 4 || mapped) {
            t_packet_info->valid = true; t_packet_info->ifindex = packet.interface_index;
            std::memcpy(t_packet_info->address, ip + (mapped ? 12 : 0), 4);
            std::memcpy(t_packet_info->local, t_packet_info->address, 4);
          }
        }
        completed += copied;
        result = static_cast<ptrdiff_t>(stream ? completed : (flags & kMsgTrunc) ? complete : copied);
        if (stream && !packet.boundary && copied && completed < requested && (flags & kMsgWaitAll) &&
            !(flags & kMsgPeek) && !dont_wait && !description->nonblocking.load()) continue;
      }
      break;
    }
    error = ErrnoFromWsa(status);
    if (status != WSAEWOULDBLOCK || dont_wait || description->nonblocking.load() || GetTickCount64() >= deadline) {
      if (stream && completed) result = static_cast<ptrdiff_t>(completed);
      break;
    }
    client->WaitForChange(state.revision, 10);
  }
  pthread_cleanup_pop(0);
  if ((result < 0 || copy_failed) && received_rights && received_rights->count) {
    // The broker has delivered this message, but copying its payload failed.
    // Release its actual ancillary group instead of stranding it until close.
    if (flags & kMsgPeek) gesher::PeekRights(*received_rights, nullptr, false);
    else gesher::ClaimRights(*received_rights, nullptr);
    *received_rights = {};
  }
  if (result < 0) errno = error;
  return result;
}
}  // namespace
