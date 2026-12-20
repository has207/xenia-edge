/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/usb_microphone.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <utility>

#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/math.h"
#include "xenia/base/profiling.h"
#include "xenia/cpu/processor.h"
#include "xenia/helper/sdl/sdl_microphone.h"
#include "xenia/kernel/kernel_state.h"

DEFINE_string(microphone, "",
              "Name of the recording device games see as a USB microphone. "
              "Empty for none.",
              "HID");

namespace xe {
namespace kernel {

enum X_MIC_REQUEST_TYPE : uint16_t {
  X_MIC_REQUEST_GET_STATE = 0x0,
  X_MIC_REQUEST_START = 0x1,
  X_MIC_REQUEST_CONTROL_TRANSFER = 0x2,
  X_MIC_REQUEST_RAW_CONTROL_TRANSFER = 0x3,
  X_MIC_REQUEST_STREAM = 0x4,
  X_MIC_REQUEST_RESET = 0x5,
  X_MIC_REQUEST_ABORT = 0x6,
  X_MIC_REQUEST_READ = 0x7,
  X_MIC_REQUEST_GET_SAMPLE_RATES = 0x8,
  X_MIC_REQUEST_GET_CAPABILITIES = 0x9,
  X_MIC_REQUEST_GET_STRING = 0xA,
};

struct X_MIC_CAPABILITIES {
  xe::be<uint32_t> sample_rates;  // 0x00
  uint8_t has_input_terminal;     // 0x04
  uint8_t has_feature_unit;       // 0x05
  uint8_t has_output_terminal;    // 0x06
  uint8_t has_pcm_format;         // 0x07
  uint8_t has_sample_rates;       // 0x08
  uint8_t has_endpoint;           // 0x09
  uint8_t control_interface;      // 0x0A
  uint8_t input_terminal_id;      // 0x0B
  uint8_t feature_unit_id;        // 0x0C
  uint8_t output_terminal_id;     // 0x0D
  uint8_t stream_interface;       // 0x0E
  uint8_t stream_setting;         // 0x0F
  uint8_t endpoint_address;       // 0x10
  uint8_t unk_11[3];              // 0x11
  xe::be<uint16_t> vendor_id;     // 0x14
  xe::be<uint16_t> product_id;    // 0x16
  xe::be<uint16_t> revision;      // 0x18
  uint8_t serial_number_string;   // 0x1A
  uint8_t unk_1B;                 // 0x1B
};
static_assert_size(X_MIC_CAPABILITIES, 0x1C);

struct X_MIC_REQUEST {
  xe::be<uint16_t> type;            // 0x00
  xe::be<uint16_t> device_index;    // 0x02
  xe::be<uint32_t> state;           // 0x04
  xe::be<uint32_t> unk_08;          // 0x08
  xe::be<uint32_t> context;         // 0x0C
  xe::be<uint32_t> completion_ptr;  // 0x10
  union {
    struct {
      xe::be<uint32_t> sample_rate;  // 0x14
      xe::be<uint32_t> packet_size;  // 0x18
    } stream;
    struct {
      xe::be<uint32_t> buffer_ptr;    // 0x14
      xe::be<uint32_t> packet_count;  // 0x18
    } read;
    struct {
      xe::be<uint32_t> buffer_ptr;   // 0x14
      xe::be<uint16_t> length;       // 0x18
      xe::be<uint16_t> transferred;  // 0x1A
      uint8_t setup_type;            // 0x1C
      uint8_t setup_request;         // 0x1D
      xe::be<uint16_t> value;        // 0x1E
      xe::be<uint16_t> index;        // 0x20
    } control;
    // Only the first 0x14 bytes of X_MIC_CAPABILITIES.
    uint8_t sample_rates[offsetof(X_MIC_CAPABILITIES, vendor_id)];  // 0x14
    struct {
      uint8_t version;                  // 0x14
      uint8_t unk_15[3];                // 0x15
      X_MIC_CAPABILITIES capabilities;  // 0x18
    } get_capabilities;
  };
};
static_assert_size(X_MIC_REQUEST, 0x34);

// The only microphone takes the first of the console's device slots.
constexpr uint16_t kDeviceIndex = 0;
constexpr uint8_t kDpcProcessor = 2;

// Titles query the state up to once per millisecond. Long enough for them to
// see the microphone unplugged when another device is selected.
constexpr uint64_t kDeviceCheckIntervalMs = 500;

constexpr uint32_t kMaxPacketsPerRead = 8;
// A packet is 1 ms.
constexpr uint32_t kMaxPacketSamples = 48;

constexpr uint32_t kSampleRate32000 = 0x040;
constexpr uint32_t kSampleRate48000 = 0x100;

// USB Audio Class requests to the feature unit's volume control, in 1/256 dB.
constexpr uint8_t kSetCurrent = 0x01;
constexpr uint8_t kGetCurrent = 0x81;
constexpr uint8_t kGetMinimum = 0x82;
constexpr uint8_t kGetMaximum = 0x83;
constexpr uint16_t kVolumeControl = 0x0200;
constexpr int16_t kVolumeUnit = 256;
constexpr int16_t kMinimumVolume = 0;
constexpr int16_t kMaximumVolume = 12 * kVolumeUnit;

struct X_MIC_PACKET_RESULTS {
  xe::be<uint32_t> statuses[kMaxPacketsPerRead];
  xe::be<uint16_t> lengths[kMaxPacketsPerRead];
};

static X_MIC_CAPABILITIES GetCapabilities() {
  X_MIC_CAPABILITIES capabilities = {};
  capabilities.sample_rates = kSampleRate32000 | kSampleRate48000;
  capabilities.has_input_terminal = 1;
  capabilities.has_feature_unit = 1;
  capabilities.has_output_terminal = 1;
  capabilities.has_pcm_format = 1;
  capabilities.has_sample_rates = 1;
  capabilities.has_endpoint = 1;
  capabilities.control_interface = 0;
  capabilities.input_terminal_id = 1;
  capabilities.feature_unit_id = 2;
  capabilities.output_terminal_id = 3;
  capabilities.stream_interface = 1;
  capabilities.stream_setting = 1;
  capabilities.endpoint_address = 0x81;
  // Logitech USB Microphone.
  capabilities.vendor_id = 0x046D;
  capabilities.product_id = 0x0A03;
  capabilities.revision = 0x0100;
  return capabilities;
}

UsbMicrophone::UsbMicrophone(KernelState* kernel_state)
    : kernel_state_(kernel_state),
      packet_results_ptr_(kernel_state->memory()->SystemHeapAlloc(
          sizeof(X_MIC_PACKET_RESULTS))) {}

UsbMicrophone::~UsbMicrophone() {
  microphone_.reset();
  kernel_state_->memory()->SystemHeapFree(packet_results_ptr_);
}

X_STATUS UsbMicrophone::SubmitRequest(uint32_t request_ptr) {
  auto request =
      kernel_state_->memory()->TranslateVirtual<X_MIC_REQUEST*>(request_ptr);
  const uint16_t type = request->type;
  const uint16_t device_index = request->device_index;
  if (device_index >= XUserMaxUserCount) {
    return X_STATUS_INVALID_PARAMETER;
  }
  if (type == X_MIC_REQUEST_GET_STATE) {
    request->state = static_cast<uint32_t>(
        device_index == kDeviceIndex ? QueryState() : State::kUnplugged);
    return X_STATUS_SUCCESS;
  }
  if (type > X_MIC_REQUEST_GET_STRING) {
    return X_STATUS_INVALID_DEVICE_REQUEST;
  }
  if (type == X_MIC_REQUEST_READ && device_index == kDeviceIndex) {
    const QueuedRead read = {request_ptr, request->read.buffer_ptr,
                             request->read.packet_count};
    std::lock_guard lock(mutex_);
    reads_.push_back(read);
  } else {
    const QueuedRequest queued = {request_ptr, type, device_index};
    std::lock_guard lock(mutex_);
    if (type == X_MIC_REQUEST_ABORT) {
      requests_.push_front(queued);
    } else {
      requests_.push_back(queued);
    }
  }
  kernel_state_->StartProcessorDpcThread(kDpcProcessor);
  QueueDpc();
  return X_STATUS_PENDING;
}

void UsbMicrophone::SelectDevice(const std::string& device_name) {
  bool queue_dpc;
  {
    std::lock_guard lock(mutex_);
    if (device_name == cvars::microphone) {
      return;
    }
    OVERRIDE_PERSIST_string(microphone, device_name);
    next_device_check_ms_ =
        Clock::QueryHostUptimeMillis() + kDeviceCheckIntervalMs;
    queue_dpc = Unplug();
  }
  if (queue_dpc) {
    QueueDpc();
  }
}

bool UsbMicrophone::IsPluggedIn() {
  const State state = QueryState();
  return state != State::kUnplugged && state != State::kRemoved;
}

UsbMicrophone::State UsbMicrophone::QueryState() {
  std::string device_name;
  {
    std::lock_guard lock(mutex_);
    const uint64_t now = Clock::QueryHostUptimeMillis();
    if (looking_for_microphone_ || now < next_device_check_ms_) {
      return state_;
    }
    next_device_check_ms_ = now + kDeviceCheckIntervalMs;
    device_name = cvars::microphone;
    looking_for_microphone_ = true;
  }
  uint32_t device_id = 0;
  if (!device_name.empty()) {
    if (!microphone_created_) {
      microphone_created_ = true;
      kernel_state_->RunBlockingIo(
          [this]() { microphone_ = helper::sdl::SDLMicrophone::Create(); },
          GuestScheduler::BlockingCallClass::kConcurrent);
    }
    if (microphone_) {
      device_id = microphone_->FindDevice(device_name);
    }
  }
  State state;
  bool queue_dpc = false;
  {
    std::lock_guard lock(mutex_);
    looking_for_microphone_ = false;
    if (state_ == State::kUnplugged) {
      // Another device may have been selected since.
      if (device_id && device_name == cvars::microphone) {
        device_id_ = device_id;
        state_ = State::kPluggedIn;
      }
    } else if (device_id != device_id_) {
      queue_dpc = Unplug();
    }
    state = state_;
  }
  if (queue_dpc) {
    QueueDpc();
  }
  return state;
}

bool UsbMicrophone::ChangeState(State from, State to) {
  std::lock_guard lock(mutex_);
  if (state_ != from) {
    return false;
  }
  state_ = to;
  return true;
}

bool UsbMicrophone::Unplug() {
  switch (state_) {
    case State::kUnplugged:
    case State::kRemoved:
      return false;
    case State::kPluggedIn:
      state_ = State::kUnplugged;
      return false;
    default:
      unplug_requested_ = true;
      return true;
  }
}

void UsbMicrophone::QueueDpc() {
  if (dpc_queued_.exchange(true)) {
    return;
  }
  kernel_state_->QueueProcessorHostDpc(
      kDpcProcessor,
      [this](cpu::ppc::PPCContext* context) { RunDpc(context); });
}

void UsbMicrophone::RunDpc(cpu::ppc::PPCContext* context) {
  SCOPE_profile_cpu_f("kernel");
  dpc_queued_.store(false);
  while (auto completion = NextCompletion()) {
    if (!completion->request_ptr) {
      continue;
    }
    const uint32_t routine =
        context->TranslateVirtual<X_MIC_REQUEST*>(completion->request_ptr)
            ->completion_ptr;
    if (!routine) {
      continue;
    }
    uint64_t args[] = {completion->request_ptr, completion->status,
                       completion->packet_statuses_ptr,
                       completion->packet_lengths_ptr, completion->frame};
    context->processor->Execute(context->thread_state, routine, args,
                                xe::countof(args));
  }
}

std::optional<UsbMicrophone::Completion> UsbMicrophone::NextCompletion() {
  while (true) {
    QueuedRequest queued;
    bool unplug = false;
    {
      std::lock_guard lock(mutex_);
      if (device_call_completion_) {
        device_call_pending_ = false;
        return std::exchange(device_call_completion_, std::nullopt);
      }
      if (device_call_pending_ || (requests_.empty() && !unplug_requested_)) {
        break;
      }
      unplug = unplug_requested_;
      if (!unplug) {
        queued = requests_.front();
        requests_.pop_front();
      }
    }
    if (unplug) {
      CloseDevice(0);
      break;
    }
    if (auto status = RunRequest(queued)) {
      return Completion{queued.request_ptr, *status};
    }
  }
  return NextReadCompletion();
}

std::optional<UsbMicrophone::Completion> UsbMicrophone::NextReadCompletion() {
  QueuedRead read;
  uint32_t packet_count;
  xe::le<int16_t> samples[kMaxPacketsPerRead * kMaxPacketSamples];
  {
    std::lock_guard lock(mutex_);
    if (reads_.empty()) {
      return std::nullopt;
    }
    read = reads_.front();
    if (state_ != State::kStreaming) {
      reads_.pop_front();
      return Completion{read.request_ptr, X_STATUS_INVALID_DEVICE_STATE};
    }
    packet_count = std::min(read.packet_count, kMaxPacketsPerRead);
    if (!microphone_->Read(reinterpret_cast<int16_t*>(samples),
                           packet_count * packet_samples_)) {
      return std::nullopt;
    }
    reads_.pop_front();
  }

  if (volume_) {
    const float gain =
        std::pow(10.0f, volume_ / (20.0f * static_cast<float>(kVolumeUnit)));
    for (uint32_t i = 0; i < packet_count * packet_samples_; ++i) {
      samples[i] = static_cast<int16_t>(
          std::clamp(samples[i] * gain, -32768.0f, 32767.0f));
    }
  }

  auto memory = kernel_state_->memory();
  auto results =
      memory->TranslateVirtual<X_MIC_PACKET_RESULTS*>(packet_results_ptr_);
  auto buffer = memory->TranslateVirtual(read.buffer_ptr);
  const uint32_t packet_length = packet_samples_ * sizeof(int16_t);
  for (uint32_t i = 0; i < packet_count; ++i) {
    std::memcpy(buffer + i * packet_size_, &samples[i * packet_samples_],
                packet_length);
    results->statuses[i] = X_STATUS_SUCCESS;
    results->lengths[i] = static_cast<uint16_t>(packet_length);
  }
  return Completion{read.request_ptr, X_STATUS_SUCCESS,
                    memory->HostToGuestVirtual(results->statuses),
                    memory->HostToGuestVirtual(results->lengths),
                    Clock::QueryGuestUptimeMillis()};
}

std::optional<X_STATUS> UsbMicrophone::RunRequest(const QueuedRequest& queued) {
  State state;
  {
    std::lock_guard lock(mutex_);
    state = state_;
  }
  if (queued.device_index != kDeviceIndex || state == State::kUnplugged) {
    return X_STATUS_INVALID_DEVICE_STATE;
  }
  const bool running = state == State::kStarted || state == State::kStreaming;
  auto request = kernel_state_->memory()->TranslateVirtual<X_MIC_REQUEST*>(
      queued.request_ptr);
  switch (queued.type) {
    case X_MIC_REQUEST_START:
      return ChangeState(State::kPluggedIn, State::kStarted)
                 ? X_STATUS_SUCCESS
                 : X_STATUS_INVALID_DEVICE_STATE;
    case X_MIC_REQUEST_CONTROL_TRANSFER:
    case X_MIC_REQUEST_RAW_CONTROL_TRANSFER:
      return running ? RunControlTransfer(request)
                     : X_STATUS_INVALID_DEVICE_STATE;
    case X_MIC_REQUEST_STREAM: {
      const uint32_t sample_rate = request->stream.sample_rate;
      if (!ChangeState(State::kStarted, State::kOpening)) {
        return X_STATUS_INVALID_DEVICE_STATE;
      }
      if (sample_rate != 32000 && sample_rate != 48000) {
        ChangeState(State::kOpening, State::kFailed);
        return X_STATUS_IO_DEVICE_ERROR;
      }
      packet_size_ = request->stream.packet_size;
      packet_samples_ = std::min(sample_rate / 1000,
                                 packet_size_ / uint32_t(sizeof(int16_t)));
      uint32_t device_id;
      {
        std::lock_guard lock(mutex_);
        device_id = device_id_;
      }
      PostDeviceCall(queued.request_ptr, [this, device_id, sample_rate]() {
        const bool opened =
            microphone_->Open(device_id, sample_rate, [this]() { QueueDpc(); });
        ChangeState(State::kOpening,
                    opened ? State::kStreaming : State::kFailed);
        return opened ? X_STATUS_SUCCESS : X_STATUS_IO_DEVICE_ERROR;
      });
      return std::nullopt;
    }
    case X_MIC_REQUEST_ABORT:
      if (!running) {
        return X_STATUS_INVALID_DEVICE_STATE;
      }
      [[fallthrough]];
    case X_MIC_REQUEST_RESET:
      CloseDevice(queued.request_ptr);
      return std::nullopt;
    case X_MIC_REQUEST_GET_SAMPLE_RATES: {
      if (!running && state != State::kPluggedIn) {
        return X_STATUS_INVALID_DEVICE_STATE;
      }
      const X_MIC_CAPABILITIES capabilities = GetCapabilities();
      std::memcpy(request->sample_rates, &capabilities,
                  sizeof(request->sample_rates));
      return X_STATUS_SUCCESS;
    }
    case X_MIC_REQUEST_GET_CAPABILITIES:
      if (request->get_capabilities.version != 1) {
        request->get_capabilities.version = 1;
        return X_STATUS_UNKNOWN_REVISION;
      }
      if (!running && state != State::kPluggedIn) {
        return X_STATUS_INVALID_DEVICE_STATE;
      }
      request->get_capabilities.capabilities = GetCapabilities();
      return X_STATUS_SUCCESS;
    default:
      return X_STATUS_IO_DEVICE_ERROR;
  }
}

X_STATUS UsbMicrophone::RunControlTransfer(X_MIC_REQUEST* request) {
  auto& control = request->control;
  if (control.value != kVolumeControl || control.length != sizeof(int16_t)) {
    return X_STATUS_IO_DEVICE_ERROR;
  }
  auto volume = kernel_state_->memory()->TranslateVirtual<xe::le<int16_t>*>(
      control.buffer_ptr);
  switch (control.setup_request) {
    case kSetCurrent:
      volume_ = std::clamp(int16_t(*volume), kMinimumVolume, kMaximumVolume);
      break;
    case kGetCurrent:
      *volume = volume_;
      break;
    case kGetMinimum:
      *volume = kMinimumVolume;
      break;
    case kGetMaximum:
      *volume = kMaximumVolume;
      break;
    default:
      return X_STATUS_IO_DEVICE_ERROR;
  }
  control.transferred = control.length;
  return X_STATUS_SUCCESS;
}

void UsbMicrophone::PostDeviceCall(uint32_t request_ptr,
                                   std::function<X_STATUS()> fn) {
  {
    std::lock_guard lock(mutex_);
    device_call_pending_ = true;
  }
  kernel_state_->guest_scheduler()->PostHostCall(
      [this, request_ptr, fn = std::move(fn)]() {
        const X_STATUS status = fn();
        {
          std::lock_guard lock(mutex_);
          device_call_completion_ = Completion{request_ptr, status};
        }
        QueueDpc();
      },
      GuestScheduler::BlockingCallClass::kConcurrent);
}

void UsbMicrophone::CloseDevice(uint32_t request_ptr) {
  {
    std::lock_guard lock(mutex_);
    unplug_requested_ = false;
    state_ = State::kRemoved;
  }
  PostDeviceCall(request_ptr, [this]() {
    microphone_->Close();
    ChangeState(State::kRemoved, State::kUnplugged);
    return X_STATUS_SUCCESS;
  });
}

}  // namespace kernel
}  // namespace xe
