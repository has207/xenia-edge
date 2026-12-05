/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "xenia/kernel/util/xlast.h"
#include "xenia/kernel/xam/live_sessions.h"

#include "third_party/catch/include/catch.hpp"

namespace {

using xe::kernel::util::MatchmakingQuery;
using xe::kernel::util::ReadMatchmakingQuery;
using xe::kernel::xam::FindSessions;
using xe::kernel::xam::ParseSession;
using xe::kernel::xam::PublicAttributes;
using xe::kernel::xam::SerializeSession;
using xe::kernel::xam::SessionAttribute;
using xe::kernel::xam::SessionDescription;
using xe::kernel::xam::StatsSpec;
using xe::kernel::xam::StatsUser;
using xe::kernel::xam::WriteSearchResults;
using xe::kernel::xam::WriteStatsResults;

constexpr uint32_t kMatchmaking = 0x08;
constexpr uint32_t kGameMode = 0x800B;
constexpr uint32_t kLevel = 0x1000000C;
constexpr uint32_t kScore = 0x20000010;
constexpr uint32_t kRating = 0x50008104;
constexpr uint32_t kHostname = 0x40008109;
constexpr uint32_t kBlob = 0x60000020;

SessionDescription Session(uint8_t tag,
                           std::vector<SessionAttribute> attributes) {
  SessionDescription session;
  session.info.fill(tag);
  session.flags = kMatchmaking;
  session.open_public_slots = 4;
  session.attributes = std::move(attributes);
  return session;
}

uint8_t Tag(const SessionDescription& session) { return session.info[0]; }

std::vector<uint8_t> Tags(const std::vector<SessionDescription>& sessions) {
  std::vector<uint8_t> tags;
  for (const auto& session : sessions) {
    tags.push_back(Tag(session));
  }
  return tags;
}

uint64_t FloatBits(float value) { return std::bit_cast<uint32_t>(value); }

uint32_t Be32(const std::vector<uint8_t>& bytes, size_t offset) {
  return uint32_t(bytes[offset]) << 24 | uint32_t(bytes[offset + 1]) << 16 |
         uint32_t(bytes[offset + 2]) << 8 | bytes[offset + 3];
}

uint64_t Be64(const std::vector<uint8_t>& bytes, size_t offset) {
  return uint64_t(Be32(bytes, offset)) << 32 | Be32(bytes, offset + 4);
}

MatchmakingQuery Query(std::string_view xml, uint32_t id = 0) {
  pugi::xml_document document;
  REQUIRE(document.load_buffer(xml.data(), xml.size()));
  auto query = ReadMatchmakingQuery(document.child("Matchmaking"), id);
  REQUIRE(query);
  return *query;
}

}  // namespace

TEST_CASE("Session descriptions cross the LAN whole", "[live_sessions]") {
  auto session = Session(7, {{kGameMode, 2, {}},
                             {kLevel, 0xFFFFFFFB, {}},
                             {kHostname, 0, {0, 'A', 0, 'b', 0, 0}}});
  session.flags = 0x2A;
  session.open_private_slots = 1;
  session.filled_public_slots = 3;
  session.filled_private_slots = 2;
  const auto bytes = SerializeSession(session);
  CHECK(ParseSession(bytes) == session);

  auto truncated = bytes;
  truncated.pop_back();
  CHECK_FALSE(ParseSession(truncated));
  auto longer = bytes;
  longer.push_back(0);
  CHECK_FALSE(ParseSession(longer));
  auto other_version = bytes;
  other_version[0] ^= 0xFF;
  CHECK_FALSE(ParseSession(other_version));
}

