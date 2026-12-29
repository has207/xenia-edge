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
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "xenia/kernel/xam/leaderboards.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::kernel::test {
namespace {

using net::Standing;
using util::GameInfoDatabase;
using xam::AddWrittenStats;
using xam::AggregationType;
using xam::CombineStandings;
using xam::KeepViewColumns;
using xam::MergeStats;
using xam::RanksLowestFirst;
using xam::RankStandings;
using xam::StatsBoard;
using xam::StatsListing;
using xam::StatsRow;
using xam::StatsRowsFor;
using xam::StatsSpec;
using xam::StatsUser;
using xam::StatsViewRows;
using xam::WriteStatsResults;
using xam::WrittenStats;
using xam::X_USER_DATA_TYPE;
using xam::XUSER_PROPERTY;

constexpr uint32_t kMap = 0x00000005;
constexpr uint32_t kLaps = 0x10000001;
constexpr uint32_t kScore = 0x20000001;
constexpr uint32_t kDistance = 0x30000001;
constexpr uint32_t kName = 0x40000001;
constexpr uint32_t kSpeed = 0x50000001;
constexpr uint32_t kFinished = 0x70000001;

constexpr int64_t kMax64 = std::numeric_limits<int64_t>::max();
constexpr int64_t kMin64 = std::numeric_limits<int64_t>::min();
constexpr int64_t kMax32 = std::numeric_limits<int32_t>::max();

const StatsUser kUser{0x0009000000000001, "Player One"};

GameInfoDatabase::Field Column(uint16_t id, uint32_t property,
                               AggregationType aggregation,
                               std::string name = "", uint32_t flags = 0) {
  GameInfoDatabase::Field field{};
  field.attribute_id = id;
  field.property_id = property;
  field.aggregation_type = uint16_t(aggregation);
  field.name = std::move(name);
  field.flags = flags;
  return field;
}

GameInfoDatabase::StatsView View(AggregationType rating,
                                 std::vector<GameInfoDatabase::Field> columns) {
  GameInfoDatabase::StatsView view{};
  view.view.id = 3;
  view.view.name = "Best";
  auto& fields = view.shared_view.column_entries;
  // The columns every view has.
  fields.push_back(Column(0xFFFF, 0x10008001, AggregationType::kLast, "Rank"));
  fields.push_back(Column(0xFFFD, 0x40008002, AggregationType::kLast));
  fields.push_back(Column(0xFFFE, kScore, rating, "Score"));
  fields.insert(fields.end(), columns.begin(), columns.end());
  return view;
}

// The value of a view's only column after each of |writes| is merged.
Standing::Column Merged(uint32_t property, AggregationType aggregation,
                        std::vector<std::variant<int64_t, double>> writes) {
  const auto view =
      View(AggregationType::kLast, {Column(1, property, aggregation)});
  std::optional<Standing> standing;
  for (const auto& value : writes) {
    standing = MergeStats(view, kUser, {{property, value}},
                          standing ? &*standing : nullptr);
    REQUIRE(standing);
  }
  REQUIRE(standing->columns.size() == 1);
  return standing->columns[0];
}

int64_t Integer(const Standing::Column& column) {
  return std::get<int64_t>(column.value);
}

double Double(const Standing::Column& column) {
  return std::get<double>(column.value);
}

Standing Rated(uint64_t xuid, std::optional<int64_t> rating,
               int64_t updated_at = 0) {
  Standing standing;
  standing.xuid = xuid;
  standing.rating = rating;
  standing.updated_at = updated_at;
  return standing;
}

XUSER_PROPERTY Property(uint32_t id, X_USER_DATA_TYPE type) {
  XUSER_PROPERTY property{};
  property.property_id = id;
  property.data.type = type;
  return property;
}

uint32_t Be32(const std::vector<uint8_t>& bytes, size_t offset) {
  return uint32_t(bytes[offset]) << 24 | uint32_t(bytes[offset + 1]) << 16 |
         uint32_t(bytes[offset + 2]) << 8 | bytes[offset + 3];
}

uint64_t Be64(const std::vector<uint8_t>& bytes, size_t offset) {
  return uint64_t(Be32(bytes, offset)) << 32 | Be32(bytes, offset + 4);
}

std::string_view GamertagAt(const std::vector<uint8_t>& bytes, size_t offset) {
  return {reinterpret_cast<const char*>(&bytes[offset]), 0x10};
}

// Players 1 to |count|, each rated below the one before and in no order.
StatsBoard Board(uint64_t count) {
  StatsBoard board;
  for (uint64_t xuid = count; xuid; --xuid) {
    board.standings.push_back(Rated(xuid, -10 * int64_t(xuid)));
  }
  return board;
}

// The ranks on the next page of |listing|'s views, which players 1 up have in
// order.
std::vector<std::vector<uint32_t>> NextRanks(StatsListing& listing) {
  std::vector<std::vector<uint32_t>> pages;
  for (const StatsViewRows& view : listing.Next()) {
    auto& ranks = pages.emplace_back();
    for (const StatsRow& row : view.rows) {
      CHECK(row.user.xuid == row.rank);
      ranks.push_back(row.rank);
    }
  }
  return pages;
}

using Ranks = std::vector<std::vector<uint32_t>>;

std::vector<uint64_t> Xuids(const std::vector<Standing>& standings) {
  std::vector<uint64_t> xuids;
  for (const Standing& standing : standings) {
    xuids.push_back(standing.xuid);
  }
  return xuids;
}

}  // namespace

