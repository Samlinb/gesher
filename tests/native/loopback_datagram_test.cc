// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Real Windows UDP sockets and the complete production datagram transport.
// Only pipe enrollment and endpoint authorization are fixture boundaries.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "../../compat/binder/loopback_relay.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
namespace relay = gesher::loopback_relay;
namespace {
void Require(bool ok, const char* description) {
  if (!ok) { std::fprintf(stderr, "FAIL UDP: %s Win32=%lu WSA=%d\n", description, GetLastError(), WSAGetLastError()); std::exit(1); }
}
relay::Endpoint Endpoint(uint16_t port) {
  relay::Endpoint value; value.family = 4; value.address[0] = 127; value.address[3] = 1; value.port = port; return value;
}
sockaddr_in Native(const relay::Endpoint& endpoint) {
  sockaddr_in value{}; value.sin_family = AF_INET; value.sin_port = htons(endpoint.port);
  std::memcpy(&value.sin_addr, endpoint.address, 4); return value;
}
struct NativeSocket {
  SOCKET value = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  relay::Endpoint address;
  NativeSocket() {
    Require(value != INVALID_SOCKET, "real UDP socket");
    auto ip = Native(Endpoint(0));
    Require(bind(value, reinterpret_cast<sockaddr*>(&ip), sizeof(ip)) == 0, "native bind");
    int size = sizeof(ip);
    Require(getsockname(value, reinterpret_cast<sockaddr*>(&ip), &size) == 0, "native socket name");
    address = Endpoint(ntohs(ip.sin_port));
    DWORD timeout = 2500;
    Require(setsockopt(value, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout)) == 0,
        "native receive deadline");
  }
  ~NativeSocket() { closesocket(value); }
  void Send(const relay::Endpoint& destination, std::span<const std::byte> bytes) {
    auto ip = Native(destination);
    Require(sendto(value, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0,
        reinterpret_cast<sockaddr*>(&ip), sizeof(ip)) == static_cast<int>(bytes.size()), "real peer datagram send");
  }
  std::vector<std::byte> Receive(size_t expected, uint16_t source_port) {
    std::vector<std::byte> bytes(65535); sockaddr_in source{}; int size = sizeof(source);
    const int count = recvfrom(value, reinterpret_cast<char*>(bytes.data()), static_cast<int>(bytes.size()), 0,
        reinterpret_cast<sockaddr*>(&source), &size);
    Require(count == static_cast<int>(expected) && ntohs(source.sin_port) == source_port,
        "real atomic payload size and selected source port");
    bytes.resize(static_cast<size_t>(count)); return bytes;
  }
};
struct Authority {
  std::atomic<bool> active{true}, allow{true};
  std::atomic<int> bindings{0};
};
struct Lane {
  std::atomic<bool> live{true};
  std::shared_ptr<Authority> authority;
  std::atomic<bool>& allow;
  std::thread server;
  std::shared_ptr<relay::DatagramClient> client;
  explicit Lane(SOCKET identity = INVALID_SOCKET, std::shared_ptr<Authority> owner = {}, int expected_ready = 0,
                bool stream = false, bool local = false, relay::LocalCredentials sender = {},
                relay::LocalRightsHooks rights = {})
      : authority(owner ? std::move(owner) : std::make_shared<Authority>()), allow(authority->allow) {
    static unsigned sequence = 0;
    const auto name = L"\\\\.\\pipe\\Gesher.Udp.Test." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++sequence);
    HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, nullptr);
    Require(pipe != INVALID_HANDLE_VALUE, "owned datagram pipe");
    relay::Request request; request.target.family = 4; request.reserved = relay::kDatagramRequest;
    if (identity != INVALID_SOCKET) {
      if (stream) relay::SetStreamObject(&request, identity); else relay::SetDatagramObject(&request, identity);
    }
    if (local) { request.target = {}; relay::SetLocalObject(&request, identity); }
    server = std::thread([this, pipe, request, identity, owner = authority, sender, rights] {
      if (ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
        HANDLE retained = nullptr;
        if (identity != INVALID_SOCKET)
          Require(DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(identity), GetCurrentProcess(),
              &retained, 0, FALSE, DUPLICATE_SAME_ACCESS), "fixture duplicates actual placeholder object");
        relay::ServeDatagram(pipe, request, [this] { return live.load(); },
            [owner](const relay::Endpoint& endpoint, bool binding) {
              return owner->allow.load() && endpoint.family == 4 &&
                  (endpoint.address[0] == 127 || endpoint.address[0] == 239 ||
                   (binding && endpoint.address[0] == 0));
            }, [owner](const auto&, bool acquired) { owner->bindings.fetch_add(acquired ? 1 : -1); },
            retained, identity == INVALID_SOCKET ? std::function<bool()>{} :
                std::function<bool()>{[owner] { return owner->active.load(); }},
            [](uintptr_t source) -> HANDLE {
              HANDLE copy = nullptr;
              return DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(source), GetCurrentProcess(),
                  &copy, 0, FALSE, DUPLICATE_SAME_ACCESS) ? copy : nullptr;
            }, {}, sender, rights);
      }
      DisconnectNamedPipe(pipe); CloseHandle(pipe);
    });
    client = relay::DatagramClient::Start(request, [name](const relay::Request&) {
      return CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    }, [] {}, nullptr);
    const int ready = client ? client->Ready() : WSAENOBUFS;
    if (ready != expected_ready) std::fprintf(stderr, "UDP admission identity=%llu expected=%d actual=%d\n",
        static_cast<unsigned long long>(identity), expected_ready, ready);
    Require(ready == expected_ready, "real datagram broker creation/admission result");
  }
  ~Lane() { client->Close(); if (server.joinable()) server.join(); client.reset(); }
  void WaitPackets(size_t count) {
    const auto deadline = GetTickCount64() + 2500;
    auto state = client->State();
    while (state.packets < count && !state.error && GetTickCount64() < deadline) {
      client->WaitForChange(state.revision, 20); state = client->State();
    }
    if (state.packets < count || state.error)
      std::fprintf(stderr, "UDP readiness expected=%zu packets=%zu bytes=%zu error=%d revision=%llu\n",
          count, state.packets, state.readable, state.error, static_cast<unsigned long long>(state.revision));
    Require(state.packets >= count && !state.error, "bounded packet readiness including empty records");
  }
};
void RetainedTcpListener() {
  auto owner = std::make_shared<Authority>();
  SOCKET placeholder = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  Require(placeholder != INVALID_SOCKET, "retained TCP placeholder creation");
  {
    Lane listener(placeholder, owner, 0, true);
    Require(listener.client->Bind(Endpoint(0)) == 0 && listener.client->Listen(16) == 0,
        "real retained TCP bind/listen before connect");
    const auto local = listener.client->State().local;
    Require(local.port && listener.client->State().listening, "actual listener address and state");
    int32_t listening = 0;
    Require(listener.client->Control(relay::DatagramOption::kAcceptConnection, false, &listening) == 0 && listening,
        "native SO_ACCEPTCONN belongs to actual broker listener");
    SOCKET accepted_placeholder = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    Require(accepted_placeholder != INVALID_SOCKET, "fresh accepted placeholder");
    relay::Endpoint remote;
    Require(listener.client->Accept(accepted_placeholder, &remote) == WSAEWOULDBLOCK,
        "nonblocking actual accept is empty before a native connection");
    SOCKET peer = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    auto target = Native(local);
    Require(peer != INVALID_SOCKET && connect(peer, reinterpret_cast<sockaddr*>(&target), sizeof(target)) == 0,
        "ordinary Windows peer connects actual retained listener");
    listener.WaitPackets(1);
    Require(listener.client->Accept(accepted_placeholder, &remote) == 0 && remote.port,
        "native accept publishes an endpoint only for exact new placeholder");
    {
      Lane accepted(accepted_placeholder, owner, 0, true);
      const auto state = accepted.client->State();
      Require(state.connected && state.local.port == local.port && state.peer.port == remote.port,
          "accepted holder observes actual retained socket names");
      std::vector<std::byte> payload(8193, std::byte{0x31});
      size_t sent = 0;
      Require(accepted.client->Write(payload, &sent) == 0 && sent && sent <= payload.size(),
          "stream writes acknowledge actual native partial-byte count");
      std::vector<std::byte> received(sent);
      size_t offset = 0;
      while (offset < received.size()) {
        const int count = recv(peer, reinterpret_cast<char*>(received.data() + offset),
            static_cast<int>(received.size() - offset), 0);
        Require(count > 0, "real TCP peer receives acknowledged bytes"); offset += count;
      }
      Require(std::equal(received.begin(), received.end(), payload.begin()), "real retained TCP bytes match");
      Require(send(peer, "hello", 5, 0) == 5, "native peer writes stream data");
      const auto deadline = GetTickCount64() + 2500;
      while (accepted.client->State().readable < 5 && GetTickCount64() < deadline) Sleep(10);
      relay::DatagramPacket metadata; size_t copied = 0, complete = 0;
      std::array<std::byte, 3> short_read;
      Require(accepted.client->Recv(short_read, &metadata, &copied, &complete, true) == 0 && copied == 3 &&
          std::memcmp(short_read.data(), "hel", 3) == 0 && accepted.client->State().readable == 5,
          "TCP peek retains bytes in shared broker queue");
      Require(accepted.client->Recv(short_read, &metadata, &copied, &complete, false) == 0 && copied == 3 &&
          accepted.client->State().readable == 2, "short stream receive keeps remaining bytes");
      std::array<std::byte, 16> rest;
      Require(accepted.client->Recv(rest, &metadata, &copied, &complete, false) == 0 && copied == 2 &&
          std::memcmp(rest.data(), "lo", 2) == 0, "stream remainder is not truncated as a datagram");
      bool linger_on = true; int linger_seconds = 1;
      Require(accepted.client->Linger(true, &linger_on, &linger_seconds) == 0 && linger_on && linger_seconds == 1,
          "actual retained SO_LINGER setter and readback");
      linger_on = false; linger_seconds = 0;
      Require(accepted.client->Linger(true, &linger_on, &linger_seconds) == 0 && !linger_on,
          "actual retained SO_LINGER reset");
      Require(accepted.client->Shutdown(false, true) == 0 && recv(peer, reinterpret_cast<char*>(rest.data()), 16, 0) == 0,
          "write half-close produces actual native TCP FIN");
      Require(closesocket(peer) == 0, "native peer closes its stream");
      const auto eof_deadline = GetTickCount64() + 2500;
      while (!accepted.client->State().read_eof && GetTickCount64() < eof_deadline) Sleep(10);
      Require(accepted.client->State().read_eof && accepted.client->Recv(rest, &metadata, &copied, &complete, false) == 0 && !copied,
          "native peer FIN becomes stream EOF after actual bytes");
      Require(closesocket(accepted_placeholder) == 0 && accepted.client->CommitClose() == 0,
          "last-placeholder close commits actual endpoint retirement before success");
      accepted_placeholder = INVALID_SOCKET;
    }
    if (accepted_placeholder != INVALID_SOCKET)
      Require(closesocket(accepted_placeholder) == 0, "accepted placeholder closes independently");
  }
  Require(closesocket(placeholder) == 0, "listener placeholder last close");
  const auto deadline = GetTickCount64() + 2500;
  while (owner->bindings && GetTickCount64() < deadline) Sleep(10);
  Require(owner->bindings == 0, "all actual TCP listener/accepted owner registrations retire");
  std::puts("PASS retained TCP real listener/accept, source identities, partial writes, byte queue, peek, linger controls and FIN");
}
void RetainedTcpConnect() {
  SOCKET server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  auto address = Native(Endpoint(0));
  Require(server != INVALID_SOCKET && bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
      listen(server, 4) == 0, "ordinary native TCP listener for protected outgoing connection");
  int size = sizeof(address);
  Require(getsockname(server, reinterpret_cast<sockaddr*>(&address), &size) == 0, "actual native listener port");
  const auto destination = Endpoint(ntohs(address.sin_port));
  SOCKET placeholder = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  {
    Lane lane(placeholder, {}, 0, true);
    auto bound = Endpoint(0); bound.address[3] = 2;
    Require(lane.client->Bind(bound) == 0, "outgoing TCP preserves explicit 127/8 source alias");
    const auto source = lane.client->State().local;
    lane.allow = false;
    Require(lane.client->Connect(destination) == WSAEACCES && !lane.client->State().connected,
        "outgoing TCP destination denial leaves native socket unconnected");
    lane.allow = true;
    const int started = lane.client->Connect(destination);
    Require(started == 0 || started == WSAEWOULDBLOCK, "real nonblocking native TCP connect submission");
    const auto deadline = GetTickCount64() + 2500;
    auto state = lane.client->State();
    while (state.connecting && !state.error && GetTickCount64() < deadline) {
      lane.client->WaitForChange(state.revision, 10); state = lane.client->State();
    }
    Require(state.connected && !state.connecting && !state.error && state.local.port == source.port,
        "actual native TCP completion retains selected source port");
    sockaddr_in remote{}; size = sizeof(remote);
    SOCKET accepted = accept(server, reinterpret_cast<sockaddr*>(&remote), &size);
    auto expected_source = Native(source);
    Require(accepted != INVALID_SOCKET && remote.sin_port == expected_source.sin_port &&
        remote.sin_addr.s_addr == expected_source.sin_addr.s_addr,
        "real Windows peer observes requested TCP source alias and port");
    int32_t nodelay = 1;
    const int nodelay_error = lane.client->Control(relay::DatagramOption::kNoDelay, true, &nodelay);
    if (nodelay_error || !nodelay) std::fprintf(stderr, "TCP_NODELAY error=%d readback=%d\n", nodelay_error, nodelay);
    Require(nodelay_error == 0 && nodelay,
        "actual retained TCP_NODELAY set/readback");
    const std::array<std::byte, 4> data{std::byte{'t'}, std::byte{'c'}, std::byte{'p'}, std::byte{'!'}};
    size_t sent = 0;
    Require(lane.client->Write(data, &sent) == 0 && sent == data.size(), "real protected TCP outgoing bytes");
    char received[4]{};
    Require(recv(accepted, received, sizeof(received), MSG_WAITALL) == 4 && !std::memcmp(received, "tcp!", 4),
        "native TCP peer receives all acknowledged outgoing bytes");
    closesocket(accepted);
  }
  closesocket(placeholder); closesocket(server);
  std::puts("PASS retained TCP outgoing connect, denied/retry authority, native completion and exact bound source");
}
void RetainedTcpPositiveLinger() {
  SOCKET server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  int small = 4096;
  Require(server != INVALID_SOCKET && setsockopt(server, SOL_SOCKET, SO_RCVBUF,
      reinterpret_cast<const char*>(&small), sizeof(small)) == 0, "bounded native peer receive window");
  auto address = Native(Endpoint(0));
  Require(bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && listen(server, 1) == 0,
      "linger native receiver listener");
  int size = sizeof(address);
  Require(getsockname(server, reinterpret_cast<sockaddr*>(&address), &size) == 0, "linger actual receiver port");
  SOCKET placeholder = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  {
    Lane lane(placeholder, {}, 0, true);
    const int connecting = lane.client->Connect(Endpoint(ntohs(address.sin_port)));
    Require(!connecting || connecting == WSAEWOULDBLOCK, "linger actual connection submission");
    const auto deadline = GetTickCount64() + 2500;
    while (lane.client->State().connecting && GetTickCount64() < deadline) Sleep(10);
    Require(lane.client->State().connected && !lane.client->State().error, "linger actual TCP connection");
    SOCKET peer = accept(server, nullptr, nullptr);
    Require(peer != INVALID_SOCKET, "linger native peer accepted");
    int32_t send_buffer = small;
    Require(lane.client->Control(relay::DatagramOption::kSendBuffer, true, &send_buffer) == 0,
        "bounded actual TCP send buffer");
    bool on = true; int seconds = 1;
    Require(lane.client->Linger(true, &on, &seconds) == 0 && on && seconds == 1,
        "positive native linger configuration");
    std::vector<std::byte> bytes(65535, std::byte{0x35});
    size_t written = 0; bool full = false;
    for (unsigned i = 0; i < 128; ++i) {
      size_t sent = 0; const int status = lane.client->Write(bytes, &sent);
      if (status == WSAEWOULDBLOCK || status == WSAENOBUFS) { full = true; break; }
      Require(!status && sent, "actual native send queues bounded bytes before backpressure"); written += sent;
    }
    Require(full && written, "actual TCP kernel backpressure before close");
    Require(closesocket(placeholder) == 0, "drop final actual placeholder before close commit");
    const auto began = GetTickCount64();
    Require(lane.client->CommitClose() == 0, "positive linger close acknowledges actual Winsock close");
    const auto elapsed = GetTickCount64() - began;
    Require(elapsed >= 500 && elapsed < 5000, "last close actually waits for positive linger with unsent bytes");
    closesocket(peer);
  }
  closesocket(server);
  std::puts("PASS retained TCP positive SO_LINGER waits for actual kernel close after backpressure");
}
void SharedOpenDescription() {
  NativeSocket peer;
  SOCKET placeholder = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  Require(placeholder != INVALID_SOCKET, "real unbound guest placeholder");
  HANDLE deposited = nullptr;
  Require(DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(placeholder), GetCurrentProcess(),
      &deposited, 0, FALSE, DUPLICATE_SAME_ACCESS), "actual staged rights HANDLE retains kernel object");
  auto owner = std::make_shared<Authority>();
  relay::Endpoint source;
  {
    Lane sender(placeholder, owner);
    Require(sender.client->Bind(Endpoint(0)) == 0, "shared OFD original bind");
    source = sender.client->State().local;
    int32_t broadcast = 1;
    Require(sender.client->Control(relay::DatagramOption::kBroadcast, true, &broadcast) == 0,
        "shared OFD retained option");
    Lane receiver(reinterpret_cast<SOCKET>(deposited), owner);
    Require(receiver.client->State().local.port == source.port && owner->bindings == 1,
        "kernel object attachment shares one bound endpoint and owner registration");
    bool mode = true;
    Require(receiver.client->Nonblocking(true, &mode) == 0 && mode,
        "receiver changes the actual shared logical open status");
    mode = false;
    Require(sender.client->Nonblocking(false, &mode) == 0 && mode,
        "independent original holder observes current shared O_NONBLOCK immediately");
    peer.Send(source, {}); sender.WaitPackets(1); receiver.WaitPackets(1);
    relay::DatagramPacket packet; size_t copied = 0, complete = 0;
    Require(sender.client->Recv({}, &packet, &copied, &complete, false) == 0 &&
        receiver.client->Recv({}, &packet, &copied, &complete, false) == WSAEWOULDBLOCK,
        "independent holders consume one central packet exactly once");
  }
  Require(closesocket(placeholder) == 0, "creating process closes original placeholder");
  Require(owner->bindings == 1, "staged real rights reference retains actual endpoint after all lanes close");
  peer.Send(source, {});
  {
    Lane adopted(reinterpret_cast<SOCKET>(deposited), owner);
    Require(adopted.client->State().local.port == source.port, "new holder retains original source port");
    adopted.WaitPackets(1);
    int32_t broadcast = 0;
    Require(adopted.client->Control(relay::DatagramOption::kBroadcast, false, &broadcast) == 0 && broadcast,
        "new holder observes actual original OFD option");
    Require(adopted.client->Send({}, &peer.address) == 0 && peer.Receive(0, source.port).empty(),
        "new holder uses same real kernel UDP endpoint");
    owner->active = false;
    const auto deadline = GetTickCount64() + 2500;
    while (!adopted.client->State().error && GetTickCount64() < deadline) Sleep(10);
    Require(adopted.client->State().error && !adopted.client->State().packets,
        "creating installation retirement invalidates all holders and central queue");
  }
  {
    Lane revoked(reinterpret_cast<SOCKET>(deposited), std::make_shared<Authority>(), WSAEACCES);
    Require(revoked.client->State().error == WSAEACCES,
        "old real descriptor cannot acquire a fresh owner epoch after retirement");
  }
  Require(CloseHandle(deposited), "last staged rights handle closes");
  const auto deadline = GetTickCount64() + 2500;
  while (owner->bindings && GetTickCount64() < deadline) Sleep(10);
  Require(owner->bindings == 0, "kernel last-holder retirement releases actual endpoint registration");
  std::puts("PASS UDP kernel-object shared OFD, central receive, staged rights lifetime, epoch retirement and last close");
}
void Packets() {
  NativeSocket peer;
  Lane lane;
  Require(lane.client->State().local.port == 0, "socket creation never fabricates an early bind");
  Require(lane.client->Bind(Endpoint(0)) == 0, "actual explicit loopback source bind");
  const auto source = lane.client->State().local;
  Require(source.port != 0 && lane.client->Bind(Endpoint(0)) != 0, "actual bound port and second bind failure");
  for (size_t size : {size_t{0}, size_t{1}, size_t{2049}, size_t{65507}}) {
    std::vector<std::byte> bytes(size);
    for (size_t i = 0; i < size; ++i) bytes[i] = static_cast<std::byte>(i % 251);
    Require(lane.client->Send(bytes, &peer.address) == 0, "acknowledge real datagram send");
    Require(peer.Receive(size, source.port) == bytes, "packet boundaries and all bytes retained");
    peer.Send(source, bytes); lane.WaitPackets(1);
    relay::DatagramPacket metadata; size_t copied = 0, complete = 0;
    std::vector<std::byte> received(size);
    Require(lane.client->Recv(received, &metadata, &copied, &complete, true) == 0 &&
        copied == size && complete == size && received == bytes && lane.client->State().packets == 1,
        "MSG_PEEK retains one whole packet including zero length");
    const size_t short_size = size ? size / 2 : 0;
    received.resize(short_size);
    Require(lane.client->Recv(received, &metadata, &copied, &complete, false) == 0 &&
        copied == short_size && complete == size && metadata.peer.port == peer.address.port &&
        metadata.local.port == source.port && metadata.interface_index != 0 && lane.client->State().packets == 0,
        "truncation consumes one packet and retains real source/destination/interface metadata");
  }
  Require(lane.client->Send(std::vector<std::byte>(65508), &peer.address) == WSAEMSGSIZE,
      "native oversized IPv4 datagram failure is preserved");
  Require(lane.client->Send({}, nullptr) == WSAEDESTADDRREQ, "unconnected send needs a destination");
  lane.allow = false;
  Require(lane.client->Send({}, &peer.address) == WSAEACCES, "recheck endpoint authorization for every send");
  lane.allow = true;
  Require(lane.client->Send({}, &peer.address) == 0 && peer.Receive(0, source.port).empty(), "denied send did not retire real socket");
  std::puts("PASS UDP real packets, 0/1/2049/65507 bytes, peek, truncation, metadata, denied and oversized sends");
}
void ConnectedAndOptions() {
  NativeSocket peer, stranger;
  Lane lane;
  Require(lane.client->Bind(Endpoint(0)) == 0 && lane.client->Connect(peer.address) == 0,
      "real UDP connect retains explicit source");
  const auto source = lane.client->State().local;
  Require(lane.client->State().peer.port == peer.address.port && lane.client->Send({}, nullptr) == 0,
      "connected peer identity and actual zero-length send");
  peer.Receive(0, source.port);
  stranger.Send(source, {}); Sleep(50);
  Require(lane.client->State().packets == 0, "kernel filters non-peer packets on connected UDP");
  peer.Send(source, {}); lane.WaitPackets(1);
  relay::DatagramPacket packet; size_t copied = 0, complete = 0;
  Require(lane.client->Recv({}, &packet, &copied, &complete, false) == 0 && !copied && !complete,
      "connected empty datagram is readable and not EOF");
  int32_t broadcast = 1;
  Require(lane.client->Control(relay::DatagramOption::kBroadcast, true, &broadcast) == 0 && broadcast,
      "actual native broadcast option set/readback");
  broadcast = 0;
  Require(lane.client->Control(relay::DatagramOption::kBroadcast, false, &broadcast) == 0 && broadcast,
      "retained endpoint broadcasts option");
  Require(lane.client->Connect({}) == 0 && lane.client->State().peer.family == 0 &&
      lane.client->State().local.port == source.port, "disconnect preserves actual explicitly bound UDP source port");
  int32_t ttl = 3;
  Require(lane.client->Control(relay::DatagramOption::kMulticastTtl, true, &ttl) == 0 && ttl == 3,
      "actual multicast TTL set and kernel readback");
  ttl = 0;
  Require(lane.client->Control(relay::DatagramOption::kMulticastTtl, false, &ttl) == 0 && ttl == 3,
      "multicast TTL belongs to the retained endpoint");
  auto group = Endpoint(0); group.address[0] = 239; group.address[1] = 192; group.address[2] = 1;
  lane.allow = false;
  Require(lane.client->Membership(true, group, 0, nullptr) == WSAEACCES,
      "multicast group admission checks current endpoint authority");
  lane.allow = true;
  GROUP_REQ membership{};
  auto multicast = Native(group);
  std::memcpy(&membership.gr_group, &multicast, sizeof(multicast));
  const int native_join = setsockopt(peer.value, IPPROTO_IP, MCAST_JOIN_GROUP,
      reinterpret_cast<const char*>(&membership), sizeof(membership));
  const int native_error = native_join ? WSAGetLastError() : 0;
  Require(lane.client->Membership(true, group, 0, nullptr) == native_error,
      "membership uses the same real Windows group operation and error");
  if (!native_error) {
    Require(lane.client->Membership(false, group, 0, nullptr) == 0 &&
        setsockopt(peer.value, IPPROTO_IP, MCAST_LEAVE_GROUP,
            reinterpret_cast<const char*>(&membership), sizeof(membership)) == 0,
        "actual group leave releases retained native membership");
  }
  stranger.Send(source, {}); lane.WaitPackets(1);
  lane.live = false;
  const auto deadline = GetTickCount64() + 2500;
  while (!lane.client->State().error && GetTickCount64() < deadline) Sleep(10);
  Require(lane.client->State().error && !lane.client->State().packets,
      "authority revocation retires endpoint and queued receive state");
  std::puts("PASS UDP connect/filter/disconnect, real options/multicast and authority retirement");
}
void BoundedEmptyPackets() {
  Lane lane; NativeSocket peer;
  Require(lane.client->Bind(Endpoint(0)) == 0, "empty packet receiver bind");
  const auto source = lane.client->State().local;
  // UDP may drop a burst in the kernel before the bounded broker queue is
  // filled. Admit each initial record before testing broker backpressure.
  for (unsigned i = 0; i < 32; ++i) { peer.Send(source, {}); lane.WaitPackets(i + 1); }
  for (unsigned i = 0; i < 32; ++i) peer.Send(source, {});
  Sleep(50);
  Require(lane.client->State().packets == 32 && lane.client->State().readable == 0,
      "empty datagrams have packet credits and never masquerade as byte/EOF state");
  relay::DatagramPacket packet; size_t copied = 0, complete = 0;
  Require(lane.client->Recv({}, &packet, &copied, &complete, false) == 0, "consume one empty packet");
  lane.WaitPackets(32);
  Require(lane.client->State().packets == 32, "one returned packet credit permits one new record");
  std::puts("PASS UDP bounded byte and packet queues with zero-length credit accounting");
}
void LocalPairBudget() {
  const relay::LocalCredentials creator{static_cast<int32_t>(GetCurrentProcessId()), 10001, 10001};
  std::vector<SOCKET> held;
  {
    // Retain the actual socket identities after their command lanes close.
    for (unsigned i = 0; i <= relay::kNetworkEndpointLimit; ++i) {
      SOCKET network = socket(AF_INET, SOCK_DGRAM, 0);
      Require(network != INVALID_SOCKET, "network identity");
      held.push_back(network);
      Lane active(network, {}, i == relay::kNetworkEndpointLimit ? WSAENOBUFS : 0);
    }
    constexpr unsigned pairs = relay::kLocalEndpointLimit / 2;
    for (unsigned i = 0; i <= pairs; ++i) {
      HANDLE copies[2]{};
      for (HANDLE& copy : copies) {
        SOCKET identity = socket(AF_INET, SOCK_STREAM, 0);
        Require(identity != INVALID_SOCKET && DuplicateHandle(GetCurrentProcess(),
            reinterpret_cast<HANDLE>(identity), GetCurrentProcess(), &copy, 0, FALSE,
            DUPLICATE_SAME_ACCESS), "local pair identity");
        held.push_back(identity);
      }
      int status = relay::CreateLocalPair(copies[0], copies[1], 3, creator, {}, [] { return true; }, {});
      Require(status == (i == pairs ? WSAENOBUFS : 0), "independent bounded local pair admission");
    }
  }
  for (SOCKET identity : held) closesocket(identity);
  std::puts("PASS network and local IPC have independent bounded capacity");
}
void LocalPairs() {
  const relay::LocalCredentials creator{static_cast<int32_t>(GetCurrentProcessId()), 10001, 10001};
  for (uint32_t kind : {1u, 2u, 3u}) {
    const int type = kind == 2 ? SOCK_DGRAM : SOCK_STREAM;
    SOCKET first = socket(AF_INET, type, 0), second = socket(AF_INET, type, 0);
    Require(first != INVALID_SOCKET && second != INVALID_SOCKET, "unbound IPC identity objects");
    HANDLE left = nullptr, right = nullptr;
    Require(DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(first), GetCurrentProcess(), &left, 0, FALSE, DUPLICATE_SAME_ACCESS) &&
        DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(second), GetCurrentProcess(), &right, 0, FALSE, DUPLICATE_SAME_ACCESS), "IPC kernel enrollment duplicates");
    std::atomic<int> enqueued{0}, received{0}, discarded{0}, retired{0};
    relay::LocalRightsHooks hooks;
    hooks.enqueue = [&](const auto& token, auto witness) { ++enqueued; return token.value[0] == 123 && witness && witness->object; };
    hooks.receive = [&](const auto& token, auto witness, bool) { ++received; return token.value[0] == 123 && witness && witness->object; };
    hooks.discard = [&](const auto&) { ++discarded; };
    hooks.retire = [&](auto) { ++retired; };
    auto owner = std::make_shared<Authority>();
    Require(relay::CreateLocalPair(left, right, kind, creator, {}, [owner] { return owner->active.load(); }, hooks) == 0, "actual typed IPC pair enrollment");
    {
      relay::LocalCredentials delegated{creator.pid, 10002, 10002};
      Lane a(first, owner, 0, false, true, creator, hooks), b(second, owner, 0, false, true, delegated, hooks);
      Require(a.client->State().local_kind == kind && a.client->State().peer_uid == creator.uid, "immutable creator SO_PEERCRED");
      std::array<std::byte, 4> bytes{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
      relay::LocalRights token{{123, 456}, 1, 0}; size_t sent = 0, copied = 0, complete = 0;
      Require(b.client->SendLocal(bytes, &token, &sent) == 0 && sent == bytes.size() && enqueued == 1, "authenticated sender queues one atomic rights-bearing IPC message");
      a.WaitPackets(1);
      relay::DatagramPacket packet;
      Require(a.client->Recv(std::span(bytes).first(2), &packet, &copied, &complete, true, true) == 0 &&
          copied == 2 && complete == (kind == 1 ? 2u : 4u) && packet.sender.uid == delegated.uid && packet.rights.count == 1 && received == 1,
          "peek preserves packet, actual per-message sender and rights binding");
      Require(a.client->Recv(std::span(bytes).first(2), &packet, &copied, &complete, false, true) == 0 &&
          copied == 2 && packet.rights.count == 1 && received == 2, "first consumed byte delivers the queued rights once");
      if (kind == 1) {
        Require(a.client->Recv(bytes, &packet, &copied, &complete, false, true) == 0 && copied == 2 && !packet.rights.count,
            "stream remainder shares one cursor without replaying SCM_RIGHTS");
      }
      Require(a.client->State().packets == 0, "stream remainder or truncated record consumed exactly once");
      owner->active = false;
      Require(b.client->SendLocal(bytes, nullptr, &sent) == 0 &&
          a.client->Recv(bytes, &packet, &copied, &complete, false) == 0 && copied == bytes.size(),
          "transferred pure IPC survives creator installation retirement without carrying external network authority");
      int32_t pass = 1;
      Require(!a.client->Control(relay::DatagramOption::kPassCredentials, true, &pass), "shared local credential option set");
      pass = 0;
      Require(!a.client->Control(relay::DatagramOption::kPassCredentials, false, &pass) && pass == 1, "shared credential option readback");
      if (kind == 1) {
        Lane other_writer(second, owner, 0, false, true, creator, hooks);
        Require(!b.client->SendLocal(std::span(bytes).first(1), nullptr, &sent) &&
            !other_writer.client->SendLocal(std::span(bytes).last(1), nullptr, &sent), "independent authenticated holders send on one stream OFD");
        a.WaitPackets(2);
        Require(!a.client->Recv(bytes, &packet, &copied, &complete, false) && copied == 1 && packet.boundary && packet.sender.uid == delegated.uid,
            "stream receive stops at real sender credential boundary");
        const auto previous = packet.sender;
        Require(!a.client->Recv(bytes, &packet, &copied, &complete, false, false, &previous) && !copied && packet.boundary && a.client->State().packets == 1,
            "WAITALL continuation cannot consume bytes attributed to a different authenticated sender");
        Require(!a.client->Recv(bytes, &packet, &copied, &complete, false) && copied == 1 && packet.sender.uid == creator.uid,
            "next recvmsg receives remaining sender's bytes with its actual credentials");
      }
      if (kind != 1) {
        int32_t send_limit = 212992;
        Require(!b.client->Control(relay::DatagramOption::kSendBuffer, true, &send_limit) && send_limit == 425984,
            "local message buffer uses Linux doubled bounded send limit");
        std::vector<std::byte> large(425984 - 32, std::byte{0x6d}), output(large.size());
        Require(!b.client->SendLocal(large, nullptr, &sent) && sent == large.size() &&
            !a.client->Recv(output, &packet, &copied, &complete, false) && copied == large.size() && output == large,
            "UNIX atomic records retain the existing greater-than-UDP payload capacity");
        Require(!b.client->SendLocal(bytes, nullptr, &sent) && !b.client->SendLocal(bytes, nullptr, &sent), "two queued atomic local records");
        a.WaitPackets(2);
        Require(a.client->State().readable == (kind == 3 ? 8u : 4u), "FIONREAD sums seqpacket queue while datagram reports first record");
        for (unsigned n = 0; n < 2; ++n) Require(!a.client->Recv(bytes, &packet, &copied, &complete, false) && copied == 4, "consume both complete local records");
        for (unsigned n = 0; n < 32; ++n) Require(b.client->SendLocal({}, nullptr, &sent) == 0 && !sent, "reliable empty IPC record");
        a.WaitPackets(32);
        Require(b.client->SendLocal({}, nullptr, &sent) == WSAEWOULDBLOCK, "empty records consume bounded queue credits");
        for (unsigned n = 0; n < 32; ++n) Require(a.client->Recv({}, &packet, &copied, &complete, false) == 0 && !complete && packet.sender.uid == delegated.uid,
            "empty record remains distinct from EOF and carries authenticated sender");
      }
      Require(b.client->SendLocal(bytes, &token, &sent) == 0, "queue ancillary message for discard");
      Require(a.client->Recv(bytes, &packet, &copied, &complete, false) == 0 && discarded == 1, "reader without control releases actual queued rights");
      Require(b.client->Shutdown(false, true) == 0, "IPC write shutdown");
      if (kind != 2) Require(a.client->Recv(bytes, &packet, &copied, &complete, false) == 0 && !copied && a.client->State().read_eof,
          "stream and seqpacket shutdown reaches peer EOF");
      else Require(a.client->Recv(bytes, &packet, &copied, &complete, false) == WSAEWOULDBLOCK, "datagram shutdown does not invent peer EOF");
      closesocket(first); first = INVALID_SOCKET;
      Require(a.client->CommitClose() == 0, "last IPC placeholder close commits lifecycle");
      closesocket(second); second = INVALID_SOCKET;
      Require(b.client->CommitClose() == 0 && retired == 2, "both IPC queues retire without retaining hidden socket handles");
    }
  }
  std::puts("PASS authenticated UNIX stream/datagram/seqpacket queues, real kernel identities, credentials, ancillary delivery, backpressure and shutdown");
}
void KernelIdentityChurn() {
  // Broker pins are generic kernel duplicates, never provider-owned sockets.
  // Repeated numeric reuse must not leave Winsock provider registrations
  // behind when the broker releases a pin with CloseHandle.
  for (unsigned i = 0; i < 16; ++i) {
    const bool stream = (i & 1) != 0;
    SOCKET identity = socket(AF_INET, stream ? SOCK_STREAM : SOCK_DGRAM, 0);
    Require(identity != INVALID_SOCKET, "native socket identity under repeated handle reuse");
    Lane lane(identity, {}, 0, stream);
    const int physical = closesocket(identity), close_error = lane.client->CommitClose();
    if (physical || close_error) std::fprintf(stderr, "identity churn index%u stream%d physical%d close%d\n", i, stream, physical, close_error);
    Require(physical == 0 && close_error == 0,
        "kernel-only identity pin retirement never registers a Winsock alias");
  }
  HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  Require(event != nullptr, "non-socket identity control");
  { Lane denied(reinterpret_cast<SOCKET>(event), {}, WSAENOTSOCK); }
  CloseHandle(event);
  HANDLE pipe = CreateNamedPipeW((L"\\\\.\\pipe\\Gesher.NotAfd.Test." + std::to_wstring(GetCurrentProcessId())).c_str(),
      PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_BYTE, 1, 4096, 4096, 0, nullptr);
  Require(pipe != INVALID_HANDLE_VALUE, "ordinary named-pipe identity control");
  { Lane denied(reinterpret_cast<SOCKET>(pipe), {}, WSAENOTSOCK); }
  CloseHandle(pipe);
  std::puts("PASS repeated socket kernel identity reuse and rejected event/named-pipe substitution");
}
}  // namespace
int main() {
  WSADATA data; Require(WSAStartup(MAKEWORD(2, 2), &data) == 0, "Windows socket startup");
  Packets(); ConnectedAndOptions(); BoundedEmptyPackets(); SharedOpenDescription(); RetainedTcpListener(); RetainedTcpConnect();
  RetainedTcpPositiveLinger();
  LocalPairs();
  KernelIdentityChurn();
  for (unsigned i = 0; i < 300 && relay::HasProcessLocalState(); ++i) Sleep(10);
  Require(!relay::HasProcessLocalState(), "all packet workers and descriptions retire before fork admission");
  LocalPairBudget();
  for (unsigned i = 0; i < 300 && relay::HasProcessLocalState(); ++i) Sleep(10);
  Require(!relay::HasProcessLocalState(), "local pair budget released on last close");
  Require(relay::TryLockForkGate(), "quiescent fork gate"); relay::UnlockForkGate();
  WSACleanup(); return 0;
}
