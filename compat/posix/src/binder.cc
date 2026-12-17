// gesher-base: /dev/binder, over binderd (compat/binder/binderd.cc).
//
// $GESHER_BINDER names a binder device served by a binderd; without it, or
// with no binderd serving it, /dev/binder does not exist (ENOENT), so
// libbinder runs in-process only, as before. open() connects the process to
// the broker; each thread's first ioctl connects that thread
// (binder_wire.h). BINDER_WRITE_READ sends the command stream with the
// transaction data the commands point to, and copies each transaction the
// broker returns into the process's binder mapping (the fd's mmap), as the
// kernel driver does, so libbinder sees the same pointers and the same
// BC_FREE_BUFFER protocol. See docs/decisions/0015-services-binder-ipc.md.
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <windows.h>

#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <linux/android/binder.h>
#include <gesher/binder_endpoint.h>
#include <gesher/file_description.h>
#include <gesher/application_shared_memory.h>
// The fork set (gesher/fork.h); absent where a host test compiles this file alone.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif
#include <gesher/rooted_storage_wire.h>
#include "../../usb_storage/protected_runtime_client.h"

#include "binder_internal.h"
#include "socket_internal.h"
#include "binder_file_descriptions.h"
#include "binder_sg.h"
#include "binder_transport.h"
#include "binder_wire.h"
#include "../../binder/native_name_resolution_wire.h"
#include "../../binder/raw_dns_wire.h"
#include "record_lock_operation.h"
#include "record_lock_diagnostics.h"
#include "internal.h"
#include "native_fence_internal.h"
#include "../../binder/loopback_relay.h"
#include "../../binder/capture_policy_channel.h"
#include "record_lock_descriptors.h"

namespace gesher {
namespace {

namespace wire = binder_wire;

// --- pipes -------------------------------------------------------------------

bool ReadExact(HANDLE pipe, void* buf, size_t n) {
  uint8_t* p = static_cast<uint8_t*>(buf);
  while (n > 0) {
    DWORD got = 0;
    DWORD want = n > 0x10000000 ? 0x10000000 : static_cast<DWORD>(n);
    if (!ReadFile(pipe, p, want, &got, nullptr) || got == 0) return false;
    p += got;
    n -= got;
  }
  return true;
}

bool WriteExact(HANDLE pipe, const void* buf, size_t n) {
  const uint8_t* p = static_cast<const uint8_t*>(buf);
  while (n > 0) {
    DWORD put = 0;
    DWORD want = n > 0x10000000 ? 0x10000000 : static_cast<DWORD>(n);
    if (!WriteFile(pipe, p, want, &put, nullptr) || put == 0) return false;
    p += put;
    n -= put;
  }
  return true;
}

struct Message {
  std::vector<uint8_t> bytes = std::vector<uint8_t>(4);  // the length, filled in by Send
  void Write(const void* data, size_t n) {
    if (n == 0) return;
    const uint8_t* b = static_cast<const uint8_t*>(data);
    bytes.insert(bytes.end(), b, b + n);
  }
  template <typename T>
  void Put(const T& v) {
    Write(&v, sizeof(T));
  }
};

bool Send(HANDLE pipe, Message& m) {
  uint32_t len = static_cast<uint32_t>(m.bytes.size() - 4);
  memcpy(m.bytes.data(), &len, 4);
  return WriteExact(pipe, m.bytes.data(), m.bytes.size());
}

bool Receive(HANDLE pipe, std::vector<uint8_t>* out) {
  uint32_t len;
  if (!ReadExact(pipe, &len, sizeof(len)) || len > (64u << 20)) return false;
  out->resize(len);
  return ReadExact(pipe, out->data(), len);
}

struct Reader {
  const uint8_t* p;
  const uint8_t* end;
  bool Read(void* out, size_t n) {
    if (static_cast<size_t>(end - p) < n) return false;
    memcpy(out, p, n);
    p += n;
    return true;
  }
  template <typename T>
  bool Get(T* out) {
    return Read(out, sizeof(T));
  }
};

std::wstring PipeName() {
  if (binder_endpoint::Current().IsStandalone()) return {};
  const char* device = getenv("GESHER_BINDER");
  if (device == nullptr || device[0] == '\0') return {};
  return std::wstring(wire::kPipePrefix) + Widen(device);
}

std::wstring RecordPipeName() {
  if (ProtectedBinderEndpoint()) return L"private authenticated endpoint";
  if (!binder_endpoint::Current().IsStandalone()) return PipeName();
  const DWORD pid = binder_endpoint::Current().StandaloneRecordBrokerPid();
  return pid != 0 ? wire::kStandaloneRecordPipe + std::to_wstring(pid) : std::wstring{};
}

HANDLE ConnectPipe(const std::wstring& name) {
  if (const auto* endpoint = ProtectedBinderEndpoint()) return OpenProtectedBinder(*endpoint);
  for (int attempt = 0; attempt < 50; ++attempt) {
    HANDLE h = CreateFileW(name.c_str(), wire::kPipeClientAccess, 0, nullptr, OPEN_EXISTING,
                           SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      if (binder_endpoint::Current().VerifyPipe(h)) return h;
      CloseHandle(h);
      SetLastError(ERROR_ACCESS_DENIED);
      return INVALID_HANDLE_VALUE;
    }
    if (GetLastError() != ERROR_PIPE_BUSY) return INVALID_HANDLE_VALUE;
    WaitNamedPipeW(name.c_str(), 100);
  }
  SetLastError(ERROR_PIPE_BUSY);
  return INVALID_HANDLE_VALUE;
}

// --- the open device ------------------------------------------------------------

struct Allocation {
  uint64_t id;          // the broker's buffer
  size_t offset;        // in the mapping, or kMalloced
  size_t size;
};
constexpr size_t kMalloced = SIZE_MAX;

struct BinderFile {
  std::wstring pipe_name;
  HANDLE proc_pipe = INVALID_HANDLE_VALUE;
  uint32_t proc_id = 0;
  uint64_t key = 0;
  bool non_block = false;
  // The process that opened it. A forked child (gesher/fork.h, ADR 0092)
  // shares the parent's broker connections and has no copy of its binder
  // mapping: as Android's libbinder, binder is not usable there.
  DWORD owner = GetCurrentProcessId();

  std::mutex mutex;  // guards what follows
  uint8_t* map = nullptr;
  size_t map_size = 0;
  std::map<size_t, size_t> free_blocks;  // offset -> size, in the mapping
  std::unordered_map<uintptr_t, Allocation> allocations;

  ~BinderFile() {
    // Closing the process's connection releases it in the broker.
    if (proc_pipe != INVALID_HANDLE_VALUE) CloseHandle(proc_pipe);
    std::lock_guard<std::mutex> lock(mutex);
    for (auto& [ptr, a] : allocations) {
      if (a.offset == kMalloced) free(reinterpret_cast<void*>(ptr));
    }
  }

  // A block for a transaction the broker delivers: in the mapping when it
  // fits (as the kernel allocates it), else on the heap.
  uint8_t* Allocate(size_t size, uint64_t id, bool require_mapping = false) {
    size = (size + 7) & ~size_t{7};
    if (size == 0) size = 8;
    std::lock_guard<std::mutex> lock(mutex);
    for (auto it = free_blocks.begin(); it != free_blocks.end(); ++it) {
      if (it->second < size) continue;
      size_t offset = it->first;
      size_t rest = it->second - size;
      free_blocks.erase(it);
      if (rest > 0) free_blocks[offset + size] = rest;
      uint8_t* p = map + offset;
      allocations[reinterpret_cast<uintptr_t>(p)] = {id, offset, size};
      return p;
    }
    // New PTR payloads obey the actual receiver mapping capacity. Legacy
    // plain transactions retain their existing heap fallback as open scope.
    if (require_mapping) return nullptr;
    uint8_t* p = static_cast<uint8_t*>(malloc(size));
    if (p != nullptr) allocations[reinterpret_cast<uintptr_t>(p)] = {id, kMalloced, size};
    return p;
  }

