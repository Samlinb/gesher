// Gesher: Win32 window input to Android input events. See translate.h and
// docs/input.md.

#include "translate.h"

#include <android/input.h>
#include <android/keycodes.h>

#include <algorithm>
#include <cmath>

namespace gesher {
namespace input {

using android::PointerCoords;
using android::PointerProperties;
using android::ToolType;

namespace {

// Windows virtual-key codes (winuser.h); the translation does not include
// windows.h, so it builds and tests anywhere.
enum : int32_t {
  kVkBack = 0x08, kVkTab = 0x09, kVkClear = 0x0C, kVkReturn = 0x0D, kVkShift = 0x10,
  kVkControl = 0x11, kVkMenu = 0x12, kVkPause = 0x13, kVkCapital = 0x14, kVkEscape = 0x1B,
  kVkSpace = 0x20, kVkPrior = 0x21, kVkNext = 0x22, kVkEnd = 0x23, kVkHome = 0x24,
  kVkLeft = 0x25, kVkUp = 0x26, kVkRight = 0x27, kVkDown = 0x28, kVkSnapshot = 0x2C,
  kVkInsert = 0x2D, kVkDelete = 0x2E, kVkHelp = 0x2F, kVkLWin = 0x5B, kVkRWin = 0x5C,
  kVkApps = 0x5D, kVkSleep = 0x5F, kVkNumpad0 = 0x60, kVkMultiply = 0x6A, kVkAdd = 0x6B,
  kVkSeparator = 0x6C, kVkSubtract = 0x6D, kVkDecimal = 0x6E, kVkDivide = 0x6F, kVkF1 = 0x70,
  kVkF12 = 0x7B, kVkNumLock = 0x90, kVkScroll = 0x91, kVkLShift = 0xA0, kVkRShift = 0xA1,
  kVkLControl = 0xA2, kVkRControl = 0xA3, kVkLMenu = 0xA4, kVkRMenu = 0xA5,
  kVkBrowserBack = 0xA6, kVkBrowserForward = 0xA7, kVkBrowserRefresh = 0xA8,
  kVkBrowserSearch = 0xAA, kVkBrowserHome = 0xAC, kVkVolumeMute = 0xAD,
  kVkVolumeDown = 0xAE, kVkVolumeUp = 0xAF, kVkMediaNextTrack = 0xB0,
  kVkMediaPrevTrack = 0xB1, kVkMediaStop = 0xB2, kVkMediaPlayPause = 0xB3,
  kVkLaunchMail = 0xB4, kVkOem1 = 0xBA, kVkOemPlus = 0xBB, kVkOemComma = 0xBC,
  kVkOemMinus = 0xBD, kVkOemPeriod = 0xBE, kVkOem2 = 0xBF, kVkOem3 = 0xC0,
  kVkOem4 = 0xDB, kVkOem5 = 0xDC, kVkOem6 = 0xDD, kVkOem7 = 0xDE, kVkOem102 = 0xE2,
};

constexpr int32_t kExtended = 0x100;  // the scan code's E0 prefix

// Touchpad pinch-to-zoom geometry (Android pixels). Starting at 250px half-span
// (500px total span) stays above ScaleGestureDetector's minSpan (27 mm, about
// 290px at 272 dpi, 430px at 400 dpi) at desktop densities while leaving room
// to pinch in or out. ACTION_DOWN places pointer 0 at the exact cursor
// point so ViewGroup hit-testing targets the view under the cursor.
constexpr float kInitialPinchHalfSpan = 250.0f;
constexpr float kMinPinchHalfSpan = 10.0f;
constexpr float kMaxPinchHalfSpan = 10000.0f;
constexpr float kMinPinchStepFactor = 0.1f;
constexpr float kMaxPinchStepFactor = 10.0f;
constexpr float kPinchFactorEpsilon = 1e-4f;

// WindowEvent buttons (1 left, 2 right, 4 middle) are Android's
// AMOTION_EVENT_BUTTON_PRIMARY, _SECONDARY and _TERTIARY already.
static_assert(AMOTION_EVENT_BUTTON_PRIMARY == 1 && AMOTION_EVENT_BUTTON_SECONDARY == 2 &&
              AMOTION_EVENT_BUTTON_TERTIARY == 4);

}  // namespace

int32_t KeyCodeFromVirtualKey(int32_t vk, int32_t scan) {
  const bool extended = (scan & kExtended) != 0;
  if (vk >= 'A' && vk <= 'Z') return AKEYCODE_A + (vk - 'A');
  if (vk >= '0' && vk <= '9') return AKEYCODE_0 + (vk - '0');
  if (vk >= kVkNumpad0 && vk <= kVkNumpad0 + 9) return AKEYCODE_NUMPAD_0 + (vk - kVkNumpad0);
  if (vk >= kVkF1 && vk <= kVkF12) return AKEYCODE_F1 + (vk - kVkF1);
  switch (vk) {
    case kVkBack: return AKEYCODE_DEL;
    case kVkTab: return AKEYCODE_TAB;
    case kVkClear: return AKEYCODE_CLEAR;
    case kVkReturn: return extended ? AKEYCODE_NUMPAD_ENTER : AKEYCODE_ENTER;
    case kVkShift: return (scan & 0xff) == 0x36 ? AKEYCODE_SHIFT_RIGHT : AKEYCODE_SHIFT_LEFT;
    case kVkLShift: return AKEYCODE_SHIFT_LEFT;
    case kVkRShift: return AKEYCODE_SHIFT_RIGHT;
    case kVkControl: return extended ? AKEYCODE_CTRL_RIGHT : AKEYCODE_CTRL_LEFT;
    case kVkLControl: return AKEYCODE_CTRL_LEFT;
    case kVkRControl: return AKEYCODE_CTRL_RIGHT;
    case kVkMenu: return extended ? AKEYCODE_ALT_RIGHT : AKEYCODE_ALT_LEFT;
    case kVkLMenu: return AKEYCODE_ALT_LEFT;
    case kVkRMenu: return AKEYCODE_ALT_RIGHT;
    case kVkPause: return AKEYCODE_BREAK;
    case kVkCapital: return AKEYCODE_CAPS_LOCK;
    case kVkEscape: return AKEYCODE_ESCAPE;
    case kVkSpace: return AKEYCODE_SPACE;
    // The navigation block; without the extended bit these are the numeric
    // keypad's keys with Num Lock off, which Android reports the same way.
    case kVkPrior: return AKEYCODE_PAGE_UP;
    case kVkNext: return AKEYCODE_PAGE_DOWN;
    case kVkEnd: return AKEYCODE_MOVE_END;
    case kVkHome: return AKEYCODE_MOVE_HOME;
    case kVkLeft: return AKEYCODE_DPAD_LEFT;
    case kVkUp: return AKEYCODE_DPAD_UP;
    case kVkRight: return AKEYCODE_DPAD_RIGHT;
    case kVkDown: return AKEYCODE_DPAD_DOWN;
    case kVkSnapshot: return AKEYCODE_SYSRQ;
    case kVkInsert: return AKEYCODE_INSERT;
    case kVkDelete: return AKEYCODE_FORWARD_DEL;
    case kVkHelp: return AKEYCODE_HELP;
    case kVkLWin: return AKEYCODE_META_LEFT;
    case kVkRWin: return AKEYCODE_META_RIGHT;
    case kVkApps: return AKEYCODE_MENU;
    case kVkSleep: return AKEYCODE_SLEEP;
    case kVkMultiply: return AKEYCODE_NUMPAD_MULTIPLY;
    case kVkAdd: return AKEYCODE_NUMPAD_ADD;
    case kVkSeparator: return AKEYCODE_NUMPAD_COMMA;
    case kVkSubtract: return AKEYCODE_NUMPAD_SUBTRACT;
    case kVkDecimal: return AKEYCODE_NUMPAD_DOT;
    case kVkDivide: return AKEYCODE_NUMPAD_DIVIDE;
    case kVkNumLock: return AKEYCODE_NUM_LOCK;
    case kVkScroll: return AKEYCODE_SCROLL_LOCK;
    case kVkBrowserBack: return AKEYCODE_BACK;
    case kVkBrowserForward: return AKEYCODE_FORWARD;
    case kVkBrowserRefresh: return AKEYCODE_REFRESH;
    case kVkBrowserSearch: return AKEYCODE_SEARCH;
    case kVkBrowserHome: return AKEYCODE_HOME;
    case kVkVolumeMute: return AKEYCODE_VOLUME_MUTE;
    case kVkVolumeDown: return AKEYCODE_VOLUME_DOWN;
    case kVkVolumeUp: return AKEYCODE_VOLUME_UP;
    case kVkMediaNextTrack: return AKEYCODE_MEDIA_NEXT;
    case kVkMediaPrevTrack: return AKEYCODE_MEDIA_PREVIOUS;
    case kVkMediaStop: return AKEYCODE_MEDIA_STOP;
    case kVkMediaPlayPause: return AKEYCODE_MEDIA_PLAY_PAUSE;
    case kVkLaunchMail: return AKEYCODE_ENVELOPE;
    // The US layout's punctuation keys, by position.
    case kVkOem1: return AKEYCODE_SEMICOLON;
    case kVkOemPlus: return AKEYCODE_EQUALS;
    case kVkOemComma: return AKEYCODE_COMMA;
    case kVkOemMinus: return AKEYCODE_MINUS;
    case kVkOemPeriod: return AKEYCODE_PERIOD;
    case kVkOem2: return AKEYCODE_SLASH;
    case kVkOem3: return AKEYCODE_GRAVE;
    case kVkOem4: return AKEYCODE_LEFT_BRACKET;
    case kVkOem5: return AKEYCODE_BACKSLASH;
    case kVkOem6: return AKEYCODE_RIGHT_BRACKET;
    case kVkOem7: return AKEYCODE_APOSTROPHE;
    case kVkOem102: return AKEYCODE_BACKSLASH;
    default: return AKEYCODE_UNKNOWN;
  }
}

int32_t LinuxScanCode(int32_t scan) {
  // Linux's key codes 1 to 88 are the PC's set 1 scan codes.
  if ((scan & kExtended) == 0) return scan > 0 && scan <= 0x58 ? scan : 0;
  switch (scan & 0xff) {
    case 0x1C: return 96;   // KEY_KPENTER
    case 0x1D: return 97;   // KEY_RIGHTCTRL
    case 0x35: return 98;   // KEY_KPSLASH
    case 0x37: return 99;   // KEY_SYSRQ
    case 0x38: return 100;  // KEY_RIGHTALT
    case 0x47: return 102;  // KEY_HOME
    case 0x48: return 103;  // KEY_UP
    case 0x49: return 104;  // KEY_PAGEUP
    case 0x4B: return 105;  // KEY_LEFT
    case 0x4D: return 106;  // KEY_RIGHT
    case 0x4F: return 107;  // KEY_END
    case 0x50: return 108;  // KEY_DOWN
    case 0x51: return 109;  // KEY_PAGEDOWN
    case 0x52: return 110;  // KEY_INSERT
    case 0x53: return 111;  // KEY_DELETE
    case 0x5B: return 125;  // KEY_LEFTMETA
    case 0x5C: return 126;  // KEY_RIGHTMETA
    case 0x5D: return 127;  // KEY_COMPOSE
    default: return 0;
  }
}

int32_t MetaState(int32_t modifiers) {
  const int32_t m = NormalizeModifiers(modifiers);
  int32_t meta = 0;
  auto sides = [&](int generic, int left, int right, int aGeneric, int aLeft, int aRight) {
    if (m & generic) {
      meta |= aGeneric;
      if (m & left) meta |= aLeft;
      if (m & right) meta |= aRight;
      if (!(m & (left | right))) meta |= aLeft;  // legacy generic-only injection
    }
  };
  sides(kModifierShift, kModifierShiftLeft, kModifierShiftRight,
        AMETA_SHIFT_ON, AMETA_SHIFT_LEFT_ON, AMETA_SHIFT_RIGHT_ON);
  sides(kModifierCtrl, kModifierCtrlLeft, kModifierCtrlRight,
        AMETA_CTRL_ON, AMETA_CTRL_LEFT_ON, AMETA_CTRL_RIGHT_ON);
  sides(kModifierAlt, kModifierAltLeft, kModifierAltRight,
        AMETA_ALT_ON, AMETA_ALT_LEFT_ON, AMETA_ALT_RIGHT_ON);
  sides(kModifierMeta, kModifierMetaLeft, kModifierMetaRight,
        AMETA_META_ON, AMETA_META_LEFT_ON, AMETA_META_RIGHT_ON);
  if (m & kModifierCapsLock) meta |= AMETA_CAPS_LOCK_ON;
  if (m & kModifierNumLock) meta |= AMETA_NUM_LOCK_ON;
  if (m & kModifierScrollLock) meta |= AMETA_SCROLL_LOCK_ON;
  return meta;
}

bool AndroidEvent::IsCoalescibleMove() const {
  return kind == kMotion &&
         classification != android::MotionClassification::PINCH &&
         (action == AMOTION_EVENT_ACTION_MOVE || action == AMOTION_EVENT_ACTION_HOVER_MOVE);
}

bool Translator::IsInput(const WindowEvent& event) {
  switch (event.type) {
    case WindowEvent::kMouseDown:
    case WindowEvent::kMouseUp:
    case WindowEvent::kMouseCancel:
    case WindowEvent::kMouseMove:
    case WindowEvent::kWheel:
    case WindowEvent::kMouseLeave:
    case WindowEvent::kKeyDown:
    case WindowEvent::kKeyUp:
    case WindowEvent::kFocus:
    case WindowEvent::kTouchDown:
    case WindowEvent::kTouchMove:
    case WindowEvent::kTouchUp:
    case WindowEvent::kTouchCancel:
    case WindowEvent::kPinchBegin:
    case WindowEvent::kPinchUpdate:
    case WindowEvent::kPinchEnd:
    case WindowEvent::kOutside:
      return true;
    default:
      return false;
  }
}

void Translator::Translate(const WindowEvent& event, int64_t now_ns,
                           std::vector<AndroidEvent>* out) {
  switch (event.type) {
    case WindowEvent::kMouseDown:
    case WindowEvent::kMouseUp:
    case WindowEvent::kMouseCancel:
    case WindowEvent::kMouseMove:
    case WindowEvent::kWheel:
    case WindowEvent::kMouseLeave:
      if (ArrowMouse(event, now_ns, out)) break;
      Mouse(event, now_ns, out);
      break;
    case WindowEvent::kKeyDown:
    case WindowEvent::kKeyUp:
      if (ArrowKey(event, now_ns, out)) break;
      Key(event, now_ns, out);
      break;
    case WindowEvent::kTouchDown:
    case WindowEvent::kTouchMove:
    case WindowEvent::kTouchUp:
    case WindowEvent::kTouchCancel:
      WindowTouch(event, now_ns, out);
      break;
    case WindowEvent::kPinchBegin:
    case WindowEvent::kPinchUpdate:
    case WindowEvent::kPinchEnd:
      PinchEvent(event, now_ns, out);
      break;
    case WindowEvent::kOutside:
      Outside(event, now_ns, out);
      break;
    case WindowEvent::kFocus: {
      AndroidEvent e;
      e.kind = AndroidEvent::kFocus;
      e.has_focus = event.button != 0;
      if (!e.has_focus) {
        key_history_.Reset();
        if (pinching_) CancelPinch(now_ns, 0, out);
        LiftArrows(now_ns, out);
      }
      e.event_time = now_ns;
      out->push_back(e);
      break;
    }
    default:
      break;
  }
}

AndroidEvent Translator::MouseMotion(int32_t action, float x, float y, int64_t t,
                                     int32_t meta) const {
  AndroidEvent e;
  e.kind = AndroidEvent::kMotion;
  e.device_id = kMouseDeviceId;
  e.source = AINPUT_SOURCE_MOUSE;
  e.action = action;
  e.meta_state = meta;
  e.button_state = buttons_;
  e.down_time = buttons_ != 0 || action == AMOTION_EVENT_ACTION_UP ? mouse_down_time_ : t;
  e.event_time = t;
  e.cursor_x = X(x);
  e.cursor_y = Y(y);
  e.pointer_count = 1;
  e.properties[0].clear();
  e.properties[0].id = 0;
  e.properties[0].toolType = ToolType::MOUSE;
  e.coords[0].clear();
  e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_X, X(x));
  e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_Y, Y(y));
  e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_PRESSURE, buttons_ != 0 ? 1.0f : 0.0f);
  return e;
}

