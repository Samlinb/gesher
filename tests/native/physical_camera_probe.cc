// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Manual Windows hardware check. Never write, display or transmit pixels.
#include "../../compat/devices/camera_mf.h"
#include <cstdio>
#include <string_view>

int main(int argc, char** argv) {
  namespace camera = gesher::devices::camera;
  if (argc != 2 || std::string_view(argv[1]) != "--check-live-camera" || camera::BrokerTestCameraEnabled())
    return 2;
  std::string status;
  const auto devices = camera::EnumerateBrokerDevices(&status);
  std::printf("%s; usable=%zu\n", status.c_str(), devices.size());
  if (devices.empty()) return 3;
  HRESULT error = E_FAIL;
  auto capture = camera::OpenRevocable(devices.front().id, 1280, 720, &error, [] { return true; });
  if (!capture || capture->backend != camera::CaptureBackend::kMfDevice) {
    std::printf("physical open failed: 0x%08lx\n", static_cast<unsigned long>(error));
    return 4;
  }
  std::vector<uint8_t> frame(static_cast<size_t>(capture->width) * capture->height * 3 / 2);
  if (frame.empty()) return 5;
  for (int i = 0; i < 5; ++i) {
    error = capture->Read(frame.data());
    if (error != S_OK) {
      std::printf("read failed: 0x%08lx\n", static_cast<unsigned long>(error));
      return 6;
    }
  }
  std::printf("PASS 5 live frames %dx%d\n", capture->width, capture->height);
  return 0;
}
