/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/title_servers/relay_store.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stop_token>
#include <tuple>
#include <utility>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/net/nostr/seal.h"

namespace xe::net::title_servers {
namespace {

// Topics and areas aren't longer.
constexpr size_t kMaxTag = 64;
// Labels (NIP-32) the posts that show their author still plays.
constexpr std::string_view kPlaying = "playing";
// Records name raters, and authors of tallies and what they added, in this
// many bytes.
constexpr size_t kNumberSize = 8;

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// The first value of the tag |name|.
const std::string* FindTag(const nostr::Event& event, std::string_view name) {
  for (const auto& tag : event.tags) {
    if (tag.size() >= 2 && tag[0] == name) {
      return &tag[1];
    }
  }
  return nullptr;
}

// What a seal of |author|'s in an event of |kind| authenticates besides its
// data, so another can't send it as theirs.
std::vector<uint8_t> SealContext(uint32_t kind,
                                 const nostr::PublicKey& author) {
  const std::string name = std::to_string(kind);
  std::vector<uint8_t> context(name.begin(), name.end());
  context.insert(context.end(), author.begin(), author.end());
  return context;
}

// What |event| shows, nullopt when that isn't hex.
std::optional<std::vector<uint8_t>> Shown(const nostr::Event& event) {
  const std::string* hex = FindTag(event, "shown");
  std::vector<uint8_t> shown(hex ? hex->size() / 2 : 0);
  if (hex && !nostr::FromHex(*hex, shown)) {
    return std::nullopt;
  }
  return shown;
}

// The number a record holds in the first bytes of |bytes|.
uint64_t Number(std::span<const uint8_t> bytes) {
  uint64_t number = 0;
  for (size_t i = 0; i < kNumberSize; ++i) {
    number = number << 8 | bytes[i];
  }
  return number;
}

// The numbers |hex| holds, nullopt when it isn't hex of whole numbers.
std::optional<std::vector<uint64_t>> ReadNumbers(std::string_view hex) {
  if (hex.size() % (2 * kNumberSize)) {
    return std::nullopt;
  }
  std::vector<uint64_t> numbers;
  for (size_t at = 0; at < hex.size(); at += 2 * kNumberSize) {
    std::array<uint8_t, kNumberSize> bytes;
    if (!nostr::FromHex(hex.substr(at, 2 * kNumberSize), bytes)) {
      return std::nullopt;
    }
    numbers.push_back(Number(bytes));
  }
  return numbers;
}

// The raters |hex| names, nullopt when it isn't hex of whole names.
std::optional<std::set<uint64_t>> ReadRaters(std::string_view hex) {
  const auto numbers = ReadNumbers(hex);
  if (!numbers) {
    return std::nullopt;
  }
  return std::set<uint64_t>(numbers->begin(), numbers->end());
}

// What each author |hex| names added to a tally, nullopt when it isn't hex of
// names, each followed by its count.
std::optional<std::map<uint64_t, uint64_t>> ReadCounts(std::string_view hex) {
  const auto numbers = ReadNumbers(hex);
  if (!numbers || numbers->size() % 2) {
    return std::nullopt;
  }
  std::map<uint64_t, uint64_t> counts;
  for (size_t i = 0; i < numbers->size(); i += 2) {
    uint64_t& count = counts[(*numbers)[i]];
    count = std::max(count, (*numbers)[i + 1]);
  }
  return counts;
}

// |a| + |b|, or the most a count holds if that's more.
uint64_t SaturatingAdd(uint64_t a, uint64_t b) {
  return b > std::numeric_limits<uint64_t>::max() - a
             ? std::numeric_limits<uint64_t>::max()
             : a + b;
}

std::string NumberHex(uint64_t number) {
  return fmt::format("{:016x}", number);
}

}  // namespace

std::optional<PostSummary> ReadPostSummary(const nostr::Event& event) {
  const std::string* title = FindTag(event, "t");
  const std::string* topic = FindTag(event, "y");
  const std::string* area = FindTag(event, "z");
  if (event.kind != kPostKind || !title || title->size() != 8 ||
      !std::ranges::all_of(*title,
                           [](char c) {
                             return (c >= '0' && c <= '9') ||
                                    (c >= 'A' && c <= 'F');
                           }) ||
      !topic || !area || topic->size() > kMaxTag || area->size() > kMaxTag) {
    return std::nullopt;
  }
  PostSummary summary{0, *topic, *area, event.created_at};
  std::from_chars(title->data(), title->data() + title->size(),
                  summary.title_id, 16);
  if (const std::string* expiration = FindTag(event, "expiration")) {
    int64_t at = 0;
    const auto [end, error] = std::from_chars(
        expiration->data(), expiration->data() + expiration->size(), at);
    if (error == std::errc()) {
      summary.expiration = at;
    }
  }
  const std::string* label = FindTag(event, "l");
  if (label && *label == kPlaying && summary.expiration &&
      *summary.expiration <=
          event.created_at + std::chrono::seconds(kLongestPlaying).count()) {
    summary.playing_until = summary.expiration;
  }
  return summary;
}

nostr::Filter PlayingFilter() {
  nostr::Filter filter;
  filter.kinds = {kPostKind};
  filter.tags = {{'l', {std::string(kPlaying)}}};
  filter.since = Now() - std::chrono::seconds(kLongestPlaying).count();
  return filter;
}

struct RelayStore::State {
  // Who rated a post, as far as the relays told.
  struct Record {
    int64_t created_at = 0;
    std::set<uint64_t> raters;
  };
  // What each author added to a tally, as far as the relays told.
  struct Tally {
    int64_t created_at = 0;
    std::map<uint64_t, uint64_t> counts;
  };
  // What the relays sent of a search so far.
  struct Searching {
    nostr::RelayPool::SubscriptionId subscription = 0;
    std::chrono::steady_clock::time_point started;
    // The relays that sent all they hold.
    std::set<std::string, std::less<>> ended;
    std::map<nostr::EventId, nostr::Event> posts;
    // The posts their authors asked to delete.
    std::set<std::pair<nostr::EventId, nostr::PublicKey>> deleted;
    std::map<nostr::EventId, Record> records;
    // The tally it asks for, if any, and what the relays hold of it.
    std::string tally_name;
    Tally tally;
    // How many of the newest posts it finds, all of them when 0.
    size_t limit = 0;
    // Whether it asks which of the posts it found their authors took back
    // and who rated them once they're in, and whether it's asking now.
    bool checks = false;
    bool checking = false;
    // For a search no one waits for, what's done with what it found once it
    // ends. Under the lock.
    std::function<void(const Searching& search, std::vector<Post> found)> then;
  };