TEST_CASE("Listings show anyone the title's settings by name",
          "[live_sessions]") {
  constexpr uint32_t kMap = 0x00000001, kGameType = 0x800A, kLobby = 0x40000021,
                     kRatio = 0x30000022, kStarted = 0x70000023,
                     kUnnamed = 0x10000024, kOwner = 0x20000035,
                     kGuest = 0x20000036;
  // 2009-02-13 23:31:30 UTC.
  constexpr uint64_t kFiletime = 128790414900000000;
  const std::vector<SessionAttribute> attributes{
      {kHostname, 0, {0, 'A', 0, 0}},
      {kRating, 7, {}},
      {kMap, 3, {}},
      {kGameType, 1, {}},
      {kLevel, 0xFFFFFFFB, {}},
      {kScore, 1234567890123, {}},
      {kLobby, 0, {0, 'H', 0, 'i', 0, 0, 0, 'x'}},
      {kRatio, std::bit_cast<uint64_t>(0.5), {}},
      {kBlob, 0, {0xAB, 0x01}},
      {kStarted, kFiletime, {}},
      {kUnnamed, 4, {}},
      {kGameMode, 2, {}},
  };
  const std::map<uint32_t, std::string> names{
      {kMap, "Map"},     {kGameMode, "Mode"},   {kLevel, "Level"},
      {kScore, "Score"}, {kLobby, "Lobby"},     {kRatio, "Ratio"},
      {kBlob, "Blob"},   {kStarted, "Started"}, {kOwner, "Owner"},
      {kGuest, "Guest"}, {kHostname, "Host"},   {kRating, "Rating"}};
  const auto name = [&](uint32_t id) {
    const auto found = names.find(id);
    return found != names.end() ? found->second : std::string();
  };
  const auto value_name = [&](uint32_t id, uint32_t value) -> std::string {
    if (id == kMap && value == 3) {
      return "Gridlock";
    }
    return id == kGameMode && value == 2 ? "Versus" : "";
  };
  const auto names_values = [&](uint32_t id) { return id == kMap; };
  using Words = std::vector<std::pair<std::string, std::string>>;
  // The game type and mode first, nothing xam tells of the host, no blob and
  // nothing the title doesn't name.
  CHECK(PublicAttributes(1, attributes, name, value_name, names_values) ==
        Words{{"Game Type", "Player Match"},
              {"Mode", "Versus"},
              {"Map", "Gridlock"},
              {"Level", "-5"},
              {"Score", "1234567890123"},
              {"Lobby", "Hi"},
              {"Ratio", "0.5"},
              {"Started", "2009-02-13 23:31 UTC"}});
  // Values the title doesn't word show as numbers, an unnamed game mode too.
  const std::vector<SessionAttribute> unworded{{kMap, 9, {}},
                                               {kGameMode, 1, {}}};
  CHECK(PublicAttributes(0, unworded, name, value_name, names_values) ==
        Words{{"Game Type", "Ranked Match"}, {"Mode", "1"}, {"Map", "9"}});
  CHECK(PublicAttributes(
            0, unworded, [](uint32_t) { return std::string(); }, value_name,
            names_values) ==
        Words{{"Game Type", "Ranked Match"}, {"Game Mode", "1"}});
  // Nor a context none of whose values the title words, unlike the game mode.
  const auto words_none = [](uint32_t) { return false; };
  CHECK(PublicAttributes(1, attributes, name, value_name, words_none) ==
        Words{{"Game Type", "Player Match"},
              {"Mode", "Versus"},
              {"Level", "-5"},
              {"Score", "1234567890123"},
              {"Lobby", "Hi"},
              {"Ratio", "0.5"},
              {"Started", "2009-02-13 23:31 UTC"}});

  // XUIDs a title keeps in its properties stay hidden.
  const std::vector<SessionAttribute> xuids{{kOwner, 0x000900002AF7A0E2, {}},
                                            {kGuest, 0xE000000012345678, {}},
                                            {kScore, 5, {}}};
  CHECK(PublicAttributes(1, xuids, name, value_name, names_values) ==
        Words{{"Game Type", "Player Match"}, {"Score", "5"}});
  // The title's own words come first.
  CHECK(PublicAttributes(
            0, {}, [&](uint32_t id) { return id == kGameType ? "Match" : ""; },
            [&](uint32_t id, uint32_t value) {
              return id == kGameType && !value ? "Ranked" : "";
            },
            names_values) == Words{{"Match", "Ranked"}});
}

