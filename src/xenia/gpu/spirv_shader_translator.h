/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_SPIRV_SHADER_TRANSLATOR_H_
#define XENIA_GPU_SPIRV_SHADER_TRANSLATOR_H_

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "xenia/base/math.h"
#include "xenia/base/platform.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/shader_translator.h"
#include "xenia/gpu/spirv_builder.h"
#include "xenia/gpu/xenos.h"

namespace xe {
namespace ui {
namespace vulkan {
class VulkanDevice;
}  // namespace vulkan
}  // namespace ui
}  // namespace xe

namespace xe {
namespace gpu {

class SpirvShaderTranslator : public ShaderTranslator {
 public:
  union Modification {
    // If anything in this structure is changed in a way not compatible with
    // the previous layout, invalidate the pipeline storages by increasing this
    // version number! Backends add it to their dated
    // PipelineDescription::kVersion, so bumping either one is enough. Only
    // ever raise it, a reverted layout change needs another bump.
    static constexpr uint32_t kVersion = 31;

    enum class DepthStencilMode : uint32_t {
      kNoModifiers,
      // Early fragment tests - enable if alpha test and alpha to coverage are
      // disabled; ignored if anything in the shader blocks early Z writing.
      kEarlyHint,
      // Converting the depth to the closest 32-bit float representable exactly
      // as a 20e4 float, truncating towards zero, so SV_DepthLessEqual-style
      // conservative depth output (ExecutionModeDepthLess) can still allow
      // coarse early Z culling. MSAA depth must be per-sample, so the shader
      // runs at sample frequency.
      // Fixed-function viewport depth bounds must be snapped to float24 too.
      kFloat24Truncating,
      // Similar to kFloat24Truncating, but rounding to the nearest even, so
      // plain ExecutionModeDepthReplacing is used rather than DepthLess.
      kFloat24Rounding,
      // Host RT shader polygon offset for suspected coplanar redraws with tiny
      // biases. Writes the biased depth from the pixel shader and zeroes fixed
      // function depth bias to avoid host slope/quantization quirks. This path
      // is controlled by depth_bias_shader_offset.
      kPolygonOffset,
      kFloat24TruncatingPolygonOffset,
      kFloat24RoundingPolygonOffset,
      // TODO(Triang3l): Unorm24 (rounding) output mode.
    };

    struct {
      // uint32_t 0.
      // Interpolators written by the vertex shader and needed by the pixel
      // shader.
      uint32_t interpolator_mask : xenos::kMaxInterpolators;
      // For HostVertexShaderType kPointListAsTriangleStrip, whether to output
      // the point coordinates.
      // For other HostVertexShaderTypes (though truly reachable only for
      // kVertex), whether to output the point size.
      uint32_t output_point_parameters : 1;
      // Dynamically indexable register count from SQ_PROGRAM_CNTL.
      uint32_t dynamic_addressable_register_count : 8;
      // Pipeline stage and input configuration.
      Shader::HostVertexShaderType host_vertex_shader_type
          : Shader::kHostVertexShaderTypeBitCount;
      // User clip plane count, number of clip planes enabled (0-6).
      uint32_t user_clip_plane_count : 3;
      // If user_clip_plane_count is non-zero, whether they should be cull
      // distances instead of clip distances.
      uint32_t user_clip_plane_cull : 1;
      // Vertex kill (oPts.z) with the "and" operator - the primitive is culled
      // only when all of its vertices request the kill, emulated with an extra
      // cull distance written after the user clip plane cull distances. The
      // "or" operator sets the position to NaN instead and needs no bit here.
      uint32_t vertex_kill_and : 1;
      // For domain shaders - the tessellation mode, selecting the tessellation
      // evaluation shader spacing (Direct3D 12 sets it in the hull shaders, but
      // in SPIR-V the spacing lives in the domain shader). Discrete uses equal
      // spacing, continuous and adaptive use fractional even.
      xenos::TessellationMode tessellation_mode : 2;
      // Clip at the near and far planes with 2 clip distances from the raw
      // position, after the user clip plane clip distances (see
      // draw_util::IsZClippedWithClipDistances).
      uint32_t z_clip_distances : 1;
      // With z_clip_distances, whether the near plane is at Z = -W (OpenGL
      // clip space) rather than at Z = 0.
      uint32_t z_clip_near_at_minus_w : 1;
      // Clip X and Y at the guard band with 4 clip distances from the raw
      // position, after the user clip plane and Z clip distances (see
      // draw_util::IsGuardBandClippedWithClipDistances).
      uint32_t guard_band_clip_distances : 1;
      // Cull primitives wholly past the discard band with 4 cull distances
      // from the raw position, after the user clip plane and vertex kill cull
      // distances (see draw_util::IsDiscardBandCulledWithCullDistances).
      uint32_t discard_band_cull_distances : 1;
      // A 2D fetch of the shader is from a 3D or a stacked texture, so 2D
      // fetches are 3D ones with Z from the third source component (see
      // Features::fetch_2d_as_3d).
      uint32_t fetch_2d_as_3d : 1;
      // Write a flat copy of each interpolator, for pixel shaders that take
      // their flat interpolators from them (UsesFlatInterpolatorCopies).
      uint32_t flat_interpolator_copies : 1;
      // A linear 2D fetch of the shader is from a texture filtered byte by
      // byte (see draw_util::IsFloat16ByteFilterUsed).
      uint32_t float16_byte_filter : 1;
    } vertex;
    struct PixelShaderModification {
      // uint32_t 0.
      // Interpolators written by the vertex shader and needed by the pixel
      // shader.
      uint32_t interpolator_mask : xenos::kMaxInterpolators;
      uint32_t interpolators_centroid : xenos::kMaxInterpolators;
      // uint32_t 1.
      // Dynamically indexable register count from SQ_PROGRAM_CNTL. Max 64.
      uint32_t dynamic_addressable_register_count : 7;
      uint32_t param_gen_enable : 1;
      // Without param_gen_enable, 1 + the interpolator the geometry shader
      // passes the bounds of, or 0 (see GetBoundsInterpolator).
      uint32_t param_gen_interpolator : 4;
      // If param_gen_enable is set, this must be set for point primitives, and
      // must not be set for other primitive types - enables the point sprite
      // coordinates input, and also effects the flag bits in PsParamGen.
      uint32_t param_gen_point : 1;
      // Depth / stencil output mode.
      DepthStencilMode depth_stencil_mode : 3;
      // For MIN/MAX blend op and SRC_ALPHA, ONE factors - pre-multiply the
      // shader output by the source alpha (since host MIN/MAX ignores blend
      // factors, but Xbox 360 applies them). Only RT0 is supported for now.
      uint32_t rt0_rgb_premult_src_alpha : 1;
      uint32_t rt0_a_premult_src_alpha : 1;
      // RT0 is the only target, it's a 16-bit fixed format remapped to SNORM,
      // and its blending takes source factors. The shader outputs the source
      // without the remap at index 1 for the blender's SRC1 factors.
      uint32_t rt0_dual_source_blend : 1;
      // The 7e3 color render targets with their alpha rounded to 2 bits after
      // each blend. They also output their alpha at location 4 + index to
      // their 2-bit alpha companion, or blend in the shader with
      // Features::alpha_7e3_framebuffer_fetch.
      uint32_t alpha_7e3_companions : xenos::kMaxColorRenderTargets;
      // As vertex.fetch_2d_as_3d.
      uint32_t fetch_2d_as_3d : 1;
      // An interpolator the shader reads is flat, so the shader takes the
      // first vertex's value of the interpolators in the interpolators_flat
      // system constant.
      uint32_t interpolators_flat : 1;
      // As vertex.float16_byte_filter.
      uint32_t float16_byte_filter : 1;
      // Which color render targets are actually bound.
      uint32_t color_targets_used : xenos::kMaxColorRenderTargets;
      // The draw is inside a hybrid occlusion query
      // (occlusion_query_full_counters), so count the coverage before the
      // depth/stencil test into the ZPD counter's Total lane.
      uint32_t zpd_total : 1;
      // PsParamGen and the memexport dedup must act like there's no resolution
      // scaling. Doesn't affect fetch offsets, those follow texture scale, not
      // from the draw. This is only set when the draw is native because of a
      // set scale threshold.
      uint32_t resolution_scale_native : 1;
    } pixel;
    uint64_t value = 0;

    explicit Modification(uint64_t modification_value = 0)
        : value(modification_value) {
      static_assert_size(*this, sizeof(value));
    }
  };

  enum : uint32_t {
    kSysFlag_VertexIndexLoad_Shift,
    kSysFlag_ComputeOrPrimitiveVertexIndexLoad_Shift,
    kSysFlag_ComputeOrPrimitiveVertexIndexLoad32Bit_Shift,
    kSysFlag_XYDividedByW_Shift,
    kSysFlag_ZDividedByW_Shift,
    kSysFlag_WNotReciprocal_Shift,
    kSysFlag_PrimitivePolygonal_Shift,
    kSysFlag_PrimitiveLine_Shift,
    kSysFlag_MsaaSamples_Shift,
    kSysFlag_DepthFloat24_Shift =
        kSysFlag_MsaaSamples_Shift + xenos::kMsaaSamplesBits,
    kSysFlag_AlphaPassIfLess_Shift,
    kSysFlag_AlphaPassIfEqual_Shift,
    kSysFlag_AlphaPassIfGreater_Shift,
    kSysFlag_ConvertColor0ToGamma_Shift,
    kSysFlag_ConvertColor1ToGamma_Shift,
    kSysFlag_ConvertColor2ToGamma_Shift,
    kSysFlag_ConvertColor3ToGamma_Shift,

    // Whether the vertex positions are in guest pixels, with no viewport scale,
    // as in 2D drawing.
    kSysFlag_PixelSpaceVertices_Shift,

    // Unused, 6 bits.
    kSysFlag_Unused_Shift,