void Translator::Mouse(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out) {
  const int32_t meta = MetaState(event.modifiers);
  const float x = event.x, y = event.y;
  switch (event.type) {
    case WindowEvent::kMouseMove: {
      // Windows repeats a move at the same place (after a click, a focus
      // change); Android needs one.
      if (has_last_ && x == last_x_ && y == last_y_) return;
      has_last_ = true;
      last_x_ = x;
      last_y_ = y;
      if (pinching_) return;
      if (buttons_ != 0) {
        out->push_back(MouseMotion(AMOTION_EVENT_ACTION_MOVE, x, y, t, meta));
      } else if (!hovering_) {
        hovering_ = true;
        out->push_back(MouseMotion(AMOTION_EVENT_ACTION_HOVER_ENTER, x, y, t, meta));
      } else {
        out->push_back(MouseMotion(AMOTION_EVENT_ACTION_HOVER_MOVE, x, y, t, meta));
      }
      return;
    }
    case WindowEvent::kMouseDown: {
      const int32_t button = event.button & 7;
      if (button == 0 || (buttons_ & button) != 0) return;
      if (pinching_) CancelPinch(t, meta, out);
      has_last_ = true;
      last_x_ = x;
      last_y_ = y;
      if (buttons_ == 0) {
        // As InputDispatcher does: the hover ends before the gesture starts.
        if (hovering_) {
          hovering_ = false;
          out->push_back(MouseMotion(AMOTION_EVENT_ACTION_HOVER_EXIT, x, y, t, meta));
        }
        mouse_down_time_ = t;
        buttons_ |= button;
        out->push_back(MouseMotion(AMOTION_EVENT_ACTION_DOWN, x, y, t, meta));
      } else {
        buttons_ |= button;
      }
      AndroidEvent press = MouseMotion(AMOTION_EVENT_ACTION_BUTTON_PRESS, x, y, t, meta);
      press.action_button = button;
      out->push_back(press);
      return;
    }
    case WindowEvent::kMouseUp: {
      const int32_t button = event.button & 7;
      if (button == 0 || (buttons_ & button) == 0) return;  // pressed outside the window
      has_last_ = true;
      last_x_ = x;
      last_y_ = y;
      buttons_ &= ~button;
      AndroidEvent release = MouseMotion(AMOTION_EVENT_ACTION_BUTTON_RELEASE, x, y, t, meta);
      release.action_button = button;
      if (buttons_ == 0) release.down_time = mouse_down_time_;
      out->push_back(release);
      if (buttons_ == 0) out->push_back(MouseMotion(AMOTION_EVENT_ACTION_UP, x, y, t, meta));
      return;
    }
    case WindowEvent::kMouseCancel: {
      if (pinching_) CancelPinch(t, meta, out);
      if (buttons_ == 0) return;
      AndroidEvent cancel = MouseMotion(AMOTION_EVENT_ACTION_CANCEL, last_x_, last_y_, t, meta);
      cancel.flags |= AMOTION_EVENT_FLAG_CANCELED;
      out->push_back(cancel);
      buttons_ = 0;
      hovering_ = false;
      has_last_ = false;
      mouse_down_time_ = 0;
      return;
    }
    case WindowEvent::kWheel: {
      // A wheel is the application's scroll (Ctrl+wheel with META_CTRL_ON, as
      // Android delivers it); inside a touchpad pinch it is not mixed into the
      // gesture's stream.
      if (pinching_) return;
      AndroidEvent e = MouseMotion(AMOTION_EVENT_ACTION_SCROLL, x, y, t, meta);
      e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_VSCROLL, event.delta);
      e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_HSCROLL, event.delta_x);
      out->push_back(e);
      return;
    }
    case WindowEvent::kMouseLeave:
      if (pinching_) {
        has_last_ = false;
        return;
      }
      if (hovering_) {
        hovering_ = false;
        out->push_back(MouseMotion(AMOTION_EVENT_ACTION_HOVER_EXIT, last_x_, last_y_, t, meta));
      }
      has_last_ = false;
      return;
    default:
      return;
  }
}

