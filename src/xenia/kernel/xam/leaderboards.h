/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_LEADERBOARDS_H_
#define XENIA_KERNEL_XAM_LEADERBOARDS_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "xenia/kernel/util/game_info_database.h"
#include "xenia/kernel/xam/user_property.h"
#include "xenia/net/leaderboard_store.h"

namespace xe {
namespace kernel {
namespace xam {

// A view a stats read asks for and the columns it wants from each row.
struct StatsSpec {
  uint32_t view_id = 0;
  std::vector<uint16_t> column_ids;
};

// A user a stats read asks about.
struct StatsUser {
  uint64_t xuid = 0;
  std::string gamertag;
};

// How titles pass a StatsSpec.
struct XUSER_STATS_SPEC {
  xe::be<uint32_t> view_id;
  xe::be<uint32_t> column_count;
  xe::be<uint16_t> column_ids[0x40];
};
static_assert_size(XUSER_STATS_SPEC, 0x88);
std::vector<StatsSpec> ReadStatsSpecs(std::span<const XUSER_STATS_SPEC> specs);

// Everyone's standings on a view.
struct StatsBoard {
  std::vector<net::Standing> standings;
  bool lowest_first = false;
};

// What a stats read gives of a user on a view.
struct StatsRow {
  StatsUser user;
  // 0 for a user the view doesn't rank.
  uint32_t rank = 0;
  int64_t rating = 0;
  std::vector<net::Standing::Column> columns;
};

// What a stats read gives of a view.
struct StatsViewRows {
  StatsSpec spec;
  // How many users the view ranks, whether they were asked about or not.
  uint32_t ranked = 0;
  std::vector<StatsRow> rows;
};

// What a title wrote to a view, by property or context ID. Doubles and floats
// are doubles, everything else is an integer.
using WrittenStats = std::map<uint32_t, std::variant<int64_t, double>>;

// Adds |properties| to |stats|, in place of what it has under the same IDs.
// Skips those that aren't of the type their ID has and those leaderboards don't
// keep, strings and binary data.
void AddWrittenStats(std::span<const XUSER_PROPERTY> properties,
                     WrittenStats& stats);

// Whether |view| ranks low ratings above high ones.
bool RanksLowestFirst(const util::GameInfoDatabase::StatsView& view);

// The standing |user| has on |view| once |written| is added to |current|, null
// for none, the way each column aggregates. Nullopt when |written| has nothing
// the view keeps.
std::optional<net::Standing> MergeStats(
    const util::GameInfoDatabase::StatsView& view, const StatsUser& user,
    const WrittenStats& written, const net::Standing* current);

// What a player's standings on |view|, made without knowing of each other, come
// to the way each column aggregates.
net::Standing CombineStandings(const util::GameInfoDatabase::StatsView& view,
                               const net::Standing& older,
                               const net::Standing& newer);

// Leaves |standing|, which anyone may have written, only the columns |view| has
// that hold what it says they do.
void KeepViewColumns(const util::GameInfoDatabase::StatsView& view,
                     net::Standing& standing);

// Sorts |standings| by rank, the first one's being 1. No two share a rank, as
// titles page through a view by asking for the one after the last they got.
// Standings without a rating have no rank and come last. Returns how many have
// one.
size_t RankStandings(std::vector<net::Standing>& standings, bool lowest_first);

// What a read of |spec| gives |users|, each with a row, from |board|.
StatsViewRows StatsRowsFor(std::span<const StatsUser> users,
                           const StatsSpec& spec, StatsBoard board);

// The pages XamUserCreateStatsEnumerator goes through of the users that some
// views rank.
class StatsListing {
 public:
  // What the pivot is, which places the first page.
  enum class Pivot : uint32_t {
    // The user in the middle of it.
    kXuid = 0,
    // The rank it starts at.
    kRank = 1,
    // The rating it starts at, or else at the best one below.
    kRating = 3,
  };

  // A page has |page_rows| rows of each view.
  StatsListing(Pivot type, uint64_t pivot, uint32_t page_rows,
               std::vector<StatsSpec> specs);

  const std::vector<StatsSpec>& specs() const { return specs_; }
  bool loaded() const { return !views_.empty(); }
  // Takes the boards of specs(), in their order.
  void Load(std::vector<StatsBoard> boards);
  // The next page of every view, without rows for one that has no more.
  std::vector<StatsViewRows> Next();

 private:
  struct View {
    // The ranked ones, by rank.
    std::vector<net::Standing> standings;
    size_t next = 0;
  };

  size_t FirstRow(const std::vector<net::Standing>& standings,
                  bool lowest_first) const;

  const Pivot type_;
  const uint64_t pivot_;
  const uint32_t page_rows_;
  const std::vector<StatsSpec> specs_;
  std::vector<View> views_;
};

// Lays out XUSER_STATS_READ_RESULTS at the start of |buffer|, which the guest
// sees at |guest_address|, the way xam lays out a Live reply: the views, then
// each view's rows followed by each row's columns, which have no value where
// the row doesn't. Titles read a view's first row without checking how many
// there are so the rest of the buffer is zeroed and rows point past the views
// even when there are none. False when the results don't fit.
bool WriteStatsResults(std::span<const StatsViewRows> views,
                       std::span<uint8_t> buffer, uint32_t guest_address);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_LEADERBOARDS_H_
