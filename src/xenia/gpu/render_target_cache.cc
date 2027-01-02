/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/render_target_cache.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

#include "xenia/base/assert.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/trace_writer.h"
#include "xenia/gpu/xenos.h"

DEFINE_bool(log_transfers, false,
            "Log every EDRAM ownership transfer with its source and "
            "destination render target and tile range.",
            "GPU.Debug");
DEFINE_bool(
    debug_msaa_2x_as_4x, false,
    "Use 4x MSAA with 2 samples instead of native 2x MSAA when available. "
    "For scalability testing on host GPU APIs where 2x is not mandatory. MSAA "
    "will be of a similar or worse quality and use more memory.",
    "GPU.Debug");
DEFINE_bool(
    depth_transfer_not_equal_test, true,
    "When transferring data between depth render targets, use the \"not "
    "equal\" test to avoid writing rewriting depth via shader depth output if "
    "it's the same as the one currently in the depth buffer in case of round "
    "trips of the data.\n"
    "Settings this to true may make transfer round trips more friendly to "
    "depth compression depending on how the GPU implements it (as arbitrary "
    "depth output may result in it being disabled completely), which is "
    "beneficial to subsequent rendering, while setting this to false may "
    "reduce bandwidth usage during transfers as the previous depth won't need "
    "to be read.",
    "GPU.Debug");
// Lossless round trip: 545407F2.
// Lossy round trip with the "greater or equal" test afterwards: 4D530919.
// Lossy round trip with the "equal" test afterwards: 535107F5, 565507EF.
DEFINE_bool(
    depth_float24_round, false,
    "Whether to round to the nearest even, rather than truncating (rounding "
    "towards zero), the depth when converting it to 24-bit floating-point "
    "(20e4) from the host precision (32-bit floating point) when using a host "
    "depth buffer.\n"
    "false:\n"
    " Recommended.\n"
    " The conversion may move the depth values farther away from the camera.\n"
    " Without depth_float24_convert_in_pixel_shader:\n"
    "  The \"greater or equal\" depth test function continues to work fine if "
    "the full host precision depth data is lost, it's still possible to draw "
    "another pass of the same geometry with it.\n"
    "  (See the description of depth_float24_convert_in_pixel_shader for more "
    "information about full precision depth data loss.)\n"
    " With depth_float24_convert_in_pixel_shader:\n"
    "  Faster - the pixel shader for hidden surfaces may still be skipped "
    "(using conservative depth output).\n"
    "true:\n"
    " Only for special cases of issues caused by minor 32-bit floating-point "
    "rounding errors, for instance, when the game tries to draw something at "
    "the camera plane by setting Z of the vertex position to W.\n"
    " The conversion may move the depth values closer or farther.\n"
    " Using the same rounding mode as in the Direct3D 9 reference rasterizer.\n"
    " Without depth_float24_convert_in_pixel_shader:\n"
    "  Not possible to recover from a full host precision depth data loss - in "
    "subsequent passes of rendering the same geometry, half of the samples "
    "will be failing the depth test with the \"greater or equal\" depth test "
    "function.\n"
    " With depth_float24_convert_in_pixel_shader:\n"
    "  Slower - depth rejection before the pixel shader is not possible.",
    "GPU");
// With MSAA, when converting the depth in pixel shaders, they must run at
// sample frequency - otherwise, if the depth is the same for the entire pixel,
// intersections of polygons cannot be antialiased.
//
// Important usage note: When using this mode, bounds of the fixed-function
// viewport must be converted to and back from float24 too (preferably using
// rounding to the nearest even regardless of whether truncation was requested
// for the values, to reduce the error already caused by truncation rather than
// to amplify it). This ensures that clamping to the viewport bounds, which
// happens after the pixel shader even if it overwrites the resulting depth, is
// never done to a value not representable as float24 (for example, if the
// minimum Z is a number too small to be represented as float24, but not zero,
// it won't be possible to write what should become 0x000000 to the depth
// buffer). Note that this may add some error to the depth values from the
// rasterizer; however, modifying Z in the vertex shader to make interpolated
// depth values would cause clipping to be done to different bounds, which may
// be more undesirable, especially in cases when Z is explicitly set to a value
// like 0 or W (in such cases, the adjusted polygon may go outside 0...W in clip
// space and disappear).
//
// If false, doing the depth test at the host precision, converting to 20e4 to
// support reinterpretation, but keeping track of both the last color (or
// non-20e4 depth) value (let's call it stored_f24) and the last host depth
// value (stored_host) for each EDRAM pixel, reloading the last host depth value
// if stored_f24 == to_f24(stored_host) (otherwise it was overwritten by
// something else, like clearing, or an actually used color buffer; this is
// inexact though, and will incorrectly load pixels that were overwritten by
// something else in the EDRAM, but turned out to have the same value on the
// guest as before - an outdated host-precision value will be loaded in these
// cases instead).
DEFINE_bool(
    depth_float24_convert_in_pixel_shader, false,
    "Whether to convert the depth values to 24-bit floating-point (20e4) from "
    "the host precision (32-bit floating point) directly in the pixel shaders "
    "of guest draws when using a host depth buffer.\n"
    "This prevents visual artifacts (interleaved stripes of parts of surfaces "
    "rendered and parts not rendered, having either the same width in case of "
    "the \"greater or equal\" depth test function, or the former being much "
    "thinner than the latter with the \"equal\" function) if the full host "
    "precision depth data is lost.\n"
    "This issue may happen if the game reloads the depth data previously "
    "evicted from the EDRAM to the RAM back to the EDRAM, but the EDRAM region "
    "that previously contained that depth buffer was overwritten by another "
    "depth buffer, or the game loads it to a different location in the EDRAM "
    "than it was previously placed at, thus Xenia is unable to restore the "
    "depth data with the original precision, and instead falls back to "
    "converting the lower-precision values, so in subsequent rendering passes "
    "for the same geometry, the actual depth values of the surfaces don't "
    "match those stored in the depth buffer anymore.\n"
    "This is a costly option because it makes the GPU unable to use depth "
    "buffer compression, and also with MSAA, forces the pixel shader to run "
    "for every subpixel sample rather than for the entire pixel, making pixel "
    "shading 2 or 4 times heavier depending on the MSAA sample count.\n"
    "The rounding direction is controlled by the depth_float24_round "
    "configuration variable.\n"
    "Note that with depth_float24_round = true, this becomes even more costly "
    "because pixel shaders must be executed regardless of whether the surface "
    "is behind the previously drawn surfaces. With depth_float24_round = "
    "false, conservative depth output is used, however, so depth rejection "
    "before the pixel shader may still work.\n"
    "If sample-rate shading is not supported by the host GPU, the conversion "
    "in the pixel shader is done only when MSAA is not used.",
    "GPU");
DEFINE_bool(
    draw_resolution_scaled_texture_offsets, true,
    "Apply offsets from texture fetch instructions taking resolution scale "
    "into account for render-to-texture, for more correct shadow filtering, "
    "bloom, etc., in some cases.",
    "GPU");
DEFINE_bool(
    draw_resolution_native_distortion_lod, true,
    "Pick the mip level of textures that offset other texture lookups, such "
    "as normal maps distorting reflections, refractions or water, as at native "
    "resolution. Fixes dotted or noisy distortion at higher resolution scales, "
    "but those textures lose upscaled detail.",
    "GPU");
DEFINE_bool(
    draw_resolution_scaled_noise_textures, true,
    "Repeat small noise textures that effects like ambient occlusion and "
    "shadow filtering tile over the screen for every upscaled pixel, instead "
    "of stretching them with the resolution scale. Makes the grid they leave "
    "finer at higher resolution scales.",
    "GPU");
DEFINE_uint32(
    draw_resolution_scale_threshold, 0,
    "Surface pitch in pixels at or below render targets skip being upscaled "
    "by draw_resolution_scale_x/y. 0 disables it.\n"
    "Small offscreen surfaces like bloom or depth of field buffers often "
    "break when upscaled and keeping them native avoids that. The pitch "
    "is compared after alignment to 80 pixel EDRAM tiles, so prefer "
    "conservative values, only as high as the broken effects need.\n"
    "Host render targets only.",
    "GPU");
DEFINE_bool(
    draw_resolution_scale_learn_downsamples, true,
    "When a draw downsamples an upscaled image, render surfaces with its pitch "
    "at native resolution from then on. Blur and luminance chains place their "
    "taps for native texels, which alias over upscaled ones into striped or "
    "blocky glows. Disable for games whose chains look better upscaled.\n"
    "Host render targets only.",
    "GPU");
DEFINE_bool(
    gamma_render_target_as_unorm16, true,
    "When the host can't write 8 bits per component pixels with piecewise "
    "linear gamma encoding directly with correct blending, use the 16-bit "
    "unsigned normalized format, if supported, for conceptually correct "
    "8_8_8_8_GAMMA render target format blending in linear color space. "
    "Greatly increases accuracy for this format, but may result in render "
    "target copying costs if the game switches between 8_8_8_8_GAMMA and "
    "8_8_8_8 views for the same EDRAM render target.",
    "GPU.Debug");
DEFINE_bool(
    mrt_edram_used_range_clamp_to_min, true,
    "With host render targets, if multiple render targets are bound, estimate "
    "the EDRAM range modified in any of them to be not bigger than the "
    "distance between any two render targets in the EDRAM, rather than "
    "allowing the last one claim the rest of the EDRAM.\n"
    "Has effect primarily on draws without viewport clipping.\n"
    "Setting this to false results in higher accuracy in rare cases, but may "
    "increase the amount of copying that needs to be done sometimes.",
    "GPU.Debug");
DEFINE_bool(
    native_stencil_value_output, true,
    "Use pixel shader stencil reference output where available for purposes "
    "like copying between render targets. Can be disabled for scalability "
    "testing, in this case, much more expensive drawing of 8 quads will be "
    "done.",
    "GPU");
DEFINE_bool(
    snorm16_render_target_full_range, true,
    "When the host can only support 16_16 and 16_16_16_16 render targets as "
    "-1...1, remap -32...32 to -1...1 to use the full possible range of "
    "values, at the expense of multiplicative blending correctness.",
    "GPU.Debug");
DEFINE_bool(
    direct_host_resolve, true,
    "Resolve host render targets straight into shared memory where the copy "
    "needs no format conversion, instead of dumping them into the EDRAM buffer "
    "and copying back out of it. Saves a compute pass and its barrier per "
    "resolve.\n"
    "Set to false to always take the EDRAM path.",
    "GPU");
DEFINE_bool(
    aliased_depth_read_only, true,
    "Handles disjoint color and depth aliases for host render targets, keeping "
    "read-only depth bound when color writes only the unused stencil bits. May "
    "slightly increase overhead from keeping "
    "both host targets live and bound.",
    "GPU.Debug");
DEFINE_string(
    edram_tile_count, "standard",
    "EDRAM size the guest renders into.\n"
    " standard: 10 MB in 2048 tiles like the console. (default)\n"
    " extended: 40 MB in 8192 tiles, for patches that render at resolutions\n"
    "           10 MB can't hold. Uses more host memory for the EDRAM buffer.",
    "GPU");

