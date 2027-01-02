/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/vulkan/vulkan_render_target_cache.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "third_party/glslang/SPIRV/GLSL.std.450.h"
#include "xenia/base/assert.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/profiling.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/spirv_builder.h"
#include "xenia/gpu/spirv_compatibility.h"
#include "xenia/gpu/spirv_shader_translator.h"
#include "xenia/gpu/texture_cache.h"
#include "xenia/gpu/vulkan/deferred_command_buffer.h"
#include "xenia/gpu/vulkan/vulkan_command_processor.h"
#include "xenia/gpu/xenos.h"
#include "xenia/ui/vulkan/vulkan_util.h"

DECLARE_bool(vulkan_dynamic_rendering);

namespace xe {
namespace gpu {
namespace vulkan {

// Generated with `xb buildshaders`.
namespace shaders {
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/host_depth_store_1xmsaa_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/host_depth_store_2xmsaa_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/host_depth_store_4xmsaa_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/passthrough_position_xy_vs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_dxt3aas1111_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_32bpp_1x2xmsaa_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_32bpp_1x2xmsaa_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_32bpp_4xmsaa_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_32bpp_4xmsaa_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_64bpp_1x2xmsaa_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_64bpp_1x2xmsaa_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_64bpp_4xmsaa_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_64bpp_4xmsaa_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_128bpp_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_128bpp_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_16bpp_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_16bpp_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_32bpp_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_32bpp_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_64bpp_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_64bpp_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_8bpp_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_8bpp_scaled_cs.h"
}  // namespace shaders

static bool IsColorRenderTargetFormat7e3(
    xenos::ColorRenderTargetFormat format) {
  return format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT ||
         format ==
             xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16;
}

static constexpr VkFormat kAlpha7e3CompanionFormat =
    VK_FORMAT_A2B10G10R10_UNORM_PACK32;
// Can be copied to the stencil with VK_KHR_maintenance8.
static constexpr VkFormat kStencilValueFormat = VK_FORMAT_R8_UINT;

// Copies the color of the same pixel and sample of the source, for a pipeline
// writing only the alpha. To the companion, the alpha is rounded to 2 bits like
// the console rounds blending results, truncated to 10 bits, then the upper 2
// bits after adding 1 to them, so the unorm conversion is exact.
static std::vector<uint32_t> BuildAlpha7e3CopyShader(unsigned int spirv_version,
                                                     bool to_companion,
                                                     bool multisampled) {
  SpirvBuilder builder(spirv_version,
                       (SpirvShaderTranslator::kSpirvMagicToolId << 16) | 1,
                       nullptr);
  spv::Id ext_inst_glsl_std_450 = builder.import("GLSL.std.450");
  builder.addCapability(spv::CapabilityShader);
  builder.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
  builder.setSource(spv::SourceLanguageUnknown, 0);

  spv::Id type_void = builder.makeVoidType();
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_int2 = builder.makeVectorType(type_int, 2);
  spv::Id type_float = builder.makeFloatType(32);
  spv::Id type_float2 = builder.makeVectorType(type_float, 2);
  spv::Id type_float4 = builder.makeVectorType(type_float, 4);

  std::vector<spv::Id> main_interface;
  spv::Id source_texture = builder.createVariable(
      spv::NoPrecision, spv::StorageClassUniformConstant,
      builder.makeImageType(type_float, spv::Dim2D, false, false, multisampled,
                            1, spv::ImageFormatUnknown),
      "xe_alpha_7e3_source");
  builder.addDecoration(source_texture, spv::DecorationDescriptorSet, 0);
  builder.addDecoration(source_texture, spv::DecorationBinding, 0);
  spv::Id input_fragment_coord = builder.createVariable(
      spv::NoPrecision, spv::StorageClassInput, type_float4, "gl_FragCoord");
  builder.addDecoration(input_fragment_coord, spv::DecorationBuiltIn,
                        static_cast<int>(spv::BuiltIn::FragCoord));
  main_interface.push_back(input_fragment_coord);
  spv::Id input_sample_id = spv::NoResult;
  if (multisampled) {
    builder.addCapability(spv::CapabilitySampleRateShading);
    input_sample_id = builder.createVariable(
        spv::NoPrecision, spv::StorageClassInput, type_int, "gl_SampleID");
    builder.addDecoration(input_sample_id, spv::DecorationFlat);
    builder.addDecoration(input_sample_id, spv::DecorationBuiltIn,
                          static_cast<int>(spv::BuiltIn::SampleId));
    main_interface.push_back(input_sample_id);
  }
  spv::Id output_fragment_data =
      builder.createVariable(spv::NoPrecision, spv::StorageClassOutput,
                             type_float4, "xe_alpha_7e3_fragment_data");
  builder.addDecoration(output_fragment_data, spv::DecorationLocation, 0);
  main_interface.push_back(output_fragment_data);

  std::vector<spv::Id> main_param_types;
  std::vector<std::vector<spv::Decoration>> main_precisions;
  spv::Block* main_entry;
  spv::Function* main_function =
      builder.makeFunctionEntry(spv::NoPrecision, type_void, "main",
                                main_param_types, main_precisions, &main_entry);

  spv::Builder::TextureParameters texture_parameters = {};
  texture_parameters.sampler =
      builder.createLoad(source_texture, spv::NoPrecision);
  std::vector<unsigned int> fragment_coord_xy_swizzle = {0, 1};
  texture_parameters.coords = builder.createUnaryOp(
      spv::OpConvertFToS, type_int2,
      builder.createRvalueSwizzle(
          spv::NoPrecision, type_float2,
          builder.createLoad(input_fragment_coord, spv::NoPrecision),
          fragment_coord_xy_swizzle));
  if (multisampled) {
    texture_parameters.sample =
        builder.createLoad(input_sample_id, spv::NoPrecision);
  } else {
    texture_parameters.lod = builder.makeIntConstant(0);
  }
  spv::Id color = builder.createTextureCall(
      spv::NoPrecision, type_float4, false, true, false, false, false,
      texture_parameters, spv::ImageOperandsMaskNone);
  if (to_companion) {
    // min(floor((floor(clamp(alpha, 0, 1) * 1023) + 1) / 256), 3) / 3.
    spv::Id alpha = builder.createCompositeExtract(color, type_float, 3);
    std::vector<spv::Id> builtin_operands = {alpha,
                                             builder.makeFloatConstant(0.0f),
                                             builder.makeFloatConstant(1.0f)};
    alpha = builder.createBuiltinCall(type_float, ext_inst_glsl_std_450,
                                      GLSLstd450NClamp, builtin_operands);
    alpha = builder.createBinOp(spv::OpFMul, type_float, alpha,
                                builder.makeFloatConstant(1023.0f));
    builtin_operands = {alpha};
    alpha = builder.createBuiltinCall(type_float, ext_inst_glsl_std_450,
                                      GLSLstd450Floor, builtin_operands);
    alpha = builder.createBinOp(spv::OpFAdd, type_float, alpha,
                                builder.makeFloatConstant(1.0f));
    alpha = builder.createBinOp(spv::OpFMul, type_float, alpha,
                                builder.makeFloatConstant(1.0f / 256.0f));
    builtin_operands = {alpha};
    alpha = builder.createBuiltinCall(type_float, ext_inst_glsl_std_450,
                                      GLSLstd450Floor, builtin_operands);
    builtin_operands = {alpha, builder.makeFloatConstant(3.0f)};
    alpha = builder.createBuiltinCall(type_float, ext_inst_glsl_std_450,
                                      GLSLstd450FMin, builtin_operands);
    alpha = builder.createBinOp(spv::OpFMul, type_float, alpha,
                                builder.makeFloatConstant(1.0f / 3.0f));
    color = builder.createCompositeInsert(alpha, color, type_float4, 3);
  }
  builder.createStore(color, output_fragment_data);

  builder.leaveFunction();
  builder.addExecutionMode(main_function, spv::ExecutionModeOriginUpperLeft);
  spv::Instruction* entry_point =
      builder.addEntryPoint(spv::ExecutionModelFragment, main_function, "main");
  for (spv::Id interface_id : main_interface) {
    entry_point->addIdOperand(interface_id);
  }

  std::vector<unsigned int> shader_code;
  builder.dump(shader_code);
  return shader_code;
}

const VulkanRenderTargetCache::ResolveCopyShaderCode
    VulkanRenderTargetCache::kResolveCopyShaders[size_t(
        draw_util::ResolveCopyShaderIndex::kCount)] = {
        {shaders::resolve_fast_32bpp_1x2xmsaa_cs,
         sizeof(shaders::resolve_fast_32bpp_1x2xmsaa_cs),
         shaders::resolve_fast_32bpp_1x2xmsaa_scaled_cs,
         sizeof(shaders::resolve_fast_32bpp_1x2xmsaa_scaled_cs)},
        {shaders::resolve_fast_32bpp_4xmsaa_cs,
         sizeof(shaders::resolve_fast_32bpp_4xmsaa_cs),
         shaders::resolve_fast_32bpp_4xmsaa_scaled_cs,
         sizeof(shaders::resolve_fast_32bpp_4xmsaa_scaled_cs)},
        {shaders::resolve_fast_64bpp_1x2xmsaa_cs,
         sizeof(shaders::resolve_fast_64bpp_1x2xmsaa_cs),
         shaders::resolve_fast_64bpp_1x2xmsaa_scaled_cs,
         sizeof(shaders::resolve_fast_64bpp_1x2xmsaa_scaled_cs)},
        {shaders::resolve_fast_64bpp_4xmsaa_cs,
         sizeof(shaders::resolve_fast_64bpp_4xmsaa_cs),
         shaders::resolve_fast_64bpp_4xmsaa_scaled_cs,
         sizeof(shaders::resolve_fast_64bpp_4xmsaa_scaled_cs)},
        {shaders::resolve_full_8bpp_cs, sizeof(shaders::resolve_full_8bpp_cs),
         shaders::resolve_full_8bpp_scaled_cs,
         sizeof(shaders::resolve_full_8bpp_scaled_cs)},
        {shaders::resolve_full_16bpp_cs, sizeof(shaders::resolve_full_16bpp_cs),
         shaders::resolve_full_16bpp_scaled_cs,
         sizeof(shaders::resolve_full_16bpp_scaled_cs)},
        {shaders::resolve_full_32bpp_cs, sizeof(shaders::resolve_full_32bpp_cs),
         shaders::resolve_full_32bpp_scaled_cs,
         sizeof(shaders::resolve_full_32bpp_scaled_cs)},
        {shaders::resolve_full_64bpp_cs, sizeof(shaders::resolve_full_64bpp_cs),
         shaders::resolve_full_64bpp_scaled_cs,
         sizeof(shaders::resolve_full_64bpp_scaled_cs)},
        {shaders::resolve_full_128bpp_cs,
         sizeof(shaders::resolve_full_128bpp_cs),
         shaders::resolve_full_128bpp_scaled_cs,
         sizeof(shaders::resolve_full_128bpp_scaled_cs)},
        {shaders::resolve_dxt3aas1111_cs,
         sizeof(shaders::resolve_dxt3aas1111_cs), nullptr, 0},
};

VulkanRenderTargetCache::VulkanRenderTargetCache(
    const RegisterFile& register_file, const Memory& memory,
    TraceWriter& trace_writer, uint32_t draw_resolution_scale_x,
    uint32_t draw_resolution_scale_y, VulkanCommandProcessor& command_processor)
    : RenderTargetCache(register_file, memory, &trace_writer,
                        draw_resolution_scale_x, draw_resolution_scale_y),
      command_processor_(command_processor),
      trace_writer_(trace_writer) {}

VulkanRenderTargetCache::~VulkanRenderTargetCache() { Shutdown(true); }

bool VulkanRenderTargetCache::Initialize() {
  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();

  // Cache the SPIR-V version for utility shader creation.
  spirv_version_ = SpirvShaderTranslator::Features(vulkan_device).spirv_version;

  const ui::vulkan::VulkanInstance::Functions& ifn =
      vulkan_device->vulkan_instance()->functions();
  const VkPhysicalDevice physical_device = vulkan_device->physical_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  const ui::vulkan::VulkanDevice::Properties& device_properties =
      vulkan_device->properties();

  // Format support.
  constexpr VkFormatFeatureFlags kUsedDepthFormatFeatures =
      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
      VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
  VkFormatProperties depth_unorm24_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(
      physical_device, VK_FORMAT_D24_UNORM_S8_UINT, &depth_unorm24_properties);
  depth_unorm24_vulkan_format_supported_ =
      (depth_unorm24_properties.optimalTilingFeatures &
       kUsedDepthFormatFeatures) == kUsedDepthFormatFeatures;

  // 2x MSAA support.
  // TODO(Triang3l): Handle sampledImageIntegerSampleCounts 4 not supported in
  // transfers.
  if (!cvars::debug_msaa_2x_as_4x) {
    // Multisampled integer sampled images are optional in Vulkan and in Xenia.
    msaa_2x_attachments_supported_ =
        (device_properties.framebufferColorSampleCounts &
         device_properties.framebufferDepthSampleCounts &
         device_properties.framebufferStencilSampleCounts &
         device_properties.sampledImageColorSampleCounts &
         device_properties.sampledImageDepthSampleCounts &
         device_properties.sampledImageStencilSampleCounts &
         VK_SAMPLE_COUNT_2_BIT) &&
        (device_properties.sampledImageIntegerSampleCounts &
         (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT)) !=
            VK_SAMPLE_COUNT_4_BIT;
    msaa_2x_no_attachments_supported_ =
        (device_properties.framebufferNoAttachmentsSampleCounts &
         VK_SAMPLE_COUNT_2_BIT) != 0;
  } else {
    msaa_2x_attachments_supported_ = false;
    msaa_2x_no_attachments_supported_ = false;
  }
  if (!msaa_2x_attachments_supported_) {
    XELOGW(
        "2x MSAA is not supported, emulated via top-left and bottom-right "
        "samples of 4x MSAA");
  }

  // Set up Xenos MSAA sample locations for sample counts the device supports.
  if (vulkan_device->extensions().ext_EXT_sample_locations) {
    for (uint32_t i = 0; i < 2; ++i) {
      bool subpass_has_attachments = i != 0;
      // Draws without attachments can change sample counts within a render
      // pass, so they need variable sample locations.
      if (!subpass_has_attachments &&
          !device_properties.variableSampleLocations) {
        continue;
      }
      for (uint32_t j = 0; j < 2; ++j) {
        int8_t positions[4][2];
        uint32_t host_sample_count = draw_util::GetHostSampleXenosPositions(
            j ? xenos::MsaaSamples::k4X : xenos::MsaaSamples::k2X,
            IsMsaa2xSupported(subpass_has_attachments), positions);
        if (!(device_properties.sampleLocationSampleCounts &
              VkSampleCountFlags(host_sample_count))) {
          continue;
        }
        VkSampleLocationEXT* locations = sample_locations_[i][j];
        for (uint32_t k = 0; k < host_sample_count; ++k) {
          locations[k].x = 0.5f + float(positions[k][0]) * (1.0f / 16.0f);
          locations[k].y = 0.5f + float(positions[k][1]) * (1.0f / 16.0f);
        }
        VkSampleLocationsInfoEXT& info = sample_locations_info_[i][j];
        info.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT;
        info.pNext = nullptr;
        info.sampleLocationsPerPixel = VkSampleCountFlagBits(host_sample_count);
        info.sampleLocationGridSize.width = 1;
        info.sampleLocationGridSize.height = 1;
        info.sampleLocationsCount = host_sample_count;
        info.pSampleLocations = locations;
      }
    }
  }

  // Descriptor set layouts.
  VkDescriptorSetLayoutBinding descriptor_set_layout_bindings[2];
  descriptor_set_layout_bindings[0].binding = 0;
  descriptor_set_layout_bindings[0].descriptorType =
      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  descriptor_set_layout_bindings[0].descriptorCount = 1;
  descriptor_set_layout_bindings[0].stageFlags =
      VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
  descriptor_set_layout_bindings[0].pImmutableSamplers = nullptr;
  VkDescriptorSetLayoutCreateInfo descriptor_set_layout_create_info;
  descriptor_set_layout_create_info.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  descriptor_set_layout_create_info.pNext = nullptr;
  descriptor_set_layout_create_info.flags = 0;
  descriptor_set_layout_create_info.bindingCount = 1;
  descriptor_set_layout_create_info.pBindings = descriptor_set_layout_bindings;
  if (dfn.vkCreateDescriptorSetLayout(
          device, &descriptor_set_layout_create_info, nullptr,
          &descriptor_set_layout_storage_buffer_) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the descriptor set layout "
        "with one storage buffer");
    Shutdown();
    return false;
  }
  descriptor_set_layout_bindings[0].descriptorType =
      VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  if (dfn.vkCreateDescriptorSetLayout(
          device, &descriptor_set_layout_create_info, nullptr,
          &descriptor_set_layout_sampled_image_) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the descriptor set layout "
        "with one sampled image");
    Shutdown();
    return false;
  }
  descriptor_set_layout_bindings[1].binding = 1;
  descriptor_set_layout_bindings[1].descriptorType =
      VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  descriptor_set_layout_bindings[1].descriptorCount = 1;
  descriptor_set_layout_bindings[1].stageFlags =
      descriptor_set_layout_bindings[0].stageFlags;
  descriptor_set_layout_bindings[1].pImmutableSamplers = nullptr;
  descriptor_set_layout_create_info.bindingCount = 2;
  if (dfn.vkCreateDescriptorSetLayout(
          device, &descriptor_set_layout_create_info, nullptr,
          &descriptor_set_layout_sampled_image_x2_) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the descriptor set layout "
        "with two sampled images");
    Shutdown();
    return false;
  }

  // Descriptor set pools.
  // The pool sizes were chosen without a specific reason.
  VkDescriptorPoolSize descriptor_set_layout_size;
  descriptor_set_layout_size.type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  descriptor_set_layout_size.descriptorCount = 1;
  descriptor_set_pool_sampled_image_ =
      std::make_unique<ui::vulkan::SingleLayoutDescriptorSetPool>(
          vulkan_device, 256, 1, &descriptor_set_layout_size,
          descriptor_set_layout_sampled_image_);
  descriptor_set_layout_size.descriptorCount = 2;
  descriptor_set_pool_sampled_image_x2_ =
      std::make_unique<ui::vulkan::SingleLayoutDescriptorSetPool>(
          vulkan_device, 256, 1, &descriptor_set_layout_size,
          descriptor_set_layout_sampled_image_x2_);

  // EDRAM contents reinterpretation buffer.
  // 90 MB with 9x resolution scaling - within the minimum
  // maxStorageBufferRange. The extended tile count takes 4x that and goes past
  // the minimum when scaled.
  if (!ui::vulkan::util::CreateDedicatedAllocationBuffer(
          vulkan_device,
          VkDeviceSize(edram_size_bytes() *
                       (draw_resolution_scale_x() * draw_resolution_scale_y())),
          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
          ui::vulkan::util::MemoryPurpose::kDeviceLocal, edram_buffer_,
          edram_buffer_memory_)) {
    XELOGE("VulkanRenderTargetCache: Failed to create the EDRAM buffer");
    Shutdown();
    return false;
  }
  // The first operation will likely be depth self-comparison.
  edram_buffer_usage_ = EdramBufferUsage::kFragmentRead;
  VkDescriptorPoolSize edram_storage_buffer_descriptor_pool_size;
  edram_storage_buffer_descriptor_pool_size.type =
      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  edram_storage_buffer_descriptor_pool_size.descriptorCount = 1;
  VkDescriptorPoolCreateInfo edram_storage_buffer_descriptor_pool_create_info;
  edram_storage_buffer_descriptor_pool_create_info.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  edram_storage_buffer_descriptor_pool_create_info.pNext = nullptr;
  edram_storage_buffer_descriptor_pool_create_info.flags = 0;
  edram_storage_buffer_descriptor_pool_create_info.maxSets = 1;
  edram_storage_buffer_descriptor_pool_create_info.poolSizeCount = 1;
  edram_storage_buffer_descriptor_pool_create_info.pPoolSizes =
      &edram_storage_buffer_descriptor_pool_size;
  if (dfn.vkCreateDescriptorPool(
          device, &edram_storage_buffer_descriptor_pool_create_info, nullptr,
          &edram_storage_buffer_descriptor_pool_) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the EDRAM buffer storage "
        "buffer descriptor pool");
    Shutdown();
    return false;
  }
  VkDescriptorSetAllocateInfo edram_storage_buffer_descriptor_set_allocate_info;
  edram_storage_buffer_descriptor_set_allocate_info.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  edram_storage_buffer_descriptor_set_allocate_info.pNext = nullptr;
  edram_storage_buffer_descriptor_set_allocate_info.descriptorPool =
      edram_storage_buffer_descriptor_pool_;
  edram_storage_buffer_descriptor_set_allocate_info.descriptorSetCount = 1;
  edram_storage_buffer_descriptor_set_allocate_info.pSetLayouts =
      &descriptor_set_layout_storage_buffer_;
  if (dfn.vkAllocateDescriptorSets(
          device, &edram_storage_buffer_descriptor_set_allocate_info,
          &edram_storage_buffer_descriptor_set_) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to allocate the EDRAM buffer storage "
        "buffer descriptor set");
    Shutdown();
    return false;
  }
  VkDescriptorBufferInfo edram_storage_buffer_descriptor_buffer_info;
  edram_storage_buffer_descriptor_buffer_info.buffer = edram_buffer_;
  edram_storage_buffer_descriptor_buffer_info.offset = 0;
  edram_storage_buffer_descriptor_buffer_info.range = VK_WHOLE_SIZE;
  VkWriteDescriptorSet edram_storage_buffer_descriptor_write;
  edram_storage_buffer_descriptor_write.sType =
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  edram_storage_buffer_descriptor_write.pNext = nullptr;
  edram_storage_buffer_descriptor_write.dstSet =
      edram_storage_buffer_descriptor_set_;
  edram_storage_buffer_descriptor_write.dstBinding = 0;
  edram_storage_buffer_descriptor_write.dstArrayElement = 0;
  edram_storage_buffer_descriptor_write.descriptorCount = 1;
  edram_storage_buffer_descriptor_write.descriptorType =
      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  edram_storage_buffer_descriptor_write.pImageInfo = nullptr;
  edram_storage_buffer_descriptor_write.pBufferInfo =
      &edram_storage_buffer_descriptor_buffer_info;
  edram_storage_buffer_descriptor_write.pTexelBufferView = nullptr;
  dfn.vkUpdateDescriptorSets(device, 1, &edram_storage_buffer_descriptor_write,
                             0, nullptr);

  bool draw_resolution_scaled = IsDrawResolutionScaled();

  // Resolve copy pipeline layout.
  VkDescriptorSetLayout
      resolve_copy_descriptor_set_layouts[kResolveCopyDescriptorSetCount] = {};
  resolve_copy_descriptor_set_layouts[kResolveCopyDescriptorSetEdram] =
      descriptor_set_layout_storage_buffer_;
  resolve_copy_descriptor_set_layouts[kResolveCopyDescriptorSetDest] =
      command_processor_.GetSingleTransientDescriptorLayout(
          VulkanCommandProcessor::SingleTransientDescriptorLayout ::
              kStorageBuffer);
  VkPushConstantRange resolve_copy_push_constant_range;
  resolve_copy_push_constant_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  resolve_copy_push_constant_range.offset = 0;
  // Potentially binding all of the shared memory at 1x resolution, but only
  // portions with scaled resolution.
  resolve_copy_push_constant_range.size =
      draw_resolution_scaled
          ? sizeof(draw_util::ResolveCopyShaderConstants::DestRelative)
          : sizeof(draw_util::ResolveCopyShaderConstants);
  VkPipelineLayoutCreateInfo resolve_copy_pipeline_layout_create_info;
  resolve_copy_pipeline_layout_create_info.sType =
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  resolve_copy_pipeline_layout_create_info.pNext = nullptr;
  resolve_copy_pipeline_layout_create_info.flags = 0;
  resolve_copy_pipeline_layout_create_info.setLayoutCount =
      kResolveCopyDescriptorSetCount;
  resolve_copy_pipeline_layout_create_info.pSetLayouts =
      resolve_copy_descriptor_set_layouts;
  resolve_copy_pipeline_layout_create_info.pushConstantRangeCount = 1;
  resolve_copy_pipeline_layout_create_info.pPushConstantRanges =
      &resolve_copy_push_constant_range;
  if (dfn.vkCreatePipelineLayout(
          device, &resolve_copy_pipeline_layout_create_info, nullptr,
          &resolve_copy_pipeline_layout_) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the resolve copy pipeline "
        "layout");
    Shutdown();
    return false;
  }
  if (draw_resolution_scaled) {
    // Second layout for fully native resolve copies.
    resolve_copy_push_constant_range.size =
        sizeof(draw_util::ResolveCopyShaderConstants);
    if (dfn.vkCreatePipelineLayout(
            device, &resolve_copy_pipeline_layout_create_info, nullptr,
            &resolve_copy_native_pipeline_layout_) != VK_SUCCESS) {
      XELOGE(
          "VulkanRenderTargetCache: Failed to create the native resolve copy "
          "pipeline layout");
      Shutdown();
      return false;
    }
  }

  // Resolve copy pipelines.
  for (size_t i = 0; i < size_t(draw_util::ResolveCopyShaderIndex::kCount);
       ++i) {
    const draw_util::ResolveCopyShaderInfo& resolve_copy_shader_info =
        draw_util::resolve_copy_shader_info[i];
    const ResolveCopyShaderCode& resolve_copy_shader_code =
        kResolveCopyShaders[i];
    // Somewhat verification whether resolve_copy_shaders_ is up to date.
    assert_true(resolve_copy_shader_code.unscaled &&
                resolve_copy_shader_code.unscaled_size_bytes);
    if (draw_resolution_scaled) {
      // Unscaled variant for fully native resolves.
      VkPipeline resolve_copy_native_pipeline =
          ui::vulkan::util::CreateComputePipeline(
              vulkan_device, resolve_copy_native_pipeline_layout_,
              resolve_copy_shader_code.unscaled,
              resolve_copy_shader_code.unscaled_size_bytes);
      if (resolve_copy_native_pipeline == VK_NULL_HANDLE) {
        XELOGE(
            "VulkanRenderTargetCache: Failed to create the native resolve "
            "copy pipeline {}",
            resolve_copy_shader_info.debug_name);
        Shutdown();
        return false;
      }
      vulkan_device->SetObjectName(VK_OBJECT_TYPE_PIPELINE,
                                   resolve_copy_native_pipeline,
                                   resolve_copy_shader_info.debug_name);
      resolve_copy_native_pipelines_[i] = resolve_copy_native_pipeline;
    }
    if (draw_resolution_scaled && !resolve_copy_shader_code.scaled) {
      continue;
    }
    // Resolve copy shaders use 64 threads per group. Request wave64 mode on
    // RDNA GPUs to ensure one full wave per group.
    VkPipeline resolve_copy_pipeline = ui::vulkan::util::CreateComputePipeline(
        vulkan_device, resolve_copy_pipeline_layout_,
        draw_resolution_scaled ? resolve_copy_shader_code.scaled
                               : resolve_copy_shader_code.unscaled,
        draw_resolution_scaled ? resolve_copy_shader_code.scaled_size_bytes
                               : resolve_copy_shader_code.unscaled_size_bytes,
        nullptr, "main", 64);
    if (resolve_copy_pipeline == VK_NULL_HANDLE) {
      XELOGE(
          "VulkanRenderTargetCache: Failed to create the resolve copy "
          "pipeline {}",
          resolve_copy_shader_info.debug_name);
      Shutdown();
      return false;
    }
    vulkan_device->SetObjectName(VK_OBJECT_TYPE_PIPELINE, resolve_copy_pipeline,
                                 resolve_copy_shader_info.debug_name);
    resolve_copy_pipelines_[i] = resolve_copy_pipeline;
  }

  // Store k_8_8_8_8_GAMMA as linear in R16G16B16A16_UNORM for conceptually
  // correct blending in linear color space, with the linear <-> gamma color
  // space conversion done in the pixel shader output, ownership transfer,
  // resolve dump and clear paths. Requires the format to be usable as a
  // blendable color attachment and as a sampled image (for transfers/dumps).
  constexpr VkFormatFeatureFlags kGammaUnorm16Features =
      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
      VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
      VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
  VkFormatProperties gamma_unorm16_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(
      physical_device, VK_FORMAT_R16G16B16A16_UNORM, &gamma_unorm16_properties);
  gamma_render_target_as_unorm16_ =
      cvars::gamma_render_target_as_unorm16 &&
      (gamma_unorm16_properties.optimalTilingFeatures &
       kGammaUnorm16Features) == kGammaUnorm16Features;

  // The 16-bit unorm views of the 16-bit float render targets, which take
  // the sampled usage of the images too.
  constexpr VkFormatFeatureFlags kFloat16AsUnorm16Features =
      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
      VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
  float16_as_unorm16_supported_ = true;
  for (VkFormat unorm16_format :
       {VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16B16A16_UNORM}) {
    VkFormatProperties unorm16_properties;
    ifn.vkGetPhysicalDeviceFormatProperties(physical_device, unorm16_format,
                                            &unorm16_properties);
    if ((unorm16_properties.optimalTilingFeatures &
         kFloat16AsUnorm16Features) != kFloat16AsUnorm16Features) {
      float16_as_unorm16_supported_ = false;
    }
  }

  depth_float24_round_ = cvars::depth_float24_round;
  // In-PS conversion requires per-sample shading under MSAA for intersections
  // to antialias; without sampleRateShading, fall back to transfer-time
  // conversion so the host/PS encoding stays consistent across all draws.
  depth_float24_conversion_supported_ = device_properties.sampleRateShading;
  depth_float24_convert_in_pixel_shader_ =
      cvars::depth_float24_convert_in_pixel_shader &&
      depth_float24_conversion_supported_;

  // The 2-bit alpha companions of the 7e3 render targets are attached at
  // color locations 4 to 7 with their own blending, and copied per sample.
  alpha_7e3_companions_supported_ = device_properties.maxColorAttachments >=
                                        2 * xenos::kMaxColorRenderTargets &&
                                    device_properties.independentBlend &&
                                    device_properties.sampleRateShading;
  if (alpha_7e3_companions_supported_) {
    VkPipelineLayoutCreateInfo alpha_7e3_copy_pipeline_layout_create_info = {};
    alpha_7e3_copy_pipeline_layout_create_info.sType =
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    alpha_7e3_copy_pipeline_layout_create_info.setLayoutCount = 1;
    alpha_7e3_copy_pipeline_layout_create_info.pSetLayouts =
        &descriptor_set_layout_sampled_image_;
    if (dfn.vkCreatePipelineLayout(
            device, &alpha_7e3_copy_pipeline_layout_create_info, nullptr,
            &alpha_7e3_copy_pipeline_layout_) != VK_SUCCESS) {
      XELOGE(
          "VulkanRenderTargetCache: Failed to create the 7e3 alpha copy "
          "pipeline layout");
      alpha_7e3_companions_supported_ = false;
    }
  }

  // Host depth storing pipeline layout.
  VkDescriptorSetLayout host_depth_store_descriptor_set_layouts[] = {
      // Destination EDRAM storage buffer.
      descriptor_set_layout_storage_buffer_,
      // Source depth / stencil texture (only depth is used).
      descriptor_set_layout_sampled_image_x2_,
  };
  VkPushConstantRange host_depth_store_push_constant_range;
  host_depth_store_push_constant_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  host_depth_store_push_constant_range.offset = 0;
  host_depth_store_push_constant_range.size = sizeof(HostDepthStoreConstants);
  VkPipelineLayoutCreateInfo host_depth_store_pipeline_layout_create_info;
  host_depth_store_pipeline_layout_create_info.sType =
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  host_depth_store_pipeline_layout_create_info.pNext = nullptr;
  host_depth_store_pipeline_layout_create_info.flags = 0;
  host_depth_store_pipeline_layout_create_info.setLayoutCount =
      uint32_t(xe::countof(host_depth_store_descriptor_set_layouts));
  host_depth_store_pipeline_layout_create_info.pSetLayouts =
      host_depth_store_descriptor_set_layouts;
  host_depth_store_pipeline_layout_create_info.pushConstantRangeCount = 1;
  host_depth_store_pipeline_layout_create_info.pPushConstantRanges =
      &host_depth_store_push_constant_range;
  if (dfn.vkCreatePipelineLayout(
          device, &host_depth_store_pipeline_layout_create_info, nullptr,
          &host_depth_store_pipeline_layout_) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the host depth storing "
        "pipeline layout");
    Shutdown();
    return false;
  }
  constexpr std::pair<const uint32_t*, size_t> host_depth_store_shaders[] = {
      {shaders::host_depth_store_1xmsaa_cs,
       sizeof(shaders::host_depth_store_1xmsaa_cs)},
      {shaders::host_depth_store_2xmsaa_cs,
       sizeof(shaders::host_depth_store_2xmsaa_cs)},
      {shaders::host_depth_store_4xmsaa_cs,
       sizeof(shaders::host_depth_store_4xmsaa_cs)},
  };
  for (size_t i = 0; i < xe::countof(host_depth_store_shaders); ++i) {
    const std::pair<const uint32_t*, size_t> host_depth_store_shader =
        host_depth_store_shaders[i];
    // Host depth store shaders use 8x8 = 64 threads per group. Request wave64
    // mode on RDNA GPUs to ensure one full wave per group.
    VkPipeline host_depth_store_pipeline =
        ui::vulkan::util::CreateComputePipeline(
            vulkan_device, host_depth_store_pipeline_layout_,
            host_depth_store_shader.first, host_depth_store_shader.second,
            nullptr, "main", 64);
    if (host_depth_store_pipeline == VK_NULL_HANDLE) {
      XELOGE(
          "VulkanRenderTargetCache: Failed to create the {}-sample host "
          "depth storing pipeline",
          uint32_t(1) << i);
      Shutdown();
      return false;
    }
    host_depth_store_pipelines_[i] = host_depth_store_pipeline;
  }

  // Transfer and clear vertex buffer, for quads of up to tile granularity.
  transfer_vertex_buffer_pool_ =
      std::make_unique<ui::vulkan::VulkanUploadBufferPool>(
          vulkan_device, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
          std::max(ui::vulkan::VulkanUploadBufferPool::kDefaultPageSize,
                   sizeof(float) * 2 * 6 *
                       Transfer::kMaxCutoutBorderRectangles *
                       edram_tile_count()));

  // Transfer vertex shader.
  transfer_passthrough_vertex_shader_ = ui::vulkan::util::CreateShaderModule(
      vulkan_device, shaders::passthrough_position_xy_vs,
      sizeof(shaders::passthrough_position_xy_vs));
  if (transfer_passthrough_vertex_shader_ == VK_NULL_HANDLE) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the render target "
        "ownership transfer vertex shader");
    Shutdown();
    return false;
  }

  // Transfer pipeline layouts.
  VkDescriptorSetLayout transfer_pipeline_layout_descriptor_set_layouts
      [kEdramTransferUsedDescriptorSetCount];
  VkPushConstantRange transfer_pipeline_layout_push_constant_range;
  transfer_pipeline_layout_push_constant_range.stageFlags =
      VK_SHADER_STAGE_FRAGMENT_BIT;
  transfer_pipeline_layout_push_constant_range.offset = 0;
  VkPipelineLayoutCreateInfo transfer_pipeline_layout_create_info;
  transfer_pipeline_layout_create_info.sType =
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  transfer_pipeline_layout_create_info.pNext = nullptr;
  transfer_pipeline_layout_create_info.flags = 0;
  transfer_pipeline_layout_create_info.pSetLayouts =
      transfer_pipeline_layout_descriptor_set_layouts;
  transfer_pipeline_layout_create_info.pPushConstantRanges =
      &transfer_pipeline_layout_push_constant_range;
  for (size_t i = 0; i < size_t(EdramTransferPipelineLayoutIndex::kCount);
       ++i) {
    const EdramTransferPipelineLayoutInfo& transfer_pipeline_layout_info =
        kEdramTransferPipelineLayoutInfos[i];
    transfer_pipeline_layout_create_info.setLayoutCount = 0;
    uint32_t transfer_pipeline_layout_descriptor_sets_remaining =
        transfer_pipeline_layout_info.used_descriptor_sets;
    uint32_t transfer_pipeline_layout_descriptor_set_index;
    while (
        xe::bit_scan_forward(transfer_pipeline_layout_descriptor_sets_remaining,
                             &transfer_pipeline_layout_descriptor_set_index)) {
      transfer_pipeline_layout_descriptor_sets_remaining &=
          ~(uint32_t(1) << transfer_pipeline_layout_descriptor_set_index);
      VkDescriptorSetLayout transfer_pipeline_layout_descriptor_set_layout =
          VK_NULL_HANDLE;
      switch (EdramTransferUsedDescriptorSet(
          transfer_pipeline_layout_descriptor_set_index)) {
        case kEdramTransferUsedDescriptorSetHostDepthBuffer:
          transfer_pipeline_layout_descriptor_set_layout =
              descriptor_set_layout_storage_buffer_;
          break;
        case kEdramTransferUsedDescriptorSetHostDepthStencilTextures:
        case kEdramTransferUsedDescriptorSetDepthStencilTextures:
          transfer_pipeline_layout_descriptor_set_layout =
              descriptor_set_layout_sampled_image_x2_;
          break;
        case kEdramTransferUsedDescriptorSetColorTexture:
          transfer_pipeline_layout_descriptor_set_layout =
              descriptor_set_layout_sampled_image_;
          break;
        default:
          assert_unhandled_case(EdramTransferUsedDescriptorSet(
              transfer_pipeline_layout_descriptor_set_index));
      }
      transfer_pipeline_layout_descriptor_set_layouts
          [transfer_pipeline_layout_create_info.setLayoutCount++] =
              transfer_pipeline_layout_descriptor_set_layout;
    }
    transfer_pipeline_layout_push_constant_range.size = uint32_t(
        sizeof(uint32_t) *
        xe::bit_count(transfer_pipeline_layout_info.used_push_constant_dwords));
    transfer_pipeline_layout_create_info.pushConstantRangeCount =
        transfer_pipeline_layout_info.used_push_constant_dwords ? 1 : 0;
    if (dfn.vkCreatePipelineLayout(
            device, &transfer_pipeline_layout_create_info, nullptr,
            &transfer_pipeline_layouts_[i]) != VK_SUCCESS) {
      XELOGE(
          "VulkanRenderTargetCache: Failed to create the render target "
          "ownership transfer pipeline layout {}",
          i);
      Shutdown();
      return false;
    }
  }

  // Dump pipeline layouts.
  VkDescriptorSetLayout
      dump_pipeline_layout_descriptor_set_layouts[kDumpDescriptorSetCount];
  dump_pipeline_layout_descriptor_set_layouts[kDumpDescriptorSetEdram] =
      descriptor_set_layout_storage_buffer_;
  dump_pipeline_layout_descriptor_set_layouts[kDumpDescriptorSetSource] =
      descriptor_set_layout_sampled_image_;
  VkPushConstantRange dump_pipeline_layout_push_constant_range;
  dump_pipeline_layout_push_constant_range.stageFlags =
      VK_SHADER_STAGE_COMPUTE_BIT;
  dump_pipeline_layout_push_constant_range.offset = 0;
  dump_pipeline_layout_push_constant_range.size =
      sizeof(uint32_t) * kEdramDumpShaderPushConstantCount;
  VkPipelineLayoutCreateInfo dump_pipeline_layout_create_info;
  dump_pipeline_layout_create_info.sType =
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  dump_pipeline_layout_create_info.pNext = nullptr;
  dump_pipeline_layout_create_info.flags = 0;
  dump_pipeline_layout_create_info.setLayoutCount =
      uint32_t(xe::countof(dump_pipeline_layout_descriptor_set_layouts));
  dump_pipeline_layout_create_info.pSetLayouts =
      dump_pipeline_layout_descriptor_set_layouts;
  dump_pipeline_layout_create_info.pushConstantRangeCount = 1;
  dump_pipeline_layout_create_info.pPushConstantRanges =
      &dump_pipeline_layout_push_constant_range;
  if (dfn.vkCreatePipelineLayout(device, &dump_pipeline_layout_create_info,
                                 nullptr,
                                 &dump_pipeline_layout_color_) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the color render target "
        "dumping pipeline layout");
    Shutdown();
    return false;
  }
  dump_pipeline_layout_descriptor_set_layouts[kDumpDescriptorSetSource] =
      descriptor_set_layout_sampled_image_x2_;
  if (dfn.vkCreatePipelineLayout(device, &dump_pipeline_layout_create_info,
                                 nullptr,
                                 &dump_pipeline_layout_depth_) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the depth render target "
        "dumping pipeline layout");
    Shutdown();
    return false;
  }

  // Reset the last update structures.
  last_update_render_pass_key_ = RenderPassKey();
  last_update_render_pass_ = VK_NULL_HANDLE;
  last_update_framebuffer_pitch_tiles_at_32bpp_ = 0;
  std::memset(last_update_framebuffer_attachments_, 0,
              sizeof(last_update_framebuffer_attachments_));
  last_update_framebuffer_ = VK_NULL_HANDLE;

  InitializeCommon();
  return true;
}