void Translator::Outside(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out) {
  // ACTION_OUTSIDE: one event, at the press's place in this window (the same
  // app's windows: InputDispatcher zeroes the coordinates only across uids).
  // It starts and ends nothing, so the translator's own state stays.
  const bool touch = event.tool != 0;
  const bool pen = event.tool == 2;
  AndroidEvent e;
  e.kind = AndroidEvent::kMotion;
  e.device_id = touch ? (pen ? kStylusDeviceId : kTouchDeviceId) : kMouseDeviceId;
  e.source = !touch ? AINPUT_SOURCE_MOUSE
             : pen  ? (AINPUT_SOURCE_STYLUS | AINPUT_SOURCE_TOUCHSCREEN)
                    : AINPUT_SOURCE_TOUCHSCREEN;
  e.action = AMOTION_EVENT_ACTION_OUTSIDE;
  e.meta_state = MetaState(event.modifiers);
  e.down_time = t;
  e.event_time = t;
  e.cursor_x = touch ? android::AMOTION_EVENT_INVALID_CURSOR_POSITION : X(event.x);
  e.cursor_y = touch ? android::AMOTION_EVENT_INVALID_CURSOR_POSITION : Y(event.y);
  e.pointer_count = 1;
  e.properties[0].clear();
  e.properties[0].id = 0;
  e.properties[0].toolType = !touch ? ToolType::MOUSE : pen ? ToolType::STYLUS : ToolType::FINGER;
  e.coords[0].clear();
  e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_X, X(event.x));
  e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_Y, Y(event.y));
  e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_PRESSURE, 1.0f);
  out->push_back(e);
}

