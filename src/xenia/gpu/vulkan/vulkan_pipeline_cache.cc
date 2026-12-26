/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/vulkan/vulkan_pipeline_cache.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <set>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/assert.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/profiling.h"
#include "xenia/base/xxhash.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/spirv_builder.h"
#include "xenia/gpu/spirv_builtin_geometry_shader.h"
#include "xenia/gpu/spirv_compatibility.h"
#include "xenia/gpu/spirv_shader_translator.h"
#include "xenia/gpu/vulkan/vulkan_command_processor.h"
#include "xenia/gpu/vulkan/vulkan_shader.h"
#include "xenia/gpu/vulkan/vulkan_shared_memory.h"
#include "xenia/gpu/xenos.h"
#include "xenia/ui/graphics_provider.h"
#include "xenia/ui/vulkan/vulkan_util.h"

// Shader bytecode.
namespace shaders {
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/adaptive_quad_hs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/adaptive_triangle_hs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/continuous_quad_1cp_hs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/continuous_quad_4cp_hs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/continuous_triangle_1cp_hs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/continuous_triangle_3cp_hs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/discrete_quad_1cp_hs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/discrete_quad_4cp_hs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/discrete_triangle_1cp_hs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/discrete_triangle_3cp_hs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/tessellation_adaptive_vs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/tessellation_indexed_vs.h"
// Placeholder pixel shader for pipeline hot-swap.
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/placeholder_ps.h"
// Ucode interpreter VS placeholder + its debug color pixel shader.
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/placeholder_color_ps.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/ucode_interpreter_vs.h"
}  // namespace shaders

DEFINE_int32(
    vulkan_pipeline_creation_threads, -1,
    "Number of threads used for graphics pipeline creation. -1 to calculate "
    "automatically (75% of logical CPU cores), a positive number to specify "
    "the number of threads explicitly (up to the number of logical CPU cores), "
    "0 to disable multithreaded pipeline creation.",
    "Vulkan");
DEFINE_bool(
    vulkan_precise_interpolation, true,
    "NVIDIA GPUs only. Avoid hardware interpolation precision differences in "
    "pixel shader inputs. Fixes noise artifacts in games like Perfect Dark and "
    "Tenchu Z that do exact equality comparisons on interpolated values. "
    "Interpolates manually with fragment shader barycentrics "
    "(VK_KHR_fragment_shader_barycentric) where supported, otherwise a "
    "geometry shader makes values that are equal at every vertex exact.",
    "Vulkan");

DECLARE_bool(vulkan_dynamic_rendering);
DECLARE_bool(spirv_disable_rounding_mode_rte);

namespace xe {
namespace gpu {
namespace vulkan {

VulkanPipelineCache::VulkanPipelineCache(
    VulkanCommandProcessor& command_processor,
    const RegisterFile& register_file,
    VulkanRenderTargetCache& render_target_cache,
    VkShaderStageFlags guest_shader_vertex_stages, bool zpd_hybrid_supported)
    : command_processor_(command_processor),
      register_file_(register_file),
      render_target_cache_(render_target_cache),
      guest_shader_vertex_stages_(guest_shader_vertex_stages),
      zpd_hybrid_supported_(zpd_hybrid_supported),
      precise_interpolation_(
          cvars::vulkan_precise_interpolation &&
          command_processor.GetVulkanDevice()->properties().vendorID ==
              uint32_t(ui::GraphicsProvider::GpuVendorID::kNvidia)),
      guest_shader_cache_(*this, register_file, render_target_cache) {}

VulkanPipelineCache::~VulkanPipelineCache() { Shutdown(); }

std::unique_ptr<SpirvShaderTranslator> VulkanPipelineCache::CreateTranslator()
    const {
  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  SpirvShaderTranslator::Features features(vulkan_device);
  features.fetch_2d_as_3d = true;
  features.image_fetch = true;
  features.texture_state_specialization = true;
  return std::make_unique<SpirvShaderTranslator>(
      features, render_target_cache_.msaa_2x_attachments_supported(),
      render_target_cache_.msaa_2x_no_attachments_supported(),
      precise_interpolation_, render_target_cache_.draw_resolution_scale_x(),
      render_target_cache_.draw_resolution_scale_y());
}

bool VulkanPipelineCache::raw_clipping_supported() const {
  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();
  return device_properties.depthClamp && device_properties.shaderClipDistance;
}

bool VulkanPipelineCache::cull_distances_supported() const {
  return command_processor_.GetVulkanDevice()->properties().shaderCullDistance;
}

bool VulkanPipelineCache::CanUndoFixed16RemapForBlending(
    xenos::ColorRenderTargetFormat format) const {
  if (!command_processor_.GetVulkanDevice()->properties().dualSrcBlend) {
    return false;
  }
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_16_16:
      return !render_target_cache_.IsFixedRG16TruncatedToMinus1To1();
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
      return !render_target_cache_.IsFixedRGBA16TruncatedToMinus1To1();
    default:
      return false;
  }
}

bool VulkanPipelineCache::Initialize() {
  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();

  // Cache device features for geometry shader creation.
  const SpirvShaderTranslator::Features features(vulkan_device);
  spirv_version_ = features.spirv_version;
  signed_zero_inf_nan_preserve_float32_ =
      features.signed_zero_inf_nan_preserve_float32;
  denorm_flush_to_zero_float32_ = features.denorm_flush_to_zero_float32;
  rounding_mode_rte_float32_ = features.rounding_mode_rte_float32 &&
                               !cvars::spirv_disable_rounding_mode_rte;

  if (!guest_shader_cache_.Initialize()) {
    return false;
  }

  {
    std::vector<uint8_t> depth_only_fragment_shader_code =
        guest_shader_cache_.translator().CreateDepthOnlyFragmentShader();
    depth_only_fragment_shader_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device,
        reinterpret_cast<const uint32_t*>(
            depth_only_fragment_shader_code.data()),
        depth_only_fragment_shader_code.size());
    if (depth_only_fragment_shader_ == VK_NULL_HANDLE) {
      XELOGE(
          "VulkanPipelineCache: Failed to create the depth/stencil-only "
          "fragment shader");
      return false;
    }
  }

  if (zpd_hybrid_supported_) {
    using DepthStencilMode =
        SpirvShaderTranslator::Modification::DepthStencilMode;
    auto build = [&](DepthStencilMode mode, VkShaderModule& out) -> bool {
      std::vector<uint8_t> code =
          guest_shader_cache_.translator().CreateDepthOnlyFragmentShader(mode,
                                                                         true);
      out = ui::vulkan::util::CreateShaderModule(
          vulkan_device, reinterpret_cast<const uint32_t*>(code.data()),
          code.size());
      return out != VK_NULL_HANDLE;
    };
    if (!build(DepthStencilMode::kNoModifiers,
               zpd_total_depth_only_fragment_shader_) ||
        (render_target_cache_.depth_float24_conversion_supported() &&
         (!build(DepthStencilMode::kFloat24Truncating,
                 zpd_total_float24_truncate_fragment_shader_) ||
          !build(DepthStencilMode::kFloat24Rounding,
                 zpd_total_float24_round_fragment_shader_)))) {
      XELOGE(
          "VulkanPipelineCache: Failed to create a ZPD Total depth-only "
          "fragment shader");
      return false;
    }
  }

  // Substitute fragment shaders for guest depth-only draws converting the
  // depth to float24 - keep the depth buffer's encoding consistent with
  // PS-converted draws.
  if (render_target_cache_.depth_float24_conversion_supported()) {
    using DepthStencilMode =
        SpirvShaderTranslator::Modification::DepthStencilMode;
    auto build = [&](DepthStencilMode mode, VkShaderModule& out) -> bool {
      std::vector<uint8_t> code =
          guest_shader_cache_.translator().CreateDepthOnlyFragmentShader(mode);
      out = ui::vulkan::util::CreateShaderModule(
          vulkan_device, reinterpret_cast<const uint32_t*>(code.data()),
          code.size());
      return out != VK_NULL_HANDLE;
    };
    if (!build(DepthStencilMode::kFloat24Truncating,
               float24_truncate_fragment_shader_) ||
        !build(DepthStencilMode::kFloat24Rounding,
               float24_round_fragment_shader_)) {
      XELOGE(
          "VulkanPipelineCache: Failed to create the float24 substitute "
          "depth-only fragment shaders");
      return false;
    }
  }

  // Create tessellation shaders if tessellation is supported.
  if (vulkan_device->properties().tessellationShader) {
    // Vertex shaders for tessellation.
    tessellation_indexed_vs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::tessellation_indexed_vs,
        sizeof(shaders::tessellation_indexed_vs));
    tessellation_adaptive_vs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::tessellation_adaptive_vs,
        sizeof(shaders::tessellation_adaptive_vs));
    // Discrete mode hull shaders.
    discrete_triangle_1cp_hs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::discrete_triangle_1cp_hs,
        sizeof(shaders::discrete_triangle_1cp_hs));
    discrete_triangle_3cp_hs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::discrete_triangle_3cp_hs,
        sizeof(shaders::discrete_triangle_3cp_hs));
    discrete_quad_1cp_hs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::discrete_quad_1cp_hs,
        sizeof(shaders::discrete_quad_1cp_hs));
    discrete_quad_4cp_hs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::discrete_quad_4cp_hs,
        sizeof(shaders::discrete_quad_4cp_hs));
    // Continuous mode hull shaders.
    continuous_triangle_1cp_hs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::continuous_triangle_1cp_hs,
        sizeof(shaders::continuous_triangle_1cp_hs));
    continuous_triangle_3cp_hs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::continuous_triangle_3cp_hs,
        sizeof(shaders::continuous_triangle_3cp_hs));
    continuous_quad_1cp_hs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::continuous_quad_1cp_hs,
        sizeof(shaders::continuous_quad_1cp_hs));
    continuous_quad_4cp_hs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::continuous_quad_4cp_hs,
        sizeof(shaders::continuous_quad_4cp_hs));
    // Adaptive mode hull shaders.
    adaptive_triangle_hs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::adaptive_triangle_hs,
        sizeof(shaders::adaptive_triangle_hs));
    adaptive_quad_hs_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shaders::adaptive_quad_hs,
        sizeof(shaders::adaptive_quad_hs));

    // Verify all tessellation shaders were created successfully.
    if (tessellation_indexed_vs_ == VK_NULL_HANDLE ||
        tessellation_adaptive_vs_ == VK_NULL_HANDLE ||
        discrete_triangle_1cp_hs_ == VK_NULL_HANDLE ||
        discrete_triangle_3cp_hs_ == VK_NULL_HANDLE ||
        discrete_quad_1cp_hs_ == VK_NULL_HANDLE ||
        discrete_quad_4cp_hs_ == VK_NULL_HANDLE ||
        continuous_triangle_1cp_hs_ == VK_NULL_HANDLE ||
        continuous_triangle_3cp_hs_ == VK_NULL_HANDLE ||
        continuous_quad_1cp_hs_ == VK_NULL_HANDLE ||
        continuous_quad_4cp_hs_ == VK_NULL_HANDLE ||
        adaptive_triangle_hs_ == VK_NULL_HANDLE ||
        adaptive_quad_hs_ == VK_NULL_HANDLE) {
      XELOGW(
          "VulkanPipelineCache: Failed to create one or more tessellation "
          "shaders - tessellation will not be available");
    }
  }

  // Create placeholder pixel shader for pipeline hot-swap (stutter reduction).
  placeholder_pixel_shader_ = ui::vulkan::util::CreateShaderModule(
      vulkan_device, shaders::placeholder_ps, sizeof(shaders::placeholder_ps));
  if (placeholder_pixel_shader_ == VK_NULL_HANDLE) {
    XELOGW(
        "VulkanPipelineCache: Failed to create placeholder pixel shader - "
        "pipeline hot-swap will not be available");
  }

  // Create the ucode interpreter VS placeholder (and its debug color PS). If it
  // fails, the interpreter is simply not used - the normal placeholder path
  // still applies.
  ucode_interpreter_vs_ = ui::vulkan::util::CreateShaderModule(
      vulkan_device, shaders::ucode_interpreter_vs,
      sizeof(shaders::ucode_interpreter_vs));
  if (ucode_interpreter_vs_ == VK_NULL_HANDLE) {
    XELOGW(
        "VulkanPipelineCache: Failed to create the ucode interpreter vertex "
        "shader - the VS interpreter placeholder will not be available");
  }
  placeholder_color_pixel_shader_ = ui::vulkan::util::CreateShaderModule(
      vulkan_device, shaders::placeholder_color_ps,
      sizeof(shaders::placeholder_color_ps));

  // Create Vulkan pipeline cache for faster pipeline creation.
  VkPipelineCacheCreateInfo pipeline_cache_create_info = {};
  pipeline_cache_create_info.sType =
      VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
  if (vulkan_device->functions().vkCreatePipelineCache(
          vulkan_device->device(), &pipeline_cache_create_info, nullptr,
          &vk_pipeline_cache_) != VK_SUCCESS) {
    XELOGW("VulkanPipelineCache: Failed to create pipeline cache");
    vk_pipeline_cache_ = VK_NULL_HANDLE;
  }

  uint32_t logical_processor_count = xe::threading::logical_processor_count();
  if (!logical_processor_count) {
    // Pick some reasonable amount if couldn't determine the number of cores.
    logical_processor_count = 6;
  }
  creation_queue_.Initialize(
      "Vulkan Pipelines",
      [this](const PipelineCreationArguments& creation_arguments,
             SpirvShaderTranslator* worker_translator) {
        return CreateQueuedPipeline(creation_arguments, worker_translator);
      },
      [this](const PipelineCreationArguments& creation_arguments,
             VkPipeline pipeline) {
        StoreCreatedPipeline(creation_arguments, pipeline, false);
      },
      [this]() { return guest_shader_cache_.CreateWorkerTranslator(); },
      [this](bool busy) {
        command_processor_.graphics_system()->on_shader_compilation(busy);
      });
  if (cvars::vulkan_pipeline_creation_threads != 0) {
    size_t creation_thread_count;
    if (cvars::vulkan_pipeline_creation_threads < 0) {
      creation_thread_count =
          std::max(logical_processor_count * 3 / 4, uint32_t(1));
    } else {
      creation_thread_count =
          std::min(uint32_t(cvars::vulkan_pipeline_creation_threads),
                   logical_processor_count);
    }
    creation_queue_.SetThreadCount(creation_thread_count);
  }

  return true;
}

void VulkanPipelineCache::Shutdown() {
  // Shut down shader storage first.
  ShutdownShaderStorage();

  // Shut down all threads, before destroying the pipelines since they may be
  // creating them. Also drops the pending completion callback.
  std::vector<std::pair<PipelineCreationArguments, VkPipeline>> parked =
      creation_queue_.Shutdown();

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // Process any remaining deferred destructions (force destroy all since
  // device should be idle at shutdown).
  {
    std::lock_guard<std::mutex> lock(deferred_destroy_mutex_);
    for (const auto& pipeline_pair : deferred_destroy_pipelines_) {
      if (pipeline_pair.first != VK_NULL_HANDLE) {
        dfn.vkDestroyPipeline(device, pipeline_pair.first, nullptr);
      }
    }
    deferred_destroy_pipelines_.clear();
  }

  // Nothing will publish what the creation threads held back, so destroy it.
  for (const auto& publication : parked) {
    if (publication.second != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, publication.second, nullptr);
    }
  }

  // Destroy all pipelines.
  last_pipeline_ = nullptr;
  late_bound_pipelines_.clear();
  late_bound_sequence_max_ = 0;
  for (const auto& pipeline_pair : pipelines_) {
    if (pipeline_pair.second.pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, pipeline_pair.second.pipeline, nullptr);
    }
  }
  pipelines_.clear();
  for (const TextureStatePipeline& texture_state_pipeline :
       texture_state_pipelines_) {
    if (texture_state_pipeline.pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, texture_state_pipeline.pipeline, nullptr);
    }
  }
  texture_state_pipelines_.clear();
  texture_state_pipelines_pending_ = 0;

  // Destroy the pipeline cache.
  if (vk_pipeline_cache_ != VK_NULL_HANDLE) {
    dfn.vkDestroyPipelineCache(device, vk_pipeline_cache_, nullptr);
    vk_pipeline_cache_ = VK_NULL_HANDLE;
  }

  // Destroy all internal shaders.
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         depth_only_fragment_shader_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         zpd_total_depth_only_fragment_shader_);
  ui::vulkan::util::DestroyAndNullHandle(
      dfn.vkDestroyShaderModule, device,
      zpd_total_float24_truncate_fragment_shader_);
  ui::vulkan::util::DestroyAndNullHandle(
      dfn.vkDestroyShaderModule, device,
      zpd_total_float24_round_fragment_shader_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         float24_truncate_fragment_shader_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         float24_round_fragment_shader_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         placeholder_pixel_shader_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         ucode_interpreter_vs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         placeholder_color_pixel_shader_);
  // Destroy tessellation shaders.
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         tessellation_indexed_vs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         tessellation_adaptive_vs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         discrete_triangle_1cp_hs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         discrete_triangle_3cp_hs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         discrete_quad_1cp_hs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         discrete_quad_4cp_hs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         continuous_triangle_1cp_hs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         continuous_triangle_3cp_hs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         continuous_quad_1cp_hs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         continuous_quad_4cp_hs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         adaptive_triangle_hs_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         adaptive_quad_hs_);
  for (const auto& geometry_shader_pair : geometry_shaders_) {
    if (geometry_shader_pair.second != VK_NULL_HANDLE) {
      dfn.vkDestroyShaderModule(device, geometry_shader_pair.second, nullptr);
    }
  }
  geometry_shaders_.clear();

  // Destroy all translated shaders.
  for (auto it : shaders_) {
    delete it.second;
  }
  shaders_.clear();
  texture_binding_layout_map_.clear();
  texture_binding_layouts_.clear();

  // Shut down shader translation.
  guest_shader_cache_.Shutdown();
}

