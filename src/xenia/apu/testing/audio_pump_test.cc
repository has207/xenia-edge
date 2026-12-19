/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/apu/audio_pump.h"

#include <algorithm>
#include <cstdint>
#include <deque>

#include "third_party/catch/include/catch.hpp"

namespace xe {
namespace apu {
namespace test {

namespace {

constexpr uint64_t kSecond = 1000000;
constexpr uint64_t kInterval = 5333;
constexpr uint32_t kQueueFrames = 8;
constexpr uint32_t kLeadFrames = 6;
constexpr double kFrameSamples = 256;

// Runs pumps against a host device that takes 10 ms of samples at a time, on
// a clock |drift_ppm| faster than ours.
class PumpSim {
 public:
  explicit PumpSim(double drift_ppm = 0)
      : device_period_us_(10000.0 / (1.0 + drift_ppm / 1000000.0)) {}

  // Pumps for |duration_us|, with a pump taking |stall_us| every
  // |stall_period_us|.
  void Run(uint64_t duration_us, uint64_t stall_us = 0,
           uint64_t stall_period_us = kSecond) {
    const uint64_t end_us = now_us_ + duration_us;
    uint64_t next_stall_us = now_us_ + stall_period_us;
    while (now_us_ < end_us) {
      now_us_ = std::max(now_us_, deadline_us_);
      RunDevice();
      const uint32_t queued = queued_frames();
      deadline_us_ = NextPumpDeadline(deadline_us_, now_us_, kInterval, queued,
                                      kLeadFrames);
      if (queued >= kQueueFrames) {
        ++skipped_pumps_;
        continue;
      }
      now_us_ += 1000;
      if (stall_us && now_us_ >= next_stall_us) {
        next_stall_us += stall_period_us;
        now_us_ += stall_us;
      }
      RunDevice();
      frames_.push_back(kFrameSamples);
    }
  }

  uint32_t queued_frames() const { return uint32_t(frames_.size()); }
  // Since the last call.
  double TakeGapMs() {
    const double gap_ms = gap_samples_ / 48.0;
    gap_samples_ = 0;
    return gap_ms;
  }
  uint32_t skipped_pumps() const { return skipped_pumps_; }

 private:
  void RunDevice() {
    for (; device_us_ <= double(now_us_); device_us_ += device_period_us_) {
      double wanted = 480;
      while (wanted > 0 && !frames_.empty()) {
        const double taken = std::min(wanted, frames_.front());
        wanted -= taken;
        frames_.front() -= taken;
        if (frames_.front() <= 0) {
          frames_.pop_front();
        }
      }
      gap_samples_ += wanted;
    }
  }

  const double device_period_us_;
  uint64_t now_us_ = 1000 * kSecond;
  uint64_t deadline_us_ = 0;
  double device_us_ = 1000.0 * kSecond + 3000;
  // Samples left in each queued frame.
  std::deque<double> frames_;
  double gap_samples_ = 0;
  uint32_t skipped_pumps_ = 0;
};

}  // namespace

TEST_CASE("AUDIO_PUMP_FILLS_LEAD_AT_START", "[audio_pump]") {
  PumpSim sim;
  sim.Run(kSecond / 20);
  REQUIRE(sim.queued_frames() >= kLeadFrames - 2);
}

TEST_CASE("AUDIO_PUMP_FOLLOWS_DEVICE_CLOCK", "[audio_pump]") {
  const double drift_ppm = GENERATE(-300.0, 0.0, 100.0, 300.0);
  CAPTURE(drift_ppm);
  PumpSim sim(drift_ppm);
  sim.Run(kSecond);
  sim.TakeGapMs();
  sim.Run(600 * kSecond);
  REQUIRE(sim.TakeGapMs() == 0);
  REQUIRE(sim.skipped_pumps() == 0);
}

TEST_CASE("AUDIO_PUMP_ABSORBS_SHORT_STALLS", "[audio_pump]") {
  PumpSim sim;
  sim.Run(kSecond);
  sim.TakeGapMs();
  sim.Run(60 * kSecond, 15000);
  REQUIRE(sim.TakeGapMs() == 0);
}

TEST_CASE("AUDIO_PUMP_REFILLS_LEAD_AFTER_LONG_STALL", "[audio_pump]") {
  PumpSim sim;
  sim.Run(kSecond);
  // Longer than the queue, so this one is heard.
  sim.Run(2 * kSecond, 100000, kSecond);
  REQUIRE(sim.TakeGapMs() > 0);
  sim.Run(60 * kSecond, 15000);
  REQUIRE(sim.TakeGapMs() == 0);
}

}  // namespace test
}  // namespace apu
}  // namespace xe
