/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/xlast.h"

#include <concepts>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "third_party/catch/include/catch.hpp"
#include "third_party/zlib-ng/zlib-ng.h"
#include "xenia/kernel/util/game_info_database.h"

namespace xe {
namespace kernel {
namespace util {
namespace {

// |xml| compressed as titles have it.
std::vector<uint8_t> Pack(std::string_view xml) {
  zng_stream stream = {};
  REQUIRE(zng_deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                           16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
  std::vector<uint8_t> packed(zng_deflateBound(&stream, xml.size()));
  stream.next_in = reinterpret_cast<const uint8_t*>(xml.data());
  stream.avail_in = uint32_t(xml.size());
  stream.next_out = packed.data();
  stream.avail_out = uint32_t(packed.size());
  CHECK(zng_deflate(&stream, Z_FINISH) == Z_STREAM_END);
  packed.resize(stream.total_out);
  zng_deflateEnd(&stream);
  return packed;
}

XLast Load(std::string_view xml) {
  const std::vector<uint8_t> packed = Pack(xml);
  return XLast(packed.data(), uint32_t(packed.size()), uint32_t(xml.size()));
}

// Big-endian data.
struct Bytes : std::vector<uint8_t> {
  Bytes& Add(std::integral auto value) {
    for (size_t i = sizeof(value); i--;) {
      push_back(uint8_t(value >> (8 * i)));
    }
    return *this;
  }
  Bytes& Add(std::span<const uint8_t> bytes) {
    insert(end(), bytes.begin(), bytes.end());
    return *this;
  }
  Bytes& Add(std::string_view text) {
    insert(end(), text.begin(), text.end());
    return *this;
  }
};

using Ids = std::vector<std::pair<uint32_t, uint16_t>>;

// The data of a title with |strings| in English, a view for each ID and string
// of |views|, a column in all of them for each of |columns| and |xml| as its
// XLAST, none when empty.
std::vector<uint8_t> TitleData(const std::map<uint16_t, std::string>& strings,
                               const Ids& views, const Ids& columns,
                               std::string_view xml) {
  Bytes text;
  text.Add("XSTR").Add(1u).Add(0u).Add(uint16_t(strings.size()));
  for (const auto& [id, string] : strings) {
    text.Add(id).Add(uint16_t(string.size())).Add(string);
  }
  Bytes stats;
  stats.Add("XVC2").Add(1u).Add(0u).Add(uint16_t(1));
  stats.Add(uint16_t(columns.size())).Add(uint16_t(0)).Add(0u).Add(0u);
  for (const auto& [id, string] : columns) {
    stats.Add(0x20u).Add(0x10000000u | id).Add(0u).Add(uint16_t(id));
    stats.Add(string).Add(uint16_t(0x8001)).Add(uint16_t(0));
    stats.Add(0u).Add(0u).Add(0u);
  }
  stats.Add("XPBM").Add(1u).Add(16u).Add(0u).Add(0u);
  stats.Add(uint16_t(views.size()));
  for (const auto& [id, string] : views) {
    stats.Add(id).Add(0u).Add(uint16_t(0)).Add(string).Add(0u);
  }
  Bytes xlast;
  const std::vector<uint8_t> packed = Pack(xml);
  xlast.Add("XSRC").Add(1u).Add(0u).Add(0u).Add(uint32_t(xml.size()));
  xlast.Add(uint32_t(packed.size())).Add(packed);

  const uint32_t entries = xml.empty() ? 2 : 3;
  Bytes file;
  file.Add("XDBF").Add(0x10000u).Add(entries).Add(entries).Add(0u).Add(0u);
  uint32_t offset = 0;
  const auto entry = [&](uint16_t section, uint64_t id, const Bytes& data) {
    file.Add(section).Add(id).Add(offset).Add(uint32_t(data.size()));
    offset += uint32_t(data.size());
  };
  entry(3, 1, text);
  entry(1, 0x58564332, stats);
  if (!xml.empty()) {
    entry(1, 0x58535243, xlast);
  }
  file.Add(text);
  file.Add(stats);
  if (!xml.empty()) {
    file.Add(xlast);
  }
  return file;
}

std::string ViewName(const GameInfoDatabase& database, uint32_t id) {
  const auto view = database.GetEnglishStatsView(id);
  REQUIRE(view);
  return view->view.name;
}

std::vector<std::string> ColumnNames(const GameInfoDatabase& database) {
  const auto view = database.GetEnglishStatsView(1);
  REQUIRE(view);
  std::vector<std::string> names;
  for (const auto& column : view->shared_view.column_entries) {
    names.push_back(column.name);
  }
  return names;
}

TEST_CASE("Friendly names come from the XLAST", "[xlast]") {
  const XLast xlast = Load(R"(<?xml version="1.0" encoding="utf-8"?>
<XboxLiveSubmissionProject>
  <GameConfigProject>
    <Properties>
      <Property id="0x1000000A" friendlyName="LAPS" />
    </Properties>
    <StatsViews>
      <StatsView id="1" friendlyName="Best &amp; Fastest">
        <Columns>
          <Field attributeId="65534" friendlyName="Rating" />
          <Field attributeId="1" friendlyName="Lap Time" />
        </Columns>
      </StatsView>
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

  CHECK(xlast.GetStatsColumnFriendlyName(1, 0xFFFE) == "Rating");
  CHECK(xlast.GetStatsColumnFriendlyName(1, 1) == "Lap Time");
  CHECK(xlast.GetStatsColumnFriendlyName(1, 2).empty());
  CHECK(xlast.GetStatsColumnFriendlyName(10, 1).empty());

  CHECK(XLast().GetStatsViewFriendlyName(1).empty());
  CHECK(XLast().GetStatsColumnFriendlyName(1, 1).empty());
}

TEST_CASE("Views go by their XLAST names where their text tells nothing",
          "[xlast]") {
  const std::map<uint16_t, std::string> strings{
      {1, "Best Laps"},
      {2, "<String text>"},
      {3, "<Insert display string text>"},
      {4, "<String Placeholder>"},
      {5, "<Translated text>"},
      {6, "Needs Loc"},
      {7, "Score"},
      {8, "TIME"},
      {0x8000, "Title"}};
  // The last string doesn't exist.
  const Ids views{{1, 1}, {2, 2}, {3, 3}, {4, 4}, {5, 5},
                  {6, 6}, {7, 6}, {8, 9}, {10, 4}};
  const Ids columns{{0xFFFE, 7}, {1, 7}, {2, 3}, {3, 8}, {4, 8}, {5, 9}};
  std::string xml =
      "<XboxLiveSubmissionProject><GameConfigProject><StatsViews>"
      "<StatsView id=\"1\" friendlyName=\"View1\"><Columns>";
  for (const auto& [id, string] : columns) {
    xml += "<Field attributeId=\"" + std::to_string(id) +
           "\" friendlyName=\"Column" + std::to_string(id) + "\" />";
  }
  xml += "</Columns></StatsView>";
  for (int id = 2; id <= 8; ++id) {
    xml += "<StatsView id=\"" + std::to_string(id) + "\" friendlyName=\"View" +
           std::to_string(id) + "\" />";
  }
  xml += "</StatsViews></GameConfigProject></XboxLiveSubmissionProject>";

  auto data = TitleData(strings, views, columns, xml);
  const xam::SpaInfo info(data);
  const GameInfoDatabase named(&info);
  CHECK(ViewName(named, 1) == "Best Laps");
  for (uint32_t id = 2; id <= 8; ++id) {
    CHECK(ViewName(named, id) == "View" + std::to_string(id));
  }
  // Nothing names it.
  CHECK(ViewName(named, 10).empty());
  // Being called what the rating is still tells it from the other columns.
  CHECK(ColumnNames(named) == std::vector<std::string>{"Score", "Score",
                                                       "Column2", "Column3",
                                                       "Column4", "Column5"});

  data = TitleData(strings, views, columns, "");
  const xam::SpaInfo bare_info(data);
  const GameInfoDatabase bare(&bare_info);
  CHECK(ViewName(bare, 1) == "Best Laps");
  CHECK(ViewName(bare, 4).empty());
  CHECK(ViewName(bare, 6) == "Needs Loc");
  CHECK(ColumnNames(bare) ==
        std::vector<std::string>{"Score", "Score", "", "TIME", "TIME", ""});
}

}  // namespace
}  // namespace util
}  // namespace kernel
}  // namespace xe