void Translator::Key(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out) {
  AndroidEvent e;
  e.kind = AndroidEvent::kKey;
  e.device_id = kKeyboardDeviceId;
  e.source = AINPUT_SOURCE_KEYBOARD;
  e.flags = AKEY_EVENT_FLAG_FROM_SYSTEM;
  e.key_code = KeyCodeFromVirtualKey(event.key, event.scan);
  e.scan_code = LinuxScanCode(event.scan);
  e.meta_state = MetaState(event.modifiers);
  e.event_time = t;
  const bool down = event.type == WindowEvent::kKeyDown;
  const auto press = key_history_.Update(event.key, event.scan, e.key_code,
                                         down, t);
  e.action = down ? AKEY_EVENT_ACTION_DOWN : AKEY_EVENT_ACTION_UP;
  e.key_code = press.key_code;
  e.down_time = press.down_time;
  e.repeat_count = press.repeat_count;
  out->push_back(e);
}

void Translator::SetArrowTouch(const ArrowTouchConfig& config, int64_t now_ns,
                               std::vector<AndroidEvent>* out) {
  std::vector<WindowEvent> contacts;
  arrows_.Configure(config, &contacts);
  Contacts(true, &contacts, now_ns, out);
}

bool Translator::Contacts(bool taken, std::vector<WindowEvent>* contacts, int64_t t,
                          std::vector<AndroidEvent>* out) {
  for (const WindowEvent& contact : *contacts) {
    if (contact.type == WindowEvent::kTouchDown && hovering_) {
      // The mouse's hover ends where a finger comes down.
      hovering_ = false;
      out->push_back(MouseMotion(AMOTION_EVENT_ACTION_HOVER_EXIT, last_x_, last_y_, t,
                                 MetaState(contact.modifiers)));
    }
    TouchEvent(contact, t, out);
    if (contact.type == WindowEvent::kTouchDown
        && std::none_of(touches_.begin(), touches_.end(), [&](const Touch& touch) {
             return touch.windows_id == contact.pointer;
           })) {
      arrows_.Rejected(contact.pointer);  // every pointer in use
    }
  }
  contacts->clear();
  return taken;
}

