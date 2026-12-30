/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/camera_settings.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::kernel::test {

using util::CameraSettings;
using util::CameraView;

constexpr uint32_t kTerminal = CameraSettings::kCameraTerminal;
constexpr uint32_t kProcessing = CameraSettings::kProcessingUnit;

TEST_CASE("Camera controls keep what they're set to", "[camera_settings]") {
  CameraSettings settings;
  const auto before = settings.GetControl(kProcessing, 0x2, 2);
  REQUIRE(before);
  CHECK(settings.SetControl(kProcessing, 0x2, 2, *before + 5));
  CHECK(settings.GetControl(kProcessing, 0x2, 2) == *before + 5);

  settings.Reset();
  CHECK(settings.GetControl(kProcessing, 0x2, 2) == before);
}

TEST_CASE("Camera controls have to exist and match in size",
          "[camera_settings]") {
  CameraSettings settings;
  CHECK_FALSE(settings.SetControl(kProcessing, 0x2, 4, 1));
  CHECK_FALSE(settings.GetControl(kProcessing, 0x2, 1));
  CHECK_FALSE(settings.SetControl(kProcessing, 0x7F, 2, 1));
  CHECK_FALSE(settings.GetControl(0, 0x2, 2));
}

TEST_CASE("Automatic camera controls can't be set by hand",
          "[camera_settings]") {
  CameraSettings settings;
  SECTION("Exposure") {
    CHECK_FALSE(settings.SetControl(kTerminal, 0x4, 4, 300));
    REQUIRE(settings.SetControl(kTerminal, 0x2, 1, 1));
    CHECK(settings.SetControl(kTerminal, 0x4, 4, 300));
    CHECK(settings.GetControl(kTerminal, 0x4, 4) == 300u);
  }
  SECTION("White balance") {
    CHECK_FALSE(settings.SetControl(kProcessing, 0xA, 2, 5000));
    REQUIRE(settings.SetControl(kProcessing, 0xB, 1, 0));
    CHECK(settings.SetControl(kProcessing, 0xA, 2, 5000));
  }
}

TEST_CASE("The camera view zooms within the sensor", "[camera_settings]") {
  CameraSettings settings;
  // What it shows already, so the mode doesn't matter.
  CHECK(settings.SetView({1, 0, 0}, 0) == X_ERROR_SUCCESS);
  CHECK(settings.SetView({2, 0, 0}, 0) == X_ERROR_INVALID_PARAMETER);
  CHECK(settings.SetView({3, 0, 0}, 240) == X_ERROR_INVALID_PARAMETER);
  CHECK(settings.SetView({1, 2, 0}, 240) == X_ERROR_NOT_SUPPORTED);

  CHECK(settings.SetView({2, -320, 240}, 480) == X_ERROR_SUCCESS);
  CHECK(settings.view() == CameraView{2, -320, 240});
  CHECK(settings.SetView({2, 322, 0}, 480) == X_ERROR_NOT_SUPPORTED);
  CHECK(settings.SetView({2, 1, 0}, 480) == X_ERROR_NOT_SUPPORTED);
  CHECK(settings.SetView({2, 0, -242}, 480) == X_ERROR_NOT_SUPPORTED);

  CHECK(settings.SetView({4, 480, -360}, 240) == X_ERROR_SUCCESS);
  CHECK(settings.SetView({4, 0, 0}, 480) == X_ERROR_NOT_SUPPORTED);
  CHECK(settings.view() == CameraView{4, 480, -360});
}

}  // namespace xe::kernel::test