  // BC_FREE_BUFFER: the broker's id for the block at ptr, which is freed.
  uint64_t Free(uintptr_t ptr) {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = allocations.find(ptr);
    if (it == allocations.end()) return 0;
    Allocation a = it->second;
    allocations.erase(it);
    if (a.offset == kMalloced) {
      free(reinterpret_cast<void*>(ptr));
      return a.id;
    }
    // Coalesce with the neighbouring free blocks.
    size_t offset = a.offset;
    size_t size = a.size;
    auto next = free_blocks.lower_bound(offset);
    if (next != free_blocks.end() && next->first == offset + size) {
      size += next->second;
      next = free_blocks.erase(next);
    }
    if (next != free_blocks.begin()) {
      auto prev = std::prev(next);
      if (prev->first + prev->second == offset) {
        prev->second += size;
        return a.id;
      }
    }
    free_blocks[offset] = size;
    return a.id;
  }
};

std::mutex files_mutex;
std::unordered_map<int, std::shared_ptr<BinderFile>> files;

std::shared_ptr<BinderFile> Lookup(int fd) {
  std::lock_guard<std::mutex> lock(files_mutex);
  if (files.empty()) return nullptr;
  auto it = files.find(fd);
  return it == files.end() ? nullptr : it->second;
}

// --- per-thread connections -----------------------------------------------------

struct ThreadConnection {
  std::weak_ptr<BinderFile> file;
  BinderFile* key;
  HANDLE pipe;
};

struct ThreadConnections {
  std::vector<ThreadConnection> list;
  ~ThreadConnections() {
    for (ThreadConnection& c : list) CloseHandle(c.pipe);
  }
};

// Fiber-local storage, whose callback runs when any thread exits, closes the
// thread's connections: the broker then releases the binder thread
// (binder_thread_release), as the kernel does when a thread exits.
DWORD fls_index = FLS_OUT_OF_INDEXES;
std::once_flag fls_once;

void NTAPI FreeThreadConnections(void* data) { delete static_cast<ThreadConnections*>(data); }

ThreadConnections* Connections() {
  std::call_once(fls_once, [] { fls_index = FlsAlloc(FreeThreadConnections); });
  if (fls_index == FLS_OUT_OF_INDEXES) return nullptr;
  auto* conns = static_cast<ThreadConnections*>(FlsGetValue(fls_index));
  if (conns == nullptr) {
    conns = new ThreadConnections;
    FlsSetValue(fls_index, conns);
  }
  return conns;
}

// The calling thread's connection for `file`, opened on first use. Returns
// INVALID_HANDLE_VALUE with errno set on failure.
HANDLE ThreadPipe(const std::shared_ptr<BinderFile>& file) {
  ThreadConnections* conns = Connections();
  if (conns == nullptr) return errno = ENOMEM, INVALID_HANDLE_VALUE;
  for (auto it = conns->list.begin(); it != conns->list.end();) {
    if (it->file.expired()) {  // a closed fd's
      CloseHandle(it->pipe);
      it = conns->list.erase(it);
      continue;
    }
    if (it->key == file.get()) return it->pipe;
    ++it;
  }
  HANDLE pipe = ConnectPipe(file->pipe_name);
  if (pipe == INVALID_HANDLE_VALUE) return errno = EBADF, INVALID_HANDLE_VALUE;
  Message hello;
  hello.Put<uint32_t>(wire::kHelloThread);
  hello.Put<uint32_t>(wire::kMagic);
  hello.Put<uint32_t>(wire::kVersion);
  hello.Put<uint32_t>(file->proc_id);
  hello.Put<uint64_t>(file->key);
  hello.Put<uint32_t>(GetCurrentThreadId());
  std::vector<uint8_t> reply;
  int32_t status = -EBADF;
  if (!Send(pipe, hello) || !Receive(pipe, &reply) || reply.size() < 4) {
    CloseHandle(pipe);
    return errno = EBADF, INVALID_HANDLE_VALUE;
  }
  memcpy(&status, reply.data(), 4);
  if (status != 0) {
    CloseHandle(pipe);
    return errno = -status, INVALID_HANDLE_VALUE;
  }
  conns->list.push_back({file, file.get(), pipe});
  return pipe;
}

void CloseThreadPipe(BinderFile* file) {
  ThreadConnections* conns = Connections();
  if (conns == nullptr) return;
  for (auto it = conns->list.begin(); it != conns->list.end(); ++it) {
    if (it->key == file) {
      CloseHandle(it->pipe);
      conns->list.erase(it);
      return;
    }
  }
}

// --- ioctls ---------------------------------------------------------------------------

// File descriptors in transactions (BINDER_TYPE_FD). The kernel installs a
// new fd for the same open file in the receiver. Here the sender puts the
// fd's Windows handle in the object (its 64-bit pad_binder, which shares the
// fd's union), binderd duplicates it into the receiving process
// (DuplicateHandle). That staging handle remains broker-owned; the receiver
// duplicates it again and adopts only its distinct local copy. A socket's fd
// (open on NUL) travels as its SOCKET handle. A canonical Unix description
// also carries a section in the side table and its anonymous gate in
// pad_flags and the high 32 bits of the object's cookie. Legacy sockets use
// those bits for their metadata (ADR 0088 phase 3). binderd copies an fd object's cookie
// unchanged; its low 32 bits keep libbinder's value (the sender's ownership
// flag), which the receiver gets back as sent. A completed native fence
// travels as its read-only completion event (kNativeFenceFileDescription), with
// its type in pad_flags and no shared description. Ordinary files retain their
// full cookie and carry shared descriptions in the separate side table.
// Only fds backed by a Windows handle (files, memfds, pipes, sockets) travel;
// any other goes as handle 0,
// which binderd refuses (BR_FAILED_REPLY).
template <typename F>
void ForEachFdObject(uint8_t* data, size_t data_size, const void* offsets, size_t offsets_size,
                     F f) {
  const uint8_t* offs = static_cast<const uint8_t*>(offsets);
  for (size_t i = 0; i + sizeof(binder_size_t) <= offsets_size; i += sizeof(binder_size_t)) {
    binder_size_t off;
    memcpy(&off, offs + i, sizeof(off));
    if (off > data_size || data_size - off < sizeof(binder_fd_object)) continue;
    binder_fd_object obj;
    memcpy(&obj, data + off, sizeof(obj));
    if (obj.hdr.type != BINDER_TYPE_FD) continue;
    f(off, obj);
    memcpy(data + off, &obj, sizeof(obj));
  }
}

bool SendFds(uint8_t* data, size_t data_size, const void* offsets, size_t offsets_size,
             std::vector<wire::FileDescription>* descriptions,
             std::vector<std::shared_ptr<void>>* pins) {
  bool ok = true;
  ForEachFdObject(data, data_size, offsets, offsets_size, [&](uint64_t offset, binder_fd_object& obj) {
    if (!ok) { obj.pad_binder = 0; return; }
    const int fd = static_cast<int>(obj.fd);
    DescriptorSnapshotPtr snapshot;
    std::shared_ptr<SocketTransferPin> socket_pin;
    const int captured = CaptureSocketTransfer(fd, &socket_pin);
    if (captured < 0) { ok = false; obj.pad_binder = 0; return; }
    if (captured != 0) {
      // Capture the native and its lifetime capability together, without
      // nesting the descriptor-table transaction with a socket operation.
      obj.pad_flags = static_cast<__u32>(socket_pin->metadata);
      obj.cookie = (obj.cookie & 0xffffffffu) | (socket_pin->metadata & 0xffffffff00000000ull);
      obj.pad_binder = socket_pin->socket;
      descriptions->push_back({offset, socket_pin->shared, wire::kSocketFileDescription, 0});
      pins->push_back(std::move(socket_pin));
      return;
    }
    {
      record_locks::DescriptorGuard guard;
      SocketFd socket_state;
      const bool datagram = LookupSocket(fd, &socket_state) && ws::HasDatagramRelay(socket_state.description);
      if (ws::HasLoopbackRelay(socket_state.description) && !datagram) {
        errno = EOPNOTSUPP; ok = false; obj.pad_binder = 0; return;
      }
      uintptr_t fence_event = 0;
      uint64_t fence_metadata = 0;
      if (TransferNativeFence(fd, &fence_event, &fence_metadata)) {
        // A completed native fence is its typed read-only event, not the NUL
        // reservation behind the descriptor. Pin a duplicate until the broker
        // consumes this stream, even if the sender closes its last fd.
        auto pin = std::make_shared<DescriptorSnapshot>();
        if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(fence_event),
                             GetCurrentProcess(), &pin->handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
          ok = false; obj.pad_binder = 0; return;
        }
        obj.pad_flags = static_cast<__u32>(fence_metadata);
        obj.pad_binder = reinterpret_cast<uintptr_t>(pin->handle);
        descriptions->push_back({offset, 0, wire::kNativeFenceFileDescription, 0});
        pins->push_back(std::move(pin));
        return;
      }
      snapshot = CaptureDescriptor(fd);
    }
    HANDLE shared = snapshot && snapshot->kind != DescriptorKind::kUnshareable
        ? ShareFileDescription(snapshot) : nullptr;
    if (!shared) { ok = false; obj.pad_binder = 0; return; }
    obj.pad_flags = 0;
    obj.pad_binder = reinterpret_cast<uintptr_t>(snapshot->handle);
    descriptions->push_back({offset, reinterpret_cast<uintptr_t>(shared),
                             static_cast<uint32_t>(snapshot->kind), 0,reinterpret_cast<uintptr_t>(ShareFileDescriptionGate(snapshot))});
    pins->push_back(std::move(snapshot));
  });
  return ok;
}

bool ReceiveFds(uint8_t* data, size_t data_size, const void* offsets, size_t offsets_size,
                const std::vector<wire::FileDescription>& descriptions) {
  bool ok = true;
  size_t next = 0;
  ForEachFdObject(data, data_size, offsets, offsets_size, [&](uint64_t, binder_fd_object& obj) {
    const auto& description = descriptions[next++];  // validated before allocation/claim
    HANDLE staging = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(obj.pad_binder));
    HANDLE owned = nullptr, shared = nullptr,gate=nullptr;
    int fd = -1;
    if (description.kind == wire::kSocketFileDescription) {
      SocketCapabilityOwner capability;
      uint64_t metadata = uint64_t{obj.pad_flags} | (obj.cookie & 0xffffffff00000000ull);
      bool admitted = true;
      if (description.shared_handle != 0) {
        // Staging remains broker-owned through kFinishBuffer. Acquire our
        // counted capability before the native socket, so process death at
        // any step cannot leave an uncounted endpoint alive.
        HANDLE shared_staging = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(description.shared_handle));
        HANDLE gate_staging = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(metadata));
        admitted = DuplicateHandle(GetCurrentProcess(), shared_staging, GetCurrentProcess(), &capability.section,
                                   0, FALSE, DUPLICATE_SAME_ACCESS) &&
                   DuplicateHandle(GetCurrentProcess(), gate_staging, GetCurrentProcess(), &capability.gate,
                                   0, FALSE, DUPLICATE_SAME_ACCESS);
        metadata = reinterpret_cast<uintptr_t>(capability.gate);
      }
      if (admitted && DuplicateHandle(GetCurrentProcess(), staging, GetCurrentProcess(), &owned,
                                      0, FALSE, DUPLICATE_SAME_ACCESS)) {
        // Consumes the native, section and gate on both success and failure.
        const auto section = reinterpret_cast<uintptr_t>(capability.section);
        capability.Release();
        fd = AdoptSocket(reinterpret_cast<uintptr_t>(owned), metadata,
                         section);
      }
    } else if (DuplicateHandle(GetCurrentProcess(), staging, GetCurrentProcess(), &owned,
                                0, FALSE, DUPLICATE_SAME_ACCESS)) {
      if (description.kind == wire::kNativeFenceFileDescription) {
        // Consumes the handle; admits only an immutable signaled completion event.
        fd = AdoptNativeFence(owned, obj.pad_flags);
      } else if (description.kind == wire::kApplicationSharedMemoryDescription) {
        // A protected-only typed transfer. Derive a fresh local description
        // from the reduced kernel handle; never adopt a producer's writable
        // metadata or accept this type over ordinary discovery.
        if (ProtectedBinderEndpoint() && GetFileType(owned) == FILE_TYPE_DISK) {
          auto snapshot = CaptureFileHandle(owned);
          const int flags = snapshot ? FileDescriptionIoFlags(snapshot) : -1;
          if (flags >= 0 && (flags & (O_ACCMODE | O_PATH)) == O_RDONLY) {
            fd = AttachFileDescription(snapshot, true);
          }
        }
        CloseHandle(owned);
      } else {
        HANDLE shared_staging = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(description.shared_handle));
        if (DuplicateHandle(GetCurrentProcess(), shared_staging, GetCurrentProcess(), &shared,
                            0, FALSE, DUPLICATE_SAME_ACCESS)) {
          const HANDLE staged_gate=reinterpret_cast<HANDLE>(static_cast<uintptr_t>(description.pipe_gate));
          if(!staged_gate||DuplicateHandle(GetCurrentProcess(),staged_gate,GetCurrentProcess(),&gate,0,FALSE,DUPLICATE_SAME_ACCESS))
            fd = AdoptFileDescription(owned, shared, static_cast<DescriptorKind>(description.kind), true,gate);
          else { CloseHandle(owned);CloseHandle(shared); }
        } else {
          CloseHandle(owned);
        }
      }
    }
    if (fd < 0) ok = false;
    obj.pad_flags = 0;
    if (description.kind == wire::kSocketFileDescription) obj.cookie &= 0xffffffffu;
    obj.pad_binder = 0;
    obj.fd = static_cast<__u32>(fd);
  });
  return ok;
}

