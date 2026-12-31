/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/leaderboard_store.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <stop_token>
#include <system_error>
#include <utility>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/rapidjson/include/rapidjson/document.h"
#include "third_party/rapidjson/include/rapidjson/stringbuffer.h"
#include "third_party/rapidjson/include/rapidjson/writer.h"
#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/net/nostr/seal.h"

namespace xe::net {
namespace {

// The most that common relays send of a filter's matches.
constexpr size_t kPageSize = 500;
// No relay sends fewer than this many if it holds more.
constexpr size_t kSmallestPage = 100;
constexpr size_t kMaxPages = 20;
// How many seconds the clocks of other players may be ahead. Records dated
// later would win over those made since.
constexpr int64_t kMaxAhead = 60;
// The kind of kept records of what was written without an answer of the relays.
// Those are never published.
constexpr uint32_t kPendingKind = kStandingKind + 1;

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

const std::string* FindTag(const nostr::Event& event, std::string_view name) {
  for (const auto& tag : event.tags) {
    if (tag.size() >= 2 && tag[0] == name) {
      return &tag[1];
    }
  }
  return nullptr;
}

std::string ViewName(uint32_t view) { return fmt::format("{:08X}", view); }

// NIP-01 keeps the newest, then the lowest id.
bool Replaces(const nostr::Event& event, const nostr::Event& other) {
  return event.created_at != other.created_at
             ? event.created_at > other.created_at
             : event.id < other.id;
}

// What a seal authenticates besides the XUID, so it only opens as its
// player's.
std::vector<uint8_t> SealContext(const nostr::PublicKey& player) {
  const std::string kind = std::to_string(kStandingKind);
  std::vector<uint8_t> context(kind.begin(), kind.end());
  context.insert(context.end(), player.begin(), player.end());
  return context;
}

const rapidjson::Value* Member(const rapidjson::Value& object, const char* name,
                               bool (rapidjson::Value::*is)() const) {
  const auto member = object.FindMember(name);
  return member != object.MemberEnd() && (member->value.*is)() ? &member->value
                                                               : nullptr;
}

std::string_view View(const rapidjson::Value& value) {
  return {value.GetString(), value.GetStringLength()};
}

std::optional<int64_t> ReadInteger(const rapidjson::Value& value) {
  const std::string_view text = View(value);
  int64_t number = 0;
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), number);
  if (error != std::errc() || end != text.data() + text.size()) {
    return std::nullopt;
  }
  return number;
}

}  // namespace

struct LeaderboardStore::State {
  using Records = std::map<std::string, nostr::Event, std::less<>>;

  struct Player {
    std::optional<nostr::Keys> keys;
    std::filesystem::path file;
    // By view name.
    Records kept;
    // What was written without an answer of the relays, not in |kept|.
    Records pending;
  };

  // Gives |player|'s record's new content from the current one, null for none.
  // |known| is false when the relays may hold another.
  using Change = std::function<std::optional<std::string>(
      const nostr::PublicKey& player, const nostr::Event* current, bool known)>;

  // What a relay sent of a page.
  struct Page {
    size_t records = 0;
    // How far it reached.
    std::optional<int64_t> oldest;
    // Whether that's all of it.
    bool whole = false;
    // Whether nothing more comes, as when the relay refused.
    bool done = false;
  };

  struct Search {
    std::vector<nostr::Filter> filters;
    // Those whose records come by a filter of their own, so they don't tell
    // how far a page reached.
    std::set<nostr::PublicKey> apart;
    nostr::RelayPool::SubscriptionId subscription = 0;
    std::chrono::steady_clock::time_point started;
    size_t pages = 0;
    // The current page by relay.
    std::map<std::string, Page, std::less<>> sent;
    // The relays that hold more than the pages before it.
    std::set<std::string> behind;
    // The relays that sent all of their first page.
    std::set<std::string> answered;
    // The newest record of each player on each view.
    std::map<std::pair<nostr::PublicKey, std::string>, nostr::Event> records;

