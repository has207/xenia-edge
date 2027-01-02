/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2023 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/draw_util.h"

#include <algorithm>
#include <cfloat>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/memory.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/texture_address.h"
#include "xenia/gpu/texture_cache.h"
#include "xenia/ui/graphics_util.h"

// Very prominent in 545407F2.
DEFINE_bool(log_draws, false,
            "Log every draw with its primitive type, vertex count and "
            "shader hashes.",
            "GPU.Debug");

DEFINE_bool(log_resolves, false,
            "Log every resolve copy with its destination, size and sample "
            "count.",
            "GPU.Debug");

DEFINE_bool(
    resolve_resolution_scale_fill_half_pixel_offset, false,
    "When using resolution scaling, apply the hack that stretches the first "
    "surely covered host pixel in the left and top sides of render target "
    "resolve areas to eliminate the gap caused by the half-pixel offset. "
    "Full-screen passes drawn as rectangles or single quads cover whole guest "
    "pixels without it. It overwrites the resolved contents there, such as "
    "saved depth.",
    "GPU");
UPDATE_from_bool(resolve_resolution_scale_fill_half_pixel_offset, 2026, 12, 8,
                 5, true);

DEFINE_bool(
    depth_bias_shader_offset, false,
    "Route decal host render target draws with polygon offset through shader "
    "depth. This avoids Z-fighting in games that rely on tiny depth bias "
    "values that host fixed function depth bias cannot reproduce reliably."
    "This likely causes some minor performance penalty, but the cost should "
    "be minimal if only a small portion of the scene is affected.",
    "GPU");

namespace xe {
namespace gpu {
namespace draw_util {

bool IsRasterizationPotentiallyDone(const RegisterFile& regs,
                                    bool primitive_polygonal) {
  // The sample counters live in the RB with depth/stencil testing.
  // kNoOperation and kCopy don't count. D3D sits in kCopy during
  // EVENT_WRITE_ZPD, which only snapshots the running counters.
  xenos::EdramMode edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode != xenos::EdramMode::kColorDepth &&
      edram_mode != xenos::EdramMode::kDepthOnly) {
    return false;
  }
  if (regs.Get<reg::SQ_PROGRAM_CNTL>().vs_export_mode ==
          xenos::VertexShaderExportMode::kMultipass ||
      !regs.Get<reg::RB_SURFACE_INFO>().surface_pitch) {
    return false;
  }
  // Geometry killed after hi-Z only feeds the VIZ survey. Without an ID,
  // nothing consumes it but the faked screen-extents.
  // TODO(boma): Once screen-extent queries are emulated, these type of draws
  // have to rasterize so the extents can come back empty.
  if (regs.Get<reg::PA_SC_VIZ_QUERY>().kill_pix_post_hi_z &&
      !IsVIZSurveyDraw(regs)) {
    return false;
  }
  // Quantization modes past 1 pixel (5, 6 and 7, at every rounding mode)
  // rasterize nothing.
  if (regs.Get<reg::PA_SU_VTX_CNTL>().quant_mode >
      xenos::VertexQuantization::k_1) {
    return false;
  }
  if (primitive_polygonal) {
    auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
    if (pa_su_sc_mode_cntl.cull_front && pa_su_sc_mode_cntl.cull_back) {
      // Both faces are culled.
      return false;
    }
  }
  return true;
}

bool IsVIZSurveyDraw(const RegisterFile& regs) {
  auto pa_sc_viz_query = regs.Get<reg::PA_SC_VIZ_QUERY>();
  return cvars::occlusion_query_viz && pa_sc_viz_query.viz_query_ena &&
         pa_sc_viz_query.kill_pix_post_hi_z;
}

reg::RB_DEPTHCONTROL GetNormalizedDepthControl(const RegisterFile& regs) {
  xenos::EdramMode edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode != xenos::EdramMode::kColorDepth &&
      edram_mode != xenos::EdramMode::kDepthOnly) {
    // Both depth and stencil disabled (EDRAM depth and stencil ignored).
    reg::RB_DEPTHCONTROL disabled;
    disabled.value = 0;
    return disabled;
  }
  reg::RB_DEPTHCONTROL depthcontrol = regs.Get<reg::RB_DEPTHCONTROL>();
  if (IsVIZSurveyDraw(regs)) {
    // VIZ surveys just test, never write.
    // Nothing rejects them with hi-Z off.
    depthcontrol.z_write_enable = 0;
    depthcontrol.stencil_enable = 0;
    // TODO(boma): For now, surveys use per-sample depth tests when hi-Z is on.
    if (!regs.Get<reg::RB_HIZCONTROL>().hiz_enable) {
      depthcontrol.z_enable = 0;
    }
  }
  // For more reliable skipping of depth render target management for draws not
  // requiring depth.
  if (depthcontrol.z_enable && !depthcontrol.z_write_enable &&
      depthcontrol.zfunc == xenos::CompareFunction::kAlways) {
    depthcontrol.z_enable = 0;
  }
  // Same for stencil that always passes and writes nothing on either face.
  // 425307D9 binds such a stencil buffer at 0 for its upscale to a 1280x720
  // target at 630, and as a used render target it clamped the color range to
  // the 630 tiles between the bases.
  if (depthcontrol.stencil_enable) {
    auto stencil_inert = [&depthcontrol](xenos::CompareFunction func,
                                         xenos::StencilOp zpass,
                                         xenos::StencilOp zfail,
                                         reg::RB_STENCILREFMASK ref_mask) {
      return func == xenos::CompareFunction::kAlways &&
             (!ref_mask.stencilwritemask ||
              (zpass == xenos::StencilOp::kKeep &&
               (!depthcontrol.z_enable || zfail == xenos::StencilOp::kKeep)));
    };
    if (stencil_inert(depthcontrol.stencilfunc, depthcontrol.stencilzpass,
                      depthcontrol.stencilzfail,
                      regs.Get<reg::RB_STENCILREFMASK>()) &&
        (!depthcontrol.backface_enable ||
         stencil_inert(depthcontrol.stencilfunc_bf,
                       depthcontrol.stencilzpass_bf,
                       depthcontrol.stencilzfail_bf,
                       regs.Get<reg::RB_STENCILREFMASK>(
                           XE_GPU_REG_RB_STENCILREFMASK_BF)))) {
      depthcontrol.stencil_enable = 0;
    }
  }
  return depthcontrol;
}

bool GetHostDepthPolygonOffsetIfNeeded(
    const RegisterFile& regs, bool primitive_polygonal,
    reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask,
    HostDepthPolygonOffset& polygon_offset_out) {
  polygon_offset_out = {};
  if (!cvars::depth_bias_shader_offset) {
    return false;
  }

  const xenos::CompareFunction zfunc = normalized_depth_control.zfunc;
  // Keep this on the decal-style redraws that need it. Larger use of shader
  // depth changes early-Z and coverage behavior in places like hair, foliage,
  // and stencil masked effects.
  if (!primitive_polygonal || !normalized_depth_control.z_enable ||
      !(zfunc == xenos::CompareFunction::kLessEqual ||
        zfunc == xenos::CompareFunction::kGreaterEqual) ||
      !normalized_color_mask || normalized_depth_control.stencil_enable ||
      regs.Get<reg::RB_COLORCONTROL>().alpha_to_mask_enable) {
    return false;
  }

  auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  if (pa_su_sc_mode_cntl.poly_offset_front_enable) {
    polygon_offset_out.front_scale =
        regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE);
    polygon_offset_out.front_offset =
        regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET);
  }
  if (pa_su_sc_mode_cntl.poly_offset_back_enable) {
    polygon_offset_out.back_scale =
        regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_SCALE);
    polygon_offset_out.back_offset =
        regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_OFFSET);
  }

  if (!polygon_offset_out.front_scale && !polygon_offset_out.front_offset &&
      !polygon_offset_out.back_scale && !polygon_offset_out.back_offset) {
    return false;
  }

  polygon_offset_out.front_scale *= xenos::kPolygonOffsetScaleSubpixelUnit;
  polygon_offset_out.back_scale *= xenos::kPolygonOffsetScaleSubpixelUnit;
  if (regs.Get<reg::RB_DEPTH_INFO>().depth_format ==
      xenos::DepthRenderTargetFormat::kD24FS8) {
    polygon_offset_out.front_offset *= 0.5f;
    polygon_offset_out.back_offset *= 0.5f;
  }
  return true;
}

// https://docs.microsoft.com/en-us/windows/win32/api/d3d11/ne-d3d11-d3d11_standard_multisample_quality_levels
constexpr int8_t kD3D10StandardSamplePositions2x[2][2] = {{4, 4}, {-4, -4}};
constexpr int8_t kD3D10StandardSamplePositions4x[4][2] = {
    {-2, -6}, {6, -2}, {-6, 2}, {2, 6}};

uint32_t GetHostSampleXenosPositions(xenos::MsaaSamples msaa_samples,
                                     bool native_2x,
                                     int8_t (*positions_out)[2]) {
  assert_true(msaa_samples == xenos::MsaaSamples::k2X ||
              msaa_samples == xenos::MsaaSamples::k4X);

  static constexpr uint32_t kSampleRemap2x[2] = {1, 0};
  static constexpr uint32_t kSampleRemap2xAs4x[4] = {0, 1, 0, 1};
  static constexpr uint32_t kSampleRemap4x[4] = {0, 1, 2, 3};

  const int8_t (*xenos_positions)[2];
  const uint32_t* sample_remap;
  uint32_t host_sample_count;

  if (msaa_samples == xenos::MsaaSamples::k4X) {
    xenos_positions = kXenosSamplePositions4x;
    sample_remap = kSampleRemap4x;
    host_sample_count = 4;
  } else {
    xenos_positions = kXenosSamplePositions2x;
    sample_remap = native_2x ? kSampleRemap2x : kSampleRemap2xAs4x;
    host_sample_count = native_2x ? 2 : 4;
  }

  for (uint32_t i = 0; i < host_sample_count; ++i) {
    const int8_t* position = xenos_positions[sample_remap[i]];
    positions_out[i][0] = position[0];
    positions_out[i][1] = position[1];
  }

  return host_sample_count;
}

void GetPreferredFacePolygonOffset(const RegisterFile& regs,
                                   bool primitive_polygonal, float& scale_out,
                                   float& offset_out) {
  float scale = 0.0f, offset = 0.0f;
  auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  if (primitive_polygonal) {
    // Prefer the front polygon offset because in general, front faces are the
    // ones that are rendered (except for shadow volumes).
    if (pa_su_sc_mode_cntl.poly_offset_front_enable &&
        !pa_su_sc_mode_cntl.cull_front) {
      scale = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE);
      offset = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET);
      scale = roundToNearestOrderOfMagnitude(scale);
    }
    if (pa_su_sc_mode_cntl.poly_offset_back_enable &&
        !pa_su_sc_mode_cntl.cull_back && !scale && !offset) {
      scale = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_SCALE);
      offset = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_OFFSET);
    }
  } else {
    // Non-triangle primitives use the front offset, but it's toggled via
    // poly_offset_para_enable.
    if (pa_su_sc_mode_cntl.poly_offset_para_enable) {
      scale = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE);
      offset = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET);
    }
  }
  scale_out = scale;
  offset_out = offset;
}

bool IsPixelShaderNeededWithRasterization(const Shader& shader,
                                          const RegisterFile& regs) {
  assert_true(shader.type() == xenos::ShaderType::kPixel);
  assert_true(shader.is_ucode_analyzed());

  // See xenos::EdramMode for explanation why the pixel shader is only used when
  // it's kColorDepth here.
  if (regs.Get<reg::RB_MODECONTROL>().edram_mode !=
      xenos::EdramMode::kColorDepth) {
    return false;
  }

  // Surveys just count coverage.
  // Real hardware kills them before the shader anyway.
  if (IsVIZSurveyDraw(regs)) {
    return false;
  }

  // Discarding (explicitly or through alphatest or alpha to coverage) has side
  // effects on pixel counting.
  //
  // Depth output only really matters if depth test is active, but it's used
  // extremely rarely, and pretty much always intentionally - for simplicity,
  // consider it as always mattering.
  //
  // Memory export is an obvious intentional side effect.
  if (shader.kills_pixels() || shader.writes_depth() ||
      shader.memexport_eM_written() ||
      (shader.writes_color_target(0) &&
       DoesCoverageDependOnAlpha(regs.Get<reg::RB_COLORCONTROL>()))) {
    return true;
  }

  // Check if a color target is actually written.
  uint32_t rb_color_mask = regs[XE_GPU_REG_RB_COLOR_MASK];
  uint32_t rts_remaining = shader.writes_color_targets();
  uint32_t rt_index;
  while (xe::bit_scan_forward(rts_remaining, &rt_index)) {
    rts_remaining &= ~(uint32_t(1) << rt_index);
    uint32_t format_component_count = GetColorRenderTargetFormatComponentCount(
        regs.Get<reg::RB_COLOR_INFO>(
                reg::RB_COLOR_INFO::rt_register_indices[rt_index])
            .color_format);
    if ((rb_color_mask >> (rt_index * 4)) &
        ((uint32_t(1) << format_component_count) - 1)) {
      return true;
    }
  }

  // Only depth / stencil passthrough potentially.
  return false;
}

bool IsFetch2DFrom3D(const Shader& shader, const RegisterFile& regs) {
  for (const Shader::TextureBinding& binding : shader.texture_bindings()) {
    const ParsedTextureFetchInstruction& fetch_instr = binding.fetch_instr;
    if (fetch_instr.dimension != xenos::FetchOpDimension::k2D ||
        (fetch_instr.opcode != ucode::FetchOpcode::kTextureFetch &&
         fetch_instr.opcode != ucode::FetchOpcode::kGetTextureComputedLod)) {
      continue;
    }
    xenos::xe_gpu_texture_fetch_t fetch =
        regs.GetTextureFetch(binding.fetch_constant);
    if (fetch.dimension == xenos::DataDimension::k3D ||
        (fetch.dimension == xenos::DataDimension::k2DOrStacked &&
         fetch.stacked && fetch.size_2d.stack_depth)) {
      return true;
    }
  }
  return false;
}

bool IsFloat16ByteFilterUsed(const Shader& shader, const RegisterFile& regs) {
  for (const Shader::TextureBinding& binding : shader.texture_bindings()) {
    const ParsedTextureFetchInstruction& fetch_instr = binding.fetch_instr;
    if (fetch_instr.opcode != ucode::FetchOpcode::kTextureFetch ||
        fetch_instr.dimension != xenos::FetchOpDimension::k2D) {
      continue;
    }
    xenos::xe_gpu_texture_fetch_t fetch =
        regs.GetTextureFetch(binding.fetch_constant);
    xenos::TextureFilter mag_filter =
        fetch_instr.attributes.mag_filter ==
                xenos::TextureFilter::kUseFetchConst
            ? fetch.mag_filter
            : fetch_instr.attributes.mag_filter;
    xenos::TextureFilter min_filter =
        fetch_instr.attributes.min_filter ==
                xenos::TextureFilter::kUseFetchConst
            ? fetch.min_filter
            : fetch_instr.attributes.min_filter;
    if (mag_filter == xenos::TextureFilter::kLinear &&
        min_filter == xenos::TextureFilter::kLinear &&
        texture_util::IsFloat16ByteFiltered(fetch)) {
      return true;
    }
  }
  return false;
}

