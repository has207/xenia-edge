/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/usb_camera.h"

#include <chrono>
#include <cstring>
#include <utility>

#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/profiling.h"
#include "xenia/cpu/processor.h"
#include "xenia/helper/sdl/sdl_helper.h"
#include "xenia/kernel/kernel_state.h"

DEFINE_transient_string(
    camera, "",
    "Name of the camera games see as an Xbox Live Vision camera. "
    "Empty for none.",
    "HID");

namespace xe {
namespace kernel {

constexpr uint8_t kDpcProcessor = 2;

// Long enough for titles to see the camera unplugged when another device is
// selected.
constexpr uint64_t kDeviceCheckIntervalMs = 500;
// For a camera that doesn't open, such as one another program uses.
constexpr uint64_t kOpenRetryIntervalMs = 5000;
// For a selected camera that's missing. Input waits while SDL looks for it.
constexpr uint64_t kRescanIntervalMs = 5000;

constexpr auto kStopTimeout = std::chrono::seconds(5);

constexpr uint32_t kNanosecondsPerInterval = 100;
constexpr uint32_t kShortestFrameInterval = 333333;

constexpr uint32_t kBytesPerPixel = 2;
constexpr uint32_t kSourceClockSize = 6;

static helper::sdl::CameraCrop GetCrop(const util::CameraView& view) {
  return {1.0f / view.zoom,
          0.5f - float(view.x) / util::CameraSettings::kSensorWidth,
          0.5f - float(view.y) / util::CameraSettings::kSensorHeight};
}

UsbCamera::UsbCamera(KernelState* kernel_state)
    : kernel_state_(kernel_state),
      source_clock_ptr_(
          kernel_state->memory()->SystemHeapAlloc(kSourceClockSize)) {}

UsbCamera::~UsbCamera() {
  camera_.reset();
  kernel_state_->memory()->SystemHeapFree(source_clock_ptr_);
}

void UsbCamera::SelectDevice(const std::string& device_name) {
  {
    std::lock_guard lock(mutex_);
    if (device_name == cvars::camera) {
      return;
    }
    OVERRIDE_PERSIST_string(camera, device_name);
    next_device_check_ms_ =
        Clock::QueryHostUptimeMillis() + kDeviceCheckIntervalMs;
    if (!device_id_) {
      return;
    }
    Unplug();
  }
  PostSync();
}

bool UsbCamera::IsConnected() {
  std::string device_name;
  {
    std::lock_guard lock(mutex_);
    const uint64_t now = Clock::QueryHostUptimeMillis();
    if (looking_for_camera_ || now < next_device_check_ms_) {
      return device_id_ != 0;
    }
    next_device_check_ms_ = now + kDeviceCheckIntervalMs;
    device_name = cvars::camera;
    looking_for_camera_ = true;
  }
  uint32_t device_id = 0;
  if (!device_name.empty()) {
    if (!looked_for_driver_) {
      looked_for_driver_ = true;
      kernel_state_->StartProcessorDpcThread(kDpcProcessor);
      std::unique_ptr<helper::sdl::SDLCamera> camera;
      kernel_state_->RunBlockingIo(
          [&camera]() { camera = helper::sdl::SDLCamera::Create(); },
          GuestScheduler::BlockingCallClass::kConcurrent);
      std::lock_guard lock(mutex_);
      camera_ = std::move(camera);
    }
    if (camera_) {
      device_id = camera_->FindDevice(device_name);
    }
  }
  bool changed = false;
  bool connected;
  bool rescan = false;
  {
    std::lock_guard lock(mutex_);
    const uint64_t now = Clock::QueryHostUptimeMillis();
    if (device_id || device_name.empty()) {
      next_rescan_ms_ = now + kRescanIntervalMs;
    } else if (now >= next_rescan_ms_) {
      next_rescan_ms_ = now + kRescanIntervalMs;
      rescan = true;
    }
    looking_for_camera_ = rescan;
    if (!device_id_) {
      // Another device may have been selected since.
      if (device_name == cvars::camera) {
        device_id_ = device_id;
        changed = device_id != 0;
      }
    } else if (device_id != device_id_) {
      Unplug();
      changed = true;
    }
    connected = device_id_ != 0;
  }
  if (changed) {
    PostSync();
  }
  if (rescan) {
    kernel_state_->guest_scheduler()->PostHostCall(
        [this]() {
          helper::sdl::SDLHelper::RescanCameras();
          std::lock_guard lock(mutex_);
          looking_for_camera_ = false;
        },
        GuestScheduler::BlockingCallClass::kConcurrent);
  }
  return connected;
}

bool UsbCamera::IsReady() {
  if (!IsConnected()) {
    return false;
  }
  std::lock_guard lock(mutex_);
  return title_created_;
}

void UsbCamera::Create() {
  std::lock_guard lock(mutex_);
  title_created_ = true;
  settings_.Reset();
}

void UsbCamera::Destroy() {
  {
    std::lock_guard lock(mutex_);
    title_created_ = false;
    if (!camera_) {
      return;
    }
  }
  requests_.Stop();
  QueueDpc();
  bool idle = false;
  kernel_state_->RunBlockingIo(
      [this, &idle]() {
        SyncCamera();
        idle = requests_.WaitUntilIdle(kStopTimeout);
      },
      GuestScheduler::BlockingCallClass::kConcurrent);
  if (!idle) {
    XELOGE("UsbCamera: canceled requests are still pending");
  }
}

X_RESULT UsbCamera::SetCaptureMode(util::CameraMode mode, uint32_t routine_ptr,
                                   uint32_t context) {
  if (!IsReady()) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (!mode.frame_interval) {
    mode.frame_interval = kShortestFrameInterval;
  }
  const X_RESULT result = requests_.SetMode(mode, routine_ptr, context);
  if (result != X_ERROR_IO_PENDING) {
    return result;
  }
  if (routine_ptr) {
    PostSync();
    return X_ERROR_IO_PENDING;
  }
  QueueDpc();
  kernel_state_->RunBlockingIo([this]() { SyncCamera(); },
                               GuestScheduler::BlockingCallClass::kConcurrent);
  return IsReady() ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT UsbCamera::ReadFrame(const util::CameraRequests::Read& read) {
  if (!IsReady()) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (!requests_.QueueRead(read)) {
    return X_ERROR_BUSY;
  }
  QueueDpc();
  return X_ERROR_IO_PENDING;
}

std::optional<uint32_t> UsbCamera::GetControl(uint32_t unit, uint32_t control,
                                              uint32_t size) {
  std::lock_guard lock(mutex_);
  return settings_.GetControl(unit, control, size);
}

X_RESULT UsbCamera::SetControl(uint32_t unit, uint32_t control, uint32_t size,
                               uint32_t value, uint32_t routine_ptr,
                               uint32_t context) {
  {
    std::lock_guard lock(mutex_);
    const auto previous = settings_.GetControl(unit, control, size);
    if (!settings_.SetControl(unit, control, size, value)) {
      return X_ERROR_INVALID_PARAMETER;
    }
    if (value == previous) {
      return X_ERROR_SUCCESS;
    }
  }
  return Finish(routine_ptr, context);
}

util::CameraView UsbCamera::GetView() {
  std::lock_guard lock(mutex_);
  return settings_.view();
}

X_RESULT UsbCamera::SetView(const util::CameraView& view, uint32_t routine_ptr,
                            uint32_t context) {
  const auto mode = requests_.target().mode;
  {
    std::lock_guard lock(mutex_);
    const util::CameraView previous = settings_.view();
    const X_RESULT result = settings_.SetView(view, mode ? mode->height : 0);
    if (result != X_ERROR_SUCCESS || view == previous) {
      return result;
    }
    if (camera_) {
      camera_->SetCrop(GetCrop(view));
    }
  }
  return Finish(routine_ptr, context);
}

X_RESULT UsbCamera::Finish(uint32_t routine_ptr, uint32_t context) {
  if (!routine_ptr) {
    return X_ERROR_SUCCESS;
  }
  requests_.Finish(routine_ptr, context);
  QueueDpc();
  return X_ERROR_IO_PENDING;
}

void UsbCamera::Unplug() {
  device_id_ = 0;
  settings_.ResetView();
  requests_.Unplug();
}

void UsbCamera::PostSync() {
  QueueDpc();
  kernel_state_->guest_scheduler()->PostHostCall(
      [this]() { SyncCamera(); },
      GuestScheduler::BlockingCallClass::kConcurrent);
}

void UsbCamera::SyncCamera() {
  std::lock_guard sync_lock(sync_mutex_);
  const auto target = requests_.target();
  if (target.generation == synced_generation_) {
    return;
  }
  camera_->Close();
  uint32_t device_id;
  {
    std::lock_guard lock(mutex_);
    device_id = device_id_;
    camera_->SetCrop(GetCrop(settings_.view()));
  }
  if (!target.mode) {
    synced_generation_ = target.generation;
    return;
  }
  // Without a device the mode is still to be set once there's one.
  if (device_id) {
    synced_generation_ = target.generation;
  }
  const bool opened =
      device_id &&
      camera_->Open(
          device_id, target.mode->width, target.mode->height,
          uint64_t(target.mode->frame_interval) * kNanosecondsPerInterval,
          [this]() { QueueDpc(); });
  requests_.FinishMode(target.generation,
                       opened ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED);
  if (device_id && !opened) {
    std::lock_guard lock(mutex_);
    if (device_id_ == device_id) {
      Unplug();
      next_device_check_ms_ =
          Clock::QueryHostUptimeMillis() + kOpenRetryIntervalMs;
    }
  }
  QueueDpc();
}

void UsbCamera::QueueDpc() {
  if (dpc_queued_.exchange(true)) {
    return;
  }
  kernel_state_->QueueProcessorHostDpc(
      kDpcProcessor,
      [this](cpu::ppc::PPCContext* context) { RunDpc(context); });
}

void UsbCamera::RunDpc(cpu::ppc::PPCContext* context) {
  SCOPE_profile_cpu_f("kernel");
  dpc_queued_.store(false);
  while (const auto completion =
             requests_.Next([this]() { return camera_->TakeFrame(&frame_); })) {
    const uint32_t size = completion->buffer_ptr ? WriteFrame(*completion) : 0;
    if (completion->routine_ptr) {
      uint64_t args[] = {completion->context, completion->result, size,
                         Clock::QueryGuestUptimeMillis(), source_clock_ptr_};
      context->processor->Execute(context->thread_state,
                                  completion->routine_ptr, args,
                                  xe::countof(args));
    }
    requests_.Finished();
  }
}

uint32_t UsbCamera::WriteFrame(
    const util::CameraRequests::Completion& completion) {
  const uint32_t row_size = frame_.width * kBytesPerPixel;
  const uint32_t pitch = completion.pitch ? completion.pitch : row_size;
  auto buffer =
      kernel_state_->memory()->TranslateVirtual(completion.buffer_ptr);
  for (int y = 0; y < frame_.height; ++y) {
    std::memcpy(buffer + y * pitch, &frame_.pixels[y * row_size], row_size);
  }
  return pitch * frame_.height;
}

}  // namespace kernel
}  // namespace xe
