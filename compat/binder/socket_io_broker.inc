// Broker-owned native socket attempts.  The endpoint gate and the registry
// lock cover both the native call and its descriptor/position commit.  A lost
// pipe reply cannot turn a deposited descriptor into a later write's control
// data, and a caller dying cannot strand accounting after its native I/O.

constexpr uint32_t kIoMsgOob = 1u, kIoMsgPeek = 2u, kIoMsgDontRoute = 4u;
constexpr uint32_t kIoMsgWaitAll = 8u, kIoMsgTrunc = 16u, kIoMsgCmsgCloexec = 32u;
constexpr uint32_t kIoMsgControlTrunc = 64u;
constexpr size_t kSocketIoMaximum = 4u * 1024u * 1024u;
constexpr size_t kSocketIoDatagramMaximum = 65507;
constexpr size_t kSocketIoRecordMaximum = 425984 - 32;

struct SocketIoBuffer { ULONG length; char* data; };
struct SocketIoNative {
  int (WINAPI* send)(uintptr_t, SocketIoBuffer*, DWORD, DWORD*, DWORD, void*, void*) = nullptr;
  int (WINAPI* recv)(uintptr_t, SocketIoBuffer*, DWORD, DWORD*, DWORD*, void*, void*) = nullptr;
  int (WINAPI* shutdown)(uintptr_t, int) = nullptr;
};

const SocketIoNative& SocketIoApi() {
  static const SocketIoNative api = [] {
    SocketIoNative value;
    HMODULE module = LoadLibraryW(L"ws2_32.dll");
    if (!module) return value;
    value.send = reinterpret_cast<decltype(value.send)>(
        reinterpret_cast<void*>(GetProcAddress(module, "WSASend")));
    value.recv = reinterpret_cast<decltype(value.recv)>(
        reinterpret_cast<void*>(GetProcAddress(module, "WSARecv")));
    value.shutdown = reinterpret_cast<decltype(value.shutdown)>(
        reinterpret_cast<void*>(GetProcAddress(module, "shutdown")));
    return value;
  }();
  return api;
}

int32_t SocketIoError() {
  const int value = Winsock().error();
  if (value == 10040) return -EMSGSIZE;
  if (value == 10052) return -ENETRESET;
  return SocketError(value);
}

int64_t SocketIoSendNative(HANDLE socket, const void* bytes, size_t length, uint32_t flags = 0) {
  const auto call = SocketIoApi().send;
  if (!call) return -EOPNOTSUPP;
  SocketIoBuffer buffer{static_cast<ULONG>(length), const_cast<char*>(static_cast<const char*>(bytes))};
  DWORD sent = 0;
  const DWORD native_flags = flags & (kIoMsgOob | kIoMsgDontRoute);
  if (call(reinterpret_cast<uintptr_t>(socket), &buffer, 1, &sent, native_flags, nullptr, nullptr) != 0)
    return SocketIoError();
  return sent <= length ? static_cast<int64_t>(sent) : -EIO;
}

int64_t SocketIoRecvNative(HANDLE socket, void* bytes, size_t length, uint32_t flags = 0) {
  const auto call = SocketIoApi().recv;
  if (!call) return -EOPNOTSUPP;
  SocketIoBuffer buffer{static_cast<ULONG>(length), static_cast<char*>(bytes)};
  DWORD received = 0, native_flags = flags & (kIoMsgOob | kIoMsgPeek);
  // MSG_WAITALL is a logical caller loop.  Every broker attempt is bounded
  // and nonblocking while it owns the endpoint and registry locks.
  if (call(reinterpret_cast<uintptr_t>(socket), &buffer, 1, &received, &native_flags, nullptr, nullptr) != 0)
    return SocketIoError();
  return received <= length ? static_cast<int64_t>(received) : -EIO;
}

bool SocketIoAvailable(HANDLE socket, unsigned long* available) {
  *available = 0;
  return Winsock().ioctl(reinterpret_cast<uintptr_t>(socket), static_cast<long>(0x4004667f), available) == 0;
}

bool SocketIoPeerGone(HANDLE socket) {
  BrokerPollFd poll{reinterpret_cast<uintptr_t>(socket), kPollWrNorm, 0};
  return Winsock().poll(&poll, 1, 0) > 0 && (poll.revents & (kPollErr | 0x0002)) != 0;
}

struct SocketIoDatagramHeader {
  uint32_t magic;
  uint16_t version, size;
  int32_t pid;
  uint32_t uid, gid, descriptors;
};
struct SocketIoRecordHeader : SocketIoDatagramHeader { uint32_t payload, kind; };
static_assert(sizeof(SocketIoDatagramHeader) == 24, "datagram frame");
static_assert(sizeof(SocketIoRecordHeader) == 32, "seqpacket frame");
constexpr uint32_t kSocketIoDatagramMagic = 0x58554747;
constexpr uint32_t kSocketIoRecordMagic = 0x51534747;

struct SocketIoEntry { uint64_t native, metadata, shared; uint32_t kind; };
struct SocketIoRequest {
  uint64_t native = 0, section = 0, gate = 0, limit = 0;
  uint32_t flags = 0, uid = 0, gid = 0, capacity = 0;
  int32_t how = 0;
  const uint8_t* payload = nullptr;
  uint32_t length = 0;
  std::vector<SocketIoEntry> entries;
};

bool ParseSocketIo(uint32_t op, In& req, SocketIoRequest* request) {
  if (!req.Get(&request->native) || !req.Get(&request->section) || !req.Get(&request->gate)) return false;
  if (op == wire::kSocketSend) {
    uint32_t count;
    if (!req.Get(&request->limit) || !req.Get(&request->flags) || !req.Get(&request->uid) ||
        !req.Get(&request->gid) || !req.Get(&count) || count > wire::kRightsMaxPerMessage) return false;
    request->entries.resize(count);
    for (auto& entry : request->entries) {
      if (!req.Get(&entry.native) || !req.Get(&entry.metadata) || !req.Get(&entry.shared) ||
          !req.Get(&entry.kind)) return false;
    }
    if (!req.Get(&request->length) || request->length > kSocketIoMaximum ||
        static_cast<size_t>(req.end - req.p) != request->length) return false;
    request->payload = req.p;
    req.p += request->length;
  } else if (op == wire::kSocketRecv) {
    if (!req.Get(&request->flags) || !req.Get(&request->capacity) || request->capacity > kSocketIoMaximum)
      return false;
  } else if (op == wire::kSocketShutdown) {
    if (!req.Get(&request->how)) return false;
  } else {
    return false;
  }
  return req.p == req.end;
}

