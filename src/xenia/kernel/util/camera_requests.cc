/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/camera_requests.h"

namespace xe {
namespace kernel {
namespace util {

X_RESULT CameraRequests::SetMode(const CameraMode& mode, uint32_t routine_ptr,
                                 uint32_t context) {
  std::lock_guard lock(mutex_);
  if (mode_request_) {
    return X_ERROR_BUSY;
  }
  if (target_.mode) {
    if (mode == *target_.mode) {
      return X_ERROR_SUCCESS;
    }
    if (mode.width != target_.mode->width ||
        mode.height != target_.mode->height) {
      CancelReads();
    }
  }
  mode_finished_ = false;
  target_ = {target_.generation + 1, mode};
  if (routine_ptr) {
    mode_request_ = ModeRequest{routine_ptr, context};
  }
  return X_ERROR_IO_PENDING;
}

bool CameraRequests::QueueRead(const Read& read) {
  std::lock_guard lock(mutex_);
  if (reads_.size() >= kMaxReads) {
    return false;
  }
  reads_.push_back(read);
  return true;
}

void CameraRequests::Stop() {
  std::lock_guard lock(mutex_);
  CancelPending(X_ERROR_CANCELLED);
  target_ = {target_.generation + 1, std::nullopt};
}

void CameraRequests::Unplug() {
  std::lock_guard lock(mutex_);
  CancelPending(X_ERROR_CANCELLED);
  ++target_.generation;
}

void CameraRequests::Finish(uint32_t routine_ptr, uint32_t context) {
  std::lock_guard lock(mutex_);
  completions_.push_back({routine_ptr, context, X_ERROR_SUCCESS});
}

CameraRequests::Target CameraRequests::target() const {
  std::lock_guard lock(mutex_);
  return target_;
}

void CameraRequests::FinishMode(uint32_t generation, X_RESULT result) {
  std::lock_guard lock(mutex_);
  if (generation != target_.generation || !target_.mode) {
    return;
  }
  if (result != X_ERROR_SUCCESS) {
    CancelPending(result);
    return;
  }
  if (mode_request_) {
    completions_.push_back(
        {mode_request_->routine_ptr, mode_request_->context, result});
    mode_request_.reset();
  }
  mode_finished_ = true;
}

std::optional<CameraRequests::Completion> CameraRequests::Next(
    const std::function<bool()>& take_frame) {
  std::lock_guard lock(mutex_);
  if (!completions_.empty()) {
    const Completion completion = completions_.front();
    completions_.pop_front();
    completing_ = true;
    return completion;
  }
  if (reads_.empty() || !mode_finished_ || !take_frame()) {
    return std::nullopt;
  }
  const Read read = reads_.front();
  reads_.pop_front();
  completing_ = true;
  return Completion{read.routine_ptr, read.context, X_ERROR_SUCCESS,
                    read.buffer_ptr, read.pitch};
}

void CameraRequests::Finished() {
  {
    std::lock_guard lock(mutex_);
    completing_ = false;
  }
  idle_.notify_all();
}

bool CameraRequests::WaitUntilIdle(std::chrono::milliseconds timeout) {
  std::unique_lock lock(mutex_);
  return idle_.wait_for(
      lock, timeout, [this]() { return completions_.empty() && !completing_; });
}

void CameraRequests::CancelReads() {
  for (const Read& read : reads_) {
    completions_.push_back({read.routine_ptr, read.context, X_ERROR_CANCELLED});
  }
  reads_.clear();
}

void CameraRequests::CancelPending(X_RESULT mode_result) {
  mode_finished_ = false;
  if (mode_request_) {
    completions_.push_back(
        {mode_request_->routine_ptr, mode_request_->context, mode_result});
    mode_request_.reset();
    target_.mode.reset();
  }
  CancelReads();
}

}  // namespace util
}  // namespace kernel
}  // namespace xe