    // Whether color target N is k_2_10_10_10_FLOAT or
    // k_2_10_10_10_FLOAT_AS_16_16_16_16, which convert the color to 7e3 before
    // blending. Its host float16 render target would blend whatever it's
    // given.
    kSysFlag_ConvertColor0To7e3_Shift = kSysFlag_Unused_Shift + 6,
    kSysFlag_ConvertColor1To7e3_Shift,
    kSysFlag_ConvertColor2To7e3_Shift,
    kSysFlag_ConvertColor3To7e3_Shift,

    // The draw_resolution_scaled_texture_offsets,
    // draw_resolution_native_distortion_lod and
    // draw_resolution_scaled_noise_textures options, for toggling at run time.
    kSysFlag_ScaledTextureOffsets_Shift,
    kSysFlag_NativeDistortionLod_Shift,
    kSysFlag_ScaledNoiseTextures_Shift,

    kSysFlag_Count,

    // For HostVertexShaderType kVertex, if fullDrawIndexUint32 is not
    // supported (ignored otherwise), whether to fetch the index manually
    // (32-bit only - 16-bit indices are always fetched via the Vulkan index
    // buffer).
    kSysFlag_VertexIndexLoad = 1u << kSysFlag_VertexIndexLoad_Shift,
    // For HostVertexShaderTypes kMemExportCompute, kPointListAsTriangleStrip,
    // kRectangleListAsTriangleStrip, whether the vertex index needs to be
    // loaded from the index buffer (rather than using autogenerated indices),
    // and whether it's 32-bit. This is separate from kSysFlag_VertexIndexLoad
    // because the same system constants may be used for the memexporting
    // compute shader and the vertex shader for the same draw, but
    // kSysFlag_VertexIndexLoad may be not needed.
    kSysFlag_ComputeOrPrimitiveVertexIndexLoad =
        1u << kSysFlag_ComputeOrPrimitiveVertexIndexLoad_Shift,
    kSysFlag_ComputeOrPrimitiveVertexIndexLoad32Bit =
        1u << kSysFlag_ComputeOrPrimitiveVertexIndexLoad32Bit_Shift,
    kSysFlag_XYDividedByW = 1u << kSysFlag_XYDividedByW_Shift,
    kSysFlag_ZDividedByW = 1u << kSysFlag_ZDividedByW_Shift,
    kSysFlag_WNotReciprocal = 1u << kSysFlag_WNotReciprocal_Shift,
    kSysFlag_PrimitivePolygonal = 1u << kSysFlag_PrimitivePolygonal_Shift,
    kSysFlag_PrimitiveLine = 1u << kSysFlag_PrimitiveLine_Shift,
    kSysFlag_DepthFloat24 = 1u << kSysFlag_DepthFloat24_Shift,
    kSysFlag_AlphaPassIfLess = 1u << kSysFlag_AlphaPassIfLess_Shift,
    kSysFlag_AlphaPassIfEqual = 1u << kSysFlag_AlphaPassIfEqual_Shift,
    kSysFlag_AlphaPassIfGreater = 1u << kSysFlag_AlphaPassIfGreater_Shift,
    kSysFlag_ConvertColor0ToGamma = 1u << kSysFlag_ConvertColor0ToGamma_Shift,
    kSysFlag_ConvertColor1ToGamma = 1u << kSysFlag_ConvertColor1ToGamma_Shift,
    kSysFlag_ConvertColor2ToGamma = 1u << kSysFlag_ConvertColor2ToGamma_Shift,
    kSysFlag_ConvertColor3ToGamma = 1u << kSysFlag_ConvertColor3ToGamma_Shift,
    kSysFlag_PixelSpaceVertices = 1u << kSysFlag_PixelSpaceVertices_Shift,
    kSysFlag_ConvertColor0To7e3 = 1u << kSysFlag_ConvertColor0To7e3_Shift,
    kSysFlag_ScaledTextureOffsets = 1u << kSysFlag_ScaledTextureOffsets_Shift,
    kSysFlag_NativeDistortionLod = 1u << kSysFlag_NativeDistortionLod_Shift,
    kSysFlag_ScaledNoiseTextures = 1u << kSysFlag_ScaledNoiseTextures_Shift,
  };
  static_assert(kSysFlag_Count <= 32, "Too many flags in the system constants");

  // IF SYSTEM CONSTANTS ARE CHANGED OR ADDED, THE FOLLOWING MUST BE UPDATED:
  // - SystemConstantIndex enum.
  // - Structure members in BeginTranslation.
  //
  // Using the std140 layout - vec2 must be aligned to 8 bytes, vec3 and vec4 to
  // 16 bytes.
  struct SystemConstants {
    uint32_t flags;
    uint32_t vertex_index_load_address;
    uint32_t vertex_index_count;
    xenos::Endian vertex_index_endian;
    int32_t vertex_base_index;
    // Whether each texture in fetch constants is loaded scaled from resolve
    // data with the guest size of the scissor (bit per texture, 32 textures
    // max), for fetches at the guest pixel restoring the host pixel's place.
    uint32_t textures_scissor_sized;
    // PA_CL_GB_HORZ_CLIP_ADJ and PA_CL_GB_VERT_CLIP_ADJ.
    float guard_band_clip_adj[2];

    float ndc_scale[3];
    float point_vertex_diameter_min;

    float ndc_offset[3];
    float point_vertex_diameter_max;

    float point_constant_diameter[2];
    // Diameter in guest screen coordinates > radius (0.5 * diameter) in the NDC
    // for the host viewport.
    float point_screen_diameter_to_ndc_radius[2];

    // Each byte contains post-swizzle TextureSign values for each of the needed
    // components of each of the 32 used texture fetch constants.
    uint32_t texture_swizzled_signs[8];

    // If the imageViewFormatSwizzle portability subset is not supported, the
    // component swizzle (taking both guest and host swizzles into account) to
    // apply to the result directly in the shader code. In each uint32_t,
    // swizzles for 2 texture fetch constants (in bits 0:11 and 12:23).
    uint32_t texture_swizzles[16];

    // Whether the contents of each texture in fetch constants comes from a
    // resolve operation (bit per texture, 32 textures max).
    uint32_t textures_resolved;

    float alpha_test_reference;
    // If alpha to mask is disabled, the entire alpha_to_mask value must be 0.
    // If alpha to mask is enabled, bits 0:7 are sample offsets, and bit 8 must
    // be 1.
    uint32_t alpha_to_mask;

    // The hybrid ZPD counter index of the active query, UINT32_MAX when the
    // draw is outside an active ZPD segment.
    uint32_t zpd_counter_index;

    // Bit per fetch constant, whether linear 2D fetches filter the texture byte
    // by byte (see texture_util::IsFloat16ByteFiltered).
    uint32_t textures_float16_byte_filter;

    uint32_t unused_after_textures_float16_byte_filter;
    // PA_CL_GB_HORZ_DISC_ADJ and PA_CL_GB_VERT_DISC_ADJ.
    float guard_band_discard_adj[2];

    float color_exp_bias[4];

    float edram_poly_offset_front_scale;
    float edram_poly_offset_back_scale;
    float edram_poly_offset_front_offset;
    float edram_poly_offset_back_offset;

    // xenos_draw.glsli reads the tessellation fields below at fixed std140
    // offsets, so these bytes can't be reclaimed.
    uint32_t unused_after_poly_offset[40];

    // The constant blend factor, for Features::alpha_7e3_framebuffer_fetch.
    float edram_blend_constant[4];

    // User clip planes. Also read by the GLSL tessellation helpers in
    // xenos_draw.glsli at fixed std140 offsets, guarded by the static_assert
    // below.
    float user_clip_planes[6][4];
    // Tessellation factor range: [0] = min, [1] = max. 1.0 is added on the CPU
    // per Xbox 360 docs. fractional_even partitioning needs min >= 2.0.
    float tessellation_factor_range[2];
    float tessellation_padding0[2];
    uint32_t tessellation_vertex_index_endian;
    uint32_t tessellation_vertex_index_offset;
    // VGT_MIN_VTX_INDX and VGT_MAX_VTX_INDX, the vertex index clamp of vertex
    // and hull shaders.
    uint32_t vertex_index_min_max[2];

    // Ucode interpreter VS placeholder. Guest VS ucode location in shared
    // memory as a dword address, and its control-flow instruction count. Zero
    // unless the interpreter is bound for this draw. Appended after the
    // tessellation tail so the static_assert offsets above are unaffected.
    // Read as std140 uint4 [34].xy by ucode_interpreter.vs.slang.
    uint32_t interpreter_ucode_base_dwords;
    uint32_t interpreter_cf_instr_count;
    // Interpolators with their SQ_INTERPOLATOR_CNTL::param_shade bit clear,
    // read by pixel shaders with the interpolators_flat modification.
    uint32_t interpolators_flat;
    uint32_t interpolators_flat_padding;

    // Packed fixed texture conversion (see GetIntegerScaleBits).
    // Every component occupies 6 bits in bits 0:23
    //   bits 0:3 = component_bits - 1
    //   bits 4:5 = xenos::TextureSign
    // bit 24 = normalized num_format
    // bit 26 = point sampled fetch constant
    // bit 27 = texture_util::IsPossiblyTiledNoise with resolution scaling
    // Zero means no conversion.
    // Appended at the very tail (std140 uint4 [35]) so it disturbs neither the
    // xenos_draw.glsli tessellation offsets nor the interpreter [34] slot.
    uint32_t texture_integer_scale_bits[32];

    // PA_SC_WINDOW_OFFSET the PsParamGen position needs added when the offset
    // is carried in the EDRAM bases rather than the viewport.
    // 0 when it's in the viewport.
    float param_gen_window_offset[2];
    uint32_t param_gen_window_offset_padding[2];

    // color_exp_bias for the alpha. Host render targets remapping 16_16_16_16
    // to SNORM in the exponent bias, without kColorUnormMaxFixed16, remap the
    // alpha only where it's written, elsewhere it's only a blend factor.
    float color_alpha_exp_bias[4];

