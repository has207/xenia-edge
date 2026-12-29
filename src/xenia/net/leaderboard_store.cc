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
  };

  // Gives |player|'s record's new content from the current one, null for none.
  using Change = std::function<std::optional<std::string>(
      const nostr::PublicKey& player, const nostr::Event* current)>;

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
    // Whether any relay answered.
    bool heard = false;
    // The newest record of each player on each view.
    std::map<std::pair<nostr::PublicKey, std::string>, nostr::Event> records;

    // For a write.
    Player* player = nullptr;
    std::string view;
    Change change;
    // For anything else, run without the lock.
    std::function<void(const Search& search)> done;
  };

  explicit State(Config config)
      : config(std::move(config)),
        key(nostr::Derive(this->config.title_secret,
                          "xenia leaderboards xuid")),
        title(fmt::format("{:08X}", this->config.title_id)) {}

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
          !IsRecord(message->event) || !nostr::Verify(message->event)) {
        XELOGW("Leaderboards: skipped a damaged kept record");
        continue;
      }
      player.kept.insert_or_assign(*FindTag(message->event, "d"),
                                   message->event);
    }
  }

  // Under the lock.
  static void Keep(Player& player, const std::string& view,
                   const nostr::Event& record) {
    player.kept.insert_or_assign(view, record);
    std::error_code error;
    std::filesystem::create_directories(player.file.parent_path(), error);
    // Whole or not at all.
    auto partial = player.file;
    partial += ".partial";
    std::ofstream out(partial, std::ios::binary | std::ios::trunc);
    for (const auto& [name, event] : player.kept) {
      out << nostr::EventJson(event) << '\n';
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
  }

  bool IsRecord(const nostr::Event& event) const {
    const std::string* event_title = FindTag(event, "t");
    return event.kind == kStandingKind && event_title &&
           *event_title == title && FindTag(event, "d");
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

  // Nullopt for an empty record or one no copy of the title made.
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
    const Value* sealed = Member(document, "xuid", &Value::IsString);
    const Value* rating = Member(document, "rating", &Value::IsString);
    const Value* columns = Member(document, "columns", &Value::IsArray);
    if (!view || !gamertag || !sealed || !columns) {
      return std::nullopt;
    }
    const auto xuid =
        nostr::Open(key, View(*sealed), SealContext(event.pubkey));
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
        search->heard = true;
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

  // Whether |search| is for a write that nothing is kept for, so only the
  // relays can tell what it adds to. Under the lock.
  static bool NeedsAnswer(const Search& search) {
    return search.change && !search.player->kept.contains(search.view);
  }

  // Whether the page may still get more. Under the lock.
  bool Waiting(const Search& search) const {
    const auto elapsed = std::chrono::steady_clock::now() - search.started;
    if (!search.heard) {
      // The pool asks relays that refused or weren't connected again.
      return NeedsAnswer(search) || elapsed < config.max_search;
    }
    if (elapsed >= config.max_search) {
      return false;
    }
    if (search.pages > 1) {
      return std::ranges::any_of(search.behind, [&](const std::string& relay) {
        const auto page = search.sent.find(relay);
        return page == search.sent.end() || !page->second.done;
      });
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

  // Whether a write still waits for what only the connected relays can tell.
  bool AwaitsAnswer() {
    std::lock_guard lock(mutex);
    return config.relays->connected() &&
           std::ranges::any_of(searches, [this](const auto& entry) {
             return NeedsAnswer(entry.second) && Waiting(entry.second);
           });
  }

  // Not under the lock.
  void Finish(const Search& search) {
    if (search.change) {
      Write(search);
    } else {
      search.done(search);
    }
  }

  // Keeps the newer of |player|'s kept record of |view| and what the relays
  // sent, publishing the kept one if they answered without it. Under the lock.
  const nostr::Event* Sync(Player& player, const std::string& view,
                           const Search& search) const {
    const auto sent = search.records.find({player.keys->public_key(), view});
    const auto kept = player.kept.find(view);
    if (sent == search.records.end()) {
      if (kept == player.kept.end()) {
        return nullptr;
      }
      if (search.heard) {
        config.relays->Publish(kept->second);
      }
      return &kept->second;
    }
    if (kept == player.kept.end() || Replaces(sent->second, kept->second)) {
      Keep(player, view, sent->second);
    } else if (kept->second.id != sent->second.id) {
      config.relays->Publish(kept->second);
    }
    return &player.kept.find(view)->second;
  }

  // Only the store's thread writes, one record after another. Not under the
  // lock.
  void Write(const Search& search) {
    std::optional<nostr::Event> current;
    {
      std::lock_guard lock(mutex);
      const auto sent =
          search.records.find({search.player->keys->public_key(), search.view});
      const auto kept = search.player->kept.find(search.view);
      if (kept != search.player->kept.end()) {
        current = kept->second;
      }
      if (sent != search.records.end() &&
          (!current || Replaces(sent->second, *current))) {
        current = sent->second;
      }
    }
    auto content = search.change(search.player->keys->public_key(),
                                 current ? &*current : nullptr);
    std::lock_guard lock(mutex);
    if (!content) {
      Sync(*search.player, search.view, search);
      return;
    }
    nostr::Event record;
    // Newer than the current one, so relays keep it instead.
    record.created_at =
        std::max(Now(), current ? current->created_at + 1 : int64_t(0));
    record.kind = kStandingKind;
    record.tags = {{"d", search.view}, {"t", title}};
    record.content = std::move(*content);
    nostr::Sign(record, *search.player->keys);
    Keep(*search.player, search.view, record);
    config.relays->Publish(record);
    published = true;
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
  std::mutex mutex;
  std::map<std::string, std::unique_ptr<Player>, std::less<>> players;
  // By when they began, so writes end in order.
  std::map<uint64_t, Search> searches;
  uint64_t next_search = 1;
  // Whether any write was published.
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
    if (!search.change) {
      continue;
    }
    if (!search.heard && State::NeedsAnswer(search)) {
      // Newer than any the relays may hold, it would replace that.
      XELOGW("Leaderboards: dropped a write to view {}, no relay answered",
             search.view);
      continue;
    }
    state_->Write(search);
  }
  // Also what the thread published just before it ended.
  if (state_->published) {
    state_->config.relays->Flush(std::chrono::milliseconds(1000));
  }
}

void LeaderboardStore::Restore(std::string_view name) {
  State* state = state_.get();
  State::Player* player = state->FindPlayer(name);
  if (!player) {
    return;
  }
  std::lock_guard lock(state->mutex);
  if (player->kept.empty()) {
    return;
  }
  State::Search search;
  search.filters = {state->RecordFilter(nullptr)};
  search.filters[0].authors = {player->keys->public_key()};
  search.done = [state, player](const State::Search& search) {
    std::lock_guard lock(state->mutex);
    std::vector<std::string> views;
    for (const auto& [view, record] : player->kept) {
      views.push_back(view);
    }
    for (const std::string& view : views) {
      state->Sync(*player, view, search);
    }
  };
  state->Begin(std::move(search));
}

bool LeaderboardStore::Write(std::string_view player, uint32_t view,
                             Update update) {
  State* state = state_.get();
  return state->BeginWrite(
      player, view,
      [state, update = std::move(update)](
          const nostr::PublicKey& key,
          const nostr::Event* current) -> std::optional<std::string> {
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
      [](const nostr::PublicKey&,
         const nostr::Event* current) -> std::optional<std::string> {
        if (!current || current->content.empty()) {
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
    {
      std::lock_guard lock(state->mutex);
      for (State::Player* player : own) {
        if (const nostr::Event* record = state->Sync(*player, name, search)) {
          records.insert_or_assign(record->pubkey, *record);
        }
      }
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
    done(std::move(standings), search.heard);
  };
  std::lock_guard lock(state->mutex);
  state->Begin(std::move(search));
}

}  // namespace xe::net
