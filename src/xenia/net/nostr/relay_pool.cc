/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/nostr/relay_pool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <utility>

#include <asio.hpp>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/base/utf8.h"
#include "xenia/net/nostr/tls_trust.h"
#include "xenia/net/nostr/websocket.h"
#include "xenia/net/xnet_secure.h"

#include "third_party/mbedtls/include/mbedtls/ssl.h"

namespace xe::net::nostr {
namespace {

using Clock = std::chrono::steady_clock;
using asio::ip::tcp;

constexpr size_t kMaxMessage = 1 << 20;
constexpr size_t kMaxResponseHead = 16 * 1024;
constexpr auto kPublishWindow = std::chrono::seconds(60);
constexpr size_t kMaxQueued = 64;
constexpr size_t kMaxSent = 256;
constexpr size_t kMaxSeen = 1024;
// A connection or subscription that lasted this long starts its retries over.
constexpr auto kStableConnection = std::chrono::seconds(60);

int RandomBytes(void*, unsigned char* output, size_t size) {
  Random({output, size});
  return 0;
}

bool Matches(const Filter& filter, const Event& event) {
  if (!filter.kinds.empty() &&
      std::find(filter.kinds.begin(), filter.kinds.end(), event.kind) ==
          filter.kinds.end()) {
    return false;
  }
  if (!filter.authors.empty() &&
      std::find(filter.authors.begin(), filter.authors.end(), event.pubkey) ==
          filter.authors.end()) {
    return false;
  }
  if (filter.since && event.created_at < *filter.since) {
    return false;
  }
  if (filter.until && event.created_at > *filter.until) {
    return false;
  }
  for (const auto& query : filter.tags) {
    const bool tagged =
        std::any_of(event.tags.begin(), event.tags.end(), [&](const auto& tag) {
          return tag.size() >= 2 && tag[0].size() == 1 &&
                 tag[0][0] == query.first &&
                 std::find(query.second.begin(), query.second.end(), tag[1]) !=
                     query.second.end();
        });
    if (!tagged) {
      return false;
    }
  }
  return true;
}

// Rejections that will repeat for every event of the kind or subscription.
bool Permanent(std::string_view message) {
  return message.starts_with("blocked:") ||
         message.starts_with("restricted:") ||
         message.starts_with("auth-required:") || message.starts_with("pow:");
}

std::string SubscriptionName(RelayPool::SubscriptionId id) {
  return "s" + std::to_string(id);
}

std::optional<RelayPool::SubscriptionId> ParseSubscriptionName(
    std::string_view name) {
  RelayPool::SubscriptionId id = 0;
  if (!name.starts_with('s')) {
    return std::nullopt;
  }
  const auto [end, error] =
      std::from_chars(name.data() + 1, name.data() + name.size(), id);
  if (error != std::errc() || end != name.data() + name.size()) {
    return std::nullopt;
  }
  return id;
}

class TlsConfig {
 public:
  TlsConfig() {
    mbedtls_x509_crt_init(&roots_);
    mbedtls_ssl_config_init(&config_);
    const size_t roots = LoadSystemRoots(roots_);
    if (roots) {
      XELOGD("Nostr: {} trusted root certificates", roots);
    } else {
      XELOGW("Nostr: found no trusted root certificates");
    }
    mbedtls_ssl_config_defaults(&config_, MBEDTLS_SSL_IS_CLIENT,
                                MBEDTLS_SSL_TRANSPORT_STREAM,
                                MBEDTLS_SSL_PRESET_DEFAULT);
    mbedtls_ssl_conf_authmode(&config_, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&config_, &roots_, nullptr);
    mbedtls_ssl_conf_rng(&config_, RandomBytes, nullptr);
  }
  TlsConfig(const TlsConfig&) = delete;
  TlsConfig& operator=(const TlsConfig&) = delete;
  ~TlsConfig() {
    mbedtls_ssl_config_free(&config_);
    mbedtls_x509_crt_free(&roots_);
  }

  const mbedtls_ssl_config* get() const { return &config_; }

 private:
  mbedtls_x509_crt roots_;
  mbedtls_ssl_config config_;
};

}  // namespace

struct RelayPool::State {
  struct Subscription {
    std::vector<Filter> filters;
    Handlers handlers;
    std::set<EventId> seen;
    std::deque<EventId> seen_order;
  };