TEST_CASE("A first stats write makes a standing of what the view keeps",
          "[leaderboards]") {
  const auto view =
      View(AggregationType::kMax,
           {Column(1, kLaps, AggregationType::kSum, "Laps"),
            Column(2, kMap, AggregationType::kLast, "Map", 1),
            Column(3, kDistance, AggregationType::kSum, "Distance")});
  const WrittenStats written{{kDistance, 1.5},
                             {kMap, int64_t(4)},
                             {kScore, int64_t(-20)},
                             // Not the view's.
                             {0x10000099, int64_t(7)}};
  const auto standing = MergeStats(view, kUser, written, nullptr);
  REQUIRE(standing);
  CHECK(standing->view_name == "Best");
  CHECK(standing->xuid == kUser.xuid);
  CHECK(standing->gamertag == kUser.gamertag);
  CHECK(standing->rating == -20);
  CHECK_FALSE(standing->hidden);
  CHECK_FALSE(standing->lowest_first);
  // In the view's order, without the one that wasn't written.
  CHECK(standing->columns ==
        std::vector<Standing::Column>{{2, 1, int64_t(4), "Map", true},
                                      {3, 3, 1.5, "Distance", false}});

  CHECK_FALSE(MergeStats(view, kUser, {{0x10000099, int64_t(7)}}, nullptr));
  CHECK_FALSE(MergeStats(view, kUser, {}, &*standing));
}

TEST_CASE("Stats writes add to a standing as each column aggregates",
          "[leaderboards]") {
  using enum AggregationType;
  CHECK(Integer(Merged(kLaps, kLast, {int64_t(5), int64_t(3)})) == 3);
  CHECK(Integer(Merged(kLaps, kSum, {int64_t(5), int64_t(3)})) == 8);
  CHECK(Integer(Merged(kLaps, kMax, {int64_t(5), int64_t(3)})) == 5);
  CHECK(Integer(Merged(kLaps, kMin, {int64_t(5), int64_t(3)})) == 3);
  CHECK(Integer(Merged(kLaps, kMin, {int64_t(3), int64_t(5)})) == 3);
  CHECK(Double(Merged(kDistance, kLast, {2.5, 0.5})) == 0.5);
  CHECK(Double(Merged(kDistance, kSum, {2.5, 0.5})) == 3.0);
  CHECK(Double(Merged(kDistance, kMax, {2.5, 0.5})) == 2.5);
  CHECK(Double(Merged(kDistance, kMin, {2.5, 0.5})) == 0.5);

  // Sums stop at what their type holds.
  CHECK(Integer(Merged(kLaps, kSum, {kMax32, int64_t(1)})) == kMax32);
  CHECK(Integer(Merged(kScore, kSum, {kMax32, int64_t(1)})) == kMax32 + 1);
  CHECK(Integer(Merged(kScore, kSum, {kMax64, int64_t(1)})) == kMax64);
  CHECK(Integer(Merged(kScore, kSum, {kMin64, int64_t(-1)})) == kMin64);
}

