/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/spirv_shader_translator.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <optional>
#include <sstream>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/glslang/SPIRV/GLSL.std.450.h"
#include "xenia/base/assert.h"
#include "xenia/base/math.h"
#include "xenia/gpu/render_target_cache.h"
#include "xenia/gpu/spirv_compatibility.h"

DECLARE_bool(spirv_fine_derivatives);

namespace xe {
namespace gpu {

namespace {
// The implementation picks which pixels of the quad a coarse derivative uses.
spv::Op DerivativeXOp() {
  return cvars::spirv_fine_derivatives ? spv::OpDPdxFine : spv::OpDPdxCoarse;
}
spv::Op DerivativeYOp() {
  return cvars::spirv_fine_derivatives ? spv::OpDPdyFine : spv::OpDPdyCoarse;
}

// Whether the fetch looks like a virtual texture page table lookup: three
// components from a texture the shader also gets gradients for, followed by a
// fetch from another texture with register gradients.
bool IsPageTableFetch(const Shader& shader,
                      const ParsedTextureFetchInstruction& instr) {
  if (shader.type() != xenos::ShaderType::kPixel ||
      !instr.attributes.use_computed_lod || instr.attributes.use_register_lod ||
      instr.attributes.offset_x || instr.attributes.offset_y ||
      instr.result.GetUsedResultComponents() != 0b0111) {
    return false;
  }
  const uint32_t table = instr.operands[1].storage_index;
  bool lookup = false;
  bool table_gradients = false;
  bool page_fetch = false;
  for (const Shader::TextureBinding& binding : shader.texture_bindings()) {
    const ParsedTextureFetchInstruction& fetch = binding.fetch_instr;
    if (binding.fetch_constant == table) {
      if (fetch.opcode == ucode::FetchOpcode::kGetTextureGradients) {
        table_gradients = true;
      } else if (fetch.opcode == ucode::FetchOpcode::kTextureFetch &&
                 fetch.result.GetUsedResultComponents() == 0b0111 &&
                 (fetch.operands[0].GetIdenticalComponents(instr.operands[0]) &
                  0b0011) == 0b0011) {
        lookup = true;
      }
    } else if (lookup && fetch.opcode == ucode::FetchOpcode::kTextureFetch &&
               fetch.dimension == xenos::FetchOpDimension::k2D &&
               fetch.attributes.use_register_gradients) {
      page_fetch = true;
    }
  }
  return table_gradients && page_fetch;
}
}  // namespace

bool SpirvShaderTranslator::IsGuestPixelCenterCorrectionPossible() const {
  return is_pixel_shader() && !is_depth_only_fragment_shader_ &&
         (GetCurrentDrawResolutionScaleX() > 1 ||
          GetCurrentDrawResolutionScaleY() > 1);
}

bool SpirvShaderTranslator::IsGuestPixelCenterFetchNeeded() const {
  return IsGuestPixelCenterCorrectionPossible() &&
         (current_shader().point_fetch_coordinate_registers() &
          GetModificationInterpolatorMask());
}

bool SpirvShaderTranslator::IsGuestPixelCenterVertexFetchNeeded() const {
  if (!IsGuestPixelCenterCorrectionPossible()) {
    return false;
  }
  uint32_t param_gen_interpolator = GetPsParamGenInterpolator();
  uint32_t interpolators_remaining = GetModificationInterpolatorMask();
  uint32_t interpolator_index;
  while (xe::bit_scan_forward(interpolators_remaining, &interpolator_index)) {
    interpolators_remaining &= ~(UINT32_C(1) << interpolator_index);
    if (interpolator_index != param_gen_interpolator &&
        current_shader().GetEntryVertexFetchAddressComponents(
            interpolator_index)) {
      return true;
    }
  }
  return false;
}

bool SpirvShaderTranslator::IsTiledNoiseFetchPossible() const {
  return IsGuestPixelCenterCorrectionPossible() &&
         current_shader().do_texture_fetch_results_reach_coordinates();
}

std::array<float, 2> SpirvShaderTranslator::GetTextureAlignmentOffset(
    uint32_t fetch_constant_index) const {
  std::vector<std::array<float, 2>> offsets;
  for (const Shader::TextureBinding& binding :
       current_shader().texture_bindings()) {
    if (binding.fetch_constant != fetch_constant_index) {
      continue;
    }
    if (binding.fetch_instr.opcode == ucode::FetchOpcode::kGetTextureWeights) {
      // Filtered in the shader.
      return {};
    }
    if (binding.fetch_instr.opcode != ucode::FetchOpcode::kTextureFetch) {
      continue;
    }
    const ParsedTextureFetchInstruction::Attributes& attributes =
        binding.fetch_instr.attributes;
    offsets.push_back({attributes.offset_x, attributes.offset_y});
  }
  if (offsets.empty()) {
    return {};
  }
  // Samples at texel centers around the one at the pixel, (0.5, 0.5) with the
  // Direct3D 9 pixel centers, unless they're a kernel centered on 0.
  constexpr std::array<float, 2> kPixelCenter = {0.5f, 0.5f};
  auto has_offset = [&offsets](const std::array<float, 2>& offset) {
    return std::find(offsets.cbegin(), offsets.cend(), offset) !=
           offsets.cend();
  };
  if (has_offset(kPixelCenter) &&
      std::all_of(offsets.cbegin(), offsets.cend(),
                  [](const std::array<float, 2>& offset) {
                    return offset[0] - std::floor(offset[0]) == 0.5f &&
                           offset[1] - std::floor(offset[1]) == 0.5f;
                  }) &&
      !std::all_of(offsets.cbegin(), offsets.cend(),
                   [&has_offset](const std::array<float, 2>& offset) {
                     return has_offset({-offset[0], -offset[1]});
                   })) {
    return kPixelCenter;
  }
  // Otherwise, only along the axes where all the offsets are the same.
  std::array<float, 2> alignment = offsets.front();
  for (const std::array<float, 2>& offset : offsets) {
    for (uint32_t i = 0; i < 2; ++i) {
      if (offset[i] != alignment[i]) {
        alignment[i] = 0.0f;
      }
    }
  }
  return alignment;
}

spv::Id SpirvShaderTranslator::NormalizedToFloat(spv::Id value, bool is_signed,
                                                 const int* widths,
                                                 uint32_t component_count) {
  // magnitude / (2^bits - 1): the bits of the magnitude, shifted up to its
  // leading 1, repeat through the mantissa every `bits` bits. The first 24 are
  // normalized * repeat_multiplier + (normalized >> repeat_shift).
  spv::Id type_uint = type_uint_vectors_[component_count - 1];
  spv::Id type_bool = type_bool_vectors_[component_count - 1];
  uint32_t magnitude_max[4], msb_max[4], exponent_bias[4],
      repeat_multipliers[4], repeat_shifts[4];
  for (uint32_t i = 0; i < component_count; ++i) {
    uint32_t bits = uint32_t(widths[i]) - uint32_t(is_signed);
    magnitude_max[i] = UINT32_MAX >> (32 - bits);
    msb_max[i] = bits - 1;
    exponent_bias[i] = 126 - bits;
    int32_t shift = 24 - int32_t(bits);
    repeat_multipliers[i] = 0;
    for (; shift >= 0; shift -= int32_t(bits)) {
      repeat_multipliers[i] |= UINT32_C(1) << shift;
    }
    repeat_shifts[i] = uint32_t(-shift);
  }
  auto constant = [&](const uint32_t* values) {
    if (component_count == 1) {
      return builder_->makeUintConstant(values[0]);
    }
    id_vector_temp_.clear();
    for (uint32_t i = 0; i < component_count; ++i) {
      id_vector_temp_.push_back(builder_->makeUintConstant(values[i]));
    }
    return builder_->makeCompositeConstant(type_uint, id_vector_temp_);
  };
  auto splat = [&](uint32_t value) {
    uint32_t values[4] = {value, value, value, value};
    return constant(values);
  };
  auto uint_op = [&](spv::Op op, spv::Id a, spv::Id b) {
    return builder_->createBinOp(op, type_uint, a, b);
  };

  spv::Id magnitude = value;
  spv::Id sign = spv::NoResult;
  if (is_signed) {
    sign = uint_op(spv::OpBitwiseAnd,
                   builder_->createUnaryOp(spv::OpBitcast, type_uint, value),
                   splat(UINT32_C(0x80000000)));
    magnitude = builder_->createUnaryOp(
        spv::OpBitcast, type_uint,
        builder_->createUnaryBuiltinCall(builder_->getTypeId(value),
                                         ext_inst_glsl_std_450_, GLSLstd450SAbs,
                                         value));
  }
  spv::Id msb = builder_->createUnaryBuiltinCall(
      type_uint, ext_inst_glsl_std_450_, GLSLstd450FindUMsb, magnitude);
  spv::Id normalized = uint_op(spv::OpShiftLeftLogical, magnitude,
                               uint_op(spv::OpISub, constant(msb_max), msb));
  spv::Id result = uint_op(
      spv::OpIAdd,
      uint_op(spv::OpShiftLeftLogical,
              uint_op(spv::OpIAdd, msb, constant(exponent_bias)), splat(23)),
      uint_op(spv::OpIAdd,
              uint_op(spv::OpIMul, normalized, constant(repeat_multipliers)),
              uint_op(spv::OpShiftRightLogical, normalized,
                      constant(repeat_shifts))));
  // The maximum is exactly 1 and the signed minimum clamps to -1.
  result = builder_->createTriOp(
      spv::OpSelect, type_uint,
      builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool, magnitude,
                            constant(magnitude_max)),
      splat(0x3F800000), result);
  result = builder_->createTriOp(
      spv::OpSelect, type_uint,
      builder_->createBinOp(spv::OpIEqual, type_bool, magnitude, splat(0)),
      splat(0), result);
  if (sign != spv::NoResult) {
    result = uint_op(spv::OpBitwiseOr, result, sign);
  }
  return builder_->createUnaryOp(
      spv::OpBitcast, type_float_vectors_[component_count - 1], result);
}

void SpirvShaderTranslator::ProcessVertexFetchInstruction(
    const ParsedVertexFetchInstruction& instr) {
  if (BisectSkipsInstruction()) {
    return;
  }
  UpdateInstructionPredication(instr.is_predicated, instr.predicate_condition);

  uint32_t used_result_components = instr.result.GetUsedResultComponents();
  uint32_t needed_words = xenos::GetVertexFormatNeededWords(
      instr.attributes.data_format, used_result_components);
  // If this is vfetch_full, the address may still be needed for vfetch_mini -
  // don't exit before calculating the address.
  if (!needed_words && instr.is_mini_fetch) {
    // Nothing to load - just constant 0/1 writes, or the swizzle includes only
    // components that don't exist in the format (writing zero instead of them).
    // Unpacking assumes at least some word is needed.
    StoreResult(instr.result, spv::NoResult);
    return;
  }

  EnsureBuildPointAvailable();

  uint32_t fetch_constant_word_0_index = instr.operands[1].storage_index << 1;
  uint32_t fetch_constant_word_1_index = fetch_constant_word_0_index + 1;

  // Load the second fetch constant word up front - it holds the endianness
  // (bits 0:1) for the swap below and the buffer size in words (bits 2:25) used
  // for bound checking here.
  id_vector_temp_.clear();
  // The only element of the fetch constant buffer.
  id_vector_temp_.push_back(const_int_0_);
  // Vector index.
  id_vector_temp_.push_back(
      builder_->makeIntConstant(int(fetch_constant_word_1_index >> 2)));
  // Component index.
  id_vector_temp_.push_back(
      builder_->makeIntConstant(int(fetch_constant_word_1_index & 3)));
  spv::Id fetch_constant_word_1 = builder_->createLoad(
      builder_->createAccessChain(spv::StorageClassUniform,
                                  uniform_fetch_constants_, id_vector_temp_),
      spv::NoPrecision);

  spv::Id address;
  // Exclusive end of the fetch buffer in dwords (base + size). Words at or past
  // it read as 0, like the hardware clamping out-of-bounds lanes.
  spv::Id fetch_end;
  if (instr.is_mini_fetch) {
    // `base + index * stride` and the end bound loaded by vfetch_full.
    address = builder_->createLoad(var_main_vfetch_address_, spv::NoPrecision);
    fetch_end = builder_->createLoad(var_main_vfetch_bound_, spv::NoPrecision);
  } else {
    // Get the base address in dwords from the bits 2:31 of the first fetch
    // constant word.
    id_vector_temp_.clear();
    // The only element of the fetch constant buffer.
    id_vector_temp_.push_back(const_int_0_);
    // Vector index.
    id_vector_temp_.push_back(
        builder_->makeIntConstant(int(fetch_constant_word_0_index >> 2)));
    // Component index.
    id_vector_temp_.push_back(
        builder_->makeIntConstant(int(fetch_constant_word_0_index & 3)));
    spv::Id fetch_constant_word_0 = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform,
                                    uniform_fetch_constants_, id_vector_temp_),
        spv::NoPrecision);
    // TODO(Triang3l): Verify the fetch constant type (that it's a vertex fetch,
    // not a texture fetch) here instead of dropping draws with invalid vertex
    // fetch constants on the CPU when proper bound checks are added - vfetch
    // may be conditional, so fetch constants may also be used conditionally.
    // Mask to physical, in dwords - the guest may use a mirror window.
    address = builder_->createUnaryOp(
        spv::OpBitcast, type_int_,
        builder_->createBinOp(
            spv::OpBitwiseAnd, type_uint_,
            builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                                  fetch_constant_word_0,
                                  builder_->makeUintConstant(2)),
            builder_->makeUintConstant(0x1FFFFFFF >> 2)));
    // address is the base now. The exclusive end is base + size (size in words
    // in bits 2:25 of the second word). Store it for the subsequent
    // vfetch_mini, which reuses this fetch constant.
    fetch_end = builder_->createBinOp(
        spv::OpIAdd, type_int_, address,
        builder_->createUnaryOp(
            spv::OpBitcast, type_int_,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint_,
                builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                                      fetch_constant_word_1,
                                      builder_->makeUintConstant(2)),
                builder_->makeUintConstant((uint32_t(1) << 24) - 1))));
    builder_->createStore(fetch_end, var_main_vfetch_bound_);
    if (instr.attributes.stride) {
      // Convert the index to an integer by flooring or by rounding to the
      // nearest (as floor(index + 0.5) because rounding to the nearest even
      // makes no sense for addressing, both 1.5 and 2.5 would be 2).
      spv::Id index = GetOperandComponents(
          LoadOperandStorage(instr.operands[0]), instr.operands[0], 0b0001);
      if (instr.attributes.is_index_rounded) {
        index = builder_->createNoContractionBinOp(
            spv::OpFAdd, type_float_, index, builder_->makeFloatConstant(0.5f));
      }
      index = builder_->createUnaryOp(
          spv::OpConvertFToS, type_int_,
          builder_->createUnaryBuiltinCall(type_float_, ext_inst_glsl_std_450_,
                                           GLSLstd450Floor, index));
      if (instr.attributes.stride > 1) {
        index = builder_->createBinOp(
            spv::OpIMul, type_int_, index,
            builder_->makeIntConstant(int(instr.attributes.stride)));
      }
      address = builder_->createBinOp(spv::OpIAdd, type_int_, address, index);
    }
    // Store the address for the subsequent vfetch_mini.
    builder_->createStore(address, var_main_vfetch_address_);
  }

  if (!needed_words) {
    // The vfetch_full address has been loaded for the subsequent vfetch_mini,
    // but there's no data to load.
    StoreResult(instr.result, spv::NoResult);
    return;
  }

  // Load the needed words.
  unsigned int word_composite_indices[4] = {};
  spv::Id word_composite_constituents[4];
  uint32_t word_count = 0;
  uint32_t words_remaining = needed_words;
  uint32_t word_index;
  while (xe::bit_scan_forward(words_remaining, &word_index)) {
    words_remaining &= ~(1 << word_index);
    spv::Id word_address = address;
    // Add the word offset from the instruction (signed), plus the offset of the
    // word within the element.
    int32_t word_offset = instr.attributes.offset + word_index;
    if (word_offset) {
      word_address =
          builder_->createBinOp(spv::OpIAdd, type_int_, word_address,
                                builder_->makeIntConstant(int(word_offset)));
    }
    word_composite_indices[word_index] = word_count;
    // Words at or past the end of the fetch buffer read as 0, matching the
    // hardware's bounds clamping. Games rely on this - e.g. an over-allocated
    // quad-list particle draw whose inactive vertices fetch 0 and collapse to a
    // degenerate (zero-area) primitive instead of exploding to garbage.
    spv::Id loaded_word = LoadUint32FromSharedMemory(word_address);
    spv::Id word_in_bounds = builder_->createBinOp(spv::OpULessThan, type_bool_,
                                                   word_address, fetch_end);
    word_composite_constituents[word_count++] = builder_->createTriOp(
        spv::OpSelect, type_uint_, word_in_bounds, loaded_word, const_uint_0_);
  }
  spv::Id words;
  if (word_count > 1) {
    // Copying from the array to id_vector_temp_ now, not in the loop above,
    // because of the LoadUint32FromSharedMemory call (potentially using
    // id_vector_temp_ internally).
    id_vector_temp_.clear();
    id_vector_temp_.insert(id_vector_temp_.cend(), word_composite_constituents,
                           word_composite_constituents + word_count);
    words = builder_->createCompositeConstruct(
        type_uint_vectors_[word_count - 1], id_vector_temp_);
  } else {
    words = word_composite_constituents[0];
  }

  // Endian swap the words, getting the endianness from bits 0:1 of the second
  // fetch constant word (loaded above).
  words = EndianSwap32Uint(
      words, builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                   fetch_constant_word_1,
                                   builder_->makeUintConstant(0b11)));

  spv::Id result = spv::NoResult;

  // Convert the format.
  uint32_t used_format_components =
      used_result_components & ((1 << xenos::GetVertexFormatComponentCount(
                                     instr.attributes.data_format)) -
                                1);
  // If needed_words is not zero (checked in the beginning), this must not be
  // zero too. For simplicity, it's assumed that something will be unpacked
  // here.
  assert_not_zero(used_format_components);
  uint32_t used_format_component_count = xe::bit_count(used_format_components);
  spv::Id result_type = type_float_vectors_[used_format_component_count - 1];
  bool format_is_packed = false;
  int packed_widths[4] = {}, packed_offsets[4] = {};
  uint32_t packed_words[4] = {};
  switch (instr.attributes.data_format) {
    case xenos::VertexFormat::k_8_8_8_8:
      format_is_packed = true;
      packed_widths[0] = packed_widths[1] = packed_widths[2] =
          packed_widths[3] = 8;
      packed_offsets[1] = 8;
      packed_offsets[2] = 16;
      packed_offsets[3] = 24;
      break;
    case xenos::VertexFormat::k_2_10_10_10:
      format_is_packed = true;
      packed_widths[0] = packed_widths[1] = packed_widths[2] = 10;
      packed_widths[3] = 2;
      packed_offsets[1] = 10;
      packed_offsets[2] = 20;
      packed_offsets[3] = 30;
      break;
    case xenos::VertexFormat::k_10_11_11:
      format_is_packed = true;
      packed_widths[0] = packed_widths[1] = 11;
      packed_widths[2] = 10;
      packed_offsets[1] = 11;
      packed_offsets[2] = 22;
      break;
    case xenos::VertexFormat::k_11_11_10:
      format_is_packed = true;
      packed_widths[0] = 10;
      packed_widths[1] = packed_widths[2] = 11;
      packed_offsets[1] = 10;
      packed_offsets[2] = 21;
      break;
    case xenos::VertexFormat::k_16_16:
      format_is_packed = true;
      packed_widths[0] = packed_widths[1] = 16;
      packed_offsets[1] = 16;
      break;
    case xenos::VertexFormat::k_16_16_16_16:
      format_is_packed = true;
      packed_widths[0] = packed_widths[1] = packed_widths[2] =
          packed_widths[3] = 16;
      packed_offsets[1] = packed_offsets[3] = 16;
      packed_words[2] = packed_words[3] = 1;
      break;

    case xenos::VertexFormat::k_16_16_FLOAT:
    case xenos::VertexFormat::k_16_16_16_16_FLOAT: {
      // Xbox 360 float16 has no infinity or NaN, exponent 31 is a large finite
      // value.
      spv::Id word_needed_component_values[2] = {};
      for (uint32_t i = 0; i < 2; ++i) {
        uint32_t word_needed_components =
            (used_format_components >> (i * 2)) & 0b11;
        if (!word_needed_components) {
          continue;
        }
        spv::Id word;
        if (word_count > 1) {
          word = builder_->createCompositeExtract(words, type_uint_,
                                                  word_composite_indices[i]);
        } else {
          word = words;
        }
        word = UnpackFloat16x2ExtendedRange(word);
        if (word_needed_components != 0b11) {
          // If only one of two components is needed, extract it.
          word = builder_->createCompositeExtract(
              word, type_float_, (word_needed_components & 0b01) ? 0 : 1);
        }
        word_needed_component_values[i] = word;
      }
      if (word_needed_component_values[1] == spv::NoResult) {
        result = word_needed_component_values[0];
      } else if (word_needed_component_values[0] == spv::NoResult) {
        result = word_needed_component_values[1];
      } else {
        // Bypassing the assertion in spv::Builder::createCompositeConstruct as
        // of November 5, 2020 - can construct vectors by concatenating vectors,
        // not just from individual scalars.
        std::unique_ptr<spv::Instruction> composite_construct_op =
            std::make_unique<spv::Instruction>(builder_->getUniqueId(),
                                               result_type,
                                               spv::OpCompositeConstruct);
        composite_construct_op->addIdOperand(word_needed_component_values[0]);
        composite_construct_op->addIdOperand(word_needed_component_values[1]);
        result = composite_construct_op->getResultId();
        builder_->getBuildPoint()->addInstruction(
            std::move(composite_construct_op));
      }
    } break;

    case xenos::VertexFormat::k_32:
    case xenos::VertexFormat::k_32_32:
    case xenos::VertexFormat::k_32_32_32_32:
      format_is_packed = true;
      for (uint32_t i = 0; i < 4; ++i) {
        packed_widths[i] = 32;
        packed_words[i] = i;
      }
      break;

    case xenos::VertexFormat::k_32_FLOAT:
    case xenos::VertexFormat::k_32_32_FLOAT:
    case xenos::VertexFormat::k_32_32_32_32_FLOAT:
    case xenos::VertexFormat::k_32_32_32_FLOAT:
      assert_true(used_format_components == needed_words);
      result = builder_->createUnaryOp(
          spv::OpBitcast, type_float_vectors_[word_count - 1], words);
      break;

    default:
      assert_unhandled_case(instr.attributes.data_format);
  }

  if (format_is_packed) {
    assert_true(result == spv::NoResult);
    // Extract the components from the words as individual ints or uints.
    if (instr.attributes.is_signed) {
      // Sign-extending extraction - in GLSL the sign-extending overload accepts
      // int.
      words = builder_->createUnaryOp(spv::OpBitcast,
                                      type_int_vectors_[word_count - 1], words);
    }
    int extracted_widths[4] = {};
    spv::Id extracted_components[4] = {};
    uint32_t extracted_component_count = 0;
    unsigned int extraction_word_current_index = UINT_MAX;
    // Default is `words` itself if 1 word loaded.
    spv::Id extraction_word_current = words;
    for (uint32_t i = 0; i < 4; ++i) {
      if (!(used_format_components & (1 << i))) {
        continue;
      }
      if (word_count > 1) {
        unsigned int extraction_word_new_index =
            word_composite_indices[packed_words[i]];
        if (extraction_word_current_index != extraction_word_new_index) {
          extraction_word_current_index = extraction_word_new_index;
          extraction_word_current = builder_->createCompositeExtract(
              words, instr.attributes.is_signed ? type_int_ : type_uint_,
              extraction_word_new_index);
        }
      }
      int extraction_width = packed_widths[i];
      assert_not_zero(extraction_width);
      extracted_widths[extracted_component_count] = extraction_width;
      extracted_components[extracted_component_count] =
          extraction_width < 32
              ? builder_->createTriOp(
                    instr.attributes.is_signed ? spv::OpBitFieldSExtract
                                               : spv::OpBitFieldUExtract,
                    instr.attributes.is_signed ? type_int_ : type_uint_,
                    extraction_word_current,
                    builder_->makeIntConstant(packed_offsets[i]),
                    builder_->makeIntConstant(extraction_width))
              : extraction_word_current;
      ++extracted_component_count;
    }
    // Combine extracted components into a vector.
    assert_true(extracted_component_count == used_format_component_count);
    if (used_format_component_count > 1) {
      id_vector_temp_.clear();
      id_vector_temp_.insert(
          id_vector_temp_.cend(), extracted_components,
          extracted_components + used_format_component_count);
      result = builder_->createCompositeConstruct(
          instr.attributes.is_signed
              ? type_int_vectors_[used_format_component_count - 1]
              : type_uint_vectors_[used_format_component_count - 1],
          id_vector_temp_);
    } else {
      result = extracted_components[0];
    }
    if (instr.attributes.is_integer) {
      result = builder_->createUnaryOp(
          instr.attributes.is_signed ? spv::OpConvertSToF : spv::OpConvertUToF,
          result_type, result);
    } else {
      result = NormalizedToFloat(result, instr.attributes.is_signed,
                                 extracted_widths, used_format_component_count);
    }
  }

  if (result != spv::NoResult) {
    // Apply the exponent bias.
    if (instr.attributes.exp_adjust) {
      spv::Id adjusted_type = builder_->getTypeId(result);
      result = builder_->createNoContractionBinOp(
          builder_->isVectorType(adjusted_type) ? spv::OpVectorTimesScalar
                                                : spv::OpFMul,
          adjusted_type, result,
          builder_->makeFloatConstant(
              std::ldexp(1.0f, instr.attributes.exp_adjust)));
    }

    // If any components not present in the format were requested, pad the
    // resulting vector with zeros.
    uint32_t used_missing_components =
        used_result_components & ~used_format_components;
    if (used_missing_components) {
      // Bypassing the assertion in spv::Builder::createCompositeConstruct as of
      // November 5, 2020 - can construct vectors by concatenating vectors, not
      // just from individual scalars.
      std::unique_ptr<spv::Instruction> composite_construct_op =
          std::make_unique<spv::Instruction>(
              builder_->getUniqueId(),
              type_float_vectors_[xe::bit_count(used_result_components) - 1],
              spv::OpCompositeConstruct);
      composite_construct_op->addIdOperand(result);
      composite_construct_op->addIdOperand(
          const_float_vectors_0_[xe::bit_count(used_missing_components) - 1]);
      result = composite_construct_op->getResultId();
      builder_->getBuildPoint()->addInstruction(
          std::move(composite_construct_op));
    }
  }
  StoreResult(instr.result, result);
  BisectSnapshotAfterInstruction();
}

spv::Id SpirvShaderTranslator::ClampStackedLayer(spv::Id layer,
                                                 spv::Id layer_count,
                                                 spv::Id clamp_mode) {
  auto is_mode = [&](xenos::ClampMode mode) {
    return builder_->createBinOp(spv::OpIEqual, type_bool_, clamp_mode,
                                 builder_->makeUintConstant(uint32_t(mode)));
  };
  spv::Id is_repeat = is_mode(xenos::ClampMode::kRepeat);
  spv::Id is_mirrored_repeat = is_mode(xenos::ClampMode::kMirroredRepeat);
  spv::Id last_layer = builder_->createNoContractionBinOp(
      spv::OpFSub, type_float_, layer_count, const_float_1_);
  // -1 mirrors to 0.
  spv::Id mirrored_once = builder_->createBinBuiltinCall(
      type_float_, ext_inst_glsl_std_450_, GLSLstd450FMax, layer,
      builder_->createNoContractionBinOp(
          spv::OpFSub, type_float_, builder_->makeFloatConstant(-1.0f), layer));
  // One modulo for both repeating modes. The mirroring doesn't change layers
  // below the count, which is all that a period of the count gives.
  spv::Id count_double = builder_->createNoContractionBinOp(
      spv::OpFAdd, type_float_, layer_count, layer_count);
  spv::Id period =
      builder_->createTriOp(spv::OpSelect, type_float_, is_mirrored_repeat,
                            count_double, layer_count);
  // The 0.5 keeps the rounding of the division from changing the floor.
  spv::Id period_index = builder_->createUnaryBuiltinCall(
      type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
      builder_->createNoContractionBinOp(
          spv::OpFDiv, type_float_,
          builder_->createNoContractionBinOp(spv::OpFAdd, type_float_, layer,
                                             builder_->makeFloatConstant(0.5f)),
          period));
  spv::Id phase = builder_->createNoContractionBinOp(
      spv::OpFSub, type_float_, layer,
      builder_->createNoContractionBinOp(spv::OpFMul, type_float_, period,
                                         period_index));
  spv::Id repeated = builder_->createBinBuiltinCall(
      type_float_, ext_inst_glsl_std_450_, GLSLstd450FMin, phase,
      builder_->createNoContractionBinOp(
          spv::OpFSub, type_float_,
          builder_->createNoContractionBinOp(spv::OpFSub, type_float_,
                                             count_double, const_float_1_),
          phase));
  spv::Id result = builder_->createTriOp(
      spv::OpSelect, type_float_,
      builder_->createBinOp(
          spv::OpINotEqual, type_bool_,
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, clamp_mode,
                                builder_->makeUintConstant(1)),
          const_uint_0_),
      mirrored_once, layer);
  result = builder_->createTriOp(
      spv::OpSelect, type_float_,
      builder_->createBinOp(spv::OpLogicalOr, type_bool_, is_repeat,
                            is_mirrored_repeat),
      repeated, result);
  return builder_->createTriBuiltinCall(type_float_, ext_inst_glsl_std_450_,
                                        GLSLstd450NClamp, result,
                                        const_float_0_, last_layer);
}