struct SocketIoEndpoint {
  std::shared_ptr<ImportedSocket> socket;
  std::shared_ptr<NamedConnection> connection;
  int side = 0;
  uint32_t Local() const { return connection->slot[side]; }
  uint32_t Peer() const { return connection->slot[1 - side]; }
  uint64_t SendingQueue() const { return QueueOf(Peer(), Local()); }
  uint64_t ReceivingQueue() const { return QueueOf(Local(), Peer()); }
};

// Authenticate the retained native handle itself.  Checking a second lookup
// of the caller's numeric handle would permit handle reuse between import and
// validation to authorize a different socket.
int32_t AuthenticateSocketIo(SocketIoEndpoint* endpoint) {
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    auto known = g_endpoint_connections.find(endpoint->socket->view->Id());
    if (known == g_endpoint_connections.end()) return -EOPNOTSUPP;
    endpoint->connection = known->second;
    endpoint->side = known->second->endpoint[0] == endpoint->socket->observer ? 0 : 1;
    if (known->second->endpoint[endpoint->side] != endpoint->socket->observer) return -EPERM;
    if (known->second->retired[endpoint->side]) return -EPIPE;
    if (socket_shared::Read(&endpoint->socket->view->Data()->phase) !=
        static_cast<uint64_t>(socket_shared::Phase::kConnected)) return -EINPROGRESS;
  }
  const auto& connection = endpoint->connection;
  const uintptr_t native = reinterpret_cast<uintptr_t>(endpoint->socket->handles.native);
  if (connection->pair) {
    return CheckPairEnd(GetCurrentProcess(), native, connection->ports[endpoint->side],
                        connection->ports[1 - endpoint->side], connection->datagram && !connection->seqpacket ? 2 : 1);
  }
  int side = -1;
  std::string hidden, server;
  const int32_t status = ReadNamedEnd(GetCurrentProcess(), native, &side, &hidden, &server);
  if (status) return status == -EOPNOTSUPP ? -EPERM : status;
  const std::string& native_server = side == 0 && !connection->client_server.empty()
                                       ? connection->client_server : connection->server;
  return side == endpoint->side && hidden == connection->hidden && server == native_server ? 0 : -EPERM;
}

int32_t ImportSocketIoRights(HANDLE client, const SocketIoRequest& request, RightsGroup* group) {
  for (const auto& entry : request.entries) {
    if (!entry.native || entry.native > UINTPTR_MAX || entry.shared > UINTPTR_MAX ||
        (entry.kind == wire::kSocketFileDescription
           ? (entry.shared ? !entry.metadata || entry.metadata > UINTPTR_MAX : (entry.metadata & 1) == 0)
           : entry.kind == wire::kNativeFenceFileDescription
           ? entry.shared != 0 || entry.metadata != wire::kCompletedNativeFenceMetadata
           : entry.kind > 2 || entry.shared == 0 || entry.metadata != 0)) return -EINVAL;
    if (entry.kind == wire::kSocketFileDescription && entry.shared) {
      ImportedSocket socket;
      if (!ImportSocket(client, entry.native, entry.shared, entry.metadata, &socket)) return -EBADF;
      group->entries.push_back({socket.handles.native, reinterpret_cast<uintptr_t>(socket.handles.gate),
                                socket.handles.section, entry.kind, socket.view->Id()});
      socket.handles = {};
    } else {
      HANDLE native = nullptr, shared = nullptr;
      if (entry.shared && !DuplicateHandle(client, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.shared)),
                                           GetCurrentProcess(), &shared, 0, FALSE, DUPLICATE_SAME_ACCESS)) return -EBADF;
      if (!DuplicateHandle(client, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.native)), GetCurrentProcess(),
                           &native, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        if (shared) CloseHandle(shared);
        return -EBADF;
      }
      group->entries.push_back({native, entry.metadata, shared, entry.kind});
    }
  }
  return 0;
}

// Unpublished entries are not in the in-flight counters.
void DiscardSocketIoImports(RightsGroup* group) {
  for (const auto& entry : group->entries) CloseRightsEntry(entry);
  group->entries.clear();
}

// g_rights_lock held.  Publication is immediately followed by one native
// attempt under the same lock.  Other reads cannot observe a tentative group.
int32_t PublishSocketIoRights(const std::shared_ptr<RightsGroup>& group, uint64_t limit) {
  if (group->entries.empty()) return 0;
  auto sender = g_rights_sender_in_flight.find(group->sender);
  if (sender != g_rights_sender_in_flight.end() && sender->second > limit) return -ETOOMANYREFS;
  if (group->entries.size() > wire::kRightsMaxInFlight - g_rights_in_flight) return -ETOOMANYREFS;
  if (QueueRetired(group->queue)) return -EPIPE;
  if (g_rights_groups.count({group->token[0], group->token[1]})) return -EIO;
  group->deposit = g_rights_deposits++;
  g_rights_groups.emplace(std::make_pair(group->token[0], group->token[1]), group);
  g_rights_queues[group->queue].push_back(group);
  g_rights_in_flight += static_cast<uint32_t>(group->entries.size());
  g_rights_sender_in_flight[group->sender] += group->entries.size();
  return 0;
}

void UnlinkSocketIoRights(const std::shared_ptr<RightsGroup>& group) {
  g_rights_groups.erase({group->token[0], group->token[1]});
  auto found = g_rights_queues.find(group->queue);
  if (found != g_rights_queues.end()) {
    auto& groups = found->second;
    groups.erase(std::remove(groups.begin(), groups.end(), group), groups.end());
    if (groups.empty()) g_rights_queues.erase(found);
  }
  RefreshDoorbell(group->queue);
}

