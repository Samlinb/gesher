// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once

namespace gesher::network_policy {
struct Grants { bool internet = false, private_network = false, host_loopback = false; };
}
