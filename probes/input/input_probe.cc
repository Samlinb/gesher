// Gesher's input (compat/input, docs/input.md) without Java: the translation
// of window events into Android events; Generic.kcm; then an InputChannel
// pair over gesher-base's socketpair, a Gesher window attached to its server
// end (gesher_input_attach), Win32 messages posted to the window, and
// libinput's InputConsumer on the client end reading MotionEvents and
// KeyEvents and finishing them. Run in CI on Windows
// (tests/windows/tracks/33-input.ps1); prints "all passed" when every check
// holds.
// No <poll.h>: utils/FileMap.h brings in winsock2.h, whose pollfd clashes
// with gesher-base's; InputChannel::waitForMessage polls instead.
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <android/input.h>
#include <android/keycodes.h>
#include <input/Input.h>
#include <input/InputConsumer.h>
#include <input/InputTransport.h>
#include <input/KeyCharacterMap.h>

#include "gesher_input.h"
#include "gesher_window.h"
#include "keymap.h"
#include "translate.h"
#include "win32.h"

using gesher::WindowEvent;
using namespace gesher::input;

// touch_inject.cc (windows.h, apart from AOSP's headers).
unsigned long ProbeInjectTouch(void* hwnd, int x, int y);
// touchpad_probe.cc (windows.h too): the DirectManipulation touchpad viewport.
void ProbeTouchpadDirectManipulation(void (*check)(bool, const char*));

namespace {

int failures = 0;

void check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
  std::fflush(stdout);
  if (!ok) failures++;
}

bool Near(float a, float b) {
  return std::fabs(a - b) < 0.01f;
}

// Win32 (winuser.h), without windows.h next to AOSP's headers.
constexpr uint32_t kWmKeyDown = 0x0100, kWmKeyUp = 0x0101, kWmMouseMove = 0x0200,
                   kWmLButtonDown = 0x0201, kWmLButtonUp = 0x0202,
                   kWmRButtonDown = 0x0204, kWmRButtonUp = 0x0205,
                   kWmMouseWheel = 0x020A, kWmCaptureChanged = 0x0215,
                   kWmCancelMode = 0x001F;
constexpr uint64_t kMkLButton = 0x0001, kMkRButton = 0x0002;

int64_t Point(int x, int y) {
  return (static_cast<int64_t>(static_cast<uint16_t>(y)) << 16) | static_cast<uint16_t>(x);
}

WindowEvent Event(int type, float x = 0, float y = 0) {
  WindowEvent e;
  e.type = type;
  e.x = x;
  e.y = y;
  return e;
}

