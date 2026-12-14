// gesher-base: name resolution (<netdb.h>), address text (<arpa/inet.h>),
// and network interfaces (<net/if.h>, <ifaddrs.h>), over winsock.cc.
//
// Legacy host/service lookups copy Winsock data into deeply owned Linux-layout
// thread-local objects. Reentrant/database-enumeration APIs remain separate work.
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <limits.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

#include <gesher/fork.h>
#include <gesher/inet.h>

#include <string>
#include <vector>
#include <utility>

#include "linux_socket.h"
#include "socket_internal.h"

namespace ws = gesher::ws;
using namespace gesher::sock;

namespace {

int ToGaiError(ws::GaiError error) {
  switch (error) {
    case ws::GaiError::kOk: return 0;
    case ws::GaiError::kBadFlags: return EAI_BADFLAGS;
    case ws::GaiError::kNoName: return EAI_NONAME;
    case ws::GaiError::kAgain: return EAI_AGAIN;
    case ws::GaiError::kFail: return EAI_FAIL;
    case ws::GaiError::kNoData: return EAI_NODATA;
    case ws::GaiError::kFamily: return EAI_FAMILY;
    case ws::GaiError::kSocktype: return EAI_SOCKTYPE;
    case ws::GaiError::kService: return EAI_SERVICE;
    case ws::GaiError::kMemory: return EAI_MEMORY;
    case ws::GaiError::kSystem: return EAI_SYSTEM;
    case ws::GaiError::kOverflow: return EAI_OVERFLOW;
  }
  return EAI_FAIL;
}

constexpr int kKnownAiFlags = AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST | AI_NUMERICSERV |
                              AI_V4MAPPED | AI_ALL | AI_ADDRCONFIG;

int ToAiFlags(int flags) {
  int result = 0;
  if (flags & AI_PASSIVE) result |= ws::kAiPassive;
  if (flags & AI_CANONNAME) result |= ws::kAiCanonName;
  if (flags & AI_NUMERICHOST) result |= ws::kAiNumericHost;
  if (flags & AI_NUMERICSERV) result |= ws::kAiNumericServ;
  if (flags & AI_V4MAPPED) result |= ws::kAiV4Mapped;
  if (flags & AI_ALL) result |= ws::kAiAll;
  if (flags & AI_ADDRCONFIG) result |= ws::kAiAddrConfig;
  return result;
}

// One allocation per result: the addrinfo, its address and its name.
struct AddrInfoBlock {
  addrinfo info;
  sockaddr_storage address;
  char name[];  // ai_canonname, when present
};

}  // namespace

