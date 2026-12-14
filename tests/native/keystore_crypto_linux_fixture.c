/* Linux-only JNI serialization adapter; never linked into a Gesher runtime. */
#include <jni.h>
JNIEXPORT jbyteArray JNICALL
Java_com_gesher_app_AndroidKeyStore_nativeCrypt(JNIEnv* env, jclass cls,
                                              jbyteArray input, jboolean protect) {
  (void)cls;
  jclass fixture = (*env)->FindClass(env, "com/gesher/tests/ProtectionFixture");
  if (fixture == NULL) return NULL;
  jmethodID method = (*env)->GetStaticMethodID(env, fixture, "crypt", "([BZ)[B");
  if (method == NULL) return NULL;
  jbyteArray result = (jbyteArray)(*env)->CallStaticObjectMethod(env, fixture, method, input, protect);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    jclass failure = (*env)->FindClass(env, "java/lang/SecurityException");
    if (failure != NULL) (*env)->ThrowNew(env, failure, "Isolated fixture authentication failed");
    return NULL;
  }
  return result;
}
