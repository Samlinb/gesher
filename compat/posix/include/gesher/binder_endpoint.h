// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <windows.h>
#include "audio_device_state.h"

#include <mutex>
#include <functional>
#include <vector>

#include "binder_bootstrap.h"
#include "windows_process_identity.h"

namespace gesher::record_locks { struct LinuxFlock; }
namespace gesher::rooted_storage_wire { struct Filesystem; struct Request; struct Reply; struct DataAncestor; }
namespace gesher::loopback_relay { struct Request; }
namespace gesher::name_resolution { struct Request; struct Reply; }
namespace gesher::raw_dns { struct Request; struct Reply; }

namespace gesher::binder_endpoint {

constexpr DWORD kPinRights = PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE;

// Each protected child gets an actual process handle. Keeping it open avoids
// numeric PID reuse, and verifying every physical pipe protects all Binder and
// SCM_RIGHTS lanes when an endpoint becomes stale or unavailable.
class Binding {
 public:
  Binding() = default;
  Binding(const Binding&) = delete;
  Binding& operator=(const Binding&) = delete;
  ~Binding() {
    if (broker_ != nullptr) CloseHandle(broker_);
  }

  void Initialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) return;
    initialized_ = true;
    binder_bootstrap::Startup startup;
    if (!binder_bootstrap::ReadStartupRecord(&startup) ||
        (startup.endpoint != binder_bootstrap::Endpoint::kClient &&
         startup.endpoint != binder_bootstrap::Endpoint::kApplication &&
         startup.endpoint != binder_bootstrap::Endpoint::kStandalone &&
         startup.endpoint != binder_bootstrap::Endpoint::kSystemServer)) return;
    required_ = true;
    guest_ = startup.endpoint == binder_bootstrap::Endpoint::kApplication ||
             startup.endpoint == binder_bootstrap::Endpoint::kStandalone;
    standalone_ = startup.endpoint == binder_bootstrap::Endpoint::kStandalone;
    system_ = startup.endpoint == binder_bootstrap::Endpoint::kSystemServer;
    HANDLE inherited = binder_bootstrap::DecodeHandle(startup.broker);
    if (GetProcessId(inherited) == 0) return;
    if (guest_ || startup.endpoint == binder_bootstrap::Endpoint::kClient) {
      if (startup.channel != 0 || startup.job_delivery != 0) return;
      broker_ = inherited;
      if (!SetHandleInformation(broker_, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(broker_);
        broker_ = nullptr;
      }
    } else {
      DuplicateHandle(GetCurrentProcess(), inherited, GetCurrentProcess(),
                      &broker_, kPinRights, FALSE, 0);
    }
  }

  std::mutex& ForkMutex() { return mutex_; }

  bool PrepareOperator(DWORD pid, uint64_t birth) {
    process_identity::Process caller, peer;
    if (pid == 0 || birth == 0 ||
        !process_identity::ReadLiveProcess(GetCurrentProcess(), &caller) ||
        caller.principal.container.size != 0 || caller.principal.restricted ||
        caller.principal.integrity < SECURITY_MANDATORY_MEDIUM_RID) return false;
    HANDLE process = OpenProcess(kPinRights, FALSE, pid);
    if (!process) return false;
    if (!process_identity::ReadLiveProcess(process, &peer) || peer.pid != pid || peer.birth != birth ||
        !(peer.principal == caller.principal)) {
      CloseHandle(process);
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (broker_ != nullptr) {
      const bool same = operator_ && GetProcessId(broker_) == pid &&
          WaitForSingleObject(broker_, 0) == WAIT_TIMEOUT;
      CloseHandle(process);
      return same;
    }
    if (required_) {
      CloseHandle(process);
      return false;
    }
    broker_ = process;
    required_ = operator_ = true;
    return true;
  }

  bool VerifyPipe(HANDLE pipe) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!required_) return true;
    ULONG owner = 0;
    return broker_ != nullptr && WaitForSingleObject(broker_, 0) == WAIT_TIMEOUT &&
           GetNamedPipeServerProcessId(pipe, &owner) && owner == GetProcessId(broker_) &&
           WaitForSingleObject(broker_, 0) == WAIT_TIMEOUT;
  }

  bool IsOperator() {
    std::lock_guard<std::mutex> lock(mutex_);
    return operator_;
  }

  bool IsGuest() const { return guest_; }
  int SystemServerRole() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!required_) return -1;
    if (!broker_ || WaitForSingleObject(broker_, 0) != WAIT_TIMEOUT) return 0;
    // Standalone hosts retain their separate permission-dialog entry point;
    // they never acquire system-server authority through this query.
    if (standalone_) return -1;
    if (!system_) return 0;
    // Startup metadata alone cannot grant authority to a native lowbox child.
    // The developer supervisor/server use the same unrestricted Windows
    // principal; installed private servers use their stronger native role.
    process_identity::Process self, broker;
    if (!process_identity::ReadLiveProcess(GetCurrentProcess(), &self) ||
        !process_identity::ReadLiveProcess(broker_, &broker) ||
        self.principal.restricted || self.principal.container.size != 0 ||
        self.principal.integrity < SECURITY_MANDATORY_MEDIUM_RID ||
        !(self.principal == broker.principal)) return 0;
    return 1;
  }
  bool IsStandalone() const { return standalone_; }
  bool UsesProtectedAudio() const { return guest_ || system_; }
  bool CanWriteAudioControls() const { return !guest_ || standalone_; }

  DWORD StandaloneRecordBrokerPid() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!standalone_ || !broker_ || WaitForSingleObject(broker_, 0) != WAIT_TIMEOUT) return 0;
    return GetProcessId(broker_);
  }

  bool DuplicateToGuestChild(HANDLE* duplicate) {
    std::lock_guard<std::mutex> lock(mutex_);
    return guest_ && broker_ != nullptr && WaitForSingleObject(broker_, 0) == WAIT_TIMEOUT &&
           DuplicateHandle(GetCurrentProcess(), broker_, GetCurrentProcess(),
                           duplicate, kPinRights, TRUE, 0);
  }

 private:
  std::mutex mutex_;
  HANDLE broker_ = nullptr;
  bool initialized_ = false;
  bool required_ = false;
  bool operator_ = false;
  bool guest_ = false;
  bool standalone_ = false;
  bool system_ = false;
};