namespace xe {
namespace gpu {

namespace {

// Bits of a 32bpp color sample that a write with the mask leaves untouched.
uint32_t GetColor32bppKeepMask(xenos::ColorRenderTargetFormat format,
                               uint32_t write_mask) {
  uint32_t keep_mask = 0;
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      for (uint32_t i = 0; i < 4; ++i) {
        if (!(write_mask & (1 << i))) {
          keep_mask |= uint32_t(0xFF) << (i * 8);
        }
      }
      break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
      for (uint32_t i = 0; i < 3; ++i) {
        if (!(write_mask & (1 << i))) {
          keep_mask |= uint32_t(0x3FF) << (i * 10);
        }
      }
      if (!(write_mask & 0b1000)) {
        keep_mask |= uint32_t(3) << 30;
      }
      break;
    case xenos::ColorRenderTargetFormat::k_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
      write_mask &= 0b0011;
      if (!(write_mask & 0b0001)) {
        keep_mask |= 0xFFFFu;
      }
      if (!(write_mask & 0b0010)) {
        keep_mask |= 0xFFFF0000u;
      }
      break;
    case xenos::ColorRenderTargetFormat::k_32_FLOAT:
      write_mask &= 0b0001;
      break;
    default:
      assert_unhandled_case(format);
      write_mask = 0;
      break;
  }
  return write_mask ? keep_mask : ~uint32_t(0);
}

// Whether a draw with the normalized depth control may change stencil values.
bool DoesDrawWriteStencil(const RegisterFile& regs,
                          reg::RB_DEPTHCONTROL normalized_depth_control) {
  if (!normalized_depth_control.stencil_enable) {
    return false;
  }
  auto face_writes = [&](xenos::StencilOp fail, xenos::StencilOp zpass,
                         xenos::StencilOp zfail,
                         reg::RB_STENCILREFMASK ref_mask) {
    return ref_mask.stencilwritemask && (fail != xenos::StencilOp::kKeep ||
                                         zpass != xenos::StencilOp::kKeep ||
                                         (normalized_depth_control.z_enable &&
                                          zfail != xenos::StencilOp::kKeep));
  };
  return face_writes(normalized_depth_control.stencilfail,
                     normalized_depth_control.stencilzpass,
                     normalized_depth_control.stencilzfail,
                     regs.Get<reg::RB_STENCILREFMASK>()) ||
         (normalized_depth_control.backface_enable &&
          face_writes(normalized_depth_control.stencilfail_bf,
                      normalized_depth_control.stencilzpass_bf,
                      normalized_depth_control.stencilzfail_bf,
                      regs.Get<reg::RB_STENCILREFMASK>(
                          XE_GPU_REG_RB_STENCILREFMASK_BF)));
}

}  // namespace

uint32_t RenderTargetCache::Transfer::GetRangeRectangles(
    uint32_t start_tiles, uint32_t end_tiles, RenderTargetKey key,
    bool is_64bpp, uint32_t edram_tile_count, Rectangle* rectangles_out,
    const Rectangle* cutout) {
  uint32_t base_tiles = key.base_tiles;
  uint32_t pitch_tiles = key.GetPitchTiles();
  xenos::MsaaSamples msaa_samples = key.msaa_samples;
  // EDRAM addressing wrapping must be handled by doing GetRangeRectangles for
  // two clamped ranges, in this case start_tiles == end_tiles will also
  // unambiguously mean an empty range rather than the entire EDRAM.
  assert_true(start_tiles < edram_tile_count);
  assert_true(end_tiles <= edram_tile_count);
  assert_true(start_tiles <= end_tiles);
  // If start_tiles < base_tiles, this is the tail after EDRAM addressing
  // wrapping.
  assert_true(start_tiles >= base_tiles || end_tiles <= base_tiles);
  assert_not_zero(pitch_tiles);
  if (start_tiles == end_tiles) {
    return 0;
  }
  uint32_t tile_width =
      xenos::kEdramTileWidthSamples >>
      (uint32_t(msaa_samples >= xenos::MsaaSamples::k4X) + uint32_t(is_64bpp));
  uint32_t tile_height = xenos::kEdramTileHeightSamples >>
                         uint32_t(msaa_samples >= xenos::MsaaSamples::k2X);
  // If the first and / or the last rows have the same X spans as the middle
  // part, merge them with it.
  uint32_t rectangle_count = 0;
  uint32_t local_start =
      key.GetNonWrappedTileIndex(start_tiles, edram_tile_count) - base_tiles;
  uint32_t local_end = local_start + (end_tiles - start_tiles);
  // Inclusive.
  uint32_t rows_start = local_start / pitch_tiles;
  // Exclusive.
  uint32_t rows_end = (local_end + (pitch_tiles - 1)) / pitch_tiles;
  uint32_t row_first_start = local_start - rows_start * pitch_tiles;
  uint32_t row_last_end = pitch_tiles - (rows_end * pitch_tiles - local_end);
  uint32_t rows = rows_end - rows_start;
  if (rows == 1 || row_first_start) {
    Rectangle rectangle_first;
    rectangle_first.x_pixels = row_first_start * tile_width;
    rectangle_first.y_pixels = rows_start * tile_height;
    rectangle_first.width_pixels =
        ((rows == 1 ? row_last_end : pitch_tiles) - row_first_start) *
        tile_width;
    rectangle_first.height_pixels = tile_height;
    rectangle_count += AddRectangle(
        rectangle_first,
        rectangles_out ? rectangles_out + rectangle_count : nullptr, cutout);
    if (rows == 1) {
      return rectangle_count;
    }
  }
  uint32_t mid_rows_start = rows_start + 1;
  uint32_t mid_rows = rows - 2;
  if (!row_first_start) {
    --mid_rows_start;
    ++mid_rows;
  }
  if (row_last_end == pitch_tiles) {
    ++mid_rows;
  }
  if (mid_rows) {
    Rectangle rectangle_mid;
    rectangle_mid.x_pixels = 0;
    rectangle_mid.y_pixels = mid_rows_start * tile_height;
    rectangle_mid.width_pixels = pitch_tiles * tile_width;
    rectangle_mid.height_pixels = mid_rows * tile_height;
    rectangle_count += AddRectangle(
        rectangle_mid,
        rectangles_out ? rectangles_out + rectangle_count : nullptr, cutout);
  }
  if (row_last_end != pitch_tiles) {
    Rectangle rectangle_last;
    rectangle_last.x_pixels = 0;
    rectangle_last.y_pixels = (rows_end - 1) * tile_height;
    rectangle_last.width_pixels = row_last_end * tile_width;
    rectangle_last.height_pixels = tile_height;
    rectangle_count += AddRectangle(
        rectangle_last,
        rectangles_out ? rectangles_out + rectangle_count : nullptr, cutout);
  }
  assert_true(rectangle_count <= (cutout ? kMaxRectanglesWithCutout
                                         : kMaxRectanglesWithoutCutout));
  return rectangle_count;
}

uint32_t RenderTargetCache::Transfer::GetStripRectangles(
    RenderTargetKey key, uint32_t edram_tile_count, Rectangle* rectangles_out,
    const Rectangle* cutout) const {
  key.pitch_tiles_at_32bpp = strip.pitch_tiles_at_32bpp;
  Rectangle rectangles[kMaxRectanglesWithoutCutout];
  const uint32_t count = GetRangeRectangles(start_tiles, end_tiles, key,
                                            edram_tile_count, rectangles);
  uint32_t count_out = 0;
  for (uint32_t i = 0; i < count; ++i) {
    Rectangle& rectangle = rectangles[i];
    if (rectangle.x_pixels >= strip.width_pixels) {
      continue;
    }
    rectangle.width_pixels = std::min(rectangle.width_pixels,
                                      strip.width_pixels - rectangle.x_pixels);
    rectangle.x_pixels += strip.x_pixels;
    count_out += AddRectangle(
        rectangle, rectangles_out ? rectangles_out + count_out : nullptr,
        cutout);
  }
  return count_out;
}

uint32_t RenderTargetCache::Transfer::AddRectangle(const Rectangle& rectangle,
                                                   Rectangle* rectangles_out,
                                                   const Rectangle* cutout) {
  uint32_t rectangle_right = rectangle.x_pixels + rectangle.width_pixels;
  uint32_t rectangle_bottom = rectangle.y_pixels + rectangle.height_pixels;
  // If nothing to cut out (no region specified, or no intersection - if the
  // cutout region is in the middle on Y, but completely to the left / right on
  // X, don't split), add the whole rectangle.
  if (!cutout || !cutout->width_pixels || !cutout->height_pixels ||
      cutout->x_pixels >= rectangle_right ||
      cutout->x_pixels + cutout->width_pixels <= rectangle.x_pixels ||
      cutout->y_pixels >= rectangle_bottom ||
      cutout->y_pixels + cutout->height_pixels <= rectangle.y_pixels) {
    if (rectangles_out) {
      rectangles_out[0] = rectangle;
    }
    return 1;
  }
  uint32_t rectangle_count = 0;
  uint32_t cutout_right = cutout->x_pixels + cutout->width_pixels;
  uint32_t cutout_bottom = cutout->y_pixels + cutout->height_pixels;
  // Upper part after cutout.
  if (cutout->y_pixels > rectangle.y_pixels) {
    // The completely outside case has already been checked.
    assert_true(cutout->y_pixels < rectangle_bottom);
    if (rectangles_out) {
      Rectangle& rectangle_upper = rectangles_out[rectangle_count];
      rectangle_upper.x_pixels = rectangle.x_pixels;
      rectangle_upper.y_pixels = rectangle.y_pixels;
      rectangle_upper.width_pixels = rectangle.width_pixels;
      // cutout->y_pixels is already known to be < rectangle_bottom, no need for
      // min(cutout->y_pixels - rectangle.y_pixels, rectangle.height_pixels).
      rectangle_upper.height_pixels = cutout->y_pixels - rectangle.y_pixels;
    }
    ++rectangle_count;
  }
  // Middle part after cutout.
  uint32_t middle_top = std::max(cutout->y_pixels, rectangle.y_pixels);
  uint32_t middle_height =
      std::min(cutout_bottom, rectangle_bottom) - middle_top;
  // Middle left.
  if (cutout->x_pixels > rectangle.x_pixels) {
    assert_true(cutout->x_pixels < rectangle_right);
    if (rectangles_out) {
      Rectangle& rectangle_middle_left = rectangles_out[rectangle_count];
      rectangle_middle_left.x_pixels = rectangle.x_pixels;
      rectangle_middle_left.y_pixels = middle_top;
      rectangle_middle_left.width_pixels =
          cutout->x_pixels - rectangle.x_pixels;
      rectangle_middle_left.height_pixels = middle_height;
    }
    ++rectangle_count;
  }
  // Middle right.
  if (cutout_right < rectangle_right) {
    assert_true(cutout_right > rectangle.x_pixels);
    if (rectangles_out) {
      Rectangle& rectangle_middle_right = rectangles_out[rectangle_count];
      rectangle_middle_right.x_pixels = cutout_right;
      rectangle_middle_right.y_pixels = middle_top;
      rectangle_middle_right.width_pixels = rectangle_right - cutout_right;
      rectangle_middle_right.height_pixels = middle_height;
    }
    ++rectangle_count;
  }
  // Lower part after cutout.
  if (cutout_bottom < rectangle_bottom) {
    assert_true(cutout_bottom > rectangle.y_pixels);
    if (rectangles_out) {
      Rectangle& rectangle_upper = rectangles_out[rectangle_count];
      rectangle_upper.x_pixels = rectangle.x_pixels;
      rectangle_upper.y_pixels = cutout_bottom;
      rectangle_upper.width_pixels = rectangle.width_pixels;
      rectangle_upper.height_pixels = rectangle_bottom - cutout_bottom;
    }
    ++rectangle_count;
  }
  assert_true(rectangle_count <= kMaxCutoutBorderRectangles);
  return rectangle_count;
}

RenderTargetCache::~RenderTargetCache() { ShutdownCommon(); }

void RenderTargetCache::InitializeCommon() {
  assert_true(ownership_ranges_.empty());
  ownership_ranges_.emplace(
      std::piecewise_construct, std::forward_as_tuple(uint32_t(0)),
      std::forward_as_tuple(edram_tile_count_, RenderTargetKey(),
                            RenderTargetKey(), RenderTargetKey()));

  if (cvars::draw_resolution_scale_threshold) {
    if (!IsDrawResolutionScaled()) {
      XELOGW(
          "draw_resolution_scale_threshold has no effect without "
          "draw_resolution_scale_x/y above 1 - ignoring");
    }
  }
}

void RenderTargetCache::DestroyAllRenderTargets(bool shutting_down) {
  strip_layout_ = nullptr;
  selected_strip_ = 0;
  strip_layouts_.clear();
  delayed_loads_.clear();
  ownership_ranges_.clear();
  if (!shutting_down) {
    ownership_ranges_.emplace(
        std::piecewise_construct, std::forward_as_tuple(uint32_t(0)),
        std::forward_as_tuple(edram_tile_count_, RenderTargetKey(),
                              RenderTargetKey(), RenderTargetKey()));
  }

  for (const auto& render_target_pair : render_targets_) {
    if (render_target_pair.second) {
      delete render_target_pair.second;
    }
  }
  render_targets_.clear();
}

void RenderTargetCache::ShutdownCommon() { DestroyAllRenderTargets(true); }

void RenderTargetCache::ClearCache() {
  if (strip_layout_) {
    // Copies from the images may be recorded already.
    return;
  }
  strip_layouts_.clear();
  // May include the render targets deleted below.
  ResetAccumulatedRenderTargets();
  // Keep only render targets currently owning any EDRAM data.
  if (!render_targets_.empty()) {
    std::unordered_set<RenderTargetKey, RenderTargetKey::Hasher>
        used_render_targets;
    ForEachEdramOwner([&used_render_targets](RenderTargetKey owner) {
      used_render_targets.emplace(owner);
    });
    if (render_targets_.size() != used_render_targets.size()) {
      typename decltype(render_targets_)::iterator it_next;
      for (auto it = render_targets_.begin(); it != render_targets_.end();
           it = it_next) {
        it_next = std::next(it);
        if (!it->second) {
          render_targets_.erase(it);
          continue;
        }
        if (used_render_targets.find(it->second->key()) ==
            used_render_targets.end()) {
          delete it->second;
          render_targets_.erase(it);
        }
      }
    }
  }
}

void RenderTargetCache::BeginFrame() { ResetAccumulatedRenderTargets(); }

int32_t RenderTargetCache::GetWindowOffsetTiles(
    const RegisterFile& regs, reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask, uint64_t frame) {
  bool kept_in_viewport;
  int32_t window_offset_tiles = draw_util::GetWindowOffsetTiles(
      regs, normalized_depth_control, normalized_color_mask, edram_tile_count_,
      kept_in_viewport);
  if (!window_offset_tiles && !kept_in_viewport) {
    return 0;
  }

  window_offsets_kept_in_viewport_.erase(
      std::remove_if(window_offsets_kept_in_viewport_.begin(),
                     window_offsets_kept_in_viewport_.end(),
                     [frame](const WindowOffsetKeptInViewport& kept) {
                       return kept.frame + 1 < frame;
                     }),
      window_offsets_kept_in_viewport_.end());
  auto pa_sc_window_offset = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
  auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  auto kept_it = std::find_if(
      window_offsets_kept_in_viewport_.begin(),
      window_offsets_kept_in_viewport_.end(),
      [&pa_sc_window_offset,
       &rb_surface_info](const WindowOffsetKeptInViewport& kept) {
        return kept.window_offset == pa_sc_window_offset.value &&
               kept.surface_pitch == rb_surface_info.surface_pitch &&
               kept.msaa_samples == rb_surface_info.msaa_samples;
      });

  if (kept_it != window_offsets_kept_in_viewport_.end()) {
    // Refresh on every draw of the tile, not just the ones kept in the
    // viewport, so a reason that comes and goes doesn't flip the tile between
    // the paths.
    kept_it->frame = frame;
    return 0;
  }

  if (kept_in_viewport) {
    window_offsets_kept_in_viewport_.push_back(
        {pa_sc_window_offset.value, rb_surface_info.surface_pitch,
         rb_surface_info.msaa_samples, frame});
    return 0;
  }

  return window_offset_tiles;
}

bool RenderTargetCache::IsScaleNativeForPitch(
    uint32_t pitch_tiles_at_32bpp, xenos::MsaaSamples msaa_samples) const {
  if (!IsDrawResolutionScaled()) {
    return false;
  }
  if (pitch_tiles_at_32bpp < 256 && msaa_samples <= xenos::MsaaSamples::k4X) {
    uint32_t learned_index = pitch_tiles_at_32bpp * 3 + uint32_t(msaa_samples);
    auto is_learned = [&](NativePitchClassReason reason) {
      return (native_pitch_classes_learned_[size_t(reason)]
                                           [learned_index >> 6] >>
              (learned_index & 63)) &
             1;
    };
    if (is_learned(NativePitchClassReason::kResolveTexture) ||
        (learn_downsamples_ &&
         is_learned(NativePitchClassReason::kDownsample))) {
      return true;
    }
  }
  uint32_t threshold = cvars::draw_resolution_scale_threshold;
  if (!threshold) {
    return false;
  }
  // Pitch is the only guest surface dimension that's reliably known since host
  // render target heights are overestimated to cover all EDRAM, and draw height
  // estimates would flip the same surface between classes and churn transfers.
  // Pitch and MSAA are also shared by every surface of a draw so depth and
  // color always land in the same class.
  uint32_t pitch_pixels_tile_aligned =
      RenderTargetKey::GetWidth(pitch_tiles_at_32bpp, msaa_samples);
  return pitch_pixels_tile_aligned != 0 &&
         pitch_pixels_tile_aligned <= threshold;
}

void RenderTargetCache::LearnNativePitchClass(uint32_t pitch_tiles_at_32bpp,
                                              xenos::MsaaSamples msaa_samples,
                                              NativePitchClassReason reason) {
  if (!IsDrawResolutionScaled() || !pitch_tiles_at_32bpp ||
      pitch_tiles_at_32bpp >= 256 || msaa_samples > xenos::MsaaSamples::k4X) {
    return;
  }
  uint32_t learned_index = pitch_tiles_at_32bpp * 3 + uint32_t(msaa_samples);
  uint64_t& learned_bits =
      native_pitch_classes_learned_[size_t(reason)][learned_index >> 6];
  uint64_t learned_bit = UINT64_C(1) << (learned_index & 63);
  if (learned_bits & learned_bit) {
    return;
  }
  bool was_native = IsScaleNativeForPitch(pitch_tiles_at_32bpp, msaa_samples);
  // Recorded even if already native for another reason, which may stop
  // applying.
  learned_bits |= learned_bit;
  if (was_native) {
    return;
  }
  // Render targets accumulated from earlier draws may be of the old class.
  ResetAccumulatedRenderTargets();
  XELOGI(
      "Rendering surfaces {} pixels wide at {}x MSAA at native resolution from "
      "now on, {}",
      RenderTargetKey::GetWidth(pitch_tiles_at_32bpp, msaa_samples),
      uint32_t(1) << uint32_t(msaa_samples),
      reason == NativePitchClassReason::kDownsample
          ? "they downsample an upscaled image, which aliases when upscaled"
          : "upscaling them breaks a texture made from their resolve");
}

void RenderTargetCache::LearnDrawPitchClassAtNextUpdate(uint32_t source_width) {
  if (!learn_downsamples_) {
    return;
  }
  auto rb_surface_info = register_file().Get<reg::RB_SURFACE_INFO>();
  // Half-resolution and wider surfaces also hold effects that gain from
  // upscaling, like ambient occlusion and shadows. Narrower ones are blur and
  // luminance chains. The scene may be narrower than the widest surface, such
  // as the one the UI is drawn to, but not half as wide, unlike the chains.
  uint32_t full_width = widest_color_surface_pitch_;
  if (source_width * 2 > full_width) {
    full_width = std::min(full_width, source_width);
  }
  if (uint32_t(rb_surface_info.surface_pitch) * 2 >= full_width) {
    return;
  }
  // Same pitch normalization as in Update.
  uint32_t msaa_samples_x_log2 =
      uint32_t(rb_surface_info.msaa_samples >= xenos::MsaaSamples::k4X);
  uint32_t pitch_tiles_at_32bpp =
      ((rb_surface_info.surface_pitch << msaa_samples_x_log2) +
       (xenos::kEdramTileWidthSamples - 1)) /
      xenos::kEdramTileWidthSamples;
  if (pitch_tiles_at_32bpp >= 256 ||
      rb_surface_info.msaa_samples > xenos::MsaaSamples::k4X) {
    return;
  }
  pitch_class_to_learn_ =
      pitch_tiles_at_32bpp * 3 + uint32_t(rb_surface_info.msaa_samples);
}

bool RenderTargetCache::IsDrawScaleNative() const {
  auto rb_surface_info = register_file().Get<reg::RB_SURFACE_INFO>();
  // Same pitch normalization as in Update.
  uint32_t msaa_samples_x_log2 =
      uint32_t(rb_surface_info.msaa_samples >= xenos::MsaaSamples::k4X);
  uint32_t pitch_tiles_at_32bpp = ((GetSurfacePitch() << msaa_samples_x_log2) +
                                   (xenos::kEdramTileWidthSamples - 1)) /
                                  xenos::kEdramTileWidthSamples;
  return IsScaleNativeForPitch(pitch_tiles_at_32bpp,
                               rb_surface_info.msaa_samples);
}

bool RenderTargetCache::Update(bool is_rasterization_done,
                               reg::RB_DEPTHCONTROL normalized_depth_control,
                               uint32_t normalized_color_mask,
                               uint32_t color_targets_written_on_every_path,
                               const Shader& vertex_shader,
                               int32_t window_offset_tiles) {
  const RegisterFile& regs = register_file();
  // Classes learned from downsampling are native only while the cvar is
  // enabled. Taken here only, so the whole draw sees one class for each pitch.
  // Render targets accumulated from earlier draws may be of the old class.
  bool learn_downsamples = cvars::draw_resolution_scale_learn_downsamples;
  if (learn_downsamples_ != learn_downsamples) {
    learn_downsamples_ = learn_downsamples;
    ResetAccumulatedRenderTargets();
  }
  if (pitch_class_to_learn_ != UINT32_MAX) {
    if (learn_downsamples_) {
      LearnNativePitchClass(pitch_class_to_learn_ / 3,
                            xenos::MsaaSamples(pitch_class_to_learn_ % 3),
                            NativePitchClassReason::kDownsample);
    }
    pitch_class_to_learn_ = UINT32_MAX;
  }
  last_update_draw_target_ = RenderTargetKey();
  last_update_depth_float24_converted_ = false;

  auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  xenos::MsaaSamples msaa_samples = rb_surface_info.msaa_samples;
  assert_true(msaa_samples <= xenos::MsaaSamples::k4X);
  if (msaa_samples > xenos::MsaaSamples::k4X) {
    // Safety check because a lot of code assumes up to 4x.
    assert_always();
    XELOGE("{}x MSAA requested by the guest, Xenos only supports up to 4x",
           uint32_t(1) << uint32_t(msaa_samples));
    return false;
  }
  uint32_t msaa_samples_x_log2 =
      uint32_t(msaa_samples >= xenos::MsaaSamples::k4X);
  uint32_t pitch_pixels = GetSurfacePitch();
  if (normalized_color_mask) {
    widest_color_surface_pitch_ =
        std::max(widest_color_surface_pitch_, pitch_pixels);
  }
  // surface_pitch 0 should be handled in disabling rasterization (hopefully
  // it's safe to assume that).
  assert_true(pitch_pixels || !is_rasterization_done);
  if (!pitch_pixels) {
    is_rasterization_done = false;
  } else if (pitch_pixels > xenos::kTexture2DCubeMaxWidthHeight) {
    XELOGE(
        "Surface pitch {} larger than the maximum texture width {} specified "
        "by the guest",
        pitch_pixels, xenos::kTexture2DCubeMaxWidthHeight);
    return false;
  }
  uint32_t pitch_tiles_at_32bpp = ((pitch_pixels << msaa_samples_x_log2) +
                                   (xenos::kEdramTileWidthSamples - 1)) /
                                  xenos::kEdramTileWidthSamples;
  // Scale class of all the surfaces of this draw.
  bool scale_native = IsScaleNativeForPitch(pitch_tiles_at_32bpp, msaa_samples);
  {
    uint32_t pitch_pixels_tile_aligned_scaled =
        pitch_tiles_at_32bpp *
        (xenos::kEdramTileWidthSamples >> msaa_samples_x_log2) *
        (scale_native ? 1 : draw_resolution_scale_x());
    uint32_t max_render_target_width = GetMaxRenderTargetWidth();
    if (pitch_pixels_tile_aligned_scaled > max_render_target_width) {
      // TODO(Triang3l): If really needed for some game on some device, clamp
      // the pitch and generate multiple ranges (each for every row of tiles)
      // with gaps for padding. Very few PowerVR GPUs have 4096, not 8192, as
      // the limit, though with 8192 (on Mali) the actual limit for Xenia is
      // 8160 because tile padding is stored - but 8192 should be extremely rare
      // anyway.
      XELOGE(
          "Surface pitch aligned to EDRAM tiles and resolution-scaled {} "
          "larger than the maximum host render target width {}",
          pitch_pixels_tile_aligned_scaled, max_render_target_width);
      return false;
    }
  }

  // Get used render targets.
  // [0] is depth / stencil where relevant, [1...4] is color.
  // Depth / stencil testing / writing is before color in the pipeline.
  uint32_t depth_and_color_rts_used_bits = 0;
  // depth_and_color_rts_used_bits -> EDRAM base.
  uint32_t edram_bases[1 + xenos::kMaxColorRenderTargets];
  // Guest bases for the aliasing tests, the window offset in the bases moves
  // 64bpp ones twice as far and can bring render targets that don't overlap to
  // one base.
  uint32_t guest_bases[1 + xenos::kMaxColorRenderTargets];
  uint32_t resource_formats[1 + xenos::kMaxColorRenderTargets];
  uint32_t rts_are_64bpp = 0;
  // Color targets that leave the depth bits untouched.
  bool rts_keep_depth_bits[1 + xenos::kMaxColorRenderTargets] = {};
  // Targets changing the stencil bits, depth with stencil writes or color.
  bool rts_write_stencil_bits[1 + xenos::kMaxColorRenderTargets] = {};
  if (is_rasterization_done) {
    if (normalized_depth_control.z_enable ||
        normalized_depth_control.stencil_enable) {
      depth_and_color_rts_used_bits |= 1;
      rts_write_stencil_bits[0] =
          DoesDrawWriteStencil(regs, normalized_depth_control);
      auto rb_depth_info = regs.Get<reg::RB_DEPTH_INFO>();
      guest_bases[0] = WrapEdramBase(rb_depth_info.depth_base);
      edram_bases[0] = draw_util::AddWindowOffsetToEdramBase(
          guest_bases[0], window_offset_tiles, false, edram_tile_count_);
      resource_formats[0] = uint32_t(rb_depth_info.depth_format);
    }
    for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      if (!(normalized_color_mask & (uint32_t(0b1111) << (4 * i)))) {
        continue;
      }
      auto color_info = regs.Get<reg::RB_COLOR_INFO>(
          reg::RB_COLOR_INFO::rt_register_indices[i]);
      uint32_t rt_bit_index = 1 + i;
      depth_and_color_rts_used_bits |= uint32_t(1) << rt_bit_index;
      xenos::ColorRenderTargetFormat color_format = color_info.color_format;
      bool is_64bpp = xenos::IsColorRenderTargetFormat64bpp(color_format);
      guest_bases[rt_bit_index] = WrapEdramBase(color_info.color_base);
      edram_bases[rt_bit_index] = draw_util::AddWindowOffsetToEdramBase(
          guest_bases[rt_bit_index], window_offset_tiles, is_64bpp,
          edram_tile_count_);
      if (is_64bpp) {
        rts_are_64bpp |= uint32_t(1) << rt_bit_index;
      }
      resource_formats[rt_bit_index] = uint32_t(
          GetColorResourceFormat(xenos::GetStorageColorFormat(color_format)));
      if (is_64bpp) {
        rts_write_stencil_bits[rt_bit_index] = true;
      } else {
        uint32_t keep_mask = GetColor32bppKeepMask(
            color_format, (normalized_color_mask >> (i * 4)) & 0b1111);
        rts_keep_depth_bits[rt_bit_index] = !(~keep_mask & 0xFFFFFF00u);
        rts_write_stencil_bits[rt_bit_index] = (keep_mask & 0xFF) != 0xFF;
      }
    }
  }

