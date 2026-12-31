/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "xenia/net/peer_link.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::test {
namespace {

using namespace std::chrono_literals;
using std::chrono::milliseconds;

// Two links on a clock of their own.
struct Line {
  explicit Line(bool ordered = false) {
    for (int side = 0; side < 2; ++side) {
      links[side] = std::make_unique<PeerLink>(
          ordered,
          PeerLink::Handlers{
              [this, side](std::span<const uint8_t> packet) {
                ++transmitted[side];
                if (!cut[side]) {
                  wire.insert({now + delay,
                               {1 - side, {packet.begin(), packet.end()}}});
                }
                return !cut[side];
              },
              [this, side](std::span<const uint8_t> data) {
                delivered[side].emplace_back(data.begin(), data.end());
              }});
    }
  }

  // Sends from side 0.
  bool Send(const std::string& text, bool confirm = true) {
    return links[0]->Send(
        {reinterpret_cast<const uint8_t*>(text.data()), text.size()}, confirm,
        now);
  }
  void Lose(const std::string& text, bool confirm = true) {
    cut[0] = true;
    Send(text, confirm);
    cut[0] = false;
  }

  void Run(milliseconds time) {
    for (const auto end = now + time; now < end;) {
      now += 1ms;
      while (!wire.empty() && wire.begin()->first <= now) {
        const auto [side, packet] = std::move(wire.begin()->second);
        wire.erase(wire.begin());
        links[side]->Arrived(packet, now);
      }
      if (now.time_since_epoch() % 20ms == 0ms) {
        for (auto& link : links) {
          link->Tick(now);
        }
      }
    }
  }

  const std::vector<std::string>& arrived() const { return delivered[1]; }

  PeerLink::Time now{1h};
  milliseconds delay{40};
  // Whether what each side sends gets lost.
  bool cut[2] = {};
  int transmitted[2] = {};
  std::multimap<PeerLink::Time, std::pair<int, std::vector<uint8_t>>> wire;
  std::vector<std::string> delivered[2];
  std::unique_ptr<PeerLink> links[2];
};

using Texts = std::vector<std::string>;

// A player's input as a turn-based title sends it. Each packet repeats the
// last four batches and the other side only takes the batch it's at, so it's
// stuck once four in a row are missing.
struct Turn {
  explicit Turn(Line& line) : line(line) {}

  void Send() {
    ++sent;
    std::string packet;
    for (int batch = std::max(1, sent - 3); batch <= sent; ++batch) {
      packet.push_back(char(batch));
    }
    line.Send(packet);
  }

  // The last batch the other side got to.
  int Reached() const {
    int reached = 0;
    for (const std::string& packet : line.arrived()) {
      for (char batch : packet) {
        if (batch == reached + 1) {
          ++reached;
        }
      }
    }
    return reached;
  }