void CloseReceivedFds(uint8_t* data, size_t data_size, const void* offsets, size_t offsets_size) {
  ForEachFdObject(data, data_size, offsets, offsets_size, [](uint64_t, binder_fd_object& obj) {
    if (obj.fd != static_cast<__u32>(-1)) close(static_cast<int>(obj.fd));
    obj.fd = static_cast<__u32>(-1);
  });
}

// The uid the driver gives this process's transactions (Binder.getCallingUid
// in the receiver): getuid(), or $GESHER_BINDER_UID. Every gesher-base process
// is uid 10000; the system server sets GESHER_BINDER_UID=1000 (SYSTEM_UID)
// before it opens the driver, so that apps see their calls come from the
// system, as ApplicationThread checks.
uint32_t BinderUid() {
  const char* uid = getenv("GESHER_BINDER_UID");
  if (uid != nullptr && uid[0] != '\0') return static_cast<uint32_t>(strtoul(uid, nullptr, 10));
  return getuid();
}

bool IsTransactionCommand(uint32_t cmd) {
  return cmd == BC_TRANSACTION || cmd == BC_REPLY || cmd == BC_TRANSACTION_SG ||
         cmd == BC_REPLY_SG;
}

// Equivalent to a guarded user copy: bad/unmapped/changing caller pointers
// become transaction failures instead of faults in the shim or broker.
bool CopyUser(void* destination, const void* source, size_t size) {
  if (size == 0) return true;
  SIZE_T copied = 0;
  return ReadProcessMemory(GetCurrentProcess(), source, destination, size, &copied) && copied == size;
}

bool CopyToUser(void* destination, const void* source, size_t size) {
  if (size == 0) return true;
  // WriteProcessMemory can temporarily make read-only pages writable. Reject
  // stable nonwritable output before using that API; this is not a guarantee
  // against concurrent protection changes/unmapping or partial-copy races.
  const uintptr_t begin = reinterpret_cast<uintptr_t>(destination);
  if (begin == 0 || size > UINTPTR_MAX - begin) return false;
  const uintptr_t end = begin + size;
  for (uintptr_t at = begin; at < end;) {
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(reinterpret_cast<const void*>(at), &region, sizeof(region)) != sizeof(region) ||
        region.State != MEM_COMMIT || (region.Protect & PAGE_GUARD) != 0) return false;
    const DWORD protection = region.Protect & 0xff;
    if (protection != PAGE_READWRITE && protection != PAGE_WRITECOPY &&
        protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(region.BaseAddress);
    if (base > at || region.RegionSize > UINTPTR_MAX - base) return false;
    const uintptr_t next = base + region.RegionSize;
    if (next <= at) return false;
    at = next;
  }
  SIZE_T copied = 0;
  return WriteProcessMemory(GetCurrentProcess(), destination, source, size, &copied) && copied == size;
}

bool BufferResult(HANDLE pipe, uint32_t operation, uint64_t id, bool accepted = false) {
  Message message;
  message.Put<uint32_t>(operation);
  message.Put(id);
  if (operation == wire::kFinishBuffer) message.Put<uint32_t>(accepted ? 1 : 0);
  std::vector<uint8_t> reply;
  int32_t status = -EBADF;
  return Send(pipe, message) && Receive(pipe, &reply) && reply.size() == sizeof(status) &&
      (memcpy(&status, reply.data(), sizeof(status)), status == 0);
}

int WriteRead(const std::shared_ptr<BinderFile>& file, binder_write_read* bwr) {
  HANDLE pipe = ThreadPipe(file);
  if (pipe == INVALID_HANDLE_VALUE) return -1;

  Message m;
  std::vector<std::shared_ptr<void>> outbound_fds;
  m.Put<uint32_t>(wire::kWriteRead);
  uint64_t read_size = bwr->read_size > bwr->read_consumed ? bwr->read_size - bwr->read_consumed : 0;
  m.Put<uint64_t>(read_size);
  m.Put<uint32_t>(bwr->read_consumed == 0 ? 1 : 0);
  m.Put<uint32_t>(file->non_block ? 1 : 0);

  // The command stream, with the data each transaction points to.
  std::vector<size_t> starts;  // each command's offset in the write buffer
  if (bwr->write_consumed > bwr->write_size || bwr->write_size > binder_sg::kMaxBytes ||
      bwr->read_consumed > bwr->read_size || bwr->read_size > binder_sg::kMaxBytes) {
    return errno = EINVAL, -1;
  }
  std::vector<uint8_t> command_bytes(static_cast<size_t>(bwr->write_size));
  if (!CopyUser(command_bytes.data(), reinterpret_cast<const void*>(bwr->write_buffer), command_bytes.size())) {
    return errno = EFAULT, -1;
  }
  const uint8_t* wbase = command_bytes.data();
  size_t wpos = bwr->write_consumed;
  while (wpos < bwr->write_size) {
    if (bwr->write_size - wpos < 4) return errno = EINVAL, -1;
    starts.push_back(wpos);
    uint32_t cmd;
    memcpy(&cmd, wbase + wpos, 4);
    size_t size = _IOC_SIZE(cmd);
    if (bwr->write_size - wpos - 4 < size) return errno = EINVAL, -1;
    const uint8_t* arg = wbase + wpos + 4;
    if (!binder_sg::Range(m.bytes.size() - 4, 4 + size +
        (IsTransactionCommand(cmd) ? sizeof(int32_t) : 0), binder_sg::kMaxBytes)) return errno = EINVAL, -1;
    m.Put(cmd);
    if (IsTransactionCommand(cmd)) {
      binder_transaction_data tr;
      memcpy(&tr, arg, sizeof(tr));
      const void* data = reinterpret_cast<const void*>(tr.data.ptr.buffer);
      const void* offsets = reinterpret_cast<const void*>(tr.data.ptr.offsets);
      uint64_t extra_size = 0;
      if (cmd == BC_TRANSACTION_SG || cmd == BC_REPLY_SG) {
        memcpy(&extra_size, arg + sizeof(tr), sizeof(extra_size));
      }
      std::vector<uint8_t> snapshot;
      std::vector<uint64_t> snapshot_offsets;
      std::vector<uint8_t> extra;
      std::vector<wire::FileDescription> descriptions;
      int32_t copy_error = 0;
      if (!binder_sg::Dimensions(tr.data_size, tr.offsets_size, extra_size)) {
        copy_error = EINVAL;
      } else {
        const uint64_t header_end = m.bytes.size() - 4 + size + sizeof(int32_t);
        const uint64_t body_size = tr.data_size + tr.offsets_size + extra_size;
        // Aggregate wire budget is checked before snapshots/extra allocations,
        // including every prior command in this same ioctl message.
        if (!binder_sg::Range(header_end, body_size, binder_sg::kMaxBytes)) {
          copy_error = EINVAL;
        } else {
        snapshot.resize(static_cast<size_t>(tr.data_size));
        snapshot_offsets.resize(static_cast<size_t>(tr.offsets_size / sizeof(uint64_t)));
        if (!CopyUser(snapshot.data(), data, snapshot.size()) ||
            !CopyUser(snapshot_offsets.data(), offsets, static_cast<size_t>(tr.offsets_size))) {
          copy_error = EFAULT;
        } else {
          bool user_fault = false;
          if (!binder_sg::Capture(&snapshot, snapshot_offsets, static_cast<size_t>(extra_size), &extra,
              [&](void* to, const void* from, size_t bytes) {
                if (CopyUser(to, from, bytes)) return true;
                user_fault = true;
                return false;
              })) copy_error = user_fault ? EFAULT : EINVAL;
        }
        }
      }
      tr.data.ptr.buffer = 0;
      tr.data.ptr.offsets = 0;
      if (copy_error == 0) {
        size_t count = 0;
        ForEachFdObject(snapshot.data(), snapshot.size(), snapshot_offsets.data(),
                       snapshot_offsets.size() * sizeof(uint64_t), [&](uint64_t, binder_fd_object&) { ++count; });
        if (count > wire::kMaxFileDescriptions ||
            !binder_sg::Range(m.bytes.size() - 4 + size + sizeof(int32_t) + sizeof(uint32_t),
                    snapshot.size() + snapshot_offsets.size() * sizeof(uint64_t) + extra.size() +
                    count * sizeof(wire::FileDescription), binder_sg::kMaxBytes)) {
          copy_error = EINVAL;
        } else {
          const size_t previous_pins = outbound_fds.size();
          if (!SendFds(snapshot.data(), snapshot.size(), snapshot_offsets.data(),
                       snapshot_offsets.size() * sizeof(uint64_t), &descriptions, &outbound_fds)) {
            copy_error = EBADF;
            outbound_fds.resize(previous_pins);
          }
        }
      }
      m.Put(tr);
      if (size > sizeof(tr)) m.Write(arg + sizeof(tr), size - sizeof(tr));  // buffers_size
      m.Put(copy_error);
      if (copy_error == 0) {
        m.Put<uint32_t>(static_cast<uint32_t>(descriptions.size()));
        m.Write(snapshot.data(), snapshot.size());
        m.Write(snapshot_offsets.data(), snapshot_offsets.size() * sizeof(uint64_t));
        m.Write(extra.data(), extra.size());
        m.Write(descriptions.data(), descriptions.size() * sizeof(wire::FileDescription));
      }
    } else if (cmd == BC_FREE_BUFFER) {
      binder_uintptr_t ptr;
      memcpy(&ptr, arg, sizeof(ptr));
      m.Put<uint64_t>(file->Free(ptr));
    } else {
      m.Write(arg, size);
    }
    wpos += 4 + size;
  }

  if (m.bytes.size() - 4 > binder_sg::kMaxBytes) return errno = EINVAL, -1;

  std::vector<uint8_t> reply;
  if (!Send(pipe, m) || !Receive(pipe, &reply)) {
    CloseThreadPipe(file.get());
    return errno = EBADF, -1;
  }
  Reader r{reply.data(), reply.data() + reply.size()};
  int32_t status;
  uint32_t consumed;
  if (!r.Get(&status) || !r.Get(&consumed)) {
    CloseThreadPipe(file.get());
    return errno = EBADF, -1;
  }
  bwr->write_consumed = consumed >= starts.size() ? bwr->write_size : starts[consumed];
  if (status < 0) {
    if (status == -EBADF) CloseThreadPipe(file.get());
    bwr->read_consumed = 0;
    return errno = -status, -1;
  }

  // The return stream, each transaction's data copied into the mapping.
  size_t rpos = bwr->read_consumed;
  auto publish = [&](const void* bytes, size_t length) {
    if (!binder_sg::Range(rpos, length, bwr->read_size) ||
        bwr->read_buffer > UINTPTR_MAX - rpos) return false;
    return CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(bwr->read_buffer + rpos)), bytes, length);
  };
  while (r.p < r.end) {
    uint32_t cmd;
    if (!r.Get(&cmd)) { CloseThreadPipe(file.get()); return errno = EBADF, -1; }
    size_t size = _IOC_SIZE(cmd);
    if (!binder_sg::Range(rpos, 4 + size, bwr->read_size)) {
      CloseThreadPipe(file.get());  // rolls back any not-yet-claimed delivery
      return errno = EFAULT, -1;
    }
    std::vector<uint8_t> command(4 + size);
    memcpy(command.data(), &cmd, 4);
    if (cmd == BR_TRANSACTION || cmd == BR_REPLY) {
      binder_transaction_data tr;
      uint64_t id;
      if (!r.Get(&tr) || !r.Get(&id)) { CloseThreadPipe(file.get()); return errno = EBADF, -1; }
      auto abandon = [&](uint8_t* block, bool claimed, int error) {
        if (block != nullptr) {
          if (claimed) CloseReceivedFds(block, static_cast<size_t>(tr.data_size),
              block + ((tr.data_size + 7) & ~uint64_t{7}), static_cast<size_t>(tr.offsets_size));
          file->Free(reinterpret_cast<uintptr_t>(block));
        }
        if (!BufferResult(pipe, wire::kFinishBuffer, id, false)) CloseThreadPipe(file.get());
        bwr->read_consumed = rpos;
        errno = error;
        return -1;
      };
      uint64_t extra_size;
      uint32_t description_count;
      if (!r.Get(&extra_size) || !r.Get(&description_count) ||
          !binder_sg::Dimensions(tr.data_size, tr.offsets_size, extra_size) ||
          description_count > tr.offsets_size / sizeof(uint64_t) ||
          description_count > wire::kMaxFileDescriptions) {
        return abandon(nullptr, false, EBADF);
      }
      size_t data_size = static_cast<size_t>(tr.data_size);
      size_t aligned = (data_size + 7) & ~size_t{7};
      const size_t offsets_size = static_cast<size_t>(tr.offsets_size);
      const size_t extra_offset = aligned + offsets_size;
      const uint64_t wire_bytes = tr.data_size + tr.offsets_size + extra_size +
          static_cast<uint64_t>(description_count) * sizeof(wire::FileDescription);
      if (wire_bytes > static_cast<uint64_t>(r.end - r.p)) return abandon(nullptr, false, EBADF);
      // Receive owns this immutable reply until WriteRead returns. Validate its
      // byte ranges directly, then copy once into the receiver-owned allocation.
      // Wire offsets and the descriptor table can follow an odd-sized payload.
      const uint8_t* data = r.p;
      const uint8_t* offsets = data + data_size;
      const uint8_t* extra = offsets + offsets_size;
      std::vector<wire::FileDescription> descriptions(description_count);
      if (!descriptions.empty()) {
        memcpy(descriptions.data(), extra + static_cast<size_t>(extra_size),
               descriptions.size() * sizeof(wire::FileDescription));
      }
      r.p += static_cast<size_t>(wire_bytes);
      binder_sg::Layout layout;
      if (!binder_sg::WireLayout(data, data_size, offsets, offsets_size,
                                static_cast<size_t>(extra_size), &layout) ||
          !wire::ValidFileDescriptions(data, data_size, offsets, offsets_size, descriptions))
        return abandon(nullptr, false, EBADF);
      uint8_t* block = file->Allocate(extra_offset + static_cast<size_t>(extra_size), id, !layout.pointers.empty());
      if (block == nullptr) return abandon(nullptr, false, ENOMEM);
      if (data_size != 0) memcpy(block, data, data_size);
      if (offsets_size != 0) memcpy(block + aligned, offsets, offsets_size);
      if (extra_size != 0) memcpy(block + extra_offset, extra, static_cast<size_t>(extra_size));
      binder_sg::Rebase(block, block + extra_offset, layout);
      if (!BufferResult(pipe, wire::kClaimBuffer, id)) return abandon(block, false, EBADF);
      if (!ReceiveFds(block, data_size, block + aligned, tr.offsets_size, descriptions))
        return abandon(block, true, EMFILE);
      tr.data.ptr.buffer = reinterpret_cast<binder_uintptr_t>(block);
      tr.data.ptr.offsets = reinterpret_cast<binder_uintptr_t>(block + aligned);
      memcpy(command.data() + 4, &tr, sizeof(tr));
      if (!publish(command.data(), command.size())) return abandon(block, true, EFAULT);
      rpos += command.size();
      bwr->read_consumed = rpos;  // A published command remains caller-owned.
      if (!BufferResult(pipe, wire::kFinishBuffer, id, true)) {
        CloseThreadPipe(file.get());
        return errno = EBADF, -1;
      }
      continue;
    } else if (!r.Read(command.data() + 4, size)) {
      CloseThreadPipe(file.get());
      return errno = EBADF, -1;
    }
    if (!publish(command.data(), command.size())) {
      // A preceding NOOP/reference command can fault before we parse the
      // transaction later in this same broker reply. Closing the connection
      // aborts that pending delivery and wakes its synchronous sender too.
      CloseThreadPipe(file.get());
      return errno = EFAULT, -1;
    }
    rpos += 4 + size;
    bwr->read_consumed = rpos;
  }
  bwr->read_consumed = rpos;
  return 0;
}

