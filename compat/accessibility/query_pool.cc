#include "query_pool.h"
#include <algorithm>
#include <limits>

namespace gesher::accessibility {
namespace {
thread_local bool g_executing_query = false;

void CancelRequest(const std::shared_ptr<Query>& request) {
  // Serialize the cancellation predicate with result wait registration. The
  // worker still owns its request and JNI lifetime until Execute returns;
  // cancellation wakes only the native caller and never declares work done.
  {
    std::lock_guard<std::mutex> lock(request->result_mutex);
    request->canceled.store(true, std::memory_order_release);
  }
  request->result_ready.notify_all();
}
}

int Query::RemainingMillis() const {
  if (!Active()) return 0;
  auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
  return static_cast<int>(std::max<int64_t>(0, std::min<int64_t>(left, 3000)));
}

bool QueryPool::Start() {
  PruneOnExit prune{this};  // Destroy after the native mutex owners below.
  const auto deadline = Clock::now() + std::chrono::seconds(3);
  std::unique_lock<std::timed_mutex> lifecycle(lifecycle_, std::defer_lock);
  if (!lifecycle.try_lock_until(deadline)) return false;
  std::unique_lock<std::timed_mutex> lock(mutex_, std::defer_lock);
  if (!lock.try_lock_until(deadline) || stopping_) return false;
  if (started_) return accepting_;
  started_ = true;
  for (size_t i = 0; i < kWorkers; ++i) {
    threads_[i] = spawn_ != nullptr ? spawn_(ThreadEntry, this)
                                   : CreateThread(nullptr, 0, ThreadEntry, this, 0, nullptr);
    if (threads_[i] == nullptr) {
      stopping_ = true;
      lock.unlock();
      DrainPruneRequests();
      changed_.notify_all();
      JoinThreads(deadline);  // life-cycle ownership stays serialized
      // Partial startup is not reported as a working provider.
      return false;
    }
  }
  accepting_ = true;
  return true;
}

void QueryPool::PruneLocked() {
  queue_.erase(std::remove_if(queue_.begin(), queue_.end(), [](const auto& item) {
    if (item->Active()) return false;
    // Window retirement publishes a dead epoch before entering the pool. Any
    // intervening prune owns the queued caller's final cancellation wakeup.
    CancelRequest(item);
    return true;
  }), queue_.end());
}

void QueryPool::DrainPruneRequests() {
  while (prune_requested_.load(std::memory_order_acquire)) {
    if (!mutex_.try_lock()) return;
    // A timeout publishes cancellation before requesting cleanup. If another
    // owner holds the pool mutex, that owner drains the request after unlock.
    // Recheck after releasing it so a racing timeout cannot lose its handoff.
    prune_requested_.exchange(false, std::memory_order_acq_rel);
    PruneLocked();
    mutex_.unlock();
  }
}

bool QueryPool::Run(const std::shared_ptr<Query>& request) {
  // Nested callbacks must not consume every worker while waiting for that
  // same fixed pool. Rejection preserves the caller's original deadline.
  if (g_executing_query || request->submitted.exchange(true) || !request->Active()) return false;
  PruneOnExit prune{this};
  std::unique_lock<std::timed_mutex> lock(mutex_, std::defer_lock);
  if (!lock.try_lock_until(request->deadline)) return false;
  PruneLocked();
  if (!request->Active() || !accepting_ || stopping_ || queue_.size() >= kQueued || next_token_ == 0) return false;
  request->token = next_token_++;
  queue_.push_back(request);
  lock.unlock();
  DrainPruneRequests();
  changed_.notify_one();
  std::unique_lock<std::mutex> result_lock(request->result_mutex);
  if (!request->result_ready.wait_until(result_lock, request->deadline, [&] {
        return request->done || request->canceled.load(std::memory_order_acquire);
      })) {
    request->canceled.store(true, std::memory_order_release);
    // Pruning may cancel this same request. Keep the only nested lock order
    // pool -> result, including when a queued caller reaches its deadline.
    result_lock.unlock();
    prune_requested_.store(true, std::memory_order_release);
    changed_.notify_all();
    return false;
  }
  return request->done && request->Active() && request->okay;
}

DWORD WINAPI QueryPool::ThreadEntry(void* value) {
  auto* self = static_cast<QueryPool*>(value);
  self->Worker(self->next_worker_.fetch_add(1));
  return 0;
}

void QueryPool::Worker(size_t slot) {
  if (slot >= kWorkers) return;
  for (;;) {
    std::shared_ptr<Query> request;
    {
      PruneOnExit prune{this};
      std::unique_lock<std::timed_mutex> lock(mutex_);
      changed_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
      PruneLocked();
      if (stopping_ && queue_.empty()) return;
      if (queue_.empty()) continue;
      request = queue_.front();
      queue_.pop_front();
      active_[slot] = request;
    }
    // No pool/request/window-registry mutex is held across JNI, callbacks or
    // DetachCurrentThread. execute_ must destroy its ScopedEnv before return.
    if (request->Active()) {
      g_executing_query = true;
      execute_(*request);
      g_executing_query = false;
    }
    {
      std::lock_guard<std::mutex> result_lock(request->result_mutex);
      request->done = true;
    }
    request->result_ready.notify_all();
    {
      PruneOnExit prune{this};
      std::lock_guard<std::timed_mutex> lock(mutex_);
      active_[slot].reset();
    }
    changed_.notify_all();
  }
}

void QueryPool::Retire(const std::shared_ptr<WindowEpoch>& window) {
  if (!window) return;
  window->alive.store(false, std::memory_order_release);
  PruneOnExit prune{this};
  std::lock_guard<std::timed_mutex> lock(mutex_);
  for (const auto& request : active_) if (request && request->window == window) {
    CancelRequest(request);
  }
  PruneLocked();
  changed_.notify_all();
}

int QueryPool::Remaining(uint64_t token) {
  if (token == 0) return 0;
  PruneOnExit prune{this};
  std::lock_guard<std::timed_mutex> lock(mutex_);
  for (const auto& request : active_) if (request && request->token == token) return request->RemainingMillis();
  return 0;
}

bool QueryPool::Stop() {
  if (g_executing_query) return false;  // never wait for the current callback
  PruneOnExit prune{this};
  const auto deadline = Clock::now() + std::chrono::seconds(3);
  std::unique_lock<std::timed_mutex> lifecycle(lifecycle_, std::defer_lock);
  if (!lifecycle.try_lock_until(deadline)) return false;
  std::unique_lock<std::timed_mutex> lock(mutex_, std::defer_lock);
  if (!lock.try_lock_until(deadline)) return false;
  accepting_ = false;
  stopping_ = true;
  for (const auto& request : queue_) CancelRequest(request);
  queue_.clear();
  for (const auto& request : active_) if (request) CancelRequest(request);
  changed_.notify_all();
  if (!changed_.wait_until(lock, deadline, [&] {
        return std::none_of(active_.begin(), active_.end(), [](const auto& item) { return item != nullptr; });
      })) return false;
  lock.unlock();
  DrainPruneRequests();
  return JoinThreads(deadline);
}

bool QueryPool::JoinThreads(Clock::time_point deadline) {
  // Caller owns lifecycle_, so concurrent Stop never races/double-closes a
  // handle, even after the queue mutex is released for the bounded joins.
  for (HANDLE& thread : threads_) if (thread != nullptr) {
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (left < 0 || WaitForSingleObject(thread, static_cast<DWORD>(left)) != WAIT_OBJECT_0) return false;
    CloseHandle(thread);
    thread = nullptr;
  }
  return true;
}

size_t QueryPool::ActiveCount() {
  PruneOnExit prune{this};
  std::lock_guard<std::timed_mutex> lock(mutex_);
  return static_cast<size_t>(std::count_if(active_.begin(), active_.end(), [](const auto& item) { return item != nullptr; }));
}
size_t QueryPool::QueuedCount() {
  PruneOnExit prune{this};
  std::lock_guard<std::timed_mutex> lock(mutex_);
  return queue_.size();
}
}  // namespace gesher::accessibility
