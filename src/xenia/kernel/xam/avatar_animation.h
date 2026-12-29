/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_AVATAR_ANIMATION_H_
#define XENIA_KERNEL_XAM_AVATAR_ANIMATION_H_

#include <cstdint>
#include <span>

#include "xenia/kernel/xam/xam_avatar.h"

namespace xe {
namespace kernel {
namespace xam {

// Fills in |animation| from the animation block of an asset and copies the key
// frames, which stay packed, to |buffer|. False when they don't fit or |block|
// isn't an animation.
bool ReadAvatarAnimation(std::span<const uint8_t> block, bool flip_z,
                         std::span<uint8_t> buffer,
                         X_AVATAR_ANIMATION* animation);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_AVATAR_ANIMATION_H_