TEST_CASE("Matchmaking queries come from the XLAST", "[live_sessions]") {
  constexpr std::string_view kXml = R"(
<Matchmaking>
  <Constants>
    <Constant name="OPEN" id="0x15000000" value="-3" />
  </Constants>
  <Queries>
    <Query id="0" maxResults="9">
      <Filters />
    </Query>
    <Query id="1" maxResults="25">
      <Parameters>
        <Parameter id="0x0000800B" />
      </Parameters>
      <Filters>
        <Filter left="0x0000800B" leftType="Attribute" op="==" right="0x0000800B" rightType="Parameter" />
        <Filter left="0x1000000C" leftType="Attribute" op="&gt;=" right="0x15000000" rightType="Constant" />
        <Filter left="0x00000007" leftType="Attribute" op="!=" right="0x00000003" rightType="ContextValue" />
      </Filters>
      <SortOperations>
        <SortOperation id="0x1000000C" type="Near" distanceid="0x1000000D" ordinal="1" />
        <SortOperation id="0x20000010" type="Descending" distanceid="0xFFFFFFFF" ordinal="0" />
      </SortOperations>
      <Returns>
        <Return id="0x40008109" type="Normal" ordinal="1" />
        <Return id="0x0000800B" type="Normal" ordinal="0" />
      </Returns>
    </Query>
    <Query id="2" maxResults="1">
      <Filters>
        <Filter left="0x0000800B" leftType="Attribute" op="~" right="0x0000800B" rightType="Parameter" />
      </Filters>
    </Query>
  </Queries>
</Matchmaking>)";
  const auto query = Query(kXml, 1);
  using Comparison = MatchmakingQuery::Comparison;
  using Order = MatchmakingQuery::Order;
  CHECK(query.max_results == 25);
  REQUIRE(query.filters.size() == 3);
  CHECK(query.filters[0].attribute == kGameMode);
  CHECK(query.filters[0].comparison == Comparison::kEqual);
  CHECK(query.filters[0].parameter == kGameMode);
  CHECK(query.filters[1].attribute == kLevel);
  CHECK(query.filters[1].comparison == Comparison::kGreaterOrEqual);
  CHECK_FALSE(query.filters[1].parameter);
  CHECK(query.filters[1].value == -3);
  CHECK(query.filters[2].comparison == Comparison::kNotEqual);
  CHECK_FALSE(query.filters[2].parameter);
  CHECK(query.filters[2].value == 3);
  REQUIRE(query.sorts.size() == 2);
  CHECK(query.sorts[0].attribute == kScore);
  CHECK(query.sorts[0].order == Order::kDescending);
  CHECK(query.sorts[1].attribute == kLevel);
  CHECK(query.sorts[1].order == Order::kNear);
  CHECK(query.sorts[1].parameter == 0x1000000D);
  CHECK(query.returns == std::vector<uint32_t>{kGameMode, kHostname});
  CHECK(Query(kXml, 0).max_results == 9);

  pugi::xml_document document;
  REQUIRE(document.load_buffer(kXml.data(), kXml.size()));
  CHECK_FALSE(ReadMatchmakingQuery(document.child("Matchmaking"), 2));
  CHECK_FALSE(ReadMatchmakingQuery(document.child("Matchmaking"), 3));
}

TEST_CASE("Session searches keep what the query lets through",
          "[live_sessions]") {
  MatchmakingQuery query;
  query.max_results = 10;
  query.filters = {
      {kGameMode, MatchmakingQuery::Comparison::kEqual, kGameMode, 0},
      {kLevel, MatchmakingQuery::Comparison::kGreaterOrEqual, kLevel, 0},
      {kScore, MatchmakingQuery::Comparison::kNotEqual, std::nullopt, -1},
      {kRating, MatchmakingQuery::Comparison::kLess, kRating, 0},
  };
  std::vector<SessionDescription> sessions{
      Session(1, {{kGameMode, 1, {}}, {kLevel, 5, {}}}),
      Session(2, {{kGameMode, 2, {}}, {kLevel, 5, {}}}),
      // Unknown attributes don't hold a session back.
      Session(3, {{kGameMode, 1, {}}}),
      Session(4, {{kGameMode, 1, {}}, {kLevel, 2, {}}}),
      // Signed and floating point attributes compare as numbers.
      Session(5, {{kScore, uint64_t(-1), {}}}),
      Session(6, {{kScore, uint64_t(-2), {}}, {kRating, FloatBits(2.5f), {}}}),
      Session(7, {{kRating, FloatBits(3.5f), {}}}),
  };
  const std::vector<SessionAttribute> parameters{
      {kGameMode, 1, {}}, {kLevel, 3, {}}, {kRating, FloatBits(3.0f), {}}};
  CHECK(Tags(FindSessions(query, sessions, parameters, 1, 10)) ==
        std::vector<uint8_t>{1, 3, 6});
  // Parameters the search left out don't hold a session back either.
  CHECK(Tags(FindSessions(query, sessions, {}, 1, 10)) ==
        std::vector<uint8_t>{1, 2, 3, 4, 6, 7});

  // Only matchmaking sessions with public room for every searcher are found.
  sessions[0].open_public_slots = 1;
  sessions[2].flags = 0;
  CHECK(Tags(FindSessions(query, sessions, parameters, 2, 10)) ==
        std::vector<uint8_t>{6});
}

