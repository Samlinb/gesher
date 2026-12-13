// binderd: the binder driver as a Windows process.
//
// Android's binder is a kernel driver: each process opens /dev/binder, maps a
// receive buffer, and talks to the driver with BINDER_WRITE_READ ioctls whose
// command streams carry transactions, replies, reference counts and death
// notifications. Windows has no such driver, so gesher-base's /dev/binder
// (compat/posix/src/binder.cc) forwards each ioctl over a named pipe to this
// broker, which keeps what the kernel keeps (processes, threads, nodes, refs,
// transactions and their buffers) and follows drivers/android/binder.c's rules
// for them: which thread gets a transaction (the caller's thread for nested
// calls, otherwise a waiting looper), when a node's owner hears BR_INCREFS,
// BR_ACQUIRE, BR_RELEASE and BR_DECREFS, how a reply finds its caller, oneway
// ordering per node, BR_SPAWN_LOOPER, and BR_DEAD_BINDER when a process dies.
// The wire format is in binder_wire.h; the design in
// docs/decisions/0015-services-binder-ipc.md.
//
//   binderd [device]      (default: $GESHER_BINDER, else "default")
//
// serves \\.\pipe\gesher-binder-<device> until it is killed. It exits with
// code 2 if another binderd already serves the device. GESHER_BINDER_TRACE=1
// traces every command on stderr.
//
// File descriptors (BINDER_TYPE_FD) travel as Windows handles: the sender's
// /dev/binder puts the fd's handle in the object, binderd duplicates it into
// the receiving process as broker-owned staging. The receiver duplicates a
// distinct owned copy for its fd; finish/abort closes the staging handle.
//
// Not done: fd arrays (BINDER_TYPE_FDA), security contexts
// (BR_TRANSACTION_SEC_CTX), freezing, priority inheritance, polling; such
// transactions fail with BR_FAILED_REPLY.
#include <windows.h>
#include <bcrypt.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <linux/android/binder.h>

#include "../posix/src/binder_wire.h"
#include "../framework/app_container.h"
#include "../posix/src/binder_file_descriptions.h"
#include "../posix/src/binder_sg.h"
#include "../posix/src/socket_shared.h"
#include "socket_lifetime_graph.h"

namespace {

namespace wire = gesher::binder_wire;
namespace socket_shared = gesher::socket_shared;

bool g_trace = false;

void Log(const char* format, ...) {
  va_list args;
  va_start(args, format);
  fprintf(stderr, "binderd: ");
  vfprintf(stderr, format, args);
  fputc('\n', stderr);
  va_end(args);
}

#define TRACE(...)                  \
  do {                              \
    if (g_trace) Log(__VA_ARGS__);  \
  } while (0)

// --- the driver's objects ----------------------------------------------------

enum LooperState : uint32_t {
  kLooperRegistered = 0x01,
  kLooperEntered = 0x02,
  kLooperExited = 0x04,
  kLooperInvalid = 0x08,
  kLooperWaiting = 0x10,
};

enum class WorkType {
  kTransaction,
  kTransactionComplete,
  kReturnError,
  kNode,
  kDeadBinder,
  kDeadBinderAndClear,
  kClearDeathNotification,
};

struct Work;
using WorkList = std::list<Work*>;

struct Work {
  WorkType type;
  WorkList* list = nullptr;  // the list it is queued on, if any
  explicit Work(WorkType t) : type(t) {}
  virtual ~Work() = default;
};

struct ErrorWork : Work {
  uint32_t cmd = BR_OK;
  ErrorWork() : Work(WorkType::kReturnError) {}
};

struct Proc;
struct Thread;
struct Node;
struct Ref;
struct Transaction;
struct Buffer;

struct Death : Work {
  uint64_t cookie = 0;
  Death() : Work(WorkType::kDeadBinder) {}
};

struct Node : Work {
  int debug_id = 0;
  Proc* proc = nullptr;  // null once the owner died
  uint64_t ptr = 0;
  uint64_t cookie = 0;
  uint32_t flags = 0;
  int internal_strong_refs = 0;
  int local_strong_refs = 0;
  int local_weak_refs = 0;
  int tmp_refs = 0;
  bool has_strong_ref = false;
  bool pending_strong_ref = false;
  bool has_weak_ref = false;
  bool pending_weak_ref = false;
  std::set<Ref*> refs;
  bool has_async_transaction = false;
  WorkList async_todo;
  Node() : Work(WorkType::kNode) {}
};

struct Ref {
  Proc* proc = nullptr;
  Node* node = nullptr;
  uint32_t desc = 0;
  int strong = 0;
  int weak = 0;
  Death* death = nullptr;
};

struct Buffer {
  uint64_t id = 0;
  Proc* proc = nullptr;  // the receiver
  Transaction* transaction = nullptr;
  Node* target_node = nullptr;
  bool async_transaction = false;
  bool allow_user_free = false;  // delivered to the receiver
  std::vector<uint8_t> data;
  std::vector<uint64_t> offsets;
  std::vector<uint8_t> extra;
  std::vector<wire::FileDescription> descriptions;
};

struct Transaction : Work {
  int debug_id = 0;
  std::shared_ptr<Thread> from;
  int from_pid = 0;
  Transaction* from_parent = nullptr;
  std::shared_ptr<Thread> to_thread;
  Transaction* to_parent = nullptr;
  bool need_reply = false;
  uint32_t code = 0;
  uint32_t flags = 0;
  uint32_t sender_euid = 0;
  Buffer* buffer = nullptr;
  Transaction() : Work(WorkType::kTransaction) {}
};

struct Thread : std::enable_shared_from_this<Thread> {
  std::shared_ptr<Proc> proc;
  int tid = 0;
  uint32_t looper = 0;
  bool looper_need_return = true;
  bool is_dead = false;
  bool waiting = false;  // on proc->waiting_threads
  bool process_todo = false;
  Transaction* transaction_stack = nullptr;
  uint64_t pending_buffer = 0;
  bool pending_buffer_claimed = false;  // validation state, never FD ownership
  WorkList todo;
  ErrorWork return_error;
  ErrorWork reply_error;
  std::condition_variable cv;
};

struct Proc {
  uint32_t id = 0;
  uint64_t key = 0;
  int pid = 0;
  uint32_t uid = 0;
  bool is_dead = false;
  std::map<uint64_t, Node*> nodes;
  std::map<uint32_t, Ref*> refs_by_desc;
  std::map<Node*, Ref*> refs_by_node;
  std::list<Thread*> threads;
  WorkList todo;
  std::list<Thread*> waiting_threads;
  WorkList delivered_death;
  std::map<uint64_t, Buffer*> buffers;
  uint32_t max_threads = 0;
  uint32_t requested_threads = 0;
  uint32_t requested_threads_started = 0;
};

// Every object is guarded by one lock, as the driver's are by its locks; the
// broker's threads only block on their thread's condition variable, which
// releases it. Connection scopes own threads and processes; transactions pin
// their caller/receiver threads, and each thread pins its process. Registry
// lists remain non-owning and are detached under this lock before destruction.
std::mutex g_lock;
std::map<uint32_t, std::shared_ptr<Proc>> g_procs;
Node* g_context_mgr_node = nullptr;
uint32_t g_next_proc_id = 1;
// GESHER_SANDBOX=appcontainer (ADR 0090): set once in main, before the first client.
bool g_sandbox = false;
uint64_t g_next_buffer_id = 1;
int g_next_debug_id = 1;

// --- work lists --------------------------------------------------------------

void Enqueue(WorkList* list, Work* w) {
  w->list = list;
  list->push_back(w);
}

void Dequeue(Work* w) {
  if (w->list == nullptr) return;
  auto it = std::find(w->list->begin(), w->list->end(), w);
  if (it != w->list->end()) w->list->erase(it);
  w->list = nullptr;
}

Work* DequeueHead(WorkList* list) {
  if (list->empty()) return nullptr;
  Work* w = list->front();
  list->pop_front();
  w->list = nullptr;
  return w;
}

void EnqueueThreadWork(Thread* thread, Work* w) {
  Enqueue(&thread->todo, w);
  thread->process_todo = true;
}

// Work the thread must not return to user space for on its own (the
// TRANSACTION_COMPLETE of a call, which waits for its reply).
void EnqueueDeferredThreadWork(Thread* thread, Work* w) { Enqueue(&thread->todo, w); }

void WakeThread(Thread* thread) { thread->cv.notify_all(); }

Thread* SelectThread(Proc* proc) {
  if (proc->waiting_threads.empty()) return nullptr;
  Thread* thread = proc->waiting_threads.front();
  proc->waiting_threads.pop_front();
  thread->waiting = false;
  return thread;
}

void WakeProc(Proc* proc) {
  if (Thread* thread = SelectThread(proc)) WakeThread(thread);
}

bool AvailableForProcWork(Thread* thread) {
  return thread->transaction_stack == nullptr && thread->todo.empty() &&
         (thread->looper & (kLooperEntered | kLooperRegistered)) != 0;
}

bool HasWork(Thread* thread, bool do_proc_work) {
  return thread->process_todo || thread->looper_need_return ||
         (do_proc_work && !thread->proc->todo.empty());
}

// --- nodes and refs (binder_inc_node, binder_dec_node, binder_inc_ref ...) ----

Node* NewNode(Proc* proc, uint64_t ptr, uint64_t cookie, uint32_t flags) {
  Node* node = new Node;
  node->debug_id = g_next_debug_id++;
  node->proc = proc;
  node->ptr = ptr;
  node->cookie = cookie;
  node->flags = flags;
  proc->nodes[ptr] = node;
  TRACE("proc %u: new node %d ptr %llx", proc->id, node->debug_id, (unsigned long long)ptr);
  return node;
}

Node* GetNode(Proc* proc, uint64_t ptr) {
  auto it = proc->nodes.find(ptr);
  return it == proc->nodes.end() ? nullptr : it->second;
}

void FreeNode(Node* node) {
  TRACE("free node %d", node->debug_id);
  Dequeue(node);
  if (node->proc != nullptr) node->proc->nodes.erase(node->ptr);
  if (g_context_mgr_node == node) g_context_mgr_node = nullptr;
  delete node;
}

// target_list: where the owner hears of a new strong or weak reference, if it
// must be told now (the sending thread's own list when it passes its own
// object). Returns false on a reference count error.
bool IncNode(Node* node, bool strong, bool internal, Thread* target_thread) {
  if (strong) {
    if (internal) {
      if (target_thread == nullptr && node->internal_strong_refs == 0 &&
          !(node == g_context_mgr_node && node->has_strong_ref)) {
        Log("invalid inc strong node %d", node->debug_id);
        return false;
      }
      node->internal_strong_refs++;
    } else {
      node->local_strong_refs++;
    }
    if (!node->has_strong_ref && target_thread != nullptr) {
      Dequeue(node);
      EnqueueDeferredThreadWork(target_thread, node);
    }
  } else {
    if (!internal) node->local_weak_refs++;
    if (!node->has_weak_ref && node->list == nullptr) {
      if (target_thread == nullptr) {
        Log("invalid inc weak node %d", node->debug_id);
        return false;
      }
      EnqueueDeferredThreadWork(target_thread, node);
    }
  }
  return true;
}

// Returns true if the node was freed.
bool DecNode(Node* node, bool strong, bool internal) {
  Proc* proc = node->proc;
  if (strong) {
    if (internal) {
      node->internal_strong_refs--;
    } else {
      node->local_strong_refs--;
    }
    if (node->local_strong_refs > 0 || node->internal_strong_refs > 0) return false;
  } else {
    if (!internal) node->local_weak_refs--;
    if (node->local_weak_refs > 0 || node->tmp_refs > 0 || !node->refs.empty()) return false;
  }
  if (proc != nullptr && (node->has_strong_ref || node->has_weak_ref)) {
    if (node->list == nullptr) {
      Enqueue(&proc->todo, node);
      WakeProc(proc);
    }
  } else if (node->refs.empty() && node->local_strong_refs == 0 && node->local_weak_refs == 0 &&
             node->tmp_refs == 0) {
    FreeNode(node);
    return true;
  }
  return false;
}

// binder_dec_node_tmpref: DecNode(weak, internal) releases no count, only
// frees the node or tells its owner if nothing holds it any more.
void NodeTmpRefDec(Node* node) {
  node->tmp_refs--;
  DecNode(node, false, true);
}

Ref* GetRef(Proc* proc, uint32_t desc, bool need_strong_ref) {
  auto it = proc->refs_by_desc.find(desc);
  if (it == proc->refs_by_desc.end()) return nullptr;
  if (need_strong_ref && it->second->strong == 0) {
    Log("proc %u: tried to use weak ref %u as strong ref", proc->id, desc);
    return nullptr;
  }
  return it->second;
}

Ref* GetRefForNode(Proc* proc, Node* node) {
  auto it = proc->refs_by_node.find(node);
  if (it != proc->refs_by_node.end()) return it->second;
  Ref* ref = new Ref;
  ref->proc = proc;
  ref->node = node;
  uint32_t desc = node == g_context_mgr_node ? 0 : 1;
  for (auto& [d, r] : proc->refs_by_desc) {
    if (d > desc) break;
    desc = d + 1;
  }
  ref->desc = desc;
  proc->refs_by_desc[desc] = ref;
  proc->refs_by_node[node] = ref;
  node->refs.insert(ref);
  TRACE("proc %u: new ref %u for node %d", proc->id, desc, node->debug_id);
  return ref;
}

bool IncRef(Ref* ref, bool strong, Thread* target_thread) {
  if (strong) {
    if (ref->strong == 0 && !IncNode(ref->node, true, true, target_thread)) return false;
    ref->strong++;
  } else {
    if (ref->weak == 0 && !IncNode(ref->node, false, true, target_thread)) return false;
    ref->weak++;
  }
  return true;
}

void CleanupRef(Ref* ref) {
  Proc* proc = ref->proc;
  proc->refs_by_desc.erase(ref->desc);
  proc->refs_by_node.erase(ref->node);
  Node* node = ref->node;
  if (ref->strong > 0) DecNode(node, true, true);
  node->refs.erase(ref);
  DecNode(node, false, true);
  if (ref->death != nullptr) {
    Dequeue(ref->death);
    delete ref->death;
    ref->death = nullptr;
  }
  delete ref;
}

// Returns true if the ref was freed.
bool DecRef(Ref* ref, bool strong) {
  if (strong) {
    if (ref->strong == 0) {
      Log("proc %u: invalid dec strong ref %u", ref->proc->id, ref->desc);
      return false;
    }
    ref->strong--;
    if (ref->strong == 0) DecNode(ref->node, true, true);
  } else {
    if (ref->weak == 0) {
      Log("proc %u: invalid dec weak ref %u", ref->proc->id, ref->desc);
      return false;
    }
    ref->weak--;
  }
  if (ref->strong == 0 && ref->weak == 0) {
    CleanupRef(ref);
    return true;
  }
  return false;
}

Ref* IncRefForNode(Proc* proc, Node* node, bool strong, Thread* target_thread) {
  Ref* ref = GetRefForNode(proc, node);
  if (!IncRef(ref, strong, target_thread)) return nullptr;
  return ref;
}

bool UpdateRefForHandle(Proc* proc, uint32_t desc, bool increment, bool strong) {
  Ref* ref = GetRef(proc, desc, strong);
  if (ref == nullptr) return false;
  if (increment) return IncRef(ref, strong, nullptr);
  DecRef(ref, strong);
  return true;
}

// --- transactions --------------------------------------------------------------

constexpr size_t kFlatObjectSize = sizeof(flat_binder_object);

// A handle of another process, for a BINDER_TYPE_FD object: duplicated from
// the sender into the receiver (0 if that fails), or closed in its process.
uint64_t DuplicateRemoteHandle(int from_pid, int to_pid, uint64_t handle) {
  if (handle == 0) return 0;
  HANDLE from = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(from_pid));
  HANDLE to = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(to_pid));
  HANDLE dup = nullptr;
  bool ok = from != nullptr && to != nullptr &&
            DuplicateHandle(from, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)), to,
                            &dup, 0, FALSE, DUPLICATE_SAME_ACCESS);
  if (!ok) Log("DuplicateHandle from pid %d to pid %d failed: %lu", from_pid, to_pid, GetLastError());
  if (from != nullptr) CloseHandle(from);
  if (to != nullptr) CloseHandle(to);
  return ok ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dup)) : 0;
}

void CloseRemoteHandle(int pid, uint64_t handle) {
  if (handle == 0) return;
  HANDLE p = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(pid));
  if (p == nullptr) return;
  DuplicateHandle(p, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)), nullptr, nullptr,
                  0, FALSE, DUPLICATE_CLOSE_SOURCE);
  CloseHandle(p);
}

void CloseObservedSocketSection(HANDLE section);

// A metadata view owns only an anonymous gate. Exactly one section handle
// belongs to each observer, irrespective of metadata snapshot references.
struct SocketObserver {
  HANDLE section = nullptr;
  std::shared_ptr<socket_shared::View> view;
  ~SocketObserver() { if (section) CloseObservedSocketSection(section); }
};
std::mutex g_socket_observers_lock;
std::map<socket_shared::Identity, std::shared_ptr<SocketObserver>> g_socket_observers;

bool CloseNativeSocket(HANDLE native);

struct SocketHandles { HANDLE native = nullptr, section = nullptr, gate = nullptr; };
std::mutex g_socket_quarantine_lock;
std::vector<SocketHandles> g_socket_quarantine;

// Clear each value only after its own successful close. A failed section
// close after native success leaves a section-only retry; the released
// native value may already name an unrelated handle and must never be reused.
// Keep the counted capability until its accompanying gate is released too.
bool TryCloseSocketHandles(SocketHandles* handles) {
  if (handles->native) {
    if (!CloseNativeSocket(handles->native)) return false;
    handles->native = nullptr;
  }
  if (handles->gate) {
    if (!CloseHandle(handles->gate)) return false;
    handles->gate = nullptr;
  }
  if (handles->section) {
    if (!CloseHandle(handles->section)) return false;
    handles->section = nullptr;
  }
  return true;
}

void CloseSocketHandles(SocketHandles handles) {
  if (!TryCloseSocketHandles(&handles)) {
    std::lock_guard<std::mutex> lock(g_socket_quarantine_lock);
    g_socket_quarantine.push_back(handles);
  }
}

void RetryQuarantinedSocketHandles() {
  std::vector<SocketHandles> retry;
  {
    std::lock_guard<std::mutex> lock(g_socket_quarantine_lock);
    retry.swap(g_socket_quarantine);
  }
  for (const auto& handles : retry) CloseSocketHandles(handles);
}

void CloseObservedSocketSection(HANDLE section) {
  CloseSocketHandles({nullptr, section, nullptr});
}

struct ImportedSocket {
  SocketHandles handles;
  std::shared_ptr<socket_shared::View> view;
  std::shared_ptr<SocketObserver> observer;
  ~ImportedSocket() { CloseSocketHandles(handles); }
  ImportedSocket() = default;
  ImportedSocket(const ImportedSocket&) = delete;
  ImportedSocket& operator=(const ImportedSocket&) = delete;
};

bool DuplicateFrom(HANDLE from, uint64_t value, HANDLE* result) {
  *result = nullptr;
  return value != 0 && value <= UINTPTR_MAX &&
         DuplicateHandle(from, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value)),
                         GetCurrentProcess(), result, 0, FALSE, DUPLICATE_SAME_ACCESS);
}

std::shared_ptr<SocketObserver> ObserveSocket(HANDLE section,
                                             const std::shared_ptr<socket_shared::View>& view) {
  std::lock_guard<std::mutex> lock(g_socket_observers_lock);
  auto known = g_socket_observers.find(view->Id());
  if (known != g_socket_observers.end()) {
    bool same_section = false, same_gate = false;
    if (socket_shared::SameObject(section, known->second->section, &same_section) != ERROR_SUCCESS ||
        socket_shared::SameObject(view->GateHandle(), known->second->view->GateHandle(), &same_gate) !=
            ERROR_SUCCESS || !same_section || !same_gate) return nullptr;
    return known->second;
  }
  auto observer = std::make_shared<SocketObserver>();
  if (!DuplicateHandle(GetCurrentProcess(), section, GetCurrentProcess(), &observer->section,
                       0, FALSE, DUPLICATE_SAME_ACCESS)) return nullptr;
  observer->view = view;
  g_socket_observers.emplace(view->Id(), observer);
  return observer;
}

bool ImportSocket(HANDLE from, uint64_t native, uint64_t section, uint64_t gate,
                  ImportedSocket* result) {
  // Capability first: a native duplicate cannot exist without its witness.
  if (!DuplicateFrom(from, section, &result->handles.section) ||
      !DuplicateFrom(from, gate, &result->handles.gate) ||
      socket_shared::View::Map(result->handles.section, result->handles.gate, &result->view) !=
          ERROR_SUCCESS) return false;
  result->observer = ObserveSocket(result->handles.section, result->view);
  if (!result->observer) return false;
  // The request's transport pin remains owned until the reply. Do not acquire
  // its gate here: sendmsg may hold that same gate through Deposit/Take.
  if (socket_shared::Read(&result->view->Data()->phase) ==
          static_cast<uint64_t>(socket_shared::Phase::kRetired)) return false;
  return DuplicateFrom(from, native, &result->handles.native);
}

