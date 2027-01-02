/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_METAL_METAL_RENDER_TARGET_CACHE_H_
#define XENIA_GPU_METAL_METAL_RENDER_TARGET_CACHE_H_

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "xenia/gpu/edram_dump_shader.h"
#include "xenia/gpu/edram_transfer_shader.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/render_target_cache.h"
#include "xenia/gpu/trace_writer.h"
#include "xenia/gpu/xenos.h"
#include "xenia/memory.h"

#include "third_party/metal-cpp/Metal/Metal.hpp"

namespace xe {
namespace gpu {
namespace metal {

class MetalCommandProcessor;

class MetalRenderTargetCache final : public gpu::RenderTargetCache {
 public:
  // Metal-specific render target - defined inside cache class to access
  // protected RenderTarget
  class MetalRenderTarget final : public RenderTarget {
   public:
    ~MetalRenderTarget() override;

    MTL::Texture* texture() const { return texture_; }
    MTL::Texture* draw_texture() const {
      return draw_texture_ ? draw_texture_ : texture_;
    }
    MTL::Texture* transfer_texture() const {
      return transfer_texture_ ? transfer_texture_ : texture_;
    }
    MTL::Texture* stencil_view() const { return stencil_view_; }
    void SetStencilView(MTL::Texture* view) { stencil_view_ = view; }

    void SetTemporarySortIndex(uint32_t index) {
      temporary_sort_index_ = index;
    }
    uint32_t temporary_sort_index() const { return temporary_sort_index_; }

    void SetTexture(MTL::Texture* texture) {
      if (texture_ != texture) {
        if (stencil_view_) {
          stencil_view_->release();
          stencil_view_ = nullptr;
        }
        texture_ = texture;
      }
    }
    void SetDrawTexture(MTL::Texture* texture) { draw_texture_ = texture; }
    void SetTransferTexture(MTL::Texture* texture) {
      transfer_texture_ = texture;
    }
    bool needs_initial_clear() const { return needs_initial_clear_; }
    void SetNeedsInitialClear(bool needs_initial_clear) {
      needs_initial_clear_ = needs_initial_clear;
    }

    // Public constructor for creating render targets
    MetalRenderTarget(RenderTargetKey key, uint32_t height)
        : RenderTarget(key, height) {}

   private:
    MTL::Texture* texture_ = nullptr;
    MTL::Texture* draw_texture_ = nullptr;
    MTL::Texture* transfer_texture_ = nullptr;
    MTL::Texture* stencil_view_ = nullptr;
    uint32_t temporary_sort_index_ = UINT32_MAX;
    bool needs_initial_clear_ = true;
  };

 public:
  MetalRenderTargetCache(const RegisterFile& register_file,
                         const Memory& memory, TraceWriter* trace_writer,
                         uint32_t draw_resolution_scale_x,
                         uint32_t draw_resolution_scale_y,
                         MetalCommandProcessor& command_processor);
  ~MetalRenderTargetCache() override;

  bool Initialize();
  void Shutdown(bool from_destructor = false);

  // Fixed-point render targets (k_16_16 / k_16_16_16_16) are backed by *_SNORM
  // formats in the host render targets path, which are -1...1 rather than the
  // Xbox 360's -32...32 range. When this is true, resolve/copy must compensate
  // to match the guest packing expectations.
  bool IsFixedRG16TruncatedToMinus1To1() const {
    return !cvars::snorm16_render_target_full_range;
  }
  bool IsFixedRGBA16TruncatedToMinus1To1() const {
    return !cvars::snorm16_render_target_full_range;
  }

  // Whether 2x MSAA is supported on this device.
  bool msaa_2x_supported() const { return msaa_2x_supported_; }

  // Whether gamma render targets use UNORM16 storage (separate from sRGB).
  // When true, gamma correction is done in shaders rather than via sRGB format.
  bool gamma_render_target_as_unorm16() const {
    return gamma_render_target_as_unorm16_;
  }

  bool IsGammaFormatHostStorageSeparate() const override;

  void ClearCache() override;
  void BeginFrame() override;

  bool Update(bool is_rasterization_done,
              reg::RB_DEPTHCONTROL normalized_depth_control,
              uint32_t normalized_color_mask,
              uint32_t color_targets_written_on_every_path,
              const Shader& vertex_shader,
              int32_t window_offset_tiles) override;

