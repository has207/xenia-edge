/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <array>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <asio.hpp>

#include "xenia/net/nostr/event.h"
#include "xenia/net/nostr/relay_pool.h"
#include "xenia/net/nostr/websocket.h"

#include "third_party/catch/include/catch.hpp"
#include "third_party/rapidjson/include/rapidjson/document.h"
#include "third_party/rapidjson/include/rapidjson/stringbuffer.h"
#include "third_party/rapidjson/include/rapidjson/writer.h"

namespace xe::net::nostr::test {
namespace {

using namespace std::chrono_literals;
using asio::ip::tcp;

template <typename Condition>
bool WaitFor(Condition condition, std::chrono::milliseconds timeout = 5s) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(5ms);
  }
  return true;
}

std::string ServerFrame(uint8_t opcode, std::string_view payload) {
  std::string frame(1, char(0x80 | opcode));
  if (payload.size() < 126) {
    frame.push_back(char(payload.size()));
  } else if (payload.size() <= 0xFFFF) {
    frame.push_back(char(126));
    frame.push_back(char(payload.size() >> 8));
    frame.push_back(char(payload.size()));
  } else {
    frame.push_back(char(127));
    for (int shift = 56; shift >= 0; shift -= 8) {
      frame.push_back(char(uint64_t(payload.size()) >> shift));
    }
  }
  frame += payload;
  return frame;
}

// A relay on the loopback that forwards every event it takes to every
// subscription, matching or not, so the pool's own filtering is what's tested.
class FakeRelay {
 public:
  explicit FakeRelay(bool answering = true)
      : acceptor_(io_, {asio::ip::address_v4::loopback(), 0}),
        answering_(answering) {
    AcceptNext();
    thread_ = std::thread([this] { io_.run(); });
  }

  ~FakeRelay() {
    asio::post(io_, [this] {
      asio::error_code ignored;
      acceptor_.close(ignored);
      for (auto& connection : connections_) {
        connection->socket.close(ignored);
      }
    });
    io_.stop();
    thread_.join();
  }

  std::string url() const {
    return "ws://127.0.0.1:" +
           std::to_string(acceptor_.local_endpoint().port());
  }

  // Answers the upgrades that have been waiting.
  void Answer() {
    asio::post(io_, [this] {
      answering_ = true;
      for (auto& connection : connections_) {
        Process(connection);
      }
    });
  }

  void Reject(uint32_t kind, std::string reason) {
    std::lock_guard lock(mutex_);
    rejected_[kind] = std::move(reason);
  }

  void DropConnections() {
    asio::post(io_, [this] {
      for (auto& connection : connections_) {
        asio::error_code ignored;
        connection->socket.close(ignored);
      }
      connections_.clear();
    });
  }

  // Stops answering anything, pings included.
  void Mute() {
    asio::post(io_, [this] { muted_ = true; });
  }

  // Sends |event_json| to every subscription as is.
  void SendToSubscriptions(const std::string& event_json) {
    asio::post(io_, [this, event_json] {
      for (auto& connection : connections_) {
        for (const auto& subscription : connection->subscriptions) {
          Send(connection,
               "[\"EVENT\",\"" + subscription + "\"," + event_json + "]");
        }
      }
    });
  }

  std::vector<std::string> requests() {
    std::lock_guard lock(mutex_);
    return requests_;
  }
  std::vector<std::string> closes() {
    std::lock_guard lock(mutex_);
    return closes_;
  }
  std::vector<Event> events() {
    std::lock_guard lock(mutex_);
    return events_;
  }
  size_t accepted() {
    std::lock_guard lock(mutex_);
    return accepted_;
  }
  bool masked() {
    std::lock_guard lock(mutex_);
    return masked_;
  }

 private:
  struct Connection {
    explicit Connection(asio::io_context& io) : socket(io) {}
    tcp::socket socket;
    std::string in;
    bool upgraded = false;
    std::vector<std::string> subscriptions;
    std::array<char, 4096> buffer;
  };
  using ConnectionPtr = std::shared_ptr<Connection>;

