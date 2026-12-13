// Gesher: an input connection, a Gesher window's input published on an
// InputChannel (gesher_input.h, docs/input.md).
#pragma once

#include <stdint.h>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <input/InputTransport.h>

#include "gesher_input.h"
#include "gesher_window.h"
#include "ime.h"
#include "text_input.h"
#include "translate.h"

namespace gesher {
namespace input {

struct ConnectionOptions {
  TranslateOptions translate;
  int32_t display_id = 0;
  int32_t max_in_flight = 32;
  bool initial_focus = false;
  // Window events that are not input, and focus changes, on the
  // connection's thread.
  std::function<void(const WindowEvent&)> on_window_event;
  // Runs on the connection's thread as it ends (a JNI caller detaches it
  // from the VM).
  std::function<void()> on_thread_exit;
  // Text for the focused editor (text_input.h), on the connection's thread,
  // in order with the input events: each waits until the events before it
  // are finished, and the events after it wait until FinishTextEvent(seq)
  // (or a second). Without it, typed text goes to on_window_event as kChar
  // events, one per UTF-16 unit, and compositions are dropped.
  std::function<void(const TextEvent& event, uint32_t seq)> on_text_event;
};

class Connection {
 public:
  // Starts the connection's thread. `window` must outlive the connection.
  Connection(Window* window, std::shared_ptr<android::InputChannel> channel,
             ConnectionOptions options);
  ~Connection();  // stops and joins the thread

  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  // Handles `event` on the connection's thread as if the window had queued it.
  void Inject(const WindowEvent& event);
  gesher_input_stats Stats() const;

  // The window's input method side (ime.h); any thread.
  void SetTextInput(const TextInputState& state);
  void SetDocument(TextDocument document);
  void SetGeometry(TextGeometry geometry);
  int32_t RunTextServiceTest();
  void SetCaret(int32_t x, int32_t y, int32_t width, int32_t height, int32_t epoch);
  void CompleteComposition(bool cancel);
  int32_t ShowTouchKeyboard(bool show);
  // The text event `seq` (on_text_event) is applied: what follows it may go.
  void FinishTextEvent(uint32_t seq);
  // The arrow keys as a touch joystick (arrow_joystick.h), from the next
  // event on; any thread.
  void SetArrowTouch(const ArrowTouchConfig& config);

 private:
  void Run();
  void Handle(const WindowEvent& event);
  void Enqueue(const AndroidEvent& event);
  void ReadResponses();
  void SendPending();
  void HandleText(const TextEvent& event);
  android::status_t Publish(uint32_t seq, const AndroidEvent& event);
  int64_t EventTime(const WindowEvent& event);

  Window* window_;
  std::unique_ptr<ImeWindow> ime_;
  std::shared_ptr<android::InputChannel> channel_;
  android::InputPublisher publisher_;
  ConnectionOptions options_;
  Translator translator_;

  int wake_fd_ = -1;  // eventfd: Inject and the destructor
  std::mutex mutex_;
  std::deque<WindowEvent> injected_;
  bool stop_ = false;
  bool arrow_touch_changed_ = false;  // guarded by mutex_
  ArrowTouchConfig arrow_touch_;      // guarded by mutex_

  // The connection's thread only.
  std::deque<AndroidEvent> pending_;
  std::unordered_set<uint32_t> in_flight_;
  uint32_t next_seq_ = 1;
  int32_t next_event_id_ = 1;
  int64_t last_time_ = 0;
  // Text events waiting in pending_ (AndroidEvent::kText's text_id).
  std::unordered_map<uint32_t, TextEvent> texts_;
  uint32_t next_text_id_ = 1;
  uint32_t text_seq_ = 0;       // the last text event handed out
  bool text_waiting_ = false;   // until it is finished (or text_deadline_)
  int64_t text_deadline_ = 0;
  std::atomic<uint32_t> text_finished_{0};

  std::atomic<uint64_t> published_{0}, finished_{0}, handled_{0}, dropped_{0};
  std::atomic<uint64_t> in_flight_count_{0};

  std::thread thread_;
};

}  // namespace input
}  // namespace gesher
