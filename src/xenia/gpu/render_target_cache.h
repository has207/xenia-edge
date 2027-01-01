/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_RENDER_TARGET_CACHE_H_
#define XENIA_GPU_RENDER_TARGET_CACHE_H_

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/assert.h"
#include "xenia/base/cvar.h"
#include "xenia/gpu/draw_extent_estimator.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/shader.h"
#include "xenia/gpu/strip_merge.h"
#include "xenia/gpu/xenos.h"

DECLARE_bool(debug_msaa_2x_as_4x);
DECLARE_bool(depth_transfer_not_equal_test);
DECLARE_bool(direct_host_resolve);
DECLARE_bool(depth_float24_round);
DECLARE_bool(depth_float24_convert_in_pixel_shader);
DECLARE_bool(draw_resolution_native_distortion_lod);
DECLARE_bool(draw_resolution_scaled_noise_textures);
DECLARE_bool(draw_resolution_scaled_texture_offsets);
DECLARE_string(edram_tile_count);
DECLARE_bool(gamma_render_target_as_unorm16);
DECLARE_bool(native_stencil_value_output);
DECLARE_bool(snorm16_render_target_full_range);

namespace xe {
namespace gpu {

class RenderTargetCache {
 public:
  virtual ~RenderTargetCache();

  // Resolution scaling on the EDRAM side is performed by multiplying the EDRAM
  // tile size by the resolution scale.
  // Note: Only integer scaling factors are provided because fractional ones,
  // even with 0.5 granularity, cause significant issues in addition to the ones
  // already present with integer scaling. 1.5 (from 1280x720 to 1920x1080) may
  // be useful, but it would cause pixel coverage issues with odd dimensions of
  // screen-space geometry, most importantly 1x1 that is often the final step in
  // reduction algorithms such as average luminance computation in HDR. A
  // single-pixel quad, either 0...1 without half-pixel offset or 0.5...1.5 with
  // it (covers only the first pixel according the top-left rule), with 1.5x
  // resolution scaling, would become 0...1.5 (only the first pixel covered) or
  // 0.75...2.25 (only the second). The workaround used in Xenia for 2x and 3x
  // resolution scaling for filling the gap caused by the half-pixel offset
  // becoming whole-pixel - stretching the second column / row of pixels into
  // the first - will not work in this case, as for one-pixel primitives without
  // half-pixel offset (covering only the first pixel, but not the second, with
  // 1.5x), it will actually cause the pixel to be erased with 1.5x scaling. As
  // within one pass there can be geometry both with and without the half-pixel
  // offset (not only depending on PA_SU_VTX_CNTL::PIX_CENTER, but also with the
  // half-pixel offset possibly reverted manually), the emulator can't decide
  // whether the stretching workaround actually needs to be used. So, with 1.5x,
  // depending on how the game draws its screen-space effects and on whether the
  // workaround is used, in some cases, nothing will just be drawn to the first
  // pixel, while in other cases, the effect will be drawn to it, but the
  // stretching workaround will replace it with the undefined value in the
  // second pixel. Also, with 1.5x, rounding of integer coordinates becomes
  // complicated, also in part due to the half-pixel offset. Odd texture sizes
  // would need to be rounded down, as according to the top-left rule, a 1.5x1.5
  // quad at the 0 or 0.75 origin (after the scaling) will cover only 1 pixel -
  // so, if the resulting texture was 2x2 rather than 1x1, undefined pixels
  // would participate in filtering. However, 1x1 scissor rounded to 1x1, with
  // the half-pixel offset of vertices, would cause the entire 0.75...2.25 quad
  // to be discarded.
  uint32_t draw_resolution_scale_x() const { return draw_resolution_scale_x_; }
  uint32_t draw_resolution_scale_y() const { return draw_resolution_scale_y_; }

  // xenos::kEdramTileCount like the Xenos, or kEdramTileCountMax with the
  // extended edram_tile_count.
  uint32_t edram_tile_count() const { return edram_tile_count_; }
  uint32_t edram_size_bytes() const {
    return edram_tile_count_ * xenos::kEdramTileSizeBytes;
  }
  // Register bases wrap at the tile count.
  uint32_t WrapEdramBase(uint32_t base_tiles) const {
    return base_tiles & (edram_tile_count_ - 1);
  }

  bool IsDrawResolutionScaled() const {
    return draw_resolution_scale_x() > 1 || draw_resolution_scale_y() > 1;
  }

  // Whether surfaces with this pitch render native, per the scale threshold or
  // because LearnNativePitchClass was called for it. A function of key fields
  // that only changes when a class is learned or Update takes a new
  // draw_resolution_scale_learn_downsamples value.
  bool IsScaleNativeForPitch(uint32_t pitch_tiles_at_32bpp,
                             xenos::MsaaSamples msaa_samples) const;
  enum class NativePitchClassReason : uint32_t {
    // Upscaling them breaks a texture made from their resolve.
    kResolveTexture,
    // They downsample an upscaled image, native only while
    // draw_resolution_scale_learn_downsamples is enabled.
    kDownsample,
    kCount,
  };
  // Renders surfaces with this pitch and MSAA mode at native resolution from
  // now on, for passes whose output upscaling doesn't reproduce.
  void LearnNativePitchClass(uint32_t pitch_tiles_at_32bpp,
                             xenos::MsaaSamples msaa_samples,
                             NativePitchClassReason reason);
  // Learns the pitch class of the current draw at the next update, for a draw
  // downsampling an upscaled image, which aliases when it's upscaled too. Not
  // right away, as the draw must not mix scales. Only for surfaces narrower
  // than half of the image if it's the size of the scene, or else of the widest
  // surface drawn with color.
  void LearnDrawPitchClassAtNextUpdate(uint32_t source_width);
  // Same for RB_SURFACE_INFO
  bool IsDrawScaleNative() const;
  // Scale of the current draw, the global scale or 1x1 under the threshold.
  // Everything per-draw must use these so a draw never mixes scales.
  // Quietly assuming the global scale all but promises a bunch of mixed-
  // space artifacts (trust me).
  uint32_t GetDrawScaleX() const {
    return IsDrawScaleNative() ? 1 : draw_resolution_scale_x();
  }
  uint32_t GetDrawScaleY() const {
    return IsDrawScaleNative() ? 1 : draw_resolution_scale_y();
  }
  // Whether the last updated draw must convert its depth to float24 in the
  // pixel shader. Its float24 depth buffer then holds only the guest's
  // precision where the draw tests it and the comparison depends on the
  // conversion.
  bool IsDrawDepthFloat24Converted() const {
    return last_update_depth_float24_converted_;
  }

  // Virtual (both the common code and the implementation may do something
  // here), don't call from destructors (does work not needed for shutdown
  // also).
  virtual void ClearCache();

  // For StripMerge. While strips are merged, draws go to images as big as the
  // frame, and resolves read each strip from there.
  void SetStripMerge(StripMerge* strip_merge) { strip_merge_ = strip_merge; }
  // Returns false if the frame is too big for an image.
  bool BeginStripMerge(const std::vector<StripMerge::Rectangle>& strips);
  void EndStripMerge(uint32_t strip, bool has_failed = false);
  // Uses the EDRAM as this strip has it.
  void SelectStrip(uint32_t strip);
  // Does the clears of the resolves before, those of all strips together. The
  // last strip often relies on the clear done by the one before, so at the end
  // it's cleared like that for the next pass.
  void ClearStrips(bool is_end = false, bool is_delayed = false);
  // Whether each strip has its own contents there.
  bool HasStrips(uint32_t base_tiles) const;