    // Host render targets: GetColorUnormMax of each color render target, or
    // kColorUnormMaxFloat16.
    uint32_t color_unorm_max[4];

    // For snapping rectangles to whole guest pixels in the geometry shader
    // with resolution scaling. The position in guest pixels of the render
    // target, with the half-pixel offset, is NDC * scale + offset. All zero
    // when not snapping. The scale also tells pixel shaders if the draw may be
    // snapped.
    float rect_snap_ndc_to_guest_scale[2];
    float rect_snap_ndc_to_guest_offset[2];
    // Vertex position quantization steps per pixel and the half-pixel offset
    // added to the guest positions.
    float rect_snap_quantization;
    float rect_snap_center_offset;
    float rect_snap_padding[2];
  };

  // The members of SystemConstants describing the textures a pixel shader uses,
  // zero for the others, as 32-bit specialization constants with the index of
  // the dword here as the ID. They replace the system constants if enabled is
  // set, which lets the host compiler drop the paths the textures don't need.
  // Part of the Vulkan pipeline storage, so update
  // VulkanPipelineCache::PipelineDescription::kVersion if anything is changed.
  struct TextureStateSpecialization {
    uint32_t texture_swizzled_signs[8];
    uint32_t texture_integer_scale_bits[32];
    uint32_t enabled;
  };

  // For host render targets, how the pixel shader converts the color to what
  // the render target stores itself, 0 where the host converts. For a
  // fixed-point format, the maximum of the RGB in bits 0:14 and of the alpha in
  // 16:30, the color truncated to 23 fractional bits and rounded half up, more
  // precisely than the host's conversion. Otherwise a marker in bits 0:15.
  // gamma_as_unorm16 is whether k_8_8_8_8_GAMMA is stored as linear in 16-bit
  // unorm and fixed16_truncated whether a 16-bit fixed format is stored as
  // -1...1 instead of -32...32 remapped.
  static uint32_t GetColorUnormMax(xenos::ColorRenderTargetFormat format,
                                   reg::RB_BLENDCONTROL blend_control,
                                   bool alpha_written, bool gamma_as_unorm16,
                                   bool fixed16_truncated);
  // Blending is disabled so the shader also converts the color the way the
  // render backend converts the blending result: the alpha of
  // k_2_10_10_10_AS_10_10_10_10 keeping the upper 2 of its bits, the 7e3
  // formats rounded to 7e3.
  static constexpr uint32_t kColorUnormMaxUnblended = UINT32_C(1) << 31;
  // A 16-bit float render target drawn through its 16-bit unorm view, which
  // takes the Xenos float16 bits as the quotient. In the lower 16 bits, and in
  // the upper too with blue and alpha.
  static constexpr uint32_t kColorUnormMaxFloat16 = 0xFFFF;
  // A 16-bit fixed render target, the -32...32 fixed point stored as -1...1 in
  // the RGB with kColorUnormMaxFixed16RGBRemapped and in the alpha with
  // kColorUnormMaxFixed16AlphaRemapped, otherwise as the value.
  static constexpr uint32_t kColorUnormMaxFixed16 = 0xFFFE;
  static constexpr uint32_t kColorUnormMaxFixed16RGBRemapped = UINT32_C(1)
                                                               << 16;
  static constexpr uint32_t kColorUnormMaxFixed16AlphaRemapped = UINT32_C(1)
                                                                 << 17;
  // k_2_10_10_10_FLOAT_AS_16_16_16_16, which blends in the 16-bit fixed point
  // and converts the result to 7e3 through it.
  static constexpr uint32_t kColorUnormMax7e3As16 = 0xFFFD;
  // The Alpha7e3CompanionBlend of a 7e3 render target's 2-bit alpha companion
  // in bits 28:30.
  static constexpr uint32_t kColorUnormMaxAlpha7e3CompanionBlendShift = 28;
  // The render backend truncates the blended alpha of a 7e3 render target to
  // the 2 bits. A host 2-bit alpha companion rounds its own blend to the
  // nearest so for these alpha blends of the render target the shader writes
  // the companion a source that the companion's blend rounds to the truncated
  // result over every destination alpha.
  enum class Alpha7e3CompanionBlend : uint32_t {
    // The render target's blend of the source alpha.
    kGuest,
    // Source alpha * source alpha + (1 - source alpha) * destination alpha as
    // 1 * source + (1 - source) * destination. No source gives the results of
    // the source alphas 724 to 792 of 1024 in
    // k_2_10_10_10_FLOAT_AS_16_16_16_16, which are 1 instead of 2 over the
    // destination alpha 0.
    kSrcAlpha,
    // The same as (1 - destination) * source + constant * destination with
    // kAlpha7e3CompanionBlendConstant, which gives all the results. For draws
    // not blending with the constant themselves.
    kSrcAlphaConstant,
    // 1 * source alpha + (1 - source alpha) * destination alpha as 1 * source
    // + destination * destination. No source gives the results of the source
    // alphas 254 and 255 of 1024 in k_2_10_10_10_FLOAT_AS_16_16_16_16, which
    // are 2 instead of 3 over the destination alpha 2 / 3.
    kPremultiplied,
    // MIN or MAX of the source and the destination alpha with factors of 1 as
    // the same of the source and the destination.
    kMinMax,
    // Source alpha * source alpha + 0 * destination alpha as 1 * source.
    kSrcAlphaOnly,
  };
  static constexpr float kAlpha7e3CompanionBlendConstant = 0.95f;

  // xenos_draw.glsli reads these fields from the system constants UBO at these
  // fixed std140 offsets, and ucode_interpreter.vs.slang the vertex index
  // range. Keep them in sync.
  static_assert(offsetof(SystemConstants, tessellation_factor_range) == 512 &&
                    offsetof(SystemConstants,
                             tessellation_vertex_index_endian) == 528 &&
                    offsetof(SystemConstants,
                             tessellation_vertex_index_offset) == 532 &&
                    offsetof(SystemConstants, vertex_index_min_max) == 536,
                "Keep xenos_draw.glsli tessellation offsets in sync with "
                "SystemConstants");

  enum ConstantBuffer : uint32_t {
    kConstantBufferSystem,
    kConstantBufferFloatVertex,
    kConstantBufferFloatPixel,
    kConstantBufferBoolLoop,
    kConstantBufferFetch,

    kConstantBufferCount,
  };

  // The minimum limit for maxPerStageDescriptorStorageBuffers is 4, and for
  // maxStorageBufferRange it's 128 MB. These are the values of those limits on
  // Arm Mali as of November 2020. Xenia needs 512 MB shared memory to be bound,
  // therefore SSBOs must only be used for shared memory - all other storage
  // resources must be images or texel buffers.
  enum DescriptorSet : uint32_t {
    // According to the "Pipeline Layout Compatibility" section of the Vulkan
    // specification:
    // "Two pipeline layouts are defined to be "compatible for set N" if they
    //  were created with identically defined descriptor set layouts for sets
    //  zero through N, and if they were created with identical push constant
    //  ranges."
    // "Place the least frequently changing descriptor sets near the start of
    //  the pipeline layout, and place the descriptor sets representing the most
    //  frequently changing resources near the end. When pipelines are switched,
    //  only the descriptor set bindings that have been invalidated will need to
    //  be updated and the remainder of the descriptor set bindings will remain
    //  in place."
    // This is partially the reverse of the Direct3D 12's rule of placing the
    // most frequently changed descriptor sets in the beginning. Here all
    // descriptor sets with an immutable layout are placed first, in reverse
    // frequency of changing, and sets that may be different for different
    // pipeline states last.

    // Always the same descriptor set layouts for all pipeline layouts:

    // Never changed.
    kDescriptorSetSharedMemoryAndEdram,
    // Changed in case of changes in the data.
    kDescriptorSetConstants,

    // Mutable part of the pipeline layout:
    kDescriptorSetMutableLayoutsStart,

    // Rarely used at all, but may be changed at an unpredictable rate when
    // vertex textures are used (for example, for bones of an object, which may
    // consist of multiple draw commands with different materials).
    kDescriptorSetTexturesVertex = kDescriptorSetMutableLayoutsStart,
    // Per-material textures.
    kDescriptorSetTexturesPixel,

    kDescriptorSetCount,
  };
  static_assert(
      kDescriptorSetCount <= 4,
      "The number of descriptor sets used by translated shaders must be within "
      "the minimum Vulkan maxBoundDescriptorSets requirement of 4, which is "
      "the limit on most GPUs used in Android devices - Arm Mali, Imagination "
      "PowerVR, Qualcomm Adreno 6xx and older, as well as on old PC Nvidia "
      "drivers");
  // With Features::alpha_7e3_framebuffer_fetch, the RB_BLENDCONTROL of the 4
  // render targets, a block of one uint4 at binding 0, which the backend sets
  // per pipeline.
  static constexpr uint32_t kDescriptorSetBlendControl = kDescriptorSetCount;

  // "Xenia Emulator Microcode Translator".
  // https://github.com/KhronosGroup/SPIRV-Headers/blob/c43a43c7cc3af55910b9bec2a71e3e8a622443cf/include/spirv/spir-v.xml#L79
  static constexpr uint32_t kSpirvMagicToolId = 26;

  struct Features {
    explicit Features(const ui::vulkan::VulkanDevice* vulkan_device);
    explicit Features(bool all = false);

    unsigned int spirv_version;

    uint32_t max_storage_buffer_range;

    bool full_draw_index_uint32;

    bool vertex_pipeline_stores_and_atomics;
    bool fragment_stores_and_atomics;

    bool clip_distance;
    bool cull_distance;

    bool image_view_format_swizzle;

    bool signed_zero_inf_nan_preserve_float32;
    bool denorm_flush_to_zero_float32;
    bool rounding_mode_rte_float32;
    bool rounding_mode_rtz_float32 = false;

