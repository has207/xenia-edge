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
#include <set>
#include <string>
#include <vector>

#include "xenia/kernel/xam/xam_ui.h"

namespace xe {
namespace kernel {
namespace xam {

class LiveFriends;

namespace ui {

// The guide's friends list: everyone seen on the LAN, with what they're doing,
// their invites and the sessions user |user_index| may join. Others are there
// while an invite from them stands. Any user signed in to Live acts for
// XUSER_INDEX_ANY.
class FriendsUI final : public XamGamepadDialog {
 public:
  FriendsUI(xe::ui::ImGuiDrawer* imgui_drawer,
            xe::hid::InputSystem* input_system, const LiveFriends* friends,
            uint32_t user_index);

  void CloseDialog() { Close(); }

 private:
  void OnDraw(ImGuiIO& io) override;
  const std::string& TitleName(uint32_t title_id);

  const LiveFriends* friends_;
  const uint32_t user_index_;
  const uint64_t window_id_;
  std::map<uint32_t, std::string> title_names_;
};

// Picks who user |user_index| invites to the session they're in from their
// friends and |recipients|, starting with the latter.
class GameInviteUI final : public XamGamepadDialog {
 public:
  GameInviteUI(xe::ui::ImGuiDrawer* imgui_drawer,
               xe::hid::InputSystem* input_system, const LiveFriends* friends,
               uint32_t user_index, std::vector<uint64_t> recipients,
               std::u16string text);

 private:
  void OnDraw(ImGuiIO& io) override;

  const LiveFriends* friends_;
  const uint32_t user_index_;
  const uint64_t window_id_;
  const std::set<uint64_t> recipients_;
  std::set<uint64_t> chosen_;
  const std::u16string text_;
};

}  // namespace ui
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_UI_FRIENDS_UI_H_