  explicit State(Config config)
      : config(std::move(config)),
        key(nostr::Derive(this->config.title_secret, "xenia relay store")),
        title(fmt::format("{:08X}", this->config.title_id)) {}

  // Null when |author| has no secret. Not under the lock.
  const nostr::Keys* Author(std::string_view author) {
    {
      std::lock_guard lock(mutex);
      const auto found = authors.find(author);
      if (found != authors.end()) {
        return found->second ? &*found->second : nullptr;
      }
    }
    std::optional<nostr::Keys> keys;
    if (config.author_secret) {
      if (const auto secret = config.author_secret(author)) {
        keys = nostr::Keys::FromSecret(
            nostr::Derive(*secret, fmt::format("xenia relay store {}", title)));
      }
    }
    std::lock_guard lock(mutex);
    const auto [made, inserted] =
        authors.try_emplace(std::string(author), std::move(keys));
    return made->second ? &*made->second : nullptr;
  }

  // What every copy of the title signs post |id|'s rating record with.
  std::optional<nostr::Keys> RatingKeys(const nostr::EventId& id) const {
    const std::string label =
        fmt::format("xenia relay store rating {}", nostr::ToHex(id));
    return nostr::Keys::FromSecret(nostr::Derive(config.title_secret, label));
  }

  // What every copy of the title signs the record of |tally| with.
  std::optional<nostr::Keys> TallyKeys(std::string_view tally) const {
    const std::string label = fmt::format("xenia relay store tally {}", tally);
    return nostr::Keys::FromSecret(nostr::Derive(config.title_secret, label));
  }

  std::optional<std::chrono::seconds> Lifetime(std::string_view topic) const {
    const auto lifetime = config.lifetimes.find(topic);
    if (lifetime == config.lifetimes.end()) {
      return std::nullopt;
    }
    return lifetime->second;
  }

