/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/spirv_shader_translator.h"

#include <cstdint>

#include "third_party/glslang/SPIRV/GLSL.std.450.h"
#include "xenia/base/assert.h"
#include "xenia/base/math.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/render_target_cache.h"
#include "xenia/gpu/spirv_compatibility.h"

namespace xe {
namespace gpu {

uint32_t SpirvShaderTranslator::GetColorUnormMax(
    xenos::ColorRenderTargetFormat format, reg::RB_BLENDCONTROL blend_control,
    bool alpha_written, bool gamma_as_unorm16, bool fixed16_truncated) {
  // 1 * source + 0 * destination.
  uint32_t unblended = (blend_control.value & 0x1FFF1FFF) == 0x00010001
                           ? kColorUnormMaxUnblended
                           : 0;
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
      return 255 | (255 << 16);
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      // The linear color the dump encodes, otherwise the pixel shader encodes
      // it with kSysFlag_ConvertColor0ToGamma.
      return gamma_as_unorm16 ? 1023 | (255 << 16) : 0;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      return 1023 | (3 << 16);
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      // The format keeps the upper 2 of the 10 bits of the alpha. Blending
      // takes all 10 so only an unblended alpha is truncated before the host
      // render target rounds it to 2 bits.
      return 1023 | (1023 << 16) | unblended;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
      return unblended;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
      return kColorUnormMax7e3As16 | unblended;
    case xenos::ColorRenderTargetFormat::k_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16: {
      if (fixed16_truncated) {
        return 0;
      }
      bool color_remapped, alpha_remapped;
      draw_util::GetFixed16RemappedOutputs(
          blend_control,
          format == xenos::ColorRenderTargetFormat::k_16_16_16_16,
          alpha_written, color_remapped, alpha_remapped);
      return kColorUnormMaxFixed16 |
             (color_remapped ? kColorUnormMaxFixed16RGBRemapped : 0) |
             (alpha_remapped ? kColorUnormMaxFixed16AlphaRemapped : 0);
    }
    default:
      return 0;
  }
}

spv::Id SpirvShaderTranslator::PreClampedFloat32To7e3(
    SpirvBuilder& builder, spv::Id f32_scalar, spv::Id ext_inst_glsl_std_450,
    bool truncate) {
  // https://github.com/Microsoft/DirectXTex/blob/master/DirectXTex/DirectXTexConvert.cpp
  // Assuming the value is already clamped to [0, 31.875].

  spv::Id type_uint = builder.makeUintType(32);

  // Need the source as uint for bit operations.
  {
    spv::Id source_type = builder.getTypeId(f32_scalar);
    assert_true(builder.isScalarType(source_type));
    if (!builder.isUintType(source_type)) {
      f32_scalar = builder.createUnaryOp(spv::OpBitcast, type_uint, f32_scalar);
    }
  }

  // The denormal 7e3 case.
  // denormal_biased_f32 = (f32 & 0x7FFFFF) | 0x800000
  spv::Id denormal_biased_f32;
  {
    spv::Instruction* denormal_insert_instruction = new spv::Instruction(
        builder.getUniqueId(), type_uint, spv::OpBitFieldInsert);
    denormal_insert_instruction->addIdOperand(f32_scalar);
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(1));
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(23));
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(9));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_insert_instruction));
    denormal_biased_f32 = denormal_insert_instruction->getResultId();
  }
  // denormal_biased_f32_shift_amount = min(125 - (f32 >> 23), 24)
  // Not allowing the shift to overflow as that's undefined in SPIR-V.
  spv::Id denormal_biased_f32_shift_amount;
  {
    spv::Instruction* denormal_shift_amount_instruction =
        new spv::Instruction(builder.getUniqueId(), type_uint, spv::OpExtInst);
    denormal_shift_amount_instruction->addIdOperand(ext_inst_glsl_std_450);
    denormal_shift_amount_instruction->addImmediateOperand(GLSLstd450UMin);
    denormal_shift_amount_instruction->addIdOperand(builder.createBinOp(
        spv::OpISub, type_uint, builder.makeUintConstant(125),
        builder.createBinOp(spv::OpShiftRightLogical, type_uint, f32_scalar,
                            builder.makeUintConstant(23))));
    denormal_shift_amount_instruction->addIdOperand(
        builder.makeUintConstant(24));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_shift_amount_instruction));
    denormal_biased_f32_shift_amount =
        denormal_shift_amount_instruction->getResultId();
  }
  // denormal_biased_f32 =
  //     ((f32 & 0x7FFFFF) | 0x800000) >> min(125 - (f32 >> 23), 24)
  denormal_biased_f32 = builder.createBinOp(spv::OpShiftRightLogical, type_uint,
                                            denormal_biased_f32,
                                            denormal_biased_f32_shift_amount);

  // The normal 7e3 case.
  // Bias the exponent.
  // normal_biased_f32 = f32 - (124 << 23)
  spv::Id normal_biased_f32 =
      builder.createBinOp(spv::OpISub, type_uint, f32_scalar,
                          builder.makeUintConstant(UINT32_C(124) << 23));

  // Select the needed conversion depending on whether the number is too small
  // to be represented as normalized 7e3.
  spv::Id biased_f32 = builder.createTriOp(
      spv::OpSelect, type_uint,
      builder.createBinOp(spv::OpULessThan, builder.makeBoolType(), f32_scalar,
                          builder.makeUintConstant(0x3E800000)),
      denormal_biased_f32, normal_biased_f32);

  // Build the 7e3 number rounding half up.
  // ((biased_f32 + 0x8000) >> 16) & 0x3FF
  if (!truncate) {
    biased_f32 = builder.createBinOp(spv::OpIAdd, type_uint, biased_f32,
                                     builder.makeUintConstant(0x8000));
  }
  return builder.createTriOp(spv::OpBitFieldUExtract, type_uint, biased_f32,
                             builder.makeUintConstant(16),
                             builder.makeUintConstant(10));
}

spv::Id SpirvShaderTranslator::UnclampedFloat32To7e3(
    SpirvBuilder& builder, spv::Id f32_scalar, spv::Id ext_inst_glsl_std_450) {
  spv::Id type_float = builder.makeFloatType(32);

  // Need the source as float for clamping.
  {
    spv::Id source_type = builder.getTypeId(f32_scalar);
    assert_true(builder.isScalarType(source_type));
    if (!builder.isFloatType(source_type)) {
      f32_scalar =
          builder.createUnaryOp(spv::OpBitcast, type_float, f32_scalar);
    }
  }

  {
    spv::Instruction* clamp_instruction =
        new spv::Instruction(builder.getUniqueId(), type_float, spv::OpExtInst);
    clamp_instruction->addIdOperand(ext_inst_glsl_std_450);
    clamp_instruction->addImmediateOperand(GLSLstd450NClamp);
    clamp_instruction->addIdOperand(f32_scalar);
    clamp_instruction->addIdOperand(builder.makeFloatConstant(0.0f));
    clamp_instruction->addIdOperand(builder.makeFloatConstant(31.875f));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(clamp_instruction));
    f32_scalar = clamp_instruction->getResultId();
  }

  return PreClampedFloat32To7e3(builder, f32_scalar, ext_inst_glsl_std_450);
}

spv::Id SpirvShaderTranslator::ColorTo7e3Packed(SpirvBuilder& builder,
                                                const spv::Id* color,
                                                uint32_t component_count,
                                                bool as_16_16_16_16,
                                                spv::Id ext_inst_glsl_std_450) {
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_uint = builder.makeUintType(32);
  spv::Id type_float = builder.makeFloatType(32);
  spv::Id packed = spv::NoResult;
  for (uint32_t i = 0; i < component_count; ++i) {
    spv::Id component;
    if (as_16_16_16_16) {
      spv::Id fixed = FloatToFixed16(builder, color[i], ext_inst_glsl_std_450);
      if (i < 3) {
        // Below 32, which the truncation keeps within 31.875.
        component = PreClampedFloat32To7e3(
            builder,
            builder.createNoContractionBinOp(
                spv::OpFMul, type_float,
                builder.createUnaryOp(
                    spv::OpConvertSToF, type_float,
                    builder.createBinBuiltinCall(
                        type_int, ext_inst_glsl_std_450, GLSLstd450SMax, fixed,
                        builder.makeIntConstant(0))),
                builder.makeFloatConstant(1.0f / 1024.0f)),
            ext_inst_glsl_std_450, true);
      } else {
        component = builder.createUnaryOp(
            spv::OpBitcast, type_uint,
            builder.createBinOp(
                spv::OpShiftRightArithmetic, type_int,
                builder.createTriBuiltinCall(
                    type_int, ext_inst_glsl_std_450, GLSLstd450SClamp, fixed,
                    builder.makeIntConstant(0), builder.makeIntConstant(1023)),
                builder.makeIntConstant(8)));
      }
    } else if (i < 3) {
      component =
          UnclampedFloat32To7e3(builder, color[i], ext_inst_glsl_std_450);
    } else {
      // Saturate and convert the alpha.
      component = builder.createUnaryOp(
          spv::OpConvertFToU, type_uint,
          builder.createBinOp(
              spv::OpFAdd, type_float,
              builder.createBinOp(
                  spv::OpFMul, type_float,
                  builder.createTriBuiltinCall(
                      type_float, ext_inst_glsl_std_450, GLSLstd450NClamp,
                      color[i], builder.makeFloatConstant(0.0f),
                      builder.makeFloatConstant(1.0f)),
                  builder.makeFloatConstant(3.0f)),
              builder.makeFloatConstant(0.5f)));
    }
    packed =
        i ? builder.createQuadOp(spv::OpBitFieldInsert, type_uint, packed,
                                 component, builder.makeUintConstant(10 * i),
                                 builder.makeUintConstant(i < 3 ? 10 : 2))
          : component;
  }
  return packed;
}

spv::Id SpirvShaderTranslator::FloatToFixed16(SpirvBuilder& builder,
                                              spv::Id value,
                                              spv::Id ext_inst_glsl_std_450) {
  spv::Id float_type = builder.getTypeId(value);
  int component_count = builder.getNumTypeComponents(float_type);
  spv::Id int_type = builder.makeIntType(32);
  spv::Id bool_type = builder.makeBoolType();
  if (component_count > 1) {
    int_type = builder.makeVectorType(int_type, component_count);
    bool_type = builder.makeVectorType(bool_type, component_count);
  }
  value = builder.createTriOp(
      spv::OpSelect, float_type,
      builder.createUnaryOp(spv::OpIsNan, bool_type, value),
      builder.createTriOp(
          spv::OpSelect, float_type,
          builder.createBinOp(
              spv::OpSLessThan, bool_type,
              builder.createUnaryOp(spv::OpBitcast, int_type, value),
              builder.smearIntConstant(0, int_type)),
          builder.smearFloatConstant(-32.0f, float_type),
          builder.smearFloatConstant(32.0f, float_type)),
      value);
  // x * 1024 is exact.
  return builder.createUnaryOp(
      spv::OpConvertFToS, int_type,
      RoundHalfUp(
          builder,
          builder.createTriBuiltinCall(
              float_type, ext_inst_glsl_std_450, GLSLstd450FClamp,
              builder.createNoContractionBinOp(
                  component_count > 1 ? spv::OpVectorTimesScalar : spv::OpFMul,
                  float_type, value, builder.makeFloatConstant(1024.0f)),
              builder.smearFloatConstant(-32768.0f, float_type),
              builder.smearFloatConstant(32767.0f, float_type)),
          ext_inst_glsl_std_450));
}

spv::Id SpirvShaderTranslator::RoundHalfUp(SpirvBuilder& builder, spv::Id value,
                                           spv::Id ext_inst_glsl_std_450) {
  spv::Id float_type = builder.getTypeId(value);
  int component_count = builder.getNumTypeComponents(float_type);
  spv::Id bool_type = builder.makeBoolType();
  if (component_count > 1) {
    bool_type = builder.makeVectorType(bool_type, component_count);
  }
  // x - floor(x) is exact below one half, while x + 0.5 may round a fraction
  // just below one half up to the next integer.
  spv::Id value_floor = builder.createUnaryBuiltinCall(
      float_type, ext_inst_glsl_std_450, GLSLstd450Floor, value);
  return builder.createNoContractionBinOp(
      spv::OpFAdd, float_type, value_floor,
      builder.createTriOp(
          spv::OpSelect, float_type,
          builder.createBinOp(spv::OpFOrdGreaterThanEqual, bool_type,
                              builder.createNoContractionBinOp(
                                  spv::OpFSub, float_type, value, value_floor),
                              builder.smearFloatConstant(0.5f, float_type)),
          builder.smearFloatConstant(1.0f, float_type),
          builder.smearFloatConstant(0.0f, float_type)));
}

