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
  // Where the title wants the assets.
  uint32_t result_ptr;
  uint32_t gpu_ptr;
};

struct AvatarAssets {
  // An X_AVATAR_ASSETS with what it points to.
  std::vector<uint8_t> result;
  std::vector<uint8_t> gpu;
};

// Reads the memory of the title.
using AvatarMemoryReader =
    std::function<std::span<const uint8_t>(uint32_t address, uint32_t size)>;

// The skeleton of an avatar and the models of its parts. Nothing when they
// don't fit in the size for the slots.
std::optional<AvatarAssets> BuildAvatarAssets(
    const AvatarPacks& packs, const AvatarAssetsRequest& request,
    const AvatarMemoryReader& read_memory);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_AVATAR_ASSETS_H_
