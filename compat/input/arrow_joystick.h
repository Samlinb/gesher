// Gesher: the arrow keys as a touch joystick (docs/input.md, "Arrow keys as a
// touch joystick"). For an app the user opted in (`gesher-app keys PACKAGE
// touch`), the arrow keys stop being DPAD keys and become one finger on the
// touchscreen: the first arrow pressed puts it down at the anchor, the arrows
// held drag it a radius away in their direction (two at once: a diagonal), and
// releasing the last one lifts it. Games that only read an on-screen joystick
// can then be played from the keyboard. While that finger is down, the left
// mouse button is a second finger, so the player can tap the game's buttons
// with the mouse while moving.
//
// The joystick only produces touch WindowEvents (kTouchDown/Move/Up, client
// pixels, reserved pointer ids); Translator sends them through the same touch
// path as the window's own contacts, so they share Android pointer ids and one
// gesture with real touches. It depends on nothing but WindowEvent, so it is
// tested on the host (tools/test_arrow_joystick_contracts.py).
#pragma once

#include <stdint.h>

#include <cmath>
#include <vector>

#include "gesher_window.h"

namespace gesher {
namespace input {

struct ArrowTouchConfig {
  bool enabled = false;
  // The anchor, as fractions of the client area's width and height.
  float anchor_x = 0.2f;
  float anchor_y = 0.75f;
  // How far the finger is dragged, as a fraction of the client area's shorter side.
  float radius = 0.12f;
};

class ArrowJoystick {
 public:
  // Windows pointer ids of the synthetic contacts; WM_POINTER ids are small.
  static constexpr int32_t kArrowPointer = 0x7fff0001;
  static constexpr int32_t kMousePointer = 0x7fff0002;

  // A new configuration lifts a finger that is down.
  void Configure(const ArrowTouchConfig& config, std::vector<WindowEvent>* out) {
    Lift(out);
    config_ = Sanitized(config);
  }
  const ArrowTouchConfig& config() const { return config_; }

  void SetClientSize(int32_t width, int32_t height) {
    width_ = width > 0 ? width : 0;
    height_ = height > 0 ? height : 0;
  }

  // A kKeyDown/kKeyUp. True when the joystick takes it (no DPAD key is sent);
  // appends the contacts it moves to `out`. `can_start`: whether a finger may
  // go down now (no mouse button or pen gesture in progress, no pinch).
  bool Key(const WindowEvent& event, bool can_start, std::vector<WindowEvent>* out) {
    const int32_t bit = Bit(event.key);
    if (bit == 0) return false;
    can_start_ = can_start;
    const bool down = event.type == WindowEvent::kKeyDown;
    if (!down) {
      // An arrow that went down as a DPAD key goes up as one.
      if ((keyed_ & bit) != 0) {
        keyed_ &= ~bit;
        return false;
      }
      // The release of an arrow the joystick lifted (focus lost) sends nothing:
      // no DPAD key went down for it.
      if ((lifted_ & bit) != 0) {
        lifted_ &= ~bit;
        return true;
      }
      // A release of an arrow the joystick holds is its own, whatever else changed.
      if ((held_ & bit) == 0) return false;
      held_ &= ~bit;
      Update(event, out);
      return true;
    }
    if ((keyed_ & bit) != 0) {
      if (event.repeat != 0) return false;  // a DPAD key's auto-repeat
      keyed_ &= ~bit;  // a new press (the release went elsewhere): decided again
    }
    lifted_ &= ~bit;
    if ((held_ & bit) != 0) {
      // Auto-repeat: the finger stays where the arrows point (the client area
      // may have changed size), or, canceled meanwhile (Forget), goes down again.
      Update(event, out);
      return true;
    }
    // Shortcuts (Ctrl+arrow, Alt+arrow) stay keys, as does everything when the
    // joystick is off, the window has no size yet, or another gesture holds
    // the input; such an arrow stays a DPAD key until it is released.
    const int32_t m = NormalizeModifiers(event.modifiers);
    if (!config_.enabled || width_ == 0 || height_ == 0
        || (m & (kModifierCtrl | kModifierAlt | kModifierMeta)) != 0
        || (held_ == 0 && !can_start)) {
      keyed_ |= bit;
      return false;
    }
    held_ |= bit;
    Update(event, out);
    return true;
  }

