// The production arrow-key joystick (compat/input/arrow_joystick.h) on the
// host: which window events become touch contacts, where, and in what order.
// Translator sends those contacts through its touch path (translate.cc).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "arrow_joystick.h"

using gesher::WindowEvent;
using gesher::input::ArrowJoystick;
using gesher::input::ArrowTouchConfig;

namespace {

int checks = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    std::exit(1);
  }
  checks++;
}

WindowEvent Key(bool down, int vk, int modifiers = 0, int repeat = 0) {
  WindowEvent e;
  e.repeat = repeat;
  e.type = down ? WindowEvent::kKeyDown : WindowEvent::kKeyUp;
  e.key = vk;
  e.scan = 0x100 | (vk == 0x25 ? 0x4b : vk == 0x26 ? 0x48 : vk == 0x27 ? 0x4d : 0x50);
  e.modifiers = modifiers;
  return e;
}

WindowEvent Mouse(int type, int button, float x, float y) {
  WindowEvent e;
  e.type = type;
  e.button = button;
  e.x = x;
  e.y = y;
  return e;
}

bool Near(float a, float b) { return std::fabs(a - b) < 0.01f; }

bool Is(const WindowEvent& e, int type, int pointer, float x, float y) {
  return e.type == type && e.pointer == pointer && e.tool == 1 && Near(e.x, x) && Near(e.y, y);
}

constexpr int kLeft = 0x25, kUp = 0x26, kRight = 0x27, kDown = 0x28;
constexpr int kArrow = ArrowJoystick::kArrowPointer, kMouse = ArrowJoystick::kMousePointer;

}  // namespace

