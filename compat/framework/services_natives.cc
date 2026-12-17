// Gesher: natives the framework's own app-process path needs (an app attached
// to a system server: ActivityThread.attach, bindApplication, LoadedApk's
// class loader), registered by android_runtime.cc. Services track,
// docs/services.md.
//
// - com.android.internal.os.ApplicationSharedMemory: frameworks/base's own
//   core/jni source, included here so that its static functions can be
//   registered through GESHER_JNI (System V thunks) without another JNI table
//   patch. The region is libcutils' host ashmem (a temporary file), which
//   travels to the app process as a file descriptor over binder (binderd
//   duplicates its handle), as ActivityManagerService sends it in
//   bindApplication.
// - com.android.internal.os.ClassLoaderFactory.createClassloaderNamespace:
//   libnativeloader's linker namespaces do not exist on Windows (gesher-base's
//   dlopen loads a library by path); every class loader gets the success
//   answer, null, so LoadedApk's own class loader path runs.
// - android.app.ActivityThread's two natives (android_app_ActivityThread.cpp):
//   nPurgePendingResources (hwui's caches and SQLite's memory, none here) and
//   nInitZygoteChildHeapProfiling (heapprofd, which does not exist), no-ops.
// - com.android.internal.os.DebugStore (ActivityThread records its lifecycle
//   events there when the debug_store flag is on): the native store
//   (libdebugstore, for dumpsys) is not built; events are dropped.
// - com.gesher.server.Zygote (gesher-app.jar): the Gesher device's processes
//   (services_zygote.cc): starting them detached, their liveness, a job that
//   ends them with the system server, a named mutex and event.

#include <jni.h>
#include <log/log.h>
#include <nativehelper/JNIHelp.h>
#include <fcntl.h>
#include <io.h>
#include <unistd.h>
#include <cstdio>
#include <gesher/application_shared_memory.h>
#include <map>
#include <mutex>
#include <gesher/system_properties.h>

#include "core_jni_helpers.h"
#include "gesher_jni.h"
#include "cohost_permission_server.h"
#include "../posix/src/standalone_input.h"
#include "../posix/src/internal.h"
#include "../posix/src/ofd_internal.h"
#include "../posix/src/system_linker.h"
#include "rooted_storage_server.h"
#include "services_zygote.h"
#include "held_installation_code.h"
#include "legacy_keystore_archive.h"
#include "services_dexopt_watch.h"
#include "../usb_storage/protected_runtime_client.h"
#include <cmath>
#include <cwchar>
#include <gesher/binder_endpoint.h>

// Its layout checks use offsetof on a class with atomics, which Soong's flags
// let pass (-Wno-invalid-offsetof).
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#include "com_android_internal_os_ApplicationSharedMemory.cpp"
#pragma clang diagnostic pop

namespace {

static jint ProtectedApplicationMemoryCreate(JNIEnv* env, jclass clazz) {
    const jint fd = nativeCreate(env, clazz);
    if (fd < 0) return fd;
    if (env->ExceptionCheck()) {
        close(fd);
        return -1;
    }
    if (gesher::PublishApplicationSharedMemory(fd, sizeof(SharedMemory)) < 0) {
        const int error = errno;
        close(fd);
        jniThrowExceptionFmt(env, "java/lang/RuntimeException",
                            "Cannot publish protected ApplicationSharedMemory: %s", strerror(error));
        return -1;
    }
    return fd;
}

static jint ProtectedApplicationMemoryReadOnly(JNIEnv* env, jclass clazz, jint fd) {
    if (!gesher::UsesProtectedBinder()) return nativeDupAsReadOnly(env, clazz, fd);
    const int result = gesher::DuplicateApplicationSharedMemoryReadOnly(fd);
    if (result < 0) {
        jniThrowExceptionFmt(env, "java/lang/RuntimeException",
                            "Cannot duplicate protected ApplicationSharedMemory: %s", strerror(errno));
    }
    return result;
}

}  // namespace