    // For a write or a restore.
    Player* player = nullptr;
    // For a restore, which lasts until a relay answers.
    bool restores = false;
    // For a write.
    std::string view;
    Change change;
    // For anything else, run without the lock.
    std::function<void(const Search& search)> done;
  };

  explicit State(Config config)
      : config(std::move(config)),
        key(nostr::Derive(this->config.title_secret,
                          "xenia leaderboards xuid")),
        title(fmt::format("{:08X}", this->config.title_id)),
        title_key(
            nostr::Derive(std::vector<uint8_t>(title.begin(), title.end()),
                          "xenia title leaderboards xuid")) {}

  // Null when |name| can't sign. Not under the lock.
  Player* FindPlayer(std::string_view name) {
    {
      std::lock_guard lock(mutex);
      const auto found = players.find(name);
      if (found != players.end()) {
        return found->second->keys ? found->second.get() : nullptr;
      }
    }
    auto player = std::make_unique<Player>();
    if (const auto secret = config.player_secret(name)) {
      player->keys = nostr::Keys::FromSecret(
          nostr::Derive(*secret, fmt::format("xenia leaderboards {}", title)));
    }
    if (player->keys) {
      player->file = config.player_file(name);
      Load(*player);
    }
    std::lock_guard lock(mutex);
    const auto [made, inserted] =
        players.try_emplace(std::string(name), std::move(player));
    return made->second->keys ? made->second.get() : nullptr;
  }

  void Load(Player& player) const {
    std::ifstream in(player.file, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
      const auto message =
          nostr::ParseRelayMessage("[\"EVENT\",\"\"," + line + "]");
      if (!message || message->event.pubkey != player.keys->public_key() ||
          !(IsRecord(message->event) ||
            IsRecord(message->event, kPendingKind)) ||
          !nostr::Verify(message->event)) {
        XELOGW("Leaderboards: skipped a damaged kept record");
        continue;
      }
      auto& records =
          message->event.kind == kPendingKind ? player.pending : player.kept;
      records.insert_or_assign(*FindTag(message->event, "d"), message->event);
    }
  }

  // Writes |player|'s file. Under the lock.
  static bool Save(const Player& player) {
    std::error_code error;
    std::filesystem::create_directories(player.file.parent_path(), error);
    // Whole or not at all.
    auto partial = player.file;
    partial += ".partial";
    std::ofstream out(partial, std::ios::binary | std::ios::trunc);
    for (const Records* records : {&player.kept, &player.pending}) {
      for (const auto& [view, event] : *records) {
        out << nostr::EventJson(event) << '\n';
      }
    }
    out.close();
    if (!out) {
      error = std::make_error_code(std::errc::io_error);
    } else {
      std::filesystem::rename(partial, player.file, error);
    }
    if (error) {
      XELOGW("Leaderboards: can't keep the player's records: {}",
             error.message());
    }
    return !error;
  }

  bool IsRecord(const nostr::Event& event,
                uint32_t kind = kStandingKind) const {
    const std::string* event_title = FindTag(event, "t");
    return event.kind == kind && event_title && *event_title == title &&
           FindTag(event, "d");
  }

  nostr::Event MakeRecord(const Player& player, const std::string& view,
                          std::string content, int64_t created_at,
                          bool pending = false) const {
    nostr::Event record;
    record.created_at = created_at;
    record.kind = pending ? kPendingKind : kStandingKind;
    record.tags = {{"d", view}, {"t", title}};
    record.content = std::move(content);
    nostr::Sign(record, *player.keys);
    return record;
  }

