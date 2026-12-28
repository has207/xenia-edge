/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/xlast.h"

#include <cstdint>
#include <string_view>
#include <vector>

#include "third_party/catch/include/catch.hpp"
#include "third_party/zlib-ng/zlib-ng.h"

namespace xe {
namespace kernel {
namespace util {
namespace {

// |xml| as titles have it.
XLast Load(std::string_view xml) {
  zng_stream stream = {};
  REQUIRE(zng_deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                           16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
  std::vector<uint8_t> packed(zng_deflateBound(&stream, xml.size()));
  stream.next_in = reinterpret_cast<const uint8_t*>(xml.data());
  stream.avail_in = uint32_t(xml.size());
  stream.next_out = packed.data();
  stream.avail_out = uint32_t(packed.size());
  CHECK(zng_deflate(&stream, Z_FINISH) == Z_STREAM_END);
  const uint32_t packed_size = uint32_t(stream.total_out);
  zng_deflateEnd(&stream);
  return XLast(packed.data(), packed_size, uint32_t(xml.size()));
}

TEST_CASE("Friendly names come from the XLAST", "[xlast]") {
  const XLast xlast = Load(R"(<?xml version="1.0" encoding="utf-8"?>
<XboxLiveSubmissionProject>
  <GameConfigProject>
    <Properties>
      <Property id="0x1000000A" friendlyName="LAPS" />
    </Properties>
    <StatsViews>
      <StatsView id="1" friendlyName="Best &amp; Fastest" />
      <StatsView id="10" friendlyName="Laps_Hard" />
      <StatsView id="4294901760" friendlyName="Skill" />
      <StatsView id="12" />
    </StatsViews>
  </GameConfigProject>
</XboxLiveSubmissionProject>)");
  CHECK(xlast.GetStatsViewFriendlyName(1) == "Best & Fastest");
  CHECK(xlast.GetStatsViewFriendlyName(10) == "Laps_Hard");
  CHECK(xlast.GetStatsViewFriendlyName(0xFFFF0000) == "Skill");
  CHECK(xlast.GetStatsViewFriendlyName(12).empty());
  CHECK(xlast.GetStatsViewFriendlyName(0x1000000A).empty());
  CHECK(xlast.GetFriendlyName(0x1000000A) == "LAPS");
  CHECK(xlast.GetFriendlyName(10).empty());

  CHECK(XLast().GetStatsViewFriendlyName(1).empty());
}

}  // namespace
}  // namespace util
}  // namespace kernel
}  // namespace xe