// chrispy: todo, the int/float divides and the nan-checked mins show up
// relatively high on uprof when i uc to 1.7ghz
void GetHostViewportInfo(GetViewportInfoArgs* XE_RESTRICT args,
                         ViewportInfo& viewport_info_out) {
  assert_not_zero(args->draw_resolution_scale_x);
  assert_not_zero(args->draw_resolution_scale_y);

  // A vertex position goes the following path:
  //
  // = Vertex shader output in clip space, (-w, -w, 0) ... (w, w, w) for
  //   Direct3D or (-w, -w, -w) ... (w, w, w) for OpenGL.
  // > Clipping to the boundaries of the clip space if enabled.
  // > Division by W if not pre-divided.
  // = Normalized device coordinates, (-1, -1, 0) ... (1, 1, 1) for Direct3D or
  //   (-1, -1, -1) ... (1, 1, 1) for OpenGL.
  // > Viewport scaling.
  // > Viewport, window and half-pixel offsetting.
  // = Actual position in render target pixels used for rasterization and depth
  //   buffer coordinates.
  //
  // On modern PC graphics APIs, all drawing is done with clipping enabled (only
  // Z clipping can be replaced with viewport depth range clamping).
  //
  // On the Xbox 360, however, there are two cases:
  //
  // - Clipping is enabled:
  //
  //   Drawing "as normal", primarily for the game world. Draws are clipped in
  //   Z to 0 <= z <= w or -w <= z <= w. In X and Y they're clipped to the
  //   guard band (|x| <= PA_CL_GB_HORZ_CLIP_ADJ * w,
  //   |y| <= PA_CL_GB_VERT_CLIP_ADJ * w) rather than to the viewport.
  //
  //   Ideally all offsets in pixels (window offset, half-pixel offset) are
  //   post-clip, and thus they would need to be applied via the host viewport
  //   (also the Direct3D 11.3 specification defines this as the correct way of
  //   reproducing the original Direct3D 9 half-pixel offset behavior).
  //
  //   The host viewport covers the guard band, rounded to the guest pixels
  //   whose centers are inside it, or 8192 guest pixels each way where X and
  //   Y aren't clipped. For consistency across hardware and APIs
  //   (especially Vulkan with viewportSubPixelBits being 0 rather than at
  //   least 8 on some devices - Arm Mali, Imagination PowerVR), and for
  //   simplicity of math, and also for exact calculations in bounds checking
  //   in validation layers of the host APIs, we are returning integer
  //   viewport coordinates, handling the fractional offset in the
  //   vertex shaders instead, via ndc_scale and ndc_offset - it shouldn't
  //   significantly affect precision that we will be doing the offsetting in
  //   W-scaled rather than W-divided units, the ratios of exponents involved in
  //   the calculations stay the same, and everything ends up being 16.8 anyway
  //   on most hardware, so small precision differences are very unlikely to
  //   affect coverage.
  //
  //   Even though Xbox 360 games are designed for Direct3D, with 0...W range of
  //   Z in clip space, the GPU also allows -W...W. Since Xenia is not targeting
  //   OpenGL (where it would be toggled via glClipControl - or, on ES, it would
  //   always be -W...W), this function always remaps it to 0...W, though
  //   numerically not precisely (0 is moved to 0.5, locking the exponent near
  //   what was the truly floating-point 0 originally). It is the guest
  //   viewport's responsibility (haven't checked, but it's logical) to remap
  //   from -1...1 in the NDC to glDepthRange within the 0...1 range. Also -Z
  //   pointing forward in OpenGL doesn't matter here (the -W...W clip space is
  //   symmetric).
  //
  // - Clipping is disabled:
  //
  //   The most common case of drawing without clipping in games is screen-space
  //   draws, most prominently clears, directly in render target coordinates.
  //
  //   In this particular case (though all the general case arithmetic still
  //   applies), the vertex shader returns a position in pixels, pre-divided by
  //   W (though this doesn't matter if W is 1).
  //
  //   Because clipping is disabled, this huge polygon with, for example,
  //   a (1280, 720, 0, 1) vertex, is not clipped to (-w, -w) ... (w, w), so the
  //   vertex becomes (1280, 720) in the NDC as well (even though in regular 3D
  //   draws with clipping, disregarding the guard band for simplicity, it can't
  //   be bigger than (1, 1) after clipping and the division by W).
  //
  //   For these draws, the viewport is also usually disabled (though, again, it
  //   doesn't have to be - an enabled viewport would likely still work as
  //   usual) by disabling PA_CL_VTE_CNTL::VPORT_X/Y/Z_SCALE/OFFSET_ENA - which
  //   equals to having a viewport scale of (1, 1, 1) and offset of (0, 0, 0).
  //   This results in the NDC being treated directly as pixel coordinates.
  //   Normally, with clipping, this would make only a tiny 1x1 area in the
  //   corner of the render target being possible to cover (and 3 unreachable
  //   pixels outside of the render target). The window offset is then applied,
  //   if needed, as well as the half-pixel offset.
  //
  //   It's also possible (though not verified) that without clipping, Z (as a
  //   result of, for instance, polygon offset, or explicit calculations in the
  //   vertex shader) may end up outside the viewport Z range. Direct3D 10
  //   requires clamping to the viewport Z bounds in all cases in the
  //   output-merger according to the Direct3D 11.3 functional specification. A
  //   different behavior is likely on the Xbox 360, however, because while
  //   Direct3D 10-compatible AMD GPUs such as the R600 have
  //   PA_SC_VPORT_ZMIN/ZMAX registers, the Adreno 200 doesn't seem to have any
  //   equivalents, neither in PA nor in RB. This probably also applies to
  //   shader depth output - possibly doesn't need to be clamped as well.
  //
  //   On the PC, we need to emulate disabled clipping by using a viewport at
  //   least as large as the scissor region within the render target, as well as
  //   the full viewport depth range (plus changing Z clipping to Z clamping on
  //   the host if possible), and rescale from the guest clip space to the host
  //   "no clip" clip space, as well as apply the viewport, the window offset,
  //   and the half-pixel offset, in the vertex shader. Ideally, the host
  //   viewport should have a power of 2 size - so scaling doesn't affect
  //   precision, and is merely an exponent bias.
  //
  // NDC XY point towards +XY on the render target - the viewport scale sign
  // handles the remapping from Direct3D 9 -Y towards +U to a generic
  // transformation from the NDC to pixel coordinates.
  //
  // TODO(Triang3l): Investigate the need for clamping of oDepth to 0...1 for
  // D24FS8 as well.

  auto pa_cl_clip_cntl = args->pa_cl_clip_cntl;
  auto pa_cl_vte_cntl = args->pa_cl_vte_cntl;
  auto pa_su_sc_mode_cntl = args->pa_su_sc_mode_cntl;
  auto pa_su_vtx_cntl = args->pa_su_vtx_cntl;

  // Obtain the original viewport values in a normalized way.
  float scale_xy[] = {
      pa_cl_vte_cntl.vport_x_scale_ena ? args->PA_CL_VPORT_XSCALE : 1.0f,
      pa_cl_vte_cntl.vport_y_scale_ena ? args->PA_CL_VPORT_YSCALE : 1.0f,
  };
  float scale_z =
      pa_cl_vte_cntl.vport_z_scale_ena ? args->PA_CL_VPORT_ZSCALE : 1.0f;

  float offset_base_xy[] = {
      pa_cl_vte_cntl.vport_x_offset_ena ? args->PA_CL_VPORT_XOFFSET : 0.0f,
      pa_cl_vte_cntl.vport_y_offset_ena ? args->PA_CL_VPORT_YOFFSET : 0.0f,
  };
  float offset_z =
      pa_cl_vte_cntl.vport_z_offset_ena ? args->PA_CL_VPORT_ZOFFSET : 0.0f;
  // Calculate all the integer.0 or integer.5 offsetting exactly at full
  // precision, separately so it can be used in other integer calculations
  // without double rounding if needed.
  float offset_add_xy[2] = {};
  if (pa_su_sc_mode_cntl.vtx_window_offset_enable) {
    auto pa_sc_window_offset = args->pa_sc_window_offset;
    offset_add_xy[0] += float(pa_sc_window_offset.window_x_offset);
    offset_add_xy[1] += float(pa_sc_window_offset.window_y_offset);
  }
  if (cvars::half_pixel_offset &&
      pa_su_vtx_cntl.pix_center == xenos::PixelCenter::kD3DZero) {
    offset_add_xy[0] += 0.5f;
    offset_add_xy[1] += 0.5f;
  }
  // The guard band is around the offset in guest pixels.
  float clip_offset_add_xy[] = {offset_add_xy[0], offset_add_xy[1]};
  // Only scale the whole pixel part of the viewport offset. Keep the Xenos
  // sample offset in host pixels since programmed sample positions don't scale
  // (see kXenosSamplePositions2x).
  if (args->xenos_sample_positions &&
      args->msaa_samples != xenos::MsaaSamples::k1X &&
      (args->draw_resolution_scale_x > 1 ||
       args->draw_resolution_scale_y > 1)) {
    float offset_fraction_xy[2];
    for (uint32_t i = 0; i < 2; ++i) {
      float offset_axis = offset_base_xy[i] + offset_add_xy[i];
      offset_fraction_xy[i] = offset_axis - std::floor(offset_axis) - 0.5f;
    }
    const int8_t (*sample_positions)[2] =
        args->msaa_samples >= xenos::MsaaSamples::k4X ? kXenosSamplePositions4x
                                                      : kXenosSamplePositions2x;
    uint32_t sample_count =
        args->msaa_samples >= xenos::MsaaSamples::k4X ? 4 : 2;
    for (uint32_t i = 0; i < sample_count; ++i) {
      if (offset_fraction_xy[0] ==
              float(sample_positions[i][0]) * (1.0f / 16.0f) &&
          offset_fraction_xy[1] ==
              float(sample_positions[i][1]) * (1.0f / 16.0f)) {
        for (uint32_t j = 0; j < 2; ++j) {
          uint32_t axis_resolution_scale =
              j ? args->draw_resolution_scale_y : args->draw_resolution_scale_x;
          offset_add_xy[j] -= offset_fraction_xy[j] *
                              float(axis_resolution_scale - 1) /
                              float(axis_resolution_scale);
        }
        break;
      }
    }
  }

  // The maximum value is at least the maximum host render target size anyway -
  // and a guest pixel is always treated as a whole with resolution scaling.
  // cbrispy: todo, this integer divides show up high on the profiler somehow
  // (it was a very long session, too)
  uint32_t xy_max_unscaled[] = {
      args->draw_resolution_scale_x_divisor.Apply(args->x_max),
      args->draw_resolution_scale_y_divisor.Apply(args->y_max)};
  assert_not_zero(xy_max_unscaled[0]);
  assert_not_zero(xy_max_unscaled[1]);

  float z_min;
  float z_max;
  float ndc_scale[3];
  float ndc_offset[3];

  if (pa_cl_clip_cntl.clip_disable) {
    // Clipping is disabled - use a huge host viewport, perform pixel and depth
    // offsetting in the vertex shader.

    // XY.
    for (uint32_t i = 0; i < 2; ++i) {
      viewport_info_out.xy_offset[i] = 0;
      viewport_info_out.xy_offset_fraction[i] = 0.0f;
      uint32_t extent_axis_unscaled =
          std::min(xenos::kTexture2DCubeMaxWidthHeight, xy_max_unscaled[i]);
      viewport_info_out.xy_extent[i] =
          extent_axis_unscaled *
          (i ? args->draw_resolution_scale_y : args->draw_resolution_scale_x);
      float extent_axis_unscaled_float = float(extent_axis_unscaled);

      ndc_scale[i] = scale_xy[i] * 2.0f / extent_axis_unscaled_float;
      ndc_offset[i] = (offset_base_xy[i] - extent_axis_unscaled_float * 0.5f +
                       offset_add_xy[i]) *
                      2.0f / extent_axis_unscaled_float;
    }

    // Z.
    z_min = 0.0f;
    z_max = 1.0f;
    ndc_scale[2] = scale_z;
    ndc_offset[2] = offset_z;
  } else {
    // Clipping is enabled - perform pixel and depth offsetting via the host
    // viewport.

    // XY.
    for (uint32_t i = 0; i < 2; ++i) {
      // With resolution scaling, do all XY clipping in guest pixels if
      // fractional and for the half-pixel offset - we treat guest pixels as a
      // whole and the half-pixel offset would also be irreversible in guest
      // vertices if we rounded in host pixels.
      //
      // The start may be negative, down to -max, instead of being cropped at
      // 0. With a window offset (predicated tiling in 4D5307DF draws its
      // right-hand tile at x -608) cropping gave the tiles different NDC
      // scales and offsets, and in some frames the same geometry came out as
      // a flat wedge or rectangle in one tile only. Vulkan guarantees that
      // viewportBoundsRange covers -2 * maxViewportDimensions, and Direct3D 12
      // allows -32768. The extent still stays within max.
      uint32_t axis_resolution_scale =
          i ? args->draw_resolution_scale_y : args->draw_resolution_scale_x;
      float offset_axis = offset_base_xy[i] + offset_add_xy[i];
      float scale_axis = scale_xy[i];
      float scale_axis_abs = std::abs(scale_xy[i]);
      float axis_max_unscaled_float = float(xy_max_unscaled[i]);
      // X and Y are clipped at the guard band, not at the viewport. Keep the
      // guest pixels whose centers are inside it.
      float clip_offset_axis = offset_base_xy[i] + clip_offset_add_xy[i];
      float clip_axis_abs = float(xenos::kTexture2DCubeMaxWidthHeight);
      if (!args->xy_unclipped) {
        float guard_band_axis =
            i ? args->PA_CL_GB_VERT_CLIP_ADJ : args->PA_CL_GB_HORZ_CLIP_ADJ;
        clip_axis_abs =
            xe::clamp_float(scale_axis_abs * guard_band_axis, 0.0f,
                            float(xenos::kTexture2DCubeMaxWidthHeight));
      }
      int32_t axis_1_int = int32_t(
          std::ceil(xe::clamp_float(clip_offset_axis + clip_axis_abs - 0.5f,
                                    0.0f, axis_max_unscaled_float)));
      int32_t axis_0_int = int32_t(
          std::ceil(xe::clamp_float(clip_offset_axis - clip_axis_abs - 0.5f,
                                    float(axis_1_int) - axis_max_unscaled_float,
                                    axis_max_unscaled_float)));
      uint32_t axis_extent_int =
          axis_1_int > 0 ? uint32_t(axis_1_int - axis_0_int) : 0;
      viewport_info_out.xy_offset[i] =
          axis_0_int * int32_t(axis_resolution_scale);
      viewport_info_out.xy_extent[i] = axis_extent_int * axis_resolution_scale;
      float ndc_scale_axis;
      float ndc_offset_axis = 0.0f;
      float offset_fraction_axis = 0.0f;
      if (axis_extent_int) {
        // Rescale from the old bounds to the new ones, and also apply the sign.
        // If the new bounds are smaller than the old, for instance, we're
        // cropping - the new -W...W clip space is a subregion of the old one -
        // the scale should be > 1 so the area being cut off ends up outside
        // -W...W. If the new region should include more than the original clip
        // space, a region previously outside -W...W should end up within it, so
        // the scale should be < 1.
        float axis_extent_rounded = float(axis_extent_int);
        // Exact division keeps matching guest and host bounds an identity.
        ndc_scale_axis = scale_axis * 2.0f / axis_extent_rounded;
        // Move the origin of the snapped coordinates back to the original one.
        float origin_delta = float(offset_axis) -
                             (float(axis_0_int) + axis_extent_rounded * 0.5f);
        // In the host viewport, draws differing only in the viewport offset get
        // exactly shifted positions, which multipass rendering at sample
        // offsets relies on. Rounding in the vertex shader breaks that. The
        // delta is within half a pixel unless the bounds were cropped.
        if (args->fractional_viewport_origin &&
            std::abs(origin_delta) <= 0.5f) {
          offset_fraction_axis = origin_delta * float(axis_resolution_scale);
        } else {
          ndc_offset_axis = origin_delta * 2.0f / axis_extent_rounded;
        }
      } else {
        // Empty viewport (nothing inside the guard band).
        ndc_scale_axis = 1.0f;
      }
      viewport_info_out.xy_offset_fraction[i] = offset_fraction_axis;
      ndc_scale[i] = ndc_scale_axis;
      ndc_offset[i] = ndc_offset_axis;
    }

    // Z.
    float host_clip_offset_z;
    float host_clip_scale_z;
    if (pa_cl_clip_cntl.dx_clip_space_def) {
      host_clip_offset_z = offset_z;
      host_clip_scale_z = scale_z;
      ndc_scale[2] = 1.0f;
      ndc_offset[2] = 0.0f;
    } else {
      // Normalizing both Direct3D / Vulkan 0...W and OpenGL -W...W clip spaces
      // to 0...W. We are not targeting OpenGL, but there we could accept the
      // wanted clip space (Direct3D, OpenGL, or any) and return the actual one
      // (Direct3D or OpenGL).
      //
      // If the guest wants to use -W...W clip space (-1...1 NDC) and a 0...1
      // depth range in the end, it's expected to use ZSCALE of 0.5 and ZOFFSET
      // of 0.5.
      //
      // We are providing the near and the far (or offset and offset + scale)
      // plane distances to the host API in a way that the near maps to Z = 0
      // and the far maps to Z = W in clip space (or Z = 1 in NDC).
      //
      // With D3D offset and scale that we want, assuming D3D clip space input,
      // the formula for the depth would be:
      //
      // depth = offset_d3d + scale_d3d * ndc_z_d3d
      //
      // We are remapping the incoming OpenGL Z from -W...W to 0...W by scaling
      // it by 0.5 and adding 0.5 * W to the result. So, our depth formula would
      // be:
      //
      // depth = offset_d3d + scale_d3d * (ndc_z_gl * 0.5 + 0.5)
      //
      // The guest registers, however, contain the offset and the scale for
      // remapping not from 0...W to near...far, but from -W...W to near...far,
      // or:
      //
      // depth = offset_gl + scale_gl * ndc_z_gl
      //
      // Knowing offset_gl, scale_gl and how ndc_z_d3d can be obtained from
      // ndc_z_gl, we need to derive the formulas for the needed offset_d3d and
      // scale_d3d to apply them to the incoming ndc_z_d3d.
      //
      // depth = offset_gl + scale_gl * (ndc_z_d3d * 2 - 1)
      //
      // Expanding:
      //
      // depth = offset_gl + (scale_gl * ndc_z_d3d * 2 - scale_gl)
      //
      // Reordering:
      //
      // depth = (offset_gl - scale_gl) + (scale_gl * 2) * ndc_z_d3d
      // offset_d3d = offset_gl - scale_gl
      // scale_d3d = scale_gl * 2
      host_clip_offset_z = offset_z - scale_z;
      host_clip_scale_z = scale_z * 2.0f;
      // Need to remap -W...W clip space to 0...W via ndc_scale and ndc_offset -
      // by scaling Z by 0.5 and adding 0.5 * W to it.
      ndc_scale[2] = 0.5f;
      ndc_offset[2] = 0.5f;
    }
    if (args->pixel_shader_writes_depth) {
      // Allow the pixel shader to write any depth value since
      // PA_SC_VPORT_ZMIN/ZMAX isn't present on the Adreno 200; guest pixel
      // shaders don't have access to the original Z in the viewport space
      // anyway and likely must write the depth on all execution paths.
      z_min = 0.0f;
      z_max = 1.0f;
    } else {
      // This clamping is not very correct, but just for safety. Direct3D
      // doesn't allow an unrestricted depth range. Vulkan does, as an
      // extension. But cases when this really matters are yet to be found -
      // trying to fix this will result in more correct depth values, but
      // incorrect clipping.
      z_min = xe::saturate(host_clip_offset_z);
      z_max = xe::saturate(host_clip_offset_z + host_clip_scale_z);
      // Direct3D 12 doesn't allow reverse depth range - on some drivers it
      // works, on some drivers it doesn't, actually, but it was never
      // explicitly allowed by the specification.
      if (!args->allow_reverse_z && z_min > z_max) {
        std::swap(z_min, z_max);
        ndc_scale[2] = -ndc_scale[2];
        ndc_offset[2] = 1.0f - ndc_offset[2];
      }
    }
    if (args->depth_clamped) {
      // The depth is clamped to 0...1 after the viewport transform, not to the
      // viewport's Z range.
      z_min = 0.0f;
      z_max = 1.0f;
      ndc_scale[2] = scale_z;
      ndc_offset[2] = offset_z;
    }
  }

  if (args->normalized_depth_control.z_enable &&
      args->depth_format == xenos::DepthRenderTargetFormat::kD24FS8) {
    if (args->convert_z_to_float24) {
      // Need to adjust the bounds that the resulting depth values will be
      // clamped to after the pixel shader. Preferring adding some error to
      // interpolated Z instead if conversion can't be done exactly, without
      // modifying clipping bounds by adjusting Z in vertex shaders, as that
      // may cause polygons placed explicitly at Z = 0 or Z = W to be clipped.
      // Rounding the bounds to the nearest even regardless of the depth
      // rounding mode not to add even more error by truncating twice.
      z_min = xenos::Float20e4To32(xenos::Float32To20e4(z_min, true));
      z_max = xenos::Float20e4To32(xenos::Float32To20e4(z_max, true));
    }
    // Remap the full [0...2) float24 range to [0...1) support data round-trip
    // during render target ownership transfer of EDRAM tiles through depth
    // input without unrestricted depth range.
    z_min *= 0.5f;
    z_max *= 0.5f;
  }
  viewport_info_out.z_min = z_min;
  viewport_info_out.z_max = z_max;

  if (args->origin_bottom_left) {
    ndc_scale[1] = -ndc_scale[1];
    ndc_offset[1] = -ndc_offset[1];
  }
  for (uint32_t i = 0; i < 3; ++i) {
    viewport_info_out.ndc_scale[i] = ndc_scale[i];
    viewport_info_out.ndc_offset[i] = ndc_offset[i];
  }
}

