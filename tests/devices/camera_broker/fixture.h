// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// What the camera broker host test shares between its three translation units: the guest
// half of compat/devices/brokered_camera.cc (guest_side.cc), its host half
// (host_side.cc, GESHER_CAMERA_BROKER_HOST) and the test itself.
#pragma once

#include "../../../compat/devices/camera_mf.h"

#include <functional>
#include <string>
#include <vector>

namespace camera_broker_test {

namespace camera = gesher::devices::camera;

// The guest's view of the broker: a pipe end per OpenCamera call (set by each case).
inline std::function<HANDLE(bool info_only)> connect_guest;

// The host's view of Windows: its devices and the capture an open request gets.
inline std::vector<camera::Device> host_devices;
inline std::function<std::unique_ptr<camera::Capture>(const std::string& id, int width,
                                                      int height, HRESULT* hr)> open_host_capture;
inline bool host_test_camera_enabled = false;

// The production guest's device list read once, without ListBrokered's per-process cache.
std::vector<camera::Device> ReadBrokeredList(std::string* status);

}  // namespace camera_broker_test