VulkanShader* VulkanPipelineCache::LoadShader(xenos::ShaderType shader_type,
                                              const uint32_t* host_address,
                                              uint32_t dword_count) {
  // Hash the input memory and lookup the shader.
  return LoadShader(shader_type, host_address, dword_count,
                    XXH3_64bits(host_address, dword_count * sizeof(uint32_t)));
}

VulkanShader* VulkanPipelineCache::LoadShader(xenos::ShaderType shader_type,
                                              const uint32_t* host_address,
                                              uint32_t dword_count,
                                              uint64_t data_hash) {
  auto it = shaders_.find(data_hash);
  if (it != shaders_.end()) {
    // Shader has been previously loaded.
    return it->second;
  }
  // Always create the shader and stash it away.
  // We need to track it even if it fails translation so we know not to try
  // again.
  VulkanShader* shader =
      new VulkanShader(command_processor_.GetVulkanDevice(), shader_type,
                       data_hash, host_address, dword_count);
  shaders_.emplace(data_hash, shader);
  return shader;
}

SpirvShaderTranslator::Modification
VulkanPipelineCache::GetCurrentVertexShaderModification(
    const Shader& shader, Shader::HostVertexShaderType host_vertex_shader_type,
    uint32_t interpolator_mask, bool ps_param_gen_used,
    SpirvShaderTranslator::Modification pixel_shader_modification) const {
  return SpirvShaderTranslator::Modification(
      guest_shader_cache_.GetVertexShaderModification(
          shader, host_vertex_shader_type, interpolator_mask, ps_param_gen_used,
          pixel_shader_modification.value));
}

SpirvShaderTranslator::Modification
VulkanPipelineCache::GetCurrentPixelShaderModification(
    const Shader& shader, uint32_t interpolator_mask, uint32_t param_gen_pos,
    reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask, bool apply_polygon_offset_in_shader,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result)
    const {
  return SpirvShaderTranslator::Modification(
      guest_shader_cache_.GetPixelShaderModification(
          shader, interpolator_mask, param_gen_pos, normalized_depth_control,
          normalized_color_mask, apply_polygon_offset_in_shader,
          GetCurrentGeometryShader(primitive_processing_result,
                                   normalized_depth_control,
                                   normalized_color_mask)));
}

PipelineGeometryShader VulkanPipelineCache::GetCurrentGeometryShader(
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask) const {
  if (primitive_processing_result.IsTessellated()) {
    return PipelineGeometryShader::kNone;
  }
  bool scaled_with_geometry_shaders =
      command_processor_.GetVulkanDevice()->properties().geometryShader &&
      (render_target_cache_.GetDrawScaleX() > 1 ||
       render_target_cache_.GetDrawScaleY() > 1);
  switch (primitive_processing_result.host_primitive_type) {
    case xenos::PrimitiveType::kPointList:
      return PipelineGeometryShader::kPointList;
    case xenos::PrimitiveType::kLineList:
    case xenos::PrimitiveType::kLineStrip:
      // Host lines are 1 host pixel wide, expand them to 1 guest pixel when
      // the draw is resolution-scaled. Without geometry shaders, lines stay
      // thin rather than being dropped.
      return scaled_with_geometry_shaders ? PipelineGeometryShader::kLineList
                                          : PipelineGeometryShader::kNone;
    case xenos::PrimitiveType::kTriangleList:
    case xenos::PrimitiveType::kTriangleFan:
    case xenos::PrimitiveType::kTriangleStrip:
      // Full-screen passes cover whole guest pixels with resolution scaling,
      // like rectangle lists.
      return scaled_with_geometry_shaders &&
                     primitive_processing_result.MayBeScreenPass(
                         draw_util::IsOpaqueColorOnlyDraw(
                             register_file_, normalized_depth_control,
                             normalized_color_mask))
                 ? PipelineGeometryShader::kSnappedTriangles
                 : PipelineGeometryShader::kNone;
    case xenos::PrimitiveType::kRectangleList:
      // Only use geometry shader if not using the fallback AsTriangleStrip
      // vertex shader type (which is used when geometry shaders aren't
      // supported).
      return primitive_processing_result.host_vertex_shader_type !=
                     Shader::HostVertexShaderType::kRectangleListAsTriangleStrip
                 ? PipelineGeometryShader::kRectangleList
                 : PipelineGeometryShader::kNone;
    case xenos::PrimitiveType::kQuadList:
      return PipelineGeometryShader::kQuadList;
    default:
      return PipelineGeometryShader::kNone;
  }
}

bool VulkanPipelineCache::EnsureShadersTranslated(
    VulkanShader::VulkanTranslation* vertex_shader,
    VulkanShader::VulkanTranslation* pixel_shader,
    SpirvShaderTranslator* translator) {
  // Edge flags are not supported yet (because polygon primitives are not).
  assert_true(register_file_.Get<reg::SQ_PROGRAM_CNTL>().vs_export_mode !=
                  xenos::VertexShaderExportMode::kPosition2VectorsEdge &&
              register_file_.Get<reg::SQ_PROGRAM_CNTL>().vs_export_mode !=
                  xenos::VertexShaderExportMode::kPosition2VectorsEdgeKill);
  assert_false(register_file_.Get<reg::SQ_PROGRAM_CNTL>().gen_index_vtx);
  // The shared translator is single-threaded, so background (creation-thread)
  // callers pass their own worker translator. Runtime translation always claims
  // the translation so it happens once even if draw and creation threads race
  // the same modification. The ucode interpreter defers translation entirely by
  // not calling this on the draw thread - the creation thread does it here.
  SpirvShaderTranslator& used_translator =
      translator ? *translator : guest_shader_cache_.translator();
  if (!vertex_shader->is_translated()) {
    vertex_shader->shader().AnalyzeUcode(ucode_disasm_buffer_);
    if (!TranslateAnalyzedShader(used_translator, *vertex_shader,
                                 /*use_try_claim=*/true)) {
      XELOGE("Failed to translate the vertex shader!");
      return false;
    }
  }
  if (!vertex_shader->is_valid()) {
    // Translation attempted previously, but not valid.
    return false;
  }
  if (pixel_shader != nullptr) {
    if (!pixel_shader->is_translated()) {
      pixel_shader->shader().AnalyzeUcode(ucode_disasm_buffer_);
      if (!TranslateAnalyzedShader(used_translator, *pixel_shader,
                                   /*use_try_claim=*/true)) {
        XELOGE("Failed to translate the pixel shader!");
        return false;
      }
    }
    if (!pixel_shader->is_valid()) {
      // Translation attempted previously, but not valid.
      return false;
    }
  }
  return true;
}

const VulkanPipelineCache::PipelineLayoutProvider*
VulkanPipelineCache::GetGuestGraphicsPipelineLayout(
    const VulkanShader::VulkanTranslation* vertex_shader,
    const VulkanShader::VulkanTranslation* pixel_shader) {
  // Binding counts come from translation. A shader whose bindings aren't ready
  // yet (being translated on a creation thread) reports 0 - reading its binding
  // vectors here would race the creation thread populating them. That yields
  // the minimal layout; the creation thread recomputes the real one once ready.
  auto texture_count =
      [](const VulkanShader::VulkanTranslation* translation) -> size_t {
    const VulkanShader& shader =
        static_cast<const VulkanShader&>(translation->shader());
    return shader.bindings_ready()
               ? shader.GetTextureBindingsAfterTranslation().size()
               : 0;
  };
  auto sampler_count =
      [](const VulkanShader::VulkanTranslation* translation) -> size_t {
    const VulkanShader& shader =
        static_cast<const VulkanShader&>(translation->shader());
    return shader.bindings_ready()
               ? shader.GetSamplerBindingsAfterTranslation().size()
               : 0;
  };
  return command_processor_.GetPipelineLayout(
      pixel_shader ? texture_count(pixel_shader) : 0,
      pixel_shader ? sampler_count(pixel_shader) : 0,
      texture_count(vertex_shader), sampler_count(vertex_shader));
}

bool VulkanPipelineCache::ConfigurePipeline(
    VulkanShader::VulkanTranslation* vertex_shader,
    VulkanShader::VulkanTranslation* pixel_shader,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask,
    VulkanRenderTargetCache::RenderPassKey render_pass_key, bool zpd_total,
    const AsyncPipelinePlan& async_plan,
    VulkanPipelineCache::Pipeline** pipeline_out) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  PipelineDescription description;
  if (!GetCurrentStateDescription(
          vertex_shader, pixel_shader, primitive_processing_result,
          normalized_depth_control, normalized_color_mask, render_pass_key,
          zpd_total, description)) {
    return false;
  }
  if (last_pipeline_ && last_pipeline_->first == description) {
    *pipeline_out = &last_pipeline_->second;
    return true;
  }
  auto it = pipelines_.find(description);
  if (it != pipelines_.end()) {
    last_pipeline_ = &*it;
    *pipeline_out = &it->second;
    return true;
  }

  // Create the pipeline if not the latest and not already existing. For an
  // interpreter placeholder the shaders aren't translated yet, so their binding
  // counts read as 0 and this yields the minimal (no-texture) layout - the
  // creation thread upgrades it to the real layout after translation.
  // Translation state is read before the layout as a creation thread may
  // finish a shader in between. A shader taken as translated then has its
  // bindings in the layout.
  bool vertex_shader_translated = vertex_shader->is_translated();
  bool pixel_shader_translated = pixel_shader && pixel_shader->is_translated();
  const PipelineLayoutProvider* pipeline_layout =
      GetGuestGraphicsPipelineLayout(vertex_shader, pixel_shader);
  if (!pipeline_layout) {
    return false;
  }

  VkShaderModule geometry_shader = VK_NULL_HANDLE;
  GeometryShaderKey geometry_shader_key;
  if (guest_shader_cache_.GetGeometryShaderKey(
          description.geometry_shader,
          IsPrimitiveTopologyLines(description.primitive_topology),
          vertex_shader->modification(),
          pixel_shader ? pixel_shader->modification() : 0,
          geometry_shader_key)) {
    geometry_shader = GetGeometryShader(geometry_shader_key);
    if (geometry_shader == VK_NULL_HANDLE) {
      return false;
    }
  }

  VkRenderPass render_pass =
      render_target_cache_.GetHostRenderTargetsRenderPass(render_pass_key);
  if (render_pass == VK_NULL_HANDLE) {
    return false;
  }

  auto& pipeline_pair =
      *pipelines_
           .emplace(description,
                    Pipeline(pipeline_layout,
                             GetAlpha7e3CompanionBlends(description)))
           .first;

  if (storage_writer_.is_active()) {
    VulkanShader& vs = static_cast<VulkanShader&>(vertex_shader->shader());
    if (vs.try_set_ucode_storage_index(storage_writer_.storage_index())) {
      shader_storage_file_flush_needed_ = true;
      storage_writer_.QueueShaderWrite(&vs);
    }
    if (pixel_shader) {
      VulkanShader& ps = static_cast<VulkanShader&>(pixel_shader->shader());
      if (ps.try_set_ucode_storage_index(storage_writer_.storage_index())) {
        shader_storage_file_flush_needed_ = true;
        storage_writer_.QueueShaderWrite(&ps);
      }
    }

    StorePipelineDescription(description, {});
  }

  // Get tessellation shaders if needed.
  VkShaderModule tessellation_vertex_shader = VK_NULL_HANDLE;
  VkShaderModule tessellation_control_shader = VK_NULL_HANDLE;
  XELOGD("VulkanPipelineCache: ConfigurePipeline tessellation_mode={} patch={}",
         static_cast<uint32_t>(description.tessellation_mode),
         static_cast<uint32_t>(description.tessellation_patch));
  if (description.tessellation_mode != PipelineTessellationMode::kNone) {
    tessellation_vertex_shader =
        GetTessellationVertexShader(description.tessellation_mode);
    // Determine if we should use multi-control-point hull shaders.
    // For adaptive mode, we always use multi-control-point (per-edge factors).
    // For discrete/continuous, the host vertex shader type determines this.
    bool use_control_point_count =
        (description.tessellation_mode == PipelineTessellationMode::kAdaptive);
    tessellation_control_shader = GetTessellationControlShader(
        description.tessellation_mode, description.tessellation_patch,
        use_control_point_count);
    if (tessellation_vertex_shader == VK_NULL_HANDLE ||
        tessellation_control_shader == VK_NULL_HANDLE) {
      XELOGE(
          "VulkanPipelineCache: Failed to get tessellation shaders for mode {} "
          "patch {}",
          static_cast<uint32_t>(description.tessellation_mode),
          static_cast<uint32_t>(description.tessellation_patch));
      return false;
    }
  }

  // A pipeline that doesn't exist yet follows the plan.
  if (async_plan.async) {
    // Create the stand-in placeholder now and queue the real pipeline
    // (translate + create) on a creation thread. Without a placeholder the
    // caller skips the draw until the real pipeline is ready. The pipeline
    // layout starts minimal (0 texture counts from untranslated shaders) and is
    // upgraded to the real one on the creation thread.
    bool use_interpreter =
        async_plan.stand_in == AsyncPipelinePlan::StandIn::kInterpreter;
    pipeline_pair.second.uses_interpreter.store(use_interpreter,
                                                std::memory_order_release);
    // The real vertex shader stands in only if it was translated before the
    // layout was picked.
    bool make_placeholder =
        use_interpreter ||
        (async_plan.stand_in == AsyncPipelinePlan::StandIn::kRealVertexShader &&
         vertex_shader_translated);
    if (make_placeholder) {
      // Set is_placeholder BEFORE creating the pipeline to avoid a race with
      // the creation thread checking this flag.
      pipeline_pair.second.is_placeholder.store(true,
                                                std::memory_order_release);
      PipelineCreationArguments placeholder_args;
      placeholder_args.pipeline = &pipeline_pair;
      placeholder_args.vertex_shader = vertex_shader;
      placeholder_args.pixel_shader = nullptr;  // Will use placeholder PS
      placeholder_args.geometry_shader = geometry_shader;
      placeholder_args.tessellation_vertex_shader = tessellation_vertex_shader;
      placeholder_args.tessellation_control_shader =
          tessellation_control_shader;
      placeholder_args.render_pass = render_pass;
      placeholder_args.render_pass_key = render_pass_key;
      bool placeholder_created =
          use_interpreter
              ? EnsurePipelineCreatedWithInterpreterPlaceholder(
                    placeholder_args)
              : EnsurePipelineCreatedWithPlaceholder(placeholder_args);
      if (placeholder_created) {
        if (use_interpreter) {
          XELOGI(
              "VS interpreter placeholder created (interpreter VS + no-op PS): "
              "VS {:016X}, PS {:016X}",
              vertex_shader->shader().ucode_data_hash(),
              pixel_shader ? pixel_shader->shader().ucode_data_hash() : 0);
        }
      } else {
        XELOGW(
            "VS {} placeholder FAILED to create - dropping draws until the "
            "real "
            "pipeline is ready: VS {:016X}, PS {:016X}",
            use_interpreter ? "interpreter" : "real-VS",
            vertex_shader->shader().ucode_data_hash(),
            pixel_shader ? pixel_shader->shader().ucode_data_hash() : 0);
        // No placeholder - fall through to queue-only (drop until ready).
        pipeline_pair.second.is_placeholder.store(false,
                                                  std::memory_order_release);
        pipeline_pair.second.uses_interpreter.store(false,
                                                    std::memory_order_release);
      }
    }

    // Queue the real pipeline creation in the background.
    PipelineCreationArguments creation_arguments;
    creation_arguments.pipeline = &pipeline_pair;
    creation_arguments.vertex_shader = vertex_shader;
    creation_arguments.pixel_shader = pixel_shader;
    creation_arguments.geometry_shader = geometry_shader;
    creation_arguments.tessellation_vertex_shader = tessellation_vertex_shader;
    creation_arguments.tessellation_control_shader =
        tessellation_control_shader;
    creation_arguments.render_pass = render_pass;
    creation_arguments.render_pass_key = render_pass_key;
    pipeline_pair.second.creation_arguments =
        std::make_shared<const PipelineCreationArguments>(creation_arguments);
    pipeline_pair.second.creation_pending.store(true,
                                                std::memory_order_relaxed);
    pipeline_pair.second.creation_sequence.store(
        creation_queue_.Push(creation_arguments), std::memory_order_relaxed);
  } else {
    // Sync mode (no creation threads / async off / no pixel shader without
    // async_shader_skip_draws / storage warm-up / no stand-in allowed):
    // translate on this thread, then create the pipeline here, or with
    // creation threads, queue it first for the submission to wait for.
    if (!vertex_shader_translated ||
        (pixel_shader && !pixel_shader_translated)) {
      if (!EnsureShadersTranslated(vertex_shader, pixel_shader)) {
        return false;
      }
      const PipelineLayoutProvider* real_layout =
          GetGuestGraphicsPipelineLayout(vertex_shader, pixel_shader);
      if (!real_layout) {
        return false;
      }
      pipeline_pair.second.pipeline_layout.store(real_layout,
                                                 std::memory_order_release);
    }
    PipelineCreationArguments creation_arguments;
    creation_arguments.pipeline = &pipeline_pair;
    creation_arguments.vertex_shader = vertex_shader;
    creation_arguments.pixel_shader = pixel_shader;
    creation_arguments.geometry_shader = geometry_shader;
    creation_arguments.tessellation_vertex_shader = tessellation_vertex_shader;
    creation_arguments.tessellation_control_shader =
        tessellation_control_shader;
    creation_arguments.render_pass = render_pass;
    creation_arguments.render_pass_key = render_pass_key;
    pipeline_pair.second.creation_arguments =
        std::make_shared<const PipelineCreationArguments>(creation_arguments);
    if (async_plan.late_bind) {
      // Created on a creation thread while the submission is recorded, which
      // waits for it in the end.
      pipeline_pair.second.late_bound.store(true, std::memory_order_relaxed);
      pipeline_pair.second.creation_pending.store(true,
                                                  std::memory_order_relaxed);
      pipeline_pair.second.creation_sequence.store(
          creation_queue_.PushFirst(creation_arguments),
          std::memory_order_relaxed);
    } else {
      CreationQueue::BusyScope busy_scope(creation_queue_);
      if (!EnsurePipelineCreated(creation_arguments)) {
        return false;
      }
    }
  }

  last_pipeline_ = &pipeline_pair;
  *pipeline_out = &pipeline_pair.second;
  return true;
}