spv::Id SpirvShaderTranslator::Float7e3To32(SpirvBuilder& builder,
                                            spv::Id f10_uint_scalar,
                                            uint32_t f10_shift,
                                            bool result_as_uint,
                                            spv::Id ext_inst_glsl_std_450) {
  // https://github.com/Microsoft/DirectXTex/blob/master/DirectXTex/DirectXTexConvert.cpp

  assert_true(builder.isUintType(builder.getTypeId(f10_uint_scalar)));
  assert_true(f10_shift <= (32 - 10));

  spv::Id type_bool = builder.makeBoolType();
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_uint = builder.makeUintType(32);

  spv::Id f10_unbiased_exponent = builder.createTriOp(
      spv::OpBitFieldUExtract, type_uint, f10_uint_scalar,
      builder.makeUintConstant(f10_shift + 7), builder.makeUintConstant(3));
  spv::Id f10_mantissa = builder.createTriOp(
      spv::OpBitFieldUExtract, type_uint, f10_uint_scalar,
      builder.makeUintConstant(f10_shift), builder.makeUintConstant(7));

  // The denormal nonzero 7e3 case.
  // denormal_mantissa_msb = findMSB(f10_mantissa)
  spv::Id denormal_mantissa_msb;
  {
    spv::Instruction* denormal_mantissa_msb_instruction =
        new spv::Instruction(builder.getUniqueId(), type_int, spv::OpExtInst);
    denormal_mantissa_msb_instruction->addIdOperand(ext_inst_glsl_std_450);
    denormal_mantissa_msb_instruction->addImmediateOperand(GLSLstd450FindUMsb);
    denormal_mantissa_msb_instruction->addIdOperand(f10_mantissa);
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_mantissa_msb_instruction));
    denormal_mantissa_msb = denormal_mantissa_msb_instruction->getResultId();
  }
  denormal_mantissa_msb =
      builder.createUnaryOp(spv::OpBitcast, type_uint, denormal_mantissa_msb);
  // denormal_f32_unbiased_exponent = 1 - (7 - findMSB(f10_mantissa))
  // Or:
  // denormal_f32_unbiased_exponent = findMSB(f10_mantissa) - 6
  spv::Id denormal_f32_unbiased_exponent =
      builder.createBinOp(spv::OpISub, type_uint, denormal_mantissa_msb,
                          builder.makeUintConstant(6));
  // Normalize the mantissa.
  // denormal_f32_mantissa = f10_mantissa << (7 - findMSB(f10_mantissa))
  spv::Id denormal_f32_mantissa = builder.createBinOp(
      spv::OpShiftLeftLogical, type_uint, f10_mantissa,
      builder.createBinOp(spv::OpISub, type_uint, builder.makeUintConstant(7),
                          denormal_mantissa_msb));
  // If the 7e3 number is zero, make sure the float32 number is zero too.
  spv::Id f10_mantissa_is_nonzero = builder.createBinOp(
      spv::OpINotEqual, type_bool, f10_mantissa, builder.makeUintConstant(0));
  // Set the unbiased exponent to -124 for zero - 124 will be added later,
  // resulting in zero float32.
  denormal_f32_unbiased_exponent = builder.createTriOp(
      spv::OpSelect, type_uint, f10_mantissa_is_nonzero,
      denormal_f32_unbiased_exponent, builder.makeUintConstant(uint32_t(-124)));
  denormal_f32_mantissa =
      builder.createTriOp(spv::OpSelect, type_uint, f10_mantissa_is_nonzero,
                          denormal_f32_mantissa, builder.makeUintConstant(0));

  // Select the needed conversion depending on whether the number is normal.
  spv::Id f10_is_normal =
      builder.createBinOp(spv::OpINotEqual, type_bool, f10_unbiased_exponent,
                          builder.makeUintConstant(0));
  spv::Id f32_unbiased_exponent = builder.createTriOp(
      spv::OpSelect, type_uint, f10_is_normal, f10_unbiased_exponent,
      denormal_f32_unbiased_exponent);
  spv::Id f32_mantissa =
      builder.createTriOp(spv::OpSelect, type_uint, f10_is_normal, f10_mantissa,
                          denormal_f32_mantissa);

  // Bias the exponent and construct the build the float32 number.
  spv::Id f32_shifted;
  {
    spv::Instruction* f32_insert_instruction = new spv::Instruction(
        builder.getUniqueId(), type_uint, spv::OpBitFieldInsert);
    f32_insert_instruction->addIdOperand(f32_mantissa);
    f32_insert_instruction->addIdOperand(
        builder.createBinOp(spv::OpIAdd, type_uint, f32_unbiased_exponent,
                            builder.makeUintConstant(124)));
    f32_insert_instruction->addIdOperand(builder.makeUintConstant(7));
    f32_insert_instruction->addIdOperand(builder.makeUintConstant(8));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(f32_insert_instruction));
    f32_shifted = f32_insert_instruction->getResultId();
  }
  spv::Id f32 =
      builder.createBinOp(spv::OpShiftLeftLogical, type_uint, f32_shifted,
                          builder.makeUintConstant(23 - 7));

  if (!result_as_uint) {
    f32 = builder.createUnaryOp(spv::OpBitcast, builder.makeFloatType(32), f32);
  }

  return f32;
}

spv::Id SpirvShaderTranslator::PreClampedDepthTo20e4(
    SpirvBuilder& builder, spv::Id f32_scalar, bool round_to_nearest_even,
    bool remap_from_0_to_0_5, spv::Id ext_inst_glsl_std_450) {
  // CFloat24 from d3dref9.dll +
  // https://github.com/Microsoft/DirectXTex/blob/master/DirectXTex/DirectXTexConvert.cpp
  // Assuming the value is already clamped to [0, 2) (in all places, the depth
  // is written with saturation).

  uint32_t remap_bias = uint32_t(remap_from_0_to_0_5);

  spv::Id type_uint = builder.makeUintType(32);

  // Need the source as uint for bit operations.
  {
    spv::Id source_type = builder.getTypeId(f32_scalar);
    assert_true(builder.isScalarType(source_type));
    if (!builder.isUintType(source_type)) {
      f32_scalar = builder.createUnaryOp(spv::OpBitcast, type_uint, f32_scalar);
    }
  }

  // The denormal 20e4 case.
  // denormal_biased_f32 = (f32 & 0x7FFFFF) | 0x800000
  spv::Id denormal_biased_f32;
  {
    spv::Instruction* denormal_insert_instruction = new spv::Instruction(
        builder.getUniqueId(), type_uint, spv::OpBitFieldInsert);
    denormal_insert_instruction->addIdOperand(f32_scalar);
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(1));
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(23));
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(9));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_insert_instruction));
    denormal_biased_f32 = denormal_insert_instruction->getResultId();
  }
  // denormal_biased_f32_shift_amount = min(113 - (f32 >> 23), 24)
  // Not allowing the shift to overflow as that's undefined in SPIR-V.
  spv::Id denormal_biased_f32_shift_amount;
  {
    spv::Instruction* denormal_shift_amount_instruction =
        new spv::Instruction(builder.getUniqueId(), type_uint, spv::OpExtInst);
    denormal_shift_amount_instruction->addIdOperand(ext_inst_glsl_std_450);
    denormal_shift_amount_instruction->addImmediateOperand(GLSLstd450UMin);
    denormal_shift_amount_instruction->addIdOperand(builder.createBinOp(
        spv::OpISub, type_uint, builder.makeUintConstant(113 - remap_bias),
        builder.createBinOp(spv::OpShiftRightLogical, type_uint, f32_scalar,
                            builder.makeUintConstant(23))));
    denormal_shift_amount_instruction->addIdOperand(
        builder.makeUintConstant(24));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_shift_amount_instruction));
    denormal_biased_f32_shift_amount =
        denormal_shift_amount_instruction->getResultId();
  }
  // denormal_biased_f32 =
  //     ((f32 & 0x7FFFFF) | 0x800000) >> min(113 - (f32 >> 23), 24)
  denormal_biased_f32 = builder.createBinOp(spv::OpShiftRightLogical, type_uint,
                                            denormal_biased_f32,
                                            denormal_biased_f32_shift_amount);

  // The normal 20e4 case.
  // Bias the exponent.
  // normal_biased_f32 = f32 - (112 << 23)
  spv::Id normal_biased_f32 = builder.createBinOp(
      spv::OpISub, type_uint, f32_scalar,
      builder.makeUintConstant((UINT32_C(112) - remap_bias) << 23));

  // Select the needed conversion depending on whether the number is too small
  // to be represented as normalized 20e4.
  spv::Id biased_f32 = builder.createTriOp(
      spv::OpSelect, type_uint,
      builder.createBinOp(
          spv::OpULessThan, builder.makeBoolType(), f32_scalar,
          builder.makeUintConstant(0x38800000 - (remap_bias << 23))),
      denormal_biased_f32, normal_biased_f32);

  // Build the 20e4 number rounding to the nearest even or towards zero.
  if (round_to_nearest_even) {
    // biased_f32 += 3 + ((biased_f32 >> 3) & 1)
    biased_f32 = builder.createBinOp(
        spv::OpIAdd, type_uint,
        builder.createBinOp(spv::OpIAdd, type_uint, biased_f32,
                            builder.makeUintConstant(3)),
        builder.createTriOp(spv::OpBitFieldUExtract, type_uint, biased_f32,
                            builder.makeUintConstant(3),
                            builder.makeUintConstant(1)));
  }
  return builder.createTriOp(spv::OpBitFieldUExtract, type_uint, biased_f32,
                             builder.makeUintConstant(3),
                             builder.makeUintConstant(24));
}

spv::Id SpirvShaderTranslator::Depth20e4To32(SpirvBuilder& builder,
                                             spv::Id f24_uint_scalar,
                                             uint32_t f24_shift,
                                             bool remap_to_0_to_0_5,
                                             bool result_as_uint,
                                             spv::Id ext_inst_glsl_std_450) {
  // CFloat24 from d3dref9.dll +
  // https://github.com/Microsoft/DirectXTex/blob/master/DirectXTex/DirectXTexConvert.cpp

  assert_true(builder.isUintType(builder.getTypeId(f24_uint_scalar)));
  assert_true(f24_shift <= (32 - 24));

  uint32_t remap_bias = uint32_t(remap_to_0_to_0_5);

  spv::Id type_bool = builder.makeBoolType();
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_uint = builder.makeUintType(32);

  spv::Id f24_unbiased_exponent = builder.createTriOp(
      spv::OpBitFieldUExtract, type_uint, f24_uint_scalar,
      builder.makeUintConstant(f24_shift + 20), builder.makeUintConstant(4));
  spv::Id f24_mantissa = builder.createTriOp(
      spv::OpBitFieldUExtract, type_uint, f24_uint_scalar,
      builder.makeUintConstant(f24_shift), builder.makeUintConstant(20));

  // The denormal nonzero 20e4 case.
  // denormal_mantissa_msb = findMSB(f24_mantissa)
  spv::Id denormal_mantissa_msb;
  {
    spv::Instruction* denormal_mantissa_msb_instruction =
        new spv::Instruction(builder.getUniqueId(), type_int, spv::OpExtInst);
    denormal_mantissa_msb_instruction->addIdOperand(ext_inst_glsl_std_450);
    denormal_mantissa_msb_instruction->addImmediateOperand(GLSLstd450FindUMsb);
    denormal_mantissa_msb_instruction->addIdOperand(f24_mantissa);
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_mantissa_msb_instruction));
    denormal_mantissa_msb = denormal_mantissa_msb_instruction->getResultId();
  }
  denormal_mantissa_msb =
      builder.createUnaryOp(spv::OpBitcast, type_uint, denormal_mantissa_msb);
  // denormal_f32_unbiased_exponent = 1 - (20 - findMSB(f24_mantissa))
  // Or:
  // denormal_f32_unbiased_exponent = findMSB(f24_mantissa) - 19
  spv::Id denormal_f32_unbiased_exponent =
      builder.createBinOp(spv::OpISub, type_uint, denormal_mantissa_msb,
                          builder.makeUintConstant(19));
  // Normalize the mantissa.
  // denormal_f32_mantissa = f24_mantissa << (20 - findMSB(f24_mantissa))
  spv::Id denormal_f32_mantissa = builder.createBinOp(
      spv::OpShiftLeftLogical, type_uint, f24_mantissa,
      builder.createBinOp(spv::OpISub, type_uint, builder.makeUintConstant(20),
                          denormal_mantissa_msb));
  // If the 20e4 number is zero, make sure the float32 number is zero too.
  spv::Id f24_mantissa_is_nonzero = builder.createBinOp(
      spv::OpINotEqual, type_bool, f24_mantissa, builder.makeUintConstant(0));
  // Set the unbiased exponent to -112 for zero - 112 will be added later,
  // resulting in zero float32.
  denormal_f32_unbiased_exponent = builder.createTriOp(
      spv::OpSelect, type_uint, f24_mantissa_is_nonzero,
      denormal_f32_unbiased_exponent,
      builder.makeUintConstant(uint32_t(-int32_t(112 - remap_bias))));
  denormal_f32_mantissa =
      builder.createTriOp(spv::OpSelect, type_uint, f24_mantissa_is_nonzero,
                          denormal_f32_mantissa, builder.makeUintConstant(0));

  // Select the needed conversion depending on whether the number is normal.
  spv::Id f24_is_normal =
      builder.createBinOp(spv::OpINotEqual, type_bool, f24_unbiased_exponent,
                          builder.makeUintConstant(0));
  spv::Id f32_unbiased_exponent = builder.createTriOp(
      spv::OpSelect, type_uint, f24_is_normal, f24_unbiased_exponent,
      denormal_f32_unbiased_exponent);
  spv::Id f32_mantissa =
      builder.createTriOp(spv::OpSelect, type_uint, f24_is_normal, f24_mantissa,
                          denormal_f32_mantissa);

  // Bias the exponent and construct the build the float32 number.
  spv::Id f32_shifted;
  {
    spv::Instruction* f32_insert_instruction = new spv::Instruction(
        builder.getUniqueId(), type_uint, spv::OpBitFieldInsert);
    f32_insert_instruction->addIdOperand(f32_mantissa);
    f32_insert_instruction->addIdOperand(
        builder.createBinOp(spv::OpIAdd, type_uint, f32_unbiased_exponent,
                            builder.makeUintConstant(112 - remap_bias)));
    f32_insert_instruction->addIdOperand(builder.makeUintConstant(20));
    f32_insert_instruction->addIdOperand(builder.makeUintConstant(8));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(f32_insert_instruction));
    f32_shifted = f32_insert_instruction->getResultId();
  }
  spv::Id f32 =
      builder.createBinOp(spv::OpShiftLeftLogical, type_uint, f32_shifted,
                          builder.makeUintConstant(23 - 20));

  if (!result_as_uint) {
    f32 = builder.createUnaryOp(spv::OpBitcast, builder.makeFloatType(32), f32);
  }

  return f32;
}