  // Metal-specific methods
  // render_encoder_pending tells whether a render encoder is still to be
  // created from the result - load actions only take effect for one, and an
  // encoder already recording holds the attachments in tile memory instead.
  MTL::RenderPassDescriptor* GetRenderPassDescriptor(
      uint32_t expected_sample_count, bool render_encoder_pending);

  bool IsRenderPassDescriptorDirty() const {
    return render_pass_descriptor_dirty_;
  }

  // Get current render targets for capture
  MTL::Texture* GetColorTarget(uint32_t index) const;
  MTL::Texture* GetDepthTarget() const;
  MTL::Texture* GetDummyColorTarget() const;
  MetalRenderTarget* GetColorRenderTarget(uint32_t index) const;
  // Get current render targets for pipeline attachment formats.
  MTL::Texture* GetColorTargetForDraw(uint32_t index) const;
  MTL::Texture* GetDepthTargetForDraw() const;
  MTL::Texture* GetDummyColorTargetForDraw() const;

  // Get the last REAL (non-dummy) render targets for capture
  MTL::Texture* GetLastRealColorTarget(uint32_t index) const;
  MTL::Texture* GetLastRealDepthTarget() const;

  // Look up a render target texture by key for debug/trace viewer use.
  MTL::Texture* GetRenderTargetTexture(RenderTargetKey key) const;
  // Look up a color render target texture by key components for the trace
  // viewer without exposing RenderTargetKey.
  MTL::Texture* GetColorRenderTargetTexture(
      uint32_t pitch, xenos::MsaaSamples samples, uint32_t base,
      xenos::ColorRenderTargetFormat format) const;

  // Restore EDRAM contents from snapshot (for trace playback).
  void RestoreEdramSnapshot(const void* snapshot, size_t size_bytes);

  MTL::Buffer* GetEdramBuffer() const { return edram_buffer_; }

  // Resolve (copy) render targets to shared memory
  bool Resolve(Memory& memory, uint32_t& written_address,
               uint32_t& written_length,
               MTL::CommandBuffer* command_buffer = nullptr);

  // Render encoder state the transfer draws overwrite when they are encoded
  // into the guest's own render pass.
  using DrawPassTransferEncoderMutationMask = uint32_t;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationNone = 0;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationPipeline = 1u << 0;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationDepthStencil = 1u << 1;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationStencilReference = 1u << 2;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationViewport = 1u << 3;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationScissor = 1u << 4;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationRasterizer = 1u << 5;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationVertexSlot0 = 1u << 6;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationVertexSlot1 = 1u << 7;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationFragmentSlot0 = 1u << 8;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationFragmentSlot1 = 1u << 9;
  static constexpr DrawPassTransferEncoderMutationMask
      kDrawPassTransferEncoderMutationFragmentTextures = 1u << 10;

  bool HasPendingDrawPassTransfers() const {
    return pending_draw_pass_transfer_mask_ != 0;
  }
  // Whether the queue can be encoded into a pass with this descriptor, checked
  // before the encoder exists so a rejected queue can still be run standalone.
  bool PreflightPendingDrawPassTransfers(
      MTL::RenderPassDescriptor* pass_descriptor);
  // Encodes the queued transfers as draws at the head of the guest's pass.
  // Failure leaves the queue intact for FlushPendingDrawPassTransfers;
  // mutations_out describes what was already encoded either way.
  bool EncodePendingDrawPassTransfers(
      MTL::RenderCommandEncoder* encoder,
      MTL::RenderPassDescriptor* pass_descriptor,
      DrawPassTransferEncoderMutationMask* mutations_out);
  // Runs the queued transfers in standalone passes instead. Every path that
  // abandons the queue has to come through here - ownership is already marked
  // transferred, so dropping it corrupts the destination.
  bool FlushPendingDrawPassTransfers();

 protected:
  // Virtual methods from RenderTargetCache
  uint32_t GetMaxRenderTargetWidth() const override;
  uint32_t GetMaxRenderTargetHeight() const override;

  RenderTarget* CreateRenderTarget(RenderTargetKey key,
                                   uint32_t height) override;
  RenderTarget* GrowRenderTarget(
      RenderTarget* source, uint32_t height,
      const std::vector<Transfer>& transfers) override;
  bool CanReuseRenderTarget(const RenderTarget& render_target) const override;
  void RenderTargetReused(RenderTarget& render_target,
                          RenderTargetKey old_key) override;