void TestTranslation() {
  std::vector<AndroidEvent> out;
  TranslateOptions options;
  options.scale = 2.0f;
  options.offset_x = 5;
  Translator t(options);

  WindowEvent down = Event(WindowEvent::kMouseDown, 10, 20);
  down.button = 1;
  down.modifiers = 1 | 2;  // shift, ctrl
  t.Translate(down, 1000, &out);
  check(out.size() == 2 && out[0].action == AMOTION_EVENT_ACTION_DOWN &&
            out[1].action == AMOTION_EVENT_ACTION_BUTTON_PRESS &&
            out[1].action_button == AMOTION_EVENT_BUTTON_PRIMARY &&
            out[0].button_state == AMOTION_EVENT_BUTTON_PRIMARY &&
            out[0].source == AINPUT_SOURCE_MOUSE &&
            Near(out[0].coords[0].getX(), 25) && Near(out[0].coords[0].getY(), 40) &&
            out[0].meta_state == (AMETA_SHIFT_ON | AMETA_SHIFT_LEFT_ON | AMETA_CTRL_ON |
                                  AMETA_CTRL_LEFT_ON),
        "translate: left button down is DOWN + BUTTON_PRESS, scaled, with shift+ctrl meta");
  out.clear();
  WindowEvent right = Event(WindowEvent::kMouseDown, 10, 20);
  right.button = 2;
  t.Translate(right, 1001, &out);
  check(out.size() == 1 && out[0].action == AMOTION_EVENT_ACTION_BUTTON_PRESS &&
            out[0].button_state ==
                (AMOTION_EVENT_BUTTON_PRIMARY | AMOTION_EVENT_BUTTON_SECONDARY) &&
            out[0].down_time == 1000,
        "translate: a second button is BUTTON_PRESS within the gesture");
  out.clear();
  WindowEvent up = Event(WindowEvent::kMouseUp, 10, 20);
  up.button = 1;
  t.Translate(up, 1002, &out);
  up.button = 2;
  t.Translate(up, 1003, &out);
  check(out.size() == 3 && out[0].action == AMOTION_EVENT_ACTION_BUTTON_RELEASE &&
            out[1].action == AMOTION_EVENT_ACTION_BUTTON_RELEASE &&
            out[2].action == AMOTION_EVENT_ACTION_UP && out[2].button_state == 0 &&
            out[2].down_time == 1000,
        "translate: releases, then UP with the gesture's down time");
  out.clear();
  WindowEvent wheel = Event(WindowEvent::kWheel, 1, 2);
  wheel.delta = -2;
  wheel.delta_x = 1;
  t.Translate(wheel, 1004, &out);
  check(out.size() == 1 && out[0].action == AMOTION_EVENT_ACTION_SCROLL &&
            Near(out[0].coords[0].getAxisValue(AMOTION_EVENT_AXIS_VSCROLL), -2) &&
            Near(out[0].coords[0].getAxisValue(AMOTION_EVENT_AXIS_HSCROLL), 1),
        "translate: wheel is SCROLL with VSCROLL and HSCROLL");
  out.clear();

  // Two fingers: DOWN, POINTER_DOWN(1), MOVE, POINTER_UP(0), UP.
  Translator touch(TranslateOptions{});
  WindowEvent f = Event(WindowEvent::kTouchDown, 10, 10);
  f.pointer = 100;
  f.tool = 1;
  touch.Translate(f, 1, &out);
  f.pointer = 200;
  f.x = 50;
  touch.Translate(f, 2, &out);
  f.type = WindowEvent::kTouchMove;
  f.x = 60;
  touch.Translate(f, 3, &out);
  f.type = WindowEvent::kTouchUp;
  f.pointer = 100;
  f.x = 10;
  touch.Translate(f, 4, &out);
  f.pointer = 200;
  f.x = 60;
  touch.Translate(f, 5, &out);
  check(out.size() == 5 && out[0].action == AMOTION_EVENT_ACTION_DOWN &&
            out[0].source == AINPUT_SOURCE_TOUCHSCREEN &&
            out[0].properties[0].toolType == android::ToolType::FINGER &&
            out[1].action == (AMOTION_EVENT_ACTION_POINTER_DOWN | (1 << 8)) &&
            out[1].pointer_count == 2 && out[1].properties[1].id == 1 &&
            out[2].action == AMOTION_EVENT_ACTION_MOVE && Near(out[2].coords[1].getX(), 60) &&
            out[3].action == (AMOTION_EVENT_ACTION_POINTER_UP | (0 << 8)) &&
            out[4].action == AMOTION_EVENT_ACTION_UP && out[4].pointer_count == 1 &&
            out[4].properties[0].id == 1 && out[4].down_time == 1,
        "translate: two fingers (DOWN, POINTER_DOWN, MOVE, POINTER_UP, UP; ids 0 and 1)");
  out.clear();

  Translator keys(TranslateOptions{});
  WindowEvent k = Event(WindowEvent::kKeyDown);
  k.key = 'Q';
  k.scan = 0x10;
  k.modifiers = 1;
  keys.Translate(k, 10, &out);
  k.repeat = 1;
  keys.Translate(k, 20, &out);
  keys.Translate(k, 30, &out);
  k.type = WindowEvent::kKeyUp;
  keys.Translate(k, 40, &out);
  check(out.size() == 4 && out[0].key_code == AKEYCODE_Q && out[0].scan_code == 16 &&
            out[0].device_id == -1 && out[0].repeat_count == 0 && out[2].repeat_count == 2 &&
            out[3].action == AKEY_EVENT_ACTION_UP && out[3].down_time == 10 &&
            (out[0].meta_state & AMETA_SHIFT_ON) != 0,
        "translate: key down, repeats counted, up with the down time, shift meta");
  check(KeyCodeFromVirtualKey(0x0D, 0x1C) == AKEYCODE_ENTER &&
            KeyCodeFromVirtualKey(0x0D, 0x11C) == AKEYCODE_NUMPAD_ENTER &&
            KeyCodeFromVirtualKey(0x11, 0x11D) == AKEYCODE_CTRL_RIGHT &&
            KeyCodeFromVirtualKey(0x10, 0x36) == AKEYCODE_SHIFT_RIGHT &&
            KeyCodeFromVirtualKey(0x74, 0x3F) == AKEYCODE_F5 &&
            KeyCodeFromVirtualKey(0xBA, 0x27) == AKEYCODE_SEMICOLON &&
            KeyCodeFromVirtualKey(0x2E, 0x153) == AKEYCODE_FORWARD_DEL &&
            KeyCodeFromVirtualKey(0x08, 0x0E) == AKEYCODE_DEL &&
            LinuxScanCode(0x148) == 103 && LinuxScanCode(0x1E) == 30,
        "translate: virtual keys and scan codes (Enter, keypad Enter, right Ctrl/Shift, F5, ;, "
        "Delete, Backspace)");
}

void TestKeyContracts() {
  check(MetaState(gesher::kModifierCtrlRight) == (AMETA_CTRL_ON | AMETA_CTRL_RIGHT_ON) &&
        MetaState(gesher::kModifierShiftRight) == (AMETA_SHIFT_ON | AMETA_SHIFT_RIGHT_ON) &&
        MetaState(gesher::kModifierMetaRight) == (AMETA_META_ON | AMETA_META_RIGHT_ON),
        "translate: right-side modifiers remain right-side Android meta bits");
  check(MetaState(gesher::kModifierCapsLock | gesher::kModifierNumLock |
                  gesher::kModifierScrollLock) ==
          (AMETA_CAPS_LOCK_ON | AMETA_NUM_LOCK_ON | AMETA_SCROLL_LOCK_ON),
        "translate: all lock modifiers reach Android");
  Translator t(TranslateOptions{});
  std::vector<AndroidEvent> out;
  auto key = [&](int vk, int scan, bool down, bool repeat, int64_t time) {
    WindowEvent e;
    e.type = down ? WindowEvent::kKeyDown : WindowEvent::kKeyUp;
    e.key = vk; e.scan = scan; e.repeat = repeat;
    t.Translate(e, time, &out);
    return out.back();
  };
  key('A', 30, true, false, 100);
  key('B', 48, true, false, 200);
  auto aRepeat = key('A', 30, true, true, 300);
  auto bUp = key('B', 48, false, false, 400);
  auto aUp = key('A', 30, false, false, 500);
  check(aRepeat.down_time == 100 && aRepeat.repeat_count == 1 &&
        bUp.down_time == 200 && aUp.down_time == 100,
        "translate: chord keys retain independent repeat and down times");
  key('A', 30, true, false, 600);
  auto remap = key('Q', 30, true, true, 700);
  auto release = key('Q', 30, false, false, 800);
  check(remap.key_code == AKEYCODE_A && release.key_code == AKEYCODE_A &&
        release.down_time == 600, "translate: physical release retains original key mapping");
  key('A', 30, true, false, 900);
  WindowEvent focus;
  focus.type = WindowEvent::kFocus;
  focus.button = 0;
  t.Translate(focus, 950, &out);
  auto fresh = key('A', 30, true, true, 1000);
  check(fresh.down_time == 1000 && fresh.repeat_count == 0,
        "translate: focus loss clears key history");
}