void SpirvShaderTranslator::CompleteFragmentShaderInMain() {
  BisectOverrideColorOutput();

  if (current_shader().kills_pixels()) {
    if (!features_.demote_to_helper_invocation) {
      // Kill the pixel once the guest control flow and derivatives are not
      // needed anymore.
      assert_true(var_main_kill_pixel_ != spv::NoResult);
      SpirvBuilder::IfBuilder kill_pixel_if(
          builder_->createLoad(var_main_kill_pixel_, spv::NoPrecision),
          spv::SelectionControlMaskNone, *builder_);
      // TODO(Triang3l): Use OpTerminateInvocation when SPIR-V 1.6 is
      // targeted.
      builder_->createNoResultOp(spv::OpKill);
      // OpKill terminates the block.
      kill_pixel_if.makeEndIf(false);
    }
  }

  uint32_t color_targets_written = current_shader().writes_color_targets();

  if ((color_targets_written & 0b1) && !IsExecutionModeEarlyFragmentTests()) {
    spv::Block* block_rt_0_alpha_tests_rt_written_head = nullptr;
    spv::Block* block_rt_0_alpha_tests_rt_written_merge = nullptr;
    builder_->makeNewBlock();
    if (var_main_color_written_ != spv::NoResult) {
      // Skip the alpha test and alpha to coverage if the render target 0 is not
      // written to dynamically.
      spv::Id rt_0_written = builder_->createBinOp(
          spv::OpINotEqual, type_bool_,
          builder_->createBinOp(
              spv::OpBitwiseAnd, type_uint_,
              builder_->createLoad(var_main_color_written_, spv::NoPrecision),
              builder_->makeUintConstant(0b1)),
          const_uint_0_);
      block_rt_0_alpha_tests_rt_written_head = builder_->getBuildPoint();
      spv::Block& block_rt_0_alpha_tests_rt_written = builder_->makeNewBlock();
      block_rt_0_alpha_tests_rt_written_merge = &builder_->makeNewBlock();
      builder_->createSelectionMerge(block_rt_0_alpha_tests_rt_written_merge,
                                     spv::SelectionControlDontFlattenMask);
      {
        std::unique_ptr<spv::Instruction> rt_0_written_branch_conditional_op =
            std::make_unique<spv::Instruction>(spv::OpBranchConditional);
        rt_0_written_branch_conditional_op->addIdOperand(rt_0_written);
        rt_0_written_branch_conditional_op->addIdOperand(
            block_rt_0_alpha_tests_rt_written.getId());
        rt_0_written_branch_conditional_op->addIdOperand(
            block_rt_0_alpha_tests_rt_written_merge->getId());
        // More likely to write to the render target 0 than not.
        rt_0_written_branch_conditional_op->addImmediateOperand(2);
        rt_0_written_branch_conditional_op->addImmediateOperand(1);
        builder_->getBuildPoint()->addInstruction(
            std::move(rt_0_written_branch_conditional_op));
      }
      block_rt_0_alpha_tests_rt_written.addPredecessor(
          block_rt_0_alpha_tests_rt_written_head);
      block_rt_0_alpha_tests_rt_written_merge->addPredecessor(
          block_rt_0_alpha_tests_rt_written_head);
      builder_->setBuildPoint(&block_rt_0_alpha_tests_rt_written);
    }

    // Alpha test.
    // TODO(Triang3l): Check how alpha test works with NaN on Direct3D 9.
    // Extract the comparison function (less, equal, greater bits).
    spv::Id alpha_test_function = builder_->createTriOp(
        spv::OpBitFieldUExtract, type_uint_, main_system_constant_flags_,
        builder_->makeUintConstant(kSysFlag_AlphaPassIfLess_Shift),
        builder_->makeUintConstant(3));
    // Check if the comparison function is not "always" - that should pass even
    // for NaN likely, unlike "less, equal or greater".
    SpirvBuilder::IfBuilder if_alpha_test_function_is_non_always(
        builder_->createBinOp(spv::OpINotEqual, type_bool_, alpha_test_function,
                              builder_->makeUintConstant(
                                  uint32_t(xenos::CompareFunction::kAlways))),
        spv::SelectionControlDontFlattenMask, *builder_);
    {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->makeIntConstant(3));
      spv::Id alpha_test_alpha = builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassFunction,
                                      output_or_var_fragment_data_[0],
                                      id_vector_temp_),
          spv::NoPrecision);
      id_vector_temp_.clear();
      id_vector_temp_.push_back(
          builder_->makeIntConstant(kSystemConstantAlphaTestReference));
      spv::Id alpha_test_reference =
          builder_->createLoad(builder_->createAccessChain(
                                   spv::StorageClassUniform,
                                   uniform_system_constants_, id_vector_temp_),
                               spv::NoPrecision);
      // The comparison function is not "always" - perform the alpha test.
      // Handle "not equal" specially (specifically as "not equal" so it's true
      // for NaN, not "less or greater" which is false for NaN).
      SpirvBuilder::IfBuilder if_alpha_test_function_is_not_equal(
          builder_->createBinOp(spv::OpIEqual, type_bool_, alpha_test_function,
                                builder_->makeUintConstant(uint32_t(
                                    xenos::CompareFunction::kNotEqual))),
          spv::SelectionControlDontFlattenMask, *builder_, 1, 2);
      spv::Id alpha_test_result_not_equal;
      {
        // "Not equal" function.
        alpha_test_result_not_equal =
            builder_->createBinOp(spv::OpFUnordNotEqual, type_bool_,
                                  alpha_test_alpha, alpha_test_reference);
      }
      if_alpha_test_function_is_not_equal.makeBeginElse();
      spv::Id alpha_test_result_non_not_equal;
      {
        // Function other than "not equal".
        static constexpr spv::Op kAlphaTestOps[] = {
            spv::OpFOrdLessThan, spv::OpFOrdEqual, spv::OpFOrdGreaterThan};
        for (uint32_t i = 0; i < 3; ++i) {
          spv::Id alpha_test_comparison_result = builder_->createBinOp(
              spv::OpLogicalAnd, type_bool_,
              builder_->createBinOp(kAlphaTestOps[i], type_bool_,
                                    alpha_test_alpha, alpha_test_reference),
              builder_->createBinOp(
                  spv::OpINotEqual, type_bool_,
                  builder_->createBinOp(
                      spv::OpBitwiseAnd, type_uint_, alpha_test_function,
                      builder_->makeUintConstant(UINT32_C(1) << i)),
                  const_uint_0_));
          if (i) {
            alpha_test_result_non_not_equal = builder_->createBinOp(
                spv::OpLogicalOr, type_bool_, alpha_test_result_non_not_equal,
                alpha_test_comparison_result);
          } else {
            alpha_test_result_non_not_equal = alpha_test_comparison_result;
          }
        }
      }
      if_alpha_test_function_is_not_equal.makeEndIf();
      spv::Id alpha_test_result =
          if_alpha_test_function_is_not_equal.createMergePhi(
              alpha_test_result_not_equal, alpha_test_result_non_not_equal);
      // Discard the pixel if the alpha test has failed.
      SpirvBuilder::IfBuilder alpha_test_kill_if(
          builder_->createUnaryOp(spv::OpLogicalNot, type_bool_,
                                  alpha_test_result),
          spv::SelectionControlDontFlattenMask, *builder_);
      // TODO(Triang3l): Use OpTerminateInvocation when SPIR-V 1.6 is targeted.
      builder_->createNoResultOp(spv::OpKill);
      // OpKill terminates the block.
      alpha_test_kill_if.makeEndIf(false);
    }
    if_alpha_test_function_is_non_always.makeEndIf();

    // Alpha to coverage.
    AlphaToMask();

    if (block_rt_0_alpha_tests_rt_written_merge) {
      // Close the render target 0 written check.
      builder_->createBranch(block_rt_0_alpha_tests_rt_written_merge);
      builder_->setBuildPoint(block_rt_0_alpha_tests_rt_written_merge);
    }
  }

  if (IsZpdTotal()) {
    AddMSAASamplesToZPDTotal();
  }

  if (color_targets_written) {
    uint32_t color_targets_remaining = color_targets_written;
    uint32_t color_target_index;
    while (xe::bit_scan_forward(color_targets_remaining, &color_target_index)) {
      color_targets_remaining &= ~(UINT32_C(1) << color_target_index);
      spv::Id color_variable = output_or_var_fragment_data_[color_target_index];
      spv::Id color_unbiased =
          builder_->createLoad(color_variable, spv::NoPrecision);

      // Apply the exponent bias after the alpha test and alpha to coverage
      // because they need the unbiased alpha from the shader. The alpha has
      // its own scale.
      spv::Id exp_bias_scales[2];
      for (uint32_t i = 0; i < 2; ++i) {
        id_vector_temp_.clear();
        id_vector_temp_.push_back(
            builder_->makeIntConstant(i ? kSystemConstantColorAlphaExpBias
                                        : kSystemConstantColorExpBias));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int32_t(color_target_index)));
        exp_bias_scales[i] = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform,
                                        uniform_system_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
      }
      id_vector_temp_.clear();
      id_vector_temp_.resize(3, exp_bias_scales[0]);
      id_vector_temp_.push_back(exp_bias_scales[1]);
      spv::Id exp_bias_scale =
          builder_->createCompositeConstruct(type_float4_, id_vector_temp_);
      // Without a bias the color passes unchanged, which a multiplication by 1
      // doesn't guarantee for NaN.
      spv::Id color = builder_->createTriOp(
          spv::OpSelect, type_float4_,
          builder_->createBinOp(spv::OpFOrdEqual, type_bool4_, exp_bias_scale,
                                const_float4_1_),
          color_unbiased,
          builder_->createNoContractionBinOp(spv::OpFMul, type_float4_,
                                             color_unbiased, exp_bias_scale));

      // How the render target stores the color, from GetColorUnormMax.
      id_vector_temp_.clear();
      id_vector_temp_.push_back(
          builder_->makeIntConstant(kSystemConstantColorUnormMax));
      id_vector_temp_.push_back(
          builder_->makeIntConstant(int32_t(color_target_index)));
      spv::Id unorm_max_packed =
          builder_->createLoad(builder_->createAccessChain(
                                   spv::StorageClassUniform,
                                   uniform_system_constants_, id_vector_temp_),
                               spv::NoPrecision);
      spv::Id unorm_max_rgb =
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, unorm_max_packed,
                                builder_->makeUintConstant(0xFFFF));
      auto make_float4 = [this](float value) {
        id_vector_temp_.clear();
        id_vector_temp_.resize(4, builder_->makeFloatConstant(value));
        return builder_->makeCompositeConstant(type_float4_, id_vector_temp_);
      };
      uint_vector_temp_.clear();
      uint_vector_temp_.push_back(0);
      uint_vector_temp_.push_back(1);
      uint_vector_temp_.push_back(2);
      std::vector<unsigned int> rgb_swizzle = uint_vector_temp_;
      // A float4 of the RGB of a float3 and an alpha.
      auto make_rgba = [this](spv::Id rgb, spv::Id alpha) {
        id_vector_temp_.clear();
        for (unsigned int i = 0; i < 3; ++i) {
          id_vector_temp_.push_back(
              builder_->createCompositeExtract(rgb, type_float_, i));
        }
        id_vector_temp_.push_back(alpha);
        return builder_->createCompositeConstruct(type_float4_,
                                                  id_vector_temp_);
      };

      // The 7e3 formats convert the color before blending. Without blending
      // the shader also converts it the way the render backend stores the
      // result, which the host float16 render target doesn't.
      spv::Id is_7e3 = builder_->createBinOp(
          spv::OpINotEqual, type_bool_,
          builder_->createBinOp(
              spv::OpBitwiseAnd, type_uint_, main_system_constant_flags_,
              builder_->makeUintConstant(kSysFlag_ConvertColor0To7e3
                                         << color_target_index)),
          const_uint_0_);
      SpirvBuilder::IfBuilder if_7e3(
          is_7e3, spv::SelectionControlDontFlattenMask, *builder_);
      spv::Id color_7e3;
      {
        spv::Id unblended = builder_->createBinOp(
            spv::OpINotEqual, type_bool_,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint_, unorm_max_packed,
                builder_->makeUintConstant(kColorUnormMaxUnblended)),
            const_uint_0_);
        // k_2_10_10_10_FLOAT_AS_16_16_16_16 blends in the 16-bit fixed point
        // and stores the result with the 7e3 mantissa and the alpha
        // truncated. The host float16 render target rounds the blending
        // result instead but with the non-negative source RGB truncated to
        // 7e3 like the destination, MIN, MAX and most sums store exactly.
        // The alpha is also a blending factor, which takes the fixed point.
        SpirvBuilder::IfBuilder if_7e3_as_16(
            builder_->createBinOp(
                spv::OpIEqual, type_bool_, unorm_max_rgb,
                builder_->makeUintConstant(kColorUnormMax7e3As16)),
            spv::SelectionControlDontFlattenMask, *builder_);
        spv::Id color_7e3_as_16;
        {
          spv::Id fixed =
              FloatToFixed16(*builder_, color, ext_inst_glsl_std_450_);
          spv::Id rgb_fixed = builder_->createRvalueSwizzle(
              spv::NoPrecision, type_int3_, fixed, rgb_swizzle);
          spv::Id fixed_scale = builder_->makeFloatConstant(1.0f / 1024.0f);
          spv::Id rgb = builder_->createTriOp(
              spv::OpSelect, type_float3_,
              builder_->createBinOp(
                  spv::OpLogicalAnd, type_bool3_,
                  builder_->createBinOp(
                      spv::OpSLessThan, type_bool3_, rgb_fixed,
                      builder_->smearIntConstant(0, type_int3_)),
                  builder_->smearScalar(
                      spv::NoPrecision,
                      builder_->createUnaryOp(spv::OpLogicalNot, type_bool_,
                                              unblended),
                      type_bool3_)),
              builder_->createNoContractionBinOp(
                  spv::OpVectorTimesScalar, type_float3_,
                  builder_->createUnaryOp(spv::OpConvertSToF, type_float3_,
                                          rgb_fixed),
                  fixed_scale),
              RoundTo7e3(
                  builder_->createNoContractionBinOp(
                      spv::OpVectorTimesScalar, type_float3_,
                      builder_->createUnaryOp(
                          spv::OpConvertSToF, type_float3_,
                          builder_->createBinBuiltinCall(
                              type_int3_, ext_inst_glsl_std_450_,
                              GLSLstd450SMax, rgb_fixed,
                              builder_->smearIntConstant(0, type_int3_))),
                      fixed_scale),
                  true));
          // Without blending, the 2-bit alpha as blending reads it back, a *
          // 1024 / 3 truncated.
          spv::Id alpha_fixed =
              builder_->createCompositeExtract(fixed, type_int_, 3);
          alpha_fixed = builder_->createTriOp(
              spv::OpSelect, type_int_, unblended,
              builder_->createBinOp(
                  spv::OpSDiv, type_int_,
                  builder_->createBinOp(
                      spv::OpShiftLeftLogical, type_int_,
                      builder_->createBinOp(
                          spv::OpShiftRightArithmetic, type_int_,
                          builder_->createTriBuiltinCall(
                              type_int_, ext_inst_glsl_std_450_,
                              GLSLstd450SClamp, alpha_fixed, const_int_0_,
                              builder_->makeIntConstant(1023)),
                          builder_->makeIntConstant(8)),
                      builder_->makeIntConstant(10)),
                  builder_->makeIntConstant(3)),
              alpha_fixed);
          color_7e3_as_16 = make_rgba(
              rgb, builder_->createNoContractionBinOp(
                       spv::OpFMul, type_float_,
                       builder_->createUnaryOp(spv::OpConvertSToF, type_float_,
                                               alpha_fixed),
                       fixed_scale));
        }
        if_7e3_as_16.makeBeginElse();
        spv::Id color_7e3_plain;
        {
          // NaN converts by its sign like infinity.
          spv::Id rgb = builder_->createRvalueSwizzle(
              spv::NoPrecision, type_float3_, color, rgb_swizzle);
          spv::Id rgb_positive_nan = builder_->createBinOp(
              spv::OpLogicalAnd, type_bool3_,
              builder_->createUnaryOp(spv::OpIsNan, type_bool3_, rgb),
              builder_->createBinOp(
                  spv::OpSGreaterThanEqual, type_bool3_,
                  builder_->createUnaryOp(spv::OpBitcast, type_int3_, rgb),
                  builder_->smearIntConstant(0, type_int3_)));
          spv::Id rgb_max = builder_->smearFloatConstant(31.875f, type_float3_);
          rgb = builder_->createTriOp(
              spv::OpSelect, type_float3_, rgb_positive_nan, rgb_max,
              builder_->createTriBuiltinCall(
                  type_float3_, ext_inst_glsl_std_450_, GLSLstd450NClamp, rgb,
                  const_float3_0_, rgb_max));
          color_7e3_plain =
              make_rgba(builder_->createTriOp(
                            spv::OpSelect, type_float3_,
                            builder_->smearScalar(spv::NoPrecision, unblended,
                                                  type_bool3_),
                            RoundTo7e3(rgb, false), rgb),
                        builder_->createNoContractionBinOp(
                            spv::OpFMul, type_float_,
                            builder_->createUnaryOp(
                                spv::OpConvertUToF, type_float_,
                                FloatToUnorm(builder_->createCompositeExtract(
                                                 color, type_float_, 3),
                                             2)),
                            builder_->makeFloatConstant(1.0f / 3.0f)));
        }
        if_7e3_as_16.makeEndIf();
        color_7e3 =
            if_7e3_as_16.createMergePhi(color_7e3_as_16, color_7e3_plain);
      }
      if_7e3.makeEndIf();
      color = if_7e3.createMergePhi(color_7e3, color);

      // Fixed-point formats take the color truncated to 23 fractional bits
      // times the format's maximum, rounded half up, NaN as 1 if positive
      // and 0 if negative. The host conversion of the quotient is exact,
      // unlike its own rounding near the halfway points.
      SpirvBuilder::IfBuilder if_unorm(
          builder_->createBinOp(
              spv::OpULessThan, type_bool_,
              builder_->createBinOp(spv::OpISub, type_uint_, unorm_max_rgb,
                                    builder_->makeUintConstant(1)),
              builder_->makeUintConstant(0x7FFF)),
          spv::SelectionControlDontFlattenMask, *builder_);
      spv::Id color_unorm;
      {
        spv::Id unorm_max_alpha = builder_->createTriOp(
            spv::OpBitFieldUExtract, type_uint_, unorm_max_packed,
            builder_->makeUintConstant(16), builder_->makeUintConstant(15));
        // With kColorUnormMaxUnblended, the alpha keeps the upper 2 of its 10
        // bits.
        spv::Id alpha_upper_2_bits = builder_->createBinOp(
            spv::OpINotEqual, type_bool_,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint_, unorm_max_packed,
                builder_->makeUintConstant(kColorUnormMaxUnblended)),
            const_uint_0_);
        spv::Id fixed_scale = builder_->makeFloatConstant(8388608.0f);
        spv::Id fixed_scale_inv =
            builder_->makeFloatConstant(1.0f / 8388608.0f);
        // The maximum is 2^n - 1, this is 2^n / 2^23.
        auto max_plus_1_unfixed = [&](spv::Id unorm_max) {
          return builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_,
              builder_->createUnaryOp(
                  spv::OpConvertUToF, type_float_,
                  builder_->createBinOp(spv::OpIAdd, type_uint_, unorm_max,
                                        builder_->makeUintConstant(1))),
              fixed_scale_inv);
        };
        // The quotient times the reciprocal of the maximum, which is off by
        // far less than the host conversion's rounding needs.
        auto max_reciprocal = [&](spv::Id unorm_max) {
          return builder_->createTriOp(
              spv::OpSelect, type_float_,
              builder_->createBinOp(spv::OpIEqual, type_bool_, unorm_max,
                                    builder_->makeUintConstant(255)),
              builder_->makeFloatConstant(1.0f / 255.0f),
              builder_->createTriOp(
                  spv::OpSelect, type_float_,
                  builder_->createBinOp(spv::OpIEqual, type_bool_, unorm_max,
                                        builder_->makeUintConstant(1023)),
                  builder_->makeFloatConstant(1.0f / 1023.0f),
                  builder_->makeFloatConstant(1.0f / 3.0f)));
        };
        spv::Id color_positive_nan = builder_->createBinOp(
            spv::OpLogicalAnd, type_bool4_,
            builder_->createUnaryOp(spv::OpIsNan, type_bool4_, color),
            builder_->createBinOp(
                spv::OpSGreaterThanEqual, type_bool4_,
                builder_->createUnaryOp(spv::OpBitcast, type_int4_, color),
                const_int4_0_));
        spv::Id color_clamped = builder_->createTriOp(
            spv::OpSelect, type_float4_, color_positive_nan, const_float4_1_,
            builder_->createTriBuiltinCall(type_float4_, ext_inst_glsl_std_450_,
                                           GLSLstd450NClamp, color,
                                           const_float4_0_, const_float4_1_));
        // The fixed value F, truncated.
        spv::Id color_fixed = builder_->createUnaryBuiltinCall(
            type_float4_, ext_inst_glsl_std_450_, GLSLstd450Trunc,
            builder_->createNoContractionBinOp(
                spv::OpFMul, type_float4_, color_clamped,
                builder_->smearScalar(spv::NoPrecision, fixed_scale,
                                      type_float4_)));
        // floor(F * (2^n - 1) / 2^23 + 1/2) as floor(y) +
        // floor(fract(y) + 1/2 - F / 2^23) with y = F * 2^n / 2^23, every
        // step exact in float32.
        spv::Id max_plus_1_unfixed_rgb = max_plus_1_unfixed(unorm_max_rgb);
        spv::Id max_plus_1_unfixed_alpha = max_plus_1_unfixed(unorm_max_alpha);
        id_vector_temp_.clear();
        id_vector_temp_.resize(3, max_plus_1_unfixed_rgb);
        id_vector_temp_.push_back(max_plus_1_unfixed_alpha);
        spv::Id color_scaled = builder_->createNoContractionBinOp(
            spv::OpFMul, type_float4_, color_fixed,
            builder_->createCompositeConstruct(type_float4_, id_vector_temp_));
        spv::Id color_scaled_floor = builder_->createUnaryBuiltinCall(
            type_float4_, ext_inst_glsl_std_450_, GLSLstd450Floor,
            color_scaled);
        spv::Id color_quotient = builder_->createNoContractionBinOp(
            spv::OpFAdd, type_float4_, color_scaled_floor,
            builder_->createUnaryBuiltinCall(
                type_float4_, ext_inst_glsl_std_450_, GLSLstd450Floor,
                builder_->createNoContractionBinOp(
                    spv::OpFSub, type_float4_,
                    builder_->createNoContractionBinOp(
                        spv::OpFAdd, type_float4_,
                        builder_->createNoContractionBinOp(
                            spv::OpFSub, type_float4_, color_scaled,
                            color_scaled_floor),
                        make_float4(0.5f)),
                    builder_->createNoContractionBinOp(
                        spv::OpFMul, type_float4_, color_fixed,
                        builder_->smearScalar(spv::NoPrecision, fixed_scale_inv,
                                              type_float4_)))));
        spv::Id alpha_quotient =
            builder_->createCompositeExtract(color_quotient, type_float_, 3);
        alpha_quotient = builder_->createTriOp(
            spv::OpSelect, type_float_, alpha_upper_2_bits,
            builder_->createUnaryBuiltinCall(
                type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
                builder_->createNoContractionBinOp(
                    spv::OpFMul, type_float_, alpha_quotient,
                    builder_->makeFloatConstant(1.0f / 256.0f))),
            alpha_quotient);
        color_quotient = builder_->createCompositeInsert(
            alpha_quotient, color_quotient, type_float4_, 3);
        spv::Id max_reciprocal_rgb = max_reciprocal(unorm_max_rgb);
        spv::Id max_reciprocal_alpha = max_reciprocal(builder_->createTriOp(
            spv::OpSelect, type_uint_, alpha_upper_2_bits,
            builder_->makeUintConstant(3), unorm_max_alpha));
        id_vector_temp_.clear();
        id_vector_temp_.resize(3, max_reciprocal_rgb);
        id_vector_temp_.push_back(max_reciprocal_alpha);
        color_unorm = builder_->createNoContractionBinOp(
            spv::OpFMul, type_float4_, color_quotient,
            builder_->createCompositeConstruct(type_float4_, id_vector_temp_));
      }
      if_unorm.makeEndIf();
      color = if_unorm.createMergePhi(color_unorm, color);

      // The 16-bit fixed formats take the color in their -32...32 fixed
      // point. The host render target stores it remapped to -1...1, which
      // the blend factors reading the source don't take.
      bool rt_blend_source_used =
          color_target_index == 0 &&
          output_fragment_data_rt0_blend_source_ != spv::NoResult;
      spv::Id color_blend_source = color;
      SpirvBuilder::IfBuilder if_fixed16(
          builder_->createBinOp(
              spv::OpIEqual, type_bool_, unorm_max_rgb,
              builder_->makeUintConstant(kColorUnormMaxFixed16)),
          spv::SelectionControlDontFlattenMask, *builder_);
      spv::Id color_fixed16, color_fixed16_blend_source = spv::NoResult;
      {
        spv::Id fixed = builder_->createUnaryOp(
            spv::OpConvertSToF, type_float4_,
            FloatToFixed16(*builder_, color, ext_inst_glsl_std_450_));
        auto remap_scale = [&](uint32_t remapped_bit) {
          return builder_->createTriOp(
              spv::OpSelect, type_float_,
              builder_->createBinOp(
                  spv::OpINotEqual, type_bool_,
                  builder_->createBinOp(
                      spv::OpBitwiseAnd, type_uint_, unorm_max_packed,
                      builder_->makeUintConstant(remapped_bit)),
                  const_uint_0_),
              builder_->makeFloatConstant(1.0f / 32767.0f),
              builder_->makeFloatConstant(1.0f / 1024.0f));
        };
        id_vector_temp_.clear();
        id_vector_temp_.resize(3,
                               remap_scale(kColorUnormMaxFixed16RGBRemapped));
        id_vector_temp_.push_back(
            remap_scale(kColorUnormMaxFixed16AlphaRemapped));
        color_fixed16 = builder_->createNoContractionBinOp(
            spv::OpFMul, type_float4_, fixed,
            builder_->createCompositeConstruct(type_float4_, id_vector_temp_));
        if (rt_blend_source_used) {
          color_fixed16_blend_source = builder_->createNoContractionBinOp(
              spv::OpVectorTimesScalar, type_float4_, fixed,
              builder_->makeFloatConstant(1.0f / 1024.0f));
        }
      }
      if_fixed16.makeEndIf();
      if (rt_blend_source_used) {
        color_blend_source =
            if_fixed16.createMergePhi(color_fixed16_blend_source, color);
      }
      color = if_fixed16.createMergePhi(color_fixed16, color);

      // 16-bit float render targets drawn through their 16-bit unorm view
      // take the Xenos float16 bits, the host float16 conversion makes
      // infinity or NaN of exponent 31.
      SpirvBuilder::IfBuilder if_float16(
          builder_->createBinOp(
              spv::OpIEqual, type_bool_, unorm_max_rgb,
              builder_->makeUintConstant(kColorUnormMaxFloat16)),
          spv::SelectionControlDontFlattenMask, *builder_);
      spv::Id color_float16;
      {
        uint_vector_temp_.clear();
        uint_vector_temp_.push_back(0);
        uint_vector_temp_.push_back(1);
        spv::Id color_bits_rg =
            PackFloat16x2ExtendedRangeLanes(builder_->createRvalueSwizzle(
                spv::NoPrecision, type_float2_, color, uint_vector_temp_));
        // 16_16_FLOAT has no blue and alpha.
        SpirvBuilder::IfBuilder if_float16_ba(
            builder_->createBinOp(
                spv::OpINotEqual, type_bool_,
                builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                                      unorm_max_packed,
                                      builder_->makeUintConstant(16)),
                const_uint_0_),
            spv::SelectionControlDontFlattenMask, *builder_);
        spv::Id color_bits_ba;
        {
          uint_vector_temp_.clear();
          uint_vector_temp_.push_back(2);
          uint_vector_temp_.push_back(3);
          color_bits_ba =
              PackFloat16x2ExtendedRangeLanes(builder_->createRvalueSwizzle(
                  spv::NoPrecision, type_float2_, color, uint_vector_temp_));
        }
        if_float16_ba.makeEndIf();
        color_bits_ba = if_float16_ba.createMergePhi(
            color_bits_ba, builder_->smearUintConstant(0, type_uint2_));
        std::unique_ptr<spv::Instruction> color_bits_shuffle_op =
            std::make_unique<spv::Instruction>(
                builder_->getUniqueId(), type_uint4_, spv::OpVectorShuffle);
        color_bits_shuffle_op->addIdOperand(color_bits_rg);
        color_bits_shuffle_op->addIdOperand(color_bits_ba);
        for (unsigned int i = 0; i < 4; ++i) {
          color_bits_shuffle_op->addImmediateOperand(i);
        }
        spv::Id color_bits = color_bits_shuffle_op->getResultId();
        builder_->getBuildPoint()->addInstruction(
            std::move(color_bits_shuffle_op));
        id_vector_temp_.clear();
        id_vector_temp_.resize(4, builder_->makeFloatConstant(1.0f / 65535.0f));
        color_float16 = builder_->createNoContractionBinOp(
            spv::OpFMul, type_float4_,
            builder_->createUnaryOp(spv::OpConvertUToF, type_float4_,
                                    color_bits),
            builder_->makeCompositeConstant(type_float4_, id_vector_temp_));
      }
      if_float16.makeEndIf();
      color = if_float16.createMergePhi(color_float16, color);

      // Convert to gamma space - this is incorrect, since it must be done
      // after blending on the Xbox 360, but this is just one of many blending
      // issues in the host render target path. The render backend rounds the
      // linear color to 10 bits first.
      // TODO(Triang3l): Gamma as unorm8 check.
      spv::Id is_gamma = builder_->createBinOp(
          spv::OpINotEqual, type_bool_,
          builder_->createBinOp(
              spv::OpBitwiseAnd, type_uint_, main_system_constant_flags_,
              builder_->makeUintConstant(kSysFlag_ConvertColor0ToGamma
                                         << color_target_index)),
          const_uint_0_);
      SpirvBuilder::IfBuilder if_gamma(
          is_gamma, spv::SelectionControlDontFlattenMask, *builder_);
      spv::Id color_gamma;
      {
        spv::Id rgb_gamma = Linear10ToPWLGamma8(
            *builder_, FloatToUnorm(builder_->createRvalueSwizzle(
                                        spv::NoPrecision, type_float3_, color,
                                        rgb_swizzle),
                                    10));
        id_vector_temp_.clear();
        for (unsigned int i = 0; i < 3; ++i) {
          id_vector_temp_.push_back(
              builder_->createCompositeExtract(rgb_gamma, type_uint_, i));
        }
        id_vector_temp_.push_back(FloatToUnorm(
            builder_->createCompositeExtract(color, type_float_, 3), 8));
        color_gamma = builder_->createNoContractionBinOp(
            spv::OpVectorTimesScalar, type_float4_,
            builder_->createUnaryOp(spv::OpConvertUToF, type_float4_,
                                    builder_->createCompositeConstruct(
                                        type_uint4_, id_vector_temp_)),
            builder_->makeFloatConstant(1.0f / 255.0f));
      }
      if_gamma.makeEndIf();
      color = if_gamma.createMergePhi(color_gamma, color);

      if (rt_blend_source_used) {
        builder_->createStore(color_blend_source,
                              output_fragment_data_rt0_blend_source_);
      }

      builder_->createStore(color, color_variable);
    }
  }

  // FBO path: Copy from Function-scoped variables to Output variables.
  // This is done at the end after alpha test/coverage so we can read the
  // color values during those operations.
  Modification shader_modification = GetSpirvShaderModification();
  bool rt0_rgb_premult = shader_modification.pixel.rt0_rgb_premult_src_alpha;
  bool rt0_a_premult = shader_modification.pixel.rt0_a_premult_src_alpha;

  uint32_t color_targets_to_copy = current_shader().writes_color_targets();
  uint32_t color_target_index;
  while (xe::bit_scan_forward(color_targets_to_copy, &color_target_index)) {
    color_targets_to_copy &= ~(UINT32_C(1) << color_target_index);
    spv::Id var_color = output_or_var_fragment_data_[color_target_index];
    spv::Id out_color = output_fragment_data_[color_target_index];
    if (var_color != spv::NoResult && out_color != spv::NoResult) {
      spv::Id color = builder_->createLoad(var_color, spv::NoPrecision);

      if (input_fragment_data_7e3_[color_target_index] != spv::NoResult) {
        color = Blend7e3WithFramebufferFetch(color_target_index, color);
      } else if (color_target_index == 0 &&
                 (rt0_rgb_premult || rt0_a_premult)) {
        // For RT0, pre-multiply by the source alpha for MIN/MAX blend
        // emulation (since the host ignores blend factors for MIN/MAX
        // but Xbox 360 applies them).
        spv::Id alpha = builder_->createCompositeExtract(color, type_float_, 3);
        id_vector_temp_.clear();
        id_vector_temp_.resize(3, rt0_rgb_premult ? alpha : const_float_1_);
        id_vector_temp_.push_back(rt0_a_premult ? alpha : const_float_1_);
        color = builder_->createBinOp(
            spv::OpFMul, type_float4_, color,
            builder_->createCompositeConstruct(type_float4_, id_vector_temp_));
      }

      builder_->createStore(color, out_color);
      // Only the alpha is written to the companion.
      if (output_fragment_alpha_7e3_[color_target_index] != spv::NoResult) {
        // The companion's source per Alpha7e3CompanionBlend other than
        // kGuest: for a source alpha below the first step, then per step
        // from its source alpha of 1024 up. The source alpha is in the
        // 16-bit fixed point of k_2_10_10_10_FLOAT_AS_16_16_16_16 or in the
        // thirds of k_2_10_10_10_FLOAT, which the same steps convert.
        static constexpr struct {
          Alpha7e3CompanionBlend blend;
          float lowest;
          uint32_t step_count;
          float steps[6][2];
        } kCompanionSources[] = {
            {Alpha7e3CompanionBlend::kSrcAlpha,
             0.0f,
             5,
             {{512.0f, 1.0f / 5.0f},
              {623.0f, 1.0f / 3.0f},
              {793.0f, 2.0f / 3.0f},
              {854.0f, 4.0f / 5.0f},
              {887.0f, 1.0f}}},
            {Alpha7e3CompanionBlend::kSrcAlphaConstant,
             0.0f,
             6,
             {{512.0f, 0.21f},
              {623.0f, 0.38f},
              {724.0f, 0.525f},
              {793.0f, 0.715f},
              {854.0f, 0.81f},
              {887.0f, 1.0f}}},
            {Alpha7e3CompanionBlend::kPremultiplied,
             1.0f / 9.0f,
             4,
             {{256.0f, 4.0f / 9.0f},
              {512.0f, 11.0f / 18.0f},
              {640.0f, 7.0f / 9.0f},
              {768.0f, 1.0f}}},
            {Alpha7e3CompanionBlend::kMinMax,
             0.0f,
             3,
             {{256.0f, 1.0f / 3.0f}, {512.0f, 2.0f / 3.0f}, {768.0f, 1.0f}}},
            {Alpha7e3CompanionBlend::kSrcAlphaOnly,
             0.0f,
             3,
             {{512.0f, 1.0f / 3.0f}, {724.0f, 2.0f / 3.0f}, {887.0f, 1.0f}}},
        };
        id_vector_temp_.clear();
        id_vector_temp_.push_back(
            builder_->makeIntConstant(kSystemConstantColorUnormMax));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int32_t(color_target_index)));
        spv::Id companion_blend = builder_->createTriOp(
            spv::OpBitFieldUExtract, type_uint_,
            builder_->createLoad(
                builder_->createAccessChain(spv::StorageClassUniform,
                                            uniform_system_constants_,
                                            id_vector_temp_),
                spv::NoPrecision),
            builder_->makeUintConstant(
                kColorUnormMaxAlpha7e3CompanionBlendShift),
            builder_->makeUintConstant(3));
        spv::Id alpha = builder_->createCompositeExtract(color, type_float_, 3);
        SpirvBuilder::IfBuilder if_companion_blend(
            builder_->createBinOp(spv::OpINotEqual, type_bool_, companion_blend,
                                  const_uint_0_),
            spv::SelectionControlDontFlattenMask, *builder_);
        spv::Id companion_source = alpha;
        for (const auto& sources : kCompanionSources) {
          spv::Id blend_source = builder_->makeFloatConstant(sources.lowest);
          for (uint32_t i = 0; i < sources.step_count; ++i) {
            blend_source = builder_->createTriOp(
                spv::OpSelect, type_float_,
                builder_->createBinOp(
                    spv::OpFOrdGreaterThanEqual, type_bool_, alpha,
                    builder_->makeFloatConstant(sources.steps[i][0] / 1024.0f)),
                builder_->makeFloatConstant(sources.steps[i][1]), blend_source);
          }
          companion_source = builder_->createTriOp(
              spv::OpSelect, type_float_,
              builder_->createBinOp(
                  spv::OpIEqual, type_bool_, companion_blend,
                  builder_->makeUintConstant(uint32_t(sources.blend))),
              blend_source, companion_source);
        }
        if_companion_blend.makeEndIf();
        builder_->createStore(
            builder_->createCompositeInsert(
                if_companion_blend.createMergePhi(companion_source, alpha),
                color, type_float4_, 3),
            output_fragment_alpha_7e3_[color_target_index]);
      }
    }
  }

  // Copies the staged depth to the gl_FragDepth output.
  // No-op when no host depth output was declared.
  CompleteFragmentShader_DSV_DepthTo24Bit();
}