// An ioctl the broker answers: `in` bytes of the argument go, `out` come back.
int Forward(const std::shared_ptr<BinderFile>& file, uint32_t request, void* arg, size_t in,
            size_t out) {
  HANDLE pipe = ThreadPipe(file);
  if (pipe == INVALID_HANDLE_VALUE) return -1;
  Message m;
  m.Put<uint32_t>(wire::kIoctl);
  m.Put<uint32_t>(request);
  if (in > 0) m.Write(arg, in);
  std::vector<uint8_t> reply;
  if (!Send(pipe, m) || !Receive(pipe, &reply) || reply.size() < 4) return errno = EBADF, -1;
  int32_t status;
  memcpy(&status, reply.data(), 4);
  if (status < 0) return errno = -status, -1;
  if (out > 0 && reply.size() >= 4 + out) memcpy(arg, reply.data() + 4, out);
  return 0;
}

}  // namespace

bool UsesProtectedBinder() { return ProtectedBinderEndpoint() != nullptr; }

int PublishApplicationSharedMemory(int fd, size_t size) {
  const auto* endpoint = ProtectedBinderEndpoint();
  if (!endpoint) return 0;
  auto snapshot = CaptureDescriptor(fd);
  if (!snapshot || snapshot->kind != DescriptorKind::kFile) return errno = EBADF, -1;
  HANDLE pipe = OpenProtectedBinder(*endpoint);
  if (pipe == INVALID_HANDLE_VALUE) return errno = EACCES, -1;
  Message request;
  request.Put<uint32_t>(wire::kPublishApplicationSharedMemory);
  request.Put<uint32_t>(wire::kMagic);
  request.Put<uint32_t>(wire::kVersion);
  request.Put<uint64_t>(reinterpret_cast<uintptr_t>(snapshot->handle));
  request.Put<uint64_t>(size);
  std::vector<uint8_t> reply;
  const bool received = Send(pipe, request) && Receive(pipe, &reply);
  CloseHandle(pipe);
  if (!received || reply.size() != sizeof(uint32_t)) return errno = EIO, -1;
  uint32_t status = 0;
  memcpy(&status, reply.data(), sizeof(status));
  if (status != ERROR_SUCCESS) return errno = ErrnoFromWin32(status), -1;
  return 0;
}

int DuplicateApplicationSharedMemoryReadOnly(int fd) {
  auto source = CaptureDescriptor(fd);
  if (!source || source->kind != DescriptorKind::kFile ||
      GetFileType(source->handle) != FILE_TYPE_DISK) return errno = EBADF, -1;
  HANDLE readonly = nullptr;
  constexpr DWORD access = FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  if (!DuplicateHandle(GetCurrentProcess(), source->handle, GetCurrentProcess(), &readonly,
                       access, FALSE, 0)) return FailWithLastError();
  // Do not CaptureFileHandle here: its exact-object match can reuse the
  // producer's writable OFD. This is a new read-only descriptor description.
  int result = _open_osfhandle(reinterpret_cast<intptr_t>(readonly),
                             _O_RDONLY | _O_BINARY | _O_NOINHERIT);
  if (result < 0) {
    const int error = gesher_errno_from_crt(errno);
    CloseHandle(readonly);
    return errno = error, -1;
  }
  if (RegisterOfd(result, O_RDONLY) < 0) {
    const int error = errno;
    close(result);
    return errno = error, -1;
  }
  return result;
}

bool binder_endpoint::EnrollChild(HANDLE process) {
  if (ProtectedBinderEndpoint()) return usb_storage::ProtectedEnrollFork(process) == ERROR_SUCCESS;
  const ULONGLONG deadline = GetTickCount64() + 5000;
  const std::wstring name = RecordPipeName();
  if (name.empty()) return false;
  HANDLE pipe = ConnectPipe(name);
  if (pipe == INVALID_HANDLE_VALUE) return false;
  struct OwnedPipe {
    HANDLE handle;
    ~OwnedPipe() { CloseHandle(handle); }
  } close_on_return{pipe};
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) return false;
  struct Request {
    uint32_t length, op, magic, version;
    uint64_t child;
  } request{20, wire::kEnrollChild, wire::kMagic, wire::kVersion,
            binder_bootstrap::EncodeHandle(process)};
  static_assert(sizeof(Request) == 24);
  uint32_t reply[2] = {};
  return binder_bootstrap::Transfer(pipe, &request, sizeof(request), true, deadline) &&
         binder_bootstrap::Transfer(pipe, reply, sizeof(reply), false, deadline) &&
         reply[0] == sizeof(reply[1]) && reply[1] == 0;
}

namespace {
struct RecordPipe {
  HANDLE handle = INVALID_HANDLE_VALUE;
  ~RecordPipe() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};

bool AudioPlaybackRequest(wire::Op op, uint32_t stream, uint32_t in_past_ms, uint64_t* result) {
  if (!binder_endpoint::Current().UsesProtectedAudio()) return false;
  const std::wstring name = RecordPipeName();
  if (name.empty()) return false;
  RecordPipe pipe{ConnectPipe(name)};
  if (pipe.handle == INVALID_HANDLE_VALUE) return false;
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return false;
  uint32_t request[] = {5 * sizeof(uint32_t), op, wire::kMagic, wire::kVersion, stream, in_past_ms};
  uint32_t reply[4]{};
  const ULONGLONG deadline = GetTickCount64() + 5000;
  if (!binder_bootstrap::Transfer(pipe.handle, request, sizeof(request), true, deadline) ||
      !binder_bootstrap::Transfer(pipe.handle, reply, sizeof(reply), false, deadline) ||
      reply[0] != 3 * sizeof(uint32_t) || reply[1] != 0) return false;
  *result = static_cast<uint64_t>(reply[2]) | static_cast<uint64_t>(reply[3]) << 32;
  return true;
}

int ReceiveRecordStatus(HANDLE pipe, std::vector<uint8_t>* reply) {
  if (!Receive(pipe, reply) || reply->size() < sizeof(int32_t)) return EIO;
  int32_t status;
  std::memcpy(&status, reply->data(), sizeof(status));
  if (status > 0 || status < -4095 || (status != 0 && reply->size() != sizeof(status))) return EPROTO;
  return -status;
}
}  // namespace

