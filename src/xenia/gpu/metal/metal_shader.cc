/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/metal/metal_shader.h"

#include <cstddef>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/gpu/spirv_shader_translator.h"

#include "spirv2air.h"

namespace xe {
namespace gpu {
namespace metal {

MetalShader::MetalShader(xenos::ShaderType shader_type,
                         uint64_t ucode_data_hash, const uint32_t* ucode_dwords,
                         size_t ucode_dword_count,
                         std::endian ucode_source_endian)
    : SpirvShader(shader_type, ucode_data_hash, ucode_dwords, ucode_dword_count,
                  ucode_source_endian) {}

Shader::Translation* MetalShader::CreateTranslationInstance(
    uint64_t modification) {
  return new MetalTranslation(*this, modification);
}

MetalShader::MetalTranslation::~MetalTranslation() {
  if (metal_function_) {
    metal_function_->release();
    metal_function_ = nullptr;
  }
  if (metal_library_) {
    metal_library_->release();
    metal_library_ = nullptr;
  }
}

bool MetalShader::MetalTranslation::CompileToAir(MTL::Device* device) {
  if (metal_function_) {
    return true;
  }
  if (!device) {
    return false;
  }

  const std::vector<uint8_t>& spirv = translated_binary();
  if (spirv.empty() || (spirv.size() % sizeof(uint32_t)) != 0) {
    XELOGE("MetalShader: shader {:016X} has no usable SPIR-V",
           shader().ucode_data_hash());
    return false;
  }

  bool is_vertex = shader().type() == xenos::ShaderType::kVertex;
  spirv2air::Options options;
  if (!is_vertex) {
    options.graphics.framebufferFetchMask =
        SpirvShaderTranslator::Modification(modification())
            .pixel.alpha_7e3_companions();
    if (options.graphics.framebufferFetchMask) {
      options.graphics.functionConstantSet =
          SpirvShaderTranslator::kDescriptorSetBlendControl;
    }
  }
  spirv2air::Result result =
      spirv2air::translate(reinterpret_cast<const uint32_t*>(spirv.data()),
                           spirv.size() / sizeof(uint32_t), options);
  if (!result.ok()) {
    XELOGE(
        "MetalShader: spirv2air failed for {} shader {:016X} modification "
        "{:016X}: {}",
        is_vertex ? "vertex" : "pixel", shader().ucode_data_hash(),
        modification(), result.error);
    return false;
  }

  NS::Error* error = nullptr;
  dispatch_data_t metallib_data =
      dispatch_data_create(result.metallib.data(), result.metallib.size(),
                           nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  metal_library_ = device->newLibrary(metallib_data, &error);
  dispatch_release(metallib_data);
  if (!metal_library_) {
    XELOGE(
        "MetalShader: could not create the Metal library for shader {:016X}: "
        "{}",
        shader().ucode_data_hash(),
        error ? error->localizedDescription()->utf8String() : "unknown");
    return false;
  }

  metal_function_ = metal_library_->newFunction(
      NS::String::string("main", NS::UTF8StringEncoding));
  if (!metal_function_) {
    XELOGE("MetalShader: shader {:016X} has no 'main' function in its library",
           shader().ucode_data_hash());
    metal_library_->release();
    metal_library_ = nullptr;
    return false;
  }
  entry_point_name_ = "main";

  XELOGI("MetalShader: compiled {} shader {:016X} ({}B SPIR-V, {}B AIR)",
         is_vertex ? "vertex" : "pixel", shader().ucode_data_hash(),
         spirv.size(), result.metallib.size());
  return true;
}

}  // namespace metal
}  // namespace gpu
}  // namespace xe