void SpirvShaderTranslator::CompleteFragmentShader_DSV_DepthTo24Bit() {
  // If no Output FragDepth was declared, there is nothing to write.
  if (output_fragment_depth_ == spv::NoResult) {
    return;
  }
  bool shader_writes_depth = current_shader().writes_depth();
  bool is_float24 = DSV_IsWritingFloat24Depth();
  bool apply_polygon_offset =
      DSV_IsApplyingPolygonOffset() && !shader_writes_depth;
  assert_true(shader_writes_depth || is_float24 || apply_polygon_offset);

  // Source depth from guest oDepth, or from raster depth for float24 conversion
  // and the host RT decal path.
  spv::Id depth_value;
  if (shader_writes_depth) {
    depth_value =
        builder_->createLoad(output_or_var_fragment_depth_, spv::NoPrecision);
  } else {
    spv::Id host_depth;
    if (apply_polygon_offset) {
      assert_true(input_front_facing_ != spv::NoResult);
      assert_true(main_fbo_depth_unbiased_ != spv::NoResult);
      assert_true(main_fbo_depth_derivatives_[0] != spv::NoResult);
      assert_true(main_fbo_depth_derivatives_[1] != spv::NoResult);
      auto load_system_constant_float = [&](SystemConstantIndex index) {
        id_vector_temp_.clear();
        id_vector_temp_.push_back(builder_->makeIntConstant(index));
        return builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform,
                                        uniform_system_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
      };
      spv::Id depth_dx = builder_->createUnaryBuiltinCall(
          type_float_, ext_inst_glsl_std_450_, GLSLstd450FAbs,
          main_fbo_depth_derivatives_[0]);
      spv::Id depth_dy = builder_->createUnaryBuiltinCall(
          type_float_, ext_inst_glsl_std_450_, GLSLstd450FAbs,
          main_fbo_depth_derivatives_[1]);
      spv::Id depth_max_slope =
          builder_->createBinBuiltinCall(type_float_, ext_inst_glsl_std_450_,
                                         GLSLstd450FMax, depth_dx, depth_dy);
      spv::Id front_facing =
          builder_->createLoad(input_front_facing_, spv::NoPrecision);
      spv::Id poly_offset_scale = builder_->createTriOp(
          spv::OpSelect, type_float_, front_facing,
          load_system_constant_float(kSystemConstantEdramPolyOffsetFrontScale),
          load_system_constant_float(kSystemConstantEdramPolyOffsetBackScale));
      spv::Id poly_offset_offset = builder_->createTriOp(
          spv::OpSelect, type_float_, front_facing,
          load_system_constant_float(kSystemConstantEdramPolyOffsetFrontOffset),
          load_system_constant_float(kSystemConstantEdramPolyOffsetBackOffset));
      spv::Id poly_offset = builder_->createNoContractionBinOp(
          spv::OpFAdd, type_float_,
          builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_, depth_max_slope, poly_offset_scale),
          poly_offset_offset);
      host_depth = builder_->createNoContractionBinOp(
          spv::OpFAdd, type_float_, main_fbo_depth_unbiased_, poly_offset);
    } else {
      assert_true(input_fragment_coordinates_ != spv::NoResult);
      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->makeIntConstant(2));
      host_depth = builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassInput,
                                      input_fragment_coordinates_,
                                      id_vector_temp_),
          spv::NoPrecision);
    }
    if (is_float24) {
      depth_value = builder_->createBinOp(spv::OpFMul, type_float_, host_depth,
                                          builder_->makeFloatConstant(2.0f));
      depth_value = builder_->createTriBuiltinCall(
          type_float_, ext_inst_glsl_std_450_, GLSLstd450NClamp, depth_value,
          const_float_0_, const_float_1_);
    } else {
      depth_value = host_depth;
    }
  }

  if (!is_float24) {
    if (!shader_writes_depth) {
      builder_->createStore(depth_value, output_fragment_depth_);
      return;
    }
    // Legacy path: shader writes oDepth, but the modification is not in float24
    // mode (the host buffer may still be float24 if depth_float24_convert_in_
    // pixel_shader is off - check dynamically via the system flag).
    spv::Id depth_float24_flag = builder_->createBinOp(
        spv::OpINotEqual, type_bool_,
        builder_->createBinOp(
            spv::OpBitwiseAnd, type_uint_, main_system_constant_flags_,
            builder_->makeUintConstant(kSysFlag_DepthFloat24)),
        const_uint_0_);
    spv::Id depth_scaled =
        builder_->createBinOp(spv::OpFMul, type_float_, depth_value,
                              builder_->makeFloatConstant(0.5f));
    spv::Id depth_remapped =
        builder_->createTriOp(spv::OpSelect, type_float_, depth_float24_flag,
                              depth_scaled, depth_value);
    builder_->createStore(depth_remapped, output_fragment_depth_);
    return;
  }

  // Float24 mode: statically known float24 host buffer; perform the conversion.
  Modification::DepthStencilMode mode =
      GetSpirvShaderModification().pixel.depth_stencil_mode;
  if (mode == Modification::DepthStencilMode::kFloat24Truncating ||
      mode == Modification::DepthStencilMode::kFloat24TruncatingPolygonOffset) {
    // Mantissa bit-truncation, then guest 0...1 -> host 0...0.5.
    spv::Id depth_uint =
        builder_->createUnaryOp(spv::OpBitcast, type_uint_, depth_value);
    // Representable as float24 (exponent >= -34): bit pattern >= 0x2E800000.
    spv::Id representable =
        builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool_, depth_uint,
                              builder_->makeUintConstant(0x2E800000));
    SpirvBuilder::IfBuilder representable_if(
        representable, spv::SelectionControlDontFlattenMask, *builder_);
    {
      // Biased exponent: 113+ at exp -14+; 93 at exp -34.
      spv::Id exponent = builder_->createTriOp(
          spv::OpBitFieldUExtract, type_uint_, depth_uint,
          builder_->makeUintConstant(23), builder_->makeUintConstant(8));
      // trunc_bits = max(116 - exponent, 3), in signed - drops 3 mantissa bits
      // at exp -14+ and 23 at exp -34. Must be signed: exponent > 116 (i.e.
      // values larger than ~2^-11) makes 116 - exponent negative; an unsigned
      // underflow would feed OpBitFieldInsert a Count > 32 (undefined).
      spv::Id trunc_bits_signed = builder_->createBinOp(
          spv::OpISub, type_int_, builder_->makeIntConstant(116),
          builder_->createUnaryOp(spv::OpBitcast, type_int_, exponent));
      trunc_bits_signed = builder_->createBinBuiltinCall(
          type_int_, ext_inst_glsl_std_450_, GLSLstd450SMax, trunc_bits_signed,
          builder_->makeIntConstant(3));
      spv::Id trunc_bits = builder_->createUnaryOp(spv::OpBitcast, type_uint_,
                                                   trunc_bits_signed);
      spv::Id truncated_uint =
          builder_->createQuadOp(spv::OpBitFieldInsert, type_uint_, depth_uint,
                                 builder_->makeUintConstant(0),
                                 builder_->makeUintConstant(0), trunc_bits);
      spv::Id truncated_f32 =
          builder_->createUnaryOp(spv::OpBitcast, type_float_, truncated_uint);
      spv::Id remapped =
          builder_->createBinOp(spv::OpFMul, type_float_, truncated_f32,
                                builder_->makeFloatConstant(0.5f));
      builder_->createStore(remapped, output_fragment_depth_);
    }
    representable_if.makeBeginElse();
    {
      // Not representable - zero.
      builder_->createStore(const_float_0_, output_fragment_depth_);
    }
    representable_if.makeEndIf();
  } else {
    // kFloat24Rounding: round-trip through 20e4 (round to nearest even), with
    // the 0...0.5 host remap baked in via remap_to_0_to_0_5 on Depth20e4To32.
    spv::Id f24_uint = PreClampedDepthTo20e4(*builder_, depth_value, true,
                                             false, ext_inst_glsl_std_450_);
    spv::Id depth_f32 = Depth20e4To32(*builder_, f24_uint, 0, true, false,
                                      ext_inst_glsl_std_450_);
    builder_->createStore(depth_f32, output_fragment_depth_);
  }
}