void SpirvShaderTranslator::ProcessTextureFetchInstruction(
    const ParsedTextureFetchInstruction& guest_instr) {
  if (BisectSkipsInstruction()) {
    return;
  }
  // 2D fetches binding 3D textures too, and in the modifications for 3D and
  // stacked textures, fetched as 3D with Z from the third source component.
  bool fetch_2d_binds_3d =
      guest_instr.dimension == xenos::FetchOpDimension::k2D &&
      (guest_instr.opcode == ucode::FetchOpcode::kTextureFetch ||
       guest_instr.opcode == ucode::FetchOpcode::kGetTextureComputedLod) &&
      AreFetches2DAs3DPossible();
  ParsedTextureFetchInstruction instr = guest_instr;
  if (fetch_2d_binds_3d && AreFetches2DAs3D()) {
    instr.dimension = xenos::FetchOpDimension::k3DOrStacked;
    instr.operands[0].component_count = 3;
  }
  // With subgroup votes, a predicated fetch taking gradients from the
  // coordinates runs for the whole subgroup if any lane passes, so the
  // gradients come from the whole quad, and only the passing lanes store the
  // result.
  bool whole_quad_fetch =
      instr.is_predicated && is_pixel_shader() && UsesSubgroupVotes() &&
      (instr.opcode == ucode::FetchOpcode::kGetTextureGradients ||
       ((instr.opcode == ucode::FetchOpcode::kTextureFetch ||
         instr.opcode == ucode::FetchOpcode::kGetTextureComputedLod ||
         instr.opcode == ucode::FetchOpcode::kGetTextureBorderColorFrac) &&
        TextureFetchUsesComputedLod(instr)));
  UpdateInstructionPredication(
      instr.is_predicated, instr.predicate_condition,
      whole_quad_fetch ? PredicateVote::kAny : PredicateVote::kPerLane);
  auto store_result = [&](spv::Id value) {
    if (!whole_quad_fetch) {
      StoreResult(instr.result, value);
      return;
    }
    spv::Id predicate =
        builder_->createLoad(var_main_predicate_, spv::NoPrecision);
    if (!instr.predicate_condition) {
      predicate =
          builder_->createUnaryOp(spv::OpLogicalNot, type_bool_, predicate);
    }
    SpirvBuilder::IfBuilder predicate_if(
        predicate, spv::SelectionControlMaskNone, *builder_);
    StoreResult(instr.result, value);
    predicate_if.makeEndIf();
  };

  EnsureBuildPointAvailable();

  // Handle the instructions for setting the register LOD.
  switch (instr.opcode) {
    case ucode::FetchOpcode::kSetTextureLod:
      builder_->createStore(
          GetOperandComponents(LoadOperandStorage(instr.operands[0]),
                               instr.operands[0], 0b0001),
          var_main_tfetch_lod_);
      return;
    case ucode::FetchOpcode::kSetTextureGradientsHorz:
      builder_->createStore(
          GetOperandComponents(LoadOperandStorage(instr.operands[0]),
                               instr.operands[0], 0b0111),
          var_main_tfetch_gradients_h_);
      return;
    case ucode::FetchOpcode::kSetTextureGradientsVert:
      builder_->createStore(
          GetOperandComponents(LoadOperandStorage(instr.operands[0]),
                               instr.operands[0], 0b0111),
          var_main_tfetch_gradients_v_);
      return;
    default:
      break;
  }

  // Handle instructions that store something.
  uint32_t used_result_components = instr.result.GetUsedResultComponents();
  uint32_t used_result_nonzero_components = instr.GetNonZeroResultComponents();
  switch (instr.opcode) {
    case ucode::FetchOpcode::kTextureFetch:
      break;
    case ucode::FetchOpcode::kGetTextureBorderColorFrac:
      // Cube maps don't use the border.
      if (!cvars::texture_border_color_frac ||
          instr.dimension == xenos::FetchOpDimension::kCube) {
        used_result_nonzero_components = 0;
      }
      break;
    case ucode::FetchOpcode::kGetTextureComputedLod:
      break;
    case ucode::FetchOpcode::kGetTextureGradients:
      break;
    case ucode::FetchOpcode::kGetTextureWeights:
      // FIXME(Triang3l): Currently disregarding the LOD completely in
      // getWeights because the needed code would be very complicated, while
      // getWeights is mostly used for things like PCF of shadow maps, that
      // don't have mips. The LOD would be needed for the mip lerp factor in W
      // of the return value and to choose the LOD where interpolation would
      // take place for XYZ. That would require either implementing the LOD
      // calculation algorithm using the ALU (since the `lod` instruction is
      // limited to pixel shaders and can't be used when there's control flow
      // divergence, unlike explicit gradients), or sampling a texture filled
      // with LOD numbers (easier and more consistent - unclamped LOD doesn't
      // make sense for getWeights anyway). The same applies to offsets.
      used_result_nonzero_components &= ~uint32_t(0b1000);
      break;
    default:
      assert_unhandled_case(instr.opcode);
      EmitTranslationError("Unknown texture fetch operation");
      used_result_nonzero_components = 0;
  }
  uint32_t used_result_component_count = xe::bit_count(used_result_components);
  if (!used_result_nonzero_components) {
    // Nothing to fetch, only constant 0/1 writes - simplify the rest of the
    // function so it doesn't have to handle this case.
    if (used_result_components) {
      store_result(const_float_vectors_0_[used_result_component_count - 1]);
    }
    return;
  }

  spv::Id result[] = {const_float_0_, const_float_0_, const_float_0_,
                      const_float_0_};

  if (instr.opcode == ucode::FetchOpcode::kGetTextureGradients) {
    // Doesn't need the texture, handle separately.
    spv::Id operand_0_storage = LoadOperandStorage(instr.operands[0]);
    bool derivative_function_x_used =
        (used_result_nonzero_components & 0b0011) != 0;
    bool derivative_function_y_used =
        (used_result_nonzero_components & 0b1100) != 0;
    spv::Id derivative_function_x = spv::NoResult;
    spv::Id derivative_function_y = spv::NoResult;
    if (derivative_function_x_used && derivative_function_y_used) {
      spv::Id derivative_function =
          GetOperandComponents(operand_0_storage, instr.operands[0], 0b0011);
      derivative_function_x =
          builder_->createCompositeExtract(derivative_function, type_float_, 0);
      derivative_function_y =
          builder_->createCompositeExtract(derivative_function, type_float_, 1);
    } else {
      if (derivative_function_x_used) {
        derivative_function_x =
            GetOperandComponents(operand_0_storage, instr.operands[0], 0b0001);
      }
      if (derivative_function_y_used) {
        derivative_function_y =
            GetOperandComponents(operand_0_storage, instr.operands[0], 0b0010);
      }
    }
    builder_->addCapability(spv::CapabilityDerivativeControl);
    uint32_t derivative_components_remaining = used_result_nonzero_components;
    uint32_t derivative_component_index;
    while (xe::bit_scan_forward(derivative_components_remaining,
                                &derivative_component_index)) {
      derivative_components_remaining &=
          ~(UINT32_C(1) << derivative_component_index);
      result[derivative_component_index] = builder_->createUnaryOp(
          (derivative_component_index & 0b01) ? DerivativeYOp()
                                              : DerivativeXOp(),
          type_float_,
          (derivative_component_index & 0b10) ? derivative_function_y
                                              : derivative_function_x);
    }
  } else if (instr.opcode == ucode::FetchOpcode::kGetTextureBorderColorFrac) {
    // Doesn't need the texture either.
    TextureBorderColorFrac(instr, result[0], result[1]);
    result[2] = result[1];
    result[3] = result[1];
  } else {
    // kTextureFetch, kGetTextureComputedLod or kGetTextureWeights.

    // Whether to use gradients (implicit or explicit) for LOD calculation.
    bool use_computed_lod = TextureFetchUsesComputedLod(instr);
    if (instr.opcode == ucode::FetchOpcode::kGetTextureComputedLod &&
        (!use_computed_lod || instr.attributes.use_register_gradients)) {
      assert_always();
      EmitTranslationError(
          "getCompTexLOD used with explicit LOD or gradients - contradicts "
          "MSDN",
          false);
      store_result(const_float_vectors_0_[used_result_component_count - 1]);
      return;
    }

    uint32_t fetch_constant_index = instr.operands[1].storage_index;
    uint32_t fetch_constant_word_0_index = 6 * fetch_constant_index;
    xenos::FetchOpDimension coordinate_dimension =
        instr.dimension == xenos::FetchOpDimension::k1D &&
                instr.operands[0].component_count > 1
            ? xenos::FetchOpDimension::k2D
            : instr.dimension;

    // Texel center snap instead of the epsilon (see CanSnapToTexelCenter).
    // The shader also calculates the place within the page from the page table
    // coordinates, so the page must be the one they're in at this host pixel,
    // without the epsilon or the guest pixel center moving it.
    bool point_snap = instr.CanSnapToTexelCenter(use_computed_lod);
    bool is_page_table_fetch =
        point_snap && IsPageTableFetch(current_shader(), instr);
    float point_snap_epsilon =
        (cvars::texture_point_snap || is_page_table_fetch)
            ? 0.0f
            : kPointSnapTextureCoordEpsilon;

    // Coordinate axes from the PsParamGen position. At the guest pixel, they
    // restore the host pixel's place within the guest texel if the texture is
    // the size of the scissor. At the host pixel, they keep a fraction of a
    // guest texel added to the position within the host texel.
    uint32_t guest_pixel_axes = 0;
    uint32_t host_pixel_axes = 0;
    if (instr.opcode == ucode::FetchOpcode::kTextureFetch &&
        instr.dimension == xenos::FetchOpDimension::k2D && is_pixel_shader()) {
      uint32_t position_axes = current_shader().GetTextureFetchAxesFromEntryXY(
          current_instruction_address(), GetPsParamGenInterpolator());
      if (GetCurrentDrawResolutionScaleX() <= 1) {
        position_axes &= ~UINT32_C(0b01);
      }
      if (GetCurrentDrawResolutionScaleY() <= 1) {
        position_axes &= ~UINT32_C(0b10);
      }
      if (IsPsParamGenPositionGuestPixel()) {
        guest_pixel_axes = position_axes;
      } else {
        host_pixel_axes = position_axes;
      }
    }

    // Noise tiled over the screen is drawn at one or more texels per guest
    // pixel and offsets other fetches. Implicit gradients only, as they move
    // with the coordinates.
    bool tiled_noise_possible =
        IsTiledNoiseFetchPossible() && !is_page_table_fetch &&
        instr.opcode == ucode::FetchOpcode::kTextureFetch &&
        instr.dimension == xenos::FetchOpDimension::k2D &&
        !instr.attributes.use_register_gradients &&
        current_shader().DoesTextureFetchResultReachCoordinates(
            current_instruction_address());

    spv::Id sampler = spv::NoResult;
    spv::Id image_2d_array_or_cube_unsigned = spv::NoResult;
    spv::Id image_2d_array_or_cube_signed = spv::NoResult;
    spv::Id image_3d_unsigned = spv::NoResult;
    spv::Id image_3d_signed = spv::NoResult;
    if (instr.opcode != ucode::FetchOpcode::kGetTextureWeights) {
      bool bindings_set_up = true;
      // While GL_ARB_texture_query_lod specifies the value for
      // GL_NEAREST_MIPMAP_NEAREST and GL_LINEAR_MIPMAP_NEAREST minifying
      // functions as rounded (unlike the `lod` instruction in Direct3D 10.1+,
      // which is not defined for point sampling), the XNA assembler doesn't
      // accept MipFilter overrides for getCompTexLOD - probably should be
      // linear only, though not known exactly.
      //
      // 4D5307F2 uses vertex displacement map textures for tessellated models
      // like the beehive tree with explicit LOD with point sampling (they store
      // values packed in two components), however, the fetch constant has
      // anisotropic filtering enabled. However, Direct3D 12 doesn't allow
      // mixing anisotropic and point filtering. Possibly anistropic filtering
      // should be disabled when explicit LOD is used - do this here.
      size_t sampler_index = FindOrAddSamplerBinding(
          fetch_constant_index, instr.attributes.mag_filter,
          instr.attributes.min_filter,
          instr.opcode == ucode::FetchOpcode::kGetTextureComputedLod
              ? xenos::TextureFilter::kLinear
              : instr.attributes.mip_filter,
          use_computed_lod ? instr.attributes.aniso_filter
                           : xenos::AnisoFilter::kDisabled);
      xenos::FetchOpDimension dimension_2d_array_or_cube =
          instr.dimension == xenos::FetchOpDimension::k3DOrStacked
              ? xenos::FetchOpDimension::k2D
              : instr.dimension;
      size_t image_2d_array_or_cube_unsigned_index = FindOrAddTextureBinding(
          fetch_constant_index, dimension_2d_array_or_cube, false);
      size_t image_2d_array_or_cube_signed_index = FindOrAddTextureBinding(
          fetch_constant_index, dimension_2d_array_or_cube, true);
      if (sampler_index == SIZE_MAX ||
          image_2d_array_or_cube_unsigned_index == SIZE_MAX ||
          image_2d_array_or_cube_signed_index == SIZE_MAX) {
        bindings_set_up = false;
      }
      size_t image_3d_unsigned_index = SIZE_MAX;
      size_t image_3d_signed_index = SIZE_MAX;
      // The bindings are the same in all modifications.
      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked ||
          fetch_2d_binds_3d) {
        image_3d_unsigned_index = FindOrAddTextureBinding(
            fetch_constant_index, xenos::FetchOpDimension::k3DOrStacked, false);
        image_3d_signed_index = FindOrAddTextureBinding(
            fetch_constant_index, xenos::FetchOpDimension::k3DOrStacked, true);
        if (image_3d_unsigned_index == SIZE_MAX ||
            image_3d_signed_index == SIZE_MAX) {
          bindings_set_up = false;
        }
      }
      if (!bindings_set_up) {
        // Too many image or sampler bindings used.
        store_result(const_float_vectors_0_[used_result_component_count - 1]);
        return;
      }
      sampler = builder_->createLoad(sampler_bindings_[sampler_index].variable,
                                     spv::NoPrecision);
      const TextureBinding& image_2d_array_or_cube_unsigned_binding =
          texture_bindings_[image_2d_array_or_cube_unsigned_index];
      image_2d_array_or_cube_unsigned = builder_->createLoad(
          image_2d_array_or_cube_unsigned_binding.variable, spv::NoPrecision);
      const TextureBinding& image_2d_array_or_cube_signed_binding =
          texture_bindings_[image_2d_array_or_cube_signed_index];
      image_2d_array_or_cube_signed = builder_->createLoad(
          image_2d_array_or_cube_signed_binding.variable, spv::NoPrecision);
      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
        const TextureBinding& image_3d_unsigned_binding =
            texture_bindings_[image_3d_unsigned_index];
        image_3d_unsigned = builder_->createLoad(
            image_3d_unsigned_binding.variable, spv::NoPrecision);
        const TextureBinding& image_3d_signed_binding =
            texture_bindings_[image_3d_signed_index];
        image_3d_signed = builder_->createLoad(image_3d_signed_binding.variable,
                                               spv::NoPrecision);
      }
    }

    // Get offsets applied to the coordinates before sampling.
    // FIXME(Triang3l): Offsets need to be applied at the LOD being fetched, not
    // at LOD 0. However, since offsets have granularity of 0.5, not 1, on the
    // Xenos, they can't be passed directly as ConstOffset to the image sample
    // instruction (plus-minus 0.5 offsets are very common in games). But
    // offsetting at mip levels is a rare usage case, mostly offsets are used
    // for things like shadow maps and blur, where there are no mips.
    float offset_values[3] = {};
    // MSDN doesn't list offsets as getCompTexLOD parameters.
    if (instr.opcode != ucode::FetchOpcode::kGetTextureComputedLod) {
      // Add a small epsilon to the offset (1.5/4 the fixed-point texture
      // coordinate ULP with 8-bit subtexel precision - shouldn't significantly
      // effect the fixed-point conversion; 1/4 is also not enough with 3x
      // resolution scaling very noticeably on the weapon in 4D5307E6, at least
      // on the Direct3D 12 backend) to resolve ambiguity when fetching
      // point-sampled textures between texels. This applies to both normalized
      // (58410954 Xbox Live Arcade logo, coordinates interpolated between
      // vertices with half-pixel offset) and unnormalized (4D5307E6 lighting
      // G-buffer reading, ps_param_gen pixels) coordinates. On Nvidia Pascal,
      // without this adjustment, blockiness is visible in both cases. Possibly
      // there is a better way, however, an attempt was made to error-correct
      // division by adding the difference between original and re-denormalized
      // coordinates, but on Nvidia, `mul` (on Direct3D 12) and internal
      // multiplication in texture sampling apparently round differently, so
      // `mul` gives a value that would be floored as expected, but the
      // left/upper pixel is still sampled instead.
      const float kRoundingOffset = point_snap ? 0.0f : kTextureCoordEpsilon;
      switch (coordinate_dimension) {
        case xenos::FetchOpDimension::k1D:
          offset_values[0] = instr.attributes.offset_x + kRoundingOffset;
          if (instr.opcode == ucode::FetchOpcode::kGetTextureWeights) {
            // For coordinate lerp factors. This needs to be done separately for
            // point mag/min filters, but they're currently not handled here
            // anyway.
            offset_values[0] -= 0.5f;
          }
          break;
        case xenos::FetchOpDimension::k2D:
          offset_values[0] = instr.attributes.offset_x + kRoundingOffset;
          offset_values[1] = instr.attributes.offset_y + kRoundingOffset;
          if (instr.opcode == ucode::FetchOpcode::kGetTextureWeights) {
            offset_values[0] -= 0.5f;
            offset_values[1] -= 0.5f;
          }
          break;
        case xenos::FetchOpDimension::k3DOrStacked:
          offset_values[0] = instr.attributes.offset_x + kRoundingOffset;
          offset_values[1] = instr.attributes.offset_y + kRoundingOffset;
          offset_values[2] = instr.attributes.offset_z + kRoundingOffset;
          if (instr.opcode == ucode::FetchOpcode::kGetTextureWeights) {
            offset_values[0] -= 0.5f;
            offset_values[1] -= 0.5f;
            offset_values[2] -= 0.5f;
          }
          break;
        case xenos::FetchOpDimension::kCube:
          // Applying the rounding epsilon to cube maps too for potential game
          // passes processing cube map faces themselves.
          offset_values[0] = instr.attributes.offset_x + kRoundingOffset;
          offset_values[1] = instr.attributes.offset_y + kRoundingOffset;
          if (instr.opcode == ucode::FetchOpcode::kGetTextureWeights) {
            offset_values[0] -= 0.5f;
            offset_values[1] -= 0.5f;
            // The logic for ST weights is the same for all faces.
            // FIXME(Triang3l): If LOD calculation is added to getWeights, face
            // offset probably will need to be handled too (if the hardware
            // supports it at all, though MSDN lists OffsetZ in tfetchCube).
          } else {
            offset_values[2] = instr.attributes.offset_z;
          }
          break;
      }
    }
    // The part of the offset that lines the texels up with the pixels is in
    // guest texels. With the PsParamGen position at the host pixel, it's a
    // place within the host texel instead. At the guest pixel, the whole offset
    // is in guest texels, as the shader steps and filters by them.
    std::array<float, 2> alignment_offset =
        GetTextureAlignmentOffset(fetch_constant_index);
    uint32_t position_reached_axes =
        current_shader().GetTextureFetchAxesReachedByEntryXY(
            current_instruction_address(), GetPsParamGenInterpolator());
    for (uint32_t i = 0; i < 2; ++i) {
      if (position_reached_axes & (UINT32_C(1) << i)) {
        alignment_offset[i] =
            IsPsParamGenPositionGuestPixel() ? offset_values[i] : 0.0f;
      }
    }
    uint32_t offsets_not_zero = 0b000;
    for (uint32_t i = 0; i < 3; ++i) {
      if (offset_values[i]) {
        offsets_not_zero |= 1 << i;
      }
    }

    // Fetch constant word usage:
    // - 2: Size (needed only once).
    // - 3: Exponent adjustment (needed only once).
    // - 4: Conditionally for 3D kTextureFetch: stacked texture filtering modes.
    //      Unconditionally LOD kTextureFetch: LOD and gradient exponent bias,
    //      result exponent bias.
    // - 5: Dimensionality (3D or 2D stacked - needed only once).

    // Load the texture size and whether it's 3D or stacked if needed.
    // 1D: X - width.
    // 2D, cube: X - width, Y - height (cube maps probably can be only square,
    //           but for simplicity).
    // 3D: X - width, Y - height, Z - depth.
    uint32_t size_needed_components = 0b000;
    bool data_is_3d_needed = false;
    if (instr.opcode == ucode::FetchOpcode::kGetTextureWeights) {
      // Size needed for denormalization for coordinate lerp factor.
      // FIXME(Triang3l): Currently disregarding the LOD completely in
      // getWeights. However, if the LOD lerp factor and the LOD where filtering
      // would happen are ever calculated, all components of the size may be
      // needed for ALU LOD calculation with normalized coordinates (or, if a
      // texture filled with LOD indices is used, coordinates will need to be
      // normalized as normally).
      if (!instr.attributes.unnormalized_coordinates) {
        switch (coordinate_dimension) {
          case xenos::FetchOpDimension::k1D:
            // Always need size for 1D textures to support wide 1D textures.
            size_needed_components |= 0b0001;
            break;
          case xenos::FetchOpDimension::k2D:
          case xenos::FetchOpDimension::kCube:
            size_needed_components |= used_result_nonzero_components & 0b0011;
            break;
          case xenos::FetchOpDimension::k3DOrStacked:
            size_needed_components |= used_result_nonzero_components & 0b0111;
            break;
        }
      }
    } else {
      // Size needed for normalization (or, for stacked texture layers,
      // denormalization) and for offsets.
      size_needed_components |= offsets_not_zero;
      switch (coordinate_dimension) {
        case xenos::FetchOpDimension::k1D:
          // Always need size for 1D textures to handle wide 1D textures
          // (> 8192 wide) which are mapped to 2D grids. The shader needs
          // the original width to compute the 2D coordinate remapping.
          size_needed_components |= 0b0001;
          break;
        case xenos::FetchOpDimension::k2D:
          // A promoted tfetch1D always needs the size - the interpretation is
          // selected at runtime, and the width feeds the wide 1D remap.
          // The size also gives the register gradients' anisotropy in texels.
          if (instr.dimension == xenos::FetchOpDimension::k1D ||
              instr.attributes.unnormalized_coordinates || point_snap ||
              guest_pixel_axes || host_pixel_axes || tiled_noise_possible ||
              (instr.dimension == xenos::FetchOpDimension::k2D &&
               use_computed_lod && instr.attributes.use_register_gradients)) {
            size_needed_components |= 0b0011;
          }
          break;
        case xenos::FetchOpDimension::k3DOrStacked:
          // Stacked and 3D textures are fetched from different bindings - the
          // check is always needed.
          data_is_3d_needed = true;
          if (instr.attributes.unnormalized_coordinates) {
            // Need to normalize all (if 3D).
            size_needed_components |= 0b0111;
          } else {
            // Need to denormalize Z (if stacked).
            size_needed_components |= 0b0100;
          }
          break;
        case xenos::FetchOpDimension::kCube:
          if (instr.attributes.unnormalized_coordinates) {
            size_needed_components |= 0b0011;
          }
          // The size is not needed for face ID offset.
          size_needed_components &= 0b0011;
          break;
      }
    }
    if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked &&
        size_needed_components) {
      // Stacked and 3D textures have different size packing - need to get
      // whether the texture is 3D unconditionally.
      data_is_3d_needed = true;
    }
    spv::Id data_is_3d = spv::NoResult;
    if (data_is_3d_needed) {
      // Get the data dimensionality from the bits 9:10 of the fetch constant
      // word 5.
      id_vector_temp_.clear();
      id_vector_temp_.push_back(const_int_0_);
      id_vector_temp_.push_back(builder_->makeIntConstant(
          int((fetch_constant_word_0_index + 5) >> 2)));
      id_vector_temp_.push_back(builder_->makeIntConstant(
          int((fetch_constant_word_0_index + 5) & 3)));
      spv::Id fetch_constant_word_5 =
          builder_->createLoad(builder_->createAccessChain(
                                   spv::StorageClassUniform,
                                   uniform_fetch_constants_, id_vector_temp_),
                               spv::NoPrecision);
      spv::Id data_dimension = builder_->createTriOp(
          spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_5,
          builder_->makeUintConstant(9), builder_->makeUintConstant(2));
      data_is_3d = builder_->createBinOp(
          spv::OpIEqual, type_bool_, data_dimension,
          builder_->makeUintConstant(
              static_cast<unsigned int>(xenos::DataDimension::k3D)));
    }
    spv::Id size[3] = {};
    // For 1D textures, we need to save the original uint size before it gets
    // converted to float, so we can check if the texture is "wide" (> 8192).
    spv::Id size_1d_width_minus_1_uint = spv::NoResult;
    if (size_needed_components) {
      // Get the size from the fetch constant word 2.
      id_vector_temp_.clear();
      id_vector_temp_.push_back(const_int_0_);
      id_vector_temp_.push_back(builder_->makeIntConstant(
          int((fetch_constant_word_0_index + 2) >> 2)));
      id_vector_temp_.push_back(builder_->makeIntConstant(
          int((fetch_constant_word_0_index + 2) & 3)));
      spv::Id fetch_constant_word_2 =
          builder_->createLoad(builder_->createAccessChain(
                                   spv::StorageClassUniform,
                                   uniform_fetch_constants_, id_vector_temp_),
                               spv::NoPrecision);
      switch (coordinate_dimension) {
        case xenos::FetchOpDimension::k1D: {
          if (size_needed_components & 0b1) {
            size[0] = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_2,
                const_uint_0_,
                builder_->makeUintConstant(xenos::kTexture1DMaxWidthLog2));
            // Save the uint value for wide 1D texture detection later.
            size_1d_width_minus_1_uint = size[0];
          }
          assert_zero(size_needed_components & 0b110);
        } break;
        case xenos::FetchOpDimension::k2D:
        case xenos::FetchOpDimension::kCube: {
          if (size_needed_components & 0b1) {
            size[0] = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_2,
                const_uint_0_,
                builder_->makeUintConstant(
                    xenos::kTexture2DCubeMaxWidthHeightLog2));
          }
          if (size_needed_components & 0b10) {
            spv::Id width_height_bit_count = builder_->makeUintConstant(
                xenos::kTexture2DCubeMaxWidthHeightLog2);
            size[1] = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_2,
                width_height_bit_count, width_height_bit_count);
          }
          if (instr.dimension == xenos::FetchOpDimension::k1D) {
            // tfetch1D promoted to 2D because of a 2-component source swizzle.
            // The promotion is static (swizzle-only), so the fetch constant
            // may still be an actual 1D texture - select the size
            // interpretation by the runtime dimension (word 5, bits 9-10), and
            // keep the 24-bit width for the wide 1D remap below, which
            // performs its own runtime dimension check.
            assert_true((size_needed_components & 0b11) == 0b11);
            id_vector_temp_.clear();
            id_vector_temp_.push_back(const_int_0_);
            id_vector_temp_.push_back(builder_->makeIntConstant(
                int((fetch_constant_word_0_index + 5) >> 2)));
            id_vector_temp_.push_back(builder_->makeIntConstant(
                int((fetch_constant_word_0_index + 5) & 3)));
            spv::Id fetch_constant_word_5_promoted = builder_->createLoad(
                builder_->createAccessChain(spv::StorageClassUniform,
                                            uniform_fetch_constants_,
                                            id_vector_temp_),
                spv::NoPrecision);
            spv::Id constant_is_1d = builder_->createBinOp(
                spv::OpIEqual, type_bool_,
                builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_,
                                      fetch_constant_word_5_promoted,
                                      builder_->makeUintConstant(9),
                                      builder_->makeUintConstant(2)),
                builder_->makeUintConstant(
                    static_cast<unsigned int>(xenos::DataDimension::k1D)));
            spv::Id width_1d_minus_1 = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_2,
                const_uint_0_,
                builder_->makeUintConstant(xenos::kTexture1DMaxWidthLog2));
            // Height 1 (stored as 0) if actually 1D - the host texture is a
            // single row unless wide, and the wide remap overwrites Y.
            size[0] =
                builder_->createTriOp(spv::OpSelect, type_uint_, constant_is_1d,
                                      width_1d_minus_1, size[0]);
            size[1] =
                builder_->createTriOp(spv::OpSelect, type_uint_, constant_is_1d,
                                      const_uint_0_, size[1]);
            size_1d_width_minus_1_uint = width_1d_minus_1;
          }
          assert_zero(size_needed_components & 0b100);
        } break;
        case xenos::FetchOpDimension::k3DOrStacked: {
          if (size_needed_components & 0b1) {
            spv::Id size_3d =
                builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_,
                                      fetch_constant_word_2, const_uint_0_,
                                      builder_->makeUintConstant(
                                          xenos::kTexture3DMaxWidthHeightLog2));
            spv::Id size_2d = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_2,
                const_uint_0_,
                builder_->makeUintConstant(
                    xenos::kTexture2DCubeMaxWidthHeightLog2));
            assert_true(data_is_3d != spv::NoResult);
            size[0] = builder_->createTriOp(spv::OpSelect, type_uint_,
                                            data_is_3d, size_3d, size_2d);
          }
          if (size_needed_components & 0b10) {
            spv::Id width_height_bit_count_3d =
                builder_->makeUintConstant(xenos::kTexture3DMaxWidthHeightLog2);
            spv::Id size_3d = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_2,
                width_height_bit_count_3d, width_height_bit_count_3d);
            spv::Id width_height_bit_count_2d = builder_->makeUintConstant(
                xenos::kTexture2DCubeMaxWidthHeightLog2);
            spv::Id size_2d = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_2,
                width_height_bit_count_2d, width_height_bit_count_2d);
            assert_true(data_is_3d != spv::NoResult);
            size[1] = builder_->createTriOp(spv::OpSelect, type_uint_,
                                            data_is_3d, size_3d, size_2d);
          }
          if (size_needed_components & 0b100) {
            spv::Id size_3d = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_2,
                builder_->makeUintConstant(xenos::kTexture3DMaxWidthHeightLog2 *
                                           2),
                builder_->makeUintConstant(xenos::kTexture3DMaxDepthLog2));
            spv::Id size_2d = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_2,
                builder_->makeUintConstant(
                    xenos::kTexture2DCubeMaxWidthHeightLog2 * 2),
                builder_->makeUintConstant(xenos::kTexture2DMaxStackDepthLog2));
            assert_true(data_is_3d != spv::NoResult);
            size[2] = builder_->createTriOp(spv::OpSelect, type_uint_,
                                            data_is_3d, size_3d, size_2d);
          }
        } break;
      }
      // HZB reducers in 555308B6 and 5553080B lock the sampler to one mip
      // and address it with unnormalized coordinates. Those coordinates are
      // in the locked mip's grid, but the denominator below was always the
      // base level size, so each reduction after the first read garbage.
      // Limit this to 2D unnormalized fetches with a locked mip. This changes
      // only the denominator.
      spv::Id selected_mip_level = spv::NoResult;
      spv::Id selected_mip_locked = spv::NoResult;
      bool selected_mip_grid_possible =
          instr.opcode == ucode::FetchOpcode::kTextureFetch &&
          instr.dimension == xenos::FetchOpDimension::k2D &&
          instr.attributes.unnormalized_coordinates;
      if (selected_mip_grid_possible) {
        // Word 4 has MipMinLevel in bits 2:5 and MipMaxLevel in bits 6:9.
        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(builder_->makeIntConstant(
            int((fetch_constant_word_0_index + 4) >> 2)));
        id_vector_temp_.push_back(builder_->makeIntConstant(
            int((fetch_constant_word_0_index + 4) & 3)));
        spv::Id fetch_constant_word_4_mips =
            builder_->createLoad(builder_->createAccessChain(
                                     spv::StorageClassUniform,
                                     uniform_fetch_constants_, id_vector_temp_),
                                 spv::NoPrecision);
        spv::Id mip_max_level = builder_->createTriOp(
            spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_4_mips,
            builder_->makeUintConstant(6), builder_->makeUintConstant(4));
        // A MipMinLevel above MipMaxLevel reads MipMaxLevel.
        selected_mip_level = builder_->createBinBuiltinCall(
            type_uint_, ext_inst_glsl_std_450_, GLSLstd450UMin,
            builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_4_mips,
                builder_->makeUintConstant(2), builder_->makeUintConstant(4)),
            mip_max_level);
        selected_mip_locked = builder_->createBinOp(
            spv::OpIEqual, type_bool_, selected_mip_level, mip_max_level);
      }
      {
        uint32_t size_remaining_components = size_needed_components;
        uint32_t size_component_index;
        while (xe::bit_scan_forward(size_remaining_components,
                                    &size_component_index)) {
          size_remaining_components &= ~(UINT32_C(1) << size_component_index);
          spv::Id& size_component_ref = size[size_component_index];
          // Fetch constants store size minus 1 - add 1.
          size_component_ref =
              builder_->createBinOp(spv::OpIAdd, type_uint_, size_component_ref,
                                    builder_->makeUintConstant(1));
          if (selected_mip_locked != spv::NoResult) {
            // max(size >> mip, 1) for non-pow2 textures. Scaling stays
            // unchanged.
            spv::Id selected_mip_size = builder_->createBinBuiltinCall(
                type_uint_, ext_inst_glsl_std_450_, GLSLstd450UMax,
                builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                                      size_component_ref, selected_mip_level),
                builder_->makeUintConstant(1));
            size_component_ref = builder_->createTriOp(
                spv::OpSelect, type_uint_, selected_mip_locked,
                selected_mip_size, size_component_ref);
          }
          // Convert the size to float for multiplication or division.
          size_component_ref = builder_->createUnaryOp(
              spv::OpConvertUToF, type_float_, size_component_ref);
        }
      }
    }

    // Whether this texture is from a resolution-scaled resolve operation.
    spv::Id is_texture_resolve_scaled = spv::NoResult;
    // Whether the size and offset calculations take that into account.
    spv::Id is_texture_resolved = spv::NoResult;
    // A draw at native resolution steps by guest texels.
    if (GetCurrentDrawResolutionScaleX() > 1 ||
        GetCurrentDrawResolutionScaleY() > 1) {
      // Load textures_resolved from system constants.
      id_vector_temp_.clear();
      id_vector_temp_.push_back(
          builder_->makeIntConstant(kSystemConstantTexturesResolved));
      spv::Id textures_resolved =
          builder_->createLoad(builder_->createAccessChain(
                                   spv::StorageClassUniform,
                                   uniform_system_constants_, id_vector_temp_),
                               spv::NoPrecision);
      // Check if this texture is resolved:
      // (textures_resolved >> fetch_constant_index) & 1
      assert_true(fetch_constant_index < 32);
      is_texture_resolve_scaled = builder_->createBinOp(
          spv::OpINotEqual, type_bool_,
          builder_->createBinOp(
              spv::OpBitwiseAnd, type_uint_, textures_resolved,
              builder_->makeUintConstant(UINT32_C(1) << fetch_constant_index)),
          const_uint_0_);
      spv::Id scales_texture_offsets = builder_->createBinOp(
          spv::OpINotEqual, type_bool_,
          builder_->createBinOp(
              spv::OpBitwiseAnd, type_uint_, main_system_constant_flags_,
              builder_->makeUintConstant(kSysFlag_ScaledTextureOffsets)),
          const_uint_0_);
      is_texture_resolved = builder_->createBinOp(spv::OpLogicalAnd, type_bool_,
                                                  is_texture_resolve_scaled,
                                                  scales_texture_offsets);
    }

    // In guest texels, for the host pixel's place within the guest texel.
    spv::Id size_guest[2] = {size[0], size[1]};

    // Scale the size for resolution-scaled textures.
    // When a texture is from a resolve operation (scaled), its actual host
    // dimensions are larger than the guest dimensions in the fetch constant.
    // The size must be scaled so that coordinate normalization and offset
    // calculations use the correct host dimensions.
    if (is_texture_resolved != spv::NoResult && size_needed_components) {
      if (size[0] != spv::NoResult && draw_resolution_scale_x_ > 1) {
        spv::Id scaled_size_x = builder_->createNoContractionBinOp(
            spv::OpFMul, type_float_, size[0],
            builder_->makeFloatConstant(float(draw_resolution_scale_x_)));
        size[0] =
            builder_->createTriOp(spv::OpSelect, type_float_,
                                  is_texture_resolved, scaled_size_x, size[0]);
      }
      if (size[1] != spv::NoResult && draw_resolution_scale_y_ > 1) {
        spv::Id scaled_size_y = builder_->createNoContractionBinOp(
            spv::OpFMul, type_float_, size[1],
            builder_->makeFloatConstant(float(draw_resolution_scale_y_)));
        size[1] =
            builder_->createTriOp(spv::OpSelect, type_float_,
                                  is_texture_resolved, scaled_size_y, size[1]);
      }
      // Z size is not scaled (depth/layers don't change with resolution).
    }

    // FIXME(Triang3l): Mip lerp factor needs to be calculated, and the
    // coordinate lerp factors should be calculated at the mip level texels
    // would be sampled from. That would require some way of calculating the
    // LOD that would be applicable to explicit gradients and vertex shaders.
    // Also, with point sampling, possibly lerp factors need to be 0. W (mip
    // lerp factor) should have been masked out previously because it's not
    // supported currently.
    assert_false(instr.opcode == ucode::FetchOpcode::kGetTextureWeights &&
                 (used_result_nonzero_components & 0b1000));

    // Load the needed original values of the coordinates operand.
    uint32_t coordinates_needed_components =
        instr.opcode == ucode::FetchOpcode::kGetTextureWeights
            ? used_result_nonzero_components
            : ((UINT32_C(1) << xenos::GetFetchOpDimensionComponentCount(
                    coordinate_dimension)) -
               1);
    assert_not_zero(coordinates_needed_components);
    spv::Id coordinates_operand =
        GetOperandComponents(LoadOperandStorage(instr.operands[0]),
                             instr.operands[0], coordinates_needed_components);
    spv::Id coordinates[] = {const_float_0_, const_float_0_, const_float_0_};
    if (xe::bit_count(coordinates_needed_components) > 1) {
      uint32_t coordinates_remaining_components = coordinates_needed_components;
      uint32_t coordinate_component_index;
      uint32_t coordinate_operand_component_index = 0;
      while (xe::bit_scan_forward(coordinates_remaining_components,
                                  &coordinate_component_index)) {
        coordinates_remaining_components &=
            ~(UINT32_C(1) << coordinate_component_index);
        coordinates[coordinate_component_index] =
            builder_->createCompositeExtract(
                coordinates_operand, type_float_,
                coordinate_operand_component_index++);
      }
    } else {
      uint32_t coordinate_component_index;
      xe::bit_scan_forward(coordinates_needed_components,
                           &coordinate_component_index);
      coordinates[coordinate_component_index] = coordinates_operand;
    }
    auto load_integer_scale_bits = [&]() {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(
          builder_->makeIntConstant(kSystemConstantTextureIntegerScaleBits));
      id_vector_temp_.push_back(
          builder_->makeIntConstant(int32_t(fetch_constant_index >> 2)));
      id_vector_temp_.push_back(
          builder_->makeIntConstant(int32_t(fetch_constant_index & 3)));
      return SpecializeTextureState(
          builder_->createLoad(builder_->createAccessChain(
                                   spv::StorageClassUniform,
                                   uniform_system_constants_, id_vector_temp_),
                               spv::NoPrecision),
          offsetof(TextureStateSpecialization, texture_integer_scale_bits) +
              sizeof(uint32_t) * fetch_constant_index);
    };
    // How much the coordinates change from the host pixel to the guest pixel
    // center if they're an unmodified interpolant (see
    // StartFragmentShaderInMain), for picking the guest texel in point sampled
    // fetches.
    spv::Id guest_center_deltas[2] = {};
    // Whether the coordinates step by as many texels per host pixel as on the
    // guest per guest pixel, if tiled_noise_possible.
    spv::Id is_tiled_noise = spv::NoResult;
    // The coordinates at the host pixel, without the offsets, if their bounds
    // in the primitive are available.
    spv::Id coordinates_bounded[2] = {};
    // Whether each coordinate is in the lower of two texels if it's at the
    // boundary between them, not in the higher, if that may be the case.
    spv::Id coordinates_in_lower_texel[2] = {};
    const InstructionOperand& coordinates_operand_info = instr.operands[0];
    bool coordinates_unmodified =
        is_pixel_shader() && point_snap && !is_page_table_fetch &&
        coordinates_operand_info.storage_source ==
            InstructionStorageSource::kRegister &&
        coordinates_operand_info.storage_addressing_mode ==
            InstructionStorageAddressingMode::kAbsolute &&
        coordinates_operand_info.storage_index < xenos::kMaxInterpolators &&
        !coordinates_operand_info.is_absolute_value;
    for (uint32_t i = 0; coordinates_unmodified && i < 2; ++i) {
      SwizzleSource component = coordinates_operand_info.GetComponent(i);
      coordinates_unmodified = component >= SwizzleSource::k0 ||
                               ((main_interpolators_unmodified_ >>
                                 (coordinates_operand_info.storage_index * 4 +
                                  uint32_t(component))) &
                                1);
    }
    auto load_coordinate_bound = [&](SwizzleSource component, uint32_t index) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(
          builder_->makeIntConstant(int(uint32_t(component))));
      return builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassInput,
                                      input_interpolator_bounds_[index],
                                      id_vector_temp_),
          spv::NoPrecision);
    };
    if (coordinates_unmodified && point_snap_epsilon &&
        !coordinates_operand_info.is_negated &&
        coordinates_operand_info.storage_index ==
            GetBoundsInterpolator(GetSpirvShaderModification())) {
      for (uint32_t i = 0; i < 2; ++i) {
        SwizzleSource component = coordinates_operand_info.GetComponent(i);
        if (component < SwizzleSource::k0) {
          coordinates_in_lower_texel[i] =
              builder_->createBinOp(spv::OpFOrdGreaterThan, type_bool_,
                                    load_coordinate_bound(component, 0),
                                    load_coordinate_bound(component, 1));
        }
      }
    }
    bool coordinates_interpolated =
        coordinates_unmodified &&
        var_main_interpolator_guest_center_deltas_[coordinates_operand_info
                                                       .storage_index] !=
            spv::NoResult;
    if (coordinates_interpolated) {
      spv::Id guest_center_delta = builder_->createLoad(
          var_main_interpolator_guest_center_deltas_[coordinates_operand_info
                                                         .storage_index],
          spv::NoPrecision);
      for (uint32_t i = 0; i < 2; ++i) {
        SwizzleSource component = coordinates_operand_info.GetComponent(i);
        if (component >= SwizzleSource::k0) {
          guest_center_deltas[i] = const_float_0_;
          continue;
        }
        guest_center_deltas[i] = builder_->createCompositeExtract(
            guest_center_delta, type_float_, uint32_t(component));
        if (coordinates_operand_info.is_negated) {
          guest_center_deltas[i] = builder_->createUnaryOp(
              spv::OpFNegate, type_float_, guest_center_deltas[i]);
        }
      }
      if (coordinates_operand_info.storage_index ==
          GetBoundsInterpolator(GetSpirvShaderModification())) {
        coordinates_bounded[0] = coordinates[0];
        coordinates_bounded[1] = coordinates[1];
      }
    }

    // Resolution scale doesn't need reverting for texture weights - weights are
    // calculated from fractional parts of coordinates which are
    // scale-independent.

    if (instr.opcode == ucode::FetchOpcode::kGetTextureWeights) {
      // FIXME(Triang3l): Filtering modes should possibly be taken into account,
      // but for simplicity, not doing that - from a high level point of view,
      // would be useless to get weights that will always be zero.
      uint32_t coordinates_remaining_components = coordinates_needed_components;
      uint32_t coordinate_component_index;
      while (xe::bit_scan_forward(coordinates_remaining_components,
                                  &coordinate_component_index)) {
        coordinates_remaining_components &=
            ~(UINT32_C(1) << coordinate_component_index);
        spv::Id result_component = coordinates[coordinate_component_index];
        // Need unnormalized coordinates.
        if (!instr.attributes.unnormalized_coordinates) {
          spv::Id size_component = size[coordinate_component_index];
          assert_true(size_component != spv::NoResult);
          result_component = builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_, result_component, size_component);
        }
        float component_offset = offset_values[coordinate_component_index];
        if (component_offset) {
          result_component = builder_->createNoContractionBinOp(
              spv::OpFAdd, type_float_, result_component,
              builder_->makeFloatConstant(component_offset));
        }
        // 0.5 has already been subtracted via offsets previously.
        result_component = builder_->createUnaryBuiltinCall(
            type_float_, ext_inst_glsl_std_450_, GLSLstd450Fract,
            result_component);
        result[coordinate_component_index] = result_component;
      }
    } else {
      // kTextureFetch or kGetTextureComputedLod.

      // The original X coordinate, for wide 1D textures that need it in texels
      // without the loss of precision caused by normalization.
      spv::Id coordinate_x_original = coordinates[0];

      // Normalize the XY coordinates, and apply the offset. When the texture
      // is resolution-scaled, size has already been scaled up to host texels
      // above so dividing the offset by it yields a 1-host-texel step. The
      // alignment part of the offset stays in guest texels.
      for (uint32_t i = 0;
           i <= uint32_t(coordinate_dimension != xenos::FetchOpDimension::k1D);
           ++i) {
        spv::Id& coordinate_ref = coordinates[i];
        spv::Id component_offset =
            offset_values[i] ? builder_->makeFloatConstant(offset_values[i])
                             : spv::NoResult;
        uint32_t axis_texture_scale =
            i ? draw_resolution_scale_y_ : draw_resolution_scale_x_;
        if (component_offset != spv::NoResult && alignment_offset[i] &&
            is_texture_resolved != spv::NoResult && axis_texture_scale > 1) {
          component_offset = builder_->createTriOp(
              spv::OpSelect, type_float_, is_texture_resolved,
              builder_->makeFloatConstant(offset_values[i] +
                                          alignment_offset[i] *
                                              float(axis_texture_scale - 1)),
              component_offset);
        }
        spv::Id size_component = size[i];
        if (instr.attributes.unnormalized_coordinates) {
          // Convert the guest-texel coord to host texels for resolution-
          // scaled textures, since size below is in host texels. Done before
          // the offset add so the offset stays at 1 host texel rather than
          // being multiplied with the coord.
          if (is_texture_resolved != spv::NoResult &&
              ((i == 0 && draw_resolution_scale_x_ > 1) ||
               (i == 1 && draw_resolution_scale_y_ > 1))) {
            float scale = (i == 0) ? float(draw_resolution_scale_x_)
                                   : float(draw_resolution_scale_y_);
            spv::Id scaled_coord = builder_->createNoContractionBinOp(
                spv::OpFMul, type_float_, coordinate_ref,
                builder_->makeFloatConstant(scale));
            coordinate_ref = builder_->createTriOp(
                spv::OpSelect, type_float_, is_texture_resolved, scaled_coord,
                coordinate_ref);
          }
          if (component_offset != spv::NoResult) {
            coordinate_ref = builder_->createNoContractionBinOp(
                spv::OpFAdd, type_float_, coordinate_ref, component_offset);
          }
          assert_true(size_component != spv::NoResult);
          coordinate_ref = builder_->createNoContractionBinOp(
              spv::OpFDiv, type_float_, coordinate_ref, size_component);
        } else {
          if (component_offset != spv::NoResult) {
            assert_true(size_component != spv::NoResult);
            spv::Id component_offset_normalized =
                builder_->createNoContractionBinOp(
                    spv::OpFDiv, type_float_, component_offset, size_component);
            coordinate_ref = builder_->createNoContractionBinOp(
                spv::OpFAdd, type_float_, coordinate_ref,
                component_offset_normalized);
          }
        }
      }
      // Coordinates calculated only from the PsParamGen position truncated to
      // the guest pixel pick the texel the console does, but all host pixels
      // of the guest pixel sample the same place. A texture loaded scaled with
      // the size of the scissor is likely mapped to the pixels one to one, as
      // when rearranging multisampled data, so restore the host pixel's place
      // within the guest texel. A point sampled fetch takes the host texel at
      // that place within the guest texel picked, and a filtered one moves by
      // the host pixel's offset from the guest pixel center.
      if (guest_pixel_axes) {
        id_vector_temp_.clear();
        id_vector_temp_.push_back(
            builder_->makeIntConstant(kSystemConstantTexturesScissorSized));
        spv::Id is_scissor_sized = builder_->createBinOp(
            spv::OpINotEqual, type_bool_,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint_,
                builder_->createLoad(
                    builder_->createAccessChain(spv::StorageClassUniform,
                                                uniform_system_constants_,
                                                id_vector_temp_),
                    spv::NoPrecision),
                builder_->makeUintConstant(UINT32_C(1)
                                           << fetch_constant_index)),
            const_uint_0_);
        // Magnified, as the host texels are as large as the host pixels.
        spv::Id is_point_sampled;
        if (instr.attributes.mag_filter ==
            xenos::TextureFilter::kUseFetchConst) {
          id_vector_temp_.clear();
          id_vector_temp_.push_back(const_int_0_);
          id_vector_temp_.push_back(builder_->makeIntConstant(
              int((fetch_constant_word_0_index + 3) >> 2)));
          id_vector_temp_.push_back(builder_->makeIntConstant(
              int((fetch_constant_word_0_index + 3) & 3)));
          is_point_sampled = builder_->createBinOp(
              spv::OpIEqual, type_bool_,
              builder_->createTriOp(
                  spv::OpBitFieldUExtract, type_uint_,
                  builder_->createLoad(
                      builder_->createAccessChain(spv::StorageClassUniform,
                                                  uniform_fetch_constants_,
                                                  id_vector_temp_),
                      spv::NoPrecision),
                  builder_->makeUintConstant(19),
                  builder_->makeUintConstant(2)),
              builder_->makeUintConstant(
                  uint32_t(xenos::TextureFilter::kPoint)));
        } else {
          is_point_sampled = builder_->makeBoolConstant(
              instr.attributes.mag_filter == xenos::TextureFilter::kPoint);
        }
        assert_true(input_fragment_coordinates_ != spv::NoResult);
        spv::Id const_float_0_5 = builder_->makeFloatConstant(0.5f);
        for (uint32_t i = 0; i < 2; ++i) {
          if (!(guest_pixel_axes & (UINT32_C(1) << i))) {
            continue;
          }
          uint32_t axis_scale = i ? GetCurrentDrawResolutionScaleY()
                                  : GetCurrentDrawResolutionScaleX();
          spv::Id axis_scale_float =
              builder_->makeFloatConstant(float(axis_scale));
          id_vector_temp_.clear();
          id_vector_temp_.push_back(builder_->makeIntConstant(int(i)));
          spv::Id host_pixel = builder_->createUnaryBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
              builder_->createLoad(
                  builder_->createAccessChain(spv::StorageClassInput,
                                              input_fragment_coordinates_,
                                              id_vector_temp_),
                  spv::NoPrecision));
          // The host pixel's place within the guest pixel.
          spv::Id host_subpixel = builder_->createNoContractionBinOp(
              spv::OpFSub, type_float_, host_pixel,
              builder_->createNoContractionBinOp(
                  spv::OpFMul, type_float_,
                  builder_->createUnaryBuiltinCall(
                      type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
                      builder_->createNoContractionBinOp(
                          spv::OpFDiv, type_float_, host_pixel,
                          axis_scale_float)),
                  axis_scale_float));
          assert_true(size_guest[i] != spv::NoResult);
          spv::Id size_host = builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_, size_guest[i], axis_scale_float);
          spv::Id coordinate_guest_texels = builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_, coordinates[i], size_guest[i]);
          // Otherwise the offset already includes the epsilon.
          if (point_snap) {
            coordinate_guest_texels = builder_->createNoContractionBinOp(
                spv::OpFAdd, type_float_, coordinate_guest_texels,
                builder_->makeFloatConstant(kTextureCoordEpsilon));
          }
          spv::Id coordinate_point = builder_->createNoContractionBinOp(
              spv::OpFDiv, type_float_,
              builder_->createNoContractionBinOp(
                  spv::OpFAdd, type_float_,
                  builder_->createNoContractionBinOp(
                      spv::OpFAdd, type_float_,
                      builder_->createNoContractionBinOp(
                          spv::OpFMul, type_float_,
                          builder_->createUnaryBuiltinCall(
                              type_float_, ext_inst_glsl_std_450_,
                              GLSLstd450Floor, coordinate_guest_texels),
                          axis_scale_float),
                      host_subpixel),
                  const_float_0_5),
              size_host);
          spv::Id coordinate_filtered = builder_->createNoContractionBinOp(
              spv::OpFAdd, type_float_, coordinates[i],
              builder_->createNoContractionBinOp(
                  spv::OpFDiv, type_float_,
                  builder_->createNoContractionBinOp(
                      spv::OpFAdd, type_float_, host_subpixel,
                      builder_->makeFloatConstant(0.5f -
                                                  0.5f * float(axis_scale))),
                  size_host));
          coordinates[i] = builder_->createTriOp(
              spv::OpSelect, type_float_, is_scissor_sized,
              builder_->createTriOp(spv::OpSelect, type_float_,
                                    is_point_sampled, coordinate_point,
                                    coordinate_filtered),
              coordinates[i]);
        }
      }
      // The position at the host pixel steps by a fraction of a guest pixel, so
      // coordinates mapping the pixels to the texels one to one step by a host
      // texel. A fraction of a guest texel added to the position, such as half
      // a texel for the texel center, is scaled to host texels with the rest of
      // the coordinate though, and moves the last host pixels of the guest
      // pixel to the next guest texel. Keep the fraction within the host texel,
      // like the offsets, which are in host texels.
      if (host_pixel_axes) {
        assert_true(input_fragment_coordinates_ != spv::NoResult);
        builder_->addCapability(spv::CapabilityDerivativeControl);
        // Above the float error of the coordinates in host texels.
        spv::Id tolerance = builder_->makeFloatConstant(1.0f / 64.0f);
        for (uint32_t i = 0; i < 2; ++i) {
          if (!(host_pixel_axes & (UINT32_C(1) << i))) {
            continue;
          }
          float axis_scale = float(i ? GetCurrentDrawResolutionScaleY()
                                     : GetCurrentDrawResolutionScaleX());
          id_vector_temp_.clear();
          id_vector_temp_.push_back(builder_->makeIntConstant(int(i)));
          spv::Id host_pixel = builder_->createUnaryBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
              builder_->createLoad(
                  builder_->createAccessChain(spv::StorageClassInput,
                                              input_fragment_coordinates_,
                                              id_vector_temp_),
                  spv::NoPrecision));
          assert_true(size[i] != spv::NoResult);
          // From the host pixel to the coordinate without the offset in host
          // texels, the same in the whole quad if the mapping is one to one.
          spv::Id host_texels = builder_->createNoContractionBinOp(
              spv::OpFSub, type_float_,
              builder_->createNoContractionBinOp(
                  spv::OpFSub, type_float_,
                  builder_->createNoContractionBinOp(spv::OpFMul, type_float_,
                                                     coordinates[i], size[i]),
                  builder_->makeFloatConstant(offset_values[i])),
              host_pixel);
          spv::Id is_one_to_one = builder_->createBinOp(
              spv::OpFOrdLessThan, type_bool_,
              builder_->createNoContractionBinOp(
                  spv::OpFAdd, type_float_,
                  builder_->createUnaryBuiltinCall(
                      type_float_, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                      builder_->createUnaryOp(DerivativeXOp(), type_float_,
                                              host_texels)),
                  builder_->createUnaryBuiltinCall(
                      type_float_, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                      builder_->createUnaryOp(DerivativeYOp(), type_float_,
                                              host_texels))),
              tolerance);
          spv::Id guest_texels = builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_, host_texels,
              builder_->makeFloatConstant(1.0f / axis_scale));
          // Near 0 rather than near 1 for whole guest texels.
          spv::Id guest_texel_fraction = builder_->createNoContractionBinOp(
              spv::OpFSub, type_float_, guest_texels,
              builder_->createUnaryBuiltinCall(
                  type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
                  builder_->createNoContractionBinOp(spv::OpFAdd, type_float_,
                                                     guest_texels, tolerance)));
          spv::Id coordinate_kept = builder_->createNoContractionBinOp(
              spv::OpFSub, type_float_, coordinates[i],
              builder_->createNoContractionBinOp(
                  spv::OpFDiv, type_float_,
                  builder_->createNoContractionBinOp(
                      spv::OpFMul, type_float_, guest_texel_fraction,
                      builder_->makeFloatConstant(axis_scale - 1.0f)),
                  size[i]));
          coordinates[i] = builder_->createTriOp(
              spv::OpSelect, type_float_,
              builder_->createBinOp(
                  spv::OpLogicalAnd, type_bool_, is_one_to_one,
                  builder_->createBinOp(spv::OpFOrdGreaterThan, type_bool_,
                                        guest_texel_fraction, tolerance)),
              coordinate_kept, coordinates[i]);
        }
      }
      // Noise tiled over the screen moves by a whole number of texels per guest
      // pixel along each axis. Upscaled, that's a fraction of it per host
      // pixel, so the pattern the noise leaves is stretched, as on the
      // characters' necks in 53510811. Step by as many texels per host pixel as
      // the guest does per guest pixel.
      if (tiled_noise_possible) {
        assert_true(input_fragment_coordinates_ != spv::NoResult);
        builder_->addCapability(spv::CapabilityDerivativeControl);
        // Branching as most textures offsetting other fetches are not noise.
        // The texture state is specialized, so the branch goes away for them.
        spv::Id noise_possible = builder_->createBinOp(
            spv::OpLogicalAnd, type_bool_,
            builder_->createBinOp(
                spv::OpINotEqual, type_bool_,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, type_uint_, load_integer_scale_bits(),
                    builder_->makeUintConstant(UINT32_C(1) << 27)),
                const_uint_0_),
            builder_->createBinOp(
                spv::OpINotEqual, type_bool_,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, type_uint_, main_system_constant_flags_,
                    builder_->makeUintConstant(kSysFlag_ScaledNoiseTextures)),
                const_uint_0_));
        assert_true(is_texture_resolve_scaled != spv::NoResult);
        SpirvBuilder::IfBuilder if_noise_possible(
            builder_->createBinOp(
                spv::OpLogicalAnd, type_bool_, noise_possible,
                builder_->createUnaryOp(spv::OpLogicalNot, type_bool_,
                                        is_texture_resolve_scaled)),
            spv::SelectionControlDontFlattenMask, *builder_);
        is_tiled_noise = builder_->makeBoolConstant(true);
        const float axis_scales[] = {float(GetCurrentDrawResolutionScaleX()),
                                     float(GetCurrentDrawResolutionScaleY())};
        // Above the float error of the coordinates in texels, but small enough
        // for surfaces in the world not to match.
        spv::Id tolerance = builder_->makeFloatConstant(1.0f / 256.0f);
        spv::Id const_float_0_5 = builder_->makeFloatConstant(0.5f);
        spv::Id coordinates_repeated[2];
        for (uint32_t i = 0; i < 2; ++i) {
          assert_true(size[i] != spv::NoResult);
          spv::Id texels = builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_, coordinates[i], size[i]);
          // Per guest pixel along the same and the other axis of the screen.
          spv::Id steps[2];
          for (uint32_t j = 0; j < 2; ++j) {
            steps[j] = builder_->createNoContractionBinOp(
                spv::OpFMul, type_float_,
                builder_->createUnaryOp(
                    (i ^ j) ? DerivativeYOp() : DerivativeXOp(), type_float_,
                    texels),
                builder_->makeFloatConstant(axis_scales[i ^ j]));
          }
          spv::Id step_whole = builder_->createUnaryBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450RoundEven,
              steps[0]);
          spv::Id step_error = builder_->createNoContractionBinOp(
              spv::OpFAdd, type_float_,
              builder_->createUnaryBuiltinCall(
                  type_float_, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                  builder_->createNoContractionBinOp(spv::OpFSub, type_float_,
                                                     steps[0], step_whole)),
              builder_->createUnaryBuiltinCall(type_float_,
                                               ext_inst_glsl_std_450_,
                                               GLSLstd450FAbs, steps[1]));
          is_tiled_noise = builder_->createBinOp(
              spv::OpLogicalAnd, type_bool_, is_tiled_noise,
              builder_->createBinOp(
                  spv::OpLogicalAnd, type_bool_,
                  builder_->createBinOp(spv::OpFOrdNotEqual, type_bool_,
                                        step_whole, const_float_0_),
                  builder_->createBinOp(spv::OpFOrdLessThan, type_bool_,
                                        step_error, tolerance)));
          // Moving with the pixel rather than multiplying the coordinate keeps
          // the place within the texels that the guest samples.
          id_vector_temp_.clear();
          id_vector_temp_.push_back(builder_->makeIntConstant(int(i)));
          spv::Id host_pixel_center = builder_->createNoContractionBinOp(
              spv::OpFAdd, type_float_,
              builder_->createUnaryBuiltinCall(
                  type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
                  builder_->createLoad(
                      builder_->createAccessChain(spv::StorageClassInput,
                                                  input_fragment_coordinates_,
                                                  id_vector_temp_),
                      spv::NoPrecision)),
              const_float_0_5);
          coordinates_repeated[i] = builder_->createNoContractionBinOp(
              spv::OpFAdd, type_float_, coordinates[i],
              builder_->createNoContractionBinOp(
                  spv::OpFDiv, type_float_,
                  builder_->createNoContractionBinOp(
                      spv::OpFMul, type_float_,
                      builder_->createNoContractionBinOp(
                          spv::OpFMul, type_float_, step_whole,
                          builder_->makeFloatConstant((axis_scales[i] - 1.0f) /
                                                      axis_scales[i])),
                      host_pixel_center),
                  size[i]));
        }
        spv::Id guest_center_deltas_repeated[2] = {};
        for (uint32_t i = 0; i < 2; ++i) {
          coordinates_repeated[i] =
              builder_->createTriOp(spv::OpSelect, type_float_, is_tiled_noise,
                                    coordinates_repeated[i], coordinates[i]);
          // Every host pixel takes its own texel.
          if (guest_center_deltas[i] != spv::NoResult) {
            guest_center_deltas_repeated[i] = builder_->createTriOp(
                spv::OpSelect, type_float_, is_tiled_noise, const_float_0_,
                guest_center_deltas[i]);
          }
        }
        if_noise_possible.makeEndIf();
        is_tiled_noise = if_noise_possible.createMergePhi(
            is_tiled_noise, builder_->makeBoolConstant(false));
        for (uint32_t i = 0; i < 2; ++i) {
          coordinates[i] = if_noise_possible.createMergePhi(
              coordinates_repeated[i], coordinates[i]);
          if (guest_center_deltas[i] != spv::NoResult) {
            guest_center_deltas[i] = if_noise_possible.createMergePhi(
                guest_center_deltas_repeated[i], guest_center_deltas[i]);
          }
        }
      }
      // Handle wide 1D textures (> 8192 wide) mapped to 2D grids.
      if (instr.dimension == xenos::FetchOpDimension::k1D &&
          size_1d_width_minus_1_uint != spv::NoResult) {
        // Check if the fetch constant's actual dimension is k1D (word 5, bits
        // 9-10). If not, skip wide 1D handling as size bits differ per
        // dimension.
        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(builder_->makeIntConstant(
            int((fetch_constant_word_0_index + 5) >> 2)));
        id_vector_temp_.push_back(builder_->makeIntConstant(
            int((fetch_constant_word_0_index + 5) & 3)));
        spv::Id fetch_constant_word_5_for_1d =
            builder_->createLoad(builder_->createAccessChain(
                                     spv::StorageClassUniform,
                                     uniform_fetch_constants_, id_vector_temp_),
                                 spv::NoPrecision);
        spv::Id data_dimension_1d = builder_->createTriOp(
            spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_5_for_1d,
            builder_->makeUintConstant(9), builder_->makeUintConstant(2));
        spv::Id is_actually_1d = builder_->createBinOp(
            spv::OpIEqual, type_bool_, data_dimension_1d,
            builder_->makeUintConstant(
                static_cast<unsigned int>(xenos::DataDimension::k1D)));

        // Check if wide (> 8192) - only valid if dimension is actually 1D.
        spv::Id max_width_minus_1 =
            builder_->makeUintConstant(xenos::kTexture2DCubeMaxWidthHeight - 1);
        spv::Id is_wide = builder_->createBinOp(spv::OpUGreaterThan, type_bool_,
                                                size_1d_width_minus_1_uint,
                                                max_width_minus_1);
        spv::Id is_wide_1d = builder_->createBinOp(
            spv::OpLogicalAnd, type_bool_, is_actually_1d, is_wide);

        // Only apply remapping if actually 1D and wide.
        SpirvBuilder::IfBuilder if_wide_1d(
            is_wide_1d, spv::SelectionControlDontFlattenMask, *builder_);
        spv::Id coord_x_wide, coord_y_wide;
        {
          // original_width = width_minus_1 + 1
          spv::Id original_width_float = builder_->createUnaryOp(
              spv::OpConvertUToF, type_float_,
              builder_->createBinOp(spv::OpIAdd, type_uint_,
                                    size_1d_width_minus_1_uint,
                                    builder_->makeUintConstant(1)));

          spv::Id row_width_float = builder_->makeFloatConstant(
              float(xenos::kTexture2DCubeMaxWidthHeight));

          // num_rows = min(ceil(original_width / row_width), row cap)
          // The cap matches the texture cache's materialized row cap for
          // index-space widths far larger than the real data.
          spv::Id num_rows = builder_->createBinBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450NMin,
              builder_->createUnaryBuiltinCall(
                  type_float_, ext_inst_glsl_std_450_, GLSLstd450Ceil,
                  builder_->createNoContractionBinOp(spv::OpFDiv, type_float_,
                                                     original_width_float,
                                                     row_width_float)),
              builder_->makeFloatConstant(float(xenos::kTexture1DWideMaxRows)));

          // linear_x = original coordinate in texels + offset.
          spv::Id linear_x = coordinate_x_original;
          if (!instr.attributes.unnormalized_coordinates) {
            linear_x = builder_->createNoContractionBinOp(
                spv::OpFMul, type_float_, linear_x, original_width_float);
          }
          if (offset_values[0]) {
            linear_x = builder_->createNoContractionBinOp(
                spv::OpFAdd, type_float_, linear_x,
                builder_->makeFloatConstant(offset_values[0]));
          }

          // row_index = floor(linear_x / row_width)
          spv::Id row_index = builder_->createUnaryBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
              builder_->createNoContractionBinOp(spv::OpFDiv, type_float_,
                                                 linear_x, row_width_float));

          // x_in_row = linear_x - row_index * row_width
          spv::Id x_in_row = builder_->createNoContractionBinOp(
              spv::OpFSub, type_float_, linear_x,
              builder_->createNoContractionBinOp(spv::OpFMul, type_float_,
                                                 row_index, row_width_float));

          // coord_2d.x = x_in_row / row_width (normalized)
          coord_x_wide = builder_->createNoContractionBinOp(
              spv::OpFDiv, type_float_, x_in_row, row_width_float);

          // coord_2d.y = (row_index + 0.5) / num_rows (normalized) - sample at
          // the center of the row, not its edge. At the edge, linear filtering
          // would blend 50/50 with the previous row (texels 8192 apart), and
          // even point sampling could pick the previous row when
          // (row_index / num_rows) * num_rows rounds to just below row_index.
          coord_y_wide = builder_->createNoContractionBinOp(
              spv::OpFDiv, type_float_,
              builder_->createNoContractionBinOp(
                  spv::OpFAdd, type_float_, row_index,
                  builder_->makeFloatConstant(0.5f)),
              num_rows);
        }
        if_wide_1d.makeEndIf();
        coordinates[0] =
            if_wide_1d.createMergePhi(coord_x_wide, coordinates[0]);
        coordinates[1] =
            if_wide_1d.createMergePhi(coord_y_wide, coordinates[1]);
      }
      spv::Id clamp_z = spv::NoResult;
      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
        // Bits 16:18 of the fetch constant word 0.
        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int(fetch_constant_word_0_index >> 2)));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int(fetch_constant_word_0_index & 3)));
        clamp_z = builder_->createTriOp(
            spv::OpBitFieldUExtract, type_uint_,
            builder_->createLoad(builder_->createAccessChain(
                                     spv::StorageClassUniform,
                                     uniform_fetch_constants_, id_vector_temp_),
                                 spv::NoPrecision),
            builder_->makeUintConstant(16), builder_->makeUintConstant(3));
        spv::Id& z_coordinate_ref = coordinates[2];
        spv::Id z_offset = offset_values[2]
                               ? builder_->makeFloatConstant(offset_values[2])
                               : spv::NoResult;
        spv::Id z_size = size[2];
        if (instr.attributes.unnormalized_coordinates) {
          // The repeat and the mirror clamp modes take unnormalized coordinates
          // as normalized.
          assert_true(z_size != spv::NoResult);
          spv::Id z_is_normalized = builder_->createBinOp(
              spv::OpLogicalOr, type_bool_,
              builder_->createBinOp(spv::OpIEqual, type_bool_, clamp_z,
                                    builder_->makeUintConstant(
                                        uint32_t(xenos::ClampMode::kRepeat))),
              builder_->createBinOp(
                  spv::OpINotEqual, type_bool_,
                  builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, clamp_z,
                                        builder_->makeUintConstant(1)),
                  const_uint_0_));
          z_coordinate_ref = builder_->createTriOp(
              spv::OpSelect, type_float_, z_is_normalized,
              builder_->createNoContractionBinOp(spv::OpFMul, type_float_,
                                                 z_coordinate_ref, z_size),
              z_coordinate_ref);
          // Apply the offset, and normalize the Z coordinate for a 3D texture.
          if (z_offset != spv::NoResult) {
            z_coordinate_ref = builder_->createNoContractionBinOp(
                spv::OpFAdd, type_float_, z_coordinate_ref, z_offset);
          }
          assert_true(data_is_3d != spv::NoResult);
          SpirvBuilder::IfBuilder if_data_is_3d(
              data_is_3d, spv::SelectionControlDontFlattenMask, *builder_);
          spv::Id z_3d;
          {
            z_3d = builder_->createNoContractionBinOp(spv::OpFDiv, type_float_,
                                                      z_coordinate_ref, z_size);
          }
          if_data_is_3d.makeEndIf();
          z_coordinate_ref =
              if_data_is_3d.createMergePhi(z_3d, z_coordinate_ref);
        } else {
          // Denormalize the Z coordinate for a stacked texture, and apply the
          // offset.
          spv::Block& block_dimension_head = *builder_->getBuildPoint();
          spv::Block& block_dimension_merge = builder_->makeNewBlock();
          spv::Block* block_dimension_3d =
              z_offset != spv::NoResult ? &builder_->makeNewBlock() : nullptr;
          spv::Block& block_dimension_stacked = builder_->makeNewBlock();
          builder_->createSelectionMerge(&block_dimension_merge,
                                         spv::SelectionControlDontFlattenMask);
          assert_true(data_is_3d != spv::NoResult);
          builder_->createConditionalBranch(
              data_is_3d,
              block_dimension_3d ? block_dimension_3d : &block_dimension_merge,
              &block_dimension_stacked);
          // 3D case.
          spv::Id z_3d = z_coordinate_ref;
          if (block_dimension_3d) {
            builder_->setBuildPoint(block_dimension_3d);
            if (z_offset != spv::NoResult) {
              assert_true(z_size != spv::NoResult);
              spv::Id z_offset_normalized = builder_->createNoContractionBinOp(
                  spv::OpFDiv, type_float_, z_offset, z_size);
              z_3d = builder_->createNoContractionBinOp(
                  spv::OpFAdd, type_float_, z_3d, z_offset_normalized);
            }
            builder_->createBranch(&block_dimension_merge);
          }
          // Stacked case.
          builder_->setBuildPoint(&block_dimension_stacked);
          spv::Id z_stacked = z_coordinate_ref;
          assert_true(z_size != spv::NoResult);
          z_stacked = builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_, z_stacked, z_size);
          if (z_offset != spv::NoResult) {
            z_stacked = builder_->createNoContractionBinOp(
                spv::OpFAdd, type_float_, z_stacked, z_offset);
          }
          builder_->createBranch(&block_dimension_merge);
          // Select one of the two.
          builder_->setBuildPoint(&block_dimension_merge);
          {
            std::unique_ptr<spv::Instruction> z_phi_op =
                std::make_unique<spv::Instruction>(builder_->getUniqueId(),
                                                   type_float_, spv::OpPhi);
            z_phi_op->addIdOperand(z_3d);
            z_phi_op->addIdOperand((block_dimension_3d ? *block_dimension_3d
                                                       : block_dimension_head)
                                       .getId());
            z_phi_op->addIdOperand(z_stacked);
            z_phi_op->addIdOperand(block_dimension_stacked.getId());
            z_coordinate_ref = z_phi_op->getResultId();
            builder_->getBuildPoint()->addInstruction(std::move(z_phi_op));
          }
        }
      } else if (instr.dimension == xenos::FetchOpDimension::kCube) {
        // Transform the cube coordinates from 2D to 3D.
        // Move SC/TC from 1...2 to -1...1.
        spv::Id const_float_2 = builder_->makeFloatConstant(2.0f);
        spv::Id const_float_minus_3 = builder_->makeFloatConstant(-3.0f);
        for (uint32_t i = 0; i < 2; ++i) {
          coordinates[i] = builder_->createNoContractionBinOp(
              spv::OpFAdd, type_float_,
              builder_->createNoContractionBinOp(spv::OpFMul, type_float_,
                                                 coordinates[i], const_float_2),
              const_float_minus_3);
        }
        // Get the face index (floored, within 0...5 - OpConvertFToU is
        // undefined for out-of-range values, so clamping from both sides
        // manually).
        spv::Id face = coordinates[2];
        if (offset_values[2]) {
          face = builder_->createNoContractionBinOp(
              spv::OpFAdd, type_float_, face,
              builder_->makeFloatConstant(offset_values[2]));
        }
        face = builder_->createUnaryOp(
            spv::OpConvertFToU, type_uint_,
            builder_->createTriBuiltinCall(
                type_float_, ext_inst_glsl_std_450_, GLSLstd450NClamp, face,
                const_float_0_, builder_->makeFloatConstant(5.0f)));
        // Split the face index into the axis and the sign.
        spv::Id const_uint_1 = builder_->makeUintConstant(1);
        spv::Id face_axis = builder_->createBinOp(
            spv::OpShiftRightLogical, type_uint_, face, const_uint_1);
        spv::Id face_is_negative = builder_->createBinOp(
            spv::OpINotEqual, type_bool_,
            builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, face,
                                  const_uint_1),
            const_uint_0_);
        spv::Id face_sign =
            builder_->createTriOp(spv::OpSelect, type_float_, face_is_negative,
                                  builder_->makeFloatConstant(-1.0f),
                                  builder_->makeFloatConstant(1.0f));
        // Remap the axes in a way opposite to the ALU cube instruction.
        spv::Id sc_negated = builder_->createNoContractionUnaryOp(
            spv::OpFNegate, type_float_, coordinates[0]);
        spv::Id tc_negated = builder_->createNoContractionUnaryOp(
            spv::OpFNegate, type_float_, coordinates[1]);
        spv::Block& block_ma_head = *builder_->getBuildPoint();
        spv::Block& block_ma_x = builder_->makeNewBlock();
        spv::Block& block_ma_y = builder_->makeNewBlock();
        spv::Block& block_ma_z = builder_->makeNewBlock();
        spv::Block& block_ma_merge = builder_->makeNewBlock();
        builder_->createSelectionMerge(&block_ma_merge,
                                       spv::SelectionControlMaskNone);
        {
          std::unique_ptr<spv::Instruction> ma_switch_op =
              std::make_unique<spv::Instruction>(spv::OpSwitch);
          ma_switch_op->addIdOperand(face_axis);
          // Make Z the default.
          ma_switch_op->addIdOperand(block_ma_z.getId());
          ma_switch_op->addImmediateOperand(0);
          ma_switch_op->addIdOperand(block_ma_x.getId());
          ma_switch_op->addImmediateOperand(1);
          ma_switch_op->addIdOperand(block_ma_y.getId());
          builder_->getBuildPoint()->addInstruction(std::move(ma_switch_op));
        }
        block_ma_x.addPredecessor(&block_ma_head);
        block_ma_y.addPredecessor(&block_ma_head);
        block_ma_z.addPredecessor(&block_ma_head);
        // X is the major axis case.
        builder_->setBuildPoint(&block_ma_x);
        spv::Id ma_x_y = tc_negated;
        spv::Id ma_x_z =
            builder_->createTriOp(spv::OpSelect, type_float_, face_is_negative,
                                  coordinates[0], sc_negated);
        builder_->createBranch(&block_ma_merge);
        // Y is the major axis case.
        builder_->setBuildPoint(&block_ma_y);
        spv::Id ma_y_x = coordinates[0];
        spv::Id ma_y_z =
            builder_->createTriOp(spv::OpSelect, type_float_, face_is_negative,
                                  tc_negated, coordinates[1]);
        builder_->createBranch(&block_ma_merge);
        // Z is the major axis case.
        builder_->setBuildPoint(&block_ma_z);
        spv::Id ma_z_x =
            builder_->createTriOp(spv::OpSelect, type_float_, face_is_negative,
                                  sc_negated, coordinates[0]);
        spv::Id ma_z_y = tc_negated;
        builder_->createBranch(&block_ma_merge);
        // Gather the coordinate components from the branches.
        builder_->setBuildPoint(&block_ma_merge);
        {
          std::unique_ptr<spv::Instruction> x_phi_op =
              std::make_unique<spv::Instruction>(builder_->getUniqueId(),
                                                 type_float_, spv::OpPhi);
          x_phi_op->addIdOperand(face_sign);
          x_phi_op->addIdOperand(block_ma_x.getId());
          x_phi_op->addIdOperand(ma_y_x);
          x_phi_op->addIdOperand(block_ma_y.getId());
          x_phi_op->addIdOperand(ma_z_x);
          x_phi_op->addIdOperand(block_ma_z.getId());
          coordinates[0] = x_phi_op->getResultId();
          builder_->getBuildPoint()->addInstruction(std::move(x_phi_op));
        }
        {
          std::unique_ptr<spv::Instruction> y_phi_op =
              std::make_unique<spv::Instruction>(builder_->getUniqueId(),
                                                 type_float_, spv::OpPhi);
          y_phi_op->addIdOperand(ma_x_y);
          y_phi_op->addIdOperand(block_ma_x.getId());
          y_phi_op->addIdOperand(face_sign);
          y_phi_op->addIdOperand(block_ma_y.getId());
          y_phi_op->addIdOperand(ma_z_y);
          y_phi_op->addIdOperand(block_ma_z.getId());
          coordinates[1] = y_phi_op->getResultId();
          builder_->getBuildPoint()->addInstruction(std::move(y_phi_op));
        }
        {
          std::unique_ptr<spv::Instruction> z_phi_op =
              std::make_unique<spv::Instruction>(builder_->getUniqueId(),
                                                 type_float_, spv::OpPhi);
          z_phi_op->addIdOperand(ma_x_z);
          z_phi_op->addIdOperand(block_ma_x.getId());
          z_phi_op->addIdOperand(ma_y_z);
          z_phi_op->addIdOperand(block_ma_y.getId());
          z_phi_op->addIdOperand(face_sign);
          z_phi_op->addIdOperand(block_ma_z.getId());
          coordinates[2] = z_phi_op->getResultId();
          builder_->getBuildPoint()->addInstruction(std::move(z_phi_op));
        }
      }

      id_vector_temp_.clear();
      id_vector_temp_.push_back(
          builder_->makeIntConstant(kSystemConstantTextureSwizzledSigns));
      id_vector_temp_.push_back(
          builder_->makeIntConstant(fetch_constant_index >> 4));
      id_vector_temp_.push_back(
          builder_->makeIntConstant((fetch_constant_index >> 2) & 3));
      // All 32 bits containing the values for 4 fetch constants (use
      // OpBitFieldUExtract to get the signednesses for the specific components
      // of this texture).
      spv::Id swizzled_signs_word = SpecializeTextureState(
          builder_->createLoad(builder_->createAccessChain(
                                   spv::StorageClassUniform,
                                   uniform_system_constants_, id_vector_temp_),
                               spv::NoPrecision),
          offsetof(TextureStateSpecialization, texture_swizzled_signs) +
              sizeof(uint32_t) * (fetch_constant_index >> 2));
      uint32_t swizzled_signs_word_offset = 8 * (fetch_constant_index & 3);

      spv::Builder::TextureParameters texture_parameters = {};

      if (instr.opcode == ucode::FetchOpcode::kGetTextureComputedLod) {
        // kGetTextureComputedLod.

        // Check if the signed binding is needs to be accessed rather than the
        // unsigned (if all signednesses are signed).
        spv::Id swizzled_signs_all_signed = builder_->createBinOp(
            spv::OpIEqual, type_bool_,
            builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, swizzled_signs_word,
                builder_->makeUintConstant(swizzled_signs_word_offset),
                builder_->makeUintConstant(8)),
            builder_->makeUintConstant(uint32_t(xenos::TextureSign::kSigned) *
                                       0b01010101));

        // OpImageQueryLod doesn't need the array layer component.
        // So, 3 coordinate components for 3D cube, 2 in other cases (including
        // 1D, which are emulated as 2D arrays).
        // OpSampledImage must be in the same block as where its result is used.
        if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
          // Check if the texture is 3D or stacked.
          assert_true(data_is_3d != spv::NoResult);
          SpirvBuilder::IfBuilder if_data_is_3d(
              data_is_3d, spv::SelectionControlDontFlattenMask, *builder_);
          spv::Id lod_3d;
          {
            // 3D.
            id_vector_temp_.clear();
            for (uint32_t i = 0; i < 3; ++i) {
              id_vector_temp_.push_back(coordinates[i]);
            }
            texture_parameters.coords = builder_->createCompositeConstruct(
                type_float3_, id_vector_temp_);
            lod_3d = QueryTextureLod(texture_parameters, image_3d_unsigned,
                                     image_3d_signed, sampler,
                                     swizzled_signs_all_signed);
          }
          if_data_is_3d.makeBeginElse();
          spv::Id lod_stacked;
          {
            // 2D stacked.
            id_vector_temp_.clear();
            for (uint32_t i = 0; i < 2; ++i) {
              id_vector_temp_.push_back(coordinates[i]);
            }
            texture_parameters.coords = builder_->createCompositeConstruct(
                type_float2_, id_vector_temp_);
            lod_stacked = QueryTextureLod(texture_parameters,
                                          image_2d_array_or_cube_unsigned,
                                          image_2d_array_or_cube_signed,
                                          sampler, swizzled_signs_all_signed);
          }
          if_data_is_3d.makeEndIf();
          result[0] = if_data_is_3d.createMergePhi(lod_3d, lod_stacked);
        } else {
          uint32_t lod_query_coordinate_component_count =
              instr.dimension == xenos::FetchOpDimension::kCube ? 3 : 2;
          id_vector_temp_.clear();
          for (uint32_t i = 0; i < lod_query_coordinate_component_count; ++i) {
            id_vector_temp_.push_back(coordinates[i]);
          }
          texture_parameters.coords = builder_->createCompositeConstruct(
              type_float_vectors_[lod_query_coordinate_component_count - 1],
              id_vector_temp_);
          result[0] = QueryTextureLod(texture_parameters,
                                      image_2d_array_or_cube_unsigned,
                                      image_2d_array_or_cube_signed, sampler,
                                      swizzled_signs_all_signed);
        }
      } else {
        // kTextureFetch.
        assert_true(instr.opcode == ucode::FetchOpcode::kTextureFetch);

        // Extract the signedness for each component of the swizzled result, and
        // get which bindings (unsigned and signed) are needed.
        spv::Id swizzled_signs[4] = {};
        spv::Id result_is_signed[4] = {};
        spv::Id is_all_signed = spv::NoResult;
        spv::Id is_any_signed = spv::NoResult;
        spv::Id const_uint_2 = builder_->makeUintConstant(2);
        spv::Id const_uint_sign_signed =
            builder_->makeUintConstant(uint32_t(xenos::TextureSign::kSigned));
        {
          uint32_t result_remaining_components = used_result_nonzero_components;
          uint32_t result_component_index;
          while (xe::bit_scan_forward(result_remaining_components,
                                      &result_component_index)) {
            result_remaining_components &=
                ~(UINT32_C(1) << result_component_index);
            spv::Id result_component_sign = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, swizzled_signs_word,
                builder_->makeUintConstant(swizzled_signs_word_offset +
                                           2 * result_component_index),
                const_uint_2);
            swizzled_signs[result_component_index] = result_component_sign;
            spv::Id is_component_signed = builder_->createBinOp(
                spv::OpIEqual, type_bool_, result_component_sign,
                const_uint_sign_signed);
            result_is_signed[result_component_index] = is_component_signed;
            if (is_all_signed != spv::NoResult) {
              is_all_signed =
                  builder_->createBinOp(spv::OpLogicalAnd, type_bool_,
                                        is_all_signed, is_component_signed);
            } else {
              is_all_signed = is_component_signed;
            }
            if (is_any_signed != spv::NoResult) {
              is_any_signed =
                  builder_->createBinOp(spv::OpLogicalOr, type_bool_,
                                        is_any_signed, is_component_signed);
            } else {
              is_any_signed = is_component_signed;
            }
          }
        }
        spv::Id is_any_unsigned = builder_->createUnaryOp(
            spv::OpLogicalNot, type_bool_, is_all_signed);

        // Load the fetch constant word 3, needed for result exponent biasing.
        // exp_adjust is in word 3, bits 13:18 (6-bit signed).
        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(builder_->makeIntConstant(
            int((fetch_constant_word_0_index + 3) >> 2)));
        id_vector_temp_.push_back(builder_->makeIntConstant(
            int((fetch_constant_word_0_index + 3) & 3)));
        spv::Id fetch_constant_word_3_signed = builder_->createUnaryOp(
            spv::OpBitcast, type_int_,
            builder_->createLoad(builder_->createAccessChain(
                                     spv::StorageClassUniform,
                                     uniform_fetch_constants_, id_vector_temp_),
                                 spv::NoPrecision));

        // Load the fetch constant word 4, needed unconditionally for LOD
        // biasing, and conditionally for stacked texture filtering.
        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(builder_->makeIntConstant(
            int((fetch_constant_word_0_index + 4) >> 2)));
        id_vector_temp_.push_back(builder_->makeIntConstant(
            int((fetch_constant_word_0_index + 4) & 3)));
        spv::Id fetch_constant_word_4 =
            builder_->createLoad(builder_->createAccessChain(
                                     spv::StorageClassUniform,
                                     uniform_fetch_constants_, id_vector_temp_),
                                 spv::NoPrecision);
        spv::Id fetch_constant_word_4_signed = builder_->createUnaryOp(
            spv::OpBitcast, type_int_, fetch_constant_word_4);

        // The register LOD doesn't bias a vertex shader's computed LOD without
        // register gradients.
        spv::Id lod = TextureFetchLod(
            instr, fetch_constant_word_4_signed,
            instr.attributes.use_computed_lod && !use_computed_lod);

        // Cube and 3D auto-LOD without register gradients use implicit LOD +
        // bias. Explicit cube gradients pick the wrong mip on Vulkan, and
        // explicit 3D gradients of a coordinate that is constant across the
        // quad make NVIDIA return a different texel in one lane of the quad.
        // 1D and 2D keep explicit gradients.
        bool use_lod_bias =
            use_computed_lod && !instr.attributes.use_register_gradients &&
            (instr.dimension == xenos::FetchOpDimension::kCube ||
             instr.dimension == xenos::FetchOpDimension::k3DOrStacked);

        // 2D fetches with register gradients walk their anisotropic
        // footprint in the shader.
        bool register_gradient_walk =
            instr.dimension == xenos::FetchOpDimension::k2D &&
            use_computed_lod && !use_lod_bias &&
            instr.attributes.use_register_gradients;
        // Calculate the gradients for sampling the texture if needed.
        // 2D vectors for k1D (because 1D images are emulated as 2D arrays),
        // k2D.
        // 3D vectors for k3DOrStacked, kCube.
        spv::Id gradients_h = spv::NoResult, gradients_v = spv::NoResult;
        if (use_computed_lod && !use_lod_bias) {
          // The gradient exponent biases of the fetch constant don't affect the
          // LOD.
          spv::Id lod_gradient_scale = builder_->createUnaryBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450Exp2, lod);
          switch (coordinate_dimension) {
            case xenos::FetchOpDimension::k1D: {
              spv::Id gradient_h_x, gradient_v_x;
              spv::Id gradient_h_y, gradient_v_y;
              // Always use automatic gradient computation for 1D textures.
              // For wide 1D textures, coordinates have been remapped to 2D, and
              // register gradients would be in 1D space without accounting for
              // the 2D mapping. For normal 1D textures, coordinates[1] is
              // always 0, so auto gradients give the same result as register
              // gradients (Y gradient will be 0).
              builder_->addCapability(spv::CapabilityDerivativeControl);
              // For wide 1D textures, coordinates[0] and coordinates[1]
              // have been remapped. Compute gradients from both.
              gradient_h_x = builder_->createUnaryOp(
                  DerivativeXOp(), type_float_, coordinates[0]);
              gradient_v_x = builder_->createUnaryOp(
                  DerivativeYOp(), type_float_, coordinates[0]);
              // For wide 1D textures, also compute Y gradients.
              // coordinates[1] is non-zero only for wide 1D.
              gradient_h_y = builder_->createUnaryOp(
                  DerivativeXOp(), type_float_, coordinates[1]);
              gradient_v_y = builder_->createUnaryOp(
                  DerivativeYOp(), type_float_, coordinates[1]);
              gradient_h_x = builder_->createNoContractionBinOp(
                  spv::OpFMul, type_float_, gradient_h_x, lod_gradient_scale);
              gradient_v_x = builder_->createNoContractionBinOp(
                  spv::OpFMul, type_float_, gradient_v_x, lod_gradient_scale);
              gradient_h_y = builder_->createNoContractionBinOp(
                  spv::OpFMul, type_float_, gradient_h_y, lod_gradient_scale);
              gradient_v_y = builder_->createNoContractionBinOp(
                  spv::OpFMul, type_float_, gradient_v_y, lod_gradient_scale);
              // 1D textures are sampled as 2D arrays - need 2-component
              // gradients.
              id_vector_temp_.clear();
              id_vector_temp_.push_back(gradient_h_x);
              id_vector_temp_.push_back(gradient_h_y);
              gradients_h = builder_->createCompositeConstruct(type_float2_,
                                                               id_vector_temp_);
              id_vector_temp_.clear();
              id_vector_temp_.push_back(gradient_v_x);
              id_vector_temp_.push_back(gradient_v_y);
              gradients_v = builder_->createCompositeConstruct(type_float2_,
                                                               id_vector_temp_);
            } break;
            case xenos::FetchOpDimension::k2D: {
              if (instr.attributes.use_register_gradients) {
                for (uint32_t i = 0; i < 2; ++i) {
                  spv::Id register_gradient_3d =
                      builder_->createLoad(i ? var_main_tfetch_gradients_v_
                                             : var_main_tfetch_gradients_h_,
                                           spv::NoPrecision);
                  spv::Id register_gradient_x =
                      builder_->createCompositeExtract(register_gradient_3d,
                                                       type_float_, 0);
                  spv::Id register_gradient_y =
                      builder_->createCompositeExtract(register_gradient_3d,
                                                       type_float_, 1);
                  if (instr.attributes.unnormalized_coordinates) {
                    // Normalize the gradients.
                    assert_true(size[0] != spv::NoResult);
                    register_gradient_x = builder_->createNoContractionBinOp(
                        spv::OpFDiv, type_float_, register_gradient_x, size[0]);
                    assert_true(size[1] != spv::NoResult);
                    register_gradient_y = builder_->createNoContractionBinOp(
                        spv::OpFDiv, type_float_, register_gradient_y, size[1]);
                  }
                  id_vector_temp_.clear();
                  id_vector_temp_.push_back(register_gradient_x);
                  id_vector_temp_.push_back(register_gradient_y);
                  (i ? gradients_v : gradients_h) =
                      builder_->createCompositeConstruct(type_float2_,
                                                         id_vector_temp_);
                }
              } else {
                id_vector_temp_.clear();
                for (uint32_t i = 0; i < 2; ++i) {
                  id_vector_temp_.push_back(coordinates[i]);
                }
                spv::Id gradient_coordinate_vector =
                    builder_->createCompositeConstruct(type_float2_,
                                                       id_vector_temp_);
                builder_->addCapability(spv::CapabilityDerivativeControl);
                gradients_h = builder_->createUnaryOp(
                    DerivativeXOp(), type_float2_, gradient_coordinate_vector);
                gradients_v = builder_->createUnaryOp(
                    DerivativeYOp(), type_float2_, gradient_coordinate_vector);
                // A texture offsetting other lookups picks its mip from the
                // guest pixel derivatives, finer mips scatter the lookups.
                // Resolution-scaled textures already get the guest mip.
                uint32_t pixel_scales[] = {GetCurrentDrawResolutionScaleX(),
                                           GetCurrentDrawResolutionScaleY()};
                if (is_pixel_shader() &&
                    instr.opcode == ucode::FetchOpcode::kTextureFetch &&
                    (pixel_scales[0] > 1 || pixel_scales[1] > 1) &&
                    current_shader().DoesTextureFetchResultReachCoordinates(
                        current_instruction_address())) {
                  assert_true(is_texture_resolve_scaled != spv::NoResult);
                  spv::Id keeps_lod = builder_->createBinOp(
                      spv::OpLogicalOr, type_bool_, is_texture_resolve_scaled,
                      builder_->createBinOp(
                          spv::OpIEqual, type_bool_,
                          builder_->createBinOp(
                              spv::OpBitwiseAnd, type_uint_,
                              main_system_constant_flags_,
                              builder_->makeUintConstant(
                                  kSysFlag_NativeDistortionLod)),
                          const_uint_0_));
                  if (is_tiled_noise != spv::NoResult) {
                    // Already the guest mip.
                    keeps_lod =
                        builder_->createBinOp(spv::OpLogicalOr, type_bool_,
                                              keeps_lod, is_tiled_noise);
                  }
                  for (uint32_t i = 0; i < 2; ++i) {
                    if (pixel_scales[i] <= 1) {
                      continue;
                    }
                    spv::Id& gradients_ref = i ? gradients_v : gradients_h;
                    gradients_ref = builder_->createNoContractionBinOp(
                        spv::OpVectorTimesScalar, type_float2_, gradients_ref,
                        builder_->createTriOp(spv::OpSelect, type_float_,
                                              keeps_lod, const_float_1_,
                                              builder_->makeFloatConstant(
                                                  float(pixel_scales[i]))));
                  }
                }
              }
              // The anisotropic walk takes the register gradients as they are
              // and adds the LOD biases to its LOD.
              if (!register_gradient_walk) {
                gradients_h = builder_->createNoContractionBinOp(
                    spv::OpVectorTimesScalar, type_float2_, gradients_h,
                    lod_gradient_scale);
                gradients_v = builder_->createNoContractionBinOp(
                    spv::OpVectorTimesScalar, type_float2_, gradients_v,
                    lod_gradient_scale);
              }
            } break;
            case xenos::FetchOpDimension::k3DOrStacked: {
              if (instr.attributes.use_register_gradients) {
                gradients_h = builder_->createLoad(var_main_tfetch_gradients_h_,
                                                   spv::NoPrecision);
                gradients_v = builder_->createLoad(var_main_tfetch_gradients_v_,
                                                   spv::NoPrecision);
                if (instr.attributes.unnormalized_coordinates) {
                  // Normalize the gradients.
                  for (uint32_t i = 0; i < 2; ++i) {
                    spv::Id& gradient_ref = i ? gradients_v : gradients_h;
                    id_vector_temp_.clear();
                    for (uint32_t j = 0; j < 3; ++j) {
                      assert_true(size[j] != spv::NoResult);
                      id_vector_temp_.push_back(
                          builder_->createNoContractionBinOp(
                              spv::OpFDiv, type_float_,
                              builder_->createCompositeExtract(gradient_ref,
                                                               type_float_, j),
                              size[j]));
                    }
                    gradient_ref = builder_->createCompositeConstruct(
                        type_float3_, id_vector_temp_);
                  }
                }
              } else {
                id_vector_temp_.clear();
                for (uint32_t i = 0; i < 3; ++i) {
                  id_vector_temp_.push_back(coordinates[i]);
                }
                spv::Id gradient_coordinate_vector =
                    builder_->createCompositeConstruct(type_float3_,
                                                       id_vector_temp_);
                builder_->addCapability(spv::CapabilityDerivativeControl);
                gradients_h = builder_->createUnaryOp(
                    DerivativeXOp(), type_float3_, gradient_coordinate_vector);
                gradients_v = builder_->createUnaryOp(
                    DerivativeYOp(), type_float3_, gradient_coordinate_vector);
              }
              gradients_h = builder_->createNoContractionBinOp(
                  spv::OpVectorTimesScalar, type_float3_, gradients_h,
                  lod_gradient_scale);
              gradients_v = builder_->createNoContractionBinOp(
                  spv::OpVectorTimesScalar, type_float3_, gradients_v,
                  lod_gradient_scale);
            } break;
            case xenos::FetchOpDimension::kCube: {
              // Only register gradients reach here (auto-LOD uses implicit LOD
              // + bias, handled at the gradient block guard above). Register
              // gradients are already in the cube space for cube maps.
              // TODO(Triang3l): Are cube map register gradients unnormalized
              // if the coordinates themselves are unnormalized?
              gradients_h = builder_->createLoad(var_main_tfetch_gradients_h_,
                                                 spv::NoPrecision);
              gradients_v = builder_->createLoad(var_main_tfetch_gradients_v_,
                                                 spv::NoPrecision);
              gradients_h = builder_->createNoContractionBinOp(
                  spv::OpVectorTimesScalar, type_float3_, gradients_h,
                  lod_gradient_scale);
              gradients_v = builder_->createNoContractionBinOp(
                  spv::OpVectorTimesScalar, type_float3_, gradients_v,
                  lod_gradient_scale);
            } break;
          }
        }

        spv::Id integer_scale_bits_packed = load_integer_scale_bits();
        // A texture filtered byte by byte takes the coordinates without the
        // rounding epsilon, which would move its weights.
        bool float16_byte_filter_possible =
            IsFloat16ByteFilterUsed() &&
            instr.dimension == xenos::FetchOpDimension::k2D &&
            (instr.attributes.mag_filter == xenos::TextureFilter::kLinear ||
             instr.attributes.mag_filter ==
                 xenos::TextureFilter::kUseFetchConst) &&
            (instr.attributes.min_filter == xenos::TextureFilter::kLinear ||
             instr.attributes.min_filter ==
                 xenos::TextureFilter::kUseFetchConst);
        spv::Id coordinates_float16_byte_filter[2] = {};
        if (float16_byte_filter_possible) {
          for (uint32_t i = 0; i < 2; ++i) {
            coordinates_float16_byte_filter[i] = coordinates[i];
            if (!point_snap) {
              assert_true(size[i] != spv::NoResult);
              coordinates_float16_byte_filter[i] =
                  builder_->createNoContractionBinOp(
                      spv::OpFSub, type_float_, coordinates[i],
                      builder_->createNoContractionBinOp(
                          spv::OpFDiv, type_float_,
                          builder_->makeFloatConstant(kTextureCoordEpsilon),
                          size[i]));
            }
          }
        }
        if (point_snap) {
          // Point sampled fetch constant uses the texel center in host texels
          // for a resolution scaled texture (the size already is) instead of
          // the full epsilon. Branching as the snapping is only needed for
          // point sampled fetch constants and is uniform.
          spv::Id is_point_sampled = builder_->createBinOp(
              spv::OpINotEqual, type_bool_,
              builder_->createBinOp(
                  spv::OpBitwiseAnd, type_uint_, integer_scale_bits_packed,
                  builder_->makeUintConstant(UINT32_C(1) << 26)),
              const_uint_0_);
          spv::Id snap = is_point_sampled;
          if (point_snap_epsilon &&
              is_texture_resolve_scaled != spv::NoResult) {
            // When a resolution-scaled texture is copied one to one, the host
            // pixels may be exactly between the host texels, where the
            // interpolation error exceeds the smaller epsilon, as at 3x in
            // 545407F8.
            snap = builder_->createBinOp(
                spv::OpLogicalAnd, type_bool_, snap,
                builder_->createUnaryOp(spv::OpLogicalNot, type_bool_,
                                        is_texture_resolve_scaled));
          }
          // How many texels the coordinate moves by per guest pixel along the
          // axis of the screen.
          auto get_step = [&](uint32_t coordinate_index, uint32_t screen_axis) {
            return builder_->createNoContractionBinOp(
                spv::OpFMul, type_float_,
                builder_->createUnaryBuiltinCall(
                    type_float_, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                    builder_->createUnaryOp(
                        screen_axis ? spv::OpDPdy : spv::OpDPdx, type_float_,
                        coordinates[coordinate_index])),
                builder_->createNoContractionBinOp(
                    spv::OpFMul, type_float_, size[coordinate_index],
                    builder_->makeFloatConstant(float(
                        screen_axis ? GetCurrentDrawResolutionScaleY()
                                    : GetCurrentDrawResolutionScaleX()))));
          };
          SpirvBuilder::IfBuilder if_snap(
              snap, spv::SelectionControlDontFlattenMask, *builder_);
          auto get_texel = [&](spv::Id coordinate, uint32_t coordinate_index) {
            spv::Id coordinate_texels = builder_->createNoContractionBinOp(
                spv::OpFMul, type_float_, coordinate, size[coordinate_index]);
            if (point_snap_epsilon) {
              spv::Id epsilon = builder_->makeFloatConstant(point_snap_epsilon);
              if (coordinates_in_lower_texel[coordinate_index] !=
                  spv::NoResult) {
                epsilon = builder_->createTriOp(
                    spv::OpSelect, type_float_,
                    coordinates_in_lower_texel[coordinate_index],
                    builder_->makeFloatConstant(-point_snap_epsilon), epsilon);
              }
              coordinate_texels = builder_->createNoContractionBinOp(
                  spv::OpFAdd, type_float_, coordinate_texels, epsilon);
            }
            return builder_->createUnaryBuiltinCall(
                type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
                coordinate_texels);
          };
          // The host pixels added by snapping a primitive to whole guest pixels
          // are outside of it, and so are their coordinates, such as in the
          // neighbor tile of an atlas in 58410971. The guest pixel center is
          // inside. In 2D drawing with vertices in guest pixels, the
          // coordinates may also reach the neighbor tile between the last guest
          // pixel center and the edge, as in 584107F4, where 16 pixels span
          // 16.03 texels. But if the texture is minified, as the text in
          // 494F07D4 is, the host pixels show texels the guest pixels skip.
          spv::Id use_guest_center = spv::NoResult;
          spv::Id pixel_space_vertices = spv::NoResult;
          if (!cvars::texture_point_snap && coordinates_interpolated) {
            id_vector_temp_.clear();
            id_vector_temp_.push_back(builder_->makeIntConstant(
                kSystemConstantRectSnapNdcToGuestScale));
            id_vector_temp_.push_back(const_int_0_);
            use_guest_center = builder_->createBinOp(
                spv::OpFOrdNotEqual, type_bool_,
                builder_->createLoad(
                    builder_->createAccessChain(spv::StorageClassUniform,
                                                uniform_system_constants_,
                                                id_vector_temp_),
                    spv::NoPrecision),
                const_float_0_);
            pixel_space_vertices = builder_->createBinOp(
                spv::OpINotEqual, type_bool_,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, type_uint_, main_system_constant_flags_,
                    builder_->makeUintConstant(kSysFlag_PixelSpaceVertices)),
                const_uint_0_);
          }
          spv::Id coordinates_snapped[2];
          for (uint32_t i = 0; i < 2; ++i) {
            spv::Id snapped = get_texel(coordinates[i], i);
            if (use_guest_center != spv::NoResult) {
              spv::Id not_minified = builder_->createBinOp(
                  spv::OpFOrdLessThan, type_bool_,
                  builder_->createNoContractionBinOp(
                      spv::OpFAdd, type_float_, get_step(i, 0), get_step(i, 1)),
                  builder_->makeFloatConstant(1.125f));
              snapped = builder_->createTriOp(
                  spv::OpSelect, type_float_,
                  builder_->createBinOp(
                      spv::OpLogicalOr, type_bool_, use_guest_center,
                      builder_->createBinOp(spv::OpLogicalAnd, type_bool_,
                                            pixel_space_vertices,
                                            not_minified)),
                  get_texel(builder_->createNoContractionBinOp(
                                spv::OpFAdd, type_float_, coordinates[i],
                                guest_center_deltas[i]),
                            i),
                  snapped);
            } else if (guest_center_deltas[i] != spv::NoResult) {
              // Stay within the host texels of the guest texel that the guest
              // pixel center samples, keeping the host texel of this host
              // pixel within it for detail if the texture is
              // resolution-scaled.
              uint32_t axis_texture_scale =
                  i ? draw_resolution_scale_y_ : draw_resolution_scale_x_;
              spv::Id texture_scale = const_float_1_;
              if (is_texture_resolved != spv::NoResult &&
                  axis_texture_scale > 1) {
                texture_scale = builder_->createTriOp(
                    spv::OpSelect, type_float_, is_texture_resolved,
                    builder_->makeFloatConstant(float(axis_texture_scale)),
                    const_float_1_);
              }
              // The host texel at the guest pixel center, rounded like the one
              // of this host pixel so they agree when the delta is 0.
              spv::Id guest_center_host_texel =
                  builder_->createNoContractionBinOp(
                      spv::OpFMul, type_float_,
                      builder_->createNoContractionBinOp(
                          spv::OpFAdd, type_float_, coordinates[i],
                          guest_center_deltas[i]),
                      size[i]);
              float offset =
                  i ? instr.attributes.offset_y : instr.attributes.offset_x;
              if (texture_scale != const_float_1_ && offset_values[i] &&
                  (!alignment_offset[i] || offset != alignment_offset[i])) {
                // The rest of the offset was applied in host texels, while the
                // guest steps by guest texels.
                guest_center_host_texel = builder_->createNoContractionBinOp(
                    spv::OpFAdd, type_float_, guest_center_host_texel,
                    builder_->createNoContractionBinOp(
                        spv::OpFMul, type_float_,
                        builder_->makeFloatConstant(offset_values[i] -
                                                    alignment_offset[i]),
                        builder_->createNoContractionBinOp(
                            spv::OpFSub, type_float_, texture_scale,
                            const_float_1_)));
              }
              spv::Id guest_texel_host_texel_first =
                  builder_->createNoContractionBinOp(
                      spv::OpFMul, type_float_,
                      builder_->createUnaryBuiltinCall(
                          type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
                          builder_->createNoContractionBinOp(
                              spv::OpFDiv, type_float_,
                              builder_->createUnaryBuiltinCall(
                                  type_float_, ext_inst_glsl_std_450_,
                                  GLSLstd450Floor, guest_center_host_texel),
                              texture_scale)),
                      texture_scale);
              snapped = builder_->createTriBuiltinCall(
                  type_float_, ext_inst_glsl_std_450_, GLSLstd450FClamp,
                  snapped, guest_texel_host_texel_first,
                  builder_->createNoContractionBinOp(
                      spv::OpFAdd, type_float_, guest_texel_host_texel_first,
                      builder_->createNoContractionBinOp(
                          spv::OpFSub, type_float_, texture_scale,
                          const_float_1_)));
            }
            coordinates_snapped[i] = builder_->createNoContractionBinOp(
                spv::OpFDiv, type_float_,
                builder_->createNoContractionBinOp(
                    spv::OpFAdd, type_float_, snapped,
                    builder_->makeFloatConstant(0.5f)),
                size[i]);
          }
          if_snap.makeBeginElse();
          spv::Id coordinates_filtered[2] = {coordinates[0], coordinates[1]};
          if (coordinates_bounded[0] != spv::NoResult) {
            // Where a texture is drawn one to one, the guest reads single
            // texels at their centers. The host pixels closer to the edges of
            // the image would blend in the texels outside of it, such as the
            // rest of the atlas in 4E4D083A, so keep them between the outermost
            // texel centers in the image, which may be rotated by 90 degrees.
            // Branching as most full-screen passes and effects read
            // resolution-scaled textures or aren't one to one.
            auto is_near = [&](spv::Id value, float target, float tolerance) {
              return builder_->createBinOp(
                  spv::OpFOrdLessThan, type_bool_,
                  builder_->createUnaryBuiltinCall(
                      type_float_, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                      builder_->createNoContractionBinOp(
                          spv::OpFSub, type_float_, value,
                          builder_->makeFloatConstant(target))),
                  builder_->makeFloatConstant(tolerance));
            };
            assert_true(is_texture_resolve_scaled != spv::NoResult);
            SpirvBuilder::IfBuilder if_not_resolve_scaled(
                builder_->createUnaryOp(spv::OpLogicalNot, type_bool_,
                                        is_texture_resolve_scaled),
                spv::SelectionControlDontFlattenMask, *builder_);
            // The derivatives must be outside the inner, non-uniform branch.
            spv::Id one_to_one_scale = spv::NoResult;
            for (uint32_t i = 0; i < 2; ++i) {
              spv::Id steps[] = {get_step(i, 0), get_step(i, 1)};
              for (uint32_t j = 0; j < 2; ++j) {
                spv::Id condition =
                    is_near(builder_->createBinBuiltinCall(
                                type_float_, ext_inst_glsl_std_450_,
                                j ? GLSLstd450FMin : GLSLstd450FMax, steps[0],
                                steps[1]),
                            j ? 0.0f : 1.0f, 1.0f / 128.0f);
                one_to_one_scale =
                    one_to_one_scale != spv::NoResult
                        ? builder_->createBinOp(spv::OpLogicalAnd, type_bool_,
                                                one_to_one_scale, condition)
                        : condition;
              }
            }
            SpirvBuilder::IfBuilder if_one_to_one_scale(
                one_to_one_scale, spv::SelectionControlDontFlattenMask,
                *builder_);
            spv::Id at_texel_centers[2];
            for (uint32_t i = 0; i < 2; ++i) {
              at_texel_centers[i] = is_near(
                  builder_->createUnaryBuiltinCall(
                      type_float_, ext_inst_glsl_std_450_, GLSLstd450Fract,
                      builder_->createNoContractionBinOp(
                          spv::OpFMul, type_float_,
                          builder_->createNoContractionBinOp(
                              spv::OpFAdd, type_float_, coordinates[i],
                              guest_center_deltas[i]),
                          size[i])),
                  0.5f, 1.0f / 64.0f);
            }
            spv::Id one_to_one =
                builder_->createBinOp(spv::OpLogicalAnd, type_bool_,
                                      at_texel_centers[0], at_texel_centers[1]);
            for (uint32_t i = 0; i < 2; ++i) {
              // The lowest and the highest texel centers in the image, with
              // some tolerance as its edge may be at one.
              SwizzleSource component =
                  coordinates_operand_info.GetComponent(i);
              spv::Id coordinate_inside = coordinates[i];
              for (uint32_t j = 0; j < 2; ++j) {
                spv::Id bounds_delta = const_float_0_;
                if (component < SwizzleSource::k0) {
                  // Negation swaps the lowest and the highest.
                  spv::Id bound = builder_->createBinBuiltinCall(
                      type_float_, ext_inst_glsl_std_450_,
                      (j != 0) != coordinates_operand_info.is_negated
                          ? GLSLstd450FMax
                          : GLSLstd450FMin,
                      load_coordinate_bound(component, 0),
                      load_coordinate_bound(component, 1));
                  if (coordinates_operand_info.is_negated) {
                    bound = builder_->createUnaryOp(spv::OpFNegate, type_float_,
                                                    bound);
                  }
                  bounds_delta = builder_->createNoContractionBinOp(
                      spv::OpFSub, type_float_, bound, coordinates_bounded[i]);
                }
                spv::Id bound_texels = builder_->createNoContractionBinOp(
                    spv::OpFMul, type_float_,
                    builder_->createNoContractionBinOp(
                        spv::OpFAdd, type_float_, coordinates[i], bounds_delta),
                    size[i]);
                spv::Id bound_texel = builder_->createUnaryBuiltinCall(
                    type_float_, ext_inst_glsl_std_450_,
                    j ? GLSLstd450Floor : GLSLstd450Ceil,
                    builder_->createNoContractionBinOp(
                        spv::OpFAdd, type_float_, bound_texels,
                        builder_->makeFloatConstant(j ? -0.5f + 1.0f / 64.0f
                                                      : -0.5f - 1.0f / 64.0f)));
                coordinate_inside = builder_->createBinBuiltinCall(
                    type_float_, ext_inst_glsl_std_450_,
                    j ? GLSLstd450FMin : GLSLstd450FMax, coordinate_inside,
                    builder_->createNoContractionBinOp(
                        spv::OpFDiv, type_float_,
                        builder_->createNoContractionBinOp(
                            spv::OpFAdd, type_float_, bound_texel,
                            builder_->makeFloatConstant(0.5f)),
                        size[i]));
              }
              coordinates_filtered[i] =
                  builder_->createTriOp(spv::OpSelect, type_float_, one_to_one,
                                        coordinate_inside, coordinates[i]);
            }
            if_one_to_one_scale.makeEndIf();
            for (uint32_t i = 0; i < 2; ++i) {
              coordinates_filtered[i] = if_one_to_one_scale.createMergePhi(
                  coordinates_filtered[i], coordinates[i]);
            }
            if_not_resolve_scaled.makeEndIf();
            for (uint32_t i = 0; i < 2; ++i) {
              coordinates_filtered[i] = if_not_resolve_scaled.createMergePhi(
                  coordinates_filtered[i], coordinates[i]);
            }
          }
          spv::Id coordinates_epsilon[2];
          for (uint32_t i = 0; i < 2; ++i) {
            spv::Id epsilon = builder_->makeFloatConstant(kTextureCoordEpsilon);
            if (coordinates_in_lower_texel[i] != spv::NoResult &&
                coordinates_bounded[i] != spv::NoResult) {
              // For a point sampled resolution-scaled texture, only if the
              // guest pixel center is between guest texels. Host pixels may be
              // between host texels elsewhere too.
              spv::Id guest_texels = builder_->createNoContractionBinOp(
                  spv::OpFAdd, type_float_,
                  builder_->createNoContractionBinOp(
                      spv::OpFMul, type_float_,
                      builder_->createNoContractionBinOp(
                          spv::OpFAdd, type_float_, coordinates_bounded[i],
                          guest_center_deltas[i]),
                      size_guest[i]),
                  builder_->makeFloatConstant(offset_values[i]));
              spv::Id is_between_guest_texels = builder_->createBinOp(
                  spv::OpFOrdLessThan, type_bool_,
                  builder_->createUnaryBuiltinCall(
                      type_float_, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                      builder_->createNoContractionBinOp(
                          spv::OpFSub, type_float_, guest_texels,
                          builder_->createUnaryBuiltinCall(
                              type_float_, ext_inst_glsl_std_450_,
                              GLSLstd450RoundEven, guest_texels))),
                  builder_->makeFloatConstant(kPointSnapTextureCoordEpsilon));
              epsilon = builder_->createTriOp(
                  spv::OpSelect, type_float_,
                  builder_->createBinOp(
                      spv::OpLogicalAnd, type_bool_, is_point_sampled,
                      builder_->createBinOp(spv::OpLogicalAnd, type_bool_,
                                            coordinates_in_lower_texel[i],
                                            is_between_guest_texels)),
                  builder_->makeFloatConstant(-kTextureCoordEpsilon), epsilon);
            }
            coordinates_epsilon[i] = builder_->createNoContractionBinOp(
                spv::OpFAdd, type_float_, coordinates_filtered[i],
                builder_->createNoContractionBinOp(spv::OpFDiv, type_float_,
                                                   epsilon, size[i]));
          }
          if_snap.makeEndIf();
          for (uint32_t i = 0; i < 2; ++i) {
            coordinates[i] = if_snap.createMergePhi(coordinates_snapped[i],
                                                    coordinates_epsilon[i]);
          }
          if (float16_byte_filter_possible) {
            for (uint32_t i = 0; i < 2; ++i) {
              coordinates_float16_byte_filter[i] = if_snap.createMergePhi(
                  coordinates_snapped[i], coordinates_filtered[i]);
            }
          }
        }

        // Sample the texture.
        spv::ImageOperandsMask image_operands_mask =
            use_lod_bias ? spv::ImageOperandsBiasMask
                         : (use_computed_lod ? spv::ImageOperandsGradMask
                                             : spv::ImageOperandsLodMask);
        spv::Id sample_result_unsigned, sample_result_signed;
        if (use_lod_bias) {
          texture_parameters.bias = lod;
        } else if (!use_computed_lod) {
          texture_parameters.lod = lod;
        }
        std::optional<SpirvBuilder::IfBuilder> float16_byte_filter_if;
        spv::Id float16_byte_filter_result = spv::NoResult;
        if (float16_byte_filter_possible) {
          id_vector_temp_.clear();
          id_vector_temp_.push_back(builder_->makeIntConstant(
              kSystemConstantTexturesFloat16ByteFilter));
          spv::Id float16_byte_filter = builder_->createBinOp(
              spv::OpINotEqual, type_bool_,
              builder_->createBinOp(
                  spv::OpBitwiseAnd, type_uint_,
                  builder_->createLoad(
                      builder_->createAccessChain(spv::StorageClassUniform,
                                                  uniform_system_constants_,
                                                  id_vector_temp_),
                      spv::NoPrecision),
                  builder_->makeUintConstant(UINT32_C(1)
                                             << fetch_constant_index)),
              const_uint_0_);
          // Linear mag and min filters of the fetch constant, in the word 3
          // bits 19:20 and 21:22.
          spv::Id fetch_constant_word_3 = builder_->createUnaryOp(
              spv::OpBitcast, type_uint_, fetch_constant_word_3_signed);
          for (uint32_t i = 0; i < 2; ++i) {
            if ((i ? instr.attributes.min_filter
                   : instr.attributes.mag_filter) !=
                xenos::TextureFilter::kUseFetchConst) {
              continue;
            }
            float16_byte_filter = builder_->createBinOp(
                spv::OpLogicalAnd, type_bool_, float16_byte_filter,
                builder_->createBinOp(
                    spv::OpIEqual, type_bool_,
                    builder_->createTriOp(
                        spv::OpBitFieldUExtract, type_uint_,
                        fetch_constant_word_3,
                        builder_->makeUintConstant(19 + 2 * i),
                        builder_->makeUintConstant(2)),
                    builder_->makeUintConstant(
                        uint32_t(xenos::TextureFilter::kLinear))));
          }
          // Anisotropic filtering takes a single tap without the aniso walk
          // bits of the word 4.
          if (use_computed_lod &&
              instr.attributes.aniso_filter != xenos::AnisoFilter::kDisabled &&
              instr.attributes.aniso_filter != xenos::AnisoFilter::kMax_1_1) {
            spv::Id single_tap = builder_->createBinOp(
                spv::OpIEqual, type_bool_,
                builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_,
                                      fetch_constant_word_4,
                                      builder_->makeUintConstant(10),
                                      builder_->makeUintConstant(2)),
                const_uint_0_);
            if (instr.attributes.aniso_filter ==
                xenos::AnisoFilter::kUseFetchConst) {
              single_tap = builder_->createBinOp(
                  spv::OpLogicalOr, type_bool_, single_tap,
                  builder_->createBinOp(
                      spv::OpULessThanEqual, type_bool_,
                      builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_,
                                            fetch_constant_word_3,
                                            builder_->makeUintConstant(25),
                                            builder_->makeUintConstant(3)),
                      builder_->makeUintConstant(
                          uint32_t(xenos::AnisoFilter::kMax_1_1))));
            }
            float16_byte_filter = builder_->createBinOp(
                spv::OpLogicalAnd, type_bool_, float16_byte_filter, single_tap);
          }
          id_vector_temp_.clear();
          id_vector_temp_.push_back(const_int_0_);
          id_vector_temp_.push_back(
              builder_->makeIntConstant(int(fetch_constant_word_0_index >> 2)));
          id_vector_temp_.push_back(
              builder_->makeIntConstant(int(fetch_constant_word_0_index & 3)));
          spv::Id fetch_constant_word_0 = builder_->createLoad(
              builder_->createAccessChain(spv::StorageClassUniform,
                                          uniform_fetch_constants_,
                                          id_vector_temp_),
              spv::NoPrecision);
          float16_byte_filter_if.emplace(float16_byte_filter,
                                         spv::SelectionControlDontFlattenMask,
                                         *builder_);
          float16_byte_filter_result = SampleTextureFloat16Bytes(
              coordinates_float16_byte_filter[0],
              coordinates_float16_byte_filter[1],
              image_2d_array_or_cube_unsigned, image_2d_array_or_cube_signed,
              is_any_unsigned, fetch_constant_word_0);
          float16_byte_filter_if->makeBeginElse();
        }
        if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
          // 3D (3 coordinate components, 3 gradient components, single fetch)
          // or 2D stacked (2 coordinate components + 1 array layer coordinate
          // component, 2 gradient components, two fetches if the Z axis is
          // linear-filtered).

          // The layers to sample are chosen before the branch so that the host
          // compiler can share this between fetches with the same Z.
          // Check if linear filtering is needed.
          bool vol_mag_filter_is_fetch_const =
              instr.attributes.vol_mag_filter ==
              xenos::TextureFilter::kUseFetchConst;
          bool vol_min_filter_is_fetch_const =
              instr.attributes.vol_min_filter ==
              xenos::TextureFilter::kUseFetchConst;
          bool vol_mag_filter_is_linear =
              instr.attributes.vol_mag_filter == xenos::TextureFilter::kLinear;
          bool vol_min_filter_is_linear =
              instr.attributes.vol_min_filter == xenos::TextureFilter::kLinear;
          spv::Id vol_filter_is_linear = spv::NoResult;
          if (use_computed_lod && !use_lod_bias &&
              (vol_mag_filter_is_fetch_const || vol_min_filter_is_fetch_const ||
               vol_mag_filter_is_linear != vol_min_filter_is_linear)) {
            // Check if minifying along layers (derivative > 1 along any
            // axis).
            spv::Id layer_max_gradient = builder_->createBinBuiltinCall(
                type_float_, ext_inst_glsl_std_450_, GLSLstd450NMax,
                builder_->createCompositeExtract(gradients_h, type_float_, 2),
                builder_->createCompositeExtract(gradients_v, type_float_, 2));
            if (!instr.attributes.unnormalized_coordinates) {
              // Denormalize the gradient if provided as normalized.
              assert_true(size[2] != spv::NoResult);
              layer_max_gradient = builder_->createNoContractionBinOp(
                  spv::OpFMul, type_float_, layer_max_gradient, size[2]);
            }
            // For NaN, considering that magnification is being done.
            spv::Id is_minifying_z = builder_->createBinOp(
                spv::OpFOrdLessThan, type_bool_, layer_max_gradient,
                builder_->makeFloatConstant(1.0f));
            // Choose what filter is actually used, the minification or the
            // magnification one.
            spv::Id vol_mag_filter_is_linear_loaded =
                vol_mag_filter_is_fetch_const
                    ? builder_->createBinOp(
                          spv::OpINotEqual, type_bool_,
                          builder_->createBinOp(
                              spv::OpBitwiseAnd, type_uint_,
                              fetch_constant_word_4,
                              builder_->makeUintConstant(UINT32_C(1) << 0)),
                          const_uint_0_)
                    : builder_->makeBoolConstant(vol_mag_filter_is_linear);
            spv::Id vol_min_filter_is_linear_loaded =
                vol_min_filter_is_fetch_const
                    ? builder_->createBinOp(
                          spv::OpINotEqual, type_bool_,
                          builder_->createBinOp(
                              spv::OpBitwiseAnd, type_uint_,
                              fetch_constant_word_4,
                              builder_->makeUintConstant(UINT32_C(1) << 1)),
                          const_uint_0_)
                    : builder_->makeBoolConstant(vol_min_filter_is_linear);
            vol_filter_is_linear =
                builder_->createTriOp(spv::OpSelect, type_bool_, is_minifying_z,
                                      vol_min_filter_is_linear_loaded,
                                      vol_mag_filter_is_linear_loaded);
          } else {
            // No gradients, or using the same filter overrides for magnifying
            // and minifying. Assume always magnifying if no gradients (LOD 0,
            // always <= 0). LOD is within 2D layers, not between them (unlike
            // in 3D textures, which have mips with depth reduced), so it
            // shouldn't have effect on filtering between layers.
            if (vol_mag_filter_is_fetch_const) {
              vol_filter_is_linear = builder_->createBinOp(
                  spv::OpINotEqual, type_bool_,
                  builder_->createBinOp(
                      spv::OpBitwiseAnd, type_uint_, fetch_constant_word_4,
                      builder_->makeUintConstant(UINT32_C(1) << 0)),
                  const_uint_0_);
            }
          }
          // Limited so an Inf or NaN coordinate still selects a layer, and a
          // huge one is exact in the layer math.
          spv::Id layer_coordinate = builder_->createTriBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450NClamp,
              coordinates[2], builder_->makeFloatConstant(-65536.0f),
              builder_->makeFloatConstant(65536.0f));
          // Linear filtering may be needed either based on a dynamic
          // condition (the filtering mode is taken from the fetch constant,
          // or it's different for magnification and minification), or on a
          // static one (with gradients - specified in the instruction for
          // both magnification and minification as linear, without
          // gradients - specified for magnification as linear).
          // If the filter is linear, subtract 0.5 from the Z coordinate of
          // the first layer in filtering because 0.5 is in the middle of it.
          if (vol_filter_is_linear != spv::NoResult) {
            layer_coordinate = builder_->createTriOp(
                spv::OpSelect, type_float_, vol_filter_is_linear,
                builder_->createNoContractionBinOp(
                    spv::OpFSub, type_float_, layer_coordinate,
                    builder_->makeFloatConstant(0.5f)),
                layer_coordinate);
          } else if (vol_mag_filter_is_linear) {
            layer_coordinate = builder_->createNoContractionBinOp(
                spv::OpFSub, type_float_, layer_coordinate,
                builder_->makeFloatConstant(0.5f));
          }
          // Floor the array layer (Vulkan does rounding to nearest or + 0.5
          // and floor even for the layer index, but on the Xenos, addressing
          // is similar to that of 3D textures). This is needed for both point
          // and linear filtering (with linear, 0.5 was subtracted
          // previously).
          spv::Id layer_0_coordinate = builder_->createUnaryBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
              layer_coordinate);
          spv::Id layer_0_clamped =
              ClampStackedLayer(layer_0_coordinate, size[2], clamp_z);
          spv::Id layer_1_clamped = spv::NoResult;
          if (vol_filter_is_linear != spv::NoResult ||
              vol_mag_filter_is_linear) {
            layer_1_clamped = ClampStackedLayer(
                builder_->createBinOp(spv::OpFAdd, type_float_,
                                      layer_0_coordinate,
                                      builder_->makeFloatConstant(1.0f)),
                size[2], clamp_z);
          }

          assert_true(data_is_3d != spv::NoResult);
          SpirvBuilder::IfBuilder if_data_is_3d(
              data_is_3d, spv::SelectionControlDontFlattenMask, *builder_);
          spv::Id sample_result_unsigned_3d, sample_result_signed_3d;
          {
            // 3D.
            if (use_computed_lod && !use_lod_bias) {
              texture_parameters.gradX = gradients_h;
              texture_parameters.gradY = gradients_v;
            }
            id_vector_temp_.clear();
            for (uint32_t i = 0; i < 3; ++i) {
              id_vector_temp_.push_back(coordinates[i]);
            }
            texture_parameters.coords = builder_->createCompositeConstruct(
                type_float3_, id_vector_temp_);
            SampleTexture(texture_parameters, image_operands_mask,
                          image_3d_unsigned, image_3d_signed, sampler,
                          is_any_unsigned, is_any_signed,
                          sample_result_unsigned_3d, sample_result_signed_3d);
          }
          if_data_is_3d.makeBeginElse();
          spv::Id sample_result_unsigned_stacked, sample_result_signed_stacked;
          {
            // 2D stacked.
            if (use_computed_lod && !use_lod_bias) {
              // Extract 2D gradients for stacked textures which are 2D arrays.
              uint_vector_temp_.clear();
              uint_vector_temp_.push_back(0);
              uint_vector_temp_.push_back(1);
              texture_parameters.gradX =
                  builder_->createRvalueSwizzle(spv::NoPrecision, type_float2_,
                                                gradients_h, uint_vector_temp_);
              texture_parameters.gradY =
                  builder_->createRvalueSwizzle(spv::NoPrecision, type_float2_,
                                                gradients_v, uint_vector_temp_);
            }
            // Sample the first layer, needed regardless of whether filtering is
            // needed.
            id_vector_temp_.clear();
            id_vector_temp_.push_back(coordinates[0]);
            id_vector_temp_.push_back(coordinates[1]);
            id_vector_temp_.push_back(layer_0_clamped);
            texture_parameters.coords = builder_->createCompositeConstruct(
                type_float3_, id_vector_temp_);
            SampleTexture(
                texture_parameters, image_operands_mask,
                image_2d_array_or_cube_unsigned, image_2d_array_or_cube_signed,
                sampler, is_any_unsigned, is_any_signed,
                sample_result_unsigned_stacked, sample_result_signed_stacked);
            // Sample the second layer if linear filtering is potentially needed
            // (conditionally or unconditionally, depending on whether the
            // filter needs to be chosen at runtime), and filter.
            if (vol_filter_is_linear != spv::NoResult ||
                vol_mag_filter_is_linear) {
              spv::Block& block_z_head = *builder_->getBuildPoint();
              spv::Block& block_z_linear =
                  (vol_filter_is_linear != spv::NoResult)
                      ? builder_->makeNewBlock()
                      : block_z_head;
              spv::Block& block_z_merge =
                  (vol_filter_is_linear != spv::NoResult)
                      ? builder_->makeNewBlock()
                      : block_z_head;
              if (vol_filter_is_linear != spv::NoResult) {
                builder_->createSelectionMerge(
                    &block_z_merge, spv::SelectionControlDontFlattenMask);
                builder_->createConditionalBranch(
                    vol_filter_is_linear, &block_z_linear, &block_z_merge);
                builder_->setBuildPoint(&block_z_linear);
              }
              id_vector_temp_.clear();
              id_vector_temp_.push_back(coordinates[0]);
              id_vector_temp_.push_back(coordinates[1]);
              id_vector_temp_.push_back(layer_1_clamped);
              texture_parameters.coords = builder_->createCompositeConstruct(
                  type_float3_, id_vector_temp_);
              // 8-bit like hardware filter weights, so the rounding epsilon in
              // the offset doesn't blend in a sliver of the next layer.
              spv::Id layer_lerp_factor = builder_->createNoContractionBinOp(
                  spv::OpFMul, type_float_,
                  builder_->createUnaryBuiltinCall(
                      type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
                      builder_->createNoContractionBinOp(
                          spv::OpFMul, type_float_,
                          builder_->createUnaryBuiltinCall(
                              type_float_, ext_inst_glsl_std_450_,
                              GLSLstd450Fract, layer_coordinate),
                          builder_->makeFloatConstant(256.0f))),
                  builder_->makeFloatConstant(1.0f / 256.0f));
              spv::Id sample_result_unsigned_stacked_filtered;
              spv::Id sample_result_signed_stacked_filtered;
              SampleTexture(
                  texture_parameters, image_operands_mask,
                  image_2d_array_or_cube_unsigned,
                  image_2d_array_or_cube_signed, sampler, is_any_unsigned,
                  is_any_signed, sample_result_unsigned_stacked_filtered,
                  sample_result_signed_stacked_filtered, layer_lerp_factor,
                  sample_result_unsigned_stacked, sample_result_signed_stacked);
              if (vol_filter_is_linear != spv::NoResult) {
                // Get the actual build point after the SampleTexture call for
                // phi.
                spv::Block& block_z_linear_end = *builder_->getBuildPoint();
                builder_->createBranch(&block_z_merge);
                builder_->setBuildPoint(&block_z_merge);
                {
                  std::unique_ptr<spv::Instruction> filter_phi_op =
                      std::make_unique<spv::Instruction>(
                          builder_->getUniqueId(), type_float4_, spv::OpPhi);
                  filter_phi_op->addIdOperand(
                      sample_result_unsigned_stacked_filtered);
                  filter_phi_op->addIdOperand(block_z_linear_end.getId());
                  filter_phi_op->addIdOperand(sample_result_unsigned_stacked);
                  filter_phi_op->addIdOperand(block_z_head.getId());
                  sample_result_unsigned_stacked = filter_phi_op->getResultId();
                  builder_->getBuildPoint()->addInstruction(
                      std::move(filter_phi_op));
                }
                {
                  std::unique_ptr<spv::Instruction> filter_phi_op =
                      std::make_unique<spv::Instruction>(
                          builder_->getUniqueId(), type_float4_, spv::OpPhi);
                  filter_phi_op->addIdOperand(
                      sample_result_signed_stacked_filtered);
                  filter_phi_op->addIdOperand(block_z_linear_end.getId());
                  filter_phi_op->addIdOperand(sample_result_signed_stacked);
                  filter_phi_op->addIdOperand(block_z_head.getId());
                  sample_result_signed_stacked = filter_phi_op->getResultId();
                  builder_->getBuildPoint()->addInstruction(
                      std::move(filter_phi_op));
                }
              } else {
                sample_result_unsigned_stacked =
                    sample_result_unsigned_stacked_filtered;
                sample_result_signed_stacked =
                    sample_result_signed_stacked_filtered;
              }
            }
          }
          if_data_is_3d.makeEndIf();

          sample_result_unsigned = if_data_is_3d.createMergePhi(
              sample_result_unsigned_3d, sample_result_unsigned_stacked);
          sample_result_signed = if_data_is_3d.createMergePhi(
              sample_result_signed_3d, sample_result_signed_stacked);
        } else if (register_gradient_walk) {
          // Anisotropic filtering walks the footprint of the gradients the
          // shader sets, which the host doesn't do the same way, especially
          // with a single mip level, so take the taps along the major axis
          // here with explicit LOD.
          spv::Id anisotropy;
          if (instr.attributes.aniso_filter ==
              xenos::AnisoFilter::kUseFetchConst) {
            id_vector_temp_.clear();
            id_vector_temp_.push_back(const_int_0_);
            id_vector_temp_.push_back(builder_->makeIntConstant(
                int((fetch_constant_word_0_index + 3) >> 2)));
            id_vector_temp_.push_back(builder_->makeIntConstant(
                int((fetch_constant_word_0_index + 3) & 3)));
            anisotropy = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_,
                builder_->createLoad(
                    builder_->createAccessChain(spv::StorageClassUniform,
                                                uniform_fetch_constants_,
                                                id_vector_temp_),
                    spv::NoPrecision),
                builder_->makeUintConstant(25), builder_->makeUintConstant(3));
          } else {
            anisotropy = builder_->makeUintConstant(
                uint32_t(instr.attributes.aniso_filter));
          }
          // Disabled and 1:1 take a single tap, up to 16:1.
          spv::Id max_tap_count = builder_->createUnaryOp(
              spv::OpConvertUToF, type_float_,
              builder_->createBinOp(
                  spv::OpShiftLeftLogical, type_uint_,
                  builder_->makeUintConstant(1),
                  builder_->createNoContractionBinOp(
                      spv::OpISub, type_uint_,
                      builder_->createTriBuiltinCall(
                          type_uint_, ext_inst_glsl_std_450_, GLSLstd450UClamp,
                          anisotropy,
                          builder_->makeUintConstant(
                              uint32_t(xenos::AnisoFilter::kMax_1_1)),
                          builder_->makeUintConstant(
                              uint32_t(xenos::AnisoFilter::kMax_16_1))),
                      builder_->makeUintConstant(1))));
          // The footprint in texels: the major axis is the longer gradient,
          // the minor one the height of their parallelogram over it.
          spv::Id length_min = builder_->makeFloatConstant(1.0f / 65536.0f);
          spv::Id texel_gradients[2][2];
          spv::Id gradient_lengths[2];
          for (uint32_t i = 0; i < 2; ++i) {
            spv::Id gradient = i ? gradients_v : gradients_h;
            for (uint32_t j = 0; j < 2; ++j) {
              texel_gradients[i][j] = builder_->createNoContractionBinOp(
                  spv::OpFMul, type_float_,
                  builder_->createCompositeExtract(gradient, type_float_, j),
                  size[j]);
            }
            id_vector_temp_.clear();
            id_vector_temp_.push_back(texel_gradients[i][0]);
            id_vector_temp_.push_back(texel_gradients[i][1]);
            gradient_lengths[i] = builder_->createUnaryBuiltinCall(
                type_float_, ext_inst_glsl_std_450_, GLSLstd450Length,
                builder_->createCompositeConstruct(type_float2_,
                                                   id_vector_temp_));
          }
          spv::Id h_major =
              builder_->createBinOp(spv::OpFOrdGreaterThanEqual, type_bool_,
                                    gradient_lengths[0], gradient_lengths[1]);
          spv::Id major_axis[2];
          for (uint32_t i = 0; i < 2; ++i) {
            major_axis[i] = builder_->createTriOp(
                spv::OpSelect, type_float_, h_major,
                builder_->createCompositeExtract(gradients_h, type_float_, i),
                builder_->createCompositeExtract(gradients_v, type_float_, i));
          }
          spv::Id major_length = builder_->createBinBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450FMax,
              gradient_lengths[0], length_min);
          major_length = builder_->createBinBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450FMax, major_length,
              gradient_lengths[1]);
          spv::Id minor_length = builder_->createBinBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450FMax,
              builder_->createNoContractionBinOp(
                  spv::OpFDiv, type_float_,
                  builder_->createUnaryBuiltinCall(
                      type_float_, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                      builder_->createNoContractionBinOp(
                          spv::OpFSub, type_float_,
                          builder_->createNoContractionBinOp(
                              spv::OpFMul, type_float_, texel_gradients[0][0],
                              texel_gradients[1][1]),
                          builder_->createNoContractionBinOp(
                              spv::OpFMul, type_float_, texel_gradients[0][1],
                              texel_gradients[1][0]))),
                  major_length),
              length_min);
          // The LOD, measured on a console: log2(major) - log2(anisotropy),
          // at least log2(minor) plus the aniso_bias of the fetch constant
          // word 5 (1/8 octaves) unless that's above log2(major), in 1/64
          // steps, then the LOD biases.
          id_vector_temp_.clear();
          id_vector_temp_.push_back(const_int_0_);
          id_vector_temp_.push_back(builder_->makeIntConstant(
              int((fetch_constant_word_0_index + 5) >> 2)));
          id_vector_temp_.push_back(builder_->makeIntConstant(
              int((fetch_constant_word_0_index + 5) & 3)));
          spv::Id aniso_bias = builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_,
              builder_->createUnaryOp(
                  spv::OpConvertUToF, type_float_,
                  builder_->createTriOp(
                      spv::OpBitFieldUExtract, type_uint_,
                      builder_->createLoad(
                          builder_->createAccessChain(spv::StorageClassUniform,
                                                      uniform_fetch_constants_,
                                                      id_vector_temp_),
                          spv::NoPrecision),
                      builder_->makeUintConstant(5),
                      builder_->makeUintConstant(4))),
              builder_->makeFloatConstant(1.0f / 8.0f));
          spv::Id major_log2 = builder_->createUnaryBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450Log2,
              major_length);
          spv::Id anisotropic_lod = builder_->createBinBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450FMax,
              builder_->createNoContractionBinOp(
                  spv::OpFSub, type_float_, major_log2,
                  builder_->createUnaryBuiltinCall(
                      type_float_, ext_inst_glsl_std_450_, GLSLstd450Log2,
                      max_tap_count)),
              builder_->createBinBuiltinCall(
                  type_float_, ext_inst_glsl_std_450_, GLSLstd450FMin,
                  major_log2,
                  builder_->createNoContractionBinOp(
                      spv::OpFAdd, type_float_,
                      builder_->createUnaryBuiltinCall(
                          type_float_, ext_inst_glsl_std_450_, GLSLstd450Log2,
                          minor_length),
                      aniso_bias)));
          spv::Id lod_steps = builder_->makeFloatConstant(64.0f);
          spv::Id tap_lod = builder_->createNoContractionBinOp(
              spv::OpFAdd, type_float_,
              builder_->createNoContractionBinOp(
                  spv::OpFDiv, type_float_,
                  builder_->createUnaryBuiltinCall(
                      type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
                      builder_->createNoContractionBinOp(
                          spv::OpFMul, type_float_, anisotropic_lod,
                          lod_steps)),
                  lod_steps),
              lod);

          // Measured on a console: the tap count is the axis ratio rounded up
          // to a power of two, at most the anisotropy and the major axis
          // rounded up to a power of two. The taps cover min(major, 2 *
          // (major - minor) rounded up to a power of two) of the major axis,
          // each centered on its share. The walk needs the mag aniso walk bit
          // of the fetch constant word 4 at an LOD of at most 0 and the min
          // one above, otherwise a single tap is taken.
          auto pow2_ceil = [&](spv::Id value) {
            return builder_->createUnaryBuiltinCall(
                type_float_, ext_inst_glsl_std_450_, GLSLstd450Exp2,
                builder_->createUnaryBuiltinCall(
                    type_float_, ext_inst_glsl_std_450_, GLSLstd450Ceil,
                    builder_->createUnaryBuiltinCall(
                        type_float_, ext_inst_glsl_std_450_, GLSLstd450Log2,
                        builder_->createBinBuiltinCall(
                            type_float_, ext_inst_glsl_std_450_, GLSLstd450FMax,
                            value, length_min))));
          };
          spv::Id walk_tap_count = builder_->createTriBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450FClamp,
              builder_->createBinBuiltinCall(
                  type_float_, ext_inst_glsl_std_450_, GLSLstd450FMin,
                  pow2_ceil(builder_->createNoContractionBinOp(
                      spv::OpFDiv, type_float_, major_length, minor_length)),
                  pow2_ceil(major_length)),
              const_float_1_, max_tap_count);
          spv::Id walk_enabled = builder_->createBinOp(
              spv::OpINotEqual, type_bool_,
              builder_->createTriOp(
                  spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_4,
                  builder_->createTriOp(
                      spv::OpSelect, type_uint_,
                      builder_->createBinOp(spv::OpFOrdGreaterThan, type_bool_,
                                            tap_lod, const_float_0_),
                      builder_->makeUintConstant(11),
                      builder_->makeUintConstant(10)),
                  builder_->makeUintConstant(1)),
              const_uint_0_);
          spv::Id tap_count =
              builder_->createTriOp(spv::OpSelect, type_float_, walk_enabled,
                                    walk_tap_count, const_float_1_);
          spv::Id tap_count_rcp = builder_->createNoContractionBinOp(
              spv::OpFDiv, type_float_, const_float_1_, tap_count);
          // The covered part of the major axis as a fraction of it.
          spv::Id walk_fraction = builder_->createNoContractionBinOp(
              spv::OpFDiv, type_float_,
              builder_->createBinBuiltinCall(
                  type_float_, ext_inst_glsl_std_450_, GLSLstd450FMin,
                  major_length,
                  builder_->createNoContractionBinOp(
                      spv::OpFMul, type_float_,
                      builder_->makeFloatConstant(2.0f),
                      pow2_ceil(builder_->createNoContractionBinOp(
                          spv::OpFSub, type_float_, major_length,
                          minor_length)))),
              major_length);
          spv::Builder::TextureParameters tap_parameters = texture_parameters;
          tap_parameters.gradX = spv::NoResult;
          tap_parameters.gradY = spv::NoResult;
          tap_parameters.lod = tap_lod;

          spv::Id var_tap_sums[2];
          for (uint32_t i = 0; i < 2; ++i) {
            var_tap_sums[i] = builder_->createVariable(
                spv::NoPrecision, spv::StorageClassFunction, type_float4_,
                i ? "xe_var_tfetch_aniso_sum_signed"
                  : "xe_var_tfetch_aniso_sum_unsigned");
            builder_->createStore(const_float4_0_, var_tap_sums[i]);
          }
          spv::Id var_tap_index = builder_->createVariable(
              spv::NoPrecision, spv::StorageClassFunction, type_float_,
              "xe_var_tfetch_aniso_tap");
          builder_->createStore(const_float_0_, var_tap_index);
          spv::Builder::LoopBlocks& tap_loop = builder_->makeNewLoop();
          builder_->createBranch(&tap_loop.head);
          builder_->setBuildPoint(&tap_loop.head);
          spv::Id tap_index =
              builder_->createLoad(var_tap_index, spv::NoPrecision);
          spv::Id tap_remaining = builder_->createBinOp(
              spv::OpFOrdLessThan, type_bool_, tap_index, tap_count);
          uint_vector_temp_.clear();
          builder_->createLoopMerge(&tap_loop.merge, &tap_loop.continue_target,
                                    spv::LoopControlDontUnrollMask,
                                    uint_vector_temp_);
          builder_->createConditionalBranch(tap_remaining, &tap_loop.body,
                                            &tap_loop.merge);
          builder_->setBuildPoint(&tap_loop.body);
          {
            // ((index + 0.5) / count - 0.5) of the covered part.
            spv::Id tap_offset = builder_->createNoContractionBinOp(
                spv::OpFMul, type_float_,
                builder_->createNoContractionBinOp(
                    spv::OpFSub, type_float_,
                    builder_->createNoContractionBinOp(
                        spv::OpFMul, type_float_,
                        builder_->createNoContractionBinOp(
                            spv::OpFAdd, type_float_, tap_index,
                            builder_->makeFloatConstant(0.5f)),
                        tap_count_rcp),
                    builder_->makeFloatConstant(0.5f)),
                walk_fraction);
            id_vector_temp_.clear();
            for (uint32_t i = 0; i < 2; ++i) {
              id_vector_temp_.push_back(builder_->createNoContractionBinOp(
                  spv::OpFAdd, type_float_, coordinates[i],
                  builder_->createNoContractionBinOp(
                      spv::OpFMul, type_float_, major_axis[i], tap_offset)));
            }
            id_vector_temp_.push_back(coordinates[2]);
            tap_parameters.coords = builder_->createCompositeConstruct(
                type_float3_, id_vector_temp_);
            spv::Id tap_results[2];
            SampleTexture(tap_parameters, spv::ImageOperandsLodMask,
                          image_2d_array_or_cube_unsigned,
                          image_2d_array_or_cube_signed, sampler,
                          is_any_unsigned, is_any_signed, tap_results[0],
                          tap_results[1]);
            for (uint32_t i = 0; i < 2; ++i) {
              builder_->createStore(
                  builder_->createNoContractionBinOp(
                      spv::OpFAdd, type_float4_,
                      builder_->createLoad(var_tap_sums[i], spv::NoPrecision),
                      tap_results[i]),
                  var_tap_sums[i]);
            }
          }
          builder_->createBranch(&tap_loop.continue_target);
          builder_->setBuildPoint(&tap_loop.continue_target);
          builder_->createStore(
              builder_->createNoContractionBinOp(spv::OpFAdd, type_float_,
                                                 tap_index, const_float_1_),
              var_tap_index);
          builder_->createBranch(&tap_loop.head);
          builder_->closeLoop();
          builder_->setBuildPoint(&tap_loop.merge);
          sample_result_unsigned = builder_->createNoContractionBinOp(
              spv::OpVectorTimesScalar, type_float4_,
              builder_->createLoad(var_tap_sums[0], spv::NoPrecision),
              tap_count_rcp);
          sample_result_signed = builder_->createNoContractionBinOp(
              spv::OpVectorTimesScalar, type_float4_,
              builder_->createLoad(var_tap_sums[1], spv::NoPrecision),
              tap_count_rcp);
        } else {
          if (use_computed_lod && !use_lod_bias) {
            texture_parameters.gradX = gradients_h;
            texture_parameters.gradY = gradients_v;
          }
          id_vector_temp_.clear();
          for (uint32_t i = 0; i < 3; ++i) {
            id_vector_temp_.push_back(coordinates[i]);
          }
          texture_parameters.coords =
              builder_->createCompositeConstruct(type_float3_, id_vector_temp_);
          SampleTexture(texture_parameters, image_operands_mask,
                        image_2d_array_or_cube_unsigned,
                        image_2d_array_or_cube_signed, sampler, is_any_unsigned,
                        is_any_signed, sample_result_unsigned,
                        sample_result_signed);
        }
        if (float16_byte_filter_if) {
          float16_byte_filter_if->makeEndIf();
          sample_result_unsigned = float16_byte_filter_if->createMergePhi(
              float16_byte_filter_result, sample_result_unsigned);
          sample_result_signed = float16_byte_filter_if->createMergePhi(
              float16_byte_filter_result, sample_result_signed);
        }

        // Swizzle the result components manually if needed, to `result`.
        // Because the same host format component may be replicated into
        // multiple guest components (such as for formats with less than 4
        // components), yet the signedness is per-guest-component, it's not
        // possible to apply the signedness to host components before swizzling,
        // so doing it during (for unsigned vs. signed) and after (for biased
        // and gamma) swizzling.
        if (!features_.image_view_format_swizzle) {
          id_vector_temp_.clear();
          id_vector_temp_.push_back(
              builder_->makeIntConstant(kSystemConstantTextureSwizzles));
          id_vector_temp_.push_back(
              builder_->makeIntConstant(fetch_constant_index >> 3));
          id_vector_temp_.push_back(
              builder_->makeIntConstant((fetch_constant_index >> 1) & 3));
          // All 32 bits containing the values (24 bits) for 2 fetch constants.
          spv::Id swizzle_word = builder_->createLoad(
              builder_->createAccessChain(spv::StorageClassUniform,
                                          uniform_system_constants_,
                                          id_vector_temp_),
              spv::NoPrecision);
          uint32_t swizzle_word_offset = 3 * 4 * (fetch_constant_index & 1);
          spv::Id const_float_1 = builder_->makeFloatConstant(1.0f);
          uint32_t result_remaining_components = used_result_nonzero_components;
          uint32_t result_component_index;
          while (xe::bit_scan_forward(result_remaining_components,
                                      &result_component_index)) {
            result_remaining_components &=
                ~(UINT32_C(1) << result_component_index);
            uint32_t swizzle_bit_0_value =
                UINT32_C(1)
                << (swizzle_word_offset + 3 * result_component_index);
            spv::Id swizzle_bit_0 = builder_->createBinOp(
                spv::OpINotEqual, type_bool_,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, type_uint_, swizzle_word,
                    builder_->makeUintConstant(swizzle_bit_0_value)),
                const_uint_0_);
            // Bit 2 - X/Y/Z/W or 0/1.
            spv::Id swizzle_bit_2 = builder_->createBinOp(
                spv::OpINotEqual, type_bool_,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, type_uint_, swizzle_word,
                    builder_->makeUintConstant(swizzle_bit_0_value << 2)),
                const_uint_0_);
            SpirvBuilder::IfBuilder if_swizzle_constant(
                swizzle_bit_2, spv::SelectionControlDontFlattenMask, *builder_);
            spv::Id swizzle_result_constant;
            {
              // Constant values.
              // Bit 0 - 0 or 1.
              swizzle_result_constant = builder_->createTriOp(
                  spv::OpSelect, type_float_, swizzle_bit_0, const_float_1,
                  const_float_0_);
            }
            if_swizzle_constant.makeBeginElse();
            spv::Id swizzle_result_component;
            {
              // Fetched components.
              // Select whether the result is signed or unsigned (or biased or
              // gamma-corrected) based on the post-swizzle signedness.
              spv::Id swizzle_sample_result = builder_->createTriOp(
                  spv::OpSelect, type_float4_,
                  builder_->smearScalar(
                      spv::NoPrecision,
                      result_is_signed[result_component_index], type_bool4_),
                  sample_result_signed, sample_result_unsigned);
              // Bit 0 - X or Y, Z or W, 0 or 1.
              spv::Id swizzle_x_or_y = builder_->createTriOp(
                  spv::OpSelect, type_float_, swizzle_bit_0,
                  builder_->createCompositeExtract(swizzle_sample_result,
                                                   type_float_, 1),
                  builder_->createCompositeExtract(swizzle_sample_result,
                                                   type_float_, 0));
              spv::Id swizzle_z_or_w = builder_->createTriOp(
                  spv::OpSelect, type_float_, swizzle_bit_0,
                  builder_->createCompositeExtract(swizzle_sample_result,
                                                   type_float_, 3),
                  builder_->createCompositeExtract(swizzle_sample_result,
                                                   type_float_, 2));
              // Bit 1 - X/Y or Z/W.
              spv::Id swizzle_bit_1 = builder_->createBinOp(
                  spv::OpINotEqual, type_bool_,
                  builder_->createBinOp(
                      spv::OpBitwiseAnd, type_uint_, swizzle_word,
                      builder_->makeUintConstant(swizzle_bit_0_value << 1)),
                  const_uint_0_);
              swizzle_result_component = builder_->createTriOp(
                  spv::OpSelect, type_float_, swizzle_bit_1, swizzle_z_or_w,
                  swizzle_x_or_y);
            }
            if_swizzle_constant.makeEndIf();
            // Select between the constants and the fetched components.
            result[result_component_index] = if_swizzle_constant.createMergePhi(
                swizzle_result_constant, swizzle_result_component);
          }
        }

        // Apply the signednesses to all the needed components. If swizzling is
        // done in the shader rather than via the image view, unsigned or signed
        // source has already been selected into `result` - only need to bias or
        // to gamma-correct.
        spv::Id const_float_2 = builder_->makeFloatConstant(2.0f);
        spv::Id const_float_minus_1 = builder_->makeFloatConstant(-1.0f);
        {
          uint32_t result_remaining_components = used_result_nonzero_components;
          uint32_t result_component_index;
          while (xe::bit_scan_forward(result_remaining_components,
                                      &result_component_index)) {
            result_remaining_components &=
                ~(UINT32_C(1) << result_component_index);
            spv::Id sample_result_component_unsigned =
                features_.image_view_format_swizzle
                    ? builder_->createCompositeExtract(sample_result_unsigned,
                                                       type_float_,
                                                       result_component_index)
                    : result[result_component_index];
            spv::Block& block_sign_head = *builder_->getBuildPoint();
            spv::Block* block_sign_signed = features_.image_view_format_swizzle
                                                ? &builder_->makeNewBlock()
                                                : nullptr;
            spv::Block& block_sign_unsigned_biased = builder_->makeNewBlock();
            spv::Block& block_sign_gamma_start = builder_->makeNewBlock();
            spv::Block& block_sign_merge = builder_->makeNewBlock();
            builder_->createSelectionMerge(
                &block_sign_merge, spv::SelectionControlDontFlattenMask);
            {
              std::unique_ptr<spv::Instruction> sign_switch_op =
                  std::make_unique<spv::Instruction>(spv::OpSwitch);
              sign_switch_op->addIdOperand(
                  swizzled_signs[result_component_index]);
              // Make unsigned (do nothing, take the unsigned component in the
              // phi) the default, and also, if unsigned or signed has already
              // been selected in swizzling, make signed the default to since
              // it, just like unsigned, doesn't need any transformations.
              sign_switch_op->addIdOperand(block_sign_merge.getId());
              if (block_sign_signed) {
                sign_switch_op->addImmediateOperand(
                    uint32_t(xenos::TextureSign::kSigned));
                sign_switch_op->addIdOperand(block_sign_signed->getId());
              }
              sign_switch_op->addImmediateOperand(
                  uint32_t(xenos::TextureSign::kUnsignedBiased));
              sign_switch_op->addIdOperand(block_sign_unsigned_biased.getId());
              sign_switch_op->addImmediateOperand(
                  uint32_t(xenos::TextureSign::kGamma));
              sign_switch_op->addIdOperand(block_sign_gamma_start.getId());
              builder_->getBuildPoint()->addInstruction(
                  std::move(sign_switch_op));
            }
            if (block_sign_signed) {
              block_sign_signed->addPredecessor(&block_sign_head);
            }
            block_sign_unsigned_biased.addPredecessor(&block_sign_head);
            block_sign_gamma_start.addPredecessor(&block_sign_head);
            block_sign_merge.addPredecessor(&block_sign_head);
            // Signed.
            spv::Id sample_result_component_signed =
                sample_result_component_unsigned;
            if (block_sign_signed) {
              builder_->setBuildPoint(block_sign_signed);
              sample_result_component_signed = builder_->createCompositeExtract(
                  sample_result_signed, type_float_, result_component_index);
              builder_->createBranch(&block_sign_merge);
            }
            // Unsigned biased.
            builder_->setBuildPoint(&block_sign_unsigned_biased);
            // Decode as signed offset binary: (n - 2^(w - 1)) / (2^(w - 1) - 1)
            // This maps 128 to zero for 8 bit components, avoiding the 1/255
            // bias of 2 * u - 1. Leave the result unclamped until num_format is
            // applied, and keep 2 * u - 1 when the width is unknown or 1 bit.
            spv::Id biased_width_minus_1 = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, integer_scale_bits_packed,
                builder_->makeUintConstant(6 * result_component_index),
                builder_->makeUintConstant(4));
            spv::Id biased_half = builder_->createUnaryOp(
                spv::OpConvertUToF, type_float_,
                builder_->createBinOp(spv::OpShiftLeftLogical, type_uint_,
                                      builder_->makeUintConstant(1),
                                      biased_width_minus_1));
            spv::Id biased_exact = builder_->createNoContractionBinOp(
                spv::OpFSub, type_float_,
                builder_->createNoContractionBinOp(
                    spv::OpFMul, type_float_, sample_result_component_unsigned,
                    builder_->createNoContractionBinOp(
                        spv::OpFSub, type_float_,
                        builder_->createNoContractionBinOp(
                            spv::OpFMul, type_float_, biased_half,
                            const_float_2),
                        const_float_1_)),
                biased_half);
            biased_exact = builder_->createNoContractionBinOp(
                spv::OpFDiv, type_float_, biased_exact,
                builder_->createNoContractionBinOp(
                    spv::OpFSub, type_float_, biased_half, const_float_1_));
            spv::Id sample_result_component_unsigned_biased =
                builder_->createNoContractionBinOp(
                    spv::OpFMul, type_float_, sample_result_component_unsigned,
                    const_float_2);
            sample_result_component_unsigned_biased =
                builder_->createNoContractionBinOp(
                    spv::OpFAdd, type_float_,
                    sample_result_component_unsigned_biased,
                    const_float_minus_1);
            sample_result_component_unsigned_biased = builder_->createTriOp(
                spv::OpSelect, type_float_,
                builder_->createBinOp(spv::OpINotEqual, type_bool_,
                                      biased_width_minus_1, const_uint_0_),
                biased_exact, sample_result_component_unsigned_biased);
            builder_->createBranch(&block_sign_merge);
            // Gamma.
            builder_->setBuildPoint(&block_sign_gamma_start);
            spv::Id sample_result_component_gamma =
                SpirvShaderTranslator::PWLGammaToLinear(
                    builder_.get(), sample_result_component_unsigned, false,
                    ext_inst_glsl_std_450_);
            // Get the current build point for the phi operation not to assume
            // that it will be the same as before PWLGammaToLinear.
            spv::Block& block_sign_gamma_end = *builder_->getBuildPoint();
            builder_->createBranch(&block_sign_merge);
            // Merge.
            builder_->setBuildPoint(&block_sign_merge);
            {
              std::unique_ptr<spv::Instruction> sign_phi_op =
                  std::make_unique<spv::Instruction>(builder_->getUniqueId(),
                                                     type_float_, spv::OpPhi);
              if (block_sign_signed) {
                sign_phi_op->addIdOperand(sample_result_component_signed);
                sign_phi_op->addIdOperand(block_sign_signed->getId());
              }
              sign_phi_op->addIdOperand(
                  sample_result_component_unsigned_biased);
              sign_phi_op->addIdOperand(block_sign_unsigned_biased.getId());
              sign_phi_op->addIdOperand(sample_result_component_gamma);
              sign_phi_op->addIdOperand(block_sign_gamma_end.getId());
              sign_phi_op->addIdOperand(sample_result_component_unsigned);
              sign_phi_op->addIdOperand(block_sign_head.getId());
              result[result_component_index] = sign_phi_op->getResultId();
              builder_->getBuildPoint()->addInstruction(std::move(sign_phi_op));
            }
          }
        }

        // Apply num_format after signs/gamma.
        id_vector_temp_.clear();
        id_vector_temp_.insert(id_vector_temp_.cend(), result, result + 4);
        spv::Id integer_scale_result =
            builder_->createCompositeConstruct(type_float4_, id_vector_temp_);
        {
          // Uniform early out. Zero means leave the sample alone.
          // Bits 26 and 27 are for the coordinates, not a scale.
          spv::Id integer_scale_active = builder_->createBinOp(
              spv::OpINotEqual, type_bool_,
              builder_->createBinOp(
                  spv::OpBitwiseAnd, type_uint_, integer_scale_bits_packed,
                  builder_->makeUintConstant((UINT32_C(1) << 26) - 1)),
              const_uint_0_);
          SpirvBuilder::IfBuilder if_integer_scale(
              integer_scale_active, spv::SelectionControlMaskNone, *builder_);
          spv::Id integer_scale_result_converted;
          {
            spv::Id normalized = builder_->createBinOp(
                spv::OpINotEqual, type_bool_,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, type_uint_, integer_scale_bits_packed,
                    builder_->makeUintConstant(UINT32_C(1) << 24)),
                builder_->makeUintConstant(0));
            SpirvBuilder::IfBuilder if_normalized(
                normalized, spv::SelectionControlMaskNone, *builder_);
            spv::Id normalized_result = integer_scale_result;
            if (instr.AllowsPointSampling(use_computed_lod)) {
              // Reconstruct point sampled 4 to 6 bit unsigned components
              // using the guest conversion (see GetIntegerScaleBits).
              spv::Id has_grid = builder_->createBinOp(
                  spv::OpINotEqual, type_bool_,
                  builder_->createBinOp(
                      spv::OpBitwiseAnd, type_uint_, integer_scale_bits_packed,
                      builder_->makeUintConstant((UINT32_C(1) << 24) - 1)),
                  const_uint_0_);
              SpirvBuilder::IfBuilder if_grid(
                  has_grid, spv::SelectionControlMaskNone, *builder_);
              id_vector_temp_.clear();
              for (uint32_t i = 0; i < 4; ++i) {
                id_vector_temp_.push_back(builder_->makeUintConstant(i * 6));
              }
              spv::Id lane_bits = builder_->createBinOp(
                  spv::OpBitwiseAnd, type_uint4_,
                  builder_->createBinOp(
                      spv::OpShiftRightLogical, type_uint4_,
                      builder_->smearScalar(spv::NoPrecision,
                                            integer_scale_bits_packed,
                                            type_uint4_),
                      builder_->makeCompositeConstant(type_uint4_,
                                                      id_vector_temp_)),
                  builder_->smearScalar(spv::NoPrecision,
                                        builder_->makeUintConstant(0x3F),
                                        type_uint4_));
              spv::Id width = builder_->createBinOp(
                  spv::OpBitwiseAnd, type_uint4_, lane_bits,
                  builder_->smearScalar(spv::NoPrecision,
                                        builder_->makeUintConstant(0xF),
                                        type_uint4_));
              spv::Id pow2_width = builder_->createUnaryOp(
                  spv::OpConvertUToF, type_float4_,
                  builder_->createBinOp(
                      spv::OpShiftLeftLogical, type_uint4_,
                      builder_->smearScalar(spv::NoPrecision,
                                            builder_->makeUintConstant(2),
                                            type_uint4_),
                      width));
              // The texel n from the host's n / (2^w - 1).
              spv::Id texel = builder_->createUnaryBuiltinCall(
                  type_float4_, ext_inst_glsl_std_450_, GLSLstd450RoundEven,
                  builder_->createNoContractionBinOp(
                      spv::OpFMul, type_float4_, integer_scale_result,
                      builder_->createNoContractionBinOp(
                          spv::OpFSub, type_float4_, pow2_width,
                          const_float4_1_)));
              // n * (2^w + 1) / 2^(2w), where the packed component field
              // is 1 to 15 (unsigned with a nonzero width field).
              spv::Id snapped = builder_->createTriOp(
                  spv::OpSelect, type_float4_,
                  builder_->createBinOp(
                      spv::OpULessThan, type_bool4_,
                      builder_->createBinOp(
                          spv::OpISub, type_uint4_, lane_bits,
                          builder_->smearScalar(spv::NoPrecision,
                                                builder_->makeUintConstant(1),
                                                type_uint4_)),
                      builder_->smearScalar(spv::NoPrecision,
                                            builder_->makeUintConstant(15),
                                            type_uint4_)),
                  builder_->createNoContractionBinOp(
                      spv::OpFDiv, type_float4_,
                      builder_->createNoContractionBinOp(
                          spv::OpFMul, type_float4_, texel,
                          builder_->createNoContractionBinOp(
                              spv::OpFAdd, type_float4_, pow2_width,
                              const_float4_1_)),
                      builder_->createNoContractionBinOp(
                          spv::OpFMul, type_float4_, pow2_width, pow2_width)),
                  integer_scale_result);
              if_grid.makeEndIf();
              normalized_result =
                  if_grid.createMergePhi(snapped, integer_scale_result);
            }
            // Only round unsigned normalized components to 16 fractional bits.
            spv::Id rounded_result = builder_->createNoContractionBinOp(
                spv::OpVectorTimesScalar, type_float4_, normalized_result,
                builder_->makeFloatConstant(65536.0f));
            rounded_result = builder_->createUnaryBuiltinCall(
                type_float4_, ext_inst_glsl_std_450_, GLSLstd450RoundEven,
                rounded_result);
            rounded_result = builder_->createNoContractionBinOp(
                spv::OpVectorTimesScalar, type_float4_, rounded_result,
                builder_->makeFloatConstant(1.0f / 65536.0f));
            id_vector_temp_.clear();
            for (uint32_t i = 0; i < 4; ++i) {
              id_vector_temp_.push_back(builder_->makeUintConstant(i * 6 + 4));
            }
            spv::Id lane_signs = builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint4_,
                builder_->createBinOp(
                    spv::OpShiftRightLogical, type_uint4_,
                    builder_->smearScalar(spv::NoPrecision,
                                          integer_scale_bits_packed,
                                          type_uint4_),
                    builder_->makeCompositeConstant(type_uint4_,
                                                    id_vector_temp_)),
                builder_->smearScalar(spv::NoPrecision,
                                      builder_->makeUintConstant(3),
                                      type_uint4_));
            normalized_result = builder_->createTriOp(
                spv::OpSelect, type_float4_,
                builder_->createBinOp(spv::OpIEqual, type_bool4_, lane_signs,
                                      const_uint4_0_),
                rounded_result, normalized_result);
            // Clamp normalized unsigned-biased components to -1. Post-filtering
            // clamping can put mixtures with a stored value of 0 up to one
            // component code below the result of clamping each texel before.
            // TODO(boma): Guest clamping needs to be verified on real hardware.
            normalized_result = builder_->createTriOp(
                spv::OpSelect, type_float4_,
                builder_->createBinOp(
                    spv::OpIEqual, type_bool4_, lane_signs,
                    builder_->smearScalar(
                        spv::NoPrecision,
                        builder_->makeUintConstant(
                            uint32_t(xenos::TextureSign::kUnsignedBiased)),
                        type_uint4_)),
                builder_->createBinBuiltinCall(
                    type_float4_, ext_inst_glsl_std_450_, GLSLstd450FMax,
                    normalized_result,
                    builder_->smearScalar(spv::NoPrecision, const_float_minus_1,
                                          type_float4_)),
                normalized_result);
            if_normalized.makeBeginElse();
            spv::Id const_uint_1 = builder_->makeUintConstant(1);
            id_vector_temp_.clear();
            for (uint32_t i = 0; i < 4; ++i) {
              id_vector_temp_.push_back(builder_->makeUintConstant(i * 6));
            }
            spv::Id scale_bits = builder_->createBinOp(
                spv::OpShiftRightLogical, type_uint4_,
                builder_->smearScalar(spv::NoPrecision,
                                      integer_scale_bits_packed, type_uint4_),
                builder_->makeCompositeConstant(type_uint4_, id_vector_temp_));
            scale_bits = builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint4_, scale_bits,
                builder_->smearScalar(spv::NoPrecision,
                                      builder_->makeUintConstant(0x3F),
                                      type_uint4_));
            spv::Id const_uint4_1 = builder_->smearScalar(
                spv::NoPrecision, const_uint_1, type_uint4_);
            // Restore integer values with 2^w - 1 for unsigned components
            // and 2^(w - 1) - 1 for signed and unsigned-biased.
            spv::Id scale_shift = builder_->createBinOp(
                spv::OpIAdd, type_uint4_,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, type_uint4_, scale_bits,
                    builder_->smearScalar(spv::NoPrecision,
                                          builder_->makeUintConstant(0xF),
                                          type_uint4_)),
                const_uint4_1);
            // Signed (1) and biased (2) take one off the shift.
            spv::Id scale_halved = builder_->createBinOp(
                spv::OpULessThan, type_bool4_,
                builder_->createBinOp(
                    spv::OpISub, type_uint4_,
                    builder_->createBinOp(
                        spv::OpShiftRightLogical, type_uint4_, scale_bits,
                        builder_->smearScalar(spv::NoPrecision,
                                              builder_->makeUintConstant(4),
                                              type_uint4_)),
                    const_uint4_1),
                builder_->smearScalar(spv::NoPrecision,
                                      builder_->makeUintConstant(2),
                                      type_uint4_));
            scale_shift = builder_->createBinOp(
                spv::OpISub, type_uint4_, scale_shift,
                builder_->createTriOp(spv::OpSelect, type_uint4_, scale_halved,
                                      const_uint4_1, const_uint4_0_));
            spv::Id scale_uint = builder_->createBinOp(
                spv::OpISub, type_uint4_,
                builder_->createBinOp(spv::OpShiftLeftLogical, type_uint4_,
                                      const_uint4_1, scale_shift),
                const_uint4_1);
            // For 1 bit unsigned-biased components, use a scale of 0.5 and
            // an offset of -0.5 to recover -1 and 0.
            spv::Id scale_float = builder_->createUnaryOp(
                spv::OpConvertUToF, type_float4_, scale_uint);
            spv::Id const_float4_half = builder_->smearScalar(
                spv::NoPrecision, builder_->makeFloatConstant(0.5f),
                type_float4_);
            spv::Id scale_offset = builder_->createNoContractionBinOp(
                spv::OpFSub, type_float4_,
                builder_->createBinBuiltinCall(
                    type_float4_, ext_inst_glsl_std_450_, GLSLstd450FMin,
                    scale_float, const_float4_half),
                const_float4_half);
            scale_float = builder_->createBinBuiltinCall(
                type_float4_, ext_inst_glsl_std_450_, GLSLstd450FMax,
                scale_float, const_float4_half);
            spv::Id scaled_result = builder_->createNoContractionBinOp(
                spv::OpFAdd, type_float4_,
                builder_->createNoContractionBinOp(spv::OpFMul, type_float4_,
                                                   integer_scale_result,
                                                   scale_float),
                scale_offset);
            if (instr.AllowsPointSampling(use_computed_lod)) {
              // Host decode precision varies since NVIDIA bit replication turns
              // 1/31 into 8/255, giving a scaled value of 0.9725, and rounding
              // toward zero can leave the value just below the integer. Point
              // sampling gives the guest an integer texel value, while
              // filtering keeps the fractional result.
              spv::Id point_sampled = builder_->createBinOp(
                  spv::OpINotEqual, type_bool_,
                  builder_->createBinOp(
                      spv::OpBitwiseAnd, type_uint_, integer_scale_bits_packed,
                      builder_->makeUintConstant(UINT32_C(1) << 26)),
                  const_uint_0_);
              if (instr.dimension != xenos::FetchOpDimension::k3DOrStacked &&
                  instr.attributes.mag_filter == xenos::TextureFilter::kPoint &&
                  instr.attributes.min_filter == xenos::TextureFilter::kPoint) {
                // The instruction overrides the filters of the fetch constant,
                // so only blending between mips can give a fraction.
                spv::Id no_mip_blend = builder_->makeBoolConstant(true);
                if (instr.attributes.mip_filter ==
                    xenos::TextureFilter::kUseFetchConst) {
                  auto extract = [&](spv::Id word, uint32_t offset,
                                     uint32_t count) {
                    return builder_->createTriOp(
                        spv::OpBitFieldUExtract, type_uint_, word,
                        builder_->makeUintConstant(offset),
                        builder_->makeUintConstant(count));
                  };
                  // mip_filter is in the word 3 bits 23:24, mip_min_level and
                  // mip_max_level are in the word 4 bits 2:5 and 6:9.
                  no_mip_blend = builder_->createBinOp(
                      spv::OpLogicalOr, type_bool_,
                      builder_->createBinOp(
                          spv::OpINotEqual, type_bool_,
                          extract(builder_->createUnaryOp(
                                      spv::OpBitcast, type_uint_,
                                      fetch_constant_word_3_signed),
                                  23, 2),
                          builder_->makeUintConstant(
                              uint32_t(xenos::TextureFilter::kLinear))),
                      builder_->createBinOp(
                          spv::OpULessThanEqual, type_bool_,
                          extract(fetch_constant_word_4, 6, 4),
                          extract(fetch_constant_word_4, 2, 4)));
                }
                point_sampled = builder_->createBinOp(
                    spv::OpLogicalOr, type_bool_, point_sampled, no_mip_blend);
              }
              scaled_result = builder_->createTriOp(
                  spv::OpSelect, type_float4_,
                  builder_->smearScalar(spv::NoPrecision, point_sampled,
                                        type_bool4_),
                  builder_->createUnaryBuiltinCall(
                      type_float4_, ext_inst_glsl_std_450_, GLSLstd450RoundEven,
                      scaled_result),
                  scaled_result);
            }
            if_normalized.makeEndIf();
            integer_scale_result_converted =
                if_normalized.createMergePhi(normalized_result, scaled_result);
          }
          if_integer_scale.makeEndIf();
          // Keep the original result when the scale branch is skipped.
          integer_scale_result = if_integer_scale.createMergePhi(
              integer_scale_result_converted, integer_scale_result);
        }
        uint32_t result_remaining_components = used_result_nonzero_components;
        uint32_t result_component_index;
        while (xe::bit_scan_forward(result_remaining_components,
                                    &result_component_index)) {
          result_remaining_components &=
              ~(UINT32_C(1) << result_component_index);
          result[result_component_index] = builder_->createCompositeExtract(
              integer_scale_result, type_float_, result_component_index);
        }

        // Apply the exponent bias from the bits 13:18 of the fetch constant
        // word 3. Without a bias the texel passes unchanged, which a
        // multiplication by 1 doesn't guarantee for NaN.
        spv::Id result_exponent = builder_->createTriOp(
            spv::OpBitFieldSExtract, type_int_, fetch_constant_word_3_signed,
            builder_->makeUintConstant(13), builder_->makeUintConstant(6));
        spv::Id result_exponent_zero = builder_->createBinOp(
            spv::OpIEqual, type_bool_, result_exponent, const_int_0_);
        spv::Id result_exponent_bias = builder_->createBinBuiltinCall(
            type_float_, ext_inst_glsl_std_450_, GLSLstd450Ldexp,
            const_float_1_, result_exponent);
        {
          uint32_t result_remaining_components = used_result_nonzero_components;
          uint32_t result_component_index;
          while (xe::bit_scan_forward(result_remaining_components,
                                      &result_component_index)) {
            result_remaining_components &=
                ~(UINT32_C(1) << result_component_index);
            result[result_component_index] = builder_->createTriOp(
                spv::OpSelect, type_float_, result_exponent_zero,
                result[result_component_index],
                builder_->createNoContractionBinOp(
                    spv::OpFMul, type_float_, result[result_component_index],
                    result_exponent_bias));
          }
        }
      }
    }
  }

  // Store the needed components of the result.
  spv::Id result_vector;
  if (used_result_component_count > 1) {
    id_vector_temp_.clear();
    uint32_t result_components_remaining = used_result_components;
    uint32_t result_component_index;
    while (xe::bit_scan_forward(result_components_remaining,
                                &result_component_index)) {
      result_components_remaining &= ~(UINT32_C(1) << result_component_index);
      id_vector_temp_.push_back(result[result_component_index]);
    }
    result_vector = builder_->createCompositeConstruct(
        type_float_vectors_[used_result_component_count - 1], id_vector_temp_);
  } else {
    uint32_t result_component_index;
    xe::bit_scan_forward(used_result_components, &result_component_index);
    result_vector = result[result_component_index];
  }
  store_result(result_vector);
  BisectSnapshotAfterInstruction();
}

