// Coalesce posted UI invalidations; a failed post must leave the next frame retryable.
#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>
#include <utility>

namespace gesher::media {

class FrameInvalidation {
 public:
  enum class Result { kPosted, kCoalesced, kNoEnv, kNoView, kJavaFailure };

  template <typename Post>
  Result Request(Post&& post) {
    uint64_t ticket;
    {
      std::lock_guard lock(mutex_);
      // postInvalidate returns normally even when the view has no AttachInfo.
      // Allow a subsequent frame to recover a lost post without depending on
      // a focus or resize event. Never duplicate a post still inside Java.
      if (pending_ && (posting_ || Clock::now() < retry_)) return Result::kCoalesced;
      pending_ = posting_ = true;
      ticket = ++generation_;
    }
    const Result result = std::forward<Post>(post)();
    std::lock_guard lock(mutex_);
    if (generation_ == ticket) {
      posting_ = false;
      pending_ = result == Result::kPosted;
      retry_ = Clock::now() + std::chrono::milliseconds(100);
    }
    return result;
  }

  template <typename Bind>
  void Acknowledge(Bind&& bind) {
    std::forward<Bind>(bind)();
    std::lock_guard lock(mutex_);
    ++generation_;
    posting_ = pending_ = false;
  }

 private:
  using Clock = std::chrono::steady_clock;
  std::mutex mutex_;
  uint64_t generation_ = 0;
  bool pending_ = false, posting_ = false;
  Clock::time_point retry_{};
};

}  // namespace gesher::media
