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
#include <string>
#include <thread>
#include <vector>

#include <linux/android/binder.h>

#include "../posix/src/binder_wire.h"
#include "../framework/app_container.h"
#include "../posix/src/binder_file_descriptions.h"
#include "../posix/src/binder_sg.h"

namespace {

namespace wire = gesher::binder_wire;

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

wire::FileDescription* DescriptionAt(Buffer* buffer, uint64_t offset) {
  // The manifest is ordered like the validated, strictly increasing offsets.
  auto found = std::lower_bound(buffer->descriptions.begin(), buffer->descriptions.end(), offset,
      [](const wire::FileDescription& entry, uint64_t value) { return entry.object_offset < value; });
  return found != buffer->descriptions.end() && found->object_offset == offset ? &*found : nullptr;
}

void CloseStagingDescription(Buffer* buffer, uint64_t offset) {
  if (auto* description = DescriptionAt(buffer, offset)) {
    CloseRemoteHandle(buffer->proc->pid, description->shared_handle);
    description->shared_handle = 0;
  }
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
        CloseRemoteHandle(proc->pid, fp.binder);
        CloseStagingDescription(buffer, off);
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
      uint64_t dup = DuplicateRemoteHandle(proc->pid, target_proc->pid, fp.binder);
      if (dup == 0) return BR_FAILED_REPLY;
      auto* description = DescriptionAt(buffer, off);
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
    CloseRemoteHandle(buffer->proc->pid, staging);
    CloseStagingDescription(buffer, offset);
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
// ETOOMANYREFS. A process has one rights connection, known by a number of
// the broker's own (not its pid, which Windows reuses); the count ends with
// that connection.
std::map<uint64_t, uint64_t> g_rights_sender_in_flight;
uint64_t g_rights_next_sender = 0;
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
    alignas(8) uint8_t data[1024] = {};  // WSADATA is smaller
    if (w.startup == nullptr || w.sockname == nullptr || w.peername == nullptr ||
        w.getopt == nullptr || w.setopt == nullptr || w.close == nullptr || w.poll == nullptr ||
        w.startup(MAKEWORD(2, 2), data) != 0) {
      Log("rights: Winsock unavailable; stream connections carry no descriptors");
      w.sockname = nullptr;
    }
    return w;
  }();
  return api;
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

// Does the caller's `handle` name an end of the loopback TCP connection
// between ports `local` (that end's) and `peer`? The broker duplicates it and
// asks Winsock: a process that holds no end of a connection cannot deposit
// into or take from its queue. 0 if it does, else the status to answer:
// -EPERM, or -EOPNOTSUPP when the broker has no Winsock (it then queues no
// stream descriptors at all, so none can wait for a check it cannot make).
int32_t CheckPairEnd(HANDLE client, uint64_t handle, uint16_t local, uint16_t peer) {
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
  const bool named = api.sockname(s, &self, &self_len) == 0 && api.peername(s, &other, &other_len) == 0;
  // The copy goes with closesocket, so that Winsock forgets the handle it
  // just learned; only this handle closes. A socket with SO_LINGER on would
  // linger, or reset the connection (linger 0), in that closesocket even
  // with other handles open. Gesher keeps an AF_UNIX pair's SO_LINGER in its
  // description, never on the native socket (socket.cc), so a pair end never
  // has it: a socket that does is not the end it was presented as (refused
  // below), and its linger is turned off before the copy closes. That
  // changes only the presenting caller's own socket, never a pair's.
  bool lingers = Lingers(s);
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
  uint32_t slot[2] = {};  // [0] the client end's, [1] the server end's
  bool retired[2] = {};
  // Recent holders of each end the broker saw (rights connection, handle):
  // how a sweep reaches an end to ask about its peer (SweepDeadQueues).
  std::vector<std::pair<uint64_t, uint64_t>> holders[2];
};
std::map<std::string, std::shared_ptr<NamedConnection>> g_named;  // by hidden name
std::map<uint32_t, std::shared_ptr<NamedConnection>> g_named_slots;  // by either slot
uint32_t g_named_cursor = 0;  // the next pair of slots to try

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
  if (connection->hidden != hidden || connection->server != server || connection->slot[side] != local ||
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
  g_named.erase(connection->hidden);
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
int32_t NamedSlots(HANDLE client, uint64_t sender, uint64_t handle, uint32_t* local, uint32_t* peer) {
  int side;
  std::string hidden, server;
  if (const int32_t status = ReadNamedEnd(client, handle, &side, &hidden, &server); status != 0) return status;
  std::lock_guard<std::mutex> lock(g_rights_lock);
  std::shared_ptr<NamedConnection> connection;
  auto known = g_named.find(hidden);
  if (known != g_named.end()) {
    connection = known->second;
    if (connection->server != server) return -EPERM;
    if (connection->retired[side]) return -EPIPE;
  } else {
    // The hidden file remains while its connection is known. Check under
    // the same lock as retirement, which removes it with the connection.
    if (GetFileAttributesA(hidden.c_str()) == INVALID_FILE_ATTRIBUTES) return -EPIPE;
    // The next free pair of slots, round the range: a slot is reused as late
    // as possible.
    constexpr uint32_t kPairs = wire::kNamedSlots / 2;
    uint32_t pair = kPairs;
    for (uint32_t i = 0; i < kPairs; ++i) {
      const uint32_t candidate = (g_named_cursor + i) % kPairs;
      if (g_named_slots.count(wire::kNamedSlotBase + 2 * candidate) == 0) {
        pair = candidate;
        break;
      }
    }
    if (pair == kPairs || g_stream_positions == nullptr) return -ENOBUFS;
    g_named_cursor = (pair + 1) % kPairs;
    connection = std::make_shared<NamedConnection>();
    connection->hidden = hidden;
    connection->server = server;
    connection->slot[0] = wire::kNamedSlotBase + 2 * pair;
    connection->slot[1] = connection->slot[0] + 1;
    for (uint32_t slot : connection->slot) {
      volatile wire::StreamPositions& p = g_stream_positions[slot];
      InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&p.sent), 0);
      InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&p.received), 0);
      InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&p.retired), 0);
      g_named_slots[slot] = connection;
    }
    g_named[hidden] = connection;
    TRACE("rights: named connection %s: slots %u, %u", hidden.c_str(), connection->slot[0],
          connection->slot[1]);
  }
  NoteHolder(connection.get(), side, sender, handle);
  *local = connection->slot[side];
  *peer = connection->slot[1 - side];
  return 0;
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
    CloseHandle(e.handle);
    if (e.shared) CloseHandle(e.shared);
  }
  ForgetInFlight(group);
  group->entries.clear();
}

