// Gesher: what every native table in libandroid_runtime shares (RFC #713).
#pragma once

#include <jni.h>

#include <string>

namespace android {

// Registers a table for `className`. A class the VM does not have, or one that lacks
// these natives, is skipped, not fatal: the natives tests load stand-ins of some classes.
// Defined in compat/framework/services_natives.cc.
int RegisterGesherNatives(JNIEnv* env, const char* className, const JNINativeMethod* methods,
                          int count);

}  // namespace android

// Plain C++ helpers for natives, not natives themselves: they are never put in a table,
// so they need neither JNICALL nor GESHER_JNI (docs/decisions/0006-managed-abi.md).
namespace gesher::jni {

static_assert(sizeof(wchar_t) == sizeof(jchar), "Windows' wchar_t holds one UTF-16 unit");

// Stores `value` at array[index]; does nothing for a null or too short array, so an
// optional out-parameter needs no check at the call.
inline void SetIntElement(JNIEnv* env, jintArray array, jsize index, jint value) {
  if (array != nullptr && env->GetArrayLength(array) > index) {
    env->SetIntArrayRegion(array, index, 1, &value);
  }
}

// The UTF-16 text of `string` as a wide string; empty for null or when the VM cannot
// give the characters.
inline std::wstring WideStringOf(JNIEnv* env, jstring string) {
  if (string == nullptr) return std::wstring();
  const jchar* chars = env->GetStringChars(string, nullptr);
  if (chars == nullptr) return std::wstring();
  std::wstring wide(reinterpret_cast<const wchar_t*>(chars),
                    static_cast<size_t>(env->GetStringLength(string)));
  env->ReleaseStringChars(string, chars);
  return wide;
}

// A new java.lang.String (local reference) with the text of `wide`.
inline jstring NewJavaString(JNIEnv* env, const std::wstring& wide) {
  return env->NewString(reinterpret_cast<const jchar*>(wide.data()),
                        static_cast<jsize>(wide.size()));
}

}  // namespace gesher::jni