size_t SpirvShaderTranslator::FindOrAddTextureBinding(
    uint32_t fetch_constant, xenos::FetchOpDimension dimension,
    bool is_signed) {
  // 1D and 2D textures (including stacked ones) are treated as 2D arrays for
  // binding and coordinate simplicity.
  if (dimension == xenos::FetchOpDimension::k1D) {
    dimension = xenos::FetchOpDimension::k2D;
  }
  for (size_t i = 0; i < texture_bindings_.size(); ++i) {
    const TextureBinding& texture_binding = texture_bindings_[i];
    if (texture_binding.fetch_constant == fetch_constant &&
        texture_binding.dimension == dimension &&
        texture_binding.is_signed == is_signed) {
      return i;
    }
  }
  // TODO(Triang3l): Limit the total count to that actually supported by the
  // implementation.
  size_t new_texture_binding_index = texture_bindings_.size();
  TextureBinding& new_texture_binding = texture_bindings_.emplace_back();
  new_texture_binding.fetch_constant = fetch_constant;
  new_texture_binding.dimension = dimension;
  new_texture_binding.is_signed = is_signed;
  spv::Dim type_dimension;
  bool is_array;
  const char* dimension_name;
  switch (dimension) {
    case xenos::FetchOpDimension::k3DOrStacked:
      type_dimension = spv::Dim3D;
      is_array = false;
      dimension_name = "3d";
      break;
    case xenos::FetchOpDimension::kCube:
      type_dimension = spv::DimCube;
      is_array = false;
      dimension_name = "cube";
      break;
    default:
      type_dimension = spv::Dim2D;
      is_array = true;
      dimension_name = "2d";
  }
  new_texture_binding.variable = builder_->createVariable(
      spv::NoPrecision, spv::StorageClassUniformConstant,
      builder_->makeImageType(type_float_, type_dimension, false, is_array,
                              false, 1, spv::ImageFormatUnknown),
      fmt::format("xe_texture{}_{}_{}", fetch_constant, dimension_name,
                  is_signed ? 's' : 'u')
          .c_str());
  builder_->addDecoration(
      new_texture_binding.variable, spv::DecorationDescriptorSet,
      int(is_vertex_shader() ? kDescriptorSetTexturesVertex
                             : kDescriptorSetTexturesPixel));
  builder_->addDecoration(new_texture_binding.variable, spv::DecorationBinding,
                          int(new_texture_binding_index));
  if (features_.spirv_version >= spv::Spv_1_4) {
    main_interface_.push_back(new_texture_binding.variable);
  }
  return new_texture_binding_index;
}