bool ExportSocket(HANDLE to, const SocketHandles& source, SocketHandles* result) {
  *result = {};
  auto duplicate = [&](HANDLE handle, HANDLE* out) {
    return DuplicateHandle(GetCurrentProcess(), handle, to, out, 0, FALSE, DUPLICATE_SAME_ACCESS);
  };
  if (duplicate(source.section, &result->section) && duplicate(source.gate, &result->gate) &&
      duplicate(source.native, &result->native)) return true;
  if (result->native) DuplicateHandle(to, result->native, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
  if (result->gate) DuplicateHandle(to, result->gate, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
  if (result->section) DuplicateHandle(to, result->section, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
  *result = {};
  return false;
}

uint64_t SocketMetadata(const flat_binder_object& object) {
  return static_cast<uint64_t>(object.flags) | (object.cookie & 0xffffffff00000000ull);
}

void SetSocketMetadata(flat_binder_object* object, uint64_t value) {
  object->flags = static_cast<uint32_t>(value);
  object->cookie = (object->cookie & 0xffffffffu) | (value & 0xffffffff00000000ull);
}

wire::FileDescription* DescriptionAt(Buffer* buffer, uint64_t offset) {
  // The manifest is ordered like the validated, strictly increasing offsets.
  auto found = std::lower_bound(buffer->descriptions.begin(), buffer->descriptions.end(), offset,
      [](const wire::FileDescription& entry, uint64_t value) { return entry.object_offset < value; });
  return found != buffer->descriptions.end() && found->object_offset == offset ? &*found : nullptr;
}

void CloseStagingDescription(Buffer* buffer, uint64_t offset) {
  if (auto* description = DescriptionAt(buffer, offset)) {
    const bool shared_socket = description->kind == wire::kSocketFileDescription &&
                               description->shared_handle != 0;
    if (shared_socket) {
      flat_binder_object object;
      memcpy(&object, buffer->data.data() + offset, sizeof(object));
      CloseRemoteHandle(buffer->proc->pid, SocketMetadata(object));
      SetSocketMetadata(&object, 0);
      memcpy(buffer->data.data() + offset, &object, sizeof(object));
    }
    CloseRemoteHandle(buffer->proc->pid, description->shared_handle);
    description->shared_handle = 0;
  }
}

void CloseStagingFd(Buffer* buffer, uint64_t offset, uint64_t native) {
  ImportedSocket pin;
  auto* description = DescriptionAt(buffer, offset);
  if (native && description && description->kind == wire::kSocketFileDescription &&
      description->shared_handle) {
    flat_binder_object object;
    memcpy(&object, buffer->data.data() + offset, sizeof(object));
    HANDLE process = OpenProcess(PROCESS_DUP_HANDLE, FALSE, buffer->proc->pid);
    if (process) {
      ImportSocket(process, native, description->shared_handle, SocketMetadata(object), &pin);
      CloseHandle(process);
    }
  }
  CloseRemoteHandle(buffer->proc->pid, native);
  CloseStagingDescription(buffer, offset);
}

// binder_transaction_buffer_release: drops the references a buffer's objects
// hold, in the receiver's terms.
void ReleaseBufferObjects(Buffer* buffer) {
  Proc* proc = buffer->proc;
  for (uint64_t off : buffer->offsets) {
    if (off + kFlatObjectSize > buffer->data.size()) continue;
    flat_binder_object fp;
    memcpy(&fp, buffer->data.data() + off, sizeof(fp));
    switch (fp.hdr.type) {
      case BINDER_TYPE_BINDER:
      case BINDER_TYPE_WEAK_BINDER: {
        if (proc->is_dead) break;
        Node* node = GetNode(proc, fp.binder);
        if (node != nullptr) DecNode(node, fp.hdr.type == BINDER_TYPE_BINDER, false);
        break;
      }
      case BINDER_TYPE_HANDLE:
      case BINDER_TYPE_WEAK_HANDLE:
        if (proc->is_dead) break;
        UpdateRefForHandle(proc, fp.handle, false, fp.hdr.type == BINDER_TYPE_HANDLE);
        break;
      case BINDER_TYPE_FD:
        // Staging handles always belong to the broker. Successful delivery
        // already closes/zeros them; abort/release closes any still present.
        CloseStagingFd(buffer, off, fp.binder);
        break;
      default:
        break;
    }
  }
}

void FreeBuffer(Buffer* buffer, bool release_objects) {
  if (buffer->transaction != nullptr) buffer->transaction->buffer = nullptr;
  if (buffer->target_node != nullptr) {
    Node* node = buffer->target_node;
    buffer->target_node = nullptr;
    NodeTmpRefDec(node);
  }
  if (release_objects) ReleaseBufferObjects(buffer);
  buffer->proc->buffers.erase(buffer->id);
  delete buffer;
}

void FreeTransaction(Transaction* t) {
  if (t->buffer != nullptr) {
    t->buffer->transaction = nullptr;
    // A buffer its receiver never saw goes with the transaction.
    if (!t->buffer->allow_user_free) FreeBuffer(t->buffer, true);
  }
  delete t;
}

void PopTransaction(Thread* target_thread, Transaction* t) {
  if (target_thread->transaction_stack == t) {
    target_thread->transaction_stack = t->from_parent;
  } else {
    Log("pop of a transaction not on top of its caller's stack");
  }
  t->from = nullptr;
}

// binder_send_failed_reply: tells the caller (or its caller, if it is gone)
// that its call failed.
void SendFailedReply(Transaction* t, uint32_t error_code) {
  for (;;) {
    Thread* target_thread = t->from.get();
    if (target_thread != nullptr && !target_thread->is_dead) {
      PopTransaction(target_thread, t);
      if (target_thread->reply_error.cmd == BR_OK) {
        target_thread->reply_error.cmd = error_code;
        EnqueueThreadWork(target_thread, &target_thread->reply_error);
        WakeThread(target_thread);
      }
      FreeTransaction(t);
      return;
    }
    Transaction* next = t->from_parent;
    FreeTransaction(t);
    if (next == nullptr) return;
    t = next;
  }
}

void ReleaseWork(WorkList* list) {
  while (Work* w = DequeueHead(list)) {
    switch (w->type) {
      case WorkType::kTransaction: {
        Transaction* t = static_cast<Transaction*>(w);
        if (t->buffer != nullptr && t->buffer->target_node != nullptr &&
            (t->flags & TF_ONE_WAY) == 0) {
          SendFailedReply(t, BR_DEAD_REPLY);
        } else {
          FreeTransaction(t);
        }
        break;
      }
      case WorkType::kTransactionComplete:
        delete w;
        break;
      case WorkType::kDeadBinderAndClear:
      case WorkType::kClearDeathNotification:
        delete w;
        break;
      case WorkType::kReturnError:
      case WorkType::kNode:
      case WorkType::kDeadBinder:
        break;
    }
  }
}

// binder_proc_transaction: queues t on a thread of proc. Returns BR_OK or
// BR_DEAD_REPLY.
uint32_t ProcTransaction(Transaction* t, Proc* proc, Thread* thread) {
  Node* node = t->buffer->target_node;
  bool oneway = (t->flags & TF_ONE_WAY) != 0;
  bool pending_async = false;
  if (oneway) {
    if (node->has_async_transaction) {
      pending_async = true;
    } else {
      node->has_async_transaction = true;
    }
  }
  if (proc->is_dead || (thread != nullptr && thread->is_dead)) return BR_DEAD_REPLY;
  if (thread == nullptr && !pending_async) thread = SelectThread(proc);
  if (thread != nullptr) {
    EnqueueThreadWork(thread, t);
    WakeThread(thread);
  } else if (!pending_async) {
    Enqueue(&proc->todo, t);
  } else {
    Enqueue(&node->async_todo, t);
  }
  return BR_OK;
}

struct TransactionData {
  binder_transaction_data tr;
  std::vector<uint8_t> data;
  std::vector<uint64_t> offsets;
  uint64_t buffers_size = 0;
  int32_t copy_error = 0;
  std::vector<uint8_t> extra;
  std::vector<wire::FileDescription> descriptions;
};

// Translates the objects of a buffer from the sender's terms (proc) to the
// receiver's (target_proc). Returns BR_OK or the error to report; on error
// the buffer's offsets are cut to the objects translated, so that releasing
// the buffer drops the references they took.
uint32_t TranslateObjectsAll(Proc* proc, Thread* thread, Proc* target_proc, Buffer* buffer,
                             size_t* translated);

uint32_t TranslateObjects(Proc* proc, Thread* thread, Proc* target_proc, Buffer* buffer) {
  size_t translated = 0;
  uint32_t error = TranslateObjectsAll(proc, thread, target_proc, buffer, &translated);
  if (error != BR_OK) buffer->offsets.resize(translated);
  return error;
}

uint32_t TranslateObjectsAll(Proc* proc, Thread* thread, Proc* target_proc, Buffer* buffer,
                             size_t* translated) {
  for (uint64_t off : buffer->offsets) {
    if (off % 4 != 0 || off + sizeof(binder_object_header) > buffer->data.size()) {
      Log("proc %u: invalid object offset %llu", proc->id, (unsigned long long)off);
      return BR_FAILED_REPLY;
    }
    uint32_t type;
    memcpy(&type, buffer->data.data() + off, sizeof(type));
    if (type == BINDER_TYPE_PTR) {
      ++*translated;  // Owned extra storage is released with the same Buffer.
      continue;
    }
    if (type != BINDER_TYPE_BINDER && type != BINDER_TYPE_WEAK_BINDER &&
        type != BINDER_TYPE_HANDLE && type != BINDER_TYPE_WEAK_HANDLE &&
        type != BINDER_TYPE_FD) {
      Log("proc %u: object type %08x is not supported", proc->id, type);
      return BR_FAILED_REPLY;
    }
    if (off + kFlatObjectSize > buffer->data.size()) return BR_FAILED_REPLY;
    flat_binder_object fp;
    memcpy(&fp, buffer->data.data() + off, sizeof(fp));
    if (type == BINDER_TYPE_FD) {
      // binder_translate_fd: fp.binder is binder_fd_object's pad_binder,
      // where the sender's /dev/binder put the fd's handle.
      if (fp.binder == 0) {
        Log("proc %u: a file descriptor without a Windows handle cannot be sent", proc->id);
        return BR_FAILED_REPLY;
      }
      auto* description = DescriptionAt(buffer, off);
      if (description && description->kind == wire::kSocketFileDescription &&
          description->shared_handle) {
        ImportedSocket imported;
        HANDLE from = OpenProcess(PROCESS_DUP_HANDLE, FALSE, proc->pid);
        HANDLE to = OpenProcess(PROCESS_DUP_HANDLE, FALSE, target_proc->pid);
        SocketHandles staging;
        const bool ok = from && to && ImportSocket(from, fp.binder, description->shared_handle,
                                                   SocketMetadata(fp), &imported) &&
                        ExportSocket(to, imported.handles, &staging);
        if (from) CloseHandle(from);
        if (to) CloseHandle(to);
        if (!ok) return BR_FAILED_REPLY;
        fp.binder = reinterpret_cast<uintptr_t>(staging.native);
        description->shared_handle = reinterpret_cast<uintptr_t>(staging.section);
        SetSocketMetadata(&fp, reinterpret_cast<uintptr_t>(staging.gate));
        memcpy(buffer->data.data() + off, &fp, sizeof(fp));
        ++*translated;
        continue;
      }
      uint64_t dup = DuplicateRemoteHandle(proc->pid, target_proc->pid, fp.binder);
      if (dup == 0) return BR_FAILED_REPLY;
      uint64_t shared = description
          ? DuplicateRemoteHandle(proc->pid, target_proc->pid, description->shared_handle) : 0;
      // Sockets and completed native fences are typed handles without an OFD.
      const bool typed = description && (description->kind == wire::kSocketFileDescription ||
                                         description->kind == wire::kNativeFenceFileDescription);
      if (!description || (!typed && shared == 0)) {
        CloseRemoteHandle(target_proc->pid, dup);
        return BR_FAILED_REPLY;
      }
      description->shared_handle = shared;
      TRACE("proc %u: fd handle %llx -> %llx in proc %u", proc->id,
            (unsigned long long)fp.binder, (unsigned long long)dup, target_proc->id);
      fp.binder = dup;
    } else if (type == BINDER_TYPE_BINDER || type == BINDER_TYPE_WEAK_BINDER) {
      // binder_translate_binder
      Node* node = GetNode(proc, fp.binder);
      if (node == nullptr) node = NewNode(proc, fp.binder, fp.cookie, fp.flags);
      if (fp.cookie != node->cookie) {
        Log("proc %u: node %d cookie mismatch", proc->id, node->debug_id);
        return BR_FAILED_REPLY;
      }
      Ref* ref = IncRefForNode(target_proc, node, type == BINDER_TYPE_BINDER, thread);
      if (ref == nullptr) return BR_FAILED_REPLY;
      fp.hdr.type = type == BINDER_TYPE_BINDER ? BINDER_TYPE_HANDLE : BINDER_TYPE_WEAK_HANDLE;
      fp.binder = 0;
      fp.handle = ref->desc;
      fp.cookie = 0;
    } else {
      // binder_translate_handle
      Ref* src = GetRef(proc, fp.handle, type == BINDER_TYPE_HANDLE);
      if (src == nullptr) {
        Log("proc %u: transaction with invalid handle %u", proc->id, fp.handle);
        return BR_FAILED_REPLY;
      }
      Node* node = src->node;
      if (node->proc == target_proc) {
        fp.hdr.type = type == BINDER_TYPE_HANDLE ? BINDER_TYPE_BINDER : BINDER_TYPE_WEAK_BINDER;
        fp.binder = node->ptr;
        fp.cookie = node->cookie;
        IncNode(node, fp.hdr.type == BINDER_TYPE_BINDER, false, nullptr);
      } else {
        Ref* ref = IncRefForNode(target_proc, node, type == BINDER_TYPE_HANDLE, nullptr);
        if (ref == nullptr) return BR_FAILED_REPLY;
        fp.binder = 0;
        fp.handle = ref->desc;
        fp.cookie = 0;
      }
    }
    memcpy(buffer->data.data() + off, &fp, sizeof(fp));
    ++*translated;
  }
  return BR_OK;
}

// binder_transaction: BC_TRANSACTION and BC_REPLY.
void DoTransaction(Proc* proc, Thread* thread, TransactionData& td, bool reply) {
  binder_transaction_data& tr = td.tr;
  Transaction* in_reply_to = nullptr;
  Thread* target_thread = nullptr;
  Proc* target_proc = nullptr;
  Node* target_node = nullptr;  // holds a tmp ref until the buffer takes it

  // The error paths of binder_transaction: a failed reply still completes for
  // the replying thread, and its caller (or the caller's caller) hears the
  // error; a failed call reports the error to the calling thread.
  auto fail = [&](uint32_t error) {
    TRACE("proc %u thread %d: %s failed: %s", proc->id, thread->tid,
          reply ? "reply" : "transaction", error == BR_DEAD_REPLY ? "dead" : "failed");
    if (target_node != nullptr) NodeTmpRefDec(target_node);
    if (in_reply_to != nullptr) {
      thread->return_error.cmd = BR_TRANSACTION_COMPLETE;
      EnqueueThreadWork(thread, &thread->return_error);
      SendFailedReply(in_reply_to, error);
    } else {
      thread->return_error.cmd = error;
      EnqueueThreadWork(thread, &thread->return_error);
    }
  };

  if (reply) {
    in_reply_to = thread->transaction_stack;
    if (in_reply_to == nullptr) {
      Log("proc %u thread %d: reply with no transaction stack", proc->id, thread->tid);
      return fail(BR_FAILED_REPLY);
    }
    if (in_reply_to->to_thread.get() != thread) {
      Log("proc %u thread %d: reply to a transaction of another thread", proc->id, thread->tid);
      in_reply_to = nullptr;
      return fail(BR_FAILED_REPLY);
    }
    thread->transaction_stack = in_reply_to->to_parent;
    target_thread = in_reply_to->from.get();
    if (target_thread == nullptr || target_thread->is_dead) return fail(BR_DEAD_REPLY);
    if (target_thread->transaction_stack != in_reply_to) {
      Log("proc %u: reply out of order", proc->id);
      in_reply_to = nullptr;
      return fail(BR_FAILED_REPLY);
    }
    target_proc = target_thread->proc.get();
  } else {
    Node* node;
    if (tr.target.handle != 0) {
      Ref* ref = GetRef(proc, tr.target.handle, true);
      if (ref == nullptr) {
        Log("proc %u: transaction to invalid handle %u", proc->id, tr.target.handle);
        return fail(BR_FAILED_REPLY);
      }
      node = ref->node;
    } else {
      node = g_context_mgr_node;
      if (node == nullptr) return fail(BR_DEAD_REPLY);
    }
    // binder_get_node_refs_for_txn
    if (node->proc == nullptr) return fail(BR_DEAD_REPLY);
    target_node = node;
    target_node->tmp_refs++;
    target_proc = target_node->proc;
    if (target_proc == proc) {
      Log("proc %u: transaction to itself", proc->id);
      return fail(BR_FAILED_REPLY);
    }
    if ((tr.flags & TF_ONE_WAY) == 0 && thread->transaction_stack != nullptr) {
      Transaction* tmp = thread->transaction_stack;
      if (tmp->to_thread.get() != thread) {
        Log("proc %u thread %d: new transaction not at the top of its stack", proc->id,
            thread->tid);
        return fail(BR_FAILED_REPLY);
      }
      // A nested call goes to the thread of the target process that waits
      // for this thread's (or an outer) call.
      while (tmp != nullptr) {
        Thread* from = tmp->from.get();
        if (from != nullptr && from->proc.get() == target_proc) {
          target_thread = from;
          break;
        }
        tmp = tmp->from_parent;
      }
    }
  }
  gesher::binder_sg::Layout sg_layout;
  if (td.copy_error != 0 ||
      !gesher::binder_sg::WireLayout(td.data, td.offsets, td.extra.size(), &sg_layout) ||
      !wire::ValidFileDescriptions(td.data, td.offsets, td.descriptions)) {
    Log("proc %u: invalid transaction user copy or scatter-gather layout", proc->id);
    return fail(BR_FAILED_REPLY);
  }

  Transaction* t = new Transaction;
  t->debug_id = g_next_debug_id++;
  t->from = (!reply && (tr.flags & TF_ONE_WAY) == 0) ? thread->shared_from_this() : nullptr;
  t->from_pid = proc->pid;
  t->sender_euid = proc->uid;
  t->to_thread = target_thread != nullptr ? target_thread->shared_from_this() : nullptr;
  t->code = tr.code;
  t->flags = tr.flags;

  Buffer* buffer = new Buffer;
  buffer->id = g_next_buffer_id++;
  buffer->proc = target_proc;
  buffer->transaction = t;
  buffer->target_node = target_node;  // takes over the tmp ref
  target_node = nullptr;
  buffer->async_transaction = (tr.flags & TF_ONE_WAY) != 0;
  buffer->data = std::move(td.data);
  buffer->offsets = std::move(td.offsets);
  buffer->extra = std::move(td.extra);
  buffer->descriptions = std::move(td.descriptions);
  target_proc->buffers[buffer->id] = buffer;
  t->buffer = buffer;

  TRACE("proc %u thread %d: %s %d to proc %u%s code %u size %zu objects %zu", proc->id,
        thread->tid, reply ? "reply" : "transaction", t->debug_id, target_proc->id,
        (tr.flags & TF_ONE_WAY) != 0 ? " (oneway)" : "", tr.code, buffer->data.size(),
        buffer->offsets.size());

  uint32_t error = TranslateObjects(proc, thread, target_proc, buffer);
  if (error != BR_OK) {
    FreeTransaction(t);  // and its buffer, with what was translated
    return fail(error);
  }

  Work* tcomplete = new Work(WorkType::kTransactionComplete);
  uint32_t r = BR_OK;
  if (reply) {
    EnqueueThreadWork(thread, tcomplete);
    if (target_thread->is_dead) {
      r = BR_DEAD_REPLY;
    } else {
      PopTransaction(target_thread, in_reply_to);
      EnqueueThreadWork(target_thread, t);
      WakeThread(target_thread);
      FreeTransaction(in_reply_to);
      return;
    }
  } else if ((t->flags & TF_ONE_WAY) == 0) {
    EnqueueDeferredThreadWork(thread, tcomplete);
    t->need_reply = true;
    t->from_parent = thread->transaction_stack;
    thread->transaction_stack = t;
    r = ProcTransaction(t, target_proc, target_thread);
    if (r == BR_OK) return;
    thread->transaction_stack = t->from_parent;  // binder_pop_transaction_ilocked
  } else {
    EnqueueThreadWork(thread, tcomplete);
    r = ProcTransaction(t, target_proc, nullptr);
    if (r == BR_OK) return;
  }
  // err_dead_proc_or_thread
  Dequeue(tcomplete);
  delete tcomplete;
  FreeTransaction(t);
  fail(r);
}

// BC_FREE_BUFFER
void DoFreeBuffer(Proc* proc, uint64_t id) {
  auto it = proc->buffers.find(id);
  if (it == proc->buffers.end()) {
    Log("proc %u: BC_FREE_BUFFER of unknown buffer %llu", proc->id, (unsigned long long)id);
    return;
  }
  Buffer* buffer = it->second;
  if (!buffer->allow_user_free) {
    Log("proc %u: BC_FREE_BUFFER of a buffer not delivered", proc->id);
    return;
  }
  if (buffer->transaction != nullptr) {
    buffer->transaction->buffer = nullptr;
    buffer->transaction = nullptr;
  }
  if (buffer->async_transaction && buffer->target_node != nullptr) {
    Node* node = buffer->target_node;
    Work* w = DequeueHead(&node->async_todo);
    if (w == nullptr) {
      node->has_async_transaction = false;
    } else {
      Enqueue(&proc->todo, w);
      WakeProc(proc);
    }
  }
  FreeBuffer(buffer, true);
}

// Close only broker-owned staging handles. The receiver's adopted descriptors
// refer to distinct duplicates, so finish/abort/ACK loss cannot close a handle
// whose value the receiver has already freed and reused.
void CloseStagingFds(Buffer* buffer) {
  for (uint64_t offset : buffer->offsets) {
    if (!gesher::binder_sg::Range(offset, sizeof(binder_fd_object), buffer->data.size())) continue;
    binder_fd_object object;
    memcpy(&object, buffer->data.data() + offset, sizeof(object));
    if (object.hdr.type != BINDER_TYPE_FD) continue;
    const uint64_t staging = object.pad_binder;
    object.pad_binder = 0;
    memcpy(buffer->data.data() + offset, &object, sizeof(object));
    CloseStagingFd(buffer, offset, staging);
  }
}

// Roll back a delivery the receiver could not publish. A synchronous caller
// gets a genuine failed reply; oneway queue ownership is released normally.
int FinishBuffer(Thread* thread, uint64_t id, bool accepted) {
  Proc* proc = thread->proc.get();
  auto found = proc->buffers.find(id);
  if (id == 0 || thread->pending_buffer != id || found == proc->buffers.end()) return -EINVAL;
  Buffer* buffer = found->second;
  Transaction* transaction = buffer->transaction;
  if (transaction != nullptr && (transaction->to_thread.get() != thread || thread->transaction_stack != transaction)) {
    return -EINVAL;
  }
  if (accepted && !thread->pending_buffer_claimed) return -EINVAL;
  thread->pending_buffer = 0;
  thread->pending_buffer_claimed = false;
  CloseStagingFds(buffer);
  if (accepted) return 0;
  if (transaction != nullptr) {
    thread->transaction_stack = transaction->to_parent;
    transaction->to_thread = nullptr;
    transaction->buffer = nullptr;
    buffer->transaction = nullptr;
    SendFailedReply(transaction, BR_FAILED_REPLY);
  }
  DoFreeBuffer(proc, id);
  return 0;
}

// --- thread and process release ---------------------------------------------------

// binder_thread_release
void ThreadRelease(Thread* thread) {
  if (thread->is_dead) return;
  if (thread->pending_buffer != 0) FinishBuffer(thread, thread->pending_buffer, false);
  Proc* proc = thread->proc.get();
  proc->threads.remove(thread);
  if (thread->waiting) {
    proc->waiting_threads.remove(thread);
    thread->waiting = false;
  }
  Transaction* t = thread->transaction_stack;
  Transaction* send_reply = nullptr;
  if (t != nullptr && t->to_thread.get() == thread) send_reply = t;
  thread->is_dead = true;
  while (t != nullptr) {
    if (t->to_thread.get() == thread) {
      t->to_thread = nullptr;
      t = t->to_parent;
    } else if (t->from.get() == thread) {
      t->from = nullptr;
      t = t->from_parent;
    } else {
      break;
    }
  }
  if (send_reply != nullptr) SendFailedReply(send_reply, BR_DEAD_REPLY);
  ReleaseWork(&thread->todo);
  WakeThread(thread);
}

// binder_node_release, for a node whose owner died.
void NodeRelease(Node* node) {
  Dequeue(node);
  Proc* proc = node->proc;
  if (proc != nullptr) proc->nodes.erase(node->ptr);
  if (node->refs.empty() && node->tmp_refs == 0) {
    node->proc = nullptr;
    if (g_context_mgr_node == node) g_context_mgr_node = nullptr;
    delete node;
    return;
  }
  node->proc = nullptr;
  node->local_strong_refs = 0;
  node->local_weak_refs = 0;
  for (Ref* ref : node->refs) {
    if (ref->death == nullptr) continue;
    if (ref->death->list == nullptr) {
      ref->death->type = WorkType::kDeadBinder;
      Enqueue(&ref->proc->todo, ref->death);
      WakeProc(ref->proc);
    }
  }
}

// binder_deferred_release
void ProcRelease(Proc* proc) {
  std::unique_lock<std::mutex> lock(g_lock);
  if (proc->is_dead) return;
  TRACE("proc %u (pid %d) released", proc->id, proc->pid);
  proc->is_dead = true;
  if (g_context_mgr_node != nullptr && g_context_mgr_node->proc == proc) {
    g_context_mgr_node = nullptr;
  }
  std::list<Thread*> threads = proc->threads;
  for (Thread* thread : threads) ThreadRelease(thread);
  std::vector<Node*> nodes;
  for (auto& [ptr, node] : proc->nodes) nodes.push_back(node);
  for (Node* node : nodes) NodeRelease(node);
  proc->nodes.clear();
  std::vector<Ref*> refs;
  for (auto& [desc, ref] : proc->refs_by_desc) refs.push_back(ref);
  for (Ref* ref : refs) CleanupRef(ref);
  ReleaseWork(&proc->todo);
  ReleaseWork(&proc->delivered_death);
  std::vector<Buffer*> buffers;
  for (auto& [id, buffer] : proc->buffers) buffers.push_back(buffer);
  for (Buffer* buffer : buffers) FreeBuffer(buffer, false);
  g_procs.erase(proc->id);
}

// --- BINDER_WRITE_READ ---------------------------------------------------------------

struct In {
  const uint8_t* p;
  const uint8_t* end;
  bool Read(void* out, size_t n) {
    if (n == 0) return true;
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

struct Out {
  std::vector<uint8_t> bytes;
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

// Complete pipe replies own the length prefix. Reserve room for the small
// status/handshake headers in one allocation.
struct WireReply : Out {
  WireReply() {
    bytes.reserve(32);
    bytes.resize(sizeof(uint32_t));
  }
};

// binder_thread_write. Returns 0 or -errno; *consumed counts commands.
int ThreadWrite(Proc* proc, Thread* thread, In in, uint32_t* consumed) {
  *consumed = 0;
  while (in.p < in.end) {
    uint32_t cmd;
    if (!in.Get(&cmd)) return -EFAULT;
    switch (cmd) {
      case BC_INCREFS:
      case BC_ACQUIRE:
      case BC_RELEASE:
      case BC_DECREFS: {
        uint32_t target;
        if (!in.Get(&target)) return -EFAULT;
        bool strong = cmd == BC_ACQUIRE || cmd == BC_RELEASE;
        bool increment = cmd == BC_INCREFS || cmd == BC_ACQUIRE;
        bool done = false;
        if (increment && target == 0 && g_context_mgr_node != nullptr) {
          if (g_context_mgr_node->proc == proc) {
            Log("proc %u: context manager node can't get a ref to itself", proc->id);
            done = true;
          } else {
            done = IncRefForNode(proc, g_context_mgr_node, strong, nullptr) != nullptr;
          }
        }
        if (!done && !UpdateRefForHandle(proc, target, increment, strong)) {
          Log("proc %u: %s of invalid ref %u", proc->id,
              increment ? (strong ? "BC_ACQUIRE" : "BC_INCREFS")
                        : (strong ? "BC_RELEASE" : "BC_DECREFS"),
              target);
        }
        break;
      }
      case BC_INCREFS_DONE:
      case BC_ACQUIRE_DONE: {
        binder_ptr_cookie pc;
        if (!in.Get(&pc)) return -EFAULT;
        Node* node = GetNode(proc, pc.ptr);
        if (node == nullptr || node->cookie != pc.cookie) {
          Log("proc %u: %s for unknown node", proc->id,
              cmd == BC_ACQUIRE_DONE ? "BC_ACQUIRE_DONE" : "BC_INCREFS_DONE");
          break;
        }
        if (cmd == BC_ACQUIRE_DONE) {
          if (!node->pending_strong_ref) {
            Log("proc %u: BC_ACQUIRE_DONE with no pending acquire", proc->id);
            break;
          }
          node->pending_strong_ref = false;
        } else {
          if (!node->pending_weak_ref) {
            Log("proc %u: BC_INCREFS_DONE with no pending increfs", proc->id);
            break;
          }
          node->pending_weak_ref = false;
        }
        DecNode(node, cmd == BC_ACQUIRE_DONE, false);
        break;
      }
      case BC_ATTEMPT_ACQUIRE:
      case BC_ACQUIRE_RESULT:
        return -EINVAL;
      case BC_FREE_BUFFER: {
        uint64_t id;
        if (!in.Get(&id)) return -EFAULT;
        DoFreeBuffer(proc, id);
        break;
      }
      case BC_TRANSACTION_SG:
      case BC_REPLY_SG:
      case BC_TRANSACTION:
      case BC_REPLY: {
        TransactionData td;
        if (cmd == BC_TRANSACTION_SG || cmd == BC_REPLY_SG) {
          binder_transaction_data_sg sg;
          if (!in.Get(&sg)) return -EFAULT;
          td.tr = sg.transaction_data;
          td.buffers_size = sg.buffers_size;
        } else if (!in.Get(&td.tr)) {
          return -EFAULT;
        }
        if (!in.Get(&td.copy_error)) return -EFAULT;
        if (td.copy_error == 0) {
          if (!gesher::binder_sg::Dimensions(td.tr.data_size, td.tr.offsets_size, td.buffers_size)) return -EINVAL;
          uint32_t description_count;
          if (!in.Get(&description_count) || description_count > td.tr.offsets_size / sizeof(binder_size_t) ||
              description_count > wire::kMaxFileDescriptions)
            return -EINVAL;
          const uint64_t body_size = td.tr.data_size + td.tr.offsets_size + td.buffers_size +
              static_cast<uint64_t>(description_count) * sizeof(wire::FileDescription);
          if (body_size > static_cast<uint64_t>(in.end - in.p)) return -EFAULT;
          td.data.resize(td.tr.data_size);
          td.offsets.resize(td.tr.offsets_size / sizeof(binder_size_t));
          td.extra.resize(td.buffers_size);
          td.descriptions.resize(description_count);
          if (!in.Read(td.data.data(), td.data.size()) ||
              !in.Read(td.offsets.data(), td.tr.offsets_size) ||
              !in.Read(td.extra.data(), td.extra.size()) ||
              !in.Read(td.descriptions.data(), td.descriptions.size() * sizeof(wire::FileDescription)))
            return -EFAULT;
        }
        DoTransaction(proc, thread, td, cmd == BC_REPLY || cmd == BC_REPLY_SG);
        break;
      }
      case BC_REGISTER_LOOPER:
        if ((thread->looper & kLooperEntered) != 0) {
          thread->looper |= kLooperInvalid;
          Log("proc %u thread %d: BC_REGISTER_LOOPER after BC_ENTER_LOOPER", proc->id,
              thread->tid);
        } else if (proc->requested_threads == 0) {
          thread->looper |= kLooperInvalid;
          Log("proc %u thread %d: BC_REGISTER_LOOPER called without request", proc->id,
              thread->tid);
        } else {
          proc->requested_threads--;
          proc->requested_threads_started++;
        }
        thread->looper |= kLooperRegistered;
        break;
      case BC_ENTER_LOOPER:
        if ((thread->looper & kLooperRegistered) != 0) {
          thread->looper |= kLooperInvalid;
          Log("proc %u thread %d: BC_ENTER_LOOPER after BC_REGISTER_LOOPER", proc->id,
              thread->tid);
        }
        thread->looper |= kLooperEntered;
        break;
      case BC_EXIT_LOOPER:
        thread->looper |= kLooperExited;
        break;
      case BC_REQUEST_DEATH_NOTIFICATION:
      case BC_CLEAR_DEATH_NOTIFICATION: {
        binder_handle_cookie hc;
        if (!in.Get(&hc)) return -EFAULT;
        Ref* ref = GetRef(proc, hc.handle, false);
        if (ref == nullptr) {
          Log("proc %u: death notification for invalid ref %u", proc->id, hc.handle);
          break;
        }
        if (cmd == BC_REQUEST_DEATH_NOTIFICATION) {
          if (ref->death != nullptr) {
            Log("proc %u: death notification already set for ref %u", proc->id, hc.handle);
            break;
          }
          Death* death = new Death;
          death->cookie = hc.cookie;
          ref->death = death;
          if (ref->node->proc == nullptr) {
            death->type = WorkType::kDeadBinder;
            if ((thread->looper & (kLooperRegistered | kLooperEntered)) != 0) {
              EnqueueThreadWork(thread, death);
            } else {
              Enqueue(&proc->todo, death);
              WakeProc(proc);
            }
          }
        } else {
          Death* death = ref->death;
          if (death == nullptr) {
            Log("proc %u: clear death notification for ref %u without one", proc->id,
                hc.handle);
            break;
          }
          if (death->cookie != hc.cookie) {
            Log("proc %u: clear death notification cookie mismatch", proc->id);
            break;
          }
          ref->death = nullptr;
          if (death->list == nullptr) {
            death->type = WorkType::kClearDeathNotification;
            if ((thread->looper & (kLooperRegistered | kLooperEntered)) != 0) {
              EnqueueThreadWork(thread, death);
            } else {
              Enqueue(&proc->todo, death);
              WakeProc(proc);
            }
          } else {
            death->type = WorkType::kDeadBinderAndClear;
          }
        }
        break;
      }
      case BC_DEAD_BINDER_DONE: {
        uint64_t cookie;
        if (!in.Get(&cookie)) return -EFAULT;
        Death* death = nullptr;
        for (Work* w : proc->delivered_death) {
          if (static_cast<Death*>(w)->cookie == cookie) {
            death = static_cast<Death*>(w);
            break;
          }
        }
        if (death == nullptr) {
          Log("proc %u: BC_DEAD_BINDER_DONE of unknown cookie", proc->id);
          break;
        }
        Dequeue(death);
        if (death->type == WorkType::kDeadBinderAndClear) {
          death->type = WorkType::kClearDeathNotification;
          if ((thread->looper & (kLooperRegistered | kLooperEntered)) != 0) {
            EnqueueThreadWork(thread, death);
          } else {
            Enqueue(&proc->todo, death);
            WakeProc(proc);
          }
        }
        break;
      }
      default:
        Log("proc %u thread %d: unsupported command %08x", proc->id, thread->tid, cmd);
        return -EINVAL;
    }
    ++*consumed;
  }
  return 0;
}

// The read stream appends directly to its connection's complete reply. Its
// command start follows the wire status/consumed header; size still counts only
// the bytes that will occupy the process's Binder read buffer.
struct ReadStream {
  Out& out;
  const size_t command_start;
  size_t size = 0;
  size_t limit = 0;
  explicit ReadStream(Out& output) : out(output), command_start(output.bytes.size()) {}
  void Put32(uint32_t v) {
    out.Put(v);
    size += 4;
  }
  void Put64(uint64_t v) {
    out.Put(v);
    size += 8;
  }
};

// binder_thread_read. Returns 0 or -errno.
int ThreadRead(std::unique_lock<std::mutex>& lock, Proc* proc, Thread* thread,
               ReadStream* rs, bool first, bool non_block) {
  if (first) rs->Put32(BR_NOOP);
  int ret = 0;
retry:
  bool wait_for_proc_work = AvailableForProcWork(thread);
  thread->looper |= kLooperWaiting;
  if (non_block) {
    if (!HasWork(thread, wait_for_proc_work)) ret = -EAGAIN;
  } else {
    for (;;) {
      if (HasWork(thread, wait_for_proc_work)) break;
      if (thread->is_dead || proc->is_dead) {
        ret = -EBADF;
        break;
      }
      if (wait_for_proc_work && !thread->waiting) {
        proc->waiting_threads.push_front(thread);
        thread->waiting = true;
      }
      thread->cv.wait(lock);
      if (thread->waiting) {
        proc->waiting_threads.remove(thread);
        thread->waiting = false;
      }
    }
  }
  thread->looper &= ~kLooperWaiting;
  if (ret != 0) return ret;

  for (;;) {
    WorkList* list;
    if (!thread->todo.empty()) {
      list = &thread->todo;
    } else if (!proc->todo.empty() && wait_for_proc_work) {
      list = &proc->todo;
    } else {
      if (rs->size == 4 && first && !thread->looper_need_return) goto retry;
      break;
    }
    if (rs->size + sizeof(binder_transaction_data_secctx) + 4 > rs->limit) break;
    Work* w = DequeueHead(list);
    if (thread->todo.empty()) thread->process_todo = false;

    Transaction* t = nullptr;
    switch (w->type) {
      case WorkType::kTransaction:
        t = static_cast<Transaction*>(w);
        break;
      case WorkType::kReturnError: {
        ErrorWork* e = static_cast<ErrorWork*>(w);
        rs->Put32(e->cmd);
        e->cmd = BR_OK;
        break;
      }
      case WorkType::kTransactionComplete:
        rs->Put32(BR_TRANSACTION_COMPLETE);
        delete w;
        break;
      case WorkType::kNode: {
        Node* node = static_cast<Node*>(w);
        bool strong = node->internal_strong_refs > 0 || node->local_strong_refs > 0;
        bool weak = !node->refs.empty() || node->local_weak_refs > 0 || node->tmp_refs > 0 || strong;
        bool has_strong_ref = node->has_strong_ref;
        bool has_weak_ref = node->has_weak_ref;
        uint64_t ptr = node->ptr;
        uint64_t cookie = node->cookie;
        if (weak && !has_weak_ref) {
          node->has_weak_ref = true;
          node->pending_weak_ref = true;
          node->local_weak_refs++;
        }
        if (strong && !has_strong_ref) {
          node->has_strong_ref = true;
          node->pending_strong_ref = true;
          node->local_strong_refs++;
        }
        if (!strong && has_strong_ref) node->has_strong_ref = false;
        if (!weak && has_weak_ref) node->has_weak_ref = false;
        if (!weak && !strong) FreeNode(node);
        auto put = [&](uint32_t cmd) {
          rs->Put32(cmd);
          rs->Put64(ptr);
          rs->Put64(cookie);
        };
        if (weak && !has_weak_ref) put(BR_INCREFS);
        if (strong && !has_strong_ref) put(BR_ACQUIRE);
        if (!strong && has_strong_ref) put(BR_RELEASE);
        if (!weak && has_weak_ref) put(BR_DECREFS);
        break;
      }
      case WorkType::kDeadBinder:
      case WorkType::kDeadBinderAndClear:
      case WorkType::kClearDeathNotification: {
        Death* death = static_cast<Death*>(w);
        uint32_t cmd = w->type == WorkType::kClearDeathNotification
                           ? BR_CLEAR_DEATH_NOTIFICATION_DONE
                           : BR_DEAD_BINDER;
        uint64_t cookie = death->cookie;
        if (w->type == WorkType::kClearDeathNotification) {
          delete death;
        } else {
          Enqueue(&proc->delivered_death, death);
        }
        rs->Put32(cmd);
        rs->Put64(cookie);
        if (cmd == BR_DEAD_BINDER) goto done;  // may cause transactions
        break;
      }
    }
    if (t == nullptr) continue;

    // A transaction or reply.
    binder_transaction_data tr = {};
    uint32_t cmd;
    Buffer* buffer = t->buffer;
    if (buffer == nullptr) {
      // Its buffer went with a failure; nothing to deliver.
      FreeTransaction(t);
      continue;
    }
    if (buffer->target_node != nullptr) {
      tr.target.ptr = buffer->target_node->ptr;
      tr.cookie = buffer->target_node->cookie;
      cmd = BR_TRANSACTION;
    } else {
      tr.target.ptr = 0;
      tr.cookie = 0;
      cmd = BR_REPLY;
    }
    tr.code = t->code;
    tr.flags = t->flags;
    tr.sender_euid = t->sender_euid;
    tr.sender_pid = t->from_pid;
    tr.data_size = buffer->data.size();
    tr.offsets_size = buffer->offsets.size() * sizeof(binder_size_t);
    buffer->allow_user_free = true;
    thread->pending_buffer = buffer->id;
    thread->pending_buffer_claimed = false;
    rs->Put32(cmd);
    rs->out.Put(tr);
    rs->size += sizeof(tr);
    rs->out.Put(buffer->id);
    rs->out.Put<uint64_t>(buffer->extra.size());
    rs->out.Put<uint32_t>(static_cast<uint32_t>(buffer->descriptions.size()));
    rs->out.Write(buffer->data.data(), buffer->data.size());
    rs->out.Write(buffer->offsets.data(), tr.offsets_size);
    rs->out.Write(buffer->extra.data(), buffer->extra.size());
    rs->out.Write(buffer->descriptions.data(), buffer->descriptions.size() * sizeof(wire::FileDescription));
    TRACE("proc %u thread %d: %s %d delivered", proc->id, thread->tid,
          cmd == BR_REPLY ? "reply" : "transaction", t->debug_id);
    if (cmd != BR_REPLY && (t->flags & TF_ONE_WAY) == 0) {
      t->to_parent = thread->transaction_stack;
      t->to_thread = thread->shared_from_this();
      thread->transaction_stack = t;
    } else {
      FreeTransaction(t);
    }
    break;
  }

done:
  if (proc->requested_threads == 0 && proc->waiting_threads.empty() &&
      proc->requested_threads_started < proc->max_threads &&
      (thread->looper & (kLooperRegistered | kLooperEntered)) != 0 && first &&
      rs->out.bytes.size() >= rs->command_start + 4) {
    proc->requested_threads++;
    TRACE("proc %u: BR_SPAWN_LOOPER", proc->id);
    uint32_t spawn = BR_SPAWN_LOOPER;
    memcpy(rs->out.bytes.data() + rs->command_start, &spawn, 4);  // in place of the BR_NOOP
  }
  return 0;
}

// --- connections ---------------------------------------------------------------------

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

constexpr uint32_t kMaxMessage = 64u << 20;

bool ReadMessage(HANDLE pipe, std::vector<uint8_t>* msg) {
  uint32_t len;
  if (!ReadExact(pipe, &len, sizeof(len)) || len > kMaxMessage) return false;
  msg->resize(len);
  return ReadExact(pipe, msg->data(), len);
}

bool WriteMessage(HANDLE pipe, WireReply& out) {
  uint32_t len = static_cast<uint32_t>(out.bytes.size() - sizeof(uint32_t));
  memcpy(out.bytes.data(), &len, sizeof(len));
  return WriteExact(pipe, out.bytes.data(), out.bytes.size());
}

uint64_t RandomKey() {
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  uint64_t x = static_cast<uint64_t>(counter.QuadPart) ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
               reinterpret_cast<uintptr_t>(&counter);
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  return x;
}

// Whether the client of `pipe` is restricted (GESHER_SANDBOX=appcontainer, ADR 0090):
// in an AppContainer, or below Medium integrity. The pipe's Low label admits both,
// and neither may speak for the system. Its token, not its hello, says so: the
// pipe impersonates the sender of the last message read. A token that cannot be
// read counts as restricted.
bool ClientIsRestricted(HANDLE pipe) {
  if (!ImpersonateNamedPipeClient(pipe)) return true;
  HANDLE token = nullptr;
  BOOL opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token);
  RevertToSelf();
  if (!opened) return true;
  DWORD contained = 1, size = 0;
  bool restricted =
      !GetTokenInformation(token, TokenIsAppContainer, &contained, sizeof(contained), &size) ||
      contained != 0;
  if (!restricted) {
    alignas(TOKEN_MANDATORY_LABEL) BYTE label[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
    if (!GetTokenInformation(token, TokenIntegrityLevel, label, sizeof(label), &size)) {
      restricted = true;
    } else {
      PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(label)->Label.Sid;
      UCHAR count = *GetSidSubAuthorityCount(sid);
      restricted = count == 0 || *GetSidSubAuthority(sid, count - 1) < SECURITY_MANDATORY_MEDIUM_RID;
    }
  }
  CloseHandle(token);
  return restricted;
}

void ServeProc(HANDLE pipe, In in) {
  uint32_t version, pid, uid;
  if (!in.Get(&version) || version != wire::kVersion || !in.Get(&pid) || !in.Get(&uid)) return;
  if (g_sandbox && ClientIsRestricted(pipe)) {
    // A first step of kernel-verified identity (ADR 0090, milestone M2 completes it):
    // a restricted process is an app, at its own pid. It cannot claim a system UID
    // (SYSTEM_UID 1000 and every other below FIRST_APPLICATION_UID) or another pid.
    ULONG actual = 0;
    bool known = GetNamedPipeClientProcessId(pipe, &actual) != FALSE;
    if (uid < 10000 || !known || actual != pid) {
      WireReply reply;
      reply.Put<int32_t>(-EPERM);
      // The client reads EPERM before the connection closes, not a broken pipe.
      if (WriteMessage(pipe, reply)) FlushFileBuffers(pipe);
      Log("rejected a restricted client: claimed pid %u uid %u, actual pid %lu", pid, uid,
          actual);
      return;
    }
  }
  auto proc_owner = std::make_shared<Proc>();
  Proc* proc = proc_owner.get();
  {
    std::lock_guard<std::mutex> lock(g_lock);
    proc->id = g_next_proc_id++;
    proc->key = RandomKey();
    proc->pid = static_cast<int>(pid);
    proc->uid = uid;
    g_procs[proc->id] = proc_owner;
  }
  TRACE("proc %u: pid %u opened the device", proc->id, pid);
  WireReply reply;
  reply.Put<int32_t>(0);
  reply.Put<uint32_t>(proc->id);
  reply.Put<uint64_t>(proc->key);
  if (WriteMessage(pipe, reply)) {
    // Nothing more comes on this connection: it breaks when the process
    // closes the fd or exits.
    std::vector<uint8_t> msg;
    while (ReadMessage(pipe, &msg)) {
    }
  }
  ProcRelease(proc);
}

// --- the descriptor broker (ADR 0088 section 3) --------------------------------------
//
// SCM_RIGHTS on Gesher's AF_UNIX socketpairs and named stream connections.
// A deposited group of descriptors is a set of handles this process owns
// (duplicated from the sender), with each descriptor's metadata. It leaves
// when a receiver claims
// it (by token: datagram pairs carry the token in the message), takes it from
// its stream connection's queue once it has read the bytes sent with it (the
// group's position, binder_wire.h), or the sender cancels it. As on Linux,
// descriptors in flight outlive their sender.

struct RightsEntry {
  HANDLE handle;
  uint64_t metadata;
  HANDLE shared;
  uint32_t kind;
  socket_shared::Identity endpoint{};  // exact observed canonical capability
};

void CloseRightsEntry(const RightsEntry& entry) {
  if (entry.kind == wire::kSocketFileDescription && entry.shared) {
    CloseSocketHandles({entry.handle, entry.shared,
                        reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.metadata))});
  } else {
    if (entry.handle) CloseHandle(entry.handle);
    if (entry.shared) CloseHandle(entry.shared);
  }
}

struct RightsDeliverySession {
  HANDLE process;
  uint64_t next = 0;
  std::map<uint64_t, std::vector<RightsEntry>> deliveries;
  explicit RightsDeliverySession(HANDLE client) : process(client) {}
  void Close(const RightsEntry& entry) {
    ImportedSocket pin;
    if (entry.kind == wire::kSocketFileDescription && entry.shared) {
      ImportSocket(process, reinterpret_cast<uintptr_t>(entry.handle),
                   reinterpret_cast<uintptr_t>(entry.shared), entry.metadata, &pin);
    }
    if (entry.handle) DuplicateHandle(process, entry.handle, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    if (entry.kind == wire::kSocketFileDescription && entry.shared && entry.metadata) {
      DuplicateHandle(process, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.metadata)),
                      nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    }
    // DUPLICATE_CLOSE_SOURCE closes the remote source even when its return
    // status reports an error. Unlike local CloseHandle failures, these
    // numeric staging values must never be enqueued for another close.
    if (entry.shared) DuplicateHandle(process, entry.shared, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
  }
  uint64_t Begin() { const uint64_t id = ++next; deliveries.emplace(id, std::vector<RightsEntry>{}); return id; }
  bool Finish(uint64_t id) {
    if (id == 0) return true;
    auto found = deliveries.find(id);
    if (found == deliveries.end()) return false;
    for (const auto& entry : found->second) Close(entry);
    deliveries.erase(found);
    return true;
  }
  void Clear() { while (!deliveries.empty()) Finish(deliveries.begin()->first); }
  ~RightsDeliverySession() { Clear(); }
};

struct RightsGroup {
  uint64_t token[2] = {};
  uint64_t queue = 0;  // 0: claimed by token only
  uint64_t position = 0;  // a queued group's: where its bytes begin
  uint64_t length = 0;  // a queued group's: how many bytes were sent with it
  uint64_t sender = 0;  // the depositing connection, whose quota the group counts against
  uint64_t deposit = 0;  // its number among deposits (SweepDeadQueues)
  std::vector<RightsEntry> entries;
};

std::mutex g_rights_lock;
std::map<std::pair<uint64_t, uint64_t>, std::shared_ptr<RightsGroup>> g_rights_groups;
std::map<uint64_t, std::deque<std::shared_ptr<RightsGroup>>> g_rights_queues;
uint32_t g_rights_in_flight = 0;
// Descriptors in flight by sending process (Linux counts them per user,
// unix_inflight): a sender with more than its RLIMIT_NOFILE in flight gets
// ETOOMANYREFS. A process incarnation retains its quota across simultaneous
// sessions and reconnects; disconnect does not release successfully queued
// descriptors. A reused Windows pid belongs to a different incarnation.
std::map<uint64_t, uint64_t> g_rights_sender_in_flight;
uint64_t g_rights_next_sender = 0;
using RightsProcessKey = std::pair<uint32_t, uint64_t>;  // pid, native creation time
struct RightsQuotaOwner { uint64_t id = 0, sessions = 0; };
std::map<RightsProcessKey, RightsQuotaOwner> g_rights_quota_owners;
std::map<uint64_t, RightsProcessKey> g_rights_quota_keys;

// g_rights_lock held. The process key comes from its authenticated pipe and
// the actual opened process object, never a field supplied by a request.
uint64_t AttachRightsQuota(const RightsProcessKey& key) {
  auto found = g_rights_quota_owners.find(key);
  if (found != g_rights_quota_owners.end()) {
    ++found->second.sessions;
    return found->second.id;
  }
  if (g_rights_next_sender == UINT64_MAX) return 0;
  const uint64_t id = ++g_rights_next_sender;
  g_rights_quota_owners.emplace(key, RightsQuotaOwner{id, 1});
  g_rights_quota_keys.emplace(id, key);
  return id;
}

void ForgetUnusedRightsQuota(uint64_t id) {
  const auto key = g_rights_quota_keys.find(id);
  if (key == g_rights_quota_keys.end()) return;
  const auto owner = g_rights_quota_owners.find(key->second);
  if (owner == g_rights_quota_owners.end() || owner->second.sessions != 0) return;
  const auto queued = g_rights_sender_in_flight.find(id);
  if (queued != g_rights_sender_in_flight.end() && queued->second != 0) return;
  if (queued != g_rights_sender_in_flight.end()) g_rights_sender_in_flight.erase(queued);
  g_rights_quota_owners.erase(owner);
  g_rights_quota_keys.erase(key);
}

void DetachRightsQuota(uint64_t id) {
  const auto key = g_rights_quota_keys.find(id);
  if (key == g_rights_quota_keys.end()) return;
  auto owner = g_rights_quota_owners.find(key->second);
  if (owner != g_rights_quota_owners.end() && owner->second.sessions) --owner->second.sessions;
  ForgetUnusedRightsQuota(id);
}

// Each rights connection's process (PROCESS_DUP_HANDLE), by its number, while
// the connection lasts: a sweep reaches the ends it saw there (NamedConnection).
std::map<uint64_t, HANDLE> g_rights_processes;
volatile LONG64* g_rights_doorbell = nullptr;  // wire::kRightsSlots values
// The stream positions section (binder_wire.h): read for `retired`, and
// written when a named connection's slots are allocated.
volatile wire::StreamPositions* g_stream_positions = nullptr;

// A group's descriptors leave the broker (delivered or closed); g_rights_lock held.
void ForgetInFlight(RightsGroup* group) {
  const uint32_t count = static_cast<uint32_t>(group->entries.size());
  g_rights_in_flight -= count;
  auto it = g_rights_sender_in_flight.find(group->sender);
  if (it != g_rights_sender_in_flight.end()) {
    it->second = it->second > count ? it->second - count : 0;
    if (it->second == 0) g_rights_sender_in_flight.erase(it);
  }
  ForgetUnusedRightsQuota(group->sender);
}

// Winsock's own calls, from ws2_32.dll: binderd links gesher-base, whose
// getsockname and getpeername are Linux's, and is built (and compiled into
// host tests) without <winsock2.h>. A SOCKET is a handle; an IPv4 address is
// sockaddr_in's 16 bytes (family, port and address in network order).
struct BrokerInetAddress {
  uint16_t family;
  uint8_t port[2];
  uint8_t address[4];
  uint8_t zero[8];
};
// sockaddr_un: the family and a NUL-terminated path of up to 108 bytes.
struct BrokerUnixAddress {
  uint16_t family;
  char path[108];
};
// WSAPOLLFD.
struct BrokerPollFd {
  uintptr_t fd;
  int16_t events;
  int16_t revents;
};
constexpr int16_t kPollErr = 0x0001;      // POLLERR
constexpr int16_t kPollRdNorm = 0x0100;   // POLLRDNORM
constexpr int16_t kPollWrNorm = 0x0010;   // POLLWRNORM
struct BrokerWinsock {
  int (WINAPI* startup)(WORD, void*) = nullptr;
  int (WINAPI* sockname)(uintptr_t, void*, int*) = nullptr;
  int (WINAPI* peername)(uintptr_t, void*, int*) = nullptr;
  int (WINAPI* getopt)(uintptr_t, int, int, char*, int*) = nullptr;
  int (WINAPI* setopt)(uintptr_t, int, int, const char*, int) = nullptr;
  int (WINAPI* close)(uintptr_t) = nullptr;
  int (WINAPI* poll)(BrokerPollFd*, ULONG, int) = nullptr;
  int (WINAPI* bind)(uintptr_t, const void*, int) = nullptr;
  int (WINAPI* connect)(uintptr_t, const void*, int) = nullptr;
  int (WINAPI* listen)(uintptr_t, int) = nullptr;
  uintptr_t (WINAPI* accept)(uintptr_t, void*, int*) = nullptr;
  int (WINAPI* ioctl)(uintptr_t, long, unsigned long*) = nullptr;
  int (WINAPI* error)() = nullptr;
};

const BrokerWinsock& Winsock() {
  static const BrokerWinsock api = [] {
    BrokerWinsock w;
    HMODULE module = LoadLibraryW(L"ws2_32.dll");
    if (module == nullptr) return w;
    w.startup = reinterpret_cast<decltype(w.startup)>(
        reinterpret_cast<void*>(GetProcAddress(module, "WSAStartup")));
    w.sockname = reinterpret_cast<decltype(w.sockname)>(
        reinterpret_cast<void*>(GetProcAddress(module, "getsockname")));
    w.peername = reinterpret_cast<decltype(w.peername)>(
        reinterpret_cast<void*>(GetProcAddress(module, "getpeername")));
    w.getopt = reinterpret_cast<decltype(w.getopt)>(
        reinterpret_cast<void*>(GetProcAddress(module, "getsockopt")));
    w.setopt = reinterpret_cast<decltype(w.setopt)>(
        reinterpret_cast<void*>(GetProcAddress(module, "setsockopt")));
    w.close = reinterpret_cast<decltype(w.close)>(
        reinterpret_cast<void*>(GetProcAddress(module, "closesocket")));
    w.poll = reinterpret_cast<decltype(w.poll)>(
        reinterpret_cast<void*>(GetProcAddress(module, "WSAPoll")));
    w.bind = reinterpret_cast<decltype(w.bind)>(reinterpret_cast<void*>(GetProcAddress(module, "bind")));
    w.connect = reinterpret_cast<decltype(w.connect)>(reinterpret_cast<void*>(GetProcAddress(module, "connect")));
    w.listen = reinterpret_cast<decltype(w.listen)>(reinterpret_cast<void*>(GetProcAddress(module, "listen")));
    w.accept = reinterpret_cast<decltype(w.accept)>(reinterpret_cast<void*>(GetProcAddress(module, "accept")));
    w.ioctl = reinterpret_cast<decltype(w.ioctl)>(reinterpret_cast<void*>(GetProcAddress(module, "ioctlsocket")));
    w.error = reinterpret_cast<decltype(w.error)>(reinterpret_cast<void*>(GetProcAddress(module, "WSAGetLastError")));
    alignas(8) uint8_t data[1024] = {};  // WSADATA is smaller
    if (w.startup == nullptr || w.sockname == nullptr || w.peername == nullptr ||
        w.getopt == nullptr || w.setopt == nullptr || w.close == nullptr || w.poll == nullptr ||
        w.bind == nullptr || w.connect == nullptr || w.listen == nullptr || w.accept == nullptr ||
        w.ioctl == nullptr || w.error == nullptr ||
        w.startup(MAKEWORD(2, 2), data) != 0) {
      Log("rights: Winsock unavailable; stream connections carry no descriptors");
      w.sockname = nullptr;
    }
    return w;
  }();
  return api;
}

bool CloseNativeSocket(HANDLE native) {
  const BrokerWinsock& api = Winsock();
  return !native || (api.close && api.close(reinterpret_cast<uintptr_t>(native)) == 0);
}

int32_t SocketError(int error) {
  switch (error) {
    case 0: return 0;
    case 10004: return -EINTR;
    case 10009: return -EBADF;
    case 10013: return -EACCES;
    case 10014: return -EFAULT;
    case 10022: return -EINVAL;
    case 10024: return -EMFILE;
    case 10035: return -EAGAIN;
    case 10036: return -EINPROGRESS;
    case 10037: return -EALREADY;
    case 10038: return -ENOTSOCK;
    case 10045: return -EOPNOTSUPP;
    case 10048: return -EADDRINUSE;
    case 10049: return -EADDRNOTAVAIL;
    case 10053: return -ECONNABORTED;
    case 10054: return -ECONNRESET;
    case 10055: return -ENOBUFS;
    case 10056: return -EISCONN;
    case 10057: return -ENOTCONN;
    case 10058: return -EPIPE;
    case 10060: return -ETIMEDOUT;
    case 10061: return -ECONNREFUSED;
    default: return -EIO;
  }
}

bool NativeNonblocking(HANDLE native) {
  unsigned long one = 1;
  return Winsock().ioctl(reinterpret_cast<uintptr_t>(native), static_cast<long>(0x8004667e), &one) == 0;
}

constexpr int kSolSocket = 0xffff, kSoLinger = 0x0080;
struct BrokerLinger {
  uint16_t onoff, seconds;
};

// Is SO_LINGER on for the broker's copy `s` of a socket?
bool Lingers(uintptr_t s) {
  BrokerLinger linger = {1, 0};
  int linger_len = sizeof(linger);
  return Winsock().getopt(s, kSolSocket, kSoLinger, reinterpret_cast<char*>(&linger), &linger_len) != 0 ||
         linger.onoff != 0;
}

// Does the caller's `handle` name an end of the loopback TCP or UDP connection
// between ports `local` (that end's) and `peer`? The broker duplicates it and
// asks Winsock: a process that holds no end of a connection cannot deposit
// into or take from its queue. 0 if it does, else the status to answer:
// -EPERM, or -EOPNOTSUPP when the broker has no Winsock (it then queues no
// stream descriptors at all, so none can wait for a check it cannot make).
int32_t CheckPairEnd(HANDLE client, uint64_t handle, uint16_t local, uint16_t peer,
                     int expected_type = 0) {
  const BrokerWinsock& api = Winsock();
  if (api.sockname == nullptr) return -EOPNOTSUPP;
  if (handle == 0 || handle > UINTPTR_MAX) return -EPERM;
  HANDLE own = nullptr;
  if (!DuplicateHandle(client, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)),
                       GetCurrentProcess(), &own, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
    return -EPERM;
  }
  const uintptr_t s = reinterpret_cast<uintptr_t>(own);
  BrokerInetAddress self = {}, other = {};
  int self_len = sizeof(self), other_len = sizeof(other);
  int type = 0, type_length = sizeof(type);
  const bool typed = api.getopt(s, kSolSocket, 0x1008, reinterpret_cast<char*>(&type), &type_length) == 0 &&
                     type_length == sizeof(type) && (type == 1 || type == 2);
  const bool named = typed && (!expected_type || type == expected_type) &&
                     api.sockname(s, &self, &self_len) == 0 && api.peername(s, &other, &other_len) == 0;
  // The copy goes with closesocket, so that Winsock forgets the handle it
  // just learned; only this handle closes. A socket with SO_LINGER on would
  // linger, or reset the connection (linger 0), in that closesocket even
  // with other handles open. Gesher keeps an AF_UNIX pair's SO_LINGER in its
  // description, never on the native socket (socket.cc), so normalize an
  // unexpected native linger before closing the copy. SO_LINGER is only
  // supported by reliable connection-oriented protocols; native UDP must
  // not be rejected for refusing it. Only an independently verified native
  // datagram bypasses this cleanup, never the caller's expected type.
  bool lingers = (!typed || type != 2) && Lingers(s);
  if (lingers) {
    const BrokerLinger off = {0, 0};
    lingers = api.setopt(s, kSolSocket, kSoLinger, reinterpret_cast<const char*>(&off), sizeof(off)) != 0;
  }
  // Only if linger could not be turned off: the plain handle (Winsock keeps
  // its record of the value; nothing it records is trusted past this call).
  if (lingers || api.close(s) != 0) CloseHandle(own);
  if (lingers) return -EPERM;
  constexpr uint16_t kInet = 2;  // AF_INET
  const uint8_t loopback[4] = {127, 0, 0, 1};
  auto port = [](const BrokerInetAddress& a) { return static_cast<uint16_t>(a.port[0] << 8 | a.port[1]); };
  const bool holds = named && self_len >= 8 && other_len >= 8 && self.family == kInet &&
                     other.family == kInet && port(self) == local && port(other) == peer &&
                     memcmp(self.address, loopback, 4) == 0 && memcmp(other.address, loopback, 4) == 0;
  return holds ? 0 : -EPERM;
}

// --- named connections (binder_wire.h's kRightsNamed) ----------------------------
//
// A Gesher client binds a hidden name (g_hidden_prefix and random digits)
// before it connects to a pathname, so a named AF_UNIX stream connection has
// a name at both ends: the client end's own (getsockname) and the server
// end's peer (getpeername). The broker gives the connection's ends two slots
// of its own (positions, doorbell, queue keys), keyed by that name, until
// both ends retire. The hidden name's file stays while the connection is
// known, so no other socket can bind the name and pass for one of its ends;
// the broker removes it with the connection.

// The prefix of hidden names (ASCII; empty: no named connections).
std::string g_hidden_prefix;

struct NamedConnection {
  std::string hidden;  // the client end's hidden name
  std::string server;  // the name the client connected to
  std::string client_server;  // native peer name if the listener was renamed
  uint32_t slot[2] = {};  // [0] the client end's, [1] the server end's
  bool retired[2] = {};
  uint64_t records_sent[2] = {}, records_received[2] = {};
  std::shared_ptr<SocketObserver> endpoint[2];
  socket_shared::Identity identity{}, listener{};
  uint16_t ports[2] = {};
  bool pair = false, datagram = false, seqpacket = false;
  // Recent holders of each end the broker saw (rights connection, handle):
  // how a sweep reaches an end to ask about its peer (SweepDeadQueues).
  std::vector<std::pair<uint64_t, uint64_t>> holders[2];
};
std::map<std::string, std::shared_ptr<NamedConnection>> g_named;  // by hidden name
std::map<uint32_t, std::shared_ptr<NamedConnection>> g_named_slots;  // by either slot
std::map<socket_shared::Identity, std::shared_ptr<NamedConnection>> g_endpoint_connections;
uint32_t g_named_cursor = 0;  // the next pair of slots to try
socket_shared::Identity g_socket_broker{};

bool NewIdentity(socket_shared::Identity* identity) {
  return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(identity),
                                       sizeof(*identity), BCRYPT_USE_SYSTEM_PREFERRED_RNG)) &&
         !identity->Empty();
}

std::shared_ptr<NamedConnection> AllocateConnection() {
  if (!g_stream_positions) return nullptr;
  constexpr uint32_t pairs = wire::kNamedSlots / 2;
  for (uint32_t i = 0; i < pairs; ++i) {
    const uint32_t candidate = (g_named_cursor + i) % pairs;
    const uint32_t first = wire::kNamedSlotBase + 2 * candidate;
    if (g_named_slots.count(first)) continue;
    auto connection = std::make_shared<NamedConnection>();
    if (!NewIdentity(&connection->identity)) return nullptr;
    connection->slot[0] = first;
    connection->slot[1] = first + 1;
    for (uint32_t slot : connection->slot) {
      auto& position = g_stream_positions[slot];
      InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&position.sent), 0);
      InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&position.received), 0);
      InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&position.retired), 0);
      g_named_slots.emplace(slot, connection);
    }
    g_named_cursor = (candidate + 1) % pairs;
    return connection;
  }
  return nullptr;
}