spv::Id SpirvShaderTranslator::LoadMsaaSamplesFromFlags() {
  return builder_->createTriOp(
      spv::OpBitFieldUExtract, type_uint_, main_system_constant_flags_,
      builder_->makeUintConstant(kSysFlag_MsaaSamples_Shift),
      builder_->makeUintConstant(2));
}

void SpirvShaderTranslator::AddMSAASamplesToZPDTotal() {
  assert_true(buffer_zpd_counter_ != spv::NoResult);
  assert_true(var_main_zpd_coverage_ != spv::NoResult);

  id_vector_temp_.clear();
  id_vector_temp_.push_back(
      builder_->makeIntConstant(kSystemConstantZpdCounterIndex));
  spv::Id counter_index = builder_->createLoad(
      builder_->createAccessChain(spv::StorageClassUniform,
                                  uniform_system_constants_, id_vector_temp_),
      spv::NoPrecision);
  SpirvBuilder::IfBuilder if_counter_open(
      builder_->createBinOp(spv::OpINotEqual, type_bool_, counter_index,
                            builder_->makeUintConstant(UINT32_MAX)),
      spv::SelectionControlDontFlattenMask, *builder_);

  // Demoted fragments shouldn't be counted here.
  spv::Id coverage =
      builder_->createLoad(var_main_zpd_coverage_, spv::NoPrecision);
  if (features_.demote_to_helper_invocation) {
    id_vector_temp_.clear();
    coverage =
        builder_->createTriOp(spv::OpSelect, type_uint_,
                              builder_->createOp(spv::OpIsHelperInvocationEXT,
                                                 type_bool_, id_vector_temp_),
                              const_uint_0_, coverage);
  }
  spv::Id sample_count =
      builder_->createUnaryOp(spv::OpBitCount, type_uint_, coverage);
  SpirvBuilder::IfBuilder if_any_samples(
      builder_->createBinOp(spv::OpINotEqual, type_bool_, sample_count,
                            const_uint_0_),
      spv::SelectionControlDontFlattenMask, *builder_);

  id_vector_temp_.clear();
  id_vector_temp_.push_back(const_int_0_);
  id_vector_temp_.push_back(
      builder_->createUnaryOp(spv::OpBitcast, type_int_, counter_index));
  spv::StorageClass storage_class = features_.spirv_version >= spv::Spv_1_3
                                        ? spv::StorageClassStorageBuffer
                                        : spv::StorageClassUniform;
  spv::Id counter_ptr = builder_->createAccessChain(
      storage_class, buffer_zpd_counter_, id_vector_temp_);
  spv::Id const_scope_device =
      builder_->makeUintConstant(static_cast<unsigned int>(spv::ScopeDevice));
  spv::Id const_semantics_relaxed = const_uint_0_;
  builder_->createQuadOp(spv::OpAtomicIAdd, type_uint_, counter_ptr,
                         const_scope_device, const_semantics_relaxed,
                         sample_count);

  if_any_samples.makeEndIf();
  if_counter_open.makeEndIf();
}

