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
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/net/leaderboard_store.h"
#include "xenia/net/nostr/seal.h"
#include "xenia/net/nostr/testing/fake_relay.h"
#include "xenia/net/xnet_secure.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::test {
namespace {

using namespace std::chrono_literals;
using nostr::test::FakeRelay;
using nostr::test::WaitFor;

constexpr uint32_t kTitle = 0xABCD1234;
constexpr uint32_t kView = 0x1F;
constexpr uint32_t kLastView = 0x2F;
constexpr uint32_t kUnknownView = 0x3F;

std::span<const uint8_t> AsBytes(std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

// A folder of the test's own, gone with it.
struct Folder {
  Folder() {
    nostr::Bytes32 name;
    Random(name);
    path = std::filesystem::temp_directory_path() /
           ("xenia-leaderboards-" + nostr::ToHex(name).substr(0, 16));
  }
  ~Folder() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  std::filesystem::path path;
};

LeaderboardStore::Config Fast(std::vector<std::string> urls,
                              const Folder& folder,
                              std::string_view secret = "title secret") {
  nostr::RelayPool::Timing timing;
  timing.first_retry = 20ms;
  timing.max_retry = 100ms;
  LeaderboardStore::Config config;
  config.relays = std::make_shared<nostr::RelayPool>(urls, timing);
  config.title_id = kTitle;
  config.title_secret.assign(secret.begin(), secret.end());
  config.player_secret =
      [](std::string_view player) -> std::optional<nostr::Bytes32> {
    if (player == "guest") {
      return std::nullopt;
    }
    return nostr::Derive(AsBytes(player), "player");
  };
  config.player_file = [path = folder.path](std::string_view player) {
    return path / std::string(player) / "ABCD1234.jsonl";
  };
  config.combine = [](uint32_t view, const Standing& older,
                      const Standing& newer) -> std::optional<Standing> {
    if (view == kUnknownView) {
      return std::nullopt;
    }
    Standing standing = newer;
    // A view of the last rating and others of the sum.
    if (view != kLastView) {
      standing.rating = *older.rating + *newer.rating;
    }
    return standing;
  };
  config.min_search = 0ms;
  config.max_search = 500ms;
  return config;
}

void Connect(const LeaderboardStore::Config& config, size_t relays = 1) {
  REQUIRE(WaitFor([&] { return config.relays->connected() == relays; }));
}

Standing Row(uint64_t xuid, std::string gamertag, int64_t rating) {
  Standing standing;
  standing.view_name = "Best \"laps\"";
  standing.hidden = true;
  standing.lowest_first = true;
  standing.rating_hidden = true;
  standing.xuid = xuid;
  standing.gamertag = std::move(gamertag);
  standing.rating = rating;
  standing.columns = {{1, 1, int64_t(-7), "Laps"},
                      {2, 2, INT64_MAX, "Distance"},
                      {3, 3, 0.1, "Average", true}};
  return standing;
}

// Adds |points| to the player's rating.
LeaderboardStore::Update Adding(int64_t points) {
  return [points](const Standing* current) {
    return Row(9, "Player", (current ? *current->rating : 0) + points);
  };
}

struct Result {
  std::vector<Standing> standings;
  bool heard = false;
};

Result ReadView(LeaderboardStore& store, std::vector<std::string> players = {},
                uint32_t view = kView) {
  auto promise = std::make_shared<std::promise<Result>>();
  auto future = promise->get_future();
  store.Read(view, players,
             [promise](std::vector<Standing> standings, bool heard) {
               promise->set_value({std::move(standings), heard});
             });
  REQUIRE(future.wait_for(10s) == std::future_status::ready);
  return future.get();
}

std::vector<nostr::Event> Records(FakeRelay& relay) { return relay.events(); }

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string Record(const nostr::Keys& keys, int64_t created_at,
                   std::string content) {
  nostr::Event event;
  event.created_at = created_at;
  event.kind = kStandingKind;
  event.tags = {{"d", fmt::format("{:08X}", kView)},
                {"t", fmt::format("{:08X}", kTitle)}};
  event.content = std::move(content);
  nostr::Sign(event, keys);
  return nostr::EventJson(event);
}

// The record of |keys|'s player, sealed only with the title's |secret|.
std::string RatedRecord(const nostr::Keys& keys, int64_t created_at,
                        uint16_t xuid, int64_t rating,
                        std::string_view secret = "title secret") {
  const nostr::Bytes32 key =
      nostr::Derive(AsBytes(secret), "xenia leaderboards xuid");
  const std::string kind = std::to_string(kStandingKind);
  std::vector<uint8_t> context(kind.begin(), kind.end());
  context.insert(context.end(), keys.public_key().begin(),
                 keys.public_key().end());
  const std::vector<uint8_t> sealed{
      0, 9, 0, 0, 0, 0, uint8_t(xuid >> 8), uint8_t(xuid)};
  return Record(
      keys, created_at,
      fmt::format(
          R"({{"view":"","gamertag":"P","xuid":"{}","rating":"{}","columns":[]}})",
          nostr::Seal(key, sealed, context), rating));
}

// Gives |relay| a record of each player from 0, rated their number and dated
// |date| of it.
void AddPlayers(FakeRelay& relay, int count,
                const std::function<int64_t(int player)>& date) {
  for (int i = 0; i < count; ++i) {
    relay.AddStored(
        RatedRecord(nostr::Keys::Generate(), date(i), uint16_t(i), i));
  }
}

// What |player| of a store with Fast's settings signs with.
nostr::Keys PlayerKeys(std::string_view player) {
  return *nostr::Keys::FromSecret(nostr::Derive(
      nostr::Derive(AsBytes(player), "player"), "xenia leaderboards ABCD1234"));
}

}  // namespace

TEST_CASE("Leaderboards carry a standing to other instances",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  Folder mine, theirs;
  const auto config = Fast({relay.url()}, mine);
  Connect(config);
  LeaderboardStore store(config);
  REQUIRE(store.Write("me", kView, [](const Standing* current) {
    CHECK_FALSE(current);
    return Row(0x0009000000000001, "Player One", -5000);
  }));
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));

  const nostr::Event record = Records(relay)[0];
  CHECK(record.kind == kStandingKind);
  CHECK(record.tags == std::vector<std::vector<std::string>>{
                           {"d", "0000001F"}, {"t", "ABCD1234"}});
  CHECK(record.content.find("Player One") != std::string::npos);
  CHECK(record.content.find("9000000000001") == std::string::npos);
  // Builds that only know the title's secret read the XUID too.
  rapidjson::Document content;
  content.Parse(record.content.c_str());
  REQUIRE(content.IsObject());
  REQUIRE(content.HasMember("xuid"));
  std::vector<uint8_t> context = {'3', '3', '5', '3', '7'};
  context.insert(context.end(), record.pubkey.begin(), record.pubkey.end());
  CHECK(nostr::Open(
            nostr::Derive(AsBytes("title secret"), "xenia leaderboards xuid"),
            content["xuid"].GetString(),
            context) == std::vector<uint8_t>{0, 9, 0, 0, 0, 0, 0, 1});

  const auto other_config = Fast({relay.url()}, theirs);
  Connect(other_config);
  LeaderboardStore other(other_config);
  const Result read = ReadView(other);
  CHECK(read.heard);
  REQUIRE(read.standings.size() == 1);
  Standing expected = Row(0x0009000000000001, "Player One", -5000);
  expected.updated_at = record.created_at;
  expected.player = record.pubkey;
  CHECK(read.standings[0] == expected);
  CHECK(ReadView(other, {}, kView + 1).standings.empty());
}

