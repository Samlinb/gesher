// gesher-base: the protocol between a process's /dev/binder (binder.cc) and
// binderd, the broker that plays the binder driver's part
// (compat/binder/binderd.cc, docs/decisions/0015-services-binder-ipc.md).
//
// Every message is a 32-bit little-endian length followed by that many bytes,
// over a byte-mode named pipe, \\.\pipe\gesher-binder-<device> (the device is
// $GESHER_BINDER). A process opens one connection when it opens /dev/binder
// (kHelloProc), which stays idle until the process closes the fd or exits:
// then the broker releases the process, as the kernel does in binder_release.
// Each thread that issues an ioctl opens a connection of its own
// (kHelloThread), on which every request gets one reply: the broker's thread
// for that connection is the kernel's context for that binder thread, and
// blocks where the kernel would.
//
// BINDER_WRITE_READ carries the command stream as libbinder wrote it, except
// that the broker cannot read the sender's memory:
//   BC_TRANSACTION, BC_REPLY      cmd, binder_transaction_data (pointers 0),
//                                 then data_size bytes and offsets_size bytes
//   BC_TRANSACTION_SG, BC_REPLY_SG  the same with binder_transaction_data_sg
//   every transaction header is followed by copy_error (s32); on success,
//   fd_description_count, owned data/offset bytes, buffers_size extra bytes
//   and the FileDescription side table follow. PTR buffer
//   addresses are relative offsets in extra bytes. A failed user copy sends
//   no body and is reported through the ordinary BR_FAILED_REPLY path.
//   BC_FREE_BUFFER                cmd, the broker's 64-bit buffer id
// and the return stream likewise:
//   BR_TRANSACTION, BR_REPLY      cmd, binder_transaction_data (pointers 0),
//                                 the 64-bit buffer id, extra_size (u64),
//                                 fd_description_count (u32), then data,
//                                 offsets, owned extra bytes and FD table;
//                                 binder.cc copies them
//                                 into one transaction allocation and rebases
//                                 PTR objects and their parent pointer slots
// Everything else is the command and its _IOC_SIZE argument bytes.
#pragma once

#include <stdint.h>

namespace gesher {
namespace binder_wire {

constexpr uint32_t kMagic = 0x47424452;  // "GBDR"
// Both endpoints must change together; an old endpoint rejects the hello.
constexpr uint32_t kVersion = 10;  // receiver-owned installed storage capabilities; named socket transfer bit, peer-pid metadata from bit 8

// One entry for every FD object, in object-offset order. The file HANDLE still
// occupies pad_binder on the wire; this side table carries the exact shared
// open description without reusing Android's cookie or pad_flags fields.
// A successful transaction body begins with count (u32); these entries follow
// data, offsets and extra bytes. A delivered reply uses the same representation.
struct FileDescription {
  uint64_t object_offset;
  uint64_t shared_handle;
  uint32_t kind;
  uint32_t reserved;
  uint64_t pipe_gate=0;
};
// Socket handles carry their existing ADR 0088 metadata in the FD object,
// not an OFD mapping. Keep this distinct from the unshareable-resource kind.
constexpr uint32_t kSocketFileDescription = 4;
// A completed Android native fence travels as its read-only Gesher completion
// event, not an OFD mapping: no shared handle, and the FD object's pad_flags
// (or a rights entry's metadata) is exactly kCompletedNativeFenceMetadata.
// The receiver revalidates the event itself before adopting it.
constexpr uint32_t kNativeFenceFileDescription = 5;
// The protected broker admits only the exact ApplicationSharedMemory object
// published by its authority-registered system server. It supplies a kernel
// read-only file handle, with zero pad_flags and no shared OFD/control mapping.
constexpr uint32_t kApplicationSharedMemoryDescription = 6;
constexpr uint32_t kCompletedNativeFenceMetadata = 0x4;
// One transaction cannot install more than the receiver's UCRT descriptor
// ceiling. Bound metadata and native pin allocations before capturing handles.
constexpr uint32_t kMaxFileDescriptions = 8192;

enum Op : uint32_t {
  // -> {magic, version, pid, uid}; <- {status, proc id, key (u64)}
  kHelloProc = 1,
  // -> {magic, version, proc id, key (u64), tid}; <- {status}
  kHelloThread = 2,
  // -> {read_size (u64), write stream}; <- {status (-errno or 0),
  //    commands consumed (u32), read stream}
  kWriteRead = 3,
  // -> {request, argument bytes}; <- {status (-errno or 0), argument bytes}
  kIoctl = 4,
  // -> {buffer id}; <- {status}. Validate pending delivery before local
  // installation. FD staging handles remain broker-owned even if this ACK
  // is lost; the receiver adopts separate DuplicateHandle copies only.
  kClaimBuffer = 5,
  // -> {buffer id, accepted (u32)}; <- {status}. A failed allocation/user
  // copy abandons the delivery, unwinds its transaction and releases it.
  kFinishBuffer = 6,