spv::Id SpirvShaderTranslator::PackFloat16x2ExtendedRangeLanes(
    spv::Id float2_value) {
  // Encoded with integers since the rounding and overflow of the host's
  // float16 conversion differ between drivers. The Xenos rounds the mantissa
  // half away from zero and keeps denormals and the sign of zero. Exponent 31
  // is an ordinary exponent, larger magnitudes, infinities and NaNs saturate to
  // sign | 0x7FFF.
  auto uint2_op = [&](spv::Op op, spv::Id a, spv::Id b) {
    return builder_->createBinOp(op, type_uint2_, a, b);
  };
  auto uint2_constant = [&](uint32_t value) {
    return builder_->smearUintConstant(value, type_uint2_);
  };
  spv::Id bits =
      builder_->createUnaryOp(spv::OpBitcast, type_uint2_, float2_value);
  spv::Id magnitude =
      uint2_op(spv::OpBitwiseAnd, bits, uint2_constant(0x7FFFFFFF));
  // Normal results: rebias the exponent from 127 to 15 and round to 10
  // mantissa bits, a rounding carry goes into the exponent.
  spv::Id normal = builder_->createBinBuiltinCall(
      type_uint2_, ext_inst_glsl_std_450_, GLSLstd450UMin,
      uint2_op(spv::OpShiftRightLogical,
               uint2_op(spv::OpIAdd,
                        uint2_op(spv::OpISub, magnitude,
                                 uint2_constant(UINT32_C(112) << 23)),
                        uint2_constant(UINT32_C(1) << 12)),
               uint2_constant(13)),
      uint2_constant(0x7FFF));
  // Denormal results: the significand shifted right by 126 - exponent with
  // rounding. 31 is enough to make everything below 2^-25 zero.
  spv::Id shift = builder_->createBinBuiltinCall(
      type_uint2_, ext_inst_glsl_std_450_, GLSLstd450UMin,
      uint2_op(
          spv::OpISub, uint2_constant(126),
          uint2_op(spv::OpShiftRightLogical, magnitude, uint2_constant(23))),
      uint2_constant(31));
  spv::Id denormal = uint2_op(
      spv::OpShiftRightLogical,
      uint2_op(spv::OpIAdd,
               uint2_op(spv::OpBitwiseOr,
                        uint2_op(spv::OpBitwiseAnd, magnitude,
                                 uint2_constant(0x7FFFFF)),
                        uint2_constant(0x800000)),
               uint2_op(spv::OpShiftLeftLogical, uint2_constant(1),
                        uint2_op(spv::OpISub, shift, uint2_constant(1)))),
      shift);
  return uint2_op(
      spv::OpBitwiseOr,
      uint2_op(spv::OpBitwiseAnd,
               uint2_op(spv::OpShiftRightLogical, bits, uint2_constant(16)),
               uint2_constant(0x8000)),
      builder_->createTriOp(
          spv::OpSelect, type_uint2_,
          builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool2_,
                                magnitude, uint2_constant(0x38800000)),
          normal, denormal));
}

spv::Id SpirvShaderTranslator::PackFloat16x2ExtendedRange(
    spv::Id float2_value) {
  spv::Id lanes = PackFloat16x2ExtendedRangeLanes(float2_value);
  return builder_->createBinOp(
      spv::OpBitwiseOr, type_uint_,
      builder_->createCompositeExtract(lanes, type_uint_, 0),
      builder_->createBinOp(
          spv::OpShiftLeftLogical, type_uint_,
          builder_->createCompositeExtract(lanes, type_uint_, 1),
          builder_->makeUintConstant(16)));
}

spv::Id SpirvShaderTranslator::UnpackFloat16x2ExtendedRange(
    spv::Id packed_uint) {
  // Inverse of PackFloat16x2ExtendedRange. Exponent 31 lanes are large finite
  // values, not Inf/NaN - decrement their exponent by 1 into the standard
  // range, unpack, then double to compensate.
  spv::Id const_0x7C00 = builder_->makeUintConstant(0x7C00);
  spv::Id lower_overflow =
      builder_->createBinOp(spv::OpIEqual, type_bool_,
                            builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                                  packed_uint, const_0x7C00),
                            const_0x7C00);
  spv::Id upper_overflow = builder_->createBinOp(
      spv::OpIEqual, type_bool_,
      builder_->createBinOp(
          spv::OpBitwiseAnd, type_uint_,
          builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                                packed_uint, builder_->makeUintConstant(16)),
          const_0x7C00),
      const_0x7C00);
  spv::Id standard =
      builder_->createUnaryBuiltinCall(type_float2_, ext_inst_glsl_std_450_,
                                       GLSLstd450UnpackHalf2x16, packed_uint);
  // Decrement the exponent only in overflowed lanes (0x0400 in the low lane,
  // 0x04000000 in the high one) so the subtraction never borrows across lanes.
  spv::Id sub_lower =
      builder_->createTriOp(spv::OpSelect, type_uint_, lower_overflow,
                            builder_->makeUintConstant(0x0400), const_uint_0_);
  spv::Id sub_upper = builder_->createTriOp(
      spv::OpSelect, type_uint_, upper_overflow,
      builder_->makeUintConstant(0x04000000), const_uint_0_);
  spv::Id reduced =
      builder_->createBinOp(spv::OpISub, type_uint_, packed_uint,
                            builder_->createBinOp(spv::OpBitwiseOr, type_uint_,
                                                  sub_lower, sub_upper));
  spv::Id reduced_unpacked = builder_->createUnaryBuiltinCall(
      type_float2_, ext_inst_glsl_std_450_, GLSLstd450UnpackHalf2x16, reduced);
  id_vector_temp_.clear();
  id_vector_temp_.resize(2, builder_->makeFloatConstant(2.0f));
  spv::Id extended = builder_->createBinOp(
      spv::OpFMul, type_float2_, reduced_unpacked,
      builder_->makeCompositeConstant(type_float2_, id_vector_temp_));
  spv::Id result_x = builder_->createTriOp(
      spv::OpSelect, type_float_, lower_overflow,
      builder_->createCompositeExtract(extended, type_float_, 0),
      builder_->createCompositeExtract(standard, type_float_, 0));
  spv::Id result_y = builder_->createTriOp(
      spv::OpSelect, type_float_, upper_overflow,
      builder_->createCompositeExtract(extended, type_float_, 1),
      builder_->createCompositeExtract(standard, type_float_, 1));
  id_vector_temp_.clear();
  id_vector_temp_.push_back(result_x);
  id_vector_temp_.push_back(result_y);
  return builder_->createCompositeConstruct(type_float2_, id_vector_temp_);
}