void VulkanRenderTargetCache::Shutdown(bool from_destructor) {
  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // Destroy all render targets before the descriptor set pool is destroyed -
  // may happen if shutting down the VulkanRenderTargetCache by destroying it,
  // so ShutdownCommon is called by the RenderTargetCache destructor, when it's
  // already too late.
  retired_render_targets_.clear();
  DestroyAllRenderTargets(true);

  for (const auto& dump_pipeline_pair : dump_pipelines_) {
    // May be null to prevent recreation attempts.
    if (dump_pipeline_pair.second != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, dump_pipeline_pair.second, nullptr);
    }
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                         dump_pipeline_layout_depth_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                         dump_pipeline_layout_color_);

  for (const auto& transfer_pipeline_array_pair : transfer_pipelines_) {
    for (VkPipeline transfer_pipeline : transfer_pipeline_array_pair.second) {
      // May be null to prevent recreation attempts.
      if (transfer_pipeline != VK_NULL_HANDLE) {
        dfn.vkDestroyPipeline(device, transfer_pipeline, nullptr);
      }
    }
  }
  transfer_pipelines_.clear();
  for (const auto& transfer_shader_pair : transfer_shaders_) {
    if (transfer_shader_pair.second != VK_NULL_HANDLE) {
      dfn.vkDestroyShaderModule(device, transfer_shader_pair.second, nullptr);
    }
  }
  transfer_shaders_.clear();
  for (size_t i = 0; i < size_t(EdramTransferPipelineLayoutIndex::kCount);
       ++i) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                           transfer_pipeline_layouts_[i]);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         transfer_passthrough_vertex_shader_);
  transfer_vertex_buffer_pool_.reset();

  for (size_t i = 0; i < xe::countof(host_depth_store_pipelines_); ++i) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device,
                                           host_depth_store_pipelines_[i]);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                         host_depth_store_pipeline_layout_);

  last_update_framebuffer_ = VK_NULL_HANDLE;
  for (const auto& framebuffer_pair : framebuffers_) {
    dfn.vkDestroyFramebuffer(device, framebuffer_pair.second.framebuffer,
                             nullptr);
  }
  framebuffers_.clear();

  for (size_t i = 0; i < 2; ++i) {
    for (VkPipeline& pipeline : alpha_7e3_copy_pipelines_[i]) {
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device,
                                             pipeline);
    }
    for (VkShaderModule& shader : alpha_7e3_copy_shaders_[i]) {
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                             shader);
    }
  }
  std::memset(alpha_7e3_copy_pipelines_created_, 0,
              sizeof(alpha_7e3_copy_pipelines_created_));
  std::memset(alpha_7e3_copy_shaders_created_, 0,
              sizeof(alpha_7e3_copy_shaders_created_));
  for (VkRenderPass& render_pass : alpha_7e3_companion_render_passes_) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyRenderPass, device,
                                           render_pass);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                         alpha_7e3_copy_pipeline_layout_);

  last_update_render_pass_ = VK_NULL_HANDLE;
  for (const auto& render_pass_pair : render_passes_) {
    if (render_pass_pair.second != VK_NULL_HANDLE) {
      dfn.vkDestroyRenderPass(device, render_pass_pair.second, nullptr);
    }
  }
  render_passes_.clear();

  for (VkPipeline& resolve_copy_native_pipeline :
       resolve_copy_native_pipelines_) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device,
                                           resolve_copy_native_pipeline);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                         resolve_copy_native_pipeline_layout_);
  for (VkPipeline& resolve_copy_pipeline : resolve_copy_pipelines_) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device,
                                           resolve_copy_pipeline);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                         resolve_copy_pipeline_layout_);

  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device,
                                         edram_storage_buffer_descriptor_pool_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device,
                                         edram_buffer_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device,
                                         edram_buffer_memory_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device,
                                         edram_snapshot_restore_buffer_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device,
                                         edram_snapshot_restore_buffer_memory_);
  EndEdramSnapshotReadback();

  descriptor_set_pool_sampled_image_x2_.reset();
  descriptor_set_pool_sampled_image_.reset();

  ui::vulkan::util::DestroyAndNullHandle(
      dfn.vkDestroyDescriptorSetLayout, device,
      descriptor_set_layout_sampled_image_x2_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout,
                                         device,
                                         descriptor_set_layout_sampled_image_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout,
                                         device,
                                         descriptor_set_layout_storage_buffer_);

  if (!from_destructor) {
    ShutdownCommon();
  }
}

void VulkanRenderTargetCache::ClearCache() {
  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // Framebuffer objects must be destroyed because they reference views of
  // attachment images, which may be removed by the common ClearCache.
  last_update_framebuffer_ = VK_NULL_HANDLE;
  for (const auto& framebuffer_pair : framebuffers_) {
    dfn.vkDestroyFramebuffer(device, framebuffer_pair.second.framebuffer,
                             nullptr);
  }
  framebuffers_.clear();

  last_update_render_pass_ = VK_NULL_HANDLE;
  for (const auto& render_pass_pair : render_passes_) {
    dfn.vkDestroyRenderPass(device, render_pass_pair.second, nullptr);
  }
  render_passes_.clear();

  RenderTargetCache::ClearCache();
}

void VulkanRenderTargetCache::CompletedSubmissionUpdated() {
  SCOPE_profile_cpu_f("gpu");
  uint64_t completed_submission = command_processor_.GetCompletedSubmission();
  while (!retired_render_targets_.empty() &&
         retired_render_targets_.front().first <= completed_submission) {
    retired_render_targets_.pop_front();
  }
  if (transfer_vertex_buffer_pool_) {
    transfer_vertex_buffer_pool_->Reclaim(completed_submission);
  }
}

void VulkanRenderTargetCache::DestroyFramebuffersWhenIdle() {
  // Framebuffers reference views of the attachment images but aren't keyed by
  // the render targets, so drop all of them, ending the render pass that may
  // use one.
  command_processor_.EndRenderPass();
  last_update_framebuffer_ = nullptr;
  std::memset(last_update_framebuffer_attachments_, 0,
              sizeof(last_update_framebuffer_attachments_));
  for (const auto& framebuffer_pair : framebuffers_) {
    command_processor_.DestroyFramebufferWhenIdle(
        framebuffer_pair.second.framebuffer);
  }
  framebuffers_.clear();
}

void VulkanRenderTargetCache::RenderTargetReused(RenderTarget& render_target,
                                                 RenderTargetKey old_key) {
  DestroyFramebuffersWhenIdle();
  // The companion holds the old render target's alpha.
  static_cast<VulkanRenderTarget&>(render_target)
      .SetAlpha7e3Newer(VulkanRenderTarget::Alpha7e3Newer::kFloat16);
}

void VulkanRenderTargetCache::EndSubmission() {
  if (transfer_vertex_buffer_pool_) {
    transfer_vertex_buffer_pool_->FlushWrites();
  }
}

bool VulkanRenderTargetCache::Resolve(
    const Memory& memory, VulkanSharedMemory& shared_memory,
    VulkanTextureCache& texture_cache, uint32_t& written_address_out,
    uint32_t& written_length_out, reg::RB_COPY_DEST_INFO* copy_dest_info_out,
    bool* written_scaled_out) {
  SCOPE_profile_cpu_f("gpu");
  written_address_out = 0;
  written_length_out = 0;
  if (written_scaled_out) {
    *written_scaled_out = false;
  }

  bool draw_resolution_scaled = IsDrawResolutionScaled();

  draw_util::ResolveInfo resolve_info;
  if (!draw_util::GetResolveInfo(
          register_file(), memory, trace_writer_, draw_resolution_scale_x(),
          draw_resolution_scale_y(), edram_tile_count(),
          IsFixedRG16TruncatedToMinus1To1(),
          IsFixedRGBA16TruncatedToMinus1To1(), resolve_info)) {
    XELOGE("Resolve: GetResolveInfo failed");
    return false;
  }

  // Nothing to copy/clear.
  if (!resolve_info.coordinate_info.width_div_8 || !resolve_info.height_div_8) {
    return true;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  DeferredCommandBuffer& command_buffer =
      command_processor_.deferred_command_buffer();

  if (IsResolvedAgain()) {
    // Skip the copy, as the strip may still read what it would replace.
    resolve_info.copy_dest_extent_length = 0;
  }

  // Copy at 1x1 if all render targets owning the source are native.
  bool copy_native = false;
  uint32_t dump_base = 0;
  uint32_t dump_row_length_used = 0;
  uint32_t dump_rows = 0;
  uint32_t dump_pitch = 0;
  if (resolve_info.copy_dest_extent_length) {
    resolve_info.GetCopyEdramTileSpan(dump_base, dump_row_length_used,
                                      dump_rows, dump_pitch);
    PrepareStripsToResolve(dump_base, dump_row_length_used, dump_rows,
                           dump_pitch);
    copy_native = IsResolveSourceNativeOnly(dump_base, dump_row_length_used,
                                            dump_rows, dump_pitch);
    if (copy_native) {
      // Redo the resolve info at 1x1 for the unscaled copy shader.
      if (!draw_util::GetResolveInfo(
              register_file(), memory, trace_writer_, 1, 1, edram_tile_count(),
              IsFixedRG16TruncatedToMinus1To1(),
              IsFixedRGBA16TruncatedToMinus1To1(), resolve_info)) {
        return false;
      }
    }
  }
  if (resolve_info.copy_dest_extent_length && draw_resolution_scaled &&
      !copy_native &&
      resolve_info.rb_copy_control.copy_command ==
          xenos::CopyCommand::kConvertTo1111) {
    XELOGW("Resolve copy command 2 is not supported with resolution scaling");
    // Skip the copy, but still perform the clears.
    resolve_info.copy_dest_extent_length = 0;
  }

  // Copying.
  bool copied = false;
  if (resolve_info.copy_dest_extent_length) {
    if (command_processor_.debug_markers_enabled() || cvars::log_resolves) {
      char label[draw_util::kDebugMarkerLabelMaxLength];
      draw_util::FormatResolveCopyDebugMarker(label, sizeof(label),
                                              resolve_info);
      command_processor_.PushDebugMarker("%s", label);
    }

    draw_util::ResolveCopyShaderConstants copy_shader_constants;
    uint32_t copy_group_count_x, copy_group_count_y;
    draw_util::ResolveCopyShaderIndex copy_shader = resolve_info.GetCopyShader(
        copy_native ? 1 : draw_resolution_scale_x(),
        copy_native ? 1 : draw_resolution_scale_y(), copy_shader_constants,
        copy_group_count_x, copy_group_count_y);
    assert_true(copy_group_count_x && copy_group_count_y);

    bool copy_dest_scaled = draw_resolution_scaled && !copy_native;

    bool resolved_directly = false;
    // Read the render targets straight into shared memory where the copy
    // wouldn't have converted anything, otherwise dump the current contents
    // of the ones owning the affected range to edram_buffer_ for it.
    if (cvars::direct_host_resolve &&
        GetDirectResolveEligibility(resolve_info, copy_shader) ==
            DirectResolveEligibility::kEligible) {
      resolved_directly = DirectResolveRenderTargets(
          resolve_info, copy_shader_constants, dump_base, dump_row_length_used,
          dump_rows, dump_pitch, copy_dest_scaled, shared_memory,
          texture_cache);
    }
    if (!resolved_directly) {
      DumpRenderTargets(dump_base, dump_row_length_used, dump_rows, dump_pitch,
                        copy_native);
    }

    if (resolved_directly) {
      texture_cache.MarkRangeAsResolved(
          resolve_info.copy_dest_extent_start,
          resolve_info.copy_dest_extent_length, copy_dest_scaled,
          draw_util::GetResolveDownscalePixelSizeLog2(
              resolve_info.copy_dest_info));
      written_address_out = resolve_info.copy_dest_extent_start;
      written_length_out = resolve_info.copy_dest_extent_length;
      if (copy_dest_info_out) {
        *copy_dest_info_out = resolve_info.copy_dest_info;
      }
      if (written_scaled_out) {
        *written_scaled_out = copy_dest_scaled;
      }
      copied = true;
    } else if (copy_shader != draw_util::ResolveCopyShaderIndex::kUnknown) {
      const draw_util::ResolveCopyShaderInfo& copy_shader_info =
          draw_util::resolve_copy_shader_info[size_t(copy_shader)];

      // Make sure there is memory to write to.
      bool copy_dest_committed;
      // TODO(Triang3l): Resolution-scaled buffer committing.
      copy_dest_committed =
          shared_memory.RequestRange(resolve_info.copy_dest_extent_start,
                                     resolve_info.copy_dest_extent_length);
      if (!copy_dest_committed) {
        XELOGE(
            "VulkanRenderTargetCache: Failed to obtain the resolve destination "
            "memory region");
      } else {
        // TODO(Triang3l): Switching between descriptors if exceeding
        // maxStorageBufferRange.
        // Bind the whole shared memory buffer persistently when possible
        // (passing the destination byte offset via dest_base) instead of
        // allocating and writing a per-resolve descriptor. Only a scaled
        // destination uses a separate buffer - native copies write to shared
        // memory even with resolution scaling on.
        const bool use_persistent_dest =
            texture_cache.shared_memory_persistent_descriptor_set() !=
                VK_NULL_HANDLE &&
            !copy_dest_scaled;
        VkDescriptorSet descriptor_set_dest =
            use_persistent_dest
                ? texture_cache.shared_memory_persistent_descriptor_set()
                : command_processor_.AllocateSingleTransientDescriptor(
                      VulkanCommandProcessor::SingleTransientDescriptorLayout ::
                          kStorageBuffer);
        if (descriptor_set_dest != VK_NULL_HANDLE) {
          // Write the destination descriptor.
          VkDescriptorBufferInfo write_descriptor_set_dest_buffer_info;

          bool scaled_buffer_ready = false;
          if (copy_dest_scaled) {
            // For scaled resolve, ensure the scaled buffer exists and bind to
            // it
            uint32_t dest_address = resolve_info.copy_dest_base;
            uint32_t dest_length = resolve_info.copy_dest_extent_start -
                                   resolve_info.copy_dest_base +
                                   resolve_info.copy_dest_extent_length;

            // Ensure scaled resolve memory is committed
            scaled_buffer_ready = true;
            if (!texture_cache.EnsureScaledResolveMemoryCommittedPublic(
                    dest_address, dest_length)) {
              XELOGE(
                  "Failed to commit scaled resolve memory for resolve dest at "
                  "0x{:08X}",
                  dest_address);
              scaled_buffer_ready = false;
            }

            // Make the range current to get the buffer
            if (scaled_buffer_ready &&
                !texture_cache.MakeScaledResolveRangeCurrent(dest_address,
                                                             dest_length)) {
              XELOGE(
                  "Failed to make scaled resolve range current for resolve "
                  "dest at 0x{:08X}",
                  dest_address);
              scaled_buffer_ready = false;
            }

            // Get the current scaled buffer
            VkBuffer scaled_buffer = VK_NULL_HANDLE;
            if (scaled_buffer_ready) {
              scaled_buffer = texture_cache.GetCurrentScaledResolveBuffer();
              if (scaled_buffer == VK_NULL_HANDLE) {
                XELOGE(
                    "No current scaled resolve buffer for resolve dest at "
                    "0x{:08X}",
                    dest_address);
                scaled_buffer_ready = false;
              }
            }

            if (scaled_buffer_ready) {
              // Calculate offset within the scaled buffer
              uint32_t draw_resolution_scale_area =
                  draw_resolution_scale_x() * draw_resolution_scale_y();
              uint64_t scaled_offset =
                  uint64_t(dest_address) * draw_resolution_scale_area;
              uint64_t buffer_relative_offset =
                  scaled_offset -
                  texture_cache.GetCurrentScaledResolveBufferBaseOffset();

              write_descriptor_set_dest_buffer_info.buffer = scaled_buffer;
              write_descriptor_set_dest_buffer_info.offset =
                  buffer_relative_offset;
              write_descriptor_set_dest_buffer_info.range =
                  dest_length * draw_resolution_scale_area;
            }
          }

          if (!scaled_buffer_ready && !use_persistent_dest) {
            // Write unscaled or native resolves to shared memory.
            if (copy_dest_scaled) {
              XELOGW(
                  "Falling back to unscaled resolve at 0x{:08X} - scaled "
                  "buffer not available",
                  resolve_info.copy_dest_base);
            }
            write_descriptor_set_dest_buffer_info.buffer =
                shared_memory.buffer();
            write_descriptor_set_dest_buffer_info.offset =
                resolve_info.copy_dest_base;
            write_descriptor_set_dest_buffer_info.range =
                resolve_info.copy_dest_extent_start -
                resolve_info.copy_dest_base +
                resolve_info.copy_dest_extent_length;
          }
          if (!use_persistent_dest) {
            VkWriteDescriptorSet write_descriptor_set_dest;
            write_descriptor_set_dest.sType =
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write_descriptor_set_dest.pNext = nullptr;
            write_descriptor_set_dest.dstSet = descriptor_set_dest;
            write_descriptor_set_dest.dstBinding = 0;
            write_descriptor_set_dest.dstArrayElement = 0;
            write_descriptor_set_dest.descriptorCount = 1;
            write_descriptor_set_dest.descriptorType =
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            write_descriptor_set_dest.pImageInfo = nullptr;
            write_descriptor_set_dest.pBufferInfo =
                &write_descriptor_set_dest_buffer_info;
            write_descriptor_set_dest.pTexelBufferView = nullptr;
            dfn.vkUpdateDescriptorSets(device, 1, &write_descriptor_set_dest, 0,
                                       nullptr);
          }

          // Submit the resolve.
          if (!scaled_buffer_ready) {
            // Regular unscaled - transition shared memory for write
            shared_memory.Use(VulkanSharedMemory::Usage::kComputeWrite,
                              std::pair<uint32_t, uint32_t>(
                                  resolve_info.copy_dest_extent_start,
                                  resolve_info.copy_dest_extent_length));
          } else {
            // Scaled - the buffer goes from compute shader read (texture
            // loading) to compute shader write. Pushed rather than recorded
            // directly so SubmitBarriers ends the render pass around it.
            VkBuffer scaled_buffer =
                texture_cache.GetCurrentScaledResolveBuffer();
            if (scaled_buffer != VK_NULL_HANDLE) {
              command_processor_.PushBufferMemoryBarrier(
                  scaled_buffer, 0, VK_WHOLE_SIZE,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            }
          }
          UseEdramBuffer(EdramBufferUsage::kComputeRead);
          // Fully native resolves use the unscaled shader variant with the
          // full push constant layout.
          VkPipelineLayout copy_pipeline_layout =
              copy_native ? resolve_copy_native_pipeline_layout_
                          : resolve_copy_pipeline_layout_;
          command_processor_.BindExternalComputePipeline(
              copy_native ? resolve_copy_native_pipelines_[size_t(copy_shader)]
                          : resolve_copy_pipelines_[size_t(copy_shader)]);
          VkDescriptorSet descriptor_sets[kResolveCopyDescriptorSetCount] = {};
          descriptor_sets[kResolveCopyDescriptorSetEdram] =
              edram_storage_buffer_descriptor_set_;
          descriptor_sets[kResolveCopyDescriptorSetDest] = descriptor_set_dest;
          command_buffer.CmdVkBindDescriptorSets(
              VK_PIPELINE_BIND_POINT_COMPUTE, copy_pipeline_layout, 0,
              uint32_t(xe::countof(descriptor_sets)), descriptor_sets, 0,
              nullptr);
          if (copy_dest_scaled) {
            command_buffer.CmdVkPushConstants(
                copy_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                sizeof(copy_shader_constants.dest_relative),
                &copy_shader_constants.dest_relative);
          } else {
            // TODO(Triang3l): Multiple shared memory bindings in case of
            // splitting due to maxStorageBufferRange overflow.
            if (!use_persistent_dest) {
              // The descriptor is offset to the destination, so make dest_base
              // relative to it. With the whole buffer bound persistently,
              // dest_base stays the absolute byte offset.
              copy_shader_constants.dest_base -=
                  uint32_t(write_descriptor_set_dest_buffer_info.offset);
            }
            command_buffer.CmdVkPushConstants(
                copy_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                sizeof(copy_shader_constants), &copy_shader_constants);
          }
          command_processor_.SubmitBarriers(true);
          command_buffer.CmdVkDispatch(copy_group_count_x, copy_group_count_y,
                                       1);

          // Make the scaled resolve buffer write visible to later reads.
          if (scaled_buffer_ready) {
            VkBuffer scaled_buffer =
                texture_cache.GetCurrentScaledResolveBuffer();
            if (scaled_buffer != VK_NULL_HANDLE) {
              command_processor_.PushBufferMemoryBarrier(
                  scaled_buffer, 0, VK_WHOLE_SIZE,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            }
          }

          // Mark the range as scaled only if that's where the data actually
          // went.
          texture_cache.MarkRangeAsResolved(
              resolve_info.copy_dest_extent_start,
              resolve_info.copy_dest_extent_length, scaled_buffer_ready,
              draw_util::GetResolveDownscalePixelSizeLog2(
                  resolve_info.copy_dest_info));
          written_address_out = resolve_info.copy_dest_extent_start;
          written_length_out = resolve_info.copy_dest_extent_length;
          if (copy_dest_info_out) {
            // Normalized copy format (depth format for depth resolves) - the
            // texel size the readback downscale expects for the extent.
            *copy_dest_info_out = resolve_info.copy_dest_info;
          }
          if (written_scaled_out) {
            *written_scaled_out = scaled_buffer_ready;
          }
          copied = true;
        }
      }
    }
    // A table built in slices of a 3D or stacked texture only has the
    // console's values if rendered at 1x, so its pitch class renders natively
    // from now on.
    if (copied && copy_dest_scaled &&
        texture_cache.IsResolveFillingVolumeSlices(
            resolve_info.copy_dest_extent_start,
            resolve_info.coordinate_info.width_div_8 * 8,
            resolve_info.height_div_8 * 8)) {
      const draw_util::ResolveEdramInfo& edram_info =
          resolve_info.IsCopyingDepth() ? resolve_info.depth_edram_info
                                        : resolve_info.color_edram_info;
      LearnNativePitchClass(
          edram_info.format_is_64bpp ? edram_info.pitch_tiles >> 1
                                     : edram_info.pitch_tiles,
          edram_info.msaa_samples, NativePitchClassReason::kResolveTexture);
    }
    command_processor_.PopDebugMarker();
  } else {
    copied = true;
  }

  // Clearing.
  bool cleared = false;
  bool clear_depth = resolve_info.IsClearingDepth();
  bool clear_color = resolve_info.IsClearingColor();
  if (clear_depth || clear_color) {
    if (command_processor_.debug_markers_enabled() || cvars::log_resolves) {
      char label[draw_util::kDebugMarkerLabelMaxLength];
      draw_util::FormatResolveClearDebugMarker(
          label, sizeof(label), resolve_info, clear_depth, clear_color);
      command_processor_.PushDebugMarker("%s", label);
    }
    Transfer::Rectangle clear_rectangle;
    RenderTarget* clear_render_targets[2];
    // If PrepareHostRenderTargetsResolveClear returns false, may be just an
    // empty region (success) or an error - don't care.
    if (PrepareHostRenderTargetsResolveClear(
            resolve_info, clear_rectangle, clear_render_targets[0],
            clear_transfers_[0], clear_render_targets[1],
            clear_transfers_[1])) {
      uint64_t clear_values[2];
      clear_values[0] = resolve_info.rb_depth_clear;
      // For 64bpp formats, RB_COLOR_CLEAR_LO is the lower 32 bits of the
      // packed clear value. RB_COLOR_CLEAR is the upper 32 bits and, for
      // 32bpp formats, the whole value.
      clear_values[1] = resolve_info.color_edram_info.format_is_64bpp
                            ? resolve_info.rb_color_clear_lo |
                                  (uint64_t(resolve_info.rb_color_clear) << 32)
                            : resolve_info.rb_color_clear;
      PerformTransfersAndResolveClears(2, clear_render_targets,
                                       clear_transfers_, clear_values,
                                       &clear_rectangle);
    }
    cleared = true;
    command_processor_.PopDebugMarker();
  } else {
    cleared = true;
  }

  return copied && cleared;
}

bool VulkanRenderTargetCache::Update(
    bool is_rasterization_done, reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask,
    uint32_t color_targets_written_on_every_path, const Shader& vertex_shader,
    int32_t window_offset_tiles) {
  SCOPE_profile_cpu_f("gpu");
  if (!RenderTargetCache::Update(
          is_rasterization_done, normalized_depth_control,
          normalized_color_mask, color_targets_written_on_every_path,
          vertex_shader, window_offset_tiles)) {
    return false;
  }

  auto rb_surface_info = register_file().Get<reg::RB_SURFACE_INFO>();

  RenderPassKey render_pass_key;
  render_pass_key.msaa_samples = rb_surface_info.msaa_samples;

  RenderTarget* const* depth_and_color_render_targets =
      last_update_accumulated_render_targets();

  PerformTransfersAndResolveClears(1 + xenos::kMaxColorRenderTargets,
                                   depth_and_color_render_targets,
                                   last_update_transfers());

  if (depth_and_color_render_targets[0]) {
    render_pass_key.depth_and_color_used |= 1 << 0;
    render_pass_key.depth_format =
        depth_and_color_render_targets[0]->key().GetDepthFormat();
  }
  if (depth_and_color_render_targets[1]) {
    render_pass_key.depth_and_color_used |= 1 << 1;
    render_pass_key.color_0_view_format =
        depth_and_color_render_targets[1]->key().GetColorFormat();
  }
  if (depth_and_color_render_targets[2]) {
    render_pass_key.depth_and_color_used |= 1 << 2;
    render_pass_key.color_1_view_format =
        depth_and_color_render_targets[2]->key().GetColorFormat();
  }
  if (depth_and_color_render_targets[3]) {
    render_pass_key.depth_and_color_used |= 1 << 3;
    render_pass_key.color_2_view_format =
        depth_and_color_render_targets[3]->key().GetColorFormat();
  }
  if (depth_and_color_render_targets[4]) {
    render_pass_key.depth_and_color_used |= 1 << 4;
    render_pass_key.color_3_view_format =
        depth_and_color_render_targets[4]->key().GetColorFormat();
  }

  // The draw writes the Xenos float16 bits of a 16-bit float render
  // target that it doesn't blend.
  if (float16_as_unorm16_supported_) {
    const RegisterFile& regs = register_file();
    for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      RenderTarget* rt = depth_and_color_render_targets[1 + i];
      if (!rt || !((normalized_color_mask >> (4 * i)) & 0b1111) ||
          GetFloat16AsUnorm16VulkanFormat(rt->key().GetColorFormat()) ==
              VK_FORMAT_UNDEFINED) {
        continue;
      }
      // 1 * source + 0 * destination.
      if ((regs.Get<reg::RB_BLENDCONTROL>(
                   reg::RB_BLENDCONTROL::rt_register_indices[i])
               .value &
           0x1FFF1FFF) == 0x00010001) {
        render_pass_key.color_float16_as_unorm16 |= uint32_t(1) << i;
      }
    }
  }

  // The draw blends the alpha of a 7e3 render target in both of its
  // images, the companion's is the current one after it.
  bool alpha_7e3_companions = alpha_7e3_companions_supported_;
  uint32_t alpha_7e3_render_targets = 0;
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    RenderTarget* rt = depth_and_color_render_targets[1 + i];
    if (!rt || !IsColorRenderTargetFormat7e3(rt->key().GetColorFormat())) {
      continue;
    }
    alpha_7e3_render_targets |= uint32_t(1) << i;
    if (alpha_7e3_companions &&
        !EnsureAlpha7e3Companion(*static_cast<VulkanRenderTarget*>(rt))) {
      alpha_7e3_companions = false;
    }
  }
  uint32_t alpha_7e3_rt_index;
  if (alpha_7e3_companions) {
    uint32_t alpha_7e3_rts_remaining = alpha_7e3_render_targets;
    while (xe::bit_scan_forward(alpha_7e3_rts_remaining, &alpha_7e3_rt_index)) {
      alpha_7e3_rts_remaining &= ~(uint32_t(1) << alpha_7e3_rt_index);
      auto& vulkan_rt = *static_cast<VulkanRenderTarget*>(
          depth_and_color_render_targets[1 + alpha_7e3_rt_index]);
      if ((normalized_color_mask & (0b1000 << (4 * alpha_7e3_rt_index))) &&
          vulkan_rt.alpha_7e3_newer() ==
              VulkanRenderTarget::Alpha7e3Newer::kFloat16 &&
          !CopyAlpha7e3(vulkan_rt, true)) {
        alpha_7e3_companions = false;
        break;
      }
    }
  }
  uint32_t alpha_7e3_rts_remaining = alpha_7e3_render_targets;
  while (xe::bit_scan_forward(alpha_7e3_rts_remaining, &alpha_7e3_rt_index)) {
    alpha_7e3_rts_remaining &= ~(uint32_t(1) << alpha_7e3_rt_index);
    auto& vulkan_rt = *static_cast<VulkanRenderTarget*>(
        depth_and_color_render_targets[1 + alpha_7e3_rt_index]);
    uint32_t rt_write_mask =
        (normalized_color_mask >> (4 * alpha_7e3_rt_index)) & 0b1111;
    if (alpha_7e3_companions) {
      if (rt_write_mask & 0b1000) {
        vulkan_rt.SetAlpha7e3Newer(
            VulkanRenderTarget::Alpha7e3Newer::kCompanion);
      }
    } else if (rt_write_mask) {
      UpdateFloat16Alpha7e3(vulkan_rt, (rt_write_mask & 0b1000) != 0);
    }
  }
  render_pass_key.alpha_7e3_companions =
      uint32_t(alpha_7e3_companions && alpha_7e3_render_targets);

  const Framebuffer* framebuffer = last_update_framebuffer_;
  VkRenderPass render_pass = last_update_render_pass_key_ == render_pass_key
                                 ? last_update_render_pass_
                                 : VK_NULL_HANDLE;
  if (render_pass == VK_NULL_HANDLE) {
    render_pass = GetHostRenderTargetsRenderPass(render_pass_key);
    if (render_pass == VK_NULL_HANDLE) {
      return false;
    }
    // Framebuffer for a different render pass needed now.
    framebuffer = nullptr;
  }

  uint32_t pitch_tiles_at_32bpp =
      ((rb_surface_info.surface_pitch
        << uint32_t(rb_surface_info.msaa_samples >= xenos::MsaaSamples::k4X)) +
       (xenos::kEdramTileWidthSamples - 1)) /
      xenos::kEdramTileWidthSamples;
  if (framebuffer) {
    if (last_update_framebuffer_pitch_tiles_at_32bpp_ != pitch_tiles_at_32bpp ||
        std::memcmp(last_update_framebuffer_attachments_,
                    depth_and_color_render_targets,
                    sizeof(last_update_framebuffer_attachments_))) {
      framebuffer = nullptr;
    }
  }
  if (!framebuffer) {
    framebuffer = GetHostRenderTargetsFramebuffer(
        render_pass_key, pitch_tiles_at_32bpp, depth_and_color_render_targets);
    if (!framebuffer) {
      return false;
    }
  }

  // Successful update - write the new configuration.
  last_update_render_pass_key_ = render_pass_key;
  last_update_render_pass_ = render_pass;
  last_update_framebuffer_pitch_tiles_at_32bpp_ = pitch_tiles_at_32bpp;
  std::memcpy(last_update_framebuffer_attachments_,
              depth_and_color_render_targets,
              sizeof(last_update_framebuffer_attachments_));
  last_update_framebuffer_ = framebuffer;

  // Transition the used render targets.
  for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
    RenderTarget* rt = depth_and_color_render_targets[i];
    if (!rt) {
      continue;
    }
    auto& vulkan_rt = *static_cast<VulkanRenderTarget*>(rt);
    VkPipelineStageFlags rt_dst_stage_mask;
    VkAccessFlags rt_dst_access_mask;
    VkImageLayout rt_new_layout;
    VulkanRenderTarget::GetDrawUsage(i == 0, &rt_dst_stage_mask,
                                     &rt_dst_access_mask, &rt_new_layout);
    TransitionRenderTarget(vulkan_rt, rt_dst_stage_mask, rt_dst_access_mask,
                           rt_new_layout);
    if (i && (GetAlpha7e3Companions(render_pass_key) & (1 << (i - 1)))) {
      TransitionAlpha7e3Companion(vulkan_rt, rt_dst_stage_mask,
                                  rt_dst_access_mask, rt_new_layout);
    }
  }

  return true;
}