TEST_CASE("Standings combine as each column aggregates", "[leaderboards]") {
  using enum AggregationType;
  // Two columns of the property that rates players too.
  const auto view =
      View(kMax, {Column(1, kScore, kSum, "Total"),
                  Column(2, kScore, kLast, "Last"), Column(3, kLaps, kMin),
                  Column(4, kDistance, kSum), Column(5, kMap, kLast)});
  const StatsUser renamed{kUser.xuid, "Player Two"};
  const auto merge = [&](const StatsUser& user, std::vector<int64_t> scores,
                         WrittenStats others) {
    std::optional<Standing> standing;
    for (const int64_t score : scores) {
      others.insert_or_assign(kScore, score);
      standing =
          MergeStats(view, user, others, standing ? &*standing : nullptr);
    }
    return *standing;
  };
  const Standing older =
      merge(kUser, {5, 9}, {{kLaps, int64_t(3)}, {kMap, int64_t(7)}});
  const Standing newer =
      merge(renamed, {8, 2}, {{kLaps, int64_t(4)}, {kDistance, 1.5}});
  const Standing combined = CombineStandings(view, older, newer);
  CHECK(combined.xuid == kUser.xuid);
  CHECK(combined.gamertag == "Player Two");
  CHECK(combined.rating == 9);
  REQUIRE(combined.columns.size() == 5);
  CHECK(Integer(combined.columns[0]) == 24);
  CHECK(Integer(combined.columns[1]) == 2);
  CHECK(Integer(combined.columns[2]) == 3);
  CHECK(Double(combined.columns[3]) == 3.0);
  CHECK(Integer(combined.columns[4]) == 7);

  // Either may have no rating.
  Standing unrated = newer;
  unrated.rating.reset();
  CHECK(CombineStandings(view, older, unrated).rating == 9);
  CHECK(CombineStandings(view, unrated, older).rating == 9);
}

TEST_CASE("Stats columns have the types titles read them as",
          "[leaderboards]") {
  using enum AggregationType;
  CHECK(Merged(kMap, kLast, {int64_t(1)}).type == 1);
  CHECK(Merged(kLaps, kLast, {int64_t(1)}).type == 1);
  CHECK(Merged(kScore, kLast, {int64_t(1)}).type == 2);
  CHECK(Merged(kDistance, kLast, {1.0}).type == 3);
  CHECK(Merged(kSpeed, kLast, {1.0}).type == 3);
  CHECK(Merged(kFinished, kLast, {int64_t(1)}).type == 2);
  // Strings don't read back.
  CHECK_FALSE(MergeStats(View(kLast, {Column(1, kName, kLast)}), kUser,
                         {{kName, int64_t(1)}}, nullptr));
}

TEST_CASE("Stats writes leave the columns they don't name", "[leaderboards]") {
  const auto view = View(AggregationType::kMax,
                         {Column(1, kLaps, AggregationType::kSum),
                          Column(2, kDistance, AggregationType::kSum)});
  const auto first = MergeStats(
      view, kUser, {{kScore, int64_t(50)}, {kDistance, 2.0}}, nullptr);
  REQUIRE(first);
  // A renamed player who did worse.
  const auto second =
      MergeStats(view, {kUser.xuid, "Renamed"},
                 {{kScore, int64_t(40)}, {kLaps, int64_t(1)}}, &*first);
  REQUIRE(second);
  CHECK(second->gamertag == "Renamed");
  CHECK(second->rating == 50);
  REQUIRE(second->columns.size() == 2);
  CHECK(Integer(second->columns[0]) == 1);
  CHECK(Double(second->columns[1]) == 2.0);

  // The same write again changes nothing where the best counts.
  const auto best = View(AggregationType::kMax, {});
  const auto once = MergeStats(best, kUser, {{kScore, int64_t(5)}}, nullptr);
  CHECK(MergeStats(best, kUser, {{kScore, int64_t(5)}}, &*once) == once);
}