void CancelSocketIoRights(const std::shared_ptr<RightsGroup>& group) {
  if (!group || group->entries.empty()) return;
  UnlinkSocketIoRights(group);
  CloseRightsGroup(group.get());
}

void AdvanceSocketIo(const SocketIoEndpoint& endpoint, bool sending, uint64_t count) {
  auto* state = endpoint.socket->view->Data();
  socket_shared::Add(sending ? &state->sent : &state->received, count);
  if (g_stream_positions) InterlockedAdd64(reinterpret_cast<volatile LONG64*>(
      sending ? &g_stream_positions[endpoint.Local()].sent : &g_stream_positions[endpoint.Local()].received),
      static_cast<LONG64>(count));
}

bool SocketIoInputPending(const SocketIoEndpoint& endpoint) {
  if (endpoint.connection->datagram) {
    return endpoint.connection->records_received[endpoint.side] <
           endpoint.connection->records_sent[1 - endpoint.side];
  }
  const auto peer = endpoint.connection->endpoint[1 - endpoint.side];
  return peer && socket_shared::Read(&endpoint.socket->view->Data()->received) <
                     socket_shared::Read(&peer->view->Data()->sent);
}

// Linux SHUT_RD rejects future peer sends but keeps already accepted input.
// Windows' SD_RECEIVE cannot be applied until that input is consumed.  The
// shared flag enforces the shutdown immediately across every managed alias;
// the corresponding native half-close follows the last accepted byte/record.
int32_t CompleteSocketIoReadShutdown(const SocketIoEndpoint& endpoint) {
  const uint64_t flags = socket_shared::Read(&endpoint.socket->view->Data()->io_flags);
  if (!(flags & socket_shared::kReadShutdown) || (flags & socket_shared::kNativeReadShutdown) ||
      SocketIoInputPending(endpoint)) return 0;
  if (!SocketIoApi().shutdown) return -EOPNOTSUPP;
  if (SocketIoApi().shutdown(reinterpret_cast<uintptr_t>(endpoint.socket->handles.native), 0) != 0)
    return SocketIoError();
  socket_shared::ChangeBits(&endpoint.socket->view->Data()->io_flags, 0, socket_shared::kNativeReadShutdown);
  return 0;
}

struct SocketIoResult {
  int32_t status = 0;
  int64_t result = -1;
  uint32_t flags = 0;
  int32_t pid = 0;
  uint32_t uid = 0, gid = 0;
  std::vector<uint8_t> payload;
  std::vector<std::shared_ptr<RightsGroup>> groups;
};

void ReplySocketIoReceive(SocketIoResult* result, bool peek, RightsDeliverySession* deliveries, WireReply* reply) {
  uint32_t count = 0;
  if (!result->status) for (const auto& group : result->groups) count += static_cast<uint32_t>(group->entries.size());
  const uint64_t delivery = count ? deliveries->Begin() : 0;
  reply->Put<int32_t>(result->status);
  reply->Put<int64_t>(result->status ? -1 : result->result);
  reply->Put<uint32_t>(result->status ? 0 : result->flags);
  reply->Put<int32_t>(result->status ? 0 : result->pid);
  reply->Put<uint32_t>(result->status ? 0 : result->uid);
  reply->Put<uint32_t>(result->status ? 0 : result->gid);
  reply->Put<uint64_t>(delivery);
  reply->Put<uint32_t>(count);
  if (!result->status) for (const auto& group : result->groups) {
    if (!peek) UnlinkSocketIoRights(group);
    DeliverRights(deliveries, delivery, group.get(), reply, !peek);
  }
  reply->Put<uint32_t>(result->status ? 0 : static_cast<uint32_t>(result->payload.size()));
  if (!result->status) reply->Write(result->payload.data(), result->payload.size());
}

// STREAM: use the canonical positions, never a caller-supplied position.
// The first byte carries the descriptors.  A short successful send commits
// exactly its byte count; failure removes the tentative group before unlock.
SocketIoResult SendSocketIoStream(const SocketIoEndpoint& endpoint, const SocketIoRequest& request,
                                 const std::shared_ptr<RightsGroup>& group) {
  SocketIoResult result;
  if (request.length == 0) { result.result = 0; return result; }
  group->position = socket_shared::Read(&endpoint.socket->view->Data()->sent);
  group->length = request.length;
  if (const int32_t status = PublishSocketIoRights(group, request.limit)) { result.status = status; return result; }
  const int64_t sent = SocketIoSendNative(endpoint.socket->handles.native, request.payload, request.length, request.flags);
  if (sent <= 0) {
    CancelSocketIoRights(group);
    result.status = sent < 0 ? static_cast<int32_t>(sent) : -EAGAIN;
    return result;
  }
  group->length = static_cast<uint64_t>(sent);
  AdvanceSocketIo(endpoint, true, static_cast<uint64_t>(sent));
  if (!group->entries.empty()) RefreshDoorbell(group->queue);
  result.result = sent;
  return result;
}

SocketIoResult ReceiveSocketIoStream(const SocketIoEndpoint& endpoint, const SocketIoRequest& request) {
  SocketIoResult result;
  if (request.capacity == 0) { result.result = 0; return result; }
  const bool peek = (request.flags & kIoMsgPeek) != 0;
  const uint64_t position = socket_shared::Read(&endpoint.socket->view->Data()->received);
  unsigned long available = 0;
  if (!SocketIoAvailable(endpoint.socket->handles.native, &available)) {
    result.status = SocketIoError(); return result;
  }
  size_t limit = available ? std::min<size_t>(request.capacity, available) : 1;
  std::shared_ptr<RightsGroup> first;
  auto queue = g_rights_queues.find(endpoint.ReceivingQueue());
  if (queue != g_rights_queues.end()) for (const auto& group : queue->second) {
    if (!first || group->position < first->position) first = group;
  }
  if (first && first->position < position + limit) {
    uint64_t end = first->position + first->length;
    for (const auto& group : queue->second)
      if (group != first && group->position > first->position && group->position < end) end = group->position;
    if (end > position) limit = std::min<uint64_t>(limit, end - position);
  }
  result.payload.resize(limit);
  const int64_t received = SocketIoRecvNative(endpoint.socket->handles.native, result.payload.data(), limit, request.flags);
  if (received < 0) { result.status = static_cast<int32_t>(received); result.payload.clear(); return result; }
  result.payload.resize(static_cast<size_t>(received));
  result.result = received;
  if (received > 0) {
    if (!peek) AdvanceSocketIo(endpoint, false, static_cast<uint64_t>(received));
    if (first && first->position < position + static_cast<uint64_t>(received)) {
      result.groups.push_back(first);
      result.flags |= wire::kSocketIoBoundary;
    }
  }
  return result;
}