void VulkanRenderTargetCache::GetLastUpdateRenderingAttachments(
    VkRenderingAttachmentInfo* color_attachments,
    uint32_t* color_attachment_count_out,
    VkRenderingAttachmentInfo* depth_attachment,
    VkRenderingAttachmentInfo* stencil_attachment) const {
  RenderPassKey key = last_update_render_pass_key_;
  const RenderTarget* const* rts = last_update_accumulated_render_targets();

  // Initialize depth/stencil attachments. Must match what pipeline creation
  // declared (depthAttachmentFormat from key.depth_and_color_used bit 0); null
  // RT still consumes the slot with imageView=VK_NULL_HANDLE.
  std::memset(depth_attachment, 0, sizeof(VkRenderingAttachmentInfo));
  std::memset(stencil_attachment, 0, sizeof(VkRenderingAttachmentInfo));
  if (key.depth_and_color_used & 0b1) {
    depth_attachment->sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    stencil_attachment->sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    if (rts[0]) {
      const auto* vulkan_rt = static_cast<const VulkanRenderTarget*>(rts[0]);
      depth_attachment->imageView = vulkan_rt->view_depth_stencil();
      depth_attachment->imageLayout = VulkanRenderTarget::kDepthDrawLayout;
      depth_attachment->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      depth_attachment->storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      // Stencil uses the same view for depth-stencil formats.
      *stencil_attachment = *depth_attachment;
    }
  }

  // Set up color attachments. The slot count must match what pipeline creation
  // declared (colorAttachmentCount from key.depth_and_color_used bits 1-4 and
  // the 7e3 alpha companions at 4 + index), otherwise the pipeline's FS may
  // write a Location that has no destination and the result is undefined per
  // the Vulkan spec - RADV hangs on this. Null RT entries get
  // imageView=VK_NULL_HANDLE; writes to them are silently dropped per spec.
  uint32_t color_attachment_count = 0;
  uint32_t alpha_7e3_companions = GetAlpha7e3Companions(key);
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    VkRenderingAttachmentInfo& companion_attachment =
        color_attachments[xenos::kMaxColorRenderTargets + i];
    std::memset(&companion_attachment, 0, sizeof(VkRenderingAttachmentInfo));
    companion_attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    if (!(alpha_7e3_companions & (uint32_t(1) << i)) || !rts[1 + i]) {
      continue;
    }
    companion_attachment.imageView =
        static_cast<const VulkanRenderTarget*>(rts[1 + i])->alpha_7e3().view;
    companion_attachment.imageLayout = VulkanRenderTarget::kColorDrawLayout;
    companion_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    companion_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  }
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    VkRenderingAttachmentInfo& color_attachment = color_attachments[i];
    std::memset(&color_attachment, 0, sizeof(VkRenderingAttachmentInfo));
    // Unused slots below a used one are counted too.
    color_attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    if (!(key.depth_and_color_used & (1 << (1 + i)))) {
      continue;
    }
    color_attachment_count = i + 1;
    if (!rts[1 + i]) {
      continue;
    }
    const auto* vulkan_rt = static_cast<const VulkanRenderTarget*>(rts[1 + i]);
    color_attachment.imageView =
        (key.color_float16_as_unorm16 & (uint32_t(1) << i))
            ? vulkan_rt->view_color_float16_as_unorm16()
            : vulkan_rt->view_depth_color();
    color_attachment.imageLayout = VulkanRenderTarget::kColorDrawLayout;
    color_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  }
  if (alpha_7e3_companions) {
    color_attachment_count =
        xenos::kMaxColorRenderTargets + 32 - xe::lzcnt(alpha_7e3_companions);
  }
  *color_attachment_count_out = color_attachment_count;
}

VkRenderPass VulkanRenderTargetCache::GetHostRenderTargetsRenderPass(
    RenderPassKey key) {
  auto it = render_passes_.find(key);
  if (it != render_passes_.end()) {
    return it->second;
  }

  VkSampleCountFlagBits samples;
  switch (key.msaa_samples) {
    case xenos::MsaaSamples::k1X:
      samples = VK_SAMPLE_COUNT_1_BIT;
      break;
    case xenos::MsaaSamples::k2X:
      samples = IsMsaa2xSupported(key.depth_and_color_used != 0)
                    ? VK_SAMPLE_COUNT_2_BIT
                    : VK_SAMPLE_COUNT_4_BIT;
      break;
    case xenos::MsaaSamples::k4X:
      samples = VK_SAMPLE_COUNT_4_BIT;
      break;
    default:
      return VK_NULL_HANDLE;
  }

  VkAttachmentDescription attachments[1 + 2 * xenos::kMaxColorRenderTargets];
  if (key.depth_and_color_used & 0b1) {
    VkAttachmentDescription& attachment = attachments[0];
    attachment.flags = 0;
    attachment.format = GetDepthVulkanFormat(key.depth_format);
    attachment.samples = samples;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.initialLayout = VulkanRenderTarget::kDepthDrawLayout;
    attachment.finalLayout = VulkanRenderTarget::kDepthDrawLayout;
  }
  VkAttachmentReference color_attachments[2 * xenos::kMaxColorRenderTargets];
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    VkAttachmentReference& color_attachment = color_attachments[i];
    color_attachment.layout = VulkanRenderTarget::kColorDrawLayout;
    uint32_t attachment_bit = uint32_t(1) << (1 + i);
    if (!(key.depth_and_color_used & attachment_bit)) {
      color_attachment.attachment = VK_ATTACHMENT_UNUSED;
      continue;
    }
    uint32_t attachment_index =
        xe::bit_count(key.depth_and_color_used & (attachment_bit - 1));
    color_attachment.attachment = attachment_index;
    VkAttachmentDescription& attachment = attachments[attachment_index];
    attachment.flags = 0;
    attachment.format = GetRenderPassColorVulkanFormat(key, i);
    attachment.samples = samples;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VulkanRenderTarget::kColorDrawLayout;
    attachment.finalLayout = VulkanRenderTarget::kColorDrawLayout;
  }
  uint32_t attachment_count = xe::bit_count(key.depth_and_color_used);
  uint32_t color_attachment_count =
      32 - xe::lzcnt(uint32_t(key.depth_and_color_used >> 1));
  uint32_t alpha_7e3_companions = GetAlpha7e3Companions(key);
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    VkAttachmentReference& companion_attachment =
        color_attachments[xenos::kMaxColorRenderTargets + i];
    companion_attachment.layout = VulkanRenderTarget::kColorDrawLayout;
    if (!(alpha_7e3_companions & (uint32_t(1) << i))) {
      companion_attachment.attachment = VK_ATTACHMENT_UNUSED;
      continue;
    }
    companion_attachment.attachment = attachment_count;
    VkAttachmentDescription& attachment = attachments[attachment_count++];
    attachment.flags = 0;
    attachment.format = kAlpha7e3CompanionFormat;
    attachment.samples = samples;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VulkanRenderTarget::kColorDrawLayout;
    attachment.finalLayout = VulkanRenderTarget::kColorDrawLayout;
    color_attachment_count = xenos::kMaxColorRenderTargets + i + 1;
  }

  VkAttachmentReference depth_stencil_attachment;
  depth_stencil_attachment.attachment =
      (key.depth_and_color_used & 0b1) ? 0 : VK_ATTACHMENT_UNUSED;
  depth_stencil_attachment.layout = VulkanRenderTarget::kDepthDrawLayout;

  VkSubpassDescription subpass;
  subpass.flags = 0;
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.inputAttachmentCount = 0;
  subpass.pInputAttachments = nullptr;
  subpass.colorAttachmentCount = color_attachment_count;
  subpass.pColorAttachments = color_attachments;
  subpass.pResolveAttachments = nullptr;
  subpass.pDepthStencilAttachment =
      (key.depth_and_color_used & 0b1) ? &depth_stencil_attachment : nullptr;
  subpass.preserveAttachmentCount = 0;
  subpass.pPreserveAttachments = nullptr;

  VkPipelineStageFlags dependency_stage_mask = 0;
  VkAccessFlags dependency_access_mask = 0;
  if (key.depth_and_color_used & 0b1) {
    dependency_stage_mask |= VulkanRenderTarget::kDepthDrawStageMask;
    dependency_access_mask |= VulkanRenderTarget::kDepthDrawAccessMask;
  }
  if (key.depth_and_color_used >> 1) {
    dependency_stage_mask |= VulkanRenderTarget::kColorDrawStageMask;
    dependency_access_mask |= VulkanRenderTarget::kColorDrawAccessMask;
  }
  VkSubpassDependency subpass_dependencies[2];
  subpass_dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
  subpass_dependencies[0].dstSubpass = 0;
  subpass_dependencies[0].srcStageMask = dependency_stage_mask;
  subpass_dependencies[0].dstStageMask = dependency_stage_mask;
  subpass_dependencies[0].srcAccessMask = dependency_access_mask;
  subpass_dependencies[0].dstAccessMask = dependency_access_mask;
  subpass_dependencies[0].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
  subpass_dependencies[1].srcSubpass = 0;
  subpass_dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
  subpass_dependencies[1].srcStageMask = dependency_stage_mask;
  subpass_dependencies[1].dstStageMask = dependency_stage_mask;
  subpass_dependencies[1].srcAccessMask = dependency_access_mask;
  subpass_dependencies[1].dstAccessMask = dependency_access_mask;
  subpass_dependencies[1].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;

  VkRenderPassCreateInfo render_pass_create_info;
  render_pass_create_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  render_pass_create_info.pNext = nullptr;
  render_pass_create_info.flags = 0;
  render_pass_create_info.attachmentCount = attachment_count;
  render_pass_create_info.pAttachments = attachments;
  render_pass_create_info.subpassCount = 1;
  render_pass_create_info.pSubpasses = &subpass;
  render_pass_create_info.dependencyCount =
      key.depth_and_color_used ? uint32_t(xe::countof(subpass_dependencies))
                               : 0;
  render_pass_create_info.pDependencies = subpass_dependencies;

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  VkRenderPass render_pass;
  if (dfn.vkCreateRenderPass(device, &render_pass_create_info, nullptr,
                             &render_pass) != VK_SUCCESS) {
    XELOGE("VulkanRenderTargetCache: Failed to create a render pass");
    render_passes_.emplace(key, VK_NULL_HANDLE);
    return VK_NULL_HANDLE;
  }
  render_passes_.emplace(key, render_pass);
  return render_pass;
}

VkFormat VulkanRenderTargetCache::GetDepthVulkanFormat(
    xenos::DepthRenderTargetFormat format) const {
  if (format == xenos::DepthRenderTargetFormat::kD24S8 &&
      depth_unorm24_vulkan_format_supported()) {
    return VK_FORMAT_D24_UNORM_S8_UINT;
  }
  return VK_FORMAT_D32_SFLOAT_S8_UINT;
}

VkFormat VulkanRenderTargetCache::GetColorVulkanFormat(
    xenos::ColorRenderTargetFormat format) const {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
      return VK_FORMAT_R8G8B8A8_UNORM;
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      return gamma_render_target_as_unorm16_ ? VK_FORMAT_R16G16B16A16_UNORM
                                             : VK_FORMAT_R8G8B8A8_UNORM;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
      return VK_FORMAT_R16G16B16A16_SFLOAT;
    case xenos::ColorRenderTargetFormat::k_16_16:
      // TODO(Triang3l): Fallback to float16 (disregarding clearing correctness
      // likely) - possibly on render target gathering, treating them entirely
      // as float16.
      return VK_FORMAT_R16G16_SNORM;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
      // TODO(Triang3l): Fallback to float16 (disregarding clearing correctness
      // likely) - possibly on render target gathering, treating them entirely
      // as float16.
      return VK_FORMAT_R16G16B16A16_SNORM;
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
      return VK_FORMAT_R16G16_SFLOAT;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      return VK_FORMAT_R16G16B16A16_SFLOAT;
    case xenos::ColorRenderTargetFormat::k_32_FLOAT:
      return VK_FORMAT_R32_SFLOAT;
    case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
      return VK_FORMAT_R32G32_SFLOAT;
    default:
      assert_unhandled_case(format);
      return VK_FORMAT_UNDEFINED;
  }
}

VkFormat VulkanRenderTargetCache::GetFloat16AsUnorm16VulkanFormat(
    xenos::ColorRenderTargetFormat format) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
      return VK_FORMAT_R16G16_UNORM;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      return VK_FORMAT_R16G16B16A16_UNORM;
    default:
      return VK_FORMAT_UNDEFINED;
  }
}

VkFormat VulkanRenderTargetCache::GetRenderPassColorVulkanFormat(
    RenderPassKey key, uint32_t color_rt_index) const {
  xenos::ColorRenderTargetFormat color_formats[] = {
      key.color_0_view_format,
      key.color_1_view_format,
      key.color_2_view_format,
      key.color_3_view_format,
  };
  xenos::ColorRenderTargetFormat color_format = color_formats[color_rt_index];
  if (key.color_rts_use_transfer_formats) {
    return GetColorOwnershipTransferVulkanFormat(color_format);
  }
  if (key.color_float16_as_unorm16 & (uint32_t(1) << color_rt_index)) {
    return GetFloat16AsUnorm16VulkanFormat(color_format);
  }
  return GetColorVulkanFormat(color_format);
}

VkFormat VulkanRenderTargetCache::GetColorOwnershipTransferVulkanFormat(
    xenos::ColorRenderTargetFormat format, bool* is_integer_out) const {
  if (is_integer_out) {
    *is_integer_out = true;
  }
  // Floating-point numbers have NaNs that need to be propagated without
  // modifications to the bit representation, and SNORM has two representations
  // of -1.
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
      return VK_FORMAT_R16G16_UINT;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      return VK_FORMAT_R16G16B16A16_UINT;
    case xenos::ColorRenderTargetFormat::k_32_FLOAT:
      return VK_FORMAT_R32_UINT;
    case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
      return VK_FORMAT_R32G32_UINT;
    default:
      if (is_integer_out) {
        *is_integer_out = false;
      }
      return GetColorVulkanFormat(format);
  }
}

VulkanRenderTargetCache::VulkanRenderTarget::~VulkanRenderTarget() {
  const ui::vulkan::VulkanDevice* const vulkan_device =
      render_target_cache_.command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  if (alpha_7e3_.image != VK_NULL_HANDLE) {
    dfn.vkDestroyFramebuffer(device, alpha_7e3_.framebuffer.framebuffer,
                             nullptr);
    render_target_cache_.descriptor_set_pool_sampled_image_->Free(
        alpha_7e3_.descriptor_set_index);
    dfn.vkDestroyImageView(device, alpha_7e3_.view, nullptr);
    dfn.vkDestroyImage(device, alpha_7e3_.image, nullptr);
    dfn.vkFreeMemory(device, alpha_7e3_.memory, nullptr);
  }
  if (stencil_value_.image != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, stencil_value_.view, nullptr);
    dfn.vkDestroyImage(device, stencil_value_.image, nullptr);
    dfn.vkFreeMemory(device, stencil_value_.memory, nullptr);
  }
  ui::vulkan::SingleLayoutDescriptorSetPool& descriptor_set_pool =
      key().is_depth
          ? *render_target_cache_.descriptor_set_pool_sampled_image_x2_
          : *render_target_cache_.descriptor_set_pool_sampled_image_;
  descriptor_set_pool.Free(descriptor_set_index_transfer_source_);
  if (view_color_float16_as_unorm16_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, view_color_float16_as_unorm16_, nullptr);
  }
  if (view_color_transfer_separate_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, view_color_transfer_separate_, nullptr);
  }
  if (view_stencil_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, view_stencil_, nullptr);
  }
  if (view_depth_stencil_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, view_depth_stencil_, nullptr);
  }
  dfn.vkDestroyImageView(device, view_depth_color_, nullptr);
  dfn.vkDestroyImage(device, image_, nullptr);
  dfn.vkFreeMemory(device, memory_, nullptr);
}

bool VulkanRenderTargetCache::IsGammaFormatHostStorageSeparate() const {
  return gamma_render_target_as_unorm16_;
}

uint32_t VulkanRenderTargetCache::GetMaxRenderTargetWidth() const {
  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();
  return std::min(device_properties.maxFramebufferWidth,
                  device_properties.maxImageDimension2D);
}

uint32_t VulkanRenderTargetCache::GetMaxRenderTargetHeight() const {
  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();
  return std::min(device_properties.maxFramebufferHeight,
                  device_properties.maxImageDimension2D);
}

