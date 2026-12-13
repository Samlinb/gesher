# 0088: AF_UNIX credentials and descriptor passing

Status: accepted, 2026-11-20 (the maintainer accepted the credentials' trust
boundary in section 2). Phases 1, 2 and 3 are implemented for socketpairs,
and `SCM_RIGHTS` also for named (filesystem) stream connections (the
maintainer approved hidden per-connection names and broker slots for them,
2026-11-30); section 5 records where the implementation differs from
sections 1 and 3.

## Context

Gesher's `AF_UNIX` sockets are loopback TCP (stream) and connected UDP
(`SOCK_SEQPACKET`, `SOCK_DGRAM`) pairs (`SOCK_SEQPACKET` is TCP since N44,
section 5) ([0009](0009-socket-fds.md),
[0027](0027-input-channel-and-win32-translation.md)). They carry bytes only:
`sendmsg` with control data fails with `EOPNOTSUPP`, `recvmsg` returns no
control data, and `SO_PASSCRED` and `SO_PEERCRED` fail with `ENOPROTOOPT`
(0009 "Known gaps", [network.md](../network.md) "ADR 0009 socket gap audit").
Binder carries file descriptors backed by a Windows handle (files, pipes,
memfds) but not sockets (`compat/posix/src/binder.cc`, `SendFds`).

Both multi-process browsers stop on this, after the fixes for their earlier
failures (#201, #203–#207):

- **Firefox** (GeckoView): `GeckoCrashHelper` creates
  `socketpair(AF_UNIX, SOCK_SEQPACKET)` and sets `SO_PASSCRED` on its server
  end. That fails with `ENOPROTOOPT`, so the helper's sockets are -1, and
  Gecko's Rust IPC connector aborts in `OwnedFd::from_raw_fd(-1)`
  (`toolkit/crashreporter/crash_helper_common/src/ipc_connector/unix.rs`):
  a deliberate `MOZ_CRASH` in `runGecko`.
- **Opera** (Chromium): `setsockopt(fd, SOL_SOCKET, SO_PASSCRED, 1)` on its
  IPC socket (`base::UnixDomainSocket::EnableReceiveProcessId`) fails, and a
  `CHECK` traps (`0x80000003`) right after the first window.

Beyond these first calls, both pass descriptors between processes:

- Chromium's Mojo and Gecko's IPC send handles (shared memory, sockets) with
  `SCM_RIGHTS` on `AF_UNIX` sockets.
- Both start their content/renderer/GPU processes as Android services and give
  them their IPC sockets through Binder (`ParcelFileDescriptor`).

On Android all three are kernel features: `SCM_CREDENTIALS` carries the
sender's pid, uid and gid, checked by the kernel; `SCM_RIGHTS` installs new
fds for the same open files in the receiver; Binder's `BINDER_TYPE_FD` does
the same for any fd.

Making `setsockopt(SO_PASSCRED)` succeed without delivering credentials
would report a capability Gesher does not have, and the next call
(`SCM_RIGHTS`) would fail anyway. It is not an option.

## Decision

### 1. A framed transport for Gesher's AF_UNIX sockets

Both ends of every Gesher `AF_UNIX` socket are Gesher's, so each message can
carry a small header. The header is internal; applications see Linux
semantics.

- **`SOCK_SEQPACKET` / `SOCK_DGRAM`** (datagrams): each datagram starts with
  a header:
  - a magic value and a version;
  - the sender's credentials (`pid`, `uid`, `gid`);
  - the number of descriptor tokens, followed by the tokens.

  `recvmsg`/`recv`/`read` strip the header. `MSG_TRUNC` and `MSG_CTRUNC`
  report as on Linux.
- **`SOCK_STREAM`**: the byte stream is cut into records, each with a header
  and a payload length. Linux attaches ancillary data to the first byte of
  the `sendmsg` that sent it, and a `recvmsg` does not read across that
  boundary. Records give the same boundary: a read stops at a record that
  carries control data. Plain `read`/`recv` of a record without control data
  behaves as now.
- **`poll`/`epoll` readiness** counts payload bytes, not header bytes. A
  stream socket is readable once a full header and at least one payload byte
  have arrived.
- **Compatibility:** the change switches every Gesher `AF_UNIX` socket at once
  (same version on both ends: one installed Gesher). The input channel (0027)
  and `LocalSocket` (`compat/framework/local_socket.cc`) use the same layer
  and are re-validated.

### 2. Credentials: `SO_PASSCRED`, `SO_PEERCRED`, `SCM_CREDENTIALS`

- **`setsockopt(SO_PASSCRED)`** is recorded per open file description.
  `getsockopt(SO_PASSCRED)` reports it.
- **`recvmsg` on a socket with `SO_PASSCRED`** returns `SCM_CREDENTIALS` with
  the credentials from the message's header. An explicit `SCM_CREDENTIALS`
  that a sender passes is accepted only with its own pid/uid/gid, as Linux
  allows an unprivileged process.
- **`SO_PEERCRED`** returns the peer's credentials, exchanged when the
  connection is made: `socketpair`, `connect`/`accept`.
- **Trust boundary (decided):** Linux's kernel guarantees the credentials.
  Here they are the sender's claim, exactly as trustworthy as the loopback
  transport itself: any local process can already connect to the loopback
  ports that back Gesher's `AF_UNIX` sockets (a pre-existing property of
  0009). A datagram without Gesher's header is dropped, so a foreign sender
  cannot make a message appear without credentials. Broker attestation per
  message was not required. Verifying the claimed pid against the source
  port's owner (`GetExtendedUdpTable`) is possible where the sending socket
  was created by its sender, and is not done in phase 1.