Binding& Current();
bool UsesProtectedNetwork();
// Both developer-device applications and installed private applications;
// excludes standalone hosts and SystemServer.
bool IsInstalledApplication();
bool UsesProtectedIpc();
bool UsesProtectedRecordLocks();
// Returns zero or a POSIX error number.
int CreateLocalPair(HANDLE first, HANDLE second, uint32_t kind);

bool EnrollChild(HANDLE process);
audio_state::Activity* OpenAudioPlaybackActivity();
bool IsAudioPlaybackActive(int stream, int in_past_ms);
int NewProtectedAudioSession();
audio_state::DeviceState* OpenAudioDeviceControls(bool writable);
HANDLE OpenAudioRender(const std::u16string& label);
HANDLE OpenAudioCapture(bool info_only);
// Exact private SystemServer publishes its live permission owner pipe.
// The private system server's capture-policy channel: binderd creates the
// private pipe (its AppContainer may not) and hands this process the
// overlapped server end (capture_policy_channel.h). On failure `stage` names
// the step and `error` its Windows error (binderd's status for "broker-refused"
// and "broker-commit"), for the system server's log.
bool OpenCapturePolicy(HANDLE* server, const char** stage = nullptr, DWORD* error = nullptr);
HANDLE OpenCamera(bool info_only);
// Whether this process's NFC reader-mode sessions go through the broker: a
// developer device's guests and installed private applications. Both run
// where the Smart Card service is not available to them.
bool UsesBrokeredNfcSessions();
// Those processes only: an authenticated reader-mode NFC connection (brokered_nfc.h).
HANDLE OpenNfc();
// The private system server, whose Windows identity may not use the Smart Card
// service, asks the desktop-user host how many readers count as NFC through
// this query (brokered_nfc.h's QueryBrokeredReaderCount). Other processes get
// INVALID_HANDLE_VALUE and UsesBrokeredNfcReaders() false.
bool UsesBrokeredNfcReaders();
HANDLE OpenNfcReaderQuery();
HANDLE OpenDropWorker();
// The host retains the exact PC-local endpoint. The returned byte/half-close
// request pipe is authenticated and owned by the caller; no socket crosses it.
HANDLE OpenLoopbackRelay(const loopback_relay::Request& request);
// True on unknown/denied state too. This only removes relay authority.
bool LoopbackUsesNativeNamespace();
// Typed actual Windows resolver; never exposes arbitrary DNS packets.
bool ResolveName(const name_resolution::Request& request, name_resolution::Reply* result);
bool ResolveRawDns(const raw_dns::Request& request, const uint8_t* packet,
    raw_dns::Reply* result, std::vector<uint8_t>* answer, const std::function<bool()>& active);
DWORD DesktopFilesystem(uint32_t operation, const std::vector<std::wstring>& arguments, uint32_t flags,
    HANDLE* file, std::vector<std::wstring>* strings, const std::function<bool()>& active = {});
int QueryAndroidDataCapacity(rooted_storage_wire::Filesystem* capacity);
int QueryDataAncestor(const std::wstring& path, rooted_storage_wire::DataAncestor* result);
int InstalledMedia(const rooted_storage_wire::Request& operation, const std::wstring& path,
                   const std::wstring& target, rooted_storage_wire::Reply* result);
int FileRecordLock(HANDLE file, int command, record_locks::LinuxFlock* input_and_output);
// Closes the caller-owned pin after the broker has captured file identity.
// The pointer is cleared only if the pin was closed.
int FileRecordClosed(HANDLE* pin);
// Returns a fresh directory cursor with no access beyond the source handle.
int ReopenDirectory(HANDLE source, HANDLE* result);

}  // namespace gesher::binder_endpoint
