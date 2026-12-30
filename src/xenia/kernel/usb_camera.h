/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_USB_CAMERA_H_
#define XENIA_KERNEL_USB_CAMERA_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "xenia/cpu/ppc/ppc_context.h"
#include "xenia/helper/sdl/sdl_camera.h"
#include "xenia/kernel/util/camera_requests.h"
#include "xenia/kernel/util/camera_settings.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

class KernelState;

// The Xbox Live Vision camera titles drive through XUsbcam exports, capturing
// from the host device the |camera| setting names. Requests complete through
// the guest routine they name, on the DPC thread of processor 2.
class UsbCamera {
 public:
  explicit UsbCamera(KernelState* kernel_state);
  ~UsbCamera();

  // Changes the |camera| setting to another host device until edge closes, or
  // to none if |device_name| is empty. Titles see the camera being replugged.
  void SelectDevice(const std::string& device_name);

  bool IsConnected();
  // Whether it's connected and the title has created it.
  bool IsReady();

  void Create();
  // Closes the camera and waits for the routines of what was pending.
  void Destroy();

  // Without a routine this waits for the camera to open. A zero frame interval
  // is for the shortest.
  X_RESULT SetCaptureMode(util::CameraMode mode, uint32_t routine_ptr,
                          uint32_t context);
  X_RESULT ReadFrame(const util::CameraRequests::Read& read);

  std::optional<uint32_t> GetControl(uint32_t unit, uint32_t control,
                                     uint32_t size);
  X_RESULT SetControl(uint32_t unit, uint32_t control, uint32_t size,
                      uint32_t value, uint32_t routine_ptr, uint32_t context);
  util::CameraView GetView();
  X_RESULT SetView(const util::CameraView& view, uint32_t routine_ptr,
                   uint32_t context);
  // The result of a request that's done already, pending if it has a routine to
  // run.
  X_RESULT Finish(uint32_t routine_ptr, uint32_t context);

 private:
  // Called with the mutex held. The caller has to call PostSync.
  void Unplug();
  // Has the camera follow a change to the requests or the device.
  void PostSync();
  // Opens or closes the camera as the requests want it now. Blocks.
  void SyncCamera();

  void QueueDpc();
  void RunDpc(cpu::ppc::PPCContext* context);
  // Copies |frame_| and returns its size there.
  uint32_t WriteFrame(const util::CameraRequests::Completion& completion);

  KernelState* kernel_state_;
  // The USB video class source clock of a frame, which stays zero.
  uint32_t source_clock_ptr_ = 0;
  std::atomic<bool> dpc_queued_ = false;

  std::unique_ptr<helper::sdl::SDLCamera> camera_;
  util::CameraRequests requests_;

  // Held while the camera opens or closes.
  std::mutex sync_mutex_;
  uint32_t synced_generation_ = 0;

  // Never held across a guest memory access.
  std::mutex mutex_;
  // SDL's ID of the device plugged in, zero if there's none.
  uint32_t device_id_ = 0;
  uint64_t next_device_check_ms_ = 0;
  uint64_t next_rescan_ms_ = 0;
  bool looking_for_camera_ = false;
  bool looked_for_driver_ = false;
  bool title_created_ = false;
  util::CameraSettings settings_;

  // Only the DPC uses it.
  helper::sdl::CameraFrame frame_;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_USB_CAMERA_H_