  virtual void BeginFrame();
  // Call once per frame. Render targets used in the last few frames aren't
  // reused.
  void AdvanceRenderTargetUseFrame() { ++render_target_use_frame_; }

  // Keeps each tile on one window offset path. If a draw has to leave its
  // offset in the viewport, later draws with the same offset, surface pitch,
  // and MSAA do the same until a frame passes without one. This keeps a tiled
  // depth prepass, and the passes using it, on the same transform instead of
  // moving the tile between host render targets.
  int32_t GetWindowOffsetTiles(const RegisterFile& regs,
                               reg::RB_DEPTHCONTROL normalized_depth_control,
                               uint32_t normalized_color_mask, uint64_t frame);

  // color_targets_written_on_every_path is from the pixel shader.
  virtual bool Update(bool is_rasterization_done,
                      reg::RB_DEPTHCONTROL normalized_depth_control,
                      uint32_t normalized_color_mask,
                      uint32_t color_targets_written_on_every_path,
                      const Shader& vertex_shader, int32_t window_offset_tiles);

  // Returns bits where 0 is whether a depth render target is currently bound on
  // the host and 1... are whether the same applies to color render targets, and
  // formats (resource formats, but if needed, with gamma taken into account) of
  // each.
  uint32_t GetLastUpdateBoundRenderTargets(
      uint32_t* depth_and_color_formats_out = nullptr) const;

  // Why a draw has to wait for its real pipeline rather than use an async
  // stand-in (a placeholder, or skipping the draw), or nullptr if a stand-in is
  // fine. A stand-in only suits a pass redrawn every frame. The draw waits for
  // a render target not drawn recently (maybe a one-off render to a texture),
  // one lately resolved to a new texture (one-off renders in successive
  // frames), a small render target (generated data) or pixel shader memexport,
  // whose output isn't redone. Vertex shader memexport waits too, as its output
  // may be written only once. Nothing uses a stand-in while the storage warm-up
  // runs or for shaders in async_shader_inline_hashes. Call once per draw,
  // after Update.
  const char* GetPipelineStandInWaitReason(uint64_t frame,
                                           const Shader& vertex_shader,
                                           const Shader* pixel_shader,
                                           bool vertex_memexport_used,
                                           bool pixel_memexport_used,
                                           bool storage_warm_up_running);
  std::string GetLastUpdateDrawTargetName() const;
  // Records a resolve of the last update's render target to `address`, for
  // GetPipelineStandInWaitReason.
  void TrackLastUpdateDrawTargetResolve(uint64_t frame, uint32_t address);

  // Writes the EDRAM contents into the trace, so a replay starts from the same
  // state the capture did. Split because the readback goes through the
  // implementation's submission - Submit records it, Complete maps the result
  // afterwards. Submit returns whether there is anything for Complete to read.
  bool InitializeTraceSubmitDownloads();
  void InitializeTraceCompleteDownloads();
  // Writes the trace EDRAM readback to a raw file.
  bool WriteEdramSnapshotToFile(const std::filesystem::path& path);

 protected:
  RenderTargetCache(const RegisterFile& register_file, const Memory& memory,
                    TraceWriter* trace_writer, uint32_t draw_resolution_scale_x,
                    uint32_t draw_resolution_scale_y)
      : register_file_(register_file),
        trace_writer_(trace_writer),
        draw_resolution_scale_x_(draw_resolution_scale_x),
        draw_resolution_scale_y_(draw_resolution_scale_y),
        edram_tile_count_(cvars::edram_tile_count == "extended"
                              ? xenos::kEdramTileCountMax
                              : xenos::kEdramTileCount),
        draw_extent_estimator_(register_file, memory, trace_writer) {
    assert_not_zero(draw_resolution_scale_x);
    assert_not_zero(draw_resolution_scale_y);
  }

  const RegisterFile& register_file() const { return register_file_; }

  virtual bool IsGammaFormatHostStorageSeparate() const = 0;

  // Call last in implementation-specific initialization (when things like path
  // are initialized by the implementation).
  void InitializeCommon();
  // May be called from the destructor, or from the implementation shutdown to
  // destroy all render targets before destroying what they depend on in the
  // implementation.
  void DestroyAllRenderTargets(bool shutting_down);
  // Call last in implementation-specific shutdown, also callable from the
  // destructor.
  void ShutdownCommon();

  // Implemented via transfer of ownership of EDRAM 80x16-sample tiles between
  // host render targets. When a range is transferred, its data is copied,
  // bit-exactly from the guest's perspective (when dangerous, such as because
  // of non-propagated NaN, primarily in the float16 case, by drawing to an
  // integer view of the render target texture), from the previous host render
  // target to the new one, by drawing rectangles with a pixel shader converting
  // the previous host render target to a guest bit pattern, reinterpreting it
  // in the new format. If depth is emulated with float32, this may lead to loss
  // of data - specifically for depth, both guest format ownership and float32
  // ownership are tracked, and to let color data overwrite depth data, loading
  // during ownership transfer is done from intersections of the current guest
  // ownership ranges and float32 ownership ranges. Ownership transfer happens
  // when a render target is needed - based on the current viewport; or, if no
  // viewport is available, ownership of the rest of the EDRAM is transferred.

  union RenderTargetKey {
    uint32_t key;
    struct {
      uint32_t base_tiles : xenos::kEdramBaseTilesBits;  // 13
      // At 4x MSAA (2 horizontal samples), max. align(8192 * 2, 80) / 80 = 205.
      // For pitch at 64bpp, multiply by 2 (or use GetPitchTiles).
      uint32_t pitch_tiles_at_32bpp : 8;                          // 21
      xenos::MsaaSamples msaa_samples : xenos::kMsaaSamplesBits;  // 23
      uint32_t is_depth : 1;                                      // 24
      // Ignoring the blending precision.
      uint32_t resource_format : xenos::kRenderTargetFormatBits;  // 28
      // 1 if this render target is kept at native guest resolution because of
      // draw_resolution_scale_threshold or a learned pitch class (see
      // LearnNativePitchClass). Native and scaled targets at the same
      // base are distinct objects and ownership can be transferred. One bit is
      // enough. The only classes are the global scale and 1x1. Keys never
      // carry arbitrary scales.
      uint32_t scale_native : 1;  // 29
      // The render target's rows are in the next EDRAM addressing period past
      // its base, 64bpp color rows span two. The rows in the first period at
      // the same base are another render target.
      uint32_t next_period : 1;  // 30
      // An image of the whole frame for StripMerge. Never owns EDRAM tiles.
      uint32_t strip_merged : 1;  // 31
    };

    RenderTargetKey() : key(0) { static_assert_size(*this, sizeof(key)); }

    struct Hasher {
      size_t operator()(const RenderTargetKey& render_target_key) const {
        return std::hash<uint32_t>{}(render_target_key.key);
      }
    };
    bool operator==(const RenderTargetKey& other_key) const {
      return key == other_key.key;
    }
    bool operator!=(const RenderTargetKey& other_key) const {
      return !(*this == other_key);
    }

    bool IsEmpty() const {
      // Meaningless when pitch_tiles_at_32bpp == 0, but for comparison
      // purposes, only treat everything being 0 as a special case.
      return key == 0;
    }

