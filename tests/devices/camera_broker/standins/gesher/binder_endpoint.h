// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Test-only stand-in for compat/posix/include/gesher/binder_endpoint.h: the camera broker
// host test hands the guest half of brokered_camera.cc a pipe whose other end the test
// serves (the production host half, or a scripted peer).
#pragma once

#include <windows.h>

namespace gesher::binder_endpoint {

HANDLE OpenCamera(bool info_only);

}  // namespace gesher::binder_endpoint