  bool BeginStripCopies() override;
  void TransferAndClearRenderTargets(
      uint32_t render_target_count, RenderTarget* const* render_targets,
      const std::vector<Transfer>* transfers, const uint64_t* clear_values,
      const Transfer::Rectangle* clear_rectangle) override {
    PerformTransfersAndResolveClears(render_target_count, render_targets,
                                     transfers, clear_values, clear_rectangle);
  }

  bool IsHostDepthEncodingDifferent(
      xenos::DepthRenderTargetFormat format) const override;
  // The pixel shaders don't convert the depth to float24.
  bool IsDepthFloat24ConversionSupported() const override { return false; }

 private:
  void RecordRenderTargetViewCreated();

  MTL::Library* GetOrCreateEdramLoadLibrary(bool msaa);
  MTL::RenderPipelineState* GetOrCreateEdramLoadPipeline(
      MTL::PixelFormat dest_format, uint32_t sample_count);

  MetalCommandProcessor& command_processor_;
  TraceWriter* trace_writer_;

  std::atomic<uint64_t> render_target_views_created_{0};

  // Metal device reference
  MTL::Device* device_ = nullptr;
  bool gamma_render_target_as_srgb_ = false;
  bool gamma_render_target_as_unorm16_ = false;

  // EDRAM buffer (10MB embedded DRAM)
  MTL::Buffer* edram_buffer_ = nullptr;
  MTL::Buffer* edram_snapshot_download_buffer_ = nullptr;

  // EDRAM compute shaders for tile operations
  MTL::ComputePipelineState* edram_load_pipeline_ = nullptr;   // Tiled → Linear
  MTL::ComputePipelineState* edram_store_pipeline_ = nullptr;  // Linear → Tiled
  std::unordered_map<uint64_t, MTL::RenderPipelineState*> edram_load_pipelines_;
  MTL::Library* edram_load_library_ = nullptr;
  MTL::Library* edram_load_library_msaa_ = nullptr;

  // EDRAM dump compute shaders for host render target -> EDRAM copies, built
  // on demand from the shared SPIR-V emitter through spirv2air.
  std::unordered_map<EdramDumpShaderKey, MTL::ComputePipelineState*,
                     EdramDumpShaderKey::Hasher>
      dump_pipelines_;

  // Resolve compute shaders (Metal XeSL → MSL metallib)
  MTL::ComputePipelineState* resolve_full_8bpp_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_full_16bpp_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_full_32bpp_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_full_64bpp_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_full_128bpp_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_fast_32bpp_1x2xmsaa_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_fast_32bpp_4xmsaa_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_fast_64bpp_1x2xmsaa_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_fast_64bpp_4xmsaa_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_full_8bpp_scaled_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_full_16bpp_scaled_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_full_32bpp_scaled_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_full_64bpp_scaled_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_full_128bpp_scaled_pipeline_ = nullptr;
  MTL::ComputePipelineState* resolve_fast_32bpp_1x2xmsaa_scaled_pipeline_ =
      nullptr;
  MTL::ComputePipelineState* resolve_fast_32bpp_4xmsaa_scaled_pipeline_ =
      nullptr;
  MTL::ComputePipelineState* resolve_fast_64bpp_1x2xmsaa_scaled_pipeline_ =
      nullptr;
  MTL::ComputePipelineState* resolve_fast_64bpp_4xmsaa_scaled_pipeline_ =
      nullptr;

  // Host depth store compute shaders (1x/2x/4x MSAA).
  MTL::ComputePipelineState* host_depth_store_pipelines_[3] = {};

  // Transfer shaders (host RT ownership transfers).

  using TransferColorAttachmentFormats =
      std::array<MTL::PixelFormat, xenos::kMaxColorRenderTargets>;

  // A pipeline is only usable in a pass whose attachment formats it was built
  // against, so the whole set is part of its identity. Color attachments other
  // than the destination get an empty write mask.
  struct TransferPipelineKey {
    EdramTransferShaderKey shader_key;
    uint32_t color_attachment_index = 0;
    uint32_t native_stencil_output = 0;
    TransferColorAttachmentFormats color_attachment_formats = {};
    MTL::PixelFormat depth_attachment_format = MTL::PixelFormatInvalid;
    MTL::PixelFormat stencil_attachment_format = MTL::PixelFormatInvalid;

