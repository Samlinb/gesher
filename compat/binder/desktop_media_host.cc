// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// A closed WTS-user host. Only media bytes, policy replies and read-only volume
// state cross this boundary: no private process or token handle is inherited.
#include "desktop_media_wire.h"
#include "../devices/brokered_camera.h"
#include "../media/audio/brokered_audio.h"
#include "../media/audio/shared_state.h"
#include <gesher/binder_bootstrap.h>
#include <cwchar>
#include <mutex>
int wmain(int argc, wchar_t** argv) {
  using namespace gesher::binder::desktop_media_wire;
  if (argc != 5) return ERROR_INVALID_PARAMETER;
  const auto number = [](const wchar_t* text, unsigned long* result) {
    wchar_t* end = nullptr; *result = std::wcstoul(text, &end, 10);
    return *text && end && !*end;
  };
  unsigned long kind = 0, info = 0, owner = 0;
  if (!number(argv[1], &kind) || kind < 1 || kind > 3 || !number(argv[2], &info) || info > 1 ||
      !number(argv[3], &owner) || std::wcslen(argv[4]) > 120) return ERROR_INVALID_PARAMETER;
  HANDLE data = GetStdHandle(STD_INPUT_HANDLE), policy = GetStdHandle(STD_OUTPUT_HANDLE);
  if (GetFileType(data) != FILE_TYPE_PIPE || GetFileType(policy) != FILE_TYPE_PIPE) return ERROR_INVALID_HANDLE;
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(policy, &mode, nullptr, nullptr)) return GetLastError();
  std::mutex policy_mutex;
  const auto exchange = [&](Policy request) {
    std::lock_guard guard(policy_mutex);
    uint32_t allowed = 0;
    const auto deadline = GetTickCount64() + 1500;
    return gesher::binder_bootstrap::Transfer(policy, &request, sizeof(request), true, deadline) &&
        gesher::binder_bootstrap::Transfer(policy, &allowed, sizeof(allowed), false, deadline) && allowed == 1;
  };
  const auto check = [&](Check query, gesher::capture_policy::Attribution attribution = {}) {
    Policy request; request.check = query; request.attribution = attribution; return exchange(request);
  };
  const auto live = [&] { return check(Check::kLive); };
  if (!live()) return ERROR_ACCESS_DENIED;
  if (kind == 1) {
    gesher::devices::camera::ServeBrokeredCamera(data, info != 0, live,
        [&](const auto& attribution) { return check(Check::kCameraStart, attribution); },
        [&] { return check(Check::kCameraCheck); }, [&] { return check(Check::kCameraFinish); }, true);
    check(Check::kCameraFinish);
  } else if (kind == 2) {
    gesher::media::ServeBrokeredCapture(data, info != 0, live, [&] { return check(Check::kMicrophone); });
  } else {
    HANDLE controls = GetStdHandle(STD_ERROR_HANDLE);
    auto* view = static_cast<gesher::audio_state::DeviceState*>(
        MapViewOfFile(controls, FILE_MAP_READ, 0, 0, sizeof(gesher::audio_state::DeviceState)));
    if (!view) return GetLastError();
    gesher::media::UseBrokerAudioControls(view, false);
    gesher::media::SetBrokerVolumeFeedback([&](int stream, float volume, bool muted) {
      Policy request; request.check = Check::kSessionVolume;
      request.stream = stream; request.volume = volume; request.muted = muted;
      exchange(request);
    });
    const std::wstring label(argv[4]);
    gesher::media::ServeBrokeredAudio(data, std::u16string(label.begin(), label.end()), owner, live);
    gesher::media::SetBrokerVolumeFeedback({});
    UnmapViewOfFile(view);
  }
  CloseHandle(data); CloseHandle(policy);
  return 0;
}
