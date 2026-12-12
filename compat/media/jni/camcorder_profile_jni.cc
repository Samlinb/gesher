// Gesher: android.media.CamcorderProfile's natives in libmedia_jni.so
// (docs/media-api-inventory.md), derived from CameraService's real camera
// sizes and Gesher's real MediaRecorder encoder capabilities.
#include <jni.h>

#include <mutex>
#include <vector>

#include "../camcorder_profile.h"
#include "../encode/encoder.h"
#include "jni_util.h"
#include "media_jni.h"

namespace gesher::media {
namespace {

struct CamcorderRefs {
  bool initialized = false;
  jclass camcorder_profile_cls = nullptr;
  jmethodID camcorder_profile_ctor = nullptr;
  jclass encoder_profiles_cls = nullptr;
  jmethodID encoder_profiles_ctor = nullptr;
  jclass video_profile_cls = nullptr;
  jmethodID video_profile_ctor = nullptr;
  jclass audio_profile_cls = nullptr;
  jmethodID audio_profile_ctor = nullptr;
  jclass camera_service_cls = nullptr;
  jmethodID camera_sizes_method = nullptr;
  jmethodID camera_rates_method = nullptr;  // camcorderProfileFrameRates, optional
};

std::mutex gInitMutex;
CamcorderRefs gRefs;

jclass CacheClass(JNIEnv* env, const char* name) {
  jclass local = env->FindClass(name);
  if (local == nullptr) {
    env->ExceptionClear();
    return nullptr;
  }
  jclass global = static_cast<jclass>(env->NewGlobalRef(local));
  env->DeleteLocalRef(local);
  return global;
}

void EnsureInit(JNIEnv* env) {
  std::lock_guard<std::mutex> lock(gInitMutex);
  if (gRefs.initialized) return;

  gRefs.camcorder_profile_cls = CacheClass(env, "android/media/CamcorderProfile");
  if (gRefs.camcorder_profile_cls != nullptr) {
    gRefs.camcorder_profile_ctor =
        env->GetMethodID(gRefs.camcorder_profile_cls, "<init>", "(IIIIIIIIIIII)V");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      gRefs.camcorder_profile_ctor = nullptr;
    }
  }

  gRefs.encoder_profiles_cls = CacheClass(env, "android/media/EncoderProfiles");
  if (gRefs.encoder_profiles_cls != nullptr) {
    gRefs.encoder_profiles_ctor = env->GetMethodID(
        gRefs.encoder_profiles_cls, "<init>",
        "(II[Landroid/media/EncoderProfiles$VideoProfile;"
        "[Landroid/media/EncoderProfiles$AudioProfile;)V");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      gRefs.encoder_profiles_ctor = nullptr;
    }
  }

  gRefs.video_profile_cls = CacheClass(env, "android/media/EncoderProfiles$VideoProfile");
  if (gRefs.video_profile_cls != nullptr) {
    gRefs.video_profile_ctor =
        env->GetMethodID(gRefs.video_profile_cls, "<init>", "(IIIIIIIII)V");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      gRefs.video_profile_ctor = nullptr;
    }
  }

  gRefs.audio_profile_cls = CacheClass(env, "android/media/EncoderProfiles$AudioProfile");
  if (gRefs.audio_profile_cls != nullptr) {
    gRefs.audio_profile_ctor =
        env->GetMethodID(gRefs.audio_profile_cls, "<init>", "(IIIII)V");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      gRefs.audio_profile_ctor = nullptr;
    }
  }

  gRefs.camera_service_cls = CacheClass(env, "com/gesher/server/CameraService");
  if (gRefs.camera_service_cls != nullptr) {
    gRefs.camera_sizes_method =
        env->GetStaticMethodID(gRefs.camera_service_cls, "camcorderProfileSizes", "(I)[I");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      gRefs.camera_sizes_method = nullptr;
    }
    gRefs.camera_rates_method = env->GetStaticMethodID(gRefs.camera_service_cls,
                                                       "camcorderProfileFrameRates", "(I)[I");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      gRefs.camera_rates_method = nullptr;
    }
  }

  gRefs.initialized = true;
}

std::vector<CameraSize> QueryCameraSizes(JNIEnv* env, jint camera_id) {
  std::vector<CameraSize> sizes;
  if (camera_id < 0) return sizes;
  EnsureInit(env);
  if (gRefs.camera_service_cls == nullptr || gRefs.camera_sizes_method == nullptr) {
    return sizes;
  }
  jintArray arr = static_cast<jintArray>(
      env->CallStaticObjectMethod(gRefs.camera_service_cls, gRefs.camera_sizes_method, camera_id));
  if (CheckException(env, "CameraService.camcorderProfileSizes") || arr == nullptr) {
    return sizes;
  }
  const jsize len = env->GetArrayLength(arr);
  if (len >= 2) {
    std::vector<jint> raw(static_cast<size_t>(len));
    env->GetIntArrayRegion(arr, 0, len, raw.data());
    if (!CheckException(env, "CamcorderProfile.GetIntArrayRegion")) {
      const size_t pairs = static_cast<size_t>(len / 2);
      sizes.reserve(pairs);
      for (size_t i = 0; i < pairs; ++i) {
        sizes.push_back(CameraSize{raw[i * 2], raw[i * 2 + 1]});
      }
    }
  }
  env->DeleteLocalRef(arr);
  // Each size's real frame rate, when the camera service reports them.
  if (!sizes.empty() && gRefs.camera_rates_method != nullptr) {
    jintArray rates = static_cast<jintArray>(env->CallStaticObjectMethod(
        gRefs.camera_service_cls, gRefs.camera_rates_method, camera_id));
    if (!CheckException(env, "CameraService.camcorderProfileFrameRates") && rates != nullptr) {
      const jsize n = env->GetArrayLength(rates);
      if (static_cast<size_t>(n) == sizes.size()) {
        std::vector<jint> raw(static_cast<size_t>(n));
        env->GetIntArrayRegion(rates, 0, n, raw.data());
        if (!CheckException(env, "CamcorderProfile.GetIntArrayRegion")) {
          for (size_t i = 0; i < sizes.size(); ++i) sizes[i].max_fps = raw[i] > 0 ? raw[i] : 0;
        }
      }
    }
    if (rates != nullptr) env->DeleteLocalRef(rates);
  }
  return sizes;
}

