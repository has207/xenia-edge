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
#include <functional>
#include <span>
#include <utility>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/string.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/live_friends.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/user_tracker.h"
#include "xenia/kernel/xam/xam_live.h"
#include "xenia/kernel/xam/xam_state.h"

namespace xe {
namespace kernel {
namespace xam {
namespace ui {

namespace {

const ImVec4 kXboxGreen(0.063f, 0.486f, 0.063f, 1.0f);
const ImVec4 kGrey(0.45f, 0.45f, 0.45f, 1.0f);

// Styled like the other guide pages.
void PushGuideStyle() {
  const ImVec4 light_green(0.8f, 0.92f, 0.8f, 1.0f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.7f, 0.7f, 0.7f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_TitleBg, kXboxGreen);
  ImGui::PushStyleColor(ImGuiCol_TitleBgActive, kXboxGreen);
  ImGui::PushStyleColor(ImGuiCol_Header, light_green);
  ImGui::PushStyleColor(ImGuiCol_HeaderHovered, light_green);
  ImGui::PushStyleColor(ImGuiCol_HeaderActive, light_green);
  ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.9f, 0.9f, 0.9f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, light_green);
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, light_green);
  ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.9f, 0.9f, 0.9f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_CheckMark, kXboxGreen);
  ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(0.8f, 0.8f, 0.8f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarBg,
                        ImVec4(0.95f, 0.95f, 0.95f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.7f, 0.7f, 0.7f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, kXboxGreen);
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, kXboxGreen);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 12));
}

void PopGuideStyle() {
  ImGui::PopStyleVar(2);
  ImGui::PopStyleColor(18);
}

// Centered at a fixed width, as tall as it needs up to a limit.
void PlaceGuidePage() {
  const ImVec2 window_size = ImGui::GetMainViewport()->Size;
  ImGui::SetNextWindowPos(ImVec2(window_size.x * 0.5f, window_size.y * 0.5f),
                          ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSizeConstraints(ImVec2(480, 160), ImVec2(480, 500));
}

// The user a guide page acts for: |user_index| when signed in to Live, else
// the first user who is.
uint32_t GuideUser(uint32_t user_index) {
  auto* state = kernel_state();
  if (!state) {
    return XUserIndexNone;
  }
  const auto live = [&](uint32_t i) {
    const auto* profile = state->xam_state()->GetUserProfile(i);
    return profile && profile->IsLiveEnabled();
  };
  if (user_index < XUserMaxUserCount && live(user_index)) {
    return user_index;
  }
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    if (live(i)) {
      return i;
    }
  }
  return XUserIndexNone;
}

}  // namespace

FriendsUI::FriendsUI(xe::ui::ImGuiDrawer* imgui_drawer,
                     xe::hid::InputSystem* input_system,
                     const LiveFriends* friends, uint32_t user_index)
    : XamGamepadDialog(imgui_drawer, input_system),
      friends_(friends),
      user_index_(user_index),
      window_id_(GetWindowId()) {}

