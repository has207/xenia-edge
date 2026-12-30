/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_UTIL_CAMERA_REQUESTS_H_
#define XENIA_KERNEL_UTIL_CAMERA_REQUESTS_H_

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>

#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace util {

struct CameraMode {
  uint32_t width = 0;
  uint32_t height = 0;
  // In 100 ns units.
  uint32_t frame_interval = 0;

  bool operator==(const CameraMode&) const = default;
};

// The capture mode and the frame reads a title asked its camera for, until the
// guest routines they complete through have run.
class CameraRequests {
 public:
  static constexpr size_t kMaxReads = 12;

  struct Read {
    uint32_t routine_ptr;
    uint32_t context;
    uint32_t buffer_ptr;
    // In bytes, zero for rows without padding.
    uint32_t pitch;
  };
  struct Completion {
    uint32_t routine_ptr;
    uint32_t context;
    X_RESULT result;
    // Where the frame goes, zero without one.
    uint32_t buffer_ptr = 0;
    uint32_t pitch = 0;
  };
  // What the host camera should be doing. Without a mode it should be closed.
  struct Target {
    uint32_t generation;
    std::optional<CameraMode> mode;
  };

  // Pending until FinishMode, unless it's the current mode already or the
  // routine of another change still has to run. Another frame size cancels the
  // reads. A zero |routine_ptr| is for a caller that waits for FinishMode
  // itself.
  X_RESULT SetMode(const CameraMode& mode, uint32_t routine_ptr,
                   uint32_t context);
  // False if too many are queued.
  bool QueueRead(const Read& read);
  // Leaves no mode and cancels what's pending.
  void Stop();
  // Cancels what's pending. A mode that was set stays the target, for when the
  // camera is back.
  void Unplug();
  // For a request that has nothing to wait for.
  void Finish(uint32_t routine_ptr, uint32_t context);

  Target target() const;
  // The camera opened for the target of |generation|, or failed to, which
  // cancels the reads and a mode that was pending. Ignored if the target has
  // changed since.
  void FinishMode(uint32_t generation, X_RESULT result);

  // The next request to complete, if any. A read needs |take_frame| to return
  // true. Finished has to follow once the routine has returned.
  std::optional<Completion> Next(const std::function<bool()>& take_frame);
  void Finished();
  // False if canceled requests are still there after |timeout|.
  bool WaitUntilIdle(std::chrono::milliseconds timeout);

 private:
  struct ModeRequest {
    uint32_t routine_ptr;
    uint32_t context;
  };

  void CancelReads();
  void CancelPending(X_RESULT mode_result);

  mutable std::mutex mutex_;
  std::condition_variable idle_;
  Target target_ = {};
  bool mode_finished_ = false;
  std::optional<ModeRequest> mode_request_;
  std::deque<Read> reads_;
  std::deque<Completion> completions_;
  bool completing_ = false;
};

}  // namespace util
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_UTIL_CAMERA_REQUESTS_H_