namespace android {

// Registers a table; not fatal when the class lacks a method (the natives tests
// load stand-ins of some of these classes without natives): logged and skipped.
int RegisterGesherNatives(JNIEnv* env, const char* className, const JNINativeMethod* methods,
                          int count) {
    jclass clazz = env->FindClass(className);
    if (clazz == nullptr) {
        env->ExceptionClear();
        return 0;
    }
    if (env->RegisterNatives(clazz, methods, count) < 0) {
        env->ExceptionClear();
        ALOGI("libandroid_runtime: %s does not declare these natives; skipped", className);
    }
    env->DeleteLocalRef(clazz);
    return 0;
}

static const JNINativeMethod gGesherApplicationSharedMemoryMethods[] = {
    {"nativeCreate", "()I", GESHER_JNI(ProtectedApplicationMemoryCreate)},
    {"nativeMap", "(IZ)J", GESHER_JNI(nativeMap)},
    {"nativeInit", "(J)V", GESHER_JNI(nativeInit)},
    {"nativeUnmap", "(J)V", GESHER_JNI(nativeUnmap)},
    {"nativeDupAsReadOnly", "(I)I", GESHER_JNI(ProtectedApplicationMemoryReadOnly)},
    {"nativeSetLatestNetworkTimeUnixEpochMillisAtZeroElapsedRealtimeMillis", "(JJ)V",
     GESHER_JNI(nativeSetLatestNetworkTimeUnixEpochMillisAtZeroElapsedRealtimeMillis)},
    {"nativeGetLatestNetworkTimeUnixEpochMillisAtZeroElapsedRealtimeMillis", "(J)J",
     GESHER_JNI(nativeGetLatestNetworkTimeUnixEpochMillisAtZeroElapsedRealtimeMillis)},
    {"nativeGetSystemNonceBlock", "(J)J", GESHER_JNI(nativeGetSystemNonceBlock)},
    {"nativeWriteSystemFeaturesCache", "(J[I)V", GESHER_JNI(nativeWriteSystemFeaturesCache)},
    {"nativeReadSystemFeaturesCache", "(J)[I", GESHER_JNI(nativeReadSystemFeaturesCache)},
    {"nativeSetCurrentAnimatorScale", "(JF)V", GESHER_JNI(nativeSetCurrentAnimatorScale)},
    {"nativeGetCurrentAnimatorScale", "(J)F", GESHER_JNI(nativeGetCurrentAnimatorScale)},
};

int register_gesher_ApplicationSharedMemory(JNIEnv* env) {
    return RegisterGesherNatives(env, "com/android/internal/os/ApplicationSharedMemory",
                                gGesherApplicationSharedMemoryMethods,
                                NELEM(gGesherApplicationSharedMemoryMethods));
}

static jstring ClassLoaderFactory_createClassloaderNamespace(
        JNIEnv*, jclass, jobject /* classLoader */, jint /* targetSdkVersion */,
        jstring /* librarySearchPath */, jstring /* libraryPermittedPath */,
        jboolean /* isShared */, jstring /* dexPath */, jstring /* sonameList */) {
    return nullptr;
}

static const JNINativeMethod gClassLoaderFactoryMethods[] = {
    {"createClassloaderNamespace",
     "(Ljava/lang/ClassLoader;ILjava/lang/String;Ljava/lang/String;ZLjava/lang/String;"
     "Ljava/lang/String;)Ljava/lang/String;",
     GESHER_JNI(ClassLoaderFactory_createClassloaderNamespace)},
};

int register_gesher_ClassLoaderFactory(JNIEnv* env) {
    return RegisterGesherNatives(env, "com/android/internal/os/ClassLoaderFactory",
                                gClassLoaderFactoryMethods, NELEM(gClassLoaderFactoryMethods));
}

static void ActivityThread_noOp(JNIEnv*, jobject) {}

static const JNINativeMethod gActivityThreadMethods[] = {
    {"nPurgePendingResources", "()V", GESHER_JNI(ActivityThread_noOp)},
    {"nInitZygoteChildHeapProfiling", "()V", GESHER_JNI(ActivityThread_noOp)},
};

int register_gesher_ActivityThread(JNIEnv* env) {
    return RegisterGesherNatives(env, "android/app/ActivityThread", gActivityThreadMethods,
                                NELEM(gActivityThreadMethods));
}

static jlong DebugStore_beginEvent(JNIEnv*, jclass, jstring, jobject) { return 0; }
static void DebugStore_endEvent(JNIEnv*, jclass, jlong, jobject) {}
static void DebugStore_recordEvent(JNIEnv*, jclass, jstring, jobject) {}

static const JNINativeMethod gDebugStoreMethods[] = {
    {"beginEventNative", "(Ljava/lang/String;Ljava/util/List;)J",
     GESHER_JNI(DebugStore_beginEvent)},
    {"endEventNative", "(JLjava/util/List;)V", GESHER_JNI(DebugStore_endEvent)},
    {"recordEventNative", "(Ljava/lang/String;Ljava/util/List;)V",
     GESHER_JNI(DebugStore_recordEvent)},
};

int register_gesher_DebugStore(JNIEnv* env) {
    return RegisterGesherNatives(env, "com/android/internal/os/DebugStore", gDebugStoreMethods,
                                NELEM(gDebugStoreMethods));
}

// --- com.gesher.server.Zygote ---------------------------------------------------------

static std::u16string ZygoteString(JNIEnv* env, jstring s) {
    if (s == nullptr) return std::u16string();
    const jchar* chars = env->GetStringChars(s, nullptr);
    std::u16string result(reinterpret_cast<const char16_t*>(chars), env->GetStringLength(s));
    env->ReleaseStringChars(s, chars);
    return result;
}

static std::vector<std::u16string> ZygoteStrings(JNIEnv* env, jobjectArray array) {
    std::vector<std::u16string> result;
    if (array == nullptr) return result;
    for (jsize i = 0, n = env->GetArrayLength(array); i < n; i++) {
        jstring s = static_cast<jstring>(env->GetObjectArrayElement(array, i));
        result.push_back(ZygoteString(env, s));
        env->DeleteLocalRef(s);
    }
    return result;
}

static jstring ZygoteJavaString(JNIEnv* env, const std::u16string& s) {
    return env->NewString(reinterpret_cast<const jchar*>(s.data()),
                          static_cast<jsize>(s.size()));
}

static jint Zygote_spawn(JNIEnv* env, jclass, jstring commandLine, jobjectArray set,
                         jobjectArray unset, jstring logPath, jboolean breakaway) {
    return gesher::zygote::Spawn(ZygoteString(env, commandLine), ZygoteStrings(env, set),
                                 ZygoteStrings(env, unset), ZygoteString(env, logPath),
                                 breakaway == JNI_TRUE);
}

static jboolean Zygote_protectedRuntimeEnabled(JNIEnv*, jclass) {
    return gesher::usb_storage::ProtectedRuntimeEnabled() ? JNI_TRUE : JNI_FALSE;
}

static jint Zygote_startProtectedRuntime(JNIEnv* env, jclass, jstring apk) {
    return static_cast<jint>(gesher::usb_storage::StartProtectedRuntime(ZygoteString(env, apk)));
}

static jboolean Zygote_protectedSystemServer(JNIEnv*, jclass) {
    return gesher::usb_storage::ProtectedRuntimeIsSystemServer() ? JNI_TRUE : JNI_FALSE;
}

static jint Zygote_spawnProtected(JNIEnv* env, jclass, jstring packageName,
        jstring processName, jstring apkPath, jstring apkSha256, jstring signerSha256, jstring installationOwner,
        jobjectArray archives, jint uid, jint targetSdk, jlong startSequence, jobjectArray environment) {
    if (uid < 10000 || targetSdk <= 0 || startSequence <= 0) return -87;
    gesher::usb_storage::ProtectedSpawnSpec spec;
    spec.package_name = ZygoteString(env, packageName);
    spec.process_name = ZygoteString(env, processName);
    spec.apk_path = ZygoteString(env, apkPath);
    spec.apk_sha256 = ZygoteString(env, apkSha256);
    spec.signer_sha256 = ZygoteString(env, signerSha256);
    spec.installation_owner = ZygoteString(env, installationOwner);
    const auto code = ZygoteStrings(env, archives);
    if (code.empty() || code.size() % 2 || code.size() > 256) return -87;
    for (size_t i = 0; i < code.size(); i += 2) spec.archives.emplace_back(code[i], code[i + 1]);
    spec.uid = static_cast<uint32_t>(uid);
    spec.target_sdk = static_cast<uint32_t>(targetSdk);
    spec.start_sequence = static_cast<uint64_t>(startSequence);
    spec.environment = ZygoteStrings(env, environment);
    if (env->ExceptionCheck()) return -8;
    return gesher::zygote::SpawnProtected(spec);
}

static jint Zygote_spawnInAppContainer(JNIEnv* env, jclass, jstring commandLine,
                                       jobjectArray set, jobjectArray unset, jstring logPath,
                                       jstring name, jstring displayName,
                                       jobjectArray capabilities) {
    gesher::zygote::AppContainerSpec spec;
    spec.name = ZygoteString(env, name);
    spec.display_name = ZygoteString(env, displayName);
    spec.capabilities = ZygoteStrings(env, capabilities);
    return gesher::zygote::SpawnInAppContainer(ZygoteString(env, commandLine),
                                               ZygoteStrings(env, set), ZygoteStrings(env, unset),
                                               ZygoteString(env, logPath), spec);
}

static jintArray Zygote_startProtectedDevice(JNIEnv* env, jclass, jstring device,
                                             jobjectArray commands, jobjectArray logs,
                                             jobjectArray environment, jboolean scoped) {
    auto started = gesher::zygote::StartProtectedDevice(ZygoteString(env, device),
        ZygoteStrings(env, commands), ZygoteStrings(env, logs), ZygoteStrings(env, environment),
        scoped == JNI_TRUE);
    jintArray result = env->NewIntArray(static_cast<jsize>(started.size()));
    if (result != nullptr && !started.empty()) {
        std::vector<jint> pids(started.begin(), started.end());
        env->SetIntArrayRegion(result, 0, static_cast<jsize>(pids.size()), pids.data());
    }
    return result;
}

static void Zygote_finishScopedStandardStreams(JNIEnv*, jclass) {
    gesher::zygote::FinishScopedStandardStreams();
}

namespace {
std::vector<std::wstring> DesktopFileArguments(JNIEnv* env, jobjectArray args) {
    std::vector<std::wstring> values;
    for (const auto& value : ZygoteStrings(env, args)) values.emplace_back(value.begin(), value.end());
    return values;
}
void DesktopFileError(JNIEnv* env, DWORD status) {
    if (env->ExceptionCheck()) return;
    char message[128]; std::snprintf(message, sizeof(message), "Desktop file operation failed (Windows error %lu)", status);
    jniThrowException(env, status == ERROR_FILE_EXISTS || status == ERROR_ALREADY_EXISTS ?
        "java/nio/file/FileAlreadyExistsException" : "java/io/IOException", message);
}
jobjectArray DesktopFileArray(JNIEnv* env, const std::vector<std::wstring>& values) {
    jclass type = env->FindClass("java/lang/String"); if (!type) return nullptr;
    auto result = env->NewObjectArray(static_cast<jsize>(values.size()), type, nullptr); env->DeleteLocalRef(type);
    for (size_t i = 0; result && i < values.size(); ++i) {
        const auto& value = values[i]; auto text = env->NewString(reinterpret_cast<const jchar*>(value.data()), static_cast<jsize>(value.size()));
        if (!text) return nullptr;
        env->SetObjectArrayElement(result, static_cast<jsize>(i), text); env->DeleteLocalRef(text);
        if (env->ExceptionCheck()) return nullptr;
    }
    return result;
}
struct DesktopFileActivity {
    JNIEnv* env; jobject active; jmethodID get = nullptr;
    bool Init() {
        if (!active) return false;
        auto cls = env->GetObjectClass(active); if (!cls) return false;
        get = env->GetMethodID(cls, "getAsBoolean", "()Z"); env->DeleteLocalRef(cls); return get != nullptr;
    }
    bool Live() { return !env->ExceptionCheck() && env->CallBooleanMethod(active, get) == JNI_TRUE && !env->ExceptionCheck(); }
};
}
static jint DesktopFiles_refresh(JNIEnv*, jclass) {
    return static_cast<jint>(gesher::usb_storage::ProtectedRefreshDesktopResources());
}

static jobjectArray DesktopFiles_query(JNIEnv* env, jclass, jint op, jobjectArray args, jint flags) {
    if (op < 1 || (op > 6 && op != 10 && op != 11 && op != 13 && op != 14)) { DesktopFileError(env, ERROR_INVALID_PARAMETER); return nullptr; }
    auto arguments = DesktopFileArguments(env, args); if (env->ExceptionCheck()) return nullptr;
    HANDLE file = nullptr; std::vector<std::wstring> values;
    const DWORD status = gesher::binder_endpoint::DesktopFilesystem(op, arguments, flags, &file, &values);
    if (file) CloseHandle(file);
    if (status) { DesktopFileError(env, status); return nullptr; }
    return DesktopFileArray(env, values);
}
static jint DesktopFiles_open(JNIEnv* env, jclass, jstring path, jint mode) {
    const auto text = ZygoteString(env, path); if (env->ExceptionCheck()) return -1;
    HANDLE file = nullptr; std::vector<std::wstring> ignored;
    const DWORD status = gesher::binder_endpoint::DesktopFilesystem(7, {std::wstring(text.begin(), text.end())}, mode, &file, &ignored);
    if (status || !file) { DesktopFileError(env, status ? status : ERROR_INVALID_HANDLE); return -1; }
    const uint32_t access = static_cast<uint32_t>(mode) & 0x30000000;
    int flags = access == 0x10000000 ? _O_RDONLY : access == 0x20000000 ? _O_WRONLY : _O_RDWR;
    if (mode & 0x02000000) flags |= _O_APPEND;
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(file), flags | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) { CloseHandle(file); DesktopFileError(env, ERROR_TOO_MANY_OPEN_FILES); }
    return fd;
}
static jobjectArray DesktopFiles_pick(JNIEnv* env, jclass, jint mode, jstring title, jstring suggested,
    jstring initial, jstring filter, jstring extension, jboolean multiple, jboolean local, jint owner, jobject active) {
    DesktopFileActivity lifetime{env, active};
    if (!lifetime.Init() || mode < 0 || mode > 255 || owner < 0) { DesktopFileError(env, ERROR_INVALID_PARAMETER); return nullptr; }
    std::vector<std::wstring> arguments;
    for (auto value : {title, suggested, initial, filter, extension}) {
        const auto text = ZygoteString(env, value); if (env->ExceptionCheck()) return nullptr;
        arguments.emplace_back(text.begin(), text.end());
    }
    arguments.push_back(std::to_wstring(owner));
    HANDLE file = nullptr; std::vector<std::wstring> values;
    const DWORD status = gesher::binder_endpoint::DesktopFilesystem(8, arguments,
        static_cast<uint32_t>(mode) | (multiple == JNI_TRUE ? 0x100 : 0) | (local == JNI_TRUE ? 0x200 : 0),
        &file, &values, [&] { return lifetime.Live(); });
    if (file) CloseHandle(file);
    if (status && status != ERROR_CANCELLED) DesktopFileError(env, status);
    if (status || env->ExceptionCheck() || values.empty()) return nullptr;
    return DesktopFileArray(env, values);
}
static jfloatArray DesktopFiles_frame(JNIEnv* env, jclass, jstring title, jstring path, jint width, jint height,
    jint owner, jobject active) {
    DesktopFileActivity lifetime{env, active}; if (!lifetime.Init()) { DesktopFileError(env, ERROR_INVALID_PARAMETER); return nullptr; }
    const auto caption = ZygoteString(env, title), input = ZygoteString(env, path);
    if (env->ExceptionCheck()) return nullptr;
    HANDLE file = nullptr; std::vector<std::wstring> values;
    const DWORD status = gesher::binder_endpoint::DesktopFilesystem(9,
        {std::wstring(caption.begin(), caption.end()), std::wstring(input.begin(), input.end()),
         std::to_wstring(width), std::to_wstring(height), std::to_wstring(owner)}, 0, &file, &values,
        [&] { return lifetime.Live(); });
    if (file) CloseHandle(file);
    if (env->ExceptionCheck()) return nullptr;
    if (status == ERROR_CANCELLED || (!status && values.empty())) return env->NewFloatArray(0);
    if (status == ERROR_NOT_SUPPORTED) return nullptr;
    if (status || values.size() != 5 || (values[0] != L"0" && values[0] != L"1") ||
        (values[1] != L"0" && values[1] != L"1")) { DesktopFileError(env, status ? status : ERROR_INVALID_DATA); return nullptr; }
    if (values[0] == L"0") return nullptr;
    if (values[1] == L"0") return env->NewFloatArray(0);
    values.erase(values.begin(), values.begin() + 2);
    jfloat result[3]{};
    for (size_t i = 0; i < 3; ++i) {
        wchar_t* end = nullptr; result[i] = std::wcstof(values[i].c_str(), &end);
        if (values[i].empty() || !end || end == values[i].c_str() || *end || !std::isfinite(result[i])) { DesktopFileError(env, ERROR_INVALID_DATA); return nullptr; }
    }
    auto output = env->NewFloatArray(3); if (output) env->SetFloatArrayRegion(output, 0, 3, result); return output;
}
static const JNINativeMethod gDesktopFilesMethods[] = {
    {"nativeRefreshDesktopSnapshot", "()I", GESHER_JNI(DesktopFiles_refresh)},
    {"nativeQuery", "(I[Ljava/lang/String;I)[Ljava/lang/String;", GESHER_JNI(DesktopFiles_query)},
    {"nativeOpen", "(Ljava/lang/String;I)I", GESHER_JNI(DesktopFiles_open)},
    {"nativePick", "(ILjava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ZZILjava/util/function/BooleanSupplier;)[Ljava/lang/String;", GESHER_JNI(DesktopFiles_pick)},
    {"nativeFrame", "(Ljava/lang/String;Ljava/lang/String;IIILjava/util/function/BooleanSupplier;)[F", GESHER_JNI(DesktopFiles_frame)},
};

