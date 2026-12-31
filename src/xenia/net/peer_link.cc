/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/peer_link.h"

#include <algorithm>
#include <array>
#include <utility>

namespace xe::net {
namespace {

using namespace std::chrono_literals;

// Leads every packet. Numbers are big endian.
enum Type : uint8_t {
  // Sent once: position, data.
  kPlain,
  // Position, sequence, the low bits of the transmission, data.
  kConfirmed,
  kConfirmedAgain,
  // The highest sequence that arrived, a Window's |before| and the last
  // transmission that arrived.
  kConfirmation,
};
constexpr size_t kPlainHeaderSize = 5;
constexpr size_t kConfirmedHeaderSize = 11;
constexpr size_t kConfirmationSize = 11;

// XNet's replay check turns away packets this far behind the newest.
constexpr uint32_t kMaxBehind = 32;
constexpr auto kGiveUpAfter = 6s;
// How far ahead of the newest a packet may be, as in XNet's replay check.
constexpr uint32_t kMaxAhead = 4096;
// How long a packet goes unconfirmed before it's sent again.
constexpr std::chrono::nanoseconds kFirstRetry = 250ms;
constexpr std::chrono::nanoseconds kMinRetry = 100ms, kMaxRetry = 3s;
// Each retry doubles the wait for the next up to this.
constexpr std::chrono::nanoseconds kMaxBackoff = 1s;
// Confirmations go out this far apart unless a packet is missing.
constexpr auto kConfirmationGap = 50ms;
// The most one waits, as links are ticked every 20 ms.
constexpr auto kMaxConfirmationWait = kConfirmationGap + 20ms;
// How long packets wait for a missing one before them.
constexpr auto kOrderWait = 500ms;

void Write(std::span<uint8_t> bytes, uint32_t value) {
  for (size_t i = bytes.size(); i--; value >>= 8) {
    bytes[i] = uint8_t(value);
  }
}

uint32_t Read(std::span<const uint8_t> bytes) {
  uint32_t value = 0;
  for (uint8_t byte : bytes) {
    value = value << 8 | byte;
  }
  return value;
}

// Whether a window with |highest| and |before| has |sequence|.
bool Contains(uint32_t highest, uint32_t before, uint32_t sequence) {
  if (sequence >= highest) {
    return sequence == highest;
  }
  const uint32_t behind = highest - sequence;
  return behind <= 32 && (before >> (behind - 1) & 1);
}

}  // namespace

PeerLink::PeerLink(bool ordered, Handlers handlers)
    : ordered_(ordered), handlers_(std::move(handlers)), retry_(kFirstRetry) {}

bool PeerLink::Send(std::span<const uint8_t> data, bool confirm, Time now) {
  std::lock_guard lock(send_mutex_);
  std::vector<uint8_t> packet(confirm ? kConfirmedHeaderSize
                                      : kPlainHeaderSize);
  packet.insert(packet.end(), data.begin(), data.end());
  Write(std::span(packet).subspan(1, 4), ++position_);
  if (!confirm) {
    packet[0] = kPlain;
    return handlers_.transmit(packet);
  }
  // Before this one so it arrives first once the connection is back.
  Retry(now);
  packet[0] = kConfirmed;
  Write(std::span(packet).subspan(5, 4), ++sequence_);
  unconfirmed_.push_back(
      {sequence_, position_, 0, now, now, std::move(packet)});
  const bool sent = Transmit(unconfirmed_.back(), now);
  unconfirmed_.back().packet[0] = kConfirmedAgain;
  return sent;
}

bool PeerLink::Arrived(std::span<const uint8_t> packet, Time now) {
  if (packet.empty()) {
    return false;
  }
  const uint8_t type = packet[0];
  if (type == kConfirmation) {
    if (packet.size() == kConfirmationSize) {
      std::lock_guard lock(send_mutex_);
      Confirmed(Read(packet.subspan(1, 4)), Read(packet.subspan(5, 4)),
                uint16_t(Read(packet.subspan(9, 2))), now);
    }
    return false;
  }
  const size_t header_size =
      type == kPlain ? kPlainHeaderSize : kConfirmedHeaderSize;
  if (type > kConfirmation || packet.size() < header_size) {
    return false;
  }
  const uint32_t position = Read(packet.subspan(1, 4));
  const uint32_t sequence = type == kPlain ? 0 : Read(packet.subspan(5, 4));
  const auto data = packet.subspan(header_size);
  std::lock_guard lock(receive_mutex_);
  if (!positions_.Plausible(position) ||
      (type != kPlain && !sequences_.Plausible(sequence))) {
    return false;
  }
  bool first = Record(position, type == kConfirmedAgain);
  if (type != kPlain) {
    const bool missing = sequence > sequences_.highest + 1;
    first = sequences_.Add(sequence);
    confirmation_due_ = true;
    transmission_ = uint16_t(Read(packet.subspan(9, 2)));
    if (missing || now - last_confirmation_ >= kConfirmationGap) {
      Confirm(now);
    }
  }
  // Nothing before these gets sent again, and XNet turns them away once it gets
  // newer ones.
  const auto old =
      std::find_if(held_.rbegin(), held_.rend(), [&](const auto& held) {
        return positions_.highest - held.second.position >= kMaxBehind;
      });
  if (old != held_.rend()) {
    Release(old->first);
  }
  if (first) {
    if (type != kPlain && ordered_) {
      DeliverInOrder(sequence, position, data, now);
    } else {
      handlers_.deliver(data);
    }
  }
  return confirmation_due_ || !held_.empty();
}

bool PeerLink::Tick(Time now) {
  bool pending;
  {
    std::lock_guard lock(send_mutex_);
    Retry(now);
    pending = !unconfirmed_.empty();
  }
  std::lock_guard lock(receive_mutex_);
  if (confirmation_due_ && now - last_confirmation_ >= kConfirmationGap) {
    Confirm(now);
  }
  const auto waited =
      std::find_if(held_.rbegin(), held_.rend(), [&](const auto& held) {
        return now - held.second.arrived >= kOrderWait;
      });
  if (waited != held_.rend()) {
    Release(waited->first);
  }
  return pending || confirmation_due_ || !held_.empty();
}

PeerLink::Losses PeerLink::TakeLosses() {
  std::lock_guard lock(receive_mutex_);
  return std::exchange(losses_, {});
}

bool PeerLink::Transmit(Unconfirmed& packet, Time now) {
  packet.transmission = ++transmissions_;
  packet.last_sent = now;
  sent_times_[transmissions_ % sent_times_.size()] = now;
  Write(std::span(packet.packet).subspan(9, 2), uint32_t(transmissions_));
  return handlers_.transmit(packet.packet);
}

void PeerLink::DropOld(Time now) {
  while (!unconfirmed_.empty() &&
         (position_ - unconfirmed_.front().position >= kMaxBehind ||
          now - unconfirmed_.front().first_sent >= kGiveUpAfter)) {
    unconfirmed_.pop_front();
  }
}

void PeerLink::Retry(Time now) {
  DropOld(now);
  if (!unconfirmed_.empty() &&
      now - std::max(unconfirmed_.front().last_sent, last_retry_) >= retry_) {
    Transmit(unconfirmed_.front(), now);
    last_retry_ = now;
    retry_ = std::max(retry_, std::min(2 * retry_, kMaxBackoff));
  }
}

void PeerLink::Confirmed(uint32_t highest, uint32_t before,
                         uint16_t transmission, Time now) {
  const uint16_t since = uint16_t(transmissions_ - transmission);
  if (since >= transmissions_) {
    return;
  }
  const uint64_t arrived = transmissions_ - since;
  if (since < sent_times_.size()) {
    Measure(now - sent_times_[arrived % sent_times_.size()]);
  }
  std::erase_if(unconfirmed_, [&](const Unconfirmed& packet) {
    return Contains(highest, before, packet.sequence);
  });
  DropOld(now);
  // Those last sent before one that arrived got lost. Only the first time is
  // each sent again right away, whatever a peer claims.
  for (Unconfirmed& packet : unconfirmed_) {
    if (packet.transmission < arrived &&
        (packet.last_sent == packet.first_sent ||
         now - packet.last_sent >= kMinRetry)) {
      Transmit(packet, now);
    }
  }
}

// As TCP does, RFC 6298.
void PeerLink::Measure(std::chrono::nanoseconds round_trip) {
  if (round_trip_ == 0ns) {
    round_trip_ = round_trip;
    variation_ = round_trip / 2;
  } else {
    variation_ =
        (3 * variation_ + std::chrono::abs(round_trip_ - round_trip)) / 4;
    round_trip_ = (7 * round_trip_ + round_trip) / 8;
  }
  retry_ = std::clamp(round_trip_ + 4 * variation_ + kMaxConfirmationWait,
                      kMinRetry, kMaxRetry);
}

bool PeerLink::Window::Plausible(uint32_t number) const {
  return number && (number <= highest || number - highest <= kMaxAhead);
}

bool PeerLink::Window::Add(uint32_t number) {
  if (number > highest) {
    const uint32_t advance = number - highest;
    before = (advance < 32 ? before << advance : 0) |
             (advance <= 32 ? uint32_t(1) << (advance - 1) : 0);
    highest = number;
    return true;
  }
  if (Contains(highest, before, number)) {
    return false;
  }
  const uint32_t behind = highest - number;
  if (behind <= 32) {
    before |= uint32_t(1) << (behind - 1);
  }
  return true;
}

bool PeerLink::Record(uint32_t position, bool again) {
  const uint32_t highest = positions_.highest;
  if (!positions_.Add(position)) {
    return false;
  }
  if (position > highest) {
    const uint32_t lost = position - highest - 1 + (again ? 1 : 0);
    lost_run_ += lost;
    losses_.packets += position - highest;
    losses_.lost += lost;
    losses_.longest = std::max(losses_.longest, lost_run_);
    if (!again) {
      lost_run_ = 0;
    }
  }
  if (again) {
    ++losses_.recovered;
  } else if (position < highest && losses_.lost) {
    // Only late.
    --losses_.lost;
  }
  return true;
}

void PeerLink::Confirm(Time now) {
  std::array<uint8_t, kConfirmationSize> packet{kConfirmation};
  const auto fields = std::span(packet);
  Write(fields.subspan(1, 4), sequences_.highest);
  Write(fields.subspan(5, 4), sequences_.before);
  Write(fields.subspan(9, 2), transmission_);
  handlers_.transmit(packet);
  confirmation_due_ = false;
  last_confirmation_ = now;
}

void PeerLink::DeliverInOrder(uint32_t sequence, uint32_t position,
                              std::span<const uint8_t> data, Time now) {
  if (sequence > next_) {
    held_.insert({sequence, {position, now, {data.begin(), data.end()}}});
    return;
  }
  handlers_.deliver(data);
  if (sequence == next_) {
    Release(sequence);
  }
}

void PeerLink::Release(uint32_t sequence) {
  next_ = sequence + 1;
  while (!held_.empty() && held_.begin()->first <= next_) {
    if (held_.begin()->first == next_) {
      ++next_;
    }
    handlers_.deliver(held_.begin()->second.data);
    held_.erase(held_.begin());
  }
}

}  // namespace xe::net