bool Translator::ArrowKey(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out) {
  std::vector<WindowEvent> contacts;
  // A finger goes down only between other gestures: not while a mouse button,
  // a pen or a pinch holds the input.
  const bool can_start = buttons_ == 0 && !pinching_ && (touches_.empty() || touch_tool_ != 2);
  return Contacts(arrows_.Key(event, can_start, &contacts), &contacts, t, out);
}

bool Translator::ArrowMouse(const WindowEvent& event, int64_t t,
                            std::vector<AndroidEvent>* out) {
  std::vector<WindowEvent> contacts;
  // A left button already down is the mouse's gesture, not a second finger.
  if (buttons_ != 0 && !arrows_.mouse_down()) return false;
  return Contacts(arrows_.Mouse(event, &contacts), &contacts, t, out);
}

void Translator::LiftArrows(int64_t t, std::vector<AndroidEvent>* out) {
  std::vector<WindowEvent> contacts;
  arrows_.Lift(&contacts);
  Contacts(true, &contacts, t, out);
}

void Translator::WindowTouch(const WindowEvent& event, int64_t t,
                             std::vector<AndroidEvent>* out) {
  // The window's own contacts never use the joystick's pointer ids.
  if (event.pointer == ArrowJoystick::kArrowPointer
      || event.pointer == ArrowJoystick::kMousePointer) return;
  TouchEvent(event, t, out);
  // A canceled gesture (every contact) took the joystick's fingers with it.
  if (event.type == WindowEvent::kTouchCancel) arrows_.Forget();
}