bool ApplyConstantPolygonOffsetToViewport(const RegisterFile& regs,
                                          const GetViewportInfoArgs& args,
                                          bool primitive_polygonal,
                                          ViewportInfo& viewport_info) {
  // The offset doesn't apply to depth written by the guest pixel shader.
  if (!args.normalized_depth_control.z_enable ||
      args.pixel_shader_writes_depth) {
    return false;
  }
  float polygon_offset_scale, polygon_offset;
  GetPreferredFacePolygonOffset(regs, primitive_polygonal, polygon_offset_scale,
                                polygon_offset);
  if (!polygon_offset) {
    return false;
  }
  if (args.depth_format == xenos::DepthRenderTargetFormat::kD24FS8) {
    // GetHostViewportInfo remaps the guest 0...1 to 0...0.5.
    polygon_offset *= 0.5f;
  }

  const float z_min = viewport_info.z_min;
  const float z_max = viewport_info.z_max;
  float ndc_z_scale = 1.0f;
  float ndc_z_offset = 0.0f;
  if (args.depth_clamped) {
    // Not clipped at the Z planes, and the clamping range must stay the same.
    if (z_min != z_max) {
      ndc_z_offset = polygon_offset / (z_max - z_min);
    }
  } else {
    // Moving the viewport's range rather than the vertices, so polygons placed
    // explicitly at Z = 0 or Z = W are not clipped.
    const float z_min_unclamped = z_min + polygon_offset;
    const float z_max_unclamped = z_max + polygon_offset;
    const float z_min_offset = xe::saturate(z_min_unclamped);
    const float z_max_offset = xe::saturate(z_max_unclamped);
    const float z_range = z_max_offset - z_min_offset;
    if (z_range &&
        (z_min_offset != z_min_unclamped || z_max_offset != z_max_unclamped)) {
      // The host viewport can't go beyond 0...1. Adjust the vertex depth for
      // the part of the range that's left. This slightly changes the depth of
      // polygons clipped at the Z planes, which must stay the same between
      // passes separated by a tiny offset.
      if (std::abs(polygon_offset) < std::abs(z_max - z_min) * 0x1p-17f) {
        return false;
      }
      // The scale is a few ULPs lower so that rounding doesn't move Z = W past
      // the clip plane.
      ndc_z_scale = (z_max - z_min) / z_range * (1.0f - 0x1p-22f);
      ndc_z_offset = (z_min_unclamped - z_min_offset) / z_range;
    }
    viewport_info.z_min = z_min_offset;
    viewport_info.z_max = z_max_offset;
  }
  viewport_info.ndc_scale[2] *= ndc_z_scale;
  viewport_info.ndc_offset[2] =
      viewport_info.ndc_offset[2] * ndc_z_scale + ndc_z_offset;
  return true;
}

bool IsDiscardBandCulledWithCullDistances(const RegisterFile& regs,
                                          bool cull_distances_supported) {
  auto pa_cl_vte_cntl = regs.Get<reg::PA_CL_VTE_CNTL>();
  if (!cull_distances_supported || !ArePrimitivesClipped(regs) ||
      pa_cl_vte_cntl.vtx_xy_fmt || !pa_cl_vte_cntl.vtx_w0_fmt ||
      xe::bit_count(regs.Get<reg::PA_CL_CLIP_CNTL>().ucp_ena) + 1 + 4 > 8) {
    return false;
  }
  auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  if (!IsPrimitivePolygonal(regs) ||
      (pa_su_sc_mode_cntl.poly_mode == xenos::PolygonModeEnable::kDualMode &&
       (pa_su_sc_mode_cntl.polymode_front_ptype !=
            xenos::PolygonType::kTriangles ||
        pa_su_sc_mode_cntl.polymode_back_ptype !=
            xenos::PolygonType::kTriangles))) {
    // Point sprites and lines, also polygons drawn as them, reach past their
    // vertices.
    return true;
  }
  // The band is a window rectangle. Nothing with every vertex past it covers a
  // pixel center in the scissor if it covers the scissor.
  Scissor scissor;
  GetScissor(regs, scissor, false);
  if (!scissor.extent[0] || !scissor.extent[1]) {
    return false;
  }
  auto pa_sc_window_offset = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
  bool window_offset = pa_su_sc_mode_cntl.vtx_window_offset_enable;
  float scale[] = {
      pa_cl_vte_cntl.vport_x_scale_ena
          ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XSCALE)
          : 1.0f,
      pa_cl_vte_cntl.vport_y_scale_ena
          ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YSCALE)
          : 1.0f,
  };
  float offset[] = {
      (pa_cl_vte_cntl.vport_x_offset_ena
           ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XOFFSET)
           : 0.0f) +
          (window_offset ? float(pa_sc_window_offset.window_x_offset) : 0.0f),
      (pa_cl_vte_cntl.vport_y_offset_ena
           ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YOFFSET)
           : 0.0f) +
          (window_offset ? float(pa_sc_window_offset.window_y_offset) : 0.0f),
  };
  float discard_adj[] = {
      regs.Get<float>(XE_GPU_REG_PA_CL_GB_HORZ_DISC_ADJ),
      regs.Get<float>(XE_GPU_REG_PA_CL_GB_VERT_DISC_ADJ),
  };
  for (uint32_t i = 0; i < 2; ++i) {
    float extent = std::abs(scale[i]) * discard_adj[i];
    // Written to be true for NaN.
    if (!(float(scissor.offset[i]) >= offset[i] - extent &&
          float(scissor.offset[i] + scissor.extent[i]) <= offset[i] + extent)) {
      return true;
    }
  }
  return false;
}

