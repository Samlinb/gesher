// Gesher: com.gesher.server.WindowsHost's natives (gesher-app.jar), registered
// by android_runtime.cc: what the system server's device-state services ask of
// Windows (devsvc track, docs/services.md "Device services"). The Win32 side
// is devsvc_win32.cc and devsvc_toast.c.

#include <jni.h>
#include <log/log.h>
#include <nativehelper/JNIHelp.h>

#include <errno.h>
#include <fcntl.h>
#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <gesher/revocable_file.h>
#include <gesher/egl_angle.h>
#include <cstdio>

#include "core_jni_helpers.h"
#include "gesher_jni.h"
#include "devsvc_win32.h"
#include "home_region_win.h"
#include "url_handlers_win.h"
#include "../windows/clipboard_publication.h"
#include <new>

extern "C" void __stdcall Sleep(unsigned long dwMilliseconds);

namespace android {

namespace {

int GetFd(JNIEnv* env, jobject fdo) {
  if (fdo == nullptr) return -1;
  jclass cls = env->GetObjectClass(fdo);
  if (cls == nullptr) return -1;
  jfieldID fid = env->GetFieldID(cls, "descriptor", "I");
  env->DeleteLocalRef(cls);
  if (fid == nullptr) {
    env->ExceptionClear();
    return -1;
  }
  return env->GetIntField(fdo, fid);
}

void ThrowIoException(JNIEnv* env, const char* msg) {
  jclass ioe = env->FindClass("java/io/IOException");
  if (ioe != nullptr) {
    env->ThrowNew(ioe, msg);
    env->DeleteLocalRef(ioe);
  }
}

void ThrowRevocationError(JNIEnv* env, const char* operation) {
  const int error = errno;
  const std::string message = std::string(operation) + " failed (errno " + std::to_string(error) + ")";
  ThrowIoException(env, message.c_str());
}

jlong RevocableFileDescriptors_create(JNIEnv* env, jclass) {
  const uint64_t controller = gesher::CreateRevocableFileGroup();
  if (!controller) ThrowRevocationError(env, "Create descriptor group");
  return static_cast<jlong>(controller);
}

void RevocableFileDescriptors_attach(JNIEnv* env, jclass, jlong controller, jobject descriptor) {
  const int fd = GetFd(env, descriptor);
  if (fd < 0) { ThrowIoException(env, "Bad file descriptor"); return; }
  if (gesher::AttachRevocableFileGroup(static_cast<uint64_t>(controller), fd) < 0)
    ThrowRevocationError(env, "Attach descriptor group");
}

void RevocableFileDescriptors_revoke(JNIEnv* env, jclass, jlong controller) {
  if (gesher::RevokeFileGroup(static_cast<uint64_t>(controller)) < 0)
    ThrowRevocationError(env, "Revoke descriptor group");
}

void RevocableFileDescriptors_release(JNIEnv*, jclass, jlong controller) {
  gesher::ReleaseRevocableFileGroup(static_cast<uint64_t>(controller));
}

void ThrowNullPointerException(JNIEnv* env, const char* msg) {
  jclass npe = env->FindClass("java/lang/NullPointerException");
  if (npe != nullptr) {
    env->ThrowNew(npe, msg);
    env->DeleteLocalRef(npe);
  }
}

jint Gesher_FileDispatcherImpl_lock0(JNIEnv* env, jclass, jobject fdo, jboolean block,
                                     jlong pos, jlong size, jboolean shared) {
  if (fdo == nullptr) {
    ThrowNullPointerException(env, "FileDescriptor is null");
    return -1;
  }
  int fd = GetFd(env, fdo);
  if (fd < 0) {
    ThrowIoException(env, "Bad file descriptor");
    return -1;
  }

  struct flock fl{};
  fl.l_whence = SEEK_SET;
  fl.l_start = static_cast<off_t>(pos);
  fl.l_len = (size == 0x7fffffffffffffffLL) ? 0 : static_cast<off_t>(size);
  fl.l_type = (shared == JNI_TRUE) ? F_RDLCK : F_WRLCK;

  int ret = -1;
  const int max_attempts = (block == JNI_TRUE) ? 200 : 1;
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    ret = fcntl(fd, F_SETLK, &fl);
    if (ret == 0) {
      return 0;  // sun.nio.ch.FileDispatcher.LOCKED
    }
    // Gesher's record-lock engine uses EAGAIN for a conflicting owner.
    // EACCES is an authentication/metadata access failure, not contention.
    if (errno != EAGAIN) {
      break;
    }
    if (block == JNI_TRUE) {
      Sleep(10);
    }
  }