TEST_CASE("Standings keep only the columns their view has", "[leaderboards]") {
  const auto view = View(AggregationType::kLast,
                         {Column(1, kLaps, AggregationType::kLast),
                          Column(2, kDistance, AggregationType::kLast),
                          Column(3, kFinished, AggregationType::kLast),
                          Column(4, kName, AggregationType::kLast)});
  const uint8_t int32 = uint8_t(X_USER_DATA_TYPE::INT32);
  const uint8_t int64 = uint8_t(X_USER_DATA_TYPE::INT64);
  const uint8_t number = uint8_t(X_USER_DATA_TYPE::DOUBLE);
  const uint8_t text = uint8_t(X_USER_DATA_TYPE::WSTRING);
  const auto kept = [&](std::vector<Standing::Column> columns) {
    Standing standing;
    standing.columns = std::move(columns);
    KeepViewColumns(view, standing);
    return standing.columns;
  };
  const std::vector<Standing::Column> good{
      {1, int32, kMax32}, {2, number, 0.5}, {3, int64, kMin64}};
  CHECK(kept(good) == good);
  // Types that aren't the view's.
  CHECK(kept({{1, text, int64_t(0x7FFF0000)}}).empty());
  CHECK(kept({{1, number, 0.5}}).empty());
  CHECK(kept({{3, int32, int64_t(1)}}).empty());
  // Values that aren't of their type.
  CHECK(kept({{1, int32, 0.5}}).empty());
  CHECK(kept({{1, int32, kMax32 + 1}}).empty());
  CHECK(kept({{2, number, int64_t(1)}}).empty());
  CHECK(kept({{3, int64, 0.5}}).empty());
  // Columns the view doesn't have, Live fills in or that aren't numbers.
  CHECK(kept({{9, int32, int64_t(1)}}).empty());
  CHECK(kept({{0xFFFE, int32, int64_t(1)}}).empty());
  CHECK(kept({{4, text, int64_t(1)}}).empty());
  // The same column twice.
  CHECK(kept({{1, int32, int64_t(1)}, {1, int32, int64_t(2)}}).size() == 1);
}

TEST_CASE("A property can fill both the rating and a column",
          "[leaderboards]") {
  const auto view =
      View(AggregationType::kMax, {Column(1, kScore, AggregationType::kSum)});
  const auto first = MergeStats(view, kUser, {{kScore, int64_t(50)}}, nullptr);
  const auto second = MergeStats(view, kUser, {{kScore, int64_t(40)}}, &*first);
  REQUIRE(second);
  CHECK(second->rating == 50);
  CHECK(Integer(second->columns[0]) == 90);
}

TEST_CASE("A standing has no rating until one is written", "[leaderboards]") {
  const auto view =
      View(AggregationType::kMin, {Column(1, kLaps, AggregationType::kSum)});
  const auto first = MergeStats(view, kUser, {{kLaps, int64_t(1)}}, nullptr);
  REQUIRE(first);
  CHECK_FALSE(first->rating);
  const auto second = MergeStats(view, kUser, {{kScore, int64_t(70)}}, &*first);
  REQUIRE(second);
  CHECK(second->rating == 70);
}

TEST_CASE("Standings tell whether the title hides their rating",
          "[leaderboards]") {
  auto view = View(AggregationType::kMax, {});
  const WrittenStats written{{kScore, int64_t(1)}};
  const auto shown = MergeStats(view, kUser, written, nullptr);
  REQUIRE(shown);
  CHECK_FALSE(shown->rating_hidden);

  for (auto& field : view.shared_view.column_entries) {
    field.flags = field.attribute_id == 0xFFFE;
  }
  const auto hidden = MergeStats(view, kUser, written, &*shown);
  REQUIRE(hidden);
  CHECK(hidden->rating_hidden);
}

