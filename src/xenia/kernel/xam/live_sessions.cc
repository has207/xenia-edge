/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/live_sessions.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstring>
#include <string_view>
#include <variant>

#include "third_party/date/include/date/date.h"
#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/chrono.h"
#include "xenia/base/string.h"
#include "xenia/kernel/kernel.h"
#include "xenia/kernel/util/xlast.h"

namespace xe {
namespace kernel {
namespace xam {

namespace {

constexpr uint8_t kDescriptionVersion = 1;
constexpr uint32_t kMatchmaking = 0x08;

// Contexts and properties of the system rather than the title.
constexpr uint32_t kSystemScope = 0x8000;
constexpr uint32_t kContextGameType = 0x800A;
constexpr uint32_t kContextGameMode = 0x800B;
constexpr uint32_t kGameTypeRanked = 0;
// X_PROPERTY_GAMER_HOSTNAME
constexpr uint32_t kGamerHostname = 0x40008109;

constexpr uint32_t kInsufficientBuffer = 0x80155207;
constexpr size_t kHeaderSize = 8;
constexpr size_t kResultSize = 0x5C;
constexpr size_t kContextSize = 8;
constexpr size_t kPropertySize = 0x18;

enum Type : uint32_t {
  kContext = 0,
  kInt32 = 1,
  kInt64 = 2,
  kDouble = 3,
  kString = 4,
  kFloat = 5,
  kBinary = 6,
  kDateTime = 7,
};

Type TypeOf(uint32_t id) { return Type(id >> 28); }

bool HasData(uint32_t id) {
  return TypeOf(id) == kString || TypeOf(id) == kBinary;
}

void Append(std::vector<uint8_t>& out, uint64_t value, size_t size) {
  for (size_t i = 0; i < size; ++i) {
    out.push_back(uint8_t(value >> (8 * i)));
  }
}

class Reader {
 public:
  explicit Reader(std::span<const uint8_t> bytes) : bytes_(bytes) {}

  std::optional<uint64_t> Read(size_t size) {
    if (bytes_.size() < size) {
      return std::nullopt;
    }
    uint64_t value = 0;
    for (size_t i = 0; i < size; ++i) {
      value |= uint64_t(bytes_[i]) << (8 * i);
    }
    bytes_ = bytes_.subspan(size);
    return value;
  }
  std::optional<std::span<const uint8_t>> Take(size_t size) {
    if (bytes_.size() < size) {
      return std::nullopt;
    }
    const auto taken = bytes_.first(size);
    bytes_ = bytes_.subspan(size);
    return taken;
  }
  bool empty() const { return bytes_.empty(); }