  explicit State(Timing timing) : timing(timing) {}

  void Deliver(std::string_view subscription, std::string_view relay,
               const Event& event);
  // Runs |handler| of |subscription|, if it has that, with |relay|.
  void Tell(std::string_view subscription, std::string_view relay,
            std::function<void(std::string_view relay)> Handlers::* handler);
  const mbedtls_ssl_config* Tls() {
    if (!tls) {
      tls = std::make_unique<TlsConfig>();
    }
    return tls->get();
  }

  const Timing timing;
  asio::io_context io;
  asio::executor_work_guard<asio::io_context::executor_type> work =
      asio::make_work_guard(io);
  // Relays hold contexts set up from it so they go first.
  std::unique_ptr<TlsConfig> tls;
  std::map<SubscriptionId, Subscription> subscriptions;
  std::vector<std::unique_ptr<Relay>> relays;
  std::atomic<SubscriptionId> next_subscription{1};
  std::atomic<size_t> connected{0};
  // Relays that the last attempt to connect to failed.
  std::atomic<size_t> unreachable{0};
  std::mutex clock_mutex;
  // By relay.
  std::map<std::string, std::chrono::seconds> clock_offsets;
  std::thread thread;
};

// One relay's connection, used on the pool's thread only. Every asynchronous
// handler checks |attempt_| since a failed connection's operations finish
// after the next one has started.
class RelayPool::Relay {
 public:
  Relay(State& pool, std::string text, websocket::Url url)
      : pool_(pool),
        text_(std::move(text)),
        url_(std::move(url)),
        resolver_(pool.io),
        socket_(pool.io),
        timer_(pool.io),
        retry_(pool.timing.first_retry) {}

  ~Relay() { ResetTls(); }

  void Start() { Connect(); }

  // Every event sent on the open connection has been answered.
  bool Settled() const { return phase_ != Phase::kOpen || unanswered_.empty(); }

  void Subscribe(RelayPool::SubscriptionId id,
                 const std::vector<Filter>& filters) {
    if (phase_ == Phase::kOpen) {
      SendText(RequestMessage(SubscriptionName(id), filters));
    }
  }

  void Unsubscribe(RelayPool::SubscriptionId id) {
    closed_.erase(id);
    if (phase_ == Phase::kOpen) {
      SendText(CloseMessage(SubscriptionName(id)));
    }
  }

  void Publish(const Event& event) {
    if (blocked_kinds_.contains(event.kind)) {
      return;
    }
    if (phase_ == Phase::kOpen) {
      Send(event);
      return;
    }
    if (queued_.size() == kMaxQueued) {
      queued_.pop_front();
    }
    queued_.emplace_back(Clock::now(), event);
  }

 private:
  enum class Phase { kWaiting, kConnecting, kTls, kUpgrading, kOpen };

  // A subscription the relay closed on this connection.
  struct ClosedSubscription {
    ClosedSubscription(asio::io_context& io, std::chrono::milliseconds retry)
        : timer(io), retry(retry) {}
    asio::steady_timer timer;
    std::chrono::milliseconds retry;
    bool waiting = false;
    Clock::time_point subscribed;
  };

  void Connect() {
    phase_ = Phase::kConnecting;
    const uint64_t attempt = attempt_;
    timer_.expires_after(pool_.timing.connect_timeout);
    timer_.async_wait([this, attempt](const asio::error_code& error) {
      if (!error && attempt == attempt_ && phase_ != Phase::kOpen) {
        Fail("timed out connecting");
      }
    });
    resolver_.async_resolve(
        url_.host, std::to_string(url_.port),
        [this, attempt](const asio::error_code& error,
                        tcp::resolver::results_type results) {
          if (attempt != attempt_) {
            return;
          }
          if (error) {
            Fail("can't resolve: " + error.message());
            return;
          }
          asio::async_connect(socket_, results,
                              [this, attempt](const asio::error_code& error,
                                              const tcp::endpoint&) {
                                if (attempt != attempt_) {
                                  return;
                                }
                                if (error) {
                                  Fail("can't connect: " + error.message());
                                  return;
                                }
                                asio::error_code ignored;
                                socket_.set_option(tcp::no_delay(true),
                                                   ignored);
                                Read();
                                if (url_.secure) {
                                  StartTls();
                                } else {
                                  Upgrade();
                                }
                              });
        });
  }