  if (ret != 0) {
    const int error = errno;
    if (error == EAGAIN && block != JNI_TRUE) {
      return -1;  // sun.nio.ch.FileDispatcher.NO_LOCK
    }
    if (error == EINTR) {
      return 2;  // sun.nio.ch.FileDispatcher.INTERRUPTED
    }
    // FileChannel.lock assumes a non-interrupted return acquired the lock;
    // NO_LOCK is meaningful only to FileChannel.tryLock.
    const std::string message = "Lock failed (errno " + std::to_string(error) + ")";
    ThrowIoException(env, message.c_str());
    return -1;
  }
  return 0;
}

void Gesher_FileDispatcherImpl_release0(JNIEnv* env, jclass, jobject fdo, jlong pos,
                                        jlong size) {
  if (fdo == nullptr) {
    ThrowNullPointerException(env, "FileDescriptor is null");
    return;
  }
  int fd = GetFd(env, fdo);
  if (fd < 0) {
    ThrowIoException(env, "Bad file descriptor");
    return;
  }

  struct flock fl{};
  fl.l_whence = SEEK_SET;
  fl.l_start = static_cast<off_t>(pos);
  fl.l_len = (size == 0x7fffffffffffffffLL) ? 0 : static_cast<off_t>(size);
  fl.l_type = F_UNLCK;

  if (fcntl(fd, F_SETLK, &fl) < 0) {
    const int error = errno;
    const std::string message = "Release failed (errno " + std::to_string(error) + ")";
    ThrowIoException(env, message.c_str());
  }
}

const JNINativeMethod gFileDispatcherMethods[] = {
    {"lock0", "(Ljava/io/FileDescriptor;ZJJZ)I", GESHER_JNI(Gesher_FileDispatcherImpl_lock0)},
    {"release0", "(Ljava/io/FileDescriptor;JJ)V", GESHER_JNI(Gesher_FileDispatcherImpl_release0)},
};

namespace dev = gesher::devsvc;

std::u16string Str(JNIEnv* env, jstring s) {
  if (s == nullptr) return std::u16string();
  const jchar* chars = env->GetStringChars(s, nullptr);
  if (chars == nullptr) return std::u16string();
  std::u16string result;
  try { result.assign(reinterpret_cast<const char16_t*>(chars), env->GetStringLength(s)); }
  catch (...) { env->ReleaseStringChars(s, chars); throw; }
  env->ReleaseStringChars(s, chars);
  return result;
}

jstring JStr(JNIEnv* env, const std::u16string& s) {
  return env->NewString(reinterpret_cast<const jchar*>(s.data()), static_cast<jsize>(s.size()));
}

jlong WindowsHost_startEvents(JNIEnv*, jclass) {
  return static_cast<jlong>(dev::StartEvents());
}

jint WindowsHost_waitEvents(JNIEnv*, jclass, jint timeoutMs) {
  return static_cast<jint>(dev::WaitEvents(timeoutMs));
}

jobjectArray WindowsHost_nextActivation(JNIEnv* env, jclass) {
  std::u16string app_id, tag, group, arguments;
  if (!dev::PopActivation(&app_id, &tag, &group, &arguments)) return nullptr;
  jclass string_class = env->FindClass("java/lang/String");
  jobjectArray out = env->NewObjectArray(4, string_class, nullptr);
  env->DeleteLocalRef(string_class);
  if (out == nullptr) return nullptr;
  const std::u16string* parts[] = {&app_id, &tag, &group, &arguments};
  for (jsize i = 0; i < 4; i++) {
    jstring s = JStr(env, *parts[i]);
    env->SetObjectArrayElement(out, i, s);
    env->DeleteLocalRef(s);
  }
  return out;
}

jstring WindowsHost_clipboardText(JNIEnv* env, jclass) {
  std::u16string text;
  return dev::ClipboardText(&text) ? JStr(env, text) : nullptr;
}

jstring WindowsHost_clipboardHtml(JNIEnv* env, jclass) {
  std::u16string html;
  return dev::ClipboardHtml(&html) ? JStr(env, html) : nullptr;
}

jboolean WindowsHost_setClipboard(JNIEnv* env, jclass, jstring text, jstring html) {
  try {
    const auto native_text = Str(env, text);
    if (env->ExceptionCheck()) return JNI_FALSE;
    const auto native_html = Str(env, html);
    if (env->ExceptionCheck()) return JNI_FALSE;
    return dev::SetClipboard(native_text, native_html, nullptr, text != nullptr) ? JNI_TRUE : JNI_FALSE;
  } catch (const std::bad_alloc&) { return JNI_FALSE; }
}

jint WindowsHost_setClipboardSequence(JNIEnv* env, jclass, jstring text, jstring html) {
  try {
    const auto native_text = Str(env, text);
    if (env->ExceptionCheck()) return 0;
    const auto native_html = Str(env, html);
    if (env->ExceptionCheck()) return 0;
    uint32_t sequence = 0;
    return dev::SetClipboard(native_text, native_html, &sequence, text != nullptr) ? static_cast<jint>(sequence) : 0;
  } catch (const std::bad_alloc&) { return 0; }
}

jint WindowsHost_clearClipboardSequence(JNIEnv*, jclass) {
  uint32_t sequence = 0;
  return gesher::windows::ClearClipboardPublication(&sequence) ? static_cast<jint>(sequence) : 0;
}

jboolean WindowsHost_retainClipboardPublisher(JNIEnv*, jclass) {
  return gesher::windows::RetainClipboardPublisher() ? JNI_TRUE : JNI_FALSE;
}

void WindowsHost_releaseClipboardPublisher(JNIEnv*, jclass) {
  gesher::windows::ReleaseClipboardPublisher();
}

jint WindowsHost_clipboardSequence(JNIEnv*, jclass) {
  return static_cast<jint>(dev::ClipboardSequence());
}

jlongArray WindowsHost_foregroundProcess(JNIEnv* env, jclass) {
  uint32_t pid = 0;
  uint64_t created = 0;
  const char* stage = nullptr;
  unsigned long error = 0;
  if (!dev::ForegroundProcess(&pid, &created, &stage, &error)) {
    // Why the foreground owner is unknown (clipboard reads, BiometricPrompt and
    // NFC depend on it): once per step a minute, no window or process names.
    static std::mutex lock;
    static std::map<std::string, uint64_t> logged;
    const uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()) + 1;
    bool log = false;
    {
      std::lock_guard<std::mutex> guard(lock);
      uint64_t& last = logged[stage != nullptr ? stage : "unknown"];
      if (last == 0 || now - last >= 60000) {
        last = now;
        log = true;
      }
    }
    if (log) {
      ALOGW("devsvc: the foreground process is unknown at %s: %lu",
            stage != nullptr ? stage : "unknown", error);
    }
    return nullptr;
  }
  jlongArray result = env->NewLongArray(2);
  if (result != nullptr) {
    jlong values[] = {static_cast<jlong>(pid), static_cast<jlong>(created)};
    env->SetLongArrayRegion(result, 0, 2, values);
  }
  return result;
}