    bool demote_to_helper_invocation;

    // VK_EXT_shader_subgroup_vote, to decide predicated control flow for the
    // whole subgroup like the Xenos does for its vector.
    bool subgroup_vote = false;

    bool fragment_shader_barycentric;
    // The most interpolators the backend's geometry shader passes for precise
    // interpolation without barycentrics, 0 if it has no geometry shaders.
    uint32_t max_geometry_shader_interpolators = 0;
    // The most interpolators the vertex shader passes with a flat copy of each,
    // 0 to leave flat interpolators to precise interpolation.
    uint32_t max_flat_copy_interpolators = 0;
    // The most interpolators the backend's geometry shader passes with a flat
    // copy of each and the bounds of one, 0 if it has no geometry shaders.
    uint32_t max_bounds_interpolators = 0;

    bool allow_float_contraction = false;

    // A 2D fetch from a 3D or a stacked texture is a 3D fetch with Z from the
    // third source component. Shaders always bind 3D textures for their 2D
    // fetches too, and the modifications for draws having such a texture
    // translate the 2D fetches as 3D ones.
    bool fetch_2d_as_3d = false;

    // Guest texture bindings can be read with OpImageFetch, for filtering
    // 16-bit float textures byte by byte (see
    // texture_util::IsFloat16ByteFiltered).
    bool image_fetch = false;

    // The 7e3 render targets in the alpha companion mask of the modification
    // blend in the pixel shader with their current color read as the input
    // attachment of the same index instead of writing a companion. The
    // backend disables fixed-function blending for them and provides
    // kDescriptorSetBlendControl.
    bool alpha_7e3_framebuffer_fetch = false;

    // Pixel shaders have the specialization constants of
    // TextureStateSpecialization.
    bool texture_state_specialization = false;
  };

  SpirvShaderTranslator(const Features& features,
                        bool native_2x_msaa_with_attachments,
                        bool native_2x_msaa_no_attachments,
                        bool precise_interpolation,
                        // No defaults - a missing argument would shift the
                        // ones after it and silently take a wrong scale.
                        uint32_t draw_resolution_scale_x,
                        uint32_t draw_resolution_scale_y)
      : features_(features),
        native_2x_msaa_with_attachments_(native_2x_msaa_with_attachments),
        native_2x_msaa_no_attachments_(native_2x_msaa_no_attachments),
        precise_interpolation_(precise_interpolation),
        draw_resolution_scale_x_(draw_resolution_scale_x),
        draw_resolution_scale_y_(draw_resolution_scale_y) {}

  uint64_t GetDefaultVertexShaderModification(
      uint32_t dynamic_addressable_register_count,
      Shader::HostVertexShaderType host_vertex_shader_type =
          Shader::HostVertexShaderType::kVertex) const override;
  uint64_t GetDefaultPixelShaderModification(
      uint32_t dynamic_addressable_register_count) const override;

  // Feature set the translator emits for, so host helper shaders (e.g. the
  // built-in geometry shader) can match the SPIR-V version and float controls.
  const Features& features() const { return features_; }

  bool AreInterpolatorsFlat(Modification pixel_modification) const {
    return pixel_modification.pixel.interpolators_flat != 0;
  }
  // Precise interpolation without barycentrics, where the geometry shader
  // passes the first vertex's interpolators and which of their components are
  // equal at every vertex.
  bool UsesPreciseInterpolationGeometryShader(
      Modification pixel_modification) const {
    uint32_t interpolator_count =
        xe::bit_count(pixel_modification.pixel.interpolator_mask);
    return precise_interpolation_ && !features_.fragment_shader_barycentric &&
           interpolator_count &&
           interpolator_count <= features_.max_geometry_shader_interpolators;
  }
  // Flat interpolators without precise interpolation, taken from flat copies
  // of the interpolators the vertex or the geometry shader writes after them.
  bool UsesFlatInterpolatorCopies(Modification pixel_modification) const {
    uint32_t interpolator_count =
        xe::bit_count(pixel_modification.pixel.interpolator_mask);
    return AreInterpolatorsFlat(pixel_modification) &&
           !precise_interpolation_ && interpolator_count &&
           interpolator_count <= features_.max_flat_copy_interpolators;
  }

  // The interpolator the geometry shader passes the lowest and the highest
  // values of in the primitive, or UINT32_MAX. The highest value of a component
  // is first if point sampled fetches at it take the lower of two texels at the
  // boundary between them, not the higher.
  static uint32_t GetBoundsInterpolator(Modification pixel_modification) {
    return !pixel_modification.pixel.param_gen_enable &&
                   pixel_modification.pixel.param_gen_interpolator
               ? pixel_modification.pixel.param_gen_interpolator - 1
               : UINT32_MAX;
  }

  static constexpr uint32_t GetSharedMemoryStorageBufferCountLog2(
      uint32_t max_storage_buffer_range) {
    if (max_storage_buffer_range >= 512 * 1024 * 1024) {
      return 0;
    }
    if (max_storage_buffer_range >= 256 * 1024 * 1024) {
      return 1;
    }
    return 2;
  }
  uint32_t GetSharedMemoryStorageBufferCountLog2() const {
    return GetSharedMemoryStorageBufferCountLog2(
        features_.max_storage_buffer_range);
  }

  // Creates a special fragment shader without color outputs - this resets the
  // state of the translator.
  // Creates a synthetic depth-only fragment shader. When depth_stencil_mode is
  // a float24 mode, the shader reads gl_FragCoord.z, converts to float24, and
  // writes the result to gl_FragDepth.
  // input_modification is the modification of the pixel shader stood in for.
  // Its inputs are declared without being read so the signature links with
  // the stage before it.
  std::vector<uint8_t> CreateDepthOnlyFragmentShader(
      Modification::DepthStencilMode depth_stencil_mode =
          Modification::DepthStencilMode::kNoModifiers,
      bool zpd_total = false, uint64_t input_modification = 0);
  // The part of a pixel shader modification that decides its input signature,
  // the interpolator count and point coordinates, in a canonical form.
  static uint64_t GetPixelShaderInputModification(uint64_t modification);

  // Common functions useful not only for the translator, but also for EDRAM
  // emulation via conventional render targets.

  // Converts the color value externally clamped to [0, 31.875] to 7e3 floating
  // point, with zeros in bits 10:31, rounding half up as the render backend
  // does, or truncating.
  static spv::Id PreClampedFloat32To7e3(SpirvBuilder& builder,
                                        spv::Id f32_scalar,
                                        spv::Id ext_inst_glsl_std_450,
                                        bool truncate = false);
  // Same as PreClampedFloat32To7e3, but clamps the input to [0, 31.875].
  static spv::Id UnclampedFloat32To7e3(SpirvBuilder& builder,
                                       spv::Id f32_scalar,
                                       spv::Id ext_inst_glsl_std_450);
  // Packs the first component_count float components of a color as the render
  // backend stores a blending result in k_2_10_10_10_FLOAT, or in
  // k_2_10_10_10_FLOAT_AS_16_16_16_16 from the 16-bit fixed point with the 7e3
  // mantissa and the alpha truncated.
  static spv::Id ColorTo7e3Packed(SpirvBuilder& builder, const spv::Id* color,
                                  uint32_t component_count, bool as_16_16_16_16,
                                  spv::Id ext_inst_glsl_std_450);
  // A float scalar or vector to the int -32...32 fixed point of the 16-bit
  // fixed formats, x * 1024 rounded half up and clamped. NaN converts by its
  // sign like infinity.
  static spv::Id FloatToFixed16(SpirvBuilder& builder, spv::Id value,
                                spv::Id ext_inst_glsl_std_450);
  // floor(x + 0.5) of a float scalar or vector, exactly.
  static spv::Id RoundHalfUp(SpirvBuilder& builder, spv::Id value,
                             spv::Id ext_inst_glsl_std_450);
  // Converts the 7e3 number in bits [f10_shift, f10_shift + 10) to a 32-bit
  // float.
  static spv::Id Float7e3To32(SpirvBuilder& builder, spv::Id f10_uint_scalar,
                              uint32_t f10_shift, bool result_as_uint,
                              spv::Id ext_inst_glsl_std_450);
  // Converts the depth value externally clamped to the representable [0, 2)
  // range to 20e4 floating point, with zeros in bits 24:31, rounding to the
  // nearest even or towards zero. If remap_from_0_to_0_5 is true, it's assumed
  // that 0...1 is pre-remapped to 0...0.5 in the input.
  static spv::Id PreClampedDepthTo20e4(SpirvBuilder& builder,
                                       spv::Id f32_scalar,
                                       bool round_to_nearest_even,
                                       bool remap_from_0_to_0_5,
                                       spv::Id ext_inst_glsl_std_450);
  // Converts the 20e4 number in bits [f24_shift, f24_shift + 24) to a 32-bit
  // float.
  static spv::Id Depth20e4To32(SpirvBuilder& builder, spv::Id f24_uint_scalar,
                               uint32_t f24_shift, bool remap_to_0_to_0_5,
                               bool result_as_uint,
                               spv::Id ext_inst_glsl_std_450);
  // Piecewise-linear gamma conversions for k_8_8_8_8_GAMMA values stored as
  // linear UNORM16. Values may be scalars or vectors of up to 3 components.
  // Unless pre_saturated is true, inputs are clamped to [0, 1] (NaN to 0).
  // LinearToPWLGamma rounds the linear value to 10 bits first, as the render
  // backend does.
  static spv::Id PWLGammaToLinear(SpirvBuilder* builder_, spv::Id value,
                                  bool pre_saturated,
                                  spv::Id ext_inst_glsl_std_450);
  static spv::Id LinearToPWLGamma(SpirvBuilder* builder_, spv::Id value,
                                  bool pre_saturated,
                                  spv::Id ext_inst_glsl_std_450);
  // uint scalar or vector 10-bit linear to 8-bit gamma, the render target's
  // curve.
  static spv::Id Linear10ToPWLGamma8(SpirvBuilder& builder, spv::Id linear);