  void AcceptNext() {
    auto connection = std::make_shared<Connection>(io_);
    acceptor_.async_accept(connection->socket,
                           [this, connection](const asio::error_code& error) {
                             if (error) {
                               return;
                             }
                             {
                               std::lock_guard lock(mutex_);
                               ++accepted_;
                             }
                             connections_.push_back(connection);
                             Read(connection);
                             AcceptNext();
                           });
  }

  void Read(const ConnectionPtr& connection) {
    connection->socket.async_read_some(
        asio::buffer(connection->buffer),
        [this, connection](const asio::error_code& error, size_t size) {
          if (error || muted_) {
            return;
          }
          connection->in.append(connection->buffer.data(), size);
          Process(connection);
          Read(connection);
        });
  }

  void Process(const ConnectionPtr& connection) {
    if (!connection->upgraded) {
      const size_t end = connection->in.find("\r\n\r\n");
      if (!answering_ || end == std::string::npos) {
        return;
      }
      const std::string head = connection->in.substr(0, end);
      const size_t key_at = head.find("Sec-WebSocket-Key: ") + 19;
      const std::string key =
          head.substr(key_at, head.find("\r\n", key_at) - key_at);
      connection->in.erase(0, end + 4);
      connection->upgraded = true;
      Write(connection,
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\nSec-WebSocket-Accept: " +
                websocket::AcceptFor(key) + "\r\n\r\n");
    }
    std::string& in = connection->in;
    while (in.size() >= 2) {
      const uint8_t first = in[0], second = in[1];
      uint64_t length = second & 0x7F;
      size_t at = 2;
      if (length == 126) {
        if (in.size() < 4) {
          return;
        }
        length = uint64_t(uint8_t(in[2])) << 8 | uint8_t(in[3]);
        at = 4;
      } else if (length == 127) {
        if (in.size() < 10) {
          return;
        }
        length = 0;
        for (size_t i = 2; i < 10; ++i) {
          length = length << 8 | uint8_t(in[i]);
        }
        at = 10;
      }
      const bool is_masked = second & 0x80;
      if (in.size() < at + (is_masked ? 4 : 0) + length) {
        return;
      }
      std::string payload;
      if (is_masked) {
        const std::string mask = in.substr(at, 4);
        payload = in.substr(at + 4, size_t(length));
        for (size_t i = 0; i < payload.size(); ++i) {
          payload[i] ^= mask[i % 4];
        }
        in.erase(0, at + 4 + size_t(length));
      } else {
        payload = in.substr(at, size_t(length));
        in.erase(0, at + size_t(length));
      }
      {
        std::lock_guard lock(mutex_);
        masked_ = masked_ || is_masked;
      }
      switch (first & 0x0F) {
        case 0x1:
          HandleText(connection, payload);
          break;
        case 0x9:
          Write(connection, ServerFrame(0xA, payload));
          break;
        default:
          break;
      }
    }
  }

  void HandleText(const ConnectionPtr& connection, const std::string& text) {
    rapidjson::Document message;
    message.Parse(text.c_str());
    if (message.HasParseError() || !message.IsArray() || message.Empty()) {
      return;
    }
    const std::string type = message[0].GetString();
    if (type == "REQ") {
      const std::string subscription = message[1].GetString();
      connection->subscriptions.push_back(subscription);
      {
        std::lock_guard lock(mutex_);
        requests_.push_back(subscription);
      }
      Send(connection, "[\"EOSE\",\"" + subscription + "\"]");
    } else if (type == "CLOSE") {
      const std::string subscription = message[1].GetString();
      std::erase(connection->subscriptions, subscription);
      std::lock_guard lock(mutex_);
      closes_.push_back(subscription);
    } else if (type == "EVENT") {
      rapidjson::StringBuffer buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      message[1].Accept(writer);
      const std::string json = buffer.GetString();
      const auto parsed = ParseRelayMessage("[\"EVENT\",\"x\"," + json + "]");
      if (!parsed) {
        return;
      }
      const Event& event = parsed->event;
      std::string rejection;
      {
        std::lock_guard lock(mutex_);
        events_.push_back(event);
        if (const auto found = rejected_.find(event.kind);
            found != rejected_.end()) {
          rejection = found->second;
        }
      }
      if (!rejection.empty()) {
        Send(connection, "[\"OK\",\"" + ToHex(event.id) + "\",false,\"" +
                             rejection + "\"]");
        return;
      }
      Send(connection, "[\"OK\",\"" + ToHex(event.id) + "\",true,\"\"]");
      for (auto& other : connections_) {
        for (const auto& subscription : other->subscriptions) {
          Send(other, "[\"EVENT\",\"" + subscription + "\"," + json + "]");
        }
      }
    }
  }