void VulkanPipelineCache::StorePipelineDescription(
    const PipelineDescription& description,
    const SpirvShaderTranslator::TextureStateSpecialization& texture_state) {
  if (!storage_writer_.is_active()) {
    return;
  }
  PipelineStoredDescription stored_description;
  stored_description.description = description;
  stored_description.texture_state = texture_state;
  stored_description.description_hash =
      GetStoredDescriptionHash(stored_description);
  storage_writer_.QueuePipelineWrite(stored_description);
  pipeline_storage_file_flush_needed_ = true;
}

VulkanPipelineCache::PipelineCreationArguments
VulkanPipelineCache::AddTextureStatePipeline(
    Pipeline& pipeline,
    const SpirvShaderTranslator::TextureStateSpecialization& texture_state) {
  TextureStatePipeline& texture_state_pipeline =
      texture_state_pipelines_.emplace_back();
  texture_state_pipeline.texture_state = texture_state;
  texture_state_pipeline.next = pipeline.texture_state_pipelines;
  pipeline.texture_state_pipelines = &texture_state_pipeline;
  texture_state_pipelines_pending_.fetch_add(1, std::memory_order_relaxed);
  PipelineCreationArguments creation_arguments = *pipeline.creation_arguments;
  creation_arguments.texture_state_pipeline = &texture_state_pipeline;
  return creation_arguments;
}

VkPipeline VulkanPipelineCache::GetTextureStatePipeline(
    Pipeline& pipeline, const TextureCache& texture_cache) {
  const PipelineCreationArguments& pipeline_arguments =
      *pipeline.creation_arguments;
  if (!pipeline_arguments.pixel_shader) {
    return VK_NULL_HANDLE;
  }
  uint32_t textures_remaining = static_cast<const VulkanShader&>(
                                    pipeline_arguments.pixel_shader->shader())
                                    .GetUsedTextureMaskAfterTranslation();
  if (!textures_remaining) {
    return VK_NULL_HANDLE;
  }

  SpirvShaderTranslator::TextureStateSpecialization texture_state = {};
  texture_state.enabled = VK_TRUE;
  uint32_t texture_index;
  while (xe::bit_scan_forward(textures_remaining, &texture_index)) {
    textures_remaining &= ~(UINT32_C(1) << texture_index);
    texture_state.texture_swizzled_signs[texture_index >> 2] |=
        uint32_t(texture_cache.GetActiveTextureSwizzledSigns(texture_index))
        << (8 * (texture_index & 3));
    texture_state.texture_integer_scale_bits[texture_index] =
        texture_cache.GetActiveIntegerScaleBits(texture_index);
  }
  for (const TextureStatePipeline* texture_state_pipeline =
           pipeline.texture_state_pipelines;
       texture_state_pipeline;
       texture_state_pipeline = texture_state_pipeline->next) {
    if (!std::memcmp(&texture_state_pipeline->texture_state, &texture_state,
                     sizeof(texture_state))) {
      return texture_state_pipeline->pipeline.load(std::memory_order_acquire);
    }
  }

  if (cvars::async_shader_compilation &&
      (texture_state_pipelines_pending_.load(std::memory_order_relaxed) >=
           kMaxPendingTextureStatePipelines ||
       !creation_queue_.has_threads() || IsStorageWarmUpRunning())) {
    return VK_NULL_HANDLE;
  }
  const PipelineCreationArguments creation_arguments =
      AddTextureStatePipeline(pipeline, texture_state);
  StorePipelineDescription(pipeline_arguments.pipeline->first, texture_state);
  if (!cvars::async_shader_compilation) {
    StoreCreatedPipeline(
        creation_arguments,
        CreateQueuedPipeline(creation_arguments,
                             &guest_shader_cache_.translator()),
        false);
    return creation_arguments.texture_state_pipeline->pipeline.load(
        std::memory_order_acquire);
  }
  creation_queue_.PushUnordered(creation_arguments);
  return VK_NULL_HANDLE;
}

void VulkanPipelineCache::EndSubmission() {
  // The submission binds them once its commands are executed. They're stored
  // in the order the game drew them, so this waits for everything queued
  // before them too, also creating it here.
  if (!late_bound_pipelines_.empty()) {
    uint64_t await_start = xe::Clock::QueryHostTickCount();
    size_t awaited_count = 0;
    for (Pipeline* pipeline : late_bound_pipelines_) {
      if (pipeline->creation_pending.load(std::memory_order_acquire)) {
        creation_queue_.AwaitStored(
            [pipeline](const PipelineCreationArguments& request) {
              return request.IsFor(pipeline);
            },
            &guest_shader_cache_.translator());
        ++awaited_count;
      }
    }
    late_bound_pipelines_.clear();
    late_bound_sequence_max_ = 0;
    if (awaited_count) {
      XELOGI("Awaited {} late bound pipelines for a submission, {:.2f} ms",
             awaited_count,
             double(xe::Clock::QueryHostTickCount() - await_start) * 1000.0 /
                 double(xe::Clock::QueryHostTickFrequency()));
    }
  }

  if (shader_storage_file_flush_needed_ ||
      pipeline_storage_file_flush_needed_) {
    storage_writer_.RequestFlush(shader_storage_file_flush_needed_,
                                 pipeline_storage_file_flush_needed_);
    shader_storage_file_flush_needed_ = false;
    pipeline_storage_file_flush_needed_ = false;
  }

  // Release placeholder pipelines the GPU is now done with.
  ProcessDeferredDestructions();
  // Other pipeline creation isn't awaited. Draws use a placeholder or skip
  // until it's done.
  creation_queue_.Notify();
}

void VulkanPipelineCache::ExpeditePipeline(Pipeline* pipeline) {
  creation_queue_.Expedite(
      [pipeline](const PipelineCreationArguments& request) {
        return request.IsFor(pipeline);
      },
      &guest_shader_cache_.translator());
}

bool VulkanPipelineCache::PrepareLateBoundPipeline(
    Pipeline* pipeline, VulkanShader::VulkanTranslation* vertex_shader,
    VulkanShader::VulkanTranslation* pixel_shader) {
  // An async pipeline is queued with the shaders its creation thread is left
  // to translate. An invalid shader fails the draw rather than have it wait
  // for a pipeline that can't be created.
  if (!EnsureShadersTranslated(vertex_shader, pixel_shader)) {
    return false;
  }
  if (pipeline->late_bound.load(std::memory_order_acquire)) {
    return true;
  }
  const PipelineLayoutProvider* pipeline_layout =
      GetGuestGraphicsPipelineLayout(vertex_shader, pixel_shader);
  if (!pipeline_layout) {
    return false;
  }
  pipeline->pipeline_layout.store(pipeline_layout, std::memory_order_release);
  pipeline->late_bound.store(true, std::memory_order_release);
  creation_queue_.Prioritize(
      [pipeline](const PipelineCreationArguments& request) {
        return request.IsFor(pipeline);
      });
  return true;
}

VkPipeline VulkanPipelineCache::CreateQueuedPipeline(
    const PipelineCreationArguments& creation_arguments,
    SpirvShaderTranslator* worker_translator) {
  VkPipeline created_pipeline = VK_NULL_HANDLE;
  const char* failed_stage = nullptr;
  if (!EnsureShadersTranslated(creation_arguments.vertex_shader,
                               creation_arguments.pixel_shader,
                               worker_translator)) {
    failed_stage = "shader translation";
  } else {
    // An async pipeline's layout was picked on the draw thread from the
    // shaders translated by then, which may not be all of them. Now that they
    // are, compute the real layout before creating the real pipeline.
    const PipelineLayoutProvider* real_layout = GetGuestGraphicsPipelineLayout(
        creation_arguments.vertex_shader, creation_arguments.pixel_shader);
    if (real_layout) {
      creation_arguments.pipeline->second.pipeline_layout.store(
          real_layout, std::memory_order_release);
    }
    if (!EnsurePipelineCreated(creation_arguments, VK_NULL_HANDLE,
                               VK_NULL_HANDLE, &created_pipeline)) {
      failed_stage = "pipeline creation";
    }
  }
  if (failed_stage) {
    // Many of EnsurePipelineCreated's failure paths log nothing, so this is
    // the only trace of what went wrong for most of them.
    XELOGE("Queued {} failed (VS {:016X}, PS {:016X})", failed_stage,
           creation_arguments.vertex_shader->shader().ucode_data_hash(),
           creation_arguments.pixel_shader
               ? creation_arguments.pixel_shader->shader().ucode_data_hash()
               : 0);
  }
  return created_pipeline;
}

bool VulkanPipelineCache::TranslateAnalyzedShader(
    SpirvShaderTranslator& translator,
    VulkanShader::VulkanTranslation& translation, bool use_try_claim) {
  VulkanShader& shader = static_cast<VulkanShader&>(translation.shader());

  // Perform translation (optimization is already disabled in translator
  // constructor). If this fails the shader will be marked as invalid and
  // ignored later. The translation object is not thread-safe, so when draw and
  // creation threads can both reach the same modification, claim it so it's
  // translated exactly once and the loser waits for the winner.
  if (!translation.is_translated()) {
    bool should_translate = true;
    if (use_try_claim) {
      should_translate = translation.TryClaimTranslation();
      if (!should_translate) {
        while (!translation.is_translated()) {
          xe::threading::MaybeYield();
        }
      }
    }
    if (should_translate) {
      CreationQueue::BusyScope busy_scope(creation_queue_);
      bool profile = cvars::shader_profiling;
      std::chrono::steady_clock::time_point spirv_gen_start;
      if (profile) {
        spirv_gen_start = std::chrono::steady_clock::now();
      }
      if (!translator.TranslateAnalyzedShader(translation)) {
        XELOGE("Shader {:016X} translation failed; marking as ignored",
               shader.ucode_data_hash());
        return false;
      }
      if (profile) {
        XELOGI(
            "shader_profiling: {} {:016X} ucode->SPIR-V {:.3f} ms {} B SPIR-V",
            shader.type() == xenos::ShaderType::kVertex ? "vertex" : "pixel",
            shader.ucode_data_hash(),
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - spirv_gen_start)
                .count(),
            translation.translated_binary().size());
      }
    }
  }

  if (translation.GetOrCreateShaderModule() == VK_NULL_HANDLE) {
    return false;
  }

  // Dump shader files if desired.
  if (!cvars::dump_shaders.empty()) {
    translation.Dump(cvars::dump_shaders, "vulkan");
  }

  // Set up the texture binding layout.
  if (shader.EnterBindingLayoutUserUIDSetup()) {
    // texture_binding_layout_map_ / texture_binding_layouts_ are shared and may
    // be mutated concurrently now that pixel shaders (which can have textures)
    // are translated on multiple creation threads for deferred interpreter
    // draws.
    std::lock_guard<std::mutex> layout_lock(layouts_mutex_);
    // Obtain the unique IDs of the binding layout if there are any texture
    // bindings, for invalidation in the command processor.
    size_t texture_binding_layout_uid = kLayoutUIDEmpty;
    const std::vector<VulkanShader::TextureBinding>& texture_bindings =
        shader.GetTextureBindingsAfterTranslation();
    size_t texture_binding_count = texture_bindings.size();
    if (texture_binding_count) {
      size_t texture_binding_layout_bytes =
          texture_binding_count * sizeof(*texture_bindings.data());
      uint64_t texture_binding_layout_hash =
          XXH3_64bits(texture_bindings.data(), texture_binding_layout_bytes);
      auto found_range =
          texture_binding_layout_map_.equal_range(texture_binding_layout_hash);
      for (auto it = found_range.first; it != found_range.second; ++it) {
        if (it->second.vector_span_length == texture_binding_count &&
            !std::memcmp(
                texture_binding_layouts_.data() + it->second.vector_span_offset,
                texture_bindings.data(), texture_binding_layout_bytes)) {
          texture_binding_layout_uid = it->second.uid;
          break;
        }
      }
      if (texture_binding_layout_uid == kLayoutUIDEmpty) {
        static_assert(
            kLayoutUIDEmpty == 0,
            "Layout UID is size + 1 because it's assumed that 0 is the UID for "
            "an empty layout");
        texture_binding_layout_uid = texture_binding_layout_map_.size() + 1;
        LayoutUID new_uid;
        new_uid.uid = texture_binding_layout_uid;
        new_uid.vector_span_offset = texture_binding_layouts_.size();
        new_uid.vector_span_length = texture_binding_count;
        texture_binding_layouts_.resize(new_uid.vector_span_offset +
                                        texture_binding_count);
        std::memcpy(
            texture_binding_layouts_.data() + new_uid.vector_span_offset,
            texture_bindings.data(), texture_binding_layout_bytes);
        texture_binding_layout_map_.emplace(texture_binding_layout_hash,
                                            new_uid);
      }
    }
    shader.SetTextureBindingLayoutUserUID(texture_binding_layout_uid);

    // Use the sampler count for samplers because it's the only thing that must
    // be the same for layouts to be compatible in this case
    // (instruction-specified parameters are used as overrides for creating
    // actual samplers).
    static_assert(
        kLayoutUIDEmpty == 0,
        "Empty layout UID is assumed to be 0 because for bindful samplers, the "
        "UID is their count");
    shader.SetSamplerBindingLayoutUserUID(
        shader.GetSamplerBindingsAfterTranslation().size());
  }

  return true;
}

