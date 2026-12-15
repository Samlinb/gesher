// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// The host half of the production camera broker (binderd's and the desktop media host's
// side), unchanged; Media Foundation is replaced by the test's devices and captures.
#define GESHER_CAMERA_BROKER_HOST 1
#include "fixture.h"

#include "../../../compat/devices/brokered_camera.cc"

namespace gesher::devices::camera {

bool BrokerTestCameraEnabled() { return camera_broker_test::host_test_camera_enabled; }

std::vector<Device> EnumerateBrokerDevices(std::string* status) {
  *status = "test devices";
  return camera_broker_test::host_devices;
}

std::unique_ptr<Capture> OpenRevocable(const std::string& id, int width, int height, HRESULT* hr,
                                       std::function<bool()> admitted) {
  if (!admitted()) {
    *hr = E_ACCESSDENIED;
    return nullptr;
  }
  return camera_broker_test::open_host_capture(id, width, height, hr);
}

}  // namespace gesher::devices::camera
