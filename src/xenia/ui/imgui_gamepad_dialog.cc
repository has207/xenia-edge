/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/ui/imgui_gamepad_dialog.h"

#include <algorithm>
#include <cmath>

#include "third_party/imgui/imgui.h"
#include "third_party/imgui/imgui_internal.h"
#include "xenia/hid/input_system.h"

namespace xe {
namespace ui {

ImGuiGamepadDialog::ImGuiGamepadDialog(ImGuiDrawer* drawer,
                                       hid::InputSystem* input_system,
                                       bool block_input)
    : ImGuiDialog(drawer), input_system_(input_system) {
  if (input_system_ && block_input) {
    input_system_->AddUIInputBlocker();
    blocking_input_ = true;
  }
}

ImGuiGamepadDialog::~ImGuiGamepadDialog() {
  if (input_system_ && blocking_input_) {
    input_system_->RemoveUIInputBlocker();
  }
}

// Steps Left and Right move the last slider by. ImGui moves an active one.
static int GetFocusedSliderSteps() {
  if (!ImGui::IsItemFocused() || ImGui::IsItemActive()) {
    return 0;
  }
  // Keeps them from also moving the focus.
  for (ImGuiKey key : {ImGuiKey_LeftArrow, ImGuiKey_RightArrow,
                       ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight}) {
    ImGui::SetKeyOwner(key, ImGui::GetItemID());
  }
  return static_cast<int>(ImGui::GetNavTweakPressedAmount(ImGuiAxis_X));
}

bool ImGuiGamepadDialog::SliderInt(const char* label, int* value, int min,
                                   int max, const char* format) {
  bool changed = ImGui::SliderInt(label, value, min, max, format);
  if (const int steps = GetFocusedSliderSteps()) {
    const int moved = std::clamp(*value + steps, min, max);
    changed |= moved != *value;
    *value = moved;
  }
  return changed;
}

bool ImGuiGamepadDialog::SliderFloat(const char* label, float* value, float min,
                                     float max) {
  bool changed = ImGui::SliderFloat(label, value, min, max, "%.2f");
  if (const int steps = GetFocusedSliderSteps()) {
    // A hundredth of the range, as ImGui does, rounded to what's shown.
    const float moved =
        std::round((*value + steps * (max - min) / 100.0f) * 100.0f) / 100.0f;
    const float clamped = std::clamp(moved, min, max);
    changed |= clamped != *value;
    *value = clamped;
  }
  return changed;
}

}  // namespace ui
}  // namespace xe