  uint32_t rts_remaining;
  uint32_t rt_index;

  // A shared EDRAM base address doesn't necessarily mean the targets conflict
  // with each other. 4D530A26 writes post-process data into the stencil byte
  // of a 8_8_8_8 color target while simultaneously reading depth. Other MRT
  // setups probably use similar aliasing tricks.
  //
  // To handle this, color target is given ownership of the range, but the
  // current depth target is kept bound as read-only as long as the write ranges
  // don't overlap.
  bool keep_aliased_depth = false;
  if (cvars::aliased_depth_read_only && (depth_and_color_rts_used_bits & 1) &&
      normalized_depth_control.z_enable &&
      !normalized_depth_control.z_write_enable &&
      !normalized_depth_control.stencil_enable) {
    uint32_t depth_base = guest_bases[0];
    for (uint32_t i = 1; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
      if (!(depth_and_color_rts_used_bits & (uint32_t(1) << i)) ||
          guest_bases[i] != depth_base) {
        continue;
      }
      if (!rts_keep_depth_bits[i]) {
        keep_aliased_depth = false;
        break;
      }
      keep_aliased_depth = true;
    }
  }

  // The color owner can't preserve depth if this draw also writes it.
  if ((depth_and_color_rts_used_bits & 1) &&
      normalized_depth_control.z_write_enable) {
    uint32_t depth_base = guest_bases[0];
    for (uint32_t i = 1; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
      if ((depth_and_color_rts_used_bits & (uint32_t(1) << i)) &&
          guest_bases[i] == depth_base) {
        rts_keep_depth_bits[i] = false;
      }
    }
  }

  // A color render target written on every path overwrites the earlier ones
  // with the same EDRAM base, the guest writes them in order. 434307D2 restores
  // a 7e3 render target 0 by writing the bits through a 2_10_10_10 render
  // target 1 with the same base.
  uint32_t rts_overwriting = depth_and_color_rts_used_bits &
                             (color_targets_written_on_every_path << 1);
  while (xe::bit_scan_forward(rts_overwriting, &rt_index)) {
    rts_overwriting &= ~(uint32_t(1) << rt_index);
    for (uint32_t i = 1; i < rt_index; ++i) {
      if ((depth_and_color_rts_used_bits & (uint32_t(1) << i)) &&
          guest_bases[i] == guest_bases[rt_index]) {
        depth_and_color_rts_used_bits &= ~(uint32_t(1) << i);
      }
    }
  }

  // Eliminate other bound render targets if their EDRAM base conflicts with
  // another render target - it's an error in most host implementations to bind
  // the same render target into multiple slots, also the behavior would be
  // unpredictable if that happens.
  // Depth is considered the least important as it's earlier in the pipeline
  // (issues caused by color and depth render target collisions haven't been
  // found yet), but render targets with smaller index are considered more
  // important - specifically, because of the usage in the lighting pass of
  // 4D5307E6, which can be checked in the vertical look calibration sequence in
  // the beginning of the game: if render target 0 is removed in favor of 1, the
  // characters and the world will be too dark, like fully in shadow -
  // especially prominent on the helmet. This happens because the shader picks
  // between two render targets to write dynamically (though with a static, bool
  // constant condition), but all other state is set up in a way that implies
  // the same render target being bound twice. On Direct3D 9, if you don't write
  // to a color pixel shader output on the control flow that was taken, the
  // render target will not be written to. However, this has been relaxed in
  // Direct3D 10, where if the shader declares an output, it's assumed to be
  // always written (or with an undefined value otherwise).
  rts_remaining = depth_and_color_rts_used_bits & ~(uint32_t(1));
  while (xe::bit_scan_forward(rts_remaining, &rt_index)) {
    rts_remaining &= ~(uint32_t(1) << rt_index);
    uint32_t guest_base = guest_bases[rt_index];
    uint32_t rts_other_remaining =
        depth_and_color_rts_used_bits &
        (~((uint32_t(1) << (rt_index + 1)) - 1) | uint32_t(1));
    uint32_t rt_other_index;
    while (xe::bit_scan_forward(rts_other_remaining, &rt_other_index)) {
      rts_other_remaining &= ~(uint32_t(1) << rt_other_index);
      if (guest_bases[rt_other_index] == guest_base) {
        if (rt_other_index == 0 && keep_aliased_depth) {
          continue;
        }
        depth_and_color_rts_used_bits &= ~(uint32_t(1) << rt_other_index);
      }
    }
  }

  // Clear ownership transfers before adding any.
  for (size_t i = 0; i < xe::countof(last_update_transfers_); ++i) {
    last_update_transfers_[i].clear();
  }

  // Estimate height used by render targets (for color for writes, for depth /
  // stencil for both reads and writes) from various sources. Without render
  // targets, still needed for the accumulated ones not to clip a rasterized
  // draw such as an occlusion query proxy.
  uint32_t height_used =
      (depth_and_color_rts_used_bits || is_rasterization_done)
          ? std::min(draw_extent_estimator_.EstimateMaxY(
                         vertex_shader, window_offset_tiles != 0),
                     GetRenderTargetHeight(pitch_tiles_at_32bpp, msaa_samples))
          : 0;