int main() {
  std::vector<WindowEvent> out;

  // Off (the default): the arrows stay DPAD keys.
  ArrowJoystick off;
  off.SetClientSize(1000, 500);
  Check(!off.Key(Key(true, kRight), true, &out) && out.empty(), "disabled joystick took an arrow");

  ArrowJoystick j;
  ArrowTouchConfig config;
  config.enabled = true;  // anchor 20%, 75%; radius 12% of the shorter side
  j.Configure(config, &out);
  Check(out.empty(), "configuring an idle joystick produced contacts");
  // No size yet: the keys stay keys.
  Check(!j.Key(Key(true, kRight), true, &out) && out.empty(), "joystick took an arrow without a size");
  Check(!j.Key(Key(false, kRight), true, &out), "joystick took the release of an arrow it never held");
  j.SetClientSize(1000, 500);
  const float ax = 200, ay = 375, r = 60, d = 60 / std::sqrt(2.0f);

  // Right: down at the anchor, then dragged right by the radius.
  Check(j.Key(Key(true, kRight), true, &out), "enabled joystick did not take Right");
  Check(out.size() == 2 && Is(out[0], WindowEvent::kTouchDown, kArrow, ax, ay)
            && Is(out[1], WindowEvent::kTouchMove, kArrow, ax + r, ay),
        "Right did not put the finger down at the anchor and drag it right");
  out.clear();
  Check(j.Key(Key(true, kRight), true, &out) && out.empty(), "auto-repeat moved the finger");
  // Up as well: a diagonal of the same length.
  Check(j.Key(Key(true, kUp), true, &out) && out.size() == 1
            && Is(out[0], WindowEvent::kTouchMove, kArrow, ax + d, ay - d),
        "Right+Up was not the up-right diagonal");
  out.clear();
  // Opposite arrows cancel: the finger returns to the anchor's column.
  Check(j.Key(Key(true, kLeft), true, &out) && out.size() == 1
            && Is(out[0], WindowEvent::kTouchMove, kArrow, ax, ay - r),
        "Left+Right+Up did not point straight up");
  out.clear();
  Check(j.Key(Key(false, kLeft), true, &out) && j.Key(Key(false, kRight), true, &out) && out.size() == 2
            && Is(out[1], WindowEvent::kTouchMove, kArrow, ax, ay - r),
        "releasing Left and Right did not leave Up");
  out.clear();
  // A shortcut stays a key, even while the finger is down.
  Check(!j.Key(Key(true, kDown, gesher::kModifierCtrlLeft), true, &out) && out.empty(),
        "Ctrl+Down was taken by the joystick");
  Check(!j.Key(Key(false, kDown), true, &out), "the release of a key the joystick did not take was taken");
  // Last release: the finger lifts where it is.
  Check(j.Key(Key(false, kUp), true, &out) && out.size() == 1
            && Is(out[0], WindowEvent::kTouchUp, kArrow, ax, ay - r),
        "releasing the last arrow did not lift the finger");
  out.clear();
  Check(!j.arrow_down(), "finger still down after the last release");

  // The left button is a second finger only while the arrow finger is down.
  Check(!j.Mouse(Mouse(WindowEvent::kMouseDown, 1, 700, 100), &out) && out.empty(),
        "mouse became a finger without the joystick");
  Check(!j.Mouse(Mouse(WindowEvent::kMouseUp, 1, 700, 100), &out), "plain mouse release taken");
  j.Key(Key(true, kDown), true, &out);
  out.clear();
  Check(!j.Mouse(Mouse(WindowEvent::kMouseDown, 2, 700, 100), &out) && out.empty(),
        "the right button became a finger");
  Check(j.Mouse(Mouse(WindowEvent::kMouseDown, 1, 700, 100), &out) && out.size() == 1
            && Is(out[0], WindowEvent::kTouchDown, kMouse, 700, 100),
        "left button while the joystick holds did not put a second finger down");
  out.clear();
  Check(j.Mouse(Mouse(WindowEvent::kMouseMove, 1, 710, 120), &out) && out.size() == 1
            && Is(out[0], WindowEvent::kTouchMove, kMouse, 710, 120),
        "the mouse finger did not follow the pointer");
  out.clear();
  Check(!j.Mouse(Mouse(WindowEvent::kMouseUp, 2, 710, 120), &out) && out.empty()
            && j.mouse_down(),
        "another button's release was not the mouse's, or lifted the mouse finger");
  // The arrow finger can lift first; the mouse finger stays until its button is up.
  Check(j.Key(Key(false, kDown), true, &out) && out.size() == 1
            && Is(out[0], WindowEvent::kTouchUp, kArrow, ax, ay + r),
        "the arrow finger did not lift independently");
  out.clear();
  Check(j.Mouse(Mouse(WindowEvent::kMouseUp, 1, 720, 130), &out) && out.size() == 1
            && Is(out[0], WindowEvent::kTouchUp, kMouse, 720, 130),
        "releasing the left button did not lift the mouse finger");
  out.clear();

  // Focus lost: both fingers lift; the arrows' later releases send nothing.
  j.Key(Key(true, kLeft), true, &out);
  j.Mouse(Mouse(WindowEvent::kMouseDown, 1, 500, 50), &out);
  out.clear();
  j.Lift(&out);
  Check(out.size() == 2 && Is(out[0], WindowEvent::kTouchUp, kMouse, 500, 50)
            && Is(out[1], WindowEvent::kTouchUp, kArrow, ax - r, ay),
        "losing focus did not lift both fingers");
  out.clear();
  Check(j.Key(Key(false, kLeft), true, &out) && out.empty(),
        "the release of a lifted arrow was not swallowed");
  Check(!j.Key(Key(false, kLeft), true, &out), "a lifted arrow's release was swallowed twice");
  Check(j.Mouse(Mouse(WindowEvent::kMouseMove, 1, 510, 50), &out)
            && j.Mouse(Mouse(WindowEvent::kMouseUp, 1, 510, 50), &out) && out.empty(),
        "the rest of a lifted mouse finger's press reached the app");
  Check(!j.Mouse(Mouse(WindowEvent::kMouseMove, 0, 520, 50), &out),
        "the mouse after a lifted finger's release was still swallowed");
  // The release can also happen outside the window: a move without the left button ends it.
  j.Key(Key(true, kLeft), true, &out);
  j.Mouse(Mouse(WindowEvent::kMouseDown, 1, 500, 50), &out);
  j.Lift(&out);
  j.Key(Key(false, kLeft), true, &out);
  out.clear();
  Check(!j.Mouse(Mouse(WindowEvent::kMouseMove, 0, 530, 50), &out) && out.empty()
            && !j.Mouse(Mouse(WindowEvent::kMouseMove, 0, 540, 50), &out),
        "a move without the left button did not end a lifted finger's press");

  // A canceled gesture took the fingers: the next change puts the finger down again.
  j.Key(Key(true, kRight), true, &out);
  out.clear();
  j.Forget();
  Check(j.Key(Key(true, kUp), true, &out) && out.size() == 2
            && Is(out[0], WindowEvent::kTouchDown, kArrow, ax, ay)
            && Is(out[1], WindowEvent::kTouchMove, kArrow, ax + d, ay - d),
        "after a cancel the joystick did not put the finger down again");
  out.clear();

  // A cancel during a mouse finger: the rest of that press is still not the app's mouse.
  j.Mouse(Mouse(WindowEvent::kMouseDown, 1, 300, 30), &out);
  out.clear();
  j.Forget();
  Check(j.Mouse(Mouse(WindowEvent::kMouseMove, 1, 310, 30), &out) && out.empty(),
        "a canceled mouse finger's move reached the app");
  Check(j.Mouse(Mouse(WindowEvent::kMouseUp, 1, 310, 30), &out) && out.empty(),
        "a canceled mouse finger's release reached the app");
  Check(!j.Mouse(Mouse(WindowEvent::kMouseMove, 0, 320, 30), &out),
        "the mouse after a canceled finger's release was still swallowed");
  // The arrows still held: their auto-repeat puts the canceled finger down again.
  Check(j.Key(Key(true, kRight), true, &out) && out.size() == 2
            && Is(out[0], WindowEvent::kTouchDown, kArrow, ax, ay)
            && Is(out[1], WindowEvent::kTouchMove, kArrow, ax + d, ay - d),
        "auto-repeat after a cancel did not put the finger down again");
  out.clear();

  // A mouse cancel lifts the mouse finger and is still the mouse's.
  j.Mouse(Mouse(WindowEvent::kMouseDown, 1, 400, 40), &out);
  out.clear();
  Check(!j.Mouse(Mouse(WindowEvent::kMouseCancel, 0, 0, 0), &out) && out.size() == 1
            && Is(out[0], WindowEvent::kTouchUp, kMouse, 400, 40),
        "a mouse cancel did not lift the mouse finger, or was swallowed");
  out.clear();
  // The touch path refused the mouse finger (every pointer in use): its press is swallowed.
  j.Mouse(Mouse(WindowEvent::kMouseDown, 1, 450, 45), &out);
  out.clear();
  j.Rejected(kMouse);
  Check(!j.mouse_down() && j.Mouse(Mouse(WindowEvent::kMouseUp, 1, 450, 45), &out) && out.empty(),
        "a rejected mouse finger's release was not swallowed");

  // A new configuration lifts the finger; bad values fall back to the defaults.
  ArrowTouchConfig moved;
  moved.enabled = true;
  moved.anchor_x = 0.5f;
  moved.anchor_y = NAN;
  moved.radius = 7.0f;
  j.Configure(moved, &out);
  Check(out.size() == 1 && out[0].type == WindowEvent::kTouchUp, "reconfiguring did not lift the finger");
  Check(j.config().anchor_x == 0.5f && j.config().anchor_y == 0.75f && j.config().radius == 0.12f,
        "invalid configuration values were not replaced by the defaults");
  out.clear();
  Check(j.Key(Key(false, kRight), true, &out) && j.Key(Key(false, kUp), true, &out) && out.empty(),
        "releases after reconfiguring were not swallowed");
  // Turned off with the finger down: it lifts and the arrows are keys again.
  j.Key(Key(true, kDown), true, &out);
  out.clear();
  j.Configure(ArrowTouchConfig(), &out);
  Check(out.size() == 1 && out[0].type == WindowEvent::kTouchUp, "turning off did not lift the finger");
  out.clear();
  Check(j.Key(Key(false, kDown), true, &out) && out.empty(), "release after turning off sent a stray key");
  Check(!j.Key(Key(true, kDown), true, &out) && out.empty(), "turned-off joystick still took arrows");

  // An arrow that went down as a DPAD key stays one to its release (#1 of the
  // review): Ctrl released before the arrow, a size that came meanwhile, or
  // another gesture that held the input.
  {
    ArrowJoystick k;
    std::vector<WindowEvent> o;
    k.Configure(config, &o);
    Check(!k.Key(Key(true, kRight), true, &o), "arrow without a size taken");
    k.SetClientSize(1000, 500);
    Check(!k.Key(Key(true, kRight, 0, 1), true, &o) && !k.Key(Key(false, kRight), true, &o) && o.empty(),
          "a DPAD arrow's repeat or release was taken after the size came");
    Check(!k.Key(Key(true, kLeft, gesher::kModifierCtrlLeft), true, &o)
              && !k.Key(Key(true, kLeft, 0, 1), true, &o) && !k.Key(Key(false, kLeft), true, &o)
              && o.empty(),
          "Ctrl+Left's repeat without Ctrl or its release was taken");
    Check(!k.Key(Key(true, kUp), false, &o) && !k.Key(Key(true, kUp, 0, 1), true, &o)
              && !k.Key(Key(false, kUp), true, &o) && o.empty(),
          "an arrow pressed during another gesture was taken");
    // A finger down already: more arrows join it whatever else holds the input.
    Check(k.Key(Key(true, kDown), true, &o) && o.size() == 2, "Down after the DPAD arrows not taken");
    o.clear();
    Check(k.Key(Key(true, kRight), false, &o) && o.size() == 1, "a second arrow did not join");
    o.clear();
    // Canceled while another gesture holds: held, but no finger until it may.
    k.Forget();
    Check(k.Key(Key(true, kRight), false, &o) && o.empty() && !k.arrow_down(),
          "a finger went down during another gesture");
    Check(k.Key(Key(true, kRight), true, &o) && o.size() == 2 && o[0].type == WindowEvent::kTouchDown,
          "the finger did not come back once it could");
    o.clear();
    // Resized while the finger is down: the next auto-repeat moves it.
    k.SetClientSize(2000, 1000);
    Check(k.Key(Key(true, kRight), true, &o) && o.size() == 1
              && Is(o[0], WindowEvent::kTouchMove, kArrow, 400 + 120 / std::sqrt(2.0f),
                    750 + 120 / std::sqrt(2.0f)),
          "auto-repeat after a resize did not move the finger");
    o.clear();
    k.Rejected(kArrow);
    Check(!k.arrow_down(), "a rejected arrow finger was still down");
    // A DPAD arrow whose release went to another window: its next press decides again.
    ArrowJoystick f;
    f.Configure(config, &o);
    f.SetClientSize(1000, 500);
    f.Key(Key(true, kLeft, gesher::kModifierCtrlLeft), true, &o);
    f.Lift(&o);
    Check(f.Key(Key(true, kLeft), true, &o) && o.size() == 2,
          "a new press of an arrow whose DPAD release was lost was not the joystick's");
  }

  std::printf("arrow_joystick host: %d checks passed\n", checks);
  return 0;
}