TEST_CASE("Views that keep the lowest rating rank it first", "[leaderboards]") {
  auto view = View(AggregationType::kMin, {});
  CHECK(RanksLowestFirst(view));
  CHECK_FALSE(RanksLowestFirst(View(AggregationType::kMax, {})));
  CHECK_FALSE(RanksLowestFirst(View(AggregationType::kLast, {})));
  // Only the rating's aggregation matters.
  CHECK_FALSE(RanksLowestFirst(
      View(AggregationType::kMax, {Column(1, kLaps, AggregationType::kMin)})));

  view.view.hidden = true;
  const auto standing =
      MergeStats(view, kUser, {{kScore, int64_t(1)}}, nullptr);
  REQUIRE(standing);
  CHECK(standing->lowest_first);
  CHECK(standing->hidden);
}

TEST_CASE("Standings rank by rating without sharing ranks", "[leaderboards]") {
  const std::vector<Standing> unsorted{
      Rated(1, 10, 100), Rated(2, std::nullopt, 1), Rated(3, 30, 300),
      Rated(4, 10, 50),  Rated(5, -5, 100),         Rated(6, 30, 200)};
  auto standings = unsorted;
  CHECK(RankStandings(standings, false) == 5);
  // Whoever got there first is ahead of those with the same rating.
  CHECK(Xuids(standings) == std::vector<uint64_t>{6, 3, 4, 1, 5, 2});
  standings = unsorted;
  CHECK(RankStandings(standings, true) == 5);
  CHECK(Xuids(standings) == std::vector<uint64_t>{5, 4, 1, 6, 3, 2});
  standings.clear();
  CHECK(RankStandings(standings, false) == 0);

  // The same order everywhere, even in the same second.
  Standing low = Rated(1, 1), high = Rated(2, 1);
  high.player[0] = 1;
  std::vector<Standing> one{low, high}, other{high, low};
  RankStandings(one, false);
  RankStandings(other, false);
  CHECK(Xuids(one) == Xuids(other));
}

TEST_CASE("Written stats have the type of their property", "[leaderboards]") {
  auto laps = Property(kLaps, X_USER_DATA_TYPE::INT32);
  laps.data.data.s32 = -3;
  auto score = Property(kScore, X_USER_DATA_TYPE::INT64);
  score.data.data.s64 = kMax64;
  auto distance = Property(kDistance, X_USER_DATA_TYPE::DOUBLE);
  distance.data.data.f64 = 2.5;
  auto speed = Property(kSpeed, X_USER_DATA_TYPE::FLOAT);
  speed.data.data.f32 = 0.5f;
  auto finished = Property(kFinished, X_USER_DATA_TYPE::DATETIME);
  finished.data.data.filetime = 1234;
  auto map = Property(kMap, X_USER_DATA_TYPE::CONTEXT);
  map.data.data.u32 = 0x80000000;
  WrittenStats stats;
  AddWrittenStats(std::vector{laps, score, distance, speed, finished, map},
                  stats);
  CHECK(stats == WrittenStats{{kMap, int64_t(0x80000000)},
                              {kLaps, int64_t(-3)},
                              {kScore, kMax64},
                              {kDistance, 2.5},
                              {kSpeed, 0.5},
                              {kFinished, int64_t(1234)}});

  // Writing again replaces only what is written.
  laps.data.data.s32 = 7;
  auto mistyped = Property(kScore, X_USER_DATA_TYPE::INT32);
  mistyped.data.data.s32 = 1;
  // Properties don't have to name their type.
  auto untyped = Property(kDistance, X_USER_DATA_TYPE::CONTEXT);
  untyped.data.data.f64 = 9.5;
  AddWrittenStats(std::vector{laps, mistyped, untyped,
                              Property(kName, X_USER_DATA_TYPE::WSTRING),
                              Property(0x60000001, X_USER_DATA_TYPE::BINARY)},
                  stats);
  CHECK(stats.size() == 6);
  CHECK(stats[kLaps] == WrittenStats::mapped_type(int64_t(7)));
  CHECK(stats[kScore] == WrittenStats::mapped_type(kMax64));
  CHECK(stats[kDistance] == WrittenStats::mapped_type(9.5));
}