size_t SpirvShaderTranslator::FindOrAddSamplerBinding(
    uint32_t fetch_constant, xenos::TextureFilter mag_filter,
    xenos::TextureFilter min_filter, xenos::TextureFilter mip_filter,
    xenos::AnisoFilter aniso_filter) {
  if (aniso_filter != xenos::AnisoFilter::kUseFetchConst) {
    // TODO(Triang3l): Limit to what's actually supported by the implementation.
    aniso_filter = std::min(aniso_filter, xenos::AnisoFilter::kMax_16_1);
  }
  for (size_t i = 0; i < sampler_bindings_.size(); ++i) {
    const SamplerBinding& sampler_binding = sampler_bindings_[i];
    if (sampler_binding.fetch_constant == fetch_constant &&
        sampler_binding.mag_filter == mag_filter &&
        sampler_binding.min_filter == min_filter &&
        sampler_binding.mip_filter == mip_filter &&
        sampler_binding.aniso_filter == aniso_filter) {
      return i;
    }
  }
  // TODO(Triang3l): Limit the total count to that actually supported by the
  // implementation.
  size_t new_sampler_binding_index = sampler_bindings_.size();
  SamplerBinding& new_sampler_binding = sampler_bindings_.emplace_back();
  new_sampler_binding.fetch_constant = fetch_constant;
  new_sampler_binding.mag_filter = mag_filter;
  new_sampler_binding.min_filter = min_filter;
  new_sampler_binding.mip_filter = mip_filter;
  new_sampler_binding.aniso_filter = aniso_filter;
  std::ostringstream name;
  static constexpr char kFilterSuffixes[] = {'p', 'l', 'b', 'f'};
  name << "xe_sampler" << fetch_constant << '_'
       << kFilterSuffixes[uint32_t(mag_filter)]
       << kFilterSuffixes[uint32_t(min_filter)]
       << kFilterSuffixes[uint32_t(mip_filter)];
  if (aniso_filter != xenos::AnisoFilter::kUseFetchConst) {
    if (aniso_filter == xenos::AnisoFilter::kDisabled) {
      name << "_a0";
    } else {
      name << "_a" << (UINT32_C(1) << (uint32_t(aniso_filter) - 1));
    }
  }
  new_sampler_binding.variable = builder_->createVariable(
      spv::NoPrecision, spv::StorageClassUniformConstant,
      builder_->makeSamplerType(), name.str().c_str());
  builder_->addDecoration(
      new_sampler_binding.variable, spv::DecorationDescriptorSet,
      int(is_vertex_shader() ? kDescriptorSetTexturesVertex
                             : kDescriptorSetTexturesPixel));
  // The binding indices will be specified later after all textures are added as
  // samplers are located after images in the descriptor set.
  if (features_.spirv_version >= spv::Spv_1_4) {
    main_interface_.push_back(new_sampler_binding.variable);
  }
  return new_sampler_binding_index;
}