  std::string Content(const Standing& standing,
                      const nostr::PublicKey& player) const {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    const auto string = [&](std::string_view text) {
      writer.String(text.data(), rapidjson::SizeType(text.size()));
    };
    std::array<uint8_t, 8> xuid;
    for (size_t i = 0; i < xuid.size(); ++i) {
      xuid[i] = uint8_t(standing.xuid >> (56 - 8 * i));
    }
    writer.StartObject();
    writer.Key("view");
    string(standing.view_name);
    if (standing.hidden) {
      writer.Key("hidden");
      writer.Bool(true);
    }
    if (standing.lowest_first) {
      writer.Key("lowest_first");
      writer.Bool(true);
    }
    writer.Key("gamertag");
    string(standing.gamertag);
    writer.Key("xuid");
    string(nostr::Seal(key, xuid, SealContext(player)));
    writer.Key("title_xuid");
    string(nostr::Seal(title_key, xuid, SealContext(player)));
    // Also when shown, as older records don't tell.
    writer.Key("rating_hidden");
    writer.Bool(standing.rating_hidden);
    // Integers are strings, as JavaScript rounds large ones.
    if (standing.rating) {
      writer.Key("rating");
      string(std::to_string(*standing.rating));
    }
    writer.Key("columns");
    writer.StartArray();
    for (const Standing::Column& column : standing.columns) {
      writer.StartObject();
      writer.Key("id");
      writer.Uint(column.id);
      writer.Key("type");
      writer.Uint(column.type);
      writer.Key("name");
      string(column.name);
      if (column.hidden) {
        writer.Key("hidden");
        writer.Bool(true);
      }
      writer.Key("value");
      if (const auto* integer = std::get_if<int64_t>(&column.value)) {
        string(std::to_string(*integer));
      } else {
        const double number = std::get<double>(column.value);
        writer.Double(std::isfinite(number) ? number : 0.0);
      }
      writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    return {buffer.GetString(), buffer.GetSize()};
  }

  // Nullopt for a record that is empty, or whose XUID neither key opens.
  std::optional<Standing> ReadStanding(const nostr::Event& event) const {
    rapidjson::Document document;
    // Iterative, as nesting too deep would overflow the stack otherwise.
    document.Parse<rapidjson::kParseIterativeFlag |
                   rapidjson::kParseFullPrecisionFlag>(event.content.data(),
                                                       event.content.size());
    if (document.HasParseError() || !document.IsObject()) {
      return std::nullopt;
    }
    using Value = rapidjson::Value;
    const Value* view = Member(document, "view", &Value::IsString);
    const Value* gamertag = Member(document, "gamertag", &Value::IsString);
    const Value* rating = Member(document, "rating", &Value::IsString);
    const Value* columns = Member(document, "columns", &Value::IsArray);
    if (!view || !gamertag || !columns) {
      return std::nullopt;
    }
    const auto open = [&](const nostr::Bytes32& key, const char* name) {
      const Value* sealed = Member(document, name, &Value::IsString);
      return sealed ? nostr::Open(key, View(*sealed), SealContext(event.pubkey))
                    : std::nullopt;
    };
    auto xuid = open(title_key, "title_xuid");
    if (!xuid) {
      xuid = open(key, "xuid");
    }
    if (!xuid || xuid->size() != 8) {
      return std::nullopt;
    }
    Standing standing;
    standing.view_name = View(*view);
    standing.hidden = Member(document, "hidden", &Value::IsTrue);
    standing.lowest_first = Member(document, "lowest_first", &Value::IsTrue);
    standing.rating_hidden = Member(document, "rating_hidden", &Value::IsTrue);
    standing.gamertag = View(*gamertag);
    for (const uint8_t byte : *xuid) {
      standing.xuid = standing.xuid << 8 | byte;
    }
    if (rating) {
      standing.rating = ReadInteger(*rating);
      if (!standing.rating) {
        return std::nullopt;
      }
    }
    for (const Value& entry : columns->GetArray()) {
      if (!entry.IsObject()) {
        return std::nullopt;
      }
      const Value* id = Member(entry, "id", &Value::IsUint);
      const Value* type = Member(entry, "type", &Value::IsUint);
      const Value* name = Member(entry, "name", &Value::IsString);
      const auto value = entry.FindMember("value");
      if (!id || id->GetUint() > UINT16_MAX || !type ||
          type->GetUint() > UINT8_MAX || !name || value == entry.MemberEnd()) {
        return std::nullopt;
      }
      Standing::Column column{
          uint16_t(id->GetUint()), uint8_t(type->GetUint()), int64_t(0),
          std::string(View(*name)),
          Member(entry, "hidden", &Value::IsTrue) != nullptr};
      if (value->value.IsNumber()) {
        column.value = value->value.GetDouble();
      } else if (value->value.IsString()) {
        const auto integer = ReadInteger(value->value);
        if (!integer) {
          return std::nullopt;
        }
        column.value = *integer;
      } else {
        return std::nullopt;
      }
      standing.columns.push_back(std::move(column));
    }
    standing.updated_at = event.created_at;
    standing.player = event.pubkey;
    return standing;
  }

  nostr::Filter RecordFilter(const std::string* view) const {
    nostr::Filter filter;
    filter.kinds = {kStandingKind};
    filter.tags = {{'t', {title}}};
    if (view) {
      filter.tags.push_back({'d', {*view}});
    }
    filter.limit = kPageSize;
    return filter;
  }

  // Under the lock.
  void Begin(Search search) {
    const uint64_t id = next_search++;
    Ask(id, searches.emplace(id, std::move(search)).first->second);
  }

  // Asks the relays for the next page. Under the lock.
  void Ask(uint64_t id, Search& search) {
    search.started = std::chrono::steady_clock::now();
    search.sent.clear();
    const size_t page = ++search.pages;
    const auto find = [this, id, page]() -> Search* {
      const auto found = searches.find(id);
      return found != searches.end() && found->second.pages == page
                 ? &found->second
                 : nullptr;
    };
    nostr::RelayPool::Handlers handlers;
    handlers.event = [this, find](const nostr::Event& event) {
      std::lock_guard lock(mutex);
      Search* search = find();
      if (search && IsRecord(event)) {
        Take(*search, event);
      }
    };
    handlers.sent = [this, find](std::string_view relay,
                                 const nostr::Event& event) {
      std::lock_guard lock(mutex);
      if (Search* search = find()) {
        Page& page = search->sent[std::string(relay)];
        ++page.records;
        if (!search->apart.contains(event.pubkey)) {
          page.oldest = std::min(page.oldest.value_or(event.created_at),
                                 event.created_at);
        }
      }
    };
    handlers.end_of_stored = [this, find](std::string_view relay) {
      std::lock_guard lock(mutex);
      if (Search* search = find()) {
        Page& page = search->sent[std::string(relay)];
        page.whole = page.done = true;
        if (search->pages == 1) {
          if (search->restores && search->answered.empty()) {
            search->started = std::chrono::steady_clock::now();
          }
          search->answered.emplace(relay);
        }
      }
    };
    handlers.closed = [this, find](std::string_view relay) {
      std::lock_guard lock(mutex);
      if (Search* search = find()) {
        search->sent[std::string(relay)].done = true;
      }
    };
    search.subscription =
        config.relays->Subscribe(search.filters, std::move(handlers));
  }

  // Under the lock.
  static void Take(Search& search, const nostr::Event& event) {
    const auto [record, added] =
        search.records.try_emplace({event.pubkey, *FindTag(event, "d")}, event);
    if (!added && Replaces(event, record->second)) {
      record->second = event;
    }
  }

  // The newest of |player|'s record of |view| that's kept and what the relays
  // sent, null for none. Under the lock.
  static const nostr::Event* Newest(const Player& player,
                                    const std::string& view,
                                    const Search& search) {
    const auto sent = search.records.find({player.keys->public_key(), view});
    const auto kept = player.kept.find(view);
    if (sent == search.records.end()) {
      return kept != player.kept.end() ? &kept->second : nullptr;
    }
    return kept == player.kept.end() || Replaces(sent->second, kept->second)
               ? &sent->second
               : &kept->second;
  }

  // Whether no relay that may still answer is left. Under the lock.
  bool Complete(const Search& search) const {
    return search.answered.size() >= config.relays->reachable();
  }

  // Whether the relays told what |search|'s write adds to. Under the lock.
  bool Known(const Search& search) const {
    return !search.answered.empty() &&
           !search.player->pending.contains(search.view) &&
           (Newest(*search.player, search.view, search) || Complete(search));
  }

  // Whether the page may still get more. Under the lock.
  bool Waiting(const Search& search) const {
    const auto elapsed = std::chrono::steady_clock::now() - search.started;
    if (search.answered.empty()) {
      // The pool asks relays that refused or weren't connected again.
      return search.restores ||
             (elapsed < config.max_search && config.relays->reachable());
    }
    if (elapsed >= (search.restores ? config.max_restore : config.max_search)) {
      return false;
    }
    if (search.pages > 1) {
      return std::ranges::any_of(search.behind, [&](const std::string& relay) {
        const auto page = search.sent.find(relay);
        return page == search.sent.end() || !page->second.done;
      });
    }
    // One that hasn't answered may hold what the others lost.
    if ((search.restores ||
         (search.change && !Newest(*search.player, search.view, search))) &&
        !Complete(search)) {
      return true;
    }
    const size_t done = std::ranges::count_if(
        search.sent, [](const auto& page) { return page.second.done; });
    return elapsed < config.min_search || done < config.relays->connected();
  }

  // Goes on to the next page if there may be one. Under the lock.
  bool NextPage(uint64_t id, Search& search) {
    if (search.pages >= kMaxPages) {
      return false;
    }
    // From the newest date any of them reached, so none skips what it holds
    // between that and what another reached.
    std::optional<int64_t> until;
    search.behind.clear();
    for (const auto& [relay, page] : search.sent) {
      if (page.whole && page.oldest && page.records >= kSmallestPage) {
        search.behind.insert(relay);
        until = std::max(until.value_or(*page.oldest), *page.oldest);
      }
    }
    if (!until) {
      return false;
    }
    // One that got no further has more of one second than a page holds, so the
    // next leaves that second out.
    if (search.filters[0].until == until) {
      --*until;
    }
    for (nostr::Filter& filter : search.filters) {
      filter.until = until;
    }
    Ask(id, search);
    return true;
  }

  // Ends the searches that are done. Not under the lock.
  void EndDone() {
    std::vector<nostr::RelayPool::SubscriptionId> ended;
    std::vector<Search> done;
    {
      std::lock_guard lock(mutex);
      // What the writes that aren't done are to, which later ones wait for.
      std::set<std::pair<Player*, std::string>> writing;
      for (auto entry = searches.begin(); entry != searches.end();) {
        auto& [id, search] = *entry;
        const std::pair written(search.player, search.view);
        bool waits =
            Waiting(search) || (search.change && writing.contains(written));
        if (!waits) {
          ended.push_back(search.subscription);
          waits = NextPage(id, search);
        }
        if (!waits) {
          done.push_back(std::move(search));
          entry = searches.erase(entry);
          continue;
        }
        if (search.change) {
          writing.insert(written);
        }
        ++entry;
      }
    }
    // Not under the lock, which their handlers take.
    for (const nostr::RelayPool::SubscriptionId subscription : ended) {
      config.relays->Unsubscribe(subscription);
    }
    for (const Search& search : done) {
      Finish(search);
    }
  }

  // Whether a write still waits for what the connected relays tell.
  bool AwaitsAnswer() {
    std::lock_guard lock(mutex);
    return config.relays->connected() &&
           std::ranges::any_of(searches, [this](const auto& entry) {
             const Search& search = entry.second;
             return search.change &&
                    !search.player->pending.contains(search.view) &&
                    !Known(search);
           });
  }

  // Not under the lock.
  void Finish(const Search& search) {
    if (!search.change) {
      search.done(search);
      return;
    }
    Write(search);
    bool restore;
    {
      std::lock_guard lock(mutex);
      restore = search.answered.empty() ||
                search.player->pending.contains(search.view);
    }
    if (restore) {
      Restore(*search.player);
    }
  }

  // Not under the lock.
  void Restore(Player& player) {
    std::lock_guard lock(mutex);
    if ((player.kept.empty() && player.pending.empty()) ||
        std::ranges::any_of(searches, [&](const auto& entry) {
          return entry.second.restores && entry.second.player == &player;
        })) {
      return;
    }
    Search search;
    search.player = &player;
    search.restores = true;
    search.filters = {RecordFilter(nullptr)};
    search.filters[0].authors = {player.keys->public_key()};
    search.done = [this, &player](const Search& search) {
      std::lock_guard lock(mutex);
      std::set<std::string> views;
      for (const Records* records : {&player.kept, &player.pending}) {
        for (const auto& [view, record] : *records) {
          views.insert(view);
        }
      }
      for (const std::string& view : views) {
        if (AddPending(player, view, search)) {
          Sync(player, view, search);
        }
      }
    };
    Begin(std::move(search));
  }

  // |player|'s record of |view| once |pending| is added to |known|, null for
  // none. Nullopt when the title doesn't have the view.
  std::optional<nostr::Event> Combine(const Player& player,
                                      const std::string& view,
                                      const nostr::Event* known,
                                      const nostr::Event& pending) const {
    if (!known) {
      return MakeRecord(player, view, pending.content, pending.created_at);
    }
    // Newer than either, so relays keep it instead.
    const int64_t created_at =
        std::max(known->created_at + 1, pending.created_at);
    const bool known_newer = Replaces(*known, pending);
    const auto known_standing = ReadStanding(*known);
    const auto pending_standing = ReadStanding(pending);
    if (!known_standing || !pending_standing) {
      // Nothing from before a reset counts.
      return known_newer
                 ? *known
                 : MakeRecord(player, view, pending.content, created_at);
    }
    uint32_t id = 0;
    std::from_chars(view.data(), view.data() + view.size(), id, 16);
    auto combined =
        config.combine(id, known_newer ? *pending_standing : *known_standing,
                       known_newer ? *known_standing : *pending_standing);
    if (!combined) {
      return std::nullopt;
    }
    combined->updated_at = known_standing->updated_at;
    combined->player = known_standing->player;
    if (*combined == *known_standing) {
      return *known;
    }
    return MakeRecord(player, view,
                      Content(*combined, player.keys->public_key()),
                      created_at);
  }

  // Adds what's pending of |player| on |view| to the record of it. False when
  // that can't be saved, as it would be added again later. Under the lock.
  bool AddPending(Player& player, const std::string& view,
                  const Search& search) const {
    const auto pending = player.pending.find(view);
    if (pending == player.pending.end()) {
      return true;
    }
    auto combined =
        Combine(player, view, Newest(player, view, search), pending->second);
    if (!combined) {
      return true;
    }
    Player before = player;
    player.kept.insert_or_assign(view, std::move(*combined));
    player.pending.erase(pending);
    if (!Save(player)) {
      player = std::move(before);
      return false;
    }
    return true;
  }

  // Keeps |player|'s newest record of |view|, publishing it if the relays
  // answered without it. Under the lock.
  void Sync(Player& player, const std::string& view, const Search& search) {
    const nostr::Event* newest = Newest(player, view, search);
    if (!newest) {
      return;
    }
    const nostr::Event record = *newest;
    const auto kept = player.kept.find(view);
    if (kept == player.kept.end() || kept->second.id != record.id) {
      player.kept.insert_or_assign(view, record);
      Save(player);
    }
    const auto sent = search.records.find({player.keys->public_key(), view});
    if (sent != search.records.end() ? sent->second.id != record.id
                                     : !search.answered.empty()) {
      Publish(record);
    }
  }

  // Under the lock.
  void Publish(const nostr::Event& record) {
    config.relays->Publish(record);
    published = true;
  }

  // Only the store's thread writes, one record after another. Not under the
  // lock.
  void Write(const Search& search) {
    Player& player = *search.player;
    std::optional<nostr::Event> current;
    bool known;
    // Newer than the current ones, so relays keep it instead.
    int64_t created_at = Now();
    {
      std::lock_guard lock(mutex);
      const nostr::Event* newest = Newest(player, search.view, search);
      const auto found = player.pending.find(search.view);
      const nostr::Event* pending =
          found != player.pending.end() ? &found->second : nullptr;
      known = Known(search);
      if (const nostr::Event* record = known ? newest : pending) {
        current = *record;
      }
      for (const nostr::Event* record : {newest, pending}) {
        if (record) {
          created_at = std::max(created_at, record->created_at + 1);
        }
      }
    }
    auto content = search.change(player.keys->public_key(),
                                 current ? &*current : nullptr, known);
    std::lock_guard lock(mutex);
    if (!content) {
      Sync(player, search.view, search);
      return;
    }
    // A reset holds whatever the relays have.
    if (!known && !content->empty()) {
      player.pending.insert_or_assign(
          search.view, MakeRecord(player, search.view, std::move(*content),
                                  created_at, /*pending=*/true));
      Save(player);
      return;
    }
    const nostr::Event record =
        MakeRecord(player, search.view, std::move(*content), created_at);
    player.kept.insert_or_assign(search.view, record);
    player.pending.erase(search.view);
    Save(player);
    Publish(record);
  }

  bool BeginWrite(std::string_view name, uint32_t view, Change change) {
    Player* player = FindPlayer(name);
    if (!player) {
      return false;
    }
    Search search;
    search.player = player;
    search.view = ViewName(view);
    search.change = std::move(change);
    search.filters = {RecordFilter(&search.view)};
    search.filters[0].authors = {player->keys->public_key()};
    std::lock_guard lock(mutex);
    Begin(std::move(search));
    return true;
  }

  const Config config;
  // Seals XUIDs.
  const nostr::Bytes32 key;
  const std::string title;
  // Seals them too, as editions of a title may have secrets of their own.
  const nostr::Bytes32 title_key;
  std::mutex mutex;
  std::map<std::string, std::unique_ptr<Player>, std::less<>> players;
  // By when they began, so writes end in order.
  std::map<uint64_t, Search> searches;
  uint64_t next_search = 1;
  // Whether any record was published.
  bool published = false;
};

LeaderboardStore::LeaderboardStore(Config config)
    : state_(std::make_unique<State>(std::move(config))) {
  thread_ = std::jthread([state = state_.get()](std::stop_token stop) {
    threading::set_name("Leaderboards");
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    while (!stop.stop_requested()) {
      wake.wait_for(lock, stop, std::chrono::milliseconds(50),
                    [] { return false; });
      state->EndDone();
    }
  });
}

LeaderboardStore::~LeaderboardStore() {
  const auto deadline =
      std::chrono::steady_clock::now() + state_->config.max_search;
  while (state_->AwaitsAnswer() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  thread_.request_stop();
  thread_.join();
  std::map<uint64_t, State::Search> searches;
  {
    std::lock_guard lock(state_->mutex);
    searches.swap(state_->searches);
  }
  // Not under the lock, which their handlers take.
  for (const auto& [id, search] : searches) {
    state_->config.relays->Unsubscribe(search.subscription);
    if (search.change) {
      state_->Write(search);
    }
  }
  // Also what the thread published just before it ended.
  if (state_->published) {
    state_->config.relays->Flush(std::chrono::milliseconds(1000));
  }
}

void LeaderboardStore::Restore(std::string_view name) {
  if (State::Player* player = state_->FindPlayer(name)) {
    state_->Restore(*player);
  }
}

bool LeaderboardStore::Write(std::string_view player, uint32_t view,
                             Update update) {
  State* state = state_.get();
  return state->BeginWrite(
      player, view,
      [state, update = std::move(update)](
          const nostr::PublicKey& key, const nostr::Event* current,
          bool known) -> std::optional<std::string> {
        const auto standing =
            current ? state->ReadStanding(*current) : std::nullopt;
        auto updated = update(standing ? &*standing : nullptr);
        if (!updated) {
          return std::nullopt;
        }
        if (standing) {
          updated->updated_at = standing->updated_at;
          updated->player = standing->player;
          if (*updated == *standing) {
            return std::nullopt;
          }
        }
        return state->Content(*updated, key);
      });
}

bool LeaderboardStore::Reset(std::string_view player, uint32_t view) {
  return state_->BeginWrite(
      player, view,
      [](const nostr::PublicKey&, const nostr::Event* current,
         bool known) -> std::optional<std::string> {
        if (known && (!current || current->content.empty())) {
          return std::nullopt;
        }
        return "";
      });
}

void LeaderboardStore::Read(uint32_t view,
                            const std::vector<std::string>& players,
                            ReadDone done) {
  State* state = state_.get();
  std::vector<State::Player*> own;
  for (const std::string& name : players) {
    if (State::Player* player = state->FindPlayer(name)) {
      own.push_back(player);
    }
  }
  const std::string name = ViewName(view);
  State::Search search;
  search.filters = {state->RecordFilter(&name)};
  if (!own.empty()) {
    search.filters.push_back(state->RecordFilter(&name));
    for (const State::Player* player : own) {
      search.filters[1].authors.push_back(player->keys->public_key());
      search.apart.insert(player->keys->public_key());
    }
  }
  search.done = [state, own = std::move(own), name,
                 done = std::move(done)](const State::Search& search) {
    std::map<nostr::PublicKey, nostr::Event> records;
    for (const auto& [address, record] : search.records) {
      if (address.second == name) {
        records.emplace(address.first, record);
      }
    }
    std::vector<State::Player*> pending;
    {
      std::lock_guard lock(state->mutex);
      for (State::Player* player : own) {
        state->Sync(*player, name, search);
        const nostr::Event* newest = State::Newest(*player, name, search);
        std::optional<nostr::Event> record =
            newest ? std::optional(*newest) : std::nullopt;
        if (const auto found = player->pending.find(name);
            found != player->pending.end()) {
          pending.push_back(player);
          if (auto combined =
                  state->Combine(*player, name, newest, found->second)) {
            record = std::move(combined);
          }
        }
        if (record) {
          records.insert_or_assign(record->pubkey, std::move(*record));
        }
      }
    }
    for (State::Player* player : pending) {
      state->Restore(*player);
    }
    std::map<uint64_t, Standing> by_xuid;
    const auto precedence = [&](const Standing& standing) {
      return std::pair(search.apart.contains(standing.player),
                       standing.updated_at);
    };
    for (const auto& [player, record] : records) {
      if (record.created_at > Now() + kMaxAhead &&
          !search.apart.contains(player)) {
        continue;
      }
      auto standing = state->ReadStanding(record);
      if (!standing) {
        continue;
      }
      const auto [kept, added] = by_xuid.try_emplace(standing->xuid, *standing);
      if (!added && precedence(*standing) > precedence(kept->second)) {
        kept->second = std::move(*standing);
      }
    }
    std::vector<Standing> standings;
    for (auto& [xuid, standing] : by_xuid) {
      standings.push_back(std::move(standing));
    }
    done(std::move(standings), !search.answered.empty());
  };
  std::lock_guard lock(state->mutex);
  state->Begin(std::move(search));
}

}  // namespace xe::net