TEST_CASE("Stats reads give users their rank among everyone",
          "[leaderboards]") {
  std::vector<Standing> standings{Rated(1, 10), Rated(2, 30),
                                  Rated(3, std::nullopt), Rated(4, 20)};
  standings[0].gamertag = "Renamed";
  standings[0].columns = {{7, 1, int64_t(5)}};
  standings[2].gamertag = "Unrated";
  standings[2].columns = {{7, 1, int64_t(6)}};
  // In the order they were asked about.
  const std::vector<StatsUser> users{
      {9, "Absent"}, {1, "Old Name"}, {3, ""}, {4, "Local"}};
  auto read = StatsRowsFor(users, {3, {7}}, {standings});
  CHECK(read.spec.view_id == 3);
  CHECK(read.spec.column_ids == std::vector<uint16_t>{7});
  CHECK(read.ranked == 3);
  REQUIRE(read.rows.size() == 4);
  CHECK(read.rows[0].user.xuid == 9);
  CHECK(read.rows[0].user.gamertag == "Absent");
  CHECK(read.rows[0].rank == 0);
  CHECK(read.rows[0].columns.empty());
  CHECK(read.rows[1].user.xuid == 1);
  CHECK(read.rows[1].user.gamertag == "Renamed");
  CHECK(read.rows[1].rank == 3);
  CHECK(read.rows[1].rating == 10);
  CHECK(read.rows[1].columns == standings[0].columns);
  // Stats without a rank.
  CHECK(read.rows[2].user.gamertag == "Unrated");
  CHECK(read.rows[2].rank == 0);
  CHECK(read.rows[2].rating == 0);
  CHECK(read.rows[2].columns == standings[2].columns);
  // Nobody loses the name they have.
  CHECK(read.rows[3].user.gamertag == "Local");
  CHECK(read.rows[3].rank == 2);

  read = StatsRowsFor(users, {3, {7}}, {standings, true});
  CHECK(read.rows[1].rank == 1);
  CHECK(read.rows[3].rank == 2);
}

TEST_CASE("Stats listings page on from a rank", "[leaderboards]") {
  StatsListing listing(StatsListing::Pivot::kRank, 3, 4, {{1}, {2}});
  CHECK_FALSE(listing.loaded());
  // Nothing to list until then.
  CHECK(NextRanks(listing) == Ranks{{}, {}});
  listing.Load({Board(9), Board(4)});
  CHECK(listing.loaded());
  CHECK(NextRanks(listing) == Ranks{{3, 4, 5, 6}, {3, 4}});
  CHECK(NextRanks(listing) == Ranks{{7, 8, 9}, {}});
  CHECK(NextRanks(listing) == Ranks{{}, {}});
  CHECK(NextRanks(listing) == Ranks{{}, {}});

  // There is no rank 0, and none past the last.
  StatsListing zero(StatsListing::Pivot::kRank, 0, 2, {{1}});
  zero.Load({Board(3)});
  CHECK(NextRanks(zero) == Ranks{{1, 2}});
  StatsListing past(StatsListing::Pivot::kRank, uint64_t(1) << 40, 2, {{1}});
  past.Load({Board(3)});
  CHECK(NextRanks(past) == Ranks{{}});
}

TEST_CASE("Stats listings center on a user", "[leaderboards]") {
  using enum StatsListing::Pivot;
  StatsListing listing(kXuid, 5, 5, {{1}, {2}});
  listing.Load({Board(20), Board(4)});
  // The second view doesn't have them.
  CHECK(NextRanks(listing) == Ranks{{3, 4, 5, 6, 7}, {}});
  CHECK(NextRanks(listing) == Ranks{{8, 9, 10, 11, 12}, {}});

  // The page stays full near the top.
  StatsListing top(kXuid, 2, 5, {{1}});
  top.Load({Board(20)});
  CHECK(NextRanks(top) == Ranks{{1, 2, 3, 4, 5}});
  StatsListing bottom(kXuid, 20, 5, {{1}});
  bottom.Load({Board(20)});
  CHECK(NextRanks(bottom) == Ranks{{18, 19, 20}});

  // A user without a rating has no place to center on.
  StatsBoard board = Board(3);
  board.standings.push_back(Rated(9, std::nullopt));
  StatsListing unrated(kXuid, 9, 5, {{1}});
  unrated.Load({board});
  CHECK(NextRanks(unrated) == Ranks{{}});
}