  void StartTls() {
    phase_ = Phase::kTls;
    ssl_ = std::make_unique<mbedtls_ssl_context>();
    mbedtls_ssl_init(ssl_.get());
    if (mbedtls_ssl_setup(ssl_.get(), pool_.Tls()) ||
        !ExpectServer(*ssl_, url_.host)) {
      Fail("can't set up TLS");
      return;
    }
    mbedtls_ssl_set_bio(ssl_.get(), this, TlsSend, TlsReceive, nullptr);
    Handshake();
  }

  void Handshake() {
    const int result = mbedtls_ssl_handshake(ssl_.get());
    if (result == MBEDTLS_ERR_SSL_WANT_READ ||
        result == MBEDTLS_ERR_SSL_WANT_WRITE) {
      return;
    }
    if (result) {
      const uint32_t flags = mbedtls_ssl_get_verify_result(ssl_.get());
      if (flags && flags != uint32_t(-1)) {
        std::array<char, 512> info{};
        mbedtls_x509_crt_verify_info(info.data(), info.size(), "", flags);
        std::string reason(info.data());
        std::replace(reason.begin(), reason.end(), '\n', ' ');
        Fail("certificate not trusted: " + reason);
      } else {
        Fail(fmt::format("TLS handshake failed, -0x{:04X}", -result));
      }
      return;
    }
    Upgrade();
    ReadTls();
  }

  static int TlsSend(void* context, const unsigned char* data, size_t size) {
    static_cast<Relay*>(context)->WriteRaw({data, size});
    return int(std::min<size_t>(size, INT32_MAX));
  }

  static int TlsReceive(void* context, unsigned char* data, size_t size) {
    auto& relay = *static_cast<Relay*>(context);
    const size_t available = relay.tls_in_.size() - relay.tls_in_read_;
    if (!available) {
      return MBEDTLS_ERR_SSL_WANT_READ;
    }
    const size_t taken = std::min(size, available);
    std::copy_n(relay.tls_in_.begin() + relay.tls_in_read_, taken, data);
    relay.tls_in_read_ += taken;
    return int(taken);
  }

  void ReadTls() {
    const uint64_t attempt = attempt_;
    std::array<uint8_t, 4096> plain;
    while (attempt == attempt_) {
      const int result =
          mbedtls_ssl_read(ssl_.get(), plain.data(), plain.size());
      if (result > 0) {
        Received({plain.data(), size_t(result)});
        continue;
      }
      if (result == MBEDTLS_ERR_SSL_WANT_READ ||
          result == MBEDTLS_ERR_SSL_WANT_WRITE) {
        break;
      }
      Fail(result && result != MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY
               ? fmt::format("TLS error -0x{:04X}", -result)
               : std::string("closed by the relay"));
      return;
    }
    if (attempt == attempt_) {
      tls_in_.erase(tls_in_.begin(), tls_in_.begin() + tls_in_read_);
      tls_in_read_ = 0;
    }
  }

  void Read() {
    const uint64_t attempt = attempt_;
    socket_.async_read_some(
        asio::buffer(read_buffer_),
        [this, attempt](const asio::error_code& error, size_t size) {
          if (attempt != attempt_) {
            return;
          }
          if (error) {
            Fail(error == asio::error::eof ? "closed by the relay"
                                           : "read failed: " + error.message());
            return;
          }
          last_heard_ = Clock::now();
          const std::span<const uint8_t> bytes(read_buffer_.data(), size);
          if (!ssl_) {
            Received(bytes);
          } else {
            tls_in_.insert(tls_in_.end(), bytes.begin(), bytes.end());
            if (phase_ == Phase::kTls) {
              Handshake();
            } else {
              ReadTls();
            }
          }
          if (attempt == attempt_) {
            Read();
          }
        });
  }

  void WriteRaw(std::span<const uint8_t> bytes) {
    writes_.emplace_back(bytes.begin(), bytes.end());
    if (writes_.size() == 1) {
      WriteNext();
    }
  }