    bool operator==(const TransferPipelineKey& other) const = default;

    struct Hasher {
      size_t operator()(const TransferPipelineKey& key) const {
        auto combine = [](size_t seed, size_t value) {
          return seed ^ (value + 0x9E3779B9 + (seed << 6) + (seed >> 2));
        };
        size_t h = EdramTransferShaderKey::Hasher()(key.shader_key);
        h = combine(h, key.color_attachment_index);
        h = combine(h, key.native_stencil_output);
        h = combine(h, size_t(key.depth_attachment_format));
        h = combine(h, size_t(key.stencil_attachment_format));
        for (MTL::PixelFormat color_format : key.color_attachment_formats) {
          h = combine(h, size_t(color_format));
        }
        return h;
      }
    };
  };

  struct TransferClearPipelineKey {
    uint32_t color_attachment_index = 0;
    uint32_t sample_count = 1;
    uint32_t dest_is_uint = 0;
    uint32_t is_depth = 0;
    TransferColorAttachmentFormats color_attachment_formats = {};
    MTL::PixelFormat depth_attachment_format = MTL::PixelFormatInvalid;
    MTL::PixelFormat stencil_attachment_format = MTL::PixelFormatInvalid;

    bool operator==(const TransferClearPipelineKey& other) const = default;

    struct Hasher {
      size_t operator()(const TransferClearPipelineKey& key) const {
        auto combine = [](size_t seed, size_t value) {
          return seed ^ (value + 0x9E3779B9 + (seed << 6) + (seed >> 2));
        };
        size_t h = key.color_attachment_index;
        h = combine(h, key.sample_count);
        h = combine(h, key.dest_is_uint);
        h = combine(h, key.is_depth);
        h = combine(h, size_t(key.depth_attachment_format));
        h = combine(h, size_t(key.stencil_attachment_format));
        for (MTL::PixelFormat color_format : key.color_attachment_formats) {
          h = combine(h, size_t(color_format));
        }
        return h;
      }
    };
  };

  struct TransferAttachmentFormats {
    TransferColorAttachmentFormats color_attachment_formats = {};
    MTL::PixelFormat depth_attachment_format = MTL::PixelFormatInvalid;
    MTL::PixelFormat stencil_attachment_format = MTL::PixelFormatInvalid;
  };

  struct TransferRectanglePlan {
    uint32_t transfer_index = 0;
    std::array<Transfer::Rectangle, Transfer::kMaxRectanglesWithCutout>
        rectangles = {};
    uint32_t rectangle_count = 0;
  };

  struct TransferInvocation {
    Transfer transfer;
    EdramTransferShaderKey shader_key;
    TransferInvocation(const Transfer& transfer,
                       const EdramTransferShaderKey& shader_key)
        : transfer(transfer), shader_key(shader_key) {}
    bool operator<(const TransferInvocation& other) const {
      if (shader_key != other.shader_key) {
        return shader_key < other.shader_key;
      }
      assert_not_null(transfer.source);
      assert_not_null(other.transfer.source);
      uint32_t source_index =
          static_cast<const MetalRenderTarget*>(transfer.source)
              ->temporary_sort_index();
      uint32_t other_source_index =
          static_cast<const MetalRenderTarget*>(other.transfer.source)
              ->temporary_sort_index();
      if (source_index != other_source_index) {
        return source_index < other_source_index;
      }
      return transfer.start_tiles < other.transfer.start_tiles;
    }
    bool CanBeMergedIntoOneDraw(const TransferInvocation& other) const {
      return shader_key == other.shader_key &&
             transfer.AreSourcesSame(other.transfer);
    }
  };