// The game as this console knows it: the one running or one a signed-in user
// played, else its ID.
const std::string& FriendsUI::TitleName(uint32_t title_id) {
  auto [found, added] = title_names_.try_emplace(title_id);
  if (!added) {
    return found->second;
  }
  std::string name;
  if (auto* state = kernel_state()) {
    if (title_id == state->emulator()->game_title_id()) {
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
  auto* state = kernel_state();
  const uint32_t title_id = state ? state->title_id() : 0;
  const uint32_t game_title_id = state ? state->emulator()->game_title_id() : 0;
  auto friends = friends_->Everyone(title_id);
  std::erase_if(friends,
                [](const LiveFriend& entry) { return !entry.listed(); });
  const uint32_t user = GuideUser(user_index_);
  const auto inviting =
      user != XUserIndexNone ? InvitingSession(state, user) : std::nullopt;

  PlaceGuidePage();
  PushGuideStyle();
  bool open = true;
  // Done once the page is drawn, which an answer or join closes.
  std::function<bool()> act;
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
      const uint64_t xuid = entry.xuid;
      ImGui::PushID(static_cast<int>(i));
      if (i) {
        ImGui::Separator();
      }
      // Focusable so the gamepad can scroll through the list.
      ImGui::Selectable(entry.gamertag.c_str());
      ImGui::Indent();
      if (!online) {
        ImGui::TextColored(kGrey, "Offline");
      } else {
        ImGui::TextColored(kXboxGreen, "%s",
                           TitleName(entry.game_title_id).c_str());
        if (entry.state & (kFriendJoinable | kFriendJoinableFriendsOnly)) {
          ImGui::SameLine();
          ImGui::TextColored(kGrey, "Joinable");
        }
        if (!entry.rich_presence.empty()) {
          ImGui::TextWrapped("%s", xe::to_utf8(entry.rich_presence).c_str());
        }
      }
      if (entry.state & kFriendSentInvite) {
        ImGui::TextColored(kGrey, "Invite sent");
      } else if (entry.state & kFriendInviteAccepted) {
        ImGui::TextColored(kGrey, "Accepted your invite");
      } else if (entry.state & kFriendInviteRejected) {
        ImGui::TextColored(kGrey, "Declined your invite");
      }
      ImGui::BeginDisabled(user == XUserIndexNone);
      // A friend's buttons share a line.
      bool buttons = false;
      const auto button = [&](const char* label) {
        if (buttons) {
          ImGui::SameLine();
        }
        buttons = true;
        return ImGui::Button(label);
      };
      if (entry.state & kFriendReceivedInvite) {
        ImGui::TextColored(kXboxGreen, "Invited you to play %s",
                           TitleName(entry.invite_game_title_id).c_str());
        if (!entry.invite_text.empty()) {
          ImGui::TextWrapped("%s", xe::to_utf8(entry.invite_text).c_str());
        }
        if (button("Accept")) {
          act = [state, user, xuid]() {
            return AnswerInvite(state, user, xuid, true);
          };
        }
        if (button("Decline")) {
          act = [state, user, xuid]() {
            AnswerInvite(state, user, xuid, false);
            return false;
          };
        }
      } else if (online &&
                 entry.state & (kFriendJoinable | kFriendJoinableFriendsOnly) &&
                 entry.game_title_id == game_title_id &&
                 !entry.session_info.empty()) {
        if (button("Join")) {
          act = [state, user, xuid]() { return JoinFriend(state, user, xuid); };
        }
      }
      // Not again while an invite stands, nor to someone already there.
      if (online && inviting && entry.session != *inviting &&
          !(entry.state & (kFriendSentInvite | kFriendInviteAccepted)) &&
          button("Invite")) {
        act = [state, user, xuid]() {
          SendInvites(state, user, std::span(&xuid, 1), {});
          return false;
        };
      }
      ImGui::EndDisabled();
      ImGui::Unindent();
      ImGui::PopID();
    }
  }
  ImGui::End();
  PopGuideStyle();
  if (!open || (act && act())) {
    Close();
  }
}

GameInviteUI::GameInviteUI(xe::ui::ImGuiDrawer* imgui_drawer,
                           xe::hid::InputSystem* input_system,
                           const LiveFriends* friends, uint32_t user_index,
                           std::vector<uint64_t> recipients,
                           std::u16string text)
    : XamGamepadDialog(imgui_drawer, input_system),
      friends_(friends),
      user_index_(user_index),
      window_id_(GetWindowId()),
      recipients_(recipients.begin(), recipients.end()),
      chosen_(recipients_),
      text_(std::move(text)) {}

void GameInviteUI::OnDraw(ImGuiIO& io) {
  if (ImGui::IsKeyPressed(ImGuiKey_Escape) || ShouldCloseFromGamepad()) {
    Close();
    return;
  }
  auto* state = kernel_state();
  auto friends = friends_->Everyone(state ? state->title_id() : 0);
  std::erase_if(friends, [this](const LiveFriend& entry) {
    return !(entry.state & kFriendOnline) ||
           !(entry.is_friend || recipients_.contains(entry.xuid));
  });

  PlaceGuidePage();
  PushGuideStyle();
  bool open = true;
  bool send = false;
  const std::string window_name =
      fmt::format("Invite Friends###{}", window_id_);
  const bool shown =
      ImGui::Begin(window_name.c_str(), &open, ImGuiWindowFlags_NoCollapse);
  if (shown && open) {
    if (!text_.empty()) {
      ImGui::TextWrapped("%s", xe::to_utf8(text_).c_str());
      ImGui::Separator();
    }
    if (friends.empty()) {
      ImGui::TextWrapped("Nobody on the LAN can be invited right now.");
    }
    for (const auto& entry : friends) {
      bool chosen = chosen_.contains(entry.xuid);
      if (ImGui::Checkbox(entry.gamertag.c_str(), &chosen)) {
        if (chosen) {
          chosen_.insert(entry.xuid);
        } else {
          chosen_.erase(entry.xuid);
        }
      }
    }
    ImGui::Separator();
    ImGui::BeginDisabled(std::ranges::none_of(friends, [&](const auto& entry) {
      return chosen_.contains(entry.xuid);
    }));
    send = ImGui::Button("Send Invites");
    ImGui::EndDisabled();
  }
  ImGui::End();
  PopGuideStyle();
  if (send && state) {
    // Only those still there to get it.
    std::vector<uint64_t> xuids;
    for (const auto& entry : friends) {
      if (chosen_.contains(entry.xuid)) {
        xuids.push_back(entry.xuid);
      }
    }
    SendInvites(state, GuideUser(user_index_), xuids, text_);
  }
  if (!open || send) {
    Close();
  }
}

}  // namespace ui
}  // namespace xam
}  // namespace kernel
}  // namespace xe
