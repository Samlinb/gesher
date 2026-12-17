// Real retained TCP and POSIX epoll. Only the broker's named-pipe enrollment
// is local to the fixture. The descriptor's unconnected placeholder never
// receives the bytes queued on the broker's socket.
#include <windows.h>
#include <atomic>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include "../../compat/binder/loopback_relay.h"
#include "../../compat/posix/src/event_internal.h"
#include "../../compat/posix/src/socket_internal.h"

namespace relay = gesher::loopback_relay;
namespace {
void Require(bool ok, const char* operation) {
  if (ok) return;
  std::fprintf(stderr, "FAIL retained TCP epoll: %s (errno=%d)\n", operation, errno);
  std::fflush(stderr);
  ExitProcess(1);
}
}  // namespace

int wmain() {
  const int listener = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t size = sizeof(address);
  auto* endpoint = reinterpret_cast<sockaddr*>(&address);
  Require(listener >= 0 && bind(listener, endpoint, size) == 0 && listen(listener, 1) == 0 &&
          getsockname(listener, endpoint, &size) == 0, "loopback listener");
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  gesher::SocketFd holder;
  Require(fd >= 0 && gesher::LookupSocket(fd, &holder) &&
          !gesher::ws::HasLoopbackRelay(holder.description), "unconnected host placeholder");
  relay::Request request;
  request.target.family = 4;
  relay::SetStreamObject(&request, holder.socket);
  HANDLE identity = nullptr;
  Require(DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(holder.socket),
          GetCurrentProcess(), &identity, 0, FALSE, DUPLICATE_SAME_ACCESS), "retain placeholder");
  const auto name = L"\\\\.\\pipe\\Gesher.Epoll.Test." + std::to_wstring(GetCurrentProcessId());
  HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr);
  Require(pipe != INVALID_HANDLE_VALUE, "fixture pipe");
  auto checks = std::make_shared<std::atomic<unsigned>>(0);
  std::thread broker([=] {
    Require(ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED, "pipe connect");
    relay::ServeDatagram(pipe, request, [] { return true; },
        [checks](const auto& target, bool) { ++*checks; return relay::IsLoopback(target); }, {}, identity, [] { return true; });
    CloseHandle(pipe);
  });
  auto client = relay::DatagramClient::Start(request, [name](const auto&) {
    return CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
  }, gesher::WakePollers, nullptr);
  Require(client && client->Ready() == 0, "retained stream ready");
  {
    std::lock_guard lock(holder.description->error_mutex);
    holder.description->datagram_relay = client;
    holder.description->broker_stream.store(true);
  }
  Require(fcntl(fd, F_SETFL, O_NONBLOCK) == 0, "nonblocking retained socket");
  Require(connect(fd, endpoint, size) == 0 || errno == EINPROGRESS, "connect");
  pollfd connected{fd, POLLOUT, 0};
  Require(poll(&connected, 1, 3000) == 1 && connected.revents == POLLOUT, "connect completion");
  const int peer = accept(listener, nullptr, nullptr);
  const int ep = epoll_create1(0);
  epoll_event watch{}, event{};
  watch.events = EPOLLIN | EPOLLET;
  watch.data.fd = fd;
  Require(peer >= 0 && ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, fd, &watch) == 0, "edge watch");
  for (int i = 0; i < 2; ++i) {
    Require(send(peer, &"AB"[i], 1, 0) == 1, "send one byte");
    int available = 0;
    const auto deadline = GetTickCount64() + 3000;
    do {
      Require(ioctl(fd, FIONREAD, &available) == 0, "relay FIONREAD");
      if (available == i + 1) break;
      Sleep(1);
    } while (GetTickCount64() < deadline);
    Require(available == i + 1, "arrival confirmed without consuming earlier data");
    Require(epoll_wait(ep, &event, 1, 100) == 1 && event.data.fd == fd && event.events == EPOLLIN,
            i ? "second edge while first byte unread" : "first edge");
    Require(epoll_wait(ep, &event, 1, 40) == 0, "no duplicate edge for unchanged queue");
  }
  char bytes[2]{};
  Require(recv(fd, bytes, sizeof(bytes), 0) == 2 && bytes[0] == 'A' && bytes[1] == 'B', "drain both bytes");
  Require(epoll_wait(ep, &event, 1, 40) == 0, "no edge after drain");
  const auto before = checks->load();
  const auto revision = client->State().revision;
  const auto start = GetTickCount64();
  for (int i = 0; i < 100; ++i)
    Require(recv(fd, bytes, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN, "empty TCP read");
  const auto elapsed = GetTickCount64() - start;
  Sleep(250);
  const auto idle = checks->load() - before;
  const auto commands = client->State().revision - revision;
  std::printf("100 empty reads: %llu ms, revision delta %llu, policy calls including 250ms idle: %u\n",
              static_cast<unsigned long long>(elapsed), static_cast<unsigned long long>(commands), idle);
  std::array<char, 16384> block{};
  constexpr int length = 1 << 20;
  const auto transfer = GetTickCount64();
  std::thread writer([&] {
    std::array<char, 16384> data{};
    for (int i = 0; i < length;) {
      const int sent = send(peer, data.data(), std::min<int>(length - i, data.size()), 0);
      Require(sent > 0, "send bulk");
      i += sent;
    }
    Require(shutdown(peer, SHUT_WR) == 0, "end bulk");
  });
  pollfd input{fd, POLLIN, 0};
  int total = 0;
  for (;;) {
    Require(poll(&input, 1, 3000) == 1, "bulk progress");
    const int got = recv(fd, block.data(), block.size(), 0);
    if (got < 0 && errno == EAGAIN) continue;
    Require(got >= 0, "receive bulk");
    if (!got) break;
    total += got;
  }
  writer.join();
  Require(total == length, "bulk length and EOF");
  std::printf("1 MiB TCP (16 KiB reads): %llu ms\n", static_cast<unsigned long long>(GetTickCount64() - transfer));
  std::fflush(stdout);
  Require(!idle && !commands, "no transactions or policy queries on idle TCP");
  Require(checks->load() > before, "active traffic still authorized");
  close(ep);
  close(fd);
  client->Close();
  broker.join();
  close(peer);
  close(listener);
  std::puts("PASS retained TCP epoll: one edge per arrival without draining");
  return 0;
}