spv::Id SpirvShaderTranslator::TextureFetchLod(
    const ParsedTextureFetchInstruction& instr,
    spv::Id fetch_constant_word_4_signed, bool ignore_register_lod) {
  // Accumulate the explicit LOD (or LOD bias) sources (in D3D11.3 specification
  // order: specified LOD + sampler LOD bias + instruction LOD bias).
  // Fetch constant LOD (bits 12:21 of the word 4).
  spv::Id lod = builder_->createNoContractionBinOp(
      spv::OpFMul, type_float_,
      builder_->createUnaryOp(
          spv::OpConvertSToF, type_float_,
          builder_->createTriOp(
              spv::OpBitFieldSExtract, type_int_, fetch_constant_word_4_signed,
              builder_->makeUintConstant(12), builder_->makeUintConstant(10))),
      builder_->makeFloatConstant(1.0f / 32.0f));
  // Register LOD.
  if (instr.attributes.use_register_lod && !ignore_register_lod) {
    lod = builder_->createNoContractionBinOp(
        spv::OpFAdd, type_float_,
        builder_->createLoad(var_main_tfetch_lod_, spv::NoPrecision), lod);
  }
  // Instruction LOD bias.
  if (instr.attributes.lod_bias) {
    lod = builder_->createNoContractionBinOp(
        spv::OpFAdd, type_float_, lod,
        builder_->makeFloatConstant(instr.attributes.lod_bias));
  }
  return lod;
}