  void Send(const ConnectionPtr& connection, const std::string& text) {
    Write(connection, ServerFrame(0x1, text));
  }

  void Write(const ConnectionPtr& connection, std::string bytes) {
    if (muted_) {
      return;
    }
    auto buffer = std::make_shared<std::string>(std::move(bytes));
    asio::async_write(connection->socket, asio::buffer(*buffer),
                      [buffer](const asio::error_code&, size_t) {});
  }

  asio::io_context io_;
  tcp::acceptor acceptor_;
  std::thread thread_;
  // Used on the relay's thread only.
  bool answering_;
  bool muted_ = false;
  std::vector<ConnectionPtr> connections_;

  std::mutex mutex_;
  std::map<uint32_t, std::string> rejected_;
  std::vector<std::string> requests_;
  std::vector<std::string> closes_;
  std::vector<Event> events_;
  size_t accepted_ = 0;
  bool masked_ = false;
};

// What a subscription's handlers were called with.
struct Heard {
  std::mutex mutex;
  std::vector<Event> events;
  std::vector<std::string> ends;

  RelayPool::Handlers Handlers() {
    return {[this](const Event& event) {
              std::lock_guard lock(mutex);
              events.push_back(event);
            },
            [this](std::string_view relay) {
              std::lock_guard lock(mutex);
              ends.emplace_back(relay);
            }};
  }
  size_t event_count() {
    std::lock_guard lock(mutex);
    return events.size();
  }
  size_t end_count() {
    std::lock_guard lock(mutex);
    return ends.size();
  }
};

constexpr uint32_t kKind = 20001;

RelayPool::Timing Fast() {
  RelayPool::Timing timing;
  timing.connect_timeout = 2s;
  timing.first_retry = 20ms;
  timing.max_retry = 100ms;
  return timing;
}

Filter RoomFilter(std::string room) {
  Filter filter;
  filter.kinds = {kKind};
  filter.tags = {{'x', {std::move(room)}}};
  return filter;
}

Event Signed(const Keys& keys, uint32_t kind, std::string room,
             std::string content) {
  Event event;
  event.created_at = 1764600000;
  event.kind = kind;
  event.tags = {{"x", std::move(room)}};
  event.content = std::move(content);
  Sign(event, keys);
  return event;
}

TEST_CASE("Events reach subscribers once through every relay", "[nostr]") {
  FakeRelay first, second;
  RelayPool host({first.url(), second.url()}, Fast());
  RelayPool joiner({first.url(), second.url()}, Fast());
  Heard heard;
  joiner.Subscribe({RoomFilter("room")}, heard.Handlers());
  REQUIRE(WaitFor([&] {
    return first.requests().size() == 1 && second.requests().size() == 1;
  }));
  REQUIRE(WaitFor([&] { return heard.end_count() == 2; }));
  CHECK(first.masked());

  const auto keys = Keys::Generate();
  const Event offer = Signed(keys, kKind, "room", "offer");
  host.Publish(offer);
  REQUIRE(WaitFor([&] {
    return first.events().size() == 1 && second.events().size() == 1;
  }));
  REQUIRE(WaitFor([&] { return heard.event_count() == 1; }));
  std::this_thread::sleep_for(100ms);
  CHECK(heard.event_count() == 1);
  std::lock_guard lock(heard.mutex);
  CHECK(heard.events[0] == offer);
}