- **Phase 1 as implemented:**
  - socketpair datagram pairs (`SOCK_SEQPACKET`, `SOCK_DGRAM`) are framed,
    with `SO_PASSCRED`, `SCM_CREDENTIALS` and `MSG_CTRUNC`;
  - `SO_PEERCRED` works on every socketpair;
  - `SO_PASSCRED` on stream pairs still fails with `ENOPROTOOPT`, until stream
    framing.

### 3. Descriptors: a broker for `SCM_RIGHTS` (and Binder)

`binderd` already opens Gesher processes with `PROCESS_DUP_HANDLE` and
duplicates handles between them for Binder (`DuplicateRemoteHandle`). It
becomes the descriptor broker:

- **Send:** for each fd in `SCM_RIGHTS`, the sender:
  1. registers the descriptor with the broker. The broker duplicates the
     Windows handle into itself; for a socket, it duplicates the `SOCKET`
     with the descriptor's Gesher state: type, family, `O_NONBLOCK`, options.
  2. receives a random 128-bit token;
  3. puts the token in the message header.

  An fd that cannot travel (an eventfd, an epoll fd, an inotify fd, the
  binder fd) fails the `sendmsg` with `EINVAL`. Nothing is sent.
- **Receive:** for each token, the receiver asks the broker. The broker
  duplicates the handle into the receiver; for a socket, it uses
  `WSADuplicateSocketW` for the receiver's pid, and the receiver creates the
  socket with `WSASocketW(FROM_PROTOCOL_INFO)` and registers it. The new fd
  number is put in the `SCM_RIGHTS` data. `MSG_CMSG_CLOEXEC` applies.
- **Lifetime:** as on Linux, in-flight descriptors stay valid until they are
  received or the message is discarded. The broker drops a token when it is
  claimed, when the receiving end discards a message (close of the last
  reference to the socket that held it), or when the sending process group is
  gone. Per-sender limits mirror Linux's: `SCM_MAX_FD` (253) per message and
  an in-flight limit (`ETOOMANYREFS`).
- **Binder:** `BINDER_TYPE_FD` objects for sockets use the same tokens, so a
  socket in a `ParcelFileDescriptor` reaches a service in another process.

### 4. Phases

1. Framing and credentials (sections 1 and 2): Firefox's and Opera's first
   calls succeed honestly.
2. The broker and `SCM_RIGHTS` for handle-backed fds and sockets (section 3).
3. Binder `BINDER_TYPE_FD` for sockets through the broker.

Each phase is a PR with contract tests:

- NDK programs on the installed Gesher, for sockets across processes:
  fork/exec children, sockets passed through Binder;
- byte-level stream/datagram boundary tests;
- the browsers as e2e evidence.

### 5. As implemented

The current implementation uses Binder wire version **7**, rights protocol
**11**, and versioned broker sections. Both handshakes reject an older peer
before interpreting socket ownership records. These paragraphs supersede the
original transport proposal above; one installed Gesher supplies its broker
and clients together.

#### Shared socket descriptions and ownership

Every Unix pair and every native Unix stream receives a canonical, anonymous
Windows section when its open description is created. The fixed-width shared
layout records its identity, lifecycle phase, logical options, connection
slots, and I/O positions. An anonymous mutex belongs to that exact section.
`dup`, Binder, and `SCM_RIGHTS` all retain the same description, including a
socket transferred **before** `connect` or `listen`. `SO_LINGER` therefore
keeps its full integer duration, including a disabled option's retained value,
and a later change is visible through every alias. A newly accepted socket
starts with the Unix default linger option; it does not inherit the listener's
value. Unix linger never turns the native transport's close into an abortive
TCP reset or a blocking linger.

