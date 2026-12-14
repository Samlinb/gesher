// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Included after name_resolution_host.inc; shares its bounded resolver permits.
void ServeRawDns(HANDLE pipe, In in, const ProtectedIdentity& protected_peer = {}) {
  namespace dns = gesher::raw_dns;
  const auto caller = NetworkIdentity(pipe, protected_peer);
  uint32_t version = 0;
  dns::Request request{};
  if (!caller.process || !in.Get(&version) || version != wire::kVersion || !in.Get(&request) ||
      in.p != in.end || !dns::ValidHeader(request) || !caller.live()) return;
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) return;
  auto connected = [pipe, live = caller.live] { DWORD available = 0;
    return live() && PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) != FALSE;
  };
  const auto admitted = GetTickCount64();
  const auto request_deadline = admitted + request.budget_ms;
  std::shared_ptr<ResolverPermit> permit;
  int32_t admission_status = WSAEACCES;
  if (gesher::network_broker::ReadGrants(caller.process).internet) {
    permit = std::make_shared<ResolverPermit>(caller.installation);
    admission_status = permit->acquired ? 0 : WSATRY_AGAIN;
  }
  // Authenticate/admit the small frame before accepting any bulk DNS bytes.
  // In particular, keep the protected 64KiB hello rejection unchanged.
  if (!launch::Transfer(pipe, &admission_status, sizeof(admission_status), true, admitted + 1000)) return;
  if (admission_status) {
    uint32_t receipt = 0;
    launch::Transfer(pipe, &receipt, sizeof(receipt), false, admitted + 1000);
    return;
  }
  std::vector<uint8_t> packet(request.length);
  const auto upload_deadline = (std::min)(request_deadline, admitted + 5000);
  for (size_t offset = 0; offset < packet.size();) {
    const DWORD count = static_cast<DWORD>((std::min<size_t>)(32768, packet.size() - offset));
    if (!connected() || !launch::Transfer(pipe, packet.data() + offset, count, false, upload_deadline)) return;
    offset += count;
  }
  dns::Reply reply{};
  std::vector<uint8_t> answer;
  if (!dns::Valid(request, packet.data(), packet.size())) reply.error = WSAEINVAL;
  else if (!gesher::network_broker::ReadGrants(caller.process).internet) reply.error = WSAEACCES;
  else if (GetTickCount64() >= request_deadline) reply.error = WSAETIMEDOUT;
  else {
    struct Work {
      std::atomic<bool> cancelled{false};
      peer::OwnedHandle ready{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
      int error = WSAEINTR;
      std::vector<uint8_t> answer;
    };
    auto work = std::make_shared<Work>();
    if (!work->ready) reply.error = WSA_NOT_ENOUGH_MEMORY;
    else {
      const auto now = GetTickCount64();
      if (now >= request_deadline) reply.error = WSAETIMEDOUT;
      else try {
        request.budget_ms = static_cast<uint32_t>(request_deadline - now);
        std::thread([work, permit, request, packet] {
          try { work->error = dns::Execute(request, packet,
              [work] { return !work->cancelled.load(); }, &work->answer); }
          catch (...) { work->error = WSA_NOT_ENOUGH_MEMORY; }
          SetEvent(work->ready.get());
        }).detach();
        while (connected() && GetTickCount64() < request_deadline &&
               WaitForSingleObject(work->ready.get(), 25) == WAIT_TIMEOUT) {}
        const bool permitted = connected() && gesher::network_broker::ReadGrants(caller.process).internet;
        if (!permitted || GetTickCount64() >= request_deadline) work->cancelled = true;
        if (!permitted) reply.error = WSAEACCES;
        else if (WaitForSingleObject(work->ready.get(), 0) != WAIT_OBJECT_0) reply.error = WSAETIMEDOUT;
        else { reply.error = work->error; if (!reply.error) answer = std::move(work->answer); }
      } catch (const std::system_error&) { reply.error = WSATRY_AGAIN; }
    }
  }
  if (!connected()) return;
  reply.length = static_cast<uint32_t>(answer.size());
  const uint32_t size = sizeof(reply) + reply.length;
  const auto deadline = GetTickCount64() + 1000;
  if (!launch::Transfer(pipe, const_cast<uint32_t*>(&size), sizeof(size), true, deadline) ||
      !launch::Transfer(pipe, &reply, sizeof(reply), true, deadline)) return;
  for (size_t offset = 0; offset < answer.size();) {
    const DWORD count = static_cast<DWORD>((std::min<size_t>)(32768, answer.size() - offset));
    if (!connected() || !launch::Transfer(pipe, answer.data() + offset, count, true, deadline)) return;
    offset += count;
  }
  uint32_t receipt = 0;
  launch::Transfer(pipe, &receipt, sizeof(receipt), false, deadline);
}