void JNICALL CP_native_init(JNIEnv* env, jclass) {
  EnsureInit(env);
}

jboolean JNICALL CP_native_has_camcorder_profile(JNIEnv* env, jclass, jint camera_id,
                                                 jint quality) {
  const std::vector<CameraSize> sizes = QueryCameraSizes(env, camera_id);
  return ResolveCamcorderProfile(sizes, quality, false, nullptr)
             ? JNI_TRUE
             : JNI_FALSE;
}

jobject JNICALL CP_native_get_camcorder_profile(JNIEnv* env, jclass, jint camera_id,
                                                jint quality) {
  const std::vector<CameraSize> sizes = QueryCameraSizes(env, camera_id);
  CamcorderProfileSpec spec;
  if (!ResolveCamcorderProfile(sizes, quality, MfAacEncoderAvailable(), &spec) ||
      gRefs.camcorder_profile_cls == nullptr || gRefs.camcorder_profile_ctor == nullptr) {
    jniThrow(env, "java/lang/RuntimeException", "Error retrieving camcorder profile params");
    return nullptr;
  }
  return env->NewObject(gRefs.camcorder_profile_cls, gRefs.camcorder_profile_ctor,
                        spec.duration_secs, spec.quality, spec.file_format, spec.video_codec,
                        spec.video_bitrate, spec.video_frame_rate, spec.video_width,
                        spec.video_height, spec.audio_codec, spec.audio_bitrate,
                        spec.audio_sample_rate, spec.audio_channels);
}

jobject JNICALL CP_native_get_camcorder_profiles(JNIEnv* env, jclass, jint camera_id,
                                                 jint quality, jboolean /*advanced*/) {
  const std::vector<CameraSize> sizes = QueryCameraSizes(env, camera_id);
  CamcorderProfileSpec spec;
  if (!ResolveCamcorderProfile(sizes, quality, MfAacEncoderAvailable(), &spec) ||
      gRefs.encoder_profiles_cls == nullptr || gRefs.encoder_profiles_ctor == nullptr ||
      gRefs.video_profile_cls == nullptr || gRefs.video_profile_ctor == nullptr ||
      gRefs.audio_profile_cls == nullptr || gRefs.audio_profile_ctor == nullptr) {
    return nullptr;
  }

  jobject video = env->NewObject(gRefs.video_profile_cls, gRefs.video_profile_ctor,
                                 spec.video_codec, spec.video_width, spec.video_height,
                                 spec.video_frame_rate, spec.video_bitrate, spec.video_profile,
                                 spec.chroma_subsampling, spec.bit_depth, spec.hdr_format);
  if (CheckException(env, "EncoderProfiles.VideoProfile") || video == nullptr) {
    return nullptr;
  }

  jobjectArray videos = env->NewObjectArray(1, gRefs.video_profile_cls, video);
  env->DeleteLocalRef(video);
  if (CheckException(env, "EncoderProfiles.VideoProfile[]") || videos == nullptr) {
    return nullptr;
  }

  jobjectArray audios = nullptr;
  if (spec.has_audio) {
    jobject audio = env->NewObject(gRefs.audio_profile_cls, gRefs.audio_profile_ctor,
                                   spec.audio_codec, spec.audio_channels, spec.audio_sample_rate,
                                   spec.audio_bitrate, spec.audio_profile);
    if (CheckException(env, "EncoderProfiles.AudioProfile") || audio == nullptr) {
      env->DeleteLocalRef(videos);
      return nullptr;
    }
    audios = env->NewObjectArray(1, gRefs.audio_profile_cls, audio);
    env->DeleteLocalRef(audio);
  } else {
    audios = env->NewObjectArray(0, gRefs.audio_profile_cls, nullptr);
  }
  if (CheckException(env, "EncoderProfiles.AudioProfile[]") || audios == nullptr) {
    env->DeleteLocalRef(videos);
    return nullptr;
  }

  jobject profiles = env->NewObject(gRefs.encoder_profiles_cls, gRefs.encoder_profiles_ctor,
                                    spec.duration_secs, spec.file_format, videos, audios);
  env->DeleteLocalRef(videos);
  env->DeleteLocalRef(audios);
  if (CheckException(env, "EncoderProfiles")) {
    return nullptr;
  }
  return profiles;
}

const JNINativeMethod kCamcorderProfileMethods[] = {
    {"native_init", "()V", GESHER_NATIVE(CP_native_init)},
    {"native_has_camcorder_profile", "(II)Z", GESHER_NATIVE(CP_native_has_camcorder_profile)},
    {"native_get_camcorder_profile", "(II)Landroid/media/CamcorderProfile;",
     GESHER_NATIVE(CP_native_get_camcorder_profile)},
    {"native_get_camcorder_profiles", "(IIZ)Landroid/media/EncoderProfiles;",
     GESHER_NATIVE(CP_native_get_camcorder_profiles)},
};

}  // namespace

int RegisterCamcorderProfile(JNIEnv* env) {
  if (!RegisterStandins(env, "android/media/CamcorderProfile")) return 0;
  RegisterMethods(env, "android/media/CamcorderProfile", kCamcorderProfileMethods);
  return 0;
}

}  // namespace gesher::media