A live endpoint owner holds three related handles: section, mutex, and native
socket. Acquisition duplicates the section first and the native socket last;
release closes the native socket before dropping its section capability.
Metadata views do not count as endpoint owners. If a native close fails, the
paired capability remains quarantined and a retry worker releases it only
after the native handle has really closed. This replaces checking a native
socket's handle count immediately before closing it: two simultaneous closers
can both observe the other handle, so that check cannot establish final
ownership.

For canonical socket records, Binder carries the mutex handle in its socket
metadata and the section handle in the file-description field; ordinary file
records and the application's low cookie bits retain their meaning. Legacy
Internet socket metadata remains separate. The broker validates the actual
section and mutex objects rather than trusting a caller's identity integer.
Receiver deliveries use explicit staging: validate the complete reply,
duplicate independent local owners, acknowledge the broker's staging, then
publish descriptors. A lost reply or acknowledgment closes the session; it
does not replay a mutating request or close a numeric handle that the receiver
never owned.

#### Native listeners and connection generations

A managed bind runs in the broker and retains the actual bound filesystem
identity from that operation, even before `listen`. The caller resolves the
native path in its own working directory before the RPC; the broker does not
interpret a caller-relative name in its own directory. The shared description
separately preserves the original public bound name. Transferring a bound socket,
changing cwd, renaming or unlinking its file before `listen` does not change
that name or require reopening the original pathname. Accepted local names
and a managed client's peer name come from the actual listener generation.

Public name queries consult that canonical state before a native name query:
a duplicated Winsock provider context can still report an endpoint as unbound
or unconnected after the broker completed its actual bind or connect. A
proposed peer name is unavailable until positive connection publication;
preparing, failed and retired states do not become successful name queries.
Polling still samples real native readiness after completion, without treating
the alias's stale name context as evidence of a disconnected socket.

Bind, listen and shutdown distinguish private endpoint-gate contention from a native
operation's error. Only a private busy reply issued before native work permits
retry of the same captured socket and serialized request. Native errors and
malformed or lost replies never replay a potentially completed operation.
Cancellation releases the captured capability and request outside the transport
mutex.

The native Windows AF_UNIX pathname must fit its 107-byte UTF-8 bound after
resolution. An overlong native target fails explicitly with `ENAMETOOLONG`
before binding or connecting. Brokerless paths retain their native behavior.

A managed listener retains its actual native socket and bound filesystem
identity. An unbound Gesher client connects through the broker under the
caller's authenticated pipe impersonation. The broker binds a unique hidden
client pathname and performs the real native connect. Registration owns that
pathname from the pending phase onward; it does not depend on a later rights
message or on the caller reaching `accept`.

The listener's persistent identity handle permits rename and deletion. A
separate, short admission pin protects the final pathname-identity check and
one nonblocking native connect; it is released before draining the listener,
waiting, or doing another RPC. Rename and unlink/rebind consequently select
an actual listener generation. A successful native connection is published
only after that generation accepted its matching hidden peer. The broker
owns accepted endpoints in the bounded backlog until the application accepts
them, so a client closing before `accept`, or the listener closing with a
pending connection, has a defined owner and retirement path.

Initial connections to an external listener, explicitly bound clients, and
connections made without a broker retain their ordinary byte transport and
explicitly reject unsupported ancillary passing. Once a client has entered a
managed hidden-bound attempt it cannot fall back to an unrelated external
listener. A failed generation can be retried against another managed listener;
a terminal failure after hidden binding requires a fresh socket for an
external connection. Hidden names remain unnamed in the public Unix address
API. `recvfrom` on the accepting side leaves the source buffer untouched with
length zero; EOF likewise has no source message.

For an explicitly bound runtime client, the broker uses the actual bind
owner's native provider context. When the peer is a managed listener, a fresh
32-byte random preface identifies the actual accepted connection before either
end exposes application I/O. Only full equality authorizes consuming that
preface and publishing the original client and listener names. Pathname or
process identity alone cannot identify a connection: renamed and replacement
client bindings can retain the same native pathname. The connection remains
byte-only and does not acquire descriptor-transfer support. After association,
ordinary application bytes and native blocking-mode changes retain their normal
behavior. Ordinary external clients keep their actual accepted native names
and their bytes pass unchanged. While a bound association remains private,
send and shutdown return `ENOTCONN`, and stream receive returns `EINVAL`;
none enters the descriptor protocol or reads private bytes. A later call
selects ordinary native I/O only after positive association publication.

