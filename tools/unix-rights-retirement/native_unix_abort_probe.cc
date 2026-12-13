// Characterize raw Winsock; this probe does not link the POSIX shim.
// Individual diagnostic cases can characterize unsupported behavior. The
// executable still requires the actual abort and provider capabilities used
// by production; observation alone never satisfies those required summaries.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <windows.h>
#include <afunix.h>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <utility>

namespace {
struct Pair {
  SOCKET listener = INVALID_SOCKET, source = INVALID_SOCKET, accepted = INVALID_SOCKET;
  SOCKET duplicate = INVALID_SOCKET, survivor = INVALID_SOCKET;
  char name[108]{}, client_name[108]{}, moved_name[108]{}, listener_moved[108]{};
  ~Pair() {
    for (SOCKET value : {duplicate, survivor, source, accepted, listener})
      if (value != INVALID_SOCKET) closesocket(value);
    if (name[0]) DeleteFileA(name);
    if (client_name[0]) DeleteFileA(client_name);
    if (moved_name[0]) DeleteFileA(moved_name);
    if (listener_moved[0]) DeleteFileA(listener_moved);
  }
};
bool Nonblocking(SOCKET value) {
  u_long one = 1;
  return ioctlsocket(value, FIONBIO, &one) == 0;
}
SOCKET Duplicate(SOCKET source) {
  HANDLE copy = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(source), GetCurrentProcess(),
                       &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) return INVALID_SOCKET;
  return reinterpret_cast<SOCKET>(copy);
}
bool WaitWritable(SOCKET value) {
  const ULONGLONG end = GetTickCount64() + 2000;
  while (GetTickCount64() < end) {
    WSAPOLLFD p{value, POLLWRNORM, 0};
    if (WSAPoll(&p, 1, 10) < 0) return false;
    if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
    if (p.revents & POLLWRNORM) return true;
  }
  return false;
}
bool Open(Pair* pair, unsigned index, bool broker_context = false, bool production_flags = false) {
  std::snprintf(pair->name, sizeof(pair->name), "a%lu-%u", GetCurrentProcessId(), index);
  std::snprintf(pair->client_name, sizeof(pair->client_name), "./c%lu-%u", GetCurrentProcessId(), index);
  const auto create = [production_flags] {
    return production_flags ? WSASocketW(AF_UNIX, SOCK_STREAM, 0, nullptr, 0,
                                         WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT)
                            : socket(AF_UNIX, SOCK_STREAM, 0);
  };
  pair->listener = create();
  pair->source = create();
  if (pair->listener == INVALID_SOCKET || pair->source == INVALID_SOCKET ||
      !Nonblocking(pair->listener) || !Nonblocking(pair->source)) return false;
  if (broker_context) {
    pair->duplicate = Duplicate(pair->source);
    pair->survivor = Duplicate(pair->source);
    if (pair->duplicate == INVALID_SOCKET || pair->survivor == INVALID_SOCKET) return false;
  }
  const SOCKET owner = broker_context ? pair->duplicate : pair->source;
  SOCKADDR_UN address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, pair->name, std::strlen(pair->name) + 1);
  const int length = static_cast<int>(offsetof(SOCKADDR_UN, sun_path) + std::strlen(pair->name) + 1);
  if (bind(pair->listener, reinterpret_cast<const sockaddr*>(&address), length) != 0 ||
      listen(pair->listener, 8) != 0) return false;
  SOCKADDR_UN client{};
  client.sun_family = AF_UNIX;
  std::memcpy(client.sun_path, pair->client_name, std::strlen(pair->client_name) + 1);
  const int client_length = static_cast<int>(offsetof(SOCKADDR_UN, sun_path) + std::strlen(pair->client_name) + 1);
  if (bind(owner, reinterpret_cast<const sockaddr*>(&client), client_length) != 0) return false;
  const DWORD full = GetFullPathNameA(pair->name, sizeof(address.sun_path), address.sun_path, nullptr);
  if (!full || full >= sizeof(address.sun_path)) return false;
  const int connected = connect(owner, reinterpret_cast<const sockaddr*>(&address),
                                static_cast<int>(offsetof(SOCKADDR_UN, sun_path) + full + 1));
  if (connected != 0 && WSAGetLastError() != WSAEWOULDBLOCK && WSAGetLastError() != WSAEINPROGRESS)
    return false;
  if (!WaitWritable(owner)) return false;
  if (!broker_context) {
    pair->duplicate = Duplicate(pair->source);
    pair->survivor = Duplicate(pair->source);
  }
  if (pair->duplicate == INVALID_SOCKET || pair->survivor == INVALID_SOCKET) return false;
  int type = 0, bytes = sizeof(type);
  return getsockopt(pair->duplicate, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &bytes) == 0 &&
         type == SOCK_STREAM;
}
int Accept(Pair* pair) {
  const ULONGLONG end = GetTickCount64() + 1000;
  while (GetTickCount64() < end) {
    pair->accepted = accept(pair->listener, nullptr, nullptr);
    if (pair->accepted != INVALID_SOCKET) return Nonblocking(pair->accepted) ? 0 : WSAGetLastError();
    const int error = WSAGetLastError();
    if (error != WSAEWOULDBLOCK) return error;
    Sleep(1);
  }
  return WSAETIMEDOUT;
}
bool Name(SOCKET value, bool peer, char* name) {
  SOCKADDR_UN address{};
  int length = sizeof(address);
  if ((peer ? getpeername : getsockname)(value, reinterpret_cast<sockaddr*>(&address), &length) != 0 ||
      address.sun_family != AF_UNIX) return false;
  std::memcpy(name, address.sun_path, sizeof(address.sun_path));
  name[sizeof(address.sun_path) - 1] = 0;
  return true;
}
bool BindName(SOCKET value, const char* name) {
  SOCKADDR_UN address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, name, std::strlen(name) + 1);
  return bind(value, reinterpret_cast<const sockaddr*>(&address),
              static_cast<int>(offsetof(SOCKADDR_UN, sun_path) + std::strlen(name) + 1)) == 0;
}
bool NameGenerations() {
  Pair pair;
  std::snprintf(pair.name, sizeof(pair.name), "./l%lu", GetCurrentProcessId());
  std::snprintf(pair.client_name, sizeof(pair.client_name), "./c%lu", GetCurrentProcessId());
  std::snprintf(pair.moved_name, sizeof(pair.moved_name), "m%lu", GetCurrentProcessId());
  std::snprintf(pair.listener_moved, sizeof(pair.listener_moved), "r%lu", GetCurrentProcessId());
  pair.listener = socket(AF_UNIX, SOCK_STREAM, 0);
  pair.source = socket(AF_UNIX, SOCK_STREAM, 0);
  pair.survivor = socket(AF_UNIX, SOCK_STREAM, 0);
  if (pair.listener == INVALID_SOCKET || pair.source == INVALID_SOCKET || pair.survivor == INVALID_SOCKET ||
      !Nonblocking(pair.listener) || !Nonblocking(pair.source) || !Nonblocking(pair.survivor) ||
      !BindName(pair.listener, pair.name) || listen(pair.listener, 8) != 0 ||
      !MoveFileA(pair.name, pair.listener_moved) ||
      !BindName(pair.source, pair.client_name) || !MoveFileA(pair.client_name, pair.moved_name) ||
      !BindName(pair.survivor, pair.client_name + 2)) {
    std::printf("native_names_setup=failed native_error=%d win32_error=%lu\n", WSAGetLastError(), GetLastError());
    return false;
  }
  SOCKADDR_UN target{};
  target.sun_family = AF_UNIX;
  const DWORD full = GetFullPathNameA(pair.listener_moved, sizeof(target.sun_path), target.sun_path, nullptr);
  if (!full || full >= sizeof(target.sun_path)) return false;
  for (SOCKET value : {pair.source, pair.survivor}) {
    if (value == pair.survivor)
      std::memcpy(target.sun_path, pair.listener_moved, std::strlen(pair.listener_moved) + 1);
    const int result = connect(value, reinterpret_cast<const sockaddr*>(&target),
                               static_cast<int>(offsetof(SOCKADDR_UN, sun_path) + std::strlen(target.sun_path) + 1));
    const int error = result == 0 ? 0 : WSAGetLastError();
    if ((result != 0 && error != WSAEWOULDBLOCK && error != WSAEINPROGRESS) || !WaitWritable(value)) {
      std::printf("native_names_connect=failed native_error=%d\n", error);
      return false;
    }
  }
  if (send(pair.source, "A", 1, 0) != 1 || send(pair.survivor, "B", 1, 0) != 1) return false;
  if (Accept(&pair) != 0) return false;
  pair.duplicate = pair.accepted;
  pair.accepted = INVALID_SOCKET;
  if (Accept(&pair) != 0) return false;
  unsigned seen = 0;
  bool originals_preserved = true;
  for (SOCKET value : {pair.duplicate, pair.accepted}) {
    char tag = 0;
    int result = 0;
    const ULONGLONG end = GetTickCount64() + 1000;
    do {
      result = recv(value, &tag, 1, 0);
      if (result != SOCKET_ERROR || WSAGetLastError() != WSAEWOULDBLOCK) break;
      Sleep(1);
    } while (GetTickCount64() < end);
    if (result != 1 || (tag != 'A' && tag != 'B')) return false;
    const unsigned bit = tag == 'A' ? 1 : 2;
    if (seen & bit) return false;
    seen |= bit;
    const SOCKET client = tag == 'A' ? pair.source : pair.survivor;
    const char* original = tag == 'A' ? pair.client_name : pair.client_name + 2;
    char client_local[108]{}, client_peer[108]{}, server_local[108]{}, server_peer[108]{};
    if (!Name(client, false, client_local) || !Name(client, true, client_peer) ||
        !Name(value, false, server_local) || !Name(value, true, server_peer)) return false;
    const bool local_preserved = std::strcmp(client_local, original) == 0;
    const bool peer_preserved = std::strcmp(server_peer, original) == 0;
    const bool listener_preserved = std::strcmp(server_local, pair.name) == 0;
    const bool target_preserved = std::strcmp(client_peer, pair.name) == 0;
    originals_preserved &= local_preserved && peer_preserved && listener_preserved && target_preserved;
    const bool relative_target = tag == 'B' && std::strcmp(client_peer, pair.listener_moved) == 0;
    std::printf("native_names_case=%c client_local=%s client_peer=%s accepted_local=%s accepted_peer=%s "
                "client_bind_spelling=%d accepted_peer_spelling=%d listener_bind_spelling=%d target_bind_spelling=%d\n",
                tag, client_local, client_peer, server_local, server_peer, int(local_preserved),
                int(peer_preserved), int(listener_preserved), int(target_preserved));
    std::printf("native_renamed_listener_case=%c original_bind=%s renamed_target=%s relative_connect=%d "
                "peer_preserves_relative_target=%d\n", tag, pair.name, pair.listener_moved,
                int(tag == 'B'), int(relative_target));
  }
  std::printf("native_relative_name_characterization_complete=1 both_generations_seen=%d all_original_names_preserved=%d\n",
              int(seen == 3), int(originals_preserved));
  return seen == 3;
}
int ReadByte(SOCKET value, char* byte, int* error) {
  const ULONGLONG end = GetTickCount64() + 1000;
  int result;
  do {
    result = recv(value, byte, 1, 0);
    *error = result == SOCKET_ERROR ? WSAGetLastError() : 0;
    if (*error != WSAEWOULDBLOCK) return result;
    Sleep(1);
  } while (GetTickCount64() < end);
  return result;
}
bool BrokerProviderContext() {
  Pair pair;
  if (!Open(&pair, 100, true) || Accept(&pair) != 0) return false;
  bool all_bytes = true;
  for (const auto& test : {std::pair{pair.source, 'O'}, std::pair{pair.survivor, 'S'}}) {
    const int sent = send(test.first, &test.second, 1, 0);
    const int send_error = sent == SOCKET_ERROR ? WSAGetLastError() : 0;
    int receive_error = 0, reply_error = 0;
    char received = 0, reply = 0;
    const int count = sent == 1 ? ReadByte(pair.accepted, &received, &receive_error) : -2;
    const int response = count == 1 ? send(pair.accepted, &received, 1, 0) : -2;
    const int echoed = response == 1 ? ReadByte(test.first, &reply, &reply_error) : -2;
    const bool bytes = sent == 1 && count == 1 && received == test.second && echoed == 1 && reply == test.second;
    all_bytes &= bytes;
    std::printf("native_broker_context_alias=%c send_result=%d send_error=%d received=%d receive_error=%d "
                "echoed=%d echo_error=%d actual_roundtrip=%d\n", test.second, sent, send_error,
                count, receive_error, echoed, reply_error, int(bytes));
    if (sent == SOCKET_ERROR && send_error != WSAEINVAL && send_error != WSAENOTCONN &&
        send_error != WSAEWOULDBLOCK) return false;
  }
  std::printf("native_broker_context_characterization_complete=1 original_and_alias_bytes=%d\n", int(all_bytes));
  return true;
}
SOCKET ProviderDuplicate(SOCKET source, int* error) {
  WSAPROTOCOL_INFOA info{};
  if (WSADuplicateSocketA(source, GetCurrentProcessId(), &info) != 0) {
    *error = WSAGetLastError();
    return INVALID_SOCKET;
  }
  const SOCKET result = WSASocketA(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO,
                                  &info, 0, WSA_FLAG_OVERLAPPED);
  *error = result == INVALID_SOCKET ? WSAGetLastError() : 0;
  return result;
}
int PeekVector(SOCKET value, bool from, char* byte, DWORD* received, int* error) {
  const ULONGLONG end = GetTickCount64() + 1000;
  int result;
  do {
    WSABUF buffer{1, byte};
    DWORD flags = MSG_PEEK;
    *received = 0;
    result = from ? WSARecvFrom(value, &buffer, 1, received, &flags, nullptr, nullptr, nullptr, nullptr)
                  : WSARecv(value, &buffer, 1, received, &flags, nullptr, nullptr);
    *error = result == SOCKET_ERROR ? WSAGetLastError() : 0;
    if (*error != WSAEWOULDBLOCK) return result;
    Sleep(1);
  } while (GetTickCount64() < end);
  return result;
}
int ReadVector(SOCKET value, char* byte, DWORD* received, int* error) {
  const ULONGLONG end = GetTickCount64() + 1000;
  int result;
  do {
    WSABUF buffer{1, byte};
    DWORD flags = 0;
    *received = 0;
    result = WSARecv(value, &buffer, 1, received, &flags, nullptr, nullptr);
    *error = result == SOCKET_ERROR ? WSAGetLastError() : 0;
    if (*error != WSAEWOULDBLOCK) return result;
    Sleep(1);
  } while (GetTickCount64() < end);
  return result;
}
bool NativeImmediateControl(bool* supported) {
  *supported = false;
  Pair pair;
  if (!Open(&pair, 130, true, true) || Accept(&pair) != 0) return false;
  char byte = 0;
  int error = 0;
  if (send(pair.duplicate, "N", 1, 0) != 1 || ReadByte(pair.accepted, &byte, &error) != 1 || byte != 'N')
    return false;
  u_long blocking = 0;
  if (ioctlsocket(pair.duplicate, FIONBIO, &blocking) != 0 ||
      ioctlsocket(pair.accepted, FIONBIO, &blocking) != 0 || closesocket(pair.duplicate) != 0) return false;
  pair.duplicate = INVALID_SOCKET;
  const SOCKET exported = Duplicate(pair.accepted);
  if (exported == INVALID_SOCKET) return false;
  if (closesocket(pair.accepted) != 0) { closesocket(exported); return false; }
  pair.accepted = exported;
  DWORD timeout = 1000;
  for (SOCKET value : {pair.source, pair.accepted}) {
    if (ioctlsocket(value, FIONBIO, &blocking) != 0 ||
        setsockopt(value, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) != 0)
      return false;
  }
  DWORD count = 0;
  if (send(pair.source, "A", 1, 0) != 1 || ReadVector(pair.accepted, &byte, &count, &error) != 0 ||
      count != 1 || byte != 'A' || send(pair.accepted, "Q", 1, 0) != 1 ||
      ReadVector(pair.source, &byte, &count, &error) != 0 || count != 1 || byte != 'Q') return false;
  WSAPROTOCOL_INFOW info{};
  const int duplicate_result = WSADuplicateSocketW(pair.source, GetCurrentProcessId(), &info);
  const int duplicate_error = duplicate_result == 0 ? 0 : WSAGetLastError();
  const SOCKET control = duplicate_result == 0
      ? WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0,
                   WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT) : INVALID_SOCKET;
  const int create_error = control == INVALID_SOCKET ? WSAGetLastError() : 0;
  if (control == INVALID_SOCKET) {
    std::printf("native_immediate_control owner_closed=1 accepted_owner_closed=1 duplicate_error=%d create_error=%d supported=0\n",
                duplicate_error, create_error);
    return true;
  }
  // Exactly the production sequence: no query, receive, or mode update on
  // the new provider descriptor before shutdown, and close before peer I/O.
  const int shut = shutdown(control, SD_SEND);
  const int shutdown_error = shut == 0 ? 0 : WSAGetLastError();
  const int closed = closesocket(control);
  const int close_error = closed == 0 ? 0 : WSAGetLastError();
  if (closed != 0) pair.duplicate = control;
  char eof_byte = 0, reverse_byte = 0, raw_byte = 0;
  DWORD eof_count = 0, reverse_count = 0;
  int eof_error = 0, raw_eof_error = 0, reverse_error = 0, raw_reverse_error = 0;
  const int eof_result = shut == 0 ? ReadVector(pair.accepted, &eof_byte, &eof_count, &eof_error) : -2;
  const int raw_eof = shut == 0 ? ReadByte(pair.accepted, &raw_byte, &raw_eof_error) : -2;
  const int reverse_sent = send(pair.accepted, "R", 1, 0);
  const int reverse_result = reverse_sent == 1 ? ReadVector(pair.source, &reverse_byte, &reverse_count, &reverse_error) : -2;
  const int raw_reverse = reverse_result < 0 && reverse_sent == 1
      ? ReadByte(pair.source, &raw_byte, &raw_reverse_error) : -2;
  *supported = shut == 0 && closed == 0 && eof_result == 0 && eof_count == 0 && raw_eof == 0 &&
               reverse_result == 0 && reverse_count == 1 && reverse_byte == 'R';
  std::printf("native_immediate_control owner_closed=1 accepted_owner_closed=1 wide_api=1 flags=129 "
              "temp_unprimed=1 shutdown_result=%d shutdown_error=%d temp_close_result=%d temp_close_error=%d "
              "accepted_wsarecv_result=%d accepted_wsarecv_count=%lu accepted_wsarecv_error=%d "
              "accepted_raw_eof=%d accepted_raw_error=%d original_wsarecv_result=%d original_wsarecv_count=%lu "
              "original_wsarecv_error=%d original_byte=%d original_raw_reverse=%d original_raw_error=%d "
              "supported=%d\n", shut, shutdown_error, closed, close_error, eof_result, eof_count, eof_error,
              raw_eof, raw_eof_error, reverse_result, reverse_count, reverse_error, int(reverse_byte),
              raw_reverse, raw_reverse_error, int(*supported));
  return closed == 0;
}
bool NativeBoundOwnerControl(bool* supported) {
  *supported = false;
  Pair pair;
  if (!Open(&pair, 140, true, true) || Accept(&pair) != 0) return false;
  const SOCKET owner = pair.duplicate;
  char byte = 0;
  int error = 0;
  if (send(owner, "N", 1, 0) != 1 || ReadByte(pair.accepted, &byte, &error) != 1 || byte != 'N') return false;
  u_long blocking = 0;
  if (ioctlsocket(owner, FIONBIO, &blocking) != 0 || ioctlsocket(pair.accepted, FIONBIO, &blocking) != 0)
    return false;
  const SOCKET exported = Duplicate(pair.accepted);
  if (exported == INVALID_SOCKET) return false;
  if (closesocket(pair.accepted) != 0) { closesocket(exported); return false; }
  pair.accepted = exported;
  DWORD timeout = 1000;
  for (SOCKET value : {pair.source, pair.accepted}) {
    if (ioctlsocket(value, FIONBIO, &blocking) != 0 ||
        setsockopt(value, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) != 0)
      return false;
  }
  DWORD count = 0;
  if (send(pair.source, "A", 1, 0) != 1 || ReadVector(pair.accepted, &byte, &count, &error) != 0 ||
      count != 1 || byte != 'A' || send(pair.accepted, "Q", 1, 0) != 1 ||
      ReadVector(pair.source, &byte, &count, &error) != 0 || count != 1 || byte != 'Q') return false;
  // The descriptor which performed the real bind/connect/nonce send stays
  // owned by the canonical registry. Control never uses a reconstructed alias.
  const int shut = shutdown(owner, SD_SEND);
  const int shutdown_error = shut == 0 ? 0 : WSAGetLastError();
  char eof_byte = 0, reverse_byte = 0;
  DWORD eof_count = 0, reverse_count = 0, source_eof_count = 0;
  int eof_error = 0, reverse_error = 0, source_eof_error = 0;
  const int eof_result = shut == 0 ? ReadVector(pair.accepted, &eof_byte, &eof_count, &eof_error) : -2;
  const int reverse_sent = send(pair.accepted, "R", 1, 0);
  const int reverse_result = reverse_sent == 1
      ? ReadVector(pair.source, &reverse_byte, &reverse_count, &reverse_error) : -2;
  const int accepted_shutdown = shutdown(pair.accepted, SD_SEND);
  const int accepted_shutdown_error = accepted_shutdown == 0 ? 0 : WSAGetLastError();
  const int source_eof = accepted_shutdown == 0
      ? ReadVector(pair.source, &eof_byte, &source_eof_count, &source_eof_error) : -2;
  const auto live_stream = [](SOCKET value) {
    int type = -1, length = sizeof(type);
    return getsockopt(value, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &length) == 0 &&
        length == sizeof(type) && type == SOCK_STREAM;
  };
  const bool original_live = live_stream(pair.source), survivor_live = live_stream(pair.survivor);
  const bool owner_live = live_stream(owner);
  *supported = shut == 0 && eof_result == 0 && eof_count == 0 && reverse_result == 0 &&
      reverse_count == 1 && reverse_byte == 'R' && accepted_shutdown == 0 && source_eof == 0 &&
      source_eof_count == 0 && original_live && survivor_live && owner_live;
  std::printf("native_bound_owner_control complete=1 owner_retained=1 accepted_owner_closed=1 "
              "shutdown_result=%d shutdown_error=%d accepted_wsarecv_result=%d accepted_wsarecv_count=%lu "
              "accepted_wsarecv_error=%d reverse_result=%d reverse_count=%lu reverse_error=%d reverse_byte=%d "
              "accepted_shutdown_result=%d accepted_shutdown_error=%d source_eof_result=%d source_eof_count=%lu "
              "source_eof_error=%d original_handle_live=%d survivor_handle_live=%d owner_handle_live=%d supported=%d\n",
              shut, shutdown_error, eof_result, eof_count, eof_error, reverse_result, reverse_count, reverse_error,
              int(reverse_byte), accepted_shutdown, accepted_shutdown_error, source_eof, source_eof_count,
              source_eof_error, int(original_live), int(survivor_live), int(owner_live), int(*supported));
  return true;
}

