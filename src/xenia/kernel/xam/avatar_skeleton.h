/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_AVATAR_SKELETON_H_
#define XENIA_KERNEL_XAM_AVATAR_SKELETON_H_

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "xenia/kernel/xam/xam_avatar.h"

namespace xe {
namespace kernel {
namespace xam {

// A bone at rest. Rotations are quaternions.
struct AvatarBone {
  static constexpr uint8_t kNone = 0xFF;

  uint8_t parent = kNone;
  uint8_t first_child = kNone;
  uint8_t next_sibling = kNone;
  std::array<float, 3> position = {};
  std::array<float, 4> rotation = {0.0f, 0.0f, 0.0f, 1.0f};
  // Relative to the parent.
  std::array<float, 3> local_position = {};
  std::array<float, 4> local_rotation = {0.0f, 0.0f, 0.0f, 1.0f};
};

// Empty when |data| isn't a skeleton.
std::vector<AvatarBone> ReadAvatarSkeleton(std::span<const uint8_t> data);

// The skeleton every avatar has.
const std::vector<AvatarBone>& GetAvatarSkeleton(X_SKELETON_VERSION version);

// What the weight and height of an avatar, from -1 to 1, do to its bones. The
// first bone's also applies to its position.
using AvatarBoneScales = std::array<std::array<float, 3>, kAvatarMaxBones>;
AvatarBoneScales GetAvatarBoneScales(float weight, float height,
                                     X_AVATAR_BODY_TYPE body_type,
                                     X_SKELETON_VERSION version);

// Moves a vertex made for the second version of the skeleton to where it
// belongs on the first.
void ConvertAvatarVertexToNxe(X_AVATAR_VERTEX* vertex);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_AVATAR_SKELETON_H_
