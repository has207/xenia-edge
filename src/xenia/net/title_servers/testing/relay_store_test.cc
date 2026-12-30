/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/net/nostr/seal.h"
#include "xenia/net/nostr/testing/fake_relay.h"
#include "xenia/net/title_servers/relay_store.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::title_servers::test {
namespace {

using namespace std::chrono_literals;
using nostr::test::FakeRelay;
using nostr::test::WaitFor;

using Bytes = std::vector<uint8_t>;

constexpr uint32_t kTitle = 0xABCD1234;
constexpr std::string_view kSecret = "title secret";

std::span<const uint8_t> AsBytes(std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// What only |author| has.
nostr::Bytes32 AuthorSecret(std::string_view author) {
  return nostr::Derive(AsBytes(author), "author");
}

// What a store signs |author|'s posts with.
nostr::Keys AuthorKeys(std::string_view author) {
  return *nostr::Keys::FromSecret(
      nostr::Derive(AuthorSecret(author), "xenia relay store ABCD1234"));
}

// Relays at |urls| that a closed connection retries soon.
std::shared_ptr<nostr::RelayPool> Pool(std::vector<std::string> urls) {
  nostr::RelayPool::Timing timing;
  timing.first_retry = 20ms;
  timing.max_retry = 100ms;
  return std::make_shared<nostr::RelayPool>(std::move(urls), timing);
}

RelayStore::Config Fast(const FakeRelay& relay) {
  RelayStore::Config config;
  config.relays = Pool({relay.url()});
  config.title_id = kTitle;
  config.title_secret.assign(kSecret.begin(), kSecret.end());
  config.author_secret = [](std::string_view author) {
    return std::optional(AuthorSecret(author));
  };
  // The relays connect before searches that need them all.
  config.min_search = 0ms;
  return config;
}

// What a seal of |author|'s in an event of |kind| authenticates besides its
// data.
Bytes Context(const nostr::PublicKey& author, uint32_t kind = kPostKind) {
  const std::string name = std::to_string(kind);
  Bytes context(name.begin(), name.end());
  context.insert(context.end(), author.begin(), author.end());
  return context;
}

// A post as another instance would publish it, expiring at |expiration| if
// given.
nostr::Event Post(std::string_view title, std::string_view secret,
                  int64_t created_at, std::string_view data,
                  const nostr::Keys& keys = nostr::Keys::Generate(),
                  std::string_view topic = "stain",
                  std::optional<int64_t> expiration = std::nullopt) {
  nostr::Event event;
  event.created_at = created_at;
  event.kind = kPostKind;
  event.tags = {
      {"t", std::string(title)}, {"y", std::string(topic)}, {"z", "10"}};
  if (expiration) {
    event.tags.push_back({"expiration", std::to_string(*expiration)});
  }
  event.content =
      nostr::Seal(nostr::Derive(AsBytes(secret), "xenia relay store"),
                  AsBytes(data), Context(keys.public_key()));
  nostr::Sign(event, keys);
  return event;
}

// A notice from |keys| to |to| as another instance would send it.
nostr::Event Notice(const nostr::Keys& keys, std::string_view to,
                    std::string_view data, int64_t created_at = Now(),
                    std::string_view title = "ABCD1234",
                    const nostr::PublicKey* sealer = nullptr) {
  nostr::Event event;
  event.created_at = created_at;
  event.kind = kNoticeKind;
  event.tags = {{"t", std::string(title)},
                {"y", "knock"},
                {"p", nostr::ToHex(AuthorKeys(to).public_key())}};
  event.content = nostr::Seal(
      nostr::Derive(AsBytes(kSecret), "xenia relay store"), AsBytes(data),
      Context(sealer ? *sealer : keys.public_key(), kNoticeKind));
  nostr::Sign(event, keys);
  return event;
}

// Adds the notices |store| took since to |notices|.
void Take(RelayStore& store, std::vector<RelayStore::Notice>& notices) {
  for (RelayStore::Notice& notice : store.TakeNotices()) {
    notices.push_back(std::move(notice));
  }
}

// |keys| asking the relays to delete |post|.
nostr::Event Deletion(const nostr::Event& post, const nostr::Keys& keys) {
  nostr::Event event;
  event.created_at = Now();
  event.kind = kDeletionKind;
  event.tags = {{"e", nostr::ToHex(post.id)},
                {"t", "ABCD1234"},
                {"y", "stain"},
                {"z", "10"}};
  nostr::Sign(event, keys);
  return event;
}

// What |posts| hold.
std::set<std::string> Data(const std::vector<RelayStore::Post>& posts) {
  std::set<std::string> data;
  for (const auto& post : posts) {
    data.emplace(post.data.begin(), post.data.end());
  }
  return data;
}

const std::string* Tag(const nostr::Event& event, std::string_view name) {
  for (const auto& tag : event.tags) {
    if (tag.size() >= 2 && tag[0] == name) {
      return &tag[1];
    }
  }
  return nullptr;
}

// What every copy of the title signs post |id|'s rating record with.
nostr::Keys RatingKeys(const nostr::EventId& id) {
  return *nostr::Keys::FromSecret(nostr::Derive(
      AsBytes(kSecret), "xenia relay store rating " + nostr::ToHex(id)));
}

// How a rating record names |author| rating as |as|.
std::string Rater(std::string_view author, std::string_view as = "1") {
  const auto name =
      nostr::Derive(AuthorKeys(author).public_key(),
                    fmt::format("xenia relay store rater {}", as));
  return nostr::ToHex(std::span(name).first(8));
}

// A rating record of player's post |id| in area 10 naming |raters|.
nostr::Event Record(const nostr::EventId& id,
                    const std::vector<std::string>& raters, int64_t created_at,
                    const nostr::Keys& keys) {
  nostr::Event event;
  event.created_at = created_at;
  event.kind = kRecordKind;
  event.tags = {{"d", nostr::ToHex(id)},
                {"t", "ABCD1234"},
                {"y", "message"},
                {"z", "10"},
                {"p", nostr::ToHex(AuthorKeys("player").public_key())}};
  for (const std::string& rater : raters) {
    event.content += rater;
  }
  nostr::Sign(event, keys);
  return event;
}

// Who |record| names.
std::set<std::string> Raters(const nostr::Event& record) {
  std::set<std::string> raters;
  for (size_t at = 0; at + 16 <= record.content.size(); at += 16) {
    raters.insert(record.content.substr(at, 16));
  }
  return raters;
}

// What |store| finds of |search| once it ends.
std::vector<RelayStore::Post> Find(RelayStore& store,
                                   const RelayStore::Search& search) {
  const RelayStore::SearchId id = store.Start(search);
  std::optional<std::vector<RelayStore::Post>> found;
  REQUIRE(WaitFor([&] {
    found = store.Found(id);
    return found.has_value();
  }));
  return *found;
}

// What |store| finds of |topic| in area 10.
std::vector<RelayStore::Post> InArea(RelayStore& store,
                                     std::string topic = "stain") {
  return Find(store, {std::move(topic), "10"});
}

// How many players rated post |id| as |store| finds it in area 10, nullopt
// when it doesn't.
std::optional<uint32_t> Ratings(RelayStore& store, const nostr::EventId& id) {
  for (const RelayStore::Post& post : InArea(store, "message")) {
    if (post.id == id) {
      return post.ratings;
    }
  }
  return std::nullopt;
}

// What every copy of the title signs the record of |tally| with.
nostr::Keys TallyKeys(std::string_view tally) {
  return *nostr::Keys::FromSecret(nostr::Derive(
      AsBytes(kSecret), fmt::format("xenia relay store tally {}", tally)));
}

// A record of tally "deaths" holding |total|.
nostr::Event TallyRecord(std::string_view total, int64_t created_at,
                         const nostr::Keys& keys) {
  nostr::Event event;
  event.created_at = created_at;
  event.kind = kRecordKind;
  event.tags = {{"d", "deaths"}, {"t", "ABCD1234"}};
  event.content = total;
  nostr::Sign(event, keys);
  return event;
}

// The total of |tally| as |store| finds it.
uint64_t Total(RelayStore& store, std::string_view tally = "deaths") {
  const RelayStore::SearchId id = store.Count(tally);
  std::optional<uint64_t> total;
  REQUIRE(WaitFor([&] {
    total = store.Counted(id);
    return total.has_value();
  }));
  return *total;
}

}  // namespace

TEST_CASE("Relay stores find what other instances post",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore a(Fast(relay));
  RelayStore b(Fast(relay));
  const Bytes data{1, 2, 3, 4};
  a.Publish("player", "stain", "10", data);
  REQUIRE(WaitFor([&] { return InArea(b).size() == 1; }));
  CHECK(InArea(b)[0].data == data);

  // Relays see the title, topic and area, the data only sealed.
  REQUIRE(WaitFor([&] { return !relay.events().empty(); }));
  const nostr::Event event = relay.events()[0];
  CHECK(event.kind == kPostKind);
  REQUIRE(Tag(event, "t"));
  CHECK(*Tag(event, "t") == "ABCD1234");
  REQUIRE(Tag(event, "y"));
  CHECK(*Tag(event, "y") == "stain");
  REQUIRE(Tag(event, "z"));
  CHECK(*Tag(event, "z") == "10");
  const auto opened =
      nostr::Open(nostr::Derive(AsBytes(kSecret), "xenia relay store"),
                  event.content, Context(event.pubkey));
  REQUIRE(opened);
  CHECK(*opened == data);
}

TEST_CASE("Relay stores sign each author's posts with a key of their own",
          "[net][title_servers]") {
  FakeRelay relay;
  RelayStore a(Fast(relay));
  RelayStore b(Fast(relay));
  a.Publish("player 1", "stain", "10", Bytes{1});
  a.Publish("player 2", "stain", "10", Bytes{2});
  b.Publish("player 1", "stain", "10", Bytes{3});
  REQUIRE(WaitFor([&] { return relay.events().size() == 3; }));
  // Each author's key is the same on every store.
  std::map<uint8_t, nostr::PublicKey> authors;
  for (const nostr::Event& event : relay.events()) {
    const auto opened =
        nostr::Open(nostr::Derive(AsBytes(kSecret), "xenia relay store"),
                    event.content, Context(event.pubkey));
    REQUIRE(opened);
    REQUIRE(opened->size() == 1);
    authors[(*opened)[0]] = event.pubkey;
  }
  REQUIRE(authors.size() == 3);
  CHECK(authors[1] == authors[3]);
  CHECK(authors[1] != authors[2]);
  CHECK(authors[1] == AuthorKeys("player 1").public_key());
}

TEST_CASE("Relay stores post nothing for authors without a secret",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore::Config config = Fast(relay);
  config.author_secret = [](std::string_view) {
    return std::optional<nostr::Bytes32>();
  };
  RelayStore store(config);
  CHECK(!store.Publish("player", "stain", "10", Bytes{1}).has_value());
  CHECK(!store.Rate("player", "1", RelayStore::Post{}));
  CHECK(InArea(store).empty());
  CHECK(Find(store, {"stain", "", "player"}).empty());
  std::this_thread::sleep_for(100ms);
  CHECK(relay.events().empty());
}

TEST_CASE("Relay stores show what anyone may read of a post",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore a(Fast(relay));
  RelayStore b(Fast(relay));
  const auto post =
      a.Publish("player", "stain", "10", Bytes{1}, Bytes{0xAB, 0x01});
  REQUIRE(post);
  CHECK(post->shown == Bytes{0xAB, 0x01});
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  REQUIRE(Tag(relay.events()[0], "shown"));
  CHECK(*Tag(relay.events()[0], "shown") == "ab01");
  REQUIRE(WaitFor([&] { return InArea(b).size() == 1; }));
  CHECK(InArea(b)[0].shown == Bytes{0xAB, 0x01});

  // Not when it isn't hex.
  nostr::Event odd = Post("ABCD1234", kSecret, Now(), "odd");
  odd.tags.push_back({"shown", "not hex"});
  nostr::Sign(odd, nostr::Keys::Generate());
  relay.AddStored(nostr::EventJson(odd));
  CHECK(Data(InArea(b)) == std::set<std::string>{"\x01"});
}

TEST_CASE("Relay stores keep each author's newest posts up to a limit",
          "[net][title_servers]") {
  const nostr::Keys author = AuthorKeys("player");
  const nostr::Keys other = nostr::Keys::Generate();
  FakeRelay relay;
  const nostr::Event b = Post("ABCD1234", kSecret, Now() - 20, "b", author);
  relay.AddStored(nostr::EventJson(b));
  const nostr::Event c = Post("ABCD1234", kSecret, Now() - 10, "c", author);
  relay.AddStored(nostr::EventJson(c));
  relay.AddStored(
      nostr::EventJson(Post("ABCD1234", kSecret, Now() - 40, "x", other)));
  const nostr::Event oldest =
      Post("ABCD1234", kSecret, Now() - 30, "a", author);
  relay.AddStored(nostr::EventJson(oldest));
  relay.AddStored(
      nostr::EventJson(Post("ABCD1234", kSecret, Now() - 5, "y", other)));
  relay.Store();
  RelayStore::Config config = Fast(relay);
  config.limits = {{"stain", 2}, {"mark", 1}};
  RelayStore store(config);
  // Searching takes nothing back.
  CHECK(Data(InArea(store)) == std::set<std::string>{"a", "b", "c", "x", "y"});

  // Posting takes back the author's oldest over the limit.
  REQUIRE(store.Publish("player", "stain", "10", Bytes{'d'}));
  REQUIRE(WaitFor([&] { return relay.events().size() == 3; }));
  std::set<std::string> deleted;
  for (size_t i = 1; i < 3; ++i) {
    const nostr::Event deletion = relay.events()[i];
    CHECK(deletion.kind == kDeletionKind);
    CHECK(deletion.pubkey == author.public_key());
    REQUIRE(Tag(deletion, "e"));
    deleted.insert(*Tag(deletion, "e"));
    REQUIRE(Tag(deletion, "z"));
    CHECK(*Tag(deletion, "z") == "10");
  }
  CHECK(deleted ==
        std::set<std::string>{nostr::ToHex(b.id), nostr::ToHex(oldest.id)});
  CHECK(Data(InArea(store)) == std::set<std::string>{"c", "d", "x", "y"});
  // Other areas count on their own.
  REQUIRE(store.Publish("player", "stain", "20", Bytes{'e'}));
  std::this_thread::sleep_for(200ms);
  CHECK(relay.events().size() == 4);
  // Not again what the relay still holds after it was taken back.
  REQUIRE(store.Publish("player", "stain", "10", Bytes{'f'}));
  REQUIRE(WaitFor([&] { return relay.events().size() == 6; }));
  std::this_thread::sleep_for(200ms);
  REQUIRE(relay.events().size() == 6);
  REQUIRE(Tag(relay.events()[5], "e"));
  CHECK(*Tag(relay.events()[5], "e") == nostr::ToHex(c.id));
  // The newest by when they were made, even if one is newer than the post.
  relay.AddStored(nostr::EventJson(
      Post("ABCD1234", kSecret, Now() + 30, "g", author, "mark")));
  const auto posted = store.Publish("player", "mark", "10", Bytes{'h'});
  REQUIRE(posted);
  REQUIRE(WaitFor([&] { return relay.events().size() == 8; }));
  std::this_thread::sleep_for(200ms);
  REQUIRE(relay.events().size() == 8);
  REQUIRE(Tag(relay.events()[7], "e"));
  CHECK(*Tag(relay.events()[7], "e") == nostr::ToHex(posted->id));
}

TEST_CASE("Relay stores skip posts of a topic once they expire",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.AddStored(
      nostr::EventJson(Post("ABCD1234", kSecret, Now() - 120, "old")));
  relay.AddStored(nostr::EventJson(Post("ABCD1234", kSecret, Now(), "new")));
  relay.Store();
  RelayStore::Config config = Fast(relay);
  config.lifetimes = {{"stain", 2s}};
  RelayStore store(config);
  CHECK(Data(InArea(store)) == std::set<std::string>{"new"});

  // Relays are asked to drop a post when it expires.
  const auto post = store.Publish("player", "stain", "10", Bytes{'p'});
  REQUIRE(post);
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  REQUIRE(Tag(relay.events()[0], "expiration"));
  CHECK(*Tag(relay.events()[0], "expiration") ==
        std::to_string(post->created_at + 2));
  CHECK(Data(InArea(store)).contains("p"));
  CHECK(WaitFor([&] { return InArea(store).empty(); }));
}

TEST_CASE("Relay stores skip posts once the time they name passes",
          "[net][title_servers]") {
  FakeRelay relay;
  const nostr::Keys keys = nostr::Keys::Generate();
  relay.AddStored(nostr::EventJson(
      Post("ABCD1234", kSecret, Now() - 10, "past", keys, "stain", Now() - 1)));
  relay.AddStored(nostr::EventJson(Post("ABCD1234", kSecret, Now() - 10,
                                        "future", keys, "stain", Now() + 60)));
  relay.Store();
  RelayStore::Config config = Fast(relay);
  config.lifetimes = {{"stain", 60s}};
  RelayStore store(config);
  CHECK(Data(InArea(store)) == std::set<std::string>{"future"});

  // A post may last less than its topic's posts do, not more.
  const auto brief = store.Publish("player", "stain", "10", Bytes{'b'}, {}, 2s);
  const auto long_lived =
      store.Publish("player", "stain", "10", Bytes{'l'}, {}, 120s);
  REQUIRE(brief);
  REQUIRE(long_lived);
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  const auto events = relay.events();
  REQUIRE(Tag(events[0], "expiration"));
  CHECK(*Tag(events[0], "expiration") == std::to_string(brief->created_at + 2));
  REQUIRE(Tag(events[1], "expiration"));
  CHECK(*Tag(events[1], "expiration") ==
        std::to_string(long_lived->created_at + 60));
  CHECK(Data(InArea(store)).contains("b"));
  CHECK(WaitFor([&] { return !Data(InArea(store)).contains("b"); }));
  CHECK(Data(InArea(store)).contains("l"));
}

TEST_CASE("Relay stores mark the posts that show their author plays",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore::Config config = Fast(relay);
  config.playing = {"ghost", "player"};
  config.lifetimes = {{"ghost", 60s}};
  RelayStore store(config);
  const auto ghost = store.Publish("player", "ghost", "10", Bytes{'g'});
  const auto player = store.Publish("player", "player", "10", Bytes{'p'});
  const auto stain = store.Publish("player", "stain", "10", Bytes{'s'});
  REQUIRE(ghost);
  REQUIRE(player);
  REQUIRE(stain);
  REQUIRE(WaitFor([&] { return relay.events().size() == 3; }));
  const auto events = relay.events();
  const int64_t longest = std::chrono::seconds(kLongestPlaying).count();
  CHECK(ReadPostSummary(events[0])->playing_until == ghost->created_at + 60);
  CHECK(ReadPostSummary(events[1])->playing_until ==
        player->created_at + longest);
  CHECK(!ReadPostSummary(events[2])->playing_until);

  // Not others' that would show it for longer.
  nostr::Event forever = events[1];
  std::erase_if(forever.tags,
                [](const auto& tag) { return tag[0] == "expiration"; });
  CHECK(!ReadPostSummary(forever)->playing_until);
  nostr::Event longer = forever;
  longer.tags.push_back(
      {"expiration", std::to_string(longer.created_at + longest + 1)});
  CHECK(!ReadPostSummary(longer)->playing_until);
}

TEST_CASE("Relay stores take back what authors remove",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore a(Fast(relay));
  RelayStore b(Fast(relay));
  const auto post = a.Publish("player", "message", "10", Bytes{1});
  REQUIRE(post);
  REQUIRE(WaitFor([&] { return InArea(b, "message").size() == 1; }));
  CHECK(!a.Remove("other", *post));
  CHECK(a.Remove("player", *post));
  REQUIRE(WaitFor([&] { return InArea(b, "message").empty(); }));
}

TEST_CASE("Relay stores ask to delete posts only until those expire",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore::Config config = Fast(relay);
  config.lifetimes = {{"stain", 60s}};
  RelayStore store(std::move(config));
  const auto post = store.Publish("player", "stain", "10", Bytes{1});
  REQUIRE(post);
  CHECK(store.Remove("player", *post));
  REQUIRE(store.Publish("player", "stain", "10", Bytes{2}, {}, 30s));
  std::vector<RelayStore::Post> found;
  REQUIRE(WaitFor([&] {
    found = InArea(store);
    return found.size() == 1 && found[0].data == Bytes{2};
  }));
  CHECK(store.Remove("player", found[0]));
  REQUIRE(store.Publish("player", "message", "10", Bytes{3}));
  REQUIRE(WaitFor([&] { return relay.events().size() >= 5; }));
  // Nothing about ratings, which don't outlast them.
  const auto events = relay.events();
  REQUIRE(events.size() == 5);
  for (const size_t i : {0, 2}) {
    CHECK(events[i].kind == kPostKind);
    CHECK(events[i + 1].kind == kDeletionKind);
    REQUIRE(Tag(events[i + 1], "e"));
    CHECK(*Tag(events[i + 1], "e") == nostr::ToHex(events[i].id));
    REQUIRE(Tag(events[i], "expiration"));
    REQUIRE(Tag(events[i + 1], "expiration"));
    CHECK(*Tag(events[i + 1], "expiration") == *Tag(events[i], "expiration"));
  }
  CHECK(events[4].kind == kPostKind);
}

TEST_CASE("Relay stores skip what authors asked relays to delete",
          "[net][title_servers]") {
  const nostr::Keys author = AuthorKeys("player");
  const nostr::Keys other = nostr::Keys::Generate();
  const nostr::Event kept =
      Post("ABCD1234", kSecret, Now() - 10, "kept", author);
  const nostr::Event removed =
      Post("ABCD1234", kSecret, Now(), "removed", other);
  // Only its author can delete a post.
  const nostr::Event forged = Post("ABCD1234", kSecret, Now(), "forged");
  FakeRelay relay;
  for (const nostr::Event& event : {kept, removed, Deletion(removed, other),
                                    forged, Deletion(forged, other)}) {
    relay.AddStored(nostr::EventJson(event));
  }
  RelayStore store(Fast(relay));
  CHECK(Data(InArea(store)) == std::set<std::string>{"kept", "forged"});
}

TEST_CASE("Relay stores wait as long again for what became of the posts",
          "[net][title_servers]") {
  const nostr::Keys other = nostr::Keys::Generate();
  const nostr::Event kept = Post("ABCD1234", kSecret, Now() - 10, "kept");
  const nostr::Event removed =
      Post("ABCD1234", kSecret, Now(), "removed", other);
  FakeRelay relay;
  for (const nostr::Event& event : {kept, removed, Deletion(removed, other)}) {
    relay.AddStored(nostr::EventJson(event));
  }
  // Most of the wait goes to finding the posts.
  relay.Delay(300ms);
  RelayStore::Config config = Fast(relay);
  config.max_search = 400ms;
  RelayStore store(config);
  CHECK(Data(InArea(store)) == std::set<std::string>{"kept"});
}

TEST_CASE("Relay stores ask relays what became of the posts they found",
          "[net][title_servers]") {
  const nostr::Keys author = AuthorKeys("player");
  const nostr::Event kept =
      Post("ABCD1234", kSecret, Now() - 10, "kept", author);
  const nostr::Event removed =
      Post("ABCD1234", kSecret, Now(), "removed", author);
  FakeRelay relay;
  for (const nostr::Event& event : {kept, removed, Deletion(removed, author)}) {
    relay.AddStored(nostr::EventJson(event));
  }
  RelayStore store(Fast(relay));
  CHECK(Data(InArea(store)) == std::set<std::string>{"kept"});
  // Once the posts came, which of them were deleted and who rated them.
  const std::set<std::string> ids = {nostr::ToHex(kept.id),
                                     nostr::ToHex(removed.id)};
  const std::string named =
      "[\"" + *ids.begin() + "\",\"" + *ids.rbegin() + "\"]}";
  const auto texts = relay.request_texts();
  REQUIRE(texts.size() == 2);
  CHECK(texts[0].find("\"kinds\":[5]") == std::string::npos);
  CHECK(texts[0].find("33536") == std::string::npos);
  CHECK(texts[1].find("{\"kinds\":[5],\"#e\":" + named) != std::string::npos);
  CHECK(texts[1].find("{\"kinds\":[33536],\"#t\":[\"ABCD1234\"],\"#d\":" +
                      named) != std::string::npos);
  // Not when they found nothing.
  CHECK(InArea(store, "message").empty());
  CHECK(relay.request_texts().size() == 3);

  // Nor when they ask for the posts alone.
  RelayStore::Search search{"stain", "10"};
  search.posts_only = true;
  CHECK(Data(Find(store, search)) == std::set<std::string>{"kept", "removed"});
  CHECK(relay.request_texts().size() == 4);
}

TEST_CASE("Relay stores skip seals copied from another author's post",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore store(Fast(relay));
  const auto post = store.Publish("player", "stain", "10", Bytes{1});
  REQUIRE(post);
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  nostr::Event copy = relay.events()[0];
  copy.created_at = Now() + 1;
  nostr::Sign(copy, nostr::Keys::Generate());
  relay.AddStored(nostr::EventJson(copy));
  const auto found = InArea(store);
  REQUIRE(found.size() == 1);
  CHECK(found[0].id == post->id);
}

TEST_CASE("Relay stores skip posts that aren't the title's",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.AddStored(nostr::EventJson(Post("ABCD1234", "other", Now(), "a")));
  relay.AddStored(nostr::EventJson(Post("00000001", kSecret, Now(), "b")));
  relay.AddStored(nostr::EventJson(Post("ABCD1234", kSecret, Now(), "c")));
  RelayStore store(Fast(relay));
  CHECK(Data(InArea(store)) == std::set<std::string>{"c"});
}

TEST_CASE("Relay stores find by topic and area, the newest up to a limit",
          "[net][title_servers]") {
  FakeRelay relay;
  for (int i = 0; i < 5; ++i) {
    relay.AddStored(nostr::EventJson(
        Post("ABCD1234", kSecret, Now() - 10 + i, std::to_string(i))));
  }
  relay.Store();
  RelayStore store(Fast(relay));
  REQUIRE(store.Publish("player", "stain", "2", Bytes{5}));
  REQUIRE(store.Publish("player", "message", "10", Bytes{6}));
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  CHECK(InArea(store).size() == 5);
  CHECK(Data(Find(store, {"stain", "10", "", 3})) ==
        std::set<std::string>{"2", "3", "4"});
  CHECK(Find(store, {"stain", "2"}).size() == 1);
  CHECK(InArea(store, "message").size() == 1);
  CHECK(Find(store, {"message", "2"}).empty());
}

TEST_CASE("Relay stores find an author's posts wherever they are",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  {
    RelayStore store(Fast(relay));
    REQUIRE(store.Publish("player", "message", "10", Bytes{1}));
    REQUIRE(store.Publish("player", "message", "20", Bytes{2}));
    REQUIRE(store.Publish("other", "message", "10", Bytes{3}));
    REQUIRE(WaitFor([&] { return relay.events().size() == 3; }));
  }
  RelayStore store(Fast(relay));
  const auto found = Find(store, {"message", "", "player"});
  CHECK(Data(found) == std::set<std::string>{"\x01", "\x02"});
  REQUIRE(!found.empty());
  CHECK(store.Remove("player", found[0]));
  // With its rating record.
  REQUIRE(WaitFor([&] { return relay.events().size() == 5; }));
  CHECK(relay.events()[3].kind == kDeletionKind);
  CHECK(relay.events()[4].kind == kDeletionKind);
}

TEST_CASE("Relay stores end searches once relays sent all they hold, or later",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore::Config config = Fast(relay);
  config.max_search = 300ms;
  RelayStore store(config);
  REQUIRE(store.Publish("player", "stain", "10", Bytes{1}));
  REQUIRE(WaitFor([&] { return InArea(store).size() == 1; }));
  // Not waiting past the wait for a relay that doesn't answer.
  relay.Mute();
  std::this_thread::sleep_for(50ms);
  const RelayStore::SearchId id = store.Start({"stain", "10"});
  std::this_thread::sleep_for(100ms);
  CHECK(!store.Found(id));
  std::this_thread::sleep_for(300ms);
  const auto found = store.Found(id);
  REQUIRE(found);
  CHECK(found->empty());
}

TEST_CASE("Relay stores end searches once every relay sent all it holds",
          "[net][title_servers]") {
  FakeRelay fast;
  fast.AddStored(nostr::EventJson(Post("ABCD1234", kSecret, Now(), "a")));
  // Slower, and the only one holding a post.
  FakeRelay slow;
  slow.AddStored(nostr::EventJson(Post("ABCD1234", kSecret, Now(), "b")));
  slow.Delay(200ms);
  RelayStore::Config config = Fast(fast);
  config.relays = Pool({fast.url(), slow.url()});
  RelayStore store(config);
  REQUIRE(WaitFor([&] { return config.relays->connected() == 2; }));
  CHECK(Data(InArea(store)) == std::set<std::string>{"a", "b"});

  // Nor before the shortest search, while other relays may still connect.
  config = Fast(fast);
  config.min_search = 300ms;
  RelayStore other(config);
  REQUIRE(WaitFor([&] { return config.relays->connected() == 1; }));
  const RelayStore::SearchId id = other.Start({"stain", "10"});
  std::this_thread::sleep_for(150ms);
  CHECK(!other.Found(id));
  std::optional<std::vector<RelayStore::Post>> found;
  REQUIRE(WaitFor([&] {
    found = other.Found(id);
    return found.has_value();
  }));
  CHECK(Data(*found) == std::set<std::string>{"a"});
}

TEST_CASE("Relay stores close what they asked the relays they share for",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore::Config config = Fast(relay);
  {
    RelayStore a(config);
    a.SignIn("player");
    a.Start({"stain", "10"});
    REQUIRE(WaitFor([&] { return relay.requests().size() >= 2; }));
  }
  REQUIRE(WaitFor([&] {
    const auto closes = relay.closes();
    for (const std::string& request : relay.requests()) {
      if (std::find(closes.begin(), closes.end(), request) == closes.end()) {
        return false;
      }
    }
    return true;
  }));
  // What still comes over them goes to the stores left.
  RelayStore b(config);
  REQUIRE(b.Publish("player", "stain", "10", Bytes{2}));
  REQUIRE(WaitFor([&] { return InArea(b).size() == 1; }));
}

TEST_CASE("Relay stores count one rating of a post for each rater",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore a(Fast(relay));
  RelayStore b(Fast(relay));
  const auto post = a.Publish("player", "message", "10", Bytes{1});
  REQUIRE(post);
  std::vector<RelayStore::Post> found;
  REQUIRE(WaitFor([&] {
    found = InArea(b, "message");
    return !found.empty();
  }));
  CHECK(b.Rate("rater 1", "1", found[0]));
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  CHECK(b.Rate("rater 1", "1", found[0]));
  std::this_thread::sleep_for(200ms);
  CHECK(relay.events().size() == 2);
  CHECK(b.Rate("rater 2", "1", found[0]));
  REQUIRE(WaitFor([&] { return relay.events().size() == 3; }));
  CHECK(Ratings(a, post->id) == 2u);
  CHECK(Ratings(b, post->id) == 2u);
  // As another of theirs, such as a character.
  CHECK(b.Rate("rater 1", "2", found[0]));
  REQUIRE(WaitFor([&] { return relay.events().size() == 4; }));
  CHECK(Ratings(b, post->id) == 3u);

  // One record of the post's ratings, which every copy of the title can sign
  // and anyone can read.
  const nostr::Event record = relay.events()[2];
  CHECK(record.kind == kRecordKind);
  CHECK(record.pubkey == RatingKeys(post->id).public_key());
  REQUIRE(Tag(record, "d"));
  CHECK(*Tag(record, "d") == nostr::ToHex(post->id));
  REQUIRE(Tag(record, "t"));
  CHECK(*Tag(record, "t") == "ABCD1234");
  CHECK(Raters(record) ==
        std::set<std::string>{Rater("rater 1"), Rater("rater 2")});
  // Who rated it last.
  REQUIRE(Tag(record, "r"));
  CHECK(*Tag(record, "r") == Rater("rater 2"));
}

TEST_CASE("Relay stores find the ratings of posts with them",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  std::optional<RelayStore::Post> post;
  {
    RelayStore a(Fast(relay));
    post = a.Publish("player", "message", "10", Bytes{1});
    REQUIRE(post);
    CHECK(a.Rate("rater", "1", *post));
    REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  }
  const nostr::Event posted = relay.events()[0];
  const nostr::Event record = relay.events()[1];
  // Whose post it is, for them to hear of ratings as they come.
  REQUIRE(Tag(record, "p"));
  CHECK(*Tag(record, "p") == nostr::ToHex(post->author));

  RelayStore b(Fast(relay));
  CHECK(Ratings(b, post->id) == 1u);
  bool asked = false;
  for (const std::string& text : relay.request_texts()) {
    asked |= text.find("{\"kinds\":[33536],\"#t\":[\"ABCD1234\"],\"#d\":[\"" +
                       nostr::ToHex(post->id) + "\"]}") != std::string::npos;
  }
  CHECK(asked);
  const auto own = Find(b, {"message", "", "player"});
  REQUIRE(own.size() == 1);
  CHECK(own[0].ratings == 1);

  // Even when relays send the record first.
  FakeRelay other;
  other.AddStored(nostr::EventJson(record));
  other.AddStored(nostr::EventJson(posted));
  RelayStore c(Fast(other));
  CHECK(Ratings(c, post->id) == 1u);
}

TEST_CASE("Relay stores tell of ratings of their authors' posts as they come",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  std::optional<RelayStore::Post> post;
  {
    RelayStore store(Fast(relay));
    post = store.Publish("player", "message", "10", Bytes{1});
    REQUIRE(post);
    REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  }
  // Not of ratings from before.
  relay.AddStored(nostr::EventJson(
      Record(post->id, {Rater("earlier")}, Now() - 100, RatingKeys(post->id))));
  RelayStore a(Fast(relay));
  a.SignIn("player");
  std::this_thread::sleep_for(200ms);
  CHECK(a.TakeRatings().empty());

  RelayStore b(Fast(relay));
  std::vector<RelayStore::Post> found;
  REQUIRE(WaitFor([&] {
    found = InArea(b, "message");
    return !found.empty();
  }));
  CHECK(b.Rate("rater", "1", found[0]));
  std::vector<RelayStore::Rating> ratings;
  REQUIRE(WaitFor([&] {
    for (RelayStore::Rating& rating : a.TakeRatings()) {
      ratings.push_back(std::move(rating));
    }
    return !ratings.empty();
  }));
  std::this_thread::sleep_for(200ms);
  CHECK(a.TakeRatings().empty());
  REQUIRE(ratings.size() == 1);
  CHECK(ratings[0].author == "player");
  CHECK(ratings[0].post == post->id);
  CHECK(fmt::format("{:016x}", ratings[0].rater) == Rater("rater"));
  CHECK(ratings[0].ratings == 2);
  CHECK(Ratings(a, post->id) == 2u);
  // Nor of others' posts.
  CHECK(b.TakeRatings().empty());
}

TEST_CASE("Relay stores skip ratings not signed with the post's rating key",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore store(Fast(relay));
  const auto post = store.Publish("player", "message", "10", Bytes{1});
  const auto other = store.Publish("player", "message", "10", Bytes{2});
  REQUIRE(post);
  REQUIRE(other);
  relay.AddStored(nostr::EventJson(
      Record(post->id, {Rater("a")}, Now(), nostr::Keys::Generate())));
  // Nor moved from another post.
  relay.AddStored(nostr::EventJson(
      Record(post->id, {Rater("b")}, Now(), RatingKeys(other->id))));
  relay.AddStored(nostr::EventJson(Record(other->id, {Rater("c"), Rater("d")},
                                          Now(), RatingKeys(other->id))));
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  CHECK(Ratings(store, post->id) == 0u);
  CHECK(Ratings(store, other->id) == 2u);
}

TEST_CASE("Relay stores add their rating to every rater relays hold",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore a(Fast(relay));
  const auto post = a.Publish("player", "message", "10", Bytes{1});
  REQUIRE(post);
  // Versions of its record that different relays kept.
  relay.AddStored(nostr::EventJson(
      Record(post->id, {Rater("a")}, Now() - 20, RatingKeys(post->id))));
  relay.AddStored(nostr::EventJson(
      Record(post->id, {Rater("b")}, Now() - 10, RatingKeys(post->id))));
  RelayStore b(Fast(relay));
  CHECK(b.Rate("rater", "1", *post));
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  const nostr::Event record = relay.events()[1];
  CHECK(Raters(record) ==
        std::set<std::string>{Rater("a"), Rater("b"), Rater("rater")});
  CHECK(record.created_at > Now() - 10);
}

TEST_CASE("Relay stores take back a post's ratings with it",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore a(Fast(relay));
  RelayStore b(Fast(relay));
  const auto post = a.Publish("player", "message", "10", Bytes{1});
  REQUIRE(post);
  CHECK(b.Rate("rater", "1", *post));
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  CHECK(Ratings(b, post->id) == 1u);
  CHECK(a.Remove("player", *post));
  REQUIRE(WaitFor([&] { return relay.events().size() == 4; }));
  // Its author asks the relays to delete the record too, with the key it's
  // signed with.
  const nostr::Keys keys = RatingKeys(post->id);
  const nostr::Event deletion = relay.events()[3];
  CHECK(deletion.kind == kDeletionKind);
  CHECK(deletion.pubkey == keys.public_key());
  REQUIRE(Tag(deletion, "a"));
  CHECK(*Tag(deletion, "a") == "33536:" + nostr::ToHex(keys.public_key()) +
                                   ":" + nostr::ToHex(post->id));
  CHECK(!Ratings(b, post->id));
  // Both for good, as the post would have lasted.
  CHECK(!Tag(relay.events()[2], "expiration"));
  CHECK(!Tag(deletion, "expiration"));
}

TEST_CASE("Relay stores add to a tally's total", "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  RelayStore a(Fast(relay));
  RelayStore b(Fast(relay));
  a.Add("deaths", 1);
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  a.Add("deaths", 2);
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  b.Add("deaths", 4);
  REQUIRE(WaitFor([&] { return relay.events().size() == 3; }));
  CHECK(Total(a) == 7);
  CHECK(Total(b) == 7);
  CHECK(Total(b, "kills") == 0);

  // One record of the tally, which every copy of the title can sign and
  // anyone can read.
  const nostr::Event record = relay.events()[2];
  CHECK(record.kind == kRecordKind);
  CHECK(record.pubkey == TallyKeys("deaths").public_key());
  REQUIRE(Tag(record, "d"));
  CHECK(*Tag(record, "d") == "deaths");
  REQUIRE(Tag(record, "t"));
  CHECK(*Tag(record, "t") == "ABCD1234");
  CHECK(record.content == "7");
}

TEST_CASE("Relay stores take the highest total of a tally's records",
          "[net][title_servers]") {
  const nostr::Keys keys = TallyKeys("deaths");
  FakeRelay relay;
  relay.Store();
  // Versions of its record that different relays kept.
  const int64_t newest = Now() + 30;
  relay.AddStored(nostr::EventJson(TallyRecord("7", Now() - 20, keys)));
  relay.AddStored(nostr::EventJson(TallyRecord("5", newest, keys)));
  // Not those that hold no total.
  for (const std::string_view total :
       {"", "-1", "100 ", "1e9", "99999999999999999999"}) {
    relay.AddStored(nostr::EventJson(TallyRecord(total, Now(), keys)));
  }
  // Nor signed with another key.
  relay.AddStored(
      nostr::EventJson(TallyRecord("100", Now(), nostr::Keys::Generate())));
  relay.AddStored(
      nostr::EventJson(TallyRecord("100", Now(), TallyKeys("kills"))));
  RelayStore store(Fast(relay));
  CHECK(Total(store) == 7);
  // Adding to it replaces them all.
  store.Add("deaths", 1);
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  CHECK(relay.events()[0].content == "8");
  CHECK(relay.events()[0].created_at > newest);
  CHECK(Total(store) == 8);
}

TEST_CASE("Relay stores don't start a tally over before every relay answers",
          "[net][title_servers]") {
  FakeRelay empty;
  empty.Store();
  FakeRelay holding;
  holding.Store();
  holding.AddStored(
      nostr::EventJson(TallyRecord("7", Now() - 20, TallyKeys("deaths"))));
  holding.Delay(1s);
  RelayStore::Config config = Fast(empty);
  config.relays = Pool({empty.url(), holding.url()});
  config.max_search = 200ms;
  const auto relays = config.relays;
  RelayStore store(std::move(config));
  REQUIRE(WaitFor([&] { return relays->connected() == 2; }));
  store.Add("deaths", 1);
  std::this_thread::sleep_for(500ms);
  CHECK(empty.events().empty());
  CHECK(holding.events().empty());

  holding.Delay(0ms);
  store.Add("deaths", 1);
  REQUIRE(WaitFor([&] { return empty.events().size() == 1; }));
  CHECK(empty.events()[0].content == "8");

  // One that holds it is enough to add to it.
  holding.Delay(1s);
  store.Add("deaths", 1);
  REQUIRE(WaitFor([&] { return empty.events().size() == 2; }));
  CHECK(empty.events()[1].content == "9");
}

TEST_CASE("Relay stores count tallies up to the most they can hold",
          "[net][title_servers]") {
  constexpr uint64_t kMost = std::numeric_limits<uint64_t>::max();
  FakeRelay relay;
  relay.Store();
  RelayStore store(Fast(relay));
  store.Add("deaths", kMost - 1);
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  store.Add("deaths", 5);
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  CHECK(Total(store) == kMost);
}

TEST_CASE("Relay stores pass notices to the authors they're for",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  // Not those sent before they signed in.
  relay.AddStored(nostr::EventJson(
      Notice(AuthorKeys("sender"), "player", "earlier", Now() - 100)));
  RelayStore a(Fast(relay));
  a.SignIn("player");
  std::this_thread::sleep_for(200ms);
  CHECK(a.TakeNotices().empty());

  RelayStore b(Fast(relay));
  CHECK(b.Send("sender", AuthorKeys("player").public_key(), "knock",
               AsBytes("now")));
  CHECK(b.Send("sender", AuthorKeys("other").public_key(), "knock",
               AsBytes("not theirs")));
  std::vector<RelayStore::Notice> notices;
  REQUIRE(WaitFor([&] {
    Take(a, notices);
    return !notices.empty();
  }));
  std::this_thread::sleep_for(200ms);
  Take(a, notices);
  REQUIRE(notices.size() == 1);
  CHECK(notices[0].to == "player");
  CHECK(notices[0].from == AuthorKeys("sender").public_key());
  CHECK(notices[0].topic == "knock");
  CHECK(notices[0].data == Bytes{'n', 'o', 'w'});
  CHECK(b.TakeNotices().empty());
  // Sealed and signed like posts, as an event relays pass on and keep none
  // of.
  const nostr::Event sent = relay.events().at(0);
  CHECK(sent.kind == kNoticeKind);
  CHECK(sent.kind >= 20000);
  CHECK(sent.kind < 30000);
  CHECK(sent.pubkey == AuthorKeys("sender").public_key());
  CHECK(sent.content.find("now") == std::string::npos);
  // Nothing from authors without a secret.
  RelayStore::Config config = Fast(relay);
  config.author_secret = [](std::string_view) { return std::nullopt; };
  RelayStore anonymous(std::move(config));
  CHECK(!anonymous.Send("sender", AuthorKeys("player").public_key(), "knock",
                        AsBytes("anonymous")));
}

TEST_CASE("Relay stores pass notices to the other authors in an area",
          "[net][title_servers]") {
  FakeRelay relay;
  RelayStore a(Fast(relay));
  RelayStore b(Fast(relay));
  RelayStore sender(Fast(relay));
  a.Enter("player", "10");
  b.Enter("other", "10");
  sender.Enter("sender", "10");
  REQUIRE(WaitFor([&] { return relay.requests().size() == 3; }));
  // Only where they are now.
  b.Enter("other", "20");
  REQUIRE(WaitFor([&] {
    return relay.requests().size() == 4 && relay.closes().size() == 1;
  }));
  CHECK(sender.SendToArea("sender", "10", "bell", AsBytes("ring")));
  std::vector<RelayStore::Notice> notices;
  REQUIRE(WaitFor([&] {
    Take(a, notices);
    return !notices.empty();
  }));
  std::this_thread::sleep_for(200ms);
  Take(a, notices);
  REQUIRE(notices.size() == 1);
  CHECK(notices[0].to == "player");
  CHECK(notices[0].from == AuthorKeys("sender").public_key());
  CHECK(notices[0].topic == "bell");
  CHECK(notices[0].data == Bytes{'r', 'i', 'n', 'g'});
  CHECK(notices[0].area == "10");
  // Not to the sender.
  CHECK(sender.TakeNotices().empty());
  CHECK(b.TakeNotices().empty());
  const nostr::Event sent = relay.events().at(0);
  CHECK(sent.kind == kNoticeKind);
  REQUIRE(Tag(sent, "z"));
  CHECK(*Tag(sent, "z") == "10");
  CHECK(!Tag(sent, "p"));
  CHECK(sender.SendToArea("sender", "20", "bell", AsBytes("again")));
  REQUIRE(WaitFor([&] {
    Take(b, notices);
    return notices.size() == 2;
  }));
  CHECK(notices[1].to == "other");
  CHECK(notices[1].area == "20");
  CHECK(a.TakeNotices().empty());
  // Nothing from authors without a secret.
  RelayStore::Config config = Fast(relay);
  config.author_secret = [](std::string_view) { return std::nullopt; };
  RelayStore anonymous(std::move(config));
  CHECK(!anonymous.SendToArea("sender", "10", "bell", AsBytes("anonymous")));
}

TEST_CASE("Relay stores skip notices that aren't the title's or don't open",
          "[net][title_servers]") {
  FakeRelay relay;
  RelayStore store(Fast(relay));
  store.SignIn("player");
  REQUIRE(WaitFor([&] { return relay.requests().size() == 1; }));
  const nostr::Keys sender = AuthorKeys("sender");
  const nostr::PublicKey other = AuthorKeys("other").public_key();
  relay.SendToSubscriptions(nostr::EventJson(
      Notice(sender, "player", "other title", Now(), "DCBA4321")));
  relay.SendToSubscriptions(nostr::EventJson(
      Notice(sender, "player", "copied seal", Now(), "ABCD1234", &other)));
  relay.SendToSubscriptions(nostr::EventJson(Notice(sender, "player", "good")));
  std::vector<RelayStore::Notice> notices;
  REQUIRE(WaitFor([&] {
    Take(store, notices);
    return !notices.empty();
  }));
  std::this_thread::sleep_for(200ms);
  Take(store, notices);
  REQUIRE(notices.size() == 1);
  CHECK(notices[0].data == Bytes{'g', 'o', 'o', 'd'});
}

}  // namespace xe::net::title_servers::test