    xenos::ColorRenderTargetFormat GetColorFormat() const {
      assert_false(is_depth);
      return xenos::ColorRenderTargetFormat(resource_format);
    }
    xenos::DepthRenderTargetFormat GetDepthFormat() const {
      assert_true(is_depth);
      return xenos::DepthRenderTargetFormat(resource_format);
    }
    bool Is64bpp() const {
      if (is_depth) {
        return false;
      }
      return xenos::IsColorRenderTargetFormat64bpp(GetColorFormat());
    }
    const char* GetFormatName() const {
      return is_depth ? xenos::GetDepthRenderTargetFormatName(GetDepthFormat())
                      : xenos::GetColorRenderTargetFormatName(GetColorFormat());
    }

    uint32_t GetPitchTiles() const {
      return pitch_tiles_at_32bpp << uint32_t(Is64bpp());
    }
    // The tile index, past the tile count for the tail wrapped around the end
    // of EDRAM and again for the next period, minus the base it's the offset
    // into the render target's rows.
    uint32_t GetNonWrappedTileIndex(uint32_t tile_index,
                                    uint32_t edram_tile_count) const {
      return tile_index + (tile_index < base_tiles ? edram_tile_count : 0) +
             uint32_t(next_period) * edram_tile_count;
    }
    uint32_t GetTiles(uint32_t rows) const {
      return (rows + GetTileHeight() - 1) / GetTileHeight() * GetPitchTiles();
    }
    uint32_t GetTileWidth() const {
      return xenos::kEdramTileWidthSamples >>
             (uint32_t(msaa_samples >= xenos::MsaaSamples::k4X) +
              uint32_t(Is64bpp()));
    }
    uint32_t GetTileHeight() const {
      return xenos::kEdramTileHeightSamples >>
             uint32_t(msaa_samples >= xenos::MsaaSamples::k2X);
    }
    static constexpr uint32_t GetWidth(uint32_t pitch_tiles_at_32bpp,
                                       xenos::MsaaSamples msaa_samples) {
      return pitch_tiles_at_32bpp *
             (xenos::kEdramTileWidthSamples >>
              uint32_t(msaa_samples >= xenos::MsaaSamples::k4X));
    }
    uint32_t GetWidth() const {
      return GetWidth(pitch_tiles_at_32bpp, msaa_samples);
    }

    std::string GetDebugName() const {
      return fmt::format("RT @ {}t, <{}t>, {}xMSAA, {}{}{}{}", base_tiles,
                         GetPitchTiles(), uint32_t(1) << uint32_t(msaa_samples),
                         GetFormatName(), scale_native ? ", native" : "",
                         next_period ? ", next period" : "",
                         strip_merged ? ", strips merged" : "");
    }
  };

  // The scale this render target is actually created and drawn at.
  uint32_t GetKeyScaleX(RenderTargetKey key) const {
    return key.scale_native ? 1 : draw_resolution_scale_x();
  }
  uint32_t GetKeyScaleY(RenderTargetKey key) const {
    return key.scale_native ? 1 : draw_resolution_scale_y();
  }

  class RenderTarget {
   public:
    virtual ~RenderTarget() = default;
    // Exclusive ownership, plus no point in moving (only allocated via new).
    RenderTarget(const RenderTarget& render_target) = delete;
    RenderTarget& operator=(const RenderTarget& render_target) = delete;
    RenderTarget(RenderTarget&& render_target) = delete;
    RenderTarget& operator=(RenderTarget&& render_target) = delete;
    RenderTargetKey key() const { return key_; }
    // For the cache reusing it at another key of the same shape.
    void SetKey(RenderTargetKey key) { key_ = key; }
    // render_target_use_frame_ of the last update or resolve that got it.
    uint64_t last_use_frame() const { return last_use_frame_; }
    void SetLastUseFrame(uint64_t frame) { last_use_frame_ = frame; }
    // Unscaled, at most GetRenderTargetHeight.
    uint32_t height() const { return height_; }

   protected:
    RenderTarget(RenderTargetKey key, uint32_t height)
        : key_(key), height_(height) {}

   private:
    RenderTargetKey key_;
    uint32_t height_;
    uint64_t last_use_frame_ = 0;
  };

  // What the 32-bit samples of EDRAM tiles hold.
  struct EdramContents {
    enum class Kind : uint8_t {
      // Nothing has written the stencil bits (7:0) since the EDRAM contents
      // were lost.
      kInitial,
      // The stencil bits hold only the stencil of a clear value, or the initial
      // contents where the clear didn't reach.
      kStencilCleared,
      // Only the value of a clear.
      kCleared,
      // Anything else.
      kWritten,
    };
    Kind kind = Kind::kInitial;
    // Only the stencil bits for kStencilCleared.
    uint32_t value = 0;

    static EdramContents Cleared(uint32_t value) {
      EdramContents contents;
      contents.kind = Kind::kCleared;
      contents.value = value;
      return contents;
    }
    static EdramContents StencilCleared(uint8_t value) {
      EdramContents contents;
      contents.kind = Kind::kStencilCleared;
      contents.value = value;
      return contents;
    }
    static EdramContents Written() {
      EdramContents contents;
      contents.kind = Kind::kWritten;
      return contents;
    }
    bool operator==(const EdramContents& other) const {
      return kind == other.kind && value == other.value;
    }
    bool operator!=(const EdramContents& other) const {
      return !(*this == other);
    }
    // Whether clearing the stencil to GetStencilClearValue() reproduces the
    // stencil bits. The initial contents may be anything.
    bool HasStencilClearValue() const { return kind != Kind::kWritten; }
    uint8_t GetStencilClearValue() const { return uint8_t(value); }
    // Whether a clear to value, as the depth / stencil or the color clear
    // value, reproduces the samples.
    bool IsCleared() const { return kind == Kind::kCleared; }
  };