  // The descriptor broker (ADR 0088 section 3): SCM_RIGHTS on Gesher's AF_UNIX
  // sockets. A process opens one connection for it; the broker knows the
  // caller by the pipe's client process id, not by anything it claims.
  // -> {magic, kRightsVersion}; <- {status, length (u32), length bytes: the
  //    prefix of hidden names for named connections (kRightsNamed), an ASCII
  //    path ending in the broker's own file name prefix; none when the broker
  //    has none}
  kHelloRights = 7,
  // Hands descriptors to the broker, which duplicates their handles into itself.
  // -> {queue (u64): 0, or a stream connection's key; position (u64): with a
  //     queue, where the bytes sent with the group begin in that direction of
  //     the connection (kStreamPositionsPrefix); length (u64): the bytes sent
  //     with it (a stream group's chunk, kRightsBound); limit (u64): the
  //     sender's RLIMIT_NOFILE, its quota of descriptors in flight; socket
  //     (u64): with a queue, the sender's handle of the connection's sending
  //     end, which the broker checks against the queue's slots; count (u32);
  //     count x {handle (u64), metadata (u64), shared_handle (u64), kind (u32), gate (u64)}}
  // <- {status, token (2 x u64)}. With a queue, the group also waits in that
  // connection's queue (kRightsTake), in order. -ETOOMANYREFS once more than
  // `limit` descriptors this sender deposited are in flight (Linux's
  // too_many_unix_fds, per sending process); -EPIPE once the receiving end
  // retired the queue (kRightsRetire); -EPERM if `socket` is not that end.
  kRightsDeposit = 8,
  // Duplicates a deposited group into the caller as broker-owned staging.
  // The caller captures distinct owned duplicates, then sends kRightsFinish.
  // -> {token, carrier (u64)}; bound groups require an actual receiving
  // placeholder handle plus a completed authenticated receive reservation.
  // <- {status, count, count x {handle, metadata, shared_handle, kind, gate}}
  kRightsClaim = 9,
  // Moves the groups waiting in a stream connection's queue whose position is
  // below `limit` (what the receiver has read) into the caller, in order; the
  // others keep waiting. `socket` is the caller's handle of the receiving end
  // (checked as kRightsDeposit's).
  // -> {queue, limit (u64), socket (u64)};
  // <- {status, count, count x {handle, metadata, shared_handle, kind, gate}}
  kRightsTake = 10,
  // Takes a group back out of its queue (its sendmsg failed) and closes it.
  // -> {token}; <- {status}: -ENOENT if a receiver already took it.
  kRightsCancel = 11,
  // The receiver captured separate owned duplicates of the staged handles.
  // -> {}; <- {status}. The broker closes all staging on ACK or disconnect.
  kRightsFinish = 16,

