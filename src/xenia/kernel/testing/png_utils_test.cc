/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/png_utils.h"

#include <cstdint>
#include <vector>

#include "third_party/catch/include/catch.hpp"

namespace xe {
namespace test {

TEST_CASE("PNG round trip", "[png]") {
  constexpr uint32_t kWidth = 3;
  constexpr uint32_t kHeight = 2;
  std::vector<uint8_t> pixels;
  for (uint8_t i = 0; i < kWidth * kHeight; ++i) {
    pixels.insert(pixels.end(),
                  {i, uint8_t(100 + i), uint8_t(200 + i), uint8_t(i * 50)});
  }

  SECTION("with alpha") {
    const auto png = EncodePng(pixels, kWidth, kHeight, 4);
    const auto image = DecodeImage(png);
    REQUIRE(image);
    REQUIRE(image->width == kWidth);
    REQUIRE(image->height == kHeight);
    REQUIRE(image->pixels == pixels);
    REQUIRE(DecodeImage(png, kWidth));
    REQUIRE_FALSE(DecodeImage(png, kWidth - 1));
  }
  SECTION("without alpha") {
    const auto image =
        DecodeImage(EncodePng(pixels, kWidth * 2 / 3, kHeight, 3));
    REQUIRE(image);
    REQUIRE(image->pixels == std::vector<uint8_t>{0, 100, 200, 255, 0, 1, 101,
                                                  255, 201, 50, 2, 255, 102,
                                                  202, 100, 255});
  }
  SECTION("damaged") {
    auto png = EncodePng(pixels, kWidth, kHeight, 4);
    REQUIRE_FALSE(DecodeImage({png.data(), png.size() / 2}));
    png[0] = 0;
    REQUIRE_FALSE(DecodeImage(png));
    REQUIRE_FALSE(DecodeImage({}));
  }
}

}  // namespace test
}  // namespace xe