spv::Id SpirvShaderTranslator::SpecializeTextureState(
    spv::Id value, size_t specialization_offset) {
  if (!features_.texture_state_specialization || !is_pixel_shader()) {
    return value;
  }
  auto get_constant = [this](size_t offset) {
    size_t constant_id = offset / sizeof(uint32_t);
    spv::Id& constant = spec_constants_texture_state_[constant_id];
    if (constant == spv::NoResult) {
      constant = offset == offsetof(TextureStateSpecialization, enabled)
                     ? builder_->makeBoolConstant(false, true)
                     : builder_->makeUintConstant(0u, true);
      builder_->addDecoration(constant, spv::DecorationSpecId,
                              int(constant_id));
    }
    return constant;
  };
  return builder_->createTriOp(
      spv::OpSelect, type_uint_,
      get_constant(offsetof(TextureStateSpecialization, enabled)),
      get_constant(specialization_offset), value);
}

void SpirvShaderTranslator::SampleTexture(
    spv::Builder::TextureParameters& texture_parameters,
    spv::ImageOperandsMask image_operands_mask, spv::Id image_unsigned,
    spv::Id image_signed, spv::Id sampler, spv::Id is_any_unsigned,
    spv::Id is_any_signed, spv::Id& result_unsigned_out,
    spv::Id& result_signed_out, spv::Id lerp_factor,
    spv::Id lerp_first_unsigned, spv::Id lerp_first_signed) {
  for (uint32_t i = 0; i < 2; ++i) {
    SpirvBuilder::IfBuilder sign_if(i ? is_any_signed : is_any_unsigned,
                                    spv::SelectionControlDontFlattenMask,
                                    *builder_);
    spv::Id sign_result;
    {
      spv::Id image = i ? image_signed : image_unsigned;
      // OpSampledImage must be in the same block as where its result is used.
      texture_parameters.sampler = builder_->createBinOp(
          spv::OpSampledImage,
          builder_->makeSampledImageType(builder_->getTypeId(image)), image,
          sampler);
      sign_result = builder_->createTextureCall(
          spv::NoPrecision, type_float4_, false, false, false, false, false,
          texture_parameters, image_operands_mask);
      if (lerp_factor != spv::NoResult) {
        spv::Id lerp_first = i ? lerp_first_signed : lerp_first_unsigned;
        if (lerp_first != spv::NoResult) {
          spv::Id lerp_difference = builder_->createNoContractionBinOp(
              spv::OpVectorTimesScalar, type_float4_,
              builder_->createNoContractionBinOp(spv::OpFSub, type_float4_,
                                                 sign_result, lerp_first),
              lerp_factor);
          sign_result = builder_->createNoContractionBinOp(
              spv::OpFAdd, type_float4_, lerp_first, lerp_difference);
        }
      }
    }
    sign_if.makeEndIf();
    // This may overwrite the first lerp endpoint for the sign (such usage of
    // this function is allowed).
    (i ? result_signed_out : result_unsigned_out) =
        sign_if.createMergePhi(sign_result, const_float4_0_);
  }
}