AndroidEvent Translator::TouchMotion(int32_t action, int64_t t, int32_t meta) const {
  AndroidEvent e;
  e.kind = AndroidEvent::kMotion;
  const bool pen = touch_tool_ == 2;
  e.device_id = pen ? kStylusDeviceId : kTouchDeviceId;
  e.source = pen ? (AINPUT_SOURCE_STYLUS | AINPUT_SOURCE_TOUCHSCREEN) : AINPUT_SOURCE_TOUCHSCREEN;
  e.action = action;
  e.meta_state = meta;
  e.down_time = touch_down_time_;
  e.event_time = t;
  e.cursor_x = android::AMOTION_EVENT_INVALID_CURSOR_POSITION;
  e.cursor_y = android::AMOTION_EVENT_INVALID_CURSOR_POSITION;
  e.pointer_count = static_cast<uint32_t>(touches_.size());
  for (size_t i = 0; i < touches_.size(); i++) {
    e.properties[i].clear();
    e.properties[i].id = touches_[i].android_id;
    e.properties[i].toolType = pen ? ToolType::STYLUS : ToolType::FINGER;
    e.coords[i].clear();
    e.coords[i].setAxisValue(AMOTION_EVENT_AXIS_X, X(touches_[i].x));
    e.coords[i].setAxisValue(AMOTION_EVENT_AXIS_Y, Y(touches_[i].y));
    e.coords[i].setAxisValue(AMOTION_EVENT_AXIS_PRESSURE, 1.0f);
  }
  return e;
}

