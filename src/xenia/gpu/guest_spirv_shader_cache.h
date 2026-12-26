/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_GUEST_SPIRV_SHADER_CACHE_H_
#define XENIA_GPU_GUEST_SPIRV_SHADER_CACHE_H_

#include <cstdint>
#include <memory>
#include <vector>

#include "xenia/base/assert.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/shader.h"
#include "xenia/gpu/xenos.h"

// Modifications cross this interface as raw uint64_t (not
// SpirvShaderTranslator::Modification) to keep glslang, pulled in by
// spirv_shader_translator.h, out of backend headers that include this one.

namespace xe {
namespace gpu {

class RegisterFile;
class RenderTargetCache;
class SpirvShaderTranslator;

// Built-in geometry shader that expands a guest primitive type the host can't
// draw directly. Values are part of the pipeline storage layout, so both
// backends share this exact enum.
enum class PipelineGeometryShader : uint32_t {
  kNone,
  kPointList,
  kRectangleList,
  kQuadList,
  // Lines expanded to 1 guest pixel wide for resolution-scaled draws.
  kLineList,
  // Only in geometry shader keys, chosen when the pipeline is created.
  kTrianglePassThrough,
  kLinePassThrough,
  // Triangles of resolution-scaled draws of one quad or triangle.
  kSnappedTriangles,
};

// Guest shader logic: the SpirvShaderTranslator (built by the backend via the
// Host seam), the SpirvShaderTranslator::Modification derivation and the
// built-in geometry shader key. The shader object cache stays in the backend.
// The host-specific tail (VkPipeline bytecode, pipeline state and storage)
// stays in the backend behind the Host seam below.
class GuestSpirvShaderCache {
 public:
  // Implemented by each backend to supply the host-specific pieces the shared
  // logic needs.
  class Host {
   public:
    virtual ~Host() = default;

    // Builds a translator configured for this backend (Vulkan derives Features
    // from the device). Called once for the cache's main-thread translator and
    // once per worker translator.
    virtual std::unique_ptr<SpirvShaderTranslator> CreateTranslator() const = 0;

    // Depth float24 policy, which lives on the backend's RenderTargetCache
    // subclass (not the shared base, so it can't be read through the base ref).
    virtual bool depth_float24_round() const = 0;
    virtual bool depth_float24_convert_in_pixel_shader() const = 0;

    // Whether the host can clip the raw vertex shader position with clip
    // distances and clamp the depth (see
    // draw_util::IsZClippedWithClipDistances).
    virtual bool raw_clipping_supported() const = 0;
    // Whether the host has cull distances (see
    // draw_util::IsDiscardBandCulledWithCullDistances).
    virtual bool cull_distances_supported() const = 0;
    // Whether pixel shaders that don't kill or write depth may force early
    // depth and stencil tests. The early hint faulted the GPU on Nvidia under
    // Vulkan (Alan Wake gameplay).
    virtual bool early_depth_stencil_hint_supported() const { return false; }

    // Whether render targets of the format are 16-bit fixed ones remapped to
    // SNORM, and RT0's blending can take the source without the remap from a
    // second output (dual-source blending).
    virtual bool CanUndoFixed16RemapForBlending(
        xenos::ColorRenderTargetFormat format) const = 0;

    // Without SpirvShaderTranslator::Features::alpha_7e3_framebuffer_fetch,
    // the color render targets with a 2-bit alpha companion in the render pass
    // of the last render target update.
    virtual uint32_t alpha_7e3_companions() const { return 0; }
  };

  GuestSpirvShaderCache(Host& host, const RegisterFile& register_file,
                        const RenderTargetCache& render_target_cache);
  ~GuestSpirvShaderCache();

  // Creates the main-thread translator. Call once after construction, on the
  // thread that will own draw-time translation. Returns false if the translator
  // could not be created.
  bool Initialize();
  void Shutdown();

  // The shared translator owned by this cache, for main-thread translation.
  SpirvShaderTranslator& translator() const { return *translator_; }
  // A fresh translator for a worker thread (the translator is not thread safe).
  std::unique_ptr<SpirvShaderTranslator> CreateWorkerTranslator() const;