void VulkanPipelineCache::TranslateShadersForStorage(
    const std::set<std::pair<uint64_t, uint64_t>>& translations_needed) {
  uint64_t translation_start = xe::Clock::QueryHostTickCount();

  std::vector<std::pair<VulkanShader*, uint64_t>> translations_to_do;
  translations_to_do.reserve(translations_needed.size());
  for (const auto& needed : translations_needed) {
    auto shader_it = shaders_.find(needed.first);
    if (shader_it == shaders_.end()) {
      continue;
    }
    VulkanShader* shader = shader_it->second;
    // Translation needs the ucode analyzed, which the storage load did only for
    // the shaders it read this time.
    if (!shader->is_ucode_analyzed()) {
      shader->AnalyzeUcode(ucode_disasm_buffer_);
    }
    VulkanShader::VulkanTranslation* translation =
        static_cast<VulkanShader::VulkanTranslation*>(
            shader->GetOrCreateTranslation(needed.second));
    if (translation && !translation->is_translated()) {
      translations_to_do.emplace_back(shader, needed.second);
    }
  }

  if (translations_to_do.empty()) {
    return;
  }

  std::atomic<size_t> translation_index{0};
  std::atomic<size_t> translations_completed{0};

  auto translate_function = [this, &translations_to_do, &translation_index,
                             &translations_completed]() {
    // Each thread needs its own translator, configured like the runtime
    // one so the shaders' bindings come out the same.
    std::unique_ptr<SpirvShaderTranslator> translator =
        guest_shader_cache_.CreateWorkerTranslator();

    while (true) {
      size_t index = translation_index.fetch_add(1);
      if (index >= translations_to_do.size()) {
        break;
      }
      VulkanShader* shader = translations_to_do[index].first;
      uint64_t modification = translations_to_do[index].second;
      VulkanShader::VulkanTranslation* translation =
          static_cast<VulkanShader::VulkanTranslation*>(
              shader->GetTranslation(modification));
      if (translation && !translation->is_translated()) {
        if (TranslateAnalyzedShader(*translator, *translation)) {
          translations_completed.fetch_add(1);
        }
      }
    }
  };

  size_t thread_count = 0;
  if (cvars::vulkan_pipeline_creation_threads != 0) {
    uint32_t logical_processor_count =
        std::max(uint32_t(1), xe::threading::logical_processor_count());
    if (cvars::vulkan_pipeline_creation_threads < 0) {
      thread_count = std::max(logical_processor_count * 3 / 4, uint32_t(1));
    } else {
      thread_count = std::min(uint32_t(cvars::vulkan_pipeline_creation_threads),
                              logical_processor_count);
    }
    thread_count = std::min(thread_count, translations_to_do.size());
  }

  std::vector<std::unique_ptr<xe::threading::Thread>> translation_threads;
  for (size_t i = 0; i < thread_count; ++i) {
    auto thread = xe::threading::Thread::Create({}, translate_function);
    if (thread) {
      thread->set_name("Shader Translation");
      translation_threads.push_back(std::move(thread));
    }
  }

  // Main thread also participates.
  translate_function();

  for (auto& thread : translation_threads) {
    xe::threading::Wait(thread.get());
  }

  XELOGI("Translated {} shaders in {} ms", translations_completed.load(),
         (xe::Clock::QueryHostTickCount() - translation_start) * 1000 /
             xe::Clock::QueryHostTickFrequency());
}

void VulkanPipelineCache::WritePipelineRenderTargetDescription(
    reg::RB_BLENDCONTROL blend_control, uint32_t write_mask,
    PipelineRenderTarget& render_target_out) const {
  if (write_mask) {
    assert_zero(write_mask & ~uint32_t(0b1111));
    // 32 because of 0x1F mask, for safety (all unknown to zero).
    static constexpr PipelineBlendFactor kBlendFactorMap[32] = {
        /*  0 */ PipelineBlendFactor::kZero,
        /*  1 */ PipelineBlendFactor::kOne,
        /*  2 */ PipelineBlendFactor::kZero,  // ?
        /*  3 */ PipelineBlendFactor::kZero,  // ?
        /*  4 */ PipelineBlendFactor::kSrcColor,
        /*  5 */ PipelineBlendFactor::kOneMinusSrcColor,
        /*  6 */ PipelineBlendFactor::kSrcAlpha,
        /*  7 */ PipelineBlendFactor::kOneMinusSrcAlpha,
        /*  8 */ PipelineBlendFactor::kDstColor,
        /*  9 */ PipelineBlendFactor::kOneMinusDstColor,
        /* 10 */ PipelineBlendFactor::kDstAlpha,
        /* 11 */ PipelineBlendFactor::kOneMinusDstAlpha,
        /* 12 */ PipelineBlendFactor::kConstantColor,
        /* 13 */ PipelineBlendFactor::kOneMinusConstantColor,
        /* 14 */ PipelineBlendFactor::kConstantAlpha,
        /* 15 */ PipelineBlendFactor::kOneMinusConstantAlpha,
        /* 16 */ PipelineBlendFactor::kSrcAlphaSaturate,
    };
    // Like kBlendFactorMap, but with the color factors changed to their alpha
    // equivalents. Alpha is scalar, so hardware treats a _COLOR factor in the
    // alpha slot as the matching _ALPHA factor.
    static constexpr PipelineBlendFactor kBlendFactorAlphaMap[32] = {
        /*  0 */ PipelineBlendFactor::kZero,
        /*  1 */ PipelineBlendFactor::kOne,
        /*  2 */ PipelineBlendFactor::kZero,  // ?
        /*  3 */ PipelineBlendFactor::kZero,  // ?
        /*  4 */ PipelineBlendFactor::kSrcAlpha,
        /*  5 */ PipelineBlendFactor::kOneMinusSrcAlpha,
        /*  6 */ PipelineBlendFactor::kSrcAlpha,
        /*  7 */ PipelineBlendFactor::kOneMinusSrcAlpha,
        /*  8 */ PipelineBlendFactor::kDstAlpha,
        /*  9 */ PipelineBlendFactor::kOneMinusDstAlpha,
        /* 10 */ PipelineBlendFactor::kDstAlpha,
        /* 11 */ PipelineBlendFactor::kOneMinusDstAlpha,
        /* 12 */ PipelineBlendFactor::kConstantAlpha,
        /* 13 */ PipelineBlendFactor::kOneMinusConstantAlpha,
        /* 14 */ PipelineBlendFactor::kConstantAlpha,
        /* 15 */ PipelineBlendFactor::kOneMinusConstantAlpha,
        /* 16 */ PipelineBlendFactor::kSrcAlphaSaturate,
    };
    render_target_out.src_color_blend_factor =
        kBlendFactorMap[uint32_t(blend_control.color_srcblend)];
    render_target_out.dst_color_blend_factor =
        kBlendFactorMap[uint32_t(blend_control.color_destblend)];
    render_target_out.color_blend_op = blend_control.color_comb_fcn;
    render_target_out.src_alpha_blend_factor =
        kBlendFactorAlphaMap[uint32_t(blend_control.alpha_srcblend)];
    render_target_out.dst_alpha_blend_factor =
        kBlendFactorAlphaMap[uint32_t(blend_control.alpha_destblend)];
    render_target_out.alpha_blend_op = blend_control.alpha_comb_fcn;
    if (!command_processor_.GetVulkanDevice()
             ->properties()
             .constantAlphaColorBlendFactors) {
      if (blend_control.color_srcblend == xenos::BlendFactor::kConstantAlpha) {
        render_target_out.src_color_blend_factor =
            PipelineBlendFactor::kConstantColor;
      } else if (blend_control.color_srcblend ==
                 xenos::BlendFactor::kOneMinusConstantAlpha) {
        render_target_out.src_color_blend_factor =
            PipelineBlendFactor::kOneMinusConstantColor;
      }
      if (blend_control.color_destblend == xenos::BlendFactor::kConstantAlpha) {
        render_target_out.dst_color_blend_factor =
            PipelineBlendFactor::kConstantColor;
      } else if (blend_control.color_destblend ==
                 xenos::BlendFactor::kOneMinusConstantAlpha) {
        render_target_out.dst_color_blend_factor =
            PipelineBlendFactor::kOneMinusConstantColor;
      }
    }
  } else {
    render_target_out.src_color_blend_factor = PipelineBlendFactor::kOne;
    render_target_out.dst_color_blend_factor = PipelineBlendFactor::kZero;
    render_target_out.color_blend_op = xenos::BlendOp::kAdd;
    render_target_out.src_alpha_blend_factor = PipelineBlendFactor::kOne;
    render_target_out.dst_alpha_blend_factor = PipelineBlendFactor::kZero;
    render_target_out.alpha_blend_op = xenos::BlendOp::kAdd;
  }
  render_target_out.color_write_mask = write_mask;
}

bool VulkanPipelineCache::GetCurrentStateDescription(
    const VulkanShader::VulkanTranslation* vertex_shader,
    const VulkanShader::VulkanTranslation* pixel_shader,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask,
    VulkanRenderTargetCache::RenderPassKey render_pass_key, bool zpd_total,
    PipelineDescription& description_out) const {
  description_out.Reset();

  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();

  const RegisterFile& regs = register_file_;
  auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();

  description_out.vertex_shader_hash =
      vertex_shader->shader().ucode_data_hash();
  description_out.vertex_shader_modification = vertex_shader->modification();
  if (pixel_shader) {
    description_out.pixel_shader_hash =
        pixel_shader->shader().ucode_data_hash();
    description_out.pixel_shader_modification = pixel_shader->modification();
  }
  description_out.render_pass_key = render_pass_key;
  description_out.zpd_total = uint32_t(zpd_total);
  description_out.depth_float24_convert =
      uint32_t(!pixel_shader &&
               (render_target_cache_.depth_float24_convert_in_pixel_shader() ||
                render_target_cache_.IsDrawDepthFloat24Converted()));

  // TODO(Triang3l): Implement primitive types currently using geometry shaders
  // without them.
  PipelineGeometryShader geometry_shader =
      GetCurrentGeometryShader(primitive_processing_result,
                               normalized_depth_control, normalized_color_mask);
  PipelinePrimitiveTopology primitive_topology;

  // Handle tessellated and non-tessellated draws separately.
  if (primitive_processing_result.IsTessellated()) {
    // Tessellation is enabled - use patch list topology.
    primitive_topology = PipelinePrimitiveTopology::kPatchList;

    // Get tessellation mode from registers.
    auto vgt_hos_cntl = regs.Get<reg::VGT_HOS_CNTL>();
    switch (vgt_hos_cntl.tess_mode) {
      case xenos::TessellationMode::kDiscrete:
        description_out.tessellation_mode = PipelineTessellationMode::kDiscrete;
        break;
      case xenos::TessellationMode::kContinuous:
        description_out.tessellation_mode =
            PipelineTessellationMode::kContinuous;
        break;
      case xenos::TessellationMode::kAdaptive:
        description_out.tessellation_mode = PipelineTessellationMode::kAdaptive;
        break;
      default:
        // Unknown tessellation mode, fall back to discrete.
        description_out.tessellation_mode = PipelineTessellationMode::kDiscrete;
        break;
    }

    // Determine patch type based on primitive type.
    switch (primitive_processing_result.host_primitive_type) {
      case xenos::PrimitiveType::kTriangleList:
      case xenos::PrimitiveType::kTrianglePatch:
        description_out.tessellation_patch =
            PipelineTessellationPatchType::kTriangle;
        break;
      case xenos::PrimitiveType::kQuadList:
      case xenos::PrimitiveType::kQuadPatch:
        description_out.tessellation_patch =
            PipelineTessellationPatchType::kQuad;
        break;
      default:
        XELOGE("VulkanPipelineCache: Unsupported tessellated primitive type {}",
               uint32_t(primitive_processing_result.host_primitive_type));
        return false;
    }
  } else {
    // Non-tessellated draw.
    switch (primitive_processing_result.host_primitive_type) {
      case xenos::PrimitiveType::kPointList:
        primitive_topology = PipelinePrimitiveTopology::kPointList;
        break;
      case xenos::PrimitiveType::kLineList:
      case xenos::PrimitiveType::kLineStrip:
        primitive_topology = primitive_processing_result.host_primitive_type ==
                                     xenos::PrimitiveType::kLineList
                                 ? PipelinePrimitiveTopology::kLineList
                                 : PipelinePrimitiveTopology::kLineStrip;
        break;
      case xenos::PrimitiveType::kTriangleList:
      case xenos::PrimitiveType::kTriangleFan:
      case xenos::PrimitiveType::kTriangleStrip:
        switch (primitive_processing_result.host_primitive_type) {
          case xenos::PrimitiveType::kTriangleList:
            primitive_topology = PipelinePrimitiveTopology::kTriangleList;
            break;
          case xenos::PrimitiveType::kTriangleFan:
            // The check should be performed at primitive processing time.
            assert_true(device_properties.triangleFans);
            primitive_topology = PipelinePrimitiveTopology::kTriangleFan;
            break;
          default:
            primitive_topology = PipelinePrimitiveTopology::kTriangleStrip;
            break;
        }
        break;
      case xenos::PrimitiveType::kRectangleList:
        primitive_topology = PipelinePrimitiveTopology::kTriangleList;
        break;
      case xenos::PrimitiveType::kQuadList:
        primitive_topology = PipelinePrimitiveTopology::kLineListWithAdjacency;
        break;
      default:
        // TODO(Triang3l): Remaining primitive types.
        return false;
    }
  }
  description_out.geometry_shader = geometry_shader;
  description_out.primitive_topology = primitive_topology;
  description_out.primitive_restart =
      primitive_processing_result.host_primitive_reset_enabled;

  description_out.depth_clamp_enable =
      device_properties.depthClamp &&
      draw_util::IsDepthClampedAtZPlanes(regs, raw_clipping_supported());

  // TODO(Triang3l): Tessellation.
  bool primitive_polygonal = draw_util::IsPrimitivePolygonal(regs);
  if (primitive_polygonal) {
    // Vulkan only allows the polygon mode to be set for both faces - pick the
    // most special one (more likely to represent the developer's deliberate
    // intentions - fill is very generic, wireframe is common in debug, points
    // are for pretty unusual things, but closer to debug purposes too - on the
    // Xenos, points have the lowest register value and triangles have the
    // highest) based on which faces are not culled.
    bool cull_front = pa_su_sc_mode_cntl.cull_front;
    bool cull_back = pa_su_sc_mode_cntl.cull_back;
    description_out.cull_front = cull_front;
    description_out.cull_back = cull_back;
    if (device_properties.fillModeNonSolid) {
      xenos::PolygonType polygon_type = xenos::PolygonType::kTriangles;
      if (!cull_front) {
        polygon_type =
            std::min(polygon_type, pa_su_sc_mode_cntl.polymode_front_ptype);
      }
      if (!cull_back) {
        polygon_type =
            std::min(polygon_type, pa_su_sc_mode_cntl.polymode_back_ptype);
      }
      if (pa_su_sc_mode_cntl.poly_mode != xenos::PolygonModeEnable::kDualMode) {
        polygon_type = xenos::PolygonType::kTriangles;
      }
      switch (polygon_type) {
        case xenos::PolygonType::kPoints:
          // When points are not supported, use lines instead, preserving
          // debug-like purpose.
          description_out.polygon_mode = device_properties.pointPolygons
                                             ? PipelinePolygonMode::kPoint
                                             : PipelinePolygonMode::kLine;
          break;
        case xenos::PolygonType::kLines:
          description_out.polygon_mode = PipelinePolygonMode::kLine;
          break;
        case xenos::PolygonType::kTriangles:
          description_out.polygon_mode = PipelinePolygonMode::kFill;
          break;
        default:
          assert_unhandled_case(polygon_type);
          return false;
      }
    } else {
      description_out.polygon_mode = PipelinePolygonMode::kFill;
    }
    description_out.front_face_clockwise = pa_su_sc_mode_cntl.face != 0;
  } else {
    description_out.polygon_mode = PipelinePolygonMode::kFill;
  }

  if (render_pass_key.depth_and_color_used & 1) {
    if (normalized_depth_control.z_enable) {
      description_out.depth_write_enable =
          normalized_depth_control.z_write_enable;
      description_out.depth_compare_op = normalized_depth_control.zfunc;
    } else {
      description_out.depth_compare_op = xenos::CompareFunction::kAlways;
    }
    if (normalized_depth_control.stencil_enable) {
      description_out.stencil_test_enable = 1;
      description_out.stencil_front_fail_op =
          normalized_depth_control.stencilfail;
      description_out.stencil_front_pass_op =
          normalized_depth_control.stencilzpass;
      description_out.stencil_front_depth_fail_op =
          normalized_depth_control.stencilzfail;
      description_out.stencil_front_compare_op =
          normalized_depth_control.stencilfunc;
      if (primitive_polygonal && normalized_depth_control.backface_enable) {
        description_out.stencil_back_fail_op =
            normalized_depth_control.stencilfail_bf;
        description_out.stencil_back_pass_op =
            normalized_depth_control.stencilzpass_bf;
        description_out.stencil_back_depth_fail_op =
            normalized_depth_control.stencilzfail_bf;
        description_out.stencil_back_compare_op =
            normalized_depth_control.stencilfunc_bf;
      } else {
        description_out.stencil_back_fail_op =
            description_out.stencil_front_fail_op;
        description_out.stencil_back_pass_op =
            description_out.stencil_front_pass_op;
        description_out.stencil_back_depth_fail_op =
            description_out.stencil_front_depth_fail_op;
        description_out.stencil_back_compare_op =
            description_out.stencil_front_compare_op;
      }
    }
  }

  // Color blending and write masks (filled only for the attachments present
  // in the render pass object).
  uint32_t render_pass_color_rts = render_pass_key.depth_and_color_used >> 1;
  assert_true(device_properties.independentBlend);
  // With the second output, the factors that would take the remapped
  // destination take the source, as the pixel shader modification expects.
  bool rt0_dual_source_blend = SpirvShaderTranslator::Modification(
                                   description_out.pixel_shader_modification)
                                   .pixel.rt0_dual_source_blend != 0;
  uint32_t render_pass_color_rts_remaining = render_pass_color_rts;
  uint32_t color_rt_index;
  while (
      xe::bit_scan_forward(render_pass_color_rts_remaining, &color_rt_index)) {
    render_pass_color_rts_remaining &= ~(uint32_t(1) << color_rt_index);
    auto blend_control = regs.Get<reg::RB_BLENDCONTROL>(
        reg::RB_BLENDCONTROL::rt_register_indices[color_rt_index]);
    if (!color_rt_index && rt0_dual_source_blend) {
      blend_control =
          draw_util::GetFixed16DualSourceBlendControl(blend_control);
    }
    WritePipelineRenderTargetDescription(
        blend_control, (normalized_color_mask >> (color_rt_index * 4)) & 0b1111,
        description_out.render_targets[color_rt_index]);
  }

  return true;
}