void Translator::TouchEvent(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out) {
  const int32_t meta = MetaState(event.modifiers);
  auto it = std::find_if(touches_.begin(), touches_.end(),
                         [&](const Touch& touch) { return touch.windows_id == event.pointer; });
  switch (event.type) {
    case WindowEvent::kTouchDown: {
      if (it != touches_.end() || touches_.size() >= MAX_POINTERS) return;
      // The lowest Android id not in use, as InputReader assigns them.
      int32_t id = 0;
      while (std::any_of(touches_.begin(), touches_.end(),
                         [id](const Touch& touch) { return touch.android_id == id; })) {
        id++;
      }
      const bool first = touches_.empty();
      if (first) {
        touch_tool_ = event.tool == 2 ? 2 : 1;
        touch_down_time_ = t;
      }
      Touch touch{event.pointer, id, event.x, event.y};
      auto pos = std::find_if(touches_.begin(), touches_.end(),
                              [id](const Touch& other) { return other.android_id > id; });
      const int32_t index = static_cast<int32_t>(pos - touches_.begin());
      touches_.insert(pos, touch);
      out->push_back(TouchMotion(
          first ? AMOTION_EVENT_ACTION_DOWN
                : AMOTION_EVENT_ACTION_POINTER_DOWN |
                      (index << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT),
          t, meta));
      return;
    }
    case WindowEvent::kTouchMove:
      if (it == touches_.end() || (it->x == event.x && it->y == event.y)) return;
      it->x = event.x;
      it->y = event.y;
      out->push_back(TouchMotion(AMOTION_EVENT_ACTION_MOVE, t, meta));
      return;
    case WindowEvent::kTouchUp: {
      if (it == touches_.end()) return;
      it->x = event.x;
      it->y = event.y;
      const int32_t index = static_cast<int32_t>(it - touches_.begin());
      out->push_back(TouchMotion(
          touches_.size() == 1 ? AMOTION_EVENT_ACTION_UP
                               : AMOTION_EVENT_ACTION_POINTER_UP |
                                     (index << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT),
          t, meta));
      touches_.erase(touches_.begin() + index);
      return;
    }
    case WindowEvent::kTouchCancel: {
      if (touches_.empty()) return;
      AndroidEvent e = TouchMotion(AMOTION_EVENT_ACTION_CANCEL, t, meta);
      e.flags |= AMOTION_EVENT_FLAG_CANCELED;
      out->push_back(e);
      touches_.clear();
      return;
    }
    default:
      return;
  }
}