void CaptureSocketIoRights(const SocketIoEndpoint& endpoint, const uint64_t token[2], uint32_t count,
                           SocketIoResult* result) {
  if (!count) return;
  auto found = g_rights_groups.find({token[0], token[1]});
  if (found == g_rights_groups.end() || found->second->queue != endpoint.ReceivingQueue() ||
      found->second->entries.size() != count) {
    result->flags |= kIoMsgControlTrunc;
    return;
  }
  result->groups.push_back(found->second);
}

std::vector<uint8_t> FrameSocketIo(const SocketIoRequest& request, ULONG pid, bool seqpacket,
                                  const RightsGroup& group) {
  const size_t base = seqpacket ? sizeof(SocketIoRecordHeader) : sizeof(SocketIoDatagramHeader);
  const size_t header_size = base + (group.entries.empty() ? 0 : sizeof(group.token));
  std::vector<uint8_t> record(header_size + request.length);
  SocketIoRecordHeader header{};
  header.magic = seqpacket ? kSocketIoRecordMagic : kSocketIoDatagramMagic;
  header.version = 1;
  header.size = static_cast<uint16_t>(header_size);
  header.pid = static_cast<int32_t>(pid);
  header.uid = request.uid;
  header.gid = request.gid;
  header.descriptors = static_cast<uint32_t>(group.entries.size());
  header.payload = request.length;
  memcpy(record.data(), &header, base);
  if (!group.entries.empty()) memcpy(record.data() + base, group.token, sizeof(group.token));
  if (request.length) memcpy(record.data() + header_size, request.payload, request.length);
  return record;
}

SocketIoResult SendSocketIoDatagram(const SocketIoEndpoint& endpoint, const SocketIoRequest& request,
                                   ULONG pid, const std::shared_ptr<RightsGroup>& group) {
  SocketIoResult result;
  if (request.flags & kIoMsgOob) { result.status = -EOPNOTSUPP; return result; }
  const size_t header_size = sizeof(SocketIoDatagramHeader) + (group->entries.empty() ? 0 : sizeof(group->token));
  if (request.length > kSocketIoDatagramMaximum - header_size) { result.status = -EMSGSIZE; return result; }
  const auto record = FrameSocketIo(request, pid, false, *group);
  group->position = socket_shared::Read(&endpoint.socket->view->Data()->sent);
  group->length = request.length;
  if (const int32_t status = PublishSocketIoRights(group, request.limit)) { result.status = status; return result; }
  const int64_t sent = SocketIoSendNative(endpoint.socket->handles.native, record.data(), record.size(), request.flags);
  if (sent != static_cast<int64_t>(record.size())) {
    CancelSocketIoRights(group);
    result.status = sent < 0 ? static_cast<int32_t>(sent) : -EIO;
    return result;
  }
  AdvanceSocketIo(endpoint, true, request.length);
  ++endpoint.connection->records_sent[endpoint.side];
  if (!group->entries.empty()) RefreshDoorbell(group->queue);
  result.result = request.length;
  return result;
}

SocketIoResult ReceiveSocketIoDatagram(const SocketIoEndpoint& endpoint, const SocketIoRequest& request) {
  SocketIoResult result;
  if (request.flags & kIoMsgOob) { result.status = -EOPNOTSUPP; return result; }
  std::vector<uint8_t> record(65536);
  const int64_t received = SocketIoRecvNative(endpoint.socket->handles.native, record.data(), record.size(), request.flags);
  if (received < 0) { result.status = static_cast<int32_t>(received); return result; }
  if (received < static_cast<int64_t>(sizeof(SocketIoDatagramHeader))) { result.status = -EIO; return result; }
  SocketIoDatagramHeader header;
  memcpy(&header, record.data(), sizeof(header));
  const size_t header_size = sizeof(header) + (header.descriptors ? 2 * sizeof(uint64_t) : 0);
  if (header.magic != kSocketIoDatagramMagic || header.version != 1 || header.size != header_size ||
      header.descriptors > wire::kRightsMaxPerMessage || header_size > static_cast<size_t>(received)) {
    result.status = -EIO; return result;
  }
  const size_t length = static_cast<size_t>(received) - header_size;
  const size_t copied = std::min<size_t>(length, request.capacity);
  result.payload.assign(record.begin() + header_size, record.begin() + header_size + copied);
  result.result = (request.flags & kIoMsgTrunc) ? length : copied;
  result.flags = wire::kSocketIoBoundary | (copied < length ? kIoMsgTrunc : 0);
  result.pid = header.pid;
  result.uid = header.uid;
  result.gid = header.gid;
  if (header.descriptors) {
    uint64_t token[2];
    const auto token_bytes = std::span<const uint8_t>(record.data(), static_cast<size_t>(received))
                                 .subspan(sizeof(header), sizeof(token));
    memcpy(token, token_bytes.data(), token_bytes.size());
    CaptureSocketIoRights(endpoint, token, header.descriptors, &result);
  }
  if (!(request.flags & kIoMsgPeek)) {
    AdvanceSocketIo(endpoint, false, length);
    ++endpoint.connection->records_received[endpoint.side];
  }
  return result;
}