uint32_t VulkanPipelineCache::GetAlpha7e3CompanionBlends(
    const PipelineDescription& description) {
  uint32_t companions = VulkanRenderTargetCache::GetAlpha7e3Companions(
      description.render_pass_key);
  if (!companions) {
    return 0;
  }
  // All the attachments blend with the same constant.
  auto is_blend_constant = [](PipelineBlendFactor factor) {
    return factor == PipelineBlendFactor::kConstantColor ||
           factor == PipelineBlendFactor::kOneMinusConstantColor ||
           factor == PipelineBlendFactor::kConstantAlpha ||
           factor == PipelineBlendFactor::kOneMinusConstantAlpha;
  };
  bool blend_constant_used = false;
  uint32_t color_rts_remaining =
      description.render_pass_key.depth_and_color_used >> 1;
  uint32_t color_rt_index;
  while (xe::bit_scan_forward(color_rts_remaining, &color_rt_index)) {
    color_rts_remaining &= ~(uint32_t(1) << color_rt_index);
    const PipelineRenderTarget& color_rt =
        description.render_targets[color_rt_index];
    blend_constant_used |= is_blend_constant(color_rt.src_color_blend_factor) ||
                           is_blend_constant(color_rt.dst_color_blend_factor) ||
                           is_blend_constant(color_rt.src_alpha_blend_factor) ||
                           is_blend_constant(color_rt.dst_alpha_blend_factor);
  }
  uint32_t companion_blends = 0;
  uint32_t companion_index;
  while (xe::bit_scan_forward(companions, &companion_index)) {
    companions &= ~(uint32_t(1) << companion_index);
    const PipelineRenderTarget& companion_rt =
        description.render_targets[companion_index];
    PipelineBlendFactor src_factor = companion_rt.src_alpha_blend_factor;
    PipelineBlendFactor dst_factor = companion_rt.dst_alpha_blend_factor;
    auto companion_blend =
        SpirvShaderTranslator::Alpha7e3CompanionBlend::kGuest;
    switch (companion_rt.alpha_blend_op) {
      case xenos::BlendOp::kAdd:
        if (dst_factor == PipelineBlendFactor::kOneMinusSrcAlpha) {
          if (src_factor == PipelineBlendFactor::kSrcAlpha) {
            companion_blend =
                blend_constant_used
                    ? SpirvShaderTranslator::Alpha7e3CompanionBlend::kSrcAlpha
                    : SpirvShaderTranslator::Alpha7e3CompanionBlend::
                          kSrcAlphaConstant;
          } else if (src_factor == PipelineBlendFactor::kOne) {
            companion_blend =
                SpirvShaderTranslator::Alpha7e3CompanionBlend::kPremultiplied;
          }
        } else if (dst_factor == PipelineBlendFactor::kZero &&
                   src_factor == PipelineBlendFactor::kSrcAlpha) {
          companion_blend =
              SpirvShaderTranslator::Alpha7e3CompanionBlend::kSrcAlphaOnly;
        }
        break;
      case xenos::BlendOp::kMin:
      case xenos::BlendOp::kMax:
        if (src_factor == PipelineBlendFactor::kOne &&
            dst_factor == PipelineBlendFactor::kOne) {
          companion_blend =
              SpirvShaderTranslator::Alpha7e3CompanionBlend::kMinMax;
        }
        break;
      default:
        break;
    }
    companion_blends |= uint32_t(companion_blend) << (companion_index * 3);
  }
  return companion_blends;
}

bool VulkanPipelineCache::ArePipelineRequirementsMet(
    const PipelineDescription& description) const {
  if (description.zpd_total && !zpd_hybrid_supported_) {
    return false;
  }

  SpirvShaderTranslator::Modification vertex_shader_modification(
      description.vertex_shader_modification);
  VkShaderStageFlags vertex_shader_stage =
      Shader::IsHostVertexShaderTypeDomain(
          vertex_shader_modification.vertex.host_vertex_shader_type)
          ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT
          : VK_SHADER_STAGE_VERTEX_BIT;
  if (!(guest_shader_vertex_stages_ & vertex_shader_stage)) {
    return false;
  }

  // Clip and cull distances from the raw position, possibly in pipeline
  // storage from another device.
  if (((vertex_shader_modification.vertex.z_clip_distances ||
        vertex_shader_modification.vertex.guard_band_clip_distances) &&
       !raw_clipping_supported()) ||
      (vertex_shader_modification.vertex.discard_band_cull_distances &&
       !cull_distances_supported())) {
    return false;
  }

  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();

  if (!device_properties.geometryShader &&
      description.geometry_shader != PipelineGeometryShader::kNone) {
    return false;
  }

  if (!device_properties.dualSrcBlend &&
      SpirvShaderTranslator::Modification(description.pixel_shader_modification)
          .pixel.rt0_dual_source_blend) {
    return false;
  }

  // Possibly in pipeline storage from another device.
  if ((description.render_pass_key.alpha_7e3_companions &&
       !render_target_cache_.alpha_7e3_companions_supported()) ||
      (description.render_pass_key.color_float16_as_unorm16 &&
       !render_target_cache_.float16_as_unorm16_supported())) {
    return false;
  }

  if (!device_properties.triangleFans &&
      description.primitive_topology ==
          PipelinePrimitiveTopology::kTriangleFan) {
    return false;
  }

  if (!device_properties.depthClamp && description.depth_clamp_enable) {
    return false;
  }

  if (!device_properties.pointPolygons &&
      description.polygon_mode == PipelinePolygonMode::kPoint) {
    return false;
  }

  if (!device_properties.fillModeNonSolid &&
      description.polygon_mode != PipelinePolygonMode::kFill) {
    return false;
  }

  assert_true(device_properties.independentBlend);

  if (!device_properties.constantAlphaColorBlendFactors) {
    uint32_t color_rts_remaining =
        description.render_pass_key.depth_and_color_used >> 1;
    uint32_t color_rt_index;
    while (xe::bit_scan_forward(color_rts_remaining, &color_rt_index)) {
      color_rts_remaining &= ~(uint32_t(1) << color_rt_index);
      const PipelineRenderTarget& color_rt =
          description.render_targets[color_rt_index];
      if (color_rt.src_color_blend_factor ==
              PipelineBlendFactor::kConstantAlpha ||
          color_rt.src_color_blend_factor ==
              PipelineBlendFactor::kOneMinusConstantAlpha ||
          color_rt.dst_color_blend_factor ==
              PipelineBlendFactor::kConstantAlpha ||
          color_rt.dst_color_blend_factor ==
              PipelineBlendFactor::kOneMinusConstantAlpha) {
        return false;
      }
    }
  }

  return true;
}

VkShaderModule VulkanPipelineCache::GetGeometryShader(GeometryShaderKey key) {
  auto it = geometry_shaders_.find(key);
  if (it != geometry_shaders_.end()) {
    return it->second;
  }

  std::vector<unsigned int> shader_code =
      BuildGuestPrimitiveGeometryShaderSpirv(
          BuiltinGeometryShaderType(uint32_t(key.type)), key.interpolator_count,
          key.user_clip_plane_count, bool(key.user_clip_plane_cull),
          bool(key.z_clip_distances), bool(key.guard_band_clip_distances),
          bool(key.discard_band_cull_distances), bool(key.has_vertex_kill_and),
          bool(key.has_point_size), bool(key.has_point_coordinates),
          bool(key.precise_interpolation), bool(key.flat_interpolator_copies),
          key.bounds_interpolator ? key.bounds_interpolator - 1 : UINT32_MAX,
          spirv_version_, denorm_flush_to_zero_float32_,
          signed_zero_inf_nan_preserve_float32_, rounding_mode_rte_float32_);

  // With --dump_shaders, write the built-in GS SPIR-V for signature checks.
  if (!cvars::dump_shaders.empty() && !shader_code.empty()) {
    std::filesystem::path dir = std::filesystem::absolute(cvars::dump_shaders);
    std::filesystem::create_directories(dir);
    std::filesystem::path spirv_path =
        dir / fmt::format("shader_geometry_{:08X}.spirv.bin.geom", key.key);
    if (FILE* spirv_file = xe::filesystem::OpenFile(spirv_path, "wb")) {
      fwrite(shader_code.data(), sizeof(uint32_t), shader_code.size(),
             spirv_file);
      fclose(spirv_file);
    }
  }

  // Create the shader module, and store the handle even if creation fails not
  // to try to create it again later.
  VkShaderModule shader_module = ui::vulkan::util::CreateShaderModule(
      command_processor_.GetVulkanDevice(),
      reinterpret_cast<const uint32_t*>(shader_code.data()),
      sizeof(uint32_t) * shader_code.size());
  if (shader_module == VK_NULL_HANDLE) {
    XELOGE(
        "VulkanPipelineCache: Failed to create the primitive type geometry "
        "shader 0x{:08X}",
        key.key);
  }
  geometry_shaders_.emplace(key, shader_module);
  return shader_module;
}

VkShaderModule VulkanPipelineCache::GetTessellationControlShader(
    PipelineTessellationMode mode, PipelineTessellationPatchType patch_type,
    bool use_control_point_count) const {
  if (mode == PipelineTessellationMode::kNone ||
      patch_type == PipelineTessellationPatchType::kNone) {
    return VK_NULL_HANDLE;
  }

  switch (mode) {
    case PipelineTessellationMode::kDiscrete:
      if (patch_type == PipelineTessellationPatchType::kTriangle) {
        return use_control_point_count ? discrete_triangle_3cp_hs_
                                       : discrete_triangle_1cp_hs_;
      } else {
        return use_control_point_count ? discrete_quad_4cp_hs_
                                       : discrete_quad_1cp_hs_;
      }
    case PipelineTessellationMode::kContinuous:
      if (patch_type == PipelineTessellationPatchType::kTriangle) {
        return use_control_point_count ? continuous_triangle_3cp_hs_
                                       : continuous_triangle_1cp_hs_;
      } else {
        return use_control_point_count ? continuous_quad_4cp_hs_
                                       : continuous_quad_1cp_hs_;
      }
    case PipelineTessellationMode::kAdaptive:
      // Adaptive mode always uses per-corner control points.
      if (patch_type == PipelineTessellationPatchType::kTriangle) {
        return adaptive_triangle_hs_;
      } else {
        return adaptive_quad_hs_;
      }
    default:
      return VK_NULL_HANDLE;
  }
}

VkShaderModule VulkanPipelineCache::GetTessellationVertexShader(
    PipelineTessellationMode mode) const {
  if (mode == PipelineTessellationMode::kNone) {
    return VK_NULL_HANDLE;
  }
  // Adaptive mode reads edge factors from index buffer; other modes pass
  // vertex indices.
  return (mode == PipelineTessellationMode::kAdaptive)
             ? tessellation_adaptive_vs_
             : tessellation_indexed_vs_;
}

VkShaderModule VulkanPipelineCache::GetPlaceholderFragmentShader(
    const PipelineCreationArguments& creation_arguments,
    bool allow_debug_color) const {
  if (allow_debug_color && cvars::async_shader_vs_interpreter_debug_color &&
      placeholder_color_pixel_shader_ != VK_NULL_HANDLE) {
    return placeholder_color_pixel_shader_;
  }
  return placeholder_pixel_shader_;
}

bool VulkanPipelineCache::EnsurePipelineCreatedWithInterpreterPlaceholder(
    const PipelineCreationArguments& creation_arguments) {
  // The interpreter outputs only the position, which none of the geometry
  // shaders can take.
  PipelineCreationArguments interpreter_arguments = creation_arguments;
  interpreter_arguments.geometry_shader = VK_NULL_HANDLE;
  return EnsurePipelineCreated(
      interpreter_arguments,
      GetPlaceholderFragmentShader(interpreter_arguments,
                                   /*allow_debug_color=*/true),
      ucode_interpreter_vs_);
}