TEST_CASE("Leaderboards carry standings without a rating",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  Folder folder;
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  store.Write("me", kView, [](const Standing*) {
    Standing standing = Row(1, "Player One", 0);
    standing.rating.reset();
    return standing;
  });
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  const Result read = ReadView(store);
  REQUIRE(read.standings.size() == 1);
  CHECK_FALSE(read.standings[0].rating);
  CHECK(read.standings[0].columns.size() == 3);
}

TEST_CASE("Leaderboards tell a rating titles show from one of an older record",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  Folder folder;
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  REQUIRE(store.Write("me", kView, [](const Standing*) {
    Standing standing = Row(9, "Player", 5);
    standing.rating_hidden = false;
    return standing;
  }));
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  CHECK(Records(relay)[0].content.find("\"rating_hidden\":false") !=
        std::string::npos);
  const Result read = ReadView(store, {"me"});
  REQUIRE(read.standings.size() == 1);
  CHECK_FALSE(read.standings[0].rating_hidden);
}

TEST_CASE("Leaderboards have one standing for an XUID", "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  Folder folder;
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  // The same XUID each time.
  store.Write("me", kView, Adding(1));
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  // The second of their records is newer than any other.
  store.Write("them", kView, Adding(100));
  store.Write("them", kView, Adding(100));
  REQUIRE(WaitFor([&] { return Records(relay).size() == 3; }));
  Result read = ReadView(store);
  REQUIRE(read.standings.size() == 1);
  CHECK(read.standings[0].rating == 200);
  read = ReadView(store, {"me"});
  REQUIRE(read.standings.size() == 1);
  CHECK(read.standings[0].rating == 1);
}