  std::unordered_map<TransferPipelineKey, MTL::RenderPipelineState*,
                     TransferPipelineKey::Hasher>
      transfer_pipelines_;
  // The fragment half comes from the shared SPIR-V emitter through spirv2air.
  // A key that failed is kept as null so it is not retried on every transfer.
  std::unordered_map<EdramTransferShaderKey, MTL::Function*,
                     EdramTransferShaderKey::Hasher>
      transfer_fragment_functions_;
  std::vector<TransferInvocation> transfer_invocations_;
  MTL::Library* transfer_library_ = nullptr;
  MTL::Function* transfer_rect_vertex_function_ = nullptr;
  std::unordered_map<TransferClearPipelineKey, MTL::RenderPipelineState*,
                     TransferClearPipelineKey::Hasher>
      transfer_clear_pipelines_;
  static constexpr uint32_t kTransferInstanceBufferCount = 3;
  std::array<MTL::Buffer*, kTransferInstanceBufferCount>
      transfer_instance_buffers_ = {};
  std::array<size_t, kTransferInstanceBufferCount>
      transfer_instance_buffer_sizes_ = {};
  std::array<std::vector<MTL::Buffer*>, kTransferInstanceBufferCount>
      transfer_instance_retired_buffers_ = {};
  uint64_t transfer_instance_buffer_frame_id_ = 0;
  size_t transfer_instance_buffer_offset_ = 0;
  MTL::DepthStencilState* transfer_depth_state_ = nullptr;
  MTL::DepthStencilState* transfer_depth_stencil_output_state_ = nullptr;
  MTL::DepthStencilState* transfer_depth_state_none_ = nullptr;
  MTL::DepthStencilState* transfer_depth_clear_state_ = nullptr;
  MTL::DepthStencilState* transfer_stencil_clear_state_ = nullptr;
  MTL::DepthStencilState* transfer_stencil_bit_states_[8] = {};
  bool native_stencil_output_probed_ = false;
  MTL::Buffer* transfer_dummy_buffer_ = nullptr;
  MTL::Texture* transfer_dummy_color_float_[3] = {};
  MTL::Texture* transfer_dummy_color_uint_[3] = {};
  MTL::Texture* transfer_dummy_depth_[3] = {};
  MTL::Texture* transfer_dummy_stencil_[3] = {};
  bool msaa_2x_supported_ = true;

  // Current render targets - updated by base class Update() call

  MetalRenderTarget* current_color_targets_[4] = {};
  MetalRenderTarget* current_depth_target_ = nullptr;

  // Ownership transfers deferred to the head of the guest's own render pass,
  // indexed like the base class's accumulated targets (0 depth, 1..4 color).
  std::array<std::vector<Transfer>, 1 + xenos::kMaxColorRenderTargets>
      pending_draw_pass_transfers_;
  std::array<RenderTarget*, 1 + xenos::kMaxColorRenderTargets>
      pending_draw_pass_render_targets_ = {};
  uint32_t pending_draw_pass_transfer_mask_ = 0;
  uint32_t pending_draw_pass_full_overwrite_mask_ = 0;
  // Subset of the above that the current render pass descriptor was built with
  // a DontCare load action for.
  uint32_t pending_draw_pass_load_dontcare_mask_ = 0;

  // Track the last REAL (non-dummy) render targets for capture
  MetalRenderTarget* last_real_color_targets_[4] = {};
  MetalRenderTarget* last_real_depth_target_ = nullptr;

  // Track all created render targets so we can find them
  std::unordered_map<uint32_t, MetalRenderTarget*> render_target_map_;

  // Render pass descriptor cache
  MTL::RenderPassDescriptor* cached_render_pass_descriptor_ = nullptr;
  bool render_pass_descriptor_dirty_ = true;
  uint32_t cached_render_pass_descriptor_sample_count_ = 0;

  // Dummy render target for when no render targets are bound
  struct DummyColorTargetEntry {
    std::unique_ptr<MetalRenderTarget> target;
    uint64_t last_used_frame = 0;
    uint64_t last_cleared_frame = 0;
  };
  mutable std::unordered_map<uint64_t, DummyColorTargetEntry>
      dummy_color_targets_;
  mutable MetalRenderTarget* dummy_color_target_ = nullptr;
  uint64_t frame_id_ = 0;

  // Track which render targets have been cleared this frame
  std::unordered_set<uint32_t> cleared_render_targets_this_frame_;

  // Debug helper to log a small region of the current color RT0.
  // Helper methods
  MTL::Texture* CreateColorTexture(uint32_t width, uint32_t height,
                                   xenos::ColorRenderTargetFormat format,
                                   uint32_t samples,
                                   bool transient_render_target_only = false);
  MTL::Texture* CreateDummyColorTexture(uint32_t width, uint32_t height,
                                        uint32_t samples);
  MTL::Texture* CreateDepthTexture(uint32_t width, uint32_t height,
                                   xenos::DepthRenderTargetFormat format,
                                   uint32_t samples);
  MTL::Texture* GetStencilTextureView(MetalRenderTarget* render_target);

