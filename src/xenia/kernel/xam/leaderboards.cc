/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/leaderboards.h"

#include <algorithm>
#include <functional>
#include <iterator>
#include <limits>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "xenia/base/byte_order.h"
#include "xenia/kernel/xam/user_data.h"
#include "xenia/kernel/xam/xdbf/spa_info.h"

namespace xe {
namespace kernel {
namespace xam {
namespace {

constexpr uint16_t kRatingColumn = 0xFFFE;

using StatsValue = WrittenStats::mapped_type;

// The type a column of |property_id| reads back as, whatever the title wrote it
// as. Nullopt for strings and binary data, which don't.
std::optional<X_USER_DATA_TYPE> ReadType(uint32_t property_id) {
  switch (static_cast<X_USER_DATA_TYPE>(property_id >> 28)) {
    case X_USER_DATA_TYPE::CONTEXT:
    case X_USER_DATA_TYPE::INT32:
      return X_USER_DATA_TYPE::INT32;
    case X_USER_DATA_TYPE::INT64:
    case X_USER_DATA_TYPE::DATETIME:
      return X_USER_DATA_TYPE::INT64;
    case X_USER_DATA_TYPE::DOUBLE:
    case X_USER_DATA_TYPE::FLOAT:
      return X_USER_DATA_TYPE::DOUBLE;
    default:
      return std::nullopt;
  }
}

double Sum(double a, double b) { return a + b; }

// Stops at what the type holds.
int64_t Sum(int64_t a, int64_t b) {
  using Limits = std::numeric_limits<int64_t>;
  if (b > 0 && a > Limits::max() - b) {
    return Limits::max();
  }
  if (b < 0 && a < Limits::min() - b) {
    return Limits::min();
  }
  return a + b;
}

template <typename T>
T Aggregate(uint16_t aggregation, T kept, T written) {
  switch (static_cast<AggregationType>(aggregation)) {
    case AggregationType::kSum:
      return Sum(kept, written);
    case AggregationType::kMax:
      return std::max(kept, written);
    case AggregationType::kMin:
      return std::min(kept, written);
    default:
      return written;
  }
}

const util::GameInfoDatabase::Field* RatingField(
    const util::GameInfoDatabase::StatsView& view) {
  const auto& fields = view.shared_view.column_entries;
  const auto found = std::ranges::find(
      fields, kRatingColumn, &util::GameInfoDatabase::Field::attribute_id);
  return found != fields.end() ? &*found : nullptr;
}

bool IsFieldHidden(const util::GameInfoDatabase::Field& field) {
  return field.flags & static_cast<uint32_t>(ViewFieldEntryFlags::kHidden);
}

// The row of |standing|, which is at |place| once ranked.
StatsRow MakeRow(const net::Standing& standing, size_t place) {
  StatsRow row{{standing.xuid, standing.gamertag}};
  if (standing.rating) {
    row.rank = uint32_t(place + 1);
    row.rating = *standing.rating;
  }
  row.columns = standing.columns;
  return row;
}

}  // namespace

void AddWrittenStats(std::span<const XUSER_PROPERTY> properties,
                     WrittenStats& stats) {
  for (const XUSER_PROPERTY& property : properties) {
    const uint32_t id = property.property_id;
    const auto type = static_cast<X_USER_DATA_TYPE>(id >> 28);
    if (property.data.type != X_USER_DATA_TYPE::CONTEXT &&
        property.data.type != type) {
      continue;
    }
    const X_USER_DATA_UNION& data = property.data.data;
    switch (type) {
      case X_USER_DATA_TYPE::CONTEXT:
        stats.insert_or_assign(id, int64_t(uint32_t(data.u32)));
        break;
      case X_USER_DATA_TYPE::INT32:
        stats.insert_or_assign(id, int64_t(int32_t(data.s32)));
        break;
      case X_USER_DATA_TYPE::INT64:
      case X_USER_DATA_TYPE::DATETIME:
        stats.insert_or_assign(id, int64_t(data.s64));
        break;
      case X_USER_DATA_TYPE::DOUBLE:
        stats.insert_or_assign(id, double(data.f64));
        break;
      case X_USER_DATA_TYPE::FLOAT:
        stats.insert_or_assign(id, double(float(data.f32)));
        break;
      default:
        break;
    }
  }
}

bool RanksLowestFirst(const util::GameInfoDatabase::StatsView& view) {
  const auto* rating = RatingField(view);
  return rating && rating->aggregation_type ==
                       static_cast<uint16_t>(AggregationType::kMin);
}

namespace {

// The standing |user| has on |view| once what |written| gives for its columns
// is added to |current|, null for none. Nullopt when it gives nothing.
std::optional<net::Standing> Merge(
    const util::GameInfoDatabase::StatsView& view, const StatsUser& user,
    const net::Standing* current,
    const std::function<std::optional<StatsValue>(
        const util::GameInfoDatabase::Field& field)>& written) {
  net::Standing merged;
  merged.view_name = view.view.name;
  merged.hidden = view.view.hidden;
  merged.lowest_first = RanksLowestFirst(view);
  merged.xuid = user.xuid;
  merged.gamertag = user.gamertag;
  bool keeps_any = false;

  if (current) {
    merged.rating = current->rating;
  }
  if (const auto* field = RatingField(view)) {
    merged.rating_hidden = IsFieldHidden(*field);
    const auto value = written(*field);
    const auto* rating = value ? std::get_if<int64_t>(&*value) : nullptr;
    if (rating) {
      merged.rating = merged.rating ? Aggregate(field->aggregation_type,
                                                *merged.rating, *rating)
                                    : *rating;
      keeps_any = true;
    }
  }

  for (const auto& field : view.shared_view.column_entries) {
    const auto type = ReadType(field.property_id);
    if (field.attribute_id >= kFirstLiveColumn || !type) {
      continue;
    }
    std::optional<StatsValue> value;
    if (current) {
      const auto kept = std::ranges::find(current->columns, field.attribute_id,
                                          &net::Standing::Column::id);
      if (kept != current->columns.end()) {
        value = kept->value;
      }
    }
    if (const auto added = written(field)) {
      value = std::visit(
          [&](auto number) -> StatsValue {
            using Number = decltype(number);
            const auto* kept = value ? std::get_if<Number>(&*value) : nullptr;
            return kept ? Aggregate(field.aggregation_type, *kept, number)
                        : number;
          },
          *added);
      keeps_any = true;
    }
    if (!value) {
      continue;
    }
    if (auto* integer = std::get_if<int64_t>(&*value);
        integer && *type == X_USER_DATA_TYPE::INT32) {
      *integer =
          std::clamp<int64_t>(*integer, std::numeric_limits<int32_t>::min(),
                              std::numeric_limits<int32_t>::max());
    }
    merged.columns.push_back({field.attribute_id, static_cast<uint8_t>(*type),
                              *value, field.name, IsFieldHidden(field)});
  }
  if (!keeps_any) {
    return std::nullopt;
  }
  return merged;
}

}  // namespace

std::optional<net::Standing> MergeStats(
    const util::GameInfoDatabase::StatsView& view, const StatsUser& user,
    const WrittenStats& written, const net::Standing* current) {
  return Merge(view, user, current,
               [&](const util::GameInfoDatabase::Field& field)
                   -> std::optional<StatsValue> {
                 const auto found = written.find(field.property_id);
                 return found != written.end() ? std::optional(found->second)
                                               : std::nullopt;
               });
}

net::Standing CombineStandings(const util::GameInfoDatabase::StatsView& view,
                               const net::Standing& older,
                               const net::Standing& newer) {
  return Merge(view, {newer.xuid, newer.gamertag}, &older,
               [&](const util::GameInfoDatabase::Field& field)
                   -> std::optional<StatsValue> {
                 if (field.attribute_id == kRatingColumn) {
                   return newer.rating;
                 }
                 const auto found =
                     std::ranges::find(newer.columns, field.attribute_id,
                                       &net::Standing::Column::id);
                 return found != newer.columns.end()
                            ? std::optional(found->value)
                            : std::nullopt;
               })
      .value_or(older);
}

void KeepViewColumns(const util::GameInfoDatabase::StatsView& view,
                     net::Standing& standing) {
  const auto holds = [](X_USER_DATA_TYPE type,
                        const std::variant<int64_t, double>& value) {
    const auto* integer = std::get_if<int64_t>(&value);
    switch (type) {
      case X_USER_DATA_TYPE::DOUBLE:
        return !integer;
      case X_USER_DATA_TYPE::INT32:
        return integer && *integer == int32_t(*integer);
      default:
        return integer != nullptr;
    }
  };
  std::vector<net::Standing::Column> kept;
  for (const auto& field : view.shared_view.column_entries) {
    const auto type = ReadType(field.property_id);
    if (field.attribute_id >= kFirstLiveColumn || !type) {
      continue;
    }
    const auto column = std::ranges::find(standing.columns, field.attribute_id,
                                          &net::Standing::Column::id);
    if (column != standing.columns.end() &&
        column->type == static_cast<uint8_t>(*type) &&
        holds(*type, column->value)) {
      kept.push_back(*column);
    }
  }
  standing.columns = std::move(kept);
}

size_t RankStandings(std::vector<net::Standing>& standings, bool lowest_first) {
  const auto unranked = std::partition(standings.begin(), standings.end(),
                                       [](const net::Standing& standing) {
                                         return standing.rating.has_value();
                                       });
  std::sort(standings.begin(), unranked,
            [&](const net::Standing& a, const net::Standing& b) {
              if (*a.rating != *b.rating) {
                return lowest_first ? *a.rating < *b.rating
                                    : *a.rating > *b.rating;
              }
              return std::tie(a.updated_at, a.player) <
                     std::tie(b.updated_at, b.player);
            });
  return size_t(unranked - standings.begin());
}

std::vector<StatsSpec> ReadStatsSpecs(std::span<const XUSER_STATS_SPEC> specs) {
  std::vector<StatsSpec> read;
  for (const XUSER_STATS_SPEC& spec : specs) {
    const size_t count =
        std::min<size_t>(spec.column_count, std::size(spec.column_ids));
    read.push_back({spec.view_id, {spec.column_ids, spec.column_ids + count}});
  }
  return read;
}

StatsViewRows StatsRowsFor(std::span<const StatsUser> users,
                           const StatsSpec& spec, StatsBoard board) {
  StatsViewRows read{spec};
  read.ranked = uint32_t(RankStandings(board.standings, board.lowest_first));
  std::unordered_map<uint64_t, size_t> places;
  for (size_t i = 0; i < board.standings.size(); ++i) {
    places.emplace(board.standings[i].xuid, i);
  }
  for (const StatsUser& user : users) {
    const auto place = places.find(user.xuid);
    if (place == places.end()) {
      read.rows.push_back({user});
      continue;
    }
    StatsRow row = MakeRow(board.standings[place->second], place->second);
    if (row.user.gamertag.empty()) {
      row.user.gamertag = user.gamertag;
    }
    read.rows.push_back(std::move(row));
  }
  return read;
}

StatsListing::StatsListing(Pivot type, uint64_t pivot, uint32_t page_rows,
                           std::vector<StatsSpec> specs)
    : type_(type),
      pivot_(pivot),
      page_rows_(page_rows),
      specs_(std::move(specs)) {}

void StatsListing::Load(std::vector<StatsBoard> boards) {
  views_.clear();
  for (StatsBoard& board : boards) {
    View view{std::move(board.standings)};
    view.standings.resize(RankStandings(view.standings, board.lowest_first));
    view.next = FirstRow(view.standings, board.lowest_first);
    views_.push_back(std::move(view));
  }
}

size_t StatsListing::FirstRow(const std::vector<net::Standing>& standings,
                              bool lowest_first) const {
  switch (type_) {
    case Pivot::kXuid: {
      const auto user =
          std::ranges::find(standings, pivot_, &net::Standing::xuid);
      if (user == standings.end()) {
        return standings.size();
      }
      const size_t place = size_t(user - standings.begin());
      return place - std::min<size_t>(place, page_rows_ / 2);
    }
    case Pivot::kRating: {
      const int64_t rating = int64_t(pivot_);
      const auto first =
          std::ranges::find_if(standings, [&](const net::Standing& standing) {
            return lowest_first ? *standing.rating >= rating
                                : *standing.rating <= rating;
          });
      return size_t(first - standings.begin());
    }
    default:
      return size_t(
          std::min<uint64_t>(pivot_ ? pivot_ - 1 : 0, standings.size()));
  }
}

std::vector<StatsViewRows> StatsListing::Next() {
  std::vector<StatsViewRows> page;
  for (size_t i = 0; i < specs_.size(); ++i) {
    StatsViewRows rows{specs_[i]};
    if (i < views_.size()) {
      View& view = views_[i];
      rows.ranked = uint32_t(view.standings.size());
      const size_t end =
          std::min<size_t>(view.next + page_rows_, view.standings.size());
      for (; view.next < end; ++view.next) {
        rows.rows.push_back(MakeRow(view.standings[view.next], view.next));
      }
    }
    page.push_back(std::move(rows));
  }
  return page;
}

bool WriteStatsResults(std::span<const StatsViewRows> views,
                       std::span<uint8_t> buffer, uint32_t guest_address) {
  // XUSER_STATS_READ_RESULTS, the XUSER_STATS_VIEWs, then XUSER_STATS_ROWs and
  // XUSER_STATS_COLUMNs.
  constexpr size_t kViewSize = 0x10;
  constexpr size_t kRowSize = 0x30;
  constexpr size_t kColumnSize = 0x18;
  constexpr size_t kGamertagLength = 15;
  size_t size = 8 + views.size() * kViewSize;
  for (const StatsViewRows& view : views) {
    size += view.rows.size() *
            (kRowSize + view.spec.column_ids.size() * kColumnSize);
  }
  if (buffer.size() < size) {
    return false;
  }
  std::ranges::fill(buffer, uint8_t(0));
  uint8_t* base = buffer.data();
  xe::store_and_swap<uint32_t>(base, uint32_t(views.size()));
  xe::store_and_swap<uint32_t>(base + 4, guest_address + 8);
  size_t cursor = 8 + views.size() * kViewSize;
  for (size_t i = 0; i < views.size(); ++i) {
    const StatsViewRows& view = views[i];
    uint8_t* out = base + 8 + i * kViewSize;
    xe::store_and_swap<uint32_t>(out, view.spec.view_id);
    xe::store_and_swap<uint32_t>(out + 4, view.ranked);
    xe::store_and_swap<uint32_t>(out + 8, uint32_t(view.rows.size()));
    xe::store_and_swap<uint32_t>(out + 0xC, guest_address + uint32_t(cursor));
    out = base + cursor;
    cursor += view.rows.size() * kRowSize;
    for (const StatsRow& row : view.rows) {
      xe::store_and_swap<uint64_t>(out, row.user.xuid);
      xe::store_and_swap<uint32_t>(out + 8, row.rank);
      xe::store_and_swap<int64_t>(out + 0x10, row.rating);
      const std::string_view gamertag(row.user.gamertag);
      std::ranges::copy(gamertag.substr(0, kGamertagLength), out + 0x18);
      xe::store_and_swap<uint32_t>(out + 0x28,
                                   uint32_t(view.spec.column_ids.size()));
      xe::store_and_swap<uint32_t>(out + 0x2C,
                                   guest_address + uint32_t(cursor));
      out += kRowSize;
      for (const uint16_t id : view.spec.column_ids) {
        uint8_t* column = base + cursor;
        cursor += kColumnSize;
        xe::store_and_swap<uint16_t>(column, id);
        const auto found =
            std::ranges::find(row.columns, id, &net::Standing::Column::id);
        if (found == row.columns.end()) {
          column[8] = uint8_t(X_USER_DATA_TYPE::UNSET);
          continue;
        }
        column[8] = found->type;
        if (const auto* number = std::get_if<double>(&found->value)) {
          xe::store_and_swap<double>(column + 0x10, *number);
        } else if (found->type == uint8_t(X_USER_DATA_TYPE::INT32)) {
          xe::store_and_swap<int32_t>(column + 0x10,
                                      int32_t(std::get<int64_t>(found->value)));
        } else {
          xe::store_and_swap<int64_t>(column + 0x10,
                                      std::get<int64_t>(found->value));
        }
      }
    }
  }
  return true;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