TEST_CASE("Leaderboards share standings between editions of a title",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  Folder mine, theirs;
  const auto edition_config = Fast({relay.url()}, theirs, "another secret");
  Connect(edition_config);
  LeaderboardStore edition(edition_config);
  REQUIRE(edition.Write("me", kView, Adding(1)));
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  // Without the title ID's seal it takes the edition's secret.
  relay.AddStored(RatedRecord(nostr::Keys::Generate(), Now(), 1, 50));
  relay.AddStored(
      RatedRecord(nostr::Keys::Generate(), Now(), 2, 60, "another secret"));

  const auto config = Fast({relay.url()}, mine);
  Connect(config);
  LeaderboardStore store(config);
  const auto ratings = [](LeaderboardStore& store) {
    std::set<int64_t> ratings;
    for (const Standing& standing : ReadView(store).standings) {
      ratings.insert(*standing.rating);
    }
    return ratings;
  };
  CHECK(ratings(store) == std::set<int64_t>{1, 50});
  CHECK(ratings(edition) == std::set<int64_t>{1, 60});

  // The player goes on from what they did in the other edition.
  REQUIRE(store.Write("me", kView, Adding(2)));
  REQUIRE(WaitFor([&] { return Records(relay).size() == 2; }));
  CHECK(ratings(edition) == std::set<int64_t>{3, 60});
}

TEST_CASE("Leaderboards update a standing in place", "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  Folder folder;
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  // Together, so neither may lose the other's.
  store.Write("me", kView, Adding(40));
  store.Write("me", kView, Adding(2));
  REQUIRE(WaitFor([&] { return Records(relay).size() == 2; }));
  CHECK(Records(relay)[1].created_at > Records(relay)[0].created_at);
  const Result read = ReadView(store, {"me"});
  REQUIRE(read.standings.size() == 1);
  CHECK(read.standings[0].rating == 42);

  SECTION("and publish nothing when it stays the same") {
    std::promise<void> asked;
    store.Write("me", kView, [&](const Standing*) -> std::optional<Standing> {
      return std::nullopt;
    });
    store.Write("me", kView, Adding(0));
    store.Write("me", kView, [&](const Standing*) -> std::optional<Standing> {
      asked.set_value();
      return std::nullopt;
    });
    asked.get_future().wait();
    ReadView(store, {"me"});
    CHECK(Records(relay).size() == 2);
  }
  SECTION("and reset it before the next read") {
    REQUIRE(store.Reset("me", kView));
    CHECK(ReadView(store, {"me"}).standings.empty());
  }
  SECTION("and reset it for good") {
    REQUIRE(store.Reset("me", kView));
    REQUIRE(WaitFor([&] { return Records(relay).size() == 3; }));
    CHECK(ReadView(store, {"me"}).standings.empty());
    store.Write("me", kView, Adding(3));
    REQUIRE(WaitFor([&] { return Records(relay).size() == 4; }));
    CHECK(ReadView(store, {"me"}).standings[0].rating == 3);
  }
}

TEST_CASE("Leaderboards don't write for players who can't sign",
          "[leaderboard_store]") {
  FakeRelay relay;
  Folder folder;
  LeaderboardStore store(Fast({relay.url()}, folder));
  CHECK_FALSE(store.Write("guest", kView, Adding(1)));
  CHECK_FALSE(store.Reset("guest", kView));
}

TEST_CASE("Leaderboards build on the relays' standing without a kept one",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  Folder first, second;
  {
    const auto config = Fast({relay.url()}, first);
    Connect(config);
    LeaderboardStore store(config);
    store.Write("me", kView, Adding(42));
    REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  }
  // The same player on another machine.
  const auto config = Fast({relay.url()}, second);
  Connect(config);
  LeaderboardStore store(config);
  store.Write("me", kView, Adding(1));
  REQUIRE(WaitFor([&] { return Records(relay).size() == 2; }));
  CHECK(ReadView(store, {"me"}).standings[0].rating == 43);
}

