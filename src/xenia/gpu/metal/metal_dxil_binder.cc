/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/metal/metal_dxil_binder.h"

#include <algorithm>
#include <cstring>

#include "xenia/base/logging.h"
#include "xenia/base/profiling.h"
#include "xenia/gpu/metal/metal_command_processor.h"
#include "xenia/gpu/metal/metal_shared_memory.h"
#include "xenia/gpu/metal/metal_texture_cache.h"

namespace xe {
namespace gpu {
namespace metal {

bool MetalDxilBinder::Upload(const void* data, uint32_t size,
                             Slice& slice_out) {
  uint32_t bytes = std::max(size, uint32_t(1));
  if (!command_processor_.AcquireSpirvArgumentBufferSlice(
          bytes, kSliceAlignment, &slice_out.buffer, &slice_out.offset)) {
    return false;
  }
  uint8_t* mapping =
      static_cast<uint8_t*>(slice_out.buffer->contents()) + slice_out.offset;
  if (data && size) {
    std::memcpy(mapping, data, size);
  } else {
    std::memset(mapping, 0, bytes);
  }
  return true;
}

bool MetalDxilBinder::GatherStage(const SpirvShader* shader,
                                  StageRange& range_out) {
  range_out.texture_start = uint32_t(texture_heap_entries_.size());
  range_out.sampler_start = uint32_t(sampler_heap_entries_.size());
  if (!shader) {
    return true;
  }

  MetalTextureCache* texture_cache = command_processor_.texture_cache();
  for (const SpirvShader::TextureBinding& binding :
       shader->GetTextureBindingsAfterTranslation()) {
    MTL::Texture* texture = texture_cache->GetTextureForBinding(
        binding.fetch_constant, binding.dimension, binding.is_signed != 0);
    if (!texture) {
      switch (binding.dimension) {
        case xenos::FetchOpDimension::k3DOrStacked:
          texture = texture_cache->GetNullTexture3D();
          break;
        case xenos::FetchOpDimension::kCube:
          texture = texture_cache->GetNullTextureCube();
          break;
        default:
          texture = texture_cache->GetNullTexture2D();
          break;
      }
    }
    if (!texture) {
      XELOGE("MetalDxilBinder: no texture for fetch constant {}",
             uint32_t(binding.fetch_constant));
      return false;
    }
    HeapRecord record;
    record.texture = texture->gpuResourceID()._impl;
    texture_heap_entries_.push_back(record);
    resident_textures_.push_back(texture);
  }
  range_out.texture_count =
      uint32_t(texture_heap_entries_.size()) - range_out.texture_start;

  for (const SpirvShader::SamplerBinding& binding :
       shader->GetSamplerBindingsAfterTranslation()) {
    MTL::SamplerState* sampler = texture_cache->GetOrCreateSampler(
        texture_cache->GetSamplerParameters(binding));
    if (!sampler) {
      sampler = command_processor_.null_sampler();
    }
    if (!sampler) {
      XELOGE("MetalDxilBinder: no sampler for fetch constant {}",
             uint32_t(binding.fetch_constant));
      return false;
    }
    HeapRecord record;
    record.sampler = sampler->gpuResourceID()._impl;
    sampler_heap_entries_.push_back(record);
  }
  range_out.sampler_count =
      uint32_t(sampler_heap_entries_.size()) - range_out.sampler_start;
  return true;
}

bool MetalDxilBinder::Bind(MTL::RenderCommandEncoder* encoder,
                           const SpirvShader* vertex_shader,
                           const SpirvShader* pixel_shader,
                           const Constants& constants, bool memexport_used) {
  SCOPE_profile_cpu_i("gpu", "MetalDxilBinder::Bind");
  if (!encoder) {
    return false;
  }
  MetalTextureCache* texture_cache = command_processor_.texture_cache();
  MetalSharedMemory* shared_memory = command_processor_.shared_memory();
  MTL::Buffer* shared_memory_buffer =
      shared_memory ? shared_memory->GetBuffer() : nullptr;
  if (!texture_cache || !shared_memory_buffer) {
    return false;
  }

  texture_heap_entries_.clear();
  sampler_heap_entries_.clear();
  resident_textures_.clear();

  const SpirvShader* stage_shaders[kStageCount] = {};
  stage_shaders[kStageVertex] = vertex_shader;
  stage_shaders[kStagePixel] = pixel_shader;
  StageRange stage_ranges[kStageCount];
  for (uint32_t stage = 0; stage < kStageCount; ++stage) {
    if (!GatherStage(stage_shaders[stage], stage_ranges[stage])) {
      return false;
    }
  }

  Slice texture_heap, sampler_heap;
  if (!Upload(texture_heap_entries_.data(),
              uint32_t(texture_heap_entries_.size() * sizeof(HeapRecord)),
              texture_heap) ||
      !Upload(sampler_heap_entries_.data(),
              uint32_t(sampler_heap_entries_.size() * sizeof(HeapRecord)),
              sampler_heap)) {
    XELOGE("MetalDxilBinder: failed to allocate the descriptor heaps");
    return false;
  }

  // One two-uint32 record per SPIR-V binding, textures then samplers, holding
  // the heap index in the first uint32 for a texture and in the second for a
  // sampler.
  Slice stage_index_buffers[kStageCount];
  for (uint32_t stage = 0; stage < kStageCount; ++stage) {
    const StageRange& range = stage_ranges[stage];
    size_t entry_count =
        std::max(size_t(range.texture_count + range.sampler_count), size_t(1));
    stage_indices_.assign(entry_count * 2, 0);
    for (uint32_t i = 0; i < range.texture_count; ++i) {
      stage_indices_[size_t(i) * 2] = range.texture_start + i;
    }
    for (uint32_t j = 0; j < range.sampler_count; ++j) {
      stage_indices_[(size_t(range.texture_count) + j) * 2 + 1] =
          range.sampler_start + j;
    }
    if (!Upload(stage_indices_.data(),
                uint32_t(stage_indices_.size() * sizeof(uint32_t)),
                stage_index_buffers[stage])) {
      XELOGE("MetalDxilBinder: failed to allocate a texture index buffer");
      return false;
    }
  }

  constexpr size_t kConstantCount = 5;
  const ConstantBlock* constant_blocks[kConstantCount] = {
      &constants.system,    &constants.float_vertex, &constants.float_pixel,
      &constants.bool_loop, &constants.fetch,
  };
  Slice constant_slices[kConstantCount];
  for (size_t i = 0; i < kConstantCount; ++i) {
    if (!Upload(constant_blocks[i]->data, constant_blocks[i]->size,
                constant_slices[i])) {
      XELOGE("MetalDxilBinder: failed to allocate a constant buffer");
      return false;
    }
  }

  Slice argument_buffer;
  if (!Upload(nullptr, kArgumentBufferSize, argument_buffer)) {
    XELOGE("MetalDxilBinder: failed to allocate the argument buffer");
    return false;
  }
  uint8_t* argument_buffer_mapping =
      static_cast<uint8_t*>(argument_buffer.buffer->contents()) +
      argument_buffer.offset;
  auto slice_address = [](const Slice& slice) -> uint64_t {
    return uint64_t(slice.buffer->gpuAddress()) + uint64_t(slice.offset);
  };
  auto write_address = [&](uint32_t offset, uint64_t address) {
    std::memcpy(argument_buffer_mapping + offset, &address, sizeof(address));
  };
  for (size_t i = 0; i < kConstantCount; ++i) {
    write_address(uint32_t(sizeof(uint64_t) * i),
                  slice_address(constant_slices[i]));
  }
  uint64_t shared_memory_address = uint64_t(shared_memory_buffer->gpuAddress());
  write_address(kSharedMemoryReadOffset, shared_memory_address);
  write_address(kSharedMemoryWriteOffset, shared_memory_address);
  for (uint32_t stage = 0; stage < kStageCount; ++stage) {
    write_address(kTextureIndicesOffset[stage],
                  slice_address(stage_index_buffers[stage]));
  }

  // A tessellated draw's domain shader is the post-tessellation vertex
  // function, so it reads them from the vertex stage too.
  auto bind_all_stages = [&](const Slice& slice, uint64_t bind_point) {
    encoder->setVertexBuffer(slice.buffer, slice.offset,
                             NS::UInteger(bind_point));
    encoder->setFragmentBuffer(slice.buffer, slice.offset,
                               NS::UInteger(bind_point));
  };
  bind_all_stages(texture_heap, kResourceHeapBufferIndex);
  bind_all_stages(sampler_heap, kSamplerHeapBufferIndex);
  bind_all_stages(argument_buffer, kArgumentBufferIndex);

  // Binding covers only the three buffers above; everything the shaders reach
  // through a GPU address has to be made resident explicitly.
  auto use_slice = [&](const Slice& slice) {
    command_processor_.UseRenderEncoderResource(slice.buffer,
                                                MTL::ResourceUsageRead);
  };
  use_slice(texture_heap);
  use_slice(sampler_heap);
  use_slice(argument_buffer);
  for (const Slice& slice : constant_slices) {
    use_slice(slice);
  }
  for (const Slice& slice : stage_index_buffers) {
    use_slice(slice);
  }
  MTL::ResourceUsage shared_memory_usage = MTL::ResourceUsageRead;
  if (memexport_used) {
    shared_memory_usage |= MTL::ResourceUsageWrite;
  }
  command_processor_.UseRenderEncoderResource(shared_memory_buffer,
                                              shared_memory_usage);
  for (MTL::Texture* texture : resident_textures_) {
    command_processor_.UseRenderEncoderResource(texture,
                                                MTL::ResourceUsageRead);
  }
  return true;
}

}  // namespace metal
}  // namespace gpu
}  // namespace xe
