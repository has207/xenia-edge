/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_NOSTR_TESTING_FAKE_RELAY_H_
#define XENIA_NET_NOSTR_TESTING_FAKE_RELAY_H_

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <asio.hpp>

#include "xenia/net/nostr/event.h"
#include "xenia/net/nostr/websocket.h"

#include "third_party/rapidjson/include/rapidjson/document.h"
#include "third_party/rapidjson/include/rapidjson/stringbuffer.h"
#include "third_party/rapidjson/include/rapidjson/writer.h"

namespace xe::net::nostr::test {

template <typename Condition>
bool WaitFor(Condition condition,
             std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return true;
}

inline std::string ServerFrame(uint8_t opcode, std::string_view payload) {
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
// subscription whether it matches or not so the pool's own filtering is what's
// tested.
class FakeRelay {
 public:
  // On any free port when |port| is 0.
  explicit FakeRelay(bool answering = true, uint16_t port = 0)
      : acceptor_(io_, {asio::ip::address_v4::loopback(), port}),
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

  uint16_t port() const { return acceptor_.local_endpoint().port(); }
  std::string url() const { return "ws://127.0.0.1:" + std::to_string(port()); }

  // Answers the upgrades that have been waiting.
  void Answer() {
    asio::post(io_, [this] {
      answering_ = true;
      for (auto& connection : connections_) {
        Process(connection);
      }
    });
  }

  // Tells the time from now on, |ahead| of this machine's clock.
  void TellTime(std::chrono::seconds ahead) {
    asio::post(io_, [this, ahead] { time_ahead_ = ahead; });
  }

  void Reject(uint32_t kind, std::string reason) {
    std::lock_guard lock(mutex_);
    rejected_[kind] = std::move(reason);
  }

  // Closes the subscriptions it has with |reason|, as it does new ones until
  // Allow.
  void Refuse(std::string reason) {
    asio::post(io_, [this, reason = std::move(reason)] {
      refusal_ = reason;
      for (auto& connection : connections_) {
        for (const auto& subscription : connection->subscriptions) {
          Send(connection,
               "[\"CLOSED\",\"" + subscription + "\",\"" + refusal_ + "\"]");
        }
        connection->subscriptions.clear();
      }
    });
  }
  void Allow() {
    asio::post(io_, [this] { refusal_.clear(); });
  }

  // Keeps the events it takes from now on and sends them to new
  // subscriptions, only the newest of an addressable event.
  void Store() {
    std::lock_guard lock(mutex_);
    storing_ = true;
  }

  // Sends |event_json| to new subscriptions as if it had been stored.
  void AddStored(const std::string& event_json) {
    std::lock_guard lock(mutex_);
    stored_.push_back({{}, event_json});
  }

  // Sends new subscriptions only the newest |size| of what it holds up to their
  // first filter's until.
  void Page(size_t size) {
    std::lock_guard lock(mutex_);
    page_ = size;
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

  // Sends what it holds to new subscriptions, and that it sent it all, only
  // after |delay|.
  void Delay(std::chrono::milliseconds delay) {
    asio::post(io_, [this, delay] { delay_ = delay; });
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
  // Each REQ as it came.
  std::vector<std::string> request_texts() {
    std::lock_guard lock(mutex_);
    return request_texts_;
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
    asio::ip::tcp::socket socket;
    std::string in;
    bool upgraded = false;
    std::vector<std::string> subscriptions;
    std::array<char, 4096> buffer;
    // What's being written and what waits for that.
    std::deque<std::string> out;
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
            "Connection: Upgrade\r\n" +
                DateHeader() + "Sec-WebSocket-Accept: " +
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

  std::string DateHeader() const {
    if (!time_ahead_) {
      return {};
    }
    const std::time_t time = std::chrono::system_clock::to_time_t(
        std::chrono::system_clock::now() + *time_ahead_);
    std::array<char, 64> text;
    const size_t size = std::strftime(text.data(), text.size(),
                                      "Date: %a, %d %b %Y %H:%M:%S GMT\r\n",
                                      std::gmtime(&time));
    return {text.data(), size};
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
      std::vector<std::string> stored;
      {
        std::lock_guard lock(mutex_);
        requests_.push_back(subscription);
        request_texts_.push_back(text);
        for (const auto& [address, json] : stored_) {
          stored.push_back(json);
        }
        if (page_) {
          KeepPage(stored, message);
        }
      }
      if (!refusal_.empty()) {
        Send(connection,
             "[\"CLOSED\",\"" + subscription + "\",\"" + refusal_ + "\"]");
        return;
      }
      connection->subscriptions.push_back(subscription);
      auto answer = [this, connection, subscription,
                     stored = std::move(stored)] {
        for (const auto& json : stored) {
          Send(connection, "[\"EVENT\",\"" + subscription + "\"," + json + "]");
        }
        Send(connection, "[\"EOSE\",\"" + subscription + "\"]");
      };
      if (delay_.count()) {
        auto timer = std::make_shared<asio::steady_timer>(io_, delay_);
        timer->async_wait(
            [timer, answer = std::move(answer)](const asio::error_code& error) {
              if (!error) {
                answer();
              }
            });
      } else {
        answer();
      }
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
        if (storing_ && rejection.empty()) {
          Keep(event, json);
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

  // Under the lock.
  void KeepPage(std::vector<std::string>& stored,
                const rapidjson::Document& request) const {
    std::vector<std::pair<int64_t, std::string>> dated;
    for (std::string& json : stored) {
      rapidjson::Document event;
      event.Parse(json.c_str());
      const int64_t created_at = event["created_at"].GetInt64();
      if (request.Size() < 3 || !request[2].HasMember("until") ||
          created_at <= request[2]["until"].GetInt64()) {
        dated.push_back({created_at, std::move(json)});
      }
    }
    std::stable_sort(
        dated.begin(), dated.end(),
        [](const auto& a, const auto& b) { return a.first > b.first; });
    dated.resize(std::min(dated.size(), page_));
    stored.clear();
    for (auto& [created_at, json] : dated) {
      stored.push_back(std::move(json));
    }
  }

  // Under the lock. An addressable event replaces the one with the same kind,
  // author and d tag, which here always is older.
  void Keep(const Event& event, const std::string& json) {
    std::string address;
    if (event.kind >= 30000 && event.kind < 40000) {
      address = std::to_string(event.kind) + ":" + ToHex(event.pubkey) + ":";
      for (const auto& tag : event.tags) {
        if (tag.size() >= 2 && tag[0] == "d") {
          address += tag[1];
          break;
        }
      }
      std::erase_if(stored_,
                    [&](const auto& entry) { return entry.first == address; });
    }
    stored_.push_back({std::move(address), json});
  }

  void Send(const ConnectionPtr& connection, const std::string& text) {
    Write(connection, ServerFrame(0x1, text));
  }

  void Write(const ConnectionPtr& connection, std::string bytes) {
    if (muted_) {
      return;
    }
    connection->out.push_back(std::move(bytes));
    if (connection->out.size() == 1) {
      WriteNext(connection);
    }
  }

  void WriteNext(const ConnectionPtr& connection) {
    asio::async_write(
        connection->socket, asio::buffer(connection->out.front()),
        [this, connection](const asio::error_code& error, size_t) {
          connection->out.pop_front();
          if (!error && !connection->out.empty()) {
            WriteNext(connection);
          }
        });
  }

  asio::io_context io_;
  asio::ip::tcp::acceptor acceptor_;
  std::thread thread_;
  // Used on the relay's thread only.
  bool answering_;
  bool muted_ = false;
  std::chrono::milliseconds delay_{0};
  std::optional<std::chrono::seconds> time_ahead_;
  std::string refusal_;
  std::vector<ConnectionPtr> connections_;

  std::mutex mutex_;
  std::map<uint32_t, std::string> rejected_;
  bool storing_ = false;
  // Unlimited when 0.
  size_t page_ = 0;
  // Each event's JSON, by its address when it's addressable.
  std::vector<std::pair<std::string, std::string>> stored_;
  std::vector<std::string> requests_;
  std::vector<std::string> request_texts_;
  std::vector<std::string> closes_;
  std::vector<Event> events_;
  size_t accepted_ = 0;
  bool masked_ = false;
};

}  // namespace xe::net::nostr::test

#endif  // XENIA_NET_NOSTR_TESTING_FAKE_RELAY_H_