TEST_CASE("Stats listings start at a rating", "[leaderboards]") {
  using enum StatsListing::Pivot;
  // Players 1 to 9 have -10 to -90.
  StatsListing listing(kRating, uint64_t(int64_t(-35)), 3, {{1}});
  listing.Load({Board(9)});
  CHECK(NextRanks(listing) == Ranks{{4, 5, 6}});
  StatsListing equal(kRating, uint64_t(int64_t(-40)), 3, {{1}});
  equal.Load({Board(9)});
  CHECK(NextRanks(equal) == Ranks{{4, 5, 6}});
  StatsListing worst(kRating, uint64_t(int64_t(-100)), 3, {{1}});
  worst.Load({Board(9)});
  CHECK(NextRanks(worst) == Ranks{{}});

  // Where low ratings are the better ones.
  StatsListing times(kRating, 25, 3, {{1}});
  times.Load({{{Rated(3, 30), Rated(1, 10), Rated(2, 20)}, true}});
  CHECK(NextRanks(times) == Ranks{{3}});
}

TEST_CASE("Stats listings tell everything about who they list",
          "[leaderboards]") {
  StatsBoard board{{Rated(7, 10), Rated(8, 20), Rated(9, std::nullopt)}};
  board.standings[0].gamertag = "Second";
  board.standings[0].columns = {{1, 1, int64_t(5)}};
  StatsListing listing(StatsListing::Pivot::kRank, 1, 100, {{4, {1, 2}}});
  REQUIRE(listing.specs().size() == 1);
  CHECK(listing.specs()[0].view_id == 4);
  listing.Load({board});
  const auto views = listing.Next();
  REQUIRE(views.size() == 1);
  CHECK(views[0].spec.view_id == 4);
  CHECK(views[0].spec.column_ids == std::vector<uint16_t>{1, 2});
  // Whoever has no rating isn't listed.
  CHECK(views[0].ranked == 2);
  REQUIRE(views[0].rows.size() == 2);
  CHECK(views[0].rows[0].user.xuid == 8);
  CHECK(views[0].rows[1].user.xuid == 7);
  CHECK(views[0].rows[1].user.gamertag == "Second");
  CHECK(views[0].rows[1].rank == 2);
  CHECK(views[0].rows[1].rating == 10);
  CHECK(views[0].rows[1].columns == board.standings[0].columns);
}

TEST_CASE("Stats results without rows still point past the views",
          "[leaderboards]") {
  constexpr uint32_t kGuest = 0x40001000;
  const std::vector<StatsViewRows> views{{{3, {1}}}, {{0xFFFF0000, {}}}};
  const size_t rows = 8 + 2 * 0x10;
  std::vector<uint8_t> buffer(rows + 0x30, 0xCD);
  REQUIRE(WriteStatsResults(views, buffer, kGuest));
  CHECK(Be32(buffer, 0) == 2);
  CHECK(Be32(buffer, 4) == kGuest + 8);
  for (size_t i = 0; i < views.size(); ++i) {
    const size_t view = 8 + i * 0x10;
    CHECK(Be32(buffer, view) == views[i].spec.view_id);
    CHECK(Be32(buffer, view + 4) == 0);
    CHECK(Be32(buffer, view + 8) == 0);
    CHECK(Be32(buffer, view + 0xC) == kGuest + rows);
  }
  CHECK(std::all_of(buffer.begin() + rows, buffer.end(),
                    [](uint8_t byte) { return byte == 0; }));

  std::vector<uint8_t> small(rows - 1);
  CHECK_FALSE(WriteStatsResults(views, small, kGuest));
}