jint WindowsHost_sessionLockState(JNIEnv*, jclass) {
  return dev::SessionLockState();
}

jboolean WindowsHost_deviceAdminAvailable(JNIEnv*, jclass) {
  return dev::DeviceAdminServer() ? JNI_TRUE : JNI_FALSE;
}

jboolean WindowsHost_lockWorkstation(JNIEnv*, jclass) {
  return dev::LockWorkstation() ? JNI_TRUE : JNI_FALSE;
}

jint WindowsHost_alarmWait(JNIEnv*, jclass, jlong utcMillis, jboolean wakeup, jint timeoutMs) {
  return dev::AlarmWait(utcMillis, wakeup == JNI_TRUE, timeoutMs);
}

void WindowsHost_alarmKick(JNIEnv*, jclass) { dev::AlarmKick(); }

jint WindowsHost_appsUseLightTheme(JNIEnv*, jclass) { return gesher::devsvc::AppsUseLightTheme(); }

jintArray WindowsHost_powerStatus(JNIEnv* env, jclass) {
  int status[4];
  if (!dev::PowerStatus(status)) return nullptr;
  jintArray out = env->NewIntArray(4);
  if (out == nullptr) return nullptr;
  jint values[4] = {status[0], status[1], status[2], status[3]};
  env->SetIntArrayRegion(out, 0, 4, values);
  return out;
}

jboolean WindowsHost_keepAwake(JNIEnv* env, jclass, jstring reason, jboolean system,
                               jboolean display) {
  return dev::KeepAwake(Str(env, reason), system == JNI_TRUE, display == JNI_TRUE) ? JNI_TRUE
                                                                                     : JNI_FALSE;
}

jlong WindowsHost_idleMillis(JNIEnv*, jclass) { return static_cast<jlong>(dev::IdleMillis()); }
jlong WindowsHost_jobIdleMillis(JNIEnv*, jclass) { return static_cast<jlong>(dev::JobIdleMillis()); }
jint WindowsHost_sessionDisplayState(JNIEnv*, jclass) { return dev::SessionDisplayState(); }