bool NativeControlContext(unsigned kind, bool* supported) {
  *supported = false;
  Pair pair;
  if (!Open(&pair, 110 + kind, true) || Accept(&pair) != 0) {
    std::printf("native_control_context_case=%u setup=failed error=%d\n", kind, WSAGetLastError());
    return false;
  }
  // The real bind/connect owner exchanges a private byte before release,
  // matching completion of the broker association before caller I/O.
  char proof = 0;
  int proof_error = 0;
  if (send(pair.duplicate, "N", 1, 0) != 1 || ReadByte(pair.accepted, &proof, &proof_error) != 1 || proof != 'N')
    return false;
  int duplicate_error = 0;
  SOCKET control = kind == 3 ? ProviderDuplicate(pair.duplicate, &duplicate_error) : pair.source;
  const int owner_closed = closesocket(pair.duplicate);
  const int owner_close_error = owner_closed == 0 ? 0 : WSAGetLastError();
  if (owner_closed == 0) pair.duplicate = INVALID_SOCKET;
  else {
    if (kind == 3 && control != INVALID_SOCKET) closesocket(control);
    std::printf("native_control_context_case=%u owner_closed=0 owner_close_error=%d\n", kind, owner_close_error);
    return false;
  }
  if (kind == 1) {
    control = Duplicate(pair.source);
    duplicate_error = control == INVALID_SOCKET ? static_cast<int>(GetLastError()) : 0;
  } else if (kind == 2) control = ProviderDuplicate(pair.source, &duplicate_error);
  const char* method = kind == 0 ? "original" : kind == 1 ? "fresh_DuplicateHandle" :
                       kind == 2 ? "WSADuplicate_from_survivor" : "WSADuplicate_from_owner";
  if (control == INVALID_SOCKET) {
    std::printf("native_control_context_case=%u method=%s owner_closed=1 owner_close_error=0 "
                "duplicate_error=%d control_available=0 characterization_complete=1\n", kind, method, duplicate_error);
    return true;
  }
  const bool separate = control != pair.source;
  char from_byte = 0, recv_byte = 0, drained = 0, reverse_byte = 0, eof_byte = 0;
  DWORD from_count = 0, recv_count = 0;
  int from_error = 0, recv_error = 0, drain_error = 0, eof_error = 0, reverse_error = 0;
  const int queued = send(pair.accepted, "Q", 1, 0);
  const int from_result = queued == 1 ? PeekVector(control, true, &from_byte, &from_count, &from_error) : -2;
  const int recv_result = queued == 1 ? PeekVector(control, false, &recv_byte, &recv_count, &recv_error) : -2;
  const int drain_result = queued == 1 ? ReadByte(control, &drained, &drain_error) : -2;
  const int shut = shutdown(control, SD_SEND);
  const int shutdown_error = shut == 0 ? 0 : WSAGetLastError();
  const int peer_eof = shut == 0 ? ReadByte(pair.accepted, &eof_byte, &eof_error) : -2;
  const int reverse_sent = send(pair.accepted, "R", 1, 0);
  const int reverse_received = reverse_sent == 1 ? ReadByte(control, &reverse_byte, &reverse_error) : -2;
  const bool controls = shut == 0 && peer_eof == 0 && reverse_received == 1 && reverse_byte == 'R';
  *supported = controls && from_result == 0 && from_count == 1 && from_byte == 'Q' &&
               recv_result == 0 && recv_count == 1 && recv_byte == 'Q';
  std::printf("native_control_context_case=%u method=%s owner_closed=1 owner_close_error=0 duplicate_error=%d "
              "control_available=1 queued=%d wsarecvfrom_result=%d wsarecvfrom_error=%d wsarecvfrom_count=%lu "
              "wsarecvfrom_byte=%d wsarecv_result=%d wsarecv_error=%d wsarecv_count=%lu wsarecv_byte=%d "
              "raw_recv=%d raw_recv_error=%d raw_recv_byte=%d shutdown_result=%d shutdown_error=%d "
              "peer_eof=%d peer_eof_error=%d reverse_received=%d reverse_error=%d reverse_byte=%d "
              "real_half_close=%d characterization_complete=1\n", kind, method, duplicate_error,
              queued, from_result, from_error, from_count, int(from_byte), recv_result, recv_error, recv_count,
              int(recv_byte), drain_result, drain_error, int(drained), shut, shutdown_error, peer_eof, eof_error,
              reverse_received, reverse_error, int(reverse_byte), int(controls));
  if (separate && closesocket(control) != 0) return false;
  return queued == 1 && drain_result == 1 && drained == 'Q';
}
bool NativeReceiveContext(bool survivor, bool* supported) {
  *supported = false;
  Pair pair;
  if (!Open(&pair, 120 + unsigned(survivor), true) || Accept(&pair) != 0) return false;
  char proof = 0;
  int proof_error = 0;
  if (send(pair.duplicate, "N", 1, 0) != 1 || ReadByte(pair.accepted, &proof, &proof_error) != 1 || proof != 'N')
    return false;
  if (closesocket(pair.duplicate) != 0) return false;
  pair.duplicate = INVALID_SOCKET;
  const SOCKET caller = survivor ? pair.survivor : pair.source;
  u_long blocking = 0;
  DWORD timeout = 100;
  if (ioctlsocket(caller, FIONBIO, &blocking) != 0 ||
      setsockopt(caller, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) != 0)
    return false;
  char absent = 0;
  WSABUF empty_buffer{1, &absent};
  DWORD count = 0, flags = 0;
  const ULONGLONG start = GetTickCount64();
  const int empty_result = WSARecv(caller, &empty_buffer, 1, &count, &flags, nullptr, nullptr);
  const int empty_error = empty_result == SOCKET_ERROR ? WSAGetLastError() : 0;
  const ULONGLONG waited = GetTickCount64() - start;
  const DWORD empty_count = count;
  timeout = 1000;
  if (setsockopt(caller, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) != 0)
    return false;
  char first[2]{}, second[2]{};
  WSABUF buffers[2]{{2, first}, {2, second}};
  const int queued = send(pair.accepted, "ABCD", 4, 0);
  count = 0; flags = 0;
  const int scatter_result = queued == 4 ? WSARecv(caller, buffers, 2, &count, &flags, nullptr, nullptr) : -2;
  const int scatter_error = scatter_result == SOCKET_ERROR ? WSAGetLastError() : 0;
  const bool scatter = scatter_result == 0 && count == 4 && std::memcmp(first, "AB", 2) == 0 &&
                       std::memcmp(second, "CD", 2) == 0;
  const bool waited_for_timeout = empty_result == SOCKET_ERROR &&
      (empty_error == WSAETIMEDOUT || empty_error == WSAEWOULDBLOCK) && waited >= 50;
  *supported = waited_for_timeout && scatter;
  std::printf("native_wsarecv_owner_closed=1 alias=%s empty_result=%d empty_error=%d empty_count=%lu "
              "empty_wait_ms=%llu actual_timeout=%d scatter_queued=%d scatter_result=%d scatter_error=%d "
              "scatter_count=%lu scatter_first=%d,%d scatter_second=%d,%d actual_scatter=%d characterization_complete=1\n",
              survivor ? "survivor" : "original", empty_result, empty_error, empty_count,
              static_cast<unsigned long long>(waited), int(waited_for_timeout), queued, scatter_result,
              scatter_error, count, int(first[0]), int(first[1]), int(second[0]), int(second[1]), int(scatter));
  return queued == 4;
}
bool Probe(unsigned index, bool before_accept, int payload, bool with_shutdown, bool* immediate,
           bool actual_owner = false) {
  Pair pair;
  if (!Open(&pair, index, actual_owner, actual_owner)) {
    std::printf("probe_setup=failed case=%u native_error=%d\n", index, WSAGetLastError());
    return false;
  }
  if (!before_accept && Accept(&pair) != 0) {
    std::printf("probe_accept=failed case=%u native_error=%d\n", index, WSAGetLastError());
    return false;
  }
  char nonce[32];
  std::memset(nonce, 0x6d, sizeof(nonce));
  const int sent = send(actual_owner ? pair.duplicate : pair.source, nonce, payload, 0);
  if (sent != payload) {
    std::printf("probe_send=failed case=%u sent=%d native_error=%d\n", index, sent, WSAGetLastError());
    return false;
  }
  const linger abortive{1, 0};
  const int configured = setsockopt(pair.duplicate, SOL_SOCKET, SO_LINGER,
      reinterpret_cast<const char*>(&abortive), sizeof(abortive));
  const int option_error = configured == 0 ? 0 : WSAGetLastError();
  int shutdown_error = 0;
  if (with_shutdown && shutdown(pair.duplicate, SD_BOTH) != 0) shutdown_error = WSAGetLastError();
  if (closesocket(pair.duplicate) != 0) {
    std::printf("probe_close=failed case=%u native_error=%d\n", index, WSAGetLastError());
    return false;
  }
  pair.duplicate = INVALID_SOCKET;
  // Match the broker: clear abortive linger through an alias before the first
  // peer observation. Restoring the option must not undo the completed reset.
  const linger off{0, 0};
  const int restored = setsockopt(pair.source, SOL_SOCKET, SO_LINGER,
      reinterpret_cast<const char*>(&off), sizeof(off));
  const int restore_error = restored == 0 ? 0 : WSAGetLastError();
  int type = -1, length = sizeof(type);
  const bool original_handle_live = getsockopt(pair.source, SOL_SOCKET, SO_TYPE,
      reinterpret_cast<char*>(&type), &length) == 0 && length == sizeof(type) && type == SOCK_STREAM;
  type = -1;
  length = sizeof(type);
  const bool survivor_handle_live = getsockopt(pair.survivor, SOL_SOCKET, SO_TYPE,
      reinterpret_cast<char*>(&type), &length) == 0 && length == sizeof(type) && type == SOCK_STREAM;
  int accepted_error = 0;
  if (before_accept) accepted_error = Accept(&pair);
  int received = -2, receive_error = 0, first_received = -2, first_error = 0;
  if (accepted_error == 0) {
    const ULONGLONG end = GetTickCount64() + 1000;
    do {
      received = recv(pair.accepted, nonce, sizeof(nonce), MSG_PEEK);
      receive_error = received == SOCKET_ERROR ? WSAGetLastError() : 0;
      if (first_received == -2) { first_received = received; first_error = receive_error; }
      if (receive_error != WSAEWOULDBLOCK) break;
      Sleep(1);
    } while (GetTickCount64() < end);
  }
  *immediate = option_error == 0 && restore_error == 0 && original_handle_live && survivor_handle_live &&
      (accepted_error == WSAECONNRESET || accepted_error == WSAECONNABORTED ||
      receive_error == WSAECONNRESET || receive_error == WSAECONNABORTED);
  std::printf("case=%u actual_bind_connect_owner=%d abort_before_accept=%d queued_nonce_bytes=%d shutdown_both=%d "
              "linger_option_error=%d shutdown_error=%d linger_restore_error=%d original_handle_live=%d "
              "survivor_handle_live=%d accept_error=%d first_peek_result=%d first_peek_error=%d "
              "peek_result=%d peek_error=%d immediate_peer_reset=%d\n",
              index, int(actual_owner), int(before_accept), payload, int(with_shutdown), option_error, shutdown_error,
              restore_error, int(original_handle_live), int(survivor_handle_live), accepted_error,
              first_received, first_error, received, receive_error, int(*immediate));
  const bool accept_observed = accepted_error == 0 || accepted_error == WSAECONNRESET ||
                              accepted_error == WSAECONNABORTED || accepted_error == WSAETIMEDOUT;
  const bool receive_observed = accepted_error != 0 || received >= 0 || receive_error == WSAECONNRESET ||
                               receive_error == WSAECONNABORTED || receive_error == WSAEWOULDBLOCK;
  return original_handle_live && survivor_handle_live && accept_observed && receive_observed;
}
}