  struct Transfer {
    struct Rectangle {
      uint32_t x_pixels;
      uint32_t y_pixels;
      uint32_t width_pixels;
      uint32_t height_pixels;
      bool operator==(const Rectangle& other) const = default;
    };
    uint32_t start_tiles;
    uint32_t end_tiles;
    RenderTarget* source;
    RenderTarget* host_depth_source;
    // Of the source range.
    EdramContents source_contents;
    // For strip images taller than the EDRAM, the rows past its size.
    bool is_next_period = false;
    // The same for the source, and how many tiles earlier the transferred ones
    // are there. Strips start at other tiles in images with other samples.
    bool is_source_next_period = false;
    uint32_t source_offset_tiles = 0;
    bool is_host_depth_next_period = false;
    uint32_t host_depth_offset_tiles = 0;
    // A side by side strip in the source or the destination, whose tiles are
    // those of the strip's surface rather than of the wider strip image.
    struct Strip {
      uint32_t x_pixels = 0;
      uint32_t width_pixels = 0;
      // 0 if there's none.
      uint32_t pitch_tiles_at_32bpp = 0;
      bool is_in_dest = false;
      bool operator==(const Strip& other) const = default;
    };
    Strip strip;
    Transfer(uint32_t start_tiles, uint32_t end_tiles, RenderTarget* source,
             RenderTarget* host_depth_source, EdramContents source_contents)
        : start_tiles(start_tiles),
          end_tiles(end_tiles),
          source(source),
          host_depth_source(host_depth_source),
          source_contents(source_contents) {
      assert_true(start_tiles < end_tiles);
    }
    static constexpr uint32_t kMaxRectanglesWithoutCutout = 3;
    static constexpr uint32_t kMaxCutoutBorderRectangles = 4;
    static constexpr uint32_t kMaxRectanglesWithCutout =
        kMaxRectanglesWithoutCutout * kMaxCutoutBorderRectangles;
    // Cutout can be specified for resolve clears - not to transfer areas that
    // will be cleared to a single value anyway.
    static uint32_t GetRangeRectangles(uint32_t start_tiles, uint32_t end_tiles,
                                       RenderTargetKey key,
                                       uint32_t edram_tile_count,
                                       Rectangle* rectangles_out,
                                       const Rectangle* cutout = nullptr) {
      return GetRangeRectangles(start_tiles, end_tiles, key, key.Is64bpp(),
                                edram_tile_count, rectangles_out, cutout);
    }
    // is_64bpp is the host layout, which Metal widens for k_8_8_8_8_GAMMA.
    static uint32_t GetRangeRectangles(uint32_t start_tiles, uint32_t end_tiles,
                                       RenderTargetKey key, bool is_64bpp,
                                       uint32_t edram_tile_count,
                                       Rectangle* rectangles_out,
                                       const Rectangle* cutout = nullptr);
    uint32_t GetRectangles(RenderTargetKey key, uint32_t edram_tile_count,
                           Rectangle* rectangles_out,
                           const Rectangle* cutout = nullptr) const {
      key.next_period |= uint32_t(is_next_period);
      if (strip.pitch_tiles_at_32bpp && strip.is_in_dest) {
        return GetStripRectangles(key, edram_tile_count, rectangles_out,
                                  cutout);
      }
      return GetRangeRectangles(start_tiles, end_tiles, key, edram_tile_count,
                                rectangles_out, cutout);
    }
    uint32_t GetRectangles(RenderTargetKey key, bool is_64bpp,
                           uint32_t edram_tile_count, Rectangle* rectangles_out,
                           const Rectangle* cutout = nullptr) const {
      key.next_period |= uint32_t(is_next_period);
      return GetRangeRectangles(start_tiles, end_tiles, key, is_64bpp,
                                edram_tile_count, rectangles_out, cutout);
    }
    // Of the source or the destination with the key.
    uint32_t GetPitchTiles(RenderTargetKey key, bool is_dest) const {
      if (strip.pitch_tiles_at_32bpp && strip.is_in_dest == is_dest) {
        key.pitch_tiles_at_32bpp = strip.pitch_tiles_at_32bpp;
      }
      return key.GetPitchTiles();
    }
    bool AreSourcesSame(const Transfer& other_transfer) const {
      return source == other_transfer.source &&
             host_depth_source == other_transfer.host_depth_source &&
             is_next_period == other_transfer.is_next_period &&
             is_source_next_period == other_transfer.is_source_next_period &&
             source_offset_tiles == other_transfer.source_offset_tiles &&
             is_host_depth_next_period ==
                 other_transfer.is_host_depth_next_period &&
             host_depth_offset_tiles ==
                 other_transfer.host_depth_offset_tiles &&
             strip == other_transfer.strip;
    }

   private:
    // Without the padding of the surface, where the next strip is.
    uint32_t GetStripRectangles(RenderTargetKey key, uint32_t edram_tile_count,
                                Rectangle* rectangles_out,
                                const Rectangle* cutout) const;
    static uint32_t AddRectangle(const Rectangle& rectangle,
                                 Rectangle* rectangles_out,
                                 const Rectangle* cutout = nullptr);
  };

  union HostDepthStoreRectangleConstant {
    uint32_t constant;
    struct {
      // - 1 because the maximum is 0x1FFF / 8, not 0x2000 / 8.
      uint32_t x_pixels_div_8 : xenos::kResolveSizeBits - 1 -
          xenos::kResolveAlignmentPixelsLog2;
      uint32_t y_pixels_div_8 : xenos::kResolveSizeBits - 1 -
          xenos::kResolveAlignmentPixelsLog2;
      uint32_t width_pixels_div_8_minus_1 : xenos::kResolveSizeBits - 1 -
          xenos::kResolveAlignmentPixelsLog2;
    };
    HostDepthStoreRectangleConstant() : constant(0) {
      static_assert_size(*this, sizeof(constant));
    }
  };

  union HostDepthStoreRenderTargetConstant {
    uint32_t constant;
    struct {
      uint32_t pitch_tiles : xenos::kEdramPitchTilesBits;
      uint32_t resolution_scale_x : 3;
      uint32_t resolution_scale_y : 3;
      // Whether 2x MSAA is supported natively rather than through 4x.
      uint32_t msaa_2x_supported : 1;
    };
    HostDepthStoreRenderTargetConstant() : constant(0) {
      static_assert_size(*this, sizeof(constant));
    }
  };

  struct HostDepthStoreConstants {
    HostDepthStoreRectangleConstant rectangle;
    HostDepthStoreRenderTargetConstant render_target;
  };

  struct ResolveCopyDumpRectangle {
    RenderTarget* render_target;
    // If rows == 1:
    //   Row row_first span:
    //     [row_first_start, row_last_end)
    // If rows > 1:
    //   Row row_first + row span:
    //     [row_first_start, row_length_used)
    //   Rows [row_first + 1, row_first + rows - 1) span:
    //     [row * pitch, row * pitch + row_length_used)
    //   Row row_first + rows - 1 span:
    //     [row * pitch, row * pitch + row_last_end)
    uint32_t row_first;
    uint32_t rows;
    uint32_t row_first_start;
    uint32_t row_last_end;
    // Of the surface if the render target is a strip image, and where the strip
    // starts there.
    uint32_t source_pitch_tiles;
    uint32_t strip_x_pixels = 0;
    uint32_t strip_tiles = 0;
    ResolveCopyDumpRectangle(RenderTarget* render_target, uint32_t row_first,
                             uint32_t rows, uint32_t row_first_start,
                             uint32_t row_last_end)
        : render_target(render_target),
          row_first(row_first),
          rows(rows),
          row_first_start(row_first_start),
          row_last_end(row_last_end),
          source_pitch_tiles(render_target->key().GetPitchTiles()) {}
    struct Dispatch {
      // Base plus offset may exceed the EDRAM tile count in case of EDRAM
      // addressing wrapping.
      uint32_t offset;
      uint32_t width_tiles;
      uint32_t height_tiles;
    };
    static constexpr uint32_t kMaxDispatches = 3;
    uint32_t GetDispatches(uint32_t pitch_tiles, uint32_t row_length_used,
                           Dispatch* dispatches_out) const {
      if (!rows) {
        return 0;
      }
      // If the first and / or the last rows have the same X spans as the middle
      // part, merge them with it.
      uint32_t dispatch_count = 0;
      if (rows == 1 || row_first_start) {
        Dispatch& dispatch_first = dispatches_out[dispatch_count++];
        dispatch_first.offset = row_first * pitch_tiles + row_first_start;
        dispatch_first.width_tiles =
            (rows == 1 ? row_last_end : row_length_used) - row_first_start;
        dispatch_first.height_tiles = 1;
        if (rows == 1) {
          return dispatch_count;
        }
      }
      uint32_t mid_row_first = row_first + 1;
      uint32_t mid_rows = rows - 2;
      if (!row_first_start) {
        --mid_row_first;
        ++mid_rows;
      }
      if (row_last_end == row_length_used) {
        ++mid_rows;
      }
      if (mid_rows) {
        Dispatch& dispatch_mid = dispatches_out[dispatch_count++];
        dispatch_mid.offset = mid_row_first * pitch_tiles;
        dispatch_mid.width_tiles = row_length_used;
        dispatch_mid.height_tiles = mid_rows;
      }
      if (row_last_end != row_length_used) {
        Dispatch& dispatch_last = dispatches_out[dispatch_count++];
        dispatch_last.offset = (row_first + rows - 1) * pitch_tiles;
        dispatch_last.width_tiles = row_last_end;
        dispatch_last.height_tiles = 1;
      }
      return dispatch_count;
    }
    uint32_t GetTileCount(uint32_t row_length_used) const {
      if (!rows) {
        return 0;
      }
      if (rows == 1) {
        return row_last_end - row_first_start;
      }
      return (row_length_used - row_first_start) +
             (rows - 2) * row_length_used + row_last_end;
    }
  };

