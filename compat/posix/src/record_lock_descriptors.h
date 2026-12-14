// Internal descriptor/registry transaction boundary. Public fcntl/stdio/fd
// routing is installed only with its independently reviewed integration.
#pragma once
#include "record_lock_operation.h"

namespace gesher::record_locks {

// Serializes participating descriptor publication/replacement. Reentrant for
// internal F_DUPFD helpers; no callback or blocking record-lock wait may run
// while this guard is held.
class DescriptorGuard {
 public:
  DescriptorGuard();
  ~DescriptorGuard();
  DescriptorGuard(const DescriptorGuard&) = delete;
  DescriptorGuard& operator=(const DescriptorGuard&) = delete;
};

// POSIX result/errno for the four nonblocking commands, using a single checked
// user-input snapshot. Does not implement F_SETLKW or install any C symbols.
int DescriptorFcntl(int descriptor, int command, void* user_flock);

// Trusted broker operations. The handle must be a broker-owned duplicate of
// a file in the authenticated caller's handle table.
int BrokerDescriptorFcntl(HANDLE file, const ProcessIdentity& caller, int command,
                          const LinuxFlock& input, LinuxFlock* output);
int BrokerDescriptorClosed(const File& file, const ProcessIdentity& caller);
// F_SETLKW (7) and F_OFD_SETLKW (38), roadmap N36: the same operation as
// F_SETLK/F_OFD_SETLK, waiting while another owner holds a conflicting lock.
// A waiter is published in the registry (RegistryState::waits) with a named
// event every commit signals, so an unlock, close or owner exit in any process
// wakes it; dead owners are pruned at least every 100 ms. Waiters are served
// in arrival order: a request does not take a range an earlier waiter could
// take now. A process-owned request that would close a cycle of process
// owners waiting on each other fails with EDEADLK (Linux checks classic locks
// only). `interrupt`, when not null, is the caller's signal-interrupt flag
// (futex_interrupt.h's `requested`): once set it is consumed and the call
// fails with EINTR, publishing no lock, unless `restart` (called with
// `context`, no lock held: it runs the signal handlers) returns nonzero: then
// the wait goes on with the same queue position. The lock is tried before the
// flag is looked at. POSIX result/errno.
int DescriptorFcntlWait(int descriptor, int command, void* user_flock, volatile long* interrupt,
                        int (*restart)(void*) = nullptr, void* context = nullptr);

// Hold across the ACTUAL CRT close/reopen/dup2 replacement, not merely an
// attempted close. Finish inspects the captured FILE_OBJECT versus the fd's
// actual post-operation object even if the CRT returned an error.
class ClosingDescriptor {
 public:
  explicit ClosingDescriptor(int descriptor);
  ~ClosingDescriptor();
  ClosingDescriptor(const ClosingDescriptor&) = delete;
  ClosingDescriptor& operator=(const ClosingDescriptor&) = delete;
  int Error() const { return error_; }
  // Successful close/replacement is evidence even if a dup2 target's new
  // handle still names the SAME FILE_OBJECT. Failed operations use the actual
  // captured-versus-current object check to discover whether the fd survived.
  int Finish(bool closed_or_replaced = false);  // Linux error, or0.

 private:
  DescriptorGuard guard_;
  int descriptor_, error_ = 0;
  bool begun_ = false, completed_ = false;
  bool brokered_ = false;
  HANDLE probe_ = nullptr;
  File file_{};
  RegistryState* staged_ = nullptr;
};

}  // namespace gesher::record_locks