 protected:
  void Reset() override;

  uint32_t GetModificationRegisterCount() const override;

  void StartTranslation() override;

  std::vector<uint8_t> CompleteTranslation() override;

  void PostTranslation() override;

  void ProcessLabel(uint32_t cf_index) override;

  void ProcessExecInstructionBegin(const ParsedExecInstruction& instr) override;
  void ProcessExecInstructionEnd(const ParsedExecInstruction& instr) override;
  void ProcessLoopStartInstruction(
      const ParsedLoopStartInstruction& instr) override;
  void ProcessLoopEndInstruction(
      const ParsedLoopEndInstruction& instr) override;
  void ProcessJumpInstruction(const ParsedJumpInstruction& instr) override;
  void ProcessAllocInstruction(const ParsedAllocInstruction& instr,
                               uint8_t export_eM) override;

  void ProcessVertexFetchInstruction(
      const ParsedVertexFetchInstruction& instr) override;
  void ProcessTextureFetchInstruction(
      const ParsedTextureFetchInstruction& instr) override;
  void ProcessAluInstruction(
      const ParsedAluInstruction& instr,
      uint8_t memexport_eM_potentially_written_before) override;

 private:
  struct TextureBinding {
    uint32_t fetch_constant;
    // Stacked and 3D are separate TextureBindings.
    xenos::FetchOpDimension dimension;
    bool is_signed;

    spv::Id variable;
  };

  struct SamplerBinding {
    uint32_t fetch_constant;
    xenos::TextureFilter mag_filter;
    xenos::TextureFilter min_filter;
    xenos::TextureFilter mip_filter;
    xenos::AnisoFilter aniso_filter;

    spv::Id variable;
  };

  // Builder helpers.
  spv::Id SpirvSmearScalarResultOrConstant(spv::Id scalar, spv::Id vector_type);

  Modification GetSpirvShaderModification() const {
    return Modification(current_translation().modification());
  }

  bool IsSpirvVertexShader() const {
    return is_vertex_shader() &&
           !Shader::IsHostVertexShaderTypeDomain(
               GetSpirvShaderModification().vertex.host_vertex_shader_type);
  }
  bool IsSpirvTessEvalShader() const {
    return is_vertex_shader() &&
           Shader::IsHostVertexShaderTypeDomain(
               GetSpirvShaderModification().vertex.host_vertex_shader_type);
  }
  bool IsSpirvComputeShader() const {
    return is_vertex_shader() &&
           GetSpirvShaderModification().vertex.host_vertex_shader_type ==
               Shader::HostVertexShaderType::kMemExportCompute;
  }
  bool IsSpirvRectListAsTriangleStrip() const {
    return IsSpirvVertexShader() &&
           GetSpirvShaderModification().vertex.host_vertex_shader_type ==
               Shader::HostVertexShaderType::kRectangleListAsTriangleStrip;
  }

  // Whether predicated control flow is decided for the whole subgroup.
  bool UsesSubgroupVotes() const { return features_.subgroup_vote; }

  // Whether the shader binds 3D textures for its 2D fetches.
  bool AreFetches2DAs3DPossible() const { return features_.fetch_2d_as_3d; }
  // Whether the 2D fetches are translated as 3D ones.
  bool AreFetches2DAs3D() const {
    if (!AreFetches2DAs3DPossible()) {
      return false;
    }
    Modification modification = GetSpirvShaderModification();
    return (is_pixel_shader() ? modification.pixel.fetch_2d_as_3d
                              : modification.vertex.fetch_2d_as_3d) != 0;
  }

  bool IsFloat16ByteFilterUsed() const {
    if (!features_.image_fetch) {
      return false;
    }
    Modification modification = GetSpirvShaderModification();
    return (is_pixel_shader() ? modification.pixel.float16_byte_filter
                              : modification.vertex.float16_byte_filter) != 0;
  }

  bool IsZpdTotal() const {
    return GetSpirvShaderModification().pixel.zpd_total != 0;
  }

  bool IsExecutionModeEarlyFragmentTests() const {
    return is_pixel_shader() &&
           GetSpirvShaderModification().pixel.depth_stencil_mode ==
               Modification::DepthStencilMode::kEarlyHint &&
           !IsZpdTotal() && current_shader().implicit_early_z_write_allowed();
  }

  // Whether the current pixel shader should convert the depth to 20e4.
  bool DSV_IsWritingFloat24Depth() const {
    Modification::DepthStencilMode depth_stencil_mode =
        GetSpirvShaderModification().pixel.depth_stencil_mode;
    return depth_stencil_mode ==
               Modification::DepthStencilMode::kFloat24Truncating ||
           depth_stencil_mode == Modification::DepthStencilMode::
                                     kFloat24TruncatingPolygonOffset ||
           depth_stencil_mode ==
               Modification::DepthStencilMode::kFloat24Rounding ||
           depth_stencil_mode ==
               Modification::DepthStencilMode::kFloat24RoundingPolygonOffset;
  }
  // Whether the current pixel shader applies polygon offset via shader depth
  // output instead of fixed function bias.
  bool DSV_IsApplyingPolygonOffset() const {
    Modification::DepthStencilMode depth_stencil_mode =
        GetSpirvShaderModification().pixel.depth_stencil_mode;
    return depth_stencil_mode ==
               Modification::DepthStencilMode::kPolygonOffset ||
           depth_stencil_mode == Modification::DepthStencilMode::
                                     kFloat24TruncatingPolygonOffset ||
           depth_stencil_mode ==
               Modification::DepthStencilMode::kFloat24RoundingPolygonOffset;
  }
  // Whether the shader runs at sample frequency - when converting depth to
  // float24 from the rasterizer's own depth (not guest oDepth), each sample
  // needs its own depth value for intersections to be antialiased.
  bool IsSampleRate() const {
    return is_pixel_shader() && DSV_IsWritingFloat24Depth() &&
           !current_shader().writes_depth();
  }

  uint32_t GetModificationInterpolatorMask() const {
    Modification modification = GetSpirvShaderModification();
    return is_vertex_shader() ? modification.vertex.interpolator_mask
                              : modification.pixel.interpolator_mask;
  }

  // Returns UINT32_MAX if PsParamGen doesn't need to be written.
  uint32_t GetPsParamGenInterpolator() const;
  // Whether the PsParamGen position is truncated to the guest pixel's, rather
  // than keeping the host pixel's place within the guest pixel.
  bool IsPsParamGenPositionGuestPixel() const;
  // Whether the PsParamGen position is zero for all pixels to turn off the
  // dithering of shadow map lookups, whose pattern is only averaged out when
  // the result is read at the guest resolution.
  bool IsPsParamGenPositionDitheringDisabled() const;

  // Must be called before emitting any SPIR-V operations that must be in a
  // block in translator callbacks to ensure that if the last instruction added
  // was something like OpBranch - in this case, an unreachable block is
  // created.
  void EnsureBuildPointAvailable();

  void StartVertexOrTessEvalShaderBeforeMain();
  void StartVertexOrTessEvalShaderInMain();
  void CompleteVertexOrTessEvalShaderInMain();
  void ResetUcodeInvocationStateInMain();
  void ResetVertexShaderInvocationStateInMain();
  void WriteVertexIndexToRegister0(spv::Id vertex_index);
  // Wraps the index with the offset already added to 24 bits and clamps it to
  // VGT_MIN_VTX_INDX and VGT_MAX_VTX_INDX, as the vertex grouper does. Takes
  // and returns an int.
  spv::Id ClampVertexIndex(spv::Id vertex_index);

  void StartFragmentShaderBeforeMain();
  void StartFragmentShaderInMain();
  void CompleteFragmentShaderInMain();

  // Writes gl_FragDepth for FBO shaders that need explicit depth: guest oDepth,
  // float24 conversion, or the host RT decal bias path.
  void CompleteFragmentShader_DSV_DepthTo24Bit();

  // Which lanes pass a predicate check.
  enum class PredicateVote {
    // Each lane where the predicate matches.
    kPerLane,
    // The whole subgroup if the predicate matches in any lane.
    kAny,
    // The whole subgroup only if the predicate matches in all lanes.
    kAll,
  };
  // Whether the predicate equals the condition in any or in all lanes of the
  // subgroup.
  spv::Id SubgroupVotePredicate(bool condition, bool all);

  // Updates the current flow control condition (to be called in the beginning
  // of exec and in jumps), closing the previous conditionals if needed.
  // However, if the condition is not different, the instruction-level predicate
  // conditional also won't be closed - this must be checked separately if
  // needed (for example, in jumps).
  // With subgroup votes, a predicated exec runs if any lane passes, and a
  // predicated jump is taken only if all lanes pass.
  void UpdateExecConditionals(ParsedExecInstruction::Type type,
                              uint32_t bool_constant_index, bool condition,
                              bool is_jump = false);
  // Opens or reopens the predicate check conditional for the instruction.
  // Should be called before processing a non-control-flow instruction.
  void UpdateInstructionPredication(
      bool predicated, bool condition,
      PredicateVote vote = PredicateVote::kPerLane);
  // Closes the instruction-level predicate conditional if it's open, useful if
  // a control flow instruction needs to do some code which needs to respect the
  // current exec conditional, but can't itself be predicated.
  void CloseInstructionPredication();
  // Closes conditionals opened by exec and instructions within them (but not by
  // labels) and updates the state accordingly.
  void CloseExecConditionals();