  // The post |event| is, nullopt unless it's one of the title that opens and
  // hasn't expired.
  std::optional<Post> Read(const nostr::Event& event) const {
    auto summary = ReadPostSummary(event);
    if (!summary || summary->title_id != config.title_id) {
      return std::nullopt;
    }
    const auto lifetime = Lifetime(summary->topic);
    if (lifetime && event.created_at + lifetime->count() <= Now()) {
      return std::nullopt;
    }
    // Earlier when it names a time.
    if (summary->expiration && *summary->expiration <= Now()) {
      return std::nullopt;
    }
    auto shown = Shown(event);
    auto data =
        nostr::Open(key, event.content, SealContext(kPostKind, event.pubkey));
    if (!data || !shown) {
      return std::nullopt;
    }
    return Post{event.id,
                event.created_at,
                std::move(summary->topic),
                std::move(summary->area),
                std::move(*data),
                event.pubkey,
                std::move(*shown)};
  }

  // The notice |event| is for |to|, nullopt unless it's one of the title that
  // opens.
  std::optional<Notice> ReadNotice(const nostr::Event& event,
                                   std::string_view to) const {
    const std::string* event_title = FindTag(event, "t");
    const std::string* topic = FindTag(event, "y");
    if (event.kind != kNoticeKind || !event_title || *event_title != title ||
        !topic || topic->size() > kMaxTag) {
      return std::nullopt;
    }
    auto data =
        nostr::Open(key, event.content, SealContext(kNoticeKind, event.pubkey));
    if (!data) {
      return std::nullopt;
    }
    return Notice{std::string(to), event.pubkey, *topic, std::move(*data)};
  }

  // A notice of |topic| with |data| from |keys|, to whom |to| tags.
  nostr::Event NoticeEvent(std::string_view topic,
                           std::span<const uint8_t> data,
                           std::vector<std::string> to,
                           const nostr::Keys& keys) const {
    nostr::Event event;
    event.created_at = Now();
    event.kind = kNoticeKind;
    event.tags = {{"t", title}, {"y", std::string(topic)}, std::move(to)};
    event.content =
        nostr::Seal(key, data, SealContext(kNoticeKind, keys.public_key()));
    nostr::Sign(event, keys);
    return event;
  }

  // Asks the relays to delete |post|.
  nostr::Event Deletion(const Post& post, const nostr::Keys& keys) const {
    nostr::Event event;
    event.created_at = Now();
    event.kind = kDeletionKind;
    event.tags = {{"e", nostr::ToHex(post.id)},
                  {"k", std::to_string(kPostKind)},
                  {"t", title},
                  {"y", post.topic},
                  {"z", post.area}};
    nostr::Sign(event, keys);
    return event;
  }

  // The rating record of |post| naming |record|'s raters, and |rater| as the
  // one who rated it last.
  nostr::Event RecordEvent(const Post& post, const Record& record,
                           uint64_t rater, const nostr::Keys& keys) const {
    nostr::Event event;
    event.created_at = record.created_at;
    event.kind = kRecordKind;
    event.tags = {{"d", nostr::ToHex(post.id)},
                  {"t", title},
                  {"p", nostr::ToHex(post.author)},
                  {"r", NumberHex(rater)}};
    for (const uint64_t named : record.raters) {
      event.content += NumberHex(named);
    }
    nostr::Sign(event, keys);
    return event;
  }

  // The record of what each author added to |name|.
  nostr::Event TallyEvent(std::string_view name, const Tally& tally,
                          const nostr::Keys& keys) const {
    nostr::Event event;
    event.created_at = tally.created_at;
    event.kind = kRecordKind;
    event.tags = {{"d", std::string(name)}, {"t", title}};
    for (const auto& [author, count] : tally.counts) {
      event.content += NumberHex(author) + NumberHex(count);
    }
    nostr::Sign(event, keys);
    return event;
  }

  // What the relays hold of |name|.
  nostr::Filter TallyFilter(std::string_view name) const {
    nostr::Filter filter;
    filter.kinds = {kRecordKind};
    filter.tags = {{'t', {title}}, {'d', {std::string(name)}}};
    return filter;
  }

  // Asks the relays to delete every version of post |id|'s rating record.
  nostr::Event RecordDeletion(const nostr::EventId& id,
                              const nostr::Keys& keys) const {
    nostr::Event event;
    event.created_at = Now();
    event.kind = kDeletionKind;
    event.tags = {
        {"a", fmt::format("{}:{}:{}", kRecordKind,
                          nostr::ToHex(keys.public_key()), nostr::ToHex(id))},
        {"k", std::to_string(kRecordKind)},
        {"t", title}};
    nostr::Sign(event, keys);
    return event;
  }