  // Whether a resolve could read the host render targets straight into shared
  // memory, skipping the dump to the EDRAM buffer and the copy back out of it,
  // and if not, what stands in the way.
  enum class DirectResolveEligibility : uint32_t {
    kEligible,
    // The copy converts formats, which the direct shaders don't reproduce.
    kConvertingCopyShader,
    // No render target owns any of the source tiles.
    kNoOwnership,
    // A source render target's tile layout differs from the one the resolve
    // reads EDRAM with, so its bits only line up after the round trip.
    kSourceLayoutMismatch,
    // Part of the source span is owned by no render target - the round trip
    // copies whatever EDRAM already holds there.
    kPartialOwnership,
  };

  virtual uint32_t GetMaxRenderTargetWidth() const = 0;
  virtual uint32_t GetMaxRenderTargetHeight() const = 0;

  // Returns the maximum height of a render target that can be created, taking
  // guest and host limits into account. EDRAM base and 32bpp/64bpp are not
  // taken into account, the same height limit is used for all render targets,
  // so the implementation can freely disable individual render targets and let
  // the other ones use the newly available space without restarting the whole
  // render pass, as long as the bound render targets are tall enough for the
  // draw (on Vulkan, the actually used height is specified in VkFramebuffer).
  uint32_t GetRenderTargetHeight(uint32_t pitch_tiles_at_32bpp,
                                 xenos::MsaaSamples msaa_samples) const;

  virtual RenderTarget* CreateRenderTarget(RenderTargetKey key,
                                           uint32_t height) = 0;
  // Replaces the source with a taller render target with the transfers copied
  // into it, destroying the source once the GPU is done with it. Returns
  // nullptr and keeps the source if failed.
  virtual RenderTarget* GrowRenderTarget(
      RenderTarget* source, uint32_t height,
      const std::vector<Transfer>& transfers) = 0;
  // Whether the implementation still references the render target outside of
  // the common code.
  virtual bool CanReuseRenderTarget(const RenderTarget& render_target) const {
    return true;
  }
  // For the implementation to update what depends on the key of a render
  // target given a new one by ReuseRenderTarget.
  virtual void RenderTargetReused(RenderTarget& render_target,
                                  RenderTargetKey old_key) {}

  virtual void TransferAndClearRenderTargets(
      uint32_t render_target_count, RenderTarget* const* render_targets,
      const std::vector<Transfer>* transfers,
      const uint64_t* clear_values = nullptr,
      const Transfer::Rectangle* clear_rectangle = nullptr) {}
  // Returns whether copies can be recorded now.
  virtual bool BeginStripCopies() { return false; }
  // Whether the strip that the resolve is for will be drawn again.
  bool IsResolvedAgain() const {
    return strip_merge_ && strip_merge_->is_resolved_again();
  }
  // Call before a resolve reads the EDRAM.
  void PrepareStripsToResolve(uint32_t base, uint32_t row_length, uint32_t rows,
                              uint32_t pitch);

  // Whether depth buffer is encoded differently on the host, thus after
  // aliasing naively, precision may be lost - host depth must only be
  // overwritten if the new guest value is different than the current host depth
  // when converted to the guest format (this catches the usual case of
  // overwriting the depth buffer for clearing it mostly). 534507D6 intro
  // cutscene, for example, has a good example of corruption that happens if
  // this is not handled - the upper 1280x384 pixels are rendered in a very
  // "striped" way if the depth precision is lost (if this is made always return
  // false).
  virtual bool IsHostDepthEncodingDifferent(
      xenos::DepthRenderTargetFormat format) const = 0;
  // Whether draws can convert their depth to float24 in the pixel shader, as
  // IsDrawDepthFloat24Converted requests.
  virtual bool IsDepthFloat24ConversionSupported() const = 0;

  void ResetAccumulatedRenderTargets() {
    are_accumulated_render_targets_valid_ = false;
  }
  RenderTarget* const* last_update_accumulated_render_targets() const {
    return last_update_accumulated_render_targets_;
  }

  const std::vector<Transfer>* last_update_transfers() const {
    return last_update_transfers_;
  }

  HostDepthStoreRenderTargetConstant GetHostDepthStoreRenderTargetConstant(
      uint32_t pitch_tiles, bool msaa_2x_supported) const {
    HostDepthStoreRenderTargetConstant constant;
    constant.pitch_tiles = pitch_tiles;
    // 3 bits for each.
    assert_true(draw_resolution_scale_x() <= 7);
    assert_true(draw_resolution_scale_y() <= 7);
    constant.resolution_scale_x = draw_resolution_scale_x();
    constant.resolution_scale_y = draw_resolution_scale_y();
    constant.msaa_2x_supported = uint32_t(msaa_2x_supported);
    return constant;
  }
  void GetHostDepthStoreRectangleInfo(
      const Transfer::Rectangle& transfer_rectangle,
      xenos::MsaaSamples msaa_samples,
      HostDepthStoreRectangleConstant& rectangle_constant_out,
      uint32_t& group_count_x_out, uint32_t& group_count_y_out) const;

  // Returns mappings between ranges within the specified tile rectangle (not
  // render target texture rectangle - textures may have any pitch they need)
  // from ResolveInfo::GetCopyEdramTileSpan and render targets owning them to
  // rectangles_out.
  void GetResolveCopyRectanglesToDump(
      uint32_t base, uint32_t row_length, uint32_t rows, uint32_t pitch,
      std::vector<ResolveCopyDumpRectangle>& rectangles_out) const;

  // True if everything owning the resolve source region is native scale, in
  // which case the resolve can be done at 1x1 into shared memory instead of
  // duplicating pixels into the scaled layout (which ruins linear filtering).
  // Decided from actual ownership rather than resolve dimensions since one
  // range can span both classes.
  bool IsResolveSourceNativeOnly(uint32_t base, uint32_t row_length,
                                 uint32_t rows, uint32_t pitch) const;

  // copy_shader is the one ResolveInfo::GetCopyShader picked for this resolve.
  // Both destination layouts are covered - the caller decides which by what it
  // binds and by EdramDumpShaderKey::native_layout.
  DirectResolveEligibility GetDirectResolveEligibility(
      const draw_util::ResolveInfo& resolve_info,
      draw_util::ResolveCopyShaderIndex copy_shader) const;

  // Sets up the needed render targets and transfers to perform a clear in a
  // resolve operation via a host render target clear. resolve_info is expected
  // to be obtained via draw_util::GetResolveInfo. Returns whether any clears
  // need to be done (false in both empty and error cases).
  // TODO(Triang3l): Try to defer clears until the first draw in the next pass
  // (if it uses one or both render targets being cleared) for tile-based GPUs.
  bool PrepareHostRenderTargetsResolveClear(
      const draw_util::ResolveInfo& resolve_info,
      Transfer::Rectangle& clear_rectangle_out,
      RenderTarget*& depth_render_target_out,
      std::vector<Transfer>& depth_transfers_out,
      RenderTarget*& color_render_target_out,
      std::vector<Transfer>& color_transfers_out);