An original pre-bind Winsock alias can retain an unbound provider context
after another alias connects. Byte receive therefore uses the connected
`WSARecv` entry, with canonical source names supplied separately. The broker
retains the actual bind/connect owner for established bound-client control.
Only a positively published byte-only connection routes shutdown through the
existing socket shutdown request. The broker authenticates the imported
native object against that retained owner under the endpoint gate, performs
the real native shutdown, and returns its actual result. Ordinary byte I/O
continues through the caller's aliases.

Completion releases the asynchronous operation's capability. The retained
native control handle belongs to the existing bound-socket registration and
adds no external lifetime root. The canonical collector retires it and its
filesystem identity after the last application, operation or transfer owner
disappears, including process death. Retirement acquires its cleanup
capability before releasing the registration, closes the native handle first,
and retains failed closes in the existing retry quarantine.

The classification work is bounded and retains explicit owners while pending.
A partial or failed private exchange is aborted through native zero-timeout
linger on the actual authenticated bind/connect owner, without a preceding
shutdown;
shutdown would preserve queued prefix bytes on the tested Windows provider.
No incomplete private exchange is exposed as external application data. The
Windows component requires successful native abort verification on that
actual owner after handle churn, while two surviving aliases remain live.
Disabled linger is restored through a surviving alias before the first peer
observation. It also exercises raw Winsock clients alongside runtime clients
at replaced pathname generations.

#### Broker-owned I/O and descriptor positions

Managed descriptor streams are **unframed** native byte streams. Every send
and receive on those streams, including calls without ancillary data, runs as
one nonblocking attempt in the broker.
The canonical endpoint mutex and registry lock cover that native attempt and
its corresponding positions and rights commit. A client does not hold an
endpoint mutex while waiting for an RPC or socket readiness. Blocking behavior,
timeouts, cancellation, and `MSG_WAITALL` are implemented by the caller around
these bounded attempts. A prepared send retains the exact outgoing descriptors
and payload across `EAGAIN`; descriptor-number reuse cannot redirect a retry.
A lost reply returns an error without replaying possibly committed I/O.
The managed transport rejects `MSG_OOB` with `EOPNOTSUPP` before native I/O
or rights publication: urgent bytes have a separate native position and are
not represented by the ordinary byte/descriptor stream contract.

For a rights-bearing stream send the broker publishes the group immediately
before the native write under the same lock. Failure or a zero-byte write
releases it; a partial write fixes the group's boundary to the bytes actually
accepted. The reader uses those positions to stop at the ancillary boundary,
including `MSG_WAITALL` and reads without a control buffer. `MSG_PEEK` obtains
fresh descriptors and leaves the original group queued. The operation and
accounting share one owner, so a sender or reader exiting between a native
call and a client-side counter update cannot desynchronize the stream.

A single stream attempt transfers at most 4 MiB and may report a normal partial
write. This is a transport bound, not a record boundary exposed to the caller.
Linux may split a large rights-bearing write into smaller kernel buffers based
on `SO_SNDBUF`; Gesher uses the actual native attempt's accepted extent.
`SCM_MAX_FD` remains 253. In-flight limits remain per sending process rather
than per Linux user, with a broker-wide limit of 65,536 descriptors. The
authenticated pid and native process creation time identify one process
incarnation. Concurrent broker sessions and reconnects share its quota;
disconnect does not erase successful queued sends. The identity is released
only when both its last session and its last in-flight descriptor are gone.

#### Datagram and sequential-packet records

`SOCK_DGRAM` pairs retain their connected UDP transport. `SOCK_SEQPACKET`
pairs use real loopback TCP with complete data records, including credentials,
payload length and optional rights token. The broker owns framing and parsing,
so different processes holding the same end cannot interleave a record. A
partially accepted sequential-packet record keeps its remaining native bytes
in the broker, which pumps that tail before accepting the next record. The
record, its rights and its tail remain one owned operation if the sending
process exits. Public receive results strip framing and preserve `MSG_TRUNC`,
`MSG_CTRUNC`, zero-length records, and peek semantics.