bool VulkanPipelineCache::EnsurePipelineCreated(
    const PipelineCreationArguments& creation_arguments,
    VkShaderModule fragment_shader_override,
    VkShaderModule vertex_shader_override,
    VkPipeline* out_unpublished_pipeline) {
  if (out_unpublished_pipeline) {
    // Defined on every path below, including the early returns.
    *out_unpublished_pipeline = VK_NULL_HANDLE;
  }
  // Check if we already have a pipeline.
  // If it's a placeholder and we're not creating another placeholder,
  // we need to replace it with the real pipeline.
  VkPipeline existing_pipeline =
      creation_arguments.pipeline->second.pipeline.load(
          std::memory_order_acquire);
  bool is_placeholder = creation_arguments.pipeline->second.is_placeholder.load(
      std::memory_order_acquire);
  bool creating_placeholder = fragment_shader_override != VK_NULL_HANDLE;

  if (existing_pipeline != VK_NULL_HANDLE &&
      !creation_arguments.texture_state_pipeline) {
    if (!is_placeholder || creating_placeholder) {
      // Already have a real pipeline, or trying to create another placeholder.
      return true;
    }
    // Have a placeholder, and we're creating the real pipeline to replace it.
  }

  // This function preferably should validate the description to prevent
  // unsupported behavior that may be dangerous/crashing because pipelines can
  // be created from the disk storage.

  if (creation_arguments.pixel_shader) {
    XELOGGPU("Creating graphics pipeline state with VS {:016X}, PS {:016X}",
             creation_arguments.vertex_shader->shader().ucode_data_hash(),
             creation_arguments.pixel_shader->shader().ucode_data_hash());
  } else {
    XELOGGPU("Creating graphics pipeline state with VS {:016X}",
             creation_arguments.vertex_shader->shader().ucode_data_hash());
  }

  const PipelineDescription& description = creation_arguments.pipeline->first;
  if (!ArePipelineRequirementsMet(description)) {
    assert_always(
        "When creating a new pipeline, the description must not require "
        "unsupported features, and when loading the pipeline storage, "
        "pipelines with unsupported features must be filtered out");
    return false;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();

  bool is_tessellated =
      description.tessellation_mode != PipelineTessellationMode::kNone;

  // Up to 5 shader stages: VS, TCS, TES, GS, FS.
  std::array<VkPipelineShaderStageCreateInfo, 5> shader_stages;
  uint32_t shader_stage_count = 0;

  // Vertex shader or tessellation evaluation shader. The interpreter
  // placeholder substitutes its own fixed VS module, so the guest VS is
  // intentionally not translated yet in that case.
  if (vertex_shader_override == VK_NULL_HANDLE) {
    assert_true(creation_arguments.vertex_shader->is_translated());
    if (!creation_arguments.vertex_shader->is_valid()) {
      return false;
    }
  }

  if (is_tessellated) {
    // For tessellation: use our pre-compiled VS for passing data to TCS,
    // then TCS (hull shader), then the translated Xenos vertex shader as TES
    // (domain shader).

    // Tessellation vertex shader (passes indices to TCS).
    VkPipelineShaderStageCreateInfo& shader_stage_tess_vs =
        shader_stages[shader_stage_count++];
    shader_stage_tess_vs.sType =
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_tess_vs.pNext = nullptr;
    shader_stage_tess_vs.flags = 0;
    shader_stage_tess_vs.stage = VK_SHADER_STAGE_VERTEX_BIT;
    shader_stage_tess_vs.module = creation_arguments.tessellation_vertex_shader;
    shader_stage_tess_vs.pName = "main";
    shader_stage_tess_vs.pSpecializationInfo = nullptr;

    // Tessellation control shader (hull shader).
    VkPipelineShaderStageCreateInfo& shader_stage_tcs =
        shader_stages[shader_stage_count++];
    shader_stage_tcs.sType =
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_tcs.pNext = nullptr;
    shader_stage_tcs.flags = 0;
    shader_stage_tcs.stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
    shader_stage_tcs.module = creation_arguments.tessellation_control_shader;
    shader_stage_tcs.pName = "main";
    shader_stage_tcs.pSpecializationInfo = nullptr;

    // Tessellation evaluation shader (domain shader) - the translated Xenos
    // vertex shader.
    VkPipelineShaderStageCreateInfo& shader_stage_tes =
        shader_stages[shader_stage_count++];
    shader_stage_tes.sType =
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_tes.pNext = nullptr;
    shader_stage_tes.flags = 0;
    shader_stage_tes.stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
    // GetOrCreateShaderModule, not shader_module(): the module is created
    // lazily after is_translated() is set, and another thread may have
    // translated the VS without creating the module yet, so shader_module()
    // could still be null.
    shader_stage_tes.module =
        creation_arguments.vertex_shader->GetOrCreateShaderModule();
    if (shader_stage_tes.module == VK_NULL_HANDLE) {
      return false;
    }
    shader_stage_tes.pName = "main";
    shader_stage_tes.pSpecializationInfo = nullptr;
  } else {
    // Non-tessellated: standard vertex shader.
    VkPipelineShaderStageCreateInfo& shader_stage_vertex =
        shader_stages[shader_stage_count++];
    shader_stage_vertex.sType =
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_vertex.pNext = nullptr;
    shader_stage_vertex.flags = 0;
    shader_stage_vertex.stage = VK_SHADER_STAGE_VERTEX_BIT;
    // GetOrCreateShaderModule, not shader_module() - see the TES note above.
    shader_stage_vertex.module =
        vertex_shader_override != VK_NULL_HANDLE
            ? vertex_shader_override
            : creation_arguments.vertex_shader->GetOrCreateShaderModule();
    if (shader_stage_vertex.module == VK_NULL_HANDLE) {
      return false;
    }
    shader_stage_vertex.pName = "main";
    shader_stage_vertex.pSpecializationInfo = nullptr;
  }

  // Geometry shader.
  if (creation_arguments.geometry_shader != VK_NULL_HANDLE) {
    VkPipelineShaderStageCreateInfo& shader_stage_geometry =
        shader_stages[shader_stage_count++];
    shader_stage_geometry.sType =
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_geometry.pNext = nullptr;
    shader_stage_geometry.flags = 0;
    shader_stage_geometry.stage = VK_SHADER_STAGE_GEOMETRY_BIT;
    shader_stage_geometry.module = creation_arguments.geometry_shader;
    shader_stage_geometry.pName = "main";
    shader_stage_geometry.pSpecializationInfo = nullptr;
  }
  // Fragment shader.
  VkPipelineShaderStageCreateInfo& shader_stage_fragment =
      shader_stages[shader_stage_count++];
  shader_stage_fragment.sType =
      VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  shader_stage_fragment.pNext = nullptr;
  shader_stage_fragment.flags = 0;
  shader_stage_fragment.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  shader_stage_fragment.module = VK_NULL_HANDLE;
  shader_stage_fragment.pName = "main";
  shader_stage_fragment.pSpecializationInfo = nullptr;
  // The dwords of the texture state, with their indices as the constant IDs.
  std::array<VkSpecializationMapEntry,
             sizeof(SpirvShaderTranslator::TextureStateSpecialization) /
                 sizeof(uint32_t)>
      texture_state_specialization_entries;
  VkSpecializationInfo texture_state_specialization;
  if (creation_arguments.texture_state_pipeline) {
    for (uint32_t i = 0; i < texture_state_specialization_entries.size(); ++i) {
      VkSpecializationMapEntry& entry = texture_state_specialization_entries[i];
      entry.constantID = i;
      entry.offset = uint32_t(sizeof(uint32_t) * i);
      entry.size = sizeof(uint32_t);
    }
    texture_state_specialization.mapEntryCount =
        uint32_t(texture_state_specialization_entries.size());
    texture_state_specialization.pMapEntries =
        texture_state_specialization_entries.data();
    texture_state_specialization.dataSize =
        sizeof(creation_arguments.texture_state_pipeline->texture_state);
    texture_state_specialization.pData =
        &creation_arguments.texture_state_pipeline->texture_state;
    shader_stage_fragment.pSpecializationInfo = &texture_state_specialization;
  }
  // Whether the fragment shader converts the depth to float24 per sample.
  bool fragment_float24_depth_per_sample = false;
  if (fragment_shader_override != VK_NULL_HANDLE) {
    // Use the override shader (for placeholder pipelines).
    shader_stage_fragment.module = fragment_shader_override;
  } else if (creation_arguments.pixel_shader) {
    assert_true(creation_arguments.pixel_shader->is_translated());
    if (!creation_arguments.pixel_shader->is_valid()) {
      return false;
    }
    shader_stage_fragment.module =
        creation_arguments.pixel_shader->GetOrCreateShaderModule();
    if (shader_stage_fragment.module == VK_NULL_HANDLE) {
      return false;
    }
    using DepthStencilMode =
        SpirvShaderTranslator::Modification::DepthStencilMode;
    DepthStencilMode depth_stencil_mode =
        SpirvShaderTranslator::Modification(
            description.pixel_shader_modification)
            .pixel.depth_stencil_mode;
    fragment_float24_depth_per_sample =
        !creation_arguments.pixel_shader->shader().writes_depth() &&
        (depth_stencil_mode == DepthStencilMode::kFloat24Truncating ||
         depth_stencil_mode == DepthStencilMode::kFloat24Rounding ||
         depth_stencil_mode ==
             DepthStencilMode::kFloat24TruncatingPolygonOffset ||
         depth_stencil_mode == DepthStencilMode::kFloat24RoundingPolygonOffset);
  } else {
    if (description.zpd_total) {
      // Native ZPD query without a guest pixel shader.
      // Coverage still has to be counted.
      shader_stage_fragment.module = zpd_total_depth_only_fragment_shader_;
      if (description.depth_float24_convert &&
          (description.depth_write_enable ||
           description.depth_compare_op != xenos::CompareFunction::kAlways) &&
          (description.render_pass_key.depth_and_color_used & 0b1) &&
          description.render_pass_key.depth_format ==
              xenos::DepthRenderTargetFormat::kD24FS8) {
        shader_stage_fragment.module =
            render_target_cache_.depth_float24_round()
                ? zpd_total_float24_round_fragment_shader_
                : zpd_total_float24_truncate_fragment_shader_;
        fragment_float24_depth_per_sample = true;
      }
    } else if (description.depth_float24_convert &&
               (description.depth_write_enable ||
                description.depth_compare_op !=
                    xenos::CompareFunction::kAlways) &&
               (description.render_pass_key.depth_and_color_used & 0b1) &&
               description.render_pass_key.depth_format ==
                   xenos::DepthRenderTargetFormat::kD24FS8) {
      // No guest pixel shader, but depth matters and the host buffer is
      // float24 - bind a substitute that converts gl_FragCoord.z so the
      // depth buffer encoding stays consistent with PS-converted draws.
      shader_stage_fragment.module = render_target_cache_.depth_float24_round()
                                         ? float24_round_fragment_shader_
                                         : float24_truncate_fragment_shader_;
      fragment_float24_depth_per_sample = true;
    } else if (!description.depth_write_enable) {
      // Bind an empty PS to force rasterization.
      // D3D drops PS-less draws without depth/stencil writes,
      // breaking occlusion queries (4541096E, 5553083B).
      // Vulkan stencil write mask is dynamic state. Only check depth.
      shader_stage_fragment.module = depth_only_fragment_shader_;
    }
  }
  if (shader_stage_fragment.module == VK_NULL_HANDLE) {
    --shader_stage_count;
  }

  VkPipelineVertexInputStateCreateInfo vertex_input_state = {};
  vertex_input_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

  VkPipelineInputAssemblyStateCreateInfo input_assembly_state;
  input_assembly_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly_state.pNext = nullptr;
  input_assembly_state.flags = 0;
  switch (description.primitive_topology) {
    case PipelinePrimitiveTopology::kPointList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kLineList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kLineStrip:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
      break;
    case PipelinePrimitiveTopology::kTriangleList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kTriangleStrip:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
      break;
    case PipelinePrimitiveTopology::kTriangleFan:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
      break;
    case PipelinePrimitiveTopology::kLineListWithAdjacency:
      input_assembly_state.topology =
          VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kPatchList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    default:
      assert_unhandled_case(description.primitive_topology);
      return false;
  }
  input_assembly_state.primitiveRestartEnable =
      description.primitive_restart ? VK_TRUE : VK_FALSE;

  VkPipelineViewportStateCreateInfo viewport_state;
  viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewport_state.pNext = nullptr;
  viewport_state.flags = 0;
  viewport_state.viewportCount = 1;
  viewport_state.pViewports = nullptr;
  viewport_state.scissorCount = 1;
  viewport_state.pScissors = nullptr;

  VkPipelineRasterizationStateCreateInfo rasterization_state = {};
  rasterization_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rasterization_state.depthClampEnable =
      description.depth_clamp_enable ? VK_TRUE : VK_FALSE;
  switch (description.polygon_mode) {
    case PipelinePolygonMode::kFill:
      rasterization_state.polygonMode = VK_POLYGON_MODE_FILL;
      break;
    case PipelinePolygonMode::kLine:
      rasterization_state.polygonMode = VK_POLYGON_MODE_LINE;
      break;
    case PipelinePolygonMode::kPoint:
      rasterization_state.polygonMode = VK_POLYGON_MODE_POINT;
      break;
    default:
      assert_unhandled_case(description.polygon_mode);
      return false;
  }
  rasterization_state.cullMode = VK_CULL_MODE_NONE;
  if (description.cull_front) {
    rasterization_state.cullMode |= VK_CULL_MODE_FRONT_BIT;
  }
  if (description.cull_back) {
    rasterization_state.cullMode |= VK_CULL_MODE_BACK_BIT;
  }
  rasterization_state.frontFace = description.front_face_clockwise
                                      ? VK_FRONT_FACE_CLOCKWISE
                                      : VK_FRONT_FACE_COUNTER_CLOCKWISE;
  // Depth bias is dynamic (even toggling - pipeline creation is expensive).
  // "If no depth attachment is present, r is undefined" in the depth bias
  // formula, though Z has no effect on anything if a depth attachment is not
  // used (the guest shader can't access Z), enabling only when there's a
  // depth / stencil attachment for correctness.
  rasterization_state.depthBiasEnable =
      (description.render_pass_key.depth_and_color_used & 0b1) ? VK_TRUE
                                                               : VK_FALSE;
  // TODO(Triang3l): Wide lines.
  rasterization_state.lineWidth = 1.0f;

  VkSampleMask sample_mask = UINT32_MAX;
  VkPipelineMultisampleStateCreateInfo multisample_state = {};
  multisample_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  bool subpass_has_attachments =
      description.render_pass_key.depth_and_color_used != 0;
  if (description.render_pass_key.msaa_samples == xenos::MsaaSamples::k2X &&
      !render_target_cache_.IsMsaa2xSupported(subpass_has_attachments)) {
    multisample_state.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
    // Using samples 0 and 3 as 0 and 1 for 2x (see
    // GetHostSampleXenosPositions).
    sample_mask = 0b1001;
    // TODO(Triang3l): Research sample mask behavior without attachments (in
    // Direct3D, it's completely ignored in this case).
    multisample_state.pSampleMask = &sample_mask;
  } else {
    multisample_state.rasterizationSamples = VkSampleCountFlagBits(
        uint32_t(1) << uint32_t(description.render_pass_key.msaa_samples));
  }
  // Float24 depth must be the fixed function depth of each sample. The Sample
  // decoration of FragCoord alone doesn't make every driver shade per sample.
  if (fragment_float24_depth_per_sample &&
      multisample_state.rasterizationSamples != VK_SAMPLE_COUNT_1_BIT) {
    multisample_state.sampleShadingEnable = VK_TRUE;
    multisample_state.minSampleShading = 1.0f;
  }

  VkPipelineSampleLocationsStateCreateInfoEXT sample_locations_state;
  const VkSampleLocationsInfoEXT* sample_locations_info =
      render_target_cache_.GetSampleLocationsInfo(
          description.render_pass_key.msaa_samples, subpass_has_attachments);
  if (sample_locations_info) {
    sample_locations_state.sType =
        VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT;
    sample_locations_state.pNext = nullptr;
    sample_locations_state.sampleLocationsEnable = VK_TRUE;
    sample_locations_state.sampleLocationsInfo = *sample_locations_info;
    multisample_state.pNext = &sample_locations_state;
  }

  VkPipelineDepthStencilStateCreateInfo depth_stencil_state = {};
  depth_stencil_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  depth_stencil_state.pNext = nullptr;
  if (description.depth_write_enable ||
      description.depth_compare_op != xenos::CompareFunction::kAlways) {
    depth_stencil_state.depthTestEnable = VK_TRUE;
    depth_stencil_state.depthWriteEnable =
        description.depth_write_enable ? VK_TRUE : VK_FALSE;
    depth_stencil_state.depthCompareOp = VkCompareOp(
        uint32_t(VK_COMPARE_OP_NEVER) + uint32_t(description.depth_compare_op));
  }
  if (description.stencil_test_enable) {
    depth_stencil_state.stencilTestEnable = VK_TRUE;
    depth_stencil_state.front.failOp =
        VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                    uint32_t(description.stencil_front_fail_op));
    depth_stencil_state.front.passOp =
        VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                    uint32_t(description.stencil_front_pass_op));
    depth_stencil_state.front.depthFailOp =
        VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                    uint32_t(description.stencil_front_depth_fail_op));
    depth_stencil_state.front.compareOp =
        VkCompareOp(uint32_t(VK_COMPARE_OP_NEVER) +
                    uint32_t(description.stencil_front_compare_op));
    depth_stencil_state.back.failOp =
        VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                    uint32_t(description.stencil_back_fail_op));
    depth_stencil_state.back.passOp =
        VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                    uint32_t(description.stencil_back_pass_op));
    depth_stencil_state.back.depthFailOp =
        VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                    uint32_t(description.stencil_back_depth_fail_op));
    depth_stencil_state.back.compareOp =
        VkCompareOp(uint32_t(VK_COMPARE_OP_NEVER) +
                    uint32_t(description.stencil_back_compare_op));
  }

  VkPipelineColorBlendStateCreateInfo color_blend_state = {};
  color_blend_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  VkPipelineColorBlendAttachmentState
      color_blend_attachments[2 * xenos::kMaxColorRenderTargets] = {};
  uint32_t color_rts_used =
      description.render_pass_key.depth_and_color_used >> 1;
  uint32_t alpha_7e3_companions =
      VulkanRenderTargetCache::GetAlpha7e3Companions(
          description.render_pass_key);
  {
    static constexpr VkBlendFactor kBlendFactorMap[] = {
        VK_BLEND_FACTOR_ZERO,
        VK_BLEND_FACTOR_ONE,
        VK_BLEND_FACTOR_SRC_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_DST_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_CONSTANT_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_CONSTANT_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
    };
    // 8 entries for safety since 3 bits from the guest are passed directly.
    static constexpr VkBlendOp kBlendOpMap[] = {VK_BLEND_OP_ADD,
                                                VK_BLEND_OP_SUBTRACT,
                                                VK_BLEND_OP_MIN,
                                                VK_BLEND_OP_MAX,
                                                VK_BLEND_OP_REVERSE_SUBTRACT,
                                                VK_BLEND_OP_ADD,
                                                VK_BLEND_OP_ADD,
                                                VK_BLEND_OP_ADD};
    // Check if the shader pre-multiplies by blend factors for MIN/MAX.
    SpirvShaderTranslator::Modification pixel_shader_modification(
        description.pixel_shader_modification);
    bool rt0_rgb_premult =
        pixel_shader_modification.pixel.rt0_rgb_premult_src_alpha != 0;
    bool rt0_a_premult =
        pixel_shader_modification.pixel.rt0_a_premult_src_alpha != 0;
    // The placeholder shader has no second output.
    bool rt0_dual_source_blend =
        pixel_shader_modification.pixel.rt0_dual_source_blend &&
        fragment_shader_override == VK_NULL_HANDLE;

    uint32_t color_rts_remaining = color_rts_used;
    uint32_t color_rt_index;
    while (xe::bit_scan_forward(color_rts_remaining, &color_rt_index)) {
      color_rts_remaining &= ~(uint32_t(1) << color_rt_index);
      VkPipelineColorBlendAttachmentState& color_blend_attachment =
          color_blend_attachments[color_rt_index];
      const PipelineRenderTarget& color_rt =
          description.render_targets[color_rt_index];
      if (color_rt.src_color_blend_factor != PipelineBlendFactor::kOne ||
          color_rt.dst_color_blend_factor != PipelineBlendFactor::kZero ||
          color_rt.color_blend_op != xenos::BlendOp::kAdd ||
          color_rt.src_alpha_blend_factor != PipelineBlendFactor::kOne ||
          color_rt.dst_alpha_blend_factor != PipelineBlendFactor::kZero ||
          color_rt.alpha_blend_op != xenos::BlendOp::kAdd) {
        color_blend_attachment.blendEnable = VK_TRUE;
        color_blend_attachment.srcColorBlendFactor =
            kBlendFactorMap[uint32_t(color_rt.src_color_blend_factor)];
        color_blend_attachment.dstColorBlendFactor =
            kBlendFactorMap[uint32_t(color_rt.dst_color_blend_factor)];
        color_blend_attachment.colorBlendOp =
            kBlendOpMap[uint32_t(color_rt.color_blend_op)];
        color_blend_attachment.srcAlphaBlendFactor =
            kBlendFactorMap[uint32_t(color_rt.src_alpha_blend_factor)];
        color_blend_attachment.dstAlphaBlendFactor =
            kBlendFactorMap[uint32_t(color_rt.dst_alpha_blend_factor)];
        color_blend_attachment.alphaBlendOp =
            kBlendOpMap[uint32_t(color_rt.alpha_blend_op)];

        // If the shader pre-multiplies by the source blend factor for RT0
        // MIN/MAX, set the pipeline source factor to ONE since it's already
        // applied in the shader.
        if (color_rt_index == 0) {
          if (rt0_rgb_premult) {
            color_blend_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
          }
          if (rt0_a_premult) {
            color_blend_attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
          }
          // Source factors from the shader's output without the remap to
          // SNORM.
          if (rt0_dual_source_blend) {
            for (VkBlendFactor* factor :
                 {&color_blend_attachment.srcColorBlendFactor,
                  &color_blend_attachment.dstColorBlendFactor,
                  &color_blend_attachment.srcAlphaBlendFactor,
                  &color_blend_attachment.dstAlphaBlendFactor}) {
              switch (*factor) {
                case VK_BLEND_FACTOR_SRC_COLOR:
                  *factor = VK_BLEND_FACTOR_SRC1_COLOR;
                  break;
                case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
                  *factor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
                  break;
                case VK_BLEND_FACTOR_SRC_ALPHA:
                  *factor = VK_BLEND_FACTOR_SRC1_ALPHA;
                  break;
                case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
                  *factor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
                  break;
                default:
                  break;
              }
            }
          }
        }
      }
      // Not writing an output leaves the target undefined, not unchanged.
      color_blend_attachment.colorWriteMask =
          fragment_shader_override != VK_NULL_HANDLE &&
                  fragment_shader_override == placeholder_pixel_shader_
              ? 0
              : VkColorComponentFlags(color_rt.color_write_mask);
    }
  }
  color_blend_state.attachmentCount = 32 - xe::lzcnt(color_rts_used);
  // The 2-bit alpha companions blend the alpha like their render targets,
  // where the shader writes them.
  uint32_t shader_alpha_7e3_companions =
      fragment_shader_override == VK_NULL_HANDLE
          ? SpirvShaderTranslator::Modification(
                description.pixel_shader_modification)
                .pixel.alpha_7e3_companions
          : 0;
  uint32_t alpha_7e3_companion_blends = GetAlpha7e3CompanionBlends(description);
  uint32_t alpha_7e3_companions_remaining = alpha_7e3_companions;
  uint32_t alpha_7e3_companion_index;
  while (xe::bit_scan_forward(alpha_7e3_companions_remaining,
                              &alpha_7e3_companion_index)) {
    alpha_7e3_companions_remaining &=
        ~(uint32_t(1) << alpha_7e3_companion_index);
    VkPipelineColorBlendAttachmentState& companion_blend_attachment =
        color_blend_attachments[xenos::kMaxColorRenderTargets +
                                alpha_7e3_companion_index];
    companion_blend_attachment =
        color_blend_attachments[alpha_7e3_companion_index];
    companion_blend_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    companion_blend_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    companion_blend_attachment.colorBlendOp = VK_BLEND_OP_ADD;
    // The shader writes the source for these.
    switch (SpirvShaderTranslator::Alpha7e3CompanionBlend(
        (alpha_7e3_companion_blends >> (alpha_7e3_companion_index * 3)) &
        0b111)) {
      case SpirvShaderTranslator::Alpha7e3CompanionBlend::kSrcAlpha:
      case SpirvShaderTranslator::Alpha7e3CompanionBlend::kSrcAlphaOnly:
        companion_blend_attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        break;
      case SpirvShaderTranslator::Alpha7e3CompanionBlend::kSrcAlphaConstant:
        companion_blend_attachment.srcAlphaBlendFactor =
            VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        companion_blend_attachment.dstAlphaBlendFactor =
            VK_BLEND_FACTOR_CONSTANT_ALPHA;
        break;
      case SpirvShaderTranslator::Alpha7e3CompanionBlend::kPremultiplied:
        companion_blend_attachment.dstAlphaBlendFactor =
            VK_BLEND_FACTOR_DST_ALPHA;
        break;
      default:
        break;
    }
    if (!(shader_alpha_7e3_companions &
          (uint32_t(1) << alpha_7e3_companion_index))) {
      companion_blend_attachment.colorWriteMask = 0;
    }
    companion_blend_attachment.colorWriteMask &= VK_COLOR_COMPONENT_A_BIT;
    color_blend_state.attachmentCount =
        xenos::kMaxColorRenderTargets + alpha_7e3_companion_index + 1;
  }
  color_blend_state.pAttachments = color_blend_attachments;

  std::array<VkDynamicState, 7> dynamic_states;
  VkPipelineDynamicStateCreateInfo dynamic_state;
  dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dynamic_state.pNext = nullptr;
  dynamic_state.flags = 0;
  dynamic_state.dynamicStateCount = 0;
  dynamic_state.pDynamicStates = dynamic_states.data();
  // Regardless of whether some of this state actually has any effect on the
  // pipeline, marking all as dynamic because otherwise, binding any pipeline
  // with such state not marked as dynamic will cause the dynamic state to be
  // invalidated (again, even if it has no effect).
  dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_VIEWPORT;
  dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_SCISSOR;
  dynamic_states[dynamic_state.dynamicStateCount++] =
      VK_DYNAMIC_STATE_DEPTH_BIAS;
  dynamic_states[dynamic_state.dynamicStateCount++] =
      VK_DYNAMIC_STATE_BLEND_CONSTANTS;
  dynamic_states[dynamic_state.dynamicStateCount++] =
      VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
  dynamic_states[dynamic_state.dynamicStateCount++] =
      VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
  dynamic_states[dynamic_state.dynamicStateCount++] =
      VK_DYNAMIC_STATE_STENCIL_REFERENCE;

  // Tessellation state (only used when tessellation is active).
  VkPipelineTessellationStateCreateInfo tessellation_state = {};
  tessellation_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
  if (is_tessellated) {
    // Determine patch control point count based on mode and patch type.
    // For adaptive mode, we use the actual patch corner count (3 for triangles,
    // 4 for quads) since each control point has its own edge factor.
    // For discrete/continuous modes, we use 1 control point (the Xenos vertex
    // shader receives the patch index and computes all corners internally).
    if (description.tessellation_mode == PipelineTessellationMode::kAdaptive) {
      tessellation_state.patchControlPoints =
          (description.tessellation_patch ==
           PipelineTessellationPatchType::kTriangle)
              ? 3
              : 4;
    } else {
      tessellation_state.patchControlPoints = 1;
    }
  }

  // Dynamic rendering support (VK_KHR_dynamic_rendering / Vulkan 1.3).
  VkPipelineRenderingCreateInfo pipeline_rendering_create_info = {};
  VkFormat color_attachment_formats[2 * xenos::kMaxColorRenderTargets] = {};
  bool use_dynamic_rendering = cvars::vulkan_dynamic_rendering &&
                               vulkan_device->properties().dynamicRendering;

  if (use_dynamic_rendering) {
    pipeline_rendering_create_info.sType =
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    VulkanRenderTargetCache::RenderPassKey key =
        creation_arguments.render_pass_key;

    // Set up color attachment formats.
    uint32_t color_attachment_count = 0;
    for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      if (key.depth_and_color_used & (1 << (1 + i))) {
        color_attachment_formats[i] =
            render_target_cache_.GetRenderPassColorVulkanFormat(key, i);
        color_attachment_count = i + 1;
      }
    }
    uint32_t alpha_7e3_companions =
        VulkanRenderTargetCache::GetAlpha7e3Companions(key);
    for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      if (alpha_7e3_companions & (uint32_t(1) << i)) {
        color_attachment_formats[xenos::kMaxColorRenderTargets + i] =
            VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        color_attachment_count = xenos::kMaxColorRenderTargets + i + 1;
      }
    }
    pipeline_rendering_create_info.colorAttachmentCount =
        color_attachment_count;
    pipeline_rendering_create_info.pColorAttachmentFormats =
        color_attachment_formats;

    // Set up depth/stencil format.
    if (key.depth_and_color_used & 0b1) {
      VkFormat depth_format =
          render_target_cache_.GetDepthVulkanFormat(key.depth_format);
      pipeline_rendering_create_info.depthAttachmentFormat = depth_format;
      pipeline_rendering_create_info.stencilAttachmentFormat = depth_format;
    }
  }

  VkGraphicsPipelineCreateInfo pipeline_create_info;
  pipeline_create_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pipeline_create_info.pNext =
      use_dynamic_rendering ? &pipeline_rendering_create_info : nullptr;
  pipeline_create_info.flags = 0;
  pipeline_create_info.stageCount = shader_stage_count;
  pipeline_create_info.pStages = shader_stages.data();
  pipeline_create_info.pVertexInputState = &vertex_input_state;
  pipeline_create_info.pInputAssemblyState = &input_assembly_state;
  pipeline_create_info.pTessellationState =
      is_tessellated ? &tessellation_state : nullptr;
  pipeline_create_info.pViewportState = &viewport_state;
  pipeline_create_info.pRasterizationState = &rasterization_state;
  pipeline_create_info.pMultisampleState = &multisample_state;
  pipeline_create_info.pDepthStencilState = &depth_stencil_state;
  pipeline_create_info.pColorBlendState = &color_blend_state;
  pipeline_create_info.pDynamicState = &dynamic_state;
  // A placeholder's layout covers only what its shaders access, so placeholders
  // of one vertex shader don't differ by the real pixel shader's bindings or by
  // whether it was translated yet. The draw binds the sets they use with the
  // entry's layout, which defines them the same.
  const PipelineLayoutProvider* pipeline_layout;
  if (!creating_placeholder) {
    pipeline_layout = creation_arguments.pipeline->second.pipeline_layout.load(
        std::memory_order_acquire);
  } else if (vertex_shader_override != VK_NULL_HANDLE) {
    pipeline_layout = command_processor_.GetPipelineLayout(0, 0, 0, 0);
  } else {
    pipeline_layout = GetGuestGraphicsPipelineLayout(
        creation_arguments.vertex_shader, nullptr);
  }
  if (!pipeline_layout) {
    return false;
  }
  pipeline_create_info.layout = pipeline_layout->GetPipelineLayout();
  pipeline_create_info.renderPass =
      use_dynamic_rendering ? VK_NULL_HANDLE : creation_arguments.render_pass;
  pipeline_create_info.subpass = 0;
  pipeline_create_info.basePipelineHandle = VK_NULL_HANDLE;
  pipeline_create_info.basePipelineIndex = -1;

  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  CreationQueue::BusyScope busy_scope(creation_queue_);
  bool profile = cvars::shader_profiling;
  std::chrono::steady_clock::time_point pso_create_start;
  if (profile) {
    pso_create_start = std::chrono::steady_clock::now();
  }
  VkPipeline pipeline;
  VkResult result = dfn.vkCreateGraphicsPipelines(
      device, vk_pipeline_cache_, 1, &pipeline_create_info, nullptr, &pipeline);
  if (result == VK_SUCCESS && profile) {
    // Driver SPIR-V->ISA compile + link time.
    XELOGI(
        "shader_profiling: pipeline create ({}) VS {:016X} PS {:016X} {:.3f} "
        "ms",
        creating_placeholder ? "placeholder" : "real",
        creation_arguments.vertex_shader->shader().ucode_data_hash(),
        creation_arguments.pixel_shader
            ? creation_arguments.pixel_shader->shader().ucode_data_hash()
            : 0,
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - pso_create_start)
            .count());
  }
  if (result != VK_SUCCESS) {
    if (creation_arguments.pixel_shader) {
      XELOGE(
          "Failed to create graphics pipeline with VS {:016X}, PS {:016X} "
          "(tessellated={}, result={})",
          creation_arguments.vertex_shader->shader().ucode_data_hash(),
          creation_arguments.pixel_shader->shader().ucode_data_hash(),
          is_tessellated, static_cast<int>(result));
    } else {
      XELOGE(
          "Failed to create graphics pipeline with VS {:016X} "
          "(tessellated={}, result={})",
          creation_arguments.vertex_shader->shader().ucode_data_hash(),
          is_tessellated, static_cast<int>(result));
    }
    return false;
  }

  if (out_unpublished_pipeline) {
    // The caller publishes it, in its turn.
    *out_unpublished_pipeline = pipeline;
    return true;
  }
  StoreCreatedPipeline(creation_arguments, pipeline, creating_placeholder);
  return true;
}

