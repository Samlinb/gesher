// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0

// Gesher (devices track): com.gesher.server.WindowsShare's natives over
// share_win.cc (docs/windows-share.md). A session is a native handle the
// system server owns from nativeStart until nativeRelease.

#include <jni.h>
#include <log/log.h>
#include <nativehelper/JNIHelp.h>
#include <nativehelper/scoped_local_ref.h>

#include <string>
#include <utility>

#include "core_jni_helpers.h"
#include "gesher_jni.h"
#include "share_win.h"

namespace android {

namespace {

namespace share = gesher::devices::share;
using gesher::jni::SetIntElement;

constexpr jsize kMaxChars = 16 * 1024 * 1024;
constexpr jsize kMaxFiles = 256;

// Copies a Java string; false (with a pending exception) when it is invalid.
bool Copy(JNIEnv* env, jstring value, std::wstring* out) {
  jsize length = env->GetStringLength(value);
  if (length < 0 || length > kMaxChars) {
    jniThrowException(env, "java/lang/IllegalArgumentException", "Share text too long");
    return false;
  }
  out->resize(static_cast<size_t>(length));
  if (length > 0) {
    env->GetStringRegion(value, 0, length, reinterpret_cast<jchar*>(&(*out)[0]));
  }
  return !env->ExceptionCheck();
}

jboolean WindowsShare_available(JNIEnv*, jclass) {
  return share::Available() ? JNI_TRUE : JNI_FALSE;
}

// title must be nonempty; text/html may be null (absent); paths are Win32 paths;
// preview is the Win32 path of the preview image, or null.
jlong WindowsShare_start(JNIEnv* env, jclass, jstring title, jstring text, jstring html,
                         jobjectArray paths, jstring preview, jint ownerPid) {
  if (title == nullptr || paths == nullptr) {
    jniThrowNullPointerException(env, "share payload");
    return 0;
  }
  share::Payload payload;
  if (!Copy(env, title, &payload.title)) return 0;
  if (payload.title.empty()) {
    jniThrowException(env, "java/lang/IllegalArgumentException", "Share title is required");
    return 0;
  }
  if (text != nullptr) {
    payload.has_text = true;
    if (!Copy(env, text, &payload.text)) return 0;
  }
  if (html != nullptr) {
    payload.has_html = true;
    if (!Copy(env, html, &payload.html)) return 0;
  }
  jsize count = env->GetArrayLength(paths);
  if (count > kMaxFiles) {
    jniThrowException(env, "java/lang/IllegalArgumentException", "Too many shared files");
    return 0;
  }
  for (jsize i = 0; i < count; ++i) {
    ScopedLocalRef<jstring> path(env, static_cast<jstring>(env->GetObjectArrayElement(paths, i)));
    if (path.get() == nullptr) {
      jniThrowNullPointerException(env, "shared file path");
      return 0;
    }
    std::wstring value;
    if (!Copy(env, path.get(), &value)) return 0;
    payload.files.push_back(std::move(value));
  }
  if (preview != nullptr && !Copy(env, preview, &payload.preview)) return 0;
  share::Session* session = share::Start(std::move(payload), static_cast<DWORD>(ownerPid));
  if (session == nullptr) ALOGW("share: no session thread");
  return reinterpret_cast<jlong>(session);
}

// The next state after `seen` within timeoutMs; hrOut[0] is a failure's HRESULT,
// hrOut[1] (when present) why Windows was given no preview, or 0.
jint WindowsShare_await(JNIEnv* env, jclass, jlong handle, jint seen, jint timeoutMs,
                        jintArray hrOut) {
  auto* session = reinterpret_cast<share::Session*>(handle);
  if (session == nullptr) return share::kFailed;
  HRESULT error = S_OK;
  HRESULT preview = S_OK;
  int state = share::Await(session, seen, timeoutMs < 0 ? 0 : static_cast<DWORD>(timeoutMs),
                           &error, &preview);
  SetIntElement(env, hrOut, 0, static_cast<jint>(error));
  SetIntElement(env, hrOut, 1, static_cast<jint>(preview));
  return state;
}

void WindowsShare_cancel(JNIEnv*, jclass, jlong handle) {
  auto* session = reinterpret_cast<share::Session*>(handle);
  if (session != nullptr) share::Cancel(session);
}

void WindowsShare_release(JNIEnv*, jclass, jlong handle) {
  share::Release(reinterpret_cast<share::Session*>(handle));
}

const JNINativeMethod gMethods[] = {
    {"nativeAvailable", "()Z", GESHER_JNI(WindowsShare_available)},
    {"nativeStart",
     "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;I)J",
     GESHER_JNI(WindowsShare_start)},
    {"nativeAwait", "(JII[I)I", GESHER_JNI(WindowsShare_await)},
    {"nativeCancel", "(J)V", GESHER_JNI(WindowsShare_cancel)},
    {"nativeRelease", "(J)V", GESHER_JNI(WindowsShare_release)},
};

}  // namespace

int register_gesher_share(JNIEnv* env) {
  return RegisterGesherNatives(env, "com/gesher/server/WindowsShare", gMethods, NELEM(gMethods));
}

}  // namespace android