template <bool clamp_to_surface_pitch>
static inline void GetScissorTmpl(const RegisterFile& XE_RESTRICT regs,
                                  Scissor& XE_RESTRICT scissor_out,
                                  bool window_offset_in_edram) {
#if XE_ARCH_AMD64 == 1
  auto pa_sc_window_scissor_tl = regs.Get<reg::PA_SC_WINDOW_SCISSOR_TL>();
  auto pa_sc_window_scissor_br = regs.Get<reg::PA_SC_WINDOW_SCISSOR_BR>();
  auto pa_sc_window_offset = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
  auto pa_sc_screen_scissor_tl = regs.Get<reg::PA_SC_SCREEN_SCISSOR_TL>();
  auto pa_sc_screen_scissor_br = regs.Get<reg::PA_SC_SCREEN_SCISSOR_BR>();
  uint32_t surface_pitch = 0;
  if constexpr (clamp_to_surface_pitch) {
    surface_pitch = regs.Get<reg::RB_SURFACE_INFO>().surface_pitch;
  }
  uint32_t pa_sc_window_scissor_tl_tl_x = pa_sc_window_scissor_tl.tl_x,
           pa_sc_window_scissor_tl_tl_y = pa_sc_window_scissor_tl.tl_y,
           pa_sc_window_scissor_br_br_x = pa_sc_window_scissor_br.br_x,
           pa_sc_window_scissor_br_br_y = pa_sc_window_scissor_br.br_y,
           pa_sc_window_offset_window_x_offset =
               pa_sc_window_offset.window_x_offset,
           pa_sc_window_offset_window_y_offset =
               pa_sc_window_offset.window_y_offset,
           pa_sc_screen_scissor_tl_tl_x = pa_sc_screen_scissor_tl.tl_x,
           pa_sc_screen_scissor_tl_tl_y = pa_sc_screen_scissor_tl.tl_y,
           pa_sc_screen_scissor_br_br_x = pa_sc_screen_scissor_br.br_x,
           pa_sc_screen_scissor_br_br_y = pa_sc_screen_scissor_br.br_y;

  int32_t tl_x = int32_t(pa_sc_window_scissor_tl_tl_x);
  int32_t tl_y = int32_t(pa_sc_window_scissor_tl_tl_y);

  int32_t br_x = int32_t(pa_sc_window_scissor_br_br_x);
  int32_t br_y = int32_t(pa_sc_window_scissor_br_br_y);

  __m128i tmp1 = _mm_setr_epi32(tl_x, tl_y, br_x, br_y);
  __m128i pa_sc_scissor = _mm_setr_epi32(
      pa_sc_screen_scissor_tl_tl_x, pa_sc_screen_scissor_tl_tl_y,
      pa_sc_screen_scissor_br_br_x, pa_sc_screen_scissor_br_br_y);
#if XE_PLATFORM_WIN32
  __m128i xyoffsetadd = _mm_cvtsi64x_si128(
      static_cast<unsigned long long>(pa_sc_window_offset_window_x_offset) |
      (static_cast<unsigned long long>(pa_sc_window_offset_window_y_offset)
       << 32));
#else
  __m128i xyoffsetadd = _mm_cvtsi64_si128(
      static_cast<unsigned long long>(pa_sc_window_offset_window_x_offset) |
      (static_cast<unsigned long long>(pa_sc_window_offset_window_y_offset)
       << 32));
#endif
  xyoffsetadd = _mm_unpacklo_epi64(xyoffsetadd, xyoffsetadd);
  // chrispy: put this here to make it clear that the shift by 31 is extracting
  // this field
  XE_MAYBE_UNUSED
  uint32_t window_offset_disable_reference =
      pa_sc_window_scissor_tl.window_offset_disable;

  __m128i offset_disable_mask = _mm_set1_epi32(pa_sc_window_scissor_tl.value);

  __m128i addend = _mm_blendv_epi8(xyoffsetadd, _mm_setzero_si128(),
                                   _mm_srai_epi32(offset_disable_mask, 31));

  tmp1 = _mm_add_epi32(tmp1, addend);

  //}
  // Screen scissor is not used by Direct3D 9 (always 0, 0 to 8192, 8192), but
  // still handled here for completeness.
  __m128i lomax = _mm_max_epi32(tmp1, pa_sc_scissor);
  __m128i himin = _mm_min_epi32(tmp1, pa_sc_scissor);

  tmp1 = _mm_blend_epi16(lomax, himin, 0b11110000);

  if constexpr (clamp_to_surface_pitch) {
    // Clamp the horizontal scissor to surface_pitch for safety, in case that's
    // not done by the guest for some reason (it's not when doing draws without
    // clipping in Direct3D 9, for instance), to prevent overflow - this is
    // important for host render targets padded to EDRAM tiles.
    tmp1 = _mm_blend_epi16(
        tmp1, _mm_min_epi32(tmp1, _mm_set1_epi32(surface_pitch)), 0b00110011);
  }

  tmp1 = _mm_max_epi32(tmp1, _mm_setzero_si128());

  if (window_offset_in_edram) {
    // Move the region back over the vertices at window offset 0.
    tmp1 = _mm_sub_epi32(tmp1, addend);
  }

  __m128i tl_in_high = _mm_unpacklo_epi64(tmp1, tmp1);

  __m128i final_br = _mm_max_epi32(tmp1, tl_in_high);
  final_br = _mm_sub_epi32(final_br, tl_in_high);
  __m128i scissor_res = _mm_blend_epi16(tmp1, final_br, 0b11110000);
  _mm_storeu_si128((__m128i*)&scissor_out, scissor_res);
#else
  auto pa_sc_window_scissor_tl = regs.Get<reg::PA_SC_WINDOW_SCISSOR_TL>();
  auto pa_sc_window_scissor_br = regs.Get<reg::PA_SC_WINDOW_SCISSOR_BR>();
  auto pa_sc_window_offset = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
  auto pa_sc_screen_scissor_tl = regs.Get<reg::PA_SC_SCREEN_SCISSOR_TL>();
  auto pa_sc_screen_scissor_br = regs.Get<reg::PA_SC_SCREEN_SCISSOR_BR>();
  uint32_t surface_pitch = 0;
  if constexpr (clamp_to_surface_pitch) {
    surface_pitch = regs.Get<reg::RB_SURFACE_INFO>().surface_pitch;
  }
  uint32_t pa_sc_window_scissor_tl_tl_x = pa_sc_window_scissor_tl.tl_x,
           pa_sc_window_scissor_tl_tl_y = pa_sc_window_scissor_tl.tl_y,
           pa_sc_window_scissor_br_br_x = pa_sc_window_scissor_br.br_x,
           pa_sc_window_scissor_br_br_y = pa_sc_window_scissor_br.br_y,
           pa_sc_window_offset_window_x_offset =
               pa_sc_window_offset.window_x_offset,
           pa_sc_window_offset_window_y_offset =
               pa_sc_window_offset.window_y_offset,
           pa_sc_screen_scissor_tl_tl_x = pa_sc_screen_scissor_tl.tl_x,
           pa_sc_screen_scissor_tl_tl_y = pa_sc_screen_scissor_tl.tl_y,
           pa_sc_screen_scissor_br_br_x = pa_sc_screen_scissor_br.br_x,
           pa_sc_screen_scissor_br_br_y = pa_sc_screen_scissor_br.br_y;

  int32_t tl_x = int32_t(pa_sc_window_scissor_tl_tl_x);
  int32_t tl_y = int32_t(pa_sc_window_scissor_tl_tl_y);

  int32_t br_x = int32_t(pa_sc_window_scissor_br_br_x);
  int32_t br_y = int32_t(pa_sc_window_scissor_br_br_y);

  // chrispy: put this here to make it clear that the shift by 31 is extracting
  // this field
  XE_MAYBE_UNUSED
  uint32_t window_offset_disable_reference =
      pa_sc_window_scissor_tl.window_offset_disable;
  int32_t window_offset_disable_mask =
      ~(static_cast<int32_t>(pa_sc_window_scissor_tl.value) >> 31);
  // if (!pa_sc_window_scissor_tl.window_offset_disable) {
  int32_t window_x_offset_applied =
      int32_t(pa_sc_window_offset_window_x_offset & window_offset_disable_mask);
  int32_t window_y_offset_applied =
      int32_t(pa_sc_window_offset_window_y_offset & window_offset_disable_mask);

  tl_x += window_x_offset_applied;
  tl_y += window_y_offset_applied;
  br_x += window_x_offset_applied;
  br_y += window_y_offset_applied;
  //}
  // Screen scissor is not used by Direct3D 9 (always 0, 0 to 8192, 8192), but
  // still handled here for completeness.

  tl_x = std::max(tl_x, int32_t(pa_sc_screen_scissor_tl_tl_x));
  tl_y = std::max(tl_y, int32_t(pa_sc_screen_scissor_tl_tl_y));

  br_x = std::min(br_x, int32_t(pa_sc_screen_scissor_br_br_x));
  br_y = std::min(br_y, int32_t(pa_sc_screen_scissor_br_br_y));
  if constexpr (clamp_to_surface_pitch) {
    // Clamp the horizontal scissor to surface_pitch for safety, in case that's
    // not done by the guest for some reason (it's not when doing draws without
    // clipping in Direct3D 9, for instance), to prevent overflow - this is
    // important for host render targets padded to EDRAM tiles.

    tl_x = std::min(tl_x, int32_t(surface_pitch));
    br_x = std::min(br_x, int32_t(surface_pitch));
  }
  // Ensure the rectangle is non-negative, by collapsing it into a 0-sized one
  // (not by reordering the bounds preserving the width / height, which would
  // reveal samples not meant to be covered, unless TL > BR does that on a real
  // console, but no evidence of such has ever been seen), and also drop
  // negative offsets.
  tl_x = std::max(tl_x, int32_t(0));
  tl_y = std::max(tl_y, int32_t(0));
  br_x = std::max(br_x, tl_x);
  br_y = std::max(br_y, tl_y);
  if (window_offset_in_edram) {
    // Move the region back over the vertices at window offset 0.
    tl_x -= window_x_offset_applied;
    tl_y -= window_y_offset_applied;
    br_x -= window_x_offset_applied;
    br_y -= window_y_offset_applied;
  }
  scissor_out.offset[0] = uint32_t(tl_x);
  scissor_out.offset[1] = uint32_t(tl_y);
  scissor_out.extent[0] = uint32_t(br_x - tl_x);
  scissor_out.extent[1] = uint32_t(br_y - tl_y);
#endif
}

void GetScissor(const RegisterFile& XE_RESTRICT regs,
                Scissor& XE_RESTRICT scissor_out, bool clamp_to_surface_pitch,
                bool window_offset_in_edram) {
  if (clamp_to_surface_pitch) {
    return GetScissorTmpl<true>(regs, scissor_out, window_offset_in_edram);
  } else {
    return GetScissorTmpl<false>(regs, scissor_out, window_offset_in_edram);
  }
}

int32_t GetWindowOffsetTiles(const RegisterFile& XE_RESTRICT regs,
                             reg::RB_DEPTHCONTROL normalized_depth_control,
                             uint32_t normalized_color_mask,
                             uint32_t edram_tile_count,
                             bool& kept_in_viewport_out) {
  kept_in_viewport_out = false;

  auto pa_sc_window_offset = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
  int32_t window_x_offset = pa_sc_window_offset.window_x_offset;
  int32_t window_y_offset = pa_sc_window_offset.window_y_offset;
  // Only negative offsets go into the bases, tiling moves a tile's region up
  // to the base with them.
  if (!regs.Get<reg::PA_SU_SC_MODE_CNTL>().vtx_window_offset_enable ||
      window_x_offset > 0 || window_y_offset > 0 ||
      !(window_x_offset | window_y_offset)) {
    return 0;
  }

  bool depth_used = normalized_depth_control.z_enable ||
                    normalized_depth_control.stencil_enable;
  if (!depth_used && !normalized_color_mask) {
    return 0;
  }

  // From here on a 0 keeps the window offset in the viewport.
  kept_in_viewport_out = true;

  // Keep x offsets in the viewport since the render target is only the pitch
  // wide.
  if (window_x_offset) {
    return 0;
  }

  // A window scissor with window_offset_disable set can't follow the vertices
  // to offset 0.
  if (regs.Get<reg::PA_SC_WINDOW_SCISSOR_TL>().window_offset_disable) {
    return 0;
  }

  auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  uint32_t pitch_pixels = rb_surface_info.surface_pitch;
  if (!pitch_pixels) {
    return 0;
  }

  uint32_t msaa_samples_x_log2 =
      uint32_t(rb_surface_info.msaa_samples >= xenos::MsaaSamples::k4X);
  uint32_t msaa_samples_y_log2 =
      uint32_t(rb_surface_info.msaa_samples >= xenos::MsaaSamples::k2X);
  int32_t tile_height_pixels =
      int32_t(xenos::kEdramTileHeightSamples >> msaa_samples_y_log2);
  if (window_y_offset % tile_height_pixels) {
    return 0;
  }

  uint32_t pitch_tiles_at_32bpp = ((pitch_pixels << msaa_samples_x_log2) +
                                   (xenos::kEdramTileWidthSamples - 1)) /
                                  xenos::kEdramTileWidthSamples;
  int32_t window_offset_tiles =
      (window_y_offset / tile_height_pixels) * int32_t(pitch_tiles_at_32bpp);
  // Keep the offset in the viewport when the rows at offset 0 reach past the
  // host render target, it holds one EDRAM addressing period of rows past
  // its base and a wrapped base can put them there.
  int32_t scissor_bottom = std::min(
      int32_t(regs.Get<reg::PA_SC_WINDOW_SCISSOR_BR>().br_y),
      int32_t(regs.Get<reg::PA_SC_SCREEN_SCISSOR_BR>().br_y) - window_y_offset);
  uint32_t rows_end_tiles_at_32bpp =
      uint32_t((scissor_bottom + tile_height_pixels - 1) / tile_height_pixels) *
      pitch_tiles_at_32bpp;
  if (rows_end_tiles_at_32bpp > edram_tile_count) {
    return 0;
  }

  // Keep the offset in the viewport when 64bpp rows cross into the next
  // period, the draw is bound to the period its scissor top is in.
  uint32_t rows_end_tiles_at_64bpp = rows_end_tiles_at_32bpp * 2;
  if (rows_end_tiles_at_64bpp > edram_tile_count) {
    int32_t scissor_top =
        std::max(int32_t(regs.Get<reg::PA_SC_WINDOW_SCISSOR_TL>().tl_y),
                 int32_t(regs.Get<reg::PA_SC_SCREEN_SCISSOR_TL>().tl_y) -
                     window_y_offset);
    uint32_t rows_start_tiles_at_64bpp =
        uint32_t(scissor_top / tile_height_pixels) * pitch_tiles_at_32bpp * 2;
    if (rows_end_tiles_at_64bpp > edram_tile_count * 2 ||
        rows_start_tiles_at_64bpp < edram_tile_count) {
      for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
        if (!(normalized_color_mask & (uint32_t(0b1111) << (4 * i)))) {
          continue;
        }
        if (xenos::IsColorRenderTargetFormat64bpp(
                regs.Get<reg::RB_COLOR_INFO>(
                        reg::RB_COLOR_INFO::rt_register_indices[i])
                    .color_format)) {
          return 0;
        }
      }
    }
  }

  kept_in_viewport_out = false;
  return window_offset_tiles;
}

bool IsOpaqueColorOnlyDraw(const RegisterFile& regs,
                           reg::RB_DEPTHCONTROL normalized_depth_control,
                           uint32_t normalized_color_mask) {
  if (!normalized_color_mask || normalized_depth_control.z_enable ||
      normalized_depth_control.stencil_enable ||
      DoesCoverageDependOnAlpha(regs.Get<reg::RB_COLORCONTROL>())) {
    return false;
  }
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if ((normalized_color_mask & (uint32_t(0b1111) << (4 * i))) &&
        (regs[reg::RB_BLENDCONTROL::rt_register_indices[i]] & 0x1FFF1FFF) !=
            0x00010001) {
      return false;
    }
  }
  return true;
}

uint32_t GetNormalizedColorMask(const RegisterFile& regs,
                                uint32_t pixel_shader_writes_color_targets) {
  if (regs.Get<reg::RB_MODECONTROL>().edram_mode !=
          xenos::EdramMode::kColorDepth ||
      IsVIZSurveyDraw(regs)) {
    return 0;
  }
  uint32_t normalized_color_mask = 0;
  uint32_t rb_color_mask = regs[XE_GPU_REG_RB_COLOR_MASK];
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    // Exclude the render targets not statically written to by the pixel shader.
    // If the shader doesn't write to a render target, it shouldn't be written
    // to, and no ownership transfers should happen to it on the host even -
    // otherwise, in 4D5307E6, one render target is being destroyed by a shader
    // not writing anything, and in 58410955, the result of clearing the top
    // tile is being ignored because there are 4 render targets bound with the
    // same EDRAM base (clearly not correct usage), but the shader only clears
    // 1, and then ownership of EDRAM portions by host render targets is
    // conflicting.
    if (!(pixel_shader_writes_color_targets & (uint32_t(1) << i))) {
      continue;
    }
    // Check if any existing component is written to.
    uint32_t format_component_mask =
        (uint32_t(1) << xenos::GetColorRenderTargetFormatComponentCount(
             regs.Get<reg::RB_COLOR_INFO>(
                     reg::RB_COLOR_INFO::rt_register_indices[i])
                 .color_format)) -
        1;
    uint32_t rt_write_mask = (rb_color_mask >> (4 * i)) & format_component_mask;
    if (!rt_write_mask) {
      continue;
    }
    // Mark the non-existent components as written so in the host driver, no
    // slow path (involving reading and merging components) is taken if the
    // driver doesn't perform this check internally, and some components are not
    // included in the mask even though they actually don't exist in the format.
    rt_write_mask |= 0b1111 & ~format_component_mask;
    // Add to the normalized mask.
    normalized_color_mask |= rt_write_mask << (4 * i);
  }
  return normalized_color_mask;
}

namespace {

// The range of the vertex index that a host vertex shader starts with in r0.x
// unless it's used for tessellation. Returns whether the draw has every index
// of the range.
bool GetVertexIndexRange(const RegisterFile& regs, uint32_t& index_min_out,
                         uint32_t& index_max_out) {
  // The index is min(max((index + offset) & 0xFFFFFF, min), max), so the
  // maximum wins if it's below the minimum.
  int64_t clamp_min = regs.Get<reg::VGT_MIN_VTX_INDX>().min_indx;
  int64_t clamp_max = regs.Get<reg::VGT_MAX_VTX_INDX>().max_indx;
  auto clamp_index = [clamp_min, clamp_max](int64_t index) {
    return std::min(std::max(index, clamp_min), clamp_max);
  };
  int64_t index_min = std::min(clamp_min, clamp_max);
  int64_t index_max = clamp_max;
  bool is_every_index_drawn = false;
  // Auto-generated indices are 0 to the count - 1, and where they don't wrap
  // with the offset, the clamp keeps their order.
  auto vgt_draw_initiator = regs.Get<reg::VGT_DRAW_INITIATOR>();
  if (vgt_draw_initiator.source_select == xenos::SourceSelect::kAutoIndex &&
      vgt_draw_initiator.num_indices) {
    int64_t first_index = regs.Get<reg::VGT_INDX_OFFSET>().indx_offset;
    int64_t last_index = first_index + vgt_draw_initiator.num_indices - 1;
    if (last_index <= 0xFFFFFF) {
      index_min = clamp_index(first_index);
      index_max = clamp_index(last_index);
      is_every_index_drawn = true;
    }
  }
  index_min_out = uint32_t(index_min);
  index_max_out = uint32_t(index_max);
  return is_every_index_drawn;
}

}  // namespace

