/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XAM_TASK_H_
#define XENIA_KERNEL_XAM_XAM_TASK_H_

#include <array>
#include <memory>
#include <mutex>

#include "xenia/kernel/xthread.h"

namespace xe {
namespace kernel {

class KernelState;

namespace xam {

// XAM's worker pool, which runs the tasks that don't get a thread of their own.
class TaskPool {
 public:
  explicit TaskPool(KernelState* kernel_state);
  ~TaskPool();

  // Starts the workers, which XAM has waiting before a title runs.
  bool Start();
  // Queues |callback| to run with |message| on a worker.
  bool Queue(uint32_t callback, uint32_t message);

 private:
  static constexpr size_t kWorkerCount = 6;

  struct State;

  // |state| is a reference since a fiber's stack is freed without unwinding.
  static void Work(KernelState* kernel_state, State& state);

  KernelState* kernel_state_;
  std::shared_ptr<State> state_;
  std::mutex start_mutex_;
  bool started_ = false;
  std::array<object_ref<XHostThread>, kWorkerCount> workers_;
};

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_XAM_TASK_H_
