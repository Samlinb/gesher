// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "dns_peer_ports.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace dns_fixture {
namespace peer_port_test {
inline int checks = 0;
inline int callbacks = 0;
inline bool every_attempt = false;
#ifdef _WIN32
inline bool exclusive_tcp = false;
#endif
inline std::vector<Socket> colliders;
inline std::vector<Socket> attempts;
inline void Check(bool condition, const char* message, const PeerPortError* error = nullptr) {
  ++checks;
  if (!condition) {
    std::fprintf(stderr, "FAIL DNS peer ports: %s", message);
    if (error) std::fprintf(stderr, " (operation=%s native_error=%d attempts=%d "
                           "tcp_collisions=%d first_tcp_error=%d)", error->operation,
                           error->code, error->attempts, error->tcp_collisions,
                           error->first_tcp_collision);
    std::fprintf(stderr, "\n");
    std::exit(1);
  }
}
inline void CheckSocket(bool condition, const char* operation, int attempt) {
  PeerPortError error;
  error.operation = operation;
  error.code = condition ? 0 : LastSocketError();
  error.attempts = attempt;
  Check(condition, operation, &error);
}
inline bool Open(Socket socket) {
  int type = 0;
#ifdef _WIN32
  int size = sizeof(type);
  return ::getsockopt(socket, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &size) == 0;
#else
  socklen_t size = sizeof(type);
  return ::getsockopt(socket, SOL_SOCKET, SO_TYPE, &type, &size) == 0;
#endif
}
inline void Collide(PeerPorts& pending, const sockaddr_in& address, int attempt) {
  ++callbacks;
  attempts.push_back(pending.udp); attempts.push_back(pending.tcp);
  // Keep the real competing listener alive throughout recovery. A successful
  // pair must choose an address it can own without releasing that listener.
  if (!every_attempt && !colliders.empty()) return;
  Socket owner = ::socket(AF_INET, SOCK_STREAM, 0);
  CheckSocket(owner != kInvalidSocket, "real collision socket allocated", attempt);
  sockaddr_in occupied = address;
#ifdef _WIN32
  if (exclusive_tcp) {
    int exclusive = 1;
    CheckSocket(::setsockopt(owner, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                            reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == 0,
                "real competing TCP exclusive option", attempt);
    occupied.sin_addr.s_addr = htonl(INADDR_ANY);
  }
#endif
  if (::bind(owner, reinterpret_cast<const sockaddr*>(&occupied), sizeof(occupied)) == 0) {
    CheckSocket(::listen(owner, 1) == 0, "real competing TCP listener established", attempt);
    colliders.push_back(owner);
  } else {
    int code = LastSocketError(); CloseSocket(owner);
    // The OS may reuse a UDP port whose TCP address is already held by an
    // earlier collider or another process. That is the same actual collision.
    PeerPortError failure;
    failure.operation = "bind competing TCP";
    failure.code = code; failure.attempts = attempt;
    Check(TcpBindConflict(code), "controlled TCP reservation or existing native collision", &failure);
  }
}
inline void InvalidTcp(PeerPorts& pending, const sockaddr_in&, int) {
  ++callbacks;
  attempts.push_back(pending.udp);
  CloseSocket(std::exchange(pending.tcp, kInvalidSocket));
}
inline void Clean() {
  for (Socket owner : colliders) {
    Check(Open(owner), "competing owner remains open"); CloseSocket(owner);
  }
  colliders.clear(); attempts.clear(); callbacks = 0; every_attempt = false;
}
inline void AllClosed() {
  for (Socket socket : attempts) {
    // Native handle numbers may be reused for a subsequently opened collider.
    bool reowned = std::find(colliders.begin(), colliders.end(), socket) != colliders.end();
    Check(!Open(socket) || reowned, "failed attempt has no retained unowned socket");
  }
}
inline void CollisionControls(const char* kind) {
  PeerPorts result; PeerPortError error;
  Check(ReservePeerPorts(result, error, Collide),
        "real first TCP collision recovers on fresh reservation", &error);
  Check(callbacks >= 2 && callbacks <= kPeerPortAttempts && error.attempts == callbacks &&
        error.tcp_collisions == callbacks - 1 && TcpBindConflict(error.first_tcp_collision),
        "native TCP conflict forces fresh reservation within the fixed bound", &error);
  Check(!colliders.empty(), "control established a real competing TCP listener", &error);
  Check(result.port != 0 && Open(result.udp) && Open(result.tcp), "recovered pair remains owned");
  std::printf("DNS_PEER_RESERVATION kind=%s recovery_attempts=%d first_error=%d held_owners=%zu\n",
              kind, error.attempts, error.first_tcp_collision, colliders.size());
  result.Reset(); AllClosed(); Clean();
  every_attempt = true;
  Check(!ReservePeerPorts(result, error, Collide), "persistent real collisions fail closed", &error);
  Check(callbacks == kPeerPortAttempts && error.attempts == kPeerPortAttempts &&
        error.tcp_collisions == kPeerPortAttempts,
        "fixed retry ceiling preserves bounded fixture setup", &error);
  Check(TcpBindConflict(error.code) && std::strcmp(error.operation, "bind TCP") == 0,
        "exhaustion retains native operation and code", &error);
  Check(result.port == 0 && result.udp == kInvalidSocket && result.tcp == kInvalidSocket,
        "failed setup publishes no port or socket");
  std::printf("DNS_PEER_RESERVATION kind=%s exhausted_attempts=%d last_error=%d held_owners=%zu\n",
              kind, error.attempts, error.code, colliders.size());
  AllClosed(); Clean();
}
inline void Run() {
  PeerPorts result; PeerPortError error;
  Check(ReservePeerPorts(result, error), "ordinary paired reservation succeeds", &error);
  Check(result.port != 0 && Open(result.udp) && Open(result.tcp), "successful reservation owns both sockets");
  Check(error.code == 0 && error.attempts >= 1 && error.attempts <= kPeerPortAttempts,
        "ordinary attempt count and result", &error);
  result.Reset();
  CollisionControls("specific");
#ifdef _WIN32
  // A held exclusive wildcard listener produces a real Winsock conflict for
  // the loopback TCP candidate; no injected error or close/rebind race.
  exclusive_tcp = true;
  CollisionControls("exclusive-wildcard");
  exclusive_tcp = false;
#endif
  Check(!ReservePeerPorts(result, error, InvalidTcp), "real invalid socket failure propagates", &error);
  Check(callbacks == 1 && error.attempts == 1 && error.tcp_collisions == 0 &&
        !TcpBindConflict(error.code), "non-collision errors are never retried", &error);
  Check(std::strcmp(error.operation, "bind TCP") == 0 && error.code != 0,
        "non-retryable failure retains operation and native error", &error);
  std::printf("DNS_PEER_RESERVATION kind=invalid-socket attempts=%d native_error=%d tcp_collisions=%d\n",
              error.attempts, error.code, error.tcp_collisions);
  AllClosed(); Clean();
  Check(ReservePeerPorts(result, error), "normal ownership can be established after failures", &error);
  Socket udp = result.udp, tcp = result.tcp;
  result.Reset(); Check(!Open(udp) && !Open(tcp), "successful sockets also retire explicitly");
  std::printf("DNS peer port reservation controls passed: %d\n", checks);
}
}  // namespace peer_port_test
}  // namespace dns_fixture