  // A mouse event. True when it is the second finger (left button pressed
  // while the arrow finger is down, until that button is released). Other
  // buttons, the wheel and the pointer's leaving stay the mouse's.
  bool Mouse(const WindowEvent& event, std::vector<WindowEvent>* out) {
    if (mouse_gone_) {
      // The mouse finger was lifted or canceled while the left button was
      // down: the rest of that press is still not the app's mouse.
      switch (event.type) {
        case WindowEvent::kMouseMove:
          if ((event.button & 1) != 0) return true;
          mouse_gone_ = false;  // released where the window did not see it
          return false;
        case WindowEvent::kMouseUp:
          if (event.button != 1) return false;
          mouse_gone_ = false;
          return true;
        case WindowEvent::kMouseDown:
        case WindowEvent::kMouseCancel:
          mouse_gone_ = false;
          break;
        default:
          return false;
      }
    }
    switch (event.type) {
      case WindowEvent::kMouseDown:
        if (event.button != 1 || mouse_down_ || !arrow_down_) return false;
        mouse_down_ = true;
        out->push_back(Contact(WindowEvent::kTouchDown, kMousePointer, event.x, event.y, event));
        return true;
      case WindowEvent::kMouseMove:
        if (!mouse_down_) return false;
        out->push_back(Contact(WindowEvent::kTouchMove, kMousePointer, event.x, event.y, event));
        return true;
      case WindowEvent::kMouseUp:
        if (!mouse_down_ || event.button != 1) return false;
        mouse_down_ = false;
        out->push_back(Contact(WindowEvent::kTouchUp, kMousePointer, event.x, event.y, event));
        return true;
      case WindowEvent::kMouseCancel:
        // Lifts the mouse finger; the mouse's own state is canceled too.
        if (mouse_down_) {
          mouse_down_ = false;
          out->push_back(Contact(WindowEvent::kTouchUp, kMousePointer, mouse_x_, mouse_y_, event));
        }
        return false;
      default:
        return false;
    }
  }

  // The touch path refused a finger's DOWN (every pointer in use): it is not down.
  void Rejected(int32_t pointer) {
    if (pointer == kArrowPointer) arrow_down_ = false;
    if (pointer == kMousePointer && mouse_down_) {
      mouse_down_ = false;
      mouse_gone_ = true;
    }
  }

  // Focus lost, the window hidden or reconfigured: lifts both fingers. The
  // arrows held are forgotten; pressing one again puts the finger down again.
  void Lift(std::vector<WindowEvent>* out) {
    WindowEvent none;
    if (mouse_down_) {
      out->push_back(Contact(WindowEvent::kTouchUp, kMousePointer, mouse_x_, mouse_y_, none));
      mouse_down_ = false;
      mouse_gone_ = true;  // the left button is still down
    }
    if (arrow_down_) {
      out->push_back(Contact(WindowEvent::kTouchUp, kArrowPointer, x_, y_, none));
      arrow_down_ = false;
    }
    lifted_ |= held_;
    held_ = 0;
  }

  // The touch gesture was canceled (every contact is gone): the fingers are
  // no longer down. Arrows still held put it down again at their next change
  // or auto-repeat.
  void Forget() {
    arrow_down_ = false;
    mouse_gone_ = mouse_gone_ || mouse_down_;
    mouse_down_ = false;
  }

  bool arrow_down() const { return arrow_down_; }
  bool mouse_down() const { return mouse_down_; }

 private:
  static constexpr int32_t kLeft = 1, kUp = 2, kRight = 4, kDown = 8;