// The arrow keys as a touch joystick (arrow_joystick.h) through the translator:
// off they are DPAD keys; on, a finger on SOURCE_TOUCHSCREEN that the left
// button joins as a second finger, lifted when the window loses focus.
void TestArrowJoystick() {
  Translator t(TranslateOptions{});
  std::vector<AndroidEvent> out;
  WindowEvent right = Event(WindowEvent::kKeyDown);
  right.key = 0x27;
  right.scan = 0x14D;
  t.Translate(right, 1, &out);
  check(out.size() == 1 && out[0].kind == AndroidEvent::kKey &&
            out[0].key_code == AKEYCODE_DPAD_RIGHT,
        "arrow joystick: off by default (Right is DPAD_RIGHT)");
  right.type = WindowEvent::kKeyUp;
  t.Translate(right, 2, &out);
  out.clear();

  t.SetClientSize(1000, 500);
  ArrowTouchConfig on;
  on.enabled = true;
  t.SetArrowTouch(on, 3, &out);
  check(out.empty(), "arrow joystick: turning it on sends nothing");
  right.type = WindowEvent::kKeyDown;
  t.Translate(right, 4, &out);
  check(out.size() == 2 && out[0].kind == AndroidEvent::kMotion &&
            out[0].source == AINPUT_SOURCE_TOUCHSCREEN &&
            out[0].action == AMOTION_EVENT_ACTION_DOWN && Near(out[0].coords[0].getX(), 200) &&
            Near(out[0].coords[0].getY(), 375) && out[1].action == AMOTION_EVENT_ACTION_MOVE &&
            Near(out[1].coords[0].getX(), 260) && Near(out[1].coords[0].getY(), 375),
        "arrow joystick: Right puts a finger down at the anchor and drags it right");
  out.clear();
  WindowEvent ctrlUp = Event(WindowEvent::kKeyDown);
  ctrlUp.key = 0x26;
  ctrlUp.scan = 0x148;
  ctrlUp.modifiers = gesher::kModifierCtrlLeft;
  t.Translate(ctrlUp, 5, &out);
  check(out.size() == 1 && out[0].kind == AndroidEvent::kKey &&
            out[0].key_code == AKEYCODE_DPAD_UP,
        "arrow joystick: Ctrl+Up stays a DPAD key");
  out.clear();
  ctrlUp.modifiers = 0;
  ctrlUp.repeat = 1;
  t.Translate(ctrlUp, 5, &out);
  ctrlUp.type = WindowEvent::kKeyUp;
  ctrlUp.repeat = 0;
  t.Translate(ctrlUp, 5, &out);
  check(out.size() == 2 && out[0].kind == AndroidEvent::kKey && out[1].kind == AndroidEvent::kKey &&
            out[1].action == AKEY_EVENT_ACTION_UP && out[1].key_code == AKEYCODE_DPAD_UP,
        "arrow joystick: Up stays a DPAD key to its release after Ctrl is let go");
  out.clear();
  WindowEvent click = Event(WindowEvent::kMouseDown, 700, 100);
  click.button = 1;
  t.Translate(click, 6, &out);
  check(out.size() == 1 && out[0].source == AINPUT_SOURCE_TOUCHSCREEN &&
            out[0].action == (AMOTION_EVENT_ACTION_POINTER_DOWN |
                              (1 << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT)) &&
            out[0].pointer_count == 2 && Near(out[0].coords[1].getX(), 700),
        "arrow joystick: the left button is a second finger while the arrow one is down");
  out.clear();
  WindowEvent blur = Event(WindowEvent::kFocus);
  blur.button = 0;
  t.Translate(blur, 7, &out);
  check(out.size() == 3 && out[0].action == (AMOTION_EVENT_ACTION_POINTER_UP |
                                             (1 << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT)) &&
            out[1].action == AMOTION_EVENT_ACTION_UP && out[2].kind == AndroidEvent::kFocus,
        "arrow joystick: losing focus lifts both fingers before the focus change");
  out.clear();
  right.type = WindowEvent::kKeyUp;
  t.Translate(right, 8, &out);
  check(out.empty(), "arrow joystick: a lifted arrow's release sends nothing");

  // A hovering mouse leaves before the finger comes down; a mouse button
  // already down keeps the arrows DPAD keys.
  Translator h(TranslateOptions{});
  h.SetClientSize(1000, 500);
  h.SetArrowTouch(on, 10, &out);
  WindowEvent hover = Event(WindowEvent::kMouseMove, 30, 40);
  h.Translate(hover, 11, &out);
  out.clear();
  WindowEvent left = Event(WindowEvent::kKeyDown);
  left.key = 0x25;
  left.scan = 0x14B;
  h.Translate(left, 12, &out);
  check(out.size() == 3 && out[0].action == AMOTION_EVENT_ACTION_HOVER_EXIT &&
            out[0].source == AINPUT_SOURCE_MOUSE && out[1].action == AMOTION_EVENT_ACTION_DOWN &&
            out[1].source == AINPUT_SOURCE_TOUCHSCREEN,
        "arrow joystick: HOVER_EXIT before the finger comes down");
  left.type = WindowEvent::kKeyUp;
  h.Translate(left, 13, &out);
  out.clear();
  WindowEvent press = Event(WindowEvent::kMouseDown, 30, 40);
  press.button = 1;
  h.Translate(press, 14, &out);
  out.clear();
  left.type = WindowEvent::kKeyDown;
  h.Translate(left, 15, &out);
  left.type = WindowEvent::kKeyUp;
  h.Translate(left, 16, &out);
  check(out.size() == 2 && out[0].kind == AndroidEvent::kKey &&
            out[0].key_code == AKEYCODE_DPAD_LEFT && out[1].kind == AndroidEvent::kKey,
        "arrow joystick: with a mouse button down the arrows stay DPAD keys");
}