void VulkanPipelineCache::StoreCreatedPipeline(
    const PipelineCreationArguments& creation_arguments, VkPipeline pipeline,
    bool creating_placeholder) {
  if (creation_arguments.texture_state_pipeline) {
    // Draws keep using the pipeline it's a copy of if it couldn't be created.
    if (pipeline != VK_NULL_HANDLE) {
      creation_arguments.texture_state_pipeline->pipeline.store(
          pipeline, std::memory_order_release);
      XELOGI("Texture state pipeline created for VS {:016X}, PS {:016X}",
             creation_arguments.vertex_shader->shader().ucode_data_hash(),
             creation_arguments.pixel_shader->shader().ucode_data_hash());
    }
    texture_state_pipelines_pending_.fetch_sub(1, std::memory_order_relaxed);
    return;
  }
  if (pipeline == VK_NULL_HANDLE) {
    // Nothing else will be created for this entry, so say what it is left as.
    // Clearing the flag also stops it reporting as "waiting for real" forever,
    // which would hang an occlusion-query await.
    const bool had_placeholder =
        creation_arguments.pipeline->second.is_placeholder.load(
            std::memory_order_acquire);
    XELOGE(
        "Pipeline stuck for the rest of the run, {} (VS {:016X}, PS {:016X})",
        had_placeholder ? "drawing through its placeholder"
                        : "its draws skipped",
        creation_arguments.vertex_shader->shader().ucode_data_hash(),
        creation_arguments.pixel_shader
            ? creation_arguments.pixel_shader->shader().ucode_data_hash()
            : 0);
    if (had_placeholder) {
      creation_arguments.pipeline->second.is_placeholder.store(
          false, std::memory_order_release);
    }
    creation_arguments.pipeline->second.creation_pending.store(
        false, std::memory_order_release);
    return;
  }
  // Record the placeholder handle before publishing it, so a draw that observes
  // this pipeline handle also observes it as the placeholder (see Pipeline::
  // placeholder_pipeline). Stored before the exchange so the release on the
  // exchange carries it.
  if (creating_placeholder) {
    creation_arguments.pipeline->second.placeholder_pipeline.store(
        pipeline, std::memory_order_release);
  }

  // Store the new pipeline, handling placeholder hot-swap.
  VkPipeline old_pipeline =
      creation_arguments.pipeline->second.pipeline.exchange(
          pipeline, std::memory_order_acq_rel);

  if (old_pipeline != VK_NULL_HANDLE) {
    // We're replacing a placeholder pipeline with the real one.
    // Queue the old placeholder for deferred destruction, recording the
    // current submission number so we only destroy after the GPU is done.
    uint64_t current_submission = command_processor_.GetCurrentSubmission();
    {
      std::lock_guard<std::mutex> lock(deferred_destroy_mutex_);
      deferred_destroy_pipelines_.emplace_back(old_pipeline,
                                               current_submission);
    }
  }

  // Mark as no longer a placeholder (for the case where we just created real).
  if (!creating_placeholder) {
    creation_arguments.pipeline->second.is_placeholder.store(
        false, std::memory_order_release);
    XELOGI("Pipeline created for VS {:016X}, PS {:016X}",
           creation_arguments.vertex_shader->shader().ucode_data_hash(),
           creation_arguments.pixel_shader
               ? creation_arguments.pixel_shader->shader().ucode_data_hash()
               : 0);
    creation_arguments.pipeline->second.creation_pending.store(
        false, std::memory_order_release);
  }
}