  if (!depth_and_color_rts_used_bits) {
    // Nothing to bind, don't waste time on things like memexport-only draws -
    // just check if old bindings can still be used.
    std::memset(last_update_used_render_targets_, 0,
                sizeof(last_update_used_render_targets_));
    if (are_accumulated_render_targets_valid_) {
      for (size_t i = 0;
           i < xe::countof(last_update_accumulated_render_targets_); ++i) {
        const RenderTarget* render_target =
            last_update_accumulated_render_targets_[i];
        if (!render_target) {
          continue;
        }
        RenderTargetKey rt_key = render_target->key();
        if (rt_key.pitch_tiles_at_32bpp != pitch_tiles_at_32bpp ||
            rt_key.msaa_samples != msaa_samples ||
            render_target->height() < height_used) {
          are_accumulated_render_targets_valid_ = false;
          break;
        }
      }
    }
    if (!are_accumulated_render_targets_valid_) {
      std::memset(last_update_accumulated_render_targets_, 0,
                  sizeof(last_update_accumulated_render_targets_));
    }
    return true;
  }

  RenderTargetKey rt_keys[1 + xenos::kMaxColorRenderTargets] = {};
  RenderTarget* rts[1 + xenos::kMaxColorRenderTargets] = {};

  const bool strip_merged = strip_merge_ && strip_merge_->is_drawing_merged();
  const bool has_depth_of_frame = strip_merged &&
                                  (depth_and_color_rts_used_bits & 1) &&
                                  strip_merge_->is_depth_of_frame();

  // Read-only aliased depth doesn't participate in the ownership layout. Nor
  // does that of the frame, the strips have no images of it.
  uint32_t ownership_rts_used_bits = depth_and_color_rts_used_bits;
  if (keep_aliased_depth || has_depth_of_frame) {
    ownership_rts_used_bits &= ~uint32_t(1);
    RenderTargetKey& depth_key = rt_keys[0];
    depth_key.base_tiles = edram_bases[0];
    depth_key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
    depth_key.msaa_samples = msaa_samples;
    depth_key.is_depth = 1;
    depth_key.resource_format = resource_formats[0];
    depth_key.scale_native = uint32_t(scale_native);
  }

  // Sorted by EDRAM base and then by index in the pipeline - for simplicity,
  // treat render targets placed closer to the end of the EDRAM as truncating
  // the previous one (and in case multiple render targets are placed at the
  // same EDRAM base, though normally this shouldn't happen, treat the color
  // ones as more important than the depth one, which may be not needed and just
  // a leftover if the draw, for instance, has depth / stencil happening to be
  // always passing and never writing with the current state, and also because
  // depth testing has to happen before the color is written). Overall it's
  // normal for estimated EDRAM ranges of render targets to intersect if drawing
  // without a viewport (as there's nothing to clamp the estimated height) and
  // multiple render targets are bound.
  std::pair<uint32_t, uint32_t>
      edram_bases_sorted[1 + xenos::kMaxColorRenderTargets];
  uint32_t edram_bases_sorted_count = 0;
  rts_remaining = ownership_rts_used_bits;
  while (xe::bit_scan_forward(rts_remaining, &rt_index)) {
    rts_remaining &= ~(uint32_t(1) << rt_index);
    edram_bases_sorted[edram_bases_sorted_count++] =
        std::make_pair(edram_bases[rt_index], rt_index);
  }
  std::sort(edram_bases_sorted, edram_bases_sorted + edram_bases_sorted_count);
  // "As if it was 64bpp" (contribution of 32bpp render targets multiplied by 2,
  // and clamping for 32bpp render targets divides this by 2) because 32bpp
  // render targets can be combined with twice as long 64bpp render targets. An
  // example is the 4541099D menu background (1-sample 1152x720, or 1200x720
  // after rounding to tiles, with a 32bpp depth buffer at 0 requiring 675
  // tiles, and a 64bpp color buffer at 675 requiring 1350 tiles, but the
  // smallest distance between two render target bases is 675 tiles).
  // The distance from the last render target to the first with EDRAM addressing
  // wrapping limits only the last one. 4D530805 clears 720 tiles of color at 0
  // along with depth at 1640, 408 tiles before the end of the EDRAM.
  uint32_t rt_max_distance_tiles_at_64bpp = edram_tile_count_ * 2;
  if (!window_offset_tiles && cvars::mrt_edram_used_range_clamp_to_min &&
      edram_bases_sorted_count >= 2) {
    for (uint32_t i = 1; i < edram_bases_sorted_count; ++i) {
      const std::pair<uint32_t, uint32_t>& rt_base_prev =
          edram_bases_sorted[i - 1];
      rt_max_distance_tiles_at_64bpp =
          std::min(rt_max_distance_tiles_at_64bpp,
                   (edram_bases_sorted[i].first - rt_base_prev.first)
                       << (((rts_are_64bpp >> rt_base_prev.second) & 1) ^ 1));
    }
  }

  // Make sure all the needed render targets are created, and gather lengths of
  // ranges used by each render target.
  uint32_t rt_lengths_tiles[1 + xenos::kMaxColorRenderTargets];
  uint32_t rt_starts_tiles[1 + xenos::kMaxColorRenderTargets];
  uint32_t length_used_tiles_at_32bpp =
      ((height_used << uint32_t(msaa_samples >= xenos::MsaaSamples::k2X)) +
       (xenos::kEdramTileHeightSamples - 1)) /
      xenos::kEdramTileHeightSamples * pitch_tiles_at_32bpp;
  // Start the ranges at the scissor without clamping between the bases when
  // the window offset is in the bases or the scissor starts below the top, as
  // with surfaces placed so that only the rows past their scissor top are in
  // the EDRAM. The draw touches nothing between a base and the scissor top,
  // and a range starting past the base distance would be cut to nothing. An x
  // offset shifts the whole range by its tiles, the scissor's left tile is
  // past the pitch in the next row and the last row runs that far past it.
  uint32_t start_used_tiles_at_32bpp = 0;
  uint32_t minimum_height = height_used;
  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor, true, window_offset_tiles != 0);
  bool ranges_from_scissor =
      !strip_merged && (window_offset_tiles || scissor.offset[1]);
  if (strip_merged) {
    // Every strip starts at the same tiles.
    minimum_height = strip_layout_->strip_height;
    if (minimum_height == strip_layout_->height) {
      minimum_height = std::max(minimum_height, height_used);
    }
    length_used_tiles_at_32bpp =
        ((minimum_height << uint32_t(msaa_samples >= xenos::MsaaSamples::k2X)) +
         (xenos::kEdramTileHeightSamples - 1)) /
        xenos::kEdramTileHeightSamples * pitch_tiles_at_32bpp;
  }
  if (ranges_from_scissor) {
    uint32_t msaa_samples_x_log2 =
        uint32_t(msaa_samples >= xenos::MsaaSamples::k4X);
    start_used_tiles_at_32bpp =
        (scissor.offset[1] << uint32_t(msaa_samples >=
                                       xenos::MsaaSamples::k2X)) /
            xenos::kEdramTileHeightSamples * pitch_tiles_at_32bpp +
        (scissor.offset[0] << msaa_samples_x_log2) /
            xenos::kEdramTileWidthSamples;
    uint32_t right_tiles_at_32bpp =
        (((scissor.offset[0] + scissor.extent[0]) << msaa_samples_x_log2) +
         (xenos::kEdramTileWidthSamples - 1)) /
        xenos::kEdramTileWidthSamples;
    if (right_tiles_at_32bpp > pitch_tiles_at_32bpp) {
      length_used_tiles_at_32bpp += right_tiles_at_32bpp - pitch_tiles_at_32bpp;
      // The last row runs into the next one.
      minimum_height =
          ((length_used_tiles_at_32bpp + pitch_tiles_at_32bpp - 1) /
           pitch_tiles_at_32bpp) *
          (xenos::kEdramTileHeightSamples >>
           uint32_t(msaa_samples >= xenos::MsaaSamples::k2X));
    }
  }
  for (uint32_t i = 0; i < edram_bases_sorted_count; ++i) {
    const std::pair<uint32_t, uint32_t>& rt_base_index = edram_bases_sorted[i];
    uint32_t rt_base = rt_base_index.first;
    uint32_t rt_bit_index = rt_base_index.second;
    RenderTargetKey& rt_key = rt_keys[rt_bit_index];
    rt_key.base_tiles = rt_base;
    rt_key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
    rt_key.msaa_samples = msaa_samples;
    rt_key.is_depth = rt_bit_index == 0;
    rt_key.resource_format = resource_formats[rt_bit_index];
    rt_key.scale_native = uint32_t(scale_native);
    uint32_t rt_is_64bpp = (rts_are_64bpp >> rt_bit_index) & 1;
    uint32_t range_start_tiles = 0;
    uint32_t range_end_tiles = 0;
    if (ranges_from_scissor) {
      range_start_tiles = start_used_tiles_at_32bpp << rt_is_64bpp;
      range_end_tiles = length_used_tiles_at_32bpp << rt_is_64bpp;
      if (window_offset_tiles) {
        // Take the render target of the period the scissor top is in and end
        // the range with it, 64bpp color rows span two.
        rt_key.next_period =
            std::min(range_start_tiles / edram_tile_count_, uint32_t(1));
        range_end_tiles =
            std::min(range_end_tiles,
                     (uint32_t(rt_key.next_period) + 1) * edram_tile_count_);
      }
    }
    RenderTarget* render_target =
        GetOrCreateRenderTarget(rt_key, minimum_height);
    if (!render_target) {
      return false;
    }
    rts[rt_bit_index] = render_target;
    if (ranges_from_scissor) {
      // Wrap the start into the period and take at most one period from it.
      // ChangeOwnership wraps a range crossing the end of EDRAM, like the last
      // render target wrapping to the first base below.
      rt_starts_tiles[i] = range_start_tiles & (edram_tile_count_ - 1);
      rt_lengths_tiles[i] = std::min(range_end_tiles > range_start_tiles
                                         ? range_end_tiles - range_start_tiles
                                         : uint32_t(0),
                                     edram_tile_count_);
    } else {
      rt_starts_tiles[i] = 0;
      // The last render target can occupy the EDRAM until the base of the
      // first render target (itself in case of 1 render target) with EDRAM
      // addressing wrapping.
      rt_lengths_tiles[i] = std::min(
          std::min(length_used_tiles_at_32bpp << rt_is_64bpp,
                   rt_max_distance_tiles_at_64bpp >> (rt_is_64bpp ^ 1)),
          ((i + 1 < edram_bases_sorted_count)
               ? edram_bases_sorted[i + 1].first
               : (edram_tile_count_ + edram_bases_sorted[0].first)) -
              rt_base);
    }
  }

  if (keep_aliased_depth) {
    // The host depth must be current for the color owner's whole range.
    uint32_t alias_start_tiles = 0;
    uint32_t alias_length_tiles = 0;
    for (uint32_t i = 0; i < edram_bases_sorted_count; ++i) {
      if (edram_bases_sorted[i].first == edram_bases[0]) {
        alias_start_tiles = rt_starts_tiles[i];
        alias_length_tiles = rt_lengths_tiles[i];
        break;
      }
    }
    DoDelayedLoadsTo(rt_keys[0]);
    if (IsHostDepthCurrent(rt_keys[0], alias_start_tiles, alias_length_tiles)) {
      rts[0] = GetOrCreateRenderTarget(rt_keys[0], minimum_height);
      if (!rts[0]) {
        return false;
      }
    } else {
      keep_aliased_depth = false;
      depth_and_color_rts_used_bits &= ~uint32_t(1);
      // Don't leave stale accumulated depth bound.
      are_accumulated_render_targets_valid_ = false;
    }
  }

  if (has_depth_of_frame) {
    rts[0] = GetDepthOfFrame(rt_keys[0]);
    if (!rts[0]) {
      strip_merge_->Fail("no depth of the frame");
      return false;
    }
  }

  // From now on ownership transfers should succeed for simplicity and
  // consistency, even if they fail in the implementation (just ignore that and
  // draw with whatever contents currently are in the render target in this
  // case).

  uint32_t draw_target_index;
  if (xe::bit_scan_forward(depth_and_color_rts_used_bits & ~uint32_t(1),
                           &draw_target_index) ||
      xe::bit_scan_forward(depth_and_color_rts_used_bits, &draw_target_index)) {
    last_update_draw_target_ = rt_keys[draw_target_index];
  }

  for (uint32_t i = 0; i < edram_bases_sorted_count; ++i) {
    const std::pair<uint32_t, uint32_t>& rt_base_index = edram_bases_sorted[i];
    uint32_t rt_bit_index = rt_base_index.second;
    ChangeOwnership(rt_keys[rt_bit_index], rt_starts_tiles[i],
                    rt_lengths_tiles[i], &last_update_transfers_[rt_bit_index],
                    nullptr, rts_keep_depth_bits[rt_bit_index]);
  }
  if (strip_layout_) {
    for (uint32_t i = 0; i < edram_bases_sorted_count; ++i) {
      uint32_t rt_bit_index = edram_bases_sorted[i].second;
      ChangeStripOwnership(rt_keys[rt_bit_index], rt_starts_tiles[i],
                           rt_lengths_tiles[i], strip_merged, rt_bit_index,
                           rts_keep_depth_bits[rt_bit_index]);
    }
  }
  // After the transfers, which take the EDRAM contents from before the draw.
  for (uint32_t i = 0; i < edram_bases_sorted_count; ++i) {
    uint32_t rt_bit_index = edram_bases_sorted[i].second;
    bool writes_stencil_bits = rts_write_stencil_bits[rt_bit_index];
    if (writes_stencil_bits || rt_bit_index ||
        normalized_depth_control.z_write_enable) {
      SetEdramContents(rt_keys[rt_bit_index], rt_starts_tiles[i],
                       rt_lengths_tiles[i], EdramContents::Written(), nullptr,
                       !writes_stencil_bits);
    }
  }

  // Float24 depth of only the guest's precision, such as loaded from color,
  // compares equal only to depth converted to float24 too. A draw overwriting
  // the depth without comparing leaves the host precision instead.
  for (uint32_t i = 0; i < edram_bases_sorted_count; ++i) {
    if (edram_bases_sorted[i].second) {
      continue;
    }
    const RenderTargetKey& depth_key = rt_keys[0];
    if (depth_key.GetDepthFormat() == xenos::DepthRenderTargetFormat::kD24FS8 &&
        !depth_key.scale_native && IsDepthFloat24ConversionSupported() &&
        IsHostDepthEncodingDifferent(xenos::DepthRenderTargetFormat::kD24FS8)) {
      bool depth_overwritten =
          normalized_depth_control.z_enable &&
          normalized_depth_control.z_write_enable &&
          normalized_depth_control.zfunc == xenos::CompareFunction::kAlways;
      bool depth_float24_guest_precision =
          !depth_overwritten &&
          IsFloat24GuestPrecision(depth_key, rt_starts_tiles[i],
                                  rt_lengths_tiles[i]);
      // Truncation gives the float24 value at or below the depth so
      // kGreaterEqual and kLess against float24 depth pass for the same
      // samples without the conversion. The draw keeps the early depth test.
      bool depth_test_precision_independent =
          !cvars::depth_float24_round &&
          (normalized_depth_control.zfunc ==
               xenos::CompareFunction::kGreaterEqual ||
           normalized_depth_control.zfunc == xenos::CompareFunction::kLess);
      last_update_depth_float24_converted_ =
          depth_float24_guest_precision && !depth_test_precision_independent;
      if (depth_float24_guest_precision) {
        // Load the guest's depth everywhere, not the host depth where it
        // still matches, so all of it is float24.
        for (Transfer& transfer : last_update_transfers_[0]) {
          transfer.host_depth_source = nullptr;
        }
      }
      if (!depth_float24_guest_precision ||
          (!last_update_depth_float24_converted_ &&
           normalized_depth_control.z_enable &&
           normalized_depth_control.z_write_enable)) {
        // The transfers restore the host depth where it matches or the draw
        // writes depth of the host precision. Later kEqual tests must compare
        // unconverted depth to match it.
        SetFloat24GuestPrecision(depth_key, rt_starts_tiles[i],
                                 rt_lengths_tiles[i], false);
      }
    }
    break;
  }

  if (strip_merged) {
    last_strip_clears_.clear();
    RenderTarget* const depth_of_frame =
        has_depth_of_frame ? std::exchange(rts[0], nullptr) : nullptr;
    if (!MergeStrips(minimum_height, uint32_t(xe::countof(rts)), rts,
                     last_update_transfers_)) {
      return false;
    }
    auto strip_image_it =
        std::find_if(std::cbegin(rts), std::cend(rts),
                     [](const RenderTarget* rt) { return rt != nullptr; });
    if (strip_image_it != std::cend(rts)) {
      pitch_tiles_at_32bpp = (*strip_image_it)->key().pitch_tiles_at_32bpp;
      minimum_height = (*strip_image_it)->height();
    } else {
      minimum_height = strip_layout_->frame_height;
    }
    if (depth_of_frame) {
      rts[0] = depth_of_frame;
    }
  } else if (strip_layout_) {
    for (const std::vector<Transfer>& transfers : last_update_transfers_) {
      UseForAllStrips(uint32_t(xe::countof(rts)), rts, transfers);
    }
  }

  // If everything succeeded, update the used render targets.
  for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
    last_update_used_render_targets_[i] =
        (depth_and_color_rts_used_bits & (uint32_t(1) << i)) ? rts[i] : nullptr;
  }
  if (are_accumulated_render_targets_valid_) {
    // Check if the only re-enabling a previously bound render target.
    for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
      RenderTarget* current_rt =
          (depth_and_color_rts_used_bits & (uint32_t(1) << i)) ? rts[i]
                                                               : nullptr;
      const RenderTarget* accumulated_rt =
          last_update_accumulated_render_targets_[i];
      if (!accumulated_rt) {
        if (current_rt) {
          // Binding a totally new render target - won't keep the existing
          // render pass anyway, no much need to try to re-enable previously
          // disabled render targets in other slots as well, even though that
          // would be valid.
          are_accumulated_render_targets_valid_ = false;
          break;
        }
        // Append the new render target.
        last_update_accumulated_render_targets_[i] = current_rt;
        continue;
      }
      if (current_rt) {
        if (current_rt != accumulated_rt) {
          // Changing a render target in a slot.
          are_accumulated_render_targets_valid_ = false;
          break;
        }
      } else {
        RenderTargetKey accumulated_rt_key = accumulated_rt->key();
        if (accumulated_rt_key.pitch_tiles_at_32bpp != pitch_tiles_at_32bpp ||
            accumulated_rt_key.msaa_samples != msaa_samples ||
            accumulated_rt_key.strip_merged != uint32_t(strip_merged) ||
            accumulated_rt->height() < minimum_height) {
          // The previously bound render target is incompatible with the
          // current surface info or would clip the draw or the transfers
          // encoded into its pass.
          are_accumulated_render_targets_valid_ = false;
          break;
        }
      }
    }
    // Make sure the same render target isn't bound into two different slots
    // over time.
    // chrispy: this needs optimization!
    if (are_accumulated_render_targets_valid_) {
      for (uint32_t i = 1; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
        const RenderTarget* render_target =
            last_update_accumulated_render_targets_[i];
        if (!render_target) {
          continue;
        }
        for (uint32_t j = 0; j < i; ++j) {
          if (last_update_accumulated_render_targets_[j] == render_target) {
            are_accumulated_render_targets_valid_ = false;
            goto exit_slot_check_loop;
          }
        }
      }
    exit_slot_check_loop:;
    }
  }
  if (!are_accumulated_render_targets_valid_) {
    std::memcpy(last_update_accumulated_render_targets_,
                last_update_used_render_targets_,
                sizeof(last_update_accumulated_render_targets_));
    are_accumulated_render_targets_valid_ = true;
  }

  return true;
}