TEST_CASE("Leaderboards restore what the relays lose", "[leaderboard_store]") {
  Folder folder;
  std::vector<nostr::Event> kept;
  {
    FakeRelay relay;
    relay.Store();
    const auto config = Fast({relay.url()}, folder);
    Connect(config);
    LeaderboardStore store(config);
    store.Write("me", kView, Adding(42));
    REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
    store.Write("me", kView + 1, Adding(7));
    REQUIRE(WaitFor([&] { return Records(relay).size() == 2; }));
    kept = Records(relay);
  }
  FakeRelay relay;
  relay.Store();
  // The first view's record is still there.
  relay.AddStored(nostr::EventJson(kept[0]));
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  SECTION("when asked to") {
    store.Restore("me");
    REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
    ReadView(store);
    REQUIRE(Records(relay).size() == 1);
    CHECK(Records(relay)[0] == kept[1]);
  }
  SECTION("when reading") {
    const Result read = ReadView(store, {"me"}, kView + 1);
    REQUIRE(read.standings.size() == 1);
    CHECK(read.standings[0].rating == 7);
    REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
    CHECK(Records(relay)[0] == kept[1]);
  }
  SECTION("when writing") {
    store.Write("me", kView + 1, Adding(1));
    REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
    CHECK(ReadView(store, {"me"}, kView + 1).standings[0].rating == 8);
  }
}

TEST_CASE("Leaderboards ignore kept records that were edited",
          "[leaderboard_store]") {
  Folder folder;
  FakeRelay relay;
  relay.Store();
  {
    const auto config = Fast({relay.url()}, folder);
    Connect(config);
    LeaderboardStore store(config);
    store.Write("me", kView, Adding(42));
    REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  }
  const auto path = folder.path / "me" / "ABCD1234.jsonl";
  std::string text;
  {
    std::ifstream in(path, std::ios::binary);
    text.assign(std::istreambuf_iterator<char>(in), {});
  }
  const std::string_view rating = R"(\"42\")";
  const size_t at = text.find(rating);
  REQUIRE(at != std::string::npos);
  text.replace(at, rating.size(), R"(\"99999\")");
  std::ofstream(path, std::ios::binary | std::ios::trunc) << text;

  SECTION("and go by the relays' instead") {
    const auto config = Fast({relay.url()}, folder);
    Connect(config);
    LeaderboardStore store(config);
    store.Restore("me");
    const Result read = ReadView(store, {"me"});
    REQUIRE(read.standings.size() == 1);
    CHECK(read.standings[0].rating == 42);
    CHECK(Records(relay).size() == 1);
  }
  SECTION("and never publish them") {
    FakeRelay empty;
    empty.Store();
    const auto config = Fast({empty.url()}, folder);
    Connect(config);
    LeaderboardStore store(config);
    store.Restore("me");
    CHECK(ReadView(store, {"me"}).standings.empty());
    CHECK(Records(empty).empty());
  }
}

TEST_CASE("Leaderboards keep what's written while no relay answers",
          "[leaderboard_store]") {
  Folder folder;
  {
    FakeRelay relay;
    const auto config = Fast({relay.url()}, folder);
    Connect(config);
    LeaderboardStore store(config);
    store.Write("me", kView, Adding(5));
    REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  }
  {
    FakeRelay silent(false);
    LeaderboardStore store(Fast({silent.url()}, folder));
    store.Write("me", kView, Adding(2));
    const Result read = ReadView(store, {"me"});
    CHECK_FALSE(read.heard);
  }
  FakeRelay relay;
  relay.Store();
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  store.Restore("me");
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  CHECK(ReadView(store).standings[0].rating == 7);
}

TEST_CASE("Leaderboards don't start over before a relay answers",
          "[leaderboard_store]") {
  FakeRelay relay(false);
  relay.Store();
  Folder first, second;
  {
    FakeRelay early;
    const auto config = Fast({early.url()}, first);
    Connect(config);
    LeaderboardStore store(config);
    store.Write("me", kView, Adding(42));
    REQUIRE(WaitFor([&] { return Records(early).size() == 1; }));
    relay.AddStored(nostr::EventJson(Records(early)[0]));
  }
  auto config = Fast({relay.url()}, second);
  config.max_search = 50ms;
  LeaderboardStore store(config);
  store.Write("me", kView, Adding(1));
  std::this_thread::sleep_for(300ms);
  relay.Answer();
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  CHECK(Records(relay)[0].content.find("\"43\"") != std::string::npos);
}