spv::Id SpirvShaderTranslator::FloatToUnorm(spv::Id value, uint32_t bits) {
  spv::Id float_type = builder_->getTypeId(value);
  uint32_t component_count =
      uint32_t(builder_->getNumTypeConstituents(float_type));
  spv::Id uint_type = type_uint_vectors_[component_count - 1];
  spv::Id bool_type = type_bool_vectors_[component_count - 1];
  spv::Id float_0 = const_float_vectors_0_[component_count - 1];
  spv::Id float_1 = const_float_vectors_1_[component_count - 1];

  spv::Id negative = builder_->createBinOp(
      spv::OpINotEqual, bool_type,
      builder_->createBinOp(
          spv::OpShiftRightLogical, uint_type,
          builder_->createUnaryOp(spv::OpBitcast, uint_type, value),
          builder_->smearUintConstant(31, uint_type)),
      builder_->smearUintConstant(0, uint_type));
  value = builder_->createTriOp(
      spv::OpSelect, float_type,
      builder_->createUnaryOp(spv::OpIsNan, bool_type, value),
      builder_->createTriOp(spv::OpSelect, float_type, negative, float_0,
                            float_1),
      value);
  // x * 2^23 is exact, so the conversion truncates to 23 fraction bits.
  spv::Id truncated = builder_->createUnaryOp(
      spv::OpConvertFToU, uint_type,
      builder_->createNoContractionBinOp(
          component_count == 1 ? spv::OpFMul : spv::OpVectorTimesScalar,
          float_type,
          builder_->createTriBuiltinCall(float_type, ext_inst_glsl_std_450_,
                                         GLSLstd450FClamp, value, float_0,
                                         float_1),
          builder_->makeFloatConstant(8388608.0f)));
  // floor(t * max / 2^23 + 1/2) without a 64-bit product, t split at bit 12.
  spv::Id max_value =
      builder_->smearUintConstant((UINT32_C(1) << bits) - 1, uint_type);
  spv::Id high = builder_->createBinOp(
      spv::OpIMul, uint_type,
      builder_->createBinOp(spv::OpShiftRightLogical, uint_type, truncated,
                            builder_->smearUintConstant(12, uint_type)),
      max_value);
  spv::Id low = builder_->createBinOp(
      spv::OpShiftRightLogical, uint_type,
      builder_->createBinOp(
          spv::OpIAdd, uint_type,
          builder_->createBinOp(
              spv::OpIMul, uint_type,
              builder_->createBinOp(
                  spv::OpBitwiseAnd, uint_type, truncated,
                  builder_->smearUintConstant(0xFFF, uint_type)),
              max_value),
          builder_->smearUintConstant(UINT32_C(1) << 22, uint_type)),
      builder_->smearUintConstant(12, uint_type));
  return builder_->createBinOp(
      spv::OpShiftRightLogical, uint_type,
      builder_->createBinOp(spv::OpIAdd, uint_type, high, low),
      builder_->smearUintConstant(11, uint_type));
}

spv::Id SpirvShaderTranslator::RoundTo7e3(spv::Id value, bool truncate) {
  // The denormals below 0.25 are steps of 2^-9, above the mantissa has 7 bits.
  spv::Id denormal = builder_->createNoContractionBinOp(
      spv::OpVectorTimesScalar, type_float3_, value,
      builder_->makeFloatConstant(512.0f));
  denormal = builder_->createNoContractionBinOp(
      spv::OpVectorTimesScalar, type_float3_,
      truncate
          ? builder_->createUnaryBuiltinCall(
                type_float3_, ext_inst_glsl_std_450_, GLSLstd450Floor, denormal)
          : RoundHalfUp(*builder_, denormal, ext_inst_glsl_std_450_),
      builder_->makeFloatConstant(1.0f / 512.0f));
  spv::Id normal = builder_->createUnaryOp(spv::OpBitcast, type_uint3_, value);
  if (!truncate) {
    normal =
        builder_->createBinOp(spv::OpIAdd, type_uint3_, normal,
                              builder_->smearUintConstant(0x8000, type_uint3_));
  }
  normal = builder_->createUnaryOp(
      spv::OpBitcast, type_float3_,
      builder_->createBinOp(
          spv::OpBitwiseAnd, type_uint3_, normal,
          builder_->smearUintConstant(0xFFFF0000, type_uint3_)));
  return builder_->createTriOp(
      spv::OpSelect, type_float3_,
      builder_->createBinOp(spv::OpFOrdLessThan, type_bool3_, value,
                            builder_->smearFloatConstant(0.25f, type_float3_)),
      denormal, normal);
}

spv::Id SpirvShaderTranslator::Blend7e3WithFramebufferFetch(
    uint32_t color_target_index, spv::Id source) {
  // RB_BLENDCONTROL, constant per pipeline.
  id_vector_temp_.clear();
  id_vector_temp_.push_back(const_int_0_);
  id_vector_temp_.push_back(
      builder_->makeIntConstant(int32_t(color_target_index)));
  spv::Id blend_control = builder_->createLoad(
      builder_->createAccessChain(spv::StorageClassUniform,
                                  uniform_blend_control_, id_vector_temp_),
      spv::NoPrecision);
  // The blend constant.
  id_vector_temp_.clear();
  id_vector_temp_.push_back(
      builder_->makeIntConstant(kSystemConstantEdramBlendConstant));
  spv::Id constant = builder_->createLoad(
      builder_->createAccessChain(spv::StorageClassUniform,
                                  uniform_system_constants_, id_vector_temp_),
      spv::NoPrecision);

  id_vector_temp_.clear();
  id_vector_temp_.push_back(builder_->createLoad(
      input_fragment_data_7e3_[color_target_index], spv::NoPrecision));
  id_vector_temp_.push_back(builder_->makeCompositeConstant(
      type_int2_, std::vector<spv::Id>(2, const_int_0_)));
  spv::Id dest =
      builder_->createOp(spv::OpImageRead, type_float4_, id_vector_temp_);

  uint_vector_temp_.clear();
  uint_vector_temp_.push_back(0);
  uint_vector_temp_.push_back(1);
  uint_vector_temp_.push_back(2);
  std::vector<unsigned int> rgb_swizzle = uint_vector_temp_;
  spv::Id source_rgb = builder_->createRvalueSwizzle(
      spv::NoPrecision, type_float3_, source, rgb_swizzle);
  spv::Id source_alpha =
      builder_->createCompositeExtract(source, type_float_, 3);
  spv::Id dest_rgb = builder_->createRvalueSwizzle(
      spv::NoPrecision, type_float3_, dest, rgb_swizzle);
  spv::Id constant_rgb = builder_->createRvalueSwizzle(
      spv::NoPrecision, type_float3_, constant, rgb_swizzle);
  spv::Id constant_alpha =
      builder_->createCompositeExtract(constant, type_float_, 3);
  // The destination alpha enters as its 2-bit value.
  spv::Id dest_alpha = builder_->createNoContractionBinOp(
      spv::OpFMul, type_float_,
      builder_->createUnaryBuiltinCall(
          type_float_, ext_inst_glsl_std_450_, GLSLstd450RoundEven,
          builder_->createTriBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450NClamp,
              builder_->createNoContractionBinOp(
                  spv::OpFMul, type_float_,
                  builder_->createCompositeExtract(dest, type_float_, 3),
                  builder_->makeFloatConstant(3.0f)),
              const_float_0_, builder_->makeFloatConstant(3.0f))),
      builder_->makeFloatConstant(1.0f / 3.0f));
  // The alpha blending takes the constant alpha rounded to 10 bits.
  spv::Id constant_alpha_10 = builder_->createNoContractionBinOp(
      spv::OpFMul, type_float_,
      builder_->createUnaryBuiltinCall(
          type_float_, ext_inst_glsl_std_450_, GLSLstd450RoundEven,
          builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_, constant_alpha,
              builder_->makeFloatConstant(1023.0f))),
      builder_->makeFloatConstant(1.0f / 1023.0f));

  auto field = [this, blend_control](uint32_t offset, uint32_t bits) {
    return builder_->createTriOp(
        spv::OpBitFieldUExtract, type_uint_, blend_control,
        builder_->makeUintConstant(offset), builder_->makeUintConstant(bits));
  };
  auto equals = [this](spv::Id value, uint32_t constant) {
    return builder_->createBinOp(spv::OpIEqual, type_bool_, value,
                                 builder_->makeUintConstant(constant));
  };
  auto select = [this](spv::Id condition, spv::Id type, spv::Id if_true,
                       spv::Id if_false) {
    if (type == type_float3_) {
      condition =
          builder_->smearScalar(spv::NoPrecision, condition, type_bool3_);
    }
    return builder_->createTriOp(spv::OpSelect, type, condition, if_true,
                                 if_false);
  };
  auto splat = [this](spv::Id type, spv::Id scalar) {
    return type == type_float3_
               ? builder_->smearScalar(spv::NoPrecision, scalar, type_float3_)
               : scalar;
  };

  // A side of the blend equation. The alpha takes the alpha equivalents of the
  // color factors and 1 for kSrcAlphaSaturate. A zero factor leaves out
  // infinity and NaN.
  auto blend_term = [&](spv::Id value, spv::Id factor_code, bool alpha) {
    spv::Id type = alpha ? type_float_ : type_float3_;
    spv::Id one = alpha ? const_float_1_ : const_float3_1_;
    spv::Id pair =
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint_, factor_code,
                              builder_->makeUintConstant(1));
    spv::Id factor = splat(type, alpha ? constant_alpha_10 : constant_alpha);
    factor =
        select(equals(pair, uint32_t(xenos::BlendFactor::kConstantColor) >> 1),
               type, alpha ? constant_alpha_10 : constant_rgb, factor);
    factor = select(equals(pair, uint32_t(xenos::BlendFactor::kDstAlpha) >> 1),
                    type, splat(type, dest_alpha), factor);
    factor = select(equals(pair, uint32_t(xenos::BlendFactor::kDstColor) >> 1),
                    type, alpha ? dest_alpha : dest_rgb, factor);
    factor = select(equals(pair, uint32_t(xenos::BlendFactor::kSrcAlpha) >> 1),
                    type, splat(type, source_alpha), factor);
    factor = select(equals(pair, uint32_t(xenos::BlendFactor::kSrcColor) >> 1),
                    type, alpha ? source_alpha : source_rgb, factor);
    factor = select(
        builder_->createBinOp(
            spv::OpINotEqual, type_bool_,
            builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, factor_code,
                                  builder_->makeUintConstant(1)),
            const_uint_0_),
        type,
        builder_->createNoContractionBinOp(spv::OpFSub, type, one, factor),
        factor);
    factor = select(
        equals(factor_code, uint32_t(xenos::BlendFactor::kSrcAlphaSaturate)),
        type,
        alpha ? const_float_1_
              : splat(type, builder_->createBinBuiltinCall(
                                type_float_, ext_inst_glsl_std_450_,
                                GLSLstd450FMin, source_alpha,
                                builder_->createNoContractionBinOp(
                                    spv::OpFSub, type_float_, const_float_1_,
                                    dest_alpha))),
        factor);
    spv::Id term = select(
        builder_->createBinOp(
            spv::OpULessThan, type_bool_,
            builder_->createBinOp(spv::OpISub, type_uint_, factor_code,
                                  builder_->makeUintConstant(
                                      uint32_t(xenos::BlendFactor::kSrcColor))),
            builder_->makeUintConstant(
                uint32_t(xenos::BlendFactor::kSrcAlphaSaturate) -
                uint32_t(xenos::BlendFactor::kSrcColor) + 1)),
        type,
        builder_->createNoContractionBinOp(spv::OpFMul, type, value, factor),
        alpha ? const_float_0_ : const_float3_0_);
    return select(equals(factor_code, uint32_t(xenos::BlendFactor::kOne)), type,
                  value, term);
  };
  // MIN and MAX take the factors too.
  auto blend = [&](spv::Id source_value, spv::Id dest_value, uint32_t shift,
                   bool alpha) {
    spv::Id type = alpha ? type_float_ : type_float3_;
    spv::Id source_term = blend_term(source_value, field(shift, 5), alpha);
    spv::Id dest_term = blend_term(dest_value, field(shift + 8, 5), alpha);
    spv::Id equation = field(shift + 5, 3);
    spv::Id result = builder_->createNoContractionBinOp(spv::OpFAdd, type,
                                                        source_term, dest_term);
    result = select(
        equals(equation, uint32_t(xenos::BlendOp::kMax)), type,
        builder_->createBinBuiltinCall(type, ext_inst_glsl_std_450_,
                                       GLSLstd450FMax, source_term, dest_term),
        result);
    result = select(
        equals(equation, uint32_t(xenos::BlendOp::kMin)), type,
        builder_->createBinBuiltinCall(type, ext_inst_glsl_std_450_,
                                       GLSLstd450FMin, source_term, dest_term),
        result);
    result =
        select(equals(equation, uint32_t(xenos::BlendOp::kRevSubtract)), type,
               builder_->createNoContractionBinOp(spv::OpFSub, type, dest_term,
                                                  source_term),
               result);
    return select(equals(equation, uint32_t(xenos::BlendOp::kSubtract)), type,
                  builder_->createNoContractionBinOp(spv::OpFSub, type,
                                                     source_term, dest_term),
                  result);
  };

  spv::Id rgb = blend(source_rgb, dest_rgb, 0, false);
  // The alpha result truncated to 10 bits, then the upper 2 bits of it plus 1.
  spv::Id alpha_10 = builder_->createUnaryBuiltinCall(
      type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
      builder_->createNoContractionBinOp(
          spv::OpFMul, type_float_,
          builder_->createTriBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450NClamp,
              blend(source_alpha, dest_alpha, 16, true), const_float_0_,
              const_float_1_),
          builder_->makeFloatConstant(1023.0f)));
  spv::Id alpha_2 = builder_->createBinBuiltinCall(
      type_float_, ext_inst_glsl_std_450_, GLSLstd450FMin,
      builder_->createUnaryBuiltinCall(
          type_float_, ext_inst_glsl_std_450_, GLSLstd450Floor,
          builder_->createNoContractionBinOp(
              spv::OpFMul, type_float_,
              builder_->createNoContractionBinOp(spv::OpFAdd, type_float_,
                                                 alpha_10, const_float_1_),
              builder_->makeFloatConstant(1.0f / 256.0f))),
      builder_->makeFloatConstant(3.0f));
  id_vector_temp_.clear();
  for (unsigned int i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(
        builder_->createCompositeExtract(rgb, type_float_, i));
  }
  id_vector_temp_.push_back(builder_->createNoContractionBinOp(
      spv::OpFMul, type_float_, alpha_2,
      builder_->makeFloatConstant(1.0f / 3.0f)));
  return builder_->createCompositeConstruct(type_float4_, id_vector_temp_);
}