bool RenderTargetCache::TrackLastUpdateDrawTarget(uint64_t frame) {
  if (last_update_draw_target_.IsEmpty()) {
    return true;
  }
  std::pair<uint64_t, uint64_t>& frames =
      draw_target_last_frames_[last_update_draw_target_];
  if (frames.first != frame) {
    frames.second = frames.first;
    frames.first = frame;
  }
  // Frame 0 is never. A pass drawn every frame may still miss one (4E4D083A).
  return frames.second && frame - frames.second <= kDrawTargetRecurringFrames;
}

void RenderTargetCache::TrackLastUpdateDrawTargetResolve(uint64_t frame,
                                                         uint32_t address) {
  if (last_update_draw_target_.IsEmpty()) {
    return;
  }
  uint64_t& address_frame = resolve_address_last_frames_[address];
  // Frame 0 is never.
  if (!address_frame || frame - address_frame > kDrawTargetRecurringFrames) {
    draw_target_new_texture_frames_[last_update_draw_target_] = frame;
  }
  address_frame = frame;
}

bool RenderTargetCache::IsLastUpdateDrawTargetResolvedToNewTexture(
    uint64_t frame) const {
  auto it = draw_target_new_texture_frames_.find(last_update_draw_target_);
  return it != draw_target_new_texture_frames_.end() &&
         frame - it->second <= kDrawTargetRecurringFrames;
}

static bool IsAsyncShaderInlineHash(uint64_t hash) {
  const char* list = cvars::async_shader_inline_hashes.c_str();
  while (*list) {
    char* end;
    uint64_t list_hash = std::strtoull(list, &end, 16);
    if (end == list) {
      ++list;
      continue;
    }
    if (list_hash == hash) {
      return true;
    }
    list = end;
  }
  return false;
}

const char* RenderTargetCache::GetPipelineStandInWaitReason(
    uint64_t frame, const Shader& vertex_shader, const Shader* pixel_shader,
    bool vertex_memexport_used, bool pixel_memexport_used,
    bool storage_warm_up_running) {
  bool draw_target_recurring = TrackLastUpdateDrawTarget(frame);
  if (IsAsyncShaderInlineHash(vertex_shader.ucode_data_hash()) ||
      (pixel_shader &&
       IsAsyncShaderInlineHash(pixel_shader->ucode_data_hash()))) {
    return "async_shader_inline_hashes";
  }
  if (storage_warm_up_running) {
    return "storage warm-up";
  }
  if (IsLastUpdateDrawTargetSmall()) {
    return "small render target";
  }
  if (pixel_memexport_used) {
    return "pixel memexport";
  }
  // A recurring render target says nothing about memexport output.
  if (vertex_memexport_used) {
    return "vertex memexport";
  }
  if (!draw_target_recurring) {
    return "not drawn recently";
  }
  if (IsLastUpdateDrawTargetResolvedToNewTexture(frame)) {
    return "resolved to a new texture";
  }
  return nullptr;
}

std::string RenderTargetCache::GetLastUpdateDrawTargetName() const {
  return last_update_draw_target_.IsEmpty()
             ? std::string("no RT")
             : last_update_draw_target_.GetDebugName();
}

uint32_t RenderTargetCache::GetLastUpdateBoundRenderTargets(
    uint32_t* depth_and_color_formats_out) const {
  uint32_t rts_used = 0;
  for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
    const RenderTarget* render_target =
        last_update_accumulated_render_targets_[i];
    if (!render_target) {
      if (depth_and_color_formats_out) {
        depth_and_color_formats_out[i] = 0;
      }
      continue;
    }
    rts_used |= uint32_t(1) << i;
    if (depth_and_color_formats_out) {
      depth_and_color_formats_out[i] = render_target->key().resource_format;
    }
  }
  return rts_used;
}

uint32_t RenderTargetCache::GetRenderTargetHeight(
    uint32_t pitch_tiles_at_32bpp, xenos::MsaaSamples msaa_samples) const {
  if (!pitch_tiles_at_32bpp) {
    return 0;
  }
  // Down to the beginning of the render target in the next EDRAM addressing
  // period.
  uint32_t tile_rows =
      (edram_tile_count_ + (pitch_tiles_at_32bpp - 1)) / pitch_tiles_at_32bpp;
  // Clamp to the guest limit (tile padding should exceed it) and to the host
  // limit (tile padding mustn't exceed it).
  static_assert(
      !(xenos::kTexture2DCubeMaxWidthHeight % xenos::kEdramTileHeightSamples),
      "Maximum guest render target height is assumed to always be a multiple "
      "of an EDRAM tile height");
  uint32_t max_height_scaled =
      std::min(xenos::kTexture2DCubeMaxWidthHeight * draw_resolution_scale_y(),
               GetMaxRenderTargetHeight());
  uint32_t msaa_samples_y_log2 =
      uint32_t(msaa_samples >= xenos::MsaaSamples::k2X);
  uint32_t tile_height_samples_scaled =
      xenos::kEdramTileHeightSamples * draw_resolution_scale_y();
  tile_rows = std::min(tile_rows, (max_height_scaled << msaa_samples_y_log2) /
                                      tile_height_samples_scaled);
  assert_not_zero(tile_rows);
  return tile_rows * (xenos::kEdramTileHeightSamples >> msaa_samples_y_log2);
}

void RenderTargetCache::GetHostDepthStoreRectangleInfo(
    const Transfer::Rectangle& transfer_rectangle,
    xenos::MsaaSamples msaa_samples,
    HostDepthStoreRectangleConstant& rectangle_constant_out,
    uint32_t& group_count_x_out, uint32_t& group_count_y_out) const {
  // Initialize to all bits zeroed.
  HostDepthStoreRectangleConstant rectangle_constant;
  // 8 pixels is the resolve granularity, both clearing and tile size are
  // aligned to 8.
  assert_zero(transfer_rectangle.x_pixels & 7);
  assert_zero(transfer_rectangle.y_pixels & 7);
  assert_zero(transfer_rectangle.width_pixels & 7);
  assert_zero(transfer_rectangle.height_pixels & 7);
  assert_not_zero(transfer_rectangle.width_pixels);
  rectangle_constant.x_pixels_div_8 = transfer_rectangle.x_pixels >> 3;
  rectangle_constant.y_pixels_div_8 = transfer_rectangle.y_pixels >> 3;
  rectangle_constant.width_pixels_div_8_minus_1 =
      (transfer_rectangle.width_pixels >> 3) - 1;
  rectangle_constant_out = rectangle_constant;
  // 1 thread group = 64x8 host samples.
  uint32_t pixel_size_x = draw_resolution_scale_x()
                          << uint32_t(msaa_samples >= xenos::MsaaSamples::k4X);
  uint32_t pixel_size_y = draw_resolution_scale_y()
                          << uint32_t(msaa_samples >= xenos::MsaaSamples::k2X);
  group_count_x_out =
      (transfer_rectangle.width_pixels * pixel_size_x + 63) >> 6;
  group_count_y_out = (transfer_rectangle.height_pixels * pixel_size_y) >> 3;
}

void RenderTargetCache::GetResolveCopyRectanglesToDump(
    uint32_t base, uint32_t row_length, uint32_t rows, uint32_t pitch,
    std::vector<ResolveCopyDumpRectangle>& rectangles_out) const {
  rectangles_out.clear();
  assert_true(row_length <= pitch);
  row_length = std::min(row_length, pitch);
  if (!row_length || !rows) {
    return;
  }
  auto get_rectangles_in_extent = [&](uint32_t extent_start,
                                      uint32_t extent_end,
                                      uint32_t range_local_offset) {
    // Collect render targets owning ranges within the specified rectangle. The
    // first render target in the range may be before the lower_bound, only
    // being in the range with its tail.
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.cbegin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start) {
        it = it_pre;
      }
    }
    for (; it != ownership_ranges_.cend(); ++it) {
      uint32_t range_global_start = std::max(it->first, extent_start);
      if (range_global_start >= extent_end) {
        break;
      }
      RenderTargetKey rt_key = it->second.render_target;
      if (rt_key.IsEmpty()) {
        continue;
      }
      // Merge with other render target ranges with the same current ownership,
      // but different depth ownership, since it's not relevant to resolving.
      while (it != ownership_ranges_.cend()) {
        auto it_next = std::next(it);
        if (it_next == ownership_ranges_.cend() ||
            it_next->first >= extent_end ||
            it_next->second.render_target != rt_key) {
          break;
        }
        it = it_next;
      }

      uint32_t range_local_start = range_local_offset +
                                   std::max(range_global_start, extent_start) -
                                   base;
      uint32_t range_local_end = range_local_offset +
                                 std::min(it->second.end_tiles, extent_end) -
                                 base;
      assert_true(range_local_start < range_local_end);

      uint32_t rows_start = range_local_start / pitch;
      uint32_t rows_end = (range_local_end + (pitch - 1)) / pitch;
      uint32_t row_first_start = range_local_start - rows_start * pitch;
      if (row_first_start >= row_length) {
        // The first row starts within the pitch padding.
        if (rows_start + 1 < rows_end) {
          // Multiple rows - start at the second.
          ++rows_start;
          row_first_start = 0;
        } else {
          // Single row - nothing to dump.
          continue;
        }
      }

      auto it_rt = render_targets_.find(rt_key);
      assert_true(it_rt != render_targets_.cend());
      assert_not_null(it_rt->second);
      // Don't include pitch padding in the last row.
      rectangles_out.emplace_back(
          it_rt->second, rows_start, rows_end - rows_start, row_first_start,
          std::min(pitch - (rows_end * pitch - range_local_end), row_length));
    }
  };
  uint32_t resolve_area_end = base + (rows - 1) * pitch + row_length;
  get_rectangles_in_extent(base, std::min(resolve_area_end, edram_tile_count_),
                           0);
  if (resolve_area_end > edram_tile_count_) {
    // The resolve area goes to the next EDRAM addressing period.
    get_rectangles_in_extent(
        0, std::min(resolve_area_end & (edram_tile_count_ - 1), base),
        edram_tile_count_);
  }
  if (strip_layout_) {
    ResolveFromStripImages(rectangles_out);
  }
}