jint WindowsHost_networkState(JNIEnv*, jclass) { return dev::NetworkState(); }

// {touch contacts, audio render endpoints, wired Ethernet interfaces} (devsvc_hardware.cc).
jintArray WindowsHost_hardwareSummary(JNIEnv* env, jclass) {
  jint values[3] = {dev::TouchContacts(), dev::AudioRenderEndpoints(), dev::EthernetInterfaces()};
  jintArray out = env->NewIntArray(3);
  if (out == nullptr) return nullptr;
  env->SetIntArrayRegion(out, 0, 3, values);
  return out;
}

// The OpenGL ES version the default EGL display gives (compat/bionic/egl_gles.cc).
jint WindowsHost_glEsVersion(JNIEnv*, jclass) { return gesher_egl_gles_version(); }

jstring WindowsHost_timeZoneKeyName(JNIEnv* env, jclass) {
  std::u16string name = dev::TimeZoneKeyName();
  return name.empty() ? nullptr : JStr(env, name);
}

jstring WindowsHost_computerName(JNIEnv* env, jclass) {
  std::u16string name = dev::ComputerName();
  return name.empty() ? nullptr : JStr(env, name);
}

jstring WindowsHost_ianaZone(JNIEnv* env, jclass, jstring windowsId) {
  std::u16string id = dev::IanaZone(Str(env, windowsId));
  return id.empty() ? nullptr : JStr(env, id);
}

jint WindowsHost_showToast(JNIEnv* env, jclass, jstring appId, jstring tag, jstring group,
                           jstring xml, jboolean suppressPopup, jboolean high) {
  return static_cast<jint>(dev::ShowToast(Str(env, appId), Str(env, tag), Str(env, group),
                                          Str(env, xml), suppressPopup == JNI_TRUE,
                                          high == JNI_TRUE));
}

jint WindowsHost_removeToast(JNIEnv* env, jclass, jstring appId, jstring tag, jstring group) {
  return static_cast<jint>(dev::RemoveToast(Str(env, appId), Str(env, tag), Str(env, group)));
}

jint WindowsHost_clearToasts(JNIEnv* env, jclass, jstring appId) {
  return static_cast<jint>(dev::ClearToasts(Str(env, appId)));
}

jint WindowsHost_removeToastIfLaunch(JNIEnv* env, jclass, jstring appId, jstring tag,
                                     jstring group, jstring launch) {
  return static_cast<jint>(dev::RemoveToastIfLaunch(Str(env, appId), Str(env, tag),
                                                   Str(env, group), Str(env, launch)));
}

jint WindowsHost_registerAppId(JNIEnv* env, jclass, jstring appId, jstring displayName,
                               jstring icon) {
  return static_cast<jint>(
      dev::RegisterAppId(Str(env, appId), Str(env, displayName), Str(env, icon)));
}

jint WindowsHost_unregisterAppId(JNIEnv* env, jclass, jstring appId) {
  return static_cast<jint>(dev::UnregisterAppId(Str(env, appId)));
}

jint WindowsHost_registerActivator(JNIEnv*, jclass, jboolean singleUse) {
  return static_cast<jint>(dev::RegisterActivator(singleUse == JNI_TRUE));
}

void WindowsHost_revokeActivator(JNIEnv*, jclass) { dev::RevokeActivator(); }

jstring WindowsHost_fullPath(JNIEnv* env, jclass, jstring path) {
  return JStr(env, dev::FullPath(Str(env, path)));
}

jboolean WindowsHost_openUrl(JNIEnv* env, jclass, jstring url) {
  return dev::OpenUrl(Str(env, url)) ? JNI_TRUE : JNI_FALSE;
}

jstring WindowsHost_homeRegion(JNIEnv* env, jclass) {
  char16_t region[3] = {};
  if (!::dev::HomeRegion(region, nullptr)) return nullptr;
  return JStr(env, std::u16string(region, 2));
}

jboolean WindowsHost_hasUrlHandler(JNIEnv* env, jclass, jstring scheme) {
  static_assert(sizeof(wchar_t) == sizeof(char16_t), "UTF-16 wchar_t");
  std::u16string s = Str(env, scheme);
  if (env->ExceptionCheck() || s.empty()) return JNI_FALSE;
  long hr = 0;
  ::dev::UrlHandler handler =
      ::dev::QueryUrlHandler(reinterpret_cast<const wchar_t*>(s.c_str()), &hr);
  return handler == ::dev::UrlHandler::kRegistered ? JNI_TRUE : JNI_FALSE;
}