RenderTargetCache::RenderTarget* VulkanRenderTargetCache::CreateRenderTarget(
    RenderTargetKey key, uint32_t height) {
  SCOPE_profile_cpu_f("gpu");
  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // Create the image.

  VkImageCreateInfo image_create_info;
  image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_create_info.pNext = nullptr;
  image_create_info.flags = 0;
  image_create_info.imageType = VK_IMAGE_TYPE_2D;
  image_create_info.extent.width = key.GetWidth() * GetKeyScaleX(key);
  image_create_info.extent.height = height * GetKeyScaleY(key);
  image_create_info.extent.depth = 1;
  image_create_info.mipLevels = 1;
  image_create_info.arrayLayers = 1;
  if (key.msaa_samples == xenos::MsaaSamples::k2X &&
      !msaa_2x_attachments_supported_) {
    image_create_info.samples = VK_SAMPLE_COUNT_4_BIT;
  } else {
    image_create_info.samples =
        VkSampleCountFlagBits(uint32_t(1) << uint32_t(key.msaa_samples));
  }
  image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  // Trace initialization uploads the EDRAM snapshot into a host render target.
  image_create_info.usage =
      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_create_info.queueFamilyIndexCount = 0;
  image_create_info.pQueueFamilyIndices = nullptr;
  image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkFormat transfer_format;
  if (key.is_depth) {
    image_create_info.format = GetDepthVulkanFormat(key.GetDepthFormat());
    transfer_format = image_create_info.format;
    image_create_info.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (!vulkan_device->extensions().ext_EXT_shader_stencil_export) {
      // For CopyDepthImages.
      image_create_info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    if (GetSampleLocationsInfo(key.msaa_samples, true)) {
      // Allow depth rendering at Xenos sample locations.
      // Transitions must use the same locations to preserve compressed depth.
      image_create_info.flags |=
          VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
    }
  } else {
    xenos::ColorRenderTargetFormat color_format = key.GetColorFormat();
    image_create_info.format = GetColorVulkanFormat(color_format);
    transfer_format = GetColorOwnershipTransferVulkanFormat(color_format);
    if (image_create_info.format != transfer_format) {
      image_create_info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }
    image_create_info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  }
  if (image_create_info.format == VK_FORMAT_UNDEFINED) {
    XELOGE("VulkanRenderTargetCache: Unknown {} render target format {}",
           key.is_depth ? "depth" : "color", key.resource_format);
    return nullptr;
  }
  VkImage image;
  VkDeviceMemory memory;
  if (!ui::vulkan::util::CreateDedicatedAllocationImage(
          vulkan_device, image_create_info,
          ui::vulkan::util::MemoryPurpose::kDeviceLocal, image, memory)) {
    XELOGE(
        "VulkanRenderTarget: Failed to create a {}x{} {}xMSAA {} render target "
        "image",
        image_create_info.extent.width, image_create_info.extent.height,
        uint32_t(1) << uint32_t(key.msaa_samples), key.GetFormatName());
    return nullptr;
  }

  // Set debug name for the image.
  std::string debug_name = key.GetDebugName();
  vulkan_device->SetObjectName(VK_OBJECT_TYPE_IMAGE, image, debug_name.c_str());

  // Create the image views.

  VkImageViewCreateInfo view_create_info;
  view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_create_info.pNext = nullptr;
  view_create_info.flags = 0;
  view_create_info.image = image;
  view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_create_info.format = image_create_info.format;
  view_create_info.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
  view_create_info.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
  view_create_info.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
  view_create_info.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
  view_create_info.subresourceRange =
      ui::vulkan::util::InitializeSubresourceRange(
          key.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
  VkImageView view_depth_color;
  if (dfn.vkCreateImageView(device, &view_create_info, nullptr,
                            &view_depth_color) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTarget: Failed to create a {} view for a {}x{} {}xMSAA {} "
        "render target",
        key.is_depth ? "depth" : "color", image_create_info.extent.width,
        image_create_info.extent.height,
        uint32_t(1) << uint32_t(key.msaa_samples), key.GetFormatName());
    dfn.vkDestroyImage(device, image, nullptr);
    dfn.vkFreeMemory(device, memory, nullptr);
    return nullptr;
  }
  VkImageView view_depth_stencil = VK_NULL_HANDLE;
  VkImageView view_stencil = VK_NULL_HANDLE;
  VkImageView view_color_transfer_separate = VK_NULL_HANDLE;
  VkImageView view_color_float16_as_unorm16 = VK_NULL_HANDLE;
  if (key.is_depth) {
    view_create_info.subresourceRange.aspectMask =
        VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (dfn.vkCreateImageView(device, &view_create_info, nullptr,
                              &view_depth_stencil) != VK_SUCCESS) {
      XELOGE(
          "VulkanRenderTarget: Failed to create a depth / stencil view for a "
          "{}x{} {}xMSAA {} render target",
          image_create_info.extent.width, image_create_info.extent.height,
          uint32_t(1) << uint32_t(key.msaa_samples),
          xenos::GetDepthRenderTargetFormatName(key.GetDepthFormat()));
      dfn.vkDestroyImageView(device, view_depth_color, nullptr);
      dfn.vkDestroyImage(device, image, nullptr);
      dfn.vkFreeMemory(device, memory, nullptr);
      return nullptr;
    }
    view_create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    if (dfn.vkCreateImageView(device, &view_create_info, nullptr,
                              &view_stencil) != VK_SUCCESS) {
      XELOGE(
          "VulkanRenderTarget: Failed to create a stencil view for a {}x{} "
          "{}xMSAA render target",
          image_create_info.extent.width, image_create_info.extent.height,
          uint32_t(1) << uint32_t(key.msaa_samples),
          xenos::GetDepthRenderTargetFormatName(key.GetDepthFormat()));
      dfn.vkDestroyImageView(device, view_depth_stencil, nullptr);
      dfn.vkDestroyImageView(device, view_depth_color, nullptr);
      dfn.vkDestroyImage(device, image, nullptr);
      dfn.vkFreeMemory(device, memory, nullptr);
      return nullptr;
    }
  } else {
    if (transfer_format != image_create_info.format) {
      view_create_info.format = transfer_format;
      if (dfn.vkCreateImageView(device, &view_create_info, nullptr,
                                &view_color_transfer_separate) != VK_SUCCESS) {
        XELOGE(
            "VulkanRenderTarget: Failed to create a transfer view for a {}x{} "
            "{}xMSAA {} render target",
            image_create_info.extent.width, image_create_info.extent.height,
            uint32_t(1) << uint32_t(key.msaa_samples), key.GetFormatName());
        dfn.vkDestroyImageView(device, view_depth_color, nullptr);
        dfn.vkDestroyImage(device, image, nullptr);
        dfn.vkFreeMemory(device, memory, nullptr);
        return nullptr;
      }
    }
    VkFormat float16_as_unorm16_format =
        GetFloat16AsUnorm16VulkanFormat(key.GetColorFormat());
    if (float16_as_unorm16_supported_ &&
        float16_as_unorm16_format != VK_FORMAT_UNDEFINED) {
      view_create_info.format = float16_as_unorm16_format;
      if (dfn.vkCreateImageView(device, &view_create_info, nullptr,
                                &view_color_float16_as_unorm16) != VK_SUCCESS) {
        XELOGE(
            "VulkanRenderTarget: Failed to create a 16-bit unorm view for a "
            "{}x{} {}xMSAA {} render target",
            image_create_info.extent.width, image_create_info.extent.height,
            uint32_t(1) << uint32_t(key.msaa_samples), key.GetFormatName());
        if (view_color_transfer_separate != VK_NULL_HANDLE) {
          dfn.vkDestroyImageView(device, view_color_transfer_separate, nullptr);
        }
        dfn.vkDestroyImageView(device, view_depth_color, nullptr);
        dfn.vkDestroyImage(device, image, nullptr);
        dfn.vkFreeMemory(device, memory, nullptr);
        return nullptr;
      }
    }
  }

  ui::vulkan::SingleLayoutDescriptorSetPool& descriptor_set_pool =
      key.is_depth ? *descriptor_set_pool_sampled_image_x2_
                   : *descriptor_set_pool_sampled_image_;
  size_t descriptor_set_index_transfer_source = descriptor_set_pool.Allocate();
  if (descriptor_set_index_transfer_source == SIZE_MAX) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to allocate sampled image descriptors "
        "for a {} render target",
        key.is_depth ? "depth/stencil" : "color");
    if (view_color_float16_as_unorm16 != VK_NULL_HANDLE) {
      dfn.vkDestroyImageView(device, view_color_float16_as_unorm16, nullptr);
    }
    if (view_color_transfer_separate != VK_NULL_HANDLE) {
      dfn.vkDestroyImageView(device, view_color_transfer_separate, nullptr);
    }
    dfn.vkDestroyImageView(device, view_depth_color, nullptr);
    dfn.vkDestroyImage(device, image, nullptr);
    dfn.vkFreeMemory(device, memory, nullptr);
    return nullptr;
  }
  VkDescriptorSet descriptor_set_transfer_source =
      descriptor_set_pool.Get(descriptor_set_index_transfer_source);
  VkWriteDescriptorSet descriptor_set_write[2];
  VkDescriptorImageInfo descriptor_set_write_depth_color;
  descriptor_set_write_depth_color.sampler = VK_NULL_HANDLE;
  descriptor_set_write_depth_color.imageView =
      view_color_transfer_separate != VK_NULL_HANDLE
          ? view_color_transfer_separate
          : view_depth_color;
  descriptor_set_write_depth_color.imageLayout =
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  descriptor_set_write[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  descriptor_set_write[0].pNext = nullptr;
  descriptor_set_write[0].dstSet = descriptor_set_transfer_source;
  descriptor_set_write[0].dstBinding = 0;
  descriptor_set_write[0].dstArrayElement = 0;
  descriptor_set_write[0].descriptorCount = 1;
  descriptor_set_write[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  descriptor_set_write[0].pImageInfo = &descriptor_set_write_depth_color;
  descriptor_set_write[0].pBufferInfo = nullptr;
  descriptor_set_write[0].pTexelBufferView = nullptr;
  VkDescriptorImageInfo descriptor_set_write_stencil;
  if (key.is_depth) {
    descriptor_set_write_stencil.sampler = VK_NULL_HANDLE;
    descriptor_set_write_stencil.imageView = view_stencil;
    descriptor_set_write_stencil.imageLayout =
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    descriptor_set_write[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    descriptor_set_write[1].pNext = nullptr;
    descriptor_set_write[1].dstSet = descriptor_set_transfer_source;
    descriptor_set_write[1].dstBinding = 1;
    descriptor_set_write[1].dstArrayElement = 0;
    descriptor_set_write[1].descriptorCount = 1;
    descriptor_set_write[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    descriptor_set_write[1].pImageInfo = &descriptor_set_write_stencil;
    descriptor_set_write[1].pBufferInfo = nullptr;
    descriptor_set_write[1].pTexelBufferView = nullptr;
  }
  dfn.vkUpdateDescriptorSets(device, key.is_depth ? 2 : 1, descriptor_set_write,
                             0, nullptr);

  return new VulkanRenderTarget(
      key, height, *this, image, memory, view_depth_color, view_depth_stencil,
      view_stencil, view_color_transfer_separate, view_color_float16_as_unorm16,
      descriptor_set_index_transfer_source);
}

RenderTargetCache::RenderTarget* VulkanRenderTargetCache::GrowRenderTarget(
    RenderTarget* source, uint32_t height,
    const std::vector<Transfer>& transfers) {
  RenderTarget* dest = CreateRenderTarget(source->key(), height);
  if (!dest) {
    return nullptr;
  }
  DestroyFramebuffersWhenIdle();
  bool copied = PerformTransfersAndResolveClears(1, &dest, &transfers);
  if (!copied) {
    // The transfer framebuffer references the destination.
    DestroyFramebuffersWhenIdle();
  }
  retired_render_targets_.emplace_back(
      command_processor_.GetCurrentSubmission(), copied ? source : dest);
  return copied ? dest : nullptr;
}

bool VulkanRenderTargetCache::BeginStripCopies() {
  return command_processor_.BeginSubmission(true);
}

bool VulkanRenderTargetCache::IsHostDepthEncodingDifferent(
    xenos::DepthRenderTargetFormat format) const {
  switch (format) {
    case xenos::DepthRenderTargetFormat::kD24S8:
      return !depth_unorm24_vulkan_format_supported();
    case xenos::DepthRenderTargetFormat::kD24FS8:
      // When converting in the pixel shader, the host float32 depth already
      // holds float24-grid values, so it's the canonical encoding and the
      // separate host depth tracking isn't needed.
      return !depth_float24_convert_in_pixel_shader();
  }
  return false;
}

void VulkanRenderTargetCache::GetEdramBufferUsageMasks(
    EdramBufferUsage usage, VkPipelineStageFlags& stage_mask_out,
    VkAccessFlags& access_mask_out) {
  switch (usage) {
    case EdramBufferUsage::kFragmentRead:
      stage_mask_out = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
      access_mask_out = VK_ACCESS_SHADER_READ_BIT;
      break;
    case EdramBufferUsage::kComputeRead:
      stage_mask_out = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      access_mask_out = VK_ACCESS_SHADER_READ_BIT;
      break;
    case EdramBufferUsage::kComputeWrite:
      stage_mask_out = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      access_mask_out = VK_ACCESS_SHADER_WRITE_BIT;
      break;
    case EdramBufferUsage::kTransferRead:
      stage_mask_out = VK_PIPELINE_STAGE_TRANSFER_BIT;
      access_mask_out = VK_ACCESS_TRANSFER_READ_BIT;
      break;
    case EdramBufferUsage::kTransferWrite:
      stage_mask_out = VK_PIPELINE_STAGE_TRANSFER_BIT;
      access_mask_out = VK_ACCESS_TRANSFER_WRITE_BIT;
      break;
    default:
      assert_unhandled_case(usage);
  }
}

void VulkanRenderTargetCache::UseEdramBuffer(EdramBufferUsage new_usage) {
  if (edram_buffer_usage_ == new_usage) {
    return;
  }
  VkPipelineStageFlags src_stage_mask, dst_stage_mask;
  VkAccessFlags src_access_mask, dst_access_mask;
  GetEdramBufferUsageMasks(edram_buffer_usage_, src_stage_mask,
                           src_access_mask);
  GetEdramBufferUsageMasks(new_usage, dst_stage_mask, dst_access_mask);
  command_processor_.PushBufferMemoryBarrier(edram_buffer_, 0, VK_WHOLE_SIZE,
                                             src_stage_mask, dst_stage_mask,
                                             src_access_mask, dst_access_mask);
  edram_buffer_usage_ = new_usage;
}

void VulkanRenderTargetCache::TransitionRenderTarget(
    VulkanRenderTarget& render_target, VkPipelineStageFlags dst_stage_mask,
    VkAccessFlags dst_access_mask, VkImageLayout new_layout) {
  RenderTargetKey key = render_target.key();

  // Use the depth's sample locations for all transitions, including those
  // between read-only layouts.
  command_processor_.PushImageMemoryBarrier(
      render_target.image(),
      ui::vulkan::util::InitializeSubresourceRange(
          key.is_depth
              ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
              : VK_IMAGE_ASPECT_COLOR_BIT),
      render_target.current_stage_mask(), dst_stage_mask,
      render_target.current_access_mask(), dst_access_mask,
      render_target.current_layout(), new_layout, VK_QUEUE_FAMILY_IGNORED,
      VK_QUEUE_FAMILY_IGNORED, true,
      key.is_depth ? GetSampleLocationsInfo(key.msaa_samples, true) : nullptr);

  render_target.SetUsage(dst_stage_mask, dst_access_mask, new_layout);
}

uint32_t VulkanRenderTargetCache::GetAlpha7e3Companions(RenderPassKey key) {
  if (!key.alpha_7e3_companions) {
    return 0;
  }
  xenos::ColorRenderTargetFormat color_formats[] = {
      key.color_0_view_format,
      key.color_1_view_format,
      key.color_2_view_format,
      key.color_3_view_format,
  };
  uint32_t companions = 0;
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if ((key.depth_and_color_used & (uint32_t(1) << (1 + i))) &&
        IsColorRenderTargetFormat7e3(color_formats[i])) {
      companions |= uint32_t(1) << i;
    }
  }
  return companions;
}

void VulkanRenderTargetCache::TransitionAlpha7e3Companion(
    VulkanRenderTarget& render_target, VkPipelineStageFlags dst_stage_mask,
    VkAccessFlags dst_access_mask, VkImageLayout new_layout) {
  VulkanRenderTarget::Alpha7e3Companion& companion = render_target.alpha_7e3();
  command_processor_.PushImageMemoryBarrier(
      companion.image,
      ui::vulkan::util::InitializeSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT),
      companion.stage_mask, dst_stage_mask, companion.access_mask,
      dst_access_mask, companion.layout, new_layout);
  companion.stage_mask = dst_stage_mask;
  companion.access_mask = dst_access_mask;
  companion.layout = new_layout;
}

VkRenderPass VulkanRenderTargetCache::GetAlpha7e3CompanionRenderPass(
    xenos::MsaaSamples msaa_samples) {
  VkRenderPass& render_pass =
      alpha_7e3_companion_render_passes_[size_t(msaa_samples)];
  if (render_pass != VK_NULL_HANDLE) {
    return render_pass;
  }

  VkAttachmentDescription attachment;
  attachment.flags = 0;
  attachment.format = kAlpha7e3CompanionFormat;
  if (msaa_samples == xenos::MsaaSamples::k2X &&
      !msaa_2x_attachments_supported_) {
    attachment.samples = VK_SAMPLE_COUNT_4_BIT;
  } else {
    attachment.samples =
        VkSampleCountFlagBits(uint32_t(1) << uint32_t(msaa_samples));
  }
  attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  attachment.initialLayout = VulkanRenderTarget::kColorDrawLayout;
  attachment.finalLayout = VulkanRenderTarget::kColorDrawLayout;

  VkAttachmentReference color_attachment;
  color_attachment.attachment = 0;
  color_attachment.layout = VulkanRenderTarget::kColorDrawLayout;

  VkSubpassDescription subpass = {};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = 1;
  subpass.pColorAttachments = &color_attachment;

  VkSubpassDependency subpass_dependencies[2];
  subpass_dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
  subpass_dependencies[0].dstSubpass = 0;
  subpass_dependencies[0].srcStageMask =
      VulkanRenderTarget::kColorDrawStageMask;
  subpass_dependencies[0].dstStageMask =
      VulkanRenderTarget::kColorDrawStageMask;
  subpass_dependencies[0].srcAccessMask =
      VulkanRenderTarget::kColorDrawAccessMask;
  subpass_dependencies[0].dstAccessMask =
      VulkanRenderTarget::kColorDrawAccessMask;
  subpass_dependencies[0].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
  subpass_dependencies[1] = subpass_dependencies[0];
  subpass_dependencies[1].srcSubpass = 0;
  subpass_dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;

  VkRenderPassCreateInfo render_pass_create_info = {};
  render_pass_create_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  render_pass_create_info.attachmentCount = 1;
  render_pass_create_info.pAttachments = &attachment;
  render_pass_create_info.subpassCount = 1;
  render_pass_create_info.pSubpasses = &subpass;
  render_pass_create_info.dependencyCount =
      uint32_t(xe::countof(subpass_dependencies));
  render_pass_create_info.pDependencies = subpass_dependencies;

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  if (vulkan_device->functions().vkCreateRenderPass(
          vulkan_device->device(), &render_pass_create_info, nullptr,
          &render_pass) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the 7e3 alpha companion "
        "render pass");
    render_pass = VK_NULL_HANDLE;
  }
  return render_pass;
}

bool VulkanRenderTargetCache::EnsureAlpha7e3Companion(
    VulkanRenderTarget& render_target) {
  VulkanRenderTarget::Alpha7e3Companion& companion = render_target.alpha_7e3();
  if (companion.image != VK_NULL_HANDLE) {
    return true;
  }
  RenderTargetKey key = render_target.key();
  VkRenderPass render_pass = GetAlpha7e3CompanionRenderPass(key.msaa_samples);
  if (render_pass == VK_NULL_HANDLE) {
    return false;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // The same size and sample count as the render target's image.
  VkImageCreateInfo image_create_info = {};
  image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_create_info.imageType = VK_IMAGE_TYPE_2D;
  image_create_info.format = kAlpha7e3CompanionFormat;
  image_create_info.extent.width = key.GetWidth() * GetKeyScaleX(key);
  image_create_info.extent.height = render_target.height() * GetKeyScaleY(key);
  image_create_info.extent.depth = 1;
  image_create_info.mipLevels = 1;
  image_create_info.arrayLayers = 1;
  if (key.msaa_samples == xenos::MsaaSamples::k2X &&
      !msaa_2x_attachments_supported_) {
    image_create_info.samples = VK_SAMPLE_COUNT_4_BIT;
  } else {
    image_create_info.samples =
        VkSampleCountFlagBits(uint32_t(1) << uint32_t(key.msaa_samples));
  }
  image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_create_info.usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkImage image;
  VkDeviceMemory memory;
  if (!ui::vulkan::util::CreateDedicatedAllocationImage(
          vulkan_device, image_create_info,
          ui::vulkan::util::MemoryPurpose::kDeviceLocal, image, memory)) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the 7e3 alpha companion "
        "image for {}",
        key.GetDebugName());
    return false;
  }
  std::string debug_name = key.GetDebugName() + " 7e3 alpha";
  vulkan_device->SetObjectName(VK_OBJECT_TYPE_IMAGE, image, debug_name.c_str());

  VkImageViewCreateInfo view_create_info = {};
  view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_create_info.image = image;
  view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_create_info.format = kAlpha7e3CompanionFormat;
  view_create_info.subresourceRange =
      ui::vulkan::util::InitializeSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT);
  VkImageView view;
  if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &view) !=
      VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the 7e3 alpha companion "
        "view for {}",
        key.GetDebugName());
    dfn.vkDestroyImage(device, image, nullptr);
    dfn.vkFreeMemory(device, memory, nullptr);
    return false;
  }

  size_t descriptor_set_index = descriptor_set_pool_sampled_image_->Allocate();
  if (descriptor_set_index == SIZE_MAX) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to allocate the 7e3 alpha companion "
        "descriptor for {}",
        key.GetDebugName());
    dfn.vkDestroyImageView(device, view, nullptr);
    dfn.vkDestroyImage(device, image, nullptr);
    dfn.vkFreeMemory(device, memory, nullptr);
    return false;
  }
  VkDescriptorImageInfo descriptor_image_info;
  descriptor_image_info.sampler = VK_NULL_HANDLE;
  descriptor_image_info.imageView = view;
  descriptor_image_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkWriteDescriptorSet descriptor_set_write = {};
  descriptor_set_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  descriptor_set_write.dstSet =
      descriptor_set_pool_sampled_image_->Get(descriptor_set_index);
  descriptor_set_write.dstBinding = 0;
  descriptor_set_write.descriptorCount = 1;
  descriptor_set_write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  descriptor_set_write.pImageInfo = &descriptor_image_info;
  dfn.vkUpdateDescriptorSets(device, 1, &descriptor_set_write, 0, nullptr);

  VkExtent2D host_extent;
  host_extent.width = image_create_info.extent.width;
  host_extent.height = image_create_info.extent.height;
  VkFramebufferCreateInfo framebuffer_create_info = {};
  framebuffer_create_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
  framebuffer_create_info.renderPass = render_pass;
  framebuffer_create_info.attachmentCount = 1;
  framebuffer_create_info.pAttachments = &view;
  framebuffer_create_info.width = host_extent.width;
  framebuffer_create_info.height = host_extent.height;
  framebuffer_create_info.layers = 1;
  VkFramebuffer framebuffer;
  if (dfn.vkCreateFramebuffer(device, &framebuffer_create_info, nullptr,
                              &framebuffer) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the 7e3 alpha companion "
        "framebuffer for {}",
        key.GetDebugName());
    descriptor_set_pool_sampled_image_->Free(descriptor_set_index);
    dfn.vkDestroyImageView(device, view, nullptr);
    dfn.vkDestroyImage(device, image, nullptr);
    dfn.vkFreeMemory(device, memory, nullptr);
    return false;
  }
  // Begun like a render pass with one color attachment, for the same sample
  // locations as the render target's.
  RenderPassKey framebuffer_render_pass_key;
  framebuffer_render_pass_key.msaa_samples = key.msaa_samples;
  framebuffer_render_pass_key.depth_and_color_used = 0b10;

  companion.image = image;
  companion.memory = memory;
  companion.view = view;
  companion.descriptor_set_index = descriptor_set_index;
  companion.framebuffer =
      Framebuffer(framebuffer, host_extent, framebuffer_render_pass_key);
  companion.stage_mask = 0;
  companion.access_mask = 0;
  companion.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  render_target.SetAlpha7e3Newer(VulkanRenderTarget::Alpha7e3Newer::kFloat16);
  return true;
}

VkPipeline VulkanRenderTargetCache::GetAlpha7e3CopyPipeline(
    bool to_companion, xenos::MsaaSamples msaa_samples) {
  VkPipeline& pipeline =
      alpha_7e3_copy_pipelines_[to_companion][size_t(msaa_samples)];
  bool& pipeline_created =
      alpha_7e3_copy_pipelines_created_[to_companion][size_t(msaa_samples)];
  if (pipeline_created) {
    return pipeline;
  }
  pipeline_created = true;

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  bool use_dynamic_rendering = cvars::vulkan_dynamic_rendering &&
                               vulkan_device->properties().dynamicRendering;

  bool multisampled = msaa_samples != xenos::MsaaSamples::k1X;
  VkShaderModule& shader = alpha_7e3_copy_shaders_[to_companion][multisampled];
  bool& shader_created =
      alpha_7e3_copy_shaders_created_[to_companion][multisampled];
  if (!shader_created) {
    shader_created = true;
    std::vector<uint32_t> shader_code =
        BuildAlpha7e3CopyShader(spirv_version_, to_companion, multisampled);
    shader = ui::vulkan::util::CreateShaderModule(
        vulkan_device, shader_code.data(),
        sizeof(uint32_t) * shader_code.size());
  }

  VkFormat dest_format;
  VkRenderPass render_pass = VK_NULL_HANDLE;
  if (to_companion) {
    dest_format = kAlpha7e3CompanionFormat;
    render_pass = GetAlpha7e3CompanionRenderPass(msaa_samples);
  } else {
    // Both 7e3 formats have the same host format.
    dest_format = GetColorVulkanFormat(
        xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT);
    RenderPassKey render_pass_key;
    render_pass_key.msaa_samples = msaa_samples;
    render_pass_key.depth_and_color_used = 0b10;
    render_pass_key.color_0_view_format =
        xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT;
    render_pass = GetHostRenderTargetsRenderPass(render_pass_key);
  }
  if (shader == VK_NULL_HANDLE || render_pass == VK_NULL_HANDLE) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the 7e3 alpha copy shader "
        "or render pass, falling back to float16 alpha");
    alpha_7e3_companions_supported_ = false;
    return VK_NULL_HANDLE;
  }

  VkPipelineShaderStageCreateInfo shader_stages[2] = {};
  shader_stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  shader_stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  shader_stages[0].module = transfer_passthrough_vertex_shader_;
  shader_stages[0].pName = "main";
  shader_stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  shader_stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  shader_stages[1].module = shader;
  shader_stages[1].pName = "main";

  VkVertexInputBindingDescription vertex_input_binding;
  vertex_input_binding.binding = 0;
  vertex_input_binding.stride = sizeof(float) * 2;
  vertex_input_binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
  VkVertexInputAttributeDescription vertex_input_attribute;
  vertex_input_attribute.location = 0;
  vertex_input_attribute.binding = 0;
  vertex_input_attribute.format = VK_FORMAT_R32G32_SFLOAT;
  vertex_input_attribute.offset = 0;
  VkPipelineVertexInputStateCreateInfo vertex_input_state = {};
  vertex_input_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
  vertex_input_state.vertexBindingDescriptionCount = 1;
  vertex_input_state.pVertexBindingDescriptions = &vertex_input_binding;
  vertex_input_state.vertexAttributeDescriptionCount = 1;
  vertex_input_state.pVertexAttributeDescriptions = &vertex_input_attribute;

  VkPipelineInputAssemblyStateCreateInfo input_assembly_state = {};
  input_assembly_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

  VkPipelineViewportStateCreateInfo viewport_state = {};
  viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewport_state.viewportCount = 1;
  viewport_state.scissorCount = 1;

  VkPipelineRasterizationStateCreateInfo rasterization_state = {};
  rasterization_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rasterization_state.polygonMode = VK_POLYGON_MODE_FILL;
  rasterization_state.cullMode = VK_CULL_MODE_NONE;
  rasterization_state.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  rasterization_state.lineWidth = 1.0f;

  // Every sample of the source to the same sample of the destination.
  VkPipelineMultisampleStateCreateInfo multisample_state = {};
  multisample_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  if (msaa_samples == xenos::MsaaSamples::k2X &&
      !msaa_2x_attachments_supported_) {
    multisample_state.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
  } else {
    multisample_state.rasterizationSamples =
        VkSampleCountFlagBits(uint32_t(1) << uint32_t(msaa_samples));
  }
  if (multisampled) {
    multisample_state.sampleShadingEnable = VK_TRUE;
    multisample_state.minSampleShading = 1.0f;
  }
  VkPipelineSampleLocationsStateCreateInfoEXT sample_locations_state;
  const VkSampleLocationsInfoEXT* sample_locations_info =
      GetSampleLocationsInfo(msaa_samples, true);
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

  VkPipelineColorBlendAttachmentState color_blend_attachment = {};
  color_blend_attachment.colorWriteMask = VK_COLOR_COMPONENT_A_BIT;
  VkPipelineColorBlendStateCreateInfo color_blend_state = {};
  color_blend_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  color_blend_state.attachmentCount = 1;
  color_blend_state.pAttachments = &color_blend_attachment;

  VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT,
                                     VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dynamic_state = {};
  dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dynamic_state.dynamicStateCount = uint32_t(xe::countof(dynamic_states));
  dynamic_state.pDynamicStates = dynamic_states;

  VkPipelineRenderingCreateInfo pipeline_rendering_create_info = {};
  pipeline_rendering_create_info.sType =
      VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  pipeline_rendering_create_info.colorAttachmentCount = 1;
  pipeline_rendering_create_info.pColorAttachmentFormats = &dest_format;

  VkGraphicsPipelineCreateInfo pipeline_create_info = {};
  pipeline_create_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pipeline_create_info.pNext =
      use_dynamic_rendering ? &pipeline_rendering_create_info : nullptr;
  pipeline_create_info.stageCount = uint32_t(xe::countof(shader_stages));
  pipeline_create_info.pStages = shader_stages;
  pipeline_create_info.pVertexInputState = &vertex_input_state;
  pipeline_create_info.pInputAssemblyState = &input_assembly_state;
  pipeline_create_info.pViewportState = &viewport_state;
  pipeline_create_info.pRasterizationState = &rasterization_state;
  pipeline_create_info.pMultisampleState = &multisample_state;
  pipeline_create_info.pDepthStencilState = &depth_stencil_state;
  pipeline_create_info.pColorBlendState = &color_blend_state;
  pipeline_create_info.pDynamicState = &dynamic_state;
  pipeline_create_info.layout = alpha_7e3_copy_pipeline_layout_;
  pipeline_create_info.renderPass =
      use_dynamic_rendering ? VK_NULL_HANDLE : render_pass;
  pipeline_create_info.basePipelineIndex = -1;
  if (dfn.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1,
                                    &pipeline_create_info, nullptr,
                                    &pipeline) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the 7e3 alpha copy "
        "pipeline, falling back to float16 alpha");
    pipeline = VK_NULL_HANDLE;
    alpha_7e3_companions_supported_ = false;
  }
  return pipeline;
}

bool VulkanRenderTargetCache::CopyAlpha7e3(
    VulkanRenderTarget& render_target, bool to_companion,
    const Transfer::Rectangle* rectangles, uint32_t rectangle_count,
    const VkClearRect* clear_rectangle, float clear_alpha) {
  if (rectangles && !rectangle_count && !clear_rectangle) {
    return true;
  }
  RenderTargetKey key = render_target.key();
  VkPipeline pipeline = GetAlpha7e3CopyPipeline(to_companion, key.msaa_samples);
  if (pipeline == VK_NULL_HANDLE) {
    return false;
  }
  VulkanRenderTarget::Alpha7e3Companion& companion = render_target.alpha_7e3();

  const Framebuffer* framebuffer;
  VkRenderPass render_pass;
  VkImageView dest_view;
  if (to_companion) {
    framebuffer = &companion.framebuffer;
    render_pass = GetAlpha7e3CompanionRenderPass(key.msaa_samples);
    dest_view = companion.view;
  } else {
    RenderPassKey render_pass_key;
    render_pass_key.msaa_samples = key.msaa_samples;
    render_pass_key.depth_and_color_used = 0b10;
    render_pass_key.color_0_view_format = key.GetColorFormat();
    const RenderTarget* render_targets[1 + xenos::kMaxColorRenderTargets] = {
        nullptr, &render_target};
    framebuffer = GetHostRenderTargetsFramebuffer(
        render_pass_key, key.pitch_tiles_at_32bpp, render_targets);
    render_pass = GetHostRenderTargetsRenderPass(render_pass_key);
    dest_view = render_target.view_depth_color();
  }
  uint64_t current_submission = command_processor_.GetCurrentSubmission();
  VkBuffer vertex_buffer;
  VkDeviceSize vertex_buffer_offset;
  float* vertices =
      framebuffer && render_pass != VK_NULL_HANDLE
          ? reinterpret_cast<float*>(transfer_vertex_buffer_pool_->Request(
                current_submission, sizeof(float) * 2 * 3, sizeof(float),
                vertex_buffer, vertex_buffer_offset))
          : nullptr;
  if (!vertices) {
    return false;
  }
  // A triangle covering the whole viewport.
  vertices[0] = -1.0f;
  vertices[1] = -1.0f;
  vertices[2] = 3.0f;
  vertices[3] = -1.0f;
  vertices[4] = -1.0f;
  vertices[5] = 3.0f;

  command_processor_.EndRenderPass();
  constexpr VkPipelineStageFlags kSourceStageMask =
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
  constexpr VkAccessFlags kSourceAccessMask = VK_ACCESS_SHADER_READ_BIT;
  constexpr VkImageLayout kSourceLayout =
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  if (to_companion) {
    TransitionRenderTarget(render_target, kSourceStageMask, kSourceAccessMask,
                           kSourceLayout);
    TransitionAlpha7e3Companion(render_target,
                                VulkanRenderTarget::kColorDrawStageMask,
                                VulkanRenderTarget::kColorDrawAccessMask,
                                VulkanRenderTarget::kColorDrawLayout);
  } else {
    TransitionAlpha7e3Companion(render_target, kSourceStageMask,
                                kSourceAccessMask, kSourceLayout);
    TransitionRenderTarget(render_target,
                           VulkanRenderTarget::kColorDrawStageMask,
                           VulkanRenderTarget::kColorDrawAccessMask,
                           VulkanRenderTarget::kColorDrawLayout);
  }
  command_processor_.SubmitBarriersAndEnterRenderTargetCacheRenderPass(
      render_pass, framebuffer, dest_view, false);

  command_processor_.BindExternalGraphicsPipeline(pipeline);
  DeferredCommandBuffer& command_buffer =
      command_processor_.deferred_command_buffer();
  VkDescriptorSet source_descriptor_set =
      to_companion ? render_target.GetDescriptorSetTransferSource()
                   : descriptor_set_pool_sampled_image_->Get(
                         companion.descriptor_set_index);
  command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS,
                                         alpha_7e3_copy_pipeline_layout_, 0, 1,
                                         &source_descriptor_set, 0, nullptr);
  VkViewport viewport;
  viewport.x = 0.0f;
  viewport.y = 0.0f;
  viewport.width = float(framebuffer->host_extent.width);
  viewport.height = float(framebuffer->host_extent.height);
  viewport.minDepth = 0.0f;
  viewport.maxDepth = 1.0f;
  command_processor_.SetViewport(viewport);
  command_buffer.CmdVkBindVertexBuffers(0, 1, &vertex_buffer,
                                        &vertex_buffer_offset);
  VkRect2D scissor;
  if (rectangles) {
    uint32_t scale_x = GetKeyScaleX(key);
    uint32_t scale_y = GetKeyScaleY(key);
    for (uint32_t i = 0; i < rectangle_count; ++i) {
      const Transfer::Rectangle& rectangle = rectangles[i];
      scissor.offset.x = int32_t(rectangle.x_pixels * scale_x);
      scissor.offset.y = int32_t(rectangle.y_pixels * scale_y);
      scissor.extent.width =
          std::min(rectangle.width_pixels * scale_x,
                   framebuffer->host_extent.width - uint32_t(scissor.offset.x));
      scissor.extent.height = std::min(
          rectangle.height_pixels * scale_y,
          framebuffer->host_extent.height - uint32_t(scissor.offset.y));
      command_processor_.SetScissor(scissor);
      command_buffer.CmdVkDraw(3, 1, 0, 0);
    }
  } else {
    scissor.offset.x = 0;
    scissor.offset.y = 0;
    scissor.extent = framebuffer->host_extent;
    command_processor_.SetScissor(scissor);
    command_buffer.CmdVkDraw(3, 1, 0, 0);
  }
  if (clear_rectangle) {
    assert_true(to_companion);
    VkClearAttachment clear_attachment;
    clear_attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    clear_attachment.colorAttachment = 0;
    clear_attachment.clearValue.color.float32[0] = 0.0f;
    clear_attachment.clearValue.color.float32[1] = 0.0f;
    clear_attachment.clearValue.color.float32[2] = 0.0f;
    clear_attachment.clearValue.color.float32[3] = clear_alpha;
    command_buffer.CmdVkClearAttachments(1, &clear_attachment, 1,
                                         clear_rectangle);
  }
  return true;
}