  spv::Id GetStorageAddressingIndex(
      InstructionStorageAddressingMode addressing_mode, uint32_t storage_index,
      bool is_float_constant = false);
  // Loads unswizzled operand without sign modifiers as float4.
  spv::Id LoadOperandStorage(const InstructionOperand& operand);
  spv::Id ApplyOperandModifiers(spv::Id operand_value,
                                const InstructionOperand& original_operand,
                                bool invert_negate = false,
                                bool force_absolute = false);
  // Returns the requested components, with the operand's swizzle applied, in a
  // condensed form, but without negation / absolute value modifiers. The
  // storage is float4, no matter what the component count of original_operand
  // is (the storage will be either r# or c#, but the instruction may be
  // scalar).
  spv::Id GetUnmodifiedOperandComponents(
      spv::Id operand_storage, const InstructionOperand& original_operand,
      uint32_t components);
  spv::Id GetOperandComponents(spv::Id operand_storage,
                               const InstructionOperand& original_operand,
                               uint32_t components, bool invert_negate = false,
                               bool force_absolute = false) {
    return ApplyOperandModifiers(
        GetUnmodifiedOperandComponents(operand_storage, original_operand,
                                       components),
        original_operand, invert_negate, force_absolute);
  }
  // If components are identical, the same Id will be written to both outputs.
  void GetOperandScalarXY(spv::Id operand_storage,
                          const InstructionOperand& original_operand,
                          spv::Id& a_out, spv::Id& b_out,
                          bool invert_negate = false,
                          bool force_absolute = false);
  // Gets the absolute value of the loaded operand if it's not absolute already.
  spv::Id GetAbsoluteOperand(spv::Id operand_storage,
                             const InstructionOperand& original_operand);
  // The type of the value must be a float vector consisting of
  // xe::bit_count(result.GetUsedResultComponents()) elements, or (to replicate
  // a scalar into all used components) float, or the value can be spv::NoResult
  // if there's no result to store (like constants only).
  void StoreResult(const InstructionResult& result, spv::Id value);

  // For Shader Model 3 multiplication (+-0 or denormal * anything = +0),
  // replaces the value with +0 if the minimum of the two operands is 0. This
  // must be called with absolute values of operands - use GetAbsoluteOperand!
  spv::Id ZeroIfAnyOperandIsZero(spv::Id value, spv::Id operand_0_abs,
                                 spv::Id operand_1_abs);
  enum class ScalarEstimateOp : uint32_t {
    kRcp,
    kRsq,
    kSqrt,
    kExp,
    kLog,
  };
  // The scalar op of a float, the same as xenos::Rcp, Rsq, Sqrt, Exp or Log for
  // rounding-sensitive vertex shader results, and the host's elsewhere where
  // the extra instructions cost too much.
  spv::Id ScalarEstimate(ScalarEstimateOp op, spv::Id value);
  // Whether alu_round_toward_zero applies to the ALU operation being
  // translated. Unless the rounding mode does it, only to rounding-sensitive
  // vertex shader results since the extra instructions per operation are too
  // slow for all, and per pixel.
  bool RoundsTowardZero() const;
  // Whether the shader's rounding mode does it for the whole vertex or pixel
  // shader, with no extra instructions.
  bool RoundsTowardZeroInHardware() const;
  // Guest ALU sums and products of floats or float vectors, rounded toward
  // zero if RoundsTowardZero.
  spv::Id AluAdd(spv::Id a, spv::Id b);
  spv::Id AluSubtract(spv::Id a, spv::Id b);
  spv::Id AluMultiply(spv::Id a, spv::Id b);
  // Steps a sum or product of a and b rounded to nearest toward zero if its
  // exact error shows it rounded away, and saturates overflow.
  spv::Id RoundTowardZero(spv::Id rounded, spv::Id error, spv::Id a, spv::Id b);
  // Pack/unpack two floats as Xbox 360 extended-range float16, where exponent
  // 31 is a large finite value (up to +-131008), not Inf/NaN.
  // The lanes version returns them in a uint2 rather than one uint.
  spv::Id PackFloat16x2ExtendedRangeLanes(spv::Id float2_value);
  spv::Id PackFloat16x2ExtendedRange(spv::Id float2_value);
  spv::Id UnpackFloat16x2ExtendedRange(spv::Id packed_uint);
  // Normalized vertex components (uint, or int if signed) of the given widths
  // to float, truncated toward zero. Signed ones clamp to -1.
  spv::Id NormalizedToFloat(spv::Id value, bool is_signed, const int* widths,
                            uint32_t component_count);
  // A float scalar or vector to n-bit unorm (uint) the way the render backend
  // converts it: clamped, truncated to 23 fraction bits, then rounded half up.
  // NaN converts by its sign like infinity.
  spv::Id FloatToUnorm(spv::Id value, uint32_t bits);
  // A float3 in [0, 31.875] to the nearest 7e3 value as a float, halfway
  // rounding up, or truncated.
  spv::Id RoundTo7e3(spv::Id value, bool truncate);
  // The source color blended with the current color of a 7e3 render target
  // read through its input attachment, the alpha rounded to 2 bits.
  spv::Id Blend7e3WithFramebufferFetch(uint32_t color_target_index,
                                       spv::Id source);
  // Conditionally discard the current fragment. Changes the build point.
  void KillPixel(spv::Id condition,
                 uint8_t memexport_eM_potentially_written_before);
  // Return type is a xe::bit_count(result.GetUsedResultComponents())-component
  // float vector or a single float, depending on whether it's a reduction
  // instruction (check getTypeId of the result), or returns spv::NoResult if
  // nothing to store.
  spv::Id ProcessVectorAluOperation(
      const ParsedAluInstruction& instr,
      uint8_t memexport_eM_potentially_written_before, bool& predicate_written);
  // Returns a float value to write to the previous scalar register and to the
  // destination. If the return value is ps itself (in the retain_prev case),
  // returns spv::NoResult (handled as a special case, so if it's retain_prev,
  // but don't need to write to anywhere, no OpLoad(ps) will be done).
  spv::Id ProcessScalarAluOperation(
      const ParsedAluInstruction& instr,
      uint8_t memexport_eM_potentially_written_before, bool& predicate_written);

  // Perform endian swap of a uint scalar or vector.
  spv::Id EndianSwap32Uint(spv::Id value, spv::Id endian);
  // Perform endian swap of a uint4 vector.
  spv::Id EndianSwap128Uint4(spv::Id value, spv::Id endian);

  spv::Id LoadUint32FromSharedMemory(spv::Id address_dwords_int);
  // If `replace_mask` is provided, the bits specified in the mask will be
  // replaced with those from the value via OpAtomicAnd/Or.
  // Bits of `value` not in `replace_mask` will be ignored.
  void StoreUint32ToSharedMemory(spv::Id value, spv::Id address_dwords_int,
                                 spv::Id replace_mask = spv::NoResult);

  bool IsMemoryExportSupported() const {
    if (is_pixel_shader()) {
      return features_.fragment_stores_and_atomics;
    }
    return features_.vertex_pipeline_stores_and_atomics ||
           IsSpirvComputeShader();
  }

  bool IsMemoryExportUsed() const {
    return current_shader().memexport_eM_written() && IsMemoryExportSupported();
  }

  void ExportToMemory(uint8_t export_eM);

  size_t FindOrAddTextureBinding(uint32_t fetch_constant,
                                 xenos::FetchOpDimension dimension,
                                 bool is_signed);
  size_t FindOrAddSamplerBinding(uint32_t fetch_constant,
                                 xenos::TextureFilter mag_filter,
                                 xenos::TextureFilter min_filter,
                                 xenos::TextureFilter mip_filter,
                                 xenos::AnisoFilter aniso_filter);
  // With texture state specialization, the dword at the offset in
  // TextureStateSpecialization if the pipeline is specialized, otherwise
  // |value| loaded from the system constants.
  spv::Id SpecializeTextureState(spv::Id value, size_t specialization_offset);
  // `texture_parameters` need to be set up except for `sampler`, which will be
  // set internally, optionally doing linear interpolation between the an
  // existing value and the new one (the result location may be the same as for
  // the first lerp endpoint, but not across signedness).
  void SampleTexture(spv::Builder::TextureParameters& texture_parameters,
                     spv::ImageOperandsMask image_operands_mask,
                     spv::Id image_unsigned, spv::Id image_signed,
                     spv::Id sampler, spv::Id is_any_unsigned,
                     spv::Id is_any_signed, spv::Id& result_unsigned_out,
                     spv::Id& result_signed_out,
                     spv::Id lerp_factor = spv::NoResult,
                     spv::Id lerp_first_unsigned = spv::NoResult,
                     spv::Id lerp_first_signed = spv::NoResult);
  // Bilinear filtering of a texture texture_util::IsFloat16ByteFiltered
  // accepts at normalized coordinates, like the Xenos, from the unsigned
  // binding if any component is unsigned. Takes the clamp modes from the fetch
  // constant word 0.
  spv::Id SampleTextureFloat16Bytes(spv::Id coordinate_x, spv::Id coordinate_y,
                                    spv::Id image_unsigned,
                                    spv::Id image_signed,
                                    spv::Id is_any_unsigned,
                                    spv::Id fetch_constant_word_0);
  // `texture_parameters` need to be set up except for `sampler`, which will be
  // set internally.
  spv::Id QueryTextureLod(spv::Builder::TextureParameters& texture_parameters,
                          spv::Id image_unsigned, spv::Id image_signed,
                          spv::Id sampler, spv::Id is_all_signed);
  // The explicit LOD, or the bias of a computed one: the fetch constant's, the
  // register's (unless ignore_register_lod) and the instruction's.
  spv::Id TextureFetchLod(const ParsedTextureFetchInstruction& instr,
                          spv::Id fetch_constant_word_4_signed,
                          bool ignore_register_lod);
  // The floored `layer` of a stacked texture of `layer_count` layers (floats)
  // within it by the ClampMode `clamp_mode`, the border modes as the edge ones.
  spv::Id ClampStackedLayer(spv::Id layer, spv::Id layer_count,
                            spv::Id clamp_mode);
  // getBCF's lane 0 and lanes 1 to 3.
  void TextureBorderColorFrac(const ParsedTextureFetchInstruction& instr,
                              spv::Id& lane_0_out, spv::Id& lanes_1_3_out);

