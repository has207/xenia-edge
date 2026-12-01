/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/ui/friends_ui.h"

#include <algorithm>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/string.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/live_friends.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/user_tracker.h"
#include "xenia/kernel/xam/xam_state.h"

namespace xe {
namespace kernel {
namespace xam {
namespace ui {

FriendsUI::FriendsUI(xe::ui::ImGuiDrawer* imgui_drawer,
                     xe::hid::InputSystem* input_system,
                     const LiveFriends* friends)
    : XamGamepadDialog(imgui_drawer, input_system),
      friends_(friends),
      window_id_(GetWindowId()) {}

// The title as this console knows it: the one running or one a signed-in
// user played, else its ID.
const std::string& FriendsUI::TitleName(uint32_t title_id) {
  auto [found, added] = title_names_.try_emplace(title_id);
  if (!added) {
    return found->second;
  }
  std::string name;
  if (auto* state = kernel_state()) {
    if (title_id == state->title_id()) {
      name = state->emulator()->title_name();
    }
    for (uint32_t i = 0; name.empty() && i < XUserMaxUserCount; ++i) {
      const auto* profile = state->xam_state()->GetUserProfile(i);
      if (!profile) {
        continue;
      }
      if (const auto info =
              state->xam_state()->user_tracker()->GetUserTitleInfo(
                  profile->xuid(), title_id)) {
        name = xe::to_utf8(info->title_name);
        name.erase(std::ranges::remove(name, '\0').begin(), name.end());
      }
    }
  }
  found->second = name.empty() ? fmt::format("{:08X}", title_id) : name;
  return found->second;
}

void FriendsUI::OnDraw(ImGuiIO& io) {
  if (ImGui::IsKeyPressed(ImGuiKey_Escape) || ShouldCloseFromGamepad()) {
    Close();
    return;
  }
  const auto* state = kernel_state();
  const auto friends = friends_->List(state ? state->title_id() : 0);

  const ImVec2 window_size = ImGui::GetMainViewport()->Size;
  ImGui::SetNextWindowPos(ImVec2(window_size.x * 0.5f, window_size.y * 0.5f),
                          ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSizeConstraints(ImVec2(480, 160), ImVec2(480, 500));

  // Styled like the other guide pages.
  const ImVec4 xbox_green(0.063f, 0.486f, 0.063f, 1.0f);
  const ImVec4 grey(0.45f, 0.45f, 0.45f, 1.0f);
  const ImVec4 light_green(0.8f, 0.92f, 0.8f, 1.0f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.7f, 0.7f, 0.7f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_TitleBg, xbox_green);
  ImGui::PushStyleColor(ImGuiCol_TitleBgActive, xbox_green);
  ImGui::PushStyleColor(ImGuiCol_Header, light_green);
  ImGui::PushStyleColor(ImGuiCol_HeaderHovered, light_green);
  ImGui::PushStyleColor(ImGuiCol_HeaderActive, light_green);
  ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(0.8f, 0.8f, 0.8f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarBg,
                        ImVec4(0.95f, 0.95f, 0.95f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.7f, 0.7f, 0.7f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, xbox_green);
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, xbox_green);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 12));

  bool open = true;
  const std::string window_name = fmt::format("Friends###{}", window_id_);
  const bool shown =
      ImGui::Begin(window_name.c_str(), &open, ImGuiWindowFlags_NoCollapse);
  if (shown && open) {
    if (friends.empty()) {
      ImGui::TextWrapped(
          "No friends yet. Players on the LAN show up here once they sign in "
          "to a Live-enabled profile.");
    }
    for (size_t i = 0; i < friends.size(); ++i) {
      const auto& entry = friends[i];
      const bool online = entry.state & kFriendOnline;
      ImGui::PushID(static_cast<int>(i));
      if (i) {
        ImGui::Separator();
      }
      // Focusable so the gamepad can scroll through the list.
      ImGui::Selectable(entry.gamertag.c_str());
      ImGui::Indent();
      if (!online) {
        ImGui::TextColored(grey, "Offline");
      } else {
        ImGui::TextColored(xbox_green, "%s", TitleName(entry.title_id).c_str());
        if (entry.state & (kFriendJoinable | kFriendJoinableFriendsOnly)) {
          ImGui::SameLine();
          ImGui::TextColored(grey, "Joinable");
        }
        if (!entry.rich_presence.empty()) {
          ImGui::TextWrapped("%s", xe::to_utf8(entry.rich_presence).c_str());
        }
      }
      ImGui::Unindent();
      ImGui::PopID();
    }
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
  ImGui::PopStyleColor(13);
  if (!open) {
    Close();
  }
}

}  // namespace ui
}  // namespace xam
}  // namespace kernel
}  // namespace xe