extern "C" {

int getaddrinfo(const char* node, const char* service, const struct addrinfo* hints,
                struct addrinfo** res) {
  return gesher_getaddrinfo_interface(node, service, hints, UINT32_MAX, res);
}

int gesher_getaddrinfo_interface(const char* node, const char* service, const struct addrinfo* hints,
                                uint32_t if_index, struct addrinfo** res) {
  if (res == nullptr) return EAI_FAIL;
  *res = nullptr;
  if (node == nullptr && service == nullptr) return EAI_NONAME;
  if (node != nullptr && gesher::InForkedChild() && !ws::BrokeredNameResolutionAvailable()) {
    // A forked child (gesher/fork.h, ADR 0092) cannot resolve names: Windows'
    // resolver (dnsapi) faults loading in a clone, and the shared resolver
    // runs on a thread pool the child has not. Numeric addresses still parse.
    unsigned char numeric[16];
    if (inet_pton(AF_INET, node, numeric) != 1 && inet_pton(AF_INET6, node, numeric) != 1) {
      errno = ENOSYS;
      return EAI_SYSTEM;
    }
  }
  if (node != nullptr && !gesher_inet_allowed()) {
    // No INTERNET permission (<gesher/inet.h>): only numeric addresses resolve.
    unsigned char numeric[16];
    if (ws::Pton(ws::Family::kInet, node, numeric) != 1 &&
        ws::Pton(ws::Family::kInet6, node, numeric) != 1) {
      errno = EACCES;
      return EAI_SYSTEM;
    }
  }
  ws::AddrInfo ws_hints;
  if (hints != nullptr) {
    if ((hints->ai_flags & ~kKnownAiFlags) != 0) return EAI_BADFLAGS;
    ws_hints.flags = ToAiFlags(hints->ai_flags);
    ws_hints.family = ToFamily(hints->ai_family);
    if (ws_hints.family != ws::Family::kUnspec && ws_hints.family != ws::Family::kInet &&
        ws_hints.family != ws::Family::kInet6) {
      return EAI_FAMILY;
    }
    if (hints->ai_socktype != 0) {
      ws_hints.type = ToType(hints->ai_socktype);
      if (ws_hints.type == ws::Type::kOther) return EAI_SOCKTYPE;
    }
    ws_hints.protocol = hints->ai_protocol;
  }
  std::vector<ws::AddrInfo> results;
  ws::GaiError error =
      ws::Resolve(node, service, hints != nullptr ? &ws_hints : nullptr, &results, if_index);
  if (error != ws::GaiError::kOk) return ToGaiError(error);

  addrinfo** tail = res;
  for (size_t i = 0; i < results.size(); ++i) {
    const ws::AddrInfo& r = results[i];
    // Linux gives the canonical name in the first result only.
    size_t name_len = i == 0 && !r.canonname.empty() ? r.canonname.size() + 1 : 0;
    auto* block = static_cast<AddrInfoBlock*>(calloc(1, sizeof(AddrInfoBlock) + name_len));
    if (block == nullptr) {
      freeaddrinfo(*res);
      *res = nullptr;
      return EAI_MEMORY;
    }
    socklen_t len = sizeof(block->address);
    FromAddress(r.address, reinterpret_cast<sockaddr*>(&block->address), &len);
    block->info.ai_flags = hints != nullptr ? hints->ai_flags : 0;
    block->info.ai_family = FromFamily(r.family);
    block->info.ai_socktype = FromType(r.type);
    block->info.ai_protocol = r.protocol;
    block->info.ai_addrlen = len;
    block->info.ai_addr = reinterpret_cast<sockaddr*>(&block->address);
    if (name_len > 0) {
      memcpy(block->name, r.canonname.c_str(), name_len);
      block->info.ai_canonname = block->name;
    }
    *tail = &block->info;
    tail = &block->info.ai_next;
  }
  return 0;
}

int gesher_resolve_interface(const char* host, uint32_t if_index, char** addresses) {
  if (addresses == nullptr || host == nullptr) return EINVAL;
  *addresses = nullptr;
  addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* list = nullptr;
  int error = gesher_getaddrinfo_interface(host, nullptr, &hints, if_index, &list);
  if (error != 0) return error == EAI_SYSTEM ? errno : EHOSTUNREACH;
  std::string text;
  for (auto* entry = list; entry != nullptr; entry = entry->ai_next) {
    char address[NI_MAXHOST];
    if (getnameinfo(entry->ai_addr, entry->ai_addrlen, address, sizeof(address),
                    nullptr, 0, NI_NUMERICHOST) == 0) {
      text += address;
      text += '\n';
    }
  }
  freeaddrinfo(list);
  if (text.empty()) return EHOSTUNREACH;
  *addresses = static_cast<char*>(malloc(text.size() + 1));
  if (*addresses == nullptr) return ENOMEM;
  memcpy(*addresses, text.c_str(), text.size() + 1);
  return 0;
}

void freeaddrinfo(struct addrinfo* res) {
  while (res != nullptr) {
    addrinfo* next = res->ai_next;
    free(res);  // the start of its AddrInfoBlock
    res = next;
  }
}

// glibc's messages.
const char* gai_strerror(int errcode) {
  switch (errcode) {
    case 0: return "Success";
    case EAI_BADFLAGS: return "Bad value for ai_flags";
    case EAI_NONAME: return "Name or service not known";
    case EAI_AGAIN: return "Temporary failure in name resolution";
    case EAI_FAIL: return "Non-recoverable failure in name resolution";
    case EAI_NODATA: return "No address associated with hostname";
    case EAI_FAMILY: return "ai_family not supported";
    case EAI_SOCKTYPE: return "ai_socktype not supported";
    case EAI_SERVICE: return "Servname not supported for ai_socktype";
    case EAI_ADDRFAMILY: return "Address family for hostname not supported";
    case EAI_MEMORY: return "Memory allocation failure";
    case EAI_SYSTEM: return "System error";
    case EAI_OVERFLOW: return "Argument buffer overflow";
    default: return "Unknown error";
  }
}

int getnameinfo(const struct sockaddr* addr, socklen_t addrlen, char* host, socklen_t hostlen,
                char* serv, socklen_t servlen, int flags) {
  // A forked child cannot look names up (see getaddrinfo).
  if (gesher::InForkedChild() && !ws::BrokeredNameResolutionAvailable() && host != nullptr && hostlen != 0 && (flags & NI_NUMERICHOST) == 0) {
    errno = ENOSYS;
    return EAI_SYSTEM;
  }
  if (host != nullptr && hostlen && !(flags & NI_NUMERICHOST) && !gesher_inet_allowed()) {
    errno = EACCES; return EAI_SYSTEM;
  }
  ws::Address address;
  if (!ToAddress(addr, addrlen, &address)) return EAI_FAMILY;
  if (address.family != ws::Family::kInet && address.family != ws::Family::kInet6) {
    return EAI_FAMILY;
  }
  int ws_flags = 0;
  if (flags & NI_NUMERICHOST) ws_flags |= ws::kNiNumericHost;
  if (flags & NI_NUMERICSERV) ws_flags |= ws::kNiNumericServ;
  if (flags & NI_NOFQDN) ws_flags |= ws::kNiNoFqdn;
  if (flags & NI_NAMEREQD) ws_flags |= ws::kNiNameReqd;
  if (flags & NI_DGRAM) ws_flags |= ws::kNiDgram;
  return ToGaiError(ws::ReverseResolve(address, hostlen > 0 ? host : nullptr, hostlen,
                                    servlen > 0 ? serv : nullptr, servlen, ws_flags));
}

int* __get_h_errno(void) {
  static thread_local int h_errno_value = 0;
  return &h_errno_value;
}

namespace {

static_assert(sizeof(hostent) == 32 && offsetof(hostent, h_addrtype) == 16);
static_assert(sizeof(hostent::h_addrtype) == 4 && offsetof(hostent, h_length) == 20);
static_assert(offsetof(hostent, h_addr_list) == 24);
static_assert(sizeof(servent) == 32 && offsetof(servent, s_port) == 16);
static_assert(sizeof(servent::s_port) == 4 && offsetof(servent, s_proto) == 24);

int HostErrorOut(ws::HostError error) {
  switch (error) {
    case ws::HostError::kOk: return NETDB_SUCCESS;
    case ws::HostError::kNotFound: return HOST_NOT_FOUND;
    case ws::HostError::kAgain: return TRY_AGAIN;
    case ws::HostError::kNoRecovery: return NO_RECOVERY;
    case ws::HostError::kNoData: return NO_DATA;
    case ws::HostError::kInternal: return NETDB_INTERNAL;
  }
  return NETDB_INTERNAL;
}

struct HostStorage {
  hostent entry{};
  ws::LegacyHost data;

  hostent* Publish(ws::LegacyHost&& value) {
    data = std::move(value);
    entry = {data.name, data.aliases, FromFamily(data.family),
             static_cast<int>(data.length), data.addresses};
    return &entry;
  }
};

struct ServiceStorage {
  servent entry{};
  ws::LegacyService data;

  servent* Publish(ws::LegacyService&& value) {
    data = std::move(value);
    entry = {data.name, data.aliases, data.port, data.protocol};
    return &entry;
  }
};

// Separate per-thread host and service storage, as bionic's res_static uses.
// Service calls cannot invalidate a held host result or change its h_errno.
thread_local HostStorage g_host;
thread_local ServiceStorage g_service;

hostent* HostFailure(int error) {
  h_errno = error;
  return nullptr;
}

hostent* HostSystemFailure(int error) {
  errno = error;
  return HostFailure(NETDB_INTERNAL);
}

bool NumericHostCandidate(const char* name) {
  const size_t length = strlen(name);
  if (length == 0 || name[length - 1] == '.') return false;
  if (name[0] >= '0' && name[0] <= '9'
      && strspn(name, "0123456789.") == length) return true;
  return strchr(name, ':') != nullptr
      && strspn(name, "0123456789abcdefABCDEF:.") == length;
}

}  // namespace

hostent* gethostbyname(const char* name) {
  if (name == nullptr) return HostSystemFailure(EINVAL);
  if (*name == '\0') return HostFailure(HOST_NOT_FOUND);
  ws::LegacyHost result;
  if (NumericHostCandidate(name)) {
    // Pinned bionic uses inet_pton, rejecting Winsock's shorthand 127.1.
    uint8_t address[4];
    if (ws::Pton(ws::Family::kInet, name, address) != 1) {
      return HostFailure(HOST_NOT_FOUND);
    }
    const size_t name_size = strlen(name) + 1;
    if (name_size > SIZE_MAX - 3 * sizeof(char*) - sizeof(address)) {
      return HostSystemFailure(EOVERFLOW);
    }
    result.storage.reset(static_cast<char*>(malloc(3 * sizeof(char*) + name_size + sizeof(address))));
    if (!result.storage) return HostSystemFailure(ENOMEM);
    result.aliases = reinterpret_cast<char**>(result.storage.get());
    result.aliases[0] = nullptr;
    result.addresses = result.aliases + 1;
    result.addresses[1] = nullptr;
    result.name = reinterpret_cast<char*>(result.addresses + 2);
    memcpy(result.name, name, name_size);
    result.addresses[0] = result.name + name_size;
    memcpy(result.addresses[0], address, sizeof(address));
    result.family = ws::Family::kInet;
    result.length = sizeof(address);
  } else {
    if (!gesher_inet_allowed()) return HostSystemFailure(EACCES);
    ws::HostError error = ws::LegacyHostByName(name, &result);
    if (error != ws::HostError::kOk) return HostFailure(HostErrorOut(error));
  }
  hostent* published = g_host.Publish(std::move(result));
  h_errno = NETDB_SUCCESS;
  return published;
}

hostent* gethostbyaddr(const void* address, socklen_t length, int family) {
  if (family != AF_INET && family != AF_INET6) return HostSystemFailure(EAFNOSUPPORT);
  if (length != (family == AF_INET ? 4u : 16u) || address == nullptr) {
    return HostSystemFailure(EINVAL);
  }
  in6_addr ipv6{};
  if (family == AF_INET6) {
    memcpy(&ipv6, address, sizeof(ipv6));
    if (IN6_IS_ADDR_LINKLOCAL(&ipv6) || IN6_IS_ADDR_SITELOCAL(&ipv6)) {
      return HostFailure(HOST_NOT_FOUND);
    }
    if (IN6_IS_ADDR_V4MAPPED(&ipv6) || IN6_IS_ADDR_V4COMPAT(&ipv6)) {
      address = ipv6.s6_addr + 12;
      family = AF_INET;
      length = 4;
    }
  }
  if (!gesher_inet_allowed()) return HostSystemFailure(EACCES);
  ws::LegacyHost result;
  ws::HostError error = ws::LegacyHostByAddress(address, length, ToFamily(family), &result);
  if (error != ws::HostError::kOk) return HostFailure(HostErrorOut(error));
  hostent* published = g_host.Publish(std::move(result));
  h_errno = NETDB_SUCCESS;
  return published;
}

servent* getservbyname(const char* name, const char* protocol) {
  if (name == nullptr) { errno = EINVAL; return nullptr; }
  ws::LegacyService result;
  if (!ws::LegacyServiceByName(name, protocol, &result)) return nullptr;
  // The pinned bionic database lookup matches its canonical name, not aliases.
  if (strcmp(result.name, name) != 0
      || (protocol != nullptr && strcmp(result.protocol, protocol) != 0)) return nullptr;
  return g_service.Publish(std::move(result));
}

servent* getservbyport(int port, const char* protocol) {
  if (port < 0 || port > 65535) return nullptr;
  ws::LegacyService result;
  if (!ws::LegacyServiceByPort(port, protocol, &result)) return nullptr;
  if (result.port != port || (protocol != nullptr && strcmp(result.protocol, protocol) != 0)) return nullptr;
  return g_service.Publish(std::move(result));
}

// --- address text -------------------------------------------------------------

int inet_pton(int af, const char* src, void* dst) {
  if (af != AF_INET && af != AF_INET6) return errno = EAFNOSUPPORT, -1;
  return ws::Pton(ToFamily(af), src, dst);
}

const char* inet_ntop(int af, const void* src, char* dst, socklen_t size) {
  if (af != AF_INET && af != AF_INET6) return errno = EAFNOSUPPORT, nullptr;
  return ws::Ntop(ToFamily(af), src, dst, size) ? dst : nullptr;
}

// The classic forms: a.b.c.d, a.b.c (c is 16 bits), a.b (b is 24 bits) and a
// (32 bits); each part decimal, octal (0...) or hex (0x...).
int inet_aton(const char* cp, struct in_addr* addr) {
  unsigned long long parts[4];
  int count = 0;
  const char* p = cp;
  for (;;) {
    if (count == 4) return 0;
    char* end;
    if (*p < '0' || *p > '9') return 0;  // strtoull would accept signs and spaces
    errno = 0;
    unsigned long long value = strtoull(p, &end, 0);
    if (end == p || errno == ERANGE || value > 0xFFFFFFFFull) return 0;
    parts[count++] = value;
    p = end;
    if (*p == '.') {
      ++p;
      continue;
    }
    if (*p != '\0') return 0;
    break;
  }
  unsigned long long result;
  switch (count) {
    case 1:
      result = parts[0];
      break;
    case 2:
      if (parts[0] > 0xFF || parts[1] > 0xFFFFFF) return 0;
      result = parts[0] << 24 | parts[1];
      break;
    case 3:
      if (parts[0] > 0xFF || parts[1] > 0xFF || parts[2] > 0xFFFF) return 0;
      result = parts[0] << 24 | parts[1] << 16 | parts[2];
      break;
    default:
      for (int i = 0; i < 4; ++i) {
        if (parts[i] > 0xFF) return 0;
      }
      result = parts[0] << 24 | parts[1] << 16 | parts[2] << 8 | parts[3];
      break;
  }
  if (addr != nullptr) addr->s_addr = __builtin_bswap32(static_cast<uint32_t>(result));
  return 1;
}

in_addr_t inet_addr(const char* cp) {
  in_addr addr;
  return inet_aton(cp, &addr) ? addr.s_addr : INADDR_NONE;
}

char* inet_ntoa(struct in_addr in) {
  static thread_local char buffer[16];
  const unsigned char* b = reinterpret_cast<const unsigned char*>(&in.s_addr);
  snprintf(buffer, sizeof(buffer), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
  return buffer;
}

}  // extern "C"

// --- interfaces -----------------------------------------------------------------

namespace {

unsigned ToIfFlags(unsigned flags) {
  unsigned result = 0;
  if (flags & ws::kIfUp) result |= IFF_UP;
  if (flags & ws::kIfRunning) result |= IFF_RUNNING;
  if (flags & ws::kIfLoopback) result |= IFF_LOOPBACK;
  if (flags & ws::kIfBroadcast) result |= IFF_BROADCAST;
  if (flags & ws::kIfMulticast) result |= IFF_MULTICAST;
  if (flags & ws::kIfPointToPoint) result |= IFF_POINTOPOINT;
  return result;
}

// One allocation per entry, freed by freeifaddrs.
struct IfAddrsBlock {
  ifaddrs ifa;
  sockaddr_storage address;
  sockaddr_storage netmask;
  sockaddr_storage broadcast;
  char name[IFNAMSIZ];
};
static_assert(offsetof(IfAddrsBlock, ifa) == 0, "freeifaddrs owns the complete entry allocation");

IfAddrsBlock* NewEntry(const ws::Interface& iface) {
  auto* block = static_cast<IfAddrsBlock*>(calloc(1, sizeof(IfAddrsBlock)));
  if (block == nullptr) return nullptr;
  snprintf(block->name, sizeof(block->name), "%s", iface.name.c_str());
  block->ifa.ifa_name = block->name;
  block->ifa.ifa_flags = ToIfFlags(iface.flags);
  return block;
}

// The netmask for a prefix length, in an address of the same family.
void SetNetmask(const sockaddr_storage& address, int prefix_len, sockaddr_storage* out) {
  out->ss_family = address.ss_family;
  uint8_t* bytes;
  int max_bits;
  if (address.ss_family == AF_INET) {
    bytes = reinterpret_cast<uint8_t*>(&reinterpret_cast<sockaddr_in*>(out)->sin_addr);
    max_bits = 32;
  } else {
    bytes = reinterpret_cast<uint8_t*>(&reinterpret_cast<sockaddr_in6*>(out)->sin6_addr);
    max_bits = 128;
  }
  if (prefix_len > max_bits) prefix_len = max_bits;
  for (int i = 0; i < prefix_len; ++i) bytes[i / 8] |= static_cast<uint8_t>(0x80 >> (i % 8));
}

}  // namespace

extern "C" {

unsigned int if_nametoindex(const char* name) {
  std::vector<ws::Interface> interfaces;
  if (name == nullptr || !ListNamedInterfaces(&interfaces)) return 0;
  for (const ws::Interface& iface : interfaces) {
    if (iface.name == name) return iface.index;
  }
  errno = ENODEV;
  return 0;
}

char* if_indextoname(unsigned int index, char* name) {
  std::vector<ws::Interface> interfaces;
  if (!ListNamedInterfaces(&interfaces)) return nullptr;
  for (const ws::Interface& iface : interfaces) {
    if (iface.index == index) {
      snprintf(name, IFNAMSIZ, "%s", iface.name.c_str());
      return name;
    }
  }
  errno = ENXIO;
  return nullptr;
}

struct if_nameindex* if_nameindex(void) {
  std::vector<ws::Interface> interfaces;
  if (!ListNamedInterfaces(&interfaces)) return nullptr;
  auto* result = static_cast<struct if_nameindex*>(
      calloc(interfaces.size() + 1, sizeof(struct if_nameindex)));
  if (result == nullptr) return errno = ENOBUFS, nullptr;
  for (size_t i = 0; i < interfaces.size(); ++i) {
    result[i].if_index = interfaces[i].index;
    result[i].if_name = strdup(interfaces[i].name.c_str());
    if (result[i].if_name == nullptr) {
      if_freenameindex(result);
      return errno = ENOBUFS, nullptr;
    }
  }
  return result;  // ends with {0, nullptr}
}

void if_freenameindex(struct if_nameindex* ptr) {
  if (ptr == nullptr) return;
  for (struct if_nameindex* p = ptr; p->if_name != nullptr; ++p) free(p->if_name);
  free(ptr);
}

// As on Linux: an AF_PACKET entry per interface, holding its hardware
// address (which libcore's NetworkInterface reads), then one per IP address.
int getifaddrs(struct ifaddrs** ifap) {
  if (ifap == nullptr) return errno = EFAULT, -1;
  *ifap = nullptr;
  std::vector<ws::Interface> interfaces;
  if (!ListNamedInterfaces(&interfaces)) return -1;
  ifaddrs** tail = ifap;
  auto append = [&tail](IfAddrsBlock* block) {
    *tail = &block->ifa;
    tail = &block->ifa.ifa_next;
  };
  for (const ws::Interface& iface : interfaces) {
    IfAddrsBlock* packet = NewEntry(iface);
    if (packet == nullptr) {
      freeifaddrs(*ifap);
      *ifap = nullptr;
      return errno = ENOMEM, -1;
    }
    auto* sll = reinterpret_cast<sockaddr_ll*>(&packet->address);
    sll->sll_family = AF_PACKET;
    sll->sll_ifindex = static_cast<int>(iface.index);
    sll->sll_hatype = (iface.flags & ws::kIfLoopback) != 0 ? ARPHRD_LOOPBACK : ARPHRD_ETHER;
    sll->sll_halen = static_cast<unsigned char>(iface.hardware_len);
    memcpy(sll->sll_addr, iface.hardware, iface.hardware_len);
    packet->ifa.ifa_addr = reinterpret_cast<sockaddr*>(&packet->address);
    append(packet);

    for (const ws::InterfaceAddress& a : iface.addresses) {
      IfAddrsBlock* block = NewEntry(iface);
      if (block == nullptr) {
        freeifaddrs(*ifap);
        *ifap = nullptr;
        return errno = ENOMEM, -1;
      }
      socklen_t len = sizeof(block->address);
      FromAddress(a.address, reinterpret_cast<sockaddr*>(&block->address), &len);
      block->ifa.ifa_addr = reinterpret_cast<sockaddr*>(&block->address);
      SetNetmask(block->address, a.prefix_len, &block->netmask);
      block->ifa.ifa_netmask = reinterpret_cast<sockaddr*>(&block->netmask);
      if (block->address.ss_family == AF_INET && (iface.flags & ws::kIfBroadcast) != 0) {
        auto* address = reinterpret_cast<sockaddr_in*>(&block->address);
        auto* mask = reinterpret_cast<sockaddr_in*>(&block->netmask);
        auto* broadcast = reinterpret_cast<sockaddr_in*>(&block->broadcast);
        broadcast->sin_family = AF_INET;
        broadcast->sin_addr.s_addr = address->sin_addr.s_addr | ~mask->sin_addr.s_addr;
        block->ifa.ifa_broadaddr = reinterpret_cast<sockaddr*>(&block->broadcast);
      }
      append(block);
    }
  }
  return 0;
}

}  // extern "C"

namespace gesher::sock {

// Use the Windows name when it fits IFNAMSIZ, as in if_indextoname.
bool ListNamedInterfaces(std::vector<ws::Interface>* interfaces) {
  if (!ws::ListInterfaces(interfaces)) return false;
  for (ws::Interface& iface : *interfaces) {
    if (iface.name.size() >= IFNAMSIZ) iface.name = "if" + std::to_string(iface.index);
  }
  return true;
}

namespace {

// The bionic ioctl shim passes guest buffers through. In particular, an array
// returned to a 64-bit caller uses the Linux LP64 ifreq stride.
static_assert(sizeof(ifreq) == 40);
static_assert(sizeof(ifconf) == 16 && offsetof(ifconf, ifc_ifcu) == 8);

int ListInterfaceAddresses(ifconf* conf, const std::vector<ws::Interface>& interfaces) {
  const uintptr_t buffer = reinterpret_cast<uintptr_t>(conf->ifc_buf);
  const int capacity = buffer == 0 ? INT_MAX : conf->ifc_len;
  constexpr int stride = sizeof(ifreq);
  int bytes = 0;
  for (const ws::Interface& iface : interfaces) {
    for (const ws::InterfaceAddress& entry : iface.addresses) {
      if (capacity - bytes < stride) break;
      if (entry.address.family != ws::Family::kInet) continue;
      if (buffer != 0) {
        ifreq req = {};
        snprintf(req.ifr_name, sizeof(req.ifr_name), "%s", iface.name.c_str());
        socklen_t length = sizeof(req.ifr_addr);
        FromAddress(entry.address, &req.ifr_addr, &length);
        if (static_cast<uintptr_t>(bytes) > UINTPTR_MAX - buffer ||
            !ws::CopyToUser(reinterpret_cast<void*>(buffer + bytes), &req, sizeof(req))) {
          return errno = EFAULT, -1;
        }
      }
      bytes += stride;
    }
    if (capacity - bytes < stride) break;
  }
  conf->ifc_len = bytes;
  return 0;
}

int GetInterfaceAddress(ifreq* req, const ws::Interface& iface) {
  sockaddr_in requested;
  memcpy(&requested, &req->ifr_addr, sizeof(requested));
  const ws::Address* selected = nullptr;
  for (const ws::InterfaceAddress& entry : iface.addresses) {
    if (entry.address.family != ws::Family::kInet) continue;
    if (selected == nullptr) selected = &entry.address;
    if (requested.sin_family != AF_INET) break;
    sockaddr_in candidate = {};
    socklen_t length = sizeof(candidate);
    FromAddress(entry.address, reinterpret_cast<sockaddr*>(&candidate), &length);
    if (candidate.sin_addr.s_addr == requested.sin_addr.s_addr) {
      selected = &entry.address;
      break;
    }
  }
  if (selected == nullptr) return errno = EADDRNOTAVAIL, -1;
  socklen_t length = sizeof(req->ifr_addr);
  FromAddress(*selected, &req->ifr_addr, &length);
  return 0;
}

}  // namespace

bool InterfaceIoctl(unsigned long request, void* arg, int* result) {
  if (request != SIOCGIFCONF && request != SIOCGIFADDR && request != SIOCGIFINDEX &&
      request != SIOCGIFFLAGS && request != SIOCGIFMTU) return false;
  ifreq req;
  ifconf conf;
  if (request == SIOCGIFCONF ? !ws::CopyFromUser(&conf, arg, sizeof(conf))
                            : !ws::CopyFromUser(&req, arg, sizeof(req))) {
    *result = (errno = EFAULT, -1);
    return true;
  }
  std::vector<ws::Interface> interfaces;
  if (!ListNamedInterfaces(&interfaces)) {
    *result = -1;
    return true;
  }
  if (request == SIOCGIFCONF) {
    *result = ListInterfaceAddresses(&conf, interfaces);
    if (*result == 0 && !ws::CopyToUser(arg, &conf, sizeof(conf))) {
      *result = (errno = EFAULT, -1);
    }
    return true;
  }
  char name[IFNAMSIZ];
  memcpy(name, req.ifr_name, IFNAMSIZ);
  name[IFNAMSIZ - 1] = '\0';
  for (const ws::Interface& iface : interfaces) {
    if (iface.name != name) continue;
    *result = 0;
    if (request == SIOCGIFFLAGS) {
      req.ifr_flags = static_cast<short>(ToIfFlags(iface.flags));
    } else if (request == SIOCGIFMTU) {
      req.ifr_mtu = static_cast<int>(iface.mtu);
    } else if (request == SIOCGIFINDEX) {
      req.ifr_ifindex = static_cast<int>(iface.index);
    } else {
      *result = GetInterfaceAddress(&req, iface);
    }
    if (*result == 0 && !ws::CopyToUser(arg, &req, sizeof(req))) {
      *result = (errno = EFAULT, -1);
    }
    return true;
  }
  *result = (errno = ENODEV, -1);
  return true;
}

}  // namespace gesher::sock

extern "C" {

void freeifaddrs(struct ifaddrs* ifa) {
  while (ifa != nullptr) {
    ifaddrs* next = ifa->ifa_next;
    free(ifa);  // the start of its IfAddrsBlock
    ifa = next;
  }
}

}  // extern "C"