void PublishEndpoint(const std::shared_ptr<NamedConnection>& connection, int side,
                     const std::shared_ptr<SocketObserver>& observer, socket_shared::Role role,
                     socket_shared::Phase phase = socket_shared::Phase::kConnected) {
  connection->endpoint[side] = observer;
  g_endpoint_connections[observer->view->Id()] = connection;
  auto* state = observer->view->Data();
  state->broker = g_socket_broker;
  state->connection = connection->identity;
  state->listener = connection->listener;
  socket_shared::Write(&state->slots,
                       static_cast<uint64_t>(connection->slot[side]) << 32 | connection->slot[1 - side]);
  socket_shared::Write(&state->sent, 0);
  socket_shared::Write(&state->received, 0);
  socket_shared::Write(&state->doorbell, 0);
  socket_shared::Write(&state->role, static_cast<uint64_t>(role));
  socket_shared::Write(&state->phase, static_cast<uint64_t>(phase));
  observer->view->ChangeFlags(0, socket_shared::kNativeNonblocking |
                                 (connection->pair ? 0 : socket_shared::kNamedStream));
}

bool IsHiddenName(const std::string& name) {
  const size_t prefix = g_hidden_prefix.size();
  if (prefix == 0 || name.size() != prefix + wire::kHiddenNameDigits ||
      name.compare(0, prefix, g_hidden_prefix) != 0) {
    return false;
  }
  for (size_t i = prefix; i < name.size(); ++i) {
    const char c = name[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

// Is the broker's `copy` the last handle of its object? Unknown is no.
bool LastHandle(HANDLE copy) {
  struct BasicInformation {
    ULONG attributes;
    ACCESS_MASK granted_access;
    ULONG handle_count, pointer_count;
    ULONG reserved[10];
  } information{};
  using Query = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
  static const auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject")));
  ULONG length = 0;
  return query != nullptr &&
         query(copy, 0 /* ObjectBasicInformation */, &information, sizeof(information), &length) >= 0 &&
         information.handle_count == 1;
}

// The caller's `handle` of an end of a named connection: which end (0 the
// client's, 1 the server's), the connection's hidden name and the server's
// name. With `revents`, also what WSAPoll reports for the end (POLLERR once
// its peer closed with bytes unread, which Windows reports as a reset).
// 0, or -EPERM (not a socket of the caller's), -EOPNOTSUPP (not an end of a
// connection whose client bound a hidden name, or no Winsock). With
// `orphaned`, also whether the broker's copy was the end's last handle: its
// holders closed it while a sweep asked about it, and none retired it (each
// saw the broker's copy open), so the sweep does.
int32_t ReadNamedEnd(HANDLE process, uint64_t handle, int* side, std::string* hidden,
                     std::string* server, int16_t* revents = nullptr, bool* orphaned = nullptr) {
  const BrokerWinsock& api = Winsock();
  if (api.sockname == nullptr || g_hidden_prefix.empty()) return -EOPNOTSUPP;
  if (handle == 0 || handle > UINTPTR_MAX) return -EPERM;
  HANDLE own = nullptr;
  if (!DuplicateHandle(process, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)),
                       GetCurrentProcess(), &own, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
    return -EPERM;
  }
  const uintptr_t s = reinterpret_cast<uintptr_t>(own);
  BrokerUnixAddress self = {}, other = {};
  int self_len = sizeof(self), other_len = sizeof(other);
  constexpr uint16_t kUnix = 1;  // AF_UNIX
  const bool named = api.sockname(s, &self, &self_len) == 0 && api.peername(s, &other, &other_len) == 0 &&
                     self.family == kUnix && other.family == kUnix;
  if (named && revents != nullptr) {
    BrokerPollFd poll = {s, static_cast<int16_t>(kPollRdNorm | kPollWrNorm), 0};
    *revents = api.poll(&poll, 1, 0) >= 0 ? poll.revents : 0;
  }
  if (orphaned != nullptr) *orphaned = named && LastHandle(own);
  // As for a pair (CheckPairEnd): Gesher keeps a named stream end's SO_LINGER
  // in its description, never on the native socket (socket.cc), so an end
  // with linger on is not one; its linger is turned off before the copy
  // closes, so that closesocket neither lingers nor resets the connection.
  bool lingers = Lingers(s);
  if (lingers) {
    const BrokerLinger off = {0, 0};
    lingers = api.setopt(s, kSolSocket, kSoLinger, reinterpret_cast<const char*>(&off), sizeof(off)) != 0;
    if (!lingers) {
      if (api.close(s) != 0) CloseHandle(own);
      return -EPERM;
    }
  }
  if (lingers || api.close(s) != 0) CloseHandle(own);
  if (lingers) return -EPERM;
  if (!named) return -EOPNOTSUPP;
  self.path[sizeof(self.path) - 1] = other.path[sizeof(other.path) - 1] = '\0';
  const std::string mine(self.path), theirs(other.path);
  const bool client = IsHiddenName(mine), accepted = IsHiddenName(theirs);
  if (client == accepted) return -EOPNOTSUPP;
  *side = client ? 0 : 1;
  *hidden = client ? mine : theirs;
  *server = client ? theirs : mine;
  return 0;
}

// Notes a holder of `connection`'s end `side`; g_rights_lock held.
void NoteHolder(NamedConnection* connection, int side, uint64_t sender, uint64_t handle) {
  auto& holders = connection->holders[side];
  const std::pair<uint64_t, uint64_t> holder{sender, handle};
  holders.erase(std::remove(holders.begin(), holders.end(), holder), holders.end());
  holders.push_back(holder);
  if (holders.size() > 4) holders.erase(holders.begin());
}

// Is the caller's `handle` the end at slot `local` of the named connection
// whose other end is at `peer`? As CheckPairEnd, plus -EPIPE when no such
// connection is known any more. With `revents`, WSAPoll's report for the end.
int32_t CheckNamedEnd(HANDLE client, uint64_t sender, uint64_t handle, uint32_t local, uint32_t peer,
                      int16_t* revents = nullptr) {
  int side;
  std::string hidden, server;
  if (const int32_t status = ReadNamedEnd(client, handle, &side, &hidden, &server, revents); status != 0) {
    return status == -EOPNOTSUPP ? -EPERM : status;
  }
  std::lock_guard<std::mutex> lock(g_rights_lock);
  auto it = g_named_slots.find(local);
  if (it == g_named_slots.end()) return -EPIPE;
  NamedConnection* connection = it->second.get();
  const std::string& server_name = side == 0 && !connection->client_server.empty()
      ? connection->client_server : connection->server;
  if (connection->hidden != hidden || server_name != server || connection->slot[side] != local ||
      connection->slot[1 - side] != peer) {
    return -EPERM;
  }
  NoteHolder(connection, side, sender, handle);
  return 0;
}

// Does the caller's `handle` name the end at slot `local` of the stream
// connection whose other end is at `peer` (a pair's loopback ports, or a
// named connection's slots)? 0, or the status to answer.
int32_t CheckStreamEnd(HANDLE client, uint64_t sender, uint64_t handle, uint32_t local, uint32_t peer,
                       int16_t* revents = nullptr) {
  {
    std::shared_ptr<NamedConnection> connection;
    {
      std::lock_guard<std::mutex> lock(g_rights_lock);
      auto known = g_named_slots.find(local);
      if (known != g_named_slots.end() && known->second->pair) connection = known->second;
    }
    if (connection) {
      const int side = connection->slot[0] == local ? 0 : 1;
      if (connection->slot[1 - side] != peer) return -EPERM;
      return CheckPairEnd(client, handle, connection->ports[side], connection->ports[1 - side],
                          connection->datagram && !connection->seqpacket ? 2 : 1);
    }
  }
  if (local < wire::kNamedSlotBase && peer < wire::kNamedSlotBase) {
    return CheckPairEnd(client, handle, static_cast<uint16_t>(local), static_cast<uint16_t>(peer));
  }
  if (local < wire::kNamedSlotBase || peer < wire::kNamedSlotBase || local >= wire::kRightsSlots ||
      peer >= wire::kRightsSlots) {
    return -EPERM;
  }
  return CheckNamedEnd(client, sender, handle, local, peer, revents);
}

void CloseRightsGroup(RightsGroup* group);
void RefreshDoorbell(uint64_t queue);

// The groups waiting in `queue` are closed; g_rights_lock held.
void ReleaseQueue(uint64_t queue) {
  auto it = g_rights_queues.find(queue);
  if (it == g_rights_queues.end()) return;
  for (const auto& group : it->second) {
    g_rights_groups.erase({group->token[0], group->token[1]});
    CloseRightsGroup(group.get());
  }
  g_rights_queues.erase(it);
  RefreshDoorbell(queue);
}

uint64_t QueueOf(uint32_t receiver, uint32_t sender) { return static_cast<uint64_t>(receiver) << 32 | sender; }

// Both ends of a named connection are gone: its queues, slots and hidden
// name go; g_rights_lock held.
void ForgetNamed(const std::shared_ptr<NamedConnection>& connection) {
  ReleaseQueue(QueueOf(connection->slot[0], connection->slot[1]));
  ReleaseQueue(QueueOf(connection->slot[1], connection->slot[0]));
  g_named_slots.erase(connection->slot[0]);
  g_named_slots.erase(connection->slot[1]);
  if (!connection->hidden.empty()) g_named.erase(connection->hidden);
  for (const auto& endpoint : connection->endpoint) {
    if (endpoint) g_endpoint_connections.erase(endpoint->view->Id());
  }
  if (IsHiddenName(connection->hidden)) DeleteFileA(connection->hidden.c_str());
  TRACE("rights: named connection %s forgotten", connection->hidden.c_str());
}

// An end of a named connection retired (its last handle closed) or was found
// gone; with both ends so, the connection goes. g_rights_lock held.
void RetireNamedEnd(uint32_t slot) {
  auto it = g_named_slots.find(slot);
  if (it == g_named_slots.end()) return;
  const std::shared_ptr<NamedConnection> connection = it->second;
  const int side = connection->slot[0] == slot ? 0 : 1;
  connection->retired[side] = true;
  if (g_stream_positions != nullptr) InterlockedExchange64(
      reinterpret_cast<volatile LONG64*>(&g_stream_positions[slot].retired), 1);
  if (connection->retired[1 - side]) ForgetNamed(connection);
}

// kRightsNamed: the slots of the end the caller's `handle` is.
int32_t NamedSlots(HANDLE client, uint64_t sender, uint64_t handle, uint64_t section,
                   uint64_t gate, uint32_t* local, uint32_t* peer) {
  ImportedSocket imported;
  if (!ImportSocket(client, handle, section, gate, &imported)) return -EPERM;
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    auto found = g_endpoint_connections.find(imported.view->Id());
    if (found == g_endpoint_connections.end()) return -EOPNOTSUPP;
    const auto& connection = found->second;
    const int side = connection->endpoint[0] == imported.observer ? 0 : 1;
    if (connection->endpoint[side] != imported.observer) return -EPERM;
    if (connection->retired[side]) return -EPIPE;
    if (socket_shared::Read(&imported.view->Data()->phase) !=
        static_cast<uint64_t>(socket_shared::Phase::kConnected)) return -EINPROGRESS;
    *local = connection->slot[side];
    *peer = connection->slot[1 - side];
  }
  return CheckStreamEnd(client, sender, handle, *local, *peer);
}

// The broker's prefix of hidden names: %LOCALAPPDATA%\Gesher\u\<the device
// name's hash>-. The names a previous broker of the device left there are
// removed (Gesher's processes and binderd restart together); other devices'
// are not. Empty if the directory cannot be had or a hidden name would not
// fit sun_path.
std::string HiddenPrefix(const std::string& device) {
  char base[MAX_PATH];
  const DWORD length = GetEnvironmentVariableA("LOCALAPPDATA", base, sizeof(base));
  if (length == 0 || length >= sizeof(base)) return {};
  uint32_t hash = 2166136261u;  // FNV-1a
  for (unsigned char c : device) hash = (hash ^ c) * 16777619u;
  char leaf[16];
  snprintf(leaf, sizeof(leaf), "%08x-", hash);
  std::string directory = std::string(base, length) + "\\Gesher";
  CreateDirectoryA(directory.c_str(), nullptr);
  directory += "\\u";
  CreateDirectoryA(directory.c_str(), nullptr);
  const std::string prefix = directory + "\\" + leaf;
  for (unsigned char c : prefix) {
    if (c < 0x20 || c >= 0x7f) return {};
  }
  if (prefix.size() + wire::kHiddenNameDigits >= sizeof(BrokerUnixAddress::path)) return {};
  const DWORD attributes = GetFileAttributesA(directory.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) return {};
  WIN32_FIND_DATAA found;
  HANDLE search = FindFirstFileA((prefix + "*").c_str(), &found);
  if (search != INVALID_HANDLE_VALUE) {
    do {
      const std::string name = directory + "\\" + found.cFileName;
      if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
          name.size() == prefix.size() + wire::kHiddenNameDigits && name.compare(0, prefix.size(), prefix) == 0) {
        DeleteFileA(name.c_str());
      }
    } while (FindNextFileA(search, &found));
    FindClose(search);
  }
  return prefix;
}