void VulkanRenderTargetCache::UpdateFloat16Alpha7e3(
    VulkanRenderTarget& render_target, bool overwritten) {
  RenderTargetKey key = render_target.key();
  if (key.is_depth || !IsColorRenderTargetFormat7e3(key.GetColorFormat()) ||
      render_target.alpha_7e3().image == VK_NULL_HANDLE) {
    return;
  }
  if (render_target.alpha_7e3_newer() ==
      VulkanRenderTarget::Alpha7e3Newer::kCompanion) {
    // If the copy fails, the float16 alpha is all that's left.
    CopyAlpha7e3(render_target, false);
    render_target.SetAlpha7e3Newer(VulkanRenderTarget::Alpha7e3Newer::kNeither);
  }
  if (overwritten) {
    render_target.SetAlpha7e3Newer(VulkanRenderTarget::Alpha7e3Newer::kFloat16);
  }
}

void VulkanRenderTargetCache::UpdateFloat16Alpha7e3Range(
    VulkanRenderTarget& render_target, uint32_t start_tiles,
    uint32_t end_tiles) {
  RenderTargetKey key = render_target.key();
  if (key.is_depth || !IsColorRenderTargetFormat7e3(key.GetColorFormat()) ||
      render_target.alpha_7e3().image == VK_NULL_HANDLE ||
      render_target.alpha_7e3_newer() !=
          VulkanRenderTarget::Alpha7e3Newer::kCompanion) {
    return;
  }
  Transfer::Rectangle rectangles[Transfer::kMaxRectanglesWithoutCutout];
  uint32_t rectangle_count = Transfer::GetRangeRectangles(
      start_tiles, end_tiles, key, edram_tile_count(), rectangles);
  if (!CopyAlpha7e3(render_target, false, rectangles, rectangle_count)) {
    // The float16 alpha is all that's left.
    render_target.SetAlpha7e3Newer(VulkanRenderTarget::Alpha7e3Newer::kNeither);
    return;
  }
  // The companion's alpha is newer only outside what's been copied.
  uint64_t copied_pixels = 0;
  for (uint32_t i = 0; i < rectangle_count; ++i) {
    copied_pixels +=
        uint64_t(rectangles[i].width_pixels) * rectangles[i].height_pixels;
  }
  if (copied_pixels >= uint64_t(key.GetWidth()) * render_target.height()) {
    render_target.SetAlpha7e3Newer(VulkanRenderTarget::Alpha7e3Newer::kNeither);
  }
}

void VulkanRenderTargetCache::UpdateFloat16Alpha7e3ForDump(
    const ResolveCopyDumpRectangle& rectangle, uint32_t dump_base,
    uint32_t dump_pitch) {
  if (rectangle.render_target->key().strip_merged) {
    UpdateFloat16Alpha7e3(
        *static_cast<VulkanRenderTarget*>(rectangle.render_target), false);
    return;
  }
  // The tiles from the first to the last of the rectangle, also between its
  // rows where they're shorter than the pitch.
  uint32_t start_tiles =
      dump_base + rectangle.row_first * dump_pitch + rectangle.row_first_start;
  uint32_t end_tiles = dump_base +
                       (rectangle.row_first + rectangle.rows - 1) * dump_pitch +
                       rectangle.row_last_end;
  // Past the end of the EDRAM addressing period.
  if (start_tiles >= edram_tile_count()) {
    start_tiles -= edram_tile_count();
    end_tiles -= edram_tile_count();
  }
  end_tiles = std::min(end_tiles, edram_tile_count());
  if (start_tiles < end_tiles) {
    UpdateFloat16Alpha7e3Range(
        *static_cast<VulkanRenderTarget*>(rectangle.render_target), start_tiles,
        end_tiles);
  }
}

const VulkanRenderTargetCache::Framebuffer*
VulkanRenderTargetCache::GetHostRenderTargetsFramebuffer(
    RenderPassKey render_pass_key, uint32_t pitch_tiles_at_32bpp,
    const RenderTarget* const* depth_and_color_render_targets) {
  FramebufferKey key;
  key.render_pass_key = render_pass_key;
  key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
  key.scale_native = uint32_t(IsScaleNativeForPitch(
      pitch_tiles_at_32bpp, render_pass_key.msaa_samples));
  if (render_pass_key.depth_and_color_used & (1 << 0)) {
    key.depth_base_tiles = depth_and_color_render_targets[0]->key().base_tiles;
  }
  if (render_pass_key.depth_and_color_used & (1 << 1)) {
    key.color_0_base_tiles =
        depth_and_color_render_targets[1]->key().base_tiles;
  }
  if (render_pass_key.depth_and_color_used & (1 << 2)) {
    key.color_1_base_tiles =
        depth_and_color_render_targets[2]->key().base_tiles;
  }
  if (render_pass_key.depth_and_color_used & (1 << 3)) {
    key.color_2_base_tiles =
        depth_and_color_render_targets[3]->key().base_tiles;
  }
  if (render_pass_key.depth_and_color_used & (1 << 4)) {
    key.color_3_base_tiles =
        depth_and_color_render_targets[4]->key().base_tiles;
  }
  // The depth may be in the EDRAM while the colors are strip images.
  for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
    if (render_pass_key.depth_and_color_used & (uint32_t(1) << i)) {
      key.strip_merged |= depth_and_color_render_targets[i]->key().strip_merged;
    }
  }
  auto it = framebuffers_.find(key);
  if (it != framebuffers_.end()) {
    return &it->second;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  const ui::vulkan::VulkanDevice::Properties& device_properties =
      vulkan_device->properties();

  VkRenderPass render_pass = GetHostRenderTargetsRenderPass(render_pass_key);
  if (render_pass == VK_NULL_HANDLE) {
    return nullptr;
  }

  VkImageView attachments[1 + 2 * xenos::kMaxColorRenderTargets];
  uint32_t attachment_count = 0;
  // Render targets are as tall as their draws need, the shortest one bounds
  // the framebuffer.
  uint32_t attachment_height = UINT32_MAX;
  uint32_t depth_and_color_rts_remaining = render_pass_key.depth_and_color_used;
  uint32_t rt_index;
  while (xe::bit_scan_forward(depth_and_color_rts_remaining, &rt_index)) {
    depth_and_color_rts_remaining &= ~(uint32_t(1) << rt_index);
    const auto& vulkan_rt = *static_cast<const VulkanRenderTarget*>(
        depth_and_color_render_targets[rt_index]);
    attachment_height = std::min(attachment_height, vulkan_rt.height());
    VkImageView attachment;
    if (rt_index) {
      if (render_pass_key.color_rts_use_transfer_formats) {
        attachment = vulkan_rt.view_color_transfer();
      } else if (render_pass_key.color_float16_as_unorm16 &
                 (uint32_t(1) << (rt_index - 1))) {
        attachment = vulkan_rt.view_color_float16_as_unorm16();
      } else {
        attachment = vulkan_rt.view_depth_color();
      }
    } else {
      attachment = vulkan_rt.view_depth_stencil();
    }
    attachments[attachment_count++] = attachment;
  }
  uint32_t alpha_7e3_companions_remaining =
      GetAlpha7e3Companions(render_pass_key);
  uint32_t alpha_7e3_companion_index;
  while (xe::bit_scan_forward(alpha_7e3_companions_remaining,
                              &alpha_7e3_companion_index)) {
    alpha_7e3_companions_remaining &=
        ~(uint32_t(1) << alpha_7e3_companion_index);
    VkImageView companion_view =
        static_cast<const VulkanRenderTarget*>(
            depth_and_color_render_targets[1 + alpha_7e3_companion_index])
            ->alpha_7e3()
            .view;
    if (companion_view == VK_NULL_HANDLE) {
      return nullptr;
    }
    attachments[attachment_count++] = companion_view;
  }

  VkFramebufferCreateInfo framebuffer_create_info;
  framebuffer_create_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
  framebuffer_create_info.pNext = nullptr;
  framebuffer_create_info.flags = 0;
  framebuffer_create_info.renderPass = render_pass;
  framebuffer_create_info.attachmentCount = attachment_count;
  framebuffer_create_info.pAttachments = attachments;
  VkExtent2D host_extent;
  // The scale class is a function of the pitch and MSAA mode, so a
  // framebuffer can never mix classes. A learned class changes it for a pitch,
  // so the key has it.
  uint32_t framebuffer_scale_x = draw_resolution_scale_x();
  uint32_t framebuffer_scale_y = draw_resolution_scale_y();
  if (pitch_tiles_at_32bpp) {
    host_extent.width = RenderTargetKey::GetWidth(pitch_tiles_at_32bpp,
                                                  render_pass_key.msaa_samples);
    host_extent.height =
        attachment_count ? attachment_height
                         : GetRenderTargetHeight(pitch_tiles_at_32bpp,
                                                 render_pass_key.msaa_samples);
    if (key.scale_native) {
      framebuffer_scale_x = 1;
      framebuffer_scale_y = 1;
    }
  } else {
    assert_zero(render_pass_key.depth_and_color_used);
    // Still needed for occlusion queries.
    host_extent.width = xenos::kTexture2DCubeMaxWidthHeight;
    host_extent.height = xenos::kTexture2DCubeMaxWidthHeight;
  }
  // Limiting to the device limit for the case of no attachments, for which
  // there's no limit imposed by the sizes of the attachments that have been
  // created successfully.
  host_extent.width = std::min(host_extent.width * framebuffer_scale_x,
                               device_properties.maxFramebufferWidth);
  host_extent.height = std::min(host_extent.height * framebuffer_scale_y,
                                device_properties.maxFramebufferHeight);
  framebuffer_create_info.width = host_extent.width;
  framebuffer_create_info.height = host_extent.height;
  framebuffer_create_info.layers = 1;
  VkFramebuffer framebuffer;
  if (dfn.vkCreateFramebuffer(device, &framebuffer_create_info, nullptr,
                              &framebuffer) != VK_SUCCESS) {
    return nullptr;
  }
  // Creates at a persistent location - safe to use pointers.
  return &framebuffers_
              .emplace(std::piecewise_construct, std::forward_as_tuple(key),
                       std::forward_as_tuple(framebuffer, host_extent,
                                             render_pass_key))
              .first->second;
}

VkShaderModule VulkanRenderTargetCache::GetTransferShader(
    EdramTransferShaderKey key) {
  auto shader_it = transfer_shaders_.find(key);
  if (shader_it != transfer_shaders_.end()) {
    return shader_it->second;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();

  const EdramTransferModeInfo& mode = kEdramTransferModes[size_t(key.mode)];
  const EdramTransferPipelineLayoutInfo& pipeline_layout_info =
      kEdramTransferPipelineLayoutInfos[size_t(mode.pipeline_layout)];

  EdramTransferShaderOptions options;
  options.spirv_version = spirv_version_;
  options.resolution_scale_x = draw_resolution_scale_x();
  options.resolution_scale_y = draw_resolution_scale_y();
  options.edram_tile_count = edram_tile_count();
  options.msaa_2x_attachments_supported = msaa_2x_attachments_supported_;
  // The emitter only needs to know whether each side is an integer texture,
  // which is this backend's own format policy.
  if (pipeline_layout_info.used_descriptor_sets &
      kEdramTransferUsedDescriptorSetColorTextureBit) {
    GetColorOwnershipTransferVulkanFormat(
        xenos::ColorRenderTargetFormat(key.source_resource_format),
        &options.source_color_is_uint);
  }
  if (mode.output == EdramTransferOutput::kColor) {
    GetColorOwnershipTransferVulkanFormat(
        xenos::ColorRenderTargetFormat(key.dest_resource_format),
        &options.dest_color_is_uint);
  }
  options.stencil_reference_output_supported =
      vulkan_device->extensions().ext_EXT_shader_stencil_export;
  options.sample_rate_shading_supported =
      vulkan_device->properties().sampleRateShading;
  options.depth_float24_round = depth_float24_round();
  options.depth_float24_convert_in_pixel_shader =
      depth_float24_convert_in_pixel_shader();
  options.no_discard_stencil = cvars::no_discard_stencil_in_transfer_pipelines;

  std::vector<uint32_t> shader_code =
      BuildEdramTransferShaderSpirv(key, options);

  // Create the shader module, and store the handle even if creation fails not
  // to try to create it again later.
  VkShaderModule shader_module = ui::vulkan::util::CreateShaderModule(
      vulkan_device, shader_code.data(), sizeof(uint32_t) * shader_code.size());
  if (shader_module == VK_NULL_HANDLE) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the render target ownership "
        "transfer shader 0x{:08X}",
        key.key);
  }
  transfer_shaders_.emplace(key, shader_module);
  return shader_module;
}

VkPipeline const* VulkanRenderTargetCache::GetTransferPipelines(
    TransferPipelineKey key) {
  auto pipeline_it = transfer_pipelines_.find(key);
  if (pipeline_it != transfer_pipelines_.end()) {
    return pipeline_it->second[0] != VK_NULL_HANDLE ? pipeline_it->second.data()
                                                    : nullptr;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  const ui::vulkan::VulkanDevice::Properties& device_properties =
      vulkan_device->properties();

  bool use_dynamic_rendering =
      cvars::vulkan_dynamic_rendering && device_properties.dynamicRendering;

  VkRenderPass render_pass = VK_NULL_HANDLE;
  if (!use_dynamic_rendering) {
    render_pass = GetHostRenderTargetsRenderPass(key.render_pass_key);
    if (render_pass == VK_NULL_HANDLE) {
      transfer_pipelines_.emplace(key, std::array<VkPipeline, 4>{});
      return nullptr;
    }
  }

  VkShaderModule fragment_shader_module = GetTransferShader(key.shader_key);
  if (fragment_shader_module == VK_NULL_HANDLE) {
    transfer_pipelines_.emplace(key, std::array<VkPipeline, 4>{});
    return nullptr;
  }

  const EdramTransferModeInfo& mode =
      kEdramTransferModes[size_t(key.shader_key.mode)];

  uint32_t dest_sample_count = uint32_t(1)
                               << uint32_t(key.shader_key.dest_msaa_samples);
  bool dest_is_masked_sample =
      dest_sample_count > 1 && !device_properties.sampleRateShading;

  VkPipelineShaderStageCreateInfo shader_stages[2];
  shader_stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  shader_stages[0].pNext = nullptr;
  shader_stages[0].flags = 0;
  shader_stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  shader_stages[0].module = transfer_passthrough_vertex_shader_;
  shader_stages[0].pName = "main";
  shader_stages[0].pSpecializationInfo = nullptr;
  shader_stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  shader_stages[1].pNext = nullptr;
  shader_stages[1].flags = 0;
  shader_stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  shader_stages[1].module = fragment_shader_module;
  shader_stages[1].pName = "main";
  shader_stages[1].pSpecializationInfo = nullptr;
  VkSpecializationMapEntry sample_id_specialization_map_entry;
  uint32_t sample_id_specialization_constant;
  VkSpecializationInfo sample_id_specialization_info;
  if (dest_is_masked_sample) {
    sample_id_specialization_map_entry.constantID = 0;
    sample_id_specialization_map_entry.offset = 0;
    sample_id_specialization_map_entry.size = sizeof(uint32_t);
    sample_id_specialization_constant = 0;
    sample_id_specialization_info.mapEntryCount = 1;
    sample_id_specialization_info.pMapEntries =
        &sample_id_specialization_map_entry;
    sample_id_specialization_info.dataSize =
        sizeof(sample_id_specialization_constant);
    sample_id_specialization_info.pData = &sample_id_specialization_constant;
    shader_stages[1].pSpecializationInfo = &sample_id_specialization_info;
  }

  VkVertexInputBindingDescription vertex_input_binding;
  vertex_input_binding.binding = 0;
  vertex_input_binding.stride = sizeof(float) * 2;
  vertex_input_binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
  VkVertexInputAttributeDescription vertex_input_attribute;
  vertex_input_attribute.location = 0;
  vertex_input_attribute.binding = 0;
  vertex_input_attribute.format = VK_FORMAT_R32G32_SFLOAT;
  vertex_input_attribute.offset = 0;
  VkPipelineVertexInputStateCreateInfo vertex_input_state;
  vertex_input_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
  vertex_input_state.pNext = nullptr;
  vertex_input_state.flags = 0;
  vertex_input_state.vertexBindingDescriptionCount = 1;
  vertex_input_state.pVertexBindingDescriptions = &vertex_input_binding;
  vertex_input_state.vertexAttributeDescriptionCount = 1;
  vertex_input_state.pVertexAttributeDescriptions = &vertex_input_attribute;

  VkPipelineInputAssemblyStateCreateInfo input_assembly_state;
  input_assembly_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly_state.pNext = nullptr;
  input_assembly_state.flags = 0;
  input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  input_assembly_state.primitiveRestartEnable = VK_FALSE;

  // Dynamic, to stay within maxViewportDimensions while preferring a
  // power-of-two factor for converting from pixel coordinates to NDC for exact
  // precision.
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
  rasterization_state.polygonMode = VK_POLYGON_MODE_FILL;
  rasterization_state.cullMode = VK_CULL_MODE_NONE;
  rasterization_state.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  rasterization_state.lineWidth = 1.0f;

  // For samples other than the first, will be changed for the pipelines for
  // other samples.
  VkSampleMask sample_mask = UINT32_MAX;
  VkPipelineMultisampleStateCreateInfo multisample_state = {};
  multisample_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  multisample_state.rasterizationSamples =
      (dest_sample_count == 2 && !msaa_2x_attachments_supported_)
          ? VK_SAMPLE_COUNT_4_BIT
          : VkSampleCountFlagBits(dest_sample_count);
  if (dest_sample_count > 1) {
    if (device_properties.sampleRateShading) {
      multisample_state.sampleShadingEnable = VK_TRUE;
      multisample_state.minSampleShading = 1.0f;
      if (dest_sample_count == 2 && !msaa_2x_attachments_supported_) {
        // Emulating 2x MSAA as samples 0 and 3 of 4x MSAA when 2x is not
        // supported.
        sample_mask = 0b1001;
      }
    } else {
      sample_mask = 0b1;
    }
    if (sample_mask != UINT32_MAX) {
      multisample_state.pSampleMask = &sample_mask;
    }
  }
  // The destination's sample locations.
  VkPipelineSampleLocationsStateCreateInfoEXT sample_locations_state;
  const VkSampleLocationsInfoEXT* sample_locations_info =
      GetSampleLocationsInfo(key.shader_key.dest_msaa_samples, true);
  if (sample_locations_info) {
    sample_locations_state.sType =
        VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT;
    sample_locations_state.pNext = nullptr;
    sample_locations_state.sampleLocationsEnable = VK_TRUE;
    sample_locations_state.sampleLocationsInfo = *sample_locations_info;
    multisample_state.pNext = &sample_locations_state;
  }

  // Whether the depth / stencil state is used depends on the presence of a
  // depth attachment in the render pass - but not making assumptions about
  // whether the render pass contains any specific attachments, so setting up
  // valid depth / stencil state unconditionally.
  VkPipelineDepthStencilStateCreateInfo depth_stencil_state = {};
  depth_stencil_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  if (mode.output == EdramTransferOutput::kDepth) {
    depth_stencil_state.depthTestEnable = VK_TRUE;
    depth_stencil_state.depthWriteEnable = VK_TRUE;
    depth_stencil_state.depthCompareOp = cvars::depth_transfer_not_equal_test
                                             ? VK_COMPARE_OP_NOT_EQUAL
                                             : VK_COMPARE_OP_ALWAYS;
  }
  if ((mode.output == EdramTransferOutput::kDepth &&
       vulkan_device->extensions().ext_EXT_shader_stencil_export) ||
      mode.output == EdramTransferOutput::kStencilBit) {
    depth_stencil_state.stencilTestEnable = VK_TRUE;
    depth_stencil_state.front.failOp = VK_STENCIL_OP_KEEP;
    depth_stencil_state.front.passOp = VK_STENCIL_OP_REPLACE;
    depth_stencil_state.front.depthFailOp = VK_STENCIL_OP_REPLACE;
    // Using ALWAYS, not NOT_EQUAL, so depth writing is unaffected by stencil
    // being different.
    depth_stencil_state.front.compareOp = VK_COMPARE_OP_ALWAYS;
    // Will be dynamic for stencil bit output.
    depth_stencil_state.front.writeMask = UINT8_MAX;
    depth_stencil_state.front.reference = UINT8_MAX;
    depth_stencil_state.back = depth_stencil_state.front;
  }

  // Whether the color blend state is used depends on the presence of color
  // attachments in the render pass - but not making assumptions about whether
  // the render pass contains any specific attachments, so setting up valid
  // color blend state unconditionally.
  VkPipelineColorBlendAttachmentState
      color_blend_attachments[xenos::kMaxColorRenderTargets] = {};
  VkPipelineColorBlendStateCreateInfo color_blend_state = {};
  color_blend_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  color_blend_state.attachmentCount =
      32 - xe::lzcnt(key.render_pass_key.depth_and_color_used >> 1);
  color_blend_state.pAttachments = color_blend_attachments;
  if (mode.output == EdramTransferOutput::kStencilValue) {
    color_blend_state.attachmentCount = 1;
    color_blend_attachments[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
  }
  if (mode.output == EdramTransferOutput::kColor) {
    assert_true(device_properties.independentBlend);
    color_blend_attachments[key.shader_key.dest_color_rt_index].colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  }

  std::array<VkDynamicState, 3> dynamic_states;
  VkPipelineDynamicStateCreateInfo dynamic_state;
  dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dynamic_state.pNext = nullptr;
  dynamic_state.flags = 0;
  dynamic_state.dynamicStateCount = 0;
  dynamic_state.pDynamicStates = dynamic_states.data();
  dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_VIEWPORT;
  dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_SCISSOR;
  if (mode.output == EdramTransferOutput::kStencilBit) {
    dynamic_states[dynamic_state.dynamicStateCount++] =
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
  }

  // For VK_KHR_dynamic_rendering: set up VkPipelineRenderingCreateInfo.
  VkPipelineRenderingCreateInfo pipeline_rendering_create_info = {};
  VkFormat color_attachment_format = VK_FORMAT_UNDEFINED;
  VkFormat depth_attachment_format = VK_FORMAT_UNDEFINED;
  VkFormat stencil_attachment_format = VK_FORMAT_UNDEFINED;
  if (use_dynamic_rendering) {
    pipeline_rendering_create_info.sType =
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    pipeline_rendering_create_info.pNext = nullptr;
    pipeline_rendering_create_info.viewMask = 0;

    // Transfers target a single attachment - either depth or color.
    if (mode.output == EdramTransferOutput::kStencilValue) {
      color_attachment_format = kStencilValueFormat;
      pipeline_rendering_create_info.colorAttachmentCount = 1;
      pipeline_rendering_create_info.pColorAttachmentFormats =
          &color_attachment_format;
    } else if (key.render_pass_key.depth_and_color_used & 0b1) {
      // Depth attachment.
      depth_attachment_format =
          GetDepthVulkanFormat(key.render_pass_key.depth_format);
      stencil_attachment_format = depth_attachment_format;
      pipeline_rendering_create_info.colorAttachmentCount = 0;
      pipeline_rendering_create_info.pColorAttachmentFormats = nullptr;
    } else {
      // Color attachment (transfers use transfer formats).
      color_attachment_format = GetColorOwnershipTransferVulkanFormat(
          key.render_pass_key.color_0_view_format);
      pipeline_rendering_create_info.colorAttachmentCount = 1;
      pipeline_rendering_create_info.pColorAttachmentFormats =
          &color_attachment_format;
    }
    pipeline_rendering_create_info.depthAttachmentFormat =
        depth_attachment_format;
    pipeline_rendering_create_info.stencilAttachmentFormat =
        stencil_attachment_format;
  }

  std::array<VkPipeline, 4> pipelines{};
  VkGraphicsPipelineCreateInfo pipeline_create_info;
  pipeline_create_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pipeline_create_info.pNext =
      use_dynamic_rendering ? &pipeline_rendering_create_info : nullptr;
  pipeline_create_info.flags = 0;
  if (dest_is_masked_sample) {
    pipeline_create_info.flags |= VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT;
  }
  pipeline_create_info.stageCount = uint32_t(xe::countof(shader_stages));
  pipeline_create_info.pStages = shader_stages;
  pipeline_create_info.pVertexInputState = &vertex_input_state;
  pipeline_create_info.pInputAssemblyState = &input_assembly_state;
  pipeline_create_info.pTessellationState = nullptr;
  pipeline_create_info.pViewportState = &viewport_state;
  pipeline_create_info.pRasterizationState = &rasterization_state;
  pipeline_create_info.pMultisampleState = &multisample_state;
  pipeline_create_info.pDepthStencilState = &depth_stencil_state;
  pipeline_create_info.pColorBlendState = &color_blend_state;
  pipeline_create_info.pDynamicState = &dynamic_state;
  pipeline_create_info.layout =
      transfer_pipeline_layouts_[size_t(mode.pipeline_layout)];
  pipeline_create_info.renderPass = render_pass;
  pipeline_create_info.subpass = 0;
  pipeline_create_info.basePipelineHandle = VK_NULL_HANDLE;
  pipeline_create_info.basePipelineIndex = -1;
  if (dfn.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1,
                                    &pipeline_create_info, nullptr,
                                    &pipelines[0]) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the render target ownership "
        "transfer pipeline for render pass 0x{:08X}, shader 0x{:08X}",
        key.render_pass_key.key, key.shader_key.key);
    transfer_pipelines_.emplace(key, std::array<VkPipeline, 4>{});
    return nullptr;
  }
  if (dest_is_masked_sample) {
    assert_true(multisample_state.pSampleMask == &sample_mask);
    pipeline_create_info.flags = (pipeline_create_info.flags &
                                  ~VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT) |
                                 VK_PIPELINE_CREATE_DERIVATIVE_BIT;
    pipeline_create_info.basePipelineHandle = pipelines[0];
    for (uint32_t i = 1; i < dest_sample_count; ++i) {
      // Emulating 2x MSAA as samples 0 and 3 of 4x MSAA when 2x is not
      // supported.
      uint32_t host_sample_index =
          (dest_sample_count == 2 && !msaa_2x_attachments_supported_ && i == 1)
              ? 3
              : i;
      sample_id_specialization_constant = host_sample_index;
      sample_mask = uint32_t(1) << host_sample_index;
      if (dfn.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1,
                                        &pipeline_create_info, nullptr,
                                        &pipelines[i]) != VK_SUCCESS) {
        XELOGE(
            "VulkanRenderTargetCache: Failed to create the render target "
            "ownership transfer pipeline for render pass 0x{:08X}, shader "
            "0x{:08X}, sample {}",
            key.render_pass_key.key, key.shader_key.key, i);
        for (uint32_t j = 0; j < i; ++j) {
          dfn.vkDestroyPipeline(device, pipelines[j], nullptr);
        }
        transfer_pipelines_.emplace(key, std::array<VkPipeline, 4>{});
        return nullptr;
      }
    }
  }
  return transfer_pipelines_.emplace(key, pipelines).first->second.data();
}