  // Protected endpoint only. The authenticated system server publishes its
  // actual framework region. No caller-supplied PID/UID participates.
  // -> {magic, version, source_handle (u64), exact_size (u64)}; <- {Win32 status}
  kPublishApplicationSharedMemory = 26,
  // Same framing as kHelloProc. The protected broker authenticates the
  // Windows device operator and assigns Android shell; the fields grant no role.
  kHelloOperator = 31,
  // One protected child admission over an authenticated pipe. Source is
  // a Windows process handle in the admitted parent's handle table.
  // -> {magic, version, source (u64)}; <- {status}
  kEnrollChild = 32,
  // Protected regular-file record locks. Requests refer only to a handle in
  // the pipe sender's table. The broker derives process and file identities.
  // -> {magic, version, file_handle:u64, command:i32, flock fields}; <- {-errno or 0[, flock fields]}
  kFileRecordLock = 33,
  // -> {magic, version, file_handle:u64}; <- {-errno or 0}. After the client
  // closes its temporary pin, it sends {1:u32} and receives the commit status.
  kFileRecordClose = 15,
  // Protected playback. Each request carries {magic, version, stream, interval}.
  // Each reply carries {status, payload:u64}. The payload is a section handle
  // in the sender's process, an activity bit, or a device-unique session ID.
  kAudioPlaybackPublish = 17,
  kAudioPlaybackQuery = 18,
  kAudioPlaybackSession = 19,
  // Audio request framing, with the writable flag in the stream field.
  kAudioDeviceControls = 20,
  // Open a bounded protected WASAPI render connection. The payload is a
  // version and a UTF-16 label, followed by the audio_render protocol.
  kAudioRender = 21,
  // Starts a host capture lane or asks for real input endpoint availability.
  kAudioCapture = 22,
  // Private metadata or capture connection backed by the Windows camera.
  kCamera = 23,
  // Authenticated worker for Windows file drops.
  kDropWorker = 24,
  // -> {magic, version}; <- {status[, available, total, free (u64 bytes)]}.
  // The host chooses the Android data volume; the sender supplies no path.
  kAndroidDataCapacity = 25,
  // Reopen an already held directory-list capability; no guest path input.
  kReopenDirectory = 27,
  kInstalledMedia = 28,
  // Numeric PC-loopback TCP connect. The host retains its socket; only framed
  // byte/half-close traffic crosses the authenticated pipe.
  kLoopbackConnect = 29,
  // Conservative same-installation native listener namespace preflight.
  kLoopbackNamespace = 30,
  // Private SystemServer only: installs its real capture-policy pipe. The
  // source handle is duplicated from that exact authenticated process.
  kAttachCapturePolicy = 34,
  kCreateLocalPair = 35,
  kResolveName = 36,
  kDesktopFilesystem = 37,
  kRawDns = 38,
  // Duplicates a datagram's group for MSG_PEEK. The broker retains its handles.
  // The request and reply have the kRightsClaim layout.
  kRightsPeek = 12,
  // Where the read that takes the first waiting group of a stream queue must
  // end: the end of the bytes sent with it, or the next group's first byte if
  // that comes first (Linux ends a stream read after the chunk that carries
  // descriptors, unix_stream_read_generic).
  // -> {queue, socket (u64)}; <- {status, waiting (u32), position (u64), end (u64)}
  kRightsBound = 13,
  // The receiving end of a stream connection closes for good (its last
  // handle, kStreamPositionsPrefix's `retired` already set): its waiting
  // groups move into the caller, which closes them, and later deposits for
  // the queue fail with -EPIPE.
  // -> {queue, socket (u64)}; <- the kRightsTake reply
  kRightsRetire = 14,
  // The slots of the ends of a named (filesystem) AF_UNIX stream connection;
  // `socket` is the caller's handle of one end. A Gesher client binds a hidden
  // name (the hello's prefix and kHiddenNameDigits) before it connects, so
  // that both ends name the connection: the client end as its
  // own name, the server end as its peer's. The first call for a connection
  // allocates both slots (from kNamedSlotBase; their positions at 0), later
  // calls from either end get the same. -EOPNOTSUPP if `socket` is not an end
  // of such a connection; -EPIPE once the connection is gone (its hidden name
  // was removed) or that end retired; -ENOBUFS when no slots are free.
  // -> {socket (u64)}; <- {status, local slot (u32), peer slot (u32)}
  kRightsNamed = 15,
};

// The descriptor broker's protocol version (kHelloRights), apart from kVersion:
// binderd and the processes that send or receive descriptors must agree on it;
// other binder clients need not.
constexpr uint32_t kRightsVersion = 11;  // exact pipe synchronization capabilities; named connections, 32-bit slots

// Each end of a stream connection has a slot: a socketpair end its local
// loopback port (below kNamedSlotBase), an end of a named connection the slot
// the broker allocated for it (kRightsNamed). A stream queue's key is the
// receiving end's slot << 32 | the sending end's slot.
constexpr uint32_t kNamedSlotBase = 65536;
constexpr uint32_t kNamedSlots = 131072;  // two per named connection
constexpr uint32_t kRightsSlots = kNamedSlotBase + kNamedSlots;
// A hidden name is the hello's prefix and this many lowercase hexadecimal
// digits (random); all of it fits sun_path (108 bytes).
constexpr uint32_t kHiddenNameDigits = 24;

// The broker's doorbell for stream queues: a shared section named
// kRightsDoorbellPrefix + device, of kRightsSlots uint64 values, one per
// receiving slot (a queue's key >> 32): 0 when no group waits for that slot,
// else 1 + the lowest position of the groups that wait. Only the broker
// writes it; a read asks the broker only once it has read past such a
// position.
// Both sections are named for the rights version (v9), so that a process of
// another version never reads this broker's doorbell or positions as its own.
constexpr const wchar_t kRightsDoorbellPrefix[] = L"Local\\gesher-unix-rights-v9-";
// Stream positions: a shared section named kStreamPositionsPrefix + device, of
// kRightsSlots StreamPositions, one per stream connection end, by its slot:
// the bytes written into the connection from that end, and the bytes read
// from it there. Every process that holds the end keeps them, so they
// survive the end's moves between processes (Binder, SCM_RIGHTS, exec);
// socketpair starts both ends at 0, the broker a named connection's when it
// allocates their slots, and the broker keeps the section while it runs. A
// stream group's position is its sender's `sent` before the
// bytes sent with it, and the read whose `received` passes that position
// takes it: Linux delivers descriptors with the first byte sent with them,
// never before. `retired` is set by the last holder of the end as it closes
// (kRightsRetire), and cleared with the positions when a new pair reuses the
// port (or the broker allocates a named slot); the broker refuses deposits
// for a retired end's queue.
constexpr const wchar_t kStreamPositionsPrefix[] = L"Local\\gesher-unix-streams-v9-";
struct StreamPositions {
  uint64_t sent;
  uint64_t received;
  uint64_t retired;
  uint64_t reserved;
};
// Linux's SCM_MAX_FD, and the broker's limit of descriptors in flight.
constexpr uint32_t kRightsMaxPerMessage = 253;
constexpr uint32_t kRightsMaxInFlight = 65536;

// The pipe name of a device: \\.\pipe\gesher-binder-<device>.
constexpr const wchar_t kPipePrefix[] = L"\\\\.\\pipe\\gesher-binder-";
constexpr const wchar_t kStandaloneRecordPipe[] = L"\\\\.\\pipe\\gesher-binder-standalone-record-";
// What a client asks of the device's pipe: GENERIC_READ | FILE_WRITE_DATA |
// FILE_WRITE_ATTRIBUTES. Not GENERIC_WRITE: for a pipe its FILE_APPEND_DATA is
// FILE_CREATE_PIPE_INSTANCE, which binderd grants AppContainer clients no more
// (ADR 0090), so that none can serve an instance of the device's pipe.
constexpr uint32_t kPipeClientAccess = 0x80000102u;

}  // namespace binder_wire
}  // namespace gesher