void GetVertexFetchReadRange(
    const RegisterFile& regs, const Shader& vertex_shader,
    Shader::HostVertexShaderType host_vertex_shader_type,
    uint32_t fetch_constant_index, uint32_t& start, uint32_t& length) {
  // Only where the host shader starts with r0.x = the clamped vertex index.
  if (!length ||
      (host_vertex_shader_type != Shader::HostVertexShaderType::kVertex &&
       host_vertex_shader_type !=
           Shader::HostVertexShaderType::kPointListAsTriangleStrip &&
       host_vertex_shader_type !=
           Shader::HostVertexShaderType::kRectangleListAsTriangleStrip)) {
    return;
  }
  const Shader::VertexBinding* binding = nullptr;
  for (const Shader::VertexBinding& vertex_binding :
       vertex_shader.vertex_bindings()) {
    if (vertex_binding.fetch_constant == fetch_constant_index) {
      binding = &vertex_binding;
      break;
    }
  }
  if (!binding || binding->attributes.empty()) {
    return;
  }
  uint32_t index_min_unsigned, index_max_unsigned;
  GetVertexIndexRange(regs, index_min_unsigned, index_max_unsigned);
  int64_t index_min = index_min_unsigned, index_max = index_max_unsigned;
  int64_t first_word = INT64_MAX, end_word = INT64_MIN;
  for (const Shader::VertexBinding::Attribute& attribute :
       binding->attributes) {
    if (!attribute.fetched_with_initial_r0_x) {
      return;
    }
    const ParsedVertexFetchInstruction& fetch_instr = attribute.fetch_instr;
    int64_t stride = fetch_instr.attributes.stride;
    int64_t offset = fetch_instr.attributes.offset;
    first_word = std::min(first_word, index_min * stride + offset);
    // An element is up to 4 words.
    end_word = std::max(end_word, index_max * stride + offset + 4);
  }
  int64_t buffer_start = start;
  int64_t buffer_end = buffer_start + length;
  int64_t read_start =
      std::clamp(buffer_start + first_word * 4, buffer_start, buffer_end);
  int64_t read_end =
      std::clamp(buffer_start + end_word * 4, read_start, buffer_end);
  start = uint32_t(read_start);
  length = uint32_t(read_end - read_start);
}

namespace {

// Both ends of the values a register component may have in the host shader. A
// value that isn't known is infinite.
struct ShaderValueRange {
  float low = -INFINITY;
  float high = INFINITY;
  // Whether the value is index_factor * the vertex index + index_offset in
  // every invocation, with the host shader rounding nothing on the way.
  bool is_index_linear = false;
  double index_factor = 0.0;
  double index_offset = 0.0;
  bool is_known() const { return std::isfinite(low) && std::isfinite(high); }
};

// For a range that has the lowest and the highest value of a linear function of
// the vertex index as its ends. Only integers that floats hold exactly are
// followed, as operations on them are exact.
void SetShaderValueRangeLinear(ShaderValueRange& range, double index_factor,
                               double index_offset) {
  range.is_index_linear = range.is_known() && std::abs(range.low) <= 0x1p24f &&
                          std::abs(range.high) <= 0x1p24f &&
                          std::trunc(index_factor) == index_factor &&
                          std::trunc(index_offset) == index_offset;
  range.index_factor = index_factor;
  range.index_offset = index_offset;
}

// Whether adding two floats as doubles doesn't round.
bool IsDoubleSumExact(float a, float b) {
  double a_abs = std::abs(double(a));
  double b_abs = std::abs(double(b));
  return a_abs == 0.0 || b_abs == 0.0 ||
         std::max(a_abs, b_abs) < std::min(a_abs, b_abs) * 0x1p28;
}

// What the host shader may have for a result between two bounds, as it may
// round to the nearest or toward zero and flush denormals.
ShaderValueRange RoundShaderValueRange(double low, bool is_low_exact,
                                       double high, bool is_high_exact) {
  if (!(low <= high) || !(low >= -FLT_MAX) || !(high <= FLT_MAX)) {
    return ShaderValueRange();
  }
  ShaderValueRange range;
  range.low = float(low);
  if (!is_low_exact || double(range.low) != low) {
    range.low = std::nextafter(range.low, -INFINITY);
  }
  if (range.low > 0.0f && range.low < FLT_MIN) {
    range.low = 0.0f;
  }
  range.high = float(high);
  if (!is_high_exact || double(range.high) != high) {
    range.high = std::nextafter(range.high, INFINITY);
  }
  if (range.high < 0.0f && range.high > -FLT_MIN) {
    range.high = 0.0f;
  }
  return range;
}

ShaderValueRange NegateShaderValueRange(const ShaderValueRange& a) {
  ShaderValueRange range;
  range.low = -a.high;
  range.high = -a.low;
  range.is_index_linear = a.is_index_linear;
  range.index_factor = -a.index_factor;
  range.index_offset = -a.index_offset;
  return range;
}

ShaderValueRange AddShaderValueRanges(const ShaderValueRange& a,
                                      const ShaderValueRange& b) {
  if (!a.is_known() || !b.is_known()) {
    return ShaderValueRange();
  }
  ShaderValueRange range = RoundShaderValueRange(
      double(a.low) + double(b.low), IsDoubleSumExact(a.low, b.low),
      double(a.high) + double(b.high), IsDoubleSumExact(a.high, b.high));
  if (a.is_index_linear && b.is_index_linear) {
    SetShaderValueRangeLinear(range, a.index_factor + b.index_factor,
                              a.index_offset + b.index_offset);
  }
  return range;
}

ShaderValueRange MultiplyShaderValueRanges(const ShaderValueRange& a,
                                           const ShaderValueRange& b) {
  if (!a.is_known() || !b.is_known()) {
    return ShaderValueRange();
  }
  // Products of two floats are exact as doubles.
  double products[] = {
      double(a.low) * double(b.low), double(a.low) * double(b.high),
      double(a.high) * double(b.low), double(a.high) * double(b.high)};
  auto bounds = std::minmax_element(std::begin(products), std::end(products));
  ShaderValueRange range =
      RoundShaderValueRange(*bounds.first, true, *bounds.second, true);
  // Linear if one of the two is a constant.
  if (a.is_index_linear && b.is_index_linear &&
      (a.index_factor == 0.0 || b.index_factor == 0.0)) {
    SetShaderValueRangeLinear(
        range,
        a.index_factor * b.index_offset + b.index_factor * a.index_offset,
        a.index_offset * b.index_offset);
  }
  return range;
}

// For the operations that keep the order of the values, don't round and leave
// integers as they are.
template <typename Operation>
ShaderValueRange MapShaderValueRange(const ShaderValueRange& a,
                                     Operation operation) {
  ShaderValueRange range;
  if (a.is_known()) {
    range.low = operation(a.low);
    range.high = operation(a.high);
    range.is_index_linear = a.is_index_linear;
    range.index_factor = a.index_factor;
    range.index_offset = a.index_offset;
  }
  return range;
}
// For choosing one of two values in a way that keeps their order.
template <typename Operation>
ShaderValueRange MapShaderValueRanges(const ShaderValueRange& a,
                                      const ShaderValueRange& b,
                                      Operation operation) {
  ShaderValueRange range;
  if (a.is_known() && b.is_known()) {
    range.low = operation(a.low, b.low);
    range.high = operation(a.high, b.high);
    if (a.is_index_linear && b.is_index_linear &&
        a.index_factor == b.index_factor && a.index_offset == b.index_offset) {
      range.is_index_linear = true;
      range.index_factor = a.index_factor;
      range.index_offset = a.index_offset;
    }
  }
  return range;
}

ShaderValueRange FractionShaderValueRange(const ShaderValueRange& a) {
  ShaderValueRange range;
  if (a.is_known()) {
    range.low = 0.0f;
    range.high = 1.0f;
  }
  return range;
}

struct MemExportAddressState {
  ShaderValueRange registers[xenos::kMaxShaderTempRegisters][4];
  ShaderValueRange ps;
};

ShaderValueRange GetOperandValueRange(const RegisterFile& regs,
                                      uint32_t float_constants_base,
                                      const MemExportAddressState& state,
                                      const InstructionOperand& operand,
                                      uint32_t component_index) {
  ShaderValueRange range;
  SwizzleSource component = operand.GetComponent(component_index);
  if (operand.storage_addressing_mode !=
          InstructionStorageAddressingMode::kAbsolute ||
      component > SwizzleSource::kW) {
    return range;
  }
  uint32_t component_offset = uint32_t(component) - uint32_t(SwizzleSource::kX);
  if (operand.storage_source == InstructionStorageSource::kRegister) {
    range = state.registers[operand.storage_index][component_offset];
  } else if (operand.storage_source ==
             InstructionStorageSource::kConstantFloat) {
    uint32_t constant_index = float_constants_base + operand.storage_index;
    if (constant_index >= 512) {
      return range;
    }
    float value = regs.Get<float>(XE_GPU_REG_SHADER_CONSTANT_000_X +
                                  constant_index * 4 + component_offset);
    // The host may flush a denormal.
    bool is_denormal = std::abs(value) < FLT_MIN;
    range.low = is_denormal ? std::min(value, 0.0f) : value;
    range.high = is_denormal ? std::max(value, 0.0f) : value;
    SetShaderValueRangeLinear(range, 0.0, value);
  }
  if (!range.is_known()) {
    return ShaderValueRange();
  }
  if (operand.is_absolute_value) {
    if (range.high <= 0.0f) {
      range = NegateShaderValueRange(range);
    } else if (range.low < 0.0f) {
      range.high = std::max(-range.low, range.high);
      range.low = 0.0f;
      range.is_index_linear = false;
    }
  }
  if (operand.is_negated) {
    range = NegateShaderValueRange(range);
  }
  return range;
}

ShaderValueRange GetAluVectorResultRange(const RegisterFile& regs,
                                         uint32_t float_constants_base,
                                         const MemExportAddressState& state,
                                         const ParsedAluInstruction& alu,
                                         uint32_t component_index) {
  auto operand = [&](uint32_t operand_index) {
    return GetOperandValueRange(regs, float_constants_base, state,
                                alu.vector_operands[operand_index],
                                component_index);
  };
  switch (alu.vector_opcode) {
    case ucode::AluVectorOpcode::kAdd:
      return AddShaderValueRanges(operand(0), operand(1));
    case ucode::AluVectorOpcode::kMul:
      return MultiplyShaderValueRanges(operand(0), operand(1));
    case ucode::AluVectorOpcode::kMad:
      // The host shader rounds the product before adding.
      return AddShaderValueRanges(
          MultiplyShaderValueRanges(operand(0), operand(1)), operand(2));
    case ucode::AluVectorOpcode::kMax:
      return MapShaderValueRanges(operand(0), operand(1), [](float a, float b) {
        return std::max(a, b);
      });
    case ucode::AluVectorOpcode::kMin:
      return MapShaderValueRanges(operand(0), operand(1), [](float a, float b) {
        return std::min(a, b);
      });
    case ucode::AluVectorOpcode::kFrc:
      return FractionShaderValueRange(operand(0));
    case ucode::AluVectorOpcode::kTrunc:
      return MapShaderValueRange(operand(0),
                                 [](float a) { return std::trunc(a); });
    case ucode::AluVectorOpcode::kFloor:
      return MapShaderValueRange(operand(0),
                                 [](float a) { return std::floor(a); });
    default:
      return ShaderValueRange();
  }
}

ShaderValueRange GetAluScalarResultRange(const RegisterFile& regs,
                                         uint32_t float_constants_base,
                                         const MemExportAddressState& state,
                                         const ParsedAluInstruction& alu) {
  auto operand = [&](uint32_t operand_index, uint32_t component_index) {
    return GetOperandValueRange(regs, float_constants_base, state,
                                alu.scalar_operands[operand_index],
                                component_index);
  };
  switch (alu.scalar_opcode) {
    case ucode::AluScalarOpcode::kAdds:
      return AddShaderValueRanges(operand(0, 0), operand(0, 1));
    case ucode::AluScalarOpcode::kSubs:
      return AddShaderValueRanges(operand(0, 0),
                                  NegateShaderValueRange(operand(0, 1)));
    case ucode::AluScalarOpcode::kMuls:
      return MultiplyShaderValueRanges(operand(0, 0), operand(0, 1));
    case ucode::AluScalarOpcode::kMulsPrev:
      return MultiplyShaderValueRanges(operand(0, 0), state.ps);
    case ucode::AluScalarOpcode::kMaxs:
      return MapShaderValueRanges(
          operand(0, 0), operand(0, 1),
          [](float a, float b) { return std::max(a, b); });
    case ucode::AluScalarOpcode::kMins:
      return MapShaderValueRanges(
          operand(0, 0), operand(0, 1),
          [](float a, float b) { return std::min(a, b); });
    case ucode::AluScalarOpcode::kFrcs:
      return FractionShaderValueRange(operand(0, 0));
    case ucode::AluScalarOpcode::kTruncs:
      return MapShaderValueRange(operand(0, 0),
                                 [](float a) { return std::trunc(a); });
    case ucode::AluScalarOpcode::kFloors:
      return MapShaderValueRange(operand(0, 0),
                                 [](float a) { return std::floor(a); });
    case ucode::AluScalarOpcode::kMulsc0:
    case ucode::AluScalarOpcode::kMulsc1:
      return MultiplyShaderValueRanges(operand(0, 0), operand(1, 0));
    case ucode::AluScalarOpcode::kAddsc0:
    case ucode::AluScalarOpcode::kAddsc1:
      return AddShaderValueRanges(operand(0, 0), operand(1, 0));
    case ucode::AluScalarOpcode::kSubsc0:
    case ucode::AluScalarOpcode::kSubsc1:
      return AddShaderValueRanges(operand(0, 0),
                                  NegateShaderValueRange(operand(1, 0)));
    case ucode::AluScalarOpcode::kRetainPrev:
      return state.ps;
    default:
      return ShaderValueRange();
  }
}

ShaderValueRange SaturateShaderValueRange(const ShaderValueRange& a) {
  ShaderValueRange range;
  range.low = a.is_known() ? std::clamp(a.low, 0.0f, 1.0f) : 0.0f;
  range.high = a.is_known() ? std::clamp(a.high, 0.0f, 1.0f) : 1.0f;
  return range;
}

// Adds the elements first_element to last_element of the stream in a float
// constant, as far as the stream has them. Returns the size of an element in
// bytes, or 0 if nothing was added.
uint32_t AddMemExportStreamRange(const RegisterFile& regs,
                                 uint32_t float_constant_index,
                                 uint32_t first_element, uint32_t last_element,
                                 std::vector<MemExportRange>& ranges_out) {
  xenos::xe_gpu_memexport_stream_t stream =
      regs.GetMemExportStream(float_constant_index);
  // Safety checks for stream constants potentially not set up if the export
  // isn't done on the control flow path taken by the shader (not checking the
  // Y component because the index is more likely to be constructed
  // arbitrarily).
  // The hardware validates the upper bits of eA according to the
  // IPR2015-00325 sequencer specification.
  if (stream.const_0x1 != 0x1 || stream.const_0x4b0 != 0x4B0 ||
      stream.const_0x96 != 0x96 || !stream.index_count) {
    return 0;
  }
  const FormatInfo& format_info =
      *FormatInfo::Get(xenos::TextureFormat(stream.format));
  if (format_info.type != FormatType::kResolvable) {
    XELOGE("Unsupported memexport format {}",
           FormatInfo::GetName(format_info.format));
    // Translated shaders shouldn't be performing exports with an unknown
    // format, the draw can still be performed.
    return 0;
  }
  last_element = std::min(last_element, uint32_t(stream.index_count) - 1);
  if (first_element > last_element) {
    return 0;
  }
  uint32_t element_size_bytes = format_info.bits_per_pixel >> 3;
  // Mask to physical like the shader - the guest may use a mirror window.
  uint32_t stream_base_address =
      xenos::CpuToGpu(uint32_t(stream.base_address) << 2);
  uint32_t range_start =
      (stream_base_address + first_element * element_size_bytes) & ~uint32_t(3);
  uint32_t range_end =
      stream_base_address + (last_element + 1) * element_size_bytes;
  // Try to reduce the number of shared memory operations when writing
  // different elements into the same buffer through different exports
  // (happens in 4D5307E6).
  for (MemExportRange& range : ranges_out) {
    uint32_t other_start = range.base_address_dwords << 2;
    uint32_t other_end = other_start + range.size_bytes;
    if (range_start > other_end || other_start > range_end) {
      continue;
    }
    uint32_t merged_start = std::min(range_start, other_start);
    range.base_address_dwords = merged_start >> 2;
    range.size_bytes = std::max(range_end, other_end) - merged_start;
    return element_size_bytes;
  }
  ranges_out.emplace_back(range_start >> 2, range_end - range_start);
  return element_size_bytes;
}

}  // namespace