  void WriteNext() {
    const uint64_t attempt = attempt_;
    asio::async_write(socket_, asio::buffer(writes_.front()),
                      [this, attempt](const asio::error_code& error, size_t) {
                        if (attempt != attempt_) {
                          return;
                        }
                        if (error) {
                          Fail("write failed: " + error.message());
                          return;
                        }
                        writes_.pop_front();
                        if (!writes_.empty()) {
                          WriteNext();
                        }
                      });
  }

  void Write(std::span<const uint8_t> bytes) {
    if (!ssl_) {
      WriteRaw(bytes);
      return;
    }
    while (!bytes.empty()) {
      const int written =
          mbedtls_ssl_write(ssl_.get(), bytes.data(), bytes.size());
      if (written <= 0) {
        Fail(fmt::format("TLS error -0x{:04X}", -written));
        return;
      }
      bytes = bytes.subspan(size_t(written));
    }
  }

  void Upgrade() {
    phase_ = Phase::kUpgrading;
    key_ = websocket::MakeKey();
    const std::string request = websocket::HandshakeRequest(url_, key_);
    Write({reinterpret_cast<const uint8_t*>(request.data()), request.size()});
  }

  void Received(std::span<const uint8_t> bytes) {
    if (phase_ == Phase::kUpgrading) {
      head_.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
      const size_t end = head_.find("\r\n\r\n");
      if (end == std::string::npos) {
        if (head_.size() > kMaxResponseHead) {
          Fail("handshake response too long");
        }
        return;
      }
      const auto head = std::string_view(head_).substr(0, end + 4);
      if (!websocket::CheckHandshakeResponse(head, key_)) {
        Fail("refused the WebSocket upgrade: " +
             head_.substr(0, head_.find("\r\n")));
        return;
      }
      if (const auto date = websocket::ResponseDate(head)) {
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch());
        std::lock_guard lock(pool_.clock_mutex);
        pool_.clock_offsets[text_] = now - std::chrono::seconds(*date);
      }
      const std::string rest = head_.substr(end + 4);
      head_.clear();
      Open();
      bytes = {reinterpret_cast<const uint8_t*>(rest.data()), rest.size()};
      if (bytes.empty()) {
        return;
      }
      // The frames that came with the response.
      std::vector<websocket::Message> messages;
      if (!reader_.Read(bytes, messages)) {
        Fail("broke the WebSocket protocol");
        return;
      }
      Handle(messages);
      return;
    }
    if (phase_ != Phase::kOpen) {
      return;
    }
    std::vector<websocket::Message> messages;
    if (!reader_.Read(bytes, messages)) {
      Fail("broke the WebSocket protocol");
      return;
    }
    Handle(messages);
  }

  void Open() {
    phase_ = Phase::kOpen;
    opened_ = Clock::now();
    if (failures_) {
      XELOGI("Nostr: connected to {} after {} failed attempts", text_,
             failures_);
    } else {
      XELOGI("Nostr: connected to {}", text_);
    }
    failures_ = 0;
    ++pool_.connected;
    // The network may only just be back.
    if (pool_.unreachable == pool_.relays.size()) {
      for (const auto& relay : pool_.relays) {
        relay->TryAgain();
      }
    }
    if (unreachable_) {
      unreachable_ = false;
      --pool_.unreachable;
    }
    for (const auto& [id, subscription] : pool_.subscriptions) {
      SendText(RequestMessage(SubscriptionName(id), subscription.filters));
    }
    const auto oldest = Clock::now() - kPublishWindow;
    while (!queued_.empty()) {
      auto [queued_at, event] = std::move(queued_.front());
      queued_.pop_front();
      if (queued_at >= oldest && !blocked_kinds_.contains(event.kind)) {
        Send(event);
      }
    }
    Ping();
  }

  void Ping() {
    const uint64_t attempt = attempt_;
    timer_.expires_after(pool_.timing.ping_interval);
    timer_.async_wait([this, attempt](const asio::error_code& error) {
      if (error || attempt != attempt_) {
        return;
      }
      if (Clock::now() - last_heard_ > pool_.timing.idle_timeout) {
        Fail("went silent");
        return;
      }
      SendFrame(websocket::Opcode::kPing, {});
      Ping();
    });
  }

