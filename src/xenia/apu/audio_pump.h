/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APU_AUDIO_PUMP_H_
#define XENIA_APU_AUDIO_PUMP_H_

#include <algorithm>
#include <cstdint>

namespace xe {
namespace apu {

// Returns when a client's next pump is due, given the one due at |deadline_us|
// is running at |now_us| with |queued_frames| left in the host queue. Keeps
// |lead_frames| in the queue for late pumps to eat into.
inline uint64_t NextPumpDeadline(uint64_t deadline_us, uint64_t now_us,
                                 uint64_t interval_us, uint32_t queued_frames,
                                 uint32_t lead_frames) {
  // Pumps missed in a stall run back to back to refill the queue, as on the
  // console. Those beyond the lead are lost.
  const uint64_t lead_us = interval_us * lead_frames;
  if (now_us > lead_us) {
    deadline_us = std::max(deadline_us, now_us - lead_us);
  }
  // The host's audio clock drifts from ours. Follow it by running up to 1%
  // faster or slower.
  const int64_t error = int64_t(queued_frames) - int64_t(lead_frames);
  return deadline_us + interval_us +
         int64_t(interval_us) * error / (int64_t(lead_frames) * 100);
}

}  // namespace apu
}  // namespace xe

#endif  // XENIA_APU_AUDIO_PUMP_H_