TEST_CASE("Leaderboards keep first standings without relays",
          "[leaderboard_store]") {
  const bool reading = GENERATE(false, true);
  Folder folder;
  {
    LeaderboardStore store(Fast({}, folder));
    store.Write("me", kView, Adding(5));
    store.Write("me", kView, Adding(2));
    const Result read = ReadView(store, {"me"});
    CHECK_FALSE(read.heard);
    REQUIRE(read.standings.size() == 1);
    CHECK(read.standings[0].rating == 7);
    CHECK(ReadView(store).standings.empty());
  }
  {
    // One that ends before its thread gets to the write.
    LeaderboardStore(Fast({}, folder)).Write("me", kView, Adding(3));
  }
  {
    LeaderboardStore store(Fast({}, folder));
    CHECK(ReadView(store, {"me"}).standings[0].rating == 10);
  }

  FakeRelay relay;
  relay.Store();
  const auto config = Fast({relay.url()}, folder);
  int64_t rating = 0;
  SECTION("and publish them") { rating = 10; }
  SECTION("and add them to the relays'") {
    relay.AddStored(RatedRecord(PlayerKeys("me"), Now() - 9, 9, 42));
    rating = 52;
  }
  SECTION("and add newer ones of the relays'") {
    relay.AddStored(RatedRecord(PlayerKeys("me"), Now() + 9, 9, 42));
    rating = 52;
  }
  SECTION("but not to one that was reset since") {
    relay.AddStored(Record(PlayerKeys("me"), Now() + 9, ""));
  }
  Connect(config);
  const auto rated = [](const Result& read) {
    return read.standings.empty() ? 0 : read.standings[0].rating.value_or(0);
  };
  {
    LeaderboardStore store(config);
    if (reading) {
      CHECK(rated(ReadView(store, {"me"})) == rating);
    } else {
      store.Restore("me");
    }
    if (rating) {
      REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
      CHECK(Records(relay)[0].kind == kStandingKind);
    }
    CHECK(rated(ReadView(store)) == rating);
  }
  // Only once.
  LeaderboardStore store(config);
  store.Restore("me");
  CHECK(rated(ReadView(store, {"me"})) == rating);
  CHECK(Records(relay).size() == (rating ? 1 : 0));
}

TEST_CASE("Leaderboards combine standings in the order they were made",
          "[leaderboard_store]") {
  Folder first, second;
  const auto write = [](const Folder& folder, int64_t rating) {
    LeaderboardStore(Fast({}, folder))
        .Write("me", kLastView,
               [&](const Standing*) { return Row(9, "Player", rating); });
  };
  write(first, 1);
  std::this_thread::sleep_for(1100ms);
  write(second, 2);

  FakeRelay relay;
  relay.Store();
  const bool newer_first = GENERATE(false, true);
  for (const Folder* folder :
       {newer_first ? &second : &first, newer_first ? &first : &second}) {
    const auto config = Fast({relay.url()}, *folder);
    Connect(config);
    LeaderboardStore store(config);
    store.Restore("me");
    std::this_thread::sleep_for(300ms);
  }
  // The older one changes nothing.
  CHECK(Records(relay).size() == (newer_first ? 1 : 2));
  const auto config = Fast({relay.url()}, first);
  Connect(config);
  LeaderboardStore store(config);
  CHECK(ReadView(store, {}, kLastView).standings[0].rating == 2);
}

TEST_CASE("Leaderboards add what was made without relays to another PC's",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  Folder first, second;
  const auto online = [&](const Folder& folder, auto use) {
    const auto config = Fast({relay.url()}, folder);
    Connect(config);
    LeaderboardStore store(config);
    use(store);
  };
  online(first, [&](LeaderboardStore& store) {
    store.Write("me", kView, Adding(10));
    REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  });
  {
    LeaderboardStore store(Fast({}, first));
    store.Write("me", kView, Adding(1));
    CHECK(ReadView(store, {"me"}).standings[0].rating == 11);
    store.Write("me", kView, Adding(1));
    CHECK(ReadView(store, {"me"}).standings[0].rating == 12);
  }
  online(second, [&](LeaderboardStore& store) {
    store.Write("me", kView, Adding(5));
    REQUIRE(WaitFor([&] { return Records(relay).size() == 2; }));
  });
  online(first, [&](LeaderboardStore& store) {
    store.Restore("me");
    REQUIRE(WaitFor([&] { return Records(relay).size() == 3; }));
    CHECK(ReadView(store).standings[0].rating == 17);
    CHECK(ReadView(store, {"me"}).standings[0].rating == 17);
    store.Write("me", kView, Adding(1));
    REQUIRE(WaitFor([&] { return Records(relay).size() == 4; }));
    CHECK(ReadView(store).standings[0].rating == 18);
  });
}

