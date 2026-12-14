/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
/* Host JVM ABI adapter for the unchanged production DPAPI entry point. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <jni.h>
#define GESHER_NATIVE JNICALL
static void Fail(JNIEnv* env, const char* type, const char* message) {
  jclass cls = (*env)->FindClass(env, type);
  if (cls != NULL) (*env)->ThrowNew(env, cls, message);
}
#include "../../compat/credentials/keystore_crypto.inc"
