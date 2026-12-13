// Gesher: Win32 window input to Android input events (docs/input.md).
// The translation is a pure function of the WindowEvents and the translator's
// state (buttons held, hovering, touch pointers, key repeats), so it is
// tested without a channel; connection.cc publishes what it produces.
#pragma once

#include <stdint.h>

#include <vector>

#include <input/Input.h>

#include "arrow_joystick.h"
#include "gesher_window.h"
#include "key_history.h"

namespace gesher {
namespace input {

// Device ids: keys come from Android's virtual keyboard (KeyCharacterMap
// VIRTUAL_KEYBOARD, whose map is Generic.kcm here), so
// KeyEvent.getUnicodeChar() and KeyCharacterMap.load(deviceId) find a map.
constexpr int32_t kKeyboardDeviceId = -1;
constexpr int32_t kMouseDeviceId = 1;
constexpr int32_t kTouchDeviceId = 2;
constexpr int32_t kStylusDeviceId = 3;

// What to publish.
struct AndroidEvent {
  // kText: a text event (text_input.h) for the connection's on_text_event,
  // in order with the input events.
  enum Kind { kKey, kMotion, kFocus, kText } kind = kKey;
  int32_t device_id = 0;
  int32_t source = 0;
  int32_t action = 0;
  int32_t flags = 0;
  int32_t meta_state = 0;
  int64_t down_time = 0;   // ns, SYSTEM_TIME_MONOTONIC
  int64_t event_time = 0;  // ns
  // Keys.
  int32_t key_code = 0;
  int32_t scan_code = 0;
  int32_t repeat_count = 0;
  // Motions.
  int32_t action_button = 0;
  int32_t button_state = 0;
  android::MotionClassification classification = android::MotionClassification::NONE;
  float cursor_x = 0, cursor_y = 0;  // AMOTION_EVENT_INVALID_CURSOR_POSITION for touch
  uint32_t pointer_count = 0;
  android::PointerProperties properties[MAX_POINTERS];
  android::PointerCoords coords[MAX_POINTERS];
  // Focus.
  bool has_focus = false;
  // Text: the connection's id of the text event.
  uint32_t text_id = 0;

  // A motion that can replace an earlier one still waiting to be sent (a
  // move or hover move of the same device and pointers).
  bool IsCoalescibleMove() const;
};

struct TranslateOptions {
  float scale = 1.0f;
  float offset_x = 0, offset_y = 0;
};

// Windows virtual-key code (with the scan code's extended bit, 0x100, which
// tells right Ctrl/Alt and the navigation block from the numeric keypad's
// keys) to Android key code; AKEYCODE_UNKNOWN if there is none.
int32_t KeyCodeFromVirtualKey(int32_t vk, int32_t scan);
// Windows scan code (set 1, 0x100 for E0-prefixed keys) to the Linux key code
// Android reports as KeyEvent.getScanCode(); 0 if unknown.
int32_t LinuxScanCode(int32_t scan);
// WindowModifier bits to Android META_*_ON. Generic-only legacy input
// retains its left-side fallback; explicit sides remain distinct.
int32_t MetaState(int32_t modifiers);

class Translator {
 public:
  explicit Translator(const TranslateOptions& options) : options_(options) {}

  // Appends the Android events for `event` to `out` (none for events that
  // are not input: resize, close, characters). `now_ns` is the event's time
  // on SYSTEM_TIME_MONOTONIC.
  void Translate(const WindowEvent& event, int64_t now_ns, std::vector<AndroidEvent>* out);

  // Whether `event` is input this translator handles (false for kResize,
  // kClose and kChar).
  static bool IsInput(const WindowEvent& event);

  // The arrow keys as a touch joystick (arrow_joystick.h). A change lifts a
  // finger the joystick holds; its UP is appended to `out`.
  void SetArrowTouch(const ArrowTouchConfig& config, int64_t now_ns,
                     std::vector<AndroidEvent>* out);
  // The client area's size in pixels (kResize), where the joystick's anchor is.
  void SetClientSize(int32_t width, int32_t height) { arrows_.SetClientSize(width, height); }

 private:
  struct Touch {
    int32_t windows_id;
    int32_t android_id;
    float x, y;
  };

  void Mouse(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out);
  void Key(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out);
  void TouchEvent(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out);
  // Sends the joystick's contacts through TouchEvent; returns `taken`.
  bool Contacts(bool taken, std::vector<WindowEvent>* contacts, int64_t t,
                std::vector<AndroidEvent>* out);
  // The joystick's share of Translate: true when it took the key or mouse event.
  bool ArrowKey(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out);
  bool ArrowMouse(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out);
  void LiftArrows(int64_t t, std::vector<AndroidEvent>* out);
  // The window's own touch contacts.
  void WindowTouch(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out);
  void PinchEvent(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out);
  void CancelPinch(int64_t t, int32_t meta, std::vector<AndroidEvent>* out);
  void Outside(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out);
  AndroidEvent MouseMotion(int32_t action, float x, float y, int64_t t, int32_t meta) const;
  AndroidEvent TouchMotion(int32_t action, int64_t t, int32_t meta) const;
  AndroidEvent PinchMotion(int32_t action, uint32_t pointer_count, float half_span,
                           float scale_factor, int64_t t, int32_t meta) const;
  float X(float x) const { return x * options_.scale + options_.offset_x; }
  float Y(float y) const { return y * options_.scale + options_.offset_y; }

  TranslateOptions options_;
  // Mouse.
  int32_t buttons_ = 0;  // AMOTION_EVENT_BUTTON_* held
  bool hovering_ = false;
  bool has_last_ = false;
  float last_x_ = 0, last_y_ = 0;  // window pixels
  int64_t mouse_down_time_ = 0;
  // Touchpad pinch.
  bool pinching_ = false;
  float pinch_anchor_x_ = 0, pinch_anchor_y_ = 0;  // window pixels
  float pinch_half_span_ = 250.0f;                 // Android pixels
  int64_t pinch_down_time_ = 0;
  // Keys.
  KeyHistory key_history_;
  // Touch.
  std::vector<Touch> touches_;  // by Android id
  int32_t touch_tool_ = 1;      // the gesture's first contact: 1 finger, 2 pen
  int64_t touch_down_time_ = 0;
  // The arrow keys' (and while they hold it, the left button's) fingers.
  ArrowJoystick arrows_;
};

}  // namespace input
}  // namespace gesher