  // The post |event| records the ratings of and who rated it, nullopt unless
  // it's a record of the title signed with that post's rating key.
  std::optional<std::pair<nostr::EventId, Record>> ReadRecord(
      const nostr::Event& event) const {
    const std::string* id_hex = FindTag(event, "d");
    const std::string* event_title = FindTag(event, "t");
    nostr::EventId id;
    if (event.kind != kRecordKind || !id_hex || !event_title ||
        *event_title != title || !nostr::FromHex(*id_hex, id)) {
      return std::nullopt;
    }
    const auto keys = RatingKeys(id);
    auto raters = ReadRaters(event.content);
    if (!keys || keys->public_key() != event.pubkey || !raters) {
      return std::nullopt;
    }
    return std::pair(id, Record{event.created_at, std::move(*raters)});
  }

  static void Merge(Record& into, const Record& from) {
    into.created_at = std::max(into.created_at, from.created_at);
    into.raters.insert(from.raters.begin(), from.raters.end());
  }

  // What |event| records of tally |name|, nullopt unless it's the title's
  // record of it, signed with its key.
  std::optional<Tally> ReadTally(const nostr::Event& event,
                                 std::string_view name) const {
    const std::string* event_name = FindTag(event, "d");
    const std::string* event_title = FindTag(event, "t");
    if (name.empty() || event.kind != kRecordKind || !event_name ||
        *event_name != name || !event_title || *event_title != title) {
      return std::nullopt;
    }
    const auto keys = TallyKeys(name);
    auto counts = ReadCounts(event.content);
    if (!keys || keys->public_key() != event.pubkey || !counts) {
      return std::nullopt;
    }
    return Tally{event.created_at, std::move(*counts)};
  }

  // Each author's count is the highest any version of the record holds, as
  // one only grows.
  static void Merge(Tally& into, const Tally& from) {
    into.created_at = std::max(into.created_at, from.created_at);
    for (const auto& [author, count] : from.counts) {
      uint64_t& kept = into.counts[author];
      kept = std::max(kept, count);
    }
  }

  // What |search| asks the relays for first: its posts.
  nostr::Filter PostFilter(const Search& search,
                           const nostr::PublicKey* author) const {
    nostr::Filter posted;
    posted.kinds = {kPostKind};
    posted.tags = {{'t', {title}}, {'y', {search.topic}}};
    if (!search.area.empty()) {
      posted.tags.push_back({'z', {search.area}});
    }
    if (author) {
      posted.authors = {*author};
    }
    if (const auto lifetime = Lifetime(search.topic)) {
      posted.since = Now() - lifetime->count();
    }
    if (search.limit) {
      posted.limit = search.limit;
    }
    return posted;
  }

  // Asks the relays for what |filters| match, and then which of the posts
  // they sent their authors took back and who rated them if it |checks|.
  // Under the lock.
  SearchId Begin(std::vector<nostr::Filter> filters, size_t limit,
                 decltype(Searching::then) then = {}, bool checks = false) {
    const SearchId id = next_search++;
    Searching& search = searches[id];
    search.started = std::chrono::steady_clock::now();
    search.limit = limit;
    search.checks = checks;
    search.then = std::move(then);
    search.subscription = Subscribe(id, std::move(filters), false);
    return id;
  }

  // Subscribes search |id| to what |filters| match, for what it finds or,
  // when |checking|, for what became of those. Under the lock.
  nostr::RelayPool::SubscriptionId Subscribe(SearchId id,
                                             std::vector<nostr::Filter> filters,
                                             bool checking) {
    nostr::RelayPool::Handlers handlers;
    handlers.event = [this, id, checking](const nostr::Event& event) {
      std::lock_guard lock(mutex);
      const auto found = searches.find(id);
      if (found != searches.end() && found->second.checking == checking) {
        Take(found->second, event);
      }
    };
    handlers.end_of_stored = [this, id, checking](std::string_view relay) {
      std::lock_guard lock(mutex);
      const auto found = searches.find(id);
      if (found == searches.end() || found->second.checking != checking) {
        return;
      }
      found->second.ended.emplace(relay);
    };
    handlers.closed = handlers.end_of_stored;
    return config.relays->Subscribe(std::move(filters), handlers);
  }