void AddMemExportRanges(const RegisterFile& regs, const Shader& shader,
                        std::vector<MemExportRange>& ranges_out,
                        bool is_r0_x_vertex_index,
                        bool* is_range_fully_written_out) {
  if (is_range_fully_written_out) {
    *is_range_fully_written_out = false;
  }
  bool is_fully_written = is_range_fully_written_out && ranges_out.empty();
  uint32_t eM_written = shader.memexport_eM_written();
  if (!eM_written) {
    // The shader has eA writes, but no real exports.
    return;
  }
  uint32_t float_constants_base = shader.type() == xenos::ShaderType::kVertex
                                      ? regs.Get<reg::SQ_VS_CONST>().base
                                      : regs.Get<reg::SQ_PS_CONST>().base;
  const std::vector<Shader::MemExportAddressStep>& steps =
      shader.memexport_address_steps();
  if (!is_r0_x_vertex_index || steps.empty()) {
    for (uint32_t constant_index : shader.memexport_stream_constants()) {
      AddMemExportStreamRange(regs, float_constants_base + constant_index, 0,
                              UINT32_MAX, ranges_out);
    }
    return;
  }

  // Follow the eA calculations with the vertex indices of the draw as a range.
  MemExportAddressState state;
  uint32_t vertex_index_min, vertex_index_max;
  bool is_every_vertex_index_drawn =
      GetVertexIndexRange(regs, vertex_index_min, vertex_index_max);
  state.registers[0][0].low = float(vertex_index_min);
  state.registers[0][0].high = float(vertex_index_max);
  if (is_every_vertex_index_drawn) {
    SetShaderValueRangeLinear(state.registers[0][0], 1.0, 0.0);
  }
  bool is_unconditional = shader.is_memexport_unconditional();
  // The bytes written for the lowest vertex index by the exports so far and
  // how far from them those for the next index are.
  uint32_t export_count = 0;
  bool is_any_export_cut = false;
  double vertex_start = 0.0, vertex_end = 0.0, vertex_stride = 0.0;
  for (const Shader::MemExportAddressStep& step : steps) {
    if (!step.is_alu) {
      int32_t unknown_register_first = int32_t(step.unknown_register);
      int32_t unknown_register_last = unknown_register_first;
      xenos::LoopConstant loop_constant;
      loop_constant.value = 0;
      uint32_t iteration_count = 1;
      if (step.unknown_loop_constant != UINT32_MAX) {
        loop_constant.value = regs[XE_GPU_REG_SHADER_CONSTANT_LOOP_00 +
                                   step.unknown_loop_constant];
        iteration_count = loop_constant.count;
      }
      int32_t loop_address = int32_t(loop_constant.start);
      for (uint32_t i = 0; i < iteration_count;
           ++i, loop_address += loop_constant.step) {
        if (step.unknown_loop_constant != UINT32_MAX) {
          // The host clamps to the registers it has, which may be more than
          // the shader addresses statically.
          int32_t register_bound =
              int32_t(shader.register_static_address_bound());
          int32_t relative_register =
              int32_t(step.unknown_register) + loop_address;
          unknown_register_last =
              std::clamp(relative_register, int32_t(0),
                         int32_t(xenos::kMaxShaderTempRegisters) - 1);
          unknown_register_first =
              relative_register < register_bound
                  ? unknown_register_last
                  : std::max(register_bound - 1, int32_t(0));
        }
        for (int32_t j = unknown_register_first; j <= unknown_register_last;
             ++j) {
          for (uint32_t k = 0; k < 4; ++k) {
            if (step.unknown_components & (1 << k)) {
              state.registers[j][k] = ShaderValueRange();
            }
          }
        }
      }
      continue;
    }
    // Both operations read the operands before either result is written.
    const ParsedAluInstruction& alu = step.alu;
    const InstructionResult& vector_result = alu.vector_and_constant_result;
    ShaderValueRange vector_values[4];
    for (uint32_t i = 0; i < 4; ++i) {
      if (!(step.alu_vector_components & (1 << i))) {
        continue;
      }
      ShaderValueRange& value = vector_values[i];
      if (vector_result.components[i] > SwizzleSource::kW) {
        value.low = value.high =
            vector_result.components[i] == SwizzleSource::k1 ? 1.0f : 0.0f;
        SetShaderValueRangeLinear(value, 0.0, value.low);
        continue;
      }
      value =
          GetAluVectorResultRange(regs, float_constants_base, state, alu, i);
      if (vector_result.is_clamped) {
        value = SaturateShaderValueRange(value);
      }
    }
    ShaderValueRange scalar_value;
    if (step.alu_scalar) {
      scalar_value =
          GetAluScalarResultRange(regs, float_constants_base, state, alu);
    }

    if (step.stream_constant != UINT32_MAX) {
      // An export is done for an index in Y that is 2^23 plus a 23-bit integer.
      const ShaderValueRange& index_value = vector_values[1];
      float first_value = 0x1p23f, last_value = 0x1p24f - 1.0f;
      if (index_value.is_known()) {
        first_value = std::max(std::ceil(index_value.low), first_value);
        last_value = std::min(std::floor(index_value.high), last_value);
      }
      // eM# is written to the element # after the one at the index.
      uint32_t export_eM = is_unconditional ? step.eM_written : eM_written;
      uint32_t eM_first;
      xe::bit_scan_forward(export_eM, &eM_first);
      uint32_t eM_last = xe::log2_floor(export_eM);
      uint32_t stream_constant_index =
          float_constants_base + step.stream_constant;
      uint32_t element_size_bytes = 0;
      if (first_value <= last_value) {
        element_size_bytes = AddMemExportStreamRange(
            regs, stream_constant_index,
            uint32_t(first_value) - (UINT32_C(1) << 23) + eM_first,
            uint32_t(last_value) - (UINT32_C(1) << 23) + eM_last, ranges_out);
      }
      // Every byte of the range is written if each vertex index does all the
      // exports for the streams as they are in the constants, the elements of
      // one index have no gaps between them and they reach those of the next.
      // The elements also have to be whole dwords, as smaller ones are stored
      // into the dwords read around them.
      uint32_t eM_count = eM_last - eM_first + 1;
      auto is_stream_component = [&](uint32_t component) {
        const ShaderValueRange& value = vector_values[component];
        return value.low == value.high &&
               value.low ==
                   regs.Get<float>(XE_GPU_REG_SHADER_CONSTANT_000_X +
                                   stream_constant_index * 4 + component);
      };
      // The ends of the range may be beyond what the linear function has.
      double index_at_min = index_value.index_factor * vertex_index_min +
                            index_value.index_offset;
      double index_at_max = index_value.index_factor * vertex_index_max +
                            index_value.index_offset;
      if (!is_fully_written || !is_unconditional || !element_size_bytes ||
          (element_size_bytes & 3) ||
          export_eM != ((UINT32_C(1) << eM_count) - 1) << eM_first ||
          !index_value.is_index_linear ||
          double(index_value.low) != std::min(index_at_min, index_at_max) ||
          double(index_value.high) != std::max(index_at_min, index_at_max) ||
          index_value.low < 0x1p23f || index_value.high >= 0x1p24f ||
          !is_stream_component(0) || !is_stream_component(2) ||
          !is_stream_component(3)) {
        is_fully_written = false;
      } else {
        xenos::xe_gpu_memexport_stream_t stream =
            regs.GetMemExportStream(stream_constant_index);
        double export_start =
            double(xenos::CpuToGpu(uint32_t(stream.base_address) << 2)) +
            (index_at_min - 0x1p23 + eM_first) * element_size_bytes;
        double export_end = export_start + eM_count * element_size_bytes;
        double export_stride = index_value.index_factor * element_size_bytes;
        if (!export_count) {
          vertex_start = export_start;
          vertex_end = export_end;
          vertex_stride = export_stride;
        } else if (export_start > vertex_end || export_end < vertex_start ||
                   export_stride != vertex_stride) {
          is_fully_written = false;
        }
        vertex_start = std::min(vertex_start, export_start);
        vertex_end = std::max(vertex_end, export_end);
        ++export_count;
        is_any_export_cut |= double(index_value.high) - 0x1p23 + eM_last >=
                             double(stream.index_count);
      }
    } else if (vector_result.storage_target ==
               InstructionStorageTarget::kRegister) {
      for (uint32_t i = 0; i < 4; ++i) {
        if (step.alu_vector_components & (1 << i)) {
          state.registers[vector_result.storage_index][i] = vector_values[i];
        }
      }
    }
    if (step.alu_scalar) {
      if (alu.scalar_opcode != ucode::AluScalarOpcode::kRetainPrev) {
        state.ps = scalar_value;
      }
      const InstructionResult& scalar_result = alu.scalar_result;
      if (scalar_result.storage_target == InstructionStorageTarget::kRegister) {
        if (scalar_result.is_clamped) {
          scalar_value = SaturateShaderValueRange(scalar_value);
        }
        uint32_t scalar_write_mask = scalar_result.GetUsedWriteMask();
        for (uint32_t i = 0; i < 4; ++i) {
          if (scalar_write_mask & (1 << i)) {
            state.registers[scalar_result.storage_index][i] = scalar_value;
          }
        }
      }
    }
  }

  // Cutting exports off at the end of their streams leaves gaps if the others
  // go further. The shader wraps addresses past the end of the physical memory.
  if (is_fully_written && export_count && ranges_out.size() == 1 &&
      std::abs(vertex_stride) <= vertex_end - vertex_start &&
      (export_count == 1 || !is_any_export_cut)) {
    uint32_t range_last = (ranges_out.front().base_address_dwords << 2) +
                          ranges_out.front().size_bytes - 1;
    *is_range_fully_written_out = xenos::CpuToGpu(range_last) == range_last;
  }
}

XE_NOINLINE
XE_NOALIAS

xenos::CopySampleSelect SanitizeCopySampleSelect(
    xenos::CopySampleSelect copy_sample_select, xenos::MsaaSamples msaa_samples,
    bool is_depth) {
  // Depth can't be averaged.
  if (msaa_samples >= xenos::MsaaSamples::k4X) {
    if (copy_sample_select > xenos::CopySampleSelect::k0123) {
      copy_sample_select = xenos::CopySampleSelect::k0123;
    }
    if (is_depth) {
      switch (copy_sample_select) {
        case xenos::CopySampleSelect::k01:
        case xenos::CopySampleSelect::k0123:
          copy_sample_select = xenos::CopySampleSelect::k0;
          break;
        case xenos::CopySampleSelect::k23:
          copy_sample_select = xenos::CopySampleSelect::k2;
          break;
        default:
          break;
      }
    }
  } else if (msaa_samples >= xenos::MsaaSamples::k2X) {
    switch (copy_sample_select) {
      case xenos::CopySampleSelect::k2:
        copy_sample_select = xenos::CopySampleSelect::k0;
        break;
      case xenos::CopySampleSelect::k3:
        copy_sample_select = xenos::CopySampleSelect::k1;
        break;
      default:
        if (copy_sample_select > xenos::CopySampleSelect::k01) {
          copy_sample_select = xenos::CopySampleSelect::k01;
        }
    }
    if (is_depth && copy_sample_select == xenos::CopySampleSelect::k01) {
      copy_sample_select = xenos::CopySampleSelect::k0;
    }
  } else {
    copy_sample_select = xenos::CopySampleSelect::k0;
  }
  return copy_sample_select;
}

void GetResolveEdramTileSpan(ResolveEdramInfo edram_info,
                             ResolveCoordinateInfo coordinate_info,
                             uint32_t height_div_8, uint32_t& base_out,
                             uint32_t& row_length_used_out,
                             uint32_t& rows_out) {
  // Due to 64bpp, and also not to make an assumption that the offsets are
  // limited to (80 - 8, 8 - 8) with 2x MSAA, and (40 - 8, 8 - 8) with 4x MSAA,
  // still taking the offset into account.
  uint32_t x_scale_log2 =
      3 + uint32_t(edram_info.msaa_samples >= xenos::MsaaSamples::k4X) +
      edram_info.format_is_64bpp;
  uint32_t x0 = (coordinate_info.edram_offset_x_div_8 << x_scale_log2) /
                xenos::kEdramTileWidthSamples;
  uint32_t x1 =
      (((coordinate_info.edram_offset_x_div_8 + coordinate_info.width_div_8)
        << x_scale_log2) +
       (xenos::kEdramTileWidthSamples - 1)) /
      xenos::kEdramTileWidthSamples;
  uint32_t y_scale_log2 =
      3 + uint32_t(edram_info.msaa_samples >= xenos::MsaaSamples::k2X);
  uint32_t y0 = (coordinate_info.edram_offset_y_div_8 << y_scale_log2) /
                xenos::kEdramTileHeightSamples;
  uint32_t y1 =
      (((coordinate_info.edram_offset_y_div_8 + height_div_8) << y_scale_log2) +
       (xenos::kEdramTileHeightSamples - 1)) /
      xenos::kEdramTileHeightSamples;
  base_out = edram_info.base_tiles + y0 * edram_info.pitch_tiles + x0;
  row_length_used_out = x1 - x0;
  rows_out = y1 - y0;
}