static jboolean Zygote_desktopProcessAlive(JNIEnv*, jclass, jint pid, jlong birth) {
    return pid > 0 && birth > 0 && gesher::usb_storage::ProtectedDesktopProcessAlive(pid, birth) ? JNI_TRUE : JNI_FALSE;
}

static jint Zygote_refreshDesktopResources(JNIEnv*, jclass) {
    return static_cast<jint>(gesher::usb_storage::ProtectedRefreshDesktopResources());
}

static jboolean Zygote_openControlPanel(JNIEnv*, jclass) {
    return gesher::usb_storage::ProtectedOpenControlPanel() == ERROR_SUCCESS ? JNI_TRUE : JNI_FALSE;
}

static jboolean Zygote_hasProtectedLaunchAuthority(JNIEnv*, jclass, jboolean scoped) {
    return gesher::zygote::HasProtectedLaunchAuthority(scoped == JNI_TRUE);
}

static jboolean Zygote_prepareProtectedOperator(JNIEnv*, jclass, jint pid, jlong birth) {
    return birth > 0 && gesher::zygote::PrepareProtectedOperator(pid, static_cast<uint64_t>(birth));
}

static std::array<uint8_t, 16> ZygoteInstallation(jlong high, jlong low) {
    std::array<uint8_t, 16> id{};
    for (unsigned shift = 0; shift < 64; shift += 8) {
        id[shift / 8] = static_cast<uint8_t>(static_cast<uint64_t>(high) >> shift);
        id[8 + shift / 8] = static_cast<uint8_t>(static_cast<uint64_t>(low) >> shift);
    }
    return id;
}

static jint Zygote_spawnProtectedApp(JNIEnv* env, jclass, jstring commandLine,
                                     jobjectArray set, jobjectArray unset, jstring logPath,
                                     jstring name, jstring displayName, jobjectArray capabilities,
                                     jint uid, jlong installHigh, jlong installLow, jlong startSeq,
                                     jlong pin, jboolean unisolatedApproved) {
    gesher::zygote::AppContainerSpec spec{
        ZygoteString(env, name), ZygoteString(env, displayName), ZygoteStrings(env, capabilities)};
    return gesher::zygote::SpawnProtectedApp(ZygoteString(env, commandLine),
        ZygoteStrings(env, set), ZygoteStrings(env, unset), ZygoteString(env, logPath),
        spec, static_cast<uint32_t>(uid), ZygoteInstallation(installHigh, installLow),
        startSeq > 0 ? static_cast<uint64_t>(startSeq) : 0, static_cast<uint64_t>(pin),
        unisolatedApproved == JNI_TRUE);
}

static std::u16string ZygoteOwner(jlong high, jlong low) {
    char text[37];
    const auto first = static_cast<uint64_t>(high), last = static_cast<uint64_t>(low);
    std::snprintf(text, sizeof(text), "%08lx-%04lx-%04lx-%04lx-%012llx",
        static_cast<unsigned long>(first >> 32), static_cast<unsigned long>((first >> 16) & 0xffff),
        static_cast<unsigned long>(first & 0xffff), static_cast<unsigned long>(last >> 48),
        static_cast<unsigned long long>(last & 0xffffffffffffULL));
    return std::u16string(text, text + 36);
}
static jint Zygote_prepareProtectedIsolation(JNIEnv* env, jclass, jstring package, jlong high, jlong low, jboolean desktop) {
    return static_cast<jint>(gesher::usb_storage::ProtectedPrepareIsolation(ZygoteString(env, package), ZygoteOwner(high, low), desktop == JNI_TRUE));
}
static jint Zygote_commitProtectedIsolation(JNIEnv* env, jclass, jstring package, jlong high, jlong low, jboolean desktop) {
    return static_cast<jint>(gesher::usb_storage::ProtectedCommitIsolation(ZygoteString(env, package), ZygoteOwner(high, low), desktop == JNI_TRUE));
}
static jboolean Zygote_heldInstallationCode(JNIEnv* env, jclass, jstring source, jstring destination) {
    if (!gesher::usb_storage::ProtectedRuntimeIsSystemServer()) return JNI_FALSE;
    const auto code = ZygoteString(env, source), trash = ZygoteString(env, destination);
    if (code.empty() || trash.empty() || env->ExceptionCheck()) return JNI_FALSE;
    const auto probe = gesher::zygote::HeldInstallationCode(std::wstring(code.begin(), code.end()),
                                                           std::wstring(trash.begin(), trash.end()));
    std::fprintf(stderr, "gesher-zygote: uninstall code probe %s (Windows error %lu)\n",
                 probe.reason, probe.error);
    return probe.held ? JNI_TRUE : JNI_FALSE;
}
static jboolean Zygote_retireProtectedInstallation(JNIEnv* env, jclass, jstring package, jlong high, jlong low) {
    return gesher::usb_storage::ProtectedRuntimeIsSystemServer() &&
        gesher::usb_storage::ProtectedRetireInstallation(ZygoteString(env, package), ZygoteOwner(high, low)) == ERROR_SUCCESS;
}
static jboolean Zygote_changeProtectedInstallation(JNIEnv* env, jclass, jstring package,
                                                     jlong high, jlong low, jboolean revoke) {
    if (gesher::usb_storage::ProtectedRuntimeEnabled()) {
        const DWORD status = gesher::usb_storage::ProtectedChangeInstallation(ZygoteString(env, package),
            ZygoteOwner(high, low), revoke == JNI_TRUE);
        if (status != ERROR_SUCCESS) std::fprintf(stderr, "gesher-zygote: private installation %s failed (Windows error %lu)\n",
            revoke == JNI_TRUE ? "revoke" : "restore", static_cast<unsigned long>(status));
        return status == ERROR_SUCCESS;
    }
    return gesher::zygote::ChangeProtectedInstallation(ZygoteInstallation(high, low), revoke == JNI_TRUE);
}

static jboolean Zygote_stopProtectedInstallation(JNIEnv* env, jclass, jstring package,
                                                   jlong high, jlong low, jlong stopThrough) {
    if (stopThrough < 0) return JNI_FALSE;
    if (gesher::usb_storage::ProtectedRuntimeEnabled()) {
        return gesher::usb_storage::ProtectedStopInstallation(ZygoteString(env, package),
            ZygoteOwner(high, low), static_cast<uint64_t>(stopThrough)) == ERROR_SUCCESS;
    }
    return gesher::zygote::StopProtectedInstallation(ZygoteInstallation(high, low), static_cast<uint64_t>(stopThrough));
}

static jint Zygote_ensureAppContainer(JNIEnv* env, jclass, jstring name, jstring displayName) {
    return static_cast<jint>(gesher::zygote::EnsureAppContainer(ZygoteString(env, name),
                                                                ZygoteString(env, displayName)));
}

static jint Zygote_grantToAppContainer(JNIEnv* env, jclass, jstring path, jstring name,
                                       jint access, jboolean inherit) {
    return static_cast<jint>(gesher::zygote::GrantToAppContainer(
        ZygoteString(env, path), ZygoteString(env, name), static_cast<uint32_t>(access),
        inherit == JNI_TRUE));
}

static jint Zygote_revokeFromAppContainer(JNIEnv* env, jclass, jstring path, jstring name) {
    return static_cast<jint>(gesher::zygote::RevokeFromAppContainer(
        ZygoteString(env, path), ZygoteString(env, name)));
}

static jint Zygote_setAppContainerStorageAccess(JNIEnv* env, jclass, jstring path, jstring name,
                                                jint access, jboolean inherit) {
    return static_cast<jint>(gesher::zygote::SetAppContainerStorageAccess(
        ZygoteString(env, path), ZygoteString(env, name), static_cast<uint32_t>(access),
        inherit == JNI_TRUE));
}

