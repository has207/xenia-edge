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
#include <thread>
#include <vector>

#include "xenia/net/live_directory.h"
#include "xenia/net/testing/test_lan.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::secure::test {
namespace {

using Descriptions = LiveDirectory::Descriptions;

std::shared_ptr<LiveDirectory> Serve(XNet& xnet, uint32_t title = 0x584109DD) {
  auto directory = std::make_shared<LiveDirectory>(xnet, title);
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

KeyId RegisteredKey(XNet& xnet) {
  KeyId id;
  Key key;
  XNet::CreateOnlineKey(id, key);
  REQUIRE(xnet.RegisterKey(id, key) == 0);
  return id;
}

// A host that isn't on the LAN.
Address Elsewhere() {
  Address address{};
  for (size_t i = 0; i < address.size(); ++i) {
    address[i] = uint8_t(0x40 + i);
  }
  return address;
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
  auto b = Serve(*pair.b, 0x584109DE);
  pair.a->SetOnline(true);
  pair.b->SetOnline(true);
  REQUIRE(b->Advertise(OnlineKey(), std::vector<uint8_t>{1}) == 0);
  CHECK(Search(*a).empty());
}

TEST_CASE("Editions of a title with other LAN keys share Live sessions",
          "[net][live][directory]") {
  Pair pair;
  auto other = pair.broadcast;
  other.authentication[0] ^= 1;
  other.cipher[0] ^= 2;
  pair.b = pair.Make(1, other);
  auto a = Serve(*pair.a);
  auto b = Serve(*pair.b);
  pair.a->SetOnline(true);
  pair.b->SetOnline(true);
  KeyId id;
  Key key;
  XNet::CreateOnlineKey(id, key);
  REQUIRE(pair.b->RegisterKey(id, key) == 0);
  REQUIRE(b->Advertise(id, std::vector<uint8_t>{1}) == 0);
  CHECK(Search(*a) == Descriptions{{1}});

  REQUIRE(pair.a->RegisterKey(id, key) == 0);
  uint32_t address;
  REQUIRE(pair.a->Map(pair.b->online_identity(), id, address) == 0);
  REQUIRE(pair.a->Connect(address) == 0);
  CHECK(WaitFor([&] { return pair.a->ConnectStatus(address) == 2; }));
}

TEST_CASE("Live directory searches need only the LAN key in common",
          "[net][live][directory]") {
  Pair pair;
  auto a = Serve(*pair.a);
  auto b = Serve(*pair.b, 0);
  pair.a->SetOnline(true);
  pair.b->SetOnline(true);
  REQUIRE(a->Advertise(OnlineKey(), std::vector<uint8_t>{1}) == 0);
  CHECK(Search(*b) == Descriptions{{1}});
  REQUIRE(b->Advertise(OnlineKey(), std::vector<uint8_t>{2}) == 0);
  CHECK(Search(*a) == Descriptions{{1}, {2}});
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

TEST_CASE("Live directory lists sessions beyond the LAN while online",
          "[net][live][directory]") {
  Lan lan;
  auto& transport = *lan.pair.transports[0];
  const KeyId id = RegisteredKey(*lan.pair.a);
  const std::vector<uint8_t> description{1, 2, 3}, qos_data{7, 8};
  REQUIRE(lan.pair.a->QosListen(id, kQosListenEnable | kQosListenSetData,
                                qos_data) == 0);
  const ListingAttributes attributes{{"Map", "Gridlock"}};
  REQUIRE(lan.a->Advertise(id, description, SessionSlots{3, 1, 1, 0},
                           attributes) == 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(transport.Listed().empty());

  lan.pair.a->SetOnline(true);
  REQUIRE(WaitFor([&] { return transport.Listed().contains(id); }));
  const auto listing = transport.Listed().at(id);
  CHECK(listing.slots == SessionSlots{3, 1, 1, 0});
  CHECK(listing.attributes == attributes);
  const auto details = directory::DecodeDetails(listing.details);
  REQUIRE(details);
  CHECK(details->id == id);
  REQUIRE(details->qos);
  CHECK(details->qos->enabled);
  CHECK(details->qos->data == qos_data);
  CHECK(details->description == description);

  // What QoS probes get is kept current.
  REQUIRE(lan.pair.a->QosListen(id, kQosListenDisable, {}) == 0);
  REQUIRE(WaitFor([&] {
    const auto listed = transport.Listed();
    const auto changed = directory::DecodeDetails(listed.at(id).details);
    return changed && changed->qos && !changed->qos->enabled;
  }));

  lan.a->Withdraw(id);
  REQUIRE(WaitFor([&] { return transport.Listed().empty(); }));
  REQUIRE(lan.a->Advertise(id, description, SessionSlots{}) == 0);
  REQUIRE(WaitFor([&] { return !transport.Listed().empty(); }));
  lan.pair.a->SetOnline(false);
  REQUIRE(WaitFor([&] { return transport.Listed().empty(); }));

  // Without slots a session stays on the LAN.
  lan.pair.a->SetOnline(true);
  REQUIRE(lan.a->Advertise(id, description) == 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(transport.Listed().empty());
  REQUIRE(lan.a->Advertise(id, description, SessionSlots{}) == 0);
  REQUIRE(WaitFor([&] { return !transport.Listed().empty(); }));
  REQUIRE(lan.a->Advertise(id, description) == 0);
  CHECK(WaitFor([&] { return transport.Listed().empty(); }));
}

TEST_CASE("Live directory details carry what QoS probes get",
          "[net][live][directory]") {
  const KeyId id{0x80, 1, 2, 3, 4, 5, 6, 7};
  const QosListening qos{false, {4, 5, 6}};
  const std::vector<uint8_t> description{9, 8};
  const auto listening =
      directory::DecodeDetails(directory::EncodeDetails(id, &qos, description));
  REQUIRE(listening);
  CHECK(listening->id == id);
  CHECK(listening->qos == qos);
  CHECK(listening->description == description);
  const auto silent = directory::DecodeDetails(
      directory::EncodeDetails(id, nullptr, description));
  REQUIRE(silent);
  CHECK_FALSE(silent->qos);
  CHECK(silent->description == description);

  auto truncated = directory::EncodeDetails(id, &qos, {});
  truncated.pop_back();
  CHECK_FALSE(directory::DecodeDetails(truncated));
  CHECK_FALSE(directory::DecodeDetails(std::vector<uint8_t>(10)));
}

TEST_CASE("Live directory searches find sessions listed beyond the LAN",
          "[net][live][directory]") {
  Lan lan;
  lan.GoOnline();
  const KeyId elsewhere = OnlineKey(), both = OnlineKey();
  const QosListening qos{true, {5, 6}};
  REQUIRE(lan.b->Advertise(both, std::vector<uint8_t>{1}) == 0);
  lan.pair.transports[0]->ListElsewhere(
      {directory::EncodeDetails(elsewhere, &qos, std::vector<uint8_t>{9}),
       // Its LAN copy is the one found.
       directory::EncodeDetails(both, nullptr, std::vector<uint8_t>{2}),
       // Not a Live session's.
       directory::EncodeDetails(lan.pair.id, nullptr, std::vector<uint8_t>{3}),
       {1, 2, 3}});
  CHECK(Search(*lan.a) == Descriptions{{1}, {9}});

  // The listing answers for the host found only beyond the LAN.
  std::optional<QosResult> answer;
  lan.pair.a->QosLookup(
      1, {{Elsewhere(), elsewhere, {}}},
      [&](size_t, const QosResult& result) { answer = result; });
  REQUIRE(answer);
  CHECK(answer->contacted);
  CHECK_FALSE(answer->disabled);
  CHECK(answer->data == qos.data);

  // Hosts found on the LAN are probed.
  std::atomic<bool> answered{false};
  lan.pair.a->QosLookup(2, {{Elsewhere(), both, {}}},
                        [&](size_t, const QosResult&) { answered = true; });
  CHECK_FALSE(answered);
  lan.pair.a->CancelQos(2);

  // Until XNet drops everything.
  lan.pair.a->Reset();
  std::atomic<bool> after_reset{false};
  lan.pair.a->QosLookup(3, {{Elsewhere(), elsewhere, {}}},
                        [&](size_t, const QosResult&) { after_reset = true; });
  CHECK_FALSE(after_reset);
  lan.pair.a->CancelQos(3);
}

TEST_CASE("Live directory searches wait for what's listed beyond the LAN",
          "[net][live][directory]") {
  Lan lan;
  lan.GoOnline();
  auto& transport = *lan.pair.transports[0];
  transport.ListElsewhere({directory::EncodeDetails(OnlineKey(), nullptr,
                                                    std::vector<uint8_t>{9})});
  transport.HoldSearches();
  SessionSearch search;
  lan.a->Search(search.Done());
  // Longer than the LAN takes.
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  CHECK_FALSE(search.Get());
  transport.AnswerSearches();
  REQUIRE(WaitFor([&] { return search.Get().has_value(); }));
  CHECK(*search.Get() == Descriptions{{9}});
}

}  // namespace xe::net::secure::test