struct PendingAccepted {
  SocketHandles handles;
  std::shared_ptr<socket_shared::View> view;
  std::shared_ptr<SocketObserver> observer;
  std::string peer;
  bool byte_pending = false;
  int32_t byte_error = 0;
  socket_shared::Identity byte_client{};
  ~PendingAccepted() { CloseSocketHandles(handles); }
};

// Identity pins are real file handles. Transfer failed closes to the same
// retry owner used for partial socket imports, including short deny-delete pins.
void CloseUnixIdentity(HANDLE file) {
  if (file && file != INVALID_HANDLE_VALUE) CloseSocketHandles({nullptr, file});
}

struct ManagedListener {
  std::shared_ptr<SocketObserver> observer;
  HANDLE native = nullptr, file = INVALID_HANDLE_VALUE;
  std::string file_key, name;
  bool listening = false;
  size_t backlog = 1;
  std::deque<std::shared_ptr<PendingAccepted>> pending;
  ~ManagedListener() {
    if (native) CloseSocketHandles({native});
    CloseUnixIdentity(file);
  }
};

struct ManagedConnect {
  std::shared_ptr<ImportedSocket> operation;
  std::shared_ptr<NamedConnection> connection;
  std::shared_ptr<ManagedListener> listener;
};
std::map<socket_shared::Identity, std::shared_ptr<ManagedListener>> g_socket_listeners;
std::map<std::string, std::shared_ptr<ManagedListener>> g_listener_files;
std::map<socket_shared::Identity, ManagedConnect> g_socket_connects;