bool RenderTargetCache::IsResolveSourceNativeOnly(uint32_t base,
                                                  uint32_t row_length,
                                                  uint32_t rows,
                                                  uint32_t pitch) const {
  if (!IsDrawResolutionScaled()) {
    return false;
  }
  std::vector<ResolveCopyDumpRectangle> rectangles;
  GetResolveCopyRectanglesToDump(base, row_length, rows, pitch, rectangles);
  if (rectangles.empty()) {
    return false;
  }
  for (const ResolveCopyDumpRectangle& rectangle : rectangles) {
    assert_not_null(rectangle.render_target);
    if (!rectangle.render_target->key().scale_native) {
      return false;
    }
  }
  return true;
}

RenderTargetCache::DirectResolveEligibility
RenderTargetCache::GetDirectResolveEligibility(
    const draw_util::ResolveInfo& resolve_info,
    draw_util::ResolveCopyShaderIndex copy_shader) const {
  switch (copy_shader) {
    case draw_util::ResolveCopyShaderIndex::kFast32bpp1x2xMSAA:
    case draw_util::ResolveCopyShaderIndex::kFast32bpp4xMSAA:
    case draw_util::ResolveCopyShaderIndex::kFast64bpp1x2xMSAA:
    case draw_util::ResolveCopyShaderIndex::kFast64bpp4xMSAA:
      break;
    default:
      return DirectResolveEligibility::kConvertingCopyShader;
  }
  uint32_t base, row_length_used, rows, pitch;
  resolve_info.GetCopyEdramTileSpan(base, row_length_used, rows, pitch);
  std::vector<ResolveCopyDumpRectangle> rectangles;
  GetResolveCopyRectanglesToDump(base, row_length_used, rows, pitch,
                                 rectangles);
  if (rectangles.empty()) {
    return DirectResolveEligibility::kNoOwnership;
  }

  bool is_depth = resolve_info.IsCopyingDepth();
  const draw_util::ResolveEdramInfo& edram_info =
      is_depth ? resolve_info.depth_edram_info : resolve_info.color_edram_info;
  uint64_t owned_tiles = 0;
  for (const ResolveCopyDumpRectangle& rectangle : rectangles) {
    assert_not_null(rectangle.render_target);
    RenderTargetKey rt_key = rectangle.render_target->key();
    // The dump packs samples in the render target's own layout and the copy
    // reads them back in the resolve's, so only matching layouts can drop the
    // buffer in between. Formats within a layout may still differ - the fast
    // copy is bitwise and only picks a red/blue swap from the format.
    if (rt_key.is_depth != uint32_t(is_depth) ||
        rt_key.msaa_samples != edram_info.msaa_samples ||
        uint32_t(rt_key.Is64bpp()) != edram_info.format_is_64bpp) {
      return DirectResolveEligibility::kSourceLayoutMismatch;
    }
    owned_tiles += rectangle.GetTileCount(row_length_used);
  }
  if (owned_tiles != uint64_t(row_length_used) * rows) {
    return DirectResolveEligibility::kPartialOwnership;
  }

  return DirectResolveEligibility::kEligible;
}

bool RenderTargetCache::PrepareHostRenderTargetsResolveClear(
    const draw_util::ResolveInfo& resolve_info,
    Transfer::Rectangle& clear_rectangle_out,
    RenderTarget*& depth_render_target_out,
    std::vector<Transfer>& depth_transfers_out,
    RenderTarget*& color_render_target_out,
    std::vector<Transfer>& color_transfers_out) {
  uint32_t pitch_tiles_at_32bpp;
  uint32_t base_offset_tiles_at_32bpp;
  xenos::MsaaSamples msaa_samples;
  if (resolve_info.IsClearingDepth()) {
    pitch_tiles_at_32bpp = resolve_info.depth_edram_info.pitch_tiles;
    base_offset_tiles_at_32bpp = resolve_info.depth_edram_info.base_tiles -
                                 resolve_info.depth_original_base;
    msaa_samples = resolve_info.depth_edram_info.msaa_samples;
  } else if (resolve_info.IsClearingColor()) {
    pitch_tiles_at_32bpp = resolve_info.color_edram_info.pitch_tiles;
    base_offset_tiles_at_32bpp = resolve_info.color_edram_info.base_tiles -
                                 resolve_info.color_original_base;
    if (resolve_info.color_edram_info.format_is_64bpp) {
      assert_zero(pitch_tiles_at_32bpp & 1);
      pitch_tiles_at_32bpp >>= 1;
      assert_zero(base_offset_tiles_at_32bpp & 1);
      base_offset_tiles_at_32bpp >>= 1;
    }
    msaa_samples = resolve_info.color_edram_info.msaa_samples;
  } else {
    return false;
  }
  assert_true(msaa_samples <= xenos::MsaaSamples::k4X);
  if (msaa_samples > xenos::MsaaSamples::k4X) {
    // Safety check because a lot of code assumes up to 4x, including arrays
    // indexed by the sample count.
    XELOGE(
        "{}x MSAA requested by the guest in a resolve clear, Xenos only "
        "supports up to 4x",
        uint32_t(1) << uint32_t(msaa_samples));
    return false;
  }
  if (!pitch_tiles_at_32bpp) {
    return false;
  }
  uint32_t msaa_samples_x_log2 =
      uint32_t(msaa_samples >= xenos::MsaaSamples::k4X);
  uint32_t msaa_samples_y_log2 =
      uint32_t(msaa_samples >= xenos::MsaaSamples::k2X);
  if (pitch_tiles_at_32bpp >
      ((xenos::kTexture2DCubeMaxWidthHeight << msaa_samples_x_log2) +
       (xenos::kEdramTileWidthSamples - 1)) /
          xenos::kEdramTileWidthSamples) {
    XELOGE(
        "Surface pitch in 80-sample groups {} at {}x MSAA larger than the "
        "maximum texture width {} specified by the guest in a resolve",
        pitch_tiles_at_32bpp, uint32_t(1) << uint32_t(msaa_samples),
        xenos::kTexture2DCubeMaxWidthHeight);
    return false;
  }
  uint32_t pitch_pixels =
      pitch_tiles_at_32bpp *
      (xenos::kEdramTileWidthSamples >> msaa_samples_x_log2);
  bool scale_native = IsScaleNativeForPitch(pitch_tiles_at_32bpp, msaa_samples);
  uint32_t pitch_pixels_scaled =
      pitch_pixels * (scale_native ? 1 : draw_resolution_scale_x());
  uint32_t max_render_target_width = GetMaxRenderTargetWidth();
  if (pitch_pixels_scaled > max_render_target_width) {
    // TODO(Triang3l): If really needed for some game on some device, clamp the
    // pitch the same way as explained in the comment in Update.
    XELOGE(
        "Surface pitch aligned to EDRAM tiles and resolution-scaled {} larger "
        "than the maximum host render target width {} in a resolve",
        pitch_pixels_scaled, max_render_target_width);
    return false;
  }

  uint32_t render_target_height_pixels =
      GetRenderTargetHeight(pitch_tiles_at_32bpp, msaa_samples);
  uint32_t base_offset_rows_at_32bpp =
      base_offset_tiles_at_32bpp / pitch_tiles_at_32bpp;
  Transfer::Rectangle clear_rectangle;
  clear_rectangle.x_pixels = std::min(
      (base_offset_tiles_at_32bpp -
       base_offset_rows_at_32bpp * pitch_tiles_at_32bpp) *
              (xenos::kEdramTileWidthSamples >> msaa_samples_x_log2) +
          (uint32_t(resolve_info.coordinate_info.edram_offset_x_div_8) << 3),
      pitch_pixels);
  clear_rectangle.y_pixels = std::min(
      base_offset_rows_at_32bpp *
              (xenos::kEdramTileHeightSamples >> msaa_samples_y_log2) +
          (uint32_t(resolve_info.coordinate_info.edram_offset_y_div_8) << 3),
      render_target_height_pixels);
  clear_rectangle.width_pixels =
      std::min(uint32_t(resolve_info.coordinate_info.width_div_8) << 3,
               pitch_pixels - clear_rectangle.x_pixels);
  clear_rectangle.height_pixels =
      std::min(uint32_t(resolve_info.height_div_8) << 3,
               render_target_height_pixels - clear_rectangle.y_pixels);
  if (!clear_rectangle.width_pixels || !clear_rectangle.height_pixels) {
    // Outside the pitch / height (or initially specified as 0).
    return false;
  }

  // Change ownership of the tiles containing the area to be cleared, so the
  // up-to-date host render target for the cleared range will be the cleared
  // one.
  uint32_t clear_start_tiles_at_32bpp =
      ((clear_rectangle.y_pixels << msaa_samples_y_log2) /
       xenos::kEdramTileHeightSamples) *
          pitch_tiles_at_32bpp +
      (clear_rectangle.x_pixels << msaa_samples_x_log2) /
          xenos::kEdramTileWidthSamples;
  uint32_t clear_length_tiles_at_32bpp =
      (((clear_rectangle.y_pixels + clear_rectangle.height_pixels - 1)
        << msaa_samples_y_log2) /
       xenos::kEdramTileHeightSamples) *
          pitch_tiles_at_32bpp +
      ((clear_rectangle.x_pixels + clear_rectangle.width_pixels - 1)
       << msaa_samples_x_log2) /
          xenos::kEdramTileWidthSamples +
      1 - clear_start_tiles_at_32bpp;
  // Up to the range from the base in the current period to the base in the
  // next period after wrapping can be cleared.
  uint32_t depth_clear_start_tiles_base_relative = 0;
  uint32_t depth_clear_length_tiles = 0;
  if (resolve_info.IsClearingDepth()) {
    depth_clear_start_tiles_base_relative =
        std::min(clear_start_tiles_at_32bpp, edram_tile_count_);
    depth_clear_length_tiles =
        std::min(clear_start_tiles_at_32bpp + clear_length_tiles_at_32bpp,
                 edram_tile_count_) -
        depth_clear_start_tiles_base_relative;
  }
  uint32_t color_clear_start_tiles_base_relative = 0;
  uint32_t color_clear_length_tiles = 0;
  if (resolve_info.IsClearingColor()) {
    color_clear_start_tiles_base_relative =
        std::min(clear_start_tiles_at_32bpp
                     << resolve_info.color_edram_info.format_is_64bpp,
                 edram_tile_count_);
    color_clear_length_tiles =
        std::min((clear_start_tiles_at_32bpp + clear_length_tiles_at_32bpp)
                     << resolve_info.color_edram_info.format_is_64bpp,
                 edram_tile_count_) -
        color_clear_start_tiles_base_relative;
  }
  if (depth_clear_length_tiles && color_clear_length_tiles) {
    // Prevent overlap - clear the depth only until the color, the color only
    // until the depth, in the current or the next period of the tile index.
    uint32_t depth_clear_start_tiles_wrapped =
        (resolve_info.depth_original_base +
         depth_clear_start_tiles_base_relative) &
        (edram_tile_count_ - 1);
    uint32_t color_clear_start_tiles_wrapped =
        (resolve_info.color_original_base +
         color_clear_start_tiles_base_relative) &
        (edram_tile_count_ - 1);
    depth_clear_length_tiles = std::min(
        depth_clear_length_tiles,
        ((color_clear_start_tiles_wrapped < depth_clear_start_tiles_wrapped)
             ? edram_tile_count_
             : 0) +
            color_clear_start_tiles_wrapped - depth_clear_start_tiles_wrapped);
    color_clear_length_tiles = std::min(
        color_clear_length_tiles,
        ((depth_clear_start_tiles_wrapped < color_clear_start_tiles_wrapped)
             ? edram_tile_count_
             : 0) +
            depth_clear_start_tiles_wrapped - color_clear_start_tiles_wrapped);
  }

  RenderTargetKey depth_render_target_key;
  RenderTarget* depth_render_target = nullptr;
  if (depth_clear_length_tiles) {
    depth_render_target_key.base_tiles = resolve_info.depth_original_base;
    depth_render_target_key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
    depth_render_target_key.msaa_samples = msaa_samples;
    depth_render_target_key.is_depth = 1;
    depth_render_target_key.resource_format =
        resolve_info.depth_edram_info.format;
    depth_render_target_key.scale_native = uint32_t(scale_native);
    depth_render_target = GetOrCreateRenderTarget(
        depth_render_target_key,
        clear_rectangle.y_pixels + clear_rectangle.height_pixels);
    if (!depth_render_target) {
      // Failed to create the depth render target, don't clear it.
      depth_render_target_key = RenderTargetKey();
      depth_clear_length_tiles = 0;
    }
  }
  RenderTargetKey color_render_target_key;
  RenderTarget* color_render_target = nullptr;
  if (color_clear_length_tiles) {
    color_render_target_key.base_tiles = resolve_info.color_original_base;
    color_render_target_key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
    color_render_target_key.msaa_samples = msaa_samples;
    color_render_target_key.is_depth = 0;
    color_render_target_key.resource_format = uint32_t(GetColorResourceFormat(
        xenos::ColorRenderTargetFormat(resolve_info.color_edram_info.format)));
    color_render_target_key.scale_native = uint32_t(scale_native);
    color_render_target = GetOrCreateRenderTarget(
        color_render_target_key,
        clear_rectangle.y_pixels + clear_rectangle.height_pixels);
    if (!color_render_target) {
      // Failed to create the color render target, don't clear it.
      color_render_target_key = RenderTargetKey();
      color_clear_length_tiles = 0;
    }
  }
  if (!depth_clear_length_tiles && !color_clear_length_tiles) {
    // Complete overlap, or failed to create all the render targets.
    return false;
  }

  // The clear is only for one strip.
  const bool is_strip_clear =
      strip_layout_ && strip_merge_->is_resolving_strip();
  const Transfer::Rectangle* cutout =
      is_strip_clear ? nullptr : &clear_rectangle;

  clear_rectangle_out = clear_rectangle;
  depth_render_target_out = depth_render_target;
  depth_transfers_out.clear();
  if (depth_render_target) {
    ChangeOwnership(depth_render_target_key,
                    depth_clear_start_tiles_base_relative,
                    depth_clear_length_tiles, &depth_transfers_out, cutout);
    SetEdramContents(
        depth_render_target_key, depth_clear_start_tiles_base_relative,
        depth_clear_length_tiles,
        EdramContents::Cleared(resolve_info.rb_depth_clear), &clear_rectangle);
    // Cleared depth is exact at any precision.
    SetFloat24GuestPrecision(depth_render_target_key,
                             depth_clear_start_tiles_base_relative,
                             depth_clear_length_tiles, false, &clear_rectangle);
  }
  color_render_target_out = color_render_target;
  color_transfers_out.clear();
  if (color_render_target) {
    ChangeOwnership(color_render_target_key,
                    color_clear_start_tiles_base_relative,
                    color_clear_length_tiles, &color_transfers_out, cutout);
    // Samples of 64bpp formats hold one value only if both halves are the
    // same.
    SetEdramContents(
        color_render_target_key, color_clear_start_tiles_base_relative,
        color_clear_length_tiles,
        (!resolve_info.color_edram_info.format_is_64bpp ||
         resolve_info.rb_color_clear_lo == resolve_info.rb_color_clear)
            ? EdramContents::Cleared(resolve_info.rb_color_clear)
            : EdramContents::Written(),
        &clear_rectangle);
  }
  if (strip_layout_) {
    RenderTarget* render_targets[] = {depth_render_target, color_render_target};
    std::vector<Transfer> transfers[2];
    if (!is_strip_clear) {
      if (depth_render_target) {
        ChangeStripOwnership(depth_render_target_key,
                             depth_clear_start_tiles_base_relative,
                             depth_clear_length_tiles, false, 0);
      }
      if (color_render_target) {
        ChangeStripOwnership(color_render_target_key,
                             color_clear_start_tiles_base_relative,
                             color_clear_length_tiles, false, 1);
      }
      for (const std::vector<Transfer>* clear_transfers :
           {&depth_transfers_out, &color_transfers_out}) {
        UseForAllStrips(2, render_targets, *clear_transfers);
      }
      return true;
    }
    std::swap(transfers[0], depth_transfers_out);
    std::swap(transfers[1], color_transfers_out);
    PrepareStripResolveClear(resolve_info, clear_rectangle_out, render_targets,
                             transfers);
    return false;
  }
  return true;
}