TEST_CASE("Events that don't match or verify are dropped", "[nostr]") {
  FakeRelay relay;
  RelayPool pool({relay.url()}, Fast());
  Heard heard;
  pool.Subscribe({RoomFilter("room")}, heard.Handlers());
  REQUIRE(WaitFor([&] { return heard.end_count() == 1; }));

  const auto keys = Keys::Generate();
  const auto json = [](const Event& event) {
    const std::string message = EventMessage(event);
    return message.substr(9, message.size() - 10);
  };
  Event forged = Signed(keys, kKind, "room", "forged");
  forged.content = "changed";
  Event other_room = Signed(keys, kKind, "elsewhere", "other");
  Event other_kind = Signed(keys, kKind + 1, "room", "other");
  Event good = Signed(keys, kKind, "room", "good");
  for (const auto& event : {forged, other_room, other_kind, good}) {
    relay.SendToSubscriptions(json(event));
  }
  // The same event again.
  relay.SendToSubscriptions(json(good));
  REQUIRE(WaitFor([&] { return heard.event_count() == 1; }));
  std::this_thread::sleep_for(100ms);
  CHECK(heard.event_count() == 1);
  std::lock_guard lock(heard.mutex);
  CHECK(heard.events[0] == good);
}

TEST_CASE("Publishing waits for the connection", "[nostr]") {
  FakeRelay relay(false);
  RelayPool pool({relay.url()}, Fast());
  REQUIRE(WaitFor([&] { return relay.accepted() == 1; }));
  const auto keys = Keys::Generate();
  const Event event = Signed(keys, kKind, "room", "early");
  pool.Publish(event);
  std::this_thread::sleep_for(50ms);
  CHECK(relay.events().empty());
  CHECK(pool.connected() == 0);
  relay.Answer();
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  CHECK(relay.events()[0] == event);
  CHECK(pool.connected() == 1);
}

TEST_CASE("Subscriptions come back after a reconnect", "[nostr]") {
  FakeRelay relay;
  RelayPool host({relay.url()}, Fast());
  RelayPool joiner({relay.url()}, Fast());
  Heard heard;
  joiner.Subscribe({RoomFilter("room")}, heard.Handlers());
  REQUIRE(WaitFor([&] { return relay.requests().size() == 1; }));
  REQUIRE(WaitFor([&] { return host.connected() == 1; }));

  relay.DropConnections();
  REQUIRE(WaitFor([&] { return relay.requests().size() == 2; }));
  CHECK(relay.requests()[1] == relay.requests()[0]);
  REQUIRE(WaitFor([&] { return relay.accepted() == 4; }));
  REQUIRE(WaitFor([&] { return host.connected() == 1; }));

  host.Publish(Signed(Keys::Generate(), kKind, "room", "after"));
  REQUIRE(WaitFor([&] { return heard.event_count() == 1; }));
}

TEST_CASE("A kind a relay blocks isn't sent to it again", "[nostr]") {
  FakeRelay relay;
  relay.Reject(kKind, "blocked: kind not allowed");
  RelayPool pool({relay.url()}, Fast());
  REQUIRE(WaitFor([&] { return pool.connected() == 1; }));
  const auto keys = Keys::Generate();
  pool.Publish(Signed(keys, kKind, "room", "first"));
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  // Lets the rejection arrive.
  std::this_thread::sleep_for(100ms);
  pool.Publish(Signed(keys, kKind, "room", "second"));
  const Event other = Signed(keys, kKind + 1, "room", "other");
  pool.Publish(other);
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  std::this_thread::sleep_for(50ms);
  REQUIRE(relay.events().size() == 2);
  CHECK(relay.events()[1] == other);
}