// A committed seqpacket tail belongs to the broker, including its native
// handle and ownership capability.  It is never a caller-private buffer.
struct SocketIoRecordState {
  SocketIoEndpoint endpoint;
  std::vector<uint8_t> tail;
  size_t at = 0;
  std::shared_ptr<RightsGroup> group;
  bool shutdown_send = false;
  bool unread_seen = false;
};
std::map<socket_shared::Identity, std::shared_ptr<SocketIoRecordState>> g_socket_io_records;

void ChangeSocketIoFlags(const std::shared_ptr<socket_shared::View>& view, uint64_t clear, uint64_t set) {
  socket_shared::ChangeBits(&view->Data()->io_flags, clear, set);
}

std::shared_ptr<SocketIoRecordState> TrackSocketIo(const SocketIoEndpoint& endpoint) {
  auto known = g_socket_io_records.find(endpoint.socket->view->Id());
  if (known != g_socket_io_records.end()) return known->second;
  auto record = std::make_shared<SocketIoRecordState>();
  record->endpoint = endpoint;
  g_socket_io_records.emplace(endpoint.socket->view->Id(), record);
  ++g_socket_io_internal[endpoint.socket->view->Id()];
  return record;
}

// Pair registration installs both protocol owners before publishing the
// caller's descriptors.  These capabilities are counted as internal owners;
// they do not keep an otherwise unreachable endpoint or descriptor cycle live.
bool TrackSocketIo(ImportedSocket& source, const std::shared_ptr<NamedConnection>& connection, int side) {
  SocketIoEndpoint endpoint;
  endpoint.connection = connection;
  endpoint.side = side;
  endpoint.socket = std::make_shared<ImportedSocket>();
  if (!ImportSocket(GetCurrentProcess(), reinterpret_cast<uintptr_t>(source.handles.native),
                     reinterpret_cast<uintptr_t>(source.handles.section), reinterpret_cast<uintptr_t>(source.handles.gate),
                     endpoint.socket.get())) return false;
  socket_shared::Gate gate(endpoint.socket->view, 0);
  if (gate.Error() != ERROR_SUCCESS) return false;
  std::lock_guard<std::mutex> lock(g_rights_lock);
  if (!connection->seqpacket || connection->endpoint[side] != source.observer || connection->retired[side]) return false;
  TrackSocketIo(endpoint);
  return true;
}

void DropSocketIoTail(SocketIoRecordState* record, bool cancel) {
  if (cancel) CancelSocketIoRights(record->group);
  record->tail.clear();
  record->at = 0;
  record->group.reset();
  ChangeSocketIoFlags(record->endpoint.socket->view, socket_shared::kTailPending, 0);
  auto peer = record->endpoint.connection->endpoint[1 - record->endpoint.side];
  if (peer) {
    auto found = g_socket_io_edges.find(peer->view->Id());
    if (found != g_socket_io_edges.end()) {
      auto& edges = found->second;
      const auto id = record->endpoint.socket->view->Id();
      edges.erase(std::remove(edges.begin(), edges.end(), id), edges.end());
      if (edges.empty()) g_socket_io_edges.erase(found);
    }
  }
}

int32_t FlushSocketIoTail(SocketIoRecordState* record) {
  const auto& endpoint = record->endpoint;
  if (!record->tail.empty() && endpoint.connection->retired[1 - endpoint.side]) {
    DropSocketIoTail(record, true);
    return -EPIPE;
  }
  if (record->at < record->tail.size()) {
    const int64_t sent = SocketIoSendNative(endpoint.socket->handles.native, record->tail.data() + record->at,
                                           record->tail.size() - record->at);
    if (sent < 0) {
      if (sent == -EAGAIN) return -EAGAIN;
      // An incomplete record cannot be retried as a new record.  End the
      // native sending direction and report one pending reset at the peer,
      // retaining complete records that preceded this failed tail.
      if (SocketIoApi().shutdown)
        SocketIoApi().shutdown(reinterpret_cast<uintptr_t>(endpoint.socket->handles.native), 1);
      ChangeSocketIoFlags(endpoint.socket->view, 0, socket_shared::kWriteShutdown);
      const auto peer = endpoint.connection->endpoint[1 - endpoint.side];
      if (peer) ChangeSocketIoFlags(peer->view, 0, socket_shared::kResetPending | socket_shared::kPeerEof);
      record->shutdown_send = false;
      DropSocketIoTail(record, true);
      return -EPIPE;
    }
    record->at += static_cast<size_t>(sent);
    if (record->at != record->tail.size()) return -EAGAIN;
  }
  if (record->shutdown_send) {
    if (!SocketIoApi().shutdown) return -EOPNOTSUPP;
    if (SocketIoApi().shutdown(reinterpret_cast<uintptr_t>(endpoint.socket->handles.native), 1) != 0)
      return SocketIoError();
    record->shutdown_send = false;
    const auto peer = endpoint.connection->endpoint[1 - endpoint.side];
    if (peer) ChangeSocketIoFlags(peer->view, 0, socket_shared::kPeerEof);
  }
  // For a queued shutdown, the native FIN is committed before the tail's
  // ownership edge is removed.  Collection cannot close this protocol owner
  // in the gap between completing bytes and ending their native direction.
  if (!record->tail.empty()) DropSocketIoTail(record, false);
  return 0;
}

