// Gesher: android.media.AudioRecord's natives over the capture engine
// (compat/media/audio/capture.h; docs/media.md "Recording", ADR 0059).
//
// In place of frameworks/base core/jni/android_media_AudioRecord.cpp, which
// drives libaudioclient's AudioRecord against AudioFlinger: each Java
// AudioRecord owns a CaptureStream of this process's capture engine. As
// AudioFlinger does, the setup refuses an app whose manifest lacks
// RECORD_AUDIO (the record stays uninitialized; startRecording throws).
// Markers and periodic positions come back through
// AudioRecord.postEventFromNative, from the capture thread.

#include <jni.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>

#include "../audio/capture.h"
#include "../audio/engine.h"
#include "../audio/record_op.h"
#include "../audio/record_permission.h"
#include "../audio/log.h"
#include "../audio/shared_state.h"
#include "jni_util.h"
#include "media_jni.h"

namespace gesher::media {
namespace {

constexpr int kEncodingPcm16 = 2;
constexpr int kEncodingPcm8 = 3;
constexpr int kEncodingPcmFloat = 4;
constexpr int kEncodingPcm24Packed = 21;
constexpr int kEncodingPcm32 = 22;
constexpr int kEncodingDefault = 1;
// AudioRecord's AUDIORECORD_ERROR_SETUP_* codes and native events.
constexpr int kSetupZeroFrameCount = -16;
constexpr int kSetupInvalidChannelMask = -17;
constexpr int kSetupInvalidFormat = -18;
constexpr int kSetupNativeInitFailed = -20;
constexpr int kEventMarker = 2;
constexpr int kEventNewPos = 3;
// AudioSystem's Java status codes.
constexpr int kJavaSuccess = 0;
constexpr int kJavaError = -1;
constexpr int kJavaBadValue = -2;
constexpr int kJavaInvalidOperation = -3;
constexpr int kJavaPermissionDenied = -4;
constexpr int kJavaDeadObject = -6;

struct {
  jfieldID native_handle;  // long mNativeAudioRecordHandle
  jfieldID jni_data;       // long mNativeJNIDataHandle
  jclass clazz;
  jmethodID post_event;    // static postEventFromNative(Object, int, int, int, Object)
} gFields;

std::mutex gLock;
std::atomic<JavaVM*> g_jvm{nullptr};

struct JniRecord {
  std::shared_ptr<CaptureStream> stream;
  std::shared_ptr<GlobalRef> weak_this;
};

PcmFormat ToPcm(int encoding, bool* ok) {
  *ok = true;
  switch (encoding) {
    case kEncodingPcm8: return PcmFormat::kU8;
    case kEncodingPcm16:
    case kEncodingDefault: return PcmFormat::kS16;
    case kEncodingPcmFloat: return PcmFormat::kFloat;
    case kEncodingPcm24Packed: return PcmFormat::kS24Packed;
    case kEncodingPcm32: return PcmFormat::kS32;
  }
  *ok = false;
  return PcmFormat::kS16;
}

std::shared_ptr<CaptureStream> GetStream(JNIEnv* env, jobject thiz) {
  std::lock_guard<std::mutex> lock(gLock);
  auto* jr = reinterpret_cast<JniRecord*>(env->GetLongField(thiz, gFields.jni_data));
  return jr != nullptr ? jr->stream : nullptr;
}

void PostToJava(const std::shared_ptr<GlobalRef>& weak, int what, int arg1) {
  JNIEnv* env = AttachedEnv("gesher-record-cb");
  if (env == nullptr) return;
  env->CallStaticVoidMethod(gFields.clazz, gFields.post_event, weak->get(), what, arg1, 0, nullptr);
  CheckException(env, "AudioRecord.postEventFromNative");
}

jint JNICALL AR_setup(JNIEnv* env, jobject thiz, jobject weak_this, jobject attributes,
                      jintArray jSampleRate, jint channelMask, jint channelIndexMask, jint audioFormat,
                      jint buffSizeInBytes, jintArray jSession, jobject /*attributionSource*/,
                      jlong nativeRecordInJavaObj, jint /*maxSharedAudioHistoryMs*/,
                      jint /*halInputFlags*/) {
  if (nativeRecordInJavaObj != 0) {
    MEDIA_LOGW("AudioRecord: native AudioRecords are not supported");
    return kSetupNativeInitFailed;
  }
  if (jSampleRate == nullptr || jSession == nullptr || attributes == nullptr) return kJavaError;
  if (!MayRecordAudio(env)) {
    MEDIA_LOGE("AudioRecord: the app does not have android.permission.RECORD_AUDIO");
    return kSetupNativeInitFailed;
  }
  EnsureAppName(env);
  int channels = channelIndexMask != 0 ? __builtin_popcount(static_cast<unsigned>(channelIndexMask))
                                       : __builtin_popcount(static_cast<unsigned>(channelMask));
  if (channels <= 0 || channels > 8) {
    MEDIA_LOGE("AudioRecord: channel mask 0x%x, index mask 0x%x", channelMask, channelIndexMask);
    return kSetupInvalidChannelMask;
  }
  bool ok;
  PcmFormat format = ToPcm(audioFormat, &ok);
  if (!ok) {
    MEDIA_LOGE("AudioRecord: encoding %d is not supported", audioFormat);
    return kSetupInvalidFormat;
  }
  if (buffSizeInBytes <= 0) return kSetupZeroFrameCount;
  jint rate = 0;
  env->GetIntArrayRegion(jSampleRate, 0, 1, &rate);
  if (rate == 0) {
    rate = static_cast<jint>(GetInputInfo().sample_rate);
    env->SetIntArrayRegion(jSampleRate, 0, 1, &rate);
  }
  jint session = 0;
  env->GetIntArrayRegion(jSession, 0, 1, &session);
  if (session == 0) {
    session = NewSessionId();
    env->SetIntArrayRegion(jSession, 0, 1, &session);
  }
  CaptureParams p;
  p.sample_rate = static_cast<uint32_t>(rate);
  p.channels = static_cast<uint32_t>(channels);
  p.format = format;
  const size_t frame = BytesPerSample(format) * static_cast<size_t>(channels);
  p.capacity_frames = std::max(static_cast<size_t>(buffSizeInBytes) / frame,
                               MinCaptureFrames(static_cast<uint32_t>(rate)));
  p.name = "AudioRecord";
  std::string error;
  auto stream = OpenCapture(p, &error);
  if (stream == nullptr) {
    MEDIA_LOGE("AudioRecord: %s", error.c_str());
    return kSetupNativeInitFailed;
  }
  auto* jr = new JniRecord();
  jr->stream = stream;
  jr->weak_this = std::make_shared<GlobalRef>(env, weak_this);
  std::weak_ptr<GlobalRef> weak = jr->weak_this;
  CaptureEvents events;
  events.marker = [weak](uint32_t pos) {
    if (auto w = weak.lock()) PostToJava(w, kEventMarker, static_cast<int>(pos));
  };
  events.new_position = [weak](uint32_t pos) {
    if (auto w = weak.lock()) PostToJava(w, kEventNewPos, static_cast<int>(pos));
  };
  stream->SetEvents(std::move(events));
  {
    std::lock_guard<std::mutex> lock(gLock);
    env->SetLongField(thiz, gFields.jni_data, reinterpret_cast<jlong>(jr));
    env->SetLongField(thiz, gFields.native_handle, reinterpret_cast<jlong>(jr));
  }
  MEDIA_LOGI("AudioRecord: %d Hz, %d channels, encoding %d, %zu frames buffered (%s)", rate, channels,
             audioFormat, p.capacity_frames, GetInputInfo().description.c_str());
  return kJavaSuccess;
}

void Release(JNIEnv* env, jobject thiz) {
  JniRecord* jr;
  {
    std::lock_guard<std::mutex> lock(gLock);
    jr = reinterpret_cast<JniRecord*>(env->GetLongField(thiz, gFields.jni_data));
    env->SetLongField(thiz, gFields.jni_data, 0);
    env->SetLongField(thiz, gFields.native_handle, 0);
  }
  if (jr == nullptr) return;
  jr->stream->Release();
  delete jr;
}

void JNICALL AR_release(JNIEnv* env, jobject thiz) { Release(env, thiz); }
void JNICALL AR_finalize(JNIEnv* env, jobject thiz) { Release(env, thiz); }

jint JNICALL AR_start(JNIEnv* env, jobject thiz, jint, jint) {
  auto s = GetStream(env, thiz);
  if (s == nullptr) {
    jniThrow(env, "java/lang/IllegalStateException", nullptr);
    return kJavaError;
  }
  // AudioPolicyService::startInput's PERMISSION_DENIED: startRecording leaves the
  // record stopped, as on Android.
  const int result = s->Start();
  return result == kOk ? kJavaSuccess
         : result == kCapturePermissionDenied ? kJavaPermissionDenied : kJavaInvalidOperation;
}

void TraceRecord(const std::shared_ptr<CaptureStream>& s, const char* point, size_t requested, ssize_t returned) {
  const char* trace = getenv("GESHER_MEDIA_TRACE_RECORD");
  if (trace == nullptr || trace[0] != '1') return;
  const auto stats = s->stats();
  MEDIA_LOGI("AudioRecord %s trace: %u Hz, capacity %zu, requested %zu bytes, returned %lld bytes, "
             "captured %llu, read %llu, lost %u, overruns %u, timestamp %llu frames at %lld ns",
             point, s->params().sample_rate, s->capacity_frames(), requested, static_cast<long long>(returned),
             static_cast<unsigned long long>(stats.captured_frames), static_cast<unsigned long long>(stats.read_frames),
             stats.lost_frames, stats.overruns, static_cast<unsigned long long>(stats.captured_frames),
             static_cast<long long>(stats.timestamp_ns));
}

void JNICALL AR_stop(JNIEnv* env, jobject thiz) {
  auto s = GetStream(env, thiz);
  if (s == nullptr) {
    jniThrow(env, "java/lang/IllegalStateException", nullptr);
    return;
  }
  s->Stop();
  TraceRecord(s, "stop", 0, 0);
}

// Reads `bytes` into `dst`; retain a wide byte count until the array adapters
// convert it to a Java sample count (a short/float array can exceed 2 GiB).
ssize_t ReadInto(JNIEnv* env, jobject thiz, void* dst, size_t bytes, bool blocking) {
  auto s = GetStream(env, thiz);
  if (s == nullptr) return kJavaInvalidOperation;
  ssize_t n = s->Read(dst, bytes, blocking);
  TraceRecord(s, "read", bytes, n);
  return n == kCaptureDeadObject ? kJavaDeadObject : n < 0 ? kJavaError : n;
}

jint JNICALL AR_readBytes(JNIEnv* env, jobject thiz, jbyteArray data, jint offset, jint size,
                          jboolean blocking) {
  if (data == nullptr) return kJavaBadValue;
  if (offset < 0 || size < 0 || offset > env->GetArrayLength(data) - size) return kJavaBadValue;
  jbyte* p = env->GetByteArrayElements(data, nullptr);
  if (p == nullptr) return kJavaBadValue;
  ssize_t n = ReadInto(env, thiz, p + offset, static_cast<size_t>(size), blocking);
  env->ReleaseByteArrayElements(data, p, 0);
  return static_cast<jint>(n);
}

jint JNICALL AR_readShorts(JNIEnv* env, jobject thiz, jshortArray data, jint offset, jint size,
                           jboolean blocking) {
  if (data == nullptr) return kJavaBadValue;
  if (offset < 0 || size < 0 || offset > env->GetArrayLength(data) - size) return kJavaBadValue;
  jshort* p = env->GetShortArrayElements(data, nullptr);
  if (p == nullptr) return kJavaBadValue;
  ssize_t n = ReadInto(env, thiz, p + offset, static_cast<size_t>(size) * 2, blocking);
  env->ReleaseShortArrayElements(data, p, 0);
  return static_cast<jint>(n < 0 ? n : n / 2);
}

jint JNICALL AR_readFloats(JNIEnv* env, jobject thiz, jfloatArray data, jint offset, jint size,
                           jboolean blocking) {
  if (data == nullptr) return kJavaBadValue;
  if (offset < 0 || size < 0 || offset > env->GetArrayLength(data) - size) return kJavaBadValue;
  jfloat* p = env->GetFloatArrayElements(data, nullptr);
  if (p == nullptr) return kJavaBadValue;
  ssize_t n = ReadInto(env, thiz, p + offset, static_cast<size_t>(size) * 4, blocking);
  env->ReleaseFloatArrayElements(data, p, 0);
  return static_cast<jint>(n < 0 ? n : n / 4);
}

jint JNICALL AR_readDirect(JNIEnv* env, jobject thiz, jobject buffer, jint size, jboolean blocking) {
  if (buffer == nullptr || size < 0) return kJavaBadValue;
  jlong cap = env->GetDirectBufferCapacity(buffer);
  if (cap < 0) return kJavaBadValue;
  void* p = env->GetDirectBufferAddress(buffer);
  if (p == nullptr) return kJavaBadValue;
  // AudioRecord reads from the buffer's start, ignores position/limit, and
  // clamps an oversized request to its capacity (Android 16's JNI contract).
  return static_cast<jint>(ReadInto(env, thiz, p,
                                  static_cast<size_t>(std::min<jlong>(size, cap)), blocking));
}

jint JNICALL AR_bufferSizeInFrames(JNIEnv* env, jobject thiz) {
  auto s = GetStream(env, thiz);
  if (s == nullptr) {
    jniThrow(env, "java/lang/IllegalStateException", nullptr);
    return -1;
  }
  return static_cast<jint>(s->capacity_frames());
}

jint JNICALL AR_setMarker(JNIEnv* env, jobject thiz, jint marker) {
  auto s = GetStream(env, thiz);
  return s != nullptr ? s->SetMarker(static_cast<uint32_t>(marker)) : kJavaError;
}
jint JNICALL AR_getMarker(JNIEnv* env, jobject thiz) {
  auto s = GetStream(env, thiz);
  return s != nullptr ? static_cast<jint>(s->marker()) : kJavaError;
}
jint JNICALL AR_setPeriod(JNIEnv* env, jobject thiz, jint period) {
  auto s = GetStream(env, thiz);
  return s != nullptr ? s->SetUpdatePeriod(static_cast<uint32_t>(period)) : kJavaError;
}
jint JNICALL AR_getPeriod(JNIEnv* env, jobject thiz) {
  auto s = GetStream(env, thiz);
  return s != nullptr ? static_cast<jint>(s->update_period()) : kJavaError;
}

jint JNICALL AR_minBufferSize(JNIEnv*, jclass, jint rate, jint channels, jint encoding) {
  bool ok;
  PcmFormat f = ToPcm(encoding, &ok);
  if (!ok || rate <= 0 || channels <= 0) return kJavaBadValue;
  return static_cast<jint>(MinCaptureFrames(static_cast<uint32_t>(rate)) * BytesPerSample(f) *
                           static_cast<size_t>(channels));
}

jint JNICALL AR_timestamp(JNIEnv* env, jobject thiz, jobject out, jint /*timebase*/) {
  auto s = GetStream(env, thiz);
  if (s == nullptr || out == nullptr) return kJavaError;
  int64_t frames, ns;
  if (!s->Timestamp(&frames, &ns)) return kJavaInvalidOperation;
  jclass cls = env->GetObjectClass(out);
  env->SetLongField(out, env->GetFieldID(cls, "framePosition", "J"), frames);
  env->SetLongField(out, env->GetFieldID(cls, "nanoTime", "J"), ns);
  return kJavaSuccess;
}

// The input's AudioDeviceInfo id (AudioSystem's input port).
jintArray JNICALL AR_routedDevices(JNIEnv* env, jobject) {
  const bool device = GetInputInfo().device;
  jintArray a = env->NewIntArray(device ? 1 : 0);
  if (device) {
    jint id = kInputDeviceId;
    env->SetIntArrayRegion(a, 0, 1, &id);
  }
  return a;
}

jboolean JNICALL AR_setInputDevice(JNIEnv*, jobject, jint) { return JNI_TRUE; }

const JNINativeMethod kMethods[] = {
    {"native_start", "(II)I", GESHER_NATIVE(AR_start)},
    {"native_stop", "()V", GESHER_NATIVE(AR_stop)},
    {"native_setup", "(Ljava/lang/Object;Ljava/lang/Object;[IIIII[ILandroid/os/Parcel;JII)I",
     GESHER_NATIVE(AR_setup)},
    {"native_finalize", "()V", GESHER_NATIVE(AR_finalize)},
    {"native_release", "()V", GESHER_NATIVE(AR_release)},
    {"native_read_in_byte_array", "([BIIZ)I", GESHER_NATIVE(AR_readBytes)},
    {"native_read_in_short_array", "([SIIZ)I", GESHER_NATIVE(AR_readShorts)},
    {"native_read_in_float_array", "([FIIZ)I", GESHER_NATIVE(AR_readFloats)},
    {"native_read_in_direct_buffer", "(Ljava/lang/Object;IZ)I", GESHER_NATIVE(AR_readDirect)},
    {"native_get_buffer_size_in_frames", "()I", GESHER_NATIVE(AR_bufferSizeInFrames)},
    {"native_set_marker_pos", "(I)I", GESHER_NATIVE(AR_setMarker)},
    {"native_get_marker_pos", "()I", GESHER_NATIVE(AR_getMarker)},
    {"native_set_pos_update_period", "(I)I", GESHER_NATIVE(AR_setPeriod)},
    {"native_get_pos_update_period", "()I", GESHER_NATIVE(AR_getPeriod)},
    {"native_get_min_buff_size", "(III)I", GESHER_NATIVE(AR_minBufferSize)},
    {"native_setInputDevice", "(I)Z", GESHER_NATIVE(AR_setInputDevice)},
    {"native_getRoutedDeviceIds", "()[I", GESHER_NATIVE(AR_routedDevices)},
    {"native_get_timestamp", "(Landroid/media/AudioTimestamp;I)I", GESHER_NATIVE(AR_timestamp)},
};

}  // namespace

bool MayRecordAudio(JNIEnv* env) {
  struct ScopedDetach {
    JavaVM* vm = nullptr;
    ~ScopedDetach() {
      if (vm != nullptr) vm->DetachCurrentThread();
    }
  } detach;
  struct EnvOut {
    JNIEnv** target;
    void* raw = nullptr;
    bool via_void = false;
    ~EnvOut() {
      if (via_void) *target = static_cast<JNIEnv*>(raw);
    }
    operator JNIEnv**() { return target; }
    operator void**() {
      via_void = true;
      return &raw;
    }
  };
  if (env != nullptr) {
    if (g_jvm.load(std::memory_order_acquire) == nullptr) {
      JavaVM* vm = nullptr;
      if (env->GetJavaVM(&vm) == JNI_OK && vm != nullptr) {
        g_jvm.store(vm, std::memory_order_release);
      }
    }
  } else {
    JavaVM* vm = g_jvm.load(std::memory_order_acquire);
    if (vm == nullptr) {
      vm = Vm();
      if (vm != nullptr) g_jvm.store(vm, std::memory_order_release);
    }
    if (vm == nullptr) return false;
    void* raw_env = nullptr;
    const jint status = vm->GetEnv(&raw_env, JNI_VERSION_1_6);
    if (status == JNI_OK) {
      env = static_cast<JNIEnv*>(raw_env);
      if (env == nullptr) return false;
    } else if (status == JNI_EDETACHED) {
      JavaVMAttachArgs args = {JNI_VERSION_1_6, const_cast<char*>("gesher-record"), nullptr};
      const jint attached = vm->AttachCurrentThreadAsDaemon(EnvOut{&env}, &args);
      if (attached != JNI_OK || env == nullptr) return false;
      detach.vm = vm;
    } else {
      return false;
    }
  }
  jclass cls = env->FindClass("com/gesher/server/AudioService");
  if (cls == nullptr) {
    // A bare runtime has no authoritative recording identity or permission store.
    env->ExceptionClear();
    return false;
  }
  jmethodID m = env->GetStaticMethodID(cls, "recordAudioAllowed", "()Z");
  if (m == nullptr) {
    env->ExceptionClear();
    env->DeleteLocalRef(cls);
    return false;
  }
  jboolean ok = env->CallStaticBooleanMethod(cls, m);
  if (CheckException(env, "AudioService.recordAudioAllowed")) ok = JNI_FALSE;
  env->DeleteLocalRef(cls);
  return ok == JNI_TRUE;
}

namespace {

// --- OP_RECORD_AUDIO host (record_op.h): com.gesher.server.RecordingAppOp ---------------

void JNICALL RAO_setMuted(JNIEnv*, jclass, jlong cookie, jboolean muted) {
  SetRecordingOpMuted(static_cast<int64_t>(cookie), muted == JNI_TRUE);
}

const JNINativeMethod kRecordingAppOpMethods[] = {
    {"nativeSetMuted", "(JZ)V", GESHER_NATIVE(RAO_setMuted)},
};

// A recorder's start may come from any thread (AAudio, OpenSL ES, the capture
// thread); each is attached as AttachedEnv attaches media threads. Without a VM or
// the Java policy class there is no authority to record: the start is denied.
int64_t HostStartRecordingOp(int64_t cookie) {
  JNIEnv* env = AttachedEnv("gesher-record");
  if (env == nullptr) return 0;
  jclass cls = env->FindClass("com/gesher/server/RecordingAppOp");
  if (cls == nullptr) {
    env->ExceptionClear();
    MEDIA_LOGE("AudioRecord: no recording app-op policy; recording is denied");
    return 0;
  }
  int64_t handle = 0;
  // Registered once, before the first start(), which reports the session's first
  // state through it.
  static std::once_flag registration;
  static bool registered = false;
  std::call_once(registration, [&] {
    registered = env->RegisterNatives(cls, kRecordingAppOpMethods, 1) == 0;
    if (!registered) CheckException(env, "RecordingAppOp natives");
  });
  if (registered) {
    jmethodID start = env->GetStaticMethodID(cls, "start", "(J)Lcom/gesher/server/RecordingAppOp;");
    if (start == nullptr) {
      env->ExceptionClear();
    } else {
      jobject op = env->CallStaticObjectMethod(cls, start, static_cast<jlong>(cookie));
      if (CheckException(env, "RecordingAppOp.start")) op = nullptr;
      if (op != nullptr) {
        handle = reinterpret_cast<int64_t>(env->NewGlobalRef(op));
        env->DeleteLocalRef(op);
      }
    }
  }
  env->DeleteLocalRef(cls);
  return handle;
}

void HostFinishRecordingOp(int64_t handle) {
  JNIEnv* env = AttachedEnv("gesher-record");
  if (env == nullptr) return;
  jobject op = reinterpret_cast<jobject>(handle);
  jclass cls = env->GetObjectClass(op);
  jmethodID finish = cls != nullptr ? env->GetMethodID(cls, "finish", "()V") : nullptr;
  if (finish == nullptr) {
    env->ExceptionClear();
  } else {
    env->CallVoidMethod(op, finish);
    CheckException(env, "RecordingAppOp.finish");
  }
  if (cls != nullptr) env->DeleteLocalRef(cls);
  env->DeleteGlobalRef(op);
}

// The standalone native launcher has no Java provider. In ART retain the
// live UID grant decision. Missing Java policy cannot authorize recording.
[[maybe_unused]] const bool g_record_permission_registered =
    (SetRecordingPermissionProvider([] { return MayRecordAudio(nullptr); }),
     SetRecordingOpHost({HostStartRecordingOp, HostFinishRecordingOp}), true);
}

int RegisterAudioRecord(JNIEnv* env) {
  if (env != nullptr) {
    JavaVM* vm = nullptr;
    if (env->GetJavaVM(&vm) == JNI_OK && vm != nullptr) {
      g_jvm.store(vm, std::memory_order_release);
    }
  }
  SetRecordingPermissionProvider([] { return MayRecordAudio(nullptr); });
  SetRecordingOpHost({HostStartRecordingOp, HostFinishRecordingOp});
  if (!RegisterStandins(env, "android/media/AudioRecord")) return 0;
  jclass cls = env->FindClass("android/media/AudioRecord");
  if (cls == nullptr) {
    env->ExceptionClear();
    return 0;
  }
  gFields.clazz = static_cast<jclass>(env->NewGlobalRef(cls));
  gFields.native_handle = env->GetFieldID(cls, "mNativeAudioRecordHandle", "J");
  gFields.jni_data = env->GetFieldID(cls, "mNativeJNIDataHandle", "J");
  gFields.post_event = env->GetStaticMethodID(cls, "postEventFromNative",
                                              "(Ljava/lang/Object;IIILjava/lang/Object;)V");
  if (gFields.native_handle == nullptr || gFields.jni_data == nullptr || gFields.post_event == nullptr) {
    CheckException(env, "AudioRecord's fields");
    return 0;
  }
  RegisterMethods(env, "android/media/AudioRecord", kMethods);
  return 0;
}

}  // namespace gesher::media