AndroidEvent Translator::PinchMotion(int32_t action, uint32_t pointer_count, float half_span,
                                     float scale_factor, int64_t t, int32_t meta) const {
  AndroidEvent e;
  e.kind = AndroidEvent::kMotion;
  e.device_id = kMouseDeviceId;
  e.source = AINPUT_SOURCE_MOUSE;
  e.classification = android::MotionClassification::PINCH;
  e.action = action;
  e.meta_state = meta;
  e.button_state = 0;
  e.down_time = pinch_down_time_;
  e.event_time = t;
  const float cx = X(pinch_anchor_x_);
  const float cy = Y(pinch_anchor_y_);
  e.cursor_x = cx;
  e.cursor_y = cy;
  e.pointer_count = pointer_count;
  e.properties[0].clear();
  e.properties[0].id = 0;
  e.properties[0].toolType = ToolType::FINGER;
  e.coords[0].clear();
  // Place ACTION_DOWN at the exact cursor position so Android ViewGroup
  // hit-testing selects the view under the cursor (even near the left edge).
  const float p0_x =
      (pointer_count == 1 && action == AMOTION_EVENT_ACTION_DOWN) ? cx : cx - half_span;
  e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_X, p0_x);
  e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_Y, cy);
  e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_PRESSURE, 1.0f);
  if (scale_factor > 0.0f) {
    e.coords[0].setAxisValue(AMOTION_EVENT_AXIS_GESTURE_PINCH_SCALE_FACTOR, scale_factor);
  }
  if (pointer_count >= 2) {
    e.properties[1].clear();
    e.properties[1].id = 1;
    e.properties[1].toolType = ToolType::FINGER;
    e.coords[1].clear();
    e.coords[1].setAxisValue(AMOTION_EVENT_AXIS_X, cx + half_span);
    e.coords[1].setAxisValue(AMOTION_EVENT_AXIS_Y, cy);
    e.coords[1].setAxisValue(AMOTION_EVENT_AXIS_PRESSURE, 1.0f);
  }
  return e;
}

void Translator::PinchEvent(const WindowEvent& event, int64_t t, std::vector<AndroidEvent>* out) {
  const int32_t meta = MetaState(event.modifiers);
  switch (event.type) {
    case WindowEvent::kPinchBegin: {
      if (pinching_ || buttons_ != 0) return;
      if (hovering_) {
        hovering_ = false;
        out->push_back(MouseMotion(AMOTION_EVENT_ACTION_HOVER_EXIT, event.x, event.y, t, meta));
      }
      pinching_ = true;
      pinch_anchor_x_ = event.x;
      pinch_anchor_y_ = event.y;
      pinch_half_span_ = kInitialPinchHalfSpan;
      pinch_down_time_ = t;
      has_last_ = true;
      last_x_ = event.x;
      last_y_ = event.y;
      out->push_back(PinchMotion(AMOTION_EVENT_ACTION_DOWN, 1, pinch_half_span_, 0.0f, t, meta));
      out->push_back(PinchMotion(
          AMOTION_EVENT_ACTION_POINTER_DOWN | (1 << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT), 2,
          pinch_half_span_, 0.0f, t, meta));
      return;
    }
    case WindowEvent::kPinchUpdate: {
      if (!std::isfinite(event.delta) || event.delta <= 0.0f) return;
      const float factor = std::clamp(event.delta, kMinPinchStepFactor, kMaxPinchStepFactor);
      if (std::fabs(factor - 1.0f) < kPinchFactorEpsilon) return;
      if (!pinching_) {
        if (buttons_ != 0) return;
        WindowEvent begin = event;
        begin.type = WindowEvent::kPinchBegin;
        PinchEvent(begin, t, out);
        if (!pinching_) return;
      }
      pinch_half_span_ =
          std::clamp(pinch_half_span_ * factor, kMinPinchHalfSpan, kMaxPinchHalfSpan);
      out->push_back(
          PinchMotion(AMOTION_EVENT_ACTION_MOVE, 2, pinch_half_span_, factor, t, meta));
      return;
    }
    case WindowEvent::kPinchEnd: {
      if (!pinching_) return;
      out->push_back(PinchMotion(
          AMOTION_EVENT_ACTION_POINTER_UP | (1 << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT), 2,
          pinch_half_span_, 0.0f, t, meta));
      out->push_back(PinchMotion(AMOTION_EVENT_ACTION_UP, 1, pinch_half_span_, 0.0f, t, meta));
      pinching_ = false;
      pinch_down_time_ = 0;
      pinch_half_span_ = kInitialPinchHalfSpan;
      hovering_ = false;
      has_last_ = true;
      last_x_ = pinch_anchor_x_;
      last_y_ = pinch_anchor_y_;
      return;
    }
    default:
      return;
  }
}

void Translator::CancelPinch(int64_t t, int32_t meta, std::vector<AndroidEvent>* out) {
  if (!pinching_) return;
  AndroidEvent cancel =
      PinchMotion(AMOTION_EVENT_ACTION_CANCEL, 2, pinch_half_span_, 0.0f, t, meta);
  cancel.flags |= AMOTION_EVENT_FLAG_CANCELED;
  out->push_back(cancel);
  pinching_ = false;
  pinch_down_time_ = 0;
  pinch_half_span_ = kInitialPinchHalfSpan;
  hovering_ = false;
}

}  // namespace input
}  // namespace gesher
