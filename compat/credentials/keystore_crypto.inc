/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
/* Included by the production credentials library and the isolated host JNI test.
 * No system-server guard: this seals an app's own software store under the
 * current runtime Windows identity. It does not authorize Android key use. */
JNIEXPORT jbyteArray GESHER_NATIVE
Java_com_gesher_app_AndroidKeyStore_nativeCrypt(JNIEnv* env, jclass cls,
                                              jbyteArray input, jboolean protect) {
  (void)cls;
  if (input == NULL) {
    Fail(env, "java/lang/IllegalArgumentException", "Missing key storage payload");
    return NULL;
  }
  const jsize size = (*env)->GetArrayLength(env, input);
  if (size <= 0 || size > 16 * 1024 * 1024) {
    Fail(env, "java/lang/IllegalArgumentException", "Invalid key storage payload size");
    return NULL;
  }
  BYTE* bytes = (BYTE*)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)size);
  if (bytes == NULL) {
    Fail(env, "java/lang/OutOfMemoryError", "Key storage allocation failed");
    return NULL;
  }
  (*env)->GetByteArrayRegion(env, input, 0, size, (jbyte*)bytes);
  if ((*env)->ExceptionCheck(env)) {
    SecureZeroMemory(bytes, (SIZE_T)size); HeapFree(GetProcessHeap(), 0, bytes);
    return NULL;
  }
  DATA_BLOB source = {(DWORD)size, bytes}, output = {0, NULL};
  BYTE purpose[] = "Gesher AndroidKeyStore GKP1";
  DATA_BLOB entropy = {(DWORD)(sizeof(purpose) - 1), purpose};
  const BOOL ok = protect
      ? CryptProtectData(&source, L"Gesher AndroidKeyStore", &entropy, NULL, NULL,
                         CRYPTPROTECT_UI_FORBIDDEN, &output)
      : CryptUnprotectData(&source, NULL, &entropy, NULL, NULL,
                           CRYPTPROTECT_UI_FORBIDDEN, &output);
  SecureZeroMemory(bytes, (SIZE_T)size); HeapFree(GetProcessHeap(), 0, bytes);
  if (!ok) {
    Fail(env, "java/lang/SecurityException", "Windows key storage protection failed");
    return NULL;
  }
  jbyteArray result = NULL;
  if (output.cbData > 0 && output.cbData <= 16 * 1024 * 1024) {
    result = (*env)->NewByteArray(env, (jsize)output.cbData);
    if (result != NULL)
      (*env)->SetByteArrayRegion(env, result, 0, (jsize)output.cbData, (jbyte*)output.pbData);
  } else {
    Fail(env, "java/lang/SecurityException", "Invalid Windows key storage result");
  }
  SecureZeroMemory(output.pbData, output.cbData); LocalFree(output.pbData);
  return result;
}