jstring WindowsHost_pickFolder(JNIEnv* env, jclass, jstring title) {
  std::u16string t = title != nullptr ? Str(env, title) : std::u16string();
  std::u16string path = dev::PickFolder(t);
  return path.empty() ? nullptr : JStr(env, path);
}

jstring WindowsHost_pickFile(JNIEnv* env, jclass, jstring title) {
  std::u16string t = title != nullptr ? Str(env, title) : std::u16string();
  std::u16string path = dev::PickFile(t);
  return path.empty() ? nullptr : JStr(env, path);
}

struct DocumentActivity {
  JNIEnv* env;
  jobject active;
  jmethodID get;
};

bool DocumentIsActive(void* context) {
  auto* activity = static_cast<DocumentActivity*>(context);
  if (activity->env->ExceptionCheck()) return false;
  bool result = activity->env->CallBooleanMethod(activity->active, activity->get) == JNI_TRUE;
  return !activity->env->ExceptionCheck() && result;
}

jboolean WindowsHost_confirmDial(JNIEnv* env, jclass, jstring package_name, jstring number,
                                jint owner_pid, jobject active) {
  if (!active) return JNI_FALSE;
  jclass cls = env->GetObjectClass(active);
  if (!cls) return JNI_FALSE;
  jmethodID get = env->GetMethodID(cls, "getAsBoolean", "()Z");
  env->DeleteLocalRef(cls);
  if (!get) return JNI_FALSE;
  std::u16string pkg = Str(env, package_name);
  std::u16string phone = Str(env, number);
  if (env->ExceptionCheck()) return JNI_FALSE;
  DocumentActivity lifetime{env, active, get};
  return ::dev::ConfirmDial(reinterpret_cast<const wchar_t*>(pkg.c_str()),
      reinterpret_cast<const wchar_t*>(phone.c_str()), static_cast<unsigned long>(owner_pid),
      DocumentIsActive, &lifetime) ? JNI_TRUE : JNI_FALSE;
}

jobjectArray WindowsHost_pickDocuments(JNIEnv* env, jclass, jint mode, jstring title,
    jstring name, jstring initial, jstring filter, jstring extension, jboolean multiple,
    jboolean local_only, jint owner_pid, jobject active) {
  if (!active) { ThrowNullPointerException(env, "Document picker lifetime is required"); return nullptr; }
  jclass cls = env->GetObjectClass(active);
  if (!cls) return nullptr;
  jmethodID get = env->GetMethodID(cls, "getAsBoolean", "()Z");
  env->DeleteLocalRef(cls);
  if (!get) return nullptr;
  DocumentActivity activity{env, active, get};
  auto text = Str(env, title);
  if (env->ExceptionCheck()) return nullptr;
  auto suggested = Str(env, name);
  if (env->ExceptionCheck()) return nullptr;
  auto directory = Str(env, initial);
  if (env->ExceptionCheck()) return nullptr;
  auto pattern = Str(env, filter);
  if (env->ExceptionCheck()) return nullptr;
  auto suffix = Str(env, extension);
  if (env->ExceptionCheck()) return nullptr;
  auto selection = dev::PickDocuments(mode, text, suggested, directory, pattern, suffix,
      multiple == JNI_TRUE, local_only == JNI_TRUE, owner_pid, DocumentIsActive, &activity);
  if (env->ExceptionCheck()) return nullptr;
  if (selection.error) {
    char message[96];
    std::snprintf(message, sizeof(message), "Windows document dialog failed (HRESULT 0x%08lx)",
        static_cast<unsigned long>(selection.error));
    ThrowIoException(env, message); return nullptr;
  }
  if (selection.paths.empty()) return nullptr;
  if (selection.paths.size() > static_cast<size_t>(std::numeric_limits<jsize>::max())) {
    ThrowIoException(env, "Document selection cannot be represented by a Java array");
    return nullptr;
  }
  cls = env->FindClass("java/lang/String");
  if (!cls) return nullptr;
  jobjectArray result = env->NewObjectArray(static_cast<jsize>(selection.paths.size()), cls, nullptr);
  env->DeleteLocalRef(cls);
  if (!result) return nullptr;
  for (size_t i = 0; i < selection.paths.size(); ++i) {
    jstring path = JStr(env, selection.paths[i]);
    if (!path) return nullptr;
    env->SetObjectArrayElement(result, static_cast<jsize>(i), path);
    env->DeleteLocalRef(path);
    if (env->ExceptionCheck()) return nullptr;
  }
  return result;
}

jboolean WindowsHost_isLocalDocument(JNIEnv* env, jclass, jstring path) {
  if (!path) { ThrowNullPointerException(env, "Document path is required"); return JNI_FALSE; }
  auto value = Str(env, path);
  if (env->ExceptionCheck()) return JNI_FALSE;
  return dev::IsLocalDocument(value) ? JNI_TRUE : JNI_FALSE;
}