class CallerImpersonation {
 public:
  explicit CallerImpersonation(HANDLE pipe) : active_(ImpersonateNamedPipeClient(pipe) != FALSE) {}
  ~CallerImpersonation() { if (active_) RevertToSelf(); }
  bool Active() const { return active_; }
 private:
  bool active_;
};

std::string FileIdentity(HANDLE handle) {
  FILE_ID_INFO identity{};
  if (!GetFileInformationByHandleEx(handle, FileIdInfo, &identity, sizeof(identity))) return {};
  std::string key(reinterpret_cast<const char*>(&identity.VolumeSerialNumber),
                  sizeof(identity.VolumeSerialNumber));
  key.append(reinterpret_cast<const char*>(identity.FileId.Identifier), sizeof(identity.FileId.Identifier));
  return key;
}

HANDLE OpenUnixIdentity(const std::string& path, bool admission = false) {
  if (path.empty() || path.find('\0') != std::string::npos) return INVALID_HANDLE_VALUE;
  const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                                       static_cast<int>(path.size()), nullptr, 0);
  if (!length) return INVALID_HANDLE_VALUE;
  std::wstring wide(length, L'\0');
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                          static_cast<int>(path.size()), wide.data(), length)) return INVALID_HANDLE_VALUE;
  return CreateFileW(wide.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE |
                     (admission ? 0 : FILE_SHARE_DELETE), nullptr, OPEN_EXISTING,
                     FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
}

bool NativeUnixName(HANDLE native, std::string* name, bool peer = false, bool allow_unbound = false) {
  BrokerUnixAddress address{};
  int length = sizeof(address);
  const auto& api = Winsock();
  if ((peer ? api.peername : api.sockname)(reinterpret_cast<uintptr_t>(native), &address, &length) != 0) {
    // Unlike Linux, Winsock returns WSAEINVAL for an unbound local endpoint.
    // Only a caller that already authenticated AF_UNIX may request this case;
    // peer queries and every other native error remain failures.
    if (allow_unbound && !peer && api.error() == 10022 /* WSAEINVAL */) {
      name->clear();
      return true;
    }
    return false;
  }
  if (address.family != 1) return false;
  name->assign(address.path, strnlen(address.path, sizeof(address.path)));
  return true;
}

bool AbsoluteUnixName(const std::string& name) {
  return (name.size() >= 3 && ((name[0] >= 'A' && name[0] <= 'Z') ||
                             (name[0] >= 'a' && name[0] <= 'z')) &&
          name[1] == ':' && (name[2] == '\\' || name[2] == '/')) ||
         (name.size() >= 2 && name[0] == '\\' && name[1] == '\\');
}

// The endpoint gate protects both publication and public name readers.
void PublishUnixName(const std::shared_ptr<socket_shared::View>& view, bool peer,
                      const uint8_t* bytes, size_t length) {
  auto* state = view->Data();
  if (length) memcpy(peer ? state->peer_name : state->local_name, bytes, length);
  socket_shared::Write(peer ? &state->peer_name_size : &state->local_name_size, length + 1);
}

void CopyUnixName(const std::shared_ptr<socket_shared::View>& source, bool source_peer,
                  const std::shared_ptr<socket_shared::View>& target, bool target_peer) {
  const auto* state = source->Data();
  const uint64_t size = socket_shared::Read(source_peer ? &state->peer_name_size : &state->local_name_size);
  if (!size || size > sizeof(state->local_name) + 1) return;
  PublishUnixName(target, target_peer, source_peer ? state->peer_name : state->local_name,
                  static_cast<size_t>(size - 1));
}

int32_t ManagedBind(HANDLE pipe, HANDLE process, uint64_t native, uint64_t section, uint64_t gate,
                    const std::string& actual, const std::vector<uint8_t>& public_name) {
  if (actual.empty() || actual.size() >= sizeof(BrokerUnixAddress::path) ||
      actual.find('\0') != std::string::npos || !AbsoluteUnixName(actual) ||
      public_name.size() < 2 || public_name.size() > sizeof(BrokerUnixAddress::path) ||
      public_name.back() != 0 || memchr(public_name.data(), 0, public_name.size() - 1)) return -EINVAL;
  ImportedSocket imported;
  if (!ImportSocket(process, native, section, gate, &imported)) return -EPERM;
  if (imported.view->Data()->native_family != 1 || imported.view->Data()->native_type != 1)
    return -EOPNOTSUPP;
  CallerImpersonation caller(pipe);
  if (!caller.Active()) return -EACCES;
  socket_shared::Gate endpoint_gate(imported.view, 0);
  if (endpoint_gate.Error() != ERROR_SUCCESS)
    return endpoint_gate.Error() == ERROR_TIMEOUT ? wire::kSocketControlBusy : -EIO;
  std::lock_guard<std::mutex> lock(g_rights_lock);
  if (g_socket_listeners.count(imported.view->Id()) || g_endpoint_connections.count(imported.view->Id()))
    return -EINVAL;
  // The actual native bind checks whether this socket is already bound.
  // Requiring getsockname here would reject every fresh Winsock endpoint.
  auto bound = std::make_shared<ManagedListener>();
  bound->observer = imported.observer;
  bound->name = actual;
  BrokerUnixAddress address{};
  address.family = 1;
  memcpy(address.path, actual.c_str(), actual.size() + 1);
  if (Winsock().bind(reinterpret_cast<uintptr_t>(imported.handles.native), &address,
                     static_cast<int>(2 + actual.size() + 1)) != 0) return SocketError(Winsock().error());
  // Bind, identity capture and canonical publication belong to one broker
  // operation. The delete-sharing handle survives rename/unlink before any
  // later holder calls listen, including a holder in another process/cwd.
  bound->native = imported.handles.native;
  imported.handles.native = nullptr;
  bound->file = OpenUnixIdentity(actual);
  if (bound->file != INVALID_HANDLE_VALUE) bound->file_key = FileIdentity(bound->file);
  g_socket_listeners.emplace(imported.view->Id(), bound);
  PublishUnixName(imported.view, false, public_name.data(), public_name.size());
  auto* state = imported.view->Data();
  state->broker = g_socket_broker;
  socket_shared::Write(&state->role, static_cast<uint64_t>(socket_shared::Role::kBound));
  // A bind-only socket is not a connected managed transport or a listener.
  // Its native protocol owner is internal, just like a later listener owner;
  // the ordinary capability collector releases it at the last external close.
  socket_shared::Write(&state->phase, static_cast<uint64_t>(socket_shared::Phase::kUnmanaged));
  return bound->file_key.empty() ? -EIO : 0;
}

void PublishBacklog(const std::shared_ptr<ManagedListener>& listener) {
  size_t ready = 0;
  for (const auto& accepted : listener->pending) {
    if (accepted->byte_pending) {
      if (accepted->byte_error) ++ready;
      break;
    }
    ++ready;
  }
  socket_shared::Write(&listener->observer->view->Data()->pending_accepts, ready);
}

int32_t ManagedListen(HANDLE pipe, HANDLE process, uint64_t native, uint64_t section, uint64_t gate,
                      int backlog) {
  ImportedSocket imported;
  if (!ImportSocket(process, native, section, gate, &imported)) return -EPERM;
  if (imported.view->Data()->native_family != 1 || imported.view->Data()->native_type != 1)
    return -EOPNOTSUPP;
  CallerImpersonation caller(pipe);
  if (!caller.Active()) return -EACCES;
  std::lock_guard<std::mutex> lock(g_rights_lock);
  socket_shared::Gate endpoint_gate(imported.view, 0);
  if (endpoint_gate.Error() != ERROR_SUCCESS)
    return endpoint_gate.Error() == ERROR_TIMEOUT ? wire::kSocketControlBusy : -EIO;
  auto known = g_socket_listeners.find(imported.view->Id());
  if (g_endpoint_connections.count(imported.view->Id())) return -EINVAL;
  if ((socket_shared::Read(&imported.view->Data()->io_flags) & socket_shared::kByteOnlyConnected) != 0 ||
      (socket_shared::Read(&imported.view->Data()->role) == static_cast<uint64_t>(socket_shared::Role::kBound) &&
       socket_shared::Read(&imported.view->Data()->phase) != static_cast<uint64_t>(socket_shared::Phase::kUnmanaged)))
    return -EINVAL;
  // A pathname cannot reconstruct a bind generation: it may have moved or
  // been replaced since bind. Only the identity captured by kSocketBind may
  // register a managed listener.
  if (known == g_socket_listeners.end()) {
    BrokerUnixAddress address{};
    int length = sizeof(address);
    if (Winsock().sockname(reinterpret_cast<uintptr_t>(imported.handles.native), &address, &length) != 0)
      return SocketError(Winsock().error());
    return address.family == 1 && address.path[0] == 0 ? -EINVAL : -EOPNOTSUPP;
  }
  const auto listener = known->second;
  if (listener->file_key.empty()) return -EIO;
  if (!listener->native) {
    // A native connect attempt released the bind-only protocol owner before
    // falling back. If that attempt failed, the original bound endpoint can
    // still become a listener without reopening its moved/unlinked pathname.
    std::string native_name, peer;
    if (NativeUnixName(imported.handles.native, &peer, true)) return -EINVAL;
    if (!NativeUnixName(imported.handles.native, &native_name) || native_name != listener->name) return -EPERM;
    listener->native = imported.handles.native;
    imported.handles.native = nullptr;
  }
  bool same = false;
  if (imported.handles.native &&
      (socket_shared::SameObject(imported.handles.native, listener->native, &same) != ERROR_SUCCESS || !same))
    return -EPERM;
  if (!NativeNonblocking(listener->native) ||
      Winsock().listen(reinterpret_cast<uintptr_t>(listener->native), backlog) != 0)
    return SocketError(Winsock().error());
  listener->backlog = backlog <= 0 ? 1 : static_cast<size_t>(backlog);
  listener->listening = true;
  g_listener_files.emplace(listener->file_key, listener);
  auto* state = imported.view->Data();
  state->broker = g_socket_broker;
  state->listener = state->endpoint;
  socket_shared::Write(&state->role, static_cast<uint64_t>(socket_shared::Role::kListener));
  socket_shared::Write(&state->phase, static_cast<uint64_t>(socket_shared::Phase::kConnected));
  imported.view->ChangeFlags(0, socket_shared::kNativeNonblocking);
  PublishBacklog(listener);
  return 0;
}

