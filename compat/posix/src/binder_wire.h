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
constexpr uint32_t kVersion = 11;  // sockets carry their shared section and anonymous gate; receiver-owned installed storage capabilities; peer-pid metadata from bit 8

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
// A socket travels as three owned handles: native socket in pad_binder,
// shared SocketSharedState section in shared_handle, and its anonymous gate
// in pad_flags plus cookie's high 32 bits (the rights entry's metadata).
// A receiver duplicates all three before adopting them; delivery staging is
// broker-owned until its explicit finish acknowledgment or pipe failure.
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
  // Unqueued datagram-relay deposit only (queue must be 0). The broker binds
  // the group to the relay datagram that carries its token (its carrier).
  // Every queued stream group replies {-EOPNOTSUPP, 0, 0} without importing
  // handles: kSocketSend commits those descriptors with their native payload,
  // and a split deposit would restore its lost-reply ambiguity.
  // -> {queue (u64): 0; position, length, limit, socket (u64); count (u32);
  //     count x {handle (u64), metadata (u64), shared_handle (u64), kind (u32), gate (u64)}}
  // <- {status, token (2 x u64)}. -ETOOMANYREFS once more than `limit`
  // descriptors this sender deposited are in flight.
  kRightsDeposit = 8,
  // Moves a deposited group into the caller as broker-owned staging; the
  // caller duplicates owned copies, then sends kRightsFinish for `delivery`.
  // -> {token, carrier (u64)}; relay-bound groups require the actual receiving
  // socket handle plus a completed authenticated receive reservation.
  // <- {status, delivery (u64), count,
  //     count x {handle, metadata, shared_handle, kind, gate}}
  kRightsClaim = 9,
  // Moves the groups waiting in a stream connection's queue whose position is
  // below `limit` (what the receiver has read) into the caller, in order; the
  // others keep waiting. `socket` is the caller's handle of the receiving end
  // (authenticated against the native endpoint's own and peer addresses).
  // -> {queue, limit (u64), socket (u64)};
  // <- {status, delivery (u64), count, count x {handle, metadata, shared_handle, kind, gate}}
  kRightsTake = 10,
  // Takes a group back out of its queue (its sendmsg failed) and closes it.
  // -> {token}; <- {status}: -ENOENT if a receiver already took it.
  kRightsCancel = 11,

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
  // Exact directory prefix of the installed data root, metadata reply only.
  kDataAncestor = 39,
  // NFC over the desktop user's PC/SC reader
  // (docs/decisions/0099-nfc-reader-mode-over-pcsc.md). The payload is
  // {version, info}. info 0, applications only: one reader-mode session, then
  // brokered_nfc.h's protocol; the broker asks the capture policy
  // (android.permission.NFC, foreground). info 1, the private system server
  // only: how many readers the user's markings count as NFC (a bounded count).
  kNfc = 40,
  // Private SystemServer only (capture_policy_channel.h). Its AppContainer may
  // not create a named pipe, so the broker creates the private duplex pipe,
  // keeps the end it writes to, and duplicates the overlapped server end into
  // that exact authenticated process.
  // -> {magic, version}; <- {status:i32[, handle:u64]}; the caller acknowledges
  // {4, 1}; <- {status:i32} commit. An unacknowledged handle is closed in the
  // caller. kAttachCapturePolicy (34) stays for a system server that creates
  // its pipe itself.
  kOpenCapturePolicy = 41,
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
  // Canonical endpoints reject this legacy last-handle assertion: capability
  // reachability and the automatic collector alone authorize their retirement.
  kRightsRetire = 14,
  // Look up an already registered canonical endpoint's slots. Registration
  // happens before connect/accept/pair publication; this operation allocates
  // no slots and accepts only its exact section/gate and native endpoint.
  // -EOPNOTSUPP for an unmanaged endpoint; -EPIPE for a retired connection.
  // -> {socket, section, gate (u64)};
  // <- {status, local slot (u32), peer slot (u32)}
  kRightsNamed = 15,
  // Register/listen on an AF_UNIX stream. The broker retains the native
  // listener as its accept dispatcher while application section capabilities
  // exist. Pending accepted endpoints are owned by that listener's backlog.
  // -> {socket, section, gate (u64), backlog (s32)}; <- {status}
  // kSocketControlBusy means its gate was busy before any native attempt.
  kSocketListen = 16,
  // Connect to an exact registered listener, using the authenticated caller's
  // token for filesystem access. An external native listener is left to the
  // caller's ordinary native connect, without a hidden bind (managed == 0).
  // Managed success publishes both endpoints and their slots before reply.
  // A full backlog returns -EAGAIN; a blocking caller waits and retries.
  // -> {socket, section, gate (u64), path length (u32), UTF-8 path bytes};
  // <- {status, managed (u32)}
  kSocketConnect = 17,
  // One nonblocking accept. On success all returned handles are staging;
  // duplicate section/gate before native, adopt those owned copies, then
  // finish. A lost finish cannot close an adopted/reused handle value.
  // -> {socket, section, gate (u64)};
  // <- {status, delivery, socket, section, gate (u64), path length (u32),
  //     UTF-8 peer path bytes}
  kSocketAccept = 18,
  // -> {delivery (u64)}; <- {status}. Closes only this pipe's accept staging.
  kSocketAcceptFinish = 19,
  // After native close then capability close. No dead handle is presented:
  // only broker-observed absence of owners authorizes retirement.
  // -> {}; <- {status}. The independent reaper also handles process death.
  kSocketRefresh = 20,
  // Closes this pipe's SCM_RIGHTS staging after owned duplicates were made.
  // -> {delivery (u64)}; <- {status}
  kRightsFinish = 21,
  // Register any newly created anonymous AF_UNIX pair before publication or
  // transfer. Slots are allocated by connection generation; native loopback
  // addresses and type authenticate the transport without defining its slots.
  // -> {socket, section, gate (u64), socket, section, gate (u64)}; <- {status}
  kSocketPair = 22,
  // One nonblocking managed native write, owned by the broker through queue
  // publication, native completion, and position commit. Count may be zero.
  // The caller retries EAGAIN with the same captured descriptor references;
  // it never replays a request after an unknown/lost reply.
  // -> {socket, section, gate, limit (u64), flags, uid, gid, count (u32),
  //     count x {handle, metadata, shared_handle (u64), kind (u32), gate (u64)},
  //     payload length (u32), payload bytes}; <- {status (s32), result (s64)}
  kSocketSend = 23,
  // One managed native read and descriptor claim; positions commit before
  // the reply, even if its receiving process dies. Returned FD handles are
  // staging and leave by kRightsFinish. MSG_TRUNC's result can exceed payload.
  // -> {socket, section, gate (u64), flags, capacity (u32)};
  // <- {status (s32), result (s64), flags (u32), pid (s32), uid, gid (u32),
  //     delivery (u64), count (u32), count x {handle, metadata, shared_handle
  //     (u64), kind (u32), gate (u64)}, payload length (u32), payload bytes}
  kSocketRecv = 24,
  // Managed shutdown participates in the broker's record/byte ordering gate;
  // seqpacket END/reset state and committed tails are process-independent.
  // SHUT_WR behind a committed record tail acknowledges a durable queued FIN;
  // the worker completes its native shutdown after that tail without a caller
  // readiness wait. SHUT_RD preserves previously queued data and descriptors.
  // -> {socket, section, gate (u64), how (s32: 0 read, 1 write, 2 both)};
  // <- {status (s32)}
  // Authenticated bound byte-only endpoints use their retained bind/connect
  // provider owner. kSocketControlBusy proves no native attempt started.
  kSocketShutdown = 25,
  // Bind under the caller's impersonation token, retaining the exact bound
  // file identity before returning. The native absolute path is resolved in
  // the caller's cwd; public sockaddr bytes remain canonical across aliases.
  // -> {socket, section, gate (u64), actual length (u32), UTF-8 actual bytes,
  //     public length (u32), public sockaddr payload}; <- {status (s32)}
  // kSocketControlBusy means its gate was busy before any native attempt.
  kSocketBind = 26,
};