constexpr ResolveCopyShaderInfo
    resolve_copy_shader_info[size_t(ResolveCopyShaderIndex::kCount)] = {
        {"Resolve Copy Fast 32bpp 1x/2xMSAA", 6, 3},
        {"Resolve Copy Fast 32bpp 4xMSAA", 6, 3},
        {"Resolve Copy Fast 64bpp 1x/2xMSAA", 5, 3},
        {"Resolve Copy Fast 64bpp 4xMSAA", 5, 3},
        {"Resolve Copy Full 8bpp", 6, 3},
        {"Resolve Copy Full 16bpp", 5, 3},
        {"Resolve Copy Full 32bpp", 5, 3},
        {"Resolve Copy Full 64bpp", 5, 3},
        {"Resolve Copy Full 128bpp", 4, 3},
        {"Resolve Copy DXT3A as 1_1_1_1", 8, 3},
};
XE_MSVC_OPTIMIZE_SMALL()
bool GetResolveInfo(const RegisterFile& regs, const Memory& memory,
                    TraceWriter& trace_writer, uint32_t draw_resolution_scale_x,
                    uint32_t draw_resolution_scale_y, uint32_t edram_tile_count,
                    bool fixed_rg16_truncated_to_minus_1_to_1,
                    bool fixed_rgba16_truncated_to_minus_1_to_1,
                    ResolveInfo& info_out) {
  // Don't pass uninitialized values to shaders, not to leak data to frame
  // captures. Also initialize an invalid resolve to empty.
  info_out.coordinate_info.packed = 0;
  info_out.height_div_8 = 0;

  auto rb_copy_control = regs.Get<reg::RB_COPY_CONTROL>();
  info_out.rb_copy_control = rb_copy_control;

  bool is_convert_to_1111 =
      rb_copy_control.copy_command == xenos::CopyCommand::kConvertTo1111;
  if (rb_copy_control.copy_command != xenos::CopyCommand::kRaw &&
      rb_copy_control.copy_command != xenos::CopyCommand::kConvert &&
      !is_convert_to_1111) {
    XELOGE(
        "Unsupported resolve copy command {}. Report the game to Xenia "
        "developers",
        uint32_t(rb_copy_control.copy_command));
    assert_always();
    return false;
  }

  // Get the extent of pixels covered by the resolve rectangle, according to the
  // top-left rasterization rule.
  // D3D9 HACK: Vertices to use are always in vf0, and are written by the CPU.
  xenos::xe_gpu_vertex_fetch_t fetch = regs.GetVertexFetch(0);
  if (fetch.type != xenos::FetchConstantType::kVertex || fetch.size != 3 * 2) {
    XELOGE("Unsupported resolve vertex buffer format");
    assert_always();
    return false;
  }
  trace_writer.WriteMemoryRead(fetch.address * sizeof(uint32_t),
                               fetch.size * sizeof(uint32_t));
  const float* vertices_guest = reinterpret_cast<const float*>(
      memory.TranslatePhysical(fetch.address * sizeof(uint32_t)));
  // Most vertices have a negative half-pixel offset applied, which we reverse.
  float half_pixel_offset =
      regs.Get<reg::PA_SU_VTX_CNTL>().pix_center == xenos::PixelCenter::kD3DZero
          ? 0.5f
          : 0.0f;
  int32_t vertices_fixed[6];
  float vertices_swapped[6];
  for (size_t i = 0; i < xe::countof(vertices_fixed); ++i) {
    vertices_swapped[i] = xenos::GpuSwap(vertices_guest[i], fetch.endian);
    vertices_fixed[i] =
        ui::FloatToD3D11Fixed16p8(vertices_swapped[i] + half_pixel_offset);
  }

  // Inclusive.
  int32_t x0 = std::min(std::min(vertices_fixed[0], vertices_fixed[2]),
                        vertices_fixed[4]);
  int32_t y0 = std::min(std::min(vertices_fixed[1], vertices_fixed[3]),
                        vertices_fixed[5]);
  // Exclusive.
  int32_t x1 = std::max(std::max(vertices_fixed[0], vertices_fixed[2]),
                        vertices_fixed[4]);
  int32_t y1 = std::max(std::max(vertices_fixed[1], vertices_fixed[3]),
                        vertices_fixed[5]);
  // Top-left - include .5 (0.128 treated as 0 covered, 0.129 as 0 not covered).
  x0 = (x0 + 127) >> 8;
  y0 = (y0 + 127) >> 8;
  // Bottom-right - exclude .5.
  x1 = (x1 + 127) >> 8;
  y1 = (y1 + 127) >> 8;

  auto pa_sc_window_offset = regs.Get<reg::PA_SC_WINDOW_OFFSET>();

  // Apply the window offset to the vertices.
  if (regs.Get<reg::PA_SU_SC_MODE_CNTL>().vtx_window_offset_enable) {
    x0 += pa_sc_window_offset.window_x_offset;
    y0 += pa_sc_window_offset.window_y_offset;
    x1 += pa_sc_window_offset.window_x_offset;
    y1 += pa_sc_window_offset.window_y_offset;
  }

  // Apply the scissor and prevent negative origin (behind the EDRAM base).
  Scissor scissor;
  // False because clamping to the surface pitch will be done later (it will be
  // aligned to the resolve alignment here, for resolving from render targets
  // with a pitch that is not a multiple of 8).
  GetScissor(regs, scissor, false);
  int32_t scissor_right = int32_t(scissor.offset[0] + scissor.extent[0]);
  int32_t scissor_bottom = int32_t(scissor.offset[1] + scissor.extent[1]);
  x0 = std::clamp(x0, int32_t(scissor.offset[0]), scissor_right);
  y0 = std::clamp(y0, int32_t(scissor.offset[1]), scissor_bottom);
  x1 = std::clamp(x1, int32_t(scissor.offset[0]), scissor_right);
  y1 = std::clamp(y1, int32_t(scissor.offset[1]), scissor_bottom);

  assert_true(x0 <= x1 && y0 <= y1);

  // Direct3D 9's D3DDevice_Resolve internally rounds the right/bottom of the
  // rectangle internally to 8. While all the alignment should have already been
  // done by Direct3D 9, just for safety of host implementation of resolve,
  // force-align the rectangle by expanding (D3D9 expands to the right/bottom
  // for some reason and takes the left/top as given, only requiring them to be
  // aligned, but logically it would make sense to expand to the left/top too).
  x0 &= ~int32_t(xenos::kResolveAlignmentPixels - 1);
  y0 &= ~int32_t(xenos::kResolveAlignmentPixels - 1);
  x1 = xe::align(x1, int32_t(xenos::kResolveAlignmentPixels));
  y1 = xe::align(y1, int32_t(xenos::kResolveAlignmentPixels));

  auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  if (rb_surface_info.msaa_samples > xenos::MsaaSamples::k4X) {
    // Safety check because a lot of code assumes up to 4x.
    assert_always();
    XELOGE(
        "{}x MSAA requested by the guest in a resolve, Xenos only supports up "
        "to 4x",
        uint32_t(1) << uint32_t(rb_surface_info.msaa_samples));
    return false;
  }

  // Clamp to the EDRAM surface pitch (maximum possible surface pitch is also
  // assumed to be the largest resolvable size).
  int32_t surface_pitch_aligned =
      int32_t(rb_surface_info.surface_pitch &
              ~uint32_t(xenos::kResolveAlignmentPixels - 1));
  if (x1 > surface_pitch_aligned) {
    XELOGE("Resolve region {} <= x < {} is outside the surface pitch {}", x0,
           x1, surface_pitch_aligned);
    x0 = std::min(x0, surface_pitch_aligned);
    x1 = std::min(x1, surface_pitch_aligned);
  }
  assert_true(x1 - x0 <= int32_t(xenos::kMaxResolveSize));

  // Clamp the height to a sane value (to make sure it can fit in the packed
  // shader constant).
  if (y1 - y0 > int32_t(xenos::kMaxResolveSize)) {
    XELOGE("Resolve region {} <= y < {} is taller than {}", y0, y1,
           xenos::kMaxResolveSize);
    y1 = y0 + int32_t(xenos::kMaxResolveSize);
  }
  // If the region is empty or inverted after clipping (e.g., entirely outside
  // EDRAM bounds due to window offset), treat as a no-op rather than an error.
  // The caller checks width/height and skips the resolve.
  // Reduces log spam in Forza Horizon 1/2 which seem to do a lot of these
  // resolves without any visible impact on rendering.
  if (x0 >= x1 || y0 >= y1) {
    info_out.coordinate_info.width_div_8 = 0;
    info_out.height_div_8 = 0;
    return true;
  }

  info_out.coordinate_info.width_div_8 =
      uint32_t(x1 - x0) >> xenos::kResolveAlignmentPixelsLog2;
  info_out.height_div_8 =
      uint32_t(y1 - y0) >> xenos::kResolveAlignmentPixelsLog2;
  // 3 bits for each.
  assert_true(draw_resolution_scale_x <= 7);
  assert_true(draw_resolution_scale_y <= 7);
  info_out.coordinate_info.draw_resolution_scale_x = draw_resolution_scale_x;
  info_out.coordinate_info.draw_resolution_scale_y = draw_resolution_scale_y;
  info_out.coordinate_info.edram_tile_count_log2 =
      xe::log2_floor(edram_tile_count);

  // Handle the destination.
  bool is_depth =
      rb_copy_control.copy_src_select >= xenos::kMaxColorRenderTargets;
  // Get the sample selection to safely pass to the shader.
  xenos::CopySampleSelect sample_select =
      SanitizeCopySampleSelect(rb_copy_control.copy_sample_select,
                               rb_surface_info.msaa_samples, is_depth);
  if (rb_copy_control.copy_sample_select != sample_select) {
    XELOGW(
        "Incorrect resolve sample selected for {}-sample {}: {}, treating like "
        "{}",
        1 << uint32_t(rb_surface_info.msaa_samples),
        is_depth ? "depth" : "color",
        static_cast<uint32_t>(rb_copy_control.copy_sample_select),
        static_cast<uint32_t>(sample_select));
  }
  info_out.copy_dest_coordinate_info.copy_sample_select = sample_select;
  // Get the format to pass to the shader in a unified way - for depth (for
  // which Direct3D 9 specifies the k_8_8_8_8 uint destination format), make
  // sure the shader won't try to do conversion - pass proper k_24_8 or
  // k_24_8_FLOAT.
  auto rb_copy_dest_info = regs.Get<reg::RB_COPY_DEST_INFO>();
  xenos::TextureFormat dest_format;
  auto rb_depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  if (is_depth) {
    dest_format = DepthRenderTargetToTextureFormat(rb_depth_info.depth_format);
  } else {
    dest_format = xenos::TextureFormat(rb_copy_dest_info.copy_dest_format);
    switch (dest_format) {
      case xenos::TextureFormat::k_8_A:
      case xenos::TextureFormat::k_8_B:
        dest_format = xenos::TextureFormat::k_8;
        break;
      case xenos::TextureFormat::k_8_8_8_8_A:
        dest_format = xenos::TextureFormat::k_8_8_8_8;
        break;
      default:
        break;
    }
  }

  // Copy command 2 compares each color component with a reference, writing
  // one bit per component (see resolve_dxt3aas1111.xesli).
  bool convert_to_1111_supported = false;
  if (is_convert_to_1111) {
    if (is_depth || dest_format != xenos::TextureFormat::k_DXT3A_AS_1_1_1_1 ||
        rb_copy_dest_info.copy_dest_array) {
      XELOGE(
          "Unsupported resolve copy command 2: source {}, destination {}, "
          "array {}",
          is_depth ? "depth" : "color", FormatInfo::GetName(dest_format),
          bool(rb_copy_dest_info.copy_dest_array));
    } else {
      auto source_format =
          regs.Get<reg::RB_COLOR_INFO>(
                  reg::RB_COLOR_INFO::rt_register_indices[rb_copy_control
                                                              .copy_src_select])
              .color_format;
      if (source_format != xenos::ColorRenderTargetFormat::k_8_8_8_8 &&
          source_format != xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
        XELOGE("Unsupported resolve copy command 2 source format {}",
               static_cast<uint32_t>(source_format));
      } else if (!xenos::IsSingleCopySampleSelected(sample_select)) {
        XELOGW("Resolve copy command 2 doesn't support sample averaging ({})",
               static_cast<uint32_t>(sample_select));
      } else {
        convert_to_1111_supported = true;
      }
    }
  }
  info_out.rb_copy_func = regs[XE_GPU_REG_RB_COPY_FUNC];
  info_out.rb_copy_ref = regs[XE_GPU_REG_RB_COPY_REF];
  info_out.rb_copy_mask = regs[XE_GPU_REG_RB_COPY_MASK];

  // Calculate the destination memory extent.
  uint32_t rb_copy_dest_base = regs[XE_GPU_REG_RB_COPY_DEST_BASE];
  uint32_t copy_dest_base_adjusted = rb_copy_dest_base;
  uint32_t copy_dest_extent_start, copy_dest_extent_end;
  auto rb_copy_dest_pitch = regs.Get<reg::RB_COPY_DEST_PITCH>();
  const uint32_t copy_dest_pitch_aligned =
      xe::align(rb_copy_dest_pitch.copy_dest_pitch,
                texture_address::kStoragePitchHeightAlignmentBlocks);
  info_out.copy_dest_coordinate_info.pitch_aligned_div_32 =
      copy_dest_pitch_aligned >> 5;
  // For volume resolves.
  // D3D writes pitch * level height in blocks to RB_COPY_SURFACE_SLICE.
  // Only use copy_dest_height, which instead includes the top of a source
  // rectangle, as a fallback.
  uint32_t copy_dest_height = rb_copy_dest_pitch.copy_dest_height;
  if (rb_copy_dest_info.copy_dest_array) {
    uint32_t rb_copy_surface_slice = regs[XE_GPU_REG_RB_COPY_SURFACE_SLICE];
    if (rb_copy_surface_slice && rb_copy_dest_pitch.copy_dest_pitch) {
      copy_dest_height =
          rb_copy_surface_slice / rb_copy_dest_pitch.copy_dest_pitch;
    }
  }
  const uint32_t copy_dest_height_aligned = xe::align(
      copy_dest_height, texture_address::kStoragePitchHeightAlignmentBlocks);
  info_out.copy_dest_coordinate_info.height_aligned_div_32 =
      copy_dest_height_aligned >> 5;
  const FormatInfo& dest_format_info = *FormatInfo::Get(dest_format);
  if (is_convert_to_1111
          ? convert_to_1111_supported
          : (is_depth || dest_format_info.type == FormatType::kResolvable)) {
    uint32_t bpp_log2 = xe::log2_floor(dest_format_info.bytes_per_block());
    // The destination coordinates are in blocks, which are 4x4 pixels for
    // k_DXT3A_AS_1_1_1_1 and 1x1 for other resolvable formats.
    uint32_t dest_block_size_log2 = is_convert_to_1111 ? 2 : 0;
    uint32_t dest_base_relative_x_mask =
        (UINT32_C(1) << xenos::GetTextureTiledXBaseGranularityLog2(
             bool(rb_copy_dest_info.copy_dest_array), bpp_log2)) -
        1;
    uint32_t dest_base_relative_y_mask =
        (UINT32_C(1) << xenos::GetTextureTiledYBaseGranularityLog2(
             bool(rb_copy_dest_info.copy_dest_array), bpp_log2)) -
        1;
    // D3D advances RB_COPY_DEST_BASE in 32x32 macro tiles based on the
    // destination point. 8bpp/16bpp macro tiles are smaller than 4KB,
    // so part of the x offset can be left in the base's low bits.
    // So this moves that part back into dest_addr_x0 before doing the usual
    // tiled calculation. 534307D5's water refraction texture's middle 5_6_5
    // strip hits this at x=480.
    uint32_t dest_addr_base = rb_copy_dest_base;
    uint32_t dest_addr_x0 = uint32_t(x0) >> dest_block_size_log2;
    uint32_t dest_addr_y0 = uint32_t(y0) >> dest_block_size_log2;
    if (!rb_copy_dest_info.copy_dest_array) {
      uint32_t dest_macro_tile_bytes_log2 =
          2 * xenos::kTextureTileWidthHeightLog2 + bpp_log2;
      uint32_t dest_macro_phase =
          (rb_copy_dest_base &
           (xenos::kTextureSubresourceAlignmentBytes - 1)) >>
          dest_macro_tile_bytes_log2;
      dest_addr_base -= dest_macro_phase << dest_macro_tile_bytes_log2;
      dest_addr_x0 += dest_macro_phase << xenos::kTextureTileWidthHeightLog2;
    }
    uint32_t dest_addr_x1 =
        dest_addr_x0 + (uint32_t(x1 - x0) >> dest_block_size_log2);
    uint32_t dest_addr_y1 =
        dest_addr_y0 + (uint32_t(y1 - y0) >> dest_block_size_log2);
    copy_dest_base_adjusted = dest_addr_base;
    // Keep the shader offsets in pixels / 8, not blocks / 8.
    info_out.copy_dest_coordinate_info.offset_x_div_8 =
        ((dest_addr_x0 & dest_base_relative_x_mask) << dest_block_size_log2) >>
        xenos::kResolveAlignmentPixelsLog2;
    info_out.copy_dest_coordinate_info.offset_y_div_8 =
        ((dest_addr_y0 & dest_base_relative_y_mask) << dest_block_size_log2) >>
        xenos::kResolveAlignmentPixelsLog2;
    uint32_t dest_base_x = dest_addr_x0 & ~dest_base_relative_x_mask;
    uint32_t dest_base_y = dest_addr_y0 & ~dest_base_relative_y_mask;
    if (rb_copy_dest_info.copy_dest_array) {
      // The base pointer is already adjusted to the Z / 8 (copy_dest_slice is
      // 3-bit).
      copy_dest_base_adjusted += uint32_t(texture_address::Tiled3D(
          int32_t(dest_base_x), int32_t(dest_base_y), 0,
          copy_dest_pitch_aligned, copy_dest_height_aligned, bpp_log2));
      copy_dest_extent_start =
          dest_addr_base +
          uint32_t(texture_util::GetTiledAddressLowerBound3D(
              dest_addr_x0, dest_addr_y0, rb_copy_dest_info.copy_dest_slice,
              copy_dest_pitch_aligned, copy_dest_height_aligned, bpp_log2));
      copy_dest_extent_end =
          dest_addr_base +
          uint32_t(texture_util::GetTiledAddressUpperBound3D(
              dest_addr_x1, dest_addr_y1, rb_copy_dest_info.copy_dest_slice + 1,
              copy_dest_pitch_aligned, copy_dest_height_aligned, bpp_log2));
    } else {
      copy_dest_base_adjusted +=
          texture_address::Tiled2D(int32_t(dest_base_x), int32_t(dest_base_y),
                                   copy_dest_pitch_aligned, bpp_log2);
      copy_dest_extent_start =
          dest_addr_base +
          texture_util::GetTiledAddressLowerBound2D(
              dest_addr_x0, dest_addr_y0, copy_dest_pitch_aligned, bpp_log2);
      copy_dest_extent_end =
          dest_addr_base +
          texture_util::GetTiledAddressUpperBound2D(
              dest_addr_x1, dest_addr_y1, copy_dest_pitch_aligned, bpp_log2);
    }
  } else {
    if (!is_convert_to_1111) {
      XELOGE("Tried to resolve to format {}, which is not a ColorFormat",
             FormatInfo::GetName(dest_format));
    }
    copy_dest_extent_start = copy_dest_base_adjusted;
    copy_dest_extent_end = copy_dest_base_adjusted;
  }
  assert_true(copy_dest_extent_start >= copy_dest_base_adjusted);
  assert_true(copy_dest_extent_end >= copy_dest_base_adjusted);
  assert_true(copy_dest_extent_end >= copy_dest_extent_start);
  info_out.copy_dest_base = copy_dest_base_adjusted;
  info_out.copy_dest_extent_start = copy_dest_extent_start;
  info_out.copy_dest_extent_length =
      copy_dest_extent_end - copy_dest_extent_start;

  // Offset relative to the beginning of the tile to put it in fewer bits.
  uint32_t sample_count_log2_x =
      uint32_t(rb_surface_info.msaa_samples >= xenos::MsaaSamples::k4X);
  uint32_t sample_count_log2_y =
      uint32_t(rb_surface_info.msaa_samples >= xenos::MsaaSamples::k2X);
  uint32_t x0_samples = uint32_t(x0) << sample_count_log2_x;
  uint32_t y0_samples = uint32_t(y0) << sample_count_log2_y;
  uint32_t base_offset_x_tiles = x0_samples / xenos::kEdramTileWidthSamples;
  uint32_t base_offset_y_tiles = y0_samples / xenos::kEdramTileHeightSamples;
  info_out.coordinate_info.edram_offset_x_div_8 =
      (x0_samples % xenos::kEdramTileWidthSamples) >> (sample_count_log2_x + 3);
  info_out.coordinate_info.edram_offset_y_div_8 =
      (y0_samples % xenos::kEdramTileHeightSamples) >>
      (sample_count_log2_y + 3);
  uint32_t surface_pitch_tiles = xenos::GetSurfacePitchTiles(
      rb_surface_info.surface_pitch, rb_surface_info.msaa_samples, false);
  uint32_t edram_base_offset_tiles =
      base_offset_y_tiles * surface_pitch_tiles + base_offset_x_tiles;

  info_out.coordinate_info.fill_half_pixel_offset =
      (draw_resolution_scale_x > 1 || draw_resolution_scale_y > 1) &&
      cvars::resolve_resolution_scale_fill_half_pixel_offset &&
      cvars::half_pixel_offset &&
      regs.Get<reg::PA_SU_VTX_CNTL>().pix_center ==
          xenos::PixelCenter::kD3DZero;

  // Write the color/depth EDRAM info.
  int32_t exp_bias = is_depth ? 0 : rb_copy_dest_info.copy_dest_exp_bias;
  ResolveEdramInfo depth_edram_info;
  depth_edram_info.packed = 0;
  if (is_depth || rb_copy_control.depth_clear_enable) {
    depth_edram_info.pitch_tiles = surface_pitch_tiles;
    depth_edram_info.msaa_samples = rb_surface_info.msaa_samples;
    depth_edram_info.is_depth = 1;
    // If wrapping happens, it's fine, it doesn't matter how many times and
    // where modulo the tile count is applied in this context.
    info_out.depth_original_base =
        rb_depth_info.depth_base & (edram_tile_count - 1);
    depth_edram_info.base_tiles =
        (info_out.depth_original_base + edram_base_offset_tiles) &
        (edram_tile_count - 1);
    depth_edram_info.format = uint32_t(rb_depth_info.depth_format);
    depth_edram_info.format_is_64bpp = 0;
  } else {
    info_out.depth_original_base = 0;
  }
  info_out.depth_edram_info = depth_edram_info;
  ResolveEdramInfo color_edram_info;
  color_edram_info.packed = 0;
  if (!is_depth) {
    // Color.
    auto color_info = regs.Get<reg::RB_COLOR_INFO>(
        reg::RB_COLOR_INFO::rt_register_indices[rb_copy_control
                                                    .copy_src_select]);
    uint32_t is_64bpp = uint32_t(
        xenos::IsColorRenderTargetFormat64bpp(color_info.color_format));
    color_edram_info.pitch_tiles = surface_pitch_tiles << is_64bpp;
    color_edram_info.msaa_samples = rb_surface_info.msaa_samples;
    color_edram_info.is_depth = 0;
    // If wrapping happens, it's fine, it doesn't matter how many times and
    // where modulo the tile count is applied in this context.
    info_out.color_original_base =
        color_info.color_base & (edram_tile_count - 1);
    color_edram_info.base_tiles =
        (info_out.color_original_base + (edram_base_offset_tiles << is_64bpp)) &
        (edram_tile_count - 1);
    color_edram_info.format = uint32_t(color_info.color_format);
    color_edram_info.format_is_64bpp = is_64bpp;
    color_edram_info.decode_pwl_gamma = 1;
    if ((fixed_rg16_truncated_to_minus_1_to_1 &&
         color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16) ||
        (fixed_rgba16_truncated_to_minus_1_to_1 &&
         color_info.color_format ==
             xenos::ColorRenderTargetFormat::k_16_16_16_16)) {
      // The texture expects 0x8001 = -32, 0x7FFF = 32, but the hack making
      // 0x8001 = -1, 0x7FFF = 1 is used - revert (this won't be correct if the
      // requested exponent bias is 27 or above, but it's a hack anyway, no need
      // to create a new copy info structure with one more bit just for this).
      exp_bias = std::min(exp_bias + int32_t(5), int32_t(31));
    }
  } else {
    info_out.color_original_base = 0;
  }
  info_out.color_edram_info = color_edram_info;

  // Patch and write RB_COPY_DEST_INFO.
  info_out.copy_dest_info = rb_copy_dest_info;
  // Override with the depth format to make sure the shader doesn't have any
  // reason to try to do k_8_8_8_8 packing.
  info_out.copy_dest_info.copy_dest_format = xenos::ColorFormat(dest_format);
  // Handle k_16_16 and k_16_16_16_16 range.
  info_out.copy_dest_info.copy_dest_exp_bias = exp_bias;
  if (is_depth) {
    // Single component, nothing to swap.
    info_out.copy_dest_info.copy_dest_swap = false;
  }

  info_out.rb_depth_clear = regs[XE_GPU_REG_RB_DEPTH_CLEAR];
  info_out.rb_color_clear = regs[XE_GPU_REG_RB_COLOR_CLEAR];
  info_out.rb_color_clear_lo = regs[XE_GPU_REG_RB_COLOR_CLEAR_LO];

#if 0
  XELOGD(
      "Resolve: {},{} <= x,y < {},{}, {} -> {} at 0x{:08X} (potentially "
      "modified memory range 0x{:08X} to 0x{:08X})",
      x0, y0, x1, y1,
      is_depth ? xenos::GetDepthRenderTargetFormatName(
                     xenos::DepthRenderTargetFormat(depth_edram_info.format))
               : xenos::GetColorRenderTargetFormatName(
                     xenos::ColorRenderTargetFormat(color_edram_info.format)),
      FormatInfo::GetName(dest_format), rb_copy_dest_base, copy_dest_extent_start,
      copy_dest_extent_end);
#endif
  return true;
}
XE_MSVC_OPTIMIZE_REVERT()