int32_t DrainListener(const std::shared_ptr<ManagedListener>& listener, size_t limit);
#include "socket_bound_connect_broker.inc"

std::shared_ptr<PendingAccepted> NewAccepted(HANDLE native, const std::string& peer,
                                            const std::shared_ptr<ManagedListener>& listener) {
  auto accepted = std::make_shared<PendingAccepted>();
  accepted->handles.native = native;
  if (!NativeNonblocking(native) ||
      socket_shared::View::Create(1, 1, socket_shared::kVirtualLinger | socket_shared::kNativeNonblocking,
                                 &accepted->handles.section, &accepted->view) != ERROR_SUCCESS ||
      !DuplicateHandle(GetCurrentProcess(), accepted->view->GateHandle(), GetCurrentProcess(),
                       &accepted->handles.gate, 0, FALSE, DUPLICATE_SAME_ACCESS)) return nullptr;
  accepted->observer = ObserveSocket(accepted->handles.section, accepted->view);
  if (!accepted->observer) return nullptr;
  accepted->peer = peer;
  auto* state = accepted->view->Data();
  state->broker = g_socket_broker;
  state->listener = listener->observer->view->Id();
  CopyUnixName(listener->observer->view, false, accepted->view, false);
  socket_shared::Write(&state->role, static_cast<uint64_t>(socket_shared::Role::kAccepted));
  socket_shared::Write(&state->phase, static_cast<uint64_t>(socket_shared::Phase::kConnected));
  const auto known = g_named.find(peer);
  if (known != g_named.end()) {
    const auto& connection = known->second;
    if (connection->listener != state->listener || connection->endpoint[1]) return nullptr;
    // Managed clients bind only an internal transport name. Their public
    // sockaddr is unnamed, regardless of native hidden address bytes.
    PublishUnixName(accepted->view, true, nullptr, 0);
    accepted->peer.clear();
    PublishEndpoint(connection, 1, accepted->observer, socket_shared::Role::kAccepted);
    if (connection->endpoint[0]) {
      auto* client = connection->endpoint[0]->view->Data();
      auto attempt = g_socket_connects.find(client->endpoint);
      if (attempt != g_socket_connects.end())
        NativeUnixName(attempt->second.operation->handles.native, &connection->client_server, true);
      socket_shared::Write(&client->connect_error, 0);
      socket_shared::Write(&client->phase, static_cast<uint64_t>(socket_shared::Phase::kConnected));
    }
  } else {
    // A possible bound-client handshake stays private and nonblocking until
    // a full nonce proves its generation. Other native clients remain byte-only.
    if (BoundCandidate(listener, peer)) {
      accepted->byte_pending = true;
      socket_shared::Write(&state->phase, static_cast<uint64_t>(socket_shared::Phase::kPreparing));
    } else NativeAcceptedReady(accepted);
  }
  return accepted;
}

int32_t DrainListener(const std::shared_ptr<ManagedListener>& listener, size_t limit = 64) {
  if (!listener->native || !listener->listening) return -ECONNREFUSED;
  const size_t capacity = BoundProbeCapacity(listener);
  if (listener->pending.size() >= capacity) return -EAGAIN;
  limit = std::min(limit, capacity - listener->pending.size());
  for (size_t i = 0; i < limit; ++i) {
    BrokerUnixAddress address{};
    int length = sizeof(address);
    const uintptr_t native = Winsock().accept(reinterpret_cast<uintptr_t>(listener->native),
                                             &address, &length);
    if (native == UINTPTR_MAX) {
      const int32_t error = SocketError(Winsock().error());
      if (error == -ECONNRESET || error == -ECONNABORTED) continue;
      return error;
    }
    const std::string peer(address.path, strnlen(address.path, sizeof(address.path)));
    auto accepted = NewAccepted(reinterpret_cast<HANDLE>(native), peer, listener);
    if (!accepted) return -ENOMEM;
    listener->pending.push_back(std::move(accepted));
    PublishBacklog(listener);
  }
  return 0;
}

std::string NewManagedName() {
  if (g_hidden_prefix.empty()) return {};
  unsigned char random[wire::kHiddenNameDigits / 2];
  if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
    return {};
  constexpr char digits[] = "0123456789abcdef";
  std::string name = g_hidden_prefix;
  for (unsigned char byte : random) { name += digits[byte >> 4]; name += digits[byte & 15]; }
  return name;
}

void FailedManagedConnect(const std::shared_ptr<NamedConnection>& connection, int32_t status) {
  if (connection->endpoint[0]) {
    auto* state = connection->endpoint[0]->view->Data();
    socket_shared::Write(&state->connect_error, static_cast<uint64_t>(-status));
    socket_shared::Write(&state->phase, static_cast<uint64_t>(socket_shared::Phase::kFailed));
  }
  if (!connection->endpoint[1]) connection->retired[1] = true;
}

int32_t ManagedConnectSocket(HANDLE pipe, HANDLE process, uint64_t native, uint64_t section,
                             uint64_t gate, const std::string& target, bool* managed) {
  *managed = false;
  auto operation = std::make_shared<ImportedSocket>();
  if (!ImportSocket(process, native, section, gate, operation.get())) return -EPERM;
  if (operation->view->Data()->native_family != 1 || operation->view->Data()->native_type != 1 ||
      target.empty() || target.size() >= sizeof(BrokerUnixAddress::path)) return -EOPNOTSUPP;
  if (!AbsoluteUnixName(target) || target.find('\0') != std::string::npos) return -EINVAL;
  const bool prepared = (operation->view->Flags() & socket_shared::kNamedStream) != 0;
  if (prepared) {
    *managed = true;
    const uint64_t phase = socket_shared::Read(&operation->view->Data()->phase);
    if (phase == static_cast<uint64_t>(socket_shared::Phase::kConnected)) return -EISCONN;
    if (phase == static_cast<uint64_t>(socket_shared::Phase::kConnecting)) return -EALREADY;
  }
  CallerImpersonation caller(pipe);
  if (!caller.Active()) return -EACCES;
  // The bound owner's native provider context is authoritative. Caller-side
  // aliases can still cache an unbound Winsock context after broker bind.
  {
    socket_shared::Gate endpoint_gate(operation->view, 0);
    if (endpoint_gate.Error() != ERROR_SUCCESS) {
      *managed = true;
      return endpoint_gate.Error() == ERROR_TIMEOUT ? -EAGAIN : -EIO;
    }
    std::lock_guard<std::mutex> lock(g_rights_lock);
    auto bound = g_socket_listeners.find(operation->view->Id());
    if (bound != g_socket_listeners.end() && !bound->second->listening) {
      *managed = true;
      return BeginBoundConnect(operation, bound->second, target);
    }
  }
  HANDLE identity_file = OpenUnixIdentity(target);
  if (identity_file == INVALID_HANDLE_VALUE) return prepared ? -ECONNABORTED : 0;
  const std::string key = FileIdentity(identity_file);
  CloseUnixIdentity(identity_file);
  std::lock_guard<std::mutex> lock(g_rights_lock);
  socket_shared::Gate client_gate(operation->view, 0);
  if (client_gate.Error() != ERROR_SUCCESS) {
    *managed = true;
    return client_gate.Error() == ERROR_TIMEOUT ? -EAGAIN : -EIO;
  }
  std::string already_connected;
  if (NativeUnixName(operation->handles.native, &already_connected, true)) {
    *managed = true;
    return -EISCONN;
  }
  auto known = g_listener_files.find(key);
  // A failed managed attempt remains natively bound until this socket closes.
  // Never silently expose that hidden address by falling back to an external
  // listener on a later retry; a fresh socket retains ordinary native behavior.
  if (known == g_listener_files.end()) return prepared ? -ECONNABORTED : 0;
  if (g_hidden_prefix.empty() && !prepared) return 0;
  const auto listener = known->second;
  auto* state = operation->view->Data();
  if (g_socket_connects.count(state->endpoint)) { *managed = true; return -EALREADY; }
  std::string self;
  if (!NativeUnixName(operation->handles.native, &self, false, true)) return -EINVAL;
  auto old = g_endpoint_connections.find(state->endpoint);
  // Application-bound clients and native external connections retain their
  // original address and connect in the caller, without hidden-name mutation.
  if (!self.empty() && (old == g_endpoint_connections.end() || old->second->hidden != self)) return 0;
  *managed = true;
  if (socket_shared::Read(&state->phase) == static_cast<uint64_t>(socket_shared::Phase::kConnected))
    return -EISCONN;
  socket_shared::Gate listener_gate(listener->observer->view, 0);
  uint32_t owners = 0;
  if (listener_gate.Error() != ERROR_SUCCESS)
    return listener_gate.Error() == ERROR_TIMEOUT ? -EAGAIN : -EIO;
  if (!listener->native || socket_shared::CapabilityHandleCount(listener->observer->section, &owners) !=
      ERROR_SUCCESS) return -EIO;
  if (owners == 1) return -ECONNREFUSED;
  if (listener->pending.size() >= listener->backlog) return -EAGAIN;
  const int32_t drained = DrainListener(listener);
  if (drained != 0 && drained != -EAGAIN) return drained;
  if (listener->pending.size() >= listener->backlog) return -EAGAIN;
  if (!NativeNonblocking(operation->handles.native)) return SocketError(Winsock().error());
  operation->view->ChangeFlags(0, socket_shared::kNativeNonblocking);
  std::shared_ptr<NamedConnection> connection;
  if (old != g_endpoint_connections.end()) {
    connection = old->second;
    if (connection->endpoint[1] || !connection->retired[1]) return -EALREADY;
    connection->retired[1] = false;
  } else {
    connection = AllocateConnection();
    if (!connection) return -ENOBUFS;
    connection->hidden = NewManagedName();
    if (connection->hidden.empty()) { ForgetNamed(connection); return -EIO; }
    BrokerUnixAddress hidden{};
    hidden.family = 1;
    memcpy(hidden.path, connection->hidden.c_str(), connection->hidden.size() + 1);
    if (Winsock().bind(reinterpret_cast<uintptr_t>(operation->handles.native), &hidden,
                       static_cast<int>(2 + connection->hidden.size() + 1)) != 0) {
      const int32_t error = SocketError(Winsock().error());
      connection->hidden.clear();  // failed bind created no file owned by us
      ForgetNamed(connection);
      return error;
    }
    g_named[connection->hidden] = connection;
  }
  connection->server = listener->name;
  connection->client_server.clear();
  connection->listener = listener->observer->view->Id();
  PublishUnixName(operation->view, false, nullptr, 0);
  CopyUnixName(listener->observer->view, false, operation->view, true);
  PublishEndpoint(connection, 0, operation->observer, socket_shared::Role::kClient,
                   socket_shared::Phase::kPreparing);
  BrokerUnixAddress address{};
  address.family = 1;
  memcpy(address.path, target.c_str(), target.size() + 1);
  // All locks and socket preparation precede this separate short pin. It is
  // released immediately after one nonblocking connect, before any wait or
  // accept. Persistent identity handles always allow unlink/rename.
  HANDLE admission = OpenUnixIdentity(target, true);
  if (admission == INVALID_HANDLE_VALUE) { FailedManagedConnect(connection, -EAGAIN); return -EAGAIN; }
  if (FileIdentity(admission) != listener->file_key) {
    CloseUnixIdentity(admission);
    FailedManagedConnect(connection, -EAGAIN);
    return -EAGAIN;
  }
  const int result = Winsock().connect(reinterpret_cast<uintptr_t>(operation->handles.native), &address,
                                      static_cast<int>(2 + target.size() + 1));
  const int native_error = result == 0 ? 0 : Winsock().error();
  CloseUnixIdentity(admission);
  if (result != 0 && native_error != 10035 && native_error != 10036 && native_error != 10037) {
    const int32_t error = SocketError(native_error);
    FailedManagedConnect(connection, error);
    return error;
  }
  socket_shared::Write(&state->connect_error, 0);
  socket_shared::Write(&state->phase, static_cast<uint64_t>(socket_shared::Phase::kConnecting));
  g_socket_connects.emplace(state->endpoint, ManagedConnect{operation, connection, listener});
  DrainListener(listener);
  if (connection->endpoint[1]) {
    g_socket_connects.erase(state->endpoint);
    return 0;
  }
  return -EINPROGRESS;
}

bool TrackSocketIo(ImportedSocket& socket, const std::shared_ptr<NamedConnection>& connection, int side);

int32_t ManagedPair(HANDLE process, const uint64_t handles[6]) {
  ImportedSocket ends[2];
  for (int i = 0; i < 2; ++i) {
    if (!ImportSocket(process, handles[3 * i], handles[3 * i + 1], handles[3 * i + 2], &ends[i]))
      return -EPERM;
  }
  if (ends[0].view->Id() == ends[1].view->Id()) return -EINVAL;
  const uint64_t pair_flags = socket_shared::kUnixDatagramPair | socket_shared::kUnixStreamPair |
                              socket_shared::kUnixSeqpacketPair;
  const uint64_t kind = ends[0].view->Flags() & pair_flags;
  if (!kind || kind != (ends[1].view->Flags() & pair_flags)) return -EINVAL;
  const bool seqpacket = (kind & socket_shared::kUnixSeqpacketPair) != 0;
  const bool datagram = (kind & socket_shared::kUnixDatagramPair) != 0;
  uint16_t ports[2];
  for (int i = 0; i < 2; ++i) {
    BrokerInetAddress self{};
    int length = sizeof(self);
    if (Winsock().sockname(reinterpret_cast<uintptr_t>(ends[i].handles.native), &self, &length) != 0 ||
        self.family != 2 || self.address[0] != 127 || self.address[1] || self.address[2] ||
        self.address[3] != 1) return -EPERM;
    ports[i] = static_cast<uint16_t>(self.port[0] << 8 | self.port[1]);
  }
  for (int i = 0; i < 2; ++i) {
    const int32_t checked = CheckPairEnd(GetCurrentProcess(),
        reinterpret_cast<uintptr_t>(ends[i].handles.native), ports[i], ports[1 - i],
        datagram && !seqpacket ? 2 : 1);
    if (checked != 0) return checked;
  }
  std::shared_ptr<NamedConnection> connection;
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    socket_shared::Gate first(ends[0].view, 0), second(ends[1].view, 0);
    if (first.Error() != ERROR_SUCCESS || second.Error() != ERROR_SUCCESS) return -EAGAIN;
    auto existing = g_endpoint_connections.find(ends[0].view->Id());
    if (existing != g_endpoint_connections.end()) {
      return existing->second->endpoint[0] == ends[0].observer &&
             existing->second->endpoint[1] == ends[1].observer ? 0 : -EINVAL;
    }
    if (g_endpoint_connections.count(ends[1].view->Id())) return -EINVAL;
    if (!NativeNonblocking(ends[0].handles.native) || !NativeNonblocking(ends[1].handles.native))
      return SocketError(Winsock().error());
    connection = AllocateConnection();
    if (!connection) return -ENOBUFS;
    connection->pair = true;
    connection->datagram = datagram;
    connection->seqpacket = seqpacket;
    for (int i = 0; i < 2; ++i) {
      connection->ports[i] = ports[i];
      PublishEndpoint(connection, i, ends[i].observer,
                       i == 0 ? socket_shared::Role::kClient : socket_shared::Role::kAccepted);
    }
  }
  if (seqpacket && (!TrackSocketIo(ends[0], connection, 0) || !TrackSocketIo(ends[1], connection, 1)))
    return -ENOMEM;
  return 0;
}

int32_t ManagedAccept(HANDLE process, uint64_t native, uint64_t section, uint64_t gate,
                      RightsDeliverySession* deliveries, uint64_t* delivery,
                      SocketHandles* staging, std::string* peer) {
  ImportedSocket imported;
  if (!ImportSocket(process, native, section, gate, &imported)) return -EPERM;
  std::lock_guard<std::mutex> lock(g_rights_lock);
  auto found = g_socket_listeners.find(imported.view->Id());
  if (found == g_socket_listeners.end()) return -EINVAL;
  const auto listener = found->second;
  bool same = false;
  if (!listener->native || socket_shared::SameObject(imported.handles.native, listener->native, &same) !=
      ERROR_SUCCESS || !same) return -EPERM;
  socket_shared::Gate listener_gate(imported.view, 0);
  if (listener_gate.Error() != ERROR_SUCCESS)
    return listener_gate.Error() == ERROR_TIMEOUT ? -EAGAIN : -EIO;
  ClassifyBoundListener(listener);
  if (listener->pending.empty() || listener->pending.front()->byte_pending) {
    const int32_t drained = DrainListener(listener, kBoundConnectProbeAllowance);
    ClassifyBoundListener(listener);
    if (listener->pending.empty()) return drained != 0 ? drained : -EAGAIN;
  }
  if (listener->pending.front()->byte_pending)
    return listener->pending.front()->byte_error ? listener->pending.front()->byte_error : -EAGAIN;
  const auto accepted = listener->pending.front();
  if (!ExportSocket(process, accepted->handles, staging)) return -EMFILE;
  *delivery = deliveries->Begin();
  deliveries->deliveries[*delivery].push_back({staging->native, reinterpret_cast<uintptr_t>(staging->gate),
                                              staging->section, wire::kSocketFileDescription,
                                              accepted->view->Id()});
  *peer = accepted->peer;
  listener->pending.pop_front();
  PublishBacklog(listener);
  return 0;
}

bool ProgressManagedConnects(std::vector<std::shared_ptr<ImportedSocket>>* release) {
  bool changed = ProgressBoundConnects(release);
  std::set<socket_shared::Identity> drained;
  for (auto it = g_socket_connects.begin(); it != g_socket_connects.end();) {
    auto& attempt = it->second;
    if (!attempt.listener->native) {
      FailedManagedConnect(attempt.connection, -ECONNREFUSED);
      release->push_back(std::move(attempt.operation));
      it = g_socket_connects.erase(it);
      changed = true;
      continue;
    }
    if (drained.insert(attempt.listener->observer->view->Id()).second) {
      socket_shared::Gate gate(attempt.listener->observer->view, 0);
      if (gate.Error() == ERROR_SUCCESS) DrainListener(attempt.listener);
    }
    if (attempt.connection->endpoint[1]) {
      release->push_back(std::move(attempt.operation));
      it = g_socket_connects.erase(it);
      changed = true;
      continue;
    }
    BrokerPollFd poll{reinterpret_cast<uintptr_t>(attempt.operation->handles.native),
                      static_cast<int16_t>(kPollWrNorm | kPollRdNorm), 0};
    if (Winsock().poll(&poll, 1, 0) > 0 && (poll.revents & (kPollErr | 2)) != 0) {
      int error = 0, length = sizeof(error);
      if (Winsock().getopt(poll.fd, kSolSocket, 0x1007 /* SO_ERROR */,
                           reinterpret_cast<char*>(&error), &length) == 0 && error != 0) {
        FailedManagedConnect(attempt.connection, SocketError(error));
        release->push_back(std::move(attempt.operation));
        it = g_socket_connects.erase(it);
        changed = true;
        continue;
      }
    }
    ++it;
  }
  return changed;
}

void DetachQueue(uint64_t queue, std::vector<RightsEntry>* close) {
  auto found = g_rights_queues.find(queue);
  if (found == g_rights_queues.end()) return;
  for (auto& group : found->second) {
    g_rights_groups.erase({group->token[0], group->token[1]});
    ForgetInFlight(group.get());
    close->insert(close->end(), group->entries.begin(), group->entries.end());
    group->entries.clear();
  }
  g_rights_queues.erase(found);
  RefreshDoorbell(queue);
}

std::mutex g_socket_reaper_lock;
void PumpSocketIo();
void RetireSocketIo(const socket_shared::Identity& endpoint);
// All changes to protocol-owned capabilities/edges use g_rights_lock.
std::map<socket_shared::Identity, uint32_t> g_socket_io_internal;
std::map<socket_shared::Identity, std::vector<socket_shared::Identity>> g_socket_io_edges;

