/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "xenia/net/live_directory.h"
#include "xenia/net/testing/test_lan.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::secure::test {
namespace {

using Descriptions = LiveDirectory::Descriptions;

std::shared_ptr<LiveDirectory> Serve(XNet& xnet) {
  auto directory = std::make_shared<LiveDirectory>(xnet);
  xnet.AddService(directory);
  return directory;
}

// Both consoles of a pair with a Live directory each.
struct Lan {
  Pair pair;
  std::shared_ptr<LiveDirectory> a = Serve(*pair.a);
  std::shared_ptr<LiveDirectory> b = Serve(*pair.b);

  void GoOnline() {
    pair.a->SetOnline(true);
    pair.b->SetOnline(true);
  }
};

struct SessionSearch {
  std::mutex mutex;
  std::optional<Descriptions> found;
  // Assertions only run on the test thread.
  size_t repeats = 0;

  ~SessionSearch() { CHECK(repeats == 0); }

  std::function<void(Descriptions)> Done() {
    return [this](Descriptions descriptions) {
      std::sort(descriptions.begin(), descriptions.end());
      std::lock_guard lock(mutex);
      if (found) {
        ++repeats;
      } else {
        found = std::move(descriptions);
      }
    };
  }
  std::optional<Descriptions> Get() {
    std::lock_guard lock(mutex);
    return found;
  }
};

// What a search of |directory| found, sorted.
Descriptions Search(LiveDirectory& directory) {
  SessionSearch search;
  directory.Search(search.Done());
  REQUIRE(WaitFor([&] { return search.Get().has_value(); }));
  return *search.Get();
}

KeyId OnlineKey() {
  KeyId id;
  Key key;
  XNet::CreateOnlineKey(id, key);
  return id;
}

}  // namespace

TEST_CASE("Live directory records open only with their title's keys",
          "[net][live][directory]") {
  const RegistrationKeys keys{{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14},
                              {21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
                               33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43}};
  auto other = keys;
  other.authentication[0] ^= 1;
  const Block nonce{8, 7, 6, 5, 4, 3, 2, 1};

  const auto query = directory::EncodeQuery(keys, nonce, 0);
  const auto query_header = directory::Peek(query);
  REQUIRE(query_header);
  CHECK_FALSE(query_header->answer);
  CHECK(query_header->nonce == nonce);
  CHECK(directory::DecodeQuery(keys, query));
  CHECK_FALSE(directory::DecodeQuery(other, query));
  CHECK_FALSE(directory::DecodeAnswer(keys, query));
  CHECK_FALSE(PeekQos(query));
  CHECK(directory::EncodeQuery(keys, nonce, 1) != query);

  directory::Answer answer;
  answer.nonce = nonce;
  answer.id = {0x80, 1, 2, 3, 4, 5, 6, 7};
  answer.description = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
  const auto wire = directory::EncodeAnswer(keys, answer);
  REQUIRE(wire);
  const auto answer_header = directory::Peek(*wire);
  REQUIRE(answer_header);
  CHECK(answer_header->answer);
  CHECK(answer_header->nonce == nonce);
  const auto decoded = directory::DecodeAnswer(keys, *wire);
  REQUIRE(decoded);
  CHECK(decoded->nonce == nonce);
  CHECK(decoded->id == answer.id);
  CHECK(decoded->description == answer.description);
  CHECK_FALSE(directory::DecodeAnswer(other, *wire));
  CHECK_FALSE(directory::DecodeQuery(keys, *wire));
  auto tampered = *wire;
  tampered.back() ^= 1;
  CHECK_FALSE(directory::DecodeAnswer(keys, tampered));
}

TEST_CASE("Live directory searches find the sessions consoles list",
          "[net][live][directory]") {
  Lan lan;
  lan.GoOnline();
  const std::vector<uint8_t> hosted{1, 2, 3}, own{4, 5};
  REQUIRE(lan.b->Advertise(OnlineKey(), hosted) == 0);
  REQUIRE(lan.a->Advertise(OnlineKey(), own) == 0);
  CHECK(Search(*lan.a) == Descriptions{hosted, own});
  CHECK(Search(*lan.b) == Descriptions{hosted, own});
}

TEST_CASE("Live directory searches find what hosts list now",
          "[net][live][directory]") {
  Lan lan;
  lan.GoOnline();
  const KeyId id = OnlineKey();
  REQUIRE(lan.b->Advertise(id, std::vector<uint8_t>{1}) == 0);
  REQUIRE(lan.b->Advertise(id, std::vector<uint8_t>{2}) == 0);
  CHECK(Search(*lan.a) == Descriptions{{2}});
  lan.b->Withdraw(id);
  CHECK(Search(*lan.a).empty());
}