jfloatArray WindowsHost_frameCameraImage(JNIEnv* env, jclass, jstring title, jstring path,
    jint frame_width, jint frame_height, jint owner_pid, jobject active) {
  if (!path || !active) {
    ThrowNullPointerException(env, "Camera framing path and lifetime are required");
    return nullptr;
  }
  jclass cls = env->GetObjectClass(active);
  if (!cls) return nullptr;
  jmethodID get = env->GetMethodID(cls, "getAsBoolean", "()Z");
  env->DeleteLocalRef(cls);
  if (!get) return nullptr;
  DocumentActivity activity{env, active, get};
  auto text = title ? Str(env, title) : std::u16string();
  if (env->ExceptionCheck()) return nullptr;
  auto file = Str(env, path);
  if (env->ExceptionCheck()) return nullptr;
  auto result = dev::FrameCameraImage(text, file, static_cast<int>(frame_width),
      static_cast<int>(frame_height), static_cast<uint32_t>(owner_pid),
      DocumentIsActive, &activity);
  if (env->ExceptionCheck()) return nullptr;
  if (!result.available) return nullptr;
  if (!result.confirmed) return env->NewFloatArray(0);
  jfloatArray out = env->NewFloatArray(3);
  if (!out) return nullptr;
  jfloat values[3] = {result.scale, result.offset_x, result.offset_y};
  env->SetFloatArrayRegion(out, 0, 3, values);
  return out;
}

// Defined JNIEXPORT ... JNICALL (clipboard_bridge.cc, notifications.cc): System V
// under GESHER already, so they are declared JNICALL here too and registered as they
// are (GESHER_JNI_SYSV). Declared without JNICALL, GESHER_JNI's thunk called them
// with the Microsoft ABI and they read their arguments from the wrong registers:
// nativeCancelNotificationBridge took the JNIEnv* for its tag string, and the system
// server crashed in GetStringChars on any app's NotificationManager.cancel.
extern "C" {
jbyteArray JNICALL Java_com_gesher_server_WindowsHost_nativeClipboardImage(JNIEnv* env, jclass);
jboolean JNICALL Java_com_gesher_server_WindowsHost_nativeHasClipboardImage(JNIEnv*, jclass);
jint JNICALL Java_com_gesher_server_WindowsHost_nativeSetClipboardRichSequence(JNIEnv*, jclass,
    jstring, jstring, jbyteArray);
jboolean JNICALL Java_com_gesher_server_WindowsHost_nativeSetClipboardRich(JNIEnv* env, jclass,
                                                                           jstring, jstring,
                                                                           jbyteArray);
jboolean JNICALL Java_com_gesher_server_WindowsHost_nativeAndroidHeadsUpEnabled(JNIEnv*, jclass);
jint JNICALL Java_com_gesher_server_WindowsHost_nativeShowAndroidHeadsUp(
    JNIEnv*, jclass, jstring, jstring, jstring, jstring, jstring, jstring, jstring, jstring,
    jobjectArray, jobjectArray, jboolean, jboolean);
void JNICALL Java_com_gesher_server_WindowsHost_nativeDismissAndroidHeadsUp(
    JNIEnv*, jclass, jstring, jstring, jstring);
void JNICALL Java_com_gesher_server_WindowsHost_nativeClearAndroidHeadsUps(
    JNIEnv*, jclass, jstring);
jint JNICALL Java_com_gesher_server_WindowsHost_nativeShowNotificationBridge(
    JNIEnv* env, jclass, jstring, jstring, jstring, jstring, jstring, jstring, jint);
jint JNICALL Java_com_gesher_server_WindowsHost_nativeCancelNotificationBridge(
    JNIEnv* env, jclass, jstring, jstring, jstring, jint);
}

#define DEVSVC_STRING "Ljava/lang/String;"