  MTL::PixelFormat GetColorResourcePixelFormat(
      xenos::ColorRenderTargetFormat format) const;
  MTL::PixelFormat GetColorDrawPixelFormat(
      xenos::ColorRenderTargetFormat format) const;
  MTL::PixelFormat GetColorOwnershipTransferPixelFormat(
      xenos::ColorRenderTargetFormat format, bool* is_integer_out) const;
  MTL::PixelFormat GetDepthPixelFormat(
      xenos::DepthRenderTargetFormat format) const;

  // EDRAM compute shader setup
  bool InitializeEdramComputeShaders();
  void ShutdownEdramComputeShaders();

  // Transfer pipeline setup (host RT ownership transfers).
  // A null color_attachment_formats builds for a pass whose only color
  // attachment is the destination, at color_attachment_index; an invalid
  // depth/stencil format on a depth destination means the destination's own.
  // The fragment shader comes from the shared SPIR-V emitter; the vertex half
  // only places the rectangle, so it is one function for every key.
  MTL::Function* GetOrCreateTransferFragmentFunction(
      EdramTransferShaderKey key);
  // Whether a key's destination samples are drawn one at a time, with the
  // sample index in the push constants so that one pipeline serves them all,
  // rather than covered by one sample-rate draw. Sample-rate shading only pays
  // for itself when a multisampled source is being read per sample.
  bool TransferDrawsSamplesSeparately(EdramTransferShaderKey key) const;
  MTL::Function* GetTransferRectVertexFunction();
  MTL::RenderPipelineState* GetOrCreateTransferPipelines(
      const EdramTransferShaderKey& key, MTL::PixelFormat dest_format,
      bool dest_is_uint, bool native_stencil_output = false,
      uint32_t color_attachment_index = 0,
      const TransferColorAttachmentFormats* color_attachment_formats = nullptr,
      MTL::PixelFormat depth_attachment_format = MTL::PixelFormatInvalid,
      MTL::PixelFormat stencil_attachment_format = MTL::PixelFormatInvalid);
  MTL::RenderPipelineState* GetOrCreateTransferClearPipeline(
      MTL::PixelFormat dest_format, bool dest_is_uint, bool is_depth,
      uint32_t sample_count, uint32_t color_attachment_index = 0,
      const TransferColorAttachmentFormats* color_attachment_formats = nullptr,
      MTL::PixelFormat depth_attachment_format = MTL::PixelFormatInvalid,
      MTL::PixelFormat stencil_attachment_format = MTL::PixelFormatInvalid);
  MTL::Library* GetOrCreateTransferLibrary();
  MTL::Texture* GetTransferDummyTexture(MTL::PixelFormat format,
                                        uint32_t sample_count);
  MTL::Texture* GetTransferDummyColorFloatTexture(uint32_t sample_count);
  MTL::Texture* GetTransferDummyColorUintTexture(uint32_t sample_count);
  MTL::Texture* GetTransferDummyDepthTexture(uint32_t sample_count);
  MTL::Texture* GetTransferDummyStencilTexture(uint32_t sample_count);
  MTL::Buffer* GetTransferDummyBuffer();
  MTL::DepthStencilState* GetTransferDepthStencilState(bool depth_write);
  MTL::DepthStencilState* GetTransferDepthAndStencilOutputState();
  MTL::DepthStencilState* GetTransferNoDepthStencilState();
  MTL::DepthStencilState* GetTransferDepthClearState();
  MTL::DepthStencilState* GetTransferStencilClearState();
  // Whether the depth transfer draw writes the guest stencil as well, rather
  // than a stencil clear plus one masked draw per bit following it.
  bool UseNativeStencilOutputInTransfers() const;
  bool ProbeNativeStencilOutputSupport();
  MTL::DepthStencilState* GetTransferStencilBitState(uint32_t bit);

  // EDRAM tile operations

  void LoadTiledData(MTL::CommandBuffer* command_buffer, MTL::Texture* texture,
                     uint32_t edram_base, uint32_t pitch_tiles,
                     uint32_t height_tiles, bool is_depth);

  void StoreTiledData(MTL::CommandBuffer* command_buffer, MTL::Texture* texture,
                      uint32_t edram_base, uint32_t pitch_tiles,
                      uint32_t height_tiles, bool is_depth);