static jint Zygote_protectPrivateStorage(JNIEnv* env, jclass, jstring path) {
    return static_cast<jint>(gesher::zygote::ProtectPrivateStorage(ZygoteString(env, path)));
}

static jint Zygote_grantToCapability(JNIEnv* env, jclass, jstring path, jstring capability,
                                     jint access, jboolean inherit) {
    return static_cast<jint>(gesher::zygote::GrantToCapability(
        ZygoteString(env, path), ZygoteString(env, capability), static_cast<uint32_t>(access),
        inherit == JNI_TRUE));
}

static jint Zygote_prepareSystemLinker(JNIEnv*, jclass) {
    const auto& path = gesher::system_linker::Publish();
    if (path.empty()) return ERROR_FILE_NOT_FOUND;
    return static_cast<jint>(gesher::zygote::GrantToCapability(
        std::u16string(path.begin(), path.end()), u"gesherRuntimeFiles", FILE_GENERIC_READ, false));
}

static jint Zygote_grantPropertyAreaRead(JNIEnv* env, jclass, jstring name) {
    // Package launches can overlap. Grant performs a DACL read/modify/write on
    // this shared file, so serializing the grants preserves every package ACE.
    static std::mutex grants;
    std::lock_guard lock(grants);
    std::wstring path = gesher::properties::ReadOnlyAreaPath();
    if (path.empty()) return 2;  // ERROR_FILE_NOT_FOUND
    constexpr uint32_t kRead = 0x00120089;  // FILE_GENERIC_READ
    return static_cast<jint>(gesher::zygote::GrantToAppContainer(
        std::u16string(path.begin(), path.end()), ZygoteString(env, name), kRead, false));
}

static jint Zygote_deleteAppContainer(JNIEnv* env, jclass, jstring name) {
    return static_cast<jint>(gesher::zygote::DeleteAppContainer(ZygoteString(env, name)));
}

static jint Zygote_openProtectedChildFile(JNIEnv* env, jclass, jint pid, jlong birth, jstring path) {
    HANDLE file = static_cast<HANDLE>(
        gesher::zygote::OpenProtectedChildFile(pid, birth, ZygoteString(env, path)));
    if (!file) return -1;
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(file),
                                   _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) CloseHandle(file);
    return fd;
}

static jstring CaptureAttributionTag(JNIEnv* env, const gesher::capture_policy::Request& request) {
    const auto& attribution = request.attribution;
    if (request.kind != gesher::capture_policy::Kind::kCameraStart ||
        !attribution.valid() || attribution.length == attribution.kNone) return nullptr;
    return env->NewString(reinterpret_cast<const jchar*>(attribution.tag.data()), attribution.length);
}

static jboolean Zygote_attachCapturePermissionPolicy(JNIEnv* env, jclass, jobject predicate) {
    if (predicate == nullptr) return JNI_FALSE;
    JavaVM* vm = nullptr;
    if (env->GetJavaVM(&vm) != JNI_OK) return JNI_FALSE;
    jclass type = env->GetObjectClass(predicate);
    if (type == nullptr) return JNI_FALSE;
    const jmethodID method = env->GetMethodID(type, "allowed", "(IIJJJLjava/lang/String;)Z");
    env->DeleteLocalRef(type);
    if (method == nullptr) return JNI_FALSE;
    const jobject policy = env->NewGlobalRef(predicate);
    if (policy == nullptr) return JNI_FALSE;
    const char* stage = nullptr;
    DWORD error = ERROR_SUCCESS;
    const bool started = gesher::zygote::RegisterProtectedCapturePolicy(
        [vm, policy, method](const gesher::capture_policy::Request& request) {
            JNIEnv* thread = nullptr;
            if (vm->AttachCurrentThread(&thread, nullptr) != JNI_OK) return false;
            uint64_t high = 0, low = 0;
            for (unsigned i = 0; i < 8; ++i) {
                high |= static_cast<uint64_t>(request.installation[i]) << (8 * i);
                low |= static_cast<uint64_t>(request.installation[8 + i]) << (8 * i);
            }
            jstring tag = CaptureAttributionTag(thread, request);
            const bool allowed = !thread->ExceptionCheck() && thread->CallBooleanMethod(
                policy, method, static_cast<jint>(request.uid), static_cast<jint>(request.kind),
                static_cast<jlong>(high), static_cast<jlong>(low), static_cast<jlong>(request.session), tag);
            const bool failed = thread->ExceptionCheck();
            if (failed) thread->ExceptionClear();
            vm->DetachCurrentThread();
            return allowed && !failed;
        }, &stage, &error);
    // The camera, microphone and NFC sessions of a protected app all depend on
    // this channel: say which step failed (no handle values or peer data).
    if (started) {
        ALOGI("capture-policy: the protected capture permission channel is attached");
    } else {
        ALOGW("capture-policy: attaching the protected capture permission channel failed at %s: %lu",
              stage != nullptr ? stage : "unknown", static_cast<unsigned long>(error));
    }
    if (!started) env->DeleteGlobalRef(policy);
    return started ? JNI_TRUE : JNI_FALSE;
}

static jint Zygote_spawnCompiler(JNIEnv* env, jclass, jstring commandLine, jobjectArray set,
                                 jobjectArray unset, jstring logPath, jint memory, jint cpu) {
    return gesher::zygote::Spawn(ZygoteString(env, commandLine), ZygoteStrings(env, set),
                                 ZygoteStrings(env, unset), ZygoteString(env, logPath),
                                 false, static_cast<uint32_t>(memory), static_cast<uint32_t>(cpu));
}
static jint Zygote_spawnPrivateCompiler(JNIEnv* env, jclass, jstring package, jstring apk,
    jstring digest, jstring signer, jstring scope, jobjectArray archives, jstring tool,
    jobjectArray arguments, jint memory, jint cpu) {
    if (memory < 0 || cpu < 0) return -ERROR_INVALID_PARAMETER;
    gesher::usb_storage::ProtectedCompilerSpec spec;
    spec.identity.package_name = ZygoteString(env, package);
    spec.identity.process_name = spec.identity.package_name + u":compiler";
    spec.identity.apk_path = ZygoteString(env, apk);
    spec.identity.apk_sha256 = ZygoteString(env, digest);
    spec.identity.signer_sha256 = ZygoteString(env, signer);
    spec.identity.installation_owner = ZygoteString(env, scope);
    const auto code = ZygoteStrings(env, archives);
    if (code.empty() || code.size() % 2 || code.size() > 256) return -ERROR_INVALID_PARAMETER;
    for (size_t i = 0; i < code.size(); i += 2) spec.identity.archives.emplace_back(code[i], code[i + 1]);
    spec.tool = ZygoteString(env, tool);
    spec.arguments = ZygoteStrings(env, arguments);
    spec.memory_mib = static_cast<uint32_t>(memory); spec.cpu_rate = static_cast<uint32_t>(cpu);
    if (env->ExceptionCheck()) return -ERROR_NOT_ENOUGH_MEMORY;
    return gesher::zygote::SpawnPrivateCompiler(spec);
}

static jint Zygote_waitChild(JNIEnv*, jclass, jint pid, jlong identity, jint timeout,
                             jlong cancel, jboolean memory) {
    return gesher::zygote::WaitChild(pid, identity, timeout, static_cast<intptr_t>(cancel),
                                     memory == JNI_TRUE);
}
static jlong Zygote_availableMemory(JNIEnv*, jclass) {
    return static_cast<jlong>(gesher::zygote::AvailableMemory());
}

static jint Zygote_restartWithUid(JNIEnv* env, jclass, jint uid) {
    uint32_t code = 0;
    uint32_t failure = gesher::zygote::RestartWithUid(uid, &code);
    if (failure != 0) {
        char message[128];
        std::snprintf(message, sizeof(message), "Standalone VM restart failed: Win32 error %u", failure);
        jniThrowException(env, "java/lang/IllegalStateException", message);
        return 0;
    }
    // JNI/Java int retains all 32 bits, including an application's high-bit exit status.
    return static_cast<jint>(code);
}

static jlong Zygote_pinStandaloneInput(JNIEnv* env, jclass, jstring code) {
    uint64_t pin = 0;
    const uint32_t failure = gesher::zygote::PinStandaloneInput(ZygoteString(env, code), &pin);
    if (failure != 0) {
        char message[128];
        std::snprintf(message, sizeof(message), "Cannot pin standalone code: Win32 error %u", failure);
        jniThrowException(env, "java/lang/IllegalStateException", message);
    }
    return static_cast<jlong>(pin);
}

static void Zygote_releaseStandaloneInput(JNIEnv*, jclass, jlong pin) {
    if (pin > 0) gesher::zygote::ReleaseStandaloneInput(static_cast<uint64_t>(pin));
}

static jint Zygote_readStandaloneInput(JNIEnv* env, jclass, jlong pin, jlong offset,
                                       jbyteArray target) {
    const jsize requested = target == nullptr ? 0 : env->GetArrayLength(target);
    if (pin <= 0 || offset < 0 || requested <= 0 || requested > 128 * 1024) {
        jniThrowException(env, "java/lang/IllegalArgumentException", "Invalid pinned code read");
        return 0;
    }
    std::vector<jbyte> bytes(static_cast<size_t>(requested));
    uint32_t copied = 0;
    const uint32_t failure = gesher::zygote::ReadStandaloneInput(
        static_cast<uint64_t>(pin), offset, bytes.data(), static_cast<uint32_t>(requested), &copied);
    if (failure != 0) {
        char message[128];
        std::snprintf(message, sizeof(message), "Cannot read pinned code: Win32 error %u", failure);
        jniThrowException(env, "java/io/IOException", message);
        return 0;
    }
    if (copied != 0) env->SetByteArrayRegion(target, 0, static_cast<jsize>(copied), bytes.data());
    return static_cast<jint>(copied);
}