TEST_CASE("Stats results lay out each view's rows and their columns",
          "[leaderboards]") {
  constexpr uint32_t kGuest = 0x40001000;
  const StatsRow ranked{{0x0009000000000001, "Player One"},
                        2,
                        -20,
                        // Not in the order they are asked for.
                        {{3, 3, 1.5},
                         {1, 1, int64_t(-7)},
                         {2, 2, int64_t(0x123456789)},
                         {9, 1, int64_t(1)}}};
  // A gamertag keeps its terminator.
  const StatsRow unranked{{0x0009000000000002, "0123456789ABCDEFG"}};
  const std::vector<StatsViewRows> views{
      {{3, {1, 2, 3, 4}}, 12, {ranked, unranked}}, {{4, {7}}, 0, {unranked}}};
  const size_t first_rows = 8 + 2 * 0x10;
  const size_t first_columns = first_rows + 2 * 0x30;
  const size_t second_rows = first_columns + 2 * 4 * 0x18;
  const size_t second_columns = second_rows + 0x30;
  const size_t size = second_columns + 0x18;
  std::vector<uint8_t> buffer(size + 4, 0xCD);
  REQUIRE(WriteStatsResults(views, buffer, kGuest));
  CHECK(Be32(buffer, size) == 0);

  CHECK(Be32(buffer, 8) == 3);
  CHECK(Be32(buffer, 8 + 4) == 12);
  CHECK(Be32(buffer, 8 + 8) == 2);
  CHECK(Be32(buffer, 8 + 0xC) == kGuest + first_rows);
  CHECK(Be32(buffer, 0x18) == 4);
  CHECK(Be32(buffer, 0x18 + 4) == 0);
  CHECK(Be32(buffer, 0x18 + 8) == 1);
  CHECK(Be32(buffer, 0x18 + 0xC) == kGuest + second_rows);

  CHECK(Be64(buffer, first_rows) == ranked.user.xuid);
  CHECK(Be32(buffer, first_rows + 8) == 2);
  CHECK(int64_t(Be64(buffer, first_rows + 0x10)) == -20);
  CHECK(GamertagAt(buffer, first_rows + 0x18) ==
        std::string("Player One").append(6, '\0'));
  CHECK(Be32(buffer, first_rows + 0x28) == 4);
  CHECK(Be32(buffer, first_rows + 0x2C) == kGuest + first_columns);
  const size_t second_row = first_rows + 0x30;
  CHECK(Be32(buffer, second_row + 8) == 0);
  CHECK(Be64(buffer, second_row + 0x10) == 0);
  CHECK(GamertagAt(buffer, second_row + 0x18) ==
        std::string_view("0123456789ABCDE\0", 0x10));
  CHECK(Be32(buffer, second_row + 0x2C) == kGuest + first_columns + 4 * 0x18);

  const auto column = [&](size_t index) {
    return first_columns + index * 0x18;
  };
  for (size_t i = 0; i < 8; ++i) {
    CHECK((Be32(buffer, column(i)) >> 16) == i % 4 + 1);
  }
  CHECK(buffer[column(0) + 8] == 1);
  CHECK(int32_t(Be32(buffer, column(0) + 0x10)) == -7);
  CHECK(Be32(buffer, column(0) + 0x14) == 0);
  CHECK(buffer[column(1) + 8] == 2);
  CHECK(Be64(buffer, column(1) + 0x10) == 0x123456789);
  CHECK(buffer[column(2) + 8] == 3);
  CHECK(std::bit_cast<double>(Be64(buffer, column(2) + 0x10)) == 1.5);
  // Nobody has a value for the fourth, nor the unranked user for any.
  for (size_t i = 3; i < 8; ++i) {
    CHECK(buffer[column(i) + 8] == 0xFF);
    CHECK(Be64(buffer, column(i) + 0x10) == 0);
  }
  CHECK((Be32(buffer, second_columns) >> 16) == 7);

  std::vector<uint8_t> small(size - 1);
  CHECK_FALSE(WriteStatsResults(views, small, kGuest));
}

}  // namespace xe::kernel::test