  // For restoring EDRAM contents from frame traces, obtains or creates a render
  // target at base 0 with of 1280 (only 1 sample and color because copying
  // between MSAA render targets and buffers is not possible in Direct3D 12, and
  // depth may require additional format conversions, not needed really) and
  // transfers ownership of the entire EDRAM to that render target. If a
  // full-EDRAM render target can't be created (for instance, due to size
  // limitations on the host), nullptr is returned.
  RenderTarget* PrepareFullEdram1280xRenderTargetForSnapshotRestoration(
      xenos::ColorRenderTargetFormat color_format);

  // EDRAM snapshot readback, backing InitializeTrace*Downloads. The defaults
  // leave a backend without snapshot support.

  // Transfers every host render target into the implementation's EDRAM buffer,
  // only called on the host render target path.
  virtual void DumpAllRenderTargetsToEdram() {}
  // Allocates the host-visible destination if needed and records a copy of the
  // whole EDRAM buffer into it. Returns whether the copy was recorded.
  virtual bool BeginEdramSnapshotReadback() { return false; }
  // edram_size_bytes of readback data, or nullptr if it can't be mapped. Only
  // valid once the submission holding the copy has completed.
  virtual const void* MapEdramSnapshotReadback() { return nullptr; }
  // Unmaps and releases what BeginEdramSnapshotReadback allocated.
  virtual void EndEdramSnapshotReadback() {}

  // Logs one round of EDRAM ownership transfers.
  void LogTransfers(uint32_t render_target_count,
                    RenderTarget* const* render_targets,
                    const std::vector<Transfer>* render_target_transfers,
                    const Transfer::Rectangle* resolve_clear_rectangle) const;

 private:
  const RegisterFile& register_file_;
  TraceWriter* trace_writer_;
  uint32_t draw_resolution_scale_x_;
  uint32_t draw_resolution_scale_y_;
  uint32_t edram_tile_count_;

  DrawExtentEstimator draw_extent_estimator_;

  struct OwnershipRange {
    uint32_t end_tiles;
    // Render target this range is last used by.
    RenderTargetKey render_target;
    // Host target containing the current depth bits (8:31).
    // Stencil-only color writes leave it current.
    RenderTargetKey depth_bits_target;
    // Last host-side depth render targets that used this range even if it has
    // been used by a different render target since then, only used if the
    // respective format has a different encoding on the host. They are tracked
    // separately, overwritten if the host value converted to the guest format
    // becomes out of sync with the guest value. Even if the host uses float32
    // to emulate both unorm24 and float24 (Vulkan on AMD), the unorm24 and
    // float24 render targets are tracked separately from each other, so
    // switching between unorm24 and float24 for the same depth data (clearing
    // of most render targets is done through unorm24 without a viewport - very
    // common) is not destructive as well (f32tof24(host_f32) == guest_f24 does
    // not imply f32tou24(host_f32) == guest_u24, thus aliasing float24 with
    // unorm24 through the same float32 buffer will drop the precision of the
    // float32 value to that of an unorm24 with a totally wrong value). If the
    // range hasn't been used yet (render_target.IsEmpty() == true), these are
    // empty too.
    RenderTargetKey host_depth_render_target_unorm24;
    RenderTargetKey host_depth_render_target_float24;
    // Whether host_depth_render_target_float24 holds only the guest's
    // precision here, loaded without host depth or written by draws
    // converting to float24.
    bool float24_guest_precision = false;
    EdramContents contents;
    OwnershipRange(uint32_t end_tiles, RenderTargetKey render_target,
                   RenderTargetKey host_depth_render_target_unorm24,
                   RenderTargetKey host_depth_render_target_float24)
        : end_tiles(end_tiles),
          render_target(render_target),
          depth_bits_target(render_target),
          host_depth_render_target_unorm24(host_depth_render_target_unorm24),
          host_depth_render_target_float24(host_depth_render_target_float24) {}
    const RenderTargetKey& GetHostDepthRenderTarget(
        xenos::DepthRenderTargetFormat resource_format) const {
      assert_true(
          resource_format == xenos::DepthRenderTargetFormat::kD24S8 ||
              resource_format == xenos::DepthRenderTargetFormat::kD24FS8,
          "Illegal resource format");
      return resource_format == xenos::DepthRenderTargetFormat::kD24S8
                 ? host_depth_render_target_unorm24
                 : host_depth_render_target_float24;
    }
    RenderTargetKey& GetHostDepthRenderTarget(
        xenos::DepthRenderTargetFormat resource_format) {
      return const_cast<RenderTargetKey&>(
          const_cast<const OwnershipRange*>(this)->GetHostDepthRenderTarget(
              resource_format));
    }
    void ReplaceOwner(RenderTargetKey key, RenderTargetKey new_key) {
      for (RenderTargetKey* owner : {&render_target, &depth_bits_target,
                                     &host_depth_render_target_unorm24,
                                     &host_depth_render_target_float24}) {
        if (*owner == key) {
          *owner = new_key;
        }
      }
    }
    bool Uses(RenderTargetKey key) const {
      return render_target == key || depth_bits_target == key ||
             host_depth_render_target_unorm24 == key ||
             host_depth_render_target_float24 == key;
    }
    bool IsOwnedBy(RenderTargetKey key,
                   bool host_depth_encoding_different) const {
      if (render_target != key) {
        // Last time used for something else. If it's a depth render target with
        // different host depth encoding, might have been overwritten by color,
        // or by a depth render target of a different format.
        return false;
      }
      if (host_depth_encoding_different && !key.is_depth &&
          GetHostDepthRenderTarget(key.GetDepthFormat()) != key) {
        // Depth encoding is the same, but different addressing is needed.
        return false;
      }
      return true;
    }
    bool AreOwnersSame(const OwnershipRange& other_range) const {
      return render_target == other_range.render_target &&
             depth_bits_target == other_range.depth_bits_target &&
             host_depth_render_target_unorm24 ==
                 other_range.host_depth_render_target_unorm24 &&
             host_depth_render_target_float24 ==
                 other_range.host_depth_render_target_float24 &&
             float24_guest_precision == other_range.float24_guest_precision &&
             contents == other_range.contents;
    }
  };

  xenos::ColorRenderTargetFormat GetColorResourceFormat(
      xenos::ColorRenderTargetFormat format) const {
    if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA &&
        !IsGammaFormatHostStorageSeparate()) {
      return xenos::ColorRenderTargetFormat::k_8_8_8_8;
    }
    return xenos::GetStorageColorFormat(format);
  }

  RenderTarget* GetOrCreateRenderTarget(RenderTargetKey key,
                                        uint32_t minimum_height);
  // Some titles place the same surfaces at changing EDRAM bases, so rather than
  // creating a render target per base, gives the key to the least recently used
  // render target of the same host width and format, at least minimum_height
  // tall, that holds no EDRAM data and hasn't been used in the last few frames.
  // Returns nullptr if there's none.
  RenderTarget* ReuseRenderTarget(RenderTargetKey key, uint32_t minimum_height);

  struct StripImage {
    RenderTarget* render_target = nullptr;
    uint32_t strip_height = 0;
    // Without the rows that a smaller last strip doesn't have.
    uint32_t height = 0;
    bool is_in_pass = false;
    // All strips draw the same there, so the EDRAM render target is used.
    bool is_same_for_all = false;
    // What the later strips start with isn't known yet.
    bool is_start_unknown = false;
    // Values of the strips to clear before the next use, in its render pass.
    std::map<uint32_t, uint32_t> clears;