  static int32_t Bit(int32_t vk) {
    switch (vk) {
      case 0x25: return kLeft;   // VK_LEFT
      case 0x26: return kUp;     // VK_UP
      case 0x27: return kRight;  // VK_RIGHT
      case 0x28: return kDown;   // VK_DOWN
      default: return 0;
    }
  }

  static float Clamp(float value, float low, float high, float fallback) {
    if (!(value >= low && value <= high)) return fallback;  // also NaN
    return value;
  }

  static ArrowTouchConfig Sanitized(const ArrowTouchConfig& c) {
    ArrowTouchConfig d;
    ArrowTouchConfig r = c;
    r.anchor_x = Clamp(c.anchor_x, 0.0f, 1.0f, d.anchor_x);
    r.anchor_y = Clamp(c.anchor_y, 0.0f, 1.0f, d.anchor_y);
    r.radius = Clamp(c.radius, 0.01f, 0.5f, d.radius);
    return r;
  }

  WindowEvent Contact(int32_t type, int32_t pointer, float x, float y,
                      const WindowEvent& cause) {
    if (pointer == kMousePointer) {
      mouse_x_ = x;
      mouse_y_ = y;
    }
    WindowEvent e;
    e.type = type;
    e.pointer = pointer;
    e.tool = 1;  // a finger
    e.x = x;
    e.y = y;
    e.modifiers = cause.modifiers;
    e.time_ms = cause.time_ms;
    return e;
  }

  // Moves the arrow finger to where the arrows held point.
  void Update(const WindowEvent& cause, std::vector<WindowEvent>* out) {
    if (held_ == 0) {
      if (arrow_down_) {
        out->push_back(Contact(WindowEvent::kTouchUp, kArrowPointer, x_, y_, cause));
        arrow_down_ = false;
      }
      return;
    }
    if (!arrow_down_ && !can_start_) return;  // down at a later change, if it may
    const float ax = config_.anchor_x * static_cast<float>(width_);
    const float ay = config_.anchor_y * static_cast<float>(height_);
    const float shorter = static_cast<float>(width_ < height_ ? width_ : height_);
    float dx = static_cast<float>(((held_ & kRight) ? 1 : 0) - ((held_ & kLeft) ? 1 : 0));
    float dy = static_cast<float>(((held_ & kDown) ? 1 : 0) - ((held_ & kUp) ? 1 : 0));
    const float length = std::sqrt(dx * dx + dy * dy);
    if (length > 0) {
      dx /= length;
      dy /= length;
    }
    const float x = ax + dx * config_.radius * shorter;
    const float y = ay + dy * config_.radius * shorter;
    if (!arrow_down_) {
      // Down at the anchor, then the drag: an on-screen joystick measures the
      // drag from where the finger came down.
      x_ = ax;
      y_ = ay;
      out->push_back(Contact(WindowEvent::kTouchDown, kArrowPointer, x_, y_, cause));
      arrow_down_ = true;
    }
    if (x == x_ && y == y_) return;
    x_ = x;
    y_ = y;
    out->push_back(Contact(WindowEvent::kTouchMove, kArrowPointer, x_, y_, cause));
  }

  ArrowTouchConfig config_;
  int32_t width_ = 0, height_ = 0;
  int32_t held_ = 0;    // kLeft | kUp | kRight | kDown
  int32_t keyed_ = 0;   // sent as DPAD keys, their releases still to come
  int32_t lifted_ = 0;  // held when Lift ran, their releases still to come
  bool arrow_down_ = false;
  float x_ = 0, y_ = 0;  // the arrow finger, client pixels
  bool mouse_down_ = false;
  bool mouse_gone_ = false;  // lifted (Lift, Forget, Rejected) before the left button's release
  bool can_start_ = true;   // Key's last can_start
  float mouse_x_ = 0, mouse_y_ = 0;
};

}  // namespace input
}  // namespace gesher