// Canonical ownership graph. Broker queue capabilities are edges, not roots:
// an unread queue retaining its own receiver must not keep that endpoint alive.
// A pending accepted endpoint is reachable only through its live listener.
// Temporary operations and staged replies are explicit roots until completed.
void ReapSocketLifetimes() {
  std::lock_guard<std::mutex> serial(g_socket_reaper_lock);
  for (;;) {
    struct Node : gesher::socket_lifetime::Node {
      std::shared_ptr<SocketObserver> observer;
    };
    std::map<socket_shared::Identity, Node> nodes;
    std::vector<RightsEntry> closing;
    std::vector<SocketHandles> sockets;
    std::vector<std::shared_ptr<PendingAccepted>> pending;
    std::vector<std::shared_ptr<ManagedListener>> listeners;
    std::vector<std::shared_ptr<ImportedSocket>> operations;
    std::vector<std::string> names;
    std::vector<socket_shared::Identity> retire_io;
    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(g_rights_lock);
      changed = ProgressManagedConnects(&operations);
      {
        std::lock_guard<std::mutex> observers(g_socket_observers_lock);
        for (const auto& [id, observer] : g_socket_observers) {
          Node node;
          node.observer = observer;
          nodes.emplace(id, std::move(node));
        }
      }
      for (const auto& [queue, groups] : g_rights_queues) {
        auto connection = g_named_slots.find(static_cast<uint32_t>(queue >> 32));
        if (connection == g_named_slots.end()) continue;
        const int side = connection->second->slot[0] == static_cast<uint32_t>(queue >> 32) ? 0 : 1;
        const auto receiver = connection->second->endpoint[side];
        if (!receiver) continue;
        auto parent = nodes.find(receiver->view->Id());
        if (parent == nodes.end()) continue;
        for (const auto& group : groups) for (const auto& entry : group->entries) {
          auto child = nodes.find(entry.endpoint);
          if (child == nodes.end()) continue;
          ++child->second.internal;
          parent->second.edges.push_back(child->first);
        }
      }
      for (const auto& [id, listener] : g_socket_listeners) {
        auto parent = nodes.find(id);
        if (parent == nodes.end()) continue;
        for (const auto& accepted : listener->pending) {
          auto child = nodes.find(accepted->view->Id());
          if (child == nodes.end()) continue;
          ++child->second.internal;
          parent->second.edges.push_back(child->first);
        }
      }
      // A broker-owned asynchronous connect is not a live application alias.
      // The caller's transport pin is a separate capability until its RPC
      // finishes; only a genuinely retained caller or transfer roots it.
      for (const auto& [id, attempt] : g_socket_connects) {
        auto found = nodes.find(id);
        if (found != nodes.end() && attempt.operation->handles.section) ++found->second.internal;
      }
      for (const auto& [id, attempt] : g_bound_connects) {
        auto found = nodes.find(id);
        if (found != nodes.end() && attempt->operation->handles.section) ++found->second.internal;
      }
      for (const auto& [id, count] : g_socket_io_internal) {
        auto found = nodes.find(id);
        if (found != nodes.end()) found->second.internal += count;
      }
      for (const auto& [id, edges] : g_socket_io_edges) {
        auto found = nodes.find(id);
        if (found == nodes.end()) continue;
        for (const auto& child : edges) if (nodes.count(child)) found->second.edges.push_back(child);
      }
      for (auto& [id, node] : nodes) {
        socket_shared::Gate gate(node.observer->view, 0);
        uint32_t handles = 0;
        // Busy/unknown snapshots are roots. A skipped inspection must never
        // turn an active operation or uncertain handle into last-close.
        node.known = gate.Error() == ERROR_SUCCESS &&
            socket_shared::CapabilityHandleCount(node.observer->section, &handles) == ERROR_SUCCESS;
        node.handles = handles;
      }
      gesher::socket_lifetime::Trace(&nodes);
      for (const auto& [id, node] : nodes) {
        if (node.reachable) continue;
        if (g_socket_io_internal.count(id)) retire_io.push_back(id);
        socket_shared::Write(&node.observer->view->Data()->phase,
                             static_cast<uint64_t>(socket_shared::Phase::kRetired));
        auto bound_connecting = g_bound_connects.find(id);
        if (bound_connecting != g_bound_connects.end()) {
          const auto attempt = bound_connecting->second;
          socket_shared::Gate gate(attempt->operation->view, 0);
          if (gate.Error() != ERROR_SUCCESS) continue;
          if (!attempt->complete) {
            FailBoundConnect(attempt, -ECONNABORTED);
            if (!AbortBoundConnect(attempt)) continue;
          }
          operations.push_back(std::move(attempt->operation));
          g_bound_connects.erase(bound_connecting);
          changed = true;
        }
        auto connecting = g_socket_connects.find(id);
        if (connecting != g_socket_connects.end()) {
          const auto connection = connecting->second.connection;
          // Managed I/O cannot run before the actual accepted endpoint is
          // published. No payload or descriptors can be stranded in this
          // absent server reservation. A native EOF later accepted from the
          // original listener is an ordinary unmanaged accepted endpoint.
          if (!connection->endpoint[1]) {
            connection->retired[1] = true;
            InterlockedExchange64(reinterpret_cast<volatile LONG64*>(
                &g_stream_positions[connection->slot[1]].retired), 1);
          }
          operations.push_back(std::move(connecting->second.operation));
          g_socket_connects.erase(connecting);
          changed = true;
        }
        auto listener = g_socket_listeners.find(id);
        if (listener != g_socket_listeners.end()) {
          const auto value = listener->second;
          if (value->native) {
            HANDLE capability = nullptr, gate = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), value->observer->section, GetCurrentProcess(),
                                 &capability, 0, FALSE, DUPLICATE_SAME_ACCESS) ||
                !DuplicateHandle(GetCurrentProcess(), value->observer->view->GateHandle(), GetCurrentProcess(),
                                 &gate, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
              CloseSocketHandles({nullptr, capability, gate});
              continue;
            }
            sockets.push_back({value->native, capability, gate});
            value->native = nullptr;
          }
          while (!value->pending.empty()) {
            pending.push_back(std::move(value->pending.front()));
            value->pending.pop_front();
          }
          PublishBacklog(value);
          g_listener_files.erase(value->file_key);
          listeners.push_back(value);
          g_socket_listeners.erase(listener);
          changed = true;
        }
        auto endpoint = g_endpoint_connections.find(id);
        if (endpoint != g_endpoint_connections.end()) {
          const auto connection = endpoint->second;
          const int side = connection->endpoint[0] == node.observer ? 0 : 1;
          if (connection->endpoint[side] == node.observer && !connection->retired[side]) {
            connection->retired[side] = true;
            InterlockedExchange64(reinterpret_cast<volatile LONG64*>(
                &g_stream_positions[connection->slot[side]].retired), 1);
            DetachQueue(QueueOf(connection->slot[side], connection->slot[1 - side]), &closing);
            changed = true;
          }
        }
      }
      std::set<std::shared_ptr<NamedConnection>> connections;
      for (const auto& [slot, connection] : g_named_slots) connections.insert(connection);
      for (const auto& connection : connections) {
        if (!connection->retired[0] || !connection->retired[1]) continue;
        bool protocol_owns = false;
        for (const auto& endpoint : connection->endpoint)
          protocol_owns = protocol_owns || (endpoint && g_socket_io_internal.count(endpoint->view->Id()));
        if (protocol_owns) continue;
        for (int side = 0; side < 2; ++side) {
          DetachQueue(QueueOf(connection->slot[side], connection->slot[1 - side]), &closing);
          g_named_slots.erase(connection->slot[side]);
          if (connection->endpoint[side]) g_endpoint_connections.erase(connection->endpoint[side]->view->Id());
        }
        if (!connection->hidden.empty()) { g_named.erase(connection->hidden); names.push_back(connection->hidden); }
        changed = true;
      }
      {
        std::lock_guard<std::mutex> observers(g_socket_observers_lock);
        for (const auto& [id, node] : nodes) {
          if (node.reachable || g_socket_listeners.count(id) || g_endpoint_connections.count(id) ||
              g_socket_connects.count(id) || g_bound_connects.count(id) || g_socket_io_internal.count(id)) continue;
          auto current = g_socket_observers.find(id);
          if (current != g_socket_observers.end() && current->second == node.observer) {
            g_socket_observers.erase(current);
            changed = true;
          }
        }
      }
    }
    // Closing native handles can release other capabilities; do it outside
    // registry locks, then take another identity-checked ownership snapshot.
    for (const auto& id : retire_io) RetireSocketIo(id);
    for (const auto& entry : closing) CloseRightsEntry(entry);
    pending.clear();
    operations.clear();
    for (const auto& socket : sockets) CloseSocketHandles(socket);
    listeners.clear();
    for (const auto& name : names) if (IsHiddenName(name)) DeleteFileA(name.c_str());
    nodes.clear();
    if (!changed) break;
  }
  RetryQuarantinedSocketHandles();
}

void SocketLifetimeThread() {
  for (;;) { Sleep(100); ReapSocketLifetimes(); PumpSocketIo(); ReapSocketLifetimes(); }
}

// The connections of the loopback TCP table (iphlpapi's GetTcpTable, resolved
// at run time as Winsock is): MIB_TCPROW, ports in network order.
struct BrokerTcpRow {
  DWORD state, local_address, local_port, remote_address, remote_port;
};
using GetTcpTableFn = DWORD(WINAPI*)(void*, ULONG*, BOOL);

GetTcpTableFn TcpTable() {
  static const GetTcpTableFn fn = [] {
    HMODULE module = LoadLibraryW(L"iphlpapi.dll");
    return module != nullptr ? reinterpret_cast<GetTcpTableFn>(
                                   reinterpret_cast<void*>(GetProcAddress(module, "GetTcpTable")))
                             : nullptr;
  }();
  return fn;
}

// Every deposit is numbered; a sweep releases only groups numbered before
// its table snapshot began (g_rights_lock held for both).
uint64_t g_rights_deposits = 0;
ULONGLONG g_rights_last_sweep = 0;  // GetTickCount64 when the last sweep began
// A sweep that could not run or decide (SweepDeadQueues) is due again; the
// retry thread runs it once a second until it completes (g_rights_lock).
bool g_sweep_pending = false;
bool g_sweep_thread = false;

// Why a sweep runs: a rights connection ended (at most once a second), a
// sender went over its quota (at most every 100 ms), or a retry.
enum class SweepCause { kConnectionEnd, kQuota, kRetry };
void SweepDeadQueues(SweepCause cause);

// Runs a pending sweep once a second until one completes (at most 30 tries
// per start; the next trigger starts it again).
void SweepRetryThread() {
  for (int attempt = 0; attempt < 30; ++attempt) {
    ULONGLONG wait;
    {
      std::lock_guard<std::mutex> lock(g_rights_lock);
      const ULONGLONG now = GetTickCount64();
      wait = now - g_rights_last_sweep < 1000 ? 1000 - (now - g_rights_last_sweep) : 0;
    }
    Sleep(static_cast<DWORD>(wait) + 20);
    {
      std::lock_guard<std::mutex> lock(g_rights_lock);
      if (!g_sweep_pending) {
        g_sweep_thread = false;
        return;
      }
      g_sweep_pending = false;
    }
    SweepDeadQueues(SweepCause::kRetry);
  }
  std::lock_guard<std::mutex> lock(g_rights_lock);
  g_sweep_thread = false;
  g_sweep_pending = false;
}

// A sweep is due again (g_rights_lock held).
void ScheduleSweep() {
  g_sweep_pending = true;
  if (g_sweep_thread) return;
  g_sweep_thread = true;
  std::thread(SweepRetryThread).detach();
}

// A named queue's sending end, as a sweep asks about it outside the lock.
struct NamedProbe {
  uint64_t queue;
  int side;  // the sending end's
  std::shared_ptr<NamedConnection> connection;  // keeps the snapshot's identity across slot reuse
  std::string hidden, server;
  std::vector<std::pair<HANDLE, uint64_t>> holders;  // process (the sweep's copy), handle
  bool dead = false;  // the receiving end closed with bytes unread
  bool orphaned = false;  // the sweep's copy was the sending end's last handle
};

// Stream queues whose receiving end is gone without a close that retired
// them (its last holder was killed). A queue's groups wait behind unread
// bytes, so a killed receiver's connection was reset:
// - for a socketpair, Windows' TCP table has no row at all from its port to
//   the sender's. Any row counts as alive, TIME_WAIT included: an end that is
//   still open reaches it after both sides' shutdown(SHUT_WR), its bytes and
//   descriptors readable;
// - for a named connection, the sending end reports the reset (POLLERR),
//   asked through a holder of it the broker saw (NoteHolder); a peer that
//   only shut down or closed after reading reports none.
// Their groups can never be taken; they are closed here, so that they stop
// counting against their senders. Called without g_rights_lock: the table
// is read, and the sending ends asked, outside it, then applied under it to
// the groups deposited before the read began (a connection is made before
// anything is deposited for it). A sweep that is rate limited, cannot read
// the table, or finds a gone receiver's queue with newer groups, is due
// again (ScheduleSweep).
void SweepDeadQueues(SweepCause cause) {
  uint64_t before;
  std::vector<NamedProbe> probes;
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    if (g_rights_queues.empty()) return;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG window = cause == SweepCause::kConnectionEnd ? 1000 : cause == SweepCause::kQuota ? 100 : 0;
    if (now - g_rights_last_sweep < window) {
      ScheduleSweep();
      return;
    }
    g_rights_last_sweep = now;
    before = g_rights_deposits;
    for (const auto& [queue, groups] : g_rights_queues) {
      const uint32_t receiver = static_cast<uint32_t>(queue >> 32), sender = static_cast<uint32_t>(queue);
      if (receiver < wire::kNamedSlotBase) continue;
      auto it = g_named_slots.find(sender);
      if (it == g_named_slots.end()) continue;
      // Canonical endpoints use exact capability reachability, including
      // byte-only sockets and in-flight owners. Native holder sampling must
      // never override that ownership proof.
      if (it->second->endpoint[0] || it->second->endpoint[1]) continue;
      NamedProbe probe;
      probe.queue = queue;
      probe.side = it->second->slot[0] == sender ? 0 : 1;
      probe.connection = it->second;
      probe.hidden = it->second->hidden;
      probe.server = it->second->server;
      for (const auto& [id, handle] : it->second->holders[probe.side]) {
        auto process = g_rights_processes.find(id);
        HANDLE copy = nullptr;
        if (process != g_rights_processes.end() &&
            DuplicateHandle(GetCurrentProcess(), process->second, GetCurrentProcess(), &copy, 0, FALSE,
                            DUPLICATE_SAME_ACCESS)) {
          probe.holders.emplace_back(copy, handle);
        }
      }
      probes.push_back(std::move(probe));
    }
  }
  for (NamedProbe& probe : probes) {
    for (const auto& [process, handle] : probe.holders) {
      int side;
      std::string hidden, server;
      int16_t revents = 0;
      bool orphaned = false;
      if (ReadNamedEnd(process, handle, &side, &hidden, &server, &revents, &orphaned) == 0 &&
          side == probe.side && hidden == probe.hidden && server == probe.server) {
        probe.dead = (revents & kPollErr) != 0;
        probe.orphaned = orphaned;
        break;  // the first holder that still has the end answers
      }
    }
    for (const auto& holder : probe.holders) CloseHandle(holder.first);
  }
  std::set<uint32_t> alive;  // receiving port << 16 | peer port
  bool table = false;
  const GetTcpTableFn get = TcpTable();
  std::vector<uint8_t> rows_buffer(64 * 1024);
  ULONG size = static_cast<ULONG>(rows_buffer.size());
  DWORD error = get != nullptr ? get(rows_buffer.data(), &size, FALSE) : ERROR_NOT_SUPPORTED;
  if (error == ERROR_INSUFFICIENT_BUFFER) {
    rows_buffer.resize(size);
    error = get(rows_buffer.data(), &size, FALSE);
  }
  if (error == NO_ERROR && rows_buffer.size() >= sizeof(DWORD)) {
    DWORD rows;
    memcpy(&rows, rows_buffer.data(), sizeof(rows));
    if (rows <= (rows_buffer.size() - sizeof(DWORD)) / sizeof(BrokerTcpRow)) {
      table = true;
      for (DWORD i = 0; i < rows; ++i) {
        BrokerTcpRow row;
        const size_t offset = sizeof(DWORD) + static_cast<size_t>(i) * sizeof(BrokerTcpRow);
        memcpy(&row, &rows_buffer[offset], sizeof(row));
        const uint16_t local = static_cast<uint16_t>((row.local_port & 0xff) << 8 | (row.local_port >> 8 & 0xff));
        const uint16_t remote = static_cast<uint16_t>((row.remote_port & 0xff) << 8 | (row.remote_port >> 8 & 0xff));
        alive.insert(static_cast<uint32_t>(local) << 16 | remote);
      }
    }
  }
  std::lock_guard<std::mutex> lock(g_rights_lock);
  std::set<uint64_t> dead_named;
  // A sending end whose holders closed it while the sweep held a copy (each
  // saw that copy and left the retire to another): it retires here, as its
  // last holder's close would have (kRightsRetire).
  for (const NamedProbe& probe : probes) {
    const uint32_t sender = static_cast<uint32_t>(probe.queue), receiver = static_cast<uint32_t>(probe.queue >> 32);
    // The snapshot was read outside the lock. Its connection may have
    // retired and its slots been reused meanwhile; an old observation
    // never retires or releases a newer connection at the same slots.
    auto current = g_named_slots.find(sender);
    if (current == g_named_slots.end() || current->second != probe.connection) continue;
    if (probe.dead) dead_named.insert(probe.queue);
    if (!probe.orphaned) continue;
    TRACE("rights: named end at slot %u closed during a sweep; retired", sender);
    ReleaseQueue(QueueOf(sender, receiver));
    RetireNamedEnd(sender);
  }
  bool again = !table;
  std::vector<uint64_t> gone;
  for (const auto& [queue, groups] : g_rights_queues) {
    const uint32_t receiver = static_cast<uint32_t>(queue >> 32), sender = static_cast<uint32_t>(queue);
    bool dead;
    if (receiver < wire::kNamedSlotBase && sender < wire::kNamedSlotBase) {
      dead = table && alive.count(receiver << 16 | sender) == 0;
    } else {
      dead = dead_named.count(queue) != 0;
    }
    if (!dead) continue;
    bool old = true;
    for (const auto& group : groups) old = old && group->deposit < before;
    if (!old) {
      again = true;  // decided on the next sweep
      continue;
    }
    gone.push_back(queue);
  }
  for (uint64_t queue : gone) {
    TRACE("rights: queue %llx has no receiver left; released", (unsigned long long)queue);
    ReleaseQueue(queue);
    // A named connection's receiving end is gone with it.
    if ((queue >> 32) >= wire::kNamedSlotBase) RetireNamedEnd(static_cast<uint32_t>(queue >> 32));
  }
  if (again) ScheduleSweep();
}

// Has the receiving end of `queue` (its slot is the key's high half) retired?
// A named connection the broker no longer knows has.
bool QueueRetired(uint64_t queue) {
  if (g_stream_positions == nullptr || queue == 0) return false;
  const uint32_t receiver = static_cast<uint32_t>(queue >> 32);
  if (receiver >= wire::kRightsSlots) return true;
  if (g_stream_positions[receiver].retired != 0) return true;
  if (receiver < wire::kNamedSlotBase) return false;
  auto it = g_named_slots.find(receiver);
  return it == g_named_slots.end() || it->second->retired[it->second->slot[0] == receiver ? 0 : 1];
}

// Publishes the lowest position waiting for the receiving slot of `queue`
// (binder_wire.h's doorbell); g_rights_lock held. Every queue of that slot
// counts: the doorbell is per slot.
void RefreshDoorbell(uint64_t queue) {
  if (g_rights_doorbell == nullptr || queue == 0) return;
  const uint64_t slot = queue >> 32;
  if (slot >= wire::kRightsSlots) return;
  uint64_t lowest = UINT64_MAX;
  for (auto it = g_rights_queues.lower_bound(slot << 32);
       it != g_rights_queues.end() && (it->first >> 32) == slot; ++it) {
    for (const auto& group : it->second) lowest = std::min(lowest, group->position);
  }
  InterlockedExchange64(&g_rights_doorbell[slot],
                        lowest == UINT64_MAX ? 0 : static_cast<LONG64>(lowest + 1));
}

// g_rights_lock held.
void CloseRightsGroup(RightsGroup* group) {
  for (const RightsEntry& e : group->entries) {
    CloseRightsEntry(e);
  }
  ForgetInFlight(group);
  group->entries.clear();
}

// Delivers new handles in the caller's process; g_rights_lock held. Normal
// receives consume the group even if delivery fails. MSG_PEEK keeps it queued.
void DeliverRights(RightsDeliverySession* session, uint64_t delivery, RightsGroup* group,
                   WireReply* reply, bool consume = true) {
  HANDLE to = session->process;
  for (const RightsEntry& e : group->entries) {
    HANDLE out = nullptr, shared = nullptr;
    uint64_t metadata = e.metadata;
    bool ok;
    if (e.kind == wire::kSocketFileDescription && e.shared) {
      SocketHandles staging;
      ok = ExportSocket(to, {e.handle, e.shared,
                             reinterpret_cast<HANDLE>(static_cast<uintptr_t>(e.metadata))}, &staging);
      out = staging.native;
      shared = staging.section;
      metadata = reinterpret_cast<uintptr_t>(staging.gate);
    } else {
      ok = !e.shared || DuplicateHandle(GetCurrentProcess(), e.shared, to, &shared,
                                        0, FALSE, DUPLICATE_SAME_ACCESS);
      if (ok) ok = DuplicateHandle(GetCurrentProcess(), e.handle, to, &out,
                                    0, FALSE, DUPLICATE_SAME_ACCESS);
    }
    if (!ok) {
      Log("rights: DuplicateHandle into the receiver failed: %lu", GetLastError());
      if (out) DuplicateHandle(to, out, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
      if (shared) DuplicateHandle(to, shared, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
      out = shared = nullptr;
      metadata = 0;
    }
    if (ok) session->deliveries[delivery].push_back({out, metadata, shared, e.kind, e.endpoint});
    reply->Put<uint64_t>(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out)));
    reply->Put<uint64_t>(metadata);
    reply->Put<uint64_t>(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shared)));
    reply->Put<uint32_t>(e.kind);
    if (consume) CloseRightsEntry(e);
  }
  if (consume) {
    ForgetInFlight(group);
    group->entries.clear();
  }
}

#include "socket_io_broker.inc"