spv::Id SpirvShaderTranslator::SampleTextureFloat16Bytes(
    spv::Id coordinate_x, spv::Id coordinate_y, spv::Id image_unsigned,
    spv::Id image_signed, spv::Id is_any_unsigned,
    spv::Id fetch_constant_word_0) {
  // Measured on a console: the Xenos lerps the high and the low byte of each
  // half of the 2x2 footprint separately as 8-bit integers, with 6-bit weights
  // per axis, truncating, and reads exponent 31 of the result as a normal one.
  auto uint4_constant = [&](uint32_t value) {
    spv::Id component = builder_->makeUintConstant(value);
    id_vector_temp_.clear();
    id_vector_temp_.resize(4, component);
    return builder_->makeCompositeConstant(type_uint4_, id_vector_temp_);
  };
  auto int4_constant = [&](int32_t value) {
    spv::Id component = builder_->makeIntConstant(value);
    id_vector_temp_.clear();
    id_vector_temp_.resize(4, component);
    return builder_->makeCompositeConstant(type_int4_, id_vector_temp_);
  };

  // Clamp modes of the two texels along X, then Y. Like the host samplers, the
  // halfway modes clamp to the edge.
  id_vector_temp_.clear();
  for (uint32_t i = 0; i < 2; ++i) {
    spv::Id clamp_mode = builder_->createTriOp(
        spv::OpBitFieldUExtract, type_uint_, fetch_constant_word_0,
        builder_->makeUintConstant(10 + 3 * i), builder_->makeUintConstant(3));
    id_vector_temp_.push_back(clamp_mode);
    id_vector_temp_.push_back(clamp_mode);
  }
  spv::Id clamp_modes =
      builder_->createCompositeConstruct(type_uint4_, id_vector_temp_);
  spv::Id clamp_mirrored = builder_->createBinOp(
      spv::OpINotEqual, type_bool4_,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint4_, clamp_modes,
                            uint4_constant(1)),
      const_uint4_0_);
  spv::Id clamp_clamped = builder_->createBinOp(
      spv::OpUGreaterThanEqual, type_bool4_, clamp_modes, uint4_constant(2));

  id_vector_temp_.clear();
  id_vector_temp_.push_back(coordinate_x);
  id_vector_temp_.push_back(coordinate_y);
  spv::Id coordinates =
      builder_->createCompositeConstruct(type_float2_, id_vector_temp_);

  // Texels (X0, Y0), (X1, Y0), (X0, Y1), (X1, Y1) of the footprint, and their
  // weights in 1/4096.
  auto fetch_footprint = [&](spv::Id image, spv::Id(&texels_out)[4],
                             spv::Id& weights_out) {
    spv::Builder::TextureParameters size_parameters = {};
    size_parameters.sampler = image;
    size_parameters.lod = const_int_0_;
    uint_vector_temp_.clear();
    uint_vector_temp_.push_back(0);
    uint_vector_temp_.push_back(1);
    spv::Id size = builder_->createRvalueSwizzle(
        spv::NoPrecision, type_int2_,
        builder_->createTextureQueryCall(spv::OpImageQuerySizeLod,
                                         size_parameters, false),
        uint_vector_temp_);
    id_vector_temp_.clear();
    id_vector_temp_.resize(2, builder_->makeFloatConstant(0.5f));
    spv::Id position = builder_->createNoContractionBinOp(
        spv::OpFSub, type_float2_,
        builder_->createNoContractionBinOp(
            spv::OpFMul, type_float2_, coordinates,
            builder_->createUnaryOp(spv::OpConvertSToF, type_float2_, size)),
        builder_->makeCompositeConstant(type_float2_, id_vector_temp_));
    spv::Id position_first = builder_->createUnaryBuiltinCall(
        type_float2_, ext_inst_glsl_std_450_, GLSLstd450Floor, position);
    spv::Id weights_second = builder_->createUnaryBuiltinCall(
        type_float2_, ext_inst_glsl_std_450_, GLSLstd450Floor,
        builder_->createNoContractionBinOp(
            spv::OpVectorTimesScalar, type_float2_,
            builder_->createNoContractionBinOp(spv::OpFSub, type_float2_,
                                               position, position_first),
            builder_->makeFloatConstant(64.0f)));
    spv::Id const_float_64 = builder_->makeFloatConstant(64.0f);
    spv::Id axis_weights[2][2];
    for (uint32_t i = 0; i < 2; ++i) {
      axis_weights[i][1] =
          builder_->createCompositeExtract(weights_second, type_float_, i);
      axis_weights[i][0] = builder_->createNoContractionBinOp(
          spv::OpFSub, type_float_, const_float_64, axis_weights[i][1]);
    }
    id_vector_temp_.clear();
    for (uint32_t i = 0; i < 4; ++i) {
      id_vector_temp_.push_back(builder_->createNoContractionBinOp(
          spv::OpFMul, type_float_, axis_weights[0][i & 1],
          axis_weights[1][i >> 1]));
    }
    weights_out =
        builder_->createCompositeConstruct(type_float4_, id_vector_temp_);

    // The texels of the footprint along X, then Y, addressed.
    spv::Id first =
        builder_->createUnaryOp(spv::OpConvertFToS, type_int2_, position_first);
    spv::Id const_int_1 = builder_->makeIntConstant(1);
    id_vector_temp_.clear();
    for (uint32_t i = 0; i < 2; ++i) {
      spv::Id axis_first =
          builder_->createCompositeExtract(first, type_int_, i);
      id_vector_temp_.push_back(axis_first);
      id_vector_temp_.push_back(builder_->createBinOp(spv::OpIAdd, type_int_,
                                                      axis_first, const_int_1));
    }
    spv::Id texel_coordinates =
        builder_->createCompositeConstruct(type_int4_, id_vector_temp_);
    id_vector_temp_.clear();
    for (uint32_t i = 0; i < 2; ++i) {
      spv::Id axis_size = builder_->createCompositeExtract(size, type_int_, i);
      id_vector_temp_.push_back(axis_size);
      id_vector_temp_.push_back(axis_size);
    }
    spv::Id sizes =
        builder_->createCompositeConstruct(type_int4_, id_vector_temp_);
    spv::Id sizes_minus_1 =
        builder_->createBinOp(spv::OpISub, type_int4_, sizes, int4_constant(1));
    spv::Id repeated = builder_->createBinOp(spv::OpSMod, type_int4_,
                                             texel_coordinates, sizes);
    spv::Id mirror_periods =
        builder_->createBinOp(spv::OpIAdd, type_int4_, sizes, sizes);
    spv::Id in_mirror_period = builder_->createBinOp(
        spv::OpSMod, type_int4_, texel_coordinates, mirror_periods);
    spv::Id mirrored_repeated = builder_->createTriOp(
        spv::OpSelect, type_int4_,
        builder_->createBinOp(spv::OpSGreaterThanEqual, type_bool4_,
                              in_mirror_period, sizes),
        builder_->createBinOp(
            spv::OpISub, type_int4_,
            builder_->createBinOp(spv::OpISub, type_int4_, mirror_periods,
                                  int4_constant(1)),
            in_mirror_period),
        in_mirror_period);
    spv::Id clamped = builder_->createTriBuiltinCall(
        type_int4_, ext_inst_glsl_std_450_, GLSLstd450SClamp, texel_coordinates,
        const_int4_0_, sizes_minus_1);
    // -1 - x before 0.
    spv::Id mirrored_clamped = builder_->createBinBuiltinCall(
        type_int4_, ext_inst_glsl_std_450_, GLSLstd450SMin,
        builder_->createBinOp(
            spv::OpBitwiseXor, type_int4_, texel_coordinates,
            builder_->createBinOp(spv::OpShiftRightArithmetic, type_int4_,
                                  texel_coordinates, int4_constant(31))),
        sizes_minus_1);
    texel_coordinates = builder_->createTriOp(
        spv::OpSelect, type_int4_, clamp_clamped,
        builder_->createTriOp(spv::OpSelect, type_int4_, clamp_mirrored,
                              mirrored_clamped, clamped),
        builder_->createTriOp(spv::OpSelect, type_int4_, clamp_mirrored,
                              mirrored_repeated, repeated));

    for (uint32_t i = 0; i < 4; ++i) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->createCompositeExtract(
          texel_coordinates, type_int_, i & 1));
      id_vector_temp_.push_back(builder_->createCompositeExtract(
          texel_coordinates, type_int_, 2 + (i >> 1)));
      id_vector_temp_.push_back(const_int_0_);
      spv::Builder::TextureParameters fetch_parameters = {};
      fetch_parameters.sampler = image;
      fetch_parameters.coords =
          builder_->createCompositeConstruct(type_int3_, id_vector_temp_);
      fetch_parameters.lod = const_int_0_;
      texels_out[i] = builder_->createTextureCall(
          spv::NoPrecision, type_float4_, false, true, false, false, false,
          fetch_parameters, spv::ImageOperandsMaskNone);
    }
  };
  SpirvBuilder::IfBuilder if_unsigned(
      is_any_unsigned, spv::SelectionControlDontFlattenMask, *builder_);
  spv::Id texels_unsigned[4], weights_unsigned;
  fetch_footprint(image_unsigned, texels_unsigned, weights_unsigned);
  if_unsigned.makeBeginElse();
  spv::Id texels_signed[4], weights_signed;
  fetch_footprint(image_signed, texels_signed, weights_signed);
  if_unsigned.makeEndIf();
  spv::Id weights =
      if_unsigned.createMergePhi(weights_unsigned, weights_signed);
  spv::Id texels[4];
  for (uint32_t i = 0; i < 4; ++i) {
    texels[i] =
        if_unsigned.createMergePhi(texels_unsigned[i], texels_signed[i]);
  }

  // Sums of the weighted bytes, exact in floats as integers below 2^24.
  spv::Id const_uint4_8 = uint4_constant(8);
  spv::Id sums[2] = {const_float4_0_, const_float4_0_};
  for (uint32_t i = 0; i < 4; ++i) {
    spv::Id texel = texels[i];
    // The half the float was loaded from. Normal halves, infinities and NaNs
    // rebias the exponent, denormal ones are multiples of 2^-24.
    spv::Id texel_bits =
        builder_->createUnaryOp(spv::OpBitcast, type_uint4_, texel);
    spv::Id texel_magnitude = builder_->createBinOp(
        spv::OpBitwiseAnd, type_uint4_, texel_bits, uint4_constant(0x7FFFFFFF));
    spv::Id texel_half_normal = builder_->createBinOp(
        spv::OpISub, type_uint4_,
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint4_,
                              texel_magnitude, uint4_constant(13)),
        builder_->createTriOp(
            spv::OpSelect, type_uint4_,
            builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool4_,
                                  texel_magnitude, uint4_constant(0x7F800000)),
            uint4_constant((255 - 31) << 10),
            uint4_constant((127 - 15) << 10)));
    id_vector_temp_.clear();
    id_vector_temp_.resize(4, builder_->makeFloatConstant(16777216.0f));
    spv::Id texel_half_denormal = builder_->createUnaryOp(
        spv::OpConvertFToU, type_uint4_,
        builder_->createNoContractionBinOp(
            spv::OpFMul, type_float4_,
            builder_->createUnaryOp(spv::OpBitcast, type_float4_,
                                    texel_magnitude),
            builder_->makeCompositeConstant(type_float4_, id_vector_temp_)));
    spv::Id texel_half = builder_->createBinOp(
        spv::OpBitwiseOr, type_uint4_,
        builder_->createTriOp(
            spv::OpSelect, type_uint4_,
            builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool4_,
                                  texel_magnitude, uint4_constant(0x38800000)),
            texel_half_normal, texel_half_denormal),
        builder_->createBinOp(
            spv::OpBitwiseAnd, type_uint4_,
            builder_->createBinOp(spv::OpShiftRightLogical, type_uint4_,
                                  texel_bits, uint4_constant(16)),
            uint4_constant(0x8000)));
    spv::Id texel_bytes[] = {
        builder_->createBinOp(spv::OpBitwiseAnd, type_uint4_, texel_half,
                              uint4_constant(0xFF)),
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint4_, texel_half,
                              const_uint4_8),
    };
    spv::Id weight = builder_->createCompositeExtract(weights, type_float_, i);
    for (uint32_t j = 0; j < 2; ++j) {
      sums[j] = builder_->createNoContractionBinOp(
          spv::OpFAdd, type_float4_, sums[j],
          builder_->createNoContractionBinOp(
              spv::OpVectorTimesScalar, type_float4_,
              builder_->createUnaryOp(spv::OpConvertUToF, type_float4_,
                                      texel_bytes[j]),
              weight));
    }
  }
  spv::Id result_bytes[2];
  for (uint32_t i = 0; i < 2; ++i) {
    result_bytes[i] = builder_->createUnaryOp(
        spv::OpConvertFToU, type_uint4_,
        builder_->createNoContractionBinOp(
            spv::OpVectorTimesScalar, type_float4_, sums[i],
            builder_->makeFloatConstant(1.0f / 4096.0f)));
  }
  spv::Id result_half = builder_->createBinOp(
      spv::OpBitwiseOr, type_uint4_, result_bytes[0],
      builder_->createBinOp(spv::OpShiftLeftLogical, type_uint4_,
                            result_bytes[1], const_uint4_8));

  // Exponent 0 is denormal, others including 31 have the implicit 1.
  spv::Id result_exponent = builder_->createTriOp(
      spv::OpBitFieldUExtract, type_uint4_, result_half,
      builder_->makeUintConstant(10), builder_->makeUintConstant(5));
  spv::Id result_mantissa = builder_->createBinOp(
      spv::OpBitwiseAnd, type_uint4_, result_half, uint4_constant(0x3FF));
  spv::Id result_significand = builder_->createTriOp(
      spv::OpSelect, type_uint4_,
      builder_->createBinOp(spv::OpINotEqual, type_bool4_, result_exponent,
                            const_uint4_0_),
      builder_->createBinOp(spv::OpBitwiseOr, type_uint4_, result_mantissa,
                            uint4_constant(0x400)),
      result_mantissa);
  spv::Id result_magnitude = builder_->createBinBuiltinCall(
      type_float4_, ext_inst_glsl_std_450_, GLSLstd450Ldexp,
      builder_->createUnaryOp(spv::OpConvertUToF, type_float4_,
                              result_significand),
      builder_->createBinOp(
          spv::OpISub, type_int4_,
          builder_->createUnaryOp(
              spv::OpBitcast, type_int4_,
              builder_->createBinBuiltinCall(
                  type_uint4_, ext_inst_glsl_std_450_, GLSLstd450UMax,
                  result_exponent, uint4_constant(1))),
          int4_constant(15 + 10)));
  return builder_->createUnaryOp(
      spv::OpBitcast, type_float4_,
      builder_->createBinOp(
          spv::OpBitwiseOr, type_uint4_,
          builder_->createUnaryOp(spv::OpBitcast, type_uint4_,
                                  result_magnitude),
          builder_->createBinOp(
              spv::OpShiftLeftLogical, type_uint4_,
              builder_->createBinOp(spv::OpBitwiseAnd, type_uint4_, result_half,
                                    uint4_constant(0x8000)),
              uint4_constant(16))));
}

