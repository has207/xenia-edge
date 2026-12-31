/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_TESTING_TEST_LAN_H_
#define XENIA_NET_TESTING_TEST_LAN_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "xenia/net/xnet.h"

#include "third_party/catch/include/catch.hpp"

// Two consoles' XNets on a LAN of their own.
namespace xe::net::secure::test {

struct Wire {
  std::mutex mutex;
  std::condition_variable changed;
  std::deque<std::vector<uint8_t>> frames[2];
};

class TestTransport : public PacketTransport {
 public:
  TestTransport(std::shared_ptr<Wire> wire, unsigned side)
      : wire_(std::move(wire)), side_(side) {}

  Mac identity() const override {
    return {2, 17, 34, 51, 68, uint8_t(side_ + 1)};
  }
  uint32_t mtu() const override { return 1500; }
  bool healthy() const override { return healthy_; }

  void Disconnect() {
    healthy_ = false;
    wire_->changed.notify_all();
  }

  // Delivers every frame sent from now on twice.
  void Duplicate() { duplicate_ = true; }

  // Loses the next |count| frames this side sends.
  void Drop(int count) { dropping_ = count; }

  // Receives from now on ignore their timeout, only a frame, Wake() or
  // Disconnect() ends them.
  void Stall() { stall_ = true; }
  int stalled() const { return stalled_; }

  // Sends wait from now on until Release() so frames pile up in the System
  // Link meanwhile.
  void Hold() {
    std::lock_guard lock(wire_->mutex);
    hold_ = true;
  }
  void Release() {
    {
      std::lock_guard lock(wire_->mutex);
      hold_ = false;
    }
    wire_->changed.notify_all();
  }
  int held() const { return held_; }

  void Wake() override {
    {
      std::lock_guard lock(wire_->mutex);
      woken_ = true;
    }
    wire_->changed.notify_all();
  }

  int Send(std::span<const uint8_t> bytes) override {
    std::unique_lock lock(wire_->mutex);
    if (hold_) {
      ++held_;
      wire_->changed.wait(lock, [&] { return !hold_ || !healthy_; });
    }
    if (dropping_ > 0) {
      --dropping_;
    } else {
      for (int i = duplicate_ ? 2 : 1; i; --i) {
        wire_->frames[1 - side_].emplace_back(bytes.begin(), bytes.end());
      }
    }
    sent_.emplace_back(bytes.begin(), bytes.end());
    wire_->changed.notify_all();
    return static_cast<int>(bytes.size());
  }

  // Whether other machines count as heard on the LAN from now on.
  void SetOnLan(bool on_lan) { on_lan_ = on_lan; }
  bool OnLan(const Mac& machine) const override { return on_lan_; }

  // Every frame this side sent.
  std::vector<std::vector<uint8_t>> Sent() const {
    std::lock_guard lock(wire_->mutex);
    return sent_;
  }

  bool SetPort(uint16_t port) override {
    std::lock_guard lock(wire_->mutex);
    ports_.push_back(port);
    return true;
  }
  // Every port SetPort moved to.
  std::vector<uint16_t> Ports() const {
    std::lock_guard lock(wire_->mutex);
    return ports_;
  }

  void JoinSession(const KeyId& id, const Key& key) override {
    std::lock_guard lock(wire_->mutex);
    sessions_[id] = key;
  }
  void LeaveSession(const KeyId& id) override {
    std::lock_guard lock(wire_->mutex);
    sessions_.erase(id);
  }
  void Unanswered(const KeyId& id) override {
    std::lock_guard lock(wire_->mutex);
    unanswered_.push_back(id);
  }
  // The sessions a machine didn't answer in, as often as that happened.
  std::vector<KeyId> UnansweredIn() const {
    std::lock_guard lock(wire_->mutex);
    return unanswered_;
  }
  // The sessions XNet has this side in.
  std::map<KeyId, Key> Sessions() const {
    std::lock_guard lock(wire_->mutex);
    return sessions_;
  }

