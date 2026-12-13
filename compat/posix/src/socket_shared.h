// Process-local view of the shared socket description. It owns no native
// socket or lifetime capability: ordinary metadata snapshots must not keep an
// endpoint alive. Native owners and active-operation leases own section HANDLEs
// separately and release them only after native close/final I/O accounting.
#pragma once

#include "socket_shared_wire.h"
#include "socket_shared_atomic.h"

#include <memory>
#include <windows.h>

namespace gesher::socket_shared {

struct Linger {
  bool enabled;
  int32_t seconds;
};

class View final {
 public:
  // Create returns one owned section handle and one non-owning mapped view.
  // Map borrows the section and gate handles; its view owns a separate local
  // duplicate of the gate. No name lookup or AppContainer namespace is used.
  // Neither supplied handle changes ownership. All errors
  // are Win32 errors (ERROR_SUCCESS on success), usable by broker and runtime.
  static DWORD Create(uint32_t native_family, uint32_t native_type, uint64_t flags,
                      HANDLE* capability, std::shared_ptr<View>* view);
  static DWORD Map(HANDLE capability, HANDLE gate, std::shared_ptr<View>* view);
  ~View();
  View(const View&) = delete;
  View& operator=(const View&) = delete;

  State* Data() const { return state_; }
  HANDLE GateHandle() const { return gate_; }  // borrowed, for controlled duplication
  Identity Id() const { return state_->endpoint; }
  uint64_t Flags() const { return Read(&state_->flags); }
  void ChangeFlags(uint64_t clear, uint64_t set);
  Linger GetLinger() const;
  // The caller supplies Linux's normalized seconds when enabling. Disabling
  // ignores the supplied seconds and retains the previous duration.
  void SetLinger(bool enabled, int32_t seconds);

 private:
  friend class Gate;
  View(State* state, HANDLE gate) : state_(state), gate_(gate) {}
  static DWORD Attach(State* state, HANDLE gate, std::shared_ptr<View>* view);
  State* state_;
  HANDLE gate_;
};

// A process-death-aware kernel mutex. WAIT_ABANDONED grants the gate but is
// reported to its caller. Managed byte operations execute and commit in the
// broker, so application-process death cannot strand an uncounted native I/O.
// Never wait for native readiness while holding the gate.
class Gate final {
 public:
  explicit Gate(std::shared_ptr<View> view, DWORD timeout = INFINITE);
  ~Gate();
  Gate(const Gate&) = delete;
  Gate& operator=(const Gate&) = delete;
  DWORD Error() const { return error_; }
  bool Abandoned() const { return abandoned_; }
  bool Owns(const std::shared_ptr<View>& view) const {
    return error_ == ERROR_SUCCESS && view_ == view;
  }

 private:
  std::shared_ptr<View> view_;
  DWORD error_ = ERROR_INVALID_HANDLE;
  bool abandoned_ = false;
};

// Call while the original native ownership is protected by its local lifetime
// mutex, or under the endpoint gate with a stable owner. A transfer
// always creates the capability first and unwinds it if native duplication
// fails. Closing a native ownership does the reverse: native first, capability
// only after success. Operation leases also use this primitive, with no native
// duplicate, and remain until the operation's last stream-position update.
DWORD DuplicateCapability(HANDLE source, HANDLE target_process, HANDLE* result,
                          bool inherit = false);

// The broker queries its observer capability while holding the endpoint gate.
// Mapped views add pointer references, not handles. With exactly its observer
// handle remaining, no runtime owner/operation/transfer lease remains. Failure
// is not evidence of zero owners.
DWORD CapabilityHandleCount(HANDLE capability, uint32_t* count);
// Compares exact kernel object identity, including capabilities/gates received
// in later transfers. Unknown/invalid handles are errors, never "different".
DWORD SameObject(HANDLE first, HANDLE second, bool* same);
// Runtime collection uses one idempotent callback. A nested descriptor discard
// may close another endpoint while a caller still holds its I/O gate; defer
// the callback until this thread releases its last gate, without allocating.
void RunAfterGates(void (*callback)());

}  // namespace gesher::socket_shared