// Raw resolve is only safe when the destination would read the same bits the
// active EDRAM view already stores. Canonical fixed colors are unsigned
// fractions and float colors are floats; signed/integer destinations need full
// resolve so copy_dest_number can actually repack them.
static constexpr bool ColorResolveNumberFormatMatches(
    xenos::ColorFormat color_format, xenos::SurfaceNumberFormat num_format) {
  switch (color_format) {
    case xenos::ColorFormat::k_16_FLOAT:
    case xenos::ColorFormat::k_16_16_FLOAT:
    case xenos::ColorFormat::k_16_16_16_16_FLOAT:
    case xenos::ColorFormat::k_32_FLOAT:
    case xenos::ColorFormat::k_32_32_FLOAT:
    case xenos::ColorFormat::k_32_32_32_32_FLOAT:
      return num_format == xenos::SurfaceNumberFormat::kFloat;
    default:
      return num_format ==
             xenos::SurfaceNumberFormat::kUnsignedRepeatingFraction;
  }
}

ResolveCopyShaderIndex ResolveInfo::GetCopyShader(
    uint32_t draw_resolution_scale_x, uint32_t draw_resolution_scale_y,
    ResolveCopyShaderConstants& constants_out, uint32_t& group_count_x_out,
    uint32_t& group_count_y_out) const {
  ResolveCopyShaderIndex shader = ResolveCopyShaderIndex::kUnknown;
  bool is_depth = IsCopyingDepth();
  ResolveEdramInfo edram_info = is_depth ? depth_edram_info : color_edram_info;
  bool source_is_64bpp = !is_depth && color_edram_info.format_is_64bpp != 0;
  // Fast color resolve is a raw copy. If copy_dest_number asks for a different
  // target that'd be decoded to linear by a real hardware resolve, it needs the
  // full shader conversion. Any title keeping the encoding will re-alias as
  // 8_8_8_8 before resolving, so any gamma source is always being decoded.
  bool gamma_decoded_source =
      !is_depth && xenos::ColorRenderTargetFormat(color_edram_info.format) ==
                       xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA;
  const FormatInfo& dest_format_info =
      *FormatInfo::Get(xenos::TextureFormat(copy_dest_info.copy_dest_format));
  // A raw copy takes the EDRAM bits as they are, like a depth copy, into a
  // destination of the same size.
  bool is_raw_copy =
      rb_copy_control.copy_command == xenos::CopyCommand::kRaw &&
      dest_format_info.bits_per_pixel == (source_is_64bpp ? 64 : 32);
  if (rb_copy_control.copy_command == xenos::CopyCommand::kConvertTo1111) {
    assert_true(draw_resolution_scale_x == 1 && draw_resolution_scale_y == 1);
    assert_true(xenos::IsSingleCopySampleSelected(
        copy_dest_coordinate_info.copy_sample_select));
    shader = ResolveCopyShaderIndex::kDXT3AAs1111;
  } else if (is_depth || is_raw_copy ||
             (!gamma_decoded_source && !copy_dest_info.copy_dest_exp_bias &&
              xenos::IsSingleCopySampleSelected(
                  copy_dest_coordinate_info.copy_sample_select) &&
              xenos::IsColorResolveFormatBitwiseEquivalent(
                  xenos::ColorRenderTargetFormat(color_edram_info.format),
                  xenos::ColorFormat(copy_dest_info.copy_dest_format)) &&
              ColorResolveNumberFormatMatches(
                  xenos::ColorFormat(copy_dest_info.copy_dest_format),
                  copy_dest_info.copy_dest_number))) {
    if (edram_info.msaa_samples >= xenos::MsaaSamples::k4X) {
      shader = source_is_64bpp ? ResolveCopyShaderIndex::kFast64bpp4xMSAA
                               : ResolveCopyShaderIndex::kFast32bpp4xMSAA;
    } else {
      shader = source_is_64bpp ? ResolveCopyShaderIndex::kFast64bpp1x2xMSAA
                               : ResolveCopyShaderIndex::kFast32bpp1x2xMSAA;
    }
  } else {
    switch (dest_format_info.bits_per_pixel) {
      case 8:
        shader = ResolveCopyShaderIndex::kFull8bpp;
        break;
      case 16:
        shader = ResolveCopyShaderIndex::kFull16bpp;
        break;
      case 32:
        shader = ResolveCopyShaderIndex::kFull32bpp;
        break;
      case 64:
        shader = ResolveCopyShaderIndex::kFull64bpp;
        break;
      case 128:
        shader = ResolveCopyShaderIndex::kFull128bpp;
        break;
      default:
        assert_unhandled_case(dest_format_info.bits_per_pixel);
    }
  }

  constants_out.dest_relative.edram_info = edram_info;
  constants_out.dest_relative.coordinate_info = coordinate_info;
  constants_out.dest_relative.dest_info = copy_dest_info;
  constants_out.dest_relative.dest_coordinate_info = copy_dest_coordinate_info;
  constants_out.dest_base = copy_dest_base;
  constants_out.copy_func = rb_copy_func;
  constants_out.copy_ref = rb_copy_ref;
  constants_out.copy_mask = rb_copy_mask;

  if (shader != ResolveCopyShaderIndex::kUnknown) {
    uint32_t width =
        (coordinate_info.width_div_8 << xenos::kResolveAlignmentPixelsLog2) *
        draw_resolution_scale_x;
    uint32_t height = (height_div_8 << xenos::kResolveAlignmentPixelsLog2) *
                      draw_resolution_scale_y;
    const ResolveCopyShaderInfo& shader_info =
        resolve_copy_shader_info[size_t(shader)];
    group_count_x_out = (width + ((1 << shader_info.group_size_x_log2) - 1)) >>
                        shader_info.group_size_x_log2;
    group_count_y_out = (height + ((1 << shader_info.group_size_y_log2) - 1)) >>
                        shader_info.group_size_y_log2;
  } else {
    XELOGE("No resolve copy compute shader for the provided configuration");
    assert_always();
    group_count_x_out = 0;
    group_count_y_out = 0;
  }

  return shader;
}

uint32_t GetResolveDownscalePixelSizeLog2(
    reg::RB_COPY_DEST_INFO copy_dest_info) {
  // copy_dest_format holds a xenos::TextureFormat normalized by GetResolveInfo,
  // and this is the same size derivation it used for the destination extent.
  const FormatInfo& dest_format_info = *FormatInfo::Get(
      xenos::TextureFormat(uint32_t(copy_dest_info.copy_dest_format)));
  return xe::log2_floor(dest_format_info.bits_per_pixel >> 3);
}

}  // namespace draw_util
}  // namespace gpu
}  // namespace xe