TEST_CASE("Leaderboards publish nothing for standings that change nothing",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  Folder folder;
  const auto rate = [](const Standing*) { return Row(9, "Player", 3); };
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  {
    LeaderboardStore store(config);
    store.Write("me", kLastView, rate);
    REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  }
  LeaderboardStore(Fast({}, folder)).Write("me", kLastView, rate);
  LeaderboardStore store(config);
  store.Restore("me");
  store.Write("me", kLastView + 1, rate);
  REQUIRE(WaitFor([&] { return Records(relay).size() == 2; }));
  std::this_thread::sleep_for(200ms);
  CHECK(Records(relay).size() == 2);
}

TEST_CASE("Leaderboards wait for relays that are still connecting",
          "[leaderboard_store]") {
  const bool kept = GENERATE(false, true);
  FakeRelay empty, full(false);
  empty.Store();
  full.Store();
  full.AddStored(RatedRecord(PlayerKeys("me"), Now() - 9, 9, 42));
  Folder folder;
  if (kept) {
    LeaderboardStore(Fast({}, folder)).Write("me", kView, Adding(1));
  }
  const auto config = Fast({empty.url(), full.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  if (kept) {
    store.Restore("me");
  } else {
    store.Write("me", kView, Adding(1));
  }
  // Longer than a search takes.
  std::this_thread::sleep_for(900ms);
  CHECK(Records(empty).empty());
  CHECK(ReadView(store, {"me"}).standings[0].rating == 1);
  full.Answer();
  REQUIRE(WaitFor([&] { return Records(full).size() == 1; }));
  CHECK(Records(full)[0].content.find("\"43\"") != std::string::npos);
}

TEST_CASE("Leaderboards don't wait forever for a relay that never answers",
          "[leaderboard_store]") {
  FakeRelay relay, silent(false);
  relay.Store();
  Folder folder;
  auto config = Fast({relay.url(), silent.url()}, folder);
  config.max_search = 100ms;
  config.max_restore = 400ms;
  Connect(config);
  LeaderboardStore store(config);
  store.Write("me", kView, Adding(1));
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  CHECK(ReadView(store).standings[0].rating == 1);
}

TEST_CASE("Leaderboards count what was kept once even if it can't be saved",
          "[leaderboard_store]") {
  Folder folder;
  LeaderboardStore(Fast({}, folder)).Write("me", kView, Adding(1));
  FakeRelay relay;
  relay.Store();
  relay.AddStored(RatedRecord(PlayerKeys("me"), Now() - 9, 9, 42));
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  // In the place of the file it writes first.
  auto blocking = config.player_file("me");
  blocking += ".partial";
  std::filesystem::create_directories(blocking);
  {
    LeaderboardStore store(config);
    store.Restore("me");
    std::this_thread::sleep_for(300ms);
    CHECK(Records(relay).empty());
    CHECK(ReadView(store, {"me"}).standings[0].rating == 43);
  }
  std::filesystem::remove(blocking);
  LeaderboardStore store(config);
  store.Restore("me");
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  CHECK(ReadView(store).standings[0].rating == 43);
}

TEST_CASE("Leaderboards keep standings on views the title doesn't have",
          "[leaderboard_store]") {
  Folder folder;
  LeaderboardStore(Fast({}, folder)).Write("me", kUnknownView, Adding(1));
  FakeRelay relay;
  relay.Store();
  {
    const auto config = Fast({relay.url()}, folder);
    Connect(config);
    LeaderboardStore store(config);
    Folder another;
    const auto another_config = Fast({relay.url()}, another);
    Connect(another_config);
    LeaderboardStore(another_config).Write("me", kUnknownView, Adding(42));
    REQUIRE(Records(relay).size() == 1);
    store.Restore("me");
    std::this_thread::sleep_for(300ms);
    CHECK(ReadView(store, {"me"}, kUnknownView).standings[0].rating == 42);
    CHECK(Records(relay).size() == 1);
  }
  auto config = Fast({relay.url()}, folder);
  config.combine = [combine = config.combine](uint32_t, const Standing& older,
                                              const Standing& newer) {
    return combine(kView, older, newer);
  };
  Connect(config);
  LeaderboardStore store(config);
  store.Restore("me");
  REQUIRE(WaitFor([&] { return Records(relay).size() == 2; }));
  CHECK(ReadView(store, {}, kUnknownView).standings[0].rating == 43);
}

TEST_CASE("Leaderboards add what was kept once a relay answers",
          "[leaderboard_store]") {
  FakeRelay empty(false), full(false);
  empty.Store();
  full.Store();
  full.AddStored(RatedRecord(PlayerKeys("me"), Now() - 9, 9, 42));
  full.Delay(200ms);
  Folder folder;
  auto config = Fast({empty.url(), full.url()}, folder);
  config.max_search = 400ms;
  config.max_restore = 400ms;
  LeaderboardStore store(config);
  store.Write("me", kView, Adding(1));
  CHECK(ReadView(store, {"me"}).standings[0].rating == 1);
  std::this_thread::sleep_for(600ms);
  // The one that has none answers first.
  full.Answer();
  Connect(config);
  empty.Answer();
  REQUIRE(WaitFor([&] { return Records(full).size() == 1; }));
  CHECK(Records(full)[0].content.find("\"43\"") != std::string::npos);
}

TEST_CASE("Leaderboards reset without relays for good", "[leaderboard_store]") {
  Folder folder;
  {
    LeaderboardStore store(Fast({}, folder));
    REQUIRE(store.Reset("me", kView));
    CHECK(ReadView(store, {"me"}).standings.empty());
    SECTION("before a first standing") {}
    SECTION("after one") {
      store.Write("me", kView, Adding(4));
      REQUIRE(store.Reset("me", kView));
    }
    store.Write("me", kView, Adding(3));
  }
  FakeRelay relay;
  relay.Store();
  relay.AddStored(RatedRecord(PlayerKeys("me"), Now() - 9, 9, 42));
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  store.Restore("me");
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  CHECK(ReadView(store).standings[0].rating == 3);
}

TEST_CASE("Leaderboards don't wait for relays out of reach",
          "[leaderboard_store]") {
  Folder folder;
  std::string closed;
  {
    closed = FakeRelay().url();
  }
  auto config = Fast({closed}, folder);
  config.max_search = 5s;
  LeaderboardStore store(config);
  const auto started = std::chrono::steady_clock::now();
  store.Write("me", kView, Adding(1));
  CHECK(ReadView(store, {"me"}).standings[0].rating == 1);
  CHECK(std::chrono::steady_clock::now() - started < 2s);
}

TEST_CASE("Leaderboards don't start over when a relay refuses to answer",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  relay.AddStored(RatedRecord(PlayerKeys("me"), Now() - 9, 9, 42));
  relay.Refuse("rate-limited: slow down");
  Folder folder;
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  store.Write("me", kView, Adding(1));
  std::this_thread::sleep_for(300ms);
  CHECK(Records(relay).empty());
  relay.Allow();
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  CHECK(Records(relay)[0].content.find("\"43\"") != std::string::npos);
}

TEST_CASE("Leaderboards that end finish writing what the relays answer",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  relay.AddStored(RatedRecord(PlayerKeys("me"), Now() - 9, 9, 42));
  Folder folder;
  auto config = Fast({relay.url()}, folder);
  Connect(config);
  SECTION("in time") {
    relay.Delay(200ms);
    config.max_search = 5s;
    {
      LeaderboardStore(config).Write("me", kView, Adding(1));
    }
    REQUIRE(Records(relay).size() == 1);
    CHECK(Records(relay)[0].content.find("\"43\"") != std::string::npos);
  }
  SECTION("and don't start over") {
    relay.Delay(1h);
    config.max_search = 100ms;
    {
      LeaderboardStore(config).Write("me", kView, Adding(1));
    }
    CHECK(Records(relay).empty());
    relay.Delay(0ms);
    LeaderboardStore store(config);
    store.Restore("me");
    REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
    CHECK(ReadView(store).standings[0].rating == 43);
  }
}

TEST_CASE("Leaderboards write in order however late the relays answer",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  relay.Refuse("rate-limited: slow down");
  Folder folder;
  auto config = Fast({relay.url()}, folder);
  config.max_search = 5s;
  Connect(config);
  LeaderboardStore store(config);
  const auto setting = [](int64_t rating) {
    return [rating](const Standing*) { return Row(9, "Player", rating); };
  };
  // The first has to ask again, so the second is answered before it.
  store.Write("me", kView, setting(1));
  std::this_thread::sleep_for(350ms);
  relay.Allow();
  store.Write("me", kView, setting(2));
  REQUIRE(WaitFor([&] { return Records(relay).size() == 2; }));
  CHECK(ReadView(store, {"me"}).standings[0].rating == 2);
}

TEST_CASE("Leaderboards survive records nested too deep",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.AddStored(
      Record(nostr::Keys::Generate(), Now(), std::string(500000, '[')));
  relay.AddStored(RatedRecord(nostr::Keys::Generate(), Now(), 9, 5));
  Folder folder;
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  CHECK(ReadView(store).standings.size() == 1);
}

TEST_CASE("Leaderboards leave out others' records dated ahead",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Store();
  relay.AddStored(RatedRecord(nostr::Keys::Generate(), Now() - 9, 9, 5));
  relay.AddStored(RatedRecord(nostr::Keys::Generate(), Now() + 3600, 9, 1));
  relay.AddStored(RatedRecord(PlayerKeys("me"), Now() + 3600, 8, 40));
  Folder folder;
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  Result read = ReadView(store);
  REQUIRE(read.standings.size() == 1);
  CHECK(read.standings[0].rating == 5);
  // A clock that was ahead once doesn't keep a player from adding to theirs.
  store.Write("me", kView, [](const Standing* current) {
    return Row(8, "Player", (current ? *current->rating : 0) + 2);
  });
  REQUIRE(WaitFor([&] { return Records(relay).size() == 1; }));
  read = ReadView(store, {"me"});
  REQUIRE(read.standings.size() == 2);
  CHECK(read.standings[0].rating == 42);
}

std::set<int64_t> Ratings(const std::vector<Standing>& standings) {
  std::set<int64_t> ratings;
  for (const Standing& standing : standings) {
    ratings.insert(standing.rating.value_or(-1));
  }
  return ratings;
}

TEST_CASE("Leaderboards read every page", "[leaderboard_store]") {
  FakeRelay relay;
  relay.Page(100);
  // A few in each second.
  AddPlayers(relay, 250, [](int player) { return 1700000000 + player / 3; });
  Folder folder;
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  const auto ratings = Ratings(ReadView(store).standings);
  CHECK(ratings.size() == 250);
  CHECK(*ratings.begin() == 0);
  CHECK(relay.requests().size() == 3);
}

TEST_CASE("Leaderboards read on past a second too full for a page",
          "[leaderboard_store]") {
  FakeRelay relay;
  relay.Page(100);
  // The first 50 are older than the rest, all of one second.
  AddPlayers(relay, 170,
             [](int player) { return 1700000000 + (player < 50 ? 0 : 9); });
  Folder folder;
  const auto config = Fast({relay.url()}, folder);
  Connect(config);
  LeaderboardStore store(config);
  const auto ratings = Ratings(ReadView(store).standings);
  CHECK(ratings.size() == 150);
  CHECK(*ratings.begin() == 0);
}

TEST_CASE("Leaderboards read every page of each relay", "[leaderboard_store]") {
  FakeRelay full, sparse;
  full.Page(100);
  AddPlayers(full, 250, [](int player) { return 1700000000 + player; });
  sparse.AddStored(RatedRecord(nostr::Keys::Generate(), 1000, 999, 999));
  Folder folder;
  const auto config = Fast({full.url(), sparse.url()}, folder);
  Connect(config, 2);
  LeaderboardStore store(config);
  CHECK(ReadView(store).standings.size() == 251);
}

TEST_CASE("Leaderboards wait for a stalled relay only once",
          "[leaderboard_store]") {
  FakeRelay relay, stalled;
  relay.Page(100);
  AddPlayers(relay, 450, [](int player) { return 1700000000 + player; });
  Folder folder;
  auto config = Fast({relay.url(), stalled.url()}, folder);
  config.max_search = 1s;
  Connect(config, 2);
  stalled.Mute();
  LeaderboardStore store(config);
  const auto started = std::chrono::steady_clock::now();
  CHECK(ReadView(store).standings.size() == 450);
  CHECK(std::chrono::steady_clock::now() - started < 2500ms);
}

}  // namespace xe::net::test