  void Handle(const std::vector<websocket::Message>& messages) {
    const uint64_t attempt = attempt_;
    for (const auto& message : messages) {
      if (attempt != attempt_) {
        return;
      }
      switch (message.opcode) {
        case websocket::Opcode::kText:
          HandleText(message.payload);
          break;
        case websocket::Opcode::kPing:
          SendFrame(websocket::Opcode::kPong,
                    {reinterpret_cast<const uint8_t*>(message.payload.data()),
                     message.payload.size()});
          break;
        case websocket::Opcode::kClose:
          Fail("closed by the relay");
          return;
        default:
          break;
      }
    }
  }

  void HandleText(std::string_view text) {
    const auto message = ParseRelayMessage(text);
    if (!message) {
      XELOGD("Nostr: {} sent something that isn't a relay message", text_);
      return;
    }
    switch (message->type) {
      case RelayMessage::Type::kEvent:
        pool_.Deliver(message->subscription, text_, message->event);
        break;
      case RelayMessage::Type::kEndOfStored:
        pool_.Tell(message->subscription, text_, &Handlers::end_of_stored);
        break;
      case RelayMessage::Type::kOk:
        unanswered_.erase(message->event_id);
        if (!message->accepted) {
          Rejected(message->event_id, message->message);
        }
        break;
      case RelayMessage::Type::kClosed:
        Closed(message->subscription, message->message);
        break;
      case RelayMessage::Type::kNotice:
        XELOGD("Nostr: {} notice: {}", text_, message->message);
        break;
      case RelayMessage::Type::kAuth:
        break;
    }
  }

  void Closed(const std::string& name, const std::string& reason) {
    const auto id = ParseSubscriptionName(name);
    // Relays may confirm that one was unsubscribed.
    if (!id || !pool_.subscriptions.contains(*id)) {
      return;
    }
    if (Permanent(reason)) {
      if (!refused_) {
        refused_ = true;
        XELOGW("Nostr: {} won't take subscriptions: {}", text_, reason);
      }
    } else {
      XELOGD("Nostr: {} closed subscription {}: {}", text_, name, reason);
      SubscribeAgain(*id);
    }
    // The handler may unsubscribe.
    pool_.Tell(name, text_, &Handlers::closed);
  }

  void SubscribeAgain(RelayPool::SubscriptionId id) {
    auto& closed = closed_.try_emplace(id, pool_.io, pool_.timing.first_retry)
                       .first->second;
    if (closed.waiting) {
      return;
    }
    if (Clock::now() - closed.subscribed >= kStableConnection) {
      closed.retry = pool_.timing.first_retry;
    }
    closed.waiting = true;
    closed.timer.expires_after(closed.retry);
    closed.retry = std::min(closed.retry * 2, pool_.timing.max_retry);
    const uint64_t attempt = attempt_;
    closed.timer.async_wait([this, attempt, id](const asio::error_code& error) {
      const auto subscription = pool_.subscriptions.find(id);
      const auto closed = closed_.find(id);
      if (error || attempt != attempt_ || closed == closed_.end() ||
          subscription == pool_.subscriptions.end()) {
        return;
      }
      closed->second.waiting = false;
      closed->second.subscribed = Clock::now();
      Subscribe(id, subscription->second.filters);
    });
  }

  void Rejected(const EventId& id, const std::string& reason) {
    const auto sent =
        std::find_if(sent_.begin(), sent_.end(),
                     [&](const auto& s) { return s.first == id; });
    if (sent == sent_.end() || !Permanent(reason)) {
      XELOGD("Nostr: {} rejected an event: {}", text_, reason);
      return;
    }
    if (blocked_kinds_.insert(sent->second).second) {
      XELOGW("Nostr: {} won't take kind {} events: {}", text_, sent->second,
             reason);
    }
  }

  void Send(const Event& event) {
    if (sent_.size() == kMaxSent) {
      sent_.pop_front();
    }
    sent_.emplace_back(event.id, event.kind);
    if (unanswered_.size() < kMaxSent) {
      unanswered_.insert(event.id);
    }
    SendText(EventMessage(event));
  }

  void SendText(const std::string& text) {
    SendFrame(websocket::Opcode::kText,
              {reinterpret_cast<const uint8_t*>(text.data()), text.size()});
  }

