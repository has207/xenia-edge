/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_UTIL_WAIT_FOR_RESULT_H_
#define XENIA_KERNEL_UTIL_WAIT_FOR_RESULT_H_

#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <utility>

#include "xenia/kernel/kernel_state.h"

namespace xe {
namespace kernel {
namespace util {

// Runs |start|, which gets what to call once with the result, on any thread,
// and waits for that. Nullopt when it's dropped instead, as when what would
// have called it goes away.
template <typename T>
std::optional<T> WaitForResult(
    KernelState* kernel_state,
    std::function<void(std::function<void(T)> finish)> start) {
  auto done = std::make_shared<std::promise<T>>();
  auto finished = done->get_future();
  start([done = std::move(done)](T result) {
    done->set_value(std::move(result));
  });
  // It may hold on to what would call it.
  start = nullptr;
  kernel_state->RunBlockingIo([&finished] { finished.wait(); },
                              GuestScheduler::BlockingCallClass::kConcurrent);
  try {
    return finished.get();
  } catch (const std::future_error&) {
    return std::nullopt;
  }
}

}  // namespace util
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_UTIL_WAIT_FOR_RESULT_H_