bool RenderTargetCache::InitializeTraceSubmitDownloads() {
  if (IsDrawResolutionScaled()) {
    // Scaled EDRAM has no 1:1 mapping to a guest snapshot.
    return false;
  }
  DoAllDelayedLoads();
  DumpAllRenderTargetsToEdram();
  return BeginEdramSnapshotReadback();
}

void RenderTargetCache::InitializeTraceCompleteDownloads() {
  const void* snapshot = MapEdramSnapshotReadback();
  if (snapshot) {
    assert_not_null(trace_writer_);
    trace_writer_->WriteEdramSnapshot(snapshot, edram_size_bytes());
  } else {
    XELOGE("Failed to map the EDRAM snapshot readback for frame tracing");
  }
  EndEdramSnapshotReadback();
}

bool RenderTargetCache::WriteEdramSnapshotToFile(
    const std::filesystem::path& path) {
  const void* snapshot = MapEdramSnapshotReadback();
  bool written = false;
  if (snapshot) {
    FILE* file = xe::filesystem::OpenFile(path, "wb");
    if (file) {
      written =
          fwrite(snapshot, 1, edram_size_bytes(), file) == edram_size_bytes();
      fclose(file);
    }
  }
  if (!written) {
    XELOGE("Failed to write the EDRAM snapshot to {}",
           xe::strip_pii(xe::path_to_utf8(path)));
  }
  EndEdramSnapshotReadback();
  return written;
}

RenderTargetCache::RenderTarget*
RenderTargetCache::PrepareFullEdram1280xRenderTargetForSnapshotRestoration(
    xenos::ColorRenderTargetFormat color_format) {
  constexpr uint32_t kPitchTilesAt32bpp = 16;
  constexpr uint32_t kWidth =
      kPitchTilesAt32bpp * xenos::kEdramTileWidthSamples;
  if (kWidth * draw_resolution_scale_x() > GetMaxRenderTargetWidth()) {
    return nullptr;
  }
  // Same render target height is used for 32bpp and 64bpp to allow mixing them.
  // Both tile counts are multiples of the width, so the last row is fully used.
  static_assert(xenos::kEdramTileCount % kPitchTilesAt32bpp == 0 &&
                    xenos::kEdramTileCountMax % kPitchTilesAt32bpp == 0,
                "Using width of the render target for EDRAM snapshot "
                "restoration that is expected to result in the last row being "
                "fully utilized.");
  static_assert(
      xenos::kEdramTileCountMax / kPitchTilesAt32bpp *
              xenos::kEdramTileHeightSamples <=
          xenos::kTexture2DCubeMaxWidthHeight,
      "Using width of the render target for EDRAM snapshot restoration that is "
      "expect to fully cover the EDRAM without exceeding the maximum guest "
      "render target height.");
  uint32_t height =
      edram_tile_count_ / kPitchTilesAt32bpp * xenos::kEdramTileHeightSamples;
  if (height * draw_resolution_scale_y() > GetMaxRenderTargetHeight()) {
    return nullptr;
  }
  RenderTargetKey render_target_key;
  render_target_key.pitch_tiles_at_32bpp = kPitchTilesAt32bpp;
  render_target_key.resource_format =
      uint32_t(GetColorResourceFormat(color_format));
  RenderTarget* render_target =
      GetOrCreateRenderTarget(render_target_key, height);
  if (!render_target) {
    return nullptr;
  }
  // Change ownership, but don't transfer the contents - they will be replaced
  // anyway.
  delayed_loads_.clear();
  ownership_ranges_.clear();
  ownership_ranges_.emplace(
      std::piecewise_construct, std::forward_as_tuple(uint32_t(0)),
      std::forward_as_tuple(edram_tile_count_, render_target_key,
                            RenderTargetKey(), RenderTargetKey()));
  ownership_ranges_.begin()->second.contents = EdramContents::Written();
  return render_target;
}

RenderTargetCache::RenderTarget* RenderTargetCache::GetOrCreateRenderTarget(
    RenderTargetKey key, uint32_t minimum_height) {
  uint32_t max_height =
      key.strip_merged
          ? minimum_height
          : GetRenderTargetHeight(key.pitch_tiles_at_32bpp, key.msaa_samples);
  minimum_height = std::min(minimum_height, max_height);
  uint32_t tile_height = xenos::kEdramTileHeightSamples >>
                         uint32_t(key.msaa_samples >= xenos::MsaaSamples::k2X);
  auto it_rt = render_targets_.find(key);
  RenderTarget* render_target;
  if (it_rt != render_targets_.end()) {
    render_target = it_rt->second;
    if (render_target && render_target->height() < minimum_height) {
      // Grow by at least a half not to grow again soon.
      uint32_t old_height = render_target->height();
      uint32_t height = std::min(
          xe::align(std::max(minimum_height, old_height + old_height / 2),
                    tile_height),
          max_height);
      // Copy the ranges that still use the render target, including retained
      // host depth. ChangeOwnership would skip transfers to the same key.
      // The EDRAM contents of a range are those of its owner, so copy them as
      // they are.
      grow_transfers_.clear();
      for (const auto& range_pair : ownership_ranges_) {
        const OwnershipRange& range = range_pair.second;
        if (range.render_target != key && range.depth_bits_target != key &&
            range.host_depth_render_target_unorm24 != key &&
            range.host_depth_render_target_float24 != key) {
          continue;
        }
        uint32_t start_tiles = range_pair.first;
        // A range starting before the base is the tail wrapped around the end
        // of the EDRAM only up to the base.
        if (start_tiles < key.base_tiles && range.end_tiles > key.base_tiles) {
          grow_transfers_.emplace_back(start_tiles, uint32_t(key.base_tiles),
                                       render_target, nullptr,
                                       EdramContents::Written());
          start_tiles = key.base_tiles;
        }
        grow_transfers_.emplace_back(start_tiles, range.end_tiles,
                                     render_target, nullptr,
                                     EdramContents::Written());
      }
      if (RenderTarget* grown_render_target =
              GrowRenderTarget(render_target, height, grow_transfers_)) {
        XELOGGPU("Grew render target {} from height {} to {}",
                 key.GetDebugName(), old_height, height);
        render_target = grown_render_target;
        it_rt->second = render_target;
        ResetAccumulatedRenderTargets();
      } else {
        // Draws past the height will be clipped.
        XELOGE("Failed to grow render target {} from height {} to {}",
               key.GetDebugName(), old_height, height);
      }
    }
  } else if (RenderTarget* reused_render_target =
                 ReuseRenderTarget(key, minimum_height)) {
    render_target = reused_render_target;
    render_targets_.emplace(key, render_target);
  } else {
    uint32_t width = key.GetWidth();
    uint32_t height =
        std::min(xe::align(std::max(minimum_height, tile_height), tile_height),
                 max_height);
    render_target = CreateRenderTarget(key, height);
    if (render_target) {
      XELOGGPU(
          "Created a {}x{} {}xMSAA {} render target with guest format {} at "
          "EDRAM base {}",
          width, height, uint32_t(1) << uint32_t(key.msaa_samples),
          key.is_depth ? "depth" : "color", key.resource_format,
          key.base_tiles);
    } else {
      XELOGE(
          "Failed to create a {}x{} {}xMSAA {} render target with guest format "
          "{} at EDRAM base {}",
          width, height, uint32_t(1) << uint32_t(key.msaa_samples),
          key.is_depth ? "depth" : "color", key.resource_format,
          key.base_tiles);
    }
    // Insert even if failed to create, not to try to create again.
    render_targets_.emplace(key, render_target);
  }
  if (render_target) {
    render_target->SetLastUseFrame(render_target_use_frame_);
  }
  return render_target;
}

RenderTargetCache::RenderTarget* RenderTargetCache::ReuseRenderTarget(
    RenderTargetKey key, uint32_t minimum_height) {
  // The host width and format don't depend on the base.
  auto GetShape = [](RenderTargetKey shape_key) {
    shape_key.base_tiles = 0;
    shape_key.next_period = 0;
    return shape_key;
  };
  RenderTargetKey shape = GetShape(key);
  bool owners_gathered = false;
  auto it_reuse = render_targets_.end();
  for (auto it = render_targets_.begin(); it != render_targets_.end(); ++it) {
    const RenderTarget* render_target = it->second;
    if (!render_target || GetShape(it->first) != shape ||
        render_target->height() < minimum_height ||
        render_target_use_frame_ - render_target->last_use_frame() <
            kRenderTargetReuseUnusedFrames ||
        (it_reuse != render_targets_.end() &&
         it_reuse->second->last_use_frame() <=
             render_target->last_use_frame())) {
      continue;
    }
    bool used_by_last_update = false;
    for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
      if (last_update_used_render_targets_[i] == render_target ||
          last_update_accumulated_render_targets_[i] == render_target) {
        used_by_last_update = true;
        break;
      }
    }
    if (used_by_last_update) {
      continue;
    }
    if (!owners_gathered) {
      owners_gathered = true;
      reuse_owners_.clear();
      ForEachEdramOwner(
          [this](RenderTargetKey owner) { reuse_owners_.push_back(owner); });
    }
    if (std::find(reuse_owners_.cbegin(), reuse_owners_.cend(), it->first) !=
            reuse_owners_.cend() ||
        !CanReuseRenderTarget(*render_target)) {
      continue;
    }
    it_reuse = it;
  }
  if (it_reuse == render_targets_.end()) {
    return nullptr;
  }
  RenderTarget* render_target = it_reuse->second;
  RenderTargetKey old_key = it_reuse->first;
  render_targets_.erase(it_reuse);
  render_target->SetKey(key);
  XELOGGPU("Reusing render target {} as {}", old_key.GetDebugName(),
           key.GetDebugName());
  RenderTargetReused(*render_target, old_key);
  return render_target;
}

void RenderTargetCache::LogTransfers(
    uint32_t render_target_count, RenderTarget* const* render_targets,
    const std::vector<Transfer>* render_target_transfers,
    const Transfer::Rectangle* resolve_clear_rectangle) const {
  if (!cvars::log_transfers) {
    return;
  }
  if (resolve_clear_rectangle) {
    XELOGI("log_transfers: resolve clear {}x{} at {},{}",
           resolve_clear_rectangle->width_pixels,
           resolve_clear_rectangle->height_pixels,
           resolve_clear_rectangle->x_pixels,
           resolve_clear_rectangle->y_pixels);
  }
  for (uint32_t i = 0; i < render_target_count; ++i) {
    const RenderTarget* dest = render_targets[i];
    if (!dest) {
      continue;
    }
    std::string dest_name = dest->key().GetDebugName();
    for (const Transfer& transfer : render_target_transfers[i]) {
      std::string host_depth_name;
      if (transfer.host_depth_source) {
        host_depth_name = ", host depth from " +
                          transfer.host_depth_source->key().GetDebugName();
      }
      std::string cleared_value;
      if (transfer.source_contents.IsCleared()) {
        cleared_value =
            fmt::format(", cleared to {:08X}", transfer.source_contents.value);
      }
      XELOGI("log_transfers: slot {}, {} <= {}, tiles [{}, {}){}{}", i,
             dest_name, transfer.source->key().GetDebugName(),
             transfer.start_tiles, transfer.end_tiles, host_depth_name,
             cleared_value);
    }
  }
}

bool RenderTargetCache::IsHostDepthCurrent(RenderTargetKey depth_target,
                                           uint32_t start_tiles_base_relative,
                                           uint32_t length_tiles) const {
  assert_true(depth_target.is_depth);
  assert_true(length_tiles <= edram_tile_count_);
  if (!length_tiles) {
    return true;
  }
  auto is_current_in_extent = [&](uint32_t extent_start,
                                  uint32_t extent_end) -> bool {
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.cbegin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start) {
        it = it_pre;
      }
    }
    for (; it != ownership_ranges_.cend() && it->first < extent_end; ++it) {
      // Empty and invalidated ranges are stale too.
      if (it->second.depth_bits_target != depth_target) {
        return false;
      }
    }
    return true;
  };
  uint32_t start_tiles = (depth_target.base_tiles + start_tiles_base_relative) &
                         (edram_tile_count_ - 1);
  uint32_t end_tiles = start_tiles + length_tiles;
  if (!is_current_in_extent(start_tiles,
                            std::min(end_tiles, edram_tile_count_))) {
    return false;
  }
  return end_tiles <= edram_tile_count_ ||
         is_current_in_extent(0, end_tiles & (edram_tile_count_ - 1));
}

bool RenderTargetCache::IsFloat24GuestPrecision(
    RenderTargetKey depth_target, uint32_t start_tiles_base_relative,
    uint32_t length_tiles) const {
  assert_true(length_tiles <= edram_tile_count_);
  if (!length_tiles) {
    return false;
  }
  auto is_guest_precision_in_extent = [&](uint32_t extent_start,
                                          uint32_t extent_end) -> bool {
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.cbegin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start) {
        it = it_pre;
      }
    }
    for (; it != ownership_ranges_.cend() && it->first < extent_end; ++it) {
      if (!it->second.float24_guest_precision) {
        return false;
      }
    }
    return true;
  };
  uint32_t start_tiles = (depth_target.base_tiles + start_tiles_base_relative) &
                         (edram_tile_count_ - 1);
  uint32_t end_tiles = start_tiles + length_tiles;
  if (!is_guest_precision_in_extent(start_tiles,
                                    std::min(end_tiles, edram_tile_count_))) {
    return false;
  }
  return end_tiles <= edram_tile_count_ ||
         is_guest_precision_in_extent(0, end_tiles & (edram_tile_count_ - 1));
}