  void SendFrame(websocket::Opcode opcode, std::span<const uint8_t> payload) {
    std::array<uint8_t, 4> mask;
    Random(mask);
    const auto frame = websocket::EncodeFrame(opcode, payload, mask);
    Write(frame);
  }

  void ResetTls() {
    if (ssl_) {
      mbedtls_ssl_free(ssl_.get());
      ssl_.reset();
    }
    tls_in_.clear();
    tls_in_read_ = 0;
  }

  // Connects now instead of after the wait.
  void TryAgain() {
    if (unreachable_) {
      unreachable_ = false;
      --pool_.unreachable;
    }
    if (phase_ == Phase::kWaiting) {
      retry_ = pool_.timing.first_retry;
      ++attempt_;
      Connect();
    }
  }

  void Fail(const std::string& reason) {
    if (phase_ == Phase::kWaiting) {
      return;
    }
    if (phase_ == Phase::kOpen) {
      --pool_.connected;
      if (Clock::now() - opened_ >= kStableConnection) {
        retry_ = pool_.timing.first_retry;
      }
    } else if (!unreachable_) {
      unreachable_ = true;
      ++pool_.unreachable;
    }
    if (!failures_++) {
      XELOGW("Nostr: {} {}", text_, reason);
    } else {
      XELOGD("Nostr: {} {}", text_, reason);
    }
    ++attempt_;
    phase_ = Phase::kWaiting;
    asio::error_code ignored;
    resolver_.cancel();
    socket_.close(ignored);
    ResetTls();
    writes_.clear();
    unanswered_.clear();
    closed_.clear();
    head_.clear();
    reader_ = websocket::FrameReader(kMaxMessage);
    const uint64_t attempt = attempt_;
    timer_.expires_after(retry_);
    timer_.async_wait([this, attempt](const asio::error_code& error) {
      if (!error && attempt == attempt_) {
        Connect();
      }
    });
    retry_ = std::min(retry_ * 2, pool_.timing.max_retry);
  }

  State& pool_;
  const std::string text_;
  const websocket::Url url_;
  tcp::resolver resolver_;
  tcp::socket socket_;
  asio::steady_timer timer_;
  uint64_t attempt_ = 0;
  Phase phase_ = Phase::kWaiting;
  std::chrono::milliseconds retry_;
  uint32_t failures_ = 0;
  // Whether the last attempt failed.
  bool unreachable_ = false;
  Clock::time_point opened_;
  Clock::time_point last_heard_;

  std::array<uint8_t, 16384> read_buffer_;
  std::deque<std::vector<uint8_t>> writes_;
  std::unique_ptr<mbedtls_ssl_context> ssl_;
  std::vector<uint8_t> tls_in_;
  size_t tls_in_read_ = 0;
  std::string key_;
  std::string head_;
  websocket::FrameReader reader_{kMaxMessage};

  std::deque<std::pair<Clock::time_point, Event>> queued_;
  // What the OK messages refer to, by event id.
  std::deque<std::pair<EventId, uint32_t>> sent_;
  // Sent events no OK message has answered yet.
  std::set<EventId> unanswered_;
  std::set<uint32_t> blocked_kinds_;
  std::map<RelayPool::SubscriptionId, ClosedSubscription> closed_;
  // Whether it logged that the relay blocks subscriptions.
  bool refused_ = false;
};

void RelayPool::State::Deliver(std::string_view name, std::string_view relay,
                               const Event& event) {
  const auto id = ParseSubscriptionName(name);
  const auto found = id ? subscriptions.find(*id) : subscriptions.end();
  if (found == subscriptions.end()) {
    return;
  }
  auto& subscription = found->second;
  if (!std::any_of(
          subscription.filters.begin(), subscription.filters.end(),
          [&](const Filter& filter) { return Matches(filter, event); })) {
    return;
  }
  if (subscription.handlers.sent) {
    subscription.handlers.sent(relay, event);
  }
  if (subscription.seen.contains(event.id) || !Verify(event)) {
    return;
  }
  if (subscription.seen_order.size() == kMaxSeen) {
    subscription.seen.erase(subscription.seen_order.front());
    subscription.seen_order.pop_front();
  }
  subscription.seen.insert(event.id);
  subscription.seen_order.push_back(event.id);
  // A copy, since the handler may unsubscribe.
  if (const auto handler = subscription.handlers.event) {
    handler(event);
  }
}