// Delivers new handles in the caller's process; g_rights_lock held. Normal
// receives consume the group even if delivery fails. MSG_PEEK keeps it queued.
void DeliverRights(HANDLE to, RightsGroup* group, WireReply* reply, bool consume = true) {
  const DWORD options = DUPLICATE_SAME_ACCESS | (consume ? DUPLICATE_CLOSE_SOURCE : 0);
  for (const RightsEntry& e : group->entries) {
    HANDLE out = nullptr, shared = nullptr;
    bool ok = DuplicateHandle(GetCurrentProcess(), e.handle, to, &out, 0, FALSE, options);
    if (e.shared && !DuplicateHandle(GetCurrentProcess(), e.shared, to, &shared, 0, FALSE, options))
      ok = false;
    if (!ok) {
      Log("rights: DuplicateHandle into the receiver failed: %lu", GetLastError());
      if (out) DuplicateHandle(to, out, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
      if (shared) DuplicateHandle(to, shared, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
      out = shared = nullptr;
    }
    reply->Put<uint64_t>(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out)));
    reply->Put<uint64_t>(e.metadata);
    reply->Put<uint64_t>(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shared)));
    reply->Put<uint32_t>(e.kind);
  }
  if (consume) {
    ForgetInFlight(group);
    group->entries.clear();
  }
}