audio_state::Activity* binder_endpoint::OpenAudioPlaybackActivity() {
  uint64_t handle = 0;
  if (!AudioPlaybackRequest(wire::kAudioPlaybackPublish, 0, 0, &handle) ||
      !handle || handle > UINTPTR_MAX) return nullptr;
  auto section = binder_bootstrap::DecodeHandle(handle);
  auto* state = static_cast<audio_state::Activity*>(
      MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(audio_state::Activity)));
  CloseHandle(section);
  return state;
}

bool binder_endpoint::IsAudioPlaybackActive(int stream, int in_past_ms) {
  uint64_t active = 0;
  return AudioPlaybackRequest(wire::kAudioPlaybackQuery, stream, std::max(0, in_past_ms), &active) &&
      active == 1;
}

int binder_endpoint::NewProtectedAudioSession() {
  uint64_t session = 0;
  return AudioPlaybackRequest(wire::kAudioPlaybackSession, 0, 0, &session) && session <= INT_MAX
      ? static_cast<int>(session) : 0;
}

audio_state::DeviceState* binder_endpoint::OpenAudioDeviceControls(bool writable) {
  uint64_t handle = 0;
  if (!AudioPlaybackRequest(wire::kAudioDeviceControls, writable ? 1 : 0, 0, &handle) ||
      !handle || handle > UINTPTR_MAX) return nullptr;
  auto section = binder_bootstrap::DecodeHandle(handle);
  auto* state = static_cast<audio_state::DeviceState*>(MapViewOfFile(
      section, writable ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, sizeof(audio_state::DeviceState)));
  CloseHandle(section);
  return state;
}

