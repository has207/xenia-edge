/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_AVATAR_MANIFEST_H_
#define XENIA_KERNEL_XAM_AVATAR_MANIFEST_H_

#include <cstdint>
#include <span>

#include "xenia/kernel/xam/avatar_pack.h"
#include "xenia/kernel/xam/xam_avatar.h"

namespace xe {
namespace kernel {
namespace xam {

X_AVATAR_BODY_TYPE GetAvatarBodyType(const X_AVATAR_METADATA& manifest);

// Takes off what is in the slots of |component| and puts it on. Shoes,
// trousers, a shirt or hair it leaves uncovered come back. False when nothing
// more can be worn.
bool WearAvatarComponent(const X_AVATAR_COMPONENT& component,
                         X_AVATAR_METADATA* manifest);

// Puts on an asset of the title, |size| bytes at |address| which |asset| was
// read from. False when it isn't something this avatar can wear.
bool WearTitleAvatarAsset(const AvatarAsset& asset, uint32_t address,
                          uint32_t size, std::span<const uint32_t> colors,
                          X_SKELETON_VERSION skeleton_version,
                          X_AVATAR_METADATA* manifest);

// The same avatar for the same seed. |body_type| is Male, Female or All.
X_AVATAR_METADATA MakeRandomAvatar(const AvatarPack& pack, uint64_t seed,
                                   X_AVATAR_BODY_TYPE body_type);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_AVATAR_MANIFEST_H_