  // SPIR-V modification derivation (returns SpirvShaderTranslator::Modification
  // values as raw uint64_t to keep glslang out of backend headers). These read
  // the register file and render target cache policy. ps_param_gen_used only
  // affects kPointListAsTriangleStrip host vertex shaders. The pixel shader
  // modification is 0 without a pixel shader.
  uint64_t GetVertexShaderModification(
      const Shader& shader,
      Shader::HostVertexShaderType host_vertex_shader_type,
      uint32_t interpolator_mask, bool ps_param_gen_used,
      uint64_t pixel_shader_modification) const;
  uint64_t GetPixelShaderModification(
      const Shader& shader, uint32_t interpolator_mask, uint32_t param_gen_pos,
      reg::RB_DEPTHCONTROL normalized_depth_control,
      uint32_t normalized_color_mask, bool apply_polygon_offset_in_shader,
      PipelineGeometryShader geometry_shader) const;

  // Built-in geometry shader key, for primitive expansion and precise
  // interpolation. Derived from SPIR-V modifications. Each backend builds the
  // SPIR-V and converts it to its own bytecode.
  union GeometryShaderKey {
    uint32_t key;
    struct {
      PipelineGeometryShader type : 3;
      uint32_t interpolator_count : 5;
      // Enabled count (0-6).
      uint32_t user_clip_plane_count : 3;
      uint32_t user_clip_plane_cull : 1;
      uint32_t has_vertex_kill_and : 1;
      uint32_t has_point_size : 1;
      uint32_t has_point_coordinates : 1;
      uint32_t z_clip_distances : 1;
      uint32_t guard_band_clip_distances : 1;
      uint32_t discard_band_cull_distances : 1;
      uint32_t precise_interpolation : 1;
      uint32_t flat_interpolator_copies : 1;
      // 1 + the location of the interpolator with bounds, or 0.
      uint32_t bounds_interpolator : 4;
    };
    GeometryShaderKey() : key(0) { static_assert_size(*this, sizeof(key)); }
    struct Hasher {
      size_t operator()(const GeometryShaderKey& key) const {
        return std::hash<uint32_t>{}(key.key);
      }
    };
    bool operator==(const GeometryShaderKey& other) const {
      return key == other.key;
    }
    bool operator!=(const GeometryShaderKey& other) const {
      return !(*this == other);
    }
  };
  // Returns false (no geometry shader) for kNone without precise interpolation
  // and for the *AsTriangleStrip fallback host vertex shader types. lines is
  // whether a draw that isn't tessellated is drawn as lines when
  // geometry_shader_type is kNone. Takes SPIR-V modification values.
  bool GetGeometryShaderKey(PipelineGeometryShader geometry_shader_type,
                            bool lines, uint64_t vertex_shader_modification,
                            uint64_t pixel_shader_modification,
                            GeometryShaderKey& key_out) const;
  // Each backend selects the host tessellation vertex/hull shaders itself. That
  // selection references the generated vulkan_spirv blobs, whose generation
  // links xenia-gpu, and this base-library component cannot depend on xenia-gpu
  // without a dependency cycle.

 private:
  // Whether a 2D fetch of the shader is from a 3D or a stacked texture, so the
  // modification has to translate 2D fetches as 3D ones.
  bool IsFetch2DFrom3D(const Shader& shader) const;
  // Whether the shader filters a 16-bit float texture byte by byte.
  bool IsFloat16ByteFilterUsed(const Shader& shader) const;
  // With SpirvShaderTranslator::Features::alpha_7e3_framebuffer_fetch, the 7e3
  // color render targets with alpha writes that fixed-function blending can't
  // keep at 2 bits, so the shader blends them.
  uint32_t GetAlpha7e3ShaderBlendedTargets(
      const Shader& shader, uint32_t normalized_color_mask) const;

  Host& host_;
  const RegisterFile& register_file_;
  const RenderTargetCache& render_target_cache_;

  std::unique_ptr<SpirvShaderTranslator> translator_;
};

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_GUEST_SPIRV_SHADER_CACHE_H_