HANDLE binder_endpoint::OpenAudioRender(const std::u16string& label) {
  if (!binder_endpoint::Current().IsGuest()) return INVALID_HANDLE_VALUE;
  const std::wstring name = RecordPipeName();
  if (name.empty()) return INVALID_HANDLE_VALUE;
  RecordPipe pipe{ConnectPipe(name)};
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (pipe.handle == INVALID_HANDLE_VALUE ||
      !SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return INVALID_HANDLE_VALUE;
  const auto size = static_cast<uint32_t>(std::min<size_t>(label.size(), 120));
  Message request;
  request.Put<uint32_t>(wire::kAudioRender);
  request.Put<uint32_t>(wire::kMagic);
  request.Put<uint32_t>(wire::kVersion);
  request.Put<uint32_t>(size);
  request.Write(label.data(), size * sizeof(char16_t));
  if (!Send(pipe.handle, request)) return INVALID_HANDLE_VALUE;
  const HANDLE connected = pipe.handle;
  pipe.handle = INVALID_HANDLE_VALUE;
  return connected;
}

// One request on a fresh record connection; the caller decides who may ask.
static HANDLE ConnectRecordRequest(uint32_t op, bool info_only) {
  const std::wstring name = RecordPipeName();
  if (name.empty()) return INVALID_HANDLE_VALUE;
  RecordPipe pipe{ConnectPipe(name)};
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (pipe.handle == INVALID_HANDLE_VALUE ||
      !SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return INVALID_HANDLE_VALUE;
  uint32_t request[] = {4 * sizeof(uint32_t), op, wire::kMagic, wire::kVersion,
                        static_cast<uint32_t>(info_only)};
  if (!binder_bootstrap::Transfer(pipe.handle, request, sizeof(request), true,
                                  GetTickCount64() + 5000)) return INVALID_HANDLE_VALUE;
  const HANDLE connected = pipe.handle;
  pipe.handle = INVALID_HANDLE_VALUE;
  return connected;
}

static HANDLE OpenRecordDevice(uint32_t op, bool info_only) {
  if (!binder_endpoint::Current().IsGuest()) return INVALID_HANDLE_VALUE;
  return ConnectRecordRequest(op, info_only);
}

bool binder_endpoint::OpenCapturePolicy(HANDLE* server, const char** stage, DWORD* error) {
  // Diagnostics only: the failed step and its Windows error (binderd's status
  // for "broker-refused" and "broker-commit"); nothing about the pipe's peer.
  const auto fail = [&](const char* step, DWORD code) {
    if (stage) *stage = step;
    if (error) *error = code;
    return false;
  };
  if (!server) return fail("no-output", ERROR_INVALID_PARAMETER);
  *server = nullptr;
  if (!usb_storage::ProtectedRuntimeIsSystemServer()) return fail("not-private-system-server", ERROR_ACCESS_DENIED);
  if (!ProtectedBinderEndpoint()) return fail("no-protected-endpoint", ERROR_NOT_FOUND);
  const std::wstring name = RecordPipeName(); if (name.empty()) return fail("no-record-pipe", ERROR_NOT_FOUND);
  RecordPipe pipe{ConnectPipe(name)};
  if (pipe.handle == INVALID_HANDLE_VALUE) return fail("connect-broker", GetLastError());
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return fail("broker-nowait", GetLastError());
  const ULONGLONG deadline = GetTickCount64() + 5000;
  struct Request { uint32_t length, op, magic, version; } request{12, wire::kOpenCapturePolicy, wire::kMagic, wire::kVersion};
  static_assert(sizeof(Request) == 16);
  struct Header { uint32_t length; int32_t status; } offer{};
  if (!binder_bootstrap::Transfer(pipe.handle, &request, sizeof(request), true, deadline))
    return fail("send-request", GetLastError());
  // No reply: binderd did not route the request (not the system-server role, or
  // an older broker without this operation) or closed it.
  if (!binder_bootstrap::Transfer(pipe.handle, &offer, sizeof(offer), false, deadline))
    return fail("receive-offer", GetLastError());
  if (offer.status != 0) {
    return offer.length == sizeof(offer.status) ? fail("broker-refused", static_cast<DWORD>(offer.status))
                                                : fail("malformed-offer", ERROR_INVALID_DATA);
  }
  uint64_t offered = 0;
  if (offer.length != sizeof(offer.status) + sizeof(offered) ||
      !binder_bootstrap::Transfer(pipe.handle, &offered, sizeof(offered), false, deadline))
    return fail("malformed-offer", ERROR_INVALID_DATA);
  if (!offered || offered > UINTPTR_MAX || !Current().VerifyPipe(pipe.handle))
    return fail("verify-broker", ERROR_ACCESS_DENIED);
  // Not acknowledged, the broker takes the handle back: leave it untouched.
  const HANDLE candidate = binder_bootstrap::DecodeHandle(offered);
  if (!capture_policy_channel::IsServerEnd(candidate)) return fail("not-server-end", ERROR_INVALID_HANDLE);
  uint32_t acknowledge[] = {sizeof(uint32_t), 1};
  Header commit{};
  if (!binder_bootstrap::Transfer(pipe.handle, acknowledge, sizeof(acknowledge), true, deadline) ||
      !binder_bootstrap::Transfer(pipe.handle, &commit, sizeof(commit), false, deadline))
    return fail("receive-commit", GetLastError());
  if (commit.length != sizeof(commit.status) || commit.status != 0)
    return fail("broker-commit", commit.status != 0 ? static_cast<DWORD>(commit.status) : ERROR_INVALID_DATA);
  *server = candidate;
  return true;
}

HANDLE binder_endpoint::OpenAudioCapture(bool info_only) {
  return OpenRecordDevice(wire::kAudioCapture, info_only);
}

HANDLE binder_endpoint::OpenCamera(bool info_only) {
  return OpenRecordDevice(wire::kCamera, info_only);
}

bool binder_endpoint::UsesBrokeredNfcSessions() {
  // A developer device's guests carry a Startup record (IsGuest); installed
  // private applications have the authority's sealed bootstrap instead, which
  // IsGuest() does not see. Neither may use the Smart Card service itself.
  return Current().IsGuest() || IsInstalledApplication();
}

HANDLE binder_endpoint::OpenNfc() {
  if (!UsesBrokeredNfcSessions()) return INVALID_HANDLE_VALUE;
  return ConnectRecordRequest(wire::kNfc, false);
}

bool binder_endpoint::UsesBrokeredNfcReaders() {
  return usb_storage::ProtectedRuntimeIsSystemServer() && ProtectedBinderEndpoint() != nullptr;
}

HANDLE binder_endpoint::OpenNfcReaderQuery() {
  if (!UsesBrokeredNfcReaders()) return INVALID_HANDLE_VALUE;
  // kNfc with the info flag: the reader count, not a session.
  return ConnectRecordRequest(wire::kNfc, true);
}

HANDLE binder_endpoint::OpenDropWorker() {
  if (!binder_endpoint::Current().IsGuest()) return INVALID_HANDLE_VALUE;
  const std::wstring name = RecordPipeName();
  if (name.empty()) return INVALID_HANDLE_VALUE;
  RecordPipe pipe{ConnectPipe(name)};
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (pipe.handle == INVALID_HANDLE_VALUE ||
      !SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return INVALID_HANDLE_VALUE;
  uint32_t request[] = {3 * sizeof(uint32_t), wire::kDropWorker, wire::kMagic, wire::kVersion};
  if (!binder_bootstrap::Transfer(pipe.handle, request, sizeof(request), true, GetTickCount64() + 2500)) {
    return INVALID_HANDLE_VALUE;
  }
  const HANDLE connected = pipe.handle;
  pipe.handle = INVALID_HANDLE_VALUE;
  return connected;
}

bool binder_endpoint::UsesProtectedNetwork() {
  return Current().IsGuest() ||
      (ProtectedBinderEndpoint() && !usb_storage::ProtectedRuntimeIsSystemServer());
}
bool binder_endpoint::IsInstalledApplication() {
  // Installed private guests have a distinct authenticated bootstrap, not
  // the developer device's inherited Startup record used by IsGuest().
  if (Current().IsGuest()) return !Current().IsStandalone();
  uint32_t uid = 0, gid = 0;
  return ProtectedBinderEndpoint() && !usb_storage::ProtectedRuntimeIsSystemServer() &&
      usb_storage::ProtectedRuntimeCredentials(&uid, &gid) && uid >= 10000 && uid <= 19999;
}
bool binder_endpoint::UsesProtectedIpc() { return Current().UsesProtectedAudio() || ProtectedBinderEndpoint(); }
bool binder_endpoint::UsesProtectedRecordLocks() {
  // Private-runtime applications and SystemServer use a different sealed
  // bootstrap from the developer device. Both must avoid the host registry.
  // The broker still validates the exact enrolled role and held file per call.
  return UsesProtectedIpc();
}
int binder_endpoint::CreateLocalPair(HANDLE first, HANDLE second, uint32_t kind) {
  if (!UsesProtectedIpc() || !first || !second || kind < 1 || kind > 3) return EACCES;
  const std::wstring name = RecordPipeName(); if (name.empty()) return EACCES;
  RecordPipe pipe{ConnectPipe(name)}; DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (pipe.handle == INVALID_HANDLE_VALUE || !SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return EACCES;
  Message request; request.Put<uint32_t>(wire::kCreateLocalPair); request.Put<uint32_t>(wire::kMagic); request.Put<uint32_t>(wire::kVersion);
  request.Put<uint32_t>(kind); request.Put<uint64_t>(reinterpret_cast<uintptr_t>(first)); request.Put<uint64_t>(reinterpret_cast<uintptr_t>(second));
  const uint32_t size = static_cast<uint32_t>(request.bytes.size() - 4); std::memcpy(request.bytes.data(), &size, 4);
  const auto deadline = GetTickCount64() + 5000;
  uint32_t reply[2]{};
  if (!binder_bootstrap::Transfer(pipe.handle, request.bytes.data(),
                                  static_cast<DWORD>(request.bytes.size()),
                                  true, deadline) ||
      !binder_bootstrap::Transfer(pipe.handle, reply, sizeof(reply), false,
                                  deadline) ||
      reply[0] != 4 || !Current().VerifyPipe(pipe.handle))
    return EACCES;
  uint32_t acknowledgment[]{sizeof(uint32_t), 1};
  if (!binder_bootstrap::Transfer(pipe.handle, acknowledgment,
                                  sizeof(acknowledgment), true, deadline)) return EACCES;
  if (reply[1] == WSAENOBUFS) return ENOBUFS;
  return reply[1] ? EACCES : 0;
}

HANDLE binder_endpoint::OpenLoopbackRelay(const loopback_relay::Request& operation) {
  if (!(operation.reserved == loopback_relay::kLocalRequest ? UsesProtectedIpc() : UsesProtectedNetwork())) return INVALID_HANDLE_VALUE;
  const std::wstring name = RecordPipeName();
  if (name.empty()) return INVALID_HANDLE_VALUE;
  RecordPipe pipe{ConnectPipe(name)};
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (pipe.handle == INVALID_HANDLE_VALUE ||
      !SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return INVALID_HANDLE_VALUE;
  Message request;
  request.Put<uint32_t>(wire::kLoopbackConnect);
  request.Put<uint32_t>(wire::kMagic);
  request.Put<uint32_t>(wire::kVersion);
  request.Put(operation);
  const uint32_t bytes = static_cast<uint32_t>(request.bytes.size() - sizeof(uint32_t));
  memcpy(request.bytes.data(), &bytes, sizeof(bytes));
  if (!binder_bootstrap::Transfer(pipe.handle, request.bytes.data(), static_cast<DWORD>(request.bytes.size()), true,
                                  GetTickCount64() + 5000)) return INVALID_HANDLE_VALUE;
  const HANDLE connected = pipe.handle;
  pipe.handle = INVALID_HANDLE_VALUE;
  return connected;
}

DWORD binder_endpoint::DesktopFilesystem(uint32_t operation, const std::vector<std::wstring>& arguments,
    uint32_t flags, HANDLE* file, std::vector<std::wstring>* strings, const std::function<bool()>& active) {
  if (!file || *file || !strings || arguments.size() > 16) return ERROR_INVALID_PARAMETER;
  const auto name = RecordPipeName(); if (name.empty()) return ERROR_ACCESS_DENIED;
  RecordPipe pipe{ConnectPipe(name)};
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (pipe.handle == INVALID_HANDLE_VALUE || !SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return ERROR_BROKEN_PIPE;
  const auto transfer = [&](void* data, DWORD bytes, bool writing) {
    auto* at = static_cast<uint8_t*>(data);
    while (bytes) {
      if (active && !active()) return false;
      DWORD done = 0;
      if (writing ? WriteFile(pipe.handle, at, bytes, &done, nullptr) : ReadFile(pipe.handle, at, bytes, &done, nullptr)) {
        if (!done) { Sleep(10); continue; }
        at += done; bytes -= done;
      } else {
        const DWORD error = GetLastError();
        if (error != ERROR_NO_DATA && error != ERROR_PIPE_BUSY) return false;
        Sleep(10);
      }
    }
    return true;
  };
  Message request; request.Put<uint32_t>(wire::kDesktopFilesystem); request.Put<uint32_t>(wire::kMagic);
  request.Put<uint32_t>(wire::kVersion); request.Put(operation); request.Put(flags);
  request.Put<uint32_t>(static_cast<uint32_t>(arguments.size()));
  for (const auto& value : arguments) {
    if (value.size() > 32768 || value.find(L'\0') != value.npos) return ERROR_INVALID_PARAMETER;
    request.Put<uint32_t>(static_cast<uint32_t>(value.size()));
    request.bytes.insert(request.bytes.end(), reinterpret_cast<const uint8_t*>(value.data()),
        reinterpret_cast<const uint8_t*>(value.data()) + value.size() * sizeof(wchar_t));
  }
  if (request.bytes.size() > 65536) return ERROR_INVALID_PARAMETER;
  const uint32_t size = static_cast<uint32_t>(request.bytes.size() - 4); memcpy(request.bytes.data(), &size, 4);
  uint32_t response_size = 0;
  if (!transfer(request.bytes.data(), static_cast<DWORD>(request.bytes.size()), true) ||
      !transfer(&response_size, 4, false) || response_size < 16 || response_size > 32 * 1024 * 1024) return ERROR_CANCELLED;
  std::vector<uint8_t> response(response_size);
  if (!transfer(response.data(), response_size, false) || !Current().VerifyPipe(pipe.handle)) return ERROR_ACCESS_DENIED;
  size_t offset = 0;
  const auto take = [&](void* output, size_t bytes) {
    if (bytes > response.size() - offset) return false;
    memcpy(output, response.data() + offset, bytes); offset += bytes; return true;
  };
  uint32_t status = 0, count = 0; uint64_t offered = 0;
  if (!take(&status, 4) || !take(&count, 4) || !take(&offered, 8) || count > 65536) return ERROR_INVALID_DATA;
  if (status) return status;
  std::vector<std::wstring> values;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t units = 0; if (!take(&units, 4) || units > 32768) return ERROR_INVALID_DATA;
    std::wstring value(units, L'\0');
    if (!take(value.data(), units * sizeof(wchar_t)) || value.find(L'\0') != value.npos) return ERROR_INVALID_DATA;
    values.push_back(std::move(value));
  }
  if (offset != response.size() || (operation == 7) != (offered != 0) || offered == UINT64_MAX || offered > UINTPTR_MAX)
    return ERROR_INVALID_DATA;
  // The offer stays sender-owned throughout. Capture an independent local
  // reference before acknowledging it, so any final-receipt failure can close
  // our copy without racing the sender's cleanup or leaking a committed offer.
  struct Capture { HANDLE value = nullptr; ~Capture() { if (value) CloseHandle(value); } } captured;
  if (offered && !DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(offered)),
      GetCurrentProcess(), &captured.value, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  uint32_t ack[]{4, 1}, final[2]{};
  if (!transfer(ack, sizeof(ack), true)) return ERROR_BROKEN_PIPE;
  // Once the offer is acknowledged, finish the bounded ownership handoff even
  // if the dialog's Java lifetime ends. Cancellation then closes our new file.
  if (!binder_bootstrap::Transfer(pipe.handle, final, sizeof(final), false, GetTickCount64() + 5000) ||
      final[0] != 4 || final[1]) return ERROR_BROKEN_PIPE;
  if (!Current().VerifyPipe(pipe.handle) || (active && !active())) return ERROR_CANCELLED;
  *file = captured.value; captured.value = nullptr;
  *strings = std::move(values); return ERROR_SUCCESS;
}

bool binder_endpoint::ResolveName(const name_resolution::Request& operation, name_resolution::Reply* result) {
  if (!result || !UsesProtectedNetwork()) return false;
  const std::wstring name = RecordPipeName(); if (name.empty()) return false;
  RecordPipe pipe{ConnectPipe(name)};
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (pipe.handle == INVALID_HANDLE_VALUE || !SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return false;
  Message request;
  request.Put<uint32_t>(wire::kResolveName); request.Put<uint32_t>(wire::kMagic); request.Put<uint32_t>(wire::kVersion);
  request.Put(operation);
  const uint32_t size = static_cast<uint32_t>(request.bytes.size() - 4); std::memcpy(request.bytes.data(), &size, 4);
  const auto deadline = GetTickCount64() + 6000; uint32_t reply_size = 0;
  const bool received = binder_bootstrap::Transfer(pipe.handle, request.bytes.data(), static_cast<DWORD>(request.bytes.size()), true, deadline) &&
      binder_bootstrap::Transfer(pipe.handle, &reply_size, sizeof(reply_size), false, deadline) && reply_size == sizeof(*result) &&
      binder_bootstrap::Transfer(pipe.handle, result, sizeof(*result), false, deadline) && Current().VerifyPipe(pipe.handle) &&
      result->count <= name_resolution::kResults && result->alias_count <= name_resolution::kAliases &&
      name_resolution::Text(result->host) && name_resolution::Text(result->service);
  uint32_t receipt = 0x44534e31;
  return received && binder_bootstrap::Transfer(pipe.handle, &receipt, sizeof(receipt), true, deadline);
}

bool binder_endpoint::ResolveRawDns(const raw_dns::Request& operation, const uint8_t* packet,
    raw_dns::Reply* result, std::vector<uint8_t>* answer, const std::function<bool()>& active) {
  if (!result || !answer || !active || !active() || !UsesProtectedNetwork() ||
      !raw_dns::Valid(operation, packet, operation.length)) return false;
  const auto deadline = GetTickCount64() + operation.budget_ms;
  const std::wstring name = RecordPipeName(); if (name.empty()) return false;
  RecordPipe pipe{ConnectPipe(name)};
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (pipe.handle == INVALID_HANDLE_VALUE || !SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return false;
  const auto transfer = [&](void* bytes, size_t size, bool writing) {
    auto* cursor = static_cast<uint8_t*>(bytes);
    while (size) {
      if (!active() || GetTickCount64() >= deadline) return false;
      DWORD moved = 0;
      const DWORD count = static_cast<DWORD>((std::min<size_t>)(32768, size));
      const BOOL ok = writing ? WriteFile(pipe.handle, cursor, count, &moved, nullptr)
                              : ReadFile(pipe.handle, cursor, count, &moved, nullptr);
      if (ok && moved) { cursor += moved; size -= moved; }
      else if (!ok && GetLastError() != ERROR_NO_DATA) return false;
      else Sleep(1);
    }
    return true;
  };
  Message request;
  request.Put<uint32_t>(wire::kRawDns); request.Put<uint32_t>(wire::kMagic); request.Put<uint32_t>(wire::kVersion);
  auto bounded = operation;
  const auto now = GetTickCount64(); if (now >= deadline || !active()) return false;
  bounded.budget_ms = static_cast<uint32_t>(deadline - now);
  request.Put(bounded);
  const uint32_t size = static_cast<uint32_t>(request.bytes.size() - 4);
  std::memcpy(request.bytes.data(), &size, 4);
  uint32_t reply_size = 0;
  int32_t ready = 0;
  if (!transfer(request.bytes.data(), request.bytes.size(), true) ||
      !transfer(&ready, sizeof(ready), false) || !Current().VerifyPipe(pipe.handle)) return false;
  if (ready) {
    *result = {ready, 0}; answer->clear();
    uint32_t receipt = 0x52444e31;
    return transfer(&receipt, sizeof(receipt), true);
  }
  if (!transfer(const_cast<uint8_t*>(packet), operation.length, true) ||
      !transfer(&reply_size, sizeof(reply_size), false) || reply_size < sizeof(*result) ||
      reply_size > sizeof(*result) + raw_dns::kMaxPacket || !transfer(result, sizeof(*result), false) ||
      result->length != reply_size - sizeof(*result) || (result->error && result->length) ||
      (!result->error && result->length < 12)) return false;
  answer->resize(result->length);
  if (!transfer(answer->data(), answer->size(), false) || !active() || !Current().VerifyPipe(pipe.handle)) return false;
  uint32_t receipt = 0x52444e31;
  return transfer(&receipt, sizeof(receipt), true);
}

bool binder_endpoint::LoopbackUsesNativeNamespace() {
  if (!UsesProtectedNetwork()) return true;
  const std::wstring name = RecordPipeName();
  if (name.empty()) return true;
  RecordPipe pipe{ConnectPipe(name)};
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (pipe.handle == INVALID_HANDLE_VALUE ||
      !SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return true;
  uint32_t request[]{3 * sizeof(uint32_t), wire::kLoopbackNamespace, wire::kMagic, wire::kVersion};
  uint32_t response[2]{};
  const ULONGLONG deadline = GetTickCount64() + 5000;
  if (!binder_bootstrap::Transfer(pipe.handle, request, sizeof(request), true, deadline) ||
      !binder_bootstrap::Transfer(pipe.handle, response, sizeof(response), false, deadline) ||
      response[0] != sizeof(uint32_t) || response[1] > 1 || !Current().VerifyPipe(pipe.handle)) return true;
  uint32_t receipt[]{sizeof(uint32_t), 1};
  if (!binder_bootstrap::Transfer(pipe.handle, receipt, sizeof(receipt), true, deadline)) return true;
  return response[1] == 1;
}

int binder_endpoint::QueryDataAncestor(const std::wstring& path, rooted_storage_wire::DataAncestor* result) {
  if (!result || path.size() <= 3 || path.size() > 4096) return EINVAL;
  if (!IsInstalledApplication()) return EACCES;
  const std::wstring name = RecordPipeName();
  if (name.empty()) return EACCES;
  RecordPipe pipe{ConnectPipe(name)};
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (pipe.handle == INVALID_HANDLE_VALUE || !SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr))
    return EACCES;
  Message request;
  request.Put<uint32_t>(wire::kDataAncestor);
  request.Put<uint32_t>(wire::kMagic);
  request.Put<uint32_t>(wire::kVersion);
  request.Put<uint32_t>(static_cast<uint32_t>(path.size()));
  request.Write(path.data(), path.size() * sizeof(wchar_t));
  const uint32_t length = static_cast<uint32_t>(request.bytes.size() - sizeof(uint32_t));
  std::memcpy(request.bytes.data(), &length, sizeof(length));
  struct { uint32_t length; int32_t status; } header{};
  const ULONGLONG deadline = GetTickCount64() + 5000;
  if (!binder_bootstrap::Transfer(pipe.handle, request.bytes.data(), request.bytes.size(), true, deadline) ||
      !binder_bootstrap::Transfer(pipe.handle, &header, sizeof(header), false, deadline)) return EIO;
  if (header.status != 0)
    return header.length == sizeof(header.status) && header.status < 0 && header.status >= -4095
        ? -header.status : EPROTO;
  rooted_storage_wire::DataAncestor info{};
  if (header.length != sizeof(header.status) + sizeof(info)) return EPROTO;
  if (!binder_bootstrap::Transfer(pipe.handle, &info, sizeof(info), false, deadline)) return EIO;
  if (!Current().VerifyPipe(pipe.handle)) return EACCES;
  *result = info;
  return 0;
}

int binder_endpoint::QueryAndroidDataCapacity(rooted_storage_wire::Filesystem* capacity) {
  if (capacity == nullptr) return EFAULT;
  auto& binding = binder_endpoint::Current();
  if (!IsInstalledApplication() && !ProtectedBinderEndpoint()) return EACCES;
  const std::wstring name = RecordPipeName();
  if (name.empty()) return EACCES;
  RecordPipe pipe{ConnectPipe(name)};
  if (pipe.handle == INVALID_HANDLE_VALUE) return ErrnoFromWin32(GetLastError());
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return EIO;
  uint32_t request[] = {3 * sizeof(uint32_t), wire::kAndroidDataCapacity, wire::kMagic, wire::kVersion};
  struct {
    uint32_t length;
    int32_t status;
  } header{};
  const ULONGLONG deadline = GetTickCount64() + 5000;
  if (!binder_bootstrap::Transfer(pipe.handle, request, sizeof(request), true, deadline) ||
      !binder_bootstrap::Transfer(pipe.handle, &header, sizeof(header), false, deadline)) return EIO;
  if (header.status != 0) {
    return header.length == sizeof(header.status) && header.status < 0 && header.status >= -4095
        ? -header.status : EPROTO;
  }
  rooted_storage_wire::Filesystem result{};
  if (header.length != sizeof(header.status) + sizeof(result)) return EPROTO;
  if (!binder_bootstrap::Transfer(pipe.handle, &result, sizeof(result), false, deadline)) return EIO;
  if (!binding.VerifyPipe(pipe.handle)) return EACCES;
  *capacity = result;
  return 0;
}

int binder_endpoint::ReopenDirectory(HANDLE source, HANDLE* result) {
  if (!result || !source || source == INVALID_HANDLE_VALUE) return EBADF;
  *result = INVALID_HANDLE_VALUE;
  if (!Current().IsGuest() && !IsInstalledApplication()) return EACCES;
  const std::wstring name = RecordPipeName();
  if (name.empty()) return EACCES;
  RecordPipe pipe{ConnectPipe(name)};
  if (pipe.handle == INVALID_HANDLE_VALUE) return EACCES;
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return EIO;
  const ULONGLONG deadline = GetTickCount64() + 5000;
  struct Request {
    uint32_t length, op, magic, version;
    uint64_t source;
  } request{20, wire::kReopenDirectory, wire::kMagic, wire::kVersion,
            binder_bootstrap::EncodeHandle(source)};
  static_assert(sizeof(Request) == 24);
  struct Header { uint32_t length; int32_t status; } offer{};
  if (!binder_bootstrap::Transfer(pipe.handle, &request, sizeof(request), true, deadline) ||
      !binder_bootstrap::Transfer(pipe.handle, &offer, sizeof(offer), false, deadline)) return EIO;
  if (offer.status > 0 || offer.status < -4095) return EPROTO;
  if (offer.status) return offer.length == sizeof(offer.status) ? -offer.status : EPROTO;
  uint64_t offered = 0;
  if (offer.length != sizeof(offer.status) + sizeof(offered) ||
      !binder_bootstrap::Transfer(pipe.handle, &offered, sizeof(offered), false, deadline)) return EPROTO;
  if (!offered || offered == UINT64_MAX || offered > UINTPTR_MAX || !Current().VerifyPipe(pipe.handle))
    return EPROTO;
  uint32_t acknowledge[] = {sizeof(uint32_t), 1};
  Header commit{};
  if (!binder_bootstrap::Transfer(pipe.handle, acknowledge, sizeof(acknowledge), true, deadline) ||
      !binder_bootstrap::Transfer(pipe.handle, &commit, sizeof(commit), false, deadline)) return EIO;
  if (commit.length != sizeof(commit.status) || commit.status != 0) return EPROTO;
  HANDLE file = binder_bootstrap::DecodeHandle(offered);
  if (!Current().VerifyPipe(pipe.handle)) {
    CloseHandle(file);
    return EACCES;
  }
  *result = file;
  return 0;
}

int binder_endpoint::InstalledMedia(const rooted_storage_wire::Request& operation,
                                    const std::wstring& path, const std::wstring& target,
                                    rooted_storage_wire::Reply* result) {
  namespace storage = rooted_storage_wire;
  if (!result || !IsInstalledApplication()) return EACCES;
  if (path.size() > 4096 || target.size() > 4096) return ENAMETOOLONG;
  const std::wstring name = PipeName();
  if (name.empty()) return EACCES;
  RecordPipe pipe{ConnectPipe(name)};
  if (pipe.handle == INVALID_HANDLE_VALUE) return ErrnoFromWin32(GetLastError());
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(pipe.handle, &mode, nullptr, nullptr)) return EIO;
  Message message;
  message.Put<uint32_t>(wire::kInstalledMedia);
  message.Put<uint32_t>(wire::kMagic);
  message.Put<uint32_t>(wire::kVersion);
  message.Put(operation);
  message.Write(path.data(), path.size() * sizeof(wchar_t));
  message.Write(target.data(), target.size() * sizeof(wchar_t));
  const uint32_t length = static_cast<uint32_t>(message.bytes.size() - sizeof(uint32_t));
  std::memcpy(message.bytes.data(), &length, sizeof(length));
  const ULONGLONG deadline = GetTickCount64() + 5000;
  struct Response { uint32_t size; int32_t status; } reply{};
  if (!binder_bootstrap::Transfer(pipe.handle, message.bytes.data(), message.bytes.size(), true, deadline) ||
      !binder_bootstrap::Transfer(pipe.handle, &reply, sizeof(reply), false, deadline)) return EIO;
  if (reply.status != 0 || !storage::OpensHandle(operation.operation)) {
    return reply.size == sizeof(reply.status) && reply.status <= 0 && reply.status >= -4095
        ? -reply.status : EPROTO;
  }
  uint32_t flags = 0;
  uint64_t offered = 0;
  if (reply.size != sizeof(reply.status) + sizeof(flags) + sizeof(offered) ||
      !binder_bootstrap::Transfer(pipe.handle, &flags, sizeof(flags), false, deadline) ||
      !binder_bootstrap::Transfer(pipe.handle, &offered, sizeof(offered), false, deadline)) return EPROTO;
  if (offered == 0 || offered == UINT64_MAX || offered > UINTPTR_MAX || (flags & ~storage::kCreated) ||
      !Current().VerifyPipe(pipe.handle)) return EPROTO;
  struct Capture {
    HANDLE handle = nullptr;
    ~Capture() { if (handle) CloseHandle(handle); }
  } captured;
  if (!DuplicateHandle(GetCurrentProcess(), binder_bootstrap::DecodeHandle(offered), GetCurrentProcess(),
      &captured.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return EIO;
  uint32_t acknowledge[] = {sizeof(uint32_t), 1};
  if (!binder_bootstrap::Transfer(pipe.handle, acknowledge, sizeof(acknowledge), true, deadline) ||
      !binder_bootstrap::Transfer(pipe.handle, &reply, sizeof(reply), false, deadline) ||
      reply.size != sizeof(reply.status) || reply.status != 0) return EIO;
  if (!Current().VerifyPipe(pipe.handle)) return EACCES;
  result->flags = flags;
  result->handle = binder_bootstrap::EncodeHandle(captured.handle);
  captured.handle = nullptr;
  return 0;
}

int binder_endpoint::FileRecordLock(HANDLE file, int command, record_locks::LinuxFlock* flock) {
  using record_locks::diagnostics::Phase;
  using record_locks::diagnostics::Report;
  if (!binder_endpoint::UsesProtectedRecordLocks() || !flock) {
    Report(Phase::kClientSelector, EACCES);
    return EACCES;
  }
  const std::wstring name = RecordPipeName();
  if (name.empty()) {
    Report(Phase::kClientLocator, EACCES);
    return EACCES;
  }
  RecordPipe pipe{ConnectPipe(name)};
  if (pipe.handle == INVALID_HANDLE_VALUE) {
    const DWORD native_error = GetLastError();
    const int error = gesher::ErrnoFromWin32(native_error);
    Report(Phase::kClientConnect, error, native_error);
    return error;
  }
  Message request;
  request.Put<uint32_t>(wire::kFileRecordLock);
  request.Put<uint32_t>(wire::kMagic);
  request.Put<uint32_t>(wire::kVersion);
  request.Put<uint64_t>(binder_bootstrap::EncodeHandle(file));
  request.Put<int32_t>(command);
  request.Put<int16_t>(flock->type);
  request.Put<int16_t>(flock->whence);
  request.Put<int64_t>(flock->start);
  request.Put<int64_t>(flock->length);
  request.Put<int32_t>(flock->pid);
  std::vector<uint8_t> reply;
  if (!Send(pipe.handle, request)) {
    Report(Phase::kClientSend, EIO);
    return EIO;
  }
  int error = ReceiveRecordStatus(pipe.handle, &reply);
  if (error) {
    // A conflict is the expected answer to a nonblocking request, and a
    // brokered F_SETLKW polls with one. Keep the bounded receipts for failures.
    if (error != EAGAIN) Report(Phase::kClientReply, error);
    return error;
  }
  if (command != 5 && command != 36) return reply.size() == sizeof(int32_t) ? 0 : EPROTO;
  Reader in{reply.data() + sizeof(int32_t), reply.data() + reply.size()};
  return in.Get(&flock->type) && in.Get(&flock->whence) && in.Get(&flock->start) &&
      in.Get(&flock->length) && in.Get(&flock->pid) && in.p == in.end ? 0 : EPROTO;
}

int binder_endpoint::FileRecordClosed(HANDLE* pin) {
  if (!binder_endpoint::UsesProtectedRecordLocks() || !pin || !*pin) return EACCES;
  const std::wstring name = RecordPipeName();
  if (name.empty()) return EACCES;
  RecordPipe pipe{ConnectPipe(name)};
  if (pipe.handle == INVALID_HANDLE_VALUE) return gesher::ErrnoFromWin32(GetLastError());
  Message request;
  request.Put<uint32_t>(wire::kFileRecordClose);
  request.Put<uint32_t>(wire::kMagic);
  request.Put<uint32_t>(wire::kVersion);
  request.Put<uint64_t>(binder_bootstrap::EncodeHandle(*pin));
  std::vector<uint8_t> reply;
  if (!Send(pipe.handle, request)) return EIO;
  int error = ReceiveRecordStatus(pipe.handle, &reply);
  if (error) return error;
  if (reply.size() != sizeof(int32_t)) return EPROTO;
  if (!CloseHandle(*pin)) return gesher::ErrnoFromWin32(GetLastError());
  *pin = nullptr;
  Message acknowledge;
  acknowledge.Put<uint32_t>(1);
  if (!Send(pipe.handle, acknowledge)) return EIO;
  error = ReceiveRecordStatus(pipe.handle, &reply);
  return !error && reply.size() != sizeof(int32_t) ? EPROTO : error;
}

bool BinderDeviceExists() {
  if (const auto* endpoint = ProtectedBinderEndpoint()) {
    HANDLE pipe = OpenProtectedBinder(*endpoint);
    if (pipe == INVALID_HANDLE_VALUE) return false;
    CloseHandle(pipe);
    return true;
  }
  std::wstring name = PipeName();
  if (name.empty()) return false;
  // WaitNamedPipe fails at once with ERROR_FILE_NOT_FOUND when no server
  // has the pipe; any other answer means one does.
  if (WaitNamedPipeW(name.c_str(), 1)) return true;
  return GetLastError() != ERROR_FILE_NOT_FOUND;
}

int OpenBinder(int flags) {
  const bool is_protected = ProtectedBinderEndpoint() != nullptr;
  std::wstring name = is_protected ? std::wstring() : PipeName();
  if (!is_protected && name.empty()) return errno = ENOENT, -1;
  HANDLE pipe = ConnectPipe(name);
  if (pipe == INVALID_HANDLE_VALUE) return errno = ENOENT, -1;
  auto file = std::make_shared<BinderFile>();
  file->pipe_name = name;
  file->proc_pipe = pipe;
  file->non_block = (flags & O_NONBLOCK) != 0;
  Message hello;
  hello.Put<uint32_t>(binder_endpoint::Current().IsOperator() ? wire::kHelloOperator : wire::kHelloProc);
  hello.Put<uint32_t>(wire::kMagic);
  hello.Put<uint32_t>(wire::kVersion);
  hello.Put<uint32_t>(GetCurrentProcessId());
  hello.Put<uint32_t>(BinderUid());
  std::vector<uint8_t> reply;
  if (!Send(pipe, hello) || !Receive(pipe, &reply)) return errno = EIO, -1;
  Reader r{reply.data(), reply.data() + reply.size()};
  int32_t status;
  if (!r.Get(&status) || status != 0 || !r.Get(&file->proc_id) || !r.Get(&file->key)) {
    return errno = EIO, -1;
  }
  int fd = ReserveFd();
  if (fd < 0) return -1;
  std::lock_guard<std::mutex> lock(files_mutex);
  files[fd] = std::move(file);
  return fd;
}

bool IsBinderFd(int fd) { return Lookup(fd) != nullptr; }

bool BinderFdOwnedHere(int fd) {
  std::shared_ptr<BinderFile> file = Lookup(fd);
  return file != nullptr && file->owner == GetCurrentProcessId();
}

void SetBinderMapping(int fd, void* addr, size_t size) {
  std::shared_ptr<BinderFile> file = Lookup(fd);
  if (file == nullptr || file->owner != GetCurrentProcessId()) return;
  std::lock_guard<std::mutex> lock(file->mutex);
  if (file->map != nullptr) return;  // the first mapping is the receive buffer
  file->map = static_cast<uint8_t*>(addr);
  file->map_size = size;
  file->free_blocks.clear();
  file->free_blocks[0] = size;
}

bool BinderIoctl(int fd, unsigned long request, void* arg, int* result) {
  std::shared_ptr<BinderFile> file = Lookup(fd);
  if (file == nullptr) return false;
  if (file->owner != GetCurrentProcessId()) {
    errno = EINVAL;
    *result = -1;
    return true;
  }
  uint32_t req = static_cast<uint32_t>(request);
  switch (req) {
    case BINDER_WRITE_READ:
      *result = WriteRead(file, static_cast<binder_write_read*>(arg));
      break;
    case BINDER_VERSION:
      static_cast<binder_version*>(arg)->protocol_version = BINDER_CURRENT_PROTOCOL_VERSION;
      *result = 0;
      break;
    case BINDER_SET_MAX_THREADS:
      *result = Forward(file, req, arg, sizeof(uint32_t), 0);
      break;
    case BINDER_SET_CONTEXT_MGR:
      *result = Forward(file, req, arg, 0, 0);
      break;
    case BINDER_SET_CONTEXT_MGR_EXT:
      *result = Forward(file, req, arg, sizeof(flat_binder_object), 0);
      break;
    case BINDER_GET_NODE_INFO_FOR_REF:
      *result = Forward(file, req, arg, sizeof(binder_node_info_for_ref),
                        sizeof(binder_node_info_for_ref));
      break;
    case BINDER_THREAD_EXIT:
      *result = Forward(file, req, arg, 0, 0);
      CloseThreadPipe(file.get());
      break;
    case BINDER_ENABLE_ONEWAY_SPAM_DETECTION:
    case BINDER_SET_IDLE_TIMEOUT:
    case BINDER_SET_IDLE_PRIORITY:
      *result = 0;
      break;
    case BINDER_GET_EXTENDED_ERROR: {
      binder_extended_error* ee = static_cast<binder_extended_error*>(arg);
      ee->id = 0;
      ee->command = BR_OK;
      ee->param = 0;
      *result = 0;
      break;
    }
    default:
      errno = EINVAL;
      *result = -1;
      break;
  }
  return true;
}

bool ForgetBinder(int fd) {
  std::shared_ptr<BinderFile> file;
  {
    std::lock_guard<std::mutex> lock(files_mutex);
    if (files.empty()) return false;
    auto it = files.find(fd);
    if (it == files.end()) return false;
    file = std::move(it->second);
    files.erase(it);
  }
  return true;  // the last reference closes the process's connection
}

void DupBinder(int fd, int fd2) {
  std::shared_ptr<BinderFile> file = Lookup(fd);
  if (file == nullptr) return;
  std::lock_guard<std::mutex> lock(files_mutex);
  files[fd2] = std::move(file);
}

}  // namespace gesher

#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h): the binder file table in a forked child.
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::files_mutex);
#endif