    EdramContents GetContents(uint32_t strip) const {
      auto it = clears.find(strip);
      return it != clears.end() ? EdramContents::Cleared(it->second)
                                : EdramContents::Written();
    }
  };
  struct StripLayout {
    std::vector<StripMerge::Rectangle> strips;
    // Of the biggest strip.
    uint32_t strip_width = 0;
    uint32_t strip_height = 0;
    uint32_t width = 0;
    // If all strips were as high as the biggest, and as they are.
    uint32_t height = 0;
    uint32_t frame_height = 0;
    std::unordered_map<RenderTargetKey, StripImage, RenderTargetKey::Hasher>
        images;
    // By strip. What the later ones start with is from the last pass. That of
    // the selected strip is in ownership_ranges_.
    std::vector<std::map<uint32_t, OwnershipRange>> ownership_ranges;
    std::vector<
        std::array<std::vector<Transfer>, 1 + xenos::kMaxColorRenderTargets>>
        transfers;
  };
  struct StripClear {
    uint32_t strip;
    StripImage* images[2];
    uint64_t values[2];
    Transfer::Rectangle rectangle;
    // The clear can wait for the next use of the images.
    bool is_whole_strip;
    bool operator==(const StripClear& other) const = default;
  };

  uint32_t GetSurfacePitch() const;
  bool HasStrips(RenderTargetKey key) const;
  // The rows of the strip that aren't shared with the next one. The first has
  // all of its rows if the later ones are drawn again.
  uint32_t GetOwnRows(const StripImage& image, uint32_t strip) const;
  // The first tiles of the strip that are among those of the first strip.
  uint32_t GetOverlapTiles(RenderTargetKey key, const StripImage& image,
                           uint32_t strip) const;
  // None if the strips aren't side by side. The key is that of the surface.
  Transfer::Strip GetStrip(RenderTargetKey key, uint32_t strip,
                           bool is_in_dest) const;
  // Tiles are counted from the base of each render target here.
  void AddTransfers(RenderTargetKey dest, uint32_t dest_start,
                    RenderTarget& source, uint32_t source_start,
                    uint32_t length_tiles, EdramContents contents,
                    const Transfer::Strip& strip,
                    std::vector<Transfer>& transfers) const;
  // Between tiles of the render target and those of the strip in the image,
  // from the image if is_load.
  void AddStripCopy(RenderTarget& render_target, const StripImage& image,
                    uint32_t strip, bool is_load, uint32_t start_tiles,
                    uint32_t end_tiles, EdramContents contents,
                    std::vector<Transfer>& transfers) const;
  // Adds the parts of the transfers to the tiles.
  static void AddOverlaps(const std::vector<Transfer>& transfers,
                          uint32_t start_tiles, uint32_t end_tiles,
                          std::vector<Transfer>& overlaps);
  // For one render target.
  void TransferTo(RenderTarget& render_target, std::vector<Transfer> transfers);
  void LoadStrip(RenderTarget& render_target, StripImage& image, uint32_t strip,
                 bool is_delayed = false);
  // Makes the strip image own what the EDRAM render target does, to copy it
  // only when needed. Returns false if that owns more than the copy has.
  bool DelayLoad(RenderTargetKey key, RenderTargetKey image_key,
                 std::vector<Transfer>& transfers);
  // Does the delayed copy from the image, for what isn't replaced yet.
  void DoDelayedLoad(RenderTargetKey image_key);
  // For the EDRAM render target.
  void DoDelayedLoadsTo(RenderTargetKey key);
  void DoAllDelayedLoads();
  // Finds where in the images the sources of new transfers are.
  void FindDelayedLoads(std::vector<Transfer>& transfers);
  void ResolveFromStripImages(
      std::vector<ResolveCopyDumpRectangle>& rectangles) const;
  // Moves the rectangle to the strip in the image, without the rows shared with
  // the next strip. Returns false if nothing is left.
  bool MoveClearToStrip(const StripImage& image, uint32_t strip,
                        Transfer::Rectangle& rectangle) const;
  // ChangeOwnership and SetEdramContents for the other strips of the draw. The
  // transfers are added for the render target at the index.
  void ChangeStripOwnership(RenderTargetKey key,
                            uint32_t start_tiles_base_relative,
                            uint32_t length_tiles, bool is_merged,
                            uint32_t render_target_index,
                            bool keep_depth_bits = false);
  // Returns the EDRAM render target if it has the depth of all strips.
  RenderTarget* GetDepthOfFrame(RenderTargetKey key);
  StripImage* GetStripImage(RenderTargetKey key, uint32_t strip_height,
                            bool& is_new_out);
  // Whether the image has the contents of the strip. Later strips start with
  // what the pass before left there.
  bool HasStripImage(RenderTargetKey key, uint32_t strip) const;
  // Whether a later strip starts with what no strip has drawn. Games normally
  // clear or replace that.
  bool IsStartUnused(const Transfer& transfer, uint32_t strip) const;
  // Replaces the source with its strip image if it has one, and finds where in
  // it the tiles of a strip in the destination are, and how many it has.
  bool FindInStripImage(RenderTargetKey dest, uint32_t strip,
                        uint32_t start_tiles, uint32_t& length_tiles,
                        RenderTarget*& source, uint32_t& image_start_out) const;
  // Gets the transfers of all strips to the image instead of the EDRAM render
  // target, and the bits of the strips replaced by them, completely or not.
  // Returns false if the layouts differ.
  bool GetStripImageTransfers(RenderTarget& render_target,
                              const StripImage& image,
                              uint32_t render_target_index,
                              std::vector<Transfer>& transfers_out,
                              uint32_t& replaced_strips_out,
                              uint32_t& partial_strips_out) const;
  // Replaces the render targets with their strip images and does the transfers.
  bool MergeStrips(uint32_t strip_height, uint32_t render_target_count,
                   RenderTarget** render_targets,
                   std::vector<Transfer>* transfers);
  void UseForAllStrips(uint32_t render_target_count,
                       RenderTarget* const* render_targets,
                       const std::vector<Transfer>& transfers);
  // The clear is done in ClearStrips.
  void PrepareStripResolveClear(const draw_util::ResolveInfo& resolve_info,
                                Transfer::Rectangle clear_rectangle,
                                RenderTarget** render_targets,
                                std::vector<Transfer>* transfers);

  bool IsHostDepthCurrent(RenderTargetKey depth_target,
                          uint32_t start_tiles_base_relative,
                          uint32_t length_tiles) const;
  // Whether every range in the extent has float24_guest_precision.
  bool IsFloat24GuestPrecision(RenderTargetKey depth_target,
                               uint32_t start_tiles_base_relative,
                               uint32_t length_tiles) const;
  // Sets float24_guest_precision in the extent, with a cutout only in the
  // parts of ranges it covers entirely.
  void SetFloat24GuestPrecision(RenderTargetKey depth_target,
                                uint32_t start_tiles_base_relative,
                                uint32_t length_tiles, bool value,
                                const Transfer::Rectangle* cutout = nullptr);
  // Sets the EDRAM contents in the extent, or only where the cutout covers it.
  // A range that the cutout covers only partly keeps the cleared value where
  // it had the same, or the stencil of it where it had the initial stencil or
  // the same. With stencil_kept, contents, which must be Written(), are only
  // of the bits above the stencil, and the stencil bits keep what they had.
  void SetEdramContents(RenderTargetKey key, uint32_t start_tiles_base_relative,
                        uint32_t length_tiles, EdramContents contents,
                        const Transfer::Rectangle* cutout = nullptr,
                        bool stencil_kept = false);
  // Updates ownership_ranges_, adds the transfers needed for the ownership
  // change to transfers_append_out if it's not null. If keep_depth_bits is true
  // the existing depth bits target is preserved.
  void ChangeOwnership(
      RenderTargetKey dest, uint32_t start_tiles_base_relative,
      uint32_t length_tiles, std::vector<Transfer>* transfers_append_out,
      const Transfer::Rectangle* resolve_clear_cutout = nullptr,
      bool keep_depth_bits = false);
  // Calls the function with the key of every render target owning an EDRAM
  // range, holding the only copy of its tiles, possibly repeatedly for one.
  template <typename Function>
  void ForEachEdramOwner(Function function) const {
    for (const auto& ownership_range_pair : ownership_ranges_) {
      const OwnershipRange& range = ownership_range_pair.second;
      for (RenderTargetKey owner :
           {range.render_target, range.depth_bits_target,
            range.host_depth_render_target_unorm24,
            range.host_depth_render_target_float24}) {
        if (!owner.IsEmpty()) {
          function(owner);
        }
      }
    }
    for (const auto& load_pair : delayed_loads_) {
      function(load_pair.second.key);
    }
  }