void TestMouseCancellation() {
  Translator translator(TranslateOptions{});
  std::vector<AndroidEvent> out;
  WindowEvent press = Event(WindowEvent::kMouseDown, 12, 34);
  press.button = 1;
  translator.Translate(press, 100, &out);
  out.clear();
  WindowEvent cancel = Event(WindowEvent::kMouseCancel);
  check(Translator::IsInput(cancel), "capture: cancellation enters input translation");
  translator.Translate(cancel, 120, &out);
  check(out.size() == 1 && out[0].action == AMOTION_EVENT_ACTION_CANCEL &&
            (out[0].flags & AMOTION_EVENT_FLAG_CANCELED) != 0 &&
            out[0].down_time == 100 && out[0].event_time == 120 &&
            Near(out[0].cursor_x, 12) && Near(out[0].cursor_y, 34),
        "capture: Android cancel preserves gesture time, last coordinates and canceled flag");
  out.clear();
  translator.Translate(cancel, 121, &out);
  WindowEvent release = press;
  release.type = WindowEvent::kMouseUp;
  translator.Translate(release, 122, &out);
  check(out.empty(), "capture: repeated cancellation and stale button-up cannot click");
  translator.Translate(press, 130, &out);
  check(out.size() == 2 && out[0].action == AMOTION_EVENT_ACTION_DOWN &&
            out[0].down_time == 130,
        "capture: the same button starts a fresh gesture after cancellation");
}

// A posted key-up is an ordered barrier on the real window message thread.
// Pointer routing is independent, so this marker remains in the source queue.
bool CaptureBarrier(gesher::Window* window) {
  constexpr int kF24 = 0x87;
  if (!PostWindowMessage(window->hwnd(), kWmKeyUp, kF24, 1)) return false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  WindowEvent event;
  while (std::chrono::steady_clock::now() < deadline) {
    if (window->WaitEvent(&event, 100) && event.type == WindowEvent::kKeyUp &&
        event.key == kF24) return true;
  }
  return false;
}

std::vector<int> CaptureEvents(gesher::Window* window) {
  std::vector<int> result;
  WindowEvent event;
  while (window->PollEvent(&event)) {
    if (event.type == WindowEvent::kMouseDown || event.type == WindowEvent::kMouseUp ||
        event.type == WindowEvent::kMouseCancel) result.push_back(event.type);
  }
  return result;
}