VkClearAttachment VulkanRenderTargetCache::GetClearAttachment(
    RenderTargetKey key, uint64_t clear_value) {
  VkClearAttachment attachment;
  attachment.colorAttachment = 0;
  std::memset(&attachment.clearValue, 0, sizeof(attachment.clearValue));
  if (key.is_depth) {
    attachment.aspectMask =
        VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    uint32_t depth_guest_clear_value = (uint32_t(clear_value) >> 8) & 0xFFFFFF;
    switch (key.GetDepthFormat()) {
      case xenos::DepthRenderTargetFormat::kD24S8:
        attachment.clearValue.depthStencil.depth =
            xenos::UNorm24To32(depth_guest_clear_value);
        break;
      case xenos::DepthRenderTargetFormat::kD24FS8:
        // Taking [0, 2) -> [0, 1) remapping into account.
        attachment.clearValue.depthStencil.depth =
            xenos::Float20e4To32(depth_guest_clear_value) * 0.5f;
        break;
    }
    attachment.clearValue.depthStencil.stencil = uint32_t(clear_value) & 0xFF;
  } else {
    attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    switch (key.GetColorFormat()) {
      case xenos::ColorRenderTargetFormat::k_8_8_8_8:
      case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA: {
        for (uint32_t j = 0; j < 4; ++j) {
          attachment.clearValue.color.float32[j] =
              ((clear_value >> (j * 8)) & 0xFF) * (1.0f / 0xFF);
        }
        if (key.GetColorFormat() ==
            xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
          // Stored as linear in the unorm16 host render target.
          for (uint32_t j = 0; j < 3; ++j) {
            attachment.clearValue.color.float32[j] =
                xenos::PWLGammaToLinear(attachment.clearValue.color.float32[j]);
          }
        }
      } break;
      case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10: {
        for (uint32_t j = 0; j < 3; ++j) {
          attachment.clearValue.color.float32[j] =
              ((clear_value >> (j * 10)) & 0x3FF) * (1.0f / 0x3FF);
        }
        attachment.clearValue.color.float32[3] =
            ((clear_value >> 30) & 0x3) * (1.0f / 0x3);
      } break;
      case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
      case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16: {
        for (uint32_t j = 0; j < 3; ++j) {
          attachment.clearValue.color.float32[j] =
              xenos::Float7e3To32((clear_value >> (j * 10)) & 0x3FF);
        }
        attachment.clearValue.color.float32[3] =
            ((clear_value >> 30) & 0x3) * (1.0f / 0x3);
      } break;
      case xenos::ColorRenderTargetFormat::k_16_16:
      case xenos::ColorRenderTargetFormat::k_16_16_FLOAT: {
        // Using uint for transfers and clears of both. Disregarding the
        // current -32...32 vs. -1...1 settings for consistency with color
        // clear via depth aliasing.
        // TODO(Triang3l): Handle cases of unsupported multisampled 16_UINT
        // and completely unsupported 16_UNORM.
        for (uint32_t j = 0; j < 2; ++j) {
          attachment.clearValue.color.uint32[j] =
              uint32_t(clear_value >> (j * 16)) & 0xFFFF;
        }
      } break;
      case xenos::ColorRenderTargetFormat::k_16_16_16_16:
      case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT: {
        // Using uint for transfers and clears of both. Disregarding the
        // current -32...32 vs. -1...1 settings for consistency with color
        // clear via depth aliasing.
        // TODO(Triang3l): Handle cases of unsupported multisampled 16_UINT
        // and completely unsupported 16_UNORM.
        for (uint32_t j = 0; j < 4; ++j) {
          attachment.clearValue.color.uint32[j] =
              uint32_t(clear_value >> (j * 16)) & 0xFFFF;
        }
      } break;
      case xenos::ColorRenderTargetFormat::k_32_FLOAT: {
        // Using uint for proper denormal and NaN handling.
        attachment.clearValue.color.uint32[0] = uint32_t(clear_value);
      } break;
      case xenos::ColorRenderTargetFormat::k_32_32_FLOAT: {
        // Using uint for proper denormal and NaN handling.
        attachment.clearValue.color.uint32[0] = uint32_t(clear_value);
        attachment.clearValue.color.uint32[1] = uint32_t(clear_value >> 32);
      } break;
    }
  }
  return attachment;
}

bool VulkanRenderTargetCache::GetDepthImageCopies(
    const VulkanRenderTarget& dest, const Transfer& transfer,
    const Transfer::Rectangle* cutout,
    std::vector<VkImageCopy>* copies_out) const {
  const RenderTargetKey dest_key = dest.key();
  const RenderTarget& source = *transfer.source;
  const RenderTargetKey source_key = source.key();
  const uint32_t pitch_tiles = transfer.GetPitchTiles(dest_key, true);
  if (command_processor_.GetVulkanDevice()
          ->extensions()
          .ext_EXT_shader_stencil_export ||
      !dest_key.is_depth || !source_key.is_depth || &source == &dest ||
      transfer.host_depth_source || transfer.source_contents.IsCleared() ||
      transfer.source_contents.HasStencilClearValue() ||
      source_key.resource_format != dest_key.resource_format ||
      source_key.msaa_samples != dest_key.msaa_samples ||
      source_key.scale_native != dest_key.scale_native ||
      transfer.GetPitchTiles(source_key, false) != pitch_tiles) {
    return false;
  }
  const uint32_t tile_width = dest_key.GetTileWidth();
  const uint32_t tile_height = dest_key.GetTileHeight();
  const uint32_t dest_strip_x =
      transfer.strip.is_in_dest ? transfer.strip.x_pixels : 0;
  const uint32_t source_strip_x =
      transfer.strip.is_in_dest ? 0 : transfer.strip.x_pixels;
  // The same as in the transfer shader.
  auto get_source_tile = [&](uint32_t dest_tile) {
    return ((dest_tile + dest_key.base_tiles - source_key.base_tiles -
             transfer.source_offset_tiles) &
            (edram_tile_count() - 1)) +
           (source_key.next_period || transfer.is_source_next_period
                ? edram_tile_count()
                : 0);
  };
  Transfer::Rectangle rectangles[Transfer::kMaxRectanglesWithCutout];
  const uint32_t rectangle_count =
      transfer.GetRectangles(dest_key, edram_tile_count(), rectangles, cutout);
  const size_t first_copy = copies_out ? copies_out->size() : 0;
  for (uint32_t i = 0; i < rectangle_count; ++i) {
    const Transfer::Rectangle& rectangle = rectangles[i];
    const uint32_t first_tile =
        rectangle.y_pixels / tile_height * pitch_tiles +
        (rectangle.x_pixels - dest_strip_x) / tile_width;
    const uint32_t last_tile =
        (rectangle.y_pixels + rectangle.height_pixels - 1) / tile_height *
            pitch_tiles +
        (rectangle.x_pixels + rectangle.width_pixels - 1 - dest_strip_x) /
            tile_width;
    const int32_t tiles_down =
        int32_t(get_source_tile(first_tile)) - int32_t(first_tile);
    if (tiles_down % int32_t(pitch_tiles) ||
        int32_t(get_source_tile(last_tile)) - int32_t(last_tile) !=
            tiles_down) {
      // Not at the same place in the rows, or wrapped.
      if (copies_out) {
        copies_out->resize(first_copy);
      }
      return false;
    }
    if (!copies_out) {
      continue;
    }
    const uint32_t source_x =
        rectangle.x_pixels - dest_strip_x + source_strip_x;
    const uint32_t source_y =
        uint32_t(int32_t(rectangle.y_pixels) +
                 tiles_down / int32_t(pitch_tiles) * int32_t(tile_height));
    const uint32_t width =
        std::min(rectangle.width_pixels,
                 std::min(dest_key.GetWidth() -
                              std::min(dest_key.GetWidth(), rectangle.x_pixels),
                          source_key.GetWidth() -
                              std::min(source_key.GetWidth(), source_x)));
    const uint32_t height = std::min(
        rectangle.height_pixels,
        std::min(dest.height() - std::min(dest.height(), rectangle.y_pixels),
                 source.height() - std::min(source.height(), source_y)));
    if (!width || !height) {
      continue;
    }
    const uint32_t scale_x = GetKeyScaleX(dest_key);
    const uint32_t scale_y = GetKeyScaleY(dest_key);
    VkImageCopy& copy = copies_out->emplace_back();
    copy.srcSubresource.aspectMask =
        VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    copy.srcSubresource.mipLevel = 0;
    copy.srcSubresource.baseArrayLayer = 0;
    copy.srcSubresource.layerCount = 1;
    copy.srcOffset.x = int32_t(source_x * scale_x);
    copy.srcOffset.y = int32_t(source_y * scale_y);
    copy.srcOffset.z = 0;
    copy.dstSubresource = copy.srcSubresource;
    copy.dstOffset.x = int32_t(rectangle.x_pixels * scale_x);
    copy.dstOffset.y = int32_t(rectangle.y_pixels * scale_y);
    copy.dstOffset.z = 0;
    copy.extent.width = width * scale_x;
    copy.extent.height = height * scale_y;
    copy.extent.depth = 1;
  }
  return true;
}

void VulkanRenderTargetCache::CopyDepthImages(
    VulkanRenderTarget& dest, const std::vector<Transfer>& transfers,
    const Transfer::Rectangle* cutout) {
  bool is_dest_transitioned = false;
  for (const Transfer& transfer : transfers) {
    if (!GetDepthImageCopies(dest, transfer, nullptr, nullptr)) {
      continue;
    }
    TransitionRenderTarget(*static_cast<VulkanRenderTarget*>(transfer.source),
                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_TRANSFER_READ_BIT,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (!is_dest_transitioned) {
      TransitionRenderTarget(dest, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_ACCESS_TRANSFER_WRITE_BIT,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      is_dest_transitioned = true;
    }
  }
  if (!is_dest_transitioned) {
    return;
  }
  command_processor_.SubmitBarriers(true);
  for (const Transfer& transfer : transfers) {
    depth_image_copies_.clear();
    if (!GetDepthImageCopies(dest, transfer, nullptr, nullptr) ||
        !GetDepthImageCopies(dest, transfer, cutout, &depth_image_copies_) ||
        depth_image_copies_.empty()) {
      continue;
    }
    command_processor_.deferred_command_buffer().CmdVkCopyImage(
        static_cast<VulkanRenderTarget*>(transfer.source)->image(),
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dest.image(),
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        uint32_t(depth_image_copies_.size()), depth_image_copies_.data());
  }
}

bool VulkanRenderTargetCache::CanCopyStencilValues(
    RenderTargetKey dest_key) const {
  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  // On NVIDIA, copying to the stencil of D24_UNORM_S8_UINT is slower than
  // drawing it bit by bit, and copying some areas of multisampled images
  // results in a lost device.
  return dest_key.is_depth &&
         dest_key.msaa_samples == xenos::MsaaSamples::k1X &&
         !vulkan_device->extensions().ext_EXT_shader_stencil_export &&
         vulkan_device->properties().maintenance8 &&
         cvars::vulkan_dynamic_rendering &&
         vulkan_device->properties().dynamicRendering &&
         GetDepthVulkanFormat(dest_key.GetDepthFormat()) ==
             VK_FORMAT_D32_SFLOAT_S8_UINT;
}

bool VulkanRenderTargetCache::EnsureStencilValueImage(
    VulkanRenderTarget& render_target) {
  VulkanRenderTarget::StencilValueImage& stencil_value =
      render_target.stencil_value();
  if (stencil_value.image != VK_NULL_HANDLE) {
    return true;
  }
  RenderTargetKey key = render_target.key();
  assert_true(key.msaa_samples == xenos::MsaaSamples::k1X);

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // The same size as the render target's image.
  VkImageCreateInfo image_create_info = {};
  image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_create_info.imageType = VK_IMAGE_TYPE_2D;
  image_create_info.format = kStencilValueFormat;
  image_create_info.extent.width = key.GetWidth() * GetKeyScaleX(key);
  image_create_info.extent.height = render_target.height() * GetKeyScaleY(key);
  image_create_info.extent.depth = 1;
  image_create_info.mipLevels = 1;
  image_create_info.arrayLayers = 1;
  image_create_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_create_info.usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkImage image;
  VkDeviceMemory memory;
  if (!ui::vulkan::util::CreateDedicatedAllocationImage(
          vulkan_device, image_create_info,
          ui::vulkan::util::MemoryPurpose::kDeviceLocal, image, memory)) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the stencil value image for "
        "{}",
        key.GetDebugName());
    return false;
  }
  std::string debug_name = key.GetDebugName() + " stencil value";
  vulkan_device->SetObjectName(VK_OBJECT_TYPE_IMAGE, image, debug_name.c_str());

  VkImageViewCreateInfo view_create_info = {};
  view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_create_info.image = image;
  view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_create_info.format = kStencilValueFormat;
  view_create_info.subresourceRange =
      ui::vulkan::util::InitializeSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT);
  VkImageView view;
  if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &view) !=
      VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create the stencil value view for "
        "{}",
        key.GetDebugName());
    dfn.vkDestroyImage(device, image, nullptr);
    dfn.vkFreeMemory(device, memory, nullptr);
    return false;
  }

  VkExtent2D host_extent;
  host_extent.width = image_create_info.extent.width;
  host_extent.height = image_create_info.extent.height;
  RenderPassKey framebuffer_render_pass_key;
  framebuffer_render_pass_key.msaa_samples = key.msaa_samples;
  framebuffer_render_pass_key.depth_and_color_used = 0b10;

  stencil_value.image = image;
  stencil_value.memory = memory;
  stencil_value.view = view;
  stencil_value.framebuffer =
      Framebuffer(VK_NULL_HANDLE, host_extent, framebuffer_render_pass_key);
  return true;
}

