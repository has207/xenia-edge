/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XBOXKRNL_XBOXKRNL_VIDEO_H_
#define XENIA_KERNEL_XBOXKRNL_XBOXKRNL_VIDEO_H_

#include "xenia/kernel/kernel.h"

namespace xe {
namespace kernel {
namespace xboxkrnl {

// A front buffer that stays allocated across a title change.
struct X_PERSISTED_DISPLAY {
  xe::be<uint32_t> address;
  xe::be<uint16_t> width;
  xe::be<uint16_t> height;
  xe::be<uint32_t> format;  // D3DFORMAT
};
static_assert_size(X_PERSISTED_DISPLAY, 0xC);

void VdQueryVideoMode(X_VIDEO_MODE* video_mode, bool is_internal_resolution);

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XBOXKRNL_XBOXKRNL_VIDEO_H_
