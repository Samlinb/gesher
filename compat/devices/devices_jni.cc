// Gesher (devices track): the device natives' JNI tables (docs/devices.md),
// registered by android_runtime.cc after the stand-ins they replace:
// - com.gesher.server.WindowsLocation (gesher-app.jar): Windows'
//   location service for the system server's LocationManagerService.
// - android.hardware.SystemSensorManager and its BaseEventQueue
//   (sensors_jni.cc), replacing device_standins.cc's empty ones.
// - com.gesher.server.WindowsBluetooth: the host's Bluetooth radio
//   (bluetooth_jni.cc over bluetooth_win.cc, or bluetooth_test.cc's test radio).
// - com.gesher.server.WindowsCamera: Media Foundation's cameras (camera_mf.cc);
//   CameraMetadataNative (camera_metadata_jni.cc); ImageReader, SurfaceUtils
//   and com.gesher.server.CameraFrames (camera_frames.cc).
// - com.gesher.server.WindowsCaptions: Windows' caption style (caption_jni.cc).
// - com.gesher.server.WindowsNfc: NFC reader mode over the PC's contactless
//   PC/SC reader (nfc/nfc_jni.cc).
// - com.gesher.server.WindowsShare: Windows' Share UI for the chooser
//   (share_jni.cc over share_win.cc).

#include <jni.h>
#include <log/log.h>
#include <nativehelper/JNIHelp.h>
#include <nativehelper/scoped_local_ref.h>
#include <nativehelper/scoped_utf_chars.h>

#include <string>
#include <vector>

#include "camera_mf.h"
#include "brokered_camera.h"
#include <gesher/binder_endpoint.h>
#include "core_jni_helpers.h"
#include "gesher_jni.h"
#include "location_win.h"