SocketIoResult SendSocketIoRecord(const SocketIoEndpoint& endpoint, const SocketIoRequest& request,
                                 ULONG pid, const std::shared_ptr<RightsGroup>& group) {
  SocketIoResult result;
  if (request.flags & kIoMsgOob) { result.status = -EOPNOTSUPP; return result; }
  const uint64_t state = socket_shared::Read(&endpoint.socket->view->Data()->io_flags);
  if ((state & (socket_shared::kWriteShutdown | socket_shared::kResetPending | socket_shared::kResetConsumed)) ||
      endpoint.connection->retired[1 - endpoint.side]) { result.status = -EPIPE; return result; }
  int send_buffer = 0, option_length = sizeof(send_buffer);
  if (Winsock().getopt(reinterpret_cast<uintptr_t>(endpoint.socket->handles.native), 0xffff, 0x1001,
                       reinterpret_cast<char*>(&send_buffer), &option_length) != 0) {
    result.status = SocketIoError(); return result;
  }
  const size_t limit = send_buffer > 32 ? std::min<size_t>(send_buffer - 32, kSocketIoRecordMaximum) : 0;
  if (request.length > limit) { result.status = -EMSGSIZE; return result; }
  const auto pending = TrackSocketIo(endpoint);
  if (const int32_t status = FlushSocketIoTail(pending.get())) { result.status = status; return result; }
  auto record = FrameSocketIo(request, pid, true, *group);
  group->position = socket_shared::Read(&endpoint.socket->view->Data()->sent);
  group->length = request.length;
  if (const int32_t status = PublishSocketIoRights(group, request.limit)) { result.status = status; return result; }
  const int64_t sent = SocketIoSendNative(endpoint.socket->handles.native, record.data(), record.size());
  if (sent <= 0) {
    CancelSocketIoRights(group);
    result.status = sent < 0 ? static_cast<int32_t>(sent) : -EAGAIN;
    if (result.status == -ECONNRESET || result.status == -ECONNABORTED || result.status == -ENETRESET ||
        result.status == -ENOTCONN) result.status = -EPIPE;
    return result;
  }
  if (static_cast<size_t>(sent) != record.size()) {
    pending->tail = std::move(record);
    pending->at = static_cast<size_t>(sent);
    pending->group = group->entries.empty() ? nullptr : group;
    ChangeSocketIoFlags(endpoint.socket->view, 0, socket_shared::kTailPending);
    const auto peer = endpoint.connection->endpoint[1 - endpoint.side];
    if (peer) g_socket_io_edges[peer->view->Id()].push_back(endpoint.socket->view->Id());
  }
  AdvanceSocketIo(endpoint, true, request.length);
  ++endpoint.connection->records_sent[endpoint.side];
  if (!group->entries.empty()) RefreshDoorbell(group->queue);
  result.result = request.length;
  return result;
}

bool ValidSocketIoRecord(const SocketIoRecordHeader& header) {
  const size_t size = sizeof(header) + (header.descriptors ? 2 * sizeof(uint64_t) : 0);
  return header.magic == kSocketIoRecordMagic && header.version == 1 && header.size == size &&
         header.descriptors <= wire::kRightsMaxPerMessage && header.payload <= kSocketIoRecordMaximum &&
         (header.kind == 0 || ((header.kind == 1 || header.kind == 2) && !header.payload && !header.descriptors));
}

SocketIoResult ResetSocketIoRecord(const SocketIoEndpoint& endpoint) {
  SocketIoResult result;
  const uint64_t flags = socket_shared::Read(&endpoint.socket->view->Data()->io_flags);
  if (flags & socket_shared::kResetConsumed) { result.result = 0; return result; }
  ChangeSocketIoFlags(endpoint.socket->view, socket_shared::kResetPending,
                      socket_shared::kResetConsumed | socket_shared::kPeerEof);
  result.status = -ECONNRESET;
  return result;
}

SocketIoResult ReceiveSocketIoRecord(const SocketIoEndpoint& endpoint, const SocketIoRequest& request) {
  SocketIoResult result;
  if (request.flags & kIoMsgOob) { result.status = -EOPNOTSUPP; return result; }
  const uint64_t state = socket_shared::Read(&endpoint.socket->view->Data()->io_flags);
  // An unread close reports the pending error once, before intact records
  // already in the native receive queue.  Consuming the error does not drain
  // those records or discard their descriptors.
  if (state & socket_shared::kResetPending) return ResetSocketIoRecord(endpoint);
  uint8_t head[sizeof(SocketIoRecordHeader) + 2 * sizeof(uint64_t)];
  const int64_t first = SocketIoRecvNative(endpoint.socket->handles.native, head, sizeof(head), kIoMsgPeek);
  if (first < 0) {
    if (first == -ECONNRESET || first == -ECONNABORTED || first == -ENETRESET) return ResetSocketIoRecord(endpoint);
    result.status = static_cast<int32_t>(first); return result;
  }
  if (first == 0) {
    ChangeSocketIoFlags(endpoint.socket->view, 0, socket_shared::kPeerEof);
    result.result = 0; return result;
  }
  if (first < static_cast<int64_t>(sizeof(SocketIoRecordHeader))) {
    if (SocketIoPeerGone(endpoint.socket->handles.native)) return ResetSocketIoRecord(endpoint);
    result.status = -EAGAIN; return result;
  }
  SocketIoRecordHeader header;
  memcpy(&header, head, sizeof(header));
  if (!ValidSocketIoRecord(header)) return ResetSocketIoRecord(endpoint);
  const size_t total = header.size + header.payload;
  unsigned long available;
  if (!SocketIoAvailable(endpoint.socket->handles.native, &available)) { result.status = SocketIoError(); return result; }
  if (available < total) {
    if (SocketIoPeerGone(endpoint.socket->handles.native)) return ResetSocketIoRecord(endpoint);
    result.status = -EAGAIN; return result;
  }
  std::vector<uint8_t> record(total);
  const bool peek = (request.flags & kIoMsgPeek) != 0;
  size_t at = 0;
  do {
    const int64_t received = SocketIoRecvNative(endpoint.socket->handles.native, record.data() + at,
                                               total - at, peek ? kIoMsgPeek : 0);
    if (received <= 0) {
      if (!at && received == -EAGAIN) { result.status = -EAGAIN; return result; }
      return ResetSocketIoRecord(endpoint);
    }
    at += static_cast<size_t>(received);
    if (peek && at != total) { result.status = -EAGAIN; return result; }
  } while (at != total);
  if (header.kind != 0) {
    if (header.kind == 2) return ResetSocketIoRecord(endpoint);
    if (!peek) ChangeSocketIoFlags(endpoint.socket->view, 0, socket_shared::kPeerEof);
    result.result = 0; return result;
  }
  const size_t copied = std::min<size_t>(request.capacity, header.payload);
  result.payload.assign(record.begin() + header.size, record.begin() + header.size + copied);
  result.result = (request.flags & kIoMsgTrunc) ? header.payload : copied;
  result.flags = wire::kSocketIoBoundary | (copied < header.payload ? kIoMsgTrunc : 0);
  result.pid = header.pid;
  result.uid = header.uid;
  result.gid = header.gid;
  if (header.descriptors) {
    uint64_t token[2];
    const auto token_bytes = std::span<const uint8_t>(record).subspan(sizeof(header), sizeof(token));
    memcpy(token, token_bytes.data(), token_bytes.size());
    CaptureSocketIoRights(endpoint, token, header.descriptors, &result);
  }
  if (!peek) {
    AdvanceSocketIo(endpoint, false, header.payload);
    ++endpoint.connection->records_received[endpoint.side];
  }
  return result;
}

