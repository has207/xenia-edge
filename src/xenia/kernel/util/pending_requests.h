/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_UTIL_PENDING_REQUESTS_H_
#define XENIA_KERNEL_UTIL_PENDING_REQUESTS_H_

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>

#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace util {

// The overlapped requests that wait for something outside the guest. Titles
// can cancel those and reuse their memory before the answer comes.
class PendingRequests {
 public:
  using Id = uint64_t;

  // Adds one made by |thread|, in place of any other on |overlapped|.
  Id Add(uint32_t overlapped, X_HANDLE thread) {
    std::lock_guard lock(mutex_);
    requests_.insert_or_assign(overlapped, Request{++last_id_, thread});
    return last_id_;
  }

  // Takes out |id| for its answer to be written. False when it was canceled or
  // replaced, so its memory isn't its own anymore.
  bool Claim(uint32_t overlapped, Id id) {
    std::lock_guard lock(mutex_);
    const auto found = requests_.find(overlapped);
    if (found == requests_.end() || found->second.id != id) {
      return false;
    }
    requests_.erase(found);
    return true;
  }

  // Takes out the one on |overlapped| and returns the thread that made it.
  // Nullopt when there's none or its answer is already being written.
  std::optional<X_HANDLE> Cancel(uint32_t overlapped) {
    std::lock_guard lock(mutex_);
    const auto found = requests_.find(overlapped);
    if (found == requests_.end()) {
      return std::nullopt;
    }
    const X_HANDLE thread = found->second.thread;
    requests_.erase(found);
    return thread;
  }

 private:
  struct Request {
    Id id;
    X_HANDLE thread;
  };

  std::mutex mutex_;
  std::map<uint32_t, Request> requests_;
  Id last_id_ = 0;
};

}  // namespace util
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_UTIL_PENDING_REQUESTS_H_
