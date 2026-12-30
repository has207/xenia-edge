/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <string>

#include "xenia/kernel/xam/message_format.h"

#include "third_party/catch/include/catch.hpp"

namespace {

using xe::kernel::xam::ParseMessageFormat;

TEST_CASE("Message formats", "[message_format]") {
  SECTION("take their arguments by number") {
    const auto message = ParseMessageFormat(u"%2!d! of %1, %2!08X! 100%%");
    REQUIRE(message);
    CHECK(message->format == u"%d of %s, %08X 100%%");
    CHECK(message->arguments == std::vector<size_t>{1, 0, 1});
  }
  SECTION("have at most nine inserts") {
    std::u16string text;
    for (int i = 0; i < 9; ++i) {
      text += u"%1";
    }
    CHECK(ParseMessageFormat(text));
    CHECK_FALSE(ParseMessageFormat(text + u"%1"));
  }
  SECTION("fit in the buffer they're converted in") {
    CHECK(ParseMessageFormat(std::u16string(199, u'a')));
    CHECK_FALSE(ParseMessageFormat(std::u16string(200, u'a')));
  }
  SECTION("cut off") {
    CHECK_FALSE(ParseMessageFormat(u"%1!d"));
    CHECK_FALSE(ParseMessageFormat(u"50%"));
  }
}

}  // namespace