  // Asks the relays which of the posts search |id| found their authors took
  // back and who rated them, unless it doesn't check, already asked or found
  // none. Under the lock, the caller unsubscribing what it asked before.
  // Whether it asks.
  bool Check(SearchId id, Searching& search) {
    if (!search.checks || search.checking || search.posts.empty()) {
      return false;
    }
    std::vector<std::string> ids;
    for (const auto& [post_id, event] : search.posts) {
      ids.push_back(nostr::ToHex(post_id));
    }
    nostr::Filter taken_back;
    taken_back.kinds = {kDeletionKind};
    taken_back.tags = {{'e', ids}};
    nostr::Filter rated;
    rated.kinds = {kRecordKind};
    rated.tags = {{'t', {title}}, {'d', std::move(ids)}};
    search.checking = true;
    search.ended.clear();
    search.started = std::chrono::steady_clock::now();
    search.subscription =
        Subscribe(id, {std::move(taken_back), std::move(rated)}, true);
    return true;
  }

  // Adds |event| to what |search| found. Under the lock.
  void Take(Searching& search, const nostr::Event& event) const {
    if (event.kind == kPostKind) {
      search.posts.emplace(event.id, event);
    } else if (event.kind == kDeletionKind) {
      for (const auto& tag : event.tags) {
        nostr::EventId id;
        if (tag.size() >= 2 && tag[0] == "e" && nostr::FromHex(tag[1], id)) {
          search.deleted.emplace(id, event.pubkey);
        }
      }
    } else if (const auto record = ReadRecord(event)) {
      Merge(search.records[record->first], record->second);
    } else if (const auto tally = ReadTally(event, search.tally_name)) {
      Merge(search.tally, *tally);
    }
  }

  // Asks the relays for tally |name|. Under the lock, which keeps what they
  // send out until the search knows the name.
  SearchId BeginTally(std::string_view name,
                      decltype(Searching::then) then = {}) {
    const SearchId id = Begin({TallyFilter(name)}, 0, std::move(then));
    searches[id].tally_name = name;
    return id;
  }

  // Whether |search| may still hear of more. Under the lock.
  bool Waiting(const Searching& search) const {
    const auto elapsed = std::chrono::steady_clock::now() - search.started;
    const bool heard = !search.ended.empty() &&
                       search.ended.size() >= config.relays->connected();
    // The relays had that long to connect before it found the posts.
    const auto least =
        search.checking ? std::chrono::milliseconds(0) : config.min_search;
    return search.subscription && elapsed < config.max_search &&
           !(elapsed >= least && heard);
  }

  // Ends the searches no one waits for that are done, unless they go on to
  // ask what became of the posts they found. Not under the lock.
  void EndUnwaited() {
    std::vector<nostr::RelayPool::SubscriptionId> ended;
    {
      std::lock_guard lock(mutex);
      for (auto search = searches.begin(); search != searches.end();) {
        if (!search->second.then || Waiting(search->second)) {
          ++search;
          continue;
        }
        ended.push_back(search->second.subscription);
        if (Check(search->first, search->second)) {
          ++search;
          continue;
        }
        search->second.then(search->second, Posts(search->second));
        search = searches.erase(search);
      }
    }
    // Not under the lock, which their handlers take.
    for (const nostr::RelayPool::SubscriptionId subscription : ended) {
      config.relays->Unsubscribe(subscription);
    }
  }

  // Ends search |id| unless it's waiting, handing what it found to |read|
  // under the lock. False while it waits.
  bool End(SearchId id, const std::function<void(const Searching&)>& read) {
    nostr::RelayPool::SubscriptionId subscription;
    bool checking = false;
    {
      std::lock_guard lock(mutex);
      const auto search = searches.find(id);
      if (search == searches.end()) {
        return true;
      }
      if (Waiting(search->second)) {
        return false;
      }
      subscription = search->second.subscription;
      checking = Check(id, search->second);
      if (!checking) {
        read(search->second);
        searches.erase(search);
      }
    }
    // Not under the lock, which its handlers take.
    if (subscription) {
      config.relays->Unsubscribe(subscription);
    }
    return !checking;
  }

  // The posts |search| found that weren't taken back, the newest first and up
  // to its limit.
  std::vector<Post> Posts(const Searching& search) const {
    std::vector<Post> posts;
    for (const auto& [id, event] : search.posts) {
      if (search.deleted.contains({id, event.pubkey})) {
        continue;
      }
      auto post = Read(event);
      if (!post) {
        continue;
      }
      if (const auto record = search.records.find(id);
          record != search.records.end()) {
        post->ratings = uint32_t(record->second.raters.size());
      }
      posts.push_back(std::move(*post));
    }
    std::sort(posts.begin(), posts.end(), [](const Post& a, const Post& b) {
      return std::tie(a.created_at, a.id) > std::tie(b.created_at, b.id);
    });
    if (search.limit && posts.size() > search.limit) {
      posts.resize(search.limit);
    }
    return posts;
  }