const JNINativeMethod gWindowsHostMethods[] = {
    {"nativeStartEvents", "()J", GESHER_JNI(WindowsHost_startEvents)},
    {"nativeWaitEvents", "(I)I", GESHER_JNI(WindowsHost_waitEvents)},
    {"nativeNextActivation", "()[" DEVSVC_STRING, GESHER_JNI(WindowsHost_nextActivation)},
    {"nativeClipboardText", "()" DEVSVC_STRING, GESHER_JNI(WindowsHost_clipboardText)},
    {"nativeClipboardHtml", "()" DEVSVC_STRING, GESHER_JNI(WindowsHost_clipboardHtml)},
    {"nativeClipboardImage", "()[B",
     GESHER_JNI_SYSV(Java_com_gesher_server_WindowsHost_nativeClipboardImage)},
    {"nativeHasClipboardImage", "()Z",
     GESHER_JNI_SYSV(Java_com_gesher_server_WindowsHost_nativeHasClipboardImage)},
    {"nativeSetClipboard", "(" DEVSVC_STRING DEVSVC_STRING ")Z",
     GESHER_JNI(WindowsHost_setClipboard)},
    {"nativeSetClipboardRich", "(" DEVSVC_STRING DEVSVC_STRING "[B)Z",
     GESHER_JNI_SYSV(Java_com_gesher_server_WindowsHost_nativeSetClipboardRich)},
    {"nativeSetClipboardSequence", "(" DEVSVC_STRING DEVSVC_STRING ")I",
     GESHER_JNI(WindowsHost_setClipboardSequence)},
    {"nativeSetClipboardRichSequence", "(" DEVSVC_STRING DEVSVC_STRING "[B)I",
     GESHER_JNI_SYSV(Java_com_gesher_server_WindowsHost_nativeSetClipboardRichSequence)},
    {"nativeClearClipboardSequence", "()I", GESHER_JNI(WindowsHost_clearClipboardSequence)},
    {"nativeRetainClipboardPublisher", "()Z", GESHER_JNI(WindowsHost_retainClipboardPublisher)},
    {"nativeReleaseClipboardPublisher", "()V", GESHER_JNI(WindowsHost_releaseClipboardPublisher)},
    {"nativeClipboardSequence", "()I", GESHER_JNI(WindowsHost_clipboardSequence)},
    {"nativeForegroundProcess", "()[J", GESHER_JNI(WindowsHost_foregroundProcess)},
    {"nativeSessionLockState", "()I", GESHER_JNI(WindowsHost_sessionLockState)},
    {"nativeLockWorkstation", "()Z", GESHER_JNI(WindowsHost_lockWorkstation)},
    {"nativeDeviceAdminAvailable", "()Z", GESHER_JNI(WindowsHost_deviceAdminAvailable)},
    {"nativeAlarmWait", "(JZI)I", GESHER_JNI(WindowsHost_alarmWait)},
    {"nativeAlarmKick", "()V", GESHER_JNI(WindowsHost_alarmKick)},
    {"nativeAppsUseLightTheme", "()I", GESHER_JNI(WindowsHost_appsUseLightTheme)},
    {"nativePowerStatus", "()[I", GESHER_JNI(WindowsHost_powerStatus)},
    {"nativeKeepAwake", "(" DEVSVC_STRING "ZZ)Z", GESHER_JNI(WindowsHost_keepAwake)},
    {"nativeIdleMillis", "()J", GESHER_JNI(WindowsHost_idleMillis)},
    {"nativeJobIdleMillis", "()J", GESHER_JNI(WindowsHost_jobIdleMillis)},
    {"nativeSessionDisplayState", "()I", GESHER_JNI(WindowsHost_sessionDisplayState)},
    {"nativeNetworkState", "()I", GESHER_JNI(WindowsHost_networkState)},
    {"nativeHardwareSummary", "()[I", GESHER_JNI(WindowsHost_hardwareSummary)},
    {"nativeGlEsVersion", "()I", GESHER_JNI(WindowsHost_glEsVersion)},
    {"nativeTimeZoneKeyName", "()" DEVSVC_STRING, GESHER_JNI(WindowsHost_timeZoneKeyName)},
    {"nativeComputerName", "()" DEVSVC_STRING, GESHER_JNI(WindowsHost_computerName)},
    {"nativeShowToast", "(" DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING "ZZ)I",
     GESHER_JNI(WindowsHost_showToast)},
    {"nativeRemoveToast", "(" DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING ")I",
     GESHER_JNI(WindowsHost_removeToast)},
    {"nativeRemoveToastIfLaunch", "(" DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING ")I",
     GESHER_JNI(WindowsHost_removeToastIfLaunch)},
    {"nativeClearToasts", "(" DEVSVC_STRING ")I", GESHER_JNI(WindowsHost_clearToasts)},
    {"nativeAndroidHeadsUpEnabled", "()Z",
     GESHER_JNI_SYSV(Java_com_gesher_server_WindowsHost_nativeAndroidHeadsUpEnabled)},
    {"nativeShowAndroidHeadsUp",
     "(" DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING
         DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING
         "[" DEVSVC_STRING "[" DEVSVC_STRING "ZZ)I",
     GESHER_JNI_SYSV(Java_com_gesher_server_WindowsHost_nativeShowAndroidHeadsUp)},
    {"nativeDismissAndroidHeadsUp", "(" DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING ")V",
     GESHER_JNI_SYSV(Java_com_gesher_server_WindowsHost_nativeDismissAndroidHeadsUp)},
    {"nativeClearAndroidHeadsUps", "(" DEVSVC_STRING ")V",
     GESHER_JNI_SYSV(Java_com_gesher_server_WindowsHost_nativeClearAndroidHeadsUps)},
    {"nativeShowNotificationBridge",
     "(" DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING "I)I",
     GESHER_JNI_SYSV(Java_com_gesher_server_WindowsHost_nativeShowNotificationBridge)},
    {"nativeCancelNotificationBridge", "(" DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING "I)I",
     GESHER_JNI_SYSV(Java_com_gesher_server_WindowsHost_nativeCancelNotificationBridge)},
    {"nativeRegisterAppId", "(" DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING ")I",
     GESHER_JNI(WindowsHost_registerAppId)},
    {"nativeUnregisterAppId", "(" DEVSVC_STRING ")I", GESHER_JNI(WindowsHost_unregisterAppId)},
    {"nativeFullPath", "(" DEVSVC_STRING ")" DEVSVC_STRING, GESHER_JNI(WindowsHost_fullPath)},
    {"nativeOpenUrl", "(" DEVSVC_STRING ")Z", GESHER_JNI(WindowsHost_openUrl)},
    {"nativeHomeRegion", "()" DEVSVC_STRING, GESHER_JNI(WindowsHost_homeRegion)},
    {"nativeHasUrlHandler", "(" DEVSVC_STRING ")Z", GESHER_JNI(WindowsHost_hasUrlHandler)},
    {"nativeConfirmDial", "(" DEVSVC_STRING DEVSVC_STRING
        "ILjava/util/function/BooleanSupplier;)Z", GESHER_JNI(WindowsHost_confirmDial)},
    {"nativePickFolder", "(" DEVSVC_STRING ")" DEVSVC_STRING, GESHER_JNI(WindowsHost_pickFolder)},
    {"nativePickFile", "(" DEVSVC_STRING ")" DEVSVC_STRING, GESHER_JNI(WindowsHost_pickFile)},
    {"nativePickDocuments", "(I" DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING DEVSVC_STRING
        DEVSVC_STRING "ZZILjava/util/function/BooleanSupplier;)[Ljava/lang/String;", GESHER_JNI(WindowsHost_pickDocuments)},
    {"nativeIsLocalDocument", "(" DEVSVC_STRING ")Z", GESHER_JNI(WindowsHost_isLocalDocument)},
    {"nativeFrameCameraImage", "(" DEVSVC_STRING DEVSVC_STRING
        "IIILjava/util/function/BooleanSupplier;)[F", GESHER_JNI(WindowsHost_frameCameraImage)},
    {"nativeIanaZone", "(" DEVSVC_STRING ")" DEVSVC_STRING, GESHER_JNI(WindowsHost_ianaZone)},
    {"nativeRegisterActivator", "(Z)I", GESHER_JNI(WindowsHost_registerActivator)},
    {"nativeRevokeActivator", "()V", GESHER_JNI(WindowsHost_revokeActivator)},
};

