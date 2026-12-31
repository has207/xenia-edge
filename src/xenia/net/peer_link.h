/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_PEER_LINK_H_
#define XENIA_NET_PEER_LINK_H_

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <vector>

namespace xe::net {

// One end of a connection to a peer that may lose packets. Those sent to be
// confirmed are sent again until the other end confirms them. Each packet is
// delivered once, as soon as it arrives unless the link keeps them in order.
// Thread safe.
class PeerLink {
 public:
  using Time = std::chrono::steady_clock::time_point;

  struct Handlers {
    // Puts a packet on the wire, false when it didn't get there.
    std::function<bool(std::span<const uint8_t> packet)> transmit;
    // Called under a lock that Arrived, Tick and TakeLosses take.
    std::function<void(std::span<const uint8_t> data)> deliver;
  };

  // Of the packets the peer sent since the last TakeLosses.
  struct Losses {
    uint32_t packets = 0;
    uint32_t lost = 0;
    // The most lost one after the other.
    uint32_t longest = 0;
    // Lost ones that arrived when they were sent again.
    uint32_t recovered = 0;
  };

  // With |ordered|, packets sent to be confirmed wait a moment for those
  // before them that are missing.
  PeerLink(bool ordered, Handlers handlers);

  // False when it didn't get on the wire. With |confirm| it's still sent again.
  bool Send(std::span<const uint8_t> data, bool confirm, Time now);
  // Whether Tick will have something to do.
  bool Arrived(std::span<const uint8_t> packet, Time now);
  // Does what is due by |now|. False when nothing will be until a Send with
  // |confirm| or an Arrived that returns true.
  bool Tick(Time now);
  Losses TakeLosses();

 private:
  struct Unconfirmed {
    uint32_t sequence, position;
    // What transmissions_ was when this was last sent.
    uint64_t transmission;
    Time first_sent, last_sent;
    std::vector<uint8_t> packet;
  };
  // The numbers that arrived.
  struct Window {
    // Whether |number| is one that the peer may have got to.
    bool Plausible(uint32_t number) const;
    // False for one that arrived before, unless it's too old to tell.
    bool Add(uint32_t number);

    uint32_t highest = 0;
    // Bit n is for the number n + 1 before |highest|.
    uint32_t before = 0;
  };
  struct Held {
    uint32_t position;
    Time arrived;
    std::vector<uint8_t> data;
  };

  // Under send_mutex_.
  bool Transmit(Unconfirmed& packet, Time now);
  // Drops those that would no longer be of use.
  void DropOld(Time now);
  // Sends the oldest again when it went unconfirmed too long. What confirms it
  // tells which others are missing.
  void Retry(Time now);
  // |transmission| is the last that arrived.
  void Confirmed(uint32_t highest, uint32_t before, uint16_t transmission,
                 Time now);
  void Measure(std::chrono::nanoseconds round_trip);

  // Under receive_mutex_.
  // False for a copy of one that arrived before.
  bool Record(uint32_t position, bool again);
  void Confirm(Time now);
  void DeliverInOrder(uint32_t sequence, uint32_t position,
                      std::span<const uint8_t> data, Time now);
  // Delivers those held up to |sequence| and any that follow without a gap.
  void Release(uint32_t sequence);

  const bool ordered_;
  const Handlers handlers_;

  std::mutex send_mutex_;
  // Counts the packets sent to be confirmed.
  uint32_t sequence_ = 0;
  // Counts every packet.
  uint32_t position_ = 0;
  // Counts how often any was sent to be confirmed, again or not.
  uint64_t transmissions_ = 0;
  // Oldest first.
  std::deque<Unconfirmed> unconfirmed_;
  // When the last transmissions were sent, by the low bits of their number.
  std::array<Time, 256> sent_times_{};
  std::chrono::nanoseconds round_trip_{0}, variation_{0};
  std::chrono::nanoseconds retry_;
  Time last_retry_;

  std::mutex receive_mutex_;
  Window sequences_, positions_;
  // How many packets were lost in a row up to the newest.
  uint32_t lost_run_ = 0;
  bool confirmation_due_ = false;
  // The low bits of the last that arrived.
  uint16_t transmission_ = 0;
  Time last_confirmation_;
  // The next sequence to deliver in order.
  uint32_t next_ = 1;
  std::map<uint32_t, Held> held_;
  Losses losses_;
};

}  // namespace xe::net

#endif  // XENIA_NET_PEER_LINK_H_