void RenderTargetCache::SetFloat24GuestPrecision(
    RenderTargetKey depth_target, uint32_t start_tiles_base_relative,
    uint32_t length_tiles, bool value, const Transfer::Rectangle* cutout) {
  assert_true(length_tiles <= edram_tile_count_);
  auto set_in_extent = [&](uint32_t extent_start, uint32_t extent_end) {
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.begin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start) {
        it = it_pre;
      }
    }
    while (it != ownership_ranges_.end() && it->first < extent_end) {
      if (it->second.float24_guest_precision == value ||
          (cutout && Transfer::GetRangeRectangles(
                         std::max(it->first, extent_start),
                         std::min(it->second.end_tiles, extent_end),
                         depth_target, edram_tile_count_, nullptr, cutout))) {
        ++it;
        continue;
      }
      // Split off the parts outside the extent.
      if (it->first < extent_start) {
        auto it_head = it;
        it = ownership_ranges_.emplace_hint(std::next(it_head), extent_start,
                                            it_head->second);
        it_head->second.end_tiles = extent_start;
      }
      if (it->second.end_tiles > extent_end) {
        ownership_ranges_.emplace_hint(std::next(it), extent_end, it->second);
        it->second.end_tiles = extent_end;
      }
      it->second.float24_guest_precision = value;
      // Merge with the next and the previous ranges if they're the same now.
      auto it_next = std::next(it);
      if (it_next != ownership_ranges_.end() &&
          it_next->second.AreOwnersSame(it->second)) {
        it->second.end_tiles = it_next->second.end_tiles;
        it_next = ownership_ranges_.erase(it_next);
      }
      if (it != ownership_ranges_.begin()) {
        auto it_prev = std::prev(it);
        if (it_prev->second.AreOwnersSame(it->second)) {
          it_prev->second.end_tiles = it->second.end_tiles;
          ownership_ranges_.erase(it);
        }
      }
      it = it_next;
    }
  };
  uint32_t start_tiles = (depth_target.base_tiles + start_tiles_base_relative) &
                         (edram_tile_count_ - 1);
  uint32_t end_tiles = start_tiles + length_tiles;
  set_in_extent(start_tiles, std::min(end_tiles, edram_tile_count_));
  if (end_tiles > edram_tile_count_) {
    set_in_extent(0,
                  std::min(end_tiles & (edram_tile_count_ - 1), start_tiles));
  }
}

void RenderTargetCache::SetEdramContents(RenderTargetKey key,
                                         uint32_t start_tiles_base_relative,
                                         uint32_t length_tiles,
                                         EdramContents contents,
                                         const Transfer::Rectangle* cutout,
                                         bool stencil_kept) {
  assert_true(length_tiles <= edram_tile_count_);
  assert_true(!stencil_kept || contents == EdramContents::Written());
  if (!length_tiles) {
    return;
  }
  auto set_in_extent = [&](uint32_t extent_start, uint32_t extent_end) {
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.begin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start) {
        it = it_pre;
      }
    }
    while (it != ownership_ranges_.end() && it->first < extent_end) {
      EdramContents old_contents = it->second.contents;
      EdramContents range_contents = contents;
      if (stencil_kept) {
        range_contents =
            old_contents.IsCleared()
                ? EdramContents::StencilCleared(uint8_t(old_contents.value))
                : old_contents;
      }
      uint32_t part_start = std::max(it->first, extent_start);
      uint32_t part_end = std::min(it->second.end_tiles, extent_end);
      if (cutout &&
          Transfer::GetRangeRectangles(part_start, part_end, key,
                                       edram_tile_count_, nullptr, cutout)) {
        // Not covered entirely - check if covered at all.
        Transfer::Rectangle rectangles[Transfer::kMaxRectanglesWithoutCutout];
        uint32_t rectangle_count = Transfer::GetRangeRectangles(
            part_start, part_end, key, edram_tile_count_, rectangles);
        bool overlaps = false;
        for (uint32_t i = 0; i < rectangle_count; ++i) {
          const Transfer::Rectangle& rectangle = rectangles[i];
          if (rectangle.x_pixels < cutout->x_pixels + cutout->width_pixels &&
              cutout->x_pixels < rectangle.x_pixels + rectangle.width_pixels &&
              rectangle.y_pixels < cutout->y_pixels + cutout->height_pixels &&
              cutout->y_pixels < rectangle.y_pixels + rectangle.height_pixels) {
            overlaps = true;
            break;
          }
        }
        if (!overlaps) {
          ++it;
          continue;
        }
        if (old_contents != contents) {
          range_contents =
              (contents.HasStencilClearValue() &&
               (old_contents.kind == EdramContents::Kind::kInitial ||
                (old_contents.HasStencilClearValue() &&
                 old_contents.GetStencilClearValue() ==
                     contents.GetStencilClearValue())))
                  ? EdramContents::StencilCleared(
                        contents.GetStencilClearValue())
                  : EdramContents::Written();
        }
      }
      if (old_contents == range_contents) {
        ++it;
        continue;
      }
      // Split off the parts outside the extent.
      if (it->first < extent_start) {
        auto it_head = it;
        it = ownership_ranges_.emplace_hint(std::next(it_head), extent_start,
                                            it_head->second);
        it_head->second.end_tiles = extent_start;
      }
      if (it->second.end_tiles > extent_end) {
        ownership_ranges_.emplace_hint(std::next(it), extent_end, it->second);
        it->second.end_tiles = extent_end;
      }
      it->second.contents = range_contents;
      // Merge with the next and the previous ranges if they're the same now.
      auto it_next = std::next(it);
      if (it_next != ownership_ranges_.end() &&
          it_next->second.AreOwnersSame(it->second)) {
        it->second.end_tiles = it_next->second.end_tiles;
        it_next = ownership_ranges_.erase(it_next);
      }
      if (it != ownership_ranges_.begin()) {
        auto it_prev = std::prev(it);
        if (it_prev->second.AreOwnersSame(it->second)) {
          it_prev->second.end_tiles = it->second.end_tiles;
          ownership_ranges_.erase(it);
        }
      }
      it = it_next;
    }
  };
  uint32_t start_tiles =
      (key.base_tiles + start_tiles_base_relative) & (edram_tile_count_ - 1);
  uint32_t end_tiles = start_tiles + length_tiles;
  set_in_extent(start_tiles, std::min(end_tiles, edram_tile_count_));
  if (end_tiles > edram_tile_count_) {
    set_in_extent(0,
                  std::min(end_tiles & (edram_tile_count_ - 1), start_tiles));
  }
}

void RenderTargetCache::ChangeOwnership(
    RenderTargetKey dest, uint32_t start_tiles_base_relative,
    uint32_t length_tiles, std::vector<Transfer>* transfers_append_out,
    const Transfer::Rectangle* resolve_clear_cutout, bool keep_depth_bits) {
  // The tile count with length 0 is fine if both the start and the end are
  // clamped to the tile count.
  assert_true(start_tiles_base_relative <=
              (edram_tile_count_ - uint32_t(length_tiles != 0)));
  assert_true(length_tiles <= edram_tile_count_);
  if (length_tiles == 0) {
    return;
  }
  // Native scale render targets are kept out of host depth tracking entirely
  // so the host depth buffer region only ever holds data at the global scale
  // and transfers never read host depth across scale classes. Ranges keep
  // their old scaled host owners, which is fine. Host depth is only used where
  // it still round trips to guest depth. Sub threshold depth just loses
  // float32 precision on round trips anyways.
  bool host_depth_encoding_different =
      dest.is_depth && !dest.scale_native &&
      IsHostDepthEncodingDifferent(dest.GetDepthFormat());
  // Depth targets and ordinary color writes replace the tracked depth bits.
  bool dest_writes_depth_bits = dest.is_depth || !keep_depth_bits;
  // Split even an already-owned range if its depth bits must be refreshed.
  auto is_claim_needed = [&](const OwnershipRange& range) -> bool {
    if (!range.IsOwnedBy(dest, host_depth_encoding_different)) {
      return true;
    }
    return dest_writes_depth_bits && range.depth_bits_target != dest;
  };
  auto change_ownership_in_extent = [&](uint32_t extent_start,
                                        uint32_t extent_end) {
    // The map contains consecutive ranges, merged if the adjacent ones are the
    // same. Find the range starting at >= the start. A portion of the range
    // preceding it may be intersecting the render target's range (or even fully
    // contain it) - split it into the untouched head and the claimed tail if
    // needed.
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.begin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start &&
          is_claim_needed(it_pre->second)) {
        // Different render target overlapping the range - split the head.
        ownership_ranges_.emplace_hint(it, extent_start, it_pre->second);
        it_pre->second.end_tiles = extent_start;
        // Let the next loop do the transfer and needed merging and splitting
        // starting from the added tail.
        it = std::next(it_pre);
      }
    }
    while (it != ownership_ranges_.end()) {
      if (it->first >= extent_end) {
        // Outside the touched extent already.
        break;
      }
      if (!is_claim_needed(it->second)) {
        // Already owned by the needed render target - no need to transfer
        // anything.
        ++it;
        continue;
      }
      // Take over the current range. Handle the tail - may be outside the range
      // (split in this case) or within it.
      if (it->second.end_tiles > extent_end) {
        // Split the tail.
        ownership_ranges_.emplace_hint(std::next(it), extent_end, it->second);
        it->second.end_tiles = extent_end;
      }
      if (transfers_append_out) {
        RenderTargetKey transfer_source = it->second.render_target;
        // Only perform the copying when actually changing the latest owner, not
        // just the latest host depth owner - the transfer source is expected to
        // be different than the destination.
        if (!transfer_source.IsEmpty() && transfer_source != dest) {
          uint32_t transfer_end_tiles =
              std::min(it->second.end_tiles, extent_end);
          if (!resolve_clear_cutout ||
              Transfer::GetRangeRectangles(it->first, transfer_end_tiles, dest,
                                           edram_tile_count_, nullptr,
                                           resolve_clear_cutout)) {
            RenderTargetKey transfer_host_depth_source =
                host_depth_encoding_different
                    ? it->second.GetHostDepthRenderTarget(dest.GetDepthFormat())
                    : RenderTargetKey();
            if (transfer_host_depth_source == transfer_source) {
              // Same render target, don't provide a separate host depth source.
              transfer_host_depth_source = RenderTargetKey();
            }
            // Depth bits last written by something other than float24 depth,
            // such as color, may be depth loaded from elsewhere, of only the
            // guest's precision. Update keeps or drops this for the draw.
            RenderTargetKey depth_bits_target = it->second.depth_bits_target;
            if (host_depth_encoding_different && !resolve_clear_cutout &&
                dest.GetDepthFormat() ==
                    xenos::DepthRenderTargetFormat::kD24FS8 &&
                !(depth_bits_target.is_depth &&
                  depth_bits_target.GetDepthFormat() ==
                      xenos::DepthRenderTargetFormat::kD24FS8)) {
              it->second.float24_guest_precision = true;
            }
            if (!transfers_append_out->empty() &&
                transfers_append_out->back().end_tiles == it->first &&
                transfers_append_out->back().source->key() == transfer_source &&
                transfers_append_out->back().source_contents ==
                    it->second.contents &&
                ((transfers_append_out->back().host_depth_source == nullptr) ==
                 transfer_host_depth_source.IsEmpty()) &&
                (transfer_host_depth_source.IsEmpty() ||
                 transfers_append_out->back().host_depth_source->key() ==
                     transfer_host_depth_source)) {
              // Extend the last transfer if, for example, transferring color,
              // but host depth is different.
              transfers_append_out->back().end_tiles = transfer_end_tiles;
            } else {
              auto transfer_source_rt_it =
                  render_targets_.find(transfer_source);
              if (transfer_source_rt_it != render_targets_.end()) {
                assert_not_null(transfer_source_rt_it->second);
                auto transfer_host_depth_source_rt_it =
                    !transfer_host_depth_source.IsEmpty()
                        ? render_targets_.find(transfer_host_depth_source)
                        : render_targets_.end();
                if (transfer_host_depth_source.IsEmpty() ||
                    transfer_host_depth_source_rt_it != render_targets_.end()) {
                  assert_false(transfer_host_depth_source_rt_it !=
                                   render_targets_.end() &&
                               !transfer_host_depth_source_rt_it->second);
                  transfers_append_out->emplace_back(
                      it->first, transfer_end_tiles,
                      transfer_source_rt_it->second,
                      transfer_host_depth_source_rt_it != render_targets_.end()
                          ? transfer_host_depth_source_rt_it->second
                          : nullptr,
                      it->second.contents);
                }
              }
            }
          }
        }
      }
      // Claim the current range.
      it->second.render_target = dest;
      if (dest_writes_depth_bits) {
        it->second.depth_bits_target = dest;
      }
      if (host_depth_encoding_different) {
        it->second.GetHostDepthRenderTarget(dest.GetDepthFormat()) = dest;
      }
      // Check if can merge with the next range after claiming.
      std::map<uint32_t, OwnershipRange>::iterator it_next;
      if (it != ownership_ranges_.end()) {
        it_next = std::next(it);
        if (it_next != ownership_ranges_.end() &&
            it_next->second.AreOwnersSame(it->second)) {
          // Merge with the next range.
          it->second.end_tiles = it_next->second.end_tiles;
          auto it_after = std::next(it_next);
          ownership_ranges_.erase(it_next);
          it_next = it_after;
        }
      } else {
        it_next = ownership_ranges_.end();
      }
      // Check if can merge with the previous range after claiming and merging
      // with the next (thus obtaining the correct end pointer).
      if (it != ownership_ranges_.begin()) {
        auto it_prev = std::prev(it);
        if (it_prev->second.AreOwnersSame(it->second)) {
          it_prev->second.end_tiles = it->second.end_tiles;
          ownership_ranges_.erase(it);
        }
      }
      it = it_next;
    }
  };
  // start_tiles_base_relative may already be in the next period - wrap the
  // start tile index to use the same code as if that was not the case.
  uint32_t start_tiles =
      (dest.base_tiles + start_tiles_base_relative) & (edram_tile_count_ - 1);
  uint32_t end_tiles = start_tiles + length_tiles;
  change_ownership_in_extent(start_tiles,
                             std::min(end_tiles, edram_tile_count_));
  if (end_tiles > edram_tile_count_) {
    // The ownership change extent goes to the next EDRAM addressing period.
    change_ownership_in_extent(
        0, std::min(end_tiles & (edram_tile_count_ - 1), start_tiles));
  }
  if (transfers_append_out && !delayed_loads_.empty() && !selected_strip_) {
    FindDelayedLoads(*transfers_append_out);
  }
}

}  // namespace gpu
}  // namespace xe