void VulkanRenderTargetCache::CopyStencilValues(
    VulkanRenderTarget& dest, const Transfer::Rectangle* cutout) {
  const RenderTargetKey dest_key = dest.key();
  const VulkanRenderTarget::StencilValueImage& stencil_value =
      dest.stencil_value();
  const VkExtent2D& extent = stencil_value.framebuffer.host_extent;
  const uint32_t scale_x = GetKeyScaleX(dest_key);
  const uint32_t scale_y = GetKeyScaleY(dest_key);
  depth_image_copies_.clear();
  for (const TransferInvocation& invocation : current_transfer_invocations_) {
    if (kEdramTransferModes[size_t(invocation.shader_key.mode)].output !=
        EdramTransferOutput::kStencilValue) {
      break;
    }
    Transfer::Rectangle rectangles[Transfer::kMaxRectanglesWithCutout];
    const uint32_t rectangle_count = invocation.transfer.GetRectangles(
        dest_key, edram_tile_count(), rectangles, cutout);
    for (uint32_t i = 0; i < rectangle_count; ++i) {
      const uint32_t x = rectangles[i].x_pixels * scale_x;
      const uint32_t y = rectangles[i].y_pixels * scale_y;
      if (x >= extent.width || y >= extent.height) {
        continue;
      }
      VkImageCopy& copy = depth_image_copies_.emplace_back();
      copy.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      copy.srcSubresource.mipLevel = 0;
      copy.srcSubresource.baseArrayLayer = 0;
      copy.srcSubresource.layerCount = 1;
      copy.srcOffset.x = int32_t(x);
      copy.srcOffset.y = int32_t(y);
      copy.srcOffset.z = 0;
      copy.dstSubresource = copy.srcSubresource;
      copy.dstSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
      copy.dstOffset = copy.srcOffset;
      copy.extent.width =
          std::min(rectangles[i].width_pixels * scale_x, extent.width - x);
      copy.extent.height =
          std::min(rectangles[i].height_pixels * scale_y, extent.height - y);
      copy.extent.depth = 1;
    }
  }
  if (depth_image_copies_.empty()) {
    return;
  }

  command_processor_.PushImageMemoryBarrier(
      stencil_value.image,
      ui::vulkan::util::InitializeSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT),
      VulkanRenderTarget::kColorDrawStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT,
      VulkanRenderTarget::kColorDrawAccessMask, VK_ACCESS_TRANSFER_READ_BIT,
      VulkanRenderTarget::kColorDrawLayout,
      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  TransitionRenderTarget(dest, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_ACCESS_TRANSFER_WRITE_BIT,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  command_processor_.SubmitBarriers(true);
  command_processor_.deferred_command_buffer().CmdVkCopyImage(
      stencil_value.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dest.image(),
      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      uint32_t(depth_image_copies_.size()), depth_image_copies_.data());
}

bool VulkanRenderTargetCache::PerformTransfersAndResolveClears(
    uint32_t render_target_count, RenderTarget* const* render_targets,
    const std::vector<Transfer>* render_target_transfers,
    const uint64_t* render_target_resolve_clear_values,
    const Transfer::Rectangle* resolve_clear_rectangle) {
  SCOPE_profile_cpu_f("gpu");

  bool resolve_clear_needed =
      render_target_resolve_clear_values && resolve_clear_rectangle;

  // Check if there's any actual work to do before pushing debug marker.
  bool has_transfers = false;
  for (uint32_t i = 0; i < render_target_count && !has_transfers; ++i) {
    if (render_targets[i] &&
        (!render_target_transfers[i].empty() || resolve_clear_needed)) {
      has_transfers = true;
    }
  }
  if (!has_transfers) {
    return true;
  }
  bool success = true;

  // Whether CopyDepthImages does it rather than draws.
  auto is_copied = [&](const RenderTarget* dest, const Transfer& transfer) {
    return GetDepthImageCopies(*static_cast<const VulkanRenderTarget*>(dest),
                               transfer, nullptr, nullptr);
  };

  LogTransfers(render_target_count, render_targets, render_target_transfers,
               resolve_clear_needed ? resolve_clear_rectangle : nullptr);

  command_processor_.PushDebugMarker("PerformTransfersAndResolveClears");

  // Transfers read the float16 images of 7e3 render targets, which need the
  // current alpha there. Their companions take what's transferred to them and
  // cleared in them after that.
  for (uint32_t i = 0; i < render_target_count; ++i) {
    RenderTarget* dest_rt = render_targets[i];
    if (!dest_rt ||
        (render_target_transfers[i].empty() && !resolve_clear_needed)) {
      continue;
    }
    for (const Transfer& transfer : render_target_transfers[i]) {
      if (transfer.source_contents.IsCleared()) {
        continue;
      }
      auto& source = *static_cast<VulkanRenderTarget*>(transfer.source);
      if (source.key().strip_merged) {
        UpdateFloat16Alpha7e3(source, false);
        continue;
      }
      UpdateFloat16Alpha7e3Range(source, transfer.start_tiles,
                                 transfer.end_tiles);
    }
    if (!alpha_7e3_companions_supported_) {
      // The float16 image alone takes it, so keep its other alpha current.
      UpdateFloat16Alpha7e3(*static_cast<VulkanRenderTarget*>(dest_rt), true);
    }
  }

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  uint64_t current_submission = command_processor_.GetCurrentSubmission();
  DeferredCommandBuffer& command_buffer =
      command_processor_.deferred_command_buffer();
  VkClearRect resolve_clear_rect;
  if (resolve_clear_needed) {
    // All render targets of one resolve clear share the pitch and thus the
    // scale class - take the scale from whichever is there.
    uint32_t resolve_clear_scale_x = draw_resolution_scale_x();
    uint32_t resolve_clear_scale_y = draw_resolution_scale_y();
    for (uint32_t i = 0; i < render_target_count; ++i) {
      if (render_targets[i]) {
        resolve_clear_scale_x = GetKeyScaleX(render_targets[i]->key());
        resolve_clear_scale_y = GetKeyScaleY(render_targets[i]->key());
        break;
      }
    }
    // Assuming the rectangle is already clamped by the setup function from the
    // common render target cache.
    resolve_clear_rect.rect.offset.x =
        int32_t(resolve_clear_rectangle->x_pixels * resolve_clear_scale_x);
    resolve_clear_rect.rect.offset.y =
        int32_t(resolve_clear_rectangle->y_pixels * resolve_clear_scale_y);
    resolve_clear_rect.rect.extent.width =
        resolve_clear_rectangle->width_pixels * resolve_clear_scale_x;
    resolve_clear_rect.rect.extent.height =
        resolve_clear_rectangle->height_pixels * resolve_clear_scale_y;
    resolve_clear_rect.baseArrayLayer = 0;
    resolve_clear_rect.layerCount = 1;
  }

  // Do host depth storing for the depth destination (assuming there can be only
  // one depth destination) where depth destination == host depth source.
  bool host_depth_store_set_up = false;
  for (uint32_t i = 0; i < render_target_count; ++i) {
    RenderTarget* dest_rt = render_targets[i];
    if (!dest_rt) {
      continue;
    }
    auto& dest_vulkan_rt = *static_cast<VulkanRenderTarget*>(dest_rt);
    RenderTargetKey dest_rt_key = dest_vulkan_rt.key();
    if (!dest_rt_key.is_depth) {
      continue;
    }
    const std::vector<Transfer>& depth_transfers = render_target_transfers[i];
    for (const Transfer& transfer : depth_transfers) {
      if (transfer.host_depth_source != dest_rt ||
          transfer.source_contents.IsCleared()) {
        continue;
      }
      assert_false(dest_rt_key.scale_native);
      if (!host_depth_store_set_up) {
        // Pipeline.
        command_processor_.BindExternalComputePipeline(
            host_depth_store_pipelines_[size_t(dest_rt_key.msaa_samples)]);
        // Descriptor set bindings.
        VkDescriptorSet host_depth_store_descriptor_sets[] = {
            edram_storage_buffer_descriptor_set_,
            dest_vulkan_rt.GetDescriptorSetTransferSource(),
        };
        command_buffer.CmdVkBindDescriptorSets(
            VK_PIPELINE_BIND_POINT_COMPUTE, host_depth_store_pipeline_layout_,
            0, uint32_t(xe::countof(host_depth_store_descriptor_sets)),
            host_depth_store_descriptor_sets, 0, nullptr);
        // Render target constant.
        HostDepthStoreRenderTargetConstant
            host_depth_store_render_target_constant =
                GetHostDepthStoreRenderTargetConstant(
                    dest_rt_key.pitch_tiles_at_32bpp,
                    msaa_2x_attachments_supported_);
        command_buffer.CmdVkPushConstants(
            host_depth_store_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
            uint32_t(offsetof(HostDepthStoreConstants, render_target)),
            sizeof(host_depth_store_render_target_constant),
            &host_depth_store_render_target_constant);
        // Barriers - don't need to try to combine them with the rest of
        // render target transfer barriers now - if this happens, after host
        // depth storing, SHADER_READ -> DEPTH_STENCIL_ATTACHMENT_WRITE will be
        // done anyway even in the best case, so it's not possible to have all
        // the barriers in one place here.
        UseEdramBuffer(EdramBufferUsage::kComputeWrite);
        // Always transitioning both depth and stencil, not storing separate
        // usage flags for depth and stencil.
        TransitionRenderTarget(dest_vulkan_rt,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_ACCESS_SHADER_READ_BIT,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        host_depth_store_set_up = true;
      }
      Transfer::Rectangle
          transfer_rectangles[Transfer::kMaxRectanglesWithCutout];
      uint32_t transfer_rectangle_count =
          transfer.GetRectangles(dest_rt_key, edram_tile_count(),
                                 transfer_rectangles, resolve_clear_rectangle);
      assert_not_zero(transfer_rectangle_count);
      HostDepthStoreRectangleConstant host_depth_store_rectangle_constant;
      for (uint32_t j = 0; j < transfer_rectangle_count; ++j) {
        uint32_t group_count_x, group_count_y;
        GetHostDepthStoreRectangleInfo(
            transfer_rectangles[j], dest_rt_key.msaa_samples,
            host_depth_store_rectangle_constant, group_count_x, group_count_y);
        command_buffer.CmdVkPushConstants(
            host_depth_store_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
            uint32_t(offsetof(HostDepthStoreConstants, rectangle)),
            sizeof(host_depth_store_rectangle_constant),
            &host_depth_store_rectangle_constant);
        command_processor_.SubmitBarriers(true);
        command_buffer.CmdVkDispatch(group_count_x, group_count_y, 1);
      }
    }
    break;
  }

  constexpr VkPipelineStageFlags kSourceStageMask =
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
  constexpr VkAccessFlags kSourceAccessMask = VK_ACCESS_SHADER_READ_BIT;
  constexpr VkImageLayout kSourceLayout =
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  // Try to insert as many barriers as possible in one place, hoping that in the
  // best case (no cross-copying between current render targets), barriers will
  // need to be only inserted here, not between transfers. In case of
  // cross-copying, if the destination use is going to happen before the source
  // use, choose the destination state, otherwise the source state - to match
  // the order in which transfers will actually happen (otherwise there will be
  // just a useless switch back and forth).
  for (uint32_t i = 0; i < render_target_count; ++i) {
    RenderTarget* dest_rt = render_targets[i];
    if (!dest_rt) {
      continue;
    }
    const std::vector<Transfer>& dest_transfers = render_target_transfers[i];
    if (!resolve_clear_needed && dest_transfers.empty()) {
      continue;
    }
    // Transition the destination, only if not going to be used as a source
    // earlier.
    bool dest_used_previously_as_source = false;
    for (uint32_t j = 0; j < i; ++j) {
      for (const Transfer& previous_transfer : render_target_transfers[j]) {
        if (!previous_transfer.source_contents.IsCleared() &&
            (previous_transfer.source == dest_rt ||
             previous_transfer.host_depth_source == dest_rt)) {
          dest_used_previously_as_source = true;
          break;
        }
      }
    }
    if (!dest_used_previously_as_source &&
        std::none_of(dest_transfers.cbegin(), dest_transfers.cend(),
                     [&](const Transfer& transfer) {
                       return is_copied(dest_rt, transfer);
                     })) {
      auto& dest_vulkan_rt = *static_cast<VulkanRenderTarget*>(dest_rt);
      VkPipelineStageFlags dest_dst_stage_mask;
      VkAccessFlags dest_dst_access_mask;
      VkImageLayout dest_new_layout;
      dest_vulkan_rt.GetDrawUsage(&dest_dst_stage_mask, &dest_dst_access_mask,
                                  &dest_new_layout);
      TransitionRenderTarget(dest_vulkan_rt, dest_dst_stage_mask,
                             dest_dst_access_mask, dest_new_layout);
    }
    // Transition the sources, only if not going to be used as destinations
    // earlier.
    for (const Transfer& transfer : dest_transfers) {
      if (transfer.source_contents.IsCleared() ||
          is_copied(dest_rt, transfer)) {
        continue;
      }
      bool source_previously_used_as_dest = false;
      bool host_depth_source_previously_used_as_dest = false;
      for (uint32_t j = 0; j < i; ++j) {
        if (render_target_transfers[j].empty()) {
          continue;
        }
        const RenderTarget* previous_rt = render_targets[j];
        if (transfer.source == previous_rt) {
          source_previously_used_as_dest = true;
        }
        if (transfer.host_depth_source == previous_rt) {
          host_depth_source_previously_used_as_dest = true;
        }
      }
      if (!source_previously_used_as_dest) {
        auto& source_vulkan_rt =
            *static_cast<VulkanRenderTarget*>(transfer.source);
        TransitionRenderTarget(source_vulkan_rt, kSourceStageMask,
                               kSourceAccessMask, kSourceLayout);
      }
      // transfer.host_depth_source == dest_rt means the EDRAM buffer will be
      // used instead, no need to transition.
      if (transfer.host_depth_source && transfer.host_depth_source != dest_rt &&
          !host_depth_source_previously_used_as_dest) {
        auto& host_depth_source_vulkan_rt =
            *static_cast<VulkanRenderTarget*>(transfer.host_depth_source);
        TransitionRenderTarget(host_depth_source_vulkan_rt, kSourceStageMask,
                               kSourceAccessMask, kSourceLayout);
      }
    }
  }
  if (host_depth_store_set_up) {
    // Will be reading copied host depth from the EDRAM buffer.
    UseEdramBuffer(EdramBufferUsage::kFragmentRead);
  }

  // Perform the transfers and clears.

  EdramTransferPipelineLayoutIndex last_transfer_pipeline_layout_index =
      EdramTransferPipelineLayoutIndex::kCount;
  uint32_t transfer_descriptor_sets_bound = 0;
  uint32_t transfer_push_constants_set = 0;
  VkDescriptorSet last_descriptor_set_host_depth_stencil_textures =
      VK_NULL_HANDLE;
  VkDescriptorSet last_descriptor_set_depth_stencil_textures = VK_NULL_HANDLE;
  VkDescriptorSet last_descriptor_set_color_texture = VK_NULL_HANDLE;
  EdramTransferAddressConstant last_host_depth_address_constant;
  EdramTransferAddressConstant last_address_constant;

  for (uint32_t i = 0; i < render_target_count; ++i) {
    RenderTarget* dest_rt = render_targets[i];
    if (!dest_rt) {
      continue;
    }

    const std::vector<Transfer>& current_transfers = render_target_transfers[i];
    if (current_transfers.empty() && !resolve_clear_needed) {
      continue;
    }

    auto& dest_vulkan_rt = *static_cast<VulkanRenderTarget*>(dest_rt);
    RenderTargetKey dest_rt_key = dest_vulkan_rt.key();

    CopyDepthImages(dest_vulkan_rt, current_transfers, resolve_clear_rectangle);
    if (!resolve_clear_needed &&
        std::all_of(current_transfers.cbegin(), current_transfers.cend(),
                    [&](const Transfer& transfer) {
                      return is_copied(dest_rt, transfer);
                    })) {
      continue;
    }

    // Late barriers in case there was cross-copying that prevented merging of
    // barriers.
    {
      VkPipelineStageFlags dest_dst_stage_mask;
      VkAccessFlags dest_dst_access_mask;
      VkImageLayout dest_new_layout;
      dest_vulkan_rt.GetDrawUsage(&dest_dst_stage_mask, &dest_dst_access_mask,
                                  &dest_new_layout);
      TransitionRenderTarget(dest_vulkan_rt, dest_dst_stage_mask,
                             dest_dst_access_mask, dest_new_layout);
    }

    // Get the objects needed for transfers to the destination.
    // TODO(Triang3l): Reuse the guest render pass for transfers where possible
    // (if the Vulkan format used for drawing is also usable for transfers - for
    // instance, R8G8B8A8_UNORM can be used for both, so the guest pass can be
    // reused, but R16G16B16A16_SFLOAT render targets use R16G16B16A16_UINT for
    // transfers, so the transfer pass has to be separate) to avoid stores and
    // loads on tile-based devices to make this actually applicable. Also
    // overall perform all non-cross-copying transfers for the current
    // framebuffer configuration in a single pass, to load / store only once.
    RenderPassKey transfer_render_pass_key;
    transfer_render_pass_key.msaa_samples = dest_rt_key.msaa_samples;
    if (dest_rt_key.is_depth) {
      transfer_render_pass_key.depth_and_color_used = 0b1;
      transfer_render_pass_key.depth_format = dest_rt_key.GetDepthFormat();
    } else {
      transfer_render_pass_key.depth_and_color_used = 0b1 << 1;
      transfer_render_pass_key.color_0_view_format =
          dest_rt_key.GetColorFormat();
      transfer_render_pass_key.color_rts_use_transfer_formats = 1;
    }
    VkRenderPass transfer_render_pass =
        GetHostRenderTargetsRenderPass(transfer_render_pass_key);
    if (transfer_render_pass == VK_NULL_HANDLE) {
      success = false;
      continue;
    }
    const RenderTarget*
        transfer_framebuffer_render_targets[1 + xenos::kMaxColorRenderTargets] =
            {};
    transfer_framebuffer_render_targets[dest_rt_key.is_depth ? 0 : 1] = dest_rt;
    const Framebuffer* transfer_framebuffer = GetHostRenderTargetsFramebuffer(
        transfer_render_pass_key, dest_rt_key.pitch_tiles_at_32bpp,
        transfer_framebuffer_render_targets);
    if (!transfer_framebuffer) {
      success = false;
      continue;
    }
    // Don't enter the render pass immediately - may still insert source
    // barriers later.

    // Get the view for dynamic rendering (used for both transfers and clears).
    VkImageView transfer_dest_view = dest_rt_key.is_depth
                                         ? dest_vulkan_rt.view_depth_stencil()
                                         : dest_vulkan_rt.view_color_transfer();

    if (!current_transfers.empty()) {
      // Gather shader keys and sort to reduce pipeline state and binding
      // switches.
      bool need_stencil_bit_draws =
          dest_rt_key.is_depth &&
          !vulkan_device->extensions().ext_EXT_shader_stencil_export;
      // Writing the stencil to a color image and copying it from there rather
      // than drawing it bit by bit.
      bool copy_stencil_values =
          CanCopyStencilValues(dest_rt_key) &&
          std::any_of(
              current_transfers.cbegin(), current_transfers.cend(),
              [&](const Transfer& transfer) {
                return !transfer.source_contents.IsCleared() &&
                       !transfer.source_contents.HasStencilClearValue() &&
                       !is_copied(dest_rt, transfer);
              }) &&
          EnsureStencilValueImage(dest_vulkan_rt);
      current_transfer_invocations_.clear();
      current_transfer_invocations_.reserve(
          current_transfers.size() << uint32_t(need_stencil_bit_draws));
      uint32_t rt_sort_index = 0;
      EdramTransferShaderKey new_transfer_shader_key;
      new_transfer_shader_key.dest_msaa_samples = dest_rt_key.msaa_samples;
      new_transfer_shader_key.dest_resource_format =
          dest_rt_key.resource_format;
      new_transfer_shader_key.dest_scale_native = dest_rt_key.scale_native;
      for (uint32_t j = 0; j <= uint32_t(need_stencil_bit_draws); ++j) {
        // j == 0 - color or depth.
        // j == 1 - stencil bits or values.
        // Stencil bit writing always requires a different pipeline layout,
        // handle these separately. Stencil never has a host depth source.
        // Clear previously set sort indices.
        for (const Transfer& transfer : current_transfers) {
          auto host_depth_source_vulkan_rt =
              static_cast<VulkanRenderTarget*>(transfer.host_depth_source);
          if (host_depth_source_vulkan_rt) {
            host_depth_source_vulkan_rt->SetTemporarySortIndex(UINT32_MAX);
          }
          assert_not_null(transfer.source);
          auto& source_vulkan_rt =
              *static_cast<VulkanRenderTarget*>(transfer.source);
          source_vulkan_rt.SetTemporarySortIndex(UINT32_MAX);
        }
        for (const Transfer& transfer : current_transfers) {
          if (transfer.source_contents.IsCleared() ||
              (j && transfer.source_contents.HasStencilClearValue()) ||
              is_copied(dest_rt, transfer)) {
            // The clear alone sets the contents or the stencil.
            continue;
          }
          assert_not_null(transfer.source);
          auto& source_vulkan_rt =
              *static_cast<VulkanRenderTarget*>(transfer.source);
          VulkanRenderTarget* host_depth_source_vulkan_rt =
              j ? nullptr
                : static_cast<VulkanRenderTarget*>(transfer.host_depth_source);
          if (host_depth_source_vulkan_rt &&
              host_depth_source_vulkan_rt->temporary_sort_index() ==
                  UINT32_MAX) {
            host_depth_source_vulkan_rt->SetTemporarySortIndex(rt_sort_index++);
          }
          if (source_vulkan_rt.temporary_sort_index() == UINT32_MAX) {
            source_vulkan_rt.SetTemporarySortIndex(rt_sort_index++);
          }
          RenderTargetKey source_rt_key = source_vulkan_rt.key();
          new_transfer_shader_key.source_msaa_samples =
              source_rt_key.msaa_samples;
          new_transfer_shader_key.source_resource_format =
              source_rt_key.resource_format;
          new_transfer_shader_key.strip_x_pixels_div_8 =
              transfer.strip.x_pixels >> 3;
          new_transfer_shader_key.is_strip_in_dest =
              transfer.strip.x_pixels && transfer.strip.is_in_dest;
          new_transfer_shader_key.source_scale_native =
              source_rt_key.scale_native;
          assert_true(!host_depth_source_vulkan_rt ||
                      host_depth_source_vulkan_rt->key().scale_native ==
                          dest_rt_key.scale_native);
          bool host_depth_source_is_copy =
              host_depth_source_vulkan_rt == &dest_vulkan_rt;
          // The host depth copy buffer has only raw samples.
          new_transfer_shader_key.host_depth_source_msaa_samples =
              (host_depth_source_vulkan_rt && !host_depth_source_is_copy)
                  ? host_depth_source_vulkan_rt->key().msaa_samples
                  : xenos::MsaaSamples::k1X;
          if (j && copy_stencil_values) {
            new_transfer_shader_key.mode =
                source_rt_key.is_depth
                    ? EdramTransferMode::kDepthToStencilValue
                    : EdramTransferMode::kColorToStencilValue;
          } else if (j) {
            new_transfer_shader_key.mode =
                source_rt_key.is_depth ? EdramTransferMode::kDepthToStencilBit
                                       : EdramTransferMode::kColorToStencilBit;
          } else {
            if (dest_rt_key.is_depth) {
              if (host_depth_source_vulkan_rt) {
                if (host_depth_source_is_copy) {
                  new_transfer_shader_key.mode =
                      source_rt_key.is_depth
                          ? EdramTransferMode::kDepthAndHostDepthCopyToDepth
                          : EdramTransferMode::kColorAndHostDepthCopyToDepth;
                } else {
                  new_transfer_shader_key.mode =
                      source_rt_key.is_depth
                          ? EdramTransferMode::kDepthAndHostDepthToDepth
                          : EdramTransferMode::kColorAndHostDepthToDepth;
                }
              } else {
                new_transfer_shader_key.mode =
                    source_rt_key.is_depth ? EdramTransferMode::kDepthToDepth
                                           : EdramTransferMode::kColorToDepth;
              }
            } else {
              new_transfer_shader_key.mode =
                  source_rt_key.is_depth ? EdramTransferMode::kDepthToColor
                                         : EdramTransferMode::kColorToColor;
            }
          }
          current_transfer_invocations_.emplace_back(transfer,
                                                     new_transfer_shader_key);
          if (j) {
            current_transfer_invocations_.back().transfer.host_depth_source =
                nullptr;
          }
        }
      }
      std::sort(current_transfer_invocations_.begin(),
                current_transfer_invocations_.end());

      for (auto it = current_transfer_invocations_.cbegin();
           it != current_transfer_invocations_.cend(); ++it) {
        assert_not_null(it->transfer.source);
        auto& source_vulkan_rt =
            *static_cast<VulkanRenderTarget*>(it->transfer.source);
        TransitionRenderTarget(source_vulkan_rt, kSourceStageMask,
                               kSourceAccessMask, kSourceLayout);
        auto host_depth_source_vulkan_rt =
            static_cast<VulkanRenderTarget*>(it->transfer.host_depth_source);
        if (host_depth_source_vulkan_rt) {
          EdramTransferShaderKey transfer_shader_key = it->shader_key;
          if (transfer_shader_key.mode ==
                  EdramTransferMode::kDepthAndHostDepthCopyToDepth ||
              transfer_shader_key.mode ==
                  EdramTransferMode::kColorAndHostDepthCopyToDepth) {
            // Reading copied host depth from the EDRAM buffer.
            UseEdramBuffer(EdramBufferUsage::kFragmentRead);
          } else {
            // Reading host depth from the texture.
            TransitionRenderTarget(*host_depth_source_vulkan_rt,
                                   kSourceStageMask, kSourceAccessMask,
                                   kSourceLayout);
          }
        }
      }

      // Perform the transfers for the render target.

      auto begin_dest_pass = [&]() {
        command_processor_.SubmitBarriersAndEnterRenderTargetCacheRenderPass(
            transfer_render_pass, transfer_framebuffer, transfer_dest_view,
            dest_rt_key.is_depth);

        // Transfers from cleared EDRAM are clears to the same value. Stencil
        // bit draws need the stencil cleared to 0 first, which the cleared
        // stencil of the source replaces. One clear per value.
        auto get_transfer_clear = [&](const Transfer& transfer) -> uint64_t {
          const EdramContents& contents = transfer.source_contents;
          if (is_copied(dest_rt, transfer)) {
            return UINT64_MAX;
          }
          if (contents.IsCleared()) {
            return (uint64_t(1) << 32) | contents.value;
          }
          if (need_stencil_bit_draws) {
            if (contents.HasStencilClearValue()) {
              return contents.GetStencilClearValue();
            }
            // The stencil is already there if it has been copied.
            return copy_stencil_values ? uint64_t(1) << 33 : 0;
          }
          return UINT64_MAX;
        };
        for (auto it = current_transfers.cbegin();
             it != current_transfers.cend(); ++it) {
          uint64_t clear = get_transfer_clear(*it);
          if (clear == UINT64_MAX ||
              std::any_of(current_transfers.cbegin(), it,
                          [&](const Transfer& previous_transfer) {
                            return get_transfer_clear(previous_transfer) ==
                                   clear;
                          })) {
            continue;
          }
          uint32_t clear_rectangle_count = 0;
          for (auto it_value = it; it_value != current_transfers.cend();
               ++it_value) {
            if (get_transfer_clear(*it_value) == clear) {
              clear_rectangle_count +=
                  it_value->GetRectangles(dest_rt_key, edram_tile_count(),
                                          nullptr, resolve_clear_rectangle);
            }
          }
          assert_not_zero(clear_rectangle_count);
          VkClearAttachment* clear_attachment;
          VkClearRect* clear_rect_write_ptr;
          command_buffer.CmdClearAttachmentsEmplace(
              1, clear_attachment, clear_rectangle_count, clear_rect_write_ptr);
          if (clear == uint64_t(1) << 33) {
            clear_attachment->aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            clear_attachment->colorAttachment = 0;
            clear_attachment->clearValue.depthStencil.depth = 0.0f;
            clear_attachment->clearValue.depthStencil.stencil = 0;
          } else if (clear >> 32) {
            uint32_t clear_value = uint32_t(clear);
            *clear_attachment = GetClearAttachment(
                dest_rt_key, clear_value | (uint64_t(clear_value) << 32));
          } else {
            // The transfer overwrites the depth, but if it isn't cleared first,
            // NVIDIA may stop rejecting hidden pixels early in later draws.
            clear_attachment->aspectMask =
                VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            clear_attachment->colorAttachment = 0;
            clear_attachment->clearValue.depthStencil.depth = 0.0f;
            clear_attachment->clearValue.depthStencil.stencil = uint32_t(clear);
          }
          for (auto it_value = it; it_value != current_transfers.cend();
               ++it_value) {
            if (get_transfer_clear(*it_value) != clear) {
              continue;
            }
            Transfer::Rectangle
                clear_rectangles[Transfer::kMaxRectanglesWithCutout];
            uint32_t transfer_clear_rectangle_count = it_value->GetRectangles(
                dest_rt_key, edram_tile_count(), clear_rectangles,
                resolve_clear_rectangle);
            for (uint32_t j = 0; j < transfer_clear_rectangle_count; ++j) {
              const Transfer::Rectangle& clear_rectangle = clear_rectangles[j];
              clear_rect_write_ptr->rect.offset.x =
                  int32_t(clear_rectangle.x_pixels * GetKeyScaleX(dest_rt_key));
              clear_rect_write_ptr->rect.offset.y =
                  int32_t(clear_rectangle.y_pixels * GetKeyScaleY(dest_rt_key));
              clear_rect_write_ptr->rect.extent.width =
                  clear_rectangle.width_pixels * GetKeyScaleX(dest_rt_key);
              clear_rect_write_ptr->rect.extent.height =
                  clear_rectangle.height_pixels * GetKeyScaleY(dest_rt_key);
              clear_rect_write_ptr->baseArrayLayer = 0;
              clear_rect_write_ptr->layerCount = 1;
              ++clear_rect_write_ptr;
            }
          }
        }
      };
      if (copy_stencil_values) {
        // Nothing is needed from the previous copy.
        command_processor_.PushImageMemoryBarrier(
            dest_vulkan_rt.stencil_value().image,
            ui::vulkan::util::InitializeSubresourceRange(
                VK_IMAGE_ASPECT_COLOR_BIT),
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VulkanRenderTarget::kColorDrawStageMask, 0,
            VulkanRenderTarget::kColorDrawAccessMask, VK_IMAGE_LAYOUT_UNDEFINED,
            VulkanRenderTarget::kColorDrawLayout);
        command_processor_.SubmitBarriersAndEnterRenderTargetCacheRenderPass(
            VK_NULL_HANDLE, &dest_vulkan_rt.stencil_value().framebuffer,
            dest_vulkan_rt.stencil_value().view, false);
      } else {
        begin_dest_pass();
      }

      // Prefer power of two viewports for exact division by simply biasing the
      // exponent.
      VkViewport transfer_viewport;
      transfer_viewport.x = 0.0f;
      transfer_viewport.y = 0.0f;
      transfer_viewport.width =
          float(std::min(xe::next_pow2(transfer_framebuffer->host_extent.width),
                         vulkan_device->properties().maxViewportDimensions[0]));
      transfer_viewport.height = float(
          std::min(xe::next_pow2(transfer_framebuffer->host_extent.height),
                   vulkan_device->properties().maxViewportDimensions[1]));
      transfer_viewport.minDepth = 0.0f;
      transfer_viewport.maxDepth = 1.0f;
      command_processor_.SetViewport(transfer_viewport);
      // GetRectangles returns guest pixels - scale to the destination's host
      // pixels.
      float pixels_to_ndc_x =
          2.0f / transfer_viewport.width * GetKeyScaleX(dest_rt_key);
      float pixels_to_ndc_y =
          2.0f / transfer_viewport.height * GetKeyScaleY(dest_rt_key);
      VkRect2D transfer_scissor;
      transfer_scissor.offset.x = 0;
      transfer_scissor.offset.y = 0;
      transfer_scissor.extent = transfer_framebuffer->host_extent;
      command_processor_.SetScissor(transfer_scissor);

      bool is_drawing_stencil_values = copy_stencil_values;
      for (auto it = current_transfer_invocations_.cbegin();
           it != current_transfer_invocations_.cend(); ++it) {
        if (is_drawing_stencil_values &&
            kEdramTransferModes[size_t(it->shader_key.mode)].output !=
                EdramTransferOutput::kStencilValue) {
          is_drawing_stencil_values = false;
          CopyStencilValues(dest_vulkan_rt, resolve_clear_rectangle);
          VkPipelineStageFlags dest_dst_stage_mask;
          VkAccessFlags dest_dst_access_mask;
          VkImageLayout dest_new_layout;
          dest_vulkan_rt.GetDrawUsage(&dest_dst_stage_mask,
                                      &dest_dst_access_mask, &dest_new_layout);
          TransitionRenderTarget(dest_vulkan_rt, dest_dst_stage_mask,
                                 dest_dst_access_mask, dest_new_layout);
          begin_dest_pass();
        }
        const TransferInvocation& transfer_invocation_first = *it;
        // Will be merging transfers from the same source into one mesh.
        auto it_merged_first = it, it_merged_last = it;
        uint32_t transfer_rectangle_count =
            transfer_invocation_first.transfer.GetRectangles(
                dest_rt_key, edram_tile_count(), nullptr,
                resolve_clear_rectangle);
        for (auto it_merge = std::next(it_merged_first);
             it_merge != current_transfer_invocations_.cend(); ++it_merge) {
          if (!transfer_invocation_first.CanBeMergedIntoOneDraw(*it_merge)) {
            break;
          }
          transfer_rectangle_count += it_merge->transfer.GetRectangles(
              dest_rt_key, edram_tile_count(), nullptr,
              resolve_clear_rectangle);
          it_merged_last = it_merge;
        }
        assert_not_zero(transfer_rectangle_count);
        // Skip the merged transfers in the subsequent iterations.
        it = it_merged_last;

        assert_not_null(it->transfer.source);
        auto& source_vulkan_rt =
            *static_cast<VulkanRenderTarget*>(it->transfer.source);
        auto host_depth_source_vulkan_rt =
            static_cast<VulkanRenderTarget*>(it->transfer.host_depth_source);
        EdramTransferShaderKey transfer_shader_key = it->shader_key;
        const EdramTransferModeInfo& transfer_mode_info =
            kEdramTransferModes[size_t(transfer_shader_key.mode)];
        EdramTransferPipelineLayoutIndex transfer_pipeline_layout_index =
            transfer_mode_info.pipeline_layout;
        const EdramTransferPipelineLayoutInfo& transfer_pipeline_layout_info =
            kEdramTransferPipelineLayoutInfos[size_t(
                transfer_pipeline_layout_index)];
        uint32_t transfer_sample_pipeline_count =
            vulkan_device->properties().sampleRateShading
                ? 1
                : uint32_t(1) << uint32_t(dest_rt_key.msaa_samples);
        bool transfer_is_stencil_bit =
            (transfer_pipeline_layout_info.used_push_constant_dwords &
             kEdramTransferUsedPushConstantDwordStencilMaskBit) != 0;

        uint32_t transfer_vertex_count = 6 * transfer_rectangle_count;
        VkBuffer transfer_vertex_buffer;
        VkDeviceSize transfer_vertex_buffer_offset;
        float* transfer_rectangle_write_ptr =
            reinterpret_cast<float*>(transfer_vertex_buffer_pool_->Request(
                current_submission, sizeof(float) * 2 * transfer_vertex_count,
                sizeof(float), transfer_vertex_buffer,
                transfer_vertex_buffer_offset));
        if (!transfer_rectangle_write_ptr) {
          success = false;
          continue;
        }
        for (auto it_merged = it_merged_first; it_merged <= it_merged_last;
             ++it_merged) {
          Transfer::Rectangle transfer_invocation_rectangles
              [Transfer::kMaxRectanglesWithCutout];
          uint32_t transfer_invocation_rectangle_count =
              it_merged->transfer.GetRectangles(dest_rt_key, edram_tile_count(),
                                                transfer_invocation_rectangles,
                                                resolve_clear_rectangle);
          assert_not_zero(transfer_invocation_rectangle_count);
          for (uint32_t j = 0; j < transfer_invocation_rectangle_count; ++j) {
            const Transfer::Rectangle& transfer_rectangle =
                transfer_invocation_rectangles[j];
            float transfer_rectangle_x0 =
                -1.0f + transfer_rectangle.x_pixels * pixels_to_ndc_x;
            float transfer_rectangle_y0 =
                -1.0f + transfer_rectangle.y_pixels * pixels_to_ndc_y;
            float transfer_rectangle_x1 =
                transfer_rectangle_x0 +
                transfer_rectangle.width_pixels * pixels_to_ndc_x;
            float transfer_rectangle_y1 =
                transfer_rectangle_y0 +
                transfer_rectangle.height_pixels * pixels_to_ndc_y;
            // O-*
            // |/
            // *
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_x0;
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_y0;
            // *-*
            // |/
            // O
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_x0;
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_y1;
            // *-O
            // |/
            // *
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_x1;
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_y0;
            //   O
            //  /|
            // *-*
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_x1;
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_y0;
            //   *
            //  /|
            // O-*
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_x0;
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_y1;
            //   *
            //  /|
            // *-O
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_x1;
            *(transfer_rectangle_write_ptr++) = transfer_rectangle_y1;
          }
        }
        command_buffer.CmdVkBindVertexBuffers(0, 1, &transfer_vertex_buffer,
                                              &transfer_vertex_buffer_offset);

        const VkPipeline* transfer_pipelines = GetTransferPipelines(
            TransferPipelineKey(transfer_render_pass_key, transfer_shader_key));
        if (!transfer_pipelines) {
          success = false;
          continue;
        }
        command_processor_.BindExternalGraphicsPipeline(transfer_pipelines[0]);
        if (last_transfer_pipeline_layout_index !=
            transfer_pipeline_layout_index) {
          last_transfer_pipeline_layout_index = transfer_pipeline_layout_index;
          transfer_descriptor_sets_bound = 0;
          transfer_push_constants_set = 0;
        }

        // Invalidate outdated bindings.
        if (transfer_pipeline_layout_info.used_descriptor_sets &
            kEdramTransferUsedDescriptorSetHostDepthStencilTexturesBit) {
          assert_not_null(host_depth_source_vulkan_rt);
          VkDescriptorSet descriptor_set_host_depth_stencil_textures =
              host_depth_source_vulkan_rt->GetDescriptorSetTransferSource();
          if (last_descriptor_set_host_depth_stencil_textures !=
              descriptor_set_host_depth_stencil_textures) {
            last_descriptor_set_host_depth_stencil_textures =
                descriptor_set_host_depth_stencil_textures;
            transfer_descriptor_sets_bound &=
                ~kEdramTransferUsedDescriptorSetHostDepthStencilTexturesBit;
          }
        }
        if (transfer_pipeline_layout_info.used_descriptor_sets &
            kEdramTransferUsedDescriptorSetDepthStencilTexturesBit) {
          VkDescriptorSet descriptor_set_depth_stencil_textures =
              source_vulkan_rt.GetDescriptorSetTransferSource();
          if (last_descriptor_set_depth_stencil_textures !=
              descriptor_set_depth_stencil_textures) {
            last_descriptor_set_depth_stencil_textures =
                descriptor_set_depth_stencil_textures;
            transfer_descriptor_sets_bound &=
                ~kEdramTransferUsedDescriptorSetDepthStencilTexturesBit;
          }
        }
        if (transfer_pipeline_layout_info.used_descriptor_sets &
            kEdramTransferUsedDescriptorSetColorTextureBit) {
          VkDescriptorSet descriptor_set_color_texture =
              source_vulkan_rt.GetDescriptorSetTransferSource();
          if (last_descriptor_set_color_texture !=
              descriptor_set_color_texture) {
            last_descriptor_set_color_texture = descriptor_set_color_texture;
            transfer_descriptor_sets_bound &=
                ~kEdramTransferUsedDescriptorSetColorTextureBit;
          }
        }
        if (transfer_pipeline_layout_info.used_push_constant_dwords &
            kEdramTransferUsedPushConstantDwordHostDepthAddressBit) {
          assert_not_null(host_depth_source_vulkan_rt);
          RenderTargetKey host_depth_source_rt_key =
              host_depth_source_vulkan_rt->key();
          EdramTransferAddressConstant host_depth_address_constant;
          host_depth_address_constant.dest_pitch =
              it->transfer.GetPitchTiles(dest_rt_key, true);
          host_depth_address_constant.source_pitch =
              host_depth_source_rt_key.GetPitchTiles();
          host_depth_address_constant.source_to_dest =
              (uint32_t(dest_rt_key.base_tiles) -
               uint32_t(host_depth_source_rt_key.base_tiles) -
               it->transfer.host_depth_offset_tiles) &
              (edram_tile_count() - 1);
          host_depth_address_constant.source_next_period =
              host_depth_source_rt_key.next_period |
              uint32_t(it->transfer.is_host_depth_next_period);
          if (last_host_depth_address_constant != host_depth_address_constant) {
            last_host_depth_address_constant = host_depth_address_constant;
            transfer_push_constants_set &=
                ~kEdramTransferUsedPushConstantDwordHostDepthAddressBit;
          }
        }
        if (transfer_pipeline_layout_info.used_push_constant_dwords &
            kEdramTransferUsedPushConstantDwordAddressBit) {
          RenderTargetKey source_rt_key = source_vulkan_rt.key();
          EdramTransferAddressConstant address_constant;
          address_constant.dest_pitch =
              it->transfer.GetPitchTiles(dest_rt_key, true);
          address_constant.source_pitch =
              it->transfer.GetPitchTiles(source_rt_key, false);
          address_constant.source_to_dest =
              (uint32_t(dest_rt_key.base_tiles) -
               uint32_t(source_rt_key.base_tiles) -
               it->transfer.source_offset_tiles) &
              (edram_tile_count() - 1);
          address_constant.source_next_period =
              source_rt_key.next_period |
              uint32_t(it->transfer.is_source_next_period);
          if (last_address_constant != address_constant) {
            last_address_constant = address_constant;
            transfer_push_constants_set &=
                ~kEdramTransferUsedPushConstantDwordAddressBit;
          }
        }

        // Apply the new bindings.
        // TODO(Triang3l): Merge binding updates into spans.
        VkPipelineLayout transfer_pipeline_layout =
            transfer_pipeline_layouts_[size_t(transfer_pipeline_layout_index)];
        uint32_t transfer_descriptor_sets_unbound =
            transfer_pipeline_layout_info.used_descriptor_sets &
            ~transfer_descriptor_sets_bound;
        if (transfer_descriptor_sets_unbound &
            kEdramTransferUsedDescriptorSetHostDepthBufferBit) {
          command_buffer.CmdVkBindDescriptorSets(
              VK_PIPELINE_BIND_POINT_GRAPHICS, transfer_pipeline_layout,
              xe::bit_count(
                  transfer_pipeline_layout_info.used_descriptor_sets &
                  (kEdramTransferUsedDescriptorSetHostDepthBufferBit - 1)),
              1, &edram_storage_buffer_descriptor_set_, 0, nullptr);
          transfer_descriptor_sets_bound |=
              kEdramTransferUsedDescriptorSetHostDepthBufferBit;
        }
        if (transfer_descriptor_sets_unbound &
            kEdramTransferUsedDescriptorSetHostDepthStencilTexturesBit) {
          command_buffer.CmdVkBindDescriptorSets(
              VK_PIPELINE_BIND_POINT_GRAPHICS, transfer_pipeline_layout,
              xe::bit_count(
                  transfer_pipeline_layout_info.used_descriptor_sets &
                  (kEdramTransferUsedDescriptorSetHostDepthStencilTexturesBit -
                   1)),
              1, &last_descriptor_set_host_depth_stencil_textures, 0, nullptr);
          transfer_descriptor_sets_bound |=
              kEdramTransferUsedDescriptorSetHostDepthStencilTexturesBit;
        }
        if (transfer_descriptor_sets_unbound &
            kEdramTransferUsedDescriptorSetDepthStencilTexturesBit) {
          command_buffer.CmdVkBindDescriptorSets(
              VK_PIPELINE_BIND_POINT_GRAPHICS, transfer_pipeline_layout,
              xe::bit_count(
                  transfer_pipeline_layout_info.used_descriptor_sets &
                  (kEdramTransferUsedDescriptorSetDepthStencilTexturesBit - 1)),
              1, &last_descriptor_set_depth_stencil_textures, 0, nullptr);
          transfer_descriptor_sets_bound |=
              kEdramTransferUsedDescriptorSetDepthStencilTexturesBit;
        }
        if (transfer_descriptor_sets_unbound &
            kEdramTransferUsedDescriptorSetColorTextureBit) {
          command_buffer.CmdVkBindDescriptorSets(
              VK_PIPELINE_BIND_POINT_GRAPHICS, transfer_pipeline_layout,
              xe::bit_count(
                  transfer_pipeline_layout_info.used_descriptor_sets &
                  (kEdramTransferUsedDescriptorSetColorTextureBit - 1)),
              1, &last_descriptor_set_color_texture, 0, nullptr);
          transfer_descriptor_sets_bound |=
              kEdramTransferUsedDescriptorSetColorTextureBit;
        }
        uint32_t transfer_push_constants_unset =
            transfer_pipeline_layout_info.used_push_constant_dwords &
            ~transfer_push_constants_set;
        if (transfer_push_constants_unset &
            kEdramTransferUsedPushConstantDwordHostDepthAddressBit) {
          command_buffer.CmdVkPushConstants(
              transfer_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
              sizeof(uint32_t) *
                  xe::bit_count(
                      transfer_pipeline_layout_info.used_push_constant_dwords &
                      (kEdramTransferUsedPushConstantDwordHostDepthAddressBit -
                       1)),
              sizeof(uint32_t), &last_host_depth_address_constant);
          transfer_push_constants_set |=
              kEdramTransferUsedPushConstantDwordHostDepthAddressBit;
        }
        if (transfer_push_constants_unset &
            kEdramTransferUsedPushConstantDwordAddressBit) {
          command_buffer.CmdVkPushConstants(
              transfer_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
              sizeof(uint32_t) *
                  xe::bit_count(
                      transfer_pipeline_layout_info.used_push_constant_dwords &
                      (kEdramTransferUsedPushConstantDwordAddressBit - 1)),
              sizeof(uint32_t), &last_address_constant);
          transfer_push_constants_set |=
              kEdramTransferUsedPushConstantDwordAddressBit;
        }

        for (uint32_t j = 0; j < transfer_sample_pipeline_count; ++j) {
          if (j) {
            command_processor_.BindExternalGraphicsPipeline(
                transfer_pipelines[j]);
          }
          for (uint32_t k = 0; k < uint32_t(transfer_is_stencil_bit ? 8 : 1);
               ++k) {
            if (transfer_is_stencil_bit) {
              uint32_t transfer_stencil_bit = uint32_t(1) << k;
              command_buffer.CmdVkPushConstants(
                  transfer_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                  sizeof(uint32_t) *
                      xe::bit_count(
                          transfer_pipeline_layout_info
                              .used_push_constant_dwords &
                          (kEdramTransferUsedPushConstantDwordStencilMaskBit -
                           1)),
                  sizeof(uint32_t), &transfer_stencil_bit);
              command_buffer.CmdVkSetStencilWriteMask(
                  VK_STENCIL_FACE_FRONT_AND_BACK, transfer_stencil_bit);
            }
            command_buffer.CmdVkDraw(transfer_vertex_count, 1, 0, 0);
          }
        }
      }
    }

    // Perform the clear.
    if (resolve_clear_needed) {
      command_processor_.SubmitBarriersAndEnterRenderTargetCacheRenderPass(
          transfer_render_pass, transfer_framebuffer, transfer_dest_view,
          dest_rt_key.is_depth);
      VkClearAttachment resolve_clear_attachment = GetClearAttachment(
          dest_rt_key, render_target_resolve_clear_values[i]);
      command_buffer.CmdVkClearAttachments(1, &resolve_clear_attachment, 1,
                                           &resolve_clear_rect);
    }

    // The companion takes the transferred alpha and the cleared one.
    if (alpha_7e3_companions_supported_ && !dest_rt_key.is_depth &&
        IsColorRenderTargetFormat7e3(dest_rt_key.GetColorFormat()) &&
        dest_vulkan_rt.alpha_7e3().image != VK_NULL_HANDLE &&
        dest_vulkan_rt.alpha_7e3_newer() !=
            VulkanRenderTarget::Alpha7e3Newer::kFloat16) {
      alpha_7e3_rectangles_.clear();
      for (const Transfer& transfer : current_transfers) {
        Transfer::Rectangle
            transfer_rectangles[Transfer::kMaxRectanglesWithCutout];
        uint32_t transfer_rectangle_count = transfer.GetRectangles(
            dest_rt_key, edram_tile_count(), transfer_rectangles,
            resolve_clear_needed ? resolve_clear_rectangle : nullptr);
        alpha_7e3_rectangles_.insert(
            alpha_7e3_rectangles_.end(), transfer_rectangles,
            transfer_rectangles + transfer_rectangle_count);
      }
      // The clear values are only there for resolve clears.
      float clear_alpha =
          resolve_clear_needed
              ? float((render_target_resolve_clear_values[i] >> 30) & 0x3) *
                    (1.0f / 0x3)
              : 0.0f;
      if (!CopyAlpha7e3(dest_vulkan_rt, true, alpha_7e3_rectangles_.data(),
                        uint32_t(alpha_7e3_rectangles_.size()),
                        resolve_clear_needed ? &resolve_clear_rect : nullptr,
                        clear_alpha)) {
        dest_vulkan_rt.SetAlpha7e3Newer(
            VulkanRenderTarget::Alpha7e3Newer::kFloat16);
      }
    }
  }

  command_processor_.PopDebugMarker();
  return success;
}

VkPipeline VulkanRenderTargetCache::GetDumpPipeline(EdramDumpShaderKey key) {
  auto pipeline_it = dump_pipelines_.find(key);
  if (pipeline_it != dump_pipelines_.end()) {
    return pipeline_it->second;
  }

  EdramDumpShaderOptions shader_options;
  shader_options.spirv_version = spirv_version_;
  // The direct resolve variants bind the destination where the dumps bind the
  // EDRAM buffer - one storage buffer either way, so one pipeline layout.
  shader_options.descriptor_set_dest = kDumpDescriptorSetEdram;
  shader_options.descriptor_set_source = kDumpDescriptorSetSource;
  shader_options.resolution_scale_x = draw_resolution_scale_x();
  shader_options.resolution_scale_y = draw_resolution_scale_y();
  shader_options.edram_tile_count = edram_tile_count();
  shader_options.msaa_2x_attachments_supported = msaa_2x_attachments_supported_;
  if (!key.is_depth) {
    GetColorOwnershipTransferVulkanFormat(key.GetColorFormat(),
                                          &shader_options.source_is_uint);
  }
  shader_options.depth_float24_round = depth_float24_round();
  shader_options.depth_float24_convert_in_pixel_shader =
      depth_float24_convert_in_pixel_shader();
  std::vector<uint32_t> shader_code =
      BuildEdramDumpShaderSpirv(key, shader_options);

  // Create the pipeline, and store the handle even if creation fails not to try
  // to create it again later.
  VkPipeline pipeline = ui::vulkan::util::CreateComputePipeline(
      command_processor_.GetVulkanDevice(),
      key.is_depth ? dump_pipeline_layout_depth_ : dump_pipeline_layout_color_,
      shader_code.data(), sizeof(uint32_t) * shader_code.size());
  if (pipeline == VK_NULL_HANDLE) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to create a render target {} pipeline "
        "for {}-sample render targets with format {}",
        key.direct_resolve ? "direct resolve" : "dumping",
        UINT32_C(1) << uint32_t(key.msaa_samples),
        key.is_depth
            ? xenos::GetDepthRenderTargetFormatName(key.GetDepthFormat())
            : xenos::GetColorRenderTargetFormatName(key.GetColorFormat()));
  }
  dump_pipelines_.emplace(key, pipeline);
  return pipeline;
}