  Line& line;
  int sent = 0;
};

TEST_CASE("Links deliver what a dropout lost", "[peer_link]") {
  Line line;
  Turn turn(line);
  for (int batch = 0; batch < 30; ++batch) {
    // Loses five in a row.
    line.cut[0] = line.cut[1] = batch >= 10 && batch < 15;
    turn.Send();
    line.Run(200ms);
  }
  line.Run(1s);
  CHECK(turn.Reached() == 30);
}

TEST_CASE("Ordered links deliver what a dropout lost before what follows",
          "[peer_link]") {
  // The turn ends as the connection comes back, with its last packets sent one
  // right after the other.
  const auto play = [](bool ordered) {
    Line line(ordered);
    Turn turn(line);
    for (int batch = 0; batch < 10; ++batch) {
      turn.Send();
      line.Run(200ms);
    }
    line.cut[0] = line.cut[1] = true;
    for (int batch = 0; batch < 5; ++batch) {
      turn.Send();
      line.Run(200ms);
    }
    line.cut[0] = line.cut[1] = false;
    for (int batch = 0; batch < 4; ++batch) {
      turn.Send();
      line.Run(16ms);
    }
    line.Run(3s);
    return turn.Reached();
  };
  CHECK(play(true) == 19);
  // The last four overtook what was sent again.
  CHECK(play(false) == 15);
}

TEST_CASE("Links deliver each packet once and right away", "[peer_link]") {
  Line line;
  line.Send("1");
  line.Lose("2");
  line.Send("3");
  line.Run(40ms);
  CHECK(line.arrived() == Texts{"1", "3"});
  // The confirmation of the third tells that the second is missing.
  line.Run(80ms);
  CHECK(line.arrived() == Texts{"1", "3", "2"});

  // Without confirmations it's sent again but delivered once.
  line.cut[1] = true;
  line.Send("4");
  const int transmitted = line.transmitted[0];
  line.Run(1s);
  CHECK(line.transmitted[0] > transmitted);
  line.cut[1] = false;
  line.Run(1s);
  CHECK(line.arrived() == Texts{"1", "3", "2", "4"});

  // Nothing is sent once all are confirmed.
  const int quiet = line.transmitted[0] + line.transmitted[1];
  line.Run(5s);
  CHECK(line.transmitted[0] + line.transmitted[1] == quiet);
  CHECK_FALSE(line.links[0]->Tick(line.now));
  CHECK_FALSE(line.links[1]->Tick(line.now));
}

TEST_CASE("Links send little more than what gets lost again", "[peer_link]") {
  Line line;
  // One in a hundred gets lost, and the odd confirmation.
  for (int i = 1; i <= 2000; ++i) {
    line.cut[0] = i % 100 == 0;
    line.cut[1] = i % 70 < 4;
    line.Send("x");
    line.Run(16ms);
  }
  line.cut[0] = line.cut[1] = false;
  line.Run(1s);
  CHECK(line.arrived().size() == 2000);
  CHECK(line.transmitted[0] < 2400);
  // Confirmations wait for each other.
  CHECK(line.transmitted[1] < 1000);
}

TEST_CASE("Links give up on packets too old to deliver", "[peer_link]") {
  Line line;
  // The other end turns away what's 32 packets behind, whatever they are.
  line.cut[0] = true;
  line.Send("old");
  line.Send("newer");
  for (int i = 0; i < 31; ++i) {
    line.Send("voice", false);
  }
  line.cut[0] = false;
  line.Run(1s);
  CHECK(line.arrived() == Texts{"newer"});

  line.cut[0] = true;
  line.Send("late");
  line.Run(6s);
  line.cut[0] = false;
  CHECK_FALSE(line.links[0]->Tick(line.now));
  line.Run(1s);
  CHECK(line.arrived() == Texts{"newer"});
}

TEST_CASE("Packets that aren't confirmed neither wait nor are waited for",
          "[peer_link]") {
  Line line(true);
  line.Lose("lost voice", false);
  line.Send("1");
  line.Run(40ms);
  CHECK(line.arrived() == Texts{"1"});
  line.Lose("2");
  line.Send("3");
  line.Send("voice", false);
  line.Run(40ms);
  CHECK(line.arrived() == Texts{"1", "voice"});
  line.Run(80ms);
  CHECK(line.arrived() == Texts{"1", "voice", "2", "3"});
  line.Run(2s);
  CHECK(line.arrived().size() == 4);
}

TEST_CASE("Ordered links wait half a second at most", "[peer_link]") {
  Line line(true);
  line.Send("1");
  line.Run(100ms);
  // Given up on, so it never comes.
  line.Lose("2");
  for (int i = 0; i < 32; ++i) {
    line.Lose("voice", false);
  }
  line.Send("3");
  line.Run(300ms);
  line.Send("4");
  line.Run(200ms);
  CHECK(line.arrived() == Texts{"1"});
  line.Run(80ms);
  CHECK(line.arrived() == Texts{"1", "3", "4"});
  line.Send("5");
  line.Run(40ms);
  CHECK(line.arrived() == Texts{"1", "3", "4", "5"});
}

TEST_CASE("Links count what got lost", "[peer_link]") {
  Line line;
  for (int i = 0; i < 10; ++i) {
    line.Send("x");
    line.Run(50ms);
  }
  auto losses = line.links[1]->TakeLosses();
  CHECK(losses.packets == 10);
  CHECK(losses.lost == 0);

  for (int i = 0; i < 3; ++i) {
    line.Lose("x");
  }
  line.Send("x");
  line.Run(500ms);
  // Sent again before anything follows it.
  line.Lose("x");
  line.Run(1s);
  line.Lose("voice", false);
  line.Send("voice", false);
  line.Run(1s);
  losses = line.links[1]->TakeLosses();
  CHECK(losses.packets == 7);
  CHECK(losses.lost == 5);
  CHECK(losses.longest == 3);
  CHECK(losses.recovered == 4);
  CHECK(line.links[1]->TakeLosses().packets == 0);
}

TEST_CASE("Links learn how long confirmations take", "[peer_link]") {
  for (const milliseconds gap : {200ms, 16ms}) {
    Line line;
    const auto play = [&] {
      const int transmitted = line.transmitted[0];
      for (int i = 0; i < 200; ++i) {
        line.Send("x");
        line.Run(gap);
      }
      return line.transmitted[0] - transmitted;
    };
    play();
    for (const milliseconds delay : {300ms, 600ms}) {
      line.delay = delay;
      play();
      CHECK(play() < 210);
    }
  }
}

TEST_CASE("Links send little while nothing gets through", "[peer_link]") {
  for (const milliseconds gap : {200ms, 16ms}) {
    Line line;
    const auto play = [&](milliseconds time) {
      int sent = 0;
      for (const auto end = line.now + time; line.now < end; ++sent) {
        line.Send("x");
        line.Run(gap);
      }
      return sent;
    };
    play(5s);
    // Everything arrives but no confirmation comes back, then nothing arrives.
    for (const bool all : {false, true}) {
      line.cut[0] = all;
      line.cut[1] = true;
      const int transmitted = line.transmitted[0];
      const int sent = play(10s);
      CHECK(line.transmitted[0] - transmitted < sent + 25);
    }
  }
}

TEST_CASE("Links send little for confirmations that lie", "[peer_link]") {
  Line line;
  line.cut[0] = true;
  for (int i = 0; i < 31; ++i) {
    line.Send("x");
  }
  // Each says that only the last transmission arrived.
  const int transmitted = line.transmitted[0];
  for (int i = 0; i < 1000; ++i) {
    line.now += 1ms;
    const uint16_t last = uint16_t(line.transmitted[0]);
    line.links[0]->Arrived(
        std::vector<uint8_t>{3, 0, 0, 0, 0, 0, 0, 0, 0, uint8_t(last >> 8),
                             uint8_t(last)},
        line.now);
  }
  CHECK(line.transmitted[0] - transmitted <= 31 * 11);
}

TEST_CASE("Links go on after a number far ahead", "[peer_link]") {
  // The position alone, the sequence alone and both, as far as they go.
  const std::vector<std::vector<uint8_t>> packets{
      {0, 0xFF, 0xFF, 0xFF, 0xFF, 'x'},
      {1, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 2, 0, 0, 'x'},
      {1, 0, 0, 0, 2, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 'x'},
      {2, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 'x'}};
  for (const bool ordered : {false, true}) {
    for (const auto& packet : packets) {
      Line line(ordered);
      Texts expected{"1"};
      line.Send("1");
      line.Run(100ms);
      line.links[1]->Arrived(packet, line.now);
      line.Run(1s);
      const int transmitted = line.transmitted[0];
      for (int i = 0; i < 40; ++i) {
        expected.push_back("y");
        line.Send("y");
        line.Run(100ms);
      }
      CHECK(line.arrived() == expected);
      CHECK(line.transmitted[0] - transmitted == 40);
      CHECK(line.links[1]->TakeLosses().lost == 0);
    }
  }
}

TEST_CASE("Ordered links wait no longer than packets are sent again",
          "[peer_link]") {
  for (const bool confirm : {false, true}) {
    Line line(true);
    line.Send("1");
    line.Run(100ms);
    line.cut[1] = true;
    line.Lose("2");
    line.Send("3");
    // XNet turns away what's 32 packets behind, so "3" goes before the last.
    for (int i = 0; i < 32; ++i) {
      line.Send(i < 31 ? "x" : "last", confirm);
    }
    line.Run(40ms);
    Texts expected(34, "x");
    expected[0] = "1";
    expected[confirm ? 1 : 32] = "3";
    expected[33] = "last";
    CHECK(line.arrived() == expected);
  }
}

TEST_CASE("Links tell when a packet didn't get on the wire", "[peer_link]") {
  Line line;
  for (const bool confirm : {false, true}) {
    CHECK(line.Send("1", confirm));
    line.cut[0] = true;
    CHECK_FALSE(line.Send("2", confirm));
    line.cut[0] = false;
  }
  line.Run(1s);
  CHECK(line.arrived() == Texts{"1", "1", "2"});
}

TEST_CASE("Links need no tick for packets that aren't confirmed",
          "[peer_link]") {
  std::vector<uint8_t> packet;
  const auto transmit = [&](std::span<const uint8_t> data) {
    packet.assign(data.begin(), data.end());
    return true;
  };
  PeerLink a(false, {transmit, [](auto) {}}), b(false, {transmit, [](auto) {}});
  const PeerLink::Time now{1s};
  const std::array<uint8_t, 1> data{'x'};
  a.Send(data, false, now);
  CHECK_FALSE(b.Arrived(packet, now));
  // The first is confirmed right away, the next with those after it.
  a.Send(data, true, now);
  CHECK_FALSE(b.Arrived(packet, now));
  a.Send(data, true, now);
  CHECK(b.Arrived(packet, now));
}

TEST_CASE("Links ignore packets that make no sense", "[peer_link]") {
  Line line;
  line.Send("1");
  line.Run(40ms);
  const std::vector<std::vector<uint8_t>> packets{
      {},
      {0, 0, 0, 0},
      // Cut short.
      {1, 0, 0, 0, 2, 0, 0, 0, 2, 0},
      // Numbers start at one.
      {0, 0, 0, 0, 0, 'x'},
      {1, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 'x'},
      {1, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 'x'},
      // An unknown type.
      {9, 0, 0, 0, 2, 0, 0, 0, 2, 0, 0, 'x'},
      // Half a confirmation, and one of what was never sent.
      {3, 0, 0, 0, 9, 0xFF},
      {3, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};
  for (const auto& packet : packets) {
    for (auto& link : line.links) {
      link->Arrived(packet, line.now);
    }
  }
  CHECK(line.arrived() == Texts{"1"});
  CHECK(line.delivered[0].empty());
}

}  // namespace
}  // namespace xe::net::test
