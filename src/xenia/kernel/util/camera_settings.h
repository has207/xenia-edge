/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_UTIL_CAMERA_SETTINGS_H_
#define XENIA_KERNEL_UTIL_CAMERA_SETTINGS_H_

#include <array>
#include <cstdint>
#include <optional>

#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace util {

// What part of its sensor the camera captures.
struct CameraView {
  // 1, 2 or 4.
  uint32_t zoom = 1;
  // Of the center, in sensor pixels left and up from the sensor's center.
  int32_t x = 0;
  int32_t y = 0;

  bool operator==(const CameraView&) const = default;
};

// The USB video class controls and the view of the Xbox Live Vision camera.
class CameraSettings {
 public:
  static constexpr uint32_t kSensorWidth = 1280;
  static constexpr uint32_t kSensorHeight = 960;

  static constexpr uint32_t kCameraTerminal = 1;
  static constexpr uint32_t kProcessingUnit = 2;
  static constexpr uint32_t kExtensionUnit = 3;

  CameraSettings();

  // Back to what the camera powers on with.
  void Reset();

  // Nothing or false if the camera doesn't have the control in that size, or if
  // it's one the camera adjusts itself now.
  std::optional<uint32_t> GetControl(uint32_t unit, uint32_t control,
                                     uint32_t size) const;
  bool SetControl(uint32_t unit, uint32_t control, uint32_t size,
                  uint32_t value);

  const CameraView& view() const { return view_; }
  void ResetView() { view_ = {}; }
  // |frame_height| is zero without a capture mode.
  X_RESULT SetView(const CameraView& view, uint32_t frame_height);

 private:
  struct Control {
    uint32_t unit;
    uint32_t id;
    uint32_t size;
    uint32_t value;
  };
  static const std::array<Control, 17> kDefaultControls;

  const Control* Find(uint32_t unit, uint32_t control) const;

  std::array<Control, 17> controls_;
  CameraView view_;
};

}  // namespace util
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_UTIL_CAMERA_SETTINGS_H_
