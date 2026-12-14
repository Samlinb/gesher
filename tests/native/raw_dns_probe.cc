// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Headless lowbox caller; CI checks actual PE imports for desktop/network DLLs.
#include <winsock2.h>
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include "../../compat/binder/raw_dns_wire.h"
#include "../../compat/posix/src/binder_wire.h"
#include "../../compat/posix/include/gesher/binder_bootstrap.h"
namespace wire = gesher::binder_wire;
namespace launch = gesher::binder_bootstrap;
void Require(bool ok, const char* stage) {
  if (!ok) { std::fprintf(stderr,"raw DNS lowbox: %s win32=%lu\n",stage,GetLastError()); std::exit(1); }
}
struct Close { void operator()(void* value) const { CloseHandle(value); } };
using FixtureHandle = std::unique_ptr<void,Close>;
FixtureHandle Connect(const wchar_t* name) {
  const auto deadline = GetTickCount64() + 6000;
  do {
    HANDLE pipe = CreateFileW(name, wire::kPipeClientAccess, 0, nullptr, OPEN_EXISTING,
        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe != INVALID_HANDLE_VALUE) return FixtureHandle(pipe);
    if (GetLastError() != ERROR_PIPE_BUSY && GetLastError() != ERROR_FILE_NOT_FOUND) break;
    Sleep(2);
  } while (GetTickCount64() < deadline);
  Require(false, "connect exact raw-DNS fixture endpoint"); return {};
}
struct RequestBytes {
  std::vector<uint8_t> bytes;
  template<class T> void Put(const T& value) {
    const auto* data = reinterpret_cast<const uint8_t*>(&value); bytes.insert(bytes.end(),data,data+sizeof(value));
  }
};
void RawDnsClient(const wchar_t* name, uint32_t index, int mode) {
  namespace dns = gesher::raw_dns;
  const auto pipe = Connect(name);
  DWORD state = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  Require(SetNamedPipeHandleState(pipe.get(), &state, nullptr, nullptr), "nonblocking actual raw-DNS caller pipe");
  std::vector<uint8_t> packet{0x13,0x57,1,0,0,1,0,0,0,0,0,0,7,'e','x','a','m','p','l','e',3,'c','o','m',0,0,1,0,1};
  if (mode == 5) {
    packet = {0x24,0x68,1,0,0,1,0,0,0,0,0,0,22,'g','e','s','h','e','r','-','r','a','w','-','d','n','s','-','m','i','s','s','i','n','g',7,'i','n','v','a','l','i','d',0,0,1,0,1};
  }
  if (mode == 4) packet.resize(dns::kMaxPacket + 1, 0);
  dns::Request operation; operation.interface_index = mode == 2 ? 0x7fffffffu : index;
  operation.flags = mode == 3 ? 8 : 3;
  operation.length = static_cast<uint32_t>(packet.size()); operation.budget_ms = 15000;
  RequestBytes request; request.Put<uint32_t>(wire::kRawDns); request.Put<uint32_t>(wire::kMagic);
  request.Put<uint32_t>(wire::kVersion); request.Put(operation);
  const auto deadline = GetTickCount64() + 20000;
  const uint32_t size = static_cast<uint32_t>(request.bytes.size());
  Require(launch::Transfer(pipe.get(), const_cast<uint32_t*>(&size), sizeof(size), true, deadline), "raw-DNS frame length");
  for (size_t offset = 0; offset < request.bytes.size();) {
    const DWORD count = static_cast<DWORD>((std::min<size_t>)(32768, request.bytes.size() - offset));
    Require(launch::Transfer(pipe.get(), request.bytes.data() + offset, count, true, deadline), "actual raw-DNS request bytes");
    offset += count;
  }
  int32_t ready = 0;
  const bool admitted = launch::Transfer(pipe.get(), &ready, sizeof(ready), false, deadline);
  if (mode == 3 || mode == 4 || mode == 6) {
    Require(!admitted, "malformed/oversized/unregistered raw DNS is refused before admission"); return;
  }
  Require(admitted, "actual raw DNS typed admission reply");
  if (mode == 1 || mode == 7) {
    Require(ready == (mode == 1 ? WSAEACCES : WSATRY_AGAIN), "actual permission/quota refusal before bulk payload");
    uint32_t receipt = 0x52444e31;
    Require(launch::Transfer(pipe.get(), &receipt, sizeof(receipt), true, deadline), "acknowledge exact refused admission");
    return;
  }
  Require(!ready, "actual lowbox INTERNET-only DNS admitted");
  if (mode == 8) return;  // Actual close during admitted bulk upload.
  for (size_t offset = 0; offset < packet.size();) {
    const DWORD count = static_cast<DWORD>((std::min<size_t>)(32768, packet.size() - offset));
    Require(launch::Transfer(pipe.get(), packet.data() + offset, count, true, deadline), "actual admitted DNS raw bytes");
    offset += count;
  }
  if (mode == 9) return;  // Actual close after upload, without response/receipt.
  uint32_t reply_size = 0;
  const bool received = launch::Transfer(pipe.get(), &reply_size, sizeof(reply_size), false, deadline);
  dns::Reply reply{};
  Require(received && reply_size >= sizeof(reply) && reply_size <= sizeof(reply) + dns::kMaxPacket &&
      launch::Transfer(pipe.get(), &reply, sizeof(reply), false, deadline) &&
      reply.length == reply_size - sizeof(reply), "bounded actual raw-DNS reply");
  std::vector<uint8_t> answer(reply.length);
  for (size_t offset = 0; offset < answer.size();) {
    const DWORD count = static_cast<DWORD>((std::min<size_t>)(32768, answer.size() - offset));
    Require(launch::Transfer(pipe.get(), answer.data() + offset, count, false, deadline), "actual raw-DNS answer bytes");
    offset += count;
  }
  std::fprintf(stderr, "Raw DNS wire result: mode=%d interface=%lu error=%ld length=%lu id=%d flags=%d rcode=%d expected_id=%u expected_rcode=%d\n",
      mode, static_cast<unsigned long>(index), static_cast<long>(reply.error), static_cast<unsigned long>(reply.length),
      answer.size() >= 2 ? (static_cast<int>(answer[0]) << 8) | answer[1] : -1,
      answer.size() >= 3 ? answer[2] : -1, answer.size() >= 4 ? answer[3] & 15 : -1,
      (static_cast<unsigned>(packet[0]) << 8) | packet[1], mode == 5 ? 3 : 0);
  uint32_t receipt = 0x52444e31;
  Require(launch::Transfer(pipe.get(), &receipt, sizeof(receipt), true, deadline), "retain complete actual raw-DNS response before disconnect");
  if (mode == 1) Require(reply.error == WSAEACCES && answer.empty(), "actual INTERNET denial without native/default fallback");
  else if (mode == 2) Require(reply.error == dns::kNoNetwork && answer.empty(), "missing selected interface never falls back");
  else if (mode == 7) Require(reply.error == WSATRY_AGAIN && answer.empty(), "actual per-installation work quota enforced");
  else Require(!reply.error && answer.size() >= 12 && answer[0] == packet[0] && answer[1] == packet[1] &&
      (answer[2] & 0x80) && (answer[3] & 15) == (mode == 5 ? 3 : 0), "configured DNS returned real matching wire response");
}

int main(int argc, char** argv) {
  if(argc != 4) return 2;
  std::wstring name(argv[1],argv[1]+std::strlen(argv[1]));
  RawDnsClient(name.c_str(),static_cast<uint32_t>(std::strtoul(argv[2],nullptr,10)),std::atoi(argv[3]));
  return 0;
}