TEST_CASE("Session searches order, trim and return what the query asks for",
          "[live_sessions]") {
  MatchmakingQuery query;
  query.max_results = 3;
  query.sorts = {{kGameMode, MatchmakingQuery::Order::kAscending, 0},
                 {kLevel, MatchmakingQuery::Order::kNear, 0x1000000D}};
  query.returns = {kLevel, kHostname, kGameMode};
  const std::vector<SessionDescription> sessions{
      Session(1, {{kGameMode, 2, {}}, {kLevel, 9, {}}}),
      Session(2, {{kGameMode, 1, {}}, {kLevel, 1, {}}}),
      Session(3, {{kGameMode, 1, {}}, {kLevel, 6, {}}}),
      // Sessions without an attribute a sort uses come last.
      Session(4, {{kLevel, 5, {}}}),
      Session(5, {{kGameMode, 1, {}},
                  {kLevel, 5, {}},
                  {kHostname, 0, {0, 'x', 0, 0}},
                  {kScore, 8, {}}}),
  };
  const std::vector<SessionAttribute> parameters{{0x1000000D, 5, {}}};
  const auto found = FindSessions(query, sessions, parameters, 1, 10);
  CHECK(Tags(found) == std::vector<uint8_t>{5, 3, 2});
  REQUIRE(found.size() == 3);
  CHECK(found[0].attributes ==
        std::vector<SessionAttribute>{{kLevel, 5, {}},
                                      {kHostname, 0, {0, 'x', 0, 0}},
                                      {kGameMode, 1, {}}});
  // What a session doesn't have is returned empty, strings terminated.
  CHECK(found[1].attributes ==
        std::vector<SessionAttribute>{
            {kLevel, 6, {}}, {kHostname, 0, {0, 0}}, {kGameMode, 1, {}}});
  // The search asks for fewer.
  CHECK(Tags(FindSessions(query, sessions, parameters, 1, 2)) ==
        std::vector<uint8_t>{5, 3});

  query.sorts = {{kScore, MatchmakingQuery::Order::kDescending, 0}};
  query.max_results = 0;
  CHECK(Tags(FindSessions(query, sessions, parameters, 1, 10)) ==
        std::vector<uint8_t>{5, 1, 2, 3, 4});

  // A value that isn't a number sorts like a missing one.
  query.sorts = {{kRating, MatchmakingQuery::Order::kAscending, 0}};
  const std::vector<SessionDescription> rated{
      Session(
          1,
          {{kRating, FloatBits(std::numeric_limits<float>::quiet_NaN()), {}}}),
      Session(2, {{kRating, FloatBits(2.0f), {}}}),
      Session(3, {{kRating, FloatBits(1.0f), {}}}),
      Session(4, {{kRating, FloatBits(1.5f), {}}}),
  };
  CHECK(Tags(FindSessions(query, rated, {}, 1, 10)) ==
        std::vector<uint8_t>{3, 4, 2, 1});
}

TEST_CASE("Session search results name the host whatever the query returns",
          "[live_sessions]") {
  MatchmakingQuery query;
  query.returns = {kLevel};
  const std::vector<SessionDescription> sessions{
      Session(1, {{kHostname, 0, {0, 'x', 0, 0}}, {kLevel, 5, {}}}),
      Session(2, {{kLevel, 6, {}}}),
  };
  const auto found = FindSessions(query, sessions, {}, 1, 10);
  REQUIRE(found.size() == 2);
  CHECK(found[0].attributes ==
        std::vector<SessionAttribute>{{kLevel, 5, {}},
                                      {kHostname, 0, {0, 'x', 0, 0}}});
  CHECK(found[1].attributes == std::vector<SessionAttribute>{{kLevel, 6, {}}});
}

