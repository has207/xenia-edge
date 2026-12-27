/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_IMGUI_DRAWER_H_
#define XENIA_UI_IMGUI_DRAWER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

#include "third_party/imgui/imgui.h"
#include "xenia/hid/input_system.h"
#include "xenia/ui/immediate_drawer.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/window.h"
#include "xenia/ui/window_listener.h"

struct ImDrawData;
struct ImGuiContext;
struct ImGuiIO;
enum ImGuiKey : int;

namespace xe {
namespace ui {

class ImGuiDialog;
class ImGuiNotification;
class Window;

using IconsData = std::map<uint32_t, std::span<const uint8_t>>;

constexpr ImVec2 default_image_icon_size = ImVec2(64.f, 64.f);

class ImGuiDrawer : public WindowInputListener, public UIDrawer {
 public:
  ImGuiDrawer(Window* window, size_t z_order);
  ~ImGuiDrawer();

  ImGuiIO& GetIO();

  void AddDialog(ImGuiDialog* dialog);
  void RemoveDialog(ImGuiDialog* dialog);

  void AddNotification(ImGuiNotification* notification);
  void RemoveNotification(ImGuiNotification* notification);

  // SetPresenter may be called from the destructor.
  void SetPresenter(Presenter* new_presenter);
  void SetImmediateDrawer(ImmediateDrawer* new_immediate_drawer);
  void SetPresenterAndImmediateDrawer(Presenter* new_presenter,
                                      ImmediateDrawer* new_immediate_drawer) {
    SetPresenter(new_presenter);
    SetImmediateDrawer(new_immediate_drawer);
  }

  void Draw(UIDrawContext& ui_draw_context) override;

  // Destroys every dialog, which wakes anyone waiting on one.
  void ClearDialogs();
  // Drops every queued notification.
  void ClearNotifications();
  void EnableNotifications(bool enable) { are_notifications_enabled_ = enable; }
  // The top of the last host notification drawn in this frame, which the next
  // one goes above.
  std::optional<float>& host_notification_top() {
    return host_notification_top_;
  }

  std::unique_ptr<ImmediateTexture> LoadImGuiIcon(
      std::span<const uint8_t> data);
  std::map<uint32_t, std::unique_ptr<ImmediateTexture>> LoadIcons(
      IconsData data);

  ImmediateTexture* GetNotificationIcon(uint8_t user_index) {
    if (user_index >= notification_icon_textures_.size()) {
      user_index = 0;
    }
    return notification_icon_textures_.at(user_index).get();
  }

  ImmediateTexture* GetLockedAchievementIcon() {
    return locked_achievement_icon_.get();
  }

  // For PushFont(nullptr, size). style.FontSizeBase changes with each PushFont.
  float GetFontSize() const { return font_size_; }
  float GetTitleFontSize() const { return font_size_ + kTitleFontSizeIncrease; }

  bool HasOpenDialogs() const { return !dialogs_.empty(); }
  void LoadInputSystem(hid::InputSystem* input_system);

  // Post a callback to be executed after the current frame completes
  void PostDeferredCallback(std::function<void()> callback);

 protected:
  void OnKeyDown(KeyEvent& e) override;
  void OnKeyUp(KeyEvent& e) override;
  void OnKeyChar(KeyEvent& e) override;
  void OnMouseDown(MouseEvent& e) override;
  void OnMouseMove(MouseEvent& e) override;
  void OnMouseUp(MouseEvent& e) override;
  void OnMouseWheel(MouseEvent& e) override;
  void OnTouchEvent(TouchEvent& e) override;
  // For now, no need for OnDpiChanged because redrawing is done continuously.

 private:
  static constexpr float kTitleFontSizeIncrease = 6.0f;

  void Initialize();
  void InitializeFonts(const float font_size);
  bool LoadCustomFont(ImGuiIO& io, ImFontConfig& font_config, float font_size);
  bool LoadWindowsFont(ImGuiIO& io, ImFontConfig& font_config, float font_size);
  bool LoadJapaneseFont(ImGuiIO& io, float font_size);

  void SetupNotificationTextures();
  void UpdateTexture(ImTextureData* texture);
  void DestroyTextures();

  void RenderDrawLists(ImDrawData* data, UIDrawContext& ui_draw_context);

  void ClearInput();
  void OnKey(KeyEvent& e, bool is_down);
  void UpdateMousePosition(float x, float y);
  void SwitchToPhysicalMouseAndUpdateMousePosition(const MouseEvent& e);

  bool IsDrawingDialogs() const { return dialog_loop_next_index_ != SIZE_MAX; }
  bool HasAnythingToDraw() const {
    return !dialogs_.empty() || !notifications_.empty();
  }
  void ResetFrameTimeIfIdle();
  void DetachIfLastWindowRemoved();
  void UpdateGamepads();

  std::optional<ImGuiKey> VirtualKeyToImGuiKey(VirtualKey vkey);

  Window* window_;
  size_t z_order_;

  ImGuiContext* internal_state_ = nullptr;
  hid::InputSystem* input_system_ = nullptr;

  // All currently-attached dialogs that get drawn.
  std::vector<ImGuiDialog*> dialogs_;

  // All queued notifications, oldest first. Guest ones are presented one at a
  // time, host ones all at once.
  std::vector<ImGuiNotification*> notifications_;
  std::optional<float> host_notification_top_;
  // Using an index, not an iterator, because after the erasure, the adjustment
  // must be done for the vector element indices that would be in the iterator
  // range that would be invalidated.
  // SIZE_MAX if not currently in the dialog loop.
  size_t dialog_loop_next_index_ = SIZE_MAX;

  // Attached while dialogs are shown.
  bool is_input_listener_added_ = false;

  Presenter* presenter_ = nullptr;

  ImmediateDrawer* immediate_drawer_ = nullptr;
  // Resources specific to an immediate drawer - must be destroyed before
  // detaching the presenter.
  std::unique_ptr<ImmediateTexture> locked_achievement_icon_;

  std::vector<std::unique_ptr<ImmediateTexture>> notification_icon_textures_;

  // If there's an active pointer, the ImGui mouse is controlled by this touch.
  // If it's TouchEvent::kPointerIDNone, the ImGui mouse is controlled by the
  // mouse.
  uint32_t touch_pointer_id_ = TouchEvent::kPointerIDNone;
  // Whether after the next frame (since the mouse up event needs to be handled
  // with the correct mouse position still), the ImGui mouse position should be
  // reset (for instance, after releasing a touch), so it's not hovering over
  // anything.
  bool reset_mouse_position_after_next_frame_ = false;

  uint32_t mouse_buttons_held_ = 0;
  // Keys pressed while attached.
  std::unordered_set<VirtualKey> keys_down_;
  // Gamepad buttons already held when the first dialog opened, which aren't
  // presses until released. Taken on the next poll after that.
  uint16_t gamepad_buttons_held_ = 0;
  bool gamepad_buttons_held_pending_ = true;

  // Dialogs force the cursor visible since it auto-hides during gameplay
  Window::CursorVisibility cursor_visibility_before_dialogs_ =
      Window::CursorVisibility::kVisible;
  bool cursor_visibility_overridden_ = false;

  double frame_time_tick_frequency_;
  uint64_t last_frame_time_ticks_;

  bool are_notifications_enabled_ = true;

  float font_size_ = 0.0f;

  // Store original style for proper scaling (ScaleAllSizes is cumulative)
  ImGuiStyle base_style_;
  bool base_style_initialized_ = false;
  float last_combined_scale_ = 0.f;
};

}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_IMGUI_DRAWER_H_