static jint Zygote_runContainedStandalone(JNIEnv* env, jclass, jstring command, jstring name,
                                           jstring display, jobjectArray capabilities,
                                           jlong pin, jint uid) {
    gesher::zygote::AppContainerSpec spec{ZygoteString(env, name), ZygoteString(env, display),
                                        ZygoteStrings(env, capabilities)};
    uint32_t exit = 0;
    if (pin <= 0) {
        jniThrowException(env, "java/lang/IllegalStateException", "Contained code is not pinned");
        return 0;
    }
    const uint32_t failure = gesher::zygote::RunPinnedContainedStandalone(
        ZygoteString(env, command), spec, static_cast<uint64_t>(pin), static_cast<uint32_t>(uid), &exit);
    if (failure != 0) {
        char message[128];
        std::snprintf(message, sizeof(message), "Contained program launch failed: Win32 error %lu",
                      static_cast<unsigned long>(failure));
        jniThrowException(env, "java/lang/IllegalStateException", message);
    }
    return static_cast<jint>(exit);
}

namespace {
namespace cohost = gesher::cohost_permissions;
using gesher::binder_peer::OwnedHandle;
struct CohostNativePeer {
    OwnedHandle process;
    OwnedHandle job;
};
std::mutex gCohostLeasesLock;
std::map<jlong, CohostNativePeer> gCohostLeases;
uint64_t gNextCohostLease = 1;

class CohostLease {
public:
    ~CohostLease() {
        std::lock_guard<std::mutex> lock(gCohostLeasesLock);
        gCohostLeases.erase(id_);
    }

    jlong attach(HANDLE process, HANDLE job) {
        HANDLE retained = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(), &retained,
                             SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                             FALSE, 0)) return 0;
        OwnedHandle owner(retained);
        HANDLE retainedJob = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), job, GetCurrentProcess(), &retainedJob,
                             JOB_OBJECT_TERMINATE, FALSE, 0)) return 0;
        OwnedHandle jobOwner(retainedJob);
        std::lock_guard<std::mutex> lock(gCohostLeasesLock);
        if (id_ != 0 || gNextCohostLease > INT64_MAX) return 0;
        id_ = static_cast<jlong>(gNextCohostLease++);
        gCohostLeases.emplace(id_, CohostNativePeer{std::move(owner), std::move(jobOwner)});
        return id_;
    }

private:
    jlong id_ = 0;
};

DWORD DispatchCohostPermission(JavaVM* vm, jobject host, jmethodID dispatch,
        cohost::Operation operation, const std::vector<std::u16string>& names,
        std::vector<int32_t>* values) {
    JNIEnv* env = nullptr;
    if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return ERROR_GEN_FAILURE;
    DWORD error = ERROR_NO_SYSTEM_RESOURCES;
    jclass string = env->FindClass("java/lang/String");
    jobjectArray arguments = string == nullptr ? nullptr
        : env->NewObjectArray(static_cast<jsize>(names.size()), string, nullptr);
    if (arguments != nullptr) {
        for (jsize i = 0; i < static_cast<jsize>(names.size()) && !env->ExceptionCheck(); ++i) {
            const auto& name = names[i];
            if (name.empty()) continue;
            jstring argument = env->NewString(reinterpret_cast<const jchar*>(name.data()),
                                               static_cast<jsize>(name.size()));
            if (argument == nullptr) break;
            env->SetObjectArrayElement(arguments, i, argument);
            env->DeleteLocalRef(argument);
        }
        if (!env->ExceptionCheck()) {
            auto result = static_cast<jintArray>(
                env->CallObjectMethod(host, dispatch, static_cast<jint>(operation), arguments));
            if (!env->ExceptionCheck() && result != nullptr &&
                env->GetArrayLength(result) == static_cast<jsize>(names.size())) {
                values->resize(names.size());
                if (!values->empty()) env->GetIntArrayRegion(result, 0,
                    static_cast<jsize>(values->size()), values->data());
                if (!env->ExceptionCheck()) error = ERROR_SUCCESS;
            }
        }
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        error = ERROR_ACCESS_DENIED;
    }
    vm->DetachCurrentThread();
    return error;
}

jbyteArray ByteArray(JNIEnv* env, const cohost::ClipboardFrame& bytes) {
    const jsize size = static_cast<jsize>(bytes.size());
    jbyteArray array = env->NewByteArray(size);
    if (array != nullptr && size != 0) {
        env->SetByteArrayRegion(array, 0, size, reinterpret_cast<const jbyte*>(bytes.data()));
    }
    return array;
}

DWORD DispatchCohostClipboard(JavaVM* vm, jobject host, jmethodID dispatch,
        cohost::Operation operation, const cohost::ClipboardFrame& input,
        cohost::ClipboardFrame* output) {
    JNIEnv* env = nullptr;
    if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return ERROR_GEN_FAILURE;
    DWORD error = ERROR_ACCESS_DENIED;
    jbyteArray args = ByteArray(env, input);
    if (args != nullptr && !env->ExceptionCheck()) {
        auto result = static_cast<jbyteArray>(
            env->CallObjectMethod(host, dispatch, static_cast<jint>(operation), args));
        if (!env->ExceptionCheck() && result != nullptr) {
            const jsize size = env->GetArrayLength(result);
            if (output->Allocate(static_cast<uint32_t>(size))) {
                if (size != 0) env->GetByteArrayRegion(result, 0, size,
                    reinterpret_cast<jbyte*>(output->data()));
                error = ERROR_SUCCESS;
            } else {
                error = ERROR_INVALID_DATA;
            }
        }
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        error = ERROR_ACCESS_DENIED;
    }
    vm->DetachCurrentThread();
    return error;
}
}  // namespace

static jboolean Zygote_cohostPermissionLive(JNIEnv*, jclass, jlong lease) {
    if (lease <= 0) return JNI_FALSE;
    std::lock_guard<std::mutex> lock(gCohostLeasesLock);
    auto entry = gCohostLeases.find(lease);
    return entry != gCohostLeases.end() &&
        WaitForSingleObject(entry->second.process.get(), 0) == WAIT_TIMEOUT ? JNI_TRUE : JNI_FALSE;
}

static void Zygote_cancelCohost(JNIEnv*, jclass, jlong lease) {
    std::lock_guard<std::mutex> lock(gCohostLeasesLock);
    const auto entry = gCohostLeases.find(lease);
    if (entry != gCohostLeases.end()) TerminateJobObject(entry->second.job.get(), ERROR_CANCELLED);
}

static jboolean Zygote_cohostMatchesProcess(JNIEnv*, jclass, jlong lease, jlong pid, jlong birth) {
    if (lease <= 0 || pid <= 0 || birth <= 0) return JNI_FALSE;
    std::lock_guard<std::mutex> lock(gCohostLeasesLock);
    auto entry = gCohostLeases.find(lease);
    if (entry == gCohostLeases.end()) return JNI_FALSE;
    HANDLE process = entry->second.process.get();
    FILETIME created{}, exited{}, kernel{}, user{};
    return GetProcessId(process) == static_cast<uint64_t>(pid) &&
        WaitForSingleObject(process, 0) == WAIT_TIMEOUT &&
        GetProcessTimes(process, &created, &exited, &kernel, &user) &&
        static_cast<uint64_t>(birth) == ((static_cast<uint64_t>(created.dwHighDateTime) << 32) |
            created.dwLowDateTime) ? JNI_TRUE : JNI_FALSE;
}

static jbyteArray Zygote_cohostClipboardExchange(JNIEnv* env, jclass, jint operation,
                                                jbyteArray contents) {
    const jsize size = contents == nullptr ? 0 : env->GetArrayLength(contents);
    cohost::ClipboardFrame input, output;
    if (!input.Allocate(static_cast<uint32_t>(size))) return nullptr;
    if (size != 0) env->GetByteArrayRegion(contents, 0, size,
        reinterpret_cast<jbyte*>(input.data()));
    if (env->ExceptionCheck() ||
        cohost::ClipboardExchange(static_cast<cohost::Operation>(operation), input,
            &output) != ERROR_SUCCESS) return nullptr;
    return ByteArray(env, output);
}

static jintArray Zygote_captureCohostStreams(JNIEnv* env, jclass) {
    jintArray result = env->NewIntArray(3);
    if (result == nullptr) return nullptr;
    std::array<void*, 3> handles;
    if (gesher::zygote::CaptureCohostStandardStreams(&handles) != ERROR_SUCCESS) {
        jniThrowException(env, "java/io/IOException", "Cannot retain the launcher streams");
        return nullptr;
    }
    std::array<int, 3> descriptors{-1, -1, -1};
    for (size_t i = 0; i < descriptors.size(); ++i) {
        const int crt = _O_BINARY | _O_NOINHERIT | (i == 0 ? _O_RDONLY : _O_WRONLY);
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handles[i]), crt);
        if (fd < 0) break;
        descriptors[i] = fd;
        handles[i] = nullptr;
        if (gesher::RegisterOfd(fd, O_CLOEXEC | (i == 0 ? O_RDONLY : O_WRONLY)) < 0) break;
        if (i == descriptors.size() - 1) {
            env->SetIntArrayRegion(result, 0, 3, descriptors.data());
            if (!env->ExceptionCheck()) return result;
        }
    }
    for (int fd : descriptors) if (fd >= 0) close(fd);
    for (HANDLE handle : handles) if (handle != nullptr) CloseHandle(handle);
    if (!env->ExceptionCheck()) {
        jniThrowException(env, "java/io/IOException", "Cannot bind the launcher descriptors");
    }
    return nullptr;
}

static jboolean Zygote_hasCohostPermissionScope(JNIEnv*, jclass) {
    const auto& boot = gesher::cohost_bootstrap::Current();
    return boot && !boot.permission_pipe.empty() &&
        WaitForSingleObject(boot.storage_host, 0) == WAIT_TIMEOUT ? JNI_TRUE : JNI_FALSE;
}

static jboolean Zygote_cohostOwnsApk(JNIEnv* env, jclass type, jstring path) {
    if (Zygote_hasCohostPermissionScope(env, type) != JNI_TRUE) return JNI_FALSE;
    const auto value = ZygoteString(env, path);
    const std::wstring native(value.begin(), value.end());
    return gesher::standalone_input::Current().Matches(native) ? JNI_TRUE : JNI_FALSE;
}