// The descriptor broker's protocol version (kHelloRights), apart from kVersion:
// binderd and the processes that send or receive descriptors must agree on it;
// other binder clients need not.
constexpr uint32_t kRightsVersion = 12;  // exact pipe synchronization capabilities; bind/listen distinguish uncommitted gate contention
// Only kSocketBind/kSocketListen/kSocketShutdown return this positive status. It
// proves no native operation started, so the caller can retry the exact pinned
// request. Negative Linux errno, especially EAGAIN, never carries that proof.
constexpr int32_t kSocketControlBusy = 1;

// Every canonical connection, named or socketpair, has two broker-allocated
// slots scoped to its connection generation. The lower range is retained for
// legacy native-pair readers. A queue key is receiver slot << 32 | sender slot.
constexpr uint32_t kNamedSlotBase = 65536;
constexpr uint32_t kNamedSlots = 131072;  // two per canonical connection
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
// Both sections are named for the rights version (v12), so that a process of
// another version never reads this broker's doorbell or positions as its own.
constexpr const wchar_t kRightsDoorbellPrefix[] = L"Local\\gesher-unix-rights-v12-";
// Stream positions: a shared section named kStreamPositionsPrefix + device, of
// kRightsSlots StreamPositions, one per stream connection end, by its slot:
// the bytes written into the connection from that end, and the bytes read
// from it there. The broker owns canonical I/O and updates these positions
// together with each native completion, so process death cannot strand an
// uncounted byte. A stream group starts at its sender's `sent` before the
// payload and is delivered by the first read that crosses that position.
// The collector sets `retired` after positive capability reachability proof.
// Positions reset only when the retired connection generation releases both
// slots, including its protocol owners and in-flight operation capabilities.
constexpr const wchar_t kStreamPositionsPrefix[] = L"Local\\gesher-unix-streams-v12-";
struct StreamPositions {
  uint64_t sent;
  uint64_t received;
  uint64_t retired;
  uint64_t reserved;
};
// Linux's SCM_MAX_FD, and the broker's limit of descriptors in flight.
constexpr uint32_t kRightsMaxPerMessage = 253;
constexpr uint32_t kRightsMaxInFlight = 65536;
// Private read-reply flag: a descriptor chunk/record ended this operation.
// A logical MSG_WAITALL ends there; this flag is never exposed to applications.
constexpr uint32_t kSocketIoBoundary = 1u << 16;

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
