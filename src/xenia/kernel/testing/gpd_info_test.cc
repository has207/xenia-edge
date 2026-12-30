/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <cstdint>
#include <vector>

#include "xenia/kernel/xam/xdbf/gpd_info.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::kernel::xam::test {

TEST_CASE("A GPD holds any number of free spaces", "[gpd]") {
  constexpr uint32_t kTitleId = 0x12345678;
  constexpr uint32_t kCount = 1100;
  GpdInfo gpd(kTitleId);
  const std::vector<uint8_t> other(16, 0xAB);
  gpd.UpsertImage(2, other);
  // Growing it leaves a space too small for the next one every time.
  std::vector<uint8_t> image(32);
  for (uint32_t i = 0; i < kCount; ++i) {
    image.push_back(uint8_t(i));
    gpd.UpsertImage(1, image);
  }

  const GpdInfo loaded(kTitleId, gpd.Serialize());
  REQUIRE(loaded.IsValid());
  CHECK(std::ranges::equal(loaded.GetImage(1), image));
  CHECK(std::ranges::equal(loaded.GetImage(2), other));
  CHECK(loaded.Serialize() == gpd.Serialize());
}

}  // namespace xe::kernel::xam::test