  spv::Id LoadMsaaSamplesFromFlags();
  // Adds the coverage before the depth/stencil test to the active ZPD counter.
  void AddMSAASamplesToZPDTotal();

  // Alpha to coverage helper - tests one sample.
  // coverage_out is modified to include this sample if it passes.
  void AlphaToMaskSample(bool initialize, uint32_t sample_index,
                         float threshold_base, spv::Id threshold_offset,
                         float threshold_offset_scale, spv::Id alpha,
                         spv::Id& coverage_out);
  // The RB_COLORCONTROL threshold offset of the guest pixel as a float.
  spv::Id AlphaToMaskThresholdOffset(spv::Id alpha_to_mask_constant);

  // Alpha to coverage main function.
  void AlphaToMask();

  Features features_;
  bool native_2x_msaa_with_attachments_;
  bool native_2x_msaa_no_attachments_;
  uint32_t draw_resolution_scale_x_;
  uint32_t draw_resolution_scale_y_;

  // Scale of the draw being translated. All position-dependent paths use
  // these. Only fetch offset scaling uses draw_resolution_scale_x_/y_ directly.
  bool IsCurrentDrawScaleNative() const {
    return is_pixel_shader() &&
           GetSpirvShaderModification().pixel.resolution_scale_native;
  }
  uint32_t GetCurrentDrawResolutionScaleX() const {
    return IsCurrentDrawScaleNative() ? 1 : draw_resolution_scale_x_;
  }
  uint32_t GetCurrentDrawResolutionScaleY() const {
    return IsCurrentDrawScaleNative() ? 1 : draw_resolution_scale_y_;
  }
  // Whether the main pixel shader runs at host pixels that may be away from the
  // guest pixel center.
  bool IsGuestPixelCenterCorrectionPossible() const;
  // Whether fetches at an interpolated coordinate may need the guest pixel
  // center. Point sampled fetches pick the guest texel sampled there, rather
  // than at the host pixel. Without texture_point_snap, only textures that
  // aren't resolution-scaled do, in draws that may be snapped to whole guest
  // pixels or have their vertices in guest pixels and don't minify the texture.
  // Filtered fetches use it to detect textures drawn one to one.
  bool IsGuestPixelCenterFetchNeeded() const;
  // Whether interpolants that may reach a vertex fetch address are taken at the
  // guest pixel center, rather than at the host pixel.
  bool IsGuestPixelCenterVertexFetchNeeded() const;
  // Whether a fetch may be of a noise texture tiled over the screen that
  // offsets other fetches, which is repeated for every host pixel.
  bool IsTiledNoiseFetchPossible() const;

  // The part of the X and Y offsets of the fetches of the texture in the shader
  // that moves the whole image, such as to line the texels up with the pixels,
  // rather than spaces the samples of a filter.
  std::array<float, 2> GetTextureAlignmentOffset(
      uint32_t fetch_constant_index) const;

  // A device and cvar constant, not draw state.
  bool precise_interpolation_;

  // Is currently writing the empty depth-only pixel shader.
  bool is_depth_only_fragment_shader_ = false;

  std::unique_ptr<SpirvBuilder> builder_;

  std::vector<spv::Id> id_vector_temp_;
  // For helper functions like operand loading, so they don't conflict with
  // id_vector_temp_ usage in bigger callbacks.
  std::vector<spv::Id> id_vector_temp_util_;
  std::vector<unsigned int> uint_vector_temp_;
  std::vector<unsigned int> uint_vector_temp_util_;

  spv::Id ext_inst_glsl_std_450_;

  spv::Id type_void_;

  union {
    struct {
      spv::Id type_bool_;
      spv::Id type_bool2_;
      spv::Id type_bool3_;
      spv::Id type_bool4_;
    };
    // Index = component count - 1.
    spv::Id type_bool_vectors_[4];
  };
  union {
    struct {
      spv::Id type_int_;
      spv::Id type_int2_;
      spv::Id type_int3_;
      spv::Id type_int4_;
    };
    spv::Id type_int_vectors_[4];
  };
  union {
    struct {
      spv::Id type_uint_;
      spv::Id type_uint2_;
      spv::Id type_uint3_;
      spv::Id type_uint4_;
    };
    spv::Id type_uint_vectors_[4];
  };
  union {
    struct {
      spv::Id type_float_;
      spv::Id type_float2_;
      spv::Id type_float3_;
      spv::Id type_float4_;
    };
    spv::Id type_float_vectors_[4];
  };

  spv::Id const_int_0_;
  spv::Id const_int4_0_;
  spv::Id const_uint_0_;
  spv::Id const_uint4_0_;
  union {
    struct {
      spv::Id const_float_0_;
      spv::Id const_float2_0_;
      spv::Id const_float3_0_;
      spv::Id const_float4_0_;
    };
    spv::Id const_float_vectors_0_[4];
  };
  union {
    struct {
      spv::Id const_float_1_;
      spv::Id const_float2_1_;
      spv::Id const_float3_1_;
      spv::Id const_float4_1_;
    };
    spv::Id const_float_vectors_1_[4];
  };
  // vec2(0.0, 1.0), to arbitrarily VectorShuffle non-constant and constant
  // components.
  spv::Id const_float2_0_1_;

  enum SystemConstantIndex : unsigned int {
    kSystemConstantFlags,
    kSystemConstantVertexIndexLoadAddress,
    kSystemConstantVertexIndexCount,
    kSystemConstantVertexIndexEndian,
    kSystemConstantVertexBaseIndex,
    kSystemConstantTexturesScissorSized,
    kSystemConstantGuardBandClipAdj,
    kSystemConstantNdcScale,
    kSystemConstantPointVertexDiameterMin,
    kSystemConstantNdcOffset,
    kSystemConstantPointVertexDiameterMax,
    kSystemConstantPointConstantDiameter,
    kSystemConstantPointScreenDiameterToNdcRadius,
    kSystemConstantTextureSwizzledSigns,
    kSystemConstantTextureSwizzles,
    kSystemConstantTexturesResolved,
    kSystemConstantAlphaTestReference,
    kSystemConstantAlphaToMask,
    kSystemConstantZpdCounterIndex,
    kSystemConstantTexturesFloat16ByteFilter,
    kSystemConstantGuardBandDiscardAdj,
    kSystemConstantColorExpBias,
    kSystemConstantEdramPolyOffsetFrontScale,
    kSystemConstantEdramPolyOffsetBackScale,
    kSystemConstantEdramPolyOffsetFrontOffset,
    kSystemConstantEdramPolyOffsetBackOffset,
    kSystemConstantEdramBlendConstant,
    kSystemConstantUserClipPlanes,
    kSystemConstantTessellationFactorRange,
    kSystemConstantTessellationVertexIndexEndian,
    kSystemConstantTessellationVertexIndexOffset,
    kSystemConstantVertexIndexMinMax,
    kSystemConstantInterpreterUcodeBaseDwords,
    kSystemConstantInterpreterCfInstrCount,
    kSystemConstantInterpolatorsFlat,
    kSystemConstantTextureIntegerScaleBits,
    kSystemConstantParamGenWindowOffset,
    kSystemConstantColorAlphaExpBias,
    kSystemConstantColorUnormMax,
    kSystemConstantRectSnapNdcToGuestScale,
  };
  spv::Id uniform_system_constants_;
  spv::Id uniform_float_constants_;
  spv::Id uniform_bool_loop_constants_;
  spv::Id uniform_fetch_constants_;

  spv::Id buffers_shared_memory_;
  spv::Id buffer_zpd_counter_;

  // Not using combined images and samplers because
  // maxPerStageDescriptorSamplers is often lower than
  // maxPerStageDescriptorSampledImages, and for every fetch constant, there
  // are, for regular fetches, two bindings (unsigned and signed).
  std::vector<TextureBinding> texture_bindings_;
  std::vector<SamplerBinding> sampler_bindings_;

  // VS as VS only - int.
  spv::Id input_vertex_index_;
  // VS as TES only - per-control-point float array carrying the patch/control
  // point index computed by the host vertex and hull shaders.
  spv::Id input_control_point_index_;
  // VS as TES only - float3 (barycentric coordinates).
  spv::Id input_tess_coord_;
  // PS, only when needed - float2.
  spv::Id input_point_coordinates_;
  // PS, only when needed - float4.
  spv::Id input_fragment_coordinates_;
  // PS, only when needed - bool.
  spv::Id input_front_facing_;
  // PS, only when needed - int[1].
  spv::Id input_sample_mask_;

  // PS, barycentric coordinate inputs (when fragment_shader_barycentric is
  // enabled) - float3.
  spv::Id input_barycentric_coord_;
  spv::Id input_barycentric_coord_no_persp_;

  // PS, per-vertex interpolator arrays for barycentric interpolation (when
  // fragment_shader_barycentric is enabled). Stores the array variable
  // (float4[3]) for each interpolator.
  std::array<spv::Id, xenos::kMaxInterpolators> input_interpolators_per_vertex_;

  // PS, the first vertex's interpolators (float4), from the geometry shader
  // with precise interpolation or the flat copies, and with precise
  // interpolation which components are equal (uint2, 4 bits per interpolator
  // in mask order).
  std::array<spv::Id, xenos::kMaxInterpolators>
      input_interpolators_first_vertex_;
  spv::Id input_interpolators_equal_;

  // PS, the bounds (float4) of the interpolator from GetBoundsInterpolator in
  // the primitive, in the order described there.
  std::array<spv::Id, 2> input_interpolator_bounds_;

  // The specialization constant for each dword of TextureStateSpecialization,
  // spv::NoResult until something uses it.
  std::array<spv::Id, sizeof(TextureStateSpecialization) / sizeof(uint32_t)>
      spec_constants_texture_state_;