void TestCaptureWindowRouting() {
  std::unique_ptr<gesher::Window> window(gesher::Window::Create("Capture source", 80, 80));
  std::unique_ptr<gesher::Window> first(gesher::Window::Create("Capture first target", 80, 80));
  std::unique_ptr<gesher::Window> next(gesher::Window::Create("Capture next target", 80, 80));
  check(window && first && next, "capture: real hidden Windows source and routing targets");
  if (!window || !first || !next) return;
  window->SetInputRoute(first.get(), nullptr, {});
  check(PostWindowMessage(window->hwnd(), kWmLButtonDown, kMkLButton, Point(10, 20)) &&
            CaptureBarrier(window.get()), "capture: first routed press delivered");
  check(CaptureEvents(first.get()) == std::vector<int>{WindowEvent::kMouseDown},
        "capture: initial gesture belongs to original target");
  window->SetInputRoute(next.get(), nullptr, {});
  check(PostWindowMessage(window->hwnd(), kWmCancelMode, 0, 0) && CaptureBarrier(window.get()),
        "capture: actual WM_CANCELMODE and DefWindowProc completed");
  check(CaptureEvents(first.get()) == std::vector<int>{WindowEvent::kMouseCancel} &&
            CaptureEvents(next.get()).empty(),
        "capture: original target gets exactly one cancel after route changes");
  check(PostWindowMessage(window->hwnd(), kWmLButtonDown, kMkLButton, Point(30, 40)) &&
            PostWindowMessage(window->hwnd(), kWmLButtonUp, 0, Point(30, 40)) &&
            CaptureBarrier(window.get()), "capture: fresh routed click completed");
  check(CaptureEvents(next.get()) ==
            std::vector<int>{WindowEvent::kMouseDown, WindowEvent::kMouseUp} &&
            CaptureEvents(first.get()).empty(),
        "capture: new route receives normal click without spurious ReleaseCapture cancel");
  check(PostWindowMessage(window->hwnd(), kWmLButtonDown, kMkLButton, Point(30, 40)) &&
            PostWindowMessage(window->hwnd(), kWmRButtonDown, kMkLButton | kMkRButton,
                              Point(30, 40)) &&
            PostWindowMessage(window->hwnd(), kWmRButtonUp, kMkLButton, Point(30, 40)) &&
            PostWindowMessage(window->hwnd(), kWmLButtonUp, 0, Point(30, 40)) &&
            CaptureBarrier(window.get()), "capture: real Windows two-button chord completed");
  check(CaptureEvents(next.get()) ==
            std::vector<int>{WindowEvent::kMouseDown, WindowEvent::kMouseDown,
                             WindowEvent::kMouseUp, WindowEvent::kMouseUp} &&
            CaptureEvents(first.get()).empty(),
        "capture: secondary press and partial release preserve the original gesture");
  check(PostWindowMessage(window->hwnd(), kWmLButtonDown, kMkLButton, Point(30, 40)) &&
            PostWindowMessage(window->hwnd(), kWmCaptureChanged, 0,
                              reinterpret_cast<intptr_t>(window->hwnd())) &&
            PostWindowMessage(window->hwnd(), kWmLButtonUp, 0, Point(30, 40)) &&
            CaptureBarrier(window.get()), "capture: same-owner notification delivered");
  check(CaptureEvents(next.get()) ==
            std::vector<int>{WindowEvent::kMouseDown, WindowEvent::kMouseUp} &&
            CaptureEvents(first.get()).empty(),
        "capture: same-owner notification does not cancel the routed gesture");
}

void TestKeyMap() {
  std::unique_ptr<android::KeyCharacterMap> map = LoadGenericKeyCharacterMap();
  check(map != nullptr && map->getKeyboardType() == android::KeyCharacterMap::KeyboardType::FULL &&
            map->getCharacter(AKEYCODE_A, 0) == u'a' &&
            map->getCharacter(AKEYCODE_A, AMETA_SHIFT_ON) == u'A' &&
            map->getCharacter(AKEYCODE_1, AMETA_SHIFT_ON) == u'!' &&
            map->getDisplayLabel(AKEYCODE_Z) == u'Z',
        "Generic.kcm (built in): a full keyboard; a, A, !, label Z");
}

struct Received {
  android::InputEventType type;
  int32_t action = 0;
  int32_t source = 0;
  int32_t device_id = 0;
  float x = 0, y = 0;
  float vscroll = 0;
  int32_t button_state = 0, action_button = 0;
  int32_t key_code = 0, scan_code = 0, repeat = 0;
  int32_t pointer_count = 0;
  android::ToolType tool = android::ToolType::UNKNOWN;
};

