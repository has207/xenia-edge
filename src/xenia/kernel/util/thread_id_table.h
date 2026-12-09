/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_UTIL_THREAD_ID_TABLE_H_
#define XENIA_KERNEL_UTIL_THREAD_ID_TABLE_H_

#include <cstdint>
#include <vector>

#include "xenia/base/assert.h"

namespace xe {
namespace kernel {
namespace util {

// Thread IDs are slots of 4 under a per-table high byte, and a freed slot is
// the next one handed out.
class ThreadIdTable {
 public:
  explicit ThreadIdTable(uint8_t high_byte) : high_byte_(high_byte) {}

  uint8_t high_byte() const { return high_byte_; }

  uint32_t Allocate() {
    if (free_slot_ == next_free_.size()) {
      next_free_.push_back(free_slot_ + 1);
    }
    const uint32_t slot = free_slot_;
    free_slot_ = next_free_[slot];
    return (uint32_t(high_byte_) << 24) | (slot << 2);
  }

  void Release(uint32_t thread_id) {
    const uint32_t slot = (thread_id & 0xFFFFFF) >> 2;
    assert_true(thread_id >> 24 == high_byte_ && slot < next_free_.size());
    next_free_[slot] = free_slot_;
    free_slot_ = slot;
  }

 private:
  uint8_t high_byte_;
  // For each free slot, the free slot after it.
  std::vector<uint32_t> next_free_;
  uint32_t free_slot_ = 0;
};

}  // namespace util
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_UTIL_THREAD_ID_TABLE_H_