static jboolean Zygote_cohostOwnsData(JNIEnv* env, jclass type, jstring credential,
                                     jstring device) {
    if (Zygote_hasCohostPermissionScope(env, type) != JNI_TRUE) return JNI_FALSE;
    const auto& boot = gesher::cohost_bootstrap::Current();
    const auto equal = [](const std::wstring& expected, const std::u16string& input) {
        std::wstring name(input.begin(), input.end());
        return CompareStringOrdinal(expected.c_str(), -1, name.c_str(), -1, TRUE) == CSTR_EQUAL;
    };
    return !boot.storage_pipe.empty() && equal(boot.credential, ZygoteString(env, credential)) &&
        equal(boot.device, ZygoteString(env, device)) ? JNI_TRUE : JNI_FALSE;
}

static std::wstring CohostDosName(std::wstring name) {
    if (name.starts_with(L"\\\\?\\UNC\\")) name = L"\\\\" + name.substr(8);
    else if (name.starts_with(L"\\\\?\\")) name.erase(0, 4);
    std::replace(name.begin(), name.end(), L'/', L'\\');
    while (name.size() > 3 && name.back() == L'\\') name.pop_back();
    return name;
}

struct CohostDirectory {
    OwnedHandle directory;
    std::u16string canonical;
    std::u16string nt;
};