Sequential-packet write shutdown is a durable broker operation. Without a
tail it performs the native shutdown immediately; with an already committed
tail it prevents further writes and queues the native shutdown after those
bytes. The caller need not wait for its peer to start reading. The peer does
not become readable for EOF until the queued bytes and actual
native write shutdown have completed, including repeated shutdown calls.
Read shutdown prevents future peer writes while preserving already accepted payload
and rights; the native receive shutdown follows their consumption. Message
counts distinguish a zero-length record from an empty queue. A sequential-packet
endpoint also has an internal protocol owner:
a retained native handle used to drain unread input before final native close.
It is excluded from external lifetime roots. Retirement discards unread rights,
records the peer's pending reset, and closes the native handle in order, while
preserving already queued records for the surviving peer. Managed stream and
datagram descriptor transports need no such draining sentinel. The retained
bound-stream control owner described above follows its binding's canonical
reachability and supplies the real provider context for control operations.

The stream and sequential-packet implementation preserves native byte flow and
backpressure. It does not claim Linux's exact buffer accounting: Windows'
transport buffers and the sequential-packet framing overhead determine
capacity. Existing signal behavior also remains: socket failures report
`EPIPE`; Gesher does not generate `SIGPIPE` for these sockets.

#### Retirement, process exit, and cycles

The broker keeps one section observer per canonical endpoint and counts its
own internal capabilities separately from real external owners. External
capabilities include application descriptors, live caller operation pins, and
staged receiver deliveries. A persistent asynchronous connect held by the
broker is an internal capability; it is released when the caller's last
external owner disappears. In-flight socket descriptors are graph edges from the
receiving endpoint to the transferred endpoint; pending accepts are edges
from the listener. A connection's peer is not itself an ownership edge.
Sequential-packet protocol and tail owners are internal references and do not
keep an otherwise unreachable cycle alive.

Collection traces from external roots and retires unreachable endpoints,
including self-cycles and multi-socket cycles. An unavailable kernel ownership
query is treated conservatively, never as proof of death. Retirement releases
queued rights, pending accepts, hidden names and connection slots, even for
byte-only connections and for holders killed without running close. A
synchronous refresh follows an explicit release; a periodic broker worker also
collects process-death cases without waiting for another rights message or
quota failure. The existing legacy sweep still guards each snapshot with the
exact connection identity, so a stale observation cannot retire a reused slot.

The canonical graph therefore covers concurrent final close, a transferred
pre-connect socket, late accept, listener destruction, byte-only process exit,
and rights cycles. It does not rely on absence from a recent-holder list or
on the continued presence of queued descriptors to discover a live endpoint.

#### Validation and remaining API scope

`tools/unix-rights-retirement` builds production `binderd` and the production
POSIX layer, portable Linux oracles, native multiprocess fixtures, and a real
Binder socket-transfer probe. Its CI runs Windows Server 2022 and 2025 without
fixture retries, validates the exact source/binary receipt, and owns and reaps
every fixture's process tree. The main CI also runs the guest C contracts
through the bionic/ELF path. Host native-boundary tests separately exercise
partial handle acquisition, malformed replies, lost acknowledgments, native
I/O failure and ownership ordering under AddressSanitizer/UndefinedBehaviorSanitizer.
These layers provide different evidence; an extracted host test is not a
Windows runtime result.

`SCM_RIGHTS` on Internet carriers, unsupported external named connections,
and operation without a broker still fails explicitly with `EOPNOTSUPP`.
The earlier credential trust decision in section 2 remains: broker-authenticated
process identity does not turn a claimed Android uid/gid into a Windows kernel
credential. Descriptor kinds without a supported transfer representation
continue to fail explicitly.

## Consequences

- Each managed native I/O attempt pays a broker round trip. Datagram and
  sequential-packet records also carry a small header; streams remain
  unframed. The component exercises actual payloads, buffering and deadlines.
- Apps that check `SO_PEERCRED`/`SCM_CREDENTIALS` get the real pid, uid and
  gid of a Gesher sender. The trust boundary in section 2 is documented, and
  not silently equated with the kernel's.
- Descriptor kinds outside section 3's list keep failing explicitly. Each
  added kind needs its own transfer.

## Rejected

- **Accepting `SO_PASSCRED` without delivering credentials:** a fabricated
  capability. The browsers would fail one call later.
- **Pushing handles from the sender into the receiver:** the sender does not
  know which process holds the other end now. Sockets move through `exec`,
  Binder and `SCM_RIGHTS` itself.
- **Pulling handles straight from the sender's process with a claimed
  pid/handle pair:** a forged message could make the receiver duplicate, or
  close with `DUPLICATE_CLOSE_SOURCE`, arbitrary handles of another Gesher
  process. Tokens issued by the broker cannot be forged that way.