TEST_CASE("Search results start each session's attributes on four bytes",
          "[live_sessions]") {
  constexpr uint32_t kGuest = 0x40001000;
  const std::vector<SessionDescription> sessions{
      Session(1, {{kBlob, 0, {9, 8, 7}}}),
      Session(2, {{kGameMode, 7, {}}}),
  };
  // Three bytes of data after the first session's property, then padding.
  const size_t second = 8 + 2 * 0x5C + 0x18 + 4;
  std::vector<uint8_t> buffer(second + 8, 0xCD);
  REQUIRE(WriteSearchResults(sessions, buffer, kGuest) == 0);
  CHECK(Be32(buffer, 8 + 0x5C + 0x58) == kGuest + second);
  CHECK(Be32(buffer, second) == kGameMode);
  CHECK(Be32(buffer, second + 4) == 7);
}

TEST_CASE("Search results lay out as the guest reads them", "[live_sessions]") {
  constexpr uint32_t kGuest = 0x40001000;
  const std::vector<SessionDescription> sessions{
      Session(0x11, {{kLevel, 0xFFFFFFFE, {}},
                     {kGameMode, 3, {}},
                     {kHostname, 0, {0, 'h', 0, 'i', 0, 0}},
                     {kScore, 0x0102030405060708, {}},
                     {kBlob, 0, {9, 8, 7}}}),
      Session(0x22, {}),
  };
  std::vector<uint8_t> buffer(8 + 2 * 0x5C + 8 + 4 * 0x18 + 12, 0xCD);
  REQUIRE(WriteSearchResults(sessions, buffer, kGuest) == 0);
  CHECK(Be32(buffer, 0) == 2);
  CHECK(Be32(buffer, 4) == kGuest + 8);

  const size_t first = 8;
  CHECK(buffer[first] == 0x11);
  CHECK(buffer[first + 0x3B] == 0x11);
  CHECK(Be32(buffer, first + 0x3C) == 4);
  CHECK(Be32(buffer, first + 0x40) == 0);
  CHECK(Be32(buffer, first + 0x4C) == 4);
  CHECK(Be32(buffer, first + 0x50) == 1);
  // Contexts come first after the results, then properties and their data.
  const size_t contexts = 8 + 2 * 0x5C;
  const size_t properties = contexts + 8;
  CHECK(Be32(buffer, first + 0x58) == kGuest + contexts);
  CHECK(Be32(buffer, first + 0x54) == kGuest + properties);
  CHECK(Be32(buffer, contexts) == kGameMode);
  CHECK(Be32(buffer, contexts + 4) == 3);

  CHECK(Be32(buffer, properties) == kLevel);
  CHECK(buffer[properties + 8] == 1);
  CHECK(Be32(buffer, properties + 0x10) == 0xFFFFFFFE);
  const size_t hostname = properties + 0x18;
  const size_t data = properties + 4 * 0x18;
  CHECK(Be32(buffer, hostname) == kHostname);
  CHECK(buffer[hostname + 8] == 4);
  CHECK(Be32(buffer, hostname + 0x10) == 6);
  CHECK(Be32(buffer, hostname + 0x14) == kGuest + data);
  CHECK(
      std::vector<uint8_t>(buffer.begin() + data, buffer.begin() + data + 6) ==
      std::vector<uint8_t>{0, 'h', 0, 'i', 0, 0});
  const size_t score = hostname + 0x18;
  CHECK(Be32(buffer, score) == kScore);
  CHECK(buffer[score + 8] == 2);
  CHECK(Be64(buffer, score + 0x10) == 0x0102030405060708);
  const size_t blob = score + 0x18;
  CHECK(buffer[blob + 8] == 6);
  CHECK(Be32(buffer, blob + 0x10) == 3);
  CHECK(Be32(buffer, blob + 0x14) == kGuest + data + 6);

  // A session without attributes points at none.
  const size_t second = first + 0x5C;
  CHECK(buffer[second] == 0x22);
  for (size_t field = 0x4C; field < 0x5C; field += 4) {
    CHECK(Be32(buffer, second + field) == 0);
  }

  // Data that runs past the buffer fails the search.
  buffer.resize(buffer.size() - 4);
  CHECK(WriteSearchResults(sessions, buffer, kGuest) == 0x80155207);
  std::vector<uint8_t> small(8 + 0x5C);
  CHECK(WriteSearchResults(sessions, small, kGuest) == 0x80155207);
}