void RetireSocketIo(const socket_shared::Identity& id) {
  std::shared_ptr<SocketIoRecordState> record;
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    auto found = g_socket_io_records.find(id);
    if (found == g_socket_io_records.end()) return;
    record = found->second;
  }
  socket_shared::Gate gate(record->endpoint.socket->view, 0);
  if (gate.Error() != ERROR_SUCCESS) return;
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    auto current = g_socket_io_records.find(id);
    if (current == g_socket_io_records.end() || current->second != record) return;
    const auto& endpoint = record->endpoint;
    if (socket_shared::Read(&endpoint.socket->view->Data()->phase) !=
        static_cast<uint64_t>(socket_shared::Phase::kRetired)) return;
    DropSocketIoTail(record.get(), true);
    // No new broker write can arrive after this flag is visible under the
    // registry lock.  Drain actual unread bytes before the final native close,
    // which otherwise resets TCP and destroys intact records queued for the
    // peer.  A native close's pending Linux error is published to that peer.
    ChangeSocketIoFlags(endpoint.socket->view, 0, socket_shared::kReadShutdown | socket_shared::kWriteShutdown);
    // A previous attempt may have closed native successfully but failed to
    // release its section or gate. Never issue I/O on that released value.
    if (endpoint.socket->handles.native) {
      uint8_t discarded[65536];
      for (size_t total = 0; total < kSocketIoMaximum;) {
        const int64_t received = SocketIoRecvNative(endpoint.socket->handles.native, discarded, sizeof(discarded));
        if (received <= 0) break;
        record->unread_seen = true;
        total += static_cast<size_t>(received);
      }
      unsigned long remaining = 0;
      if (SocketIoAvailable(endpoint.socket->handles.native, &remaining) && remaining) return;
    }
    const auto peer = endpoint.connection->endpoint[1 - endpoint.side];
    if (peer && !endpoint.connection->retired[1 - endpoint.side]) {
      uint64_t flags = socket_shared::kPeerEof | socket_shared::kPeerReadShutdown;
      if (record->unread_seen && !(socket_shared::Read(&peer->view->Data()->io_flags) & socket_shared::kResetConsumed))
        flags |= socket_shared::kResetPending;
      ChangeSocketIoFlags(peer->view, 0, flags);
    }
  }
  // Native close precedes capability release. Any failed paired close retains
  // precisely its remaining handles and the internal owner until a retry
  // completes; it never becomes an external root or reuses a closed native.
  auto& handles = record->endpoint.socket->handles;
  if (!TryCloseSocketHandles(&handles)) return;
  std::lock_guard<std::mutex> lock(g_rights_lock);
  g_socket_io_records.erase(id);
  g_socket_io_internal.erase(id);
}

void PumpSocketIo() {
  std::vector<std::shared_ptr<SocketIoRecordState>> records;
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    for (const auto& [id, record] : g_socket_io_records) records.push_back(record);
  }
  for (const auto& record : records) {
    if (socket_shared::Read(&record->endpoint.socket->view->Data()->phase) ==
        static_cast<uint64_t>(socket_shared::Phase::kRetired)) {
      RetireSocketIo(record->endpoint.socket->view->Id());
      continue;
    }
    socket_shared::Gate gate(record->endpoint.socket->view, 0);
    if (gate.Error() != ERROR_SUCCESS) continue;
    std::lock_guard<std::mutex> lock(g_rights_lock);
    auto current = g_socket_io_records.find(record->endpoint.socket->view->Id());
    if (current == g_socket_io_records.end() || current->second != record ||
        socket_shared::Read(&record->endpoint.socket->view->Data()->phase) ==
            static_cast<uint64_t>(socket_shared::Phase::kRetired)) continue;
    FlushSocketIoTail(record.get());
  }
}

int32_t ShutdownSocketIo(const SocketIoEndpoint& endpoint, int32_t how) {
  if (how < 0 || how > 2) return -EINVAL;
  if (!SocketIoApi().shutdown) return -EOPNOTSUPP;
  const bool read = how != 1, write = how != 0;
  bool deferred_write = false;
  const uint64_t previous = socket_shared::Read(&endpoint.socket->view->Data()->io_flags);
  if (write && !(previous & socket_shared::kWriteShutdown) && endpoint.connection->seqpacket) {
    const auto record = TrackSocketIo(endpoint);
    const int32_t status = FlushSocketIoTail(record.get());
    if (status == -EAGAIN) {
      // Linux queues the end of the writing direction behind accepted data;
      // waiting here would deadlock a peer that reads only after shutdown
      // returns.  The protocol owner and tail edge durably own that operation.
      record->shutdown_send = true;
      deferred_write = true;
    } else if (status) {
      return status;
    }
  }
  if (write && !(previous & socket_shared::kWriteShutdown) && !deferred_write &&
      SocketIoApi().shutdown(reinterpret_cast<uintptr_t>(endpoint.socket->handles.native), 1) != 0)
    return SocketIoError();
  uint64_t flags = (read ? socket_shared::kReadShutdown : 0) | (write ? socket_shared::kWriteShutdown : 0);
  ChangeSocketIoFlags(endpoint.socket->view, 0, flags);
  // A queued write shutdown closes the caller's writing direction now, but
  // the peer cannot observe EOF readiness before the accepted tail and actual
  // native FIN. Repeated SHUT_WR must preserve that pending distinction too.
  const bool publish_eof = write &&
      (!endpoint.connection->seqpacket || !TrackSocketIo(endpoint)->shutdown_send);
  const auto peer = endpoint.connection->endpoint[1 - endpoint.side];
  if (peer) ChangeSocketIoFlags(peer->view, 0,
      (publish_eof ? socket_shared::kPeerEof : 0) | (read ? socket_shared::kPeerReadShutdown : 0));
  return read ? CompleteSocketIoReadShutdown(endpoint) : 0;
}