void TestChannel() {
  std::unique_ptr<android::InputChannel> server, client;
  android::status_t status = android::InputChannel::openInputChannelPair("input probe", server,
                                                                         client);
  check(status == android::OK && server != nullptr && client != nullptr,
        "InputChannel::openInputChannelPair over gesher-base's socketpair");
  if (status != android::OK) return;

  gesher::Window* window = gesher::Window::Create("Gesher input probe", 320, 240);
  check(window != nullptr, "a Gesher window");
  if (window == nullptr) return;
  void* hwnd = window->hwnd();
  check(gesher_input_attach(reinterpret_cast<void*>(1), server->getFd(), "x", nullptr) == nullptr,
        "gesher_input_attach refuses what is not a Gesher window");
  int chars = 0;
  gesher_input_options options = {};
  options.on_window_event = [](void* cookie, const void* event) {
    if (static_cast<const WindowEvent*>(event)->type == WindowEvent::kChar) {
      (*static_cast<int*>(cookie))++;
    }
  };
  options.cookie = &chars;
  gesher_input_connection* connection =
      gesher_input_attach(hwnd, server->getFd(), "input probe", &options);
  check(connection != nullptr, "gesher_input_attach: the window's input on the server end");
  if (connection == nullptr) return;
  server.reset();  // the connection has its own fd

  int32_t sx = 30, sy = 40;
  ClientToScreenPoint(hwnd, &sx, &sy);
  bool posted = PostWindowMessage(hwnd, kWmMouseMove, 0, Point(10, 20)) &&
                PostWindowMessage(hwnd, kWmLButtonDown, kMkLButton, Point(40, 50)) &&
                PostWindowMessage(hwnd, kWmMouseMove, kMkLButton, Point(60, 70)) &&
                PostWindowMessage(hwnd, kWmLButtonUp, 0, Point(60, 70)) &&
                PostWindowMessage(hwnd, kWmMouseWheel, 120ull << 16, Point(sx, sy)) &&
                PostWindowMessage(hwnd, kWmKeyDown, 'A', 0x001E0001) &&
                PostWindowMessage(hwnd, kWmKeyDown, 'A', 0x401E0001) &&
                PostWindowMessage(hwnd, kWmKeyUp, 'A', 0xC01E0001ll);
  check(posted, "PostMessage: mouse, wheel and key messages to the window");
  // Windows refuses to post WM_POINTER* (system messages): touch is injected
  // as the window's own WM_POINTER handling would queue it, once the posted
  // messages have been handled (injections go first within a pass).
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  WindowEvent touchEvent = Event(WindowEvent::kTouchDown, 100, 110);
  touchEvent.pointer = 4242;
  touchEvent.tool = 1;
  gesher_input_inject(connection, &touchEvent);
  touchEvent.type = WindowEvent::kTouchMove;
  touchEvent.x = 120;
  touchEvent.y = 130;
  gesher_input_inject(connection, &touchEvent);
  touchEvent.type = WindowEvent::kTouchUp;
  gesher_input_inject(connection, &touchEvent);

  // The client end: libinput's consumer, as InputEventReceiver uses it.
  std::shared_ptr<android::InputChannel> clientChannel = std::move(client);
  android::InputConsumer consumer(clientChannel);
  android::PreallocatedInputEventFactory factory;
  std::vector<Received> got;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  int touch_up = 0;
  while (std::chrono::steady_clock::now() < deadline && touch_up == 0) {
    clientChannel->waitForMessage(std::chrono::milliseconds(100));
    for (;;) {
      uint32_t seq = 0;
      android::InputEvent* event = nullptr;
      status = consumer.consume(&factory, true, -1, &seq, &event);
      if (status != android::OK || event == nullptr) break;
      Received r;
      r.type = event->getType();
      r.source = static_cast<int32_t>(event->getSource());
      r.device_id = event->getDeviceId();
      if (r.type == android::InputEventType::MOTION) {
        auto* m = static_cast<android::MotionEvent*>(event);
        r.action = m->getAction();
        r.x = m->getX(0);
        r.y = m->getY(0);
        r.vscroll = m->getAxisValue(AMOTION_EVENT_AXIS_VSCROLL, 0);
        r.button_state = m->getButtonState();
        r.action_button = m->getActionButton();
        r.pointer_count = static_cast<int32_t>(m->getPointerCount());
        r.tool = m->getToolType(0);
        if (r.source == AINPUT_SOURCE_TOUCHSCREEN && r.action == AMOTION_EVENT_ACTION_UP) {
          touch_up++;
        }
      } else if (r.type == android::InputEventType::KEY) {
        auto* k = static_cast<android::KeyEvent*>(event);
        r.action = k->getAction();
        r.key_code = k->getKeyCode();
        r.scan_code = k->getScanCode();
        r.repeat = k->getRepeatCount();
      }
      got.push_back(r);
      consumer.sendFinishedSignal(seq, true);
    }
  }

  // Hover events may come and go with the mouse (a hidden window has no
  // cursor over it: Windows may report WM_MOUSELEAVE at once); the rest is
  // in order.
  std::vector<Received> seq;
  bool hover_enter = false;
  for (const Received& r : got) {
    if (r.type == android::InputEventType::FOCUS) continue;
    if (r.type == android::InputEventType::MOTION) {
      int a = r.action & AMOTION_EVENT_ACTION_MASK;
      if (a == AMOTION_EVENT_ACTION_HOVER_ENTER && Near(r.x, 10) && Near(r.y, 20)) {
        hover_enter = true;
      }
      if (a == AMOTION_EVENT_ACTION_HOVER_ENTER || a == AMOTION_EVENT_ACTION_HOVER_MOVE ||
          a == AMOTION_EVENT_ACTION_HOVER_EXIT) {
        continue;
      }
    }
    seq.push_back(r);
  }
  std::printf("  %zu events received, %zu after hover events\n", got.size(), seq.size());
  for (const Received& r : seq) {
    std::printf("    type %d action 0x%x source 0x%x (%.0f, %.0f) key %d scan %d repeat %d\n",
                static_cast<int>(r.type), r.action, r.source, r.x, r.y, r.key_code, r.scan_code,
                r.repeat);
  }
  check(hover_enter, "WM_MOUSEMOVE without buttons: HOVER_ENTER at (10, 20)");
  bool mouse = seq.size() >= 5 && seq[0].action == AMOTION_EVENT_ACTION_DOWN &&
               seq[0].source == AINPUT_SOURCE_MOUSE && Near(seq[0].x, 40) && Near(seq[0].y, 50) &&
               seq[0].button_state == AMOTION_EVENT_BUTTON_PRIMARY &&
               seq[0].tool == android::ToolType::MOUSE &&
               seq[1].action == AMOTION_EVENT_ACTION_BUTTON_PRESS &&
               seq[1].action_button == AMOTION_EVENT_BUTTON_PRIMARY &&
               seq[2].action == AMOTION_EVENT_ACTION_MOVE && Near(seq[2].x, 60) &&
               Near(seq[2].y, 70) && seq[3].action == AMOTION_EVENT_ACTION_BUTTON_RELEASE &&
               seq[4].action == AMOTION_EVENT_ACTION_UP && seq[4].button_state == 0;
  check(mouse, "WM_LBUTTONDOWN/MOUSEMOVE/LBUTTONUP: DOWN, BUTTON_PRESS, MOVE, BUTTON_RELEASE, UP "
               "(SOURCE_MOUSE, window pixels)");
  bool wheel = seq.size() >= 6 && seq[5].action == AMOTION_EVENT_ACTION_SCROLL &&
               Near(seq[5].x, 30) && Near(seq[5].y, 40) && Near(seq[5].vscroll, 1);
  check(wheel, "WM_MOUSEWHEEL: SCROLL at the client point, VSCROLL 1");
  bool keys = seq.size() >= 9 && seq[6].type == android::InputEventType::KEY &&
              seq[6].action == AKEY_EVENT_ACTION_DOWN && seq[6].key_code == AKEYCODE_A &&
              seq[6].scan_code == 30 && seq[6].repeat == 0 && seq[6].device_id == -1 &&
              seq[7].action == AKEY_EVENT_ACTION_DOWN && seq[7].repeat == 1 &&
              seq[8].action == AKEY_EVENT_ACTION_UP && seq[8].key_code == AKEYCODE_A;
  check(keys, "WM_KEYDOWN/KEYDOWN (repeat)/KEYUP 'A': KEYCODE_A, scan 30, repeat 0 then 1, UP");
  bool touch = seq.size() >= 12 && seq[9].action == AMOTION_EVENT_ACTION_DOWN &&
               seq[9].source == AINPUT_SOURCE_TOUCHSCREEN &&
               seq[9].tool == android::ToolType::FINGER && Near(seq[9].x, 100) &&
               Near(seq[9].y, 110) && seq[10].action == AMOTION_EVENT_ACTION_MOVE &&
               Near(seq[10].x, 120) && seq[11].action == AMOTION_EVENT_ACTION_UP;
  check(touch, "touch (injected window events): DOWN, MOVE, UP (SOURCE_TOUCHSCREEN, finger)");
  std::printf("  WM_CHAR events to the window-event callback: %d\n", chars);

  // The connection reads the finished signals.
  gesher_input_stats stats = {};
  for (int i = 0; i < 100; i++) {
    gesher_input_get_stats(connection, &stats);
    if (stats.finished >= got.size() && stats.in_flight == 0) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  std::printf("  published %llu, finished %llu (handled %llu), in flight %llu, dropped %llu\n",
              static_cast<unsigned long long>(stats.published),
              static_cast<unsigned long long>(stats.finished),
              static_cast<unsigned long long>(stats.handled),
              static_cast<unsigned long long>(stats.in_flight),
              static_cast<unsigned long long>(stats.dropped));
  check(stats.finished >= got.size() && stats.handled == stats.finished && stats.dropped == 0,
        "finished signals: every event received was finished (handled), nothing dropped");

  // Injected events with modifiers (posted messages carry no keyboard state).
  WindowEvent shiftA = Event(WindowEvent::kKeyDown);
  shiftA.key = 'A';
  shiftA.scan = 0x1E;
  shiftA.modifiers = 1;
  gesher_input_inject(connection, &shiftA);
  bool injected = false;
  for (int i = 0; i < 100 && !injected; i++) {
    clientChannel->waitForMessage(std::chrono::milliseconds(50));
    uint32_t seq_no = 0;
    android::InputEvent* event = nullptr;
    if (consumer.consume(&factory, true, -1, &seq_no, &event) == android::OK && event != nullptr) {
      if (event->getType() == android::InputEventType::KEY) {
        auto* k = static_cast<android::KeyEvent*>(event);
        injected = k->getKeyCode() == AKEYCODE_A &&
                   (k->getMetaState() & (AMETA_SHIFT_ON | AMETA_SHIFT_LEFT_ON)) ==
                       (AMETA_SHIFT_ON | AMETA_SHIFT_LEFT_ON);
      }
      consumer.sendFinishedSignal(seq_no, true);
    }
  }
  check(injected, "gesher_input_inject: shift+A arrives with META_SHIFT_ON|META_SHIFT_LEFT_ON");

  // Touchpad pinch (DirectManipulation WindowEvents -> MotionClassification::PINCH).
  WindowEvent pinch_begin = Event(WindowEvent::kPinchBegin);
  pinch_begin.x = 100;
  pinch_begin.y = 80;
  WindowEvent pinch_update = Event(WindowEvent::kPinchUpdate);
  pinch_update.x = 100;
  pinch_update.y = 80;
  pinch_update.delta = 1.5f;
  WindowEvent pinch_end = Event(WindowEvent::kPinchEnd);
  pinch_end.x = 100;
  pinch_end.y = 80;
  gesher_input_inject(connection, &pinch_begin);
  gesher_input_inject(connection, &pinch_update);
  gesher_input_inject(connection, &pinch_end);
  struct PinchRec {
    int action = 0;
    size_t pointers = 0;
    android::MotionClassification cls = android::MotionClassification::NONE;
    float scale = 0.0f;
  };
  std::vector<PinchRec> pinch_got;
  for (int i = 0; i < 100 && pinch_got.size() < 5; i++) {
    clientChannel->waitForMessage(std::chrono::milliseconds(50));
    uint32_t seq_no = 0;
    android::InputEvent* event = nullptr;
    while (consumer.consume(&factory, true, -1, &seq_no, &event) == android::OK &&
           event != nullptr) {
      if (event->getType() == android::InputEventType::MOTION) {
        auto* m = static_cast<android::MotionEvent*>(event);
        if (m->getClassification() == android::MotionClassification::PINCH) {
          pinch_got.push_back(
              {m->getAction(), m->getPointerCount(), m->getClassification(),
               m->getAxisValue(AMOTION_EVENT_AXIS_GESTURE_PINCH_SCALE_FACTOR, 0)});
        }
      }
      consumer.sendFinishedSignal(seq_no, true);
      event = nullptr;
    }
  }
  bool dm_pinch_ok =
      pinch_got.size() == 5 && pinch_got[0].action == AMOTION_EVENT_ACTION_DOWN &&
      pinch_got[1].action == (AMOTION_EVENT_ACTION_POINTER_DOWN | (1 << 8)) &&
      pinch_got[2].action == AMOTION_EVENT_ACTION_MOVE && pinch_got[2].pointers == 2 &&
      Near(pinch_got[2].scale, 1.5f) &&
      pinch_got[3].action == (AMOTION_EVENT_ACTION_POINTER_UP | (1 << 8)) &&
      pinch_got[4].action == AMOTION_EVENT_ACTION_UP;
  check(dm_pinch_ok, "touchpad pinch (DirectManipulation events): DOWN, POINTER_DOWN, MOVE "
                     "(PINCH_SCALE_FACTOR 1.5), POINTER_UP, UP over InputChannel");

  // Ctrl+WM_MOUSEWHEEL posted to the Win32 window stays the application's
  // scroll (ACTION_SCROLL, META_CTRL_ON), not a synthetic pinch.
  POINT ctrl_wheel_pt = {60, 70};
  HWND win_hwnd = static_cast<HWND>(hwnd);
  ClientToScreen(win_hwnd, &ctrl_wheel_pt);
  PostMessageW(win_hwnd, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, WHEEL_DELTA),
               MAKELPARAM(ctrl_wheel_pt.x, ctrl_wheel_pt.y));
  bool ctrl_wheel_scroll = false, ctrl_wheel_pinch = false;
  for (int i = 0; i < 100 && !ctrl_wheel_scroll; i++) {
    clientChannel->waitForMessage(std::chrono::milliseconds(50));
    uint32_t seq_no = 0;
    android::InputEvent* event = nullptr;
    while (consumer.consume(&factory, true, -1, &seq_no, &event) == android::OK &&
           event != nullptr) {
      if (event->getType() == android::InputEventType::MOTION) {
        auto* m = static_cast<android::MotionEvent*>(event);
        if (m->getClassification() == android::MotionClassification::PINCH) {
          ctrl_wheel_pinch = true;
        } else if (m->getAction() == AMOTION_EVENT_ACTION_SCROLL &&
                   (m->getMetaState() & AMETA_CTRL_ON) != 0 &&
                   Near(m->getAxisValue(AMOTION_EVENT_AXIS_VSCROLL, 0), 1.0f)) {
          ctrl_wheel_scroll = true;
        }
      }
      consumer.sendFinishedSignal(seq_no, true);
      event = nullptr;
    }
  }
  check(ctrl_wheel_scroll && !ctrl_wheel_pinch,
        "Ctrl+WM_MOUSEWHEEL through real HWND and InputChannel: ACTION_SCROLL with "
        "META_CTRL_ON (the application's Ctrl+scroll), no synthetic pinch");

  // The window's own WM_POINTER handling, with a synthetic touch device:
  // informational, as it needs an interactive desktop (touch_inject.cc).
  unsigned long inject_error = ProbeInjectTouch(hwnd, 50, 60);
  bool touch_down = false, touch_move = false, touch_lifted = false;
  if (inject_error == 0) {
    for (int i = 0; i < 60 && !touch_lifted; i++) {
      clientChannel->waitForMessage(std::chrono::milliseconds(50));
      uint32_t seq_no = 0;
      android::InputEvent* event = nullptr;
      while (consumer.consume(&factory, true, -1, &seq_no, &event) == android::OK &&
             event != nullptr) {
        if (event->getType() == android::InputEventType::MOTION &&
            event->getSource() == AINPUT_SOURCE_TOUCHSCREEN) {
          auto* m = static_cast<android::MotionEvent*>(event);
          int a = m->getActionMasked();
          if (a == AMOTION_EVENT_ACTION_DOWN && Near(m->getX(0), 50) && Near(m->getY(0), 60)) {
            touch_down = true;
          }
          if (a == AMOTION_EVENT_ACTION_MOVE && Near(m->getX(0), 70)) touch_move = true;
          if (a == AMOTION_EVENT_ACTION_UP) touch_lifted = true;
        }
        consumer.sendFinishedSignal(seq_no, true);
        event = nullptr;
      }
    }
  }
  std::printf("INFO  WM_POINTER touch through InjectSyntheticPointerInput: %s\n",
              inject_error != 0 ? ("not injected, error " + std::to_string(inject_error)).c_str()
              : touch_down && touch_move && touch_lifted
                  ? "DOWN at (50, 60), MOVE, UP on SOURCE_TOUCHSCREEN"
                  : (std::string("injected; seen: down ") + (touch_down ? "yes" : "no") +
                     ", move " + (touch_move ? "yes" : "no") + ", up " +
                     (touch_lifted ? "yes" : "no")).c_str());

  gesher_input_detach(connection);
  delete window;
}

}  // namespace

int main() {
  TestTranslation();
  TestMouseCancellation();
  TestCaptureWindowRouting();
  TestKeyContracts();
  TestArrowJoystick();
  TestKeyMap();
  TestChannel();
  ProbeTouchpadDirectManipulation(check);
  if (failures == 0) std::printf("all passed\n");
  return failures == 0 ? 0 : 1;
}