namespace android {

void LogCameraDeliveryTrace();  // camera_frames.cc, opt-in recording diagnostics

namespace {

namespace loc = gesher::devices::location;

void SetResult(JNIEnv* env, jintArray hrOut, HRESULT hr) {
  if (hrOut != nullptr && env->GetArrayLength(hrOut) > 0) {
    jint value = static_cast<jint>(hr);
    env->SetIntArrayRegion(hrOut, 0, 1, &value);
  }
}

jint WindowsLocation_access(JNIEnv* env, jclass, jintArray hrOut) {
  HRESULT hr = S_OK;
  loc::Access access = loc::RequestAccess(&hr);
  SetResult(env, hrOut, hr);
  return access;
}

jint WindowsLocation_status(JNIEnv* env, jclass, jintArray hrOut) {
  HRESULT hr = S_OK;
  int status = loc::Status(&hr);
  SetResult(env, hrOut, hr);
  return status;
}

// out: latitude, longitude, accuracy, altitude (NaN: none), altitude accuracy,
// heading, speed (NaN: none), Unix time in ms, position source (-1: unknown).
constexpr int kFixValues = 9;

jint WindowsLocation_getFix(JNIEnv* env, jclass, jboolean high, jlong maxAgeMs, jlong timeoutMs,
                            jdoubleArray out) {
  if (out == nullptr || env->GetArrayLength(out) < kFixValues) return E_INVALIDARG;
  loc::Fix fix;
  HRESULT hr = loc::GetFix(high, maxAgeMs, timeoutMs, &fix);
  if (FAILED(hr)) return hr;
  const double nan = __builtin_nan("");
  jdouble values[kFixValues] = {
      fix.latitude,
      fix.longitude,
      fix.accuracy,
      fix.hasAltitude ? fix.altitude : nan,
      fix.hasAltitudeAccuracy ? fix.altitudeAccuracy : nan,
      fix.hasHeading ? fix.heading : nan,
      fix.hasSpeed ? fix.speed : nan,
      static_cast<double>(fix.timeMillis),
      static_cast<double>(fix.source),
  };
  env->SetDoubleArrayRegion(out, 0, kFixValues, values);
  return S_OK;
}

jboolean WindowsLocation_hasGnss(JNIEnv* env, jclass, jintArray hrOut) {
  HRESULT hr = S_OK;
  bool present = loc::HasGnssReceiver(&hr);
  SetResult(env, hrOut, hr);
  return present ? JNI_TRUE : JNI_FALSE;
}

const JNINativeMethod gWindowsLocationMethods[] = {
    {"nativeAccess", "([I)I", GESHER_JNI(WindowsLocation_access)},
    {"nativeStatus", "([I)I", GESHER_JNI(WindowsLocation_status)},
    {"nativeGetFix", "(ZJJ[D)I", GESHER_JNI(WindowsLocation_getFix)},
    {"nativeHasGnss", "([I)Z", GESHER_JNI(WindowsLocation_hasGnss)},
};

// --- com.gesher.server.WindowsCamera: the capture devices (camera_mf.h) ----------------

namespace cam = gesher::devices::camera;

// One string per device: "id\tname\tWxH@D/D2...,WxH@D,...\tflags": each size with D,
// the shortest frame duration in nanoseconds of the fastest rate the device offers at it
// (camera_mf.h's Device::min_frame_durations_ns), then its other rates' durations
// (Device::frame_durations_ns; "@D" left out when no rate is stated); flags a comma-separated list of what the device really has: "af" when its
// focus runs automatically and can be locked (camera_mf.h's Device::autofocus), else
// empty.
jobjectArray WindowsCamera_list(JNIEnv* env, jclass) {
  const auto& devices = gesher::binder_endpoint::Current().IsGuest()
      ? cam::ListBrokered(nullptr) : cam::List(nullptr);
  jclass string = env->FindClass("java/lang/String");
  jobjectArray result = env->NewObjectArray(static_cast<jsize>(devices.size()), string, nullptr);
  for (size_t i = 0; i < devices.size(); ++i) {
    const cam::Device& d = devices[i];
    std::string line = d.id + "\t" + d.name + "\t";
    for (size_t k = 0; k < d.sizes.size(); ++k) {
      if (k > 0) line += ",";
      line += std::to_string(d.sizes[k].first) + "x" + std::to_string(d.sizes[k].second);
      if (k < d.frame_durations_ns.size() && !d.frame_durations_ns[k].empty()) {
        // Every rate the size is offered at, fastest first: "@D1/D2...".
        for (size_t r = 0; r < d.frame_durations_ns[k].size(); ++r) {
          line += (r == 0 ? "@" : "/") + std::to_string(d.frame_durations_ns[k][r]);
        }
      } else if (k < d.min_frame_durations_ns.size() && d.min_frame_durations_ns[k] > 0) {
        line += "@" + std::to_string(d.min_frame_durations_ns[k]);
      }
    }
    line += "\t";
    if (d.autofocus) line += "af";
    ScopedLocalRef<jstring> s(env, env->NewStringUTF(line.c_str()));
    env->SetObjectArrayElement(result, static_cast<jsize>(i), s.get());
  }
  return result;
}

jstring WindowsCamera_status(JNIEnv* env, jclass) {
  std::string status;
  if (gesher::binder_endpoint::Current().IsGuest()) cam::ListBrokered(&status);
  else cam::List(&status);
  return env->NewStringUTF(status.c_str());
}

// Opens a device: a handle, or 0 with out[2] = the HRESULT; out[0..1] = the frame size,
// out[3] (when there) the frame duration in ns of the rate it was configured at (0
// unknown).
jlong WindowsCamera_open(JNIEnv* env, jclass, jstring id, jint width, jint height,
                         jstring tag, jintArray out) {
  ScopedUtfChars chars(env, id);
  if (chars.c_str() == nullptr) return 0;
  gesher::capture_policy::Attribution attribution;
  if (tag != nullptr) {
    const jsize size = env->GetStringLength(tag);
    if (static_cast<size_t>(size) <= attribution.tag.size()) {
      attribution.length = static_cast<uint16_t>(size);
      if (size != 0) env->GetStringRegion(tag, 0, size,
          reinterpret_cast<jchar*>(attribution.tag.data()));
      if (env->ExceptionCheck()) return 0;
    }
  }
  HRESULT hr = S_OK;
  std::unique_ptr<cam::Capture> capture = gesher::binder_endpoint::Current().IsGuest()
      ? cam::OpenBrokered(chars.c_str(), width, height, attribution, &hr)
      : cam::Open(chars.c_str(), width, height, &hr);
  if (capture) {
    ALOGI("camera: opened %s at %dx%d through %s; frame duration %lld ns", chars.c_str(),
          capture->width, capture->height, cam::DescribeCaptureBackend(capture->backend),
          static_cast<long long>(capture->frame_duration_ns));
  } else {
    ALOGI("camera: opening %s failed: HRESULT 0x%08lX", chars.c_str(),
          static_cast<unsigned long>(hr));
  }
  int64_t duration = capture ? capture->frame_duration_ns : 0;
  jint values[4] = {capture ? capture->width : 0, capture ? capture->height : 0,
                    static_cast<jint>(hr),
                    duration > 0 && duration <= 0x7fffffff ? static_cast<jint>(duration) : 0};
  if (out != nullptr) {
    jsize n = env->GetArrayLength(out);
    if (n >= 3) env->SetIntArrayRegion(out, 0, n >= 4 ? 4 : 3, values);
  }
  return reinterpret_cast<jlong>(capture.release());
}

// The next frame (NV12) into `frame`: 0, or the failure's HRESULT.
jint WindowsCamera_read(JNIEnv* env, jclass, jlong handle, jbyteArray frame) {
  auto* capture = reinterpret_cast<cam::Capture*>(handle);
  if (capture == nullptr) return E_INVALIDARG;
  std::lock_guard<std::mutex> lock(capture->jni_read_mutex);
  cam::TraceSample trace(capture->jni_read_trace);
  const int64_t pixels = static_cast<int64_t>(capture->width) * capture->height;
  if (frame == nullptr || capture->width <= 0 || capture->height <= 0 ||
      capture->width % 2 != 0 || capture->height % 2 != 0 || pixels > INT32_MAX / 3 * 2 ||
      env->GetArrayLength(frame) < pixels * 3 / 2) {
    return E_INVALIDARG;
  }
  trace.Step(0);
  auto& buffer = capture->jni_read_buffer;
  buffer.resize(static_cast<size_t>(pixels * 3 / 2));
  trace.Step(1);
  HRESULT hr = capture->Read(buffer.data());
  trace.Step(2);
  if (SUCCEEDED(hr)) {
    env->SetByteArrayRegion(frame, 0, static_cast<jsize>(buffer.size()),
                            reinterpret_cast<const jbyte*>(buffer.data()));
  }
  trace.Step(3);
  return static_cast<jint>(hr);
}

void WindowsCamera_close(JNIEnv*, jclass, jlong handle) {
  delete reinterpret_cast<cam::Capture*>(handle);
  LogCameraDeliveryTrace();
}

// Selects the rate for an AE target FPS range topping at `max_fps` (camera_mf.h's
// Capture::SetRate): 0 or the HRESULT; out[0] = the frame duration (ns, 0 unknown),
// out[1] = 1 when a rate at most `max_fps` exists.
jint WindowsCamera_setRate(JNIEnv* env, jclass, jlong handle, jint max_fps, jintArray out) {
  auto* capture = reinterpret_cast<cam::Capture*>(handle);
  if (capture == nullptr) return E_INVALIDARG;
  std::lock_guard<std::mutex> lock(capture->jni_read_mutex);
  bool reachable = true;
  HRESULT hr = capture->SetRate(max_fps, &reachable);
  int64_t duration = capture->frame_duration_ns;
  jint values[2] = {duration > 0 && duration <= 0x7fffffff ? static_cast<jint>(duration) : 0,
                    reachable ? 1 : 0};
  if (out != nullptr && env->GetArrayLength(out) >= 2) env->SetIntArrayRegion(out, 0, 2, values);
  return static_cast<jint>(hr);
}

// Focus control (camera_mf.h's FocusOp): 0 or the failure's HRESULT; out[0..1] = the
// lens position and the driver's flags afterwards.
jint WindowsCamera_focus(JNIEnv* env, jclass, jlong handle, jint op, jintArray out) {
  auto* capture = reinterpret_cast<cam::Capture*>(handle);
  if (capture == nullptr) return E_INVALIDARG;
  long value = 0, flags = 0;
  HRESULT hr = capture->Focus(op, &value, &flags);
  if (out != nullptr && env->GetArrayLength(out) >= 2) {
    jint values[2] = {static_cast<jint>(value), static_cast<jint>(flags)};
    env->SetIntArrayRegion(out, 0, 2, values);
  }
  return static_cast<jint>(hr);
}

const JNINativeMethod gWindowsCameraMethods[] = {
    {"nativeList", "()[Ljava/lang/String;", GESHER_JNI(WindowsCamera_list)},
    {"nativeSetRate", "(JI[I)I", GESHER_JNI(WindowsCamera_setRate)},
    {"nativeStatus", "()Ljava/lang/String;", GESHER_JNI(WindowsCamera_status)},
    {"nativeOpen", "(Ljava/lang/String;IILjava/lang/String;[I)J", GESHER_JNI(WindowsCamera_open)},
    {"nativeRead", "(J[B)I", GESHER_JNI(WindowsCamera_read)},
    {"nativeFocus", "(JI[I)I", GESHER_JNI(WindowsCamera_focus)},
    {"nativeClose", "(J)V", GESHER_JNI(WindowsCamera_close)},
};

}  // namespace

int register_gesher_sensors(JNIEnv* env);  // sensors_jni.cc
int register_gesher_camera_metadata(JNIEnv* env);  // camera_metadata_jni.cc
int register_gesher_camera_frames(JNIEnv* env);  // camera_frames.cc
void register_gesher_camera_ndk(JNIEnv* env);  // camera_ndk.cc
int register_gesher_bluetooth(JNIEnv* env);  // bluetooth_jni.cc
int register_gesher_webauthn(JNIEnv* env);  // webauthn_jni.cc
int register_gesher_speech(JNIEnv* env);  // speech_jni.cc
int register_gesher_captions(JNIEnv* env);  // caption_jni.cc
int register_gesher_speech_recognition(JNIEnv* env);  // speech_recognition_jni.cc
int register_gesher_hello(JNIEnv* env);  // hello_jni.cc
int register_gesher_nfc(JNIEnv* env);  // nfc/nfc_jni.cc
int register_gesher_share(JNIEnv* env);  // share_jni.cc

int register_gesher_devices(JNIEnv* env) {
  register_gesher_sensors(env);
  register_gesher_camera_metadata(env);
  register_gesher_camera_frames(env);
  register_gesher_camera_ndk(env);
  register_gesher_bluetooth(env);
  register_gesher_webauthn(env);
  register_gesher_speech(env);
  register_gesher_captions(env);
  register_gesher_speech_recognition(env);
  register_gesher_hello(env);
  register_gesher_nfc(env);
  register_gesher_share(env);
  RegisterGesherNatives(env, "com/gesher/server/WindowsCamera", gWindowsCameraMethods,
                        NELEM(gWindowsCameraMethods));
  RegisterGesherNatives(env, "com/gesher/server/WindowsLocation", gWindowsLocationMethods,
                        NELEM(gWindowsLocationMethods));
  return 0;
}

}  // namespace android
