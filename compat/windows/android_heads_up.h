/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <string>
#include <vector>

namespace gesher {
namespace windows {

// Owned UTF-16 copies: the notification dispatcher outlives the JNI call.
struct HeadsUpAction {
  std::u16string label;
  std::u16string arguments;
};

struct HeadsUpRequest {
  std::u16string app_id;
  std::u16string tag;
  std::u16string group;
  std::u16string app_label;
  std::u16string title;
  std::u16string text;
  std::u16string icon_path;
  std::u16string launch_arguments;
  std::vector<HeadsUpAction> actions;
  bool high_priority = false;
  // Refresh an existing surface/queued item without starting another alert.
  bool update_only = false;
};

bool AndroidHeadsUpEnabled();
long ShowAndroidHeadsUp(const HeadsUpRequest& request);
void DismissAndroidHeadsUp(const std::u16string& app, const std::u16string& tag,
                          const std::u16string& group);
void ClearAndroidHeadsUps(const std::u16string& app);

}  // namespace windows
}  // namespace gesher