TEST_CASE("Live directory searches outlast lost answers",
          "[net][live][directory]") {
  Lan lan;
  lan.GoOnline();
  REQUIRE(lan.b->Advertise(OnlineKey(), std::vector<uint8_t>{1}) == 0);
  // Each query gets its own answer.
  lan.pair.transports[1]->Drop(2);
  CHECK(Search(*lan.a) == Descriptions{{1}});
}

TEST_CASE("Live directory lists sessions only between online consoles",
          "[net][live][directory]") {
  Lan lan;
  REQUIRE(lan.b->Advertise(OnlineKey(), std::vector<uint8_t>{1}) == 0);
  CHECK(Search(*lan.a).empty());
  lan.pair.a->SetOnline(true);
  CHECK(Search(*lan.a).empty());
  lan.pair.b->SetOnline(true);
  CHECK(Search(*lan.a) == Descriptions{{1}});
}

TEST_CASE("Live directory lists sessions only to consoles of their title",
          "[net][live][directory]") {
  Pair pair;
  auto other = pair.broadcast;
  other.authentication[0] ^= 1;
  pair.b = pair.Make(1, other);
  auto a = Serve(*pair.a);
  auto b = Serve(*pair.b);
  pair.a->SetOnline(true);
  pair.b->SetOnline(true);
  REQUIRE(b->Advertise(OnlineKey(), std::vector<uint8_t>{1}) == 0);
  CHECK(Search(*a).empty());
}

TEST_CASE("Live directory refuses sessions it cannot list",
          "[net][live][directory]") {
  Lan lan;
  const std::vector<uint8_t> description{1};
  // Only Live sessions are listed.
  CHECK(lan.a->Advertise(lan.pair.id, description) == kWsaInvalid);
  // A description goes out whole in one frame.
  CHECK(lan.a->Advertise(OnlineKey(), std::vector<uint8_t>(1500)) ==
        kWsaMessageSize);
  CHECK(lan.a->Advertise(OnlineKey(), std::vector<uint8_t>(1000)) == 0);
  for (int i = 1; i < 8; ++i) {
    REQUIRE(lan.a->Advertise(OnlineKey(), description) == 0);
  }
  CHECK(lan.a->Advertise(OnlineKey(), description) == kWsaNoBuffers);
}

TEST_CASE("Live directory withdraws sessions while searches report",
          "[net][live][directory]") {
  Lan lan;
  lan.pair.a->SetOnline(true);
  const KeyId id = OnlineKey();
  REQUIRE(lan.a->Advertise(id, std::vector<uint8_t>{1}) == 0);
  // A lock the search's callback takes, as the guest's are.
  std::mutex guest;
  std::atomic<bool> waiting{false};
  lan.a->Search([&](Descriptions) {
    waiting = true;
    std::lock_guard lock(guest);
  });
  // Taken long before the search ends, and never while calling XNet or the
  // directory, which the guest's code must not do either.
  std::unique_lock held(guest);
  REQUIRE(WaitFor([&] { return waiting.load(); }));
  auto withdrawn = std::async(std::launch::async, [&] { lan.a->Withdraw(id); });
  CHECK(withdrawn.wait_for(std::chrono::seconds(2)) ==
        std::future_status::ready);
  held.unlock();
  withdrawn.wait();
  CHECK(Search(*lan.a).empty());
}

TEST_CASE("Live directory ends searches when XNet resets or the LAN goes",
          "[net][live][directory]") {
  for (bool reset : {true, false}) {
    Lan lan;
    lan.pair.a->SetOnline(true);
    REQUIRE(lan.a->Advertise(OnlineKey(), std::vector<uint8_t>{1}) == 0);
    SessionSearch search;
    lan.a->Search(search.Done());
    CHECK_FALSE(search.Get());
    if (reset) {
      lan.pair.a->Reset();
    } else {
      lan.pair.transports[0]->Disconnect();
    }
    REQUIRE(WaitFor([&] { return search.Get().has_value(); }));
    CHECK(search.Get()->empty());
    if (reset) {
      // Sessions stay listed until their hosts withdraw them.
      CHECK(Search(*lan.a) == Descriptions{{1}});
      continue;
    }
    // Once the LAN is down a search ends right away, as does one of a
    // directory added after.
    SessionSearch after;
    lan.a->Search(after.Done());
    CHECK(after.Get() == Descriptions{});
    auto late = Serve(*lan.pair.a);
    SessionSearch late_search;
    late->Search(late_search.Done());
    CHECK(late_search.Get() == Descriptions{});
  }
}

}  // namespace xe::net::secure::test