TEST_CASE("Unsubscribing stops delivery", "[nostr]") {
  FakeRelay relay;
  RelayPool host({relay.url()}, Fast());
  RelayPool joiner({relay.url()}, Fast());
  REQUIRE(WaitFor([&] { return host.connected() == 1; }));
  Heard heard;
  const auto id = joiner.Subscribe({RoomFilter("room")}, heard.Handlers());
  REQUIRE(WaitFor([&] { return heard.end_count() == 1; }));
  joiner.Unsubscribe(id);
  REQUIRE(WaitFor([&] { return relay.closes().size() == 1; }));
  CHECK(relay.closes()[0] == relay.requests()[0]);
  host.Publish(Signed(Keys::Generate(), kKind, "room", "late"));
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  std::this_thread::sleep_for(100ms);
  CHECK(heard.event_count() == 0);
}

TEST_CASE("A handler can unsubscribe itself", "[nostr]") {
  FakeRelay relay;
  RelayPool host({relay.url()}, Fast());
  RelayPool joiner({relay.url()}, Fast());
  REQUIRE(WaitFor([&] { return host.connected() == 1; }));
  auto heard = std::make_shared<Heard>();
  RelayPool::SubscriptionId id = 0;
  std::mutex id_mutex;
  std::unique_lock id_lock(id_mutex);
  id = joiner.Subscribe({RoomFilter("room")},
                        {[&, heard](const Event& event) {
                           {
                             std::lock_guard lock(heard->mutex);
                             heard->events.push_back(event);
                           }
                           std::lock_guard lock(id_mutex);
                           joiner.Unsubscribe(id);
                         },
                         {}});
  id_lock.unlock();
  REQUIRE(WaitFor([&] { return relay.requests().size() == 1; }));
  const auto keys = Keys::Generate();
  host.Publish(Signed(keys, kKind, "room", "one"));
  host.Publish(Signed(keys, kKind, "room", "two"));
  REQUIRE(WaitFor([&] { return relay.closes().size() == 1; }));
  std::this_thread::sleep_for(100ms);
  CHECK(heard->event_count() == 1);
}

TEST_CASE("A relay that goes silent is reconnected", "[nostr]") {
  FakeRelay relay;
  RelayPool::Timing timing = Fast();
  timing.ping_interval = 20ms;
  timing.idle_timeout = 150ms;
  RelayPool pool({relay.url()}, timing);
  REQUIRE(WaitFor([&] { return pool.connected() == 1; }));
  // Pongs keep it open.
  std::this_thread::sleep_for(300ms);
  CHECK(relay.accepted() == 1);
  relay.Mute();
  REQUIRE(WaitFor([&] { return relay.accepted() >= 2; }));
}

TEST_CASE("Relay URLs that don't parse are left out", "[nostr]") {
  FakeRelay relay;
  RelayPool pool({"https://nos.lol", relay.url()}, Fast());
  REQUIRE(WaitFor([&] { return pool.connected() == 1; }));
}

TEST_CASE("Flushing waits for the relays to answer", "[nostr]") {
  FakeRelay relay, muted;
  RelayPool pool({relay.url(), muted.url()}, Fast());
  REQUIRE(WaitFor([&] { return pool.connected() == 2; }));
  const auto keys = Keys::Generate();
  pool.Publish(Signed(keys, kKind, "room", "last"));
  auto started = std::chrono::steady_clock::now();
  pool.Flush(5s);
  CHECK(relay.events().size() == 1);
  CHECK(muted.events().size() == 1);
  CHECK(std::chrono::steady_clock::now() - started < 2s);

  // A relay that doesn't answer holds it until the timeout.
  muted.Mute();
  std::this_thread::sleep_for(50ms);
  pool.Publish(Signed(keys, kKind, "room", "unanswered"));
  started = std::chrono::steady_clock::now();
  pool.Flush(300ms);
  CHECK(std::chrono::steady_clock::now() - started >= 300ms);
  CHECK(relay.events().size() == 2);

  // One still connecting doesn't.
  FakeRelay connecting(false);
  RelayPool pending({connecting.url()}, Fast());
  REQUIRE(WaitFor([&] { return connecting.accepted() == 1; }));
  pending.Publish(Signed(keys, kKind, "room", "queued"));
  started = std::chrono::steady_clock::now();
  pending.Flush(2s);
  CHECK(std::chrono::steady_clock::now() - started < 500ms);
}

}  // namespace
}  // namespace xe::net::nostr::test
