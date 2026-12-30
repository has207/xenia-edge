/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <cstring>

#include "xenia/base/byte_order.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/usb_camera.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_private.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xboxkrnl {

enum X_USBCAM_STATE : uint32_t {
  X_USBCAM_STATE_NOT_CONNECTED = 0,
  // Connected, but the title hasn't created it.
  X_USBCAM_STATE_NOT_READY = 1,
  X_USBCAM_STATE_READY = 2,
};

constexpr uint32_t kMinBufferSize = 0x49298;

// USB video class values.
constexpr uint32_t kUncompressedFormat = 4;
constexpr uint32_t kGetCurrent = 0x81;

// Frames have 2 bytes for each pixel, in Y, Cb, Y, Cr order, despite "21VN".
constexpr uint8_t kFrameFormat[16] = {0x32, 0x31, 0x56, 0x4E, 0x00, 0x00,
                                      0x00, 0x10, 0x80, 0x00, 0x00, 0xAA,
                                      0x00, 0x38, 0x9B, 0x71};
constexpr uint32_t kBytesPerPixel = 2;

struct FrameSize {
  uint32_t width;
  uint32_t height;
};
constexpr FrameSize kFrameSizes[] = {
    {160, 120}, {176, 144}, {320, 240}, {352, 288}, {640, 480},
};

static bool IsFrameSize(uint32_t width, uint32_t height) {
  for (const FrameSize& size : kFrameSizes) {
    if (size.width == width && size.height == height) {
      return true;
    }
  }
  return false;
}

dword_result_t XUsbcamCreate_entry(lpvoid_t buffer, dword_t buffer_size,
                                   lpdword_t handle_out) {
  if (buffer_size < kMinBufferSize) {
    return X_ERROR_OUTOFMEMORY;
  }
  buffer.Zero(buffer_size);
  *handle_out = buffer.guest_address();
  kernel_state()->usb_camera()->Create();
  return X_ERROR_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(XUsbcamCreate, kNone, kImplemented);

dword_result_t XUsbcamDestroy_entry(dword_t handle) {
  kernel_state()->usb_camera()->Destroy();
  return X_ERROR_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(XUsbcamDestroy, kNone, kImplemented);

dword_result_t XUsbcamGetState_entry() {
  auto camera = kernel_state()->usb_camera();
  if (!camera->IsConnected()) {
    return X_USBCAM_STATE_NOT_CONNECTED;
  }
  return camera->IsReady() ? X_USBCAM_STATE_READY : X_USBCAM_STATE_NOT_READY;
}
DECLARE_XBOXKRNL_EXPORT2(XUsbcamGetState, kNone, kImplemented, kHighFrequency);

dword_result_t XUsbcamSetCaptureMode_entry(dword_t handle, dword_t format_type,
                                           lpvoid_t format, dword_t width,
                                           dword_t height,
                                           dword_t frame_interval,
                                           lpdword_t max_frame_size_out,
                                           dword_t routine, dword_t context) {
  auto camera = kernel_state()->usb_camera();
  if (!camera->IsReady()) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (format_type != kUncompressedFormat ||
      std::memcmp(format, kFrameFormat, sizeof(kFrameFormat)) ||
      !IsFrameSize(width, height)) {
    return X_ERROR_INVALID_PARAMETER;
  }
  if (max_frame_size_out) {
    *max_frame_size_out = width * height * kBytesPerPixel;
  }
  return camera->SetCaptureMode({width, height, frame_interval}, routine,
                                context);
}
DECLARE_XBOXKRNL_EXPORT1(XUsbcamSetCaptureMode, kNone, kImplemented);

dword_result_t XUsbcamReadFrame_entry(dword_t handle, dword_t buffer,
                                      dword_t pitch, dword_t routine,
                                      dword_t context) {
  return kernel_state()->usb_camera()->ReadFrame(
      {routine, context, buffer, static_cast<uint16_t>(pitch)});
}
DECLARE_XBOXKRNL_EXPORT2(XUsbcamReadFrame, kNone, kImplemented, kHighFrequency);

dword_result_t XUsbcamGetConfig_entry(dword_t handle, dword_t request,
                                      dword_t unit, dword_t control,
                                      dword_t cached, lpvoid_t value,
                                      dword_t size, dword_t routine,
                                      dword_t context) {
  auto camera = kernel_state()->usb_camera();
  if (!camera->IsConnected()) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  const auto current = camera->GetControl(unit, control, size);
  if (request != kGetCurrent || !current) {
    return X_ERROR_INVALID_PARAMETER;
  }
  switch (size) {
    case 1:
      *value.as<uint8_t*>() = static_cast<uint8_t>(*current);
      break;
    case 2:
      *value.as<xe::be<uint16_t>*>() = static_cast<uint16_t>(*current);
      break;
    default:
      *value.as<xe::be<uint32_t>*>() = *current;
      break;
  }
  return cached ? X_ERROR_SUCCESS : camera->Finish(routine, context);
}
DECLARE_XBOXKRNL_EXPORT1(XUsbcamGetConfig, kNone, kImplemented);

dword_result_t XUsbcamSetConfig_entry(dword_t handle, dword_t unit,
                                      dword_t control, lpvoid_t value,
                                      dword_t size, dword_t routine,
                                      dword_t context) {
  auto camera = kernel_state()->usb_camera();
  if (!camera->IsConnected()) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  uint32_t new_value;
  switch (size) {
    case 1:
      new_value = *value.as<uint8_t*>();
      break;
    case 2:
      new_value = *value.as<xe::be<uint16_t>*>();
      break;
    case 4:
      new_value = *value.as<xe::be<uint32_t>*>();
      break;
    default:
      return X_ERROR_INVALID_PARAMETER;
  }
  return camera->SetControl(unit, control, size, new_value, routine, context);
}
DECLARE_XBOXKRNL_EXPORT1(XUsbcamSetConfig, kNone, kImplemented);

dword_result_t XUsbcamSetView_entry(dword_t handle, dword_t zoom, int_t x,
                                    int_t y, dword_t routine, dword_t context) {
  auto camera = kernel_state()->usb_camera();
  if (!camera->IsConnected()) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  return camera->SetView({zoom, x, y}, routine, context);
}
DECLARE_XBOXKRNL_EXPORT1(XUsbcamSetView, kNone, kImplemented);

dword_result_t XUsbcamGetView_entry(dword_t handle, lpdword_t zoom_out,
                                    lpdword_t x_out, lpdword_t y_out) {
  auto camera = kernel_state()->usb_camera();
  if (!camera->IsConnected()) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  const auto view = camera->GetView();
  if (zoom_out) {
    *zoom_out = view.zoom;
  }
  if (x_out) {
    *x_out = view.x;
  }
  if (y_out) {
    *y_out = view.y;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(XUsbcamGetView, kNone, kImplemented);

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe

DECLARE_XBOXKRNL_EMPTY_REGISTER_EXPORTS(Usbcam);
