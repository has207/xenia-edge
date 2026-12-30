/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/camera_settings.h"

#include <algorithm>

namespace xe {
namespace kernel {
namespace util {

// Camera terminal controls.
constexpr uint32_t kExposureMode = 0x2;
constexpr uint32_t kExposurePriority = 0x3;
constexpr uint32_t kExposureTime = 0x4;
// Processing unit controls.
constexpr uint32_t kBacklightCompensation = 0x1;
constexpr uint32_t kBrightness = 0x2;
constexpr uint32_t kContrast = 0x3;
constexpr uint32_t kGain = 0x4;
constexpr uint32_t kPowerLineFrequency = 0x5;
constexpr uint32_t kHue = 0x6;
constexpr uint32_t kSaturation = 0x7;
constexpr uint32_t kSharpness = 0x8;
constexpr uint32_t kGamma = 0x9;
constexpr uint32_t kWhiteBalance = 0xA;
constexpr uint32_t kAutomaticWhiteBalance = 0xB;

constexpr uint32_t kExposureModeAutomatic = 8;

const std::array<CameraSettings::Control, 17> CameraSettings::kDefaultControls =
    {{
        {kCameraTerminal, kExposureMode, 1, kExposureModeAutomatic},
        {kCameraTerminal, kExposurePriority, 1, 0},
        {kCameraTerminal, kExposureTime, 4, 166},
        {kProcessingUnit, kBacklightCompensation, 2, 0},
        {kProcessingUnit, kBrightness, 2, 128},
        {kProcessingUnit, kContrast, 2, 32},
        {kProcessingUnit, kGain, 2, 0},
        {kProcessingUnit, kPowerLineFrequency, 1, 2},
        {kProcessingUnit, kHue, 2, 0},
        {kProcessingUnit, kSaturation, 2, 53},
        {kProcessingUnit, kSharpness, 2, 0},
        {kProcessingUnit, kGamma, 2, 180},
        {kProcessingUnit, kWhiteBalance, 2, 4000},
        {kProcessingUnit, kAutomaticWhiteBalance, 1, 1},
        {kExtensionUnit, 0x2, 1, 1},
        {kExtensionUnit, 0x3, 1, 0},
        {kExtensionUnit, 0x4, 1, 0},
    }};

CameraSettings::CameraSettings() { Reset(); }

void CameraSettings::Reset() {
  controls_ = kDefaultControls;
  view_ = {};
}

std::optional<uint32_t> CameraSettings::GetControl(uint32_t unit,
                                                   uint32_t control,
                                                   uint32_t size) const {
  const Control* found = Find(unit, control);
  if (!found || found->size != size) {
    return std::nullopt;
  }
  return found->value;
}

bool CameraSettings::SetControl(uint32_t unit, uint32_t control, uint32_t size,
                                uint32_t value) {
  auto* found = const_cast<Control*>(Find(unit, control));
  if (!found || found->size != size) {
    return false;
  }
  if ((unit == kCameraTerminal && control == kExposureTime &&
       Find(unit, kExposureMode)->value == kExposureModeAutomatic) ||
      (unit == kProcessingUnit && control == kWhiteBalance &&
       Find(unit, kAutomaticWhiteBalance)->value == 1)) {
    return false;
  }
  found->value = value;
  return true;
}

X_RESULT CameraSettings::SetView(const CameraView& view,
                                 uint32_t frame_height) {
  if (view == view_) {
    return X_ERROR_SUCCESS;
  }
  if (!frame_height) {
    return X_ERROR_INVALID_PARAMETER;
  }
  if ((view.x | view.y) & 1) {
    return X_ERROR_NOT_SUPPORTED;
  }
  uint32_t max_frame_height;
  switch (view.zoom) {
    case 1:
      max_frame_height = kSensorHeight;
      break;
    case 2:
      max_frame_height = 480;
      break;
    case 4:
      max_frame_height = 240;
      break;
    default:
      return X_ERROR_INVALID_PARAMETER;
  }
  const int32_t max_x = (kSensorWidth - kSensorWidth / view.zoom) / 2;
  const int32_t max_y = (kSensorHeight - kSensorHeight / view.zoom) / 2;
  if (frame_height > max_frame_height || view.x < -max_x || view.x > max_x ||
      view.y < -max_y || view.y > max_y) {
    return X_ERROR_NOT_SUPPORTED;
  }
  view_ = view;
  return X_ERROR_SUCCESS;
}

const CameraSettings::Control* CameraSettings::Find(uint32_t unit,
                                                    uint32_t control) const {
  const auto found = std::ranges::find_if(controls_, [&](const Control& entry) {
    return entry.unit == unit && entry.id == control;
  });
  return found != controls_.end() ? &*found : nullptr;
}

}  // namespace util
}  // namespace kernel
}  // namespace xe
