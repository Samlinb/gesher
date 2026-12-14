// Gesher (devices track): the cameras of this PC through Media Foundation
// (video capture devices, read with an IMFSourceReader as NV12), and with
// GESHER_CAMERA_TEST set a test camera whose frames are known, below the
// camera service (docs/devices.md). Media Foundation's DLLs are loaded at
// run time: a Windows edition without them has no cameras, cleanly.
#pragma once

#include <windows.h>
#include <stdint.h>

#include <memory>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "camera_trace.h"

namespace gesher::devices::camera {

inline constexpr char kTestDeviceId[] = "gesher-test";

struct Device {
  std::string id;    // the symbolic link, or "gesher-test"
  std::string name;  // the friendly name
  bool test = false;
  // The driver's focus control (IAMCameraControl's CameraControl_Focus) offers
  // automatic focus and a manual position, so focus can run and be locked. The
  // test camera has fixed focus.
  bool autofocus = false;
  std::vector<std::pair<int, int>> sizes;  // frame sizes it offers, largest first
  // For each of `sizes`: the shortest frame duration (ns) of the fastest rate any of
  // its native types offers at that size (MF_MT_FRAME_RATE), 0 when none states one.
  std::vector<int64_t> min_frame_durations_ns;
  // For each of `sizes`: the frame durations (ns) of every rate its usable native
  // types offer, fastest first (the first is min_frame_durations_ns').
  std::vector<std::vector<int64_t>> frame_durations_ns;
};

// What Capture::Focus does.
enum FocusOp {
  kFocusGet = 0,   // the lens position and the driver's flags (1 auto, 2 manual)
  kFocusAuto = 1,  // the driver's automatic focus on
  kFocusLock = 2,  // automatic focus off, the lens kept where it is
};

// The capture devices (enumerated once per process; `status` says what Media
// Foundation answered, for the logs).
const std::vector<Device>& List(std::string* status);

// The actual source of an open capture. Older brokers do not report it.
enum class CaptureBackend { kUnreported, kMfDevice, kMfTestSource, kSoftwareTestSource };

const char* DescribeCaptureBackend(CaptureBackend backend);

// An open device, producing NV12 frames of width x height.
class Capture {
 public:
  virtual ~Capture() { jni_read_trace.Log(); }
  // The next frame into `nv12` (width * height * 3 / 2 bytes); blocks until
  // there is one. S_OK, or the failure.
  virtual HRESULT Read(uint8_t* nv12) = 0;
  // Controls the device's focus (FocusOp); `value` and `flags` receive the lens
  // position and the driver's flags afterwards. E_NOTIMPL without a focus control.
  // Selects, at the same size, the native type for an AE target FPS range topping at
  // `max_fps` (ChooseRate in camera_mf.cc), as AOSP's external camera HAL does per
  // request; frame_duration_ns follows. *reachable false when every rate is faster.
  // E_NOTIMPL where there is nothing to choose (the test capture without Media
  // Foundation).
  virtual HRESULT SetRate(int max_fps, bool* reachable) {
    (void)max_fps;
    *reachable = true;
    return E_NOTIMPL;
  }
  virtual HRESULT Focus(int op, long* value, long* flags) {
    (void)op;
    *value = 0;
    *flags = 0;
    return E_NOTIMPL;
  }
  int width = 0, height = 0;
  CaptureBackend backend = CaptureBackend::kUnreported;
  // The frame duration (ns) of the rate the device was configured at, 0 when unknown.
  int64_t frame_duration_ns = 0;
  // nativeRead keeps one scratch frame for this capture. Its mutex also keeps
  // a second caller from changing bytes before the first has published them.
  // Width/height are fixed after opening; destruction releases the scratch.
  std::mutex jni_read_mutex;
  std::vector<uint8_t> jni_read_buffer;
  TraceStats jni_read_trace{"JNI read", {"validate", "prepare buffer", "capture", "copy to Java"}};
};

// Opens `id` at the offered size nearest to width x height.
std::unique_ptr<Capture> Open(const std::string& id, int width, int height, HRESULT* hr);
#ifdef GESHER_CAMERA_BROKER_HOST
// Fixture selection comes from the trusted broker's own process environment.
bool BrokerTestCameraEnabled();
std::vector<Device> EnumerateBrokerDevices(std::string* status);
// Give the broker a bounded wait while a driver owes a sample.
std::unique_ptr<Capture> OpenRevocable(const std::string& id, int width, int height,
                                       HRESULT* hr, std::function<bool()> admitted);
#endif

}  // namespace gesher::devices::camera
