/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// Moves one mip level from the texture load scratch buffer into a staging
// image, replacing vkCmdCopyBufferToImage. NVIDIA's buffer-to-image path runs at
// about an eighth of the rate a shader reaches writing the same bytes (57 GB/s
// against 427 measured by xenia-vulkan-copy-bench at 4 bytes a texel), and the
// copy is 133 MB per
// frame at 3x resolution. An image-to-image copy then moves the result into the
// texture, which stays a plain sampled image and keeps its compression.
//
// One texel per host block, so nothing here interprets the blocks: the same
// shader serves colour and block-compressed destinations of that block size.
// Levels are stacked down the staging image (dest_offset_y) so a whole mip
// chain dispatches without barriers between levels. Array layers, the
// dispatch's z, follow each other down it too, dest_layer_rows apart, so the
// staging image has two dimensions to grow in rather than three.

#version 450

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(push_constant) uniform XeTextureBlitScratchConstants {
  // Offset of the level within the scratch buffer, in host blocks.
  uint offset_blocks;
  // Host blocks per row in the scratch buffer.
  uint pitch_blocks;
  // Host blocks per array slice in the scratch buffer.
  uint slice_blocks;
  // Row of the staging image this level starts at.
  uint dest_offset_y;
  // Rows of the staging image between array layers.
  uint dest_layer_rows;
  // Extent of this level in host blocks.
  uint size_x;
  uint size_y;
} xe_texture_blit_scratch;

layout(set = 0, binding = 0, std430) readonly buffer XeTextureBlitScratchSource {
  uvec2 xe_texture_blit_scratch_source[];
};

layout(set = 0, binding = 1, rgba16ui) uniform writeonly uimage2D
    xe_texture_blit_scratch_dest;

void main() {
  uvec3 block_index = gl_GlobalInvocationID;
  if (block_index.x >= xe_texture_blit_scratch.size_x ||
      block_index.y >= xe_texture_blit_scratch.size_y) {
    return;
  }
  uvec2 value = xe_texture_blit_scratch_source[
      xe_texture_blit_scratch.offset_blocks +
      xe_texture_blit_scratch.slice_blocks * block_index.z +
      xe_texture_blit_scratch.pitch_blocks * block_index.y + block_index.x];
  imageStore(xe_texture_blit_scratch_dest,
             ivec2(int(block_index.x),
                   int(xe_texture_blit_scratch.dest_offset_y +
                       xe_texture_blit_scratch.dest_layer_rows *
                           block_index.z +
                       block_index.y)),
             // rg32ui would need StorageImageExtendedFormats, which the device
             // does not enable, so the block is written as four 16-bit
             // components - the same eight bytes in the same order.
             uvec4(value.x & 0xFFFFu, value.x >> 16u, value.y & 0xFFFFu,
                   value.y >> 16u));
}
