// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// The guest half of the production camera broker (an AppContainer app's side), unchanged.
#include "fixture.h"

#include "../../../compat/devices/brokered_camera.cc"

HANDLE gesher::binder_endpoint::OpenCamera(bool info_only) {
  return camera_broker_test::connect_guest(info_only);
}

std::vector<gesher::devices::camera::Device> camera_broker_test::ReadBrokeredList(
    std::string* status) {
  return gesher::devices::camera::GetBrokeredDevices(status);
}