TEST_CASE("Stats reads without users give every view no rows",
          "[live_sessions]") {
  constexpr uint32_t kGuest = 0x40001000;
  const std::vector<StatsSpec> views{{3, {1}}, {0xFFFF0000, {}}};
  const size_t rows = 8 + 2 * 0x10;
  std::vector<uint8_t> buffer(rows + 0x30, 0xCD);
  REQUIRE(WriteStatsResults(views, {}, buffer, kGuest));
  CHECK(Be32(buffer, 0) == 2);
  CHECK(Be32(buffer, 4) == kGuest + 8);
  for (size_t i = 0; i < views.size(); ++i) {
    const size_t view = 8 + i * 0x10;
    CHECK(Be32(buffer, view) == views[i].view_id);
    CHECK(Be32(buffer, view + 4) == 0);
    CHECK(Be32(buffer, view + 8) == 0);
    // Rows start past the views even when there are none.
    CHECK(Be32(buffer, view + 0xC) == kGuest + rows);
  }
  CHECK(std::all_of(buffer.begin() + rows, buffer.end(),
                    [](uint8_t byte) { return byte == 0; }));

  std::vector<uint8_t> small(rows - 1);
  CHECK_FALSE(WriteStatsResults(views, {}, small, kGuest));
}

TEST_CASE("Stats reads give each user an unranked row in every view",
          "[live_sessions]") {
  constexpr uint32_t kGuest = 0x40001000;
  const std::vector<StatsSpec> views{{3, {1, 0xFFFE}}, {0xFFFF0000, {7}}};
  const std::vector<StatsUser> users{{0x0009000000000001, "Player One"},
                                     {0x0009000000000002, ""}};
  // Each view's rows, each followed by its columns.
  const size_t first_rows = 8 + 2 * 0x10;
  const size_t second_rows = first_rows + 2 * (0x30 + 2 * 0x18);
  const size_t size = second_rows + 2 * (0x30 + 0x18);
  std::vector<uint8_t> buffer(size, 0xCD);
  REQUIRE(WriteStatsResults(views, users, buffer, kGuest));
  CHECK(Be32(buffer, 0) == 2);
  CHECK(Be32(buffer, 4) == kGuest + 8);
  for (size_t i = 0; i < views.size(); ++i) {
    const size_t view = 8 + i * 0x10;
    const size_t rows = i ? second_rows : first_rows;
    const auto& columns = views[i].column_ids;
    CHECK(Be32(buffer, view) == views[i].view_id);
    // The leaderboard has no entries.
    CHECK(Be32(buffer, view + 4) == 0);
    CHECK(Be32(buffer, view + 8) == users.size());
    CHECK(Be32(buffer, view + 0xC) == kGuest + rows);
    for (size_t j = 0; j < users.size(); ++j) {
      const size_t row = rows + j * 0x30;
      const size_t row_columns =
          rows + users.size() * 0x30 + j * columns.size() * 0x18;
      CHECK(Be64(buffer, row) == users[j].xuid);
      CHECK(Be32(buffer, row + 8) == 0);
      CHECK(Be64(buffer, row + 0x10) == 0);
      CHECK(std::string_view(reinterpret_cast<const char*>(&buffer[row + 0x18]),
                             0x10) ==
            std::string(users[j].gamertag)
                .append(0x10 - users[j].gamertag.size(), '\0'));
      CHECK(Be32(buffer, row + 0x28) == columns.size());
      CHECK(Be32(buffer, row + 0x2C) == kGuest + row_columns);
      for (size_t k = 0; k < columns.size(); ++k) {
        const size_t column = row_columns + k * 0x18;
        CHECK((Be32(buffer, column) >> 16) == columns[k]);
        // XUSER_DATA_TYPE_NULL.
        CHECK(buffer[column + 8] == 0xFF);
        CHECK(Be64(buffer, column + 0x10) == 0);
      }
    }
  }

  // A gamertag keeps its terminator.
  const std::vector<StatsSpec> view{{3, {}}};
  const std::vector<StatsUser> long_name{{1, "0123456789ABCDEFG"}};
  std::vector<uint8_t> named(8 + 0x10 + 0x30);
  REQUIRE(WriteStatsResults(view, long_name, named, kGuest));
  CHECK(std::string_view(reinterpret_cast<const char*>(&named[0x18 + 0x18]),
                         0x10) == std::string_view("0123456789ABCDE\0", 0x10));

  std::vector<uint8_t> small(size - 1);
  CHECK_FALSE(WriteStatsResults(views, users, small, kGuest));
}