int main() {
  WSADATA startup{};
  const int status = WSAStartup(MAKEWORD(2, 2), &startup);
  if (status) { std::printf("probe_startup=failed native_error=%d\n", status); return 2; }
  const bool names_complete = NameGenerations();
  if (!names_complete) std::printf("native_names_characterization=failed\n");
  const bool contexts_complete = BrokerProviderContext();
  if (!contexts_complete) std::printf("native_broker_context_characterization=failed\n");
  unsigned control_cases = 0;
  bool control_supported[4]{};
  for (unsigned kind = 0; kind < 4; ++kind) if (NativeControlContext(kind, &control_supported[kind])) ++control_cases;
  std::printf("native_control_context_characterization_complete=%d cases_completed=%u\n",
              int(control_cases == 4), control_cases);
  bool original_stream_receive = false, survivor_stream_receive = false;
  const bool original_receive = NativeReceiveContext(false, &original_stream_receive);
  const bool survivor_receive = NativeReceiveContext(true, &survivor_stream_receive);
  bool immediate_supported = false;
  const bool immediate_control_complete = NativeImmediateControl(&immediate_supported);
  std::printf("native_provider_control_diagnostics_complete=%d primed_documented_shutdown=%d "
              "original_stream_receive=%d survivor_stream_receive=%d immediate_control_complete=%d "
              "immediate_control_supported=%d\n", int(control_cases == 4 && immediate_control_complete),
              int(control_supported[2]), int(original_stream_receive), int(survivor_stream_receive),
              int(immediate_control_complete), int(immediate_supported));
  bool all_immediate = true;
  unsigned index = 0, completed = 0;
  for (bool before_accept : {false, true}) for (int payload : {1, 32}) for (bool with_shutdown : {false, true}) {
    bool immediate = false;
    if (!Probe(++index, before_accept, payload, with_shutdown, &immediate)) continue;
    ++completed;
    if (!with_shutdown) all_immediate &= immediate;
  }
  std::printf("native_duplicate_abort_characterization_complete=%d cases_completed=%u "
              "all_one_alias_abort_cases_reset_peer=%d\n", int(completed == 8), completed,
              int(completed == 8 && all_immediate));
  // Exact production primitives run after the arbitrary-alias/temporary
  // descriptor cases above, including their native handle and provider churn.
  bool owner_control = false;
  const bool owner_control_complete = NativeBoundOwnerControl(&owner_control);
  bool owner_abort = true;
  unsigned owner_abort_completed = 0, owner_case = 200;
  for (bool before_accept : {false, true}) for (int payload : {1, 32}) {
    bool immediate = false;
    if (Probe(++owner_case, before_accept, payload, false, &immediate, true))
      ++owner_abort_completed;
    owner_abort &= immediate;
  }
  owner_abort &= owner_abort_completed == 4;
  const bool required = owner_control_complete && owner_control && owner_abort &&
                        original_stream_receive && survivor_stream_receive;
  std::printf("native_bound_owner_abort_complete=%d cases_completed=%u all_owner_abort_cases_reset_peer=%d\n",
              int(owner_abort_completed == 4), owner_abort_completed, int(owner_abort));
  std::printf("native_required_bound_owner_capabilities=%d owner_control=%d owner_abort=%d "
              "original_stream_receive=%d survivor_stream_receive=%d\n", int(required), int(owner_control),
              int(owner_abort), int(original_stream_receive), int(survivor_stream_receive));
  WSACleanup();
  return completed == 8 && names_complete && contexts_complete && control_cases == 4 &&
         original_receive && survivor_receive && immediate_control_complete && required ? 0 : 2;
}
