// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Included in binderd's private translation-unit namespace.
std::mutex g_resolver_mutex;
std::map<std::array<uint8_t, 16>, unsigned> g_resolver_owners;
unsigned g_resolver_workers = 0;
struct ResolverPermit {
  std::array<uint8_t, 16> installation;
  bool acquired = false;
  explicit ResolverPermit(const std::array<uint8_t, 16>& owner) : installation(owner) {
    std::lock_guard lock(g_resolver_mutex);
    auto found = g_resolver_owners.find(owner);
    if (g_resolver_workers >= 32 || (found != g_resolver_owners.end() && found->second >= 8)) return;
    ++g_resolver_workers; ++g_resolver_owners[owner]; acquired = true;
  }
  ~ResolverPermit() {
    if (!acquired) return;
    std::lock_guard lock(g_resolver_mutex);
    --g_resolver_workers;
    if (!--g_resolver_owners[installation]) g_resolver_owners.erase(installation);
  }
};
void ServeNameResolution(HANDLE pipe, In in, const ProtectedIdentity& protected_peer = {}) {
  namespace dns = gesher::name_resolution;
  const auto caller = NetworkIdentity(pipe, protected_peer);
  uint32_t version = 0;
  dns::Request request{};
  if (!caller.process || !in.Get(&version) || version != wire::kVersion ||
      !in.Get(&request) || in.p != in.end || !dns::Valid(request) || !caller.live()) return;
  dns::Reply result{};
  const auto grants = gesher::network_broker::ReadGrants(caller.process);
  if (!grants.internet) result.error = WSAEACCES;
  else {
    auto permit = std::make_shared<ResolverPermit>(caller.installation);
    if (!permit->acquired) result.error = WSATRY_AGAIN;
    else {
      struct Work {
        dns::Reply result{};
        peer::OwnedHandle ready{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
      };
      auto work = std::make_shared<Work>();
      if (!work->ready.get()) result.error = WSA_NOT_ENOUGH_MEMORY;
      else {
        try {
          // Windows owns resolver timing. A timed-out lane never frees its
          // worker permit until the actual resolver returns, bounding abandoned
          // work without detaching a reference to a caller buffer or pipe.
          std::thread([work, permit, request, allow_lan = grants.private_network, live = caller.live] {
            if (!live()) { work->result.error = WSAEACCES; SetEvent(work->ready.get()); return; }
            try { dns::Execute(request, &work->result, allow_lan); }
            catch (...) { work->result = {}; work->result.error = WSA_NOT_ENOUGH_MEMORY; }
            SetEvent(work->ready.get());
          }).detach();
          const auto deadline = GetTickCount64() + 5000;
          while (caller.live() && GetTickCount64() < deadline &&
              WaitForSingleObject(work->ready.get(), 25) == WAIT_TIMEOUT) {}
          if (!caller.live() || !gesher::network_broker::ReadGrants(caller.process).internet) result.error = WSAEACCES;
          else if (WaitForSingleObject(work->ready.get(), 0) != WAIT_OBJECT_0) result.error = WSAETIMEDOUT;
          else result = work->result;
        } catch (const std::system_error&) { result.error = WSATRY_AGAIN; }
      }
    }
  }
  if (!caller.live()) return;
  // Nonblocking bounded writes cannot pin a dispatcher on an unread reply.
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) return;
  const uint32_t size = sizeof(result);
  const auto deadline = GetTickCount64() + 1000;
  if (!launch::Transfer(pipe, const_cast<uint32_t*>(&size), sizeof(size), true, deadline)) return;
  // PIPE_NOWAIT may accept zero bytes when a single write exceeds its output
  // buffer. The fixed reply is larger than the 64 KiB production pipe buffer;
  // bounded chunks let the real reader drain it within the same whole deadline.
  auto* bytes = reinterpret_cast<uint8_t*>(&result);
  for (DWORD offset = 0; offset < sizeof(result);) {
    const DWORD count = std::min<DWORD>(32 * 1024, sizeof(result) - offset);
    if (!caller.live() || !launch::Transfer(pipe, bytes + offset, count, true, deadline)) return;
    offset += count;
  }
  // DisconnectNamedPipe discards unread reply tails. The receipt proves that
  // the caller consumed the whole bounded result before this lane retires.
  uint32_t receipt = 0;
  launch::Transfer(pipe, &receipt, sizeof(receipt), false, deadline);
}