  // If failed to create, may contain nullptr to prevent attempting to create a
  // render target twice.
  std::unordered_map<RenderTargetKey, RenderTarget*, RenderTargetKey::Hasher>
      render_targets_;

  // Render targets used fewer frames ago aren't reused, so surfaces alternating
  // between EDRAM bases every frame keep a render target for each, and one
  // update or resolve clear doesn't reuse a render target it has already got.
  static constexpr uint64_t kRenderTargetReuseUnusedFrames = 4;
  uint64_t render_target_use_frame_ = 0;
  // Keys of the render targets owning EDRAM ranges, gathered for reuse.
  std::vector<RenderTargetKey> reuse_owners_;
  // Temporary storage for GetOrCreateRenderTarget.
  std::vector<Transfer> grow_transfers_;

  // Map of host render targets currently containing the most up-to-date version
  // of the tile. Has no gaps, unused parts are represented by empty render
  // target keys.
  // TODO(Triang3l): Pool allocator (or a custom red-black tree with one even),
  // since standard containers use dynamic allocation for elements, though
  // changes to this throughout a frame are pretty rare.
  std::map<uint32_t, OwnershipRange> ownership_ranges_;
  StripMerge* strip_merge_ = nullptr;
  std::vector<StripLayout> strip_layouts_;
  struct DelayedLoad {
    RenderTargetKey key;
    std::vector<Transfer> transfers;
  };
  // By the key of the strip image, which owns the ranges until then.
  std::unordered_map<RenderTargetKey, DelayedLoad, RenderTargetKey::Hasher>
      delayed_loads_;
  // Null when not merging.
  StripLayout* strip_layout_ = nullptr;
  uint32_t selected_strip_ = 0;
  std::vector<StripClear> strip_clears_;
  // Those of the strip before the last, for the last one.
  std::vector<StripClear> last_strip_clears_;

  // Tiles with the window offset kept in the viewport, the offset with the
  // surface pitch and MSAA, with the last frame a draw was at them.
  struct WindowOffsetKeptInViewport {
    uint32_t window_offset;
    uint32_t surface_pitch;
    xenos::MsaaSamples msaa_samples;
    uint64_t frame;
  };
  std::vector<WindowOffsetKeptInViewport> window_offsets_kept_in_viewport_;

  // Render targets actually used by the draw call with the last successful
  // update. 0 is depth, color starting from 1, nullptr if not bound.
  RenderTarget*
      last_update_used_render_targets_[1 + xenos::kMaxColorRenderTargets] = {};
  // Bit (pitch_tiles_at_32bpp * 3 + MSAA samples log2) of the pitch classes
  // LearnNativePitchClass keeps native, per reason.
  uint64_t native_pitch_classes_learned_[size_t(NativePitchClassReason::kCount)]
                                        [(256 * 3 + 63) / 64] = {};
  // draw_resolution_scale_learn_downsamples as of the last update.
  bool learn_downsamples_ = true;
  // Pitch class (pitch_tiles_at_32bpp * 3 + MSAA samples log2) to learn at the
  // next update, or UINT32_MAX.
  uint32_t pitch_class_to_learn_ = UINT32_MAX;
  // The widest surface pitch in pixels drawn with color writes.
  uint32_t widest_color_surface_pitch_ = 0;
  // Records the render target the last update draws into (the first bound
  // color one, else depth) as drawn in `frame` and returns whether it was also
  // drawn in one of the kDrawTargetRecurringFrames frames before. That tells a
  // pass redrawn every frame from a one-off render to a texture. True with no
  // render target, as nothing is kept then.
  static constexpr uint64_t kDrawTargetRecurringFrames = 4;
  bool TrackLastUpdateDrawTarget(uint64_t frame);
  // Whether the last update's render target was resolved to a new texture
  // within kDrawTargetRecurringFrames, as one-off renders sharing a render
  // target in successive frames are (584D07D1 item pictures).
  bool IsLastUpdateDrawTargetResolvedToNewTexture(uint64_t frame) const;
  // Whether the last update's render target is at most
  // kDrawTargetSmallPitchTiles wide (160 pixels without MSAA). That's generated
  // data like impostors or lookup tables, often kept past the frame even when
  // redrawn every frame (4541094A's tree impostors).
  static constexpr uint32_t kDrawTargetSmallPitchTiles = 2;
  bool IsLastUpdateDrawTargetSmall() const {
    return !last_update_draw_target_.IsEmpty() &&
           last_update_draw_target_.pitch_tiles_at_32bpp <=
               kDrawTargetSmallPitchTiles;
  }
  // See TrackLastUpdateDrawTarget.
  RenderTargetKey last_update_draw_target_;
  // See IsDrawDepthFloat24Converted.
  bool last_update_depth_float24_converted_ = false;
  // The latest frame each render target was drawn in, and the one before it,
  // 0 for never.
  std::unordered_map<RenderTargetKey, std::pair<uint64_t, uint64_t>,
                     RenderTargetKey::Hasher>
      draw_target_last_frames_;
  // The latest frame each render target was resolved to a new texture in.
  std::unordered_map<RenderTargetKey, uint64_t, RenderTargetKey::Hasher>
      draw_target_new_texture_frames_;
  // The latest frame each address was resolved to in.
  std::unordered_map<uint32_t, uint64_t> resolve_address_last_frames_;
  // Render targets used by the draw call with the last successful update or
  // previous updates, unless a different or a totally new one was bound (or
  // surface info was changed), to avoid unneeded render target switching (which
  // is especially undesirable on tile-based GPUs) in the implementation if
  // simply disabling depth / stencil test or color writes and then re-enabling
  // (58410954 does this often with color). Must also be used to determine
  // whether it's safe to enable depth / stencil or writing to a specific color
  // render target in the pipeline for this draw call.
  RenderTarget* last_update_accumulated_render_targets_
      [1 + xenos::kMaxColorRenderTargets] = {};
  // If false, the next update must copy last_update_used_render_targets_ to
  // last_update_accumulated_render_targets_ - it's not beneficial or even
  // incorrect to keep the previously bound render targets.
  bool are_accumulated_render_targets_valid_ = false;
  // After an update (for simplicity, even an unsuccessful update invalidates
  // this), contains needed ownership transfer sources for each of the current
  // render targets. They are reordered so for one source, all transfers are
  // consecutive in the array.
  std::vector<Transfer>
      last_update_transfers_[1 + xenos::kMaxColorRenderTargets];
};

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_RENDER_TARGET_CACHE_H_
