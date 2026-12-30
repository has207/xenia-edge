/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_USB_MICROPHONE_H_
#define XENIA_KERNEL_USB_MICROPHONE_H_

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "xenia/cpu/ppc/ppc_context.h"
#include "xenia/xbox.h"

namespace xe {
namespace helper {
namespace sdl {
class SDLMicrophone;
}  // namespace sdl
}  // namespace helper
namespace kernel {

class KernelState;
struct X_MIC_REQUEST;

// The USB microphone titles drive through MicDeviceRequest, recording from the
// host device the |microphone| setting names. Requests other than a state query
// complete through the guest routine they name, on the DPC thread of
// processor 2.
class UsbMicrophone {
 public:
  explicit UsbMicrophone(KernelState* kernel_state);
  ~UsbMicrophone();

  // Changes the |microphone| setting to another host device until edge closes,
  // or to none if |device_name| is empty. Titles see the microphone being
  // replugged.
  void SelectDevice(const std::string& device_name);

  bool IsPluggedIn();

  X_STATUS SubmitRequest(uint32_t request_ptr);

 private:
  // Titles read these values from a state query.
  enum class State : uint32_t {
    kUnplugged = 0,
    kPluggedIn = 1,
    kStarted = 2,
    kOpening = 3,
    kFailed = 4,
    kStreaming = 5,
    kRemoved = 6,
  };

  struct QueuedRequest {
    uint32_t request_ptr;
    uint16_t type;
    uint16_t device_index;
  };
  struct QueuedRead {
    uint32_t request_ptr;
    uint32_t buffer_ptr;
    uint32_t packet_count;
  };
  struct Completion {
    uint32_t request_ptr;
    X_STATUS status;
    // What a read that succeeded passes its routine besides the status.
    uint32_t packet_statuses_ptr = 0;
    uint32_t packet_lengths_ptr = 0;
    uint32_t frame = 0;
  };

  State QueryState();
  // False if the state isn't |from|.
  bool ChangeState(State from, State to);
  // Called with the mutex held. True if the caller has to queue the DPC, which
  // closes the device.
  bool Unplug();

  void QueueDpc();
  void RunDpc(cpu::ppc::PPCContext* context);
  // Nothing if no request can complete yet.
  std::optional<Completion> NextCompletion();
  std::optional<Completion> NextReadCompletion();

  // Nothing if the request completes later, from a device call.
  std::optional<X_STATUS> RunRequest(const QueuedRequest& queued);
  X_STATUS RunControlTransfer(X_MIC_REQUEST* request);
  // Runs |fn| on a host thread and completes the request with its result. Later
  // requests other than reads wait for it.
  void PostDeviceCall(uint32_t request_ptr, std::function<X_STATUS()> fn);
  // Closes the device and completes |request_ptr| if it isn't zero.
  void CloseDevice(uint32_t request_ptr);

  KernelState* kernel_state_;
  uint32_t packet_results_ptr_ = 0;
  std::atomic<bool> dpc_queued_ = false;

  std::unique_ptr<helper::sdl::SDLMicrophone> microphone_;

  // Never held across a guest memory access.
  std::mutex mutex_;
  State state_ = State::kUnplugged;
  // SDL's ID of the device plugged in, set as the state leaves kUnplugged.
  uint32_t device_id_ = 0;
  bool unplug_requested_ = false;
  uint64_t next_device_check_ms_ = 0;
  bool looking_for_microphone_ = false;
  bool microphone_created_ = false;
  std::deque<QueuedRequest> requests_;
  std::deque<QueuedRead> reads_;
  bool device_call_pending_ = false;
  std::optional<Completion> device_call_completion_;

  // Only the DPC uses these.
  uint32_t packet_size_ = 0;
  uint32_t packet_samples_ = 0;
  int16_t volume_ = 0;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_USB_MICROPHONE_H_