  void ListSession(const KeyId& id, const SessionListing& listing) override {
    std::lock_guard lock(wire_->mutex);
    listed_[id] = listing;
  }
  void UnlistSession(const KeyId& id) override {
    std::lock_guard lock(wire_->mutex);
    listed_.erase(id);
  }
  void SearchSessions(
      std::function<void(std::vector<std::vector<uint8_t>> details)> done)
      override {
    std::vector<std::vector<uint8_t>> found;
    {
      std::lock_guard lock(wire_->mutex);
      if (hold_searches_) {
        held_searches_.push_back(std::move(done));
        return;
      }
      found = listed_elsewhere_;
    }
    done(std::move(found));
  }
  // Searches beyond the LAN wait from now on until AnswerSearches().
  void HoldSearches() {
    std::lock_guard lock(wire_->mutex);
    hold_searches_ = true;
  }
  void AnswerSearches() {
    std::vector<std::function<void(std::vector<std::vector<uint8_t>>)>> held;
    std::vector<std::vector<uint8_t>> found;
    {
      std::lock_guard lock(wire_->mutex);
      hold_searches_ = false;
      held.swap(held_searches_);
      found = listed_elsewhere_;
    }
    for (auto& done : held) {
      done(found);
    }
  }
  // What this side lists beyond the LAN.
  std::map<KeyId, SessionListing> Listed() const {
    std::lock_guard lock(wire_->mutex);
    return listed_;
  }
  // What searches find beyond the LAN from now on.
  void ListElsewhere(std::vector<std::vector<uint8_t>> details) {
    std::lock_guard lock(wire_->mutex);
    listed_elsewhere_ = std::move(details);
  }

  // Delivers |frame| to this side as if it came over the wire.
  void Inject(std::vector<uint8_t> frame) {
    {
      std::lock_guard lock(wire_->mutex);
      wire_->frames[side_].push_back(std::move(frame));
    }
    wire_->changed.notify_all();
  }

  bool Receive(std::vector<uint8_t>& bytes, uint32_t timeout_ms) override {
    std::unique_lock lock(wire_->mutex);
    auto ready = [&] {
      return !healthy_ || woken_ || !wire_->frames[side_].empty();
    };
    if (stall_) {
      ++stalled_;
      wire_->changed.wait(lock, ready);
    } else {
      wire_->changed.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                              ready);
    }
    woken_ = false;
    if (!healthy_ || wire_->frames[side_].empty()) {
      return false;
    }
    bytes = std::move(wire_->frames[side_].front());
    wire_->frames[side_].pop_front();
    return true;
  }

 private:
  std::shared_ptr<Wire> wire_;
  unsigned side_;
  std::atomic<bool> healthy_{true};
  std::atomic<bool> duplicate_{false};
  std::atomic<bool> stall_{false};
  std::atomic<int> stalled_{0};
  std::atomic<int> held_{0};
  std::atomic<int> dropping_{0};
  std::atomic<bool> on_lan_{true};
  // Guarded by the wire's mutex.
  bool woken_ = false;
  bool hold_ = false;
  std::vector<std::vector<uint8_t>> sent_;
  std::vector<uint16_t> ports_;
  std::vector<KeyId> unanswered_;
  std::map<KeyId, Key> sessions_;
  std::map<KeyId, SessionListing> listed_;
  std::vector<std::vector<uint8_t>> listed_elsewhere_;
  bool hold_searches_ = false;
  std::vector<std::function<void(std::vector<std::vector<uint8_t>>)>>
      held_searches_;
};

struct Pair {
  std::shared_ptr<Wire> wire = std::make_shared<Wire>();
  KeyId id{1, 3, 5, 7, 9, 11, 13, 15};
  Key key{2, 4, 6, 8, 10, 12, 14, 16};
  ProtectionKeys broadcast;
  std::shared_ptr<TestTransport> transports[2];
  std::unique_ptr<XNet> a, b;

  Pair() {
    auto derived = DeriveBroadcast(key, [&](auto input, auto& digest) {
      digest = HmacSha1(key, {input});
      return true;
    });
    REQUIRE(derived);
    broadcast = *derived;
    a = Make(0, broadcast);
    b = Make(1, broadcast);
    REQUIRE(a->RegisterKey(id, key) == 0);
    REQUIRE(b->RegisterKey(id, key) == 0);
  }

  std::unique_ptr<XNet> Make(unsigned side, const ProtectionKeys& broadcast,
                             const Metadata& metadata = {}) {
    auto transport = std::make_shared<TestTransport>(wire, side);
    transports[side] = transport;
    AssociationConfig association;
    association.broadcast = broadcast;
    association.metadata = metadata;
    association.mtu = transport->mtu();
    // Documentation range addresses.
    return std::make_unique<XNet>(0xC0000201 + side, transport,
                                  std::move(association));
  }
};

inline bool WaitFor(const std::function<bool()>& condition) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!condition()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

}  // namespace xe::net::secure::test

#endif  // XENIA_NET_TESTING_TEST_LAN_H_
