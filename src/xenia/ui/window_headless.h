/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_WINDOW_HEADLESS_H_
#define XENIA_UI_WINDOW_HEADLESS_H_

#include <memory>

#include "xenia/ui/window.h"

namespace xe {
namespace ui {

// A window with nothing on the host behind it, for running without a display.
// It has no surface, so the presenter keeps the guest output but never paints.
class HeadlessWindow final : public Window {
 public:
  HeadlessWindow(WindowedAppContext& app_context, const std::string_view title,
                 uint32_t desired_logical_width,
                 uint32_t desired_logical_height)
      : Window(app_context, title, desired_logical_width,
               desired_logical_height) {}
  ~HeadlessWindow() override { EnterDestructor(); }

 protected:
  bool OpenImpl() override {
    WindowDestructionReceiver destruction_receiver(this);
    OnActualSizeUpdate(GetDesiredLogicalWidth(), GetDesiredLogicalHeight(),
                       destruction_receiver);
    return true;
  }

  void RequestCloseImpl() override {
    WindowDestructionReceiver destruction_receiver(this);
    OnBeforeClose(destruction_receiver);
    if (destruction_receiver.IsWindowDestroyed()) {
      return;
    }
    OnAfterClose();
  }

  std::unique_ptr<Surface> CreateSurfaceImpl(
      Surface::TypeFlags allowed_types) override {
    return nullptr;
  }

  void RequestPaintImpl() override {}
};

}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_WINDOW_HEADLESS_H_