const JNINativeMethod gRevocableFileDescriptorMethods[] = {
    {"nativeCreate", "()J", GESHER_JNI(RevocableFileDescriptors_create)},
    {"nativeAttach", "(JLjava/io/FileDescriptor;)V", GESHER_JNI(RevocableFileDescriptors_attach)},
    {"nativeRevoke", "(J)V", GESHER_JNI(RevocableFileDescriptors_revoke)},
    {"nativeRelease", "(J)V", GESHER_JNI(RevocableFileDescriptors_release)},
};

}  // namespace

int register_gesher_WindowsHost(JNIEnv* env) {
  // Freeze the actual launch role before untrusted application code can run.
  (void)gesher::devsvc::DeviceAdminServer();
  if (RegisterGesherNatives(env, "com/gesher/server/RevocableFileDescriptors", gRevocableFileDescriptorMethods,
                            NELEM(gRevocableFileDescriptorMethods)) < 0) return -1;
  RegisterGesherNatives(env, "sun/nio/ch/FileDispatcherImpl", gFileDispatcherMethods,
                        NELEM(gFileDispatcherMethods));
  return RegisterGesherNatives(env, "com/gesher/server/WindowsHost", gWindowsHostMethods,
                               NELEM(gWindowsHostMethods));
}

}  // namespace android