void RelayPool::State::Tell(
    std::string_view name, std::string_view relay,
    std::function<void(std::string_view relay)> Handlers::* handler) {
  const auto id = ParseSubscriptionName(name);
  const auto found = id ? subscriptions.find(*id) : subscriptions.end();
  if (found == subscriptions.end()) {
    return;
  }
  // A copy, since it may unsubscribe.
  if (const auto run = found->second.handlers.*handler) {
    run(relay);
  }
}

RelayPool::RelayPool(const std::vector<std::string>& relays)
    : RelayPool(relays, Timing()) {}

RelayPool::RelayPool(const std::vector<std::string>& relays, Timing timing)
    : state_(std::make_unique<State>(timing)) {
  for (const auto& text : relays) {
    auto url = websocket::ParseUrl(text);
    if (!url) {
      XELOGW("Nostr: \"{}\" is not a relay URL", text);
      continue;
    }
    state_->relays.push_back(
        std::make_unique<Relay>(*state_, text, std::move(*url)));
  }
  state_->thread = std::thread([state = state_.get()] {
    xe::threading::set_name("Nostr Relays");
    for (auto& relay : state->relays) {
      relay->Start();
    }
    state->io.run();
  });
}

RelayPool::~RelayPool() {
  state_->work.reset();
  state_->io.stop();
  state_->thread.join();
}

RelayPool::SubscriptionId RelayPool::Subscribe(std::vector<Filter> filters,
                                               Handlers handlers) {
  const SubscriptionId id = state_->next_subscription++;
  asio::post(
      state_->io, [state = state_.get(), id, filters = std::move(filters),
                   handlers = std::move(handlers)]() mutable {
        for (auto& relay : state->relays) {
          relay->Subscribe(id, filters);
        }
        state->subscriptions.emplace(
            id, State::Subscription{std::move(filters), std::move(handlers)});
      });
  return id;
}

void RelayPool::Unsubscribe(SubscriptionId id) {
  const auto remove = [state = state_.get(), id] {
    if (state->subscriptions.erase(id)) {
      for (auto& relay : state->relays) {
        relay->Unsubscribe(id);
      }
    }
  };
  if (std::this_thread::get_id() == state_->thread.get_id()) {
    remove();
    return;
  }
  std::promise<void> removed;
  asio::post(state_->io, [&] {
    remove();
    removed.set_value();
  });
  removed.get_future().wait();
}

void RelayPool::Publish(const Event& event) {
  asio::post(state_->io, [state = state_.get(), event] {
    for (auto& relay : state->relays) {
      relay->Publish(event);
    }
  });
}

std::vector<std::string> SplitRelayList(std::string_view text) {
  std::vector<std::string> relays;
  for (const std::string_view entry : xe::utf8::split(text, ",")) {
    const size_t start = entry.find_first_not_of(' ');
    if (start != std::string_view::npos) {
      relays.emplace_back(
          entry.substr(start, entry.find_last_not_of(' ') - start + 1));
    }
  }
  return relays;
}

void RelayPool::Flush(std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    // Shared since the check may still run after the wait gives up.
    auto settled = std::make_shared<std::promise<bool>>();
    auto answer = settled->get_future();
    asio::post(state_->io, [state = state_.get(), settled] {
      settled->set_value(std::ranges::all_of(
          state->relays, [](const auto& relay) { return relay->Settled(); }));
    });
    if (answer.wait_until(deadline) != std::future_status::ready ||
        answer.get() || std::chrono::steady_clock::now() >= deadline) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

size_t RelayPool::connected() const { return state_->connected; }

size_t RelayPool::reachable() const {
  return state_->relays.size() - state_->unreachable;
}

std::optional<std::chrono::seconds> RelayPool::clock_offset() const {
  std::lock_guard lock(state_->clock_mutex);
  const auto& offsets = state_->clock_offsets;
  if (offsets.size() < 2) {
    return std::nullopt;
  }
  return std::ranges::min_element(
             offsets, {},
             [](const auto& entry) { return std::chrono::abs(entry.second); })
      ->second;
}

}  // namespace xe::net::nostr
