/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2023 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <cmath>
#include <optional>
#include <string>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/ui/imgui_host_notification.h"
#include "xenia/ui/imgui_notification.h"

namespace xe {
namespace ui {

ImGuiHostNotification::ImGuiHostNotification(ui::ImGuiDrawer* imgui_drawer,
                                             std::string& title,
                                             std::string& description,
                                             uint8_t user_index,
                                             uint8_t position_id)
    : ImGuiNotification(imgui_drawer, NotificationType::Host, title,
                        description, user_index, position_id) {
  SetCreationTime(Clock::QueryHostUptimeMillis());
  imgui_drawer->AddNotification(this);
}

ImGuiHostNotification::~ImGuiHostNotification() {}

const ImVec2 ImGuiHostNotification::CalculateNotificationSize(ImVec2 text_size,
                                                              float scale) {
  // The global font scale already follows the window size.
  return text_size;
}

void HostNotificationWindow::OnDraw(ImGuiIO& io) {
  if (IsNotificationClosingTime()) {
    delete this;
    return;
  }

  const std::string_view longest_notification_text_line =
      GetTitle().size() > GetDescription().size() ? GetTitle()
                                                  : GetDescription();

  const ImVec2 screen_size = io.DisplaySize;
  const float window_scale =
      std::fminf(screen_size.x / default_drawing_resolution.x,
                 screen_size.y / default_drawing_resolution.y);
  const ImVec2 text_size =
      ImGui::CalcTextSize(longest_notification_text_line.data(),
                          longest_notification_text_line.data() +
                              longest_notification_text_line.size());

  const ImVec2 notification_size =
      CalculateNotificationSize(text_size, window_scale);

  const ImVec2 notification_position = CalculateNotificationScreenPosition(
      screen_size, notification_size, GetPositionId());

  if (std::isnan(notification_position.x) ||
      std::isnan(notification_position.y)) {
    return;
  }

  std::optional<float>& stack_top = GetDrawer()->host_notification_top();
  if (stack_top) {
    ImGui::SetNextWindowPos(
        ImVec2(notification_position.x,
               *stack_top - ImGui::GetStyle().ItemSpacing.y),
        ImGuiCond_Always, ImVec2(0.f, 1.f));
  } else {
    ImGui::SetNextWindowPos(notification_position);
  }

  // Each one needs a window of its own to be shown along with the others.
  const std::string window_name =
      fmt::format("Notification Window##{}", fmt::ptr(this));
  ImGui::Begin(window_name.c_str(), NULL, NOTIFY_TOAST_FLAGS);
  {
    stack_top = ImGui::GetWindowPos().y;
    ImGui::Text("%s", GetTitle().data());
    ImGui::Separator();
    ImGui::Text("%s", GetDescription().data());
  }
  ImGui::End();
}

}  // namespace ui
}  // namespace xe