  // Ownership transfer support - copies data between render targets when
  // EDRAM regions are aliased between different RT configurations.
  // This mirrors Vulkan's PerformTransfersAndResolveClears.
  // With active_render_encoder the transfers are encoded as draws into that
  // encoder's pass rather than into standalone passes of their own, which rules
  // out resolve clears, host depth stores and the blit fast path.
  bool PerformTransfersAndResolveClears(
      uint32_t render_target_count, RenderTarget* const* render_targets,
      const std::vector<Transfer>* render_target_transfers,
      const uint64_t* render_target_resolve_clear_values = nullptr,
      const Transfer::Rectangle* resolve_clear_rectangle = nullptr,
      MTL::CommandBuffer* command_buffer = nullptr,
      MTL::RenderCommandEncoder* active_render_encoder = nullptr,
      MTL::RenderPassDescriptor* active_render_pass_descriptor = nullptr,
      DrawPassTransferEncoderMutationMask* mutations_out = nullptr);

  EdramTransferShaderKey GetTransferShaderKey(
      RenderTargetKey source_key, RenderTargetKey dest_key,
      const RenderTargetKey* host_depth_source_key,
      bool host_depth_source_is_copy, bool stencil_bit,
      uint32_t dest_color_rt_index, const Transfer::Strip& strip) const;
  bool BuildTransferRectanglePlans(
      RenderTargetKey dest_key, const std::vector<Transfer>& transfers,
      const Transfer::Rectangle* cutout, bool require_all_rectangles,
      std::vector<TransferRectanglePlan>& transfer_rectangles_out) const;
  bool GetActiveTransferAttachmentFormats(
      MTL::RenderPassDescriptor* pass_descriptor,
      TransferAttachmentFormats& attachment_formats_out) const;
  bool GetCurrentTransferAttachmentFormats(
      TransferAttachmentFormats& attachment_formats_out) const;
  bool CanQueueDrawPassTransfers(uint32_t render_target_index,
                                 RenderTarget* const* render_targets,
                                 const std::vector<Transfer>& transfers) const;
  bool PendingDrawPassTransfersFullyOverwriteTarget(
      uint32_t render_target_index, RenderTarget* render_target,
      const std::vector<Transfer>& transfers) const;
  bool PreflightPendingDrawPassTransfers(
      const TransferAttachmentFormats& attachment_formats);
  void ClearPendingDrawPassTransfers();
  // Which attachments of the queued transfers rewrite their destination in
  // full, and so have nothing worth loading into tile memory.
  uint32_t GetPendingDrawPassLoadDontCareMask();
  // Bit 0 is the depth/stencil attachment, bits 1 and up the color ones.
  void SetCachedRenderPassLoadActions(uint32_t attachment_mask,
                                      MTL::LoadAction load_action);
  void ApplyPendingDrawPassLoadActions();

  // Writes contents of host render targets within rectangles from
  // Returns the dump pipeline for a key, compiling it on the first use, or null
  // if it could not be built. A failed key is cached as null so it is not
  // retried every resolve.
  MTL::ComputePipelineState* GetOrCreateDumpPipeline(EdramDumpShaderKey key);

  // Writes contents of the host render targets within those same rectangles
  // straight into shared memory in the destination's guest texture layout,
  // skipping edram_buffer_ and the resolve copy that would read it back again.
  // Returns false without encoding anything if it can't, leaving the caller to
  // fall back to the round trip.
  bool DirectResolveRenderTargets(
      const draw_util::ResolveInfo& resolve_info,
      const draw_util::ResolveCopyShaderConstants& copy_shader_constants,
      uint32_t dump_base, uint32_t dump_row_length_used, uint32_t dump_rows,
      uint32_t dump_pitch, MTL::CommandBuffer* command_buffer);

  // ResolveInfo::GetCopyEdramTileSpan to edram_buffer_.
  void DumpRenderTargets(uint32_t dump_base, uint32_t dump_row_length_used,
                         uint32_t dump_rows, uint32_t dump_pitch,
                         MTL::CommandBuffer* command_buffer = nullptr);

  void DumpAllRenderTargetsToEdram() override;
  bool BeginEdramSnapshotReadback() override;
  const void* MapEdramSnapshotReadback() override;
  void EndEdramSnapshotReadback() override;
};

}  // namespace metal
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_METAL_METAL_RENDER_TARGET_CACHE_H_
