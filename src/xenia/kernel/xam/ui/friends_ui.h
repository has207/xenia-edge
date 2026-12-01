/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_UI_FRIENDS_UI_H_
#define XENIA_KERNEL_XAM_UI_FRIENDS_UI_H_

#include <cstdint>
#include <map>
#include <string>

#include "xenia/kernel/xam/xam_ui.h"

namespace xe {
namespace kernel {
namespace xam {

class LiveFriends;

namespace ui {

// The guide's friends list: everyone seen on the LAN, with what they're doing.
class FriendsUI final : public XamGamepadDialog {
 public:
  FriendsUI(xe::ui::ImGuiDrawer* imgui_drawer,
            xe::hid::InputSystem* input_system, const LiveFriends* friends);

  void CloseDialog() { Close(); }

 private:
  void OnDraw(ImGuiIO& io) override;
  const std::string& TitleName(uint32_t title_id);

  const LiveFriends* friends_;
  const uint64_t window_id_;
  std::map<uint32_t, std::string> title_names_;
};

}  // namespace ui
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_UI_FRIENDS_UI_H_