bool VulkanRenderTargetCache::DirectResolveRenderTargets(
    const draw_util::ResolveInfo& resolve_info,
    const draw_util::ResolveCopyShaderConstants& copy_shader_constants,
    uint32_t dump_base, uint32_t dump_row_length_used, uint32_t dump_rows,
    uint32_t dump_pitch, bool copy_dest_scaled,
    VulkanSharedMemory& shared_memory, VulkanTextureCache& texture_cache) {
  SCOPE_profile_cpu_f("gpu");

  // Unscaled, the whole buffer bound persistently is what lets copy_dest_base
  // stay an absolute byte offset, which is what the shader adds to the tiled
  // address.
  VkDescriptorSet descriptor_set_dest = VK_NULL_HANDLE;
  if (!copy_dest_scaled) {
    descriptor_set_dest =
        texture_cache.shared_memory_persistent_descriptor_set();
    if (descriptor_set_dest == VK_NULL_HANDLE) {
      static bool no_persistent_dest_logged = false;
      if (!no_persistent_dest_logged) {
        no_persistent_dest_logged = true;
        XELOGW(
            "VulkanRenderTargetCache: No persistent shared memory descriptor "
            "set (maxStorageBufferRange below the shared memory size) - every "
            "resolve will take the EDRAM round trip");
      }
      return false;
    }
  }

  GetResolveCopyRectanglesToDump(dump_base, dump_row_length_used, dump_rows,
                                 dump_pitch, dump_rectangles_);
  if (dump_rectangles_.empty()) {
    return false;
  }

  // Every pipeline has to exist before anything is encoded - once the first
  // dispatch is in, falling back would resolve the same range twice.
  dump_invocations_.clear();
  dump_invocations_.reserve(dump_rectangles_.size());
  for (const ResolveCopyDumpRectangle& rectangle : dump_rectangles_) {
    RenderTargetKey rt_key =
        static_cast<VulkanRenderTarget*>(rectangle.render_target)->key();
    EdramDumpShaderKey pipeline_key;
    pipeline_key.msaa_samples = rt_key.msaa_samples;
    pipeline_key.resource_format = rt_key.resource_format;
    pipeline_key.is_depth = rt_key.is_depth;
    pipeline_key.source_scale_native = rt_key.scale_native;
    pipeline_key.native_layout = uint32_t(!copy_dest_scaled);
    pipeline_key.direct_resolve = 1;
    if (GetDumpPipeline(pipeline_key) == VK_NULL_HANDLE) {
      return false;
    }
    dump_invocations_.emplace_back(rectangle, pipeline_key);
  }

  // A scaled destination is a window into the resolution-scaled buffer
  // starting at the destination base, so the shader adds nothing to the tiled
  // address - and it needs its own descriptor rather than the persistent one.
  uint32_t scaled_dest_length = resolve_info.copy_dest_extent_start -
                                resolve_info.copy_dest_base +
                                resolve_info.copy_dest_extent_length;
  VkBuffer scaled_dest_buffer = VK_NULL_HANDLE;
  if (copy_dest_scaled) {
    if (!texture_cache.EnsureScaledResolveMemoryCommittedPublic(
            resolve_info.copy_dest_base, scaled_dest_length) ||
        !texture_cache.MakeScaledResolveRangeCurrent(
            resolve_info.copy_dest_base, scaled_dest_length)) {
      XELOGE(
          "VulkanRenderTargetCache: Failed to obtain the scaled direct resolve "
          "destination memory region");
      return false;
    }
    scaled_dest_buffer = texture_cache.GetCurrentScaledResolveBuffer();
    descriptor_set_dest = command_processor_.AllocateSingleTransientDescriptor(
        VulkanCommandProcessor::SingleTransientDescriptorLayout::
            kStorageBuffer);
    if (scaled_dest_buffer == VK_NULL_HANDLE ||
        descriptor_set_dest == VK_NULL_HANDLE) {
      return false;
    }
    uint32_t draw_resolution_scale_area =
        draw_resolution_scale_x() * draw_resolution_scale_y();
    VkDescriptorBufferInfo write_descriptor_set_dest_buffer_info;
    write_descriptor_set_dest_buffer_info.buffer = scaled_dest_buffer;
    write_descriptor_set_dest_buffer_info.offset =
        uint64_t(resolve_info.copy_dest_base) * draw_resolution_scale_area -
        texture_cache.GetCurrentScaledResolveBufferBaseOffset();
    write_descriptor_set_dest_buffer_info.range =
        uint64_t(scaled_dest_length) * draw_resolution_scale_area;
    VkWriteDescriptorSet write_descriptor_set_dest;
    write_descriptor_set_dest.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write_descriptor_set_dest.pNext = nullptr;
    write_descriptor_set_dest.dstSet = descriptor_set_dest;
    write_descriptor_set_dest.dstBinding = 0;
    write_descriptor_set_dest.dstArrayElement = 0;
    write_descriptor_set_dest.descriptorCount = 1;
    write_descriptor_set_dest.descriptorType =
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write_descriptor_set_dest.pImageInfo = nullptr;
    write_descriptor_set_dest.pBufferInfo =
        &write_descriptor_set_dest_buffer_info;
    write_descriptor_set_dest.pTexelBufferView = nullptr;
    const ui::vulkan::VulkanDevice* const vulkan_device =
        command_processor_.GetVulkanDevice();
    vulkan_device->functions().vkUpdateDescriptorSets(
        vulkan_device->device(), 1, &write_descriptor_set_dest, 0, nullptr);
  } else if (!shared_memory.RequestRange(
                 resolve_info.copy_dest_extent_start,
                 resolve_info.copy_dest_extent_length)) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to obtain the direct resolve "
        "destination memory region");
    return false;
  }

  command_processor_.PushDebugMarker("DirectResolveRenderTargets: base tile %u",
                                     dump_base);

  // The resolve reads the float16 images of 7e3 render targets.
  for (const ResolveCopyDumpRectangle& rectangle : dump_rectangles_) {
    UpdateFloat16Alpha7e3ForDump(rectangle, dump_base, dump_pitch);
  }

  if (copy_dest_scaled) {
    // The scaled buffer was last read by texture loads. Pushed rather than
    // recorded directly so SubmitBarriers ends the render pass around it.
    command_processor_.PushBufferMemoryBarrier(
        scaled_dest_buffer, 0, VK_WHOLE_SIZE,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
        VK_ACCESS_SHADER_WRITE_BIT);
  } else {
    shared_memory.Use(VulkanSharedMemory::Usage::kComputeWrite,
                      std::make_pair(resolve_info.copy_dest_extent_start,
                                     resolve_info.copy_dest_extent_length));
  }

  // Clear previously set temporary indices.
  for (const ResolveCopyDumpRectangle& rectangle : dump_rectangles_) {
    static_cast<VulkanRenderTarget*>(rectangle.render_target)
        ->SetTemporarySortIndex(UINT32_MAX);
  }
  uint32_t rt_sort_index = 0;
  for (const ResolveCopyDumpRectangle& rectangle : dump_rectangles_) {
    auto& vulkan_rt =
        *static_cast<VulkanRenderTarget*>(rectangle.render_target);
    TransitionRenderTarget(vulkan_rt, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_SHADER_READ_BIT,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (vulkan_rt.temporary_sort_index() == UINT32_MAX) {
      vulkan_rt.SetTemporarySortIndex(rt_sort_index++);
    }
  }

  // Sort the invocations to reduce context and binding switches.
  std::sort(dump_invocations_.begin(), dump_invocations_.end());

  // The resolve is one destination and one rectangle for every invocation.
  uint32_t resolve_push_constants[kEdramDumpShaderPushConstantCount];
  resolve_push_constants[kEdramDumpShaderPushConstantResolveEdramInfo] =
      copy_shader_constants.dest_relative.edram_info.packed;
  resolve_push_constants[kEdramDumpShaderPushConstantResolveCoordinateInfo] =
      copy_shader_constants.dest_relative.coordinate_info.packed;
  resolve_push_constants[kEdramDumpShaderPushConstantResolveDestInfo] =
      copy_shader_constants.dest_relative.dest_info.value;
  resolve_push_constants
      [kEdramDumpShaderPushConstantResolveDestCoordinateInfo] =
          copy_shader_constants.dest_relative.dest_coordinate_info.packed;
  // The scaled destination's binding already starts at the base.
  resolve_push_constants[kEdramDumpShaderPushConstantResolveDestBase] =
      copy_dest_scaled ? 0 : copy_shader_constants.dest_base;
  resolve_push_constants[kEdramDumpShaderPushConstantResolveHeightDiv8] =
      resolve_info.height_div_8;

  DeferredCommandBuffer& command_buffer =
      command_processor_.deferred_command_buffer();
  bool dest_bound = false, resolve_constants_bound = false;
  VkDescriptorSet last_source_descriptor_set = VK_NULL_HANDLE;
  EdramDumpShaderPitches last_pitches;
  EdramDumpShaderOffsets last_offsets;
  bool pitches_bound = false, offsets_bound = false;
  for (const DumpInvocation& invocation : dump_invocations_) {
    const ResolveCopyDumpRectangle& rectangle = invocation.rectangle;
    auto& vulkan_rt =
        *static_cast<VulkanRenderTarget*>(rectangle.render_target);
    RenderTargetKey rt_key = vulkan_rt.key();
    command_processor_.BindExternalComputePipeline(
        GetDumpPipeline(invocation.pipeline_key));

    VkPipelineLayout pipeline_layout = rt_key.is_depth
                                           ? dump_pipeline_layout_depth_
                                           : dump_pipeline_layout_color_;

    if (!dest_bound) {
      dest_bound = true;
      command_buffer.CmdVkBindDescriptorSets(
          VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout,
          kDumpDescriptorSetEdram, 1, &descriptor_set_dest, 0, nullptr);
    }

    VkDescriptorSet source_descriptor_set =
        vulkan_rt.GetDescriptorSetTransferSource();
    if (last_source_descriptor_set != source_descriptor_set) {
      last_source_descriptor_set = source_descriptor_set;
      command_buffer.CmdVkBindDescriptorSets(
          VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout,
          kDumpDescriptorSetSource, 1, &source_descriptor_set, 0, nullptr);
    }

    if (!resolve_constants_bound) {
      resolve_constants_bound = true;
      command_buffer.CmdVkPushConstants(
          pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
          sizeof(uint32_t) * kEdramDumpShaderPushConstantResolveEdramInfo,
          sizeof(uint32_t) * (kEdramDumpShaderPushConstantCount -
                              kEdramDumpShaderPushConstantResolveEdramInfo),
          &resolve_push_constants
              [kEdramDumpShaderPushConstantResolveEdramInfo]);
    }

    EdramDumpShaderPitches pitches;
    pitches.dest_pitch = dump_pitch;
    pitches.source_pitch = rectangle.source_pitch_tiles;
    pitches.source_x_pixels_div_8 = rectangle.strip_x_pixels >> 3;
    if (last_pitches != pitches) {
      last_pitches = pitches;
      pitches_bound = false;
    }
    if (!pitches_bound) {
      pitches_bound = true;
      command_buffer.CmdVkPushConstants(
          pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
          sizeof(uint32_t) * kEdramDumpShaderPushConstantPitches,
          sizeof(last_pitches), &last_pitches);
    }

    // Tiles cover this many destination pixels, which is what the dispatch is
    // sized in - host pixels, so scaled along with the destination.
    uint32_t tile_pixels_x =
        ((xenos::kEdramTileWidthSamples >> uint32_t(rt_key.Is64bpp())) >>
         uint32_t(rt_key.msaa_samples >= xenos::MsaaSamples::k4X)) *
        (copy_dest_scaled ? draw_resolution_scale_x() : 1);
    uint32_t tile_pixels_y =
        (xenos::kEdramTileHeightSamples >>
         uint32_t(rt_key.msaa_samples >= xenos::MsaaSamples::k2X)) *
        (copy_dest_scaled ? draw_resolution_scale_y() : 1);
    uint32_t pixels_per_thread =
        GetEdramDumpShaderResolvePixelsPerThread(rt_key.Is64bpp());

    EdramDumpShaderOffsets offsets;
    offsets.source_base_tiles =
        int32_t(rt_key.base_tiles) - int32_t(rectangle.strip_tiles);
    ResolveCopyDumpRectangle::Dispatch
        dispatches[ResolveCopyDumpRectangle::kMaxDispatches];
    uint32_t dispatch_count =
        rectangle.GetDispatches(dump_pitch, dump_row_length_used, dispatches);
    for (uint32_t i = 0; i < dispatch_count; ++i) {
      const ResolveCopyDumpRectangle::Dispatch& dispatch = dispatches[i];
      uint32_t dispatch_first_tile = dump_base + dispatch.offset;
      offsets.dispatch_first_tile = rt_key.GetNonWrappedTileIndex(
          dispatch_first_tile, edram_tile_count());
      if (last_offsets != offsets) {
        last_offsets = offsets;
        offsets_bound = false;
      }
      if (!offsets_bound) {
        offsets_bound = true;
        command_buffer.CmdVkPushConstants(
            pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
            sizeof(uint32_t) * kEdramDumpShaderPushConstantOffsets,
            sizeof(last_offsets), &last_offsets);
      }

      // Where the dispatch starts in the resolve's tile grid, which the
      // threads place themselves against.
      uint32_t dispatch_tile_relative =
          dispatch_first_tile -
          copy_shader_constants.dest_relative.edram_info.base_tiles;
      EdramDumpShaderResolveDispatchTile dispatch_tile;
      dispatch_tile.tile_x = dispatch_tile_relative % dump_pitch;
      dispatch_tile.tile_y = dispatch_tile_relative / dump_pitch;
      command_buffer.CmdVkPushConstants(
          pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
          sizeof(uint32_t) * kEdramDumpShaderPushConstantResolveDispatchTile,
          sizeof(dispatch_tile), &dispatch_tile);

      command_processor_.SubmitBarriers(true);
      uint32_t threads_x =
          (dispatch.width_tiles * tile_pixels_x + (pixels_per_thread - 1)) /
          pixels_per_thread;
      command_buffer.CmdVkDispatch(
          (threads_x + (kEdramDumpShaderResolveThreadsPerGroupX - 1)) /
              kEdramDumpShaderResolveThreadsPerGroupX,
          (dispatch.height_tiles * tile_pixels_y +
           (kEdramDumpShaderResolveThreadsPerGroupY - 1)) /
              kEdramDumpShaderResolveThreadsPerGroupY,
          1);
    }
  }

  // Make the scaled resolve buffer write visible to later reads.
  if (copy_dest_scaled) {
    command_processor_.PushBufferMemoryBarrier(
        scaled_dest_buffer, 0, VK_WHOLE_SIZE,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
        VK_ACCESS_SHADER_READ_BIT);
  }

  command_processor_.PopDebugMarker();
  return true;
}

void VulkanRenderTargetCache::RestoreEdramSnapshot(const void* snapshot,
                                                   size_t size_bytes) {
  if (IsDrawResolutionScaled()) {
    // Scaled EDRAM has no 1:1 mapping to a guest snapshot.
    return;
  }
  if (size_bytes != edram_size_bytes()) {
    XELOGE(
        "VulkanRenderTargetCache: EDRAM snapshot of {} bytes doesn't match the "
        "{} byte EDRAM, check the edram_tile_count it was recorded with",
        size_bytes, edram_size_bytes());
    return;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  if (edram_snapshot_restore_buffer_ == VK_NULL_HANDLE) {
    if (!ui::vulkan::util::CreateDedicatedAllocationBuffer(
            vulkan_device, edram_size_bytes(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            ui::vulkan::util::MemoryPurpose::kUpload,
            edram_snapshot_restore_buffer_,
            edram_snapshot_restore_buffer_memory_)) {
      XELOGE(
          "VulkanRenderTargetCache: Failed to create the EDRAM snapshot "
          "restore buffer");
      return;
    }
  }

  void* upload_mapping;
  if (dfn.vkMapMemory(device, edram_snapshot_restore_buffer_memory_, 0,
                      VK_WHOLE_SIZE, 0, &upload_mapping) != VK_SUCCESS) {
    XELOGE(
        "VulkanRenderTargetCache: Failed to map the EDRAM snapshot restore "
        "buffer");
    return;
  }

  // k_32_FLOAT because it's unambiguous.
  VulkanRenderTarget* full_edram_render_target =
      static_cast<VulkanRenderTarget*>(
          PrepareFullEdram1280xRenderTargetForSnapshotRestoration(
              xenos::ColorRenderTargetFormat::k_32_FLOAT));
  if (!full_edram_render_target) {
    dfn.vkUnmapMemory(device, edram_snapshot_restore_buffer_memory_);
    return;
  }
  assert_false(full_edram_render_target->key().Is64bpp());
  uint32_t pitch_tiles = full_edram_render_target->key().pitch_tiles_at_32bpp;
  uint32_t tile_rows = edram_tile_count() / pitch_tiles;
  assert_true(pitch_tiles * tile_rows == edram_tile_count());
  // Tightly packed, so the row pitch is the full image width.
  uint32_t row_pitch =
      sizeof(uint32_t) * xenos::kEdramTileWidthSamples * pitch_tiles;
  const uint8_t* snapshot_sample_row =
      reinterpret_cast<const uint8_t*>(snapshot);
  for (uint32_t y_tile = 0; y_tile < tile_rows; ++y_tile) {
    uint8_t* tile_row_origin =
        reinterpret_cast<uint8_t*>(upload_mapping) +
        xenos::kEdramTileHeightSamples * y_tile * row_pitch;
    for (uint32_t x_tile = 0; x_tile < pitch_tiles; ++x_tile) {
      uint8_t* upload_sample_row =
          tile_row_origin +
          sizeof(uint32_t) * xenos::kEdramTileWidthSamples * x_tile;
      for (uint32_t sample_row = 0; sample_row < xenos::kEdramTileHeightSamples;
           ++sample_row) {
        std::memcpy(upload_sample_row, snapshot_sample_row,
                    sizeof(uint32_t) * xenos::kEdramTileWidthSamples);
        snapshot_sample_row += sizeof(uint32_t) * xenos::kEdramTileWidthSamples;
        upload_sample_row += row_pitch;
      }
    }
  }
  dfn.vkUnmapMemory(device, edram_snapshot_restore_buffer_memory_);

  command_processor_.PushImageMemoryBarrier(
      full_edram_render_target->image(),
      ui::vulkan::util::InitializeSubresourceRange(),
      full_edram_render_target->current_stage_mask(),
      VK_PIPELINE_STAGE_TRANSFER_BIT,
      full_edram_render_target->current_access_mask(),
      VK_ACCESS_TRANSFER_WRITE_BIT, full_edram_render_target->current_layout(),
      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  full_edram_render_target->SetUsage(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_ACCESS_TRANSFER_WRITE_BIT,
                                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  command_processor_.SubmitBarriers(true);

  VkBufferImageCopy copy_region;
  copy_region.bufferOffset = 0;
  copy_region.bufferRowLength = xenos::kEdramTileWidthSamples * pitch_tiles;
  copy_region.bufferImageHeight = xenos::kEdramTileHeightSamples * tile_rows;
  copy_region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  copy_region.imageSubresource.mipLevel = 0;
  copy_region.imageSubresource.baseArrayLayer = 0;
  copy_region.imageSubresource.layerCount = 1;
  copy_region.imageOffset.x = 0;
  copy_region.imageOffset.y = 0;
  copy_region.imageOffset.z = 0;
  copy_region.imageExtent.width = copy_region.bufferRowLength;
  copy_region.imageExtent.height = copy_region.bufferImageHeight;
  copy_region.imageExtent.depth = 1;
  command_processor_.deferred_command_buffer().CmdVkCopyBufferToImage(
      edram_snapshot_restore_buffer_, full_edram_render_target->image(),
      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy_region);
}

void VulkanRenderTargetCache::DumpAllRenderTargetsToEdram() {
  DumpRenderTargets(0, edram_tile_count(), 1, edram_tile_count(), false);
}

bool VulkanRenderTargetCache::BeginEdramSnapshotReadback() {
  if (edram_snapshot_download_buffer_ == VK_NULL_HANDLE) {
    if (!ui::vulkan::util::CreateDedicatedAllocationBuffer(
            command_processor_.GetVulkanDevice(), edram_size_bytes(),
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            ui::vulkan::util::MemoryPurpose::kReadback,
            edram_snapshot_download_buffer_,
            edram_snapshot_download_buffer_memory_)) {
      XELOGE(
          "VulkanRenderTargetCache: Failed to create the EDRAM snapshot "
          "download buffer");
      return false;
    }
  }

  UseEdramBuffer(EdramBufferUsage::kTransferRead);
  command_processor_.SubmitBarriers(true);

  VkBufferCopy copy_region;
  copy_region.srcOffset = 0;
  copy_region.dstOffset = 0;
  copy_region.size = edram_size_bytes();
  command_processor_.deferred_command_buffer().CmdVkCopyBuffer(
      edram_buffer_, edram_snapshot_download_buffer_, 1, &copy_region);

  command_processor_.PushBufferMemoryBarrier(
      edram_snapshot_download_buffer_, 0, VK_WHOLE_SIZE,
      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
      VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
  return true;
}

const void* VulkanRenderTargetCache::MapEdramSnapshotReadback() {
  if (edram_snapshot_download_buffer_memory_ == VK_NULL_HANDLE) {
    return nullptr;
  }
  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  void* download_mapping;
  if (dfn.vkMapMemory(vulkan_device->device(),
                      edram_snapshot_download_buffer_memory_, 0, VK_WHOLE_SIZE,
                      0, &download_mapping) != VK_SUCCESS) {
    return nullptr;
  }
  edram_snapshot_download_mapped_ = true;
  return download_mapping;
}

void VulkanRenderTargetCache::EndEdramSnapshotReadback() {
  if (edram_snapshot_download_buffer_memory_ == VK_NULL_HANDLE) {
    return;
  }
  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  if (edram_snapshot_download_mapped_) {
    dfn.vkUnmapMemory(device, edram_snapshot_download_buffer_memory_);
    edram_snapshot_download_mapped_ = false;
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device,
                                         edram_snapshot_download_buffer_);
  ui::vulkan::util::DestroyAndNullHandle(
      dfn.vkFreeMemory, device, edram_snapshot_download_buffer_memory_);
}

void VulkanRenderTargetCache::DumpRenderTargets(uint32_t dump_base,
                                                uint32_t dump_row_length_used,
                                                uint32_t dump_rows,
                                                uint32_t dump_pitch,
                                                bool native_layout) {
  SCOPE_profile_cpu_f("gpu");

  GetResolveCopyRectanglesToDump(dump_base, dump_row_length_used, dump_rows,
                                 dump_pitch, dump_rectangles_);
  if (dump_rectangles_.empty()) {
    return;
  }

  command_processor_.PushDebugMarker(
      "DumpRenderTargets (EDRAM Write): base tile %u", dump_base);

  // The dump reads the float16 images of 7e3 render targets.
  for (const ResolveCopyDumpRectangle& rectangle : dump_rectangles_) {
    UpdateFloat16Alpha7e3ForDump(rectangle, dump_base, dump_pitch);
  }

  // Clear previously set temporary indices.
  for (const ResolveCopyDumpRectangle& rectangle : dump_rectangles_) {
    static_cast<VulkanRenderTarget*>(rectangle.render_target)
        ->SetTemporarySortIndex(UINT32_MAX);
  }
  // Gather all needed barriers and info needed to sort the invocations.
  UseEdramBuffer(EdramBufferUsage::kComputeWrite);
  dump_invocations_.clear();
  dump_invocations_.reserve(dump_rectangles_.size());
  constexpr VkPipelineStageFlags kRenderTargetDstStageMask =
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
  constexpr VkAccessFlags kRenderTargetDstAccessMask =
      VK_ACCESS_SHADER_READ_BIT;
  constexpr VkImageLayout kRenderTargetNewLayout =
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  uint32_t rt_sort_index = 0;
  for (const ResolveCopyDumpRectangle& rectangle : dump_rectangles_) {
    auto& vulkan_rt =
        *static_cast<VulkanRenderTarget*>(rectangle.render_target);
    RenderTargetKey rt_key = vulkan_rt.key();
    TransitionRenderTarget(vulkan_rt, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_SHADER_READ_BIT,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (vulkan_rt.temporary_sort_index() == UINT32_MAX) {
      vulkan_rt.SetTemporarySortIndex(rt_sort_index++);
    }
    // Native layout is only for resolves with ALL native sources.
    assert_true(!native_layout || rt_key.scale_native);
    EdramDumpShaderKey pipeline_key;
    pipeline_key.msaa_samples = rt_key.msaa_samples;
    pipeline_key.resource_format = rt_key.resource_format;
    pipeline_key.is_depth = rt_key.is_depth;
    pipeline_key.source_scale_native = rt_key.scale_native;
    pipeline_key.native_layout = uint32_t(native_layout);
    dump_invocations_.emplace_back(rectangle, pipeline_key);
  }

  // Sort the invocations to reduce context and binding switches.
  std::sort(dump_invocations_.begin(), dump_invocations_.end());

  // Dump the render targets.
  DeferredCommandBuffer& command_buffer =
      command_processor_.deferred_command_buffer();
  bool edram_buffer_bound = false;
  VkDescriptorSet last_source_descriptor_set = VK_NULL_HANDLE;
  EdramDumpShaderPitches last_pitches;
  EdramDumpShaderOffsets last_offsets;
  bool pitches_bound = false, offsets_bound = false;
  for (const DumpInvocation& invocation : dump_invocations_) {
    const ResolveCopyDumpRectangle& rectangle = invocation.rectangle;
    auto& vulkan_rt =
        *static_cast<VulkanRenderTarget*>(rectangle.render_target);
    RenderTargetKey rt_key = vulkan_rt.key();
    EdramDumpShaderKey pipeline_key = invocation.pipeline_key;
    VkPipeline pipeline = GetDumpPipeline(pipeline_key);
    if (!pipeline) {
      continue;
    }
    command_processor_.BindExternalComputePipeline(pipeline);

    VkPipelineLayout pipeline_layout = rt_key.is_depth
                                           ? dump_pipeline_layout_depth_
                                           : dump_pipeline_layout_color_;

    // Only need to bind the EDRAM buffer once (relying on pipeline layout
    // compatibility).
    if (!edram_buffer_bound) {
      edram_buffer_bound = true;
      command_buffer.CmdVkBindDescriptorSets(
          VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout,
          kDumpDescriptorSetEdram, 1, &edram_storage_buffer_descriptor_set_, 0,
          nullptr);
    }

    VkDescriptorSet source_descriptor_set =
        vulkan_rt.GetDescriptorSetTransferSource();
    if (last_source_descriptor_set != source_descriptor_set) {
      last_source_descriptor_set = source_descriptor_set;
      command_buffer.CmdVkBindDescriptorSets(
          VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout,
          kDumpDescriptorSetSource, 1, &source_descriptor_set, 0, nullptr);
    }

    EdramDumpShaderPitches pitches;
    pitches.dest_pitch = dump_pitch;
    pitches.source_pitch = rectangle.source_pitch_tiles;
    pitches.source_x_pixels_div_8 = rectangle.strip_x_pixels >> 3;
    if (last_pitches != pitches) {
      last_pitches = pitches;
      pitches_bound = false;
    }
    if (!pitches_bound) {
      pitches_bound = true;
      command_buffer.CmdVkPushConstants(
          pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
          sizeof(uint32_t) * kEdramDumpShaderPushConstantPitches,
          sizeof(last_pitches), &last_pitches);
    }

    EdramDumpShaderOffsets offsets;
    offsets.source_base_tiles =
        int32_t(rt_key.base_tiles) - int32_t(rectangle.strip_tiles);
    ResolveCopyDumpRectangle::Dispatch
        dispatches[ResolveCopyDumpRectangle::kMaxDispatches];
    uint32_t dispatch_count =
        rectangle.GetDispatches(dump_pitch, dump_row_length_used, dispatches);
    for (uint32_t i = 0; i < dispatch_count; ++i) {
      const ResolveCopyDumpRectangle::Dispatch& dispatch = dispatches[i];
      offsets.dispatch_first_tile = rt_key.GetNonWrappedTileIndex(
          dump_base + dispatch.offset, edram_tile_count());
      if (last_offsets != offsets) {
        last_offsets = offsets;
        offsets_bound = false;
      }
      if (!offsets_bound) {
        offsets_bound = true;
        command_buffer.CmdVkPushConstants(
            pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
            sizeof(uint32_t) * kEdramDumpShaderPushConstantOffsets,
            sizeof(last_offsets), &last_offsets);
      }
      command_processor_.SubmitBarriers(true);
      // The native layout has a 1x1 footprint.
      command_buffer.CmdVkDispatch(
          ((native_layout ? 1 : draw_resolution_scale_x()) *
               (xenos::kEdramTileWidthSamples >> uint32_t(rt_key.Is64bpp())) *
               dispatch.width_tiles +
           (kEdramDumpShaderSamplesPerGroupX - 1)) /
              kEdramDumpShaderSamplesPerGroupX,
          ((native_layout ? 1 : draw_resolution_scale_y()) *
               xenos::kEdramTileHeightSamples * dispatch.height_tiles +
           (kEdramDumpShaderSamplesPerGroupY - 1)) /
              kEdramDumpShaderSamplesPerGroupY,
          1);
    }
  }

  command_processor_.PopDebugMarker();
}

}  // namespace vulkan
}  // namespace gpu
}  // namespace xe
