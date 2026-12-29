/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/avatar_animation.h"

#include <algorithm>
#include <cstring>

#include "xenia/kernel/xam/avatar_pack.h"

namespace xe {
namespace kernel {
namespace xam {

// The lattices of a track are of the position, the rotation and for bones the
// scale.
template <size_t kMaxTracks, size_t kLatticesPerTrack>
static bool ReadTracks(std::span<const uint8_t> data, bool flip_z,
                       X_AVATAR_TRACKS<kMaxTracks, kLatticesPerTrack>* tracks) {
  AvatarBitReader reader(data);
  tracks->unk0 = reader.Read(32);
  const uint32_t count = reader.Read(32);
  if (count > kMaxTracks) {
    return false;
  }
  tracks->count = count;
  uint32_t frame_bits = 0;
  // The last track comes first.
  for (uint32_t track = count; track-- > 0;) {
    for (size_t i = 0; i < kLatticesPerTrack; ++i) {
      const AvatarLattice lattice = AvatarLattice::Read(reader);
      X_AVATAR_LATTICE& out = tracks->tracks[track][i];
      out.scale = lattice.scale;
      for (size_t axis = 0; axis < 3; ++axis) {
        const bool is_flipped =
            flip_z && ((i == 0 && axis == 2) || (i == 1 && axis != 2));
        const float sign = is_flipped ? -1.0f : 1.0f;
        out.step[axis] = lattice.scale * AvatarLattice::kSteps[axis] * sign;
        out.origin[axis] = lattice.origin[axis] * sign;
        out.bits[axis] = lattice.bits[axis];
      }
      frame_bits += lattice.vector_bits();
    }
  }
  tracks->frame_bits = frame_bits;
  return !reader.overrun();
}

bool ReadAvatarAnimation(std::span<const uint8_t> block, bool flip_z,
                         std::span<uint8_t> buffer,
                         X_AVATAR_ANIMATION* animation) {
  AvatarBitReader reader(block);
  const uint32_t frame_count = reader.Read(32);
  const float frames_per_second = reader.ReadFloat();
  uint32_t track_counts[4];
  for (uint32_t& count : track_counts) {
    count = reader.Read(32);
  }
  const uint32_t bone_tracks_end = reader.Read(32);
  const uint32_t third_tracks_end = reader.Read(32);
  const uint32_t second_tracks_end = reader.Read(32);
  const uint32_t size = reader.Read(32);
  if (reader.overrun() || size > reader.rest().size() || size > buffer.size() ||
      bone_tracks_end > second_tracks_end ||
      second_tracks_end > third_tracks_end || third_tracks_end > size) {
    return false;
  }
  const std::span<const uint8_t> data = reader.rest().first(size);
  if (!ReadTracks(data.first(bone_tracks_end), flip_z,
                  &animation->bone_tracks) ||
      !ReadTracks(data.first(second_tracks_end).subspan(bone_tracks_end),
                  flip_z, &animation->second_tracks) ||
      !ReadTracks(data.first(third_tracks_end).subspan(second_tracks_end),
                  flip_z, &animation->third_tracks)) {
    return false;
  }

  AvatarBitReader pairs(data.subspan(third_tracks_end));
  animation->unk591C = pairs.Read(32);
  const uint32_t pair_count = pairs.Read(32);
  if (pair_count > std::size(animation->pairs)) {
    return false;
  }
  uint32_t pair_total = 0;
  for (uint32_t pair = pair_count; pair-- > 0;) {
    animation->pairs[pair][1] = pairs.Read(32);
    const uint32_t first = pairs.Read(32);
    animation->pairs[pair][0] = first;
    pair_total += first;
  }
  if (pairs.overrun()) {
    return false;
  }
  animation->pair_count = pair_count;
  animation->pair_total = pair_total;

  animation->frame_count = frame_count;
  animation->frames_per_second = frames_per_second;
  std::ranges::copy(track_counts, animation->track_counts);
  animation->bone_tracks_end = bone_tracks_end;
  animation->second_tracks_end = second_tracks_end;
  animation->third_tracks_end = third_tracks_end;
  animation->data_size = size;
  std::ranges::copy(data, buffer.begin());
  return true;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