  // VS output or PS input, only the ones that are needed (spv::NoResult for the
  // unneeded interpolators), indexed by the guest interpolator index - float4.
  // The Qualcomm Adreno driver has strict requirements for stage linkage - as
  // Xenia uses separate variables, not an array (so the interpolation
  // qualifiers can be applied to each element separately), the interpolators
  // must also be separate variables in the other stage, including the geometry
  // shader (not just an array assuming that consecutive locations will be
  // linked as consecutive array elements, on Qualcomm, they won't be linked at
  // all).
  std::array<spv::Id, xenos::kMaxInterpolators> input_output_interpolators_;

  // VS, only for HostVertexShaderType::kPointListAsTriangleStrip when needed
  // for the PS - float2.
  spv::Id output_point_coordinates_;
  // VS, only when needed - float.
  spv::Id output_point_size_;
  // VS, the flat copies of the interpolators - float4.
  std::array<spv::Id, xenos::kMaxInterpolators>
      output_interpolators_first_vertex_;

  enum OutputPerVertexMember : unsigned int {
    kOutputPerVertexMemberPosition,
    kOutputPerVertexMemberCount,
  };
  spv::Id output_per_vertex_;
  unsigned int output_per_vertex_clip_distance_member_index_ = 0;
  unsigned int output_per_vertex_cull_distance_member_index_ = 0;

  // VS, only for HostVertexShaderType::kRectangleListAsTriangleStrip.
  bool main_vertex_rect_list_as_triangle_strip_ = false;
  // uint (lower 2 bits of the expanded host vertex index).
  spv::Id var_main_rect_list_strip_vertex_;
  // int3 (guest indices for the 3 rectangle vertices after base addition).
  spv::Id var_main_rect_list_guest_vertex_indices_;
  // float4[3] (guest clip-space positions for the 3 rectangle vertices).
  spv::Id var_main_rect_list_guest_positions_;
  // For used interpolators only: float4[3].
  std::array<spv::Id, xenos::kMaxInterpolators>
      var_main_rect_list_guest_interpolators_;

  // Function-scoped variables for fragment color data, so that color values
  // can be read back (e.g., for alpha test). Copied to output_fragment_data_ at
  // the end of the shader.
  std::array<spv::Id, xenos::kMaxColorRenderTargets>
      output_or_var_fragment_data_;

  // Actual framebuffer color attachment outputs (Output storage).
  // These are write-only and populated at the end of the shader from
  // output_or_var_fragment_data_.
  std::array<spv::Id, xenos::kMaxColorRenderTargets> output_fragment_data_;
  // The same color for the 2-bit alpha companion of a 7e3 render
  // target, at location 4 + index.
  std::array<spv::Id, xenos::kMaxColorRenderTargets> output_fragment_alpha_7e3_;
  // With Features::alpha_7e3_framebuffer_fetch, the input attachment
  // reading the current color of a 7e3 render target.
  std::array<spv::Id, xenos::kMaxColorRenderTargets> input_fragment_data_7e3_;
  // With the input attachments, kDescriptorSetBlendControl.
  spv::Id uniform_blend_control_;
  // RT0's index 1 output for dual-source blending.
  spv::Id output_fragment_data_rt0_blend_source_;

  // Function-scoped staging variable for guest oDepth writes, copied to
  // output_fragment_depth_ at the end of the shader (remapping guest 0...1 to
  // host 0...0.5 when the depth format is float24).
  spv::Id output_or_var_fragment_depth_;

  // Actual gl_FragDepth Output.
  // Written at the end of the pixel shader from output_or_var_fragment_depth_.
  spv::Id output_fragment_depth_;
  // Raster depth and derivatives taken at the start of the shader for the host
  // RT decal path.
  spv::Id main_fbo_depth_unbiased_;
  std::array<spv::Id, 2> main_fbo_depth_derivatives_;

  // Fragment shader sample mask output (gl_SampleMask), for alpha-to-coverage.
  spv::Id output_fragment_sample_mask_;

  std::vector<spv::Id> main_interface_;
  spv::Function* function_main_;
  spv::Id main_system_constant_flags_;
  // bool.
  spv::Id var_main_predicate_;
  // uint4.
  spv::Id var_main_loop_count_;
  // int4.
  spv::Id var_main_loop_address_;
  // int.
  spv::Id var_main_address_register_;
  // float.
  spv::Id var_main_previous_scalar_;
  // `base + index * stride` in dwords from the last vfetch_full as it may be
  // needed by vfetch_mini - int.
  spv::Id var_main_vfetch_address_;
  // Exclusive end (base + size) in dwords of the last vfetch_full's buffer, for
  // clamping out-of-bounds words to 0 in both it and its vfetch_mini - int.
  spv::Id var_main_vfetch_bound_;
  // float.
  spv::Id var_main_tfetch_lod_;
  // float3.
  spv::Id var_main_tfetch_gradients_h_;
  spv::Id var_main_tfetch_gradients_v_;
  // uint4[32] coefficients for ScalarEstimate, created on first use.
  std::array<spv::Id, size_t(ScalarEstimateOp::kLog) + 1>
      var_main_estimate_coefficients_;
  // float4[register_count()].
  spv::Id var_main_registers_;
  // Components of registers 0-15, 4 bits per register, that still hold the
  // interpolant they were initialized with.
  uint64_t main_interpolators_unmodified_;
  // float4 each, the interpolant at the guest pixel center minus at the host
  // pixel, for IsGuestPixelCenterFetchNeeded.
  std::array<spv::Id, xenos::kMaxInterpolators>
      var_main_interpolator_guest_center_deltas_;

  // Guest instruction bisect, snapshotting a register to color 0.
  bool BisectTargetsCurrentShader() const;
  bool BisectSkipsInstruction();
  void BisectSnapshotAfterInstruction();
  void BisectStoreSnapshot();
  void BisectOverrideColorOutput();
  uint32_t bisect_instruction_index_;
  uint32_t bisect_current_instruction_;
  bool bisect_snapshot_emitted_;
  // float4 holding the watched register at the chosen instruction.
  spv::Id var_main_bisect_snapshot_;
  // Memory export variables are created only when needed.
  // float4.
  spv::Id var_main_memexport_address_;
  // Each is float4.
  spv::Id var_main_memexport_data_[ucode::kMaxMemExportElementCount];
  // Bit field of which eM# elements have been written so far by the invocation
  // since the last memory write - uint.
  spv::Id var_main_memexport_data_written_;
  // If memory export is disabled in certain invocations or (if emulating some
  // primitive types without a geometry shader) at specific guest vertex loop
  // iterations because the translated shader is executed multiple times for the
  // same guest vertex or pixel, this contains whether memory export is allowed
  // in the current execution of the translated code.
  // bool.
  spv::Id main_memexport_allowed_;
  // VS only - float3 (special exports).
  spv::Id var_main_point_size_edge_flag_kill_vertex_;
  // PS, only when needed - bool.
  spv::Id var_main_kill_pixel_;
  // PS, when writing to color render targets - uint.
  // Whether color buffers have been written to, if not written on the taken
  // execution path, don't export according to Direct3D 9 register documentation
  // (some games rely on this behavior).
  spv::Id var_main_color_written_;
  // Hybrid ZPD query coverage before the depth/stencil test, from
  // SampleMaskIn, narrowed by alpha to coverage.
  spv::Id var_main_zpd_coverage_;
  spv::Block* main_loop_header_;
  spv::Block* main_loop_continue_;
  spv::Block* main_loop_merge_;
  spv::Id main_loop_pc_next_;
  // VS only, for HostVertexShaderType::kRectangleListAsTriangleStrip.
  spv::Block* main_rect_list_loop_header_;
  spv::Block* main_rect_list_loop_continue_;
  spv::Block* main_rect_list_loop_merge_;
  // int (0..2), OpPhi in main_rect_list_loop_header_.
  spv::Id main_rect_list_loop_vertex_index_;
  // int, produced in main_rect_list_loop_continue_ and consumed by the OpPhi in
  // main_rect_list_loop_header_.
  spv::Id main_rect_list_loop_vertex_index_next_;
  spv::Block* main_switch_header_;
  std::unique_ptr<spv::Instruction> main_switch_op_;
  spv::Block* main_switch_merge_;
  std::vector<spv::Id> main_switch_next_pc_phi_operands_;

  // If the exec bool constant / predicate conditional is open, block after it
  // (not added to the function yet).
  spv::Block* cf_exec_conditional_merge_;
  // If the instruction-level predicate conditional is open, block after it (not
  // added to the function yet).
  spv::Block* cf_instruction_predicate_merge_;
  // When cf_exec_conditional_merge_ is not null:
  // If the current exec conditional is based on a bool constant: the number of
  // the bool constant.
  // If it's based on the predicate value: kCfExecBoolConstantPredicate.
  uint32_t cf_exec_bool_constant_or_predicate_;
  static constexpr uint32_t kCfExecBoolConstantPredicate = UINT32_MAX;
  // When cf_exec_conditional_merge_ is not null, the expected bool constant or
  // predicate value for the current exec conditional.
  bool cf_exec_condition_;
  // Which lanes pass the exec conditional when it's based on the predicate.
  PredicateVote cf_exec_predicate_vote_ = PredicateVote::kPerLane;
  // When cf_instruction_predicate_merge_ is not null, the expected predicate
  // value for the current or the last instruction.
  bool cf_instruction_predicate_condition_;
  // Which lanes pass the instruction-level conditional when it's open.
  PredicateVote cf_instruction_predicate_vote_ = PredicateVote::kPerLane;
  // Whether there was a `setp` in the current exec before the current
  // instruction, thus instruction-level predicate value can be different than
  // the exec-level predicate value, and can't merge two execs with the same
  // predicate condition anymore.
  bool cf_exec_predicate_written_;

  // Whether the result of the ALU operation being translated is
  // rounding-sensitive (see Shader::IsAluVectorResultRoundingSensitive).
  bool alu_op_result_rounding_sensitive_ = false;
};

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_SPIRV_SHADER_TRANSLATOR_H_
