// Gesher: OP_RECORD_AUDIO sessions of app recorders (record_op.h).

#include "record_op.h"

#include <atomic>
#include <map>
#include <mutex>

namespace gesher::media {
namespace {

class RecordingOp final : public CaptureAccess {
 public:
  explicit RecordingOp(int64_t cookie) : cookie_(cookie) {}
  ~RecordingOp() override;
  bool muted() const override { return muted_.load(std::memory_order_acquire); }

  const int64_t cookie_;
  std::atomic<bool> muted_{true};
  int64_t handle_ = 0;
  RecordingOpHost host_;
};

std::mutex g_mu;
RecordingOpHost g_host;                       // under g_mu
std::map<int64_t, RecordingOp*> g_sessions;   // under g_mu; removed before destruction
int64_t g_next_cookie = 0;                    // under g_mu

RecordingOp::~RecordingOp() {
  {
    std::lock_guard<std::mutex> lock(g_mu);
    g_sessions.erase(cookie_);
  }
  if (handle_ != 0 && host_.finish != nullptr) host_.finish(handle_);
}

}  // namespace

void SetRecordingOpHost(RecordingOpHost host) {
  {
    std::lock_guard<std::mutex> lock(g_mu);
    g_host = host;
  }
  const bool complete = host.start != nullptr && host.finish != nullptr;
  SetCaptureAccessGate(complete ? StartRecordingOp : nullptr);
}

void SetRecordingOpMuted(int64_t cookie, bool muted) {
  std::lock_guard<std::mutex> lock(g_mu);
  auto it = g_sessions.find(cookie);
  if (it != g_sessions.end()) it->second->muted_.store(muted, std::memory_order_release);
}

std::shared_ptr<CaptureAccess> StartRecordingOp() {
  std::shared_ptr<RecordingOp> op;
  RecordingOpHost host;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    host = g_host;
    if (host.start == nullptr || host.finish == nullptr) return nullptr;
    op = std::make_shared<RecordingOp>(++g_next_cookie);
    // Registered first: the host reports the initial state during its start.
    g_sessions[op->cookie_] = op.get();
  }
  const int64_t handle = host.start(op->cookie_);
  if (handle == 0) return nullptr;  // the session unregisters as it is destroyed
  op->handle_ = handle;
  op->host_ = host;
  return op;
}

}  // namespace gesher::media