void ServeRights(HANDLE pipe, In in) {
  uint32_t version;
  ULONG client_pid = 0;
  HANDLE client = nullptr;
  uint64_t sender_id;
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    sender_id = ++g_rights_next_sender;
  }
  if (in.Get(&version) && version == wire::kRightsVersion &&
      GetNamedPipeClientProcessId(pipe, &client_pid)) {
    client = OpenProcess(PROCESS_DUP_HANDLE, FALSE, client_pid);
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
    g_rights_processes[sender_id] = client;
  }
  std::vector<uint8_t> msg;
  while (ReadMessage(pipe, &msg)) {
    In req{msg.data(), msg.data() + msg.size()};
    uint32_t op;
    if (!req.Get(&op)) break;
    WireReply reply;
    if (op == wire::kRightsDeposit) {
      uint64_t queue, position, length, limit, socket;
      uint32_t count;
      if (!req.Get(&queue) || !req.Get(&position) || !req.Get(&length) || !req.Get(&limit) ||
          !req.Get(&socket) || !req.Get(&count) || count == 0 ||
          count > wire::kRightsMaxPerMessage) {
        break;
      }
      auto group = std::make_shared<RightsGroup>();
      group->queue = queue;
      group->position = position;
      group->length = length;
      group->sender = sender_id;
      int32_t status = 0;
      // A stream queue is its connection's: only a holder of the sending end
      // (whose slot is the key's low half) deposits into it.
      if (queue != 0) {
        status = CheckStreamEnd(client, sender_id, socket, static_cast<uint32_t>(queue),
                                static_cast<uint32_t>(queue >> 32));
      }
      for (uint32_t i = 0; i < count && status == 0; ++i) {
        uint64_t handle, metadata, shared_handle;
        uint32_t kind;
        if (!req.Get(&handle) || !req.Get(&metadata) || !req.Get(&shared_handle) || !req.Get(&kind) ||
            handle == 0 || handle > UINTPTR_MAX || shared_handle > UINTPTR_MAX ||
            (kind == wire::kSocketFileDescription
              ? shared_handle != 0 || (metadata & 1) == 0
              : kind == wire::kNativeFenceFileDescription
              ? shared_handle != 0 || metadata != wire::kCompletedNativeFenceMetadata
              : kind > 2 || shared_handle == 0 || metadata != 0)) {
          status = -EINVAL;
          break;
        }
        HANDLE own = nullptr, shared = nullptr;
        if (!DuplicateHandle(client, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)),
                             GetCurrentProcess(), &own, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
          Log("rights: DuplicateHandle from pid %lu failed: %lu", client_pid, GetLastError());
          status = -EBADF;
          break;
        }
        if (shared_handle && !DuplicateHandle(client,
              reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared_handle)), GetCurrentProcess(),
              &shared, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
          CloseHandle(own);
          status = -EBADF;
          break;
        }
        group->entries.push_back({own, metadata, shared, kind});
      }
      if (status == 0 &&
          !BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(group->token),
                                          sizeof(group->token),
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
        status = -EIO;
      }
      {
        // Linux refuses a sender that already has more than its RLIMIT_NOFILE
        // descriptors in flight (too_many_unix_fds), before adding these.
        // Groups for receivers that died count no more (SweepDeadQueues, at
        // most every 100 ms for senders over their quota; a sweep it skips
        // runs later, so a sender refused meanwhile succeeds again then).
        auto over = [&] {
          auto sender = g_rights_sender_in_flight.find(sender_id);
          return sender != g_rights_sender_in_flight.end() && sender->second > limit;
        };
        bool sweep;
        {
          std::lock_guard<std::mutex> lock(g_rights_lock);
          sweep = status == 0 && over();
        }
        if (sweep) SweepDeadQueues(SweepCause::kQuota);
        std::lock_guard<std::mutex> lock(g_rights_lock);
        group->deposit = g_rights_deposits++;
        if (status == 0 && over()) status = -ETOOMANYREFS;
        if (status == 0 && QueueRetired(queue)) status = -EPIPE;
        g_rights_in_flight += static_cast<uint32_t>(group->entries.size());
        if (!group->entries.empty()) g_rights_sender_in_flight[sender_id] += group->entries.size();
        if (status == 0 && g_rights_in_flight > wire::kRightsMaxInFlight) status = -ETOOMANYREFS;
        if (status != 0) {
          CloseRightsGroup(group.get());
        } else {
          g_rights_groups[{group->token[0], group->token[1]}] = group;
          if (queue != 0) {
            g_rights_queues[queue].push_back(group);
            RefreshDoorbell(queue);
          }
        }
      }
      TRACE("rights: pid %lu deposited %u descriptor(s), queue %llx at %llu: %d", client_pid,
            count, (unsigned long long)queue, (unsigned long long)position, status);
      reply.Put<int32_t>(status);
      reply.Put<uint64_t>(status == 0 ? group->token[0] : 0);
      reply.Put<uint64_t>(status == 0 ? group->token[1] : 0);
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
        if (op != wire::kRightsCancel) reply.Put<uint32_t>(0);
      } else if (op == wire::kRightsCancel) {
        CloseRightsGroup(group.get());
        reply.Put<int32_t>(0);
      } else {
        reply.Put<int32_t>(0);
        reply.Put<uint32_t>(static_cast<uint32_t>(group->entries.size()));
        DeliverRights(client, group.get(), &reply, !peek);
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
      // Only a holder of the receiving end (whose slot is the key's high half) takes.
      int16_t revents = 0;
      if (const int32_t checked = CheckStreamEnd(client, sender_id, socket, receiver, sender,
                                                 op == wire::kRightsRetire ? &revents : nullptr);
          checked != 0) {
        reply.Put<int32_t>(checked);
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
      reply.Put<int32_t>(0);
      reply.Put<uint32_t>(count);
      for (const auto& group : groups) {
        g_rights_groups.erase({group->token[0], group->token[1]});
        DeliverRights(client, group.get(), &reply);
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
    } else if (op == wire::kRightsNamed) {
      uint64_t socket;
      if (!req.Get(&socket)) break;
      uint32_t local = 0, peer = 0;
      const int32_t status = NamedSlots(client, sender_id, socket, &local, &peer);
      reply.Put<int32_t>(status);
      reply.Put<uint32_t>(status == 0 ? local : 0);
      reply.Put<uint32_t>(status == 0 ? peer : 0);
    } else {
      break;
    }
    if (!WriteMessage(pipe, reply)) break;
  }
  // The process is gone (or reconnects as a new sender): its count goes,
  // and its exit may have left queues without a receiver.
  {
    std::lock_guard<std::mutex> lock(g_rights_lock);
    g_rights_sender_in_flight.erase(sender_id);
    g_rights_processes.erase(sender_id);
  }
  CloseHandle(client);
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