 private:
  std::span<const uint8_t> bytes_;
};

using Number = std::variant<int64_t, double>;

// Strings and binary data aren't numbers.
std::optional<Number> NumberOf(uint32_t id, uint64_t value) {
  switch (TypeOf(id)) {
    case kContext:
      return int64_t(uint32_t(value));
    case kInt32:
      return int64_t(int32_t(uint32_t(value)));
    case kInt64:
    case kDateTime:
      return int64_t(value);
    case kDouble:
      return std::bit_cast<double>(value);
    case kFloat:
      return double(std::bit_cast<float>(uint32_t(value)));
    default:
      return std::nullopt;
  }
}

double AsDouble(const Number& number) {
  return std::visit([](auto value) { return double(value); }, number);
}

std::partial_ordering Compare(const Number& a, const Number& b) {
  if (std::holds_alternative<int64_t>(a) &&
      std::holds_alternative<int64_t>(b)) {
    return std::get<int64_t>(a) <=> std::get<int64_t>(b);
  }
  return AsDouble(a) <=> AsDouble(b);
}

const SessionAttribute* Find(std::span<const SessionAttribute> attributes,
                             uint32_t id) {
  auto found = std::ranges::find(attributes, id, &SessionAttribute::id);
  return found != attributes.end() ? &*found : nullptr;
}

std::optional<Number> Value(std::span<const SessionAttribute> attributes,
                            uint32_t id) {
  const auto* attribute = Find(attributes, id);
  return attribute ? NumberOf(id, attribute->value) : std::nullopt;
}

bool Passes(const util::MatchmakingQuery::Filter& filter,
            const SessionDescription& session,
            std::span<const SessionAttribute> parameters) {
  const auto left = Value(session.attributes, filter.attribute);
  const auto right = filter.parameter ? Value(parameters, *filter.parameter)
                                      : std::optional<Number>(filter.value);
  if (!left || !right) {
    return true;
  }
  const auto order = Compare(*left, *right);
  using Comparison = util::MatchmakingQuery::Comparison;
  switch (filter.comparison) {
    case Comparison::kEqual:
      return order == 0;
    case Comparison::kNotEqual:
      return order != 0;
    case Comparison::kLess:
      return order < 0;
    case Comparison::kLessOrEqual:
      return order <= 0;
    case Comparison::kGreater:
      return order > 0;
    case Comparison::kGreaterOrEqual:
      return order >= 0;
  }
  return true;
}

// The first filter of |query| that holds |session| back, if any does.
const util::MatchmakingQuery::Filter* FailedFilter(
    const util::MatchmakingQuery& query, const SessionDescription& session,
    std::span<const SessionAttribute> parameters) {
  const auto failed = std::ranges::find_if(query.filters, [&](const auto& f) {
    return !Passes(f, session, parameters);
  });
  return failed != query.filters.end() ? &*failed : nullptr;
}

std::string_view Sign(util::MatchmakingQuery::Comparison comparison) {
  using Comparison = util::MatchmakingQuery::Comparison;
  switch (comparison) {
    case Comparison::kEqual:
      return "=";
    case Comparison::kNotEqual:
      return "!=";
    case Comparison::kLess:
      return "<";
    case Comparison::kLessOrEqual:
      return "<=";
    case Comparison::kGreater:
      return ">";
    case Comparison::kGreaterOrEqual:
      return ">=";
  }
  return "?";
}

std::string Text(const Number& number) {
  return std::visit([](auto value) { return fmt::format("{}", value); },
                    number);
}

// What a session sorts by, none to sort it last.
std::optional<Number> SortKey(const util::MatchmakingQuery::Sort& sort,
                              const SessionDescription& session,
                              std::span<const SessionAttribute> parameters) {
  auto key = Value(session.attributes, sort.attribute);
  if (key && sort.order == util::MatchmakingQuery::Order::kNear) {
    const auto target = Value(parameters, sort.parameter);
    key = target ? std::optional<Number>(
                       std::abs(AsDouble(*key) - AsDouble(*target)))
                 : std::nullopt;
  }
  // A value that isn't a number has no place in the order.
  if (key && std::isnan(AsDouble(*key))) {
    return std::nullopt;
  }
  return key;
}

void Store32(std::span<uint8_t> buffer, size_t offset, uint32_t value) {
  for (size_t i = 0; i < 4; ++i) {
    buffer[offset + i] = uint8_t(value >> (24 - 8 * i));
  }
}

void Store64(std::span<uint8_t> buffer, size_t offset, uint64_t value) {
  Store32(buffer, offset, uint32_t(value >> 32));
  Store32(buffer, offset + 4, uint32_t(value));
}

// How |attribute| reads, none for a type there's no telling.
std::optional<std::string> WordValue(
    const SessionAttribute& attribute,
    const std::function<std::string(uint32_t id, uint32_t value)>& value_name) {
  const uint32_t low = uint32_t(attribute.value);
  switch (TypeOf(attribute.id)) {
    case kContext: {
      std::string text = value_name(attribute.id, low);
      return text.empty() ? std::to_string(low) : text;
    }
    case kInt32:
      return std::to_string(int32_t(low));
    case kInt64:
      return std::to_string(int64_t(attribute.value));
    case kDouble:
      return fmt::format("{}", std::bit_cast<double>(attribute.value));
    case kFloat:
      return fmt::format("{}", std::bit_cast<float>(low));
    case kString: {
      // Big-endian UTF-16 up to its terminator.
      std::u16string text;
      for (size_t i = 0; i + 1 < attribute.data.size(); i += 2) {
        const auto unit =
            char16_t(attribute.data[i] << 8 | attribute.data[i + 1]);
        if (!unit) {
          break;
        }
        text.push_back(unit);
      }
      return xe::to_utf8(text);
    }
    case kBinary:
      // A blob means nothing to a reader and may hold anything of the host's.
      return std::nullopt;
    case kDateTime: {
      const auto time =
          xe::chrono::filetime_epoch +
          xe::chrono::hundrednanoseconds{int64_t(attribute.value)};
      const auto day = date::floor<date::days>(time);
      const date::year_month_day calendar{day};
      const date::hh_mm_ss clock{date::floor<std::chrono::minutes>(time - day)};
      return fmt::format("{:04}-{:02}-{:02} {:02}:{:02} UTC",
                         int(calendar.year()), unsigned(calendar.month()),
                         unsigned(calendar.day()), clock.hours().count(),
                         clock.minutes().count());
    }
  }
  return std::nullopt;
}

}  // namespace

std::vector<uint8_t> SerializeSession(const SessionDescription& session) {
  std::vector<uint8_t> out{kDescriptionVersion};
  out.insert(out.end(), session.info.begin(), session.info.end());
  for (uint32_t value :
       {session.flags, session.open_public_slots, session.open_private_slots,
        session.filled_public_slots, session.filled_private_slots}) {
    Append(out, value, 4);
  }
  Append(out, session.attributes.size(), 2);
  for (const auto& attribute : session.attributes) {
    Append(out, attribute.id, 4);
    Append(out, attribute.value, 8);
    Append(out, attribute.data.size(), 2);
    out.insert(out.end(), attribute.data.begin(), attribute.data.end());
  }
  return out;
}

std::optional<SessionDescription> ParseSession(std::span<const uint8_t> bytes) {
  Reader reader(bytes);
  if (reader.Read(1) != kDescriptionVersion) {
    return std::nullopt;
  }
  SessionDescription session;
  const auto info = reader.Take(session.info.size());
  if (!info) {
    return std::nullopt;
  }
  std::ranges::copy(*info, session.info.begin());
  for (uint32_t* field :
       {&session.flags, &session.open_public_slots, &session.open_private_slots,
        &session.filled_public_slots, &session.filled_private_slots}) {
    const auto value = reader.Read(4);
    if (!value) {
      return std::nullopt;
    }
    *field = uint32_t(*value);
  }
  const auto count = reader.Read(2);
  if (!count) {
    return std::nullopt;
  }
  for (uint64_t i = 0; i < *count; ++i) {
    const auto id = reader.Read(4);
    const auto value = reader.Read(8);
    const auto size = reader.Read(2);
    if (!id || !value || !size) {
      return std::nullopt;
    }
    const auto data = reader.Take(*size);
    if (!data) {
      return std::nullopt;
    }
    session.attributes.push_back(
        {uint32_t(*id), *value, {data->begin(), data->end()}});
  }
  if (!reader.empty()) {
    return std::nullopt;
  }
  return session;
}

std::vector<std::pair<std::string, std::string>> PublicAttributes(
    uint32_t game_type, std::span<const SessionAttribute> attributes,
    const std::function<std::string(uint32_t id)>& name,
    const std::function<std::string(uint32_t id, uint32_t value)>& value_name,
    const std::function<bool(uint32_t id)>& names_values) {
  const auto named = [&](uint32_t id, std::string_view otherwise) {
    std::string text = name(id);
    return text.empty() ? std::string(otherwise) : text;
  };
  std::string type = value_name(kContextGameType, game_type);
  if (type.empty()) {
    type = game_type == kGameTypeRanked ? "Ranked Match" : "Player Match";
  }
  std::vector<std::pair<std::string, std::string>> words{
      {named(kContextGameType, "Game Type"), std::move(type)}};
  std::vector<std::pair<std::string, std::string>> own;
  for (const auto& attribute : attributes) {
    // Some titles keep a player's XUID in a property, which isn't anyone's to
    // read.
    if ((attribute.id & kSystemScope && attribute.id != kContextGameMode) ||
        (TypeOf(attribute.id) == kInt64 && IsValidXUID(attribute.value))) {
      continue;
    }
    auto value = WordValue(attribute, value_name);
    if (!value) {
      continue;
    }
    if (attribute.id == kContextGameMode) {
      words.emplace_back(named(attribute.id, "Game Mode"), std::move(*value));
      continue;
    }
    // What a title doesn't name or word means nothing to anyone else.
    std::string attribute_name = name(attribute.id);
    if (!attribute_name.empty() &&
        (TypeOf(attribute.id) != kContext || names_values(attribute.id))) {
      own.emplace_back(std::move(attribute_name), std::move(*value));
    }
  }
  words.insert(words.end(), own.begin(), own.end());
  return words;
}

std::vector<SessionDescription> FindSessions(
    const util::MatchmakingQuery& query,
    std::vector<SessionDescription> sessions,
    std::span<const SessionAttribute> parameters, uint32_t users,
    uint32_t max_results) {
  const auto held_back = [&](const SessionDescription& session) {
    return !(session.flags & kMatchmaking) ||
           session.open_public_slots < users ||
           FailedFilter(query, session, parameters);
  };
  std::erase_if(sessions, held_back);
  const auto before = [&](const SessionDescription& a,
                          const SessionDescription& b) {
    for (const auto& sort : query.sorts) {
      const auto a_key = SortKey(sort, a, parameters);
      const auto b_key = SortKey(sort, b, parameters);
      if (!a_key || !b_key) {
        if (a_key.has_value() != b_key.has_value()) {
          return a_key.has_value();
        }
        continue;
      }
      const auto order = Compare(*a_key, *b_key);
      if (order < 0 || order > 0) {
        return sort.order == util::MatchmakingQuery::Order::kDescending
                   ? order > 0
                   : order < 0;
      }
    }
    return false;
  };
  std::ranges::stable_sort(sessions, before);
  if (query.max_results) {
    max_results = std::min(max_results, query.max_results);
  }
  if (sessions.size() > max_results) {
    sessions.resize(max_results);
  }
  for (auto& session : sessions) {
    std::vector<SessionAttribute> returned;
    for (uint32_t id : query.returns) {
      if (const auto* attribute = Find(session.attributes, id)) {
        returned.push_back(*attribute);
      } else if (TypeOf(id) == kString) {
        returned.push_back({id, 0, {0, 0}});
      } else {
        returned.push_back({id, 0, {}});
      }
    }
    // Titles read the host's gamertag from every result, even when the query
    // doesn't return it.
    if (std::ranges::find(query.returns, kGamerHostname) ==
        query.returns.end()) {
      if (const auto* hostname = Find(session.attributes, kGamerHostname)) {
        returned.push_back(*hostname);
      }
    }
    session.attributes = std::move(returned);
  }
  return sessions;
}

std::map<std::string, uint32_t> HeldBack(
    const util::MatchmakingQuery& query,
    std::span<const SessionDescription> sessions,
    std::span<const SessionAttribute> parameters, uint32_t users,
    const std::function<std::string(uint32_t id)>& name) {
  std::map<std::string, uint32_t> reasons;
  for (const auto& session : sessions) {
    if (!(session.flags & kMatchmaking)) {
      ++reasons["not open to matchmaking"];
    } else if (session.open_public_slots < users) {
      ++reasons["full"];
    } else if (const auto* filter = FailedFilter(query, session, parameters)) {
      const uint32_t id = filter->attribute;
      const auto host = *Value(session.attributes, id);
      const auto wanted = filter->parameter
                              ? *Value(parameters, *filter->parameter)
                              : Number(filter->value);
      // Some titles keep a player's XUID in a property.
      const auto is_xuid = [id](const Number& number) {
        const auto* value = std::get_if<int64_t>(&number);
        return TypeOf(id) == kInt64 && value && IsValidXUID(uint64_t(*value));
      };
      ++reasons[is_xuid(host) || is_xuid(wanted)
                    ? fmt::format("{} doesn't match", name(id))
                    : fmt::format("{} is {} (wants {} {})", name(id),
                                  Text(host), Sign(filter->comparison),
                                  Text(wanted))];
    }
  }
  return reasons;
}

uint32_t WriteSearchResults(std::span<const SessionDescription> sessions,
                            std::span<uint8_t> buffer, uint32_t guest_address) {
  size_t cursor = kHeaderSize + sessions.size() * kResultSize;
  if (buffer.size() < cursor) {
    return kInsufficientBuffer;
  }
  Store32(buffer, 0, uint32_t(sessions.size()));
  Store32(buffer, 4, guest_address + uint32_t(kHeaderSize));
  for (size_t i = 0; i < sessions.size(); ++i) {
    const auto& session = sessions[i];
    const size_t result = kHeaderSize + i * kResultSize;
    std::memset(&buffer[result], 0, kResultSize);
    std::ranges::copy(session.info, buffer.begin() + result);
    Store32(buffer, result + 0x3C, session.open_public_slots);
    Store32(buffer, result + 0x40, session.open_private_slots);
    Store32(buffer, result + 0x44, session.filled_public_slots);
    Store32(buffer, result + 0x48, session.filled_private_slots);
    if (session.attributes.empty()) {
      continue;
    }
    const auto context_count = size_t(
        std::ranges::count_if(session.attributes, [](const auto& attribute) {
          return TypeOf(attribute.id) == kContext;
        }));
    const size_t property_count = session.attributes.size() - context_count;
    const size_t contexts = cursor;
    const size_t properties = contexts + context_count * kContextSize;
    size_t data = properties + property_count * kPropertySize;
    if (data > buffer.size()) {
      return kInsufficientBuffer;
    }
    size_t context = contexts;
    size_t property = properties;
    for (const auto& attribute : session.attributes) {
      if (TypeOf(attribute.id) == kContext) {
        Store32(buffer, context, attribute.id);
        Store32(buffer, context + 4, uint32_t(attribute.value));
        context += kContextSize;
        continue;
      }
      std::memset(&buffer[property], 0, kPropertySize);
      Store32(buffer, property, attribute.id);
      buffer[property + 8] = uint8_t(TypeOf(attribute.id));
      if (HasData(attribute.id)) {
        if (buffer.size() - data < attribute.data.size()) {
          return kInsufficientBuffer;
        }
        Store32(buffer, property + 0x10, uint32_t(attribute.data.size()));
        Store32(buffer, property + 0x14, guest_address + uint32_t(data));
        std::ranges::copy(attribute.data, buffer.begin() + data);
        data += attribute.data.size();
      } else if (TypeOf(attribute.id) == kInt32 ||
                 TypeOf(attribute.id) == kFloat) {
        Store32(buffer, property + 0x10, uint32_t(attribute.value));
      } else {
        Store64(buffer, property + 0x10, attribute.value);
      }
      property += kPropertySize;
    }
    Store32(buffer, result + 0x4C, uint32_t(property_count));
    Store32(buffer, result + 0x50, uint32_t(context_count));
    Store32(buffer, result + 0x54, guest_address + uint32_t(properties));
    Store32(buffer, result + 0x58, guest_address + uint32_t(contexts));
    cursor = (data + 3) & ~size_t(3);
  }
  return 0;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
