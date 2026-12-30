/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_AVATAR_ASSETS_H_
#define XENIA_KERNEL_XAM_AVATAR_ASSETS_H_

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "xenia/kernel/xam/avatar_pack.h"
#include "xenia/kernel/xam/xam_avatar.h"

namespace xe {
namespace kernel {
namespace xam {

struct AvatarAssetsSize {
  uint32_t result = 0;
  uint32_t gpu = 0;
};
// The most the parts of an avatar in the slots take.
AvatarAssetsSize GetAvatarAssetsSize(uint32_t slots);

struct AvatarAssetsRequest {
  X_AVATAR_METADATA manifest;
  uint32_t slots;
  X_SKELETON_VERSION skeleton_version;
  // Whether z points the other way than in the packs.
  bool flip_z;
  bool flip_animation_z;
  // Where the title wants the assets.
  uint32_t result_ptr;
  uint32_t gpu_ptr;
};

struct AvatarAssets {
  // An X_AVATAR_ASSETS, an X_AVATAR_CARRYABLE with that slot, then what they
  // point to.
  std::vector<uint8_t> result;
  std::vector<uint8_t> gpu;
};

// Reads the container of an asset that isn't in the packs.
using AvatarAssetReader =
    std::function<std::vector<uint8_t>(const X_AVATAR_ASSET_ID& id)>;

// The skeleton of an avatar and the models of its parts. Nothing when they
// don't fit in the size for the slots.
std::optional<AvatarAssets> BuildAvatarAssets(
    const AvatarPacks& packs, const AvatarAssetsRequest& request,
    const AvatarAssetReader& read_asset);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_AVATAR_ASSETS_H_