void SpirvShaderTranslator::AlphaToMaskSample(
    bool initialize, uint32_t sample_index, float threshold_base,
    spv::Id threshold_offset, float threshold_offset_scale, spv::Id alpha,
    spv::Id& coverage_out) {
  // Calculates threshold and tests alpha against it.
  // threshold = threshold_base + threshold_offset * (-threshold_offset_scale)

  spv::Id const_threshold_offset_scale =
      builder_->makeFloatConstant(-threshold_offset_scale);
  spv::Id threshold = builder_->createNoContractionBinOp(
      spv::OpFMul, type_float_, threshold_offset, const_threshold_offset_scale);

  spv::Id const_threshold_base = builder_->makeFloatConstant(threshold_base);
  threshold = builder_->createNoContractionBinOp(
      spv::OpFAdd, type_float_, const_threshold_base, threshold);

  // Test: alpha >= threshold
  // Using OpFOrdGreaterThanEqual for proper NaN handling (NaN results in false)
  spv::Id sample_passes = builder_->createBinOp(spv::OpFOrdGreaterThanEqual,
                                                type_bool_, alpha, threshold);

  // Start with zero coverage, set bits for passed samples.
  if (initialize) {
    coverage_out = builder_->makeUintConstant(0u);
  }

  // If sample passes, set its bit in coverage mask.
  // Create a mask with the sample bit set: (1 << sample_index)
  spv::Id sample_bit = builder_->makeUintConstant(1u << sample_index);

  // coverage = select(sample_passes, coverage | sample_bit, coverage)
  spv::Id coverage_set = builder_->createBinOp(spv::OpBitwiseOr, type_uint_,
                                               coverage_out, sample_bit);
  coverage_out = builder_->createTriOp(spv::OpSelect, type_uint_, sample_passes,
                                       coverage_set, coverage_out);
}

spv::Id SpirvShaderTranslator::AlphaToMaskThresholdOffset(
    spv::Id alpha_to_mask_constant) {
  // The 2-bit offset at index (x & 1) | ((y & 1) << 1) of the guest pixel.
  spv::Id frag_coord =
      builder_->createLoad(input_fragment_coordinates_, spv::NoPrecision);
  const uint32_t resolution_scale[2] = {GetCurrentDrawResolutionScaleX(),
                                        GetCurrentDrawResolutionScaleY()};
  spv::Id const_uint_1 = builder_->makeUintConstant(1);
  spv::Id quad_bits[2];
  for (uint32_t i = 0; i < 2; ++i) {
    spv::Id pixel = builder_->createUnaryOp(
        spv::OpConvertFToU, type_uint_,
        builder_->createCompositeExtract(frag_coord, type_float_, i));
    if (resolution_scale[i] > 1) {
      spv::Id const_scale = builder_->makeUintConstant(resolution_scale[i]);
      pixel =
          builder_->createBinOp(spv::OpUDiv, type_uint_, pixel, const_scale);
    }
    quad_bits[i] = builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, pixel,
                                         const_uint_1);
  }
  spv::Id y_bit_shifted = builder_->createBinOp(
      spv::OpShiftLeftLogical, type_uint_, quad_bits[1], const_uint_1);
  spv::Id offset_index = builder_->createBinOp(spv::OpBitwiseOr, type_uint_,
                                               quad_bits[0], y_bit_shifted);
  spv::Id bit_position = builder_->createBinOp(
      spv::OpShiftLeftLogical, type_uint_, offset_index, const_uint_1);
  spv::Id offset_shifted =
      builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                            alpha_to_mask_constant, bit_position);
  spv::Id threshold_offset_uint =
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, offset_shifted,
                            builder_->makeUintConstant(0b11));
  return builder_->createUnaryOp(spv::OpConvertUToF, type_float_,
                                 threshold_offset_uint);
}

void SpirvShaderTranslator::AlphaToMask() {
  // Depth-only shaders don't have the gl_SampleMask output.
  if (output_fragment_sample_mask_ == spv::NoResult) {
    return;
  }

  // Initialize OMask to full coverage (in case alpha to mask is disabled).
  // gl_SampleMask is an array, so we need to access element [0].
  id_vector_temp_.clear();
  id_vector_temp_.push_back(builder_->makeIntConstant(0));
  spv::Id sample_mask_element = builder_->createAccessChain(
      spv::StorageClassOutput, output_fragment_sample_mask_, id_vector_temp_);
  spv::Id full_coverage = builder_->makeIntConstant(-1);  // All bits set
  builder_->createStore(full_coverage, sample_mask_element);

  // Load alpha_to_mask constant and check if enabled.
  id_vector_temp_.clear();
  id_vector_temp_.push_back(
      builder_->makeIntConstant(kSystemConstantAlphaToMask));
  spv::Id alpha_to_mask_constant = builder_->createLoad(
      builder_->createAccessChain(spv::StorageClassUniform,
                                  uniform_system_constants_, id_vector_temp_),
      spv::NoPrecision);

  spv::Id alpha_to_mask_enabled = builder_->createBinOp(
      spv::OpINotEqual, type_bool_, alpha_to_mask_constant,
      builder_->makeUintConstant(0));

  spv::Block& block_alpha_to_mask_enabled = builder_->makeNewBlock();
  spv::Block& block_alpha_to_mask_merge = builder_->makeNewBlock();

  builder_->createSelectionMerge(&block_alpha_to_mask_merge,
                                 spv::SelectionControlDontFlattenMask);
  builder_->createConditionalBranch(alpha_to_mask_enabled,
                                    &block_alpha_to_mask_enabled,
                                    &block_alpha_to_mask_merge);

  builder_->setBuildPoint(&block_alpha_to_mask_enabled);

  spv::Id threshold_offset = AlphaToMaskThresholdOffset(alpha_to_mask_constant);

  // Load alpha from RT0.w (oC0.w) once for all samples (optimization)
  id_vector_temp_.clear();
  id_vector_temp_.push_back(builder_->makeIntConstant(3));  // W component
  spv::Id alpha = builder_->createLoad(
      builder_->createAccessChain(spv::StorageClassFunction,
                                  output_or_var_fragment_data_[0],
                                  id_vector_temp_),
      spv::NoPrecision);

  // Load MSAA sample count to determine which mode to use.
  // 0 = 1x, 1 = 2x, 2 = 4x
  spv::Id msaa_samples = LoadMsaaSamplesFromFlags();

  // Check if MSAA is enabled (msaa_samples != 0)
  spv::Id msaa_enabled =
      builder_->createBinOp(spv::OpINotEqual, type_bool_, msaa_samples,
                            builder_->makeUintConstant(0));

  spv::Block& block_msaa_head = builder_->makeNewBlock();
  spv::Block& block_msaa_enabled = builder_->makeNewBlock();
  spv::Block& block_msaa_disabled = builder_->makeNewBlock();
  spv::Block& block_msaa_merge = builder_->makeNewBlock();

  builder_->createSelectionMerge(&block_msaa_merge,
                                 spv::SelectionControlDontFlattenMask);
  builder_->createConditionalBranch(msaa_enabled, &block_msaa_enabled,
                                    &block_msaa_disabled);

  // MSAA enabled - check if 4x or 2x
  builder_->setBuildPoint(&block_msaa_enabled);

  // msaa_samples: 1 = 2x, 2 = 4x
  spv::Id is_4x_msaa = builder_->createBinOp(
      spv::OpIEqual, type_bool_, msaa_samples, builder_->makeUintConstant(2));

  spv::Block& block_4x_msaa = builder_->makeNewBlock();
  spv::Block& block_2x_msaa = builder_->makeNewBlock();
  spv::Block& block_msaa_mode_merge = builder_->makeNewBlock();

  builder_->createSelectionMerge(&block_msaa_mode_merge,
                                 spv::SelectionControlDontFlattenMask);
  builder_->createConditionalBranch(is_4x_msaa, &block_4x_msaa, &block_2x_msaa);

  // 4x MSAA
  builder_->setBuildPoint(&block_4x_msaa);
  spv::Id coverage_4x = spv::NoResult;
  AlphaToMaskSample(true, 0, 0.25f, threshold_offset, 1.0f / 16.0f, alpha,
                    coverage_4x);
  AlphaToMaskSample(false, 1, 0.5f, threshold_offset, 1.0f / 16.0f, alpha,
                    coverage_4x);
  AlphaToMaskSample(false, 2, 0.75f, threshold_offset, 1.0f / 16.0f, alpha,
                    coverage_4x);
  AlphaToMaskSample(false, 3, 1.0f, threshold_offset, 1.0f / 16.0f, alpha,
                    coverage_4x);
  builder_->createBranch(&block_msaa_mode_merge);

  // 2x MSAA
  builder_->setBuildPoint(&block_2x_msaa);
  spv::Id coverage_2x = spv::NoResult;
  // The sample mapping depends on whether native 2x MSAA is supported:
  // - Native 2x: host samples 1, 0 (reversed from guest order)
  // - 2x as 4x: host samples 0, 3
  // This epilogue only runs when there is a color attachment (sample mask
  // output), so the native 2x decision must use the with-attachments
  // capability, matching the host pipeline's native-vs-emulated 2x choice.
  if (native_2x_msaa_with_attachments_) {
    // Native 2x: D3D10.1+ standard - top is 1, bottom is 0.
    AlphaToMaskSample(true, 1, 0.5f, threshold_offset, 1.0f / 8.0f, alpha,
                      coverage_2x);
    AlphaToMaskSample(false, 0, 1.0f, threshold_offset, 1.0f / 8.0f, alpha,
                      coverage_2x);
  } else {
    // 2x as 4x: Use samples 0 and 3.
    AlphaToMaskSample(true, 0, 0.5f, threshold_offset, 1.0f / 8.0f, alpha,
                      coverage_2x);
    AlphaToMaskSample(false, 3, 1.0f, threshold_offset, 1.0f / 8.0f, alpha,
                      coverage_2x);
  }
  builder_->createBranch(&block_msaa_mode_merge);

  builder_->setBuildPoint(&block_msaa_mode_merge);
  // Merge coverage from 4x and 2x MSAA paths using PHI.
  id_vector_temp_.clear();
  id_vector_temp_.reserve(2 * 2);
  id_vector_temp_.push_back(coverage_4x);
  id_vector_temp_.push_back(block_4x_msaa.getId());
  id_vector_temp_.push_back(coverage_2x);
  id_vector_temp_.push_back(block_2x_msaa.getId());
  spv::Id coverage_msaa_enabled =
      builder_->createOp(spv::OpPhi, type_uint_, id_vector_temp_);
  builder_->createBranch(&block_msaa_merge);

  // MSAA disabled - single sample
  builder_->setBuildPoint(&block_msaa_disabled);
  spv::Id coverage_1x = spv::NoResult;
  AlphaToMaskSample(true, 0, 1.0f, threshold_offset, 1.0f / 4.0f, alpha,
                    coverage_1x);
  builder_->createBranch(&block_msaa_merge);

  builder_->setBuildPoint(&block_msaa_merge);
  // Merge coverage from MSAA enabled and disabled paths using PHI.
  id_vector_temp_.clear();
  id_vector_temp_.reserve(2 * 2);
  id_vector_temp_.push_back(coverage_msaa_enabled);
  id_vector_temp_.push_back(block_msaa_mode_merge.getId());
  id_vector_temp_.push_back(coverage_1x);
  id_vector_temp_.push_back(block_msaa_disabled.getId());
  spv::Id coverage_final =
      builder_->createOp(spv::OpPhi, type_uint_, id_vector_temp_);

  // Write coverage to gl_SampleMask[0] and discard if zero.
  id_vector_temp_.clear();
  id_vector_temp_.push_back(builder_->makeIntConstant(0));
  sample_mask_element = builder_->createAccessChain(
      spv::StorageClassOutput, output_fragment_sample_mask_, id_vector_temp_);
  spv::Id coverage_int =
      builder_->createUnaryOp(spv::OpBitcast, type_int_, coverage_final);
  builder_->createStore(coverage_int, sample_mask_element);

  // Discard fragment if coverage is zero.
  spv::Id coverage_zero = builder_->createBinOp(
      spv::OpIEqual, type_bool_, coverage_final, builder_->makeUintConstant(0));
  SpirvBuilder::IfBuilder coverage_discard_if(
      coverage_zero, spv::SelectionControlDontFlattenMask, *builder_);
  builder_->createNoResultOp(spv::OpKill);
  // OpKill terminates the block, so makeEndIf with false to not branch.
  coverage_discard_if.makeEndIf(false);

  builder_->createBranch(&block_alpha_to_mask_merge);
  builder_->setBuildPoint(&block_alpha_to_mask_merge);

  if (var_main_zpd_coverage_ != spv::NoResult) {
    // Samples dropped by alpha-to-coverage never reach the depth/stencil test,
    // so they shouldn't be included in the ZPD Total counter either.
    id_vector_temp_.clear();
    id_vector_temp_.push_back(const_int_0_);
    spv::Id sample_mask_element = builder_->createAccessChain(
        spv::StorageClassOutput, output_fragment_sample_mask_, id_vector_temp_);
    spv::Id alpha_to_coverage_mask = builder_->createUnaryOp(
        spv::OpBitcast, type_uint_,
        builder_->createLoad(sample_mask_element, spv::NoPrecision));
    builder_->createStore(
        builder_->createBinOp(
            spv::OpBitwiseAnd, type_uint_,
            builder_->createLoad(var_main_zpd_coverage_, spv::NoPrecision),
            alpha_to_coverage_mask),
        var_main_zpd_coverage_);
  }
}

}  // namespace gpu
}  // namespace xe
