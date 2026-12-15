/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_METAL_METAL_DRAW_BINDER_H_
#define XENIA_GPU_METAL_METAL_DRAW_BINDER_H_

#include <cstdint>
#include <vector>

#include "xenia/gpu/spirv_shader.h"
#include "xenia/ui/metal/metal_api.h"

namespace xe {
namespace gpu {
namespace metal {

class MetalCommandProcessor;

// Binds one draw's resources in the layout spirv2air's default GraphicsBindings
// compile the guest shaders against: constant buffers, shared memory and the
// per-stage texture index buffers are addresses in a top-level argument buffer,
// and textures and samplers are reached by indexing two descriptor heaps, so
// nothing lands in a Metal texture or sampler slot.
class MetalDrawBinder {
 public:
  // One constant buffer's contents, copied into a transient slice whose GPU
  // address goes into the argument buffer.
  struct ConstantBlock {
    const void* data = nullptr;
    uint32_t size = 0;
  };
  // The guest constant buffers, in descriptor set 1 binding order.
  struct Constants {
    ConstantBlock system;
    ConstantBlock float_vertex;
    ConstantBlock float_pixel;
    ConstantBlock bool_loop;
    ConstantBlock fetch;
  };

  explicit MetalDrawBinder(MetalCommandProcessor& command_processor)
      : command_processor_(command_processor) {}

  // Writes this draw's descriptor heaps, per-stage index buffers and top-level
  // argument buffer, binds them to the stages the pipeline runs and makes
  // everything they reference resident.
  // TODO(macos): reuse the previous draw's slices when nothing they hold
  // changed, instead of re-uploading roughly 10 KB per draw. Needs the reuse
  // cache dropped whenever the transient pool's pages can be recycled.
  bool Bind(MTL::RenderCommandEncoder* encoder,
            const SpirvShader* vertex_shader, const SpirvShader* pixel_shader,
            const Constants& constants, bool memexport_used);

 private:
  static constexpr uint32_t kStageVertex = 0;
  static constexpr uint32_t kStagePixel = 1;
  static constexpr uint32_t kStageCount = 2;
  // Slices are bound as buffer offsets and read back as constant buffer
  // addresses, so 256 covers both alignment requirements on every Mac.
  static constexpr uint32_t kSliceAlignment = 256;

  // spirv2air's default GraphicsBindings.
  static constexpr uint32_t kResourceHeapBufferIndex = 0;
  static constexpr uint32_t kSamplerHeapBufferIndex = 1;
  static constexpr uint32_t kArgumentBufferIndex = 2;
  // Byte offsets of the addresses in the argument buffer. Constant buffer n is
  // at 8 * n.
  static constexpr uint32_t kSharedMemoryReadOffset = 48;
  static constexpr uint32_t kSharedMemoryWriteOffset = 56;
  static constexpr uint32_t kTextureIndicesOffset[kStageCount] = {64, 72};
  static constexpr uint32_t kArgumentBufferSize = 80;
  // A descriptor heap record: a sampler's handle at +0, a texture's at +8.
  struct HeapRecord {
    uint64_t sampler = 0;
    uint64_t texture = 0;
    uint64_t metadata = 0;
  };
  static_assert(sizeof(HeapRecord) == 24);

  struct Slice {
    MTL::Buffer* buffer = nullptr;
    NS::UInteger offset = 0;
  };
  // Where a stage's descriptors start in the heaps both stages share.
  struct StageRange {
    uint32_t texture_start = 0;
    uint32_t texture_count = 0;
    uint32_t sampler_start = 0;
    uint32_t sampler_count = 0;
  };

  // Copies size bytes into a fresh transient slice, zero filling when there is
  // nothing to copy so the slot still points at readable memory.
  bool Upload(const void* data, uint32_t size, Slice& slice_out);
  // Appends a stage's textures and samplers to the heap entries.
  bool GatherStage(const SpirvShader* shader, StageRange& range_out);

  MetalCommandProcessor& command_processor_;

  // Rebuilt per draw. Members rather than locals to keep the allocations.
  std::vector<HeapRecord> texture_heap_entries_;
  std::vector<HeapRecord> sampler_heap_entries_;
  std::vector<MTL::Texture*> resident_textures_;
  std::vector<uint32_t> stage_indices_;
};

}  // namespace metal
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_METAL_METAL_DRAW_BINDER_H_