void VulkanPipelineCache::ProcessDeferredDestructions() {
  std::vector<VkPipeline> pipelines_to_destroy;

  uint64_t completed_submission = command_processor_.GetCompletedSubmission();

  {
    std::lock_guard<std::mutex> lock(deferred_destroy_mutex_);
    if (deferred_destroy_pipelines_.empty()) {
      return;
    }

    // Only destroy pipelines whose submission has completed on the GPU.
    // Keep pipelines that are still potentially in-flight.
    auto it = deferred_destroy_pipelines_.begin();
    while (it != deferred_destroy_pipelines_.end()) {
      if (it->second <= completed_submission) {
        // This submission has completed, safe to destroy.
        pipelines_to_destroy.push_back(it->first);
        it = deferred_destroy_pipelines_.erase(it);
      } else {
        ++it;
      }
    }
  }

  if (pipelines_to_destroy.empty()) {
    return;
  }

  // Destroy pipelines now that we know GPU is done with them.
  const ui::vulkan::VulkanDevice* vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  VkDevice device = vulkan_device->device();

  for (VkPipeline pipeline : pipelines_to_destroy) {
    if (pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, pipeline, nullptr);
    }
  }
}

void VulkanPipelineCache::InitializeShaderStorage(
    const std::filesystem::path& cache_root, uint32_t title_id, bool blocking,
    std::function<void()> completion_callback) {
  ShutdownShaderStorage();

  shader_storage_title_id_ = title_id;

  ShaderStorageWriter<PipelineStoredDescription>::PipelineStorageConfig
      pipeline_config;
  pipeline_config.file_suffix = ".fbo.vk.xpso";
  pipeline_config.api_magic = kPipelineStorageAPIMagicVulkan;
  // Sum so a bump of either version invalidates - both only ever move up.
  pipeline_config.version = PipelineDescription::kVersion +
                            SpirvShaderTranslator::Modification::kVersion;

  std::vector<PipelineStoredDescription> pipeline_stored_descriptions;
  if (!storage_writer_.InitializeShaderStorage(
          cache_root, title_id, pipeline_config,
          [this](xenos::ShaderType type, const uint32_t* ucode_dwords,
                 uint32_t ucode_dword_count, uint64_t ucode_data_hash) {
            return LoadShader(type, ucode_dwords, ucode_dword_count,
                              ucode_data_hash);
          },
          // Shader translate callback - handles parallel translation.
          [this](const std::set<std::pair<uint64_t, uint64_t>>
                     & translations_needed) {
            TranslateShadersForStorage(translations_needed);
          },
          pipeline_stored_descriptions)) {
    if (completion_callback) {
      completion_callback();
    }
    return;
  }
  shader_storage_file_flush_needed_ = false;
  pipeline_storage_file_flush_needed_ = false;

  // Load VkPipelineCache from disk if available.
  auto shader_storage_local_root = GetShaderStorageLocalRoot(cache_root);
  if (!std::filesystem::exists(shader_storage_local_root)) {
    std::error_code ec;
    std::filesystem::create_directories(shader_storage_local_root, ec);
  }
  vk_pipeline_cache_path_ =
      shader_storage_local_root /
      fmt::format("{:08X}.vk.bin", shader_storage_title_id_);

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // Try to load existing VkPipelineCache data.
  std::vector<uint8_t> pipeline_cache_data;
  if (FILE* cache_file =
          xe::filesystem::OpenFile(vk_pipeline_cache_path_, "rb")) {
    xe::filesystem::Seek(cache_file, 0, SEEK_END);
    int64_t cache_size = xe::filesystem::Tell(cache_file);
    if (cache_size > 0) {
      pipeline_cache_data.resize(size_t(cache_size));
      xe::filesystem::Seek(cache_file, 0, SEEK_SET);
      pipeline_cache_data.resize(fread(pipeline_cache_data.data(), 1,
                                       pipeline_cache_data.size(), cache_file));
    }
    fclose(cache_file);
    XELOGI("Loaded {} bytes of VkPipelineCache data",
           pipeline_cache_data.size());
  }

  // Recreate the VkPipelineCache with the loaded data.
  if (vk_pipeline_cache_ != VK_NULL_HANDLE) {
    dfn.vkDestroyPipelineCache(device, vk_pipeline_cache_, nullptr);
    vk_pipeline_cache_ = VK_NULL_HANDLE;
  }
  VkPipelineCacheCreateInfo pipeline_cache_create_info = {};
  pipeline_cache_create_info.sType =
      VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
  pipeline_cache_create_info.initialDataSize = pipeline_cache_data.size();
  pipeline_cache_create_info.pInitialData =
      pipeline_cache_data.empty() ? nullptr : pipeline_cache_data.data();
  if (dfn.vkCreatePipelineCache(device, &pipeline_cache_create_info, nullptr,
                                &vk_pipeline_cache_) != VK_SUCCESS) {
    XELOGW(
        "VulkanPipelineCache: Failed to create pipeline cache with "
        "initial data, creating empty cache");
    vk_pipeline_cache_ = VK_NULL_HANDLE;
    pipeline_cache_create_info.initialDataSize = 0;
    pipeline_cache_create_info.pInitialData = nullptr;
    dfn.vkCreatePipelineCache(device, &pipeline_cache_create_info, nullptr,
                              &vk_pipeline_cache_);
  }

  // Draws may be waiting for the pipelines, but not for the copies.
  std::stable_partition(
      pipeline_stored_descriptions.begin(), pipeline_stored_descriptions.end(),
      [](const PipelineStoredDescription& pipeline_stored_description) {
        return !pipeline_stored_description.texture_state.enabled;
      });
  if (ReplayStoredPipelines(
          pipeline_stored_descriptions,
          [this](const PipelineStoredDescription& pipeline_stored_description) {
            return QueueStoredPipeline(pipeline_stored_description);
          })) {
    creation_queue_.FinishWarmUp(blocking, &guest_shader_cache_.translator(),
                                 completion_callback);
  }

  // Invoke completion callback if no async work was queued.
  if (completion_callback) {
    completion_callback();
  }
}

const char* VulkanPipelineCache::QueueStoredPipeline(
    const PipelineStoredDescription& pipeline_stored_description) {
  const PipelineDescription& pipeline_description =
      pipeline_stored_description.description;

  // Skip pipelines not supported by this device.
  if (!ArePipelineRequirementsMet(pipeline_description)) {
    return "requirements not met";
  }

  auto existing_pipeline_it = pipelines_.find(pipeline_description);

  const SpirvShaderTranslator::TextureStateSpecialization& texture_state =
      pipeline_stored_description.texture_state;
  if (texture_state.enabled) {
    if (existing_pipeline_it == pipelines_.end()) {
      return "copies without their pipeline";
    }
    Pipeline& pipeline = existing_pipeline_it->second;
    for (const TextureStatePipeline* texture_state_pipeline =
             pipeline.texture_state_pipelines;
         texture_state_pipeline;
         texture_state_pipeline = texture_state_pipeline->next) {
      if (!std::memcmp(&texture_state_pipeline->texture_state, &texture_state,
                       sizeof(texture_state))) {
        return "already exist";
      }
    }
    creation_queue_.PushUnordered(
        AddTextureStatePipeline(pipeline, texture_state));
    return nullptr;
  }

  // Skip already known pipelines.
  if (existing_pipeline_it != pipelines_.end()) {
    return "already exist";
  }

  // Look up vertex shader.
  auto vertex_shader_it =
      shaders_.find(pipeline_description.vertex_shader_hash);
  if (vertex_shader_it == shaders_.end()) {
    return "VS not found";
  }
  VulkanShader* vertex_shader = vertex_shader_it->second;
  VulkanShader::VulkanTranslation* vertex_translation =
      static_cast<VulkanShader::VulkanTranslation*>(
          vertex_shader->GetTranslation(
              pipeline_description.vertex_shader_modification));
  if (!vertex_translation || !vertex_translation->is_translated() ||
      !vertex_translation->is_valid()) {
    return "VS translation missing";
  }

  // Look up pixel shader if present.
  VulkanShader* pixel_shader = nullptr;
  VulkanShader::VulkanTranslation* pixel_translation = nullptr;
  if (pipeline_description.pixel_shader_hash) {
    auto pixel_shader_it =
        shaders_.find(pipeline_description.pixel_shader_hash);
    if (pixel_shader_it == shaders_.end()) {
      return "PS not found";
    }
    pixel_shader = pixel_shader_it->second;
    pixel_translation = static_cast<VulkanShader::VulkanTranslation*>(
        pixel_shader->GetTranslation(
            pipeline_description.pixel_shader_modification));
    if (!pixel_translation || !pixel_translation->is_translated() ||
        !pixel_translation->is_valid()) {
      return "PS translation missing";
    }
  }

  // Get render pass.
  VkRenderPass render_pass =
      render_target_cache_.GetHostRenderTargetsRenderPass(
          pipeline_description.render_pass_key);
  if (render_pass == VK_NULL_HANDLE) {
    return "render pass failed";
  }

  // Get pipeline layout.
  const PipelineLayoutProvider* pipeline_layout =
      command_processor_.GetPipelineLayout(
          pixel_shader
              ? pixel_shader->GetTextureBindingsAfterTranslation().size()
              : 0,
          pixel_shader
              ? pixel_shader->GetSamplerBindingsAfterTranslation().size()
              : 0,
          vertex_shader->GetTextureBindingsAfterTranslation().size(),
          vertex_shader->GetSamplerBindingsAfterTranslation().size());
  if (!pipeline_layout) {
    return "layout failed";
  }

  // Get geometry shader if needed.
  VkShaderModule geometry_shader = VK_NULL_HANDLE;
  GeometryShaderKey geometry_shader_key;
  if (guest_shader_cache_.GetGeometryShaderKey(
          pipeline_description.geometry_shader,
          IsPrimitiveTopologyLines(pipeline_description.primitive_topology),
          vertex_translation->modification(),
          pixel_translation ? pixel_translation->modification() : 0,
          geometry_shader_key)) {
    geometry_shader = GetGeometryShader(geometry_shader_key);
    if (geometry_shader == VK_NULL_HANDLE) {
      return "geometry shader failed";
    }
  }

  // Get tessellation shaders if needed.
  VkShaderModule tessellation_vertex_shader = VK_NULL_HANDLE;
  VkShaderModule tessellation_control_shader = VK_NULL_HANDLE;
  if (pipeline_description.tessellation_mode !=
      PipelineTessellationMode::kNone) {
    tessellation_vertex_shader =
        GetTessellationVertexShader(pipeline_description.tessellation_mode);
    bool use_control_point_count = (pipeline_description.tessellation_mode ==
                                    PipelineTessellationMode::kAdaptive);
    tessellation_control_shader = GetTessellationControlShader(
        pipeline_description.tessellation_mode,
        pipeline_description.tessellation_patch, use_control_point_count);
    if (tessellation_vertex_shader == VK_NULL_HANDLE ||
        tessellation_control_shader == VK_NULL_HANDLE) {
      return "tessellation shaders failed";
    }
  }

  // Create the pipeline entry.
  auto& pipeline_pair =
      *pipelines_
           .emplace(pipeline_description,
                    Pipeline(pipeline_layout,
                             GetAlpha7e3CompanionBlends(pipeline_description)))
           .first;

  PipelineCreationArguments creation_arguments;
  creation_arguments.pipeline = &pipeline_pair;
  creation_arguments.vertex_shader = vertex_translation;
  creation_arguments.pixel_shader = pixel_translation;
  creation_arguments.geometry_shader = geometry_shader;
  creation_arguments.tessellation_vertex_shader = tessellation_vertex_shader;
  creation_arguments.tessellation_control_shader = tessellation_control_shader;
  creation_arguments.render_pass = render_pass;
  creation_arguments.render_pass_key = pipeline_description.render_pass_key;
  pipeline_pair.second.creation_arguments =
      std::make_shared<const PipelineCreationArguments>(creation_arguments);
  // Nothing is drawing these yet, so they publish as they are built.
  pipeline_pair.second.creation_pending.store(true, std::memory_order_relaxed);
  creation_queue_.PushUnordered(creation_arguments);
  return nullptr;
}

void VulkanPipelineCache::ShutdownShaderStorage() {
  // Save VkPipelineCache to disk before shutting down storage.
  if (vk_pipeline_cache_ != VK_NULL_HANDLE &&
      !vk_pipeline_cache_path_.empty()) {
    const ui::vulkan::VulkanDevice* const vulkan_device =
        command_processor_.GetVulkanDevice();
    const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
    const VkDevice device = vulkan_device->device();

    size_t cache_size = 0;
    if (dfn.vkGetPipelineCacheData(device, vk_pipeline_cache_, &cache_size,
                                   nullptr) == VK_SUCCESS &&
        cache_size > 0) {
      std::vector<uint8_t> cache_data(cache_size);
      if (dfn.vkGetPipelineCacheData(device, vk_pipeline_cache_, &cache_size,
                                     cache_data.data()) == VK_SUCCESS) {
        if (FILE* cache_file =
                xe::filesystem::OpenFile(vk_pipeline_cache_path_, "wb")) {
          fwrite(cache_data.data(), 1, cache_size, cache_file);
          fclose(cache_file);
          XELOGI("Saved {} bytes of VkPipelineCache data", cache_size);
        }
      }
    }
  }
  vk_pipeline_cache_path_.clear();

  // Shut down the storage writer (closes files, stops write thread).
  storage_writer_.ShutdownShaderStorage();
  shader_storage_file_flush_needed_ = false;
  pipeline_storage_file_flush_needed_ = false;
  shader_storage_title_id_ = 0;
}

}  // namespace vulkan
}  // namespace gpu
}  // namespace xe