void ServeRights(HANDLE pipe, In in) {
  uint32_t version;
  ULONG client_pid = 0;
  HANDLE client = nullptr;
  uint64_t sender_id;
  uint64_t quota_id = 0;
  FILETIME created{}, exited{}, kernel{}, user{};
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    if (g_rights_next_sender == UINT64_MAX) return;
    sender_id = ++g_rights_next_sender;
  }
  if (in.Get(&version) && version == wire::kRightsVersion &&
      GetNamedPipeClientProcessId(pipe, &client_pid)) {
    client = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, client_pid);
    if (client && !GetProcessTimes(client, &created, &exited, &kernel, &user)) {
      CloseHandle(client);
      client = nullptr;
    }
  }
  WireReply hello;
  hello.Put<int32_t>(client != nullptr ? 0 : -ESRCH);
  hello.Put<uint32_t>(client != nullptr ? static_cast<uint32_t>(g_hidden_prefix.size()) : 0);
  if (client != nullptr) hello.Write(g_hidden_prefix.data(), g_hidden_prefix.size());
  if (!WriteMessage(pipe, hello) || client == nullptr) {
    if (client != nullptr) CloseHandle(client);
    return;
  }
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    const uint64_t creation = static_cast<uint64_t>(created.dwHighDateTime) << 32 | created.dwLowDateTime;
    quota_id = AttachRightsQuota({static_cast<uint32_t>(client_pid), creation});
    if (!quota_id) { CloseHandle(client); return; }
    g_rights_processes[sender_id] = client;
  }
  RightsDeliverySession deliveries{client};
  std::vector<uint8_t> msg;
  while (ReadMessage(pipe, &msg)) {
    In req{msg.data(), msg.data() + msg.size()};
    uint32_t op;
    if (!req.Get(&op)) break;
    WireReply reply;
    if (op == wire::kRightsDeposit) {
      // Version 10 commits descriptors together with native payload in
      // kSocketSend. The old split deposit cannot report a lost reply safely;
      // reject it without importing handles or publishing a queue entry.
      reply.Put<int32_t>(-EOPNOTSUPP);
      reply.Put<uint64_t>(0);
      reply.Put<uint64_t>(0);
    } else if (op == wire::kRightsClaim || op == wire::kRightsCancel || op == wire::kRightsPeek) {
      const bool peek = op == wire::kRightsPeek;
      uint64_t token[2];
      if (!req.Get(&token[0]) || !req.Get(&token[1])) break;
      std::lock_guard<std::mutex> lock(g_rights_lock);
      auto it = g_rights_groups.find({token[0], token[1]});
      std::shared_ptr<RightsGroup> group;
      if (it != g_rights_groups.end()) {
        group = it->second;
        if (group->queue != 0) {
          // A queued group leaves by its queue (take) or its sender's cancel.
          auto q = g_rights_queues.find(group->queue);
          bool queued = false;
          if (q != g_rights_queues.end()) {
            auto at = std::find(q->second.begin(), q->second.end(), group);
            if (at != q->second.end() && op == wire::kRightsCancel) {
              q->second.erase(at);
              if (q->second.empty()) g_rights_queues.erase(q);
              RefreshDoorbell(group->queue);
              queued = true;
            }
          }
          if (!queued) group = nullptr;
        }
        if (group != nullptr && !peek) g_rights_groups.erase(it);
      }
      if (group == nullptr) {
        reply.Put<int32_t>(-ENOENT);
        if (op != wire::kRightsCancel) { reply.Put<uint64_t>(0); reply.Put<uint32_t>(0); }
      } else if (op == wire::kRightsCancel) {
        CloseRightsGroup(group.get());
        reply.Put<int32_t>(0);
      } else {
        const uint64_t delivery = deliveries.Begin();
        reply.Put<int32_t>(0);
        reply.Put<uint64_t>(delivery);
        reply.Put<uint32_t>(static_cast<uint32_t>(group->entries.size()));
        DeliverRights(&deliveries, delivery, group.get(), &reply, !peek);
      }
    } else if (op == wire::kRightsBound) {
      uint64_t queue, socket;
      if (!req.Get(&queue) || queue == 0 || !req.Get(&socket)) break;
      const int32_t checked = CheckStreamEnd(client, sender_id, socket, static_cast<uint32_t>(queue >> 32),
                                             static_cast<uint32_t>(queue));
      const bool holder = checked == 0;
      std::lock_guard<std::mutex> lock(g_rights_lock);
      auto it = g_rights_queues.find(queue);
      const RightsGroup* first = nullptr;
      if (holder && it != g_rights_queues.end()) {
        for (const auto& group : it->second) {
          if (first == nullptr || group->position < first->position) first = group.get();
        }
      }
      uint64_t end = 0;
      if (first != nullptr) {
        // The chunk sent with the first group, cut at the next group's first byte.
        end = first->position + (first->length != 0 ? first->length : 1);
        for (const auto& group : it->second) {
          if (group.get() != first && group->position > first->position && group->position < end) {
            end = group->position;
          }
        }
      }
      reply.Put<int32_t>(checked);
      reply.Put<uint32_t>(first != nullptr ? 1 : 0);
      reply.Put<uint64_t>(first != nullptr ? first->position : 0);
      reply.Put<uint64_t>(end);
    } else if (op == wire::kRightsTake || op == wire::kRightsRetire) {
      uint64_t queue, limit = UINT64_MAX, socket;
      if (!req.Get(&queue) || queue == 0 || (op == wire::kRightsTake && !req.Get(&limit)) ||
          !req.Get(&socket)) {
        break;
      }
      const uint32_t receiver = static_cast<uint32_t>(queue >> 32), sender = static_cast<uint32_t>(queue);
      if (op == wire::kRightsRetire) {
        bool canonical = false;
        {
          std::lock_guard<std::mutex> lock(g_rights_lock);
          auto connection = g_named_slots.find(receiver);
          canonical = connection != g_named_slots.end() &&
                      (connection->second->endpoint[0] || connection->second->endpoint[1]);
        }
        if (canonical) {
          reply.Put<int32_t>(-EOPNOTSUPP);
          reply.Put<uint64_t>(0);
          reply.Put<uint32_t>(0);
          if (!WriteMessage(pipe, reply)) break;
          continue;
        }
      }
      // Only a holder of the receiving end (whose slot is the key's high half) takes.
      int16_t revents = 0;
      if (const int32_t checked = CheckStreamEnd(client, sender_id, socket, receiver, sender,
                                                 op == wire::kRightsRetire ? &revents : nullptr);
          checked != 0) {
        reply.Put<int32_t>(checked);
        reply.Put<uint64_t>(0);
        reply.Put<uint32_t>(0);
        if (!WriteMessage(pipe, reply)) break;
        continue;
      }
      std::lock_guard<std::mutex> lock(g_rights_lock);
      // The groups whose bytes the receiver has begun to read; the others
      // stay queued, in order.
      std::deque<std::shared_ptr<RightsGroup>> groups;
      auto it = g_rights_queues.find(queue);
      if (it != g_rights_queues.end()) {
        std::deque<std::shared_ptr<RightsGroup>> waiting;
        for (auto& group : it->second) {
          (group->position < limit ? groups : waiting).push_back(std::move(group));
        }
        if (waiting.empty()) g_rights_queues.erase(it);
        else it->second.swap(waiting);
        RefreshDoorbell(queue);
      }
      uint32_t count = 0;
      for (const auto& group : groups) count += static_cast<uint32_t>(group->entries.size());
      const uint64_t delivery = count ? deliveries.Begin() : 0;
      reply.Put<int32_t>(0);
      reply.Put<uint64_t>(delivery);
      reply.Put<uint32_t>(count);
      for (const auto& group : groups) {
        g_rights_groups.erase({group->token[0], group->token[1]});
        DeliverRights(&deliveries, delivery, group.get(), &reply);
      }
      if (op == wire::kRightsRetire && receiver >= wire::kNamedSlotBase) {
        // A named connection's end retires. Its peer, if it closed with bytes
        // unread (this end reports the reset), is gone too: what waits for it
        // is released. Once both ends are gone, the connection is.
        if ((revents & kPollErr) != 0) {
          ReleaseQueue(QueueOf(sender, receiver));
          RetireNamedEnd(sender);
        }
        RetireNamedEnd(receiver);
      }
    } else if (op == wire::kRightsFinish || op == wire::kSocketAcceptFinish) {
      uint64_t delivery;
      if (!req.Get(&delivery)) break;
      reply.Put<int32_t>(deliveries.Finish(delivery) ? 0 : -ENOENT);
      ReapSocketLifetimes();
    } else if (op == wire::kSocketBind) {
      uint64_t socket, section, gate;
      uint32_t actual_length, public_length;
      if (!req.Get(&socket) || !req.Get(&section) || !req.Get(&gate) || !req.Get(&actual_length) ||
          actual_length == 0 || actual_length >= sizeof(BrokerUnixAddress::path)) break;
      std::string actual(actual_length, '\0');
      if (!req.Read(actual.data(), actual.size()) || !req.Get(&public_length) ||
          public_length < 2 || public_length > sizeof(BrokerUnixAddress::path)) break;
      std::vector<uint8_t> public_name(public_length);
      if (!req.Read(public_name.data(), public_name.size()) || req.p != req.end) break;
      reply.Put<int32_t>(ManagedBind(pipe, client, socket, section, gate, actual, public_name));
    } else if (op == wire::kSocketListen) {
      uint64_t socket, section, gate;
      int32_t backlog;
      if (!req.Get(&socket) || !req.Get(&section) || !req.Get(&gate) || !req.Get(&backlog)) break;
      reply.Put<int32_t>(ManagedListen(pipe, client, socket, section, gate, backlog));
    } else if (op == wire::kSocketConnect) {
      uint64_t socket, section, gate;
      uint32_t length;
      if (!req.Get(&socket) || !req.Get(&section) || !req.Get(&gate) || !req.Get(&length) ||
          length == 0 || length >= sizeof(BrokerUnixAddress::path)) break;
      std::string target(length, '\0');
      if (!req.Read(target.data(), target.size())) break;
      bool managed = false;
      const int32_t status = ManagedConnectSocket(pipe, client, socket, section, gate, target, &managed);
      reply.Put<int32_t>(status);
      reply.Put<uint32_t>(managed ? 1 : 0);
    } else if (op == wire::kSocketAccept) {
      uint64_t socket, section, gate, delivery = 0;
      if (!req.Get(&socket) || !req.Get(&section) || !req.Get(&gate)) break;
      SocketHandles staging;
      std::string peer;
      const int32_t status = ManagedAccept(client, socket, section, gate, &deliveries,
                                            &delivery, &staging, &peer);
      reply.Put<int32_t>(status);
      reply.Put<uint64_t>(status == 0 ? delivery : 0);
      reply.Put<uint64_t>(status == 0 ? reinterpret_cast<uintptr_t>(staging.native) : 0);
      reply.Put<uint64_t>(status == 0 ? reinterpret_cast<uintptr_t>(staging.section) : 0);
      reply.Put<uint64_t>(status == 0 ? reinterpret_cast<uintptr_t>(staging.gate) : 0);
      reply.Put<uint32_t>(status == 0 ? static_cast<uint32_t>(peer.size()) : 0);
      if (status == 0) reply.Write(peer.data(), peer.size());
    } else if (op == wire::kSocketPair) {
      uint64_t handles[6];
      if (!req.Read(handles, sizeof(handles))) break;
      reply.Put<int32_t>(ManagedPair(client, handles));
    } else if (op == wire::kSocketRefresh) {
      PumpSocketIo();
      ReapSocketLifetimes();
      reply.Put<int32_t>(0);
    } else if (op == wire::kSocketSend || op == wire::kSocketRecv || op == wire::kSocketShutdown) {
      if (!ProcessSocketIo(op, req, &reply, client, client_pid, quota_id, &deliveries)) break;
    } else if (op == wire::kRightsNamed) {
      uint64_t socket, section, gate;
      if (!req.Get(&socket) || !req.Get(&section) || !req.Get(&gate)) break;
      uint32_t local = 0, peer = 0;
      const int32_t status = NamedSlots(client, sender_id, socket, section, gate, &local, &peer);
      reply.Put<int32_t>(status);
      reply.Put<uint32_t>(status == 0 ? local : 0);
      reply.Put<uint32_t>(status == 0 ? peer : 0);
    } else {
      break;
    }
    if (!WriteMessage(pipe, reply)) break;
  }
  deliveries.Clear();
  // End this session, while retaining its process's quota for every group
  // still queued. Another live session or reconnect shares that same quota.
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    DetachRightsQuota(quota_id);
    g_rights_processes.erase(sender_id);
  }
  CloseHandle(client);
  ReapSocketLifetimes();
  SweepDeadQueues(SweepCause::kConnectionEnd);
}

int DoIoctl(Proc* proc, Thread* thread, uint32_t request, In in, Out* out) {
  switch (request) {
    case BINDER_SET_MAX_THREADS: {
      uint32_t max;
      if (!in.Get(&max)) return -EINVAL;
      proc->max_threads = max;
      return 0;
    }
    case BINDER_SET_CONTEXT_MGR:
    case BINDER_SET_CONTEXT_MGR_EXT: {
      flat_binder_object fbo = {};
      if (request == BINDER_SET_CONTEXT_MGR_EXT && !in.Get(&fbo)) return -EINVAL;
      if (g_context_mgr_node != nullptr) {
        Log("proc %u: BINDER_SET_CONTEXT_MGR already set", proc->id);
        return -EBUSY;
      }
      Node* node = GetNode(proc, fbo.binder);
      if (node == nullptr) node = NewNode(proc, fbo.binder, fbo.cookie, fbo.flags);
      node->local_weak_refs++;
      node->local_strong_refs++;
      node->has_strong_ref = true;
      node->has_weak_ref = true;
      g_context_mgr_node = node;
      TRACE("proc %u: context manager", proc->id);
      return 0;
    }
    case BINDER_THREAD_EXIT:
      TRACE("proc %u thread %d: exit", proc->id, thread->tid);
      ThreadRelease(thread);
      return 0;
    case BINDER_GET_NODE_INFO_FOR_REF: {
      binder_node_info_for_ref info;
      if (!in.Get(&info)) return -EINVAL;
      Ref* ref = GetRef(proc, info.handle, false);
      if (ref == nullptr) return -EINVAL;
      info.strong_count = ref->node->local_strong_refs + ref->node->internal_strong_refs;
      info.weak_count = ref->node->local_weak_refs + static_cast<uint32_t>(ref->node->refs.size());
      out->Put(info);
      return 0;
    }
    default:
      return -EINVAL;
  }
}

void ServeThread(HANDLE pipe, In in) {
  uint32_t version, proc_id, tid;
  uint64_t key;
  if (!in.Get(&version) || version != wire::kVersion || !in.Get(&proc_id) || !in.Get(&key) ||
      !in.Get(&tid)) {
    return;
  }
  std::shared_ptr<Thread> thread_owner;
  std::shared_ptr<Proc> proc_owner;
  Thread* thread = nullptr;
  Proc* proc = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_procs.find(proc_id);
    if (it != g_procs.end() && it->second->key == key && !it->second->is_dead) {
      proc_owner = it->second;
      proc = proc_owner.get();
      thread_owner = std::make_shared<Thread>();
      thread = thread_owner.get();
      thread->proc = proc_owner;
      thread->tid = static_cast<int>(tid);
      proc->threads.push_back(thread);
    }
  }
  WireReply hello;
  hello.Put<int32_t>(thread != nullptr ? 0 : -ESRCH);
  if (!WriteMessage(pipe, hello) || thread == nullptr) {
    if (thread != nullptr) {
      std::lock_guard<std::mutex> lock(g_lock);
      ThreadRelease(thread);
    }
    return;
  }

  std::vector<uint8_t> msg;
  while (ReadMessage(pipe, &msg)) {
    In req{msg.data(), msg.data() + msg.size()};
    uint32_t op;
    if (!req.Get(&op)) break;
    WireReply reply;
    std::unique_lock<std::mutex> lock(g_lock);
    if (thread->is_dead || proc->is_dead) {
      lock.unlock();
      reply.Put<int32_t>(-EBADF);
      reply.Put<uint32_t>(0);
      if (!WriteMessage(pipe, reply)) break;
      continue;
    }
    if (op == wire::kWriteRead) {
      uint64_t read_size;
      uint32_t first, non_block;
      if (!req.Get(&read_size) || !req.Get(&first) || !req.Get(&non_block)) break;
      uint32_t consumed = 0;
      int ret = thread->pending_buffer == 0 ? ThreadWrite(proc, thread, req, &consumed) : -EINVAL;
      reply.Put<int32_t>(ret);
      reply.Put<uint32_t>(consumed);
      ReadStream rs(reply);
      rs.limit = static_cast<size_t>(read_size);
      if (ret == 0 && read_size > 0) {
        ret = ThreadRead(lock, proc, thread, &rs, first != 0, non_block != 0);
        if (!proc->todo.empty()) WakeProc(proc);
      }
      thread->looper_need_return = false;
      lock.unlock();
      // ThreadRead may have changed the status after the header was reserved.
      memcpy(reply.bytes.data() + sizeof(uint32_t), &ret, sizeof(int32_t));
    } else if (op == wire::kClaimBuffer || op == wire::kFinishBuffer) {
      uint64_t id;
      uint32_t accepted = 0;
      if (!req.Get(&id) || (op == wire::kFinishBuffer && !req.Get(&accepted))) break;
      int ret = 0;
      if (op == wire::kClaimBuffer) {
        if (id == 0 || id != thread->pending_buffer) ret = -EINVAL;
        else thread->pending_buffer_claimed = true;
      } else {
        ret = FinishBuffer(thread, id, accepted != 0);
      }
      lock.unlock();
      reply.Put<int32_t>(ret);
    } else if (op == wire::kIoctl) {
      uint32_t request;
      if (!req.Get(&request)) break;
      Out arg;
      int ret = DoIoctl(proc, thread, request, req, &arg);
      thread->looper_need_return = false;
      lock.unlock();
      reply.Put<int32_t>(ret);
      reply.Write(arg.bytes.data(), arg.bytes.size());
    } else {
      break;
    }
    if (!WriteMessage(pipe, reply)) break;
  }
  std::lock_guard<std::mutex> lock(g_lock);
  ThreadRelease(thread);
}

void Serve(HANDLE pipe) {
  std::vector<uint8_t> msg;
  if (ReadMessage(pipe, &msg)) {
    In in{msg.data(), msg.data() + msg.size()};
    uint32_t op, magic;
    if (in.Get(&op) && in.Get(&magic) && magic == wire::kMagic) {
      if (op == wire::kHelloProc) {
        ServeProc(pipe, in);
      } else if (op == wire::kHelloThread) {
        ServeThread(pipe, in);
      } else if (op == wire::kHelloRights) {
        ServeRights(pipe, in);
      }
    }
  }
  DisconnectNamedPipe(pipe);
  CloseHandle(pipe);
}

}  // namespace

int main(int argc, char** argv) {
  const char* trace = getenv("GESHER_BINDER_TRACE");
  g_trace = trace != nullptr && trace[0] == '1';
  std::string device;
  if (argc > 1) {
    device = argv[1];
  } else if (const char* env = getenv("GESHER_BINDER"); env != nullptr && env[0] != '\0') {
    device = env;
  } else {
    device = "default";
  }
  std::wstring name = wire::kPipePrefix;
  for (char c : device) name += static_cast<wchar_t>(static_cast<unsigned char>(c));

  // The descriptor broker's doorbell and the stream positions (binder_wire.h),
  // which live as long as the broker does. The positions are the processes'
  // own; the broker keeps the section and starts a named connection's.
  std::wstring doorbell = wire::kRightsDoorbellPrefix;
  std::wstring positions = wire::kStreamPositionsPrefix;
  for (char c : device) {
    doorbell += static_cast<wchar_t>(static_cast<unsigned char>(c));
    positions += static_cast<wchar_t>(static_cast<unsigned char>(c));
  }
  constexpr DWORD kDoorbellBytes = wire::kRightsSlots * sizeof(LONG64);
  HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      kDoorbellBytes, doorbell.c_str());
  if (section != nullptr) {
    g_rights_doorbell = static_cast<volatile LONG64*>(
        MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, kDoorbellBytes));
  }
  HANDLE positions_section = CreateFileMappingW(
      INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
      wire::kRightsSlots * sizeof(wire::StreamPositions), positions.c_str());
  if (positions_section != nullptr) {
    // Writable: the broker starts a named connection's slots (NamedSlots).
    g_stream_positions = static_cast<volatile wire::StreamPositions*>(MapViewOfFile(
        positions_section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
        wire::kRightsSlots * sizeof(wire::StreamPositions)));
  }
  // Winsock, to check that a stream queue's caller holds an end of its
  // connection (CheckStreamEnd).
  Winsock();
  if (g_rights_doorbell == nullptr || g_stream_positions == nullptr) {
    Log("descriptor broker doorbell or stream positions unavailable: %lu", GetLastError());
  }

  // GESHER_SANDBOX=appcontainer (ADR 0090): an explicit descriptor that admits the
  // app processes' AppContainers through the binder-client capability and a Low
  // label, and nothing else beyond this user and SYSTEM. Otherwise the default.
  SECURITY_ATTRIBUTES pipe_security{sizeof(pipe_security), nullptr, FALSE};
  g_sandbox = gesher::appcontainer::Enabled();
  if (g_sandbox) {
    DWORD error = gesher::appcontainer::BinderPipeSecurity(&pipe_security.lpSecurityDescriptor);
    if (error != ERROR_SUCCESS) {
      Log("GESHER_SANDBOX=appcontainer: no pipe security descriptor: %lu", error);
      return 1;
    }
  }

  bool first = true;
  for (;;) {
    HANDLE pipe = CreateNamedPipeW(
        name.c_str(), PIPE_ACCESS_DUPLEX | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES, 1 << 16, 1 << 16, 0,
        g_sandbox ? &pipe_security : nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
      DWORD error = GetLastError();
      if (first && (error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY)) {
        Log("device %s is already served", device.c_str());
        return 2;
      }
      Log("CreateNamedPipe failed: %lu", error);
      return 1;
    }
    if (first) {
      // HiddenPrefix removes this device's old names. Only the broker that
      // owns the first pipe may do that: a duplicate invocation must leave
      // the running broker's live connection names intact.
      g_hidden_prefix = HiddenPrefix(device);
      if (!NewIdentity(&g_socket_broker)) {
        Log("rights: could not create broker incarnation");
        CloseHandle(pipe);
        return 1;
      }
      std::thread(SocketLifetimeThread).detach();
      if (g_hidden_prefix.empty()) Log("rights: no place for hidden names; named connections carry no descriptors");
      // Logged once the pipe exists: a first write to stderr can be slow, and
      // clients wait for the pipe, not for the log.
      if (g_sandbox) Log("GESHER_SANDBOX=appcontainer: app processes run in AppContainers (experimental)");
      Log("serving device %s", device.c_str());
      fflush(stderr);
    }
    first = false;
    if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
      CloseHandle(pipe);
      continue;
    }
    std::thread(Serve, pipe).detach();
  }
}