spv::Id SpirvShaderTranslator::QueryTextureLod(
    spv::Builder::TextureParameters& texture_parameters, spv::Id image_unsigned,
    spv::Id image_signed, spv::Id sampler, spv::Id is_all_signed) {
  // OpSampledImage must be in the same block as where its result is used.
  SpirvBuilder::IfBuilder if_signed(
      is_all_signed, spv::SelectionControlDontFlattenMask, *builder_);
  spv::Id lod_signed;
  {
    texture_parameters.sampler = builder_->createBinOp(
        spv::OpSampledImage,
        builder_->makeSampledImageType(builder_->getTypeId(image_signed)),
        image_signed, sampler);
    lod_signed = builder_->createCompositeExtract(
        builder_->createTextureQueryCall(spv::OpImageQueryLod,
                                         texture_parameters, false),
        type_float_, 1);
  }
  if_signed.makeBeginElse();
  spv::Id lod_unsigned;
  {
    texture_parameters.sampler = builder_->createBinOp(
        spv::OpSampledImage,
        builder_->makeSampledImageType(builder_->getTypeId(image_unsigned)),
        image_unsigned, sampler);
    lod_unsigned = builder_->createCompositeExtract(
        builder_->createTextureQueryCall(spv::OpImageQueryLod,
                                         texture_parameters, false),
        type_float_, 1);
  }
  if_signed.makeEndIf();
  return if_signed.createMergePhi(lod_signed, lod_unsigned);
}

void SpirvShaderTranslator::TextureBorderColorFrac(
    const ParsedTextureFetchInstruction& instr, spv::Id& lane_0_out,
    spv::Id& lanes_1_3_out) {
  // getBCF filters a virtual unsigned 8_8_8_8 texture of zeros with a 0xFF
  // border, in the texture unit's integer steps (see the gpugen getbcf suite).
  assert_true(instr.dimension != xenos::FetchOpDimension::kCube);
  // 1D may be promoted to 2D (see ParseTextureFetchInstruction).
  uint32_t axis_count = instr.operands[0].component_count;
  uint32_t fetch_constant_word_0_index = 6 * instr.operands[1].storage_index;
  auto load_fetch_constant_word = [&](uint32_t word) {
    id_vector_temp_.clear();
    id_vector_temp_.push_back(const_int_0_);
    id_vector_temp_.push_back(builder_->makeIntConstant(
        int((fetch_constant_word_0_index + word) >> 2)));
    id_vector_temp_.push_back(builder_->makeIntConstant(
        int((fetch_constant_word_0_index + word) & 3)));
    return builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform,
                                    uniform_fetch_constants_, id_vector_temp_),
        spv::NoPrecision);
  };
  auto extract = [&](spv::Id word, uint32_t offset, uint32_t count) {
    return builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_, word,
                                 builder_->makeUintConstant(offset),
                                 builder_->makeUintConstant(count));
  };
  auto equal = [&](spv::Id value, uint32_t constant) {
    return builder_->createBinOp(spv::OpIEqual, type_bool_, value,
                                 builder_->makeUintConstant(constant));
  };
  spv::Id fetch_constant_word_0 = load_fetch_constant_word(0);
  spv::Id fetch_constant_word_2 = load_fetch_constant_word(2);
  spv::Id fetch_constant_word_3 = load_fetch_constant_word(3);
  spv::Id fetch_constant_word_4 = load_fetch_constant_word(4);
  spv::Id fetch_constant_word_5 = load_fetch_constant_word(5);
  spv::Id const_uint_1 = builder_->makeUintConstant(1);
  spv::Id const_uint_64 = builder_->makeUintConstant(64);

  spv::Id coordinates_operand =
      GetOperandComponents(LoadOperandStorage(instr.operands[0]),
                           instr.operands[0], (UINT32_C(1) << axis_count) - 1);
  spv::Id coordinates[3] = {};
  for (uint32_t i = 0; i < axis_count; ++i) {
    coordinates[i] = axis_count > 1 ? builder_->createCompositeExtract(
                                          coordinates_operand, type_float_, i)
                                    : coordinates_operand;
  }

  // The size, packed by the data dimension, stored minus 1.
  spv::Id data_dimension = extract(fetch_constant_word_5, 9, 2);
  spv::Id data_is_1d =
      equal(data_dimension, uint32_t(xenos::DataDimension::k1D));
  spv::Id data_is_3d =
      equal(data_dimension, uint32_t(xenos::DataDimension::k3D));
  spv::Id size[3] = {};
  size[0] = builder_->createTriOp(
      spv::OpSelect, type_uint_, data_is_3d,
      extract(fetch_constant_word_2, 0, xenos::kTexture3DMaxWidthHeightLog2),
      builder_->createTriOp(
          spv::OpSelect, type_uint_, data_is_1d,
          extract(fetch_constant_word_2, 0, xenos::kTexture1DMaxWidthLog2),
          extract(fetch_constant_word_2, 0,
                  xenos::kTexture2DCubeMaxWidthHeightLog2)));
  if (axis_count > 1) {
    size[1] = builder_->createTriOp(
        spv::OpSelect, type_uint_, data_is_3d,
        extract(fetch_constant_word_2, xenos::kTexture3DMaxWidthHeightLog2,
                xenos::kTexture3DMaxWidthHeightLog2),
        builder_->createTriOp(
            spv::OpSelect, type_uint_, data_is_1d, const_uint_0_,
            extract(fetch_constant_word_2,
                    xenos::kTexture2DCubeMaxWidthHeightLog2,
                    xenos::kTexture2DCubeMaxWidthHeightLog2)));
  }
  if (axis_count > 2) {
    size[2] = builder_->createTriOp(
        spv::OpSelect, type_uint_, data_is_3d,
        extract(fetch_constant_word_2, xenos::kTexture3DMaxWidthHeightLog2 * 2,
                xenos::kTexture3DMaxDepthLog2),
        extract(fetch_constant_word_2,
                xenos::kTexture2DCubeMaxWidthHeightLog2 * 2,
                xenos::kTexture2DMaxStackDepthLog2));
  }
  for (uint32_t i = 0; i < axis_count; ++i) {
    size[i] =
        builder_->createBinOp(spv::OpIAdd, type_uint_, size[i], const_uint_1);
  }

  auto filter_is_linear = [&](xenos::TextureFilter filter,
                              spv::Id fetch_constant_word, uint32_t offset,
                              uint32_t count) {
    if (filter != xenos::TextureFilter::kUseFetchConst) {
      return builder_->makeBoolConstant(filter ==
                                        xenos::TextureFilter::kLinear);
    }
    return equal(extract(fetch_constant_word, offset, count),
                 uint32_t(xenos::TextureFilter::kLinear));
  };
  spv::Id mag_linear = filter_is_linear(instr.attributes.mag_filter,
                                        fetch_constant_word_3, 19, 2);
  spv::Id min_linear = filter_is_linear(instr.attributes.min_filter,
                                        fetch_constant_word_3, 21, 2);
  bool filter_lod_dependent =
      instr.attributes.mag_filter != instr.attributes.min_filter ||
      instr.attributes.mag_filter == xenos::TextureFilter::kUseFetchConst;
  spv::Id vol_mag_linear = spv::NoResult, vol_min_linear = spv::NoResult;
  if (axis_count > 2) {
    vol_mag_linear = filter_is_linear(instr.attributes.vol_mag_filter,
                                      fetch_constant_word_4, 0, 1);
    vol_min_linear = filter_is_linear(instr.attributes.vol_min_filter,
                                      fetch_constant_word_4, 1, 1);
    filter_lod_dependent |=
        instr.attributes.vol_mag_filter != instr.attributes.vol_min_filter ||
        instr.attributes.vol_mag_filter == xenos::TextureFilter::kUseFetchConst;
  }
  xenos::TextureFilter mip_filter = instr.attributes.mip_filter;

  // The LOD from the gradients in texels at the base level, aniso ignored.
  spv::Id lod = spv::NoResult;
  if (filter_lod_dependent || mip_filter != xenos::TextureFilter::kBaseMap) {
    spv::Id fetch_constant_word_4_signed = builder_->createUnaryOp(
        spv::OpBitcast, type_int_, fetch_constant_word_4);
    lod = TextureFetchLod(instr, fetch_constant_word_4_signed, false);
    if (TextureFetchUsesComputedLod(instr)) {
      spv::Id direction_lods[2] = {};
      for (uint32_t i = 0; i < 2; ++i) {
        spv::Id register_gradient = spv::NoResult;
        if (instr.attributes.use_register_gradients) {
          register_gradient = builder_->createLoad(
              i ? var_main_tfetch_gradients_v_ : var_main_tfetch_gradients_h_,
              spv::NoPrecision);
        } else {
          builder_->addCapability(spv::CapabilityDerivativeControl);
        }
        spv::Id length_squared = spv::NoResult;
        for (uint32_t j = 0; j < axis_count; ++j) {
          spv::Id gradient = register_gradient != spv::NoResult
                                 ? builder_->createCompositeExtract(
                                       register_gradient, type_float_, j)
                                 : builder_->createUnaryOp(
                                       i ? DerivativeYOp() : DerivativeXOp(),
                                       type_float_, coordinates[j]);
          if (!instr.attributes.unnormalized_coordinates) {
            gradient = builder_->createNoContractionBinOp(
                spv::OpFMul, type_float_, gradient,
                builder_->createUnaryOp(spv::OpConvertUToF, type_float_,
                                        size[j]));
          }
          gradient = builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_, gradient, gradient);
          if (j == 2) {
            // Stacked texture layers don't have mips.
            gradient =
                builder_->createTriOp(spv::OpSelect, type_float_, data_is_3d,
                                      gradient, const_float_0_);
          }
          length_squared =
              length_squared != spv::NoResult
                  ? builder_->createNoContractionBinOp(spv::OpFAdd, type_float_,
                                                       length_squared, gradient)
                  : gradient;
        }
        // LodBiasH/V in bits 22:26 and 27:31 of the word 4.
        direction_lods[i] = builder_->createNoContractionBinOp(
            spv::OpFAdd, type_float_,
            builder_->createNoContractionBinOp(
                spv::OpFMul, type_float_,
                builder_->createUnaryBuiltinCall(
                    type_float_, ext_inst_glsl_std_450_, GLSLstd450Log2,
                    length_squared),
                builder_->makeFloatConstant(0.5f)),
            builder_->createUnaryOp(
                spv::OpConvertSToF, type_float_,
                builder_->createTriOp(spv::OpBitFieldSExtract, type_int_,
                                      fetch_constant_word_4_signed,
                                      builder_->makeUintConstant(22 + 5 * i),
                                      builder_->makeUintConstant(5))));
      }
      lod = builder_->createNoContractionBinOp(
          spv::OpFAdd, type_float_,
          builder_->createBinBuiltinCall(type_float_, ext_inst_glsl_std_450_,
                                         GLSLstd450NMax, direction_lods[0],
                                         direction_lods[1]),
          lod);
    }
  }
  spv::Id xy_linear = mag_linear;
  spv::Id z_linear = vol_mag_linear;
  if (filter_lod_dependent) {
    spv::Id is_minifying = builder_->createBinOp(
        spv::OpFOrdGreaterThan, type_bool_, lod, const_float_0_);
    xy_linear = builder_->createTriOp(spv::OpSelect, type_bool_, is_minifying,
                                      min_linear, mag_linear);
    if (axis_count > 2) {
      z_linear = builder_->createTriOp(spv::OpSelect, type_bool_, is_minifying,
                                       vol_min_linear, vol_mag_linear);
    }
  }

  // The mip levels between MipMinLevel (bits 2:5 of the word 4) and
  // MipMaxLevel (bits 6:9). A MipMinLevel above MipMaxLevel reads MipMaxLevel.
  spv::Id mip_max_level = extract(fetch_constant_word_4, 6, 4);
  spv::Id mip_min_level = builder_->createBinBuiltinCall(
      type_uint_, ext_inst_glsl_std_450_, GLSLstd450UMin,
      extract(fetch_constant_word_4, 2, 4), mip_max_level);
  spv::Id level_0 = mip_min_level;
  spv::Id level_1 = spv::NoResult;
  spv::Id level_1_weight = spv::NoResult;
  if (mip_filter != xenos::TextureFilter::kBaseMap) {
    spv::Id lod_clamped = builder_->createTriBuiltinCall(
        type_float_, ext_inst_glsl_std_450_, GLSLstd450NClamp, lod,
        builder_->createUnaryOp(spv::OpConvertUToF, type_float_, mip_min_level),
        builder_->createUnaryOp(spv::OpConvertUToF, type_float_,
                                mip_max_level));
    spv::Id level_nearest = builder_->createUnaryOp(
        spv::OpConvertFToU, type_uint_,
        builder_->createUnaryBuiltinCall(
            type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
            builder_->createNoContractionBinOp(
                spv::OpFAdd, type_float_, lod_clamped,
                builder_->makeFloatConstant(0.5f))));
    if (mip_filter == xenos::TextureFilter::kPoint) {
      level_0 = level_nearest;
    } else {
      spv::Id lod_floor = builder_->createUnaryBuiltinCall(
          type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor, lod_clamped);
      spv::Id level_floor =
          builder_->createUnaryOp(spv::OpConvertFToU, type_uint_, lod_floor);
      level_1_weight = builder_->createNoContractionBinOp(
          spv::OpFSub, type_float_, lod_clamped, lod_floor);
      if (mip_filter == xenos::TextureFilter::kLinear) {
        level_0 = level_floor;
      } else {
        // Bits 23:24 of the word 3.
        spv::Id fetch_mip_filter = extract(fetch_constant_word_3, 23, 2);
        spv::Id fetch_mip_linear =
            equal(fetch_mip_filter, uint32_t(xenos::TextureFilter::kLinear));
        level_0 = builder_->createTriOp(
            spv::OpSelect, type_uint_,
            equal(fetch_mip_filter, uint32_t(xenos::TextureFilter::kBaseMap)),
            mip_min_level,
            builder_->createTriOp(spv::OpSelect, type_uint_, fetch_mip_linear,
                                  level_floor, level_nearest));
        level_1_weight =
            builder_->createTriOp(spv::OpSelect, type_float_, fetch_mip_linear,
                                  level_1_weight, const_float_0_);
      }
      level_1 = builder_->createBinBuiltinCall(
          type_uint_, ext_inst_glsl_std_450_, GLSLstd450UMin,
          builder_->createBinOp(spv::OpIAdd, type_uint_, level_0, const_uint_1),
          mip_max_level);
    }
  }

  spv::Id type_uint_uint =
      builder_->makeStructResultType(type_uint_, type_uint_);
  // The border share of a level in 1/256 of the lanes' 0xFF.
  auto level_border = [&](spv::Id level, spv::Id& lane_0, spv::Id& lanes_1_3) {
    spv::Id taps_inside[3][2] = {}, tap_1_weights[3] = {}, axis_inside[3] = {};
    for (uint32_t i = 0; i < axis_count; ++i) {
      spv::Id axis_size = builder_->createBinBuiltinCall(
          type_uint_, ext_inst_glsl_std_450_, GLSLstd450UMax,
          builder_->createBinOp(spv::OpShiftRightLogical, type_uint_, size[i],
                                level),
          const_uint_1);
      if (i == 2) {
        axis_size = builder_->createTriOp(spv::OpSelect, type_uint_, data_is_3d,
                                          axis_size, size[i]);
      }
      spv::Id clamp_mode = extract(fetch_constant_word_0, 10 + 3 * i, 3);
      // Modes 5 and 7.
      spv::Id clamp_mirror_once =
          equal(builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, clamp_mode,
                                      builder_->makeUintConstant(0b101)),
                0b101);
      spv::Id linear = i == 2 ? z_linear : xy_linear;

      // The texel coordinate in 1/64 truncated toward zero, a normalized one
      // first truncated to 24 fraction bits and multiplied by the size
      // exactly. Nothing changes beyond 1.5 in any clamp mode.
      spv::Id coordinate_24 = builder_->createUnaryOp(
          spv::OpConvertFToS, type_int_,
          builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_,
              builder_->createTriBuiltinCall(
                  type_float_, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                  coordinates[i], builder_->makeFloatConstant(-1.5f),
                  builder_->makeFloatConstant(1.5f)),
              builder_->makeFloatConstant(float(1 << 24))));
      spv::Id texel_product = builder_->createBinOp(
          spv::OpUMulExtended, type_uint_uint,
          builder_->createUnaryOp(spv::OpBitcast, type_uint_,
                                  builder_->createUnaryBuiltinCall(
                                      type_int_, ext_inst_glsl_std_450_,
                                      GLSLstd450SAbs, coordinate_24)),
          axis_size);
      spv::Id texel_64 = builder_->createUnaryOp(
          spv::OpBitcast, type_int_,
          builder_->createBinOp(
              spv::OpBitwiseOr, type_uint_,
              builder_->createBinOp(spv::OpShiftLeftLogical, type_uint_,
                                    builder_->createCompositeExtract(
                                        texel_product, type_uint_, 1),
                                    builder_->makeUintConstant(14)),
              builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                                    builder_->createCompositeExtract(
                                        texel_product, type_uint_, 0),
                                    builder_->makeUintConstant(18))));
      texel_64 = builder_->createTriOp(
          spv::OpSelect, type_int_,
          builder_->createBinOp(spv::OpSLessThan, type_bool_, coordinate_24,
                                const_int_0_),
          builder_->createUnaryOp(spv::OpSNegate, type_int_, texel_64),
          texel_64);
      if (instr.attributes.unnormalized_coordinates) {
        // The mirror once modes take it as normalized.
        texel_64 = builder_->createTriOp(
            spv::OpSelect, type_int_, clamp_mirror_once, texel_64,
            builder_->createUnaryOp(
                spv::OpConvertFToS, type_int_,
                builder_->createNoContractionBinOp(
                    spv::OpFMul, type_float_,
                    builder_->createTriBuiltinCall(
                        type_float_, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                        coordinates[i],
                        builder_->makeFloatConstant(-1.5f * float(1 << 24)),
                        builder_->makeFloatConstant(1.5f * float(1 << 24))),
                    builder_->makeFloatConstant(64.0f))));
      }
      float offset = i == 0   ? instr.attributes.offset_x
                     : i == 1 ? instr.attributes.offset_y
                              : instr.attributes.offset_z;
      if (offset) {
        texel_64 = builder_->createBinOp(
            spv::OpIAdd, type_int_, texel_64,
            builder_->makeIntConstant(int(offset * 64.0f)));
      }

      // Linear filtering in the halfway modes clamps the coordinate to [0,
      // size], in 5 its magnitude.
      spv::Id size_64 = builder_->createUnaryOp(
          spv::OpBitcast, type_int_,
          builder_->createBinOp(spv::OpShiftLeftLogical, type_uint_, axis_size,
                                builder_->makeUintConstant(6)));
      texel_64 = builder_->createTriOp(
          spv::OpSelect, type_int_, equal(clamp_mode, 4),
          builder_->createTriBuiltinCall(type_int_, ext_inst_glsl_std_450_,
                                         GLSLstd450SClamp, texel_64,
                                         const_int_0_, size_64),
          texel_64);
      texel_64 = builder_->createTriOp(
          spv::OpSelect, type_int_, equal(clamp_mode, 5),
          builder_->createBinBuiltinCall(
              type_int_, ext_inst_glsl_std_450_, GLSLstd450SMin,
              builder_->createUnaryBuiltinCall(
                  type_int_, ext_inst_glsl_std_450_, GLSLstd450SAbs, texel_64),
              size_64),
          texel_64);
      spv::Id tap_0_64 = builder_->createTriOp(
          spv::OpSelect, type_int_, linear,
          builder_->createBinOp(spv::OpISub, type_int_, texel_64,
                                builder_->makeIntConstant(32)),
          texel_64);
      tap_1_weights[i] = builder_->createTriOp(
          spv::OpSelect, type_uint_, linear,
          builder_->createBinOp(
              spv::OpBitwiseAnd, type_uint_,
              builder_->createUnaryOp(spv::OpBitcast, type_uint_, tap_0_64),
              builder_->makeUintConstant(63)),
          const_uint_0_);
      spv::Id tap_0 =
          builder_->createBinOp(spv::OpShiftRightArithmetic, type_int_,
                                tap_0_64, builder_->makeUintConstant(6));
      // Point sampling in the halfway modes clamps to the edge.
      spv::Id clamp_uses_border = builder_->createBinOp(
          spv::OpLogicalOr, type_bool_,
          builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool_,
                                clamp_mode, builder_->makeUintConstant(6)),
          builder_->createBinOp(
              spv::OpLogicalAnd, type_bool_, linear,
              builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool_,
                                    clamp_mode,
                                    builder_->makeUintConstant(4))));
      for (uint32_t j = 0; j < 2; ++j) {
        spv::Id tap = j ? builder_->createBinOp(spv::OpIAdd, type_int_, tap_0,
                                                builder_->makeIntConstant(1))
                        : tap_0;
        // Mirroring takes -t - 1 for t < 0.
        tap = builder_->createTriOp(
            spv::OpSelect, type_int_, clamp_mirror_once,
            builder_->createBinOp(
                spv::OpBitwiseXor, type_int_, tap,
                builder_->createBinOp(spv::OpShiftRightArithmetic, type_int_,
                                      tap, builder_->makeUintConstant(31))),
            tap);
        taps_inside[i][j] = builder_->createUnaryOp(
            spv::OpLogicalNot, type_bool_,
            builder_->createBinOp(
                spv::OpLogicalAnd, type_bool_, clamp_uses_border,
                builder_->createBinOp(
                    spv::OpUGreaterThanEqual, type_bool_,
                    builder_->createUnaryOp(spv::OpBitcast, type_uint_, tap),
                    axis_size)));
      }
      // The weight of the taps inside, in 1/64.
      axis_inside[i] = builder_->createBinOp(
          spv::OpIAdd, type_uint_,
          builder_->createTriOp(
              spv::OpSelect, type_uint_, taps_inside[i][0],
              builder_->createBinOp(spv::OpISub, type_uint_, const_uint_64,
                                    tap_1_weights[i]),
              const_uint_0_),
          builder_->createTriOp(spv::OpSelect, type_uint_, taps_inside[i][1],
                                tap_1_weights[i], const_uint_0_));
    }

    // 255 times the xy border share in 1/4096, floored to 4 fraction bits in
    // lane 0 and to 8 in lanes 1 to 3.
    spv::Id inside_xy =
        axis_count > 1 ? builder_->createBinOp(spv::OpIMul, type_uint_,
                                               axis_inside[0], axis_inside[1])
                       : builder_->createBinOp(spv::OpIMul, type_uint_,
                                               axis_inside[0], const_uint_64);
    spv::Id border_xy_255 = builder_->createBinOp(
        spv::OpIMul, type_uint_,
        builder_->createBinOp(spv::OpISub, type_uint_,
                              builder_->makeUintConstant(4096), inside_xy),
        builder_->makeUintConstant(255));
    lane_0 = builder_->createBinOp(
        spv::OpShiftLeftLogical, type_uint_,
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                              border_xy_255, builder_->makeUintConstant(8)),
        builder_->makeUintConstant(4));
    lanes_1_3 =
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                              border_xy_255, builder_->makeUintConstant(4));
    if (axis_count > 2) {
      // Z blends the layers' xy shares and the border, floored to 8 fraction
      // bits in every lane.
      auto blend_z = [&](spv::Id lane) {
        spv::Id tap_values[2] = {};
        for (uint32_t j = 0; j < 2; ++j) {
          tap_values[j] = builder_->createTriOp(
              spv::OpSelect, type_uint_, taps_inside[2][j], lane,
              builder_->makeUintConstant(255 << 8));
        }
        return builder_->createBinOp(
            spv::OpShiftRightLogical, type_uint_,
            builder_->createBinOp(
                spv::OpIAdd, type_uint_,
                builder_->createBinOp(
                    spv::OpIMul, type_uint_, tap_values[0],
                    builder_->createBinOp(spv::OpISub, type_uint_,
                                          const_uint_64, tap_1_weights[2])),
                builder_->createBinOp(spv::OpIMul, type_uint_, tap_values[1],
                                      tap_1_weights[2])),
            builder_->makeUintConstant(6));
      };
      lane_0 = blend_z(lane_0);
      lanes_1_3 = blend_z(lanes_1_3);
    }
  };
  spv::Id lane_0 = spv::NoResult, lanes_1_3 = spv::NoResult;
  level_border(level_0, lane_0, lanes_1_3);
  if (level_1 != spv::NoResult) {
    spv::Id level_1_lane_0 = spv::NoResult, level_1_lanes_1_3 = spv::NoResult;
    level_border(level_1, level_1_lane_0, level_1_lanes_1_3);
    auto blend_levels = [&](spv::Id lane, spv::Id level_1_lane) {
      return builder_->createUnaryOp(
          spv::OpConvertFToU, type_uint_,
          builder_->createTriBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450FMix,
              builder_->createUnaryOp(spv::OpConvertUToF, type_float_, lane),
              builder_->createUnaryOp(spv::OpConvertUToF, type_float_,
                                      level_1_lane),
              level_1_weight));
    };
    lane_0 = blend_levels(lane_0, level_1_lane_0);
    lanes_1_3 = blend_levels(lanes_1_3, level_1_lanes_1_3);
  }

  // An 8-bit lane m in 1/256 to float as
  // floor(257m + 1/2 + (m >= 128) / 2) / 65536.
  auto lane_to_float = [&](spv::Id lane) {
    spv::Id rounding = builder_->createBinOp(
        spv::OpIAdd, type_uint_, builder_->makeUintConstant(128),
        builder_->createBinOp(
            spv::OpShiftLeftLogical, type_uint_,
            builder_->createBinOp(spv::OpShiftRightLogical, type_uint_, lane,
                                  builder_->makeUintConstant(15)),
            builder_->makeUintConstant(7)));
    return builder_->createNoContractionBinOp(
        spv::OpFMul, type_float_,
        builder_->createUnaryOp(
            spv::OpConvertUToF, type_float_,
            builder_->createBinOp(
                spv::OpShiftRightLogical, type_uint_,
                builder_->createBinOp(
                    spv::OpIAdd, type_uint_,
                    builder_->createBinOp(spv::OpIMul, type_uint_, lane,
                                          builder_->makeUintConstant(257)),
                    rounding),
                builder_->makeUintConstant(8))),
        builder_->makeFloatConstant(1.0f / 65536.0f));
  };
  lane_0_out = lane_to_float(lane_0);
  lanes_1_3_out = lane_to_float(lanes_1_3);
}

}  // namespace gpu
}  // namespace xe
