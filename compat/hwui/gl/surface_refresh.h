// One pending redraw per consumer. Only RenderThread can acquire a strong
// reference to a target. A newer traversal or a stopped window revokes it.
#pragma once

#include <memory>
#include <mutex>

namespace gesher::hwui {
struct RedrawTarget;
class SurfaceRefresh : public std::enable_shared_from_this<SurfaceRefresh> {
 public:
  void BindCurrent();
  void Request();
  void Detach() {
    std::lock_guard lock(mutex_);
    detached_ = true;
    target_.reset();
  }
 private:
  std::mutex mutex_;
  std::weak_ptr<RedrawTarget> target_;
  bool queued_ = false;
  bool detached_ = false;
};
}  // namespace gesher::hwui
