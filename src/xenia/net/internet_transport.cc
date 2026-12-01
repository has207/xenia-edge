/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/internet_transport.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "xenia/base/threading.h"
#include "xenia/net/nostr/relay_pool.h"

namespace xe::net {
namespace {

using Clock = std::chrono::steady_clock;
using secure::Mac;

constexpr size_t kHeaderSize = 14;
// Instances heard on the LAN this recently are reached there, not through the
// room as well.
constexpr auto kLanPreference = std::chrono::seconds(10);
// Frames from either side that wait for Receive.
constexpr size_t kQueueLimit = 512;
constexpr uint32_t kPumpWaitMs = 250;

Mac Destination(std::span<const uint8_t> frame) {
  Mac mac;
  std::copy_n(frame.begin(), mac.size(), mac.begin());
  return mac;
}

Mac Source(std::span<const uint8_t> frame) {
  Mac mac;
  std::copy_n(frame.begin() + 6, mac.size(), mac.begin());
  return mac;
}

class InternetTransport final : public secure::PacketTransport {
 public:
  InternetTransport(std::unique_ptr<PacketTransport> lan,
                    std::span<const uint8_t> secret, InternetConfig config)
      : lan_(std::move(lan)),
        relays_(config.relays),
        room_(relays_, secret, std::move(config.room),
              {[this](LiveRoom::PeerId peer, std::span<const uint8_t> frame) {
                 Arrived(frame, peer);
               },
               {},
               [this](LiveRoom::PeerId peer) { Forget(peer); }}) {
    pump_ = std::thread([this] { Pump(); });
  }

  ~InternetTransport() override {
    stopping_ = true;
    lan_->Wake();
    pump_.join();
  }

  secure::Mac identity() const override { return lan_->identity(); }
  uint32_t mtu() const override { return lan_->mtu(); }
  bool healthy() const override { return lan_->healthy(); }

  int Send(std::span<const uint8_t> frame) override {
    if (frame.size() < kHeaderSize) {
      return lan_->Send(frame);
    }
    const Mac destination = Destination(frame);
    if (destination[0] & 1) {
      room_.SendAll(frame);
      return lan_->Send(frame);
    }
    std::optional<LiveRoom::PeerId> peer;
    {
      std::lock_guard lock(mutex_);
      const auto found = peers_.find(destination);
      if (found != peers_.end()) {
        peer = found->second;
      }
    }
    if (!peer) {
      return lan_->Send(frame);
    }
    // A peer that just left takes the frame nowhere, as a LAN without the
    // machine would.
    room_.Send(*peer, frame);
    return int(frame.size());
  }

  bool Receive(std::vector<uint8_t>& frame, uint32_t timeout_ms) override {
    std::unique_lock lock(mutex_);
    cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                 [&] { return woken_ || !frames_.empty(); });
    if (std::exchange(woken_, false) || frames_.empty()) {
      return false;
    }
    frame = std::move(frames_.front());
    frames_.pop_front();
    return true;
  }

  void Wake() override {
    {
      std::lock_guard lock(mutex_);
      woken_ = true;
    }
    cv_.notify_all();
  }

  bool SetPort(uint16_t port) override { return lan_->SetPort(port); }

 private:
  void Pump() {
    xe::threading::set_name("Internet Transport LAN");
    std::vector<uint8_t> frame;
    while (!stopping_) {
      if (lan_->Receive(frame, kPumpWaitMs)) {
        Arrived(frame, std::nullopt);
      }
    }
  }

  // From the LAN when |peer| is empty.
  void Arrived(std::span<const uint8_t> frame,
               std::optional<LiveRoom::PeerId> peer) {
    if (frame.size() < kHeaderSize) {
      return;
    }
    {
      std::lock_guard lock(mutex_);
      const Mac source = Source(frame);
      const auto now = Clock::now();
      if (peer) {
        const auto heard = lan_heard_.find(source);
        if (heard != lan_heard_.end() && now - heard->second < kLanPreference) {
          return;
        }
        peers_[source] = *peer;
      } else {
        lan_heard_[source] = now;
        peers_.erase(source);
      }
      if (frames_.size() == kQueueLimit) {
        frames_.pop_front();
      }
      frames_.emplace_back(frame.begin(), frame.end());
    }
    cv_.notify_one();
  }

  void Forget(LiveRoom::PeerId peer) {
    std::lock_guard lock(mutex_);
    std::erase_if(peers_,
                  [&](const auto& entry) { return entry.second == peer; });
  }

  std::unique_ptr<PacketTransport> lan_;
  // The room calls into these until it's gone so they go after it.
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::vector<uint8_t>> frames_;
  bool woken_ = false;
  // Where each MAC heard from the room was last heard.
  std::map<Mac, LiveRoom::PeerId> peers_;
  std::map<Mac, Clock::time_point> lan_heard_;

  nostr::RelayPool relays_;
  LiveRoom room_;
  std::atomic<bool> stopping_{false};
  std::thread pump_;
};

}  // namespace

std::unique_ptr<secure::PacketTransport> OpenInternetTransport(
    std::unique_ptr<secure::PacketTransport> lan,
    std::span<const uint8_t> secret, InternetConfig config) {
  return std::make_unique<InternetTransport>(std::move(lan), secret,
                                             std::move(config));
}

}  // namespace xe::net
