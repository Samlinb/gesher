// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// com.gesher.server.WindowsNfc (gesher-app.jar): NFC reader mode over the PC's
// contactless PC/SC reader (docs/decisions/0099-nfc-reader-mode-over-pcsc.md).
// Registered by devices_jni.cc's register_gesher_devices.
// - The system server counts the readers that count as NFC (android.hardware.nfc),
//   through the desktop-user host when it runs as the private service identity.
// - An app process opens a reader-mode session: DirectSession over winscard in
//   the unprotected runtime (the desktop user's own process); in an
//   AppContainer, the session the broker authenticated (brokered_nfc.h), so
//   the process never calls PC/SC itself.
// Nothing about a card's contents is logged: only status codes.

#include <jni.h>
#include <log/log.h>
#include <nativehelper/JNIHelp.h>

#include <gesher/binder_endpoint.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core_jni_helpers.h"
#include "gesher_jni.h"
#include "nfc/brokered_nfc.h"
#include "nfc/nfc_session.h"

namespace android {

namespace {

namespace nfc = gesher::devices::nfc;

std::string Utf8(JNIEnv* env, jstring text) {
  if (text == nullptr) return std::string();
  const char* chars = env->GetStringUTFChars(text, nullptr);
  if (chars == nullptr) return std::string();
  std::string result(chars);
  env->ReleaseStringUTFChars(text, chars);
  return result;
}

void SetInt(JNIEnv* env, jintArray out, jint value) {
  if (out != nullptr && env->GetArrayLength(out) > 0) env->SetIntArrayRegion(out, 0, 1, &value);
}

jbyteArray Bytes(JNIEnv* env, const std::vector<uint8_t>& bytes) {
  jbyteArray array = env->NewByteArray(static_cast<jsize>(bytes.size()));
  if (array != nullptr && !bytes.empty()) {
    env->SetByteArrayRegion(array, 0, static_cast<jsize>(bytes.size()),
                            reinterpret_cast<const jbyte*>(bytes.data()));
  }
  return array;
}

nfc::Session* AsSession(jlong handle) { return reinterpret_cast<nfc::Session*>(handle); }

// When the desktop host refused or ended a session because this app's window
// was not Windows' foreground: which window was, as this process sees it. Only
// its process id, its root owner's process id and its class name (no title,
// nothing a user typed): enough to tell the shell, WebView2, a Smart Card
// vendor's monitor or another app apart. Logged when the answer changes, or
// once a minute while it stays the same.
void LogForeground(int32_t rc) {
  if (rc != nfc::kRefusedNotForeground) return;
  const HWND window = GetForegroundWindow();
  DWORD pid = 0, root_pid = 0;
  wchar_t name[64] = {};
  if (window != nullptr) {
    GetWindowThreadProcessId(window, &pid);
    if (GetClassNameW(window, name, 64) <= 0) name[0] = L'\0';
    const HWND root = GetAncestor(window, GA_ROOTOWNER);
    if (root != nullptr) GetWindowThreadProcessId(root, &root_pid);
  }
  char cls[192] = {};
  if (name[0] != L'\0' &&
      WideCharToMultiByte(CP_UTF8, 0, name, -1, cls, sizeof(cls), nullptr, nullptr) <= 0) {
    cls[0] = '\0';
  }
  static std::mutex mutex;
  static DWORD last_pid = static_cast<DWORD>(-1), last_root = static_cast<DWORD>(-1);
  static std::string last_class;
  static ULONGLONG last_ms = 0;
  {
    std::lock_guard<std::mutex> lock(mutex);
    const ULONGLONG now = GetTickCount64();
    if (pid == last_pid && root_pid == last_root && last_class == cls && now - last_ms < 60000) return;
    last_pid = pid;
    last_root = root_pid;
    last_class = cls;
    last_ms = now;
  }
  if (window == nullptr) {
    ALOGI("nfc: no window is Windows' foreground (this process is %lu)",
          static_cast<unsigned long>(GetCurrentProcessId()));
    return;
  }
  ALOGI("nfc: Windows' foreground window is process %lu's (class \"%s\", root owner's process %lu), "
        "this process is %lu",
        static_cast<unsigned long>(pid), cls, static_cast<unsigned long>(root_pid),
        static_cast<unsigned long>(GetCurrentProcessId()));
}

// How many readers count as the PC's NFC readers now (those the user marked),
// or -1 when that cannot be known. Never connects to a card.
// - A process whose sessions go through the broker (a developer device's
//   guest, an installed private application) never calls PC/SC: -1.
// - With no reader marked as NFC (the default), none counts: 0, asking neither
//   PC/SC nor the host. The private system server reads the same desktop
//   resources snapshot the host is started with; when it could not read the
//   file (`markings` null), the count is asked as below.
// - The private system server, whose Windows identity may not use the Smart
//   Card service, asks the desktop-user host through binderd; only the count
//   crosses, and the host applies the markings the authority gave it.
// - The desktop user's own processes (the unprotected runtime) ask winscard.
jint WindowsNfc_readerCount(JNIEnv* env, jclass, jstring markings) {
  if (gesher::binder_endpoint::UsesBrokeredNfcSessions()) return -1;
  const std::string text = Utf8(env, markings);
  if (markings == nullptr) {
    ALOGI("nfc: the nfc-readers file could not be read; asking for the reader count");
  } else if (nfc::MarksNoNfcReader(text)) {
    ALOGI("nfc: no reader is marked as NFC");
    return 0;
  }
  uint32_t count = 0;
  int32_t rc = nfc::kScardSuccess;
  if (gesher::binder_endpoint::UsesBrokeredNfcReaders()) {
    // Right after the runtime is installed or started the desktop-user host may
    // not be up yet (the query's connection breaks), and the answer is kept for
    // the life of the system server: only that is asked again, for a few seconds
    // at most, since PackageManagerService waits for it at every start. The
    // host's answer, "no reader" included, is final.
    rc = nfc::CountBrokeredReaders(gesher::binder_endpoint::OpenNfcReaderQuery,
                                   nfc::kReaderCountBudgetMs, &count);
    if (rc != nfc::kScardSuccess) {
      ALOGI("nfc: the desktop host did not count NFC readers: 0x%08X", static_cast<unsigned>(rc));
      return -1;
    }
    ALOGI("nfc: the desktop host counts %u NFC reader(s)", count);
    return static_cast<jint>(count);
  }
  std::vector<std::string> readers;
  rc = nfc::ContactlessReaders(nfc::WinScardBackend(),
                               nfc::ParseReaderMarkings(text), &readers);
  if (rc != nfc::kScardSuccess) {
    ALOGI("nfc: listing PC/SC readers failed: 0x%08X", static_cast<unsigned>(rc));
    return -1;
  }
  ALOGI("nfc: %u PC/SC reader(s) count as NFC", static_cast<unsigned>(readers.size()));
  return static_cast<jint>(readers.size() > nfc::kMaxReaderCount ? nfc::kMaxReaderCount
                                                                  : readers.size());
}

// A reader-mode session for `flags` (NfcAdapter.FLAG_READER_*): a handle, or 0
// with status[0] the reason (kAccessDenied: the broker's policy refused).
jlong WindowsNfc_open(JNIEnv* env, jclass, jstring markings, jint flags, jintArray status) {
  std::unique_ptr<nfc::Session> session;
  int32_t rc = nfc::kScardSuccess;
  const bool brokered = gesher::binder_endpoint::UsesBrokeredNfcSessions();
  static std::once_flag path_logged;
  std::call_once(path_logged, [brokered] {
    ALOGI("nfc: reader mode in this process goes %s", brokered
              ? "through the broker (desktop-user host)" : "to winscard directly");
  });
  if (brokered) {
    // A developer device's guest or an installed private application: the
    // broker's markings apply, not this process's.
    session = nfc::OpenBrokeredSession(gesher::binder_endpoint::OpenNfc(),
                                       static_cast<uint32_t>(flags), &rc);
  } else {
    session = std::make_unique<nfc::DirectSession>(
        nfc::WinScardBackend(), nfc::ParseReaderMarkings(Utf8(env, markings)),
        static_cast<uint32_t>(flags));
  }
  if (!session) {
    const char* reason = nfc::DescribeRefusal(rc);
    ALOGI("nfc: reader mode not started: 0x%08X%s%s%s", static_cast<unsigned>(rc),
          reason ? " (" : "", reason ? reason : "", reason ? ")" : "");
    LogForeground(rc);
  }
  SetInt(env, status, rc);
  return reinterpret_cast<jlong>(session.release());
}

// Waits up to `timeout_ms` for a tag: the status; on success found[0] is the
// serial and found[1] the card type (nfc_reader.h's CardType), bytes[0] the
// id and bytes[1] the historical bytes (null when there are none to report).
jint WindowsNfc_next(JNIEnv* env, jclass, jlong handle, jint timeout_ms, jlongArray found,
                     jobjectArray bytes) {
  nfc::Session* session = AsSession(handle);
  if (session == nullptr || found == nullptr || env->GetArrayLength(found) < 2 ||
      bytes == nullptr || env->GetArrayLength(bytes) < 2 || timeout_ms < 0) {
    return nfc::kScardInvalidParameter;
  }
  nfc::TagInfo tag;
  const int32_t rc = session->NextTag(static_cast<uint32_t>(timeout_ms), &tag);
  if (rc != nfc::kScardSuccess) {
    LogForeground(rc);
    return rc;
  }
  const jlong values[2] = {static_cast<jlong>(tag.serial), static_cast<jlong>(tag.type)};
  env->SetLongArrayRegion(found, 0, 2, values);
  jbyteArray id = Bytes(env, tag.id);
  env->SetObjectArrayElement(bytes, 0, id);
  env->DeleteLocalRef(id);
  if (tag.type == nfc::CardType::kIso14443_4) {
    jbyteArray historical = Bytes(env, tag.historical);
    env->SetObjectArrayElement(bytes, 1, historical);
    env->DeleteLocalRef(historical);
  } else {
    env->SetObjectArrayElement(bytes, 1, nullptr);
  }
  return nfc::kScardSuccess;
}

// IsoDep.transceive: the card's answer, or null with status[0] the failure.
jbyteArray WindowsNfc_transceive(JNIEnv* env, jclass, jlong handle, jlong serial,
                                 jbyteArray command, jintArray status) {
  nfc::Session* session = AsSession(handle);
  if (session == nullptr || command == nullptr) {
    SetInt(env, status, nfc::kScardInvalidParameter);
    return nullptr;
  }
  std::vector<uint8_t> apdu(static_cast<size_t>(env->GetArrayLength(command)));
  if (!apdu.empty()) {
    env->GetByteArrayRegion(command, 0, static_cast<jsize>(apdu.size()),
                            reinterpret_cast<jbyte*>(apdu.data()));
  }
  std::vector<uint8_t> response;
  const int32_t rc = session->Transceive(static_cast<uint64_t>(serial), apdu, &response);
  SetInt(env, status, rc);
  if (rc != nfc::kScardSuccess) {
    const char* reason = nfc::DescribeRefusal(rc);
    ALOGI("nfc: transceive failed: 0x%08X%s%s%s", static_cast<unsigned>(rc),
          reason ? " (" : "", reason ? reason : "", reason ? ")" : "");
    LogForeground(rc);
    return nullptr;
  }
  return Bytes(env, response);
}

jint WindowsNfc_present(JNIEnv*, jclass, jlong handle, jlong serial) {
  nfc::Session* session = AsSession(handle);
  return session == nullptr ? nfc::kScardInvalidParameter
                            : session->Present(static_cast<uint64_t>(serial));
}

void WindowsNfc_release(JNIEnv*, jclass, jlong handle, jlong serial) {
  nfc::Session* session = AsSession(handle);
  if (session != nullptr) session->Release(static_cast<uint64_t>(serial));
}

// Ends the session: the held card is released (reset when held exclusively).
void WindowsNfc_close(JNIEnv*, jclass, jlong handle) { delete AsSession(handle); }

// Whether this process's sessions go through the broker (a developer device's
// guest or an installed private application), which also means it cannot list
// the readers itself.
jboolean WindowsNfc_brokered(JNIEnv*, jclass) {
  return gesher::binder_endpoint::UsesBrokeredNfcSessions() ? JNI_TRUE : JNI_FALSE;
}

const JNINativeMethod gWindowsNfcMethods[] = {
    {"nativeReaderCount", "(Ljava/lang/String;)I", GESHER_JNI(WindowsNfc_readerCount)},
    {"nativeOpen", "(Ljava/lang/String;I[I)J", GESHER_JNI(WindowsNfc_open)},
    {"nativeNext", "(JI[J[Ljava/lang/Object;)I", GESHER_JNI(WindowsNfc_next)},
    {"nativeTransceive", "(JJ[B[I)[B", GESHER_JNI(WindowsNfc_transceive)},
    {"nativePresent", "(JJ)I", GESHER_JNI(WindowsNfc_present)},
    {"nativeRelease", "(JJ)V", GESHER_JNI(WindowsNfc_release)},
    {"nativeClose", "(J)V", GESHER_JNI(WindowsNfc_close)},
    {"nativeBrokered", "()Z", GESHER_JNI(WindowsNfc_brokered)},
};

}  // namespace

int register_gesher_nfc(JNIEnv* env) {
  return RegisterGesherNatives(env, "com/gesher/server/WindowsNfc", gWindowsNfcMethods,
                               NELEM(gWindowsNfcMethods));
}

}  // namespace android
