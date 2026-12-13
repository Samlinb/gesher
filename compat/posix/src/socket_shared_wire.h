// Shared socket description, carried with the native socket through every
// runtime-owned duplicate. This layout is also read by the descriptor broker.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gesher::socket_shared {

inline constexpr uint64_t kMagic = 0x47534b5354415445ull;  // "GSKSTATE"
inline constexpr uint32_t kVersion = 2;

struct Identity {
  uint64_t word[2];
  bool operator==(const Identity& other) const {
    return word[0] == other.word[0] && word[1] == other.word[1];
  }
  bool operator!=(const Identity& other) const { return !(*this == other); }
  bool operator<(const Identity& other) const {
    return word[0] < other.word[0] || (word[0] == other.word[0] && word[1] < other.word[1]);
  }
  bool Empty() const { return word[0] == 0 && word[1] == 0; }
};

// Immutable native family/type use Winsock's values. Logical kind and options
// are shared even when the transport implements an AF_UNIX pair with loopback.
inline constexpr uint32_t kNativeUnix = 1;
inline constexpr uint32_t kNativeStream = 1;
inline constexpr uint64_t kNonblocking = 1ull << 0;
inline constexpr uint64_t kUnixDatagramPair = 1ull << 1;
inline constexpr uint64_t kUnixStreamPair = 1ull << 2;
inline constexpr uint64_t kUnixSeqpacketPair = 1ull << 3;
inline constexpr uint64_t kNamedStream = 1ull << 4;
inline constexpr uint64_t kPassCredentials = 1ull << 5;
inline constexpr uint64_t kReceivePacketInfo = 1ull << 6;
inline constexpr uint64_t kNativeNonblocking = 1ull << 7;
inline constexpr uint64_t kVirtualLinger = 1ull << 8;
inline constexpr uint64_t kKnownFlags = (1ull << 9) - 1;

// Broker-owned framed transport state, observed by every imported alias.
inline constexpr uint64_t kReadShutdown = 1ull << 0;
inline constexpr uint64_t kWriteShutdown = 1ull << 1;
inline constexpr uint64_t kPeerEof = 1ull << 2;
inline constexpr uint64_t kResetPending = 1ull << 3;
inline constexpr uint64_t kResetConsumed = 1ull << 4;
inline constexpr uint64_t kTailPending = 1ull << 5;
inline constexpr uint64_t kResetEarly = 1ull << 6;
inline constexpr uint64_t kPeerGoneScanned = 1ull << 7;
inline constexpr uint64_t kNativeReadShutdown = 1ull << 8;
inline constexpr uint64_t kPeerReadShutdown = 1ull << 9;
// A real native stream whose canonical peer was positively associated by
// the broker, but which does not participate in the descriptor protocol.
inline constexpr uint64_t kByteOnlyConnected = 1ull << 10;

enum class Role : uint64_t { kUnassigned, kListener, kClient, kAccepted, kBound };
enum class Phase : uint64_t {
  kUnmanaged,
  kPreparing,
  kConnecting,
  kConnected,
  kFailed,
  kRetired,
};

// No pointer, HANDLE, C++ atomic or process-local lock belongs in this layout.
// Aligned 64-bit words are accessed through native lock-free atomic operations.
// Endpoint identity and native kind never change. The endpoint gate protects
// publication of identities/state spanning more than one atomic word.
struct alignas(8) State {
  uint64_t magic;
  uint32_t version;
  uint32_t size;
  Identity endpoint;
  uint32_t native_family;
  uint32_t native_type;
  volatile uint64_t flags;
  // Low 32 bits retain the full signed seconds value; bit 32 is enabled.
  // Disabling changes only bit 32, as Linux retains the previous duration.
  volatile uint64_t linger;
  volatile uint64_t role;
  volatile uint64_t phase;
  Identity broker;
  Identity connection;
  Identity listener;
  volatile uint64_t slots;  // local slot in high 32 bits, peer in low 32 bits
  volatile uint64_t connect_generation;
  volatile uint64_t connect_error;
  volatile uint64_t sent;
  volatile uint64_t received;
  volatile uint64_t doorbell;
  volatile uint64_t operation;
  volatile uint64_t pending_accepts;
  int32_t peer_pid;
  uint32_t peer_uid;
  uint32_t peer_gid;
  uint32_t peer_credentials;
  volatile uint64_t io_flags;
  volatile uint64_t seqpacket_rcvbuf;
  uint64_t reserved[5];
  // Original public AF_UNIX sockaddr payloads. Zero is unknown; otherwise
  // the encoded value is one plus the byte length (one means unnamed).
  // Names are published/read while holding the endpoint gate and survive
  // transfer, process cwd changes, pathname rename and unlink.
  volatile uint64_t local_name_size;
  volatile uint64_t peer_name_size;
  uint8_t local_name[108];
  uint8_t peer_name[108];
};

static_assert(sizeof(Identity) == 16, "socket identity layout");
static_assert(sizeof(State) == 488, "shared socket state layout");
static_assert(offsetof(State, flags) % 8 == 0 && offsetof(State, slots) % 8 == 0,
              "shared socket atomic alignment");

}  // namespace gesher::socket_shared