static DWORD PinCohostDirectory(const std::u16string& chosen, CohostDirectory* result) {
    const std::wstring path(chosen.begin(), chosen.end());
    if (CohostDosName(path).size() <= 3) return ERROR_ACCESS_DENIED;
    auto& directory = result->directory;
    directory.reset(CreateFileW(path.c_str(), FILE_LIST_DIRECTORY | FILE_TRAVERSE |
        FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!directory) return GetLastError();
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    if (!GetFileInformationByHandleEx(directory.get(), FileAttributeTagInfo,
                                     &attributes, sizeof(attributes))) return GetLastError();
    if ((attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return ERROR_ACCESS_DENIED;
    std::wstring selected(32768, L'\0'), opened(32768, L'\0');
    DWORD size = GetLongPathNameW(path.c_str(), selected.data(), static_cast<DWORD>(selected.size()));
    if (size == 0 || size >= selected.size()) return ERROR_ACCESS_DENIED;
    selected.resize(size);
    size = GetFinalPathNameByHandleW(directory.get(), opened.data(),
        static_cast<DWORD>(opened.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (size == 0 || size >= opened.size()) return ERROR_ACCESS_DENIED;
    opened.resize(size);
    const std::wstring canonical = CohostDosName(std::move(opened));
    if (CompareStringOrdinal(CohostDosName(std::move(selected)).c_str(), -1,
                             canonical.c_str(), -1, TRUE) != CSTR_EQUAL) {
        return ERROR_ACCESS_DENIED;
    }
    std::wstring ntName(32768, L'\0');
    size = GetFinalPathNameByHandleW(directory.get(), ntName.data(),
        static_cast<DWORD>(ntName.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
    if (size == 0 || size >= ntName.size()) return ERROR_ACCESS_DENIED;
    result->canonical.assign(canonical.begin(), canonical.end());
    result->nt.assign(ntName.begin(), ntName.begin() + size);
    return ERROR_SUCCESS;
}

static jintArray Zygote_cohostPermissionExchange(JNIEnv* env, jclass, jint operation,
                                                  jobjectArray names) {
    if (names == nullptr || env->GetArrayLength(names) > static_cast<jsize>(cohost::kMaxNames)) return nullptr;
    std::vector<int32_t> values;
    if (cohost::Exchange(static_cast<cohost::Operation>(operation), ZygoteStrings(env, names),
                         &values) != ERROR_SUCCESS) return nullptr;
    jintArray result = env->NewIntArray(static_cast<jsize>(values.size()));
    if (result != nullptr && !values.empty()) {
        env->SetIntArrayRegion(result, 0, static_cast<jsize>(values.size()), values.data());
    }
    return result;
}

static DWORD PinCohostInput(const std::u16string& path, OwnedHandle* file) {
    if (path.empty()) return ERROR_SUCCESS;
    if (path.find(u'\0') != std::u16string::npos) return ERROR_INVALID_NAME;
    const std::wstring windows(path.begin(), path.end());
    file->reset(CreateFileW(windows.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!*file) return GetLastError();
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(file->get()) != FILE_TYPE_DISK || !GetFileInformationByHandle(file->get(), &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return ERROR_ACCESS_DENIED;
    return ERROR_SUCCESS;
}

static jint Zygote_runPinnedCohost(JNIEnv* env, jclass, jstring command, jstring name,
        jstring display, jobjectArray capabilities, jlong pin, jint uid, jobject permissions,
        jstring credential, jstring device, jobjectArray external, jintArray standardDescriptors,
        jstring buildProp, jstring frameworkRes) {
    if (pin <= 0 || permissions == nullptr || !gesher::zygote::HasProtectedLaunchAuthority()) {
        jniThrowException(env, "java/lang/SecurityException", "Protected cohost cannot launch");
        return 0;
    }
    if (external == nullptr || env->GetArrayLength(external) !=
        static_cast<jsize>(gesher::rooted_storage_wire::kExternalAreaCount)) {
        jniThrowException(env, "java/lang/IllegalArgumentException", "Invalid standalone external storage");
        return 0;
    }
    const auto externalPaths = ZygoteStrings(env, external);
    if (env->ExceptionCheck()) return 0;
    jclass type = env->GetObjectClass(permissions);
    if (type == nullptr) return 0;
    jmethodID bind = env->GetMethodID(type, "bindNativeLease", "(J)V");
    if (bind == nullptr) return 0;
    jmethodID dispatch = env->GetMethodID(type, "dispatch", "(I[Ljava/lang/String;)[I");
    if (dispatch == nullptr) return 0;
    jmethodID clipboard = env->GetMethodID(type, "dispatchClipboard", "(I[B)[B");
    if (clipboard == nullptr) return 0;
    jmethodID camera = env->GetMethodID(type, "dispatchCamera", "(IJLjava/lang/String;)Z");
    if (camera == nullptr) return 0;
    JavaVM* vm = nullptr;
    if (env->GetJavaVM(&vm) != JNI_OK) {
        jniThrowException(env, "java/lang/IllegalStateException", "Cannot attach host consent");
        return 0;
    }
    jobject host = env->NewGlobalRef(permissions);
    if (host == nullptr) return 0;
    std::array<void*, 3> streams{};
    if (standardDescriptors != nullptr) {
        if (env->GetArrayLength(standardDescriptors) != 3) {
            env->DeleteGlobalRef(host);
            jniThrowException(env, "java/lang/IllegalArgumentException", "Invalid launcher streams");
            return 0;
        }
        std::array<jint, 3> descriptors;
        env->GetIntArrayRegion(standardDescriptors, 0, 3, descriptors.data());
        if (env->ExceptionCheck()) {
            env->DeleteGlobalRef(host);
            return 0;
        }
        for (size_t i = 0; i < streams.size(); ++i) {
            const HANDLE handle = gesher::HandleFromFd(descriptors[i]);
            if (handle == INVALID_HANDLE_VALUE) {
                env->DeleteGlobalRef(host);
                jniThrowException(env, "java/lang/IllegalArgumentException", "Invalid launcher stream");
                return 0;
            }
            streams[i] = handle;
        }
    }
    uint32_t exit = 0;
    uint32_t failure = ERROR_GEN_FAILURE;
    {
        const auto credentialPath = ZygoteString(env, credential);
        const auto devicePath = ZygoteString(env, device);
        const auto buildPath = ZygoteString(env, buildProp);
        const auto frameworkPath = ZygoteString(env, frameworkRes);
        OwnedHandle buildInput, frameworkInput;
        const char* inputOption = "--build-prop";
        failure = PinCohostInput(buildPath, &buildInput);
        if (failure == ERROR_SUCCESS) {
            inputOption = "--framework-res";
            failure = PinCohostInput(frameworkPath, &frameworkInput);
        }
        if (failure != ERROR_SUCCESS || ((!buildPath.empty() || !frameworkPath.empty()) &&
                                         (credentialPath.empty() || devicePath.empty()))) {
            env->DeleteGlobalRef(host);
            char message[128];
            std::snprintf(message, sizeof(message),
                "Cannot open the caller-selected bootstrap input %s (Win32 error %lu)",
                inputOption, failure == ERROR_SUCCESS ? ERROR_INVALID_PARAMETER : failure);
            jniThrowException(env, "java/lang/IllegalArgumentException", message);
            return 0;
        }
        CohostDirectory credentialRoot, deviceRoot;
        std::array<CohostDirectory, gesher::rooted_storage_wire::kExternalAreaCount> externalRoots;
        std::unique_ptr<gesher::rooted_storage::Server> storage;
        if (!credentialPath.empty() || !devicePath.empty()) {
            failure = PinCohostDirectory(credentialPath, &credentialRoot);
            if (failure == ERROR_SUCCESS) failure = PinCohostDirectory(devicePath, &deviceRoot);
            for (size_t index = 0; failure == ERROR_SUCCESS && index < externalRoots.size(); ++index) {
                failure = PinCohostDirectory(externalPaths[index], &externalRoots[index]);
            }
            if (failure != ERROR_SUCCESS) {
                env->DeleteGlobalRef(host);
                jniThrowException(env, "java/lang/SecurityException",
                                  "Cannot admit the exact standalone storage directories");
                return 0;
            }
            gesher::rooted_storage::Roots roots{credentialRoot.directory.get(), deviceRoot.directory.get()};
            for (size_t index = 0; index < externalRoots.size(); ++index) {
                roots.external[index] = externalRoots[index].directory.get();
            }
            storage = std::make_unique<gesher::rooted_storage::Server>(roots, buildInput.get(), frameworkInput.get());
            if (storage->name().empty()) {
                env->DeleteGlobalRef(host);
                jniThrowException(env, "java/lang/SecurityException", "Cannot create rooted storage");
                return 0;
            }
        }
        CohostLease lease;
        cohost::Server authority([&](cohost::Operation operation,
                const std::vector<std::u16string>& names, std::vector<int32_t>* values) {
            return DispatchCohostPermission(vm, host, dispatch, operation, names, values);
        }, [&](cohost::Operation operation, const cohost::ClipboardFrame& input,
                cohost::ClipboardFrame* output) {
            return DispatchCohostClipboard(vm, host, clipboard, operation, input, output);
        });
        const std::wstring storageName = storage ? storage->name() : std::wstring{};
        gesher::zygote::CohostSpec services{credentialPath, devicePath,
            std::u16string(storageName.begin(), storageName.end()),
            std::u16string(authority.name().begin(), authority.name().end()),
            [&](void* process, void* job) -> uint32_t {
                if (storage) {
                    const DWORD started = storage->Start(static_cast<HANDLE>(process), static_cast<HANDLE>(job));
                    if (started != ERROR_SUCCESS) return started;
                }
                const jlong leaseId = lease.attach(static_cast<HANDLE>(process), static_cast<HANDLE>(job));
                if (leaseId == 0) return ERROR_ACCESS_DENIED;
                env->CallVoidMethod(host, bind, leaseId);
                if (env->ExceptionCheck()) return ERROR_ACCESS_DENIED;
                return authority.Start(static_cast<HANDLE>(process), static_cast<HANDLE>(job));
            }, std::move(credentialRoot.canonical), std::move(deviceRoot.canonical),
            std::move(credentialRoot.nt), std::move(deviceRoot.nt), streams, buildPath, frameworkPath,
            [vm, host, dispatch, camera, uid](const gesher::capture_policy::Request& request) {
                using Kind = gesher::capture_policy::Kind;
                const bool reset = request.kind == Kind::kCameraReset;
                if (!reset && request.uid != static_cast<uint32_t>(uid)) return false;
                if (request.kind != Kind::kMicrophone) {
                    JNIEnv* thread = nullptr;
                    if (vm->AttachCurrentThread(&thread, nullptr) != JNI_OK) return false;
                    jstring tag = CaptureAttributionTag(thread, request);
                    const bool allowed = !thread->ExceptionCheck() && thread->CallBooleanMethod(host, camera,
                        static_cast<jint>(request.kind), static_cast<jlong>(request.session), tag);
                    const bool failed = thread->ExceptionCheck();
                    if (failed) thread->ExceptionClear();
                    vm->DetachCurrentThread();
                    return allowed && !failed;
                }
                std::vector<int32_t> values;
                return DispatchCohostPermission(vm, host, dispatch, cohost::Operation::kCheck,
                    {u"android.permission.RECORD_AUDIO"}, &values) == ERROR_SUCCESS &&
                    values.size() == 1 && values[0] == 0; // PackageManager.PERMISSION_GRANTED
            }};
        for (size_t index = 0; index < externalRoots.size(); ++index) {
            services.external[index] = {externalPaths[index], std::move(externalRoots[index].canonical),
                                        std::move(externalRoots[index].nt)};
        }
        gesher::zygote::AppContainerSpec spec{ZygoteString(env, name), ZygoteString(env, display),
                                             ZygoteStrings(env, capabilities)};
        failure = gesher::zygote::RunPinnedCohost(ZygoteString(env, command), spec,
            static_cast<uint64_t>(pin), static_cast<uint32_t>(uid), services, &exit);
    }
    env->DeleteGlobalRef(host);
    if (failure != 0 && !env->ExceptionCheck()) {
        char message[128];
        std::snprintf(message, sizeof(message), "Standalone application launch failed: Win32 error %u",
                      failure);
        jniThrowException(env, "java/lang/IllegalStateException", message);
    }
    return static_cast<jint>(exit);
}

static jlong Zygote_startTime(JNIEnv*, jclass, jint pid) {
    return gesher::zygote::StartTime(pid);
}

static jlong Zygote_childStartTime(JNIEnv*, jclass, jint pid) {
    return gesher::zygote::ChildStartTime(pid);
}

static jint Zygote_exitCode(JNIEnv*, jclass, jint pid) {
    return gesher::zygote::ExitCode(pid);
}

static jboolean Zygote_kill(JNIEnv*, jclass, jint pid) {
    return gesher::zygote::Kill(pid) ? JNI_TRUE : JNI_FALSE;
}

static jboolean Zygote_killChild(JNIEnv*, jclass, jint pid, jlong startTime) {
    return gesher::zygote::KillChild(pid, startTime) ? JNI_TRUE : JNI_FALSE;
}

static jboolean Zygote_joinJob(JNIEnv*, jclass, jint pid) {
    return gesher::zygote::JoinJob(pid) ? JNI_TRUE : JNI_FALSE;
}

static jlong Zygote_lock(JNIEnv* env, jclass, jstring name, jint timeoutMs) {
    return gesher::zygote::Lock(ZygoteString(env, name), timeoutMs);
}

static void Zygote_unlock(JNIEnv*, jclass, jlong handle) {
    gesher::zygote::Unlock(static_cast<intptr_t>(handle));
}

static jlong Zygote_createEvent(JNIEnv* env, jclass, jstring name) {
    return gesher::zygote::MakeEvent(ZygoteString(env, name));
}

static jboolean Zygote_waitEvent(JNIEnv*, jclass, jlong handle, jint timeoutMs) {
    return gesher::zygote::WaitEvent(static_cast<intptr_t>(handle), timeoutMs) ? JNI_TRUE
                                                                               : JNI_FALSE;
}

static jboolean Zygote_signalEvent(JNIEnv* env, jclass, jstring name) {
    return gesher::zygote::SignalEvent(ZygoteString(env, name)) ? JNI_TRUE : JNI_FALSE;
}

static jstring Zygote_commandLine(JNIEnv* env, jclass) {
    return ZygoteJavaString(env, gesher::zygote::CommandLine());
}
static jboolean Zygote_waitForBinder(JNIEnv* env, jclass, jstring device, jint pid, jint timeout) {
    return gesher::zygote::WaitForBinder(ZygoteString(env, device), pid, timeout) ? JNI_TRUE : JNI_FALSE;
}

static jstring Zygote_exePath(JNIEnv* env, jclass) {
    return ZygoteJavaString(env, gesher::zygote::ExePath());
}

static jint Zygote_archiveLegacyKeys(JNIEnv* env, jclass, jstring data, jstring archive, jstring binding) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return GetLastError();
    DWORD contained = 0, bytes = 0;
    const BOOL queried = GetTokenInformation(token, TokenIsAppContainer, &contained, sizeof(contained), &bytes);
    const DWORD error = queried ? ERROR_SUCCESS : GetLastError();
    CloseHandle(token);
    if (error) return static_cast<jint>(error);
    if (contained) {
        if (!gesher::usb_storage::ProtectedRuntimeIsSystemServer()) return ERROR_ACCESS_DENIED;
        return static_cast<jint>(gesher::usb_storage::ArchiveProtectedLegacyKeys(
            ZygoteString(env, data), ZygoteString(env, archive), ZygoteString(env, binding)));
    }
    return static_cast<jint>(gesher::keystore::ArchiveLegacy(
        ZygoteString(env, data), ZygoteString(env, archive), ZygoteString(env, binding)));
}

static const JNINativeMethod gZygoteMethods[] = {
    {"nativeArchiveLegacyKeys", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)I",
     GESHER_JNI(Zygote_archiveLegacyKeys)},
    {"nativeProtectedRuntimeEnabled", "()Z", GESHER_JNI(Zygote_protectedRuntimeEnabled)},
    {"nativeProtectedSystemServer", "()Z", GESHER_JNI(Zygote_protectedSystemServer)},
    {"nativeStartProtectedRuntime", "(Ljava/lang/String;)I", GESHER_JNI(Zygote_startProtectedRuntime)},
    {"nativeSpawnProtected",
     "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;"
     "[Ljava/lang/String;IIJ[Ljava/lang/String;)I", GESHER_JNI(Zygote_spawnProtected)},
    {"nativeSpawn",
     "(Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Z)I",
     GESHER_JNI(Zygote_spawn)},
    {"nativeSpawnInAppContainer",
     "(Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;"
     "Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;)I",
     GESHER_JNI(Zygote_spawnInAppContainer)},
    {"nativeStartProtectedDevice",
     "(Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;Z)[I",
     GESHER_JNI(Zygote_startProtectedDevice)},
    {"finishScopedStandardStreams", "()V", GESHER_JNI(Zygote_finishScopedStandardStreams)},
    {"nativeDesktopProcessAlive", "(IJ)Z", GESHER_JNI(Zygote_desktopProcessAlive)},
    {"nativeRefreshDesktopResources", "()I", GESHER_JNI(Zygote_refreshDesktopResources)},
    {"nativeOpenControlPanel", "()Z", GESHER_JNI(Zygote_openControlPanel)},
    {"nativeHasProtectedLaunchAuthority", "(Z)Z", GESHER_JNI(Zygote_hasProtectedLaunchAuthority)},
    {"nativeOpenProtectedChildFile", "(IJLjava/lang/String;)I",
     GESHER_JNI(Zygote_openProtectedChildFile)},
    {"nativeAttachCapturePermissionPolicy", "(Lcom/gesher/server/Zygote$CapturePolicy;)Z",
     GESHER_JNI(Zygote_attachCapturePermissionPolicy)},
    {"nativePrepareProtectedOperator", "(IJ)Z", GESHER_JNI(Zygote_prepareProtectedOperator)},
    {"nativeSpawnProtectedApp",
     "(Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;"
     "Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;IJJJJZ)I",
     GESHER_JNI(Zygote_spawnProtectedApp)},
    {"nativePrepareProtectedIsolation", "(Ljava/lang/String;JJZ)I", GESHER_JNI(Zygote_prepareProtectedIsolation)},
    {"nativeCommitProtectedIsolation", "(Ljava/lang/String;JJZ)I", GESHER_JNI(Zygote_commitProtectedIsolation)},
    {"nativeRetireProtectedInstallation", "(Ljava/lang/String;JJ)Z", GESHER_JNI(Zygote_retireProtectedInstallation)},
    {"nativeHeldInstallationCode", "(Ljava/lang/String;Ljava/lang/String;)Z", GESHER_JNI(Zygote_heldInstallationCode)},
    {"nativeChangeProtectedInstallation", "(Ljava/lang/String;JJZ)Z", GESHER_JNI(Zygote_changeProtectedInstallation)},
    {"nativeStopProtectedInstallation", "(Ljava/lang/String;JJJ)Z", GESHER_JNI(Zygote_stopProtectedInstallation)},
    {"nativeEnsureAppContainer", "(Ljava/lang/String;Ljava/lang/String;)I",
     GESHER_JNI(Zygote_ensureAppContainer)},
    {"nativeGrantToAppContainer", "(Ljava/lang/String;Ljava/lang/String;IZ)I",
     GESHER_JNI(Zygote_grantToAppContainer)},
    {"nativeRevokeFromAppContainer", "(Ljava/lang/String;Ljava/lang/String;)I",
     GESHER_JNI(Zygote_revokeFromAppContainer)},
    {"nativeSetAppContainerStorageAccess", "(Ljava/lang/String;Ljava/lang/String;IZ)I",
     GESHER_JNI(Zygote_setAppContainerStorageAccess)},
    {"nativeProtectPrivateStorage", "(Ljava/lang/String;)I",
     GESHER_JNI(Zygote_protectPrivateStorage)},
    {"nativeGrantToCapability", "(Ljava/lang/String;Ljava/lang/String;IZ)I",
     GESHER_JNI(Zygote_grantToCapability)},
    {"nativePrepareSystemLinker", "()I", GESHER_JNI(Zygote_prepareSystemLinker)},
    {"nativeGrantPropertyAreaRead", "(Ljava/lang/String;)I", GESHER_JNI(Zygote_grantPropertyAreaRead)},
    {"nativeDeleteAppContainer", "(Ljava/lang/String;)I", GESHER_JNI(Zygote_deleteAppContainer)},
    {"nativeSpawnCompiler", "(Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;II)I",
     GESHER_JNI(Zygote_spawnCompiler)},
    {"nativeSpawnPrivateCompiler",
     "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;"
     "[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;II)I", GESHER_JNI(Zygote_spawnPrivateCompiler)},
    {"nativeWaitChild", "(IJIJZ)I", GESHER_JNI(Zygote_waitChild)},
    {"nativeAvailableMemory", "()J", GESHER_JNI(Zygote_availableMemory)},
    {"nativeRestartWithUid", "(I)I", GESHER_JNI(Zygote_restartWithUid)},
    {"nativePinStandaloneInput", "(Ljava/lang/String;)J", GESHER_JNI(Zygote_pinStandaloneInput)},
    {"nativeReleaseStandaloneInput", "(J)V", GESHER_JNI(Zygote_releaseStandaloneInput)},
    {"nativeReadStandaloneInput", "(JJ[B)I", GESHER_JNI(Zygote_readStandaloneInput)},
    {"nativeRunContainedStandalone",
     "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;JI)I",
     GESHER_JNI(Zygote_runContainedStandalone)},
    {"nativeRunPinnedCohost",
     "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;JI"
     "Lcom/gesher/server/CohostPermissionHost;Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;[I"
     "Ljava/lang/String;Ljava/lang/String;)I",
     GESHER_JNI(Zygote_runPinnedCohost)},
    {"nativeCohostPermissionLive", "(J)Z", GESHER_JNI(Zygote_cohostPermissionLive)},
    {"nativeCohostMatchesProcess", "(JJJ)Z", GESHER_JNI(Zygote_cohostMatchesProcess)},
    {"nativeCohostClipboardExchange", "(I[B)[B", GESHER_JNI(Zygote_cohostClipboardExchange)},
    {"nativeCancelCohost", "(J)V", GESHER_JNI(Zygote_cancelCohost)},
    {"captureCohostStreams", "()[I", GESHER_JNI(Zygote_captureCohostStreams)},
    {"nativeHasCohostPermissionScope", "()Z", GESHER_JNI(Zygote_hasCohostPermissionScope)},
    {"nativeCohostOwnsApk", "(Ljava/lang/String;)Z", GESHER_JNI(Zygote_cohostOwnsApk)},
    {"nativeCohostOwnsData", "(Ljava/lang/String;Ljava/lang/String;)Z", GESHER_JNI(Zygote_cohostOwnsData)},
    {"nativeCohostPermissionExchange", "(I[Ljava/lang/String;)[I", GESHER_JNI(Zygote_cohostPermissionExchange)},
    {"nativeStartTime", "(I)J", GESHER_JNI(Zygote_startTime)},
    {"nativeChildStartTime", "(I)J", GESHER_JNI(Zygote_childStartTime)},
    {"nativeExitCode", "(I)I", GESHER_JNI(Zygote_exitCode)},
    {"nativeKill", "(I)Z", GESHER_JNI(Zygote_kill)},
    {"nativeKillChild", "(IJ)Z", GESHER_JNI(Zygote_killChild)},
    {"nativeJoinJob", "(I)Z", GESHER_JNI(Zygote_joinJob)},
    {"nativeLock", "(Ljava/lang/String;I)J", GESHER_JNI(Zygote_lock)},
    {"nativeUnlock", "(J)V", GESHER_JNI(Zygote_unlock)},
    {"nativeCreateEvent", "(Ljava/lang/String;)J", GESHER_JNI(Zygote_createEvent)},
    {"nativeWaitEvent", "(JI)Z", GESHER_JNI(Zygote_waitEvent)},
    {"nativeSignalEvent", "(Ljava/lang/String;)Z", GESHER_JNI(Zygote_signalEvent)},
    {"nativeWaitForBinder", "(Ljava/lang/String;II)Z", GESHER_JNI(Zygote_waitForBinder)},
    {"nativeCommandLine", "()Ljava/lang/String;", GESHER_JNI(Zygote_commandLine)},
    {"nativeExePath", "()Ljava/lang/String;", GESHER_JNI(Zygote_exePath)},
};

static void ProfileWatchError(JNIEnv* env, uint32_t error) {
    char message[128];
    std::snprintf(message, sizeof(message), "Profile directory notifications failed: Win32 error %u", error);
    jniThrowException(env, "java/io/IOException", message);
}
static jlong ProfileWatch_open(JNIEnv* env, jclass, jstring path) {
    uint32_t error = 0;
    uint64_t token = gesher::dexopt::OpenProfileWatch(ZygoteString(env, path), &error);
    if (token == 0) ProfileWatchError(env, error);
    return static_cast<jlong>(token);
}
static jobjectArray ProfileWatch_next(JNIEnv* env, jclass, jlong token) {
    std::vector<std::u16string> names;
    uint32_t error = 0;
    if (!gesher::dexopt::ReadProfileWatch(static_cast<uint64_t>(token), &names, &error)) {
        ProfileWatchError(env, error);
        return nullptr;
    }
    jclass string_class = env->FindClass("java/lang/String");
    if (string_class == nullptr) return nullptr;
    jobjectArray result = env->NewObjectArray(static_cast<jsize>(names.size()), string_class, nullptr);
    env->DeleteLocalRef(string_class);
    if (result == nullptr) return nullptr;
    for (size_t i = 0; i < names.size(); ++i) {
        jstring name = ZygoteJavaString(env, names[i]);
        if (name == nullptr) return nullptr;
        env->SetObjectArrayElement(result, static_cast<jsize>(i), name);
        env->DeleteLocalRef(name);
        if (env->ExceptionCheck()) return nullptr;
    }
    return result;
}
static void ProfileWatch_wake(JNIEnv*, jclass, jlong token) {
    gesher::dexopt::WakeProfileWatch(static_cast<uint64_t>(token));
}
static void ProfileWatch_close(JNIEnv*, jclass, jlong token) {
    gesher::dexopt::CloseProfileWatch(static_cast<uint64_t>(token));
}
static const JNINativeMethod gProfileWatchMethods[] = {
    {"open", "(Ljava/lang/String;)J", GESHER_JNI(ProfileWatch_open)},
    {"next", "(J)[Ljava/lang/String;", GESHER_JNI(ProfileWatch_next)},
    {"wake", "(J)V", GESHER_JNI(ProfileWatch_wake)},
    {"close", "(J)V", GESHER_JNI(ProfileWatch_close)},
};

static jboolean SandboxOptOut_confirm(JNIEnv* env, jclass, jstring package) {
    const auto name = ZygoteString(env, package);
    if (env->ExceptionCheck() || name.empty() || name.size() > 255) return JNI_FALSE;
    const std::wstring message = L"Run " + std::wstring(name.begin(), name.end()) +
        L" without AppContainer isolation?\n\nIt will have this Windows user's access to files, network and programs. "
        L"Only continue if you trust the application.";
    return MessageBoxW(nullptr, message.c_str(), L"Gesher app isolation",
        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES ? JNI_TRUE : JNI_FALSE;
}
static const JNINativeMethod gSandboxOptOutMethods[] = {
    {"nativeConfirm", "(Ljava/lang/String;)Z", GESHER_JNI(SandboxOptOut_confirm)},
};

int register_gesher_Zygote(JNIEnv* env) {
    if (RegisterGesherNatives(env, "com/gesher/server/DesktopFiles", gDesktopFilesMethods, NELEM(gDesktopFilesMethods)) != JNI_OK) return JNI_ERR;
    RegisterGesherNatives(env, "com/gesher/server/Zygote", gZygoteMethods, NELEM(gZygoteMethods));
    if (RegisterGesherNatives(env, "com/gesher/server/SandboxOptOut", gSandboxOptOutMethods,
                             NELEM(gSandboxOptOutMethods)) != JNI_OK) return JNI_ERR;
    return RegisterGesherNatives(env, "com/gesher/server/DexoptProfileNotifications",
                                gProfileWatchMethods, NELEM(gProfileWatchMethods));
}

}  // namespace android