bool ProcessSocketIo(uint32_t op, In& req, WireReply* reply, HANDLE client, ULONG client_pid,
                     uint64_t sender_id, RightsDeliverySession* deliveries) {
  SocketIoRequest request;
  if (!ParseSocketIo(op, req, &request)) return false;
  ReapSocketLifetimes();
  SocketIoResult result;
  auto group = std::make_shared<RightsGroup>();
  group->sender = sender_id;
  SocketIoEndpoint endpoint;
  endpoint.socket = std::make_shared<ImportedSocket>();
  if (!ImportSocket(client, request.native, request.section, request.gate, endpoint.socket.get())) result.status = -EPERM;
  // Urgent bytes have a distinct native position. Until that channel has its
  // own descriptor/position contract, reject it before importing rights or
  // performing native I/O; counting it as ordinary data would move SCM_RIGHTS.
  if (!result.status && op != wire::kSocketShutdown && (request.flags & kIoMsgOob))
    result.status = -EOPNOTSUPP;
  if (!result.status && op == wire::kSocketSend) result.status = ImportSocketIoRights(client, request, group.get());
  if (!result.status && !group->entries.empty() &&
      !BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(group->token), sizeof(group->token),
                                      BCRYPT_USE_SYSTEM_PREFERRED_RNG))) result.status = -EIO;
  if (!result.status) {
    socket_shared::Gate gate(endpoint.socket->view, 0);
    if (gate.Error() != ERROR_SUCCESS)
      result.status = gate.Error() != ERROR_TIMEOUT ? -EIO :
          op == wire::kSocketShutdown ? wire::kSocketControlBusy : -EAGAIN;
    if (!result.status && op != wire::kSocketShutdown &&
        socket_shared::Read(&endpoint.socket->view->Data()->role) ==
            static_cast<uint64_t>(socket_shared::Role::kListener))
      result.status = op == wire::kSocketRecv ? -EINVAL : -ENOTCONN;
    const bool bound_control = !result.status && op == wire::kSocketShutdown && IsBoundSocketControl(*endpoint.socket);
    if (bound_control) {
      result.status = ShutdownBoundSocketIo(*endpoint.socket, request.how);
      result.result = result.status ? -1 : 0;
    }
    if (!result.status && !bound_control) result.status = AuthenticateSocketIo(&endpoint);
    if (!result.status && !bound_control && !NativeNonblocking(endpoint.socket->handles.native)) result.status = SocketIoError();
    if (!result.status && !bound_control) {
      std::lock_guard<std::mutex> lock(g_rights_lock);
      group->queue = endpoint.SendingQueue();
      if (op == wire::kSocketShutdown) {
        result.status = ShutdownSocketIo(endpoint, request.how);
        result.result = result.status ? -1 : 0;
      } else if (op == wire::kSocketRecv &&
                 (socket_shared::Read(&endpoint.socket->view->Data()->io_flags) & socket_shared::kReadShutdown) &&
                 !SocketIoInputPending(endpoint)) {
        result.status = CompleteSocketIoReadShutdown(endpoint);
        if (!result.status && endpoint.connection->datagram && !endpoint.connection->seqpacket) result.status = -EAGAIN;
        result.result = result.status ? -1 : 0;
      } else if (op == wire::kSocketSend && endpoint.connection->retired[1 - endpoint.side]) {
        result.status = endpoint.connection->datagram && !endpoint.connection->seqpacket ? -ECONNREFUSED : -EPIPE;
      } else if (op == wire::kSocketSend &&
                 ((socket_shared::Read(&endpoint.socket->view->Data()->io_flags) & socket_shared::kWriteShutdown) ||
                  (endpoint.connection->endpoint[1 - endpoint.side] &&
                   (socket_shared::Read(&endpoint.connection->endpoint[1 - endpoint.side]->view->Data()->io_flags) &
                    socket_shared::kReadShutdown)))) {
        result.status = -EPIPE;
      } else if (endpoint.connection->seqpacket) {
        result = op == wire::kSocketSend ? SendSocketIoRecord(endpoint, request, client_pid, group)
                                        : ReceiveSocketIoRecord(endpoint, request);
      } else if (endpoint.connection->datagram) {
        result = op == wire::kSocketSend ? SendSocketIoDatagram(endpoint, request, client_pid, group)
                                        : ReceiveSocketIoDatagram(endpoint, request);
      } else if (op == wire::kSocketSend) {
        result = SendSocketIoStream(endpoint, request, group);
      } else {
        result = ReceiveSocketIoStream(endpoint, request);
      }
      if (op == wire::kSocketRecv) {
        if (!result.status && !(request.flags & kIoMsgPeek)) CompleteSocketIoReadShutdown(endpoint);
        ReplySocketIoReceive(&result, (request.flags & kIoMsgPeek) != 0, deliveries, reply);
      }
    }
  }
  if (op == wire::kSocketShutdown) {
    reply->Put<int32_t>(result.status);
  } else if (op == wire::kSocketSend) {
    reply->Put<int32_t>(result.status);
    reply->Put<int64_t>(result.status ? -1 : result.result);
    // A published successful group remains in its queue.  Everything else
    // is either already canceled or an unpublished import to release.
    if (result.status || (request.length == 0 && endpoint.connection && !endpoint.connection->datagram))
      DiscardSocketIoImports(group.get());
  } else if (reply->bytes.size() == sizeof(uint32_t)) {
    ReplySocketIoReceive(&result, false, deliveries, reply);
  }
  endpoint.socket.reset();
  ReapSocketLifetimes();
  return true;
}