  Config config;
  // Seals the data of every copy of the title's posts.
  nostr::Bytes32 key;
  std::string title;
  std::mutex mutex;
  // Each author's keys, made once.
  std::map<std::string, std::optional<nostr::Keys>, std::less<>> authors;
  std::map<SearchId, Searching> searches;
  SearchId next_search = 1;
  // Those that tell of ratings of each author's posts.
  std::map<std::string, nostr::RelayPool::SubscriptionId, std::less<>> watching;
  // The area each author is in, and what tells of notices to it.
  struct Entered {
    std::string area;
    nostr::RelayPool::SubscriptionId subscription = 0;
  };
  std::map<std::string, Entered, std::less<>> entered;
  // Ratings told of, until taken.
  std::vector<Rating> told;
  // Notices that came, until taken.
  std::vector<Notice> notices;
};

RelayStore::RelayStore(Config config)
    : state_(std::make_unique<State>(std::move(config))) {
  ender_ = std::jthread([state = state_.get()](std::stop_token stop) {
    threading::set_name("Relay store");
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    while (true) {
      wake.wait_for(lock, stop, std::chrono::milliseconds(100),
                    [] { return false; });
      if (stop.stop_requested()) {
        break;
      }
      state->EndUnwaited();
    }
  });
}

RelayStore::~RelayStore() {
  ender_.request_stop();
  ender_.join();
  std::vector<nostr::RelayPool::SubscriptionId> subscriptions;
  {
    std::lock_guard lock(state_->mutex);
    for (const auto& [id, search] : state_->searches) {
      if (search.subscription) {
        subscriptions.push_back(search.subscription);
      }
    }
    for (const auto& [author, subscription] : state_->watching) {
      subscriptions.push_back(subscription);
    }
    for (const auto& [author, entered] : state_->entered) {
      subscriptions.push_back(entered.subscription);
    }
    state_->searches.clear();
    state_->watching.clear();
    state_->entered.clear();
  }
  // Not under the lock, which their handlers take. Each waits for those
  // running, so none runs once the store is gone.
  for (const nostr::RelayPool::SubscriptionId subscription : subscriptions) {
    state_->config.relays->Unsubscribe(subscription);
  }
}

std::optional<RelayStore::Post> RelayStore::Publish(
    std::string_view author, std::string_view topic, std::string_view area,
    std::span<const uint8_t> data, std::span<const uint8_t> shown,
    std::optional<std::chrono::seconds> lifetime) {
  const nostr::Keys* keys = state_->Author(author);
  if (!keys) {
    return std::nullopt;
  }
  nostr::Event event;
  event.created_at = Now();
  event.kind = kPostKind;
  event.tags = {{"t", state_->title},
                {"y", std::string(topic)},
                {"z", std::string(area)}};
  if (!shown.empty()) {
    event.tags.push_back({"shown", nostr::ToHex(shown)});
  }
  if (const auto longest = state_->Lifetime(topic)) {
    lifetime = lifetime ? std::min(*lifetime, *longest) : *longest;
  }
  if (state_->config.playing.contains(topic)) {
    event.tags.push_back({"l", std::string(kPlaying)});
    lifetime = std::min(lifetime.value_or(kLongestPlaying),
                        std::chrono::seconds(kLongestPlaying));
  }
  if (lifetime) {
    event.tags.push_back(
        {"expiration", std::to_string(event.created_at + lifetime->count())});
  }
  event.content = nostr::Seal(state_->key, data,
                              SealContext(kPostKind, keys->public_key()));
  nostr::Sign(event, *keys);
  state_->config.relays->Publish(event);
  Post post{event.id,
            event.created_at,
            std::string(topic),
            std::string(area),
            std::vector<uint8_t>(data.begin(), data.end()),
            keys->public_key(),
            std::vector<uint8_t>(shown.begin(), shown.end())};
  const auto limit = state_->config.limits.find(topic);
  if (limit == state_->config.limits.end()) {
    return post;
  }
  // Takes back the author's oldest over the limit, this one counted though
  // relays may not have it yet.
  const Search own{std::string(topic), std::string(area), std::string(author)};
  nostr::Filter filter = state_->PostFilter(own, &keys->public_key());
  std::lock_guard lock(state_->mutex);
  state_->Begin(
      {std::move(filter)}, 0,
      [state = state_.get(), post, keys = *keys, kept = limit->second](
          const State::Searching&, std::vector<Post> found) {
        std::erase_if(found,
                      [&](const Post& other) { return other.id == post.id; });
        found.push_back(post);
        // The newest first.
        std::ranges::sort(found, [](const Post& a, const Post& b) {
          return std::tie(a.created_at, a.id) > std::tie(b.created_at, b.id);
        });
        for (size_t i = kept; i < found.size(); ++i) {
          state->config.relays->Publish(state->Deletion(found[i], keys));
        }
        if (found.size() > kept) {
          XELOGI("Relay store: took back {} older {} in area {}",
                 found.size() - kept, post.topic, post.area);
        }
      },
      true);
  return post;
}

bool RelayStore::Remove(std::string_view author, const Post& post) {
  const nostr::Keys* keys = state_->Author(author);
  if (!keys || keys->public_key() != post.author) {
    return false;
  }
  state_->config.relays->Publish(state_->Deletion(post, *keys));
  if (const auto rating_keys = state_->RatingKeys(post.id)) {
    state_->config.relays->Publish(
        state_->RecordDeletion(post.id, *rating_keys));
  }
  return true;
}

bool RelayStore::Rate(std::string_view author, std::string_view as,
                      const Post& post) {
  const nostr::Keys* keys = state_->Author(author);
  if (!keys) {
    return false;
  }
  const uint64_t rater = Number(nostr::Derive(
      keys->public_key(), fmt::format("xenia relay store rater {}", as)));
  // What the relays hold of its record goes into the one published.
  nostr::Filter filter;
  filter.kinds = {kRecordKind};
  filter.tags = {{'t', {state_->title}}, {'d', {nostr::ToHex(post.id)}}};
  std::lock_guard lock(state_->mutex);
  state_->Begin({std::move(filter)}, 0,
                [state = state_.get(), post, rater](
                    const State::Searching& search, std::vector<Post>) {
                  State::Record record;
                  if (const auto found = search.records.find(post.id);
                      found != search.records.end()) {
                    record = found->second;
                  }
                  const auto keys = state->RatingKeys(post.id);
                  if (record.raters.contains(rater) || !keys) {
                    return;
                  }
                  record.raters.insert(rater);
                  // Newer than any version seen, so relays keep it instead.
                  record.created_at = std::max(Now(), record.created_at + 1);
                  state->config.relays->Publish(
                      state->RecordEvent(post, record, rater, *keys));
                });
  return true;
}

bool RelayStore::Send(std::string_view author, const nostr::PublicKey& to,
                      std::string_view topic, std::span<const uint8_t> data) {
  const nostr::Keys* keys = state_->Author(author);
  if (!keys) {
    return false;
  }
  state_->config.relays->Publish(
      state_->NoticeEvent(topic, data, {"p", nostr::ToHex(to)}, *keys));
  return true;
}

bool RelayStore::SendToArea(std::string_view author, std::string_view area,
                            std::string_view topic,
                            std::span<const uint8_t> data) {
  const nostr::Keys* keys = state_->Author(author);
  if (!keys) {
    return false;
  }
  state_->config.relays->Publish(
      state_->NoticeEvent(topic, data, {"z", std::string(area)}, *keys));
  return true;
}

void RelayStore::SignIn(std::string_view author) {
  const nostr::Keys* keys = state_->Author(author);
  if (!keys) {
    return;
  }
  nostr::Filter rated;
  rated.kinds = {kRecordKind};
  rated.tags = {{'t', {state_->title}},
                {'p', {nostr::ToHex(keys->public_key())}}};
  rated.since = Now();
  nostr::Filter noticed = rated;
  noticed.kinds = {kNoticeKind};
  nostr::RelayPool::Handlers handlers;
  handlers.event = [state = state_.get(),
                    author = std::string(author)](const nostr::Event& event) {
    if (event.kind == kNoticeKind) {
      auto notice = state->ReadNotice(event, author);
      if (notice) {
        std::lock_guard lock(state->mutex);
        state->notices.push_back(std::move(*notice));
      }
      return;
    }
    const auto record = state->ReadRecord(event);
    const std::string* rater_hex = FindTag(event, "r");
    const auto rater = rater_hex ? ReadRaters(*rater_hex) : std::nullopt;
    if (!record || !rater || rater->size() != 1 ||
        !record->second.raters.contains(*rater->begin())) {
      return;
    }
    std::lock_guard lock(state->mutex);
    state->told.push_back({author, record->first, *rater->begin(),
                           uint32_t(record->second.raters.size())});
  };
  std::lock_guard lock(state_->mutex);
  if (!state_->watching.contains(author)) {
    state_->watching.emplace(
        std::string(author),
        state_->config.relays->Subscribe({std::move(rated), std::move(noticed)},
                                         std::move(handlers)));
  }
}

void RelayStore::Enter(std::string_view author, std::string_view area) {
  const nostr::Keys* keys = state_->Author(author);
  if (!keys) {
    return;
  }
  nostr::RelayPool::SubscriptionId left = 0;
  {
    std::lock_guard lock(state_->mutex);
    const auto found = state_->entered.find(author);
    if (found != state_->entered.end()) {
      if (found->second.area == area) {
        return;
      }
      left = found->second.subscription;
      state_->entered.erase(found);
    }
  }
  // Not under the lock, which its handler takes.
  if (left) {
    state_->config.relays->Unsubscribe(left);
  }
  nostr::Filter noticed;
  noticed.kinds = {kNoticeKind};
  noticed.tags = {{'t', {state_->title}}, {'z', {std::string(area)}}};
  noticed.since = Now();
  nostr::RelayPool::Handlers handlers;
  handlers.event = [state = state_.get(), author = std::string(author),
                    area = std::string(area),
                    self = keys->public_key()](const nostr::Event& event) {
    if (event.pubkey == self) {
      return;
    }
    auto notice = state->ReadNotice(event, author);
    if (notice) {
      notice->area = area;
      std::lock_guard lock(state->mutex);
      state->notices.push_back(std::move(*notice));
    }
  };
  std::lock_guard lock(state_->mutex);
  state_->entered.emplace(
      std::string(author),
      State::Entered{std::string(area),
                     state_->config.relays->Subscribe({std::move(noticed)},
                                                      std::move(handlers))});
}

std::vector<RelayStore::Rating> RelayStore::TakeRatings() {
  std::lock_guard lock(state_->mutex);
  return std::exchange(state_->told, {});
}

std::vector<RelayStore::Notice> RelayStore::TakeNotices() {
  std::lock_guard lock(state_->mutex);
  return std::exchange(state_->notices, {});
}

RelayStore::SearchId RelayStore::Start(const Search& search) {
  const nostr::Keys* keys =
      search.author.empty() ? nullptr : state_->Author(search.author);
  std::lock_guard lock(state_->mutex);
  if (!search.author.empty() && !keys) {
    // Nothing to find, so it ends at once.
    const SearchId id = state_->next_search++;
    state_->searches[id];
    return id;
  }
  return state_->Begin(
      {state_->PostFilter(search, keys ? &keys->public_key() : nullptr)},
      search.limit, {}, !search.posts_only);
}

std::optional<std::vector<RelayStore::Post>> RelayStore::Found(SearchId id) {
  std::vector<Post> found;
  if (!state_->End(id, [&](const State::Searching& search) {
        found = state_->Posts(search);
      })) {
    return std::nullopt;
  }
  return found;
}

bool RelayStore::Add(std::string_view author, std::string_view tally,
                     uint64_t count) {
  const nostr::Keys* keys = state_->Author(author);
  if (!keys) {
    return false;
  }
  const uint64_t adder = Number(nostr::Derive(
      keys->public_key(), fmt::format("xenia relay store tally {}", tally)));
  std::lock_guard lock(state_->mutex);
  state_->BeginTally(
      tally, [state = state_.get(), name = std::string(tally), adder, count](
                 const State::Searching& search, std::vector<Post>) {
        const auto keys = state->TallyKeys(name);
        if (!keys) {
          return;
        }
        State::Tally tally = search.tally;
        tally.counts[adder] = SaturatingAdd(tally.counts[adder], count);
        // Newer than any version seen, so relays keep it instead.
        tally.created_at = std::max(Now(), tally.created_at + 1);
        state->config.relays->Publish(state->TallyEvent(name, tally, *keys));
      });
  return true;
}

RelayStore::SearchId RelayStore::Count(std::string_view tally) {
  std::lock_guard lock(state_->mutex);
  return state_->BeginTally(tally);
}

std::optional<uint64_t> RelayStore::Counted(SearchId id) {
  uint64_t total = 0;
  if (!state_->End(id, [&](const State::Searching& search) {
        for (const auto& [author, count] : search.tally.counts) {
          total = SaturatingAdd(total, count);
        }
      })) {
    return std::nullopt;
  }
  return total;
}

}  // namespace xe::net::title_servers
