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
#include "xenia/gpu/xenos_zpd_report.h"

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

  // Baked into the FSI shader through the modification. Every loop bounded by
  // it below is on the FSI path.
  uint32_t fsi_sample_count =
      edram_fragment_shader_interlock_ ? FSI_GetSampleCount() : 0;

  if (edram_fragment_shader_interlock_ && !FSI_IsDepthStencilEarly()) {
    // Load the sample mask, which may be modified later by killing from
    // different sources.
    FSI_LoadSampleMask();
  }

  bool fsi_pixel_potentially_killed = false;

  if (current_shader().kills_pixels()) {
    if (edram_fragment_shader_interlock_) {
      fsi_pixel_potentially_killed = true;
      if (!features_.demote_to_helper_invocation) {
        assert_true(var_main_kill_pixel_ != spv::NoResult);
        main_fsi_sample_mask_ = builder_->createTriOp(
            spv::OpSelect, type_uint_,
            builder_->createLoad(var_main_kill_pixel_, spv::NoPrecision),
            const_uint_0_, main_fsi_sample_mask_);
      }
    } else {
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
  }

  uint32_t color_targets_written = current_shader().writes_color_targets();

  if ((color_targets_written & 0b1) && !IsExecutionModeEarlyFragmentTests()) {
    spv::Id fsi_sample_mask_in_rt_0_alpha_tests = spv::NoResult;
    spv::Block* block_rt_0_alpha_tests_rt_written_head = nullptr;
    spv::Block* block_rt_0_alpha_tests_rt_written_merge = nullptr;
    builder_->makeNewBlock();
    if (var_main_fsi_color_written_ != spv::NoResult) {
      // Skip the alpha test and alpha to coverage if the render target 0 is not
      // written to dynamically. This check is used by both FSI and FBO paths.
      if (edram_fragment_shader_interlock_) {
        fsi_sample_mask_in_rt_0_alpha_tests = main_fsi_sample_mask_;
      }
      spv::Id rt_0_written = builder_->createBinOp(
          spv::OpINotEqual, type_bool_,
          builder_->createBinOp(
              spv::OpBitwiseAnd, type_uint_,
              builder_->createLoad(var_main_fsi_color_written_,
                                   spv::NoPrecision),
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
      if (edram_fragment_shader_interlock_ &&
          !features_.demote_to_helper_invocation) {
        fsi_pixel_potentially_killed = true;
        fsi_sample_mask_in_rt_0_alpha_tests = builder_->createTriOp(
            spv::OpSelect, type_uint_, alpha_test_result,
            fsi_sample_mask_in_rt_0_alpha_tests, const_uint_0_);
      } else {
        SpirvBuilder::IfBuilder alpha_test_kill_if(
            builder_->createUnaryOp(spv::OpLogicalNot, type_bool_,
                                    alpha_test_result),
            spv::SelectionControlDontFlattenMask, *builder_);
        bool branch_to_alpha_test_kill_merge = true;
        if (edram_fragment_shader_interlock_) {
          assert_true(features_.demote_to_helper_invocation);
          fsi_pixel_potentially_killed = true;
          // TODO(Triang3l): Promoted to SPIR-V 1.6 - don't add the extension
          // there.
          builder_->addExtension("SPV_EXT_demote_to_helper_invocation");
          builder_->addCapability(spv::CapabilityDemoteToHelperInvocationEXT);
          builder_->createNoResultOp(spv::OpDemoteToHelperInvocationEXT);
        } else {
          // TODO(Triang3l): Use OpTerminateInvocation when SPIR-V 1.6 is
          // targeted.
          builder_->createNoResultOp(spv::OpKill);
          // OpKill terminates the block.
          branch_to_alpha_test_kill_merge = false;
        }
        alpha_test_kill_if.makeEndIf(branch_to_alpha_test_kill_merge);
      }
    }
    if_alpha_test_function_is_non_always.makeEndIf();

    // Alpha to coverage.
    FSI_AlphaToMask();

    if (block_rt_0_alpha_tests_rt_written_merge) {
      // Close the render target 0 written check (used by both FSI and FBO).
      builder_->createBranch(block_rt_0_alpha_tests_rt_written_merge);
      spv::Block& block_rt_0_alpha_tests_rt_written_end =
          *builder_->getBuildPoint();
      builder_->setBuildPoint(block_rt_0_alpha_tests_rt_written_merge);
      if (edram_fragment_shader_interlock_ &&
          !features_.demote_to_helper_invocation) {
        // The tests might have modified the sample mask via
        // fsi_sample_mask_in_rt_0_alpha_tests.
        id_vector_temp_.clear();
        id_vector_temp_.push_back(fsi_sample_mask_in_rt_0_alpha_tests);
        id_vector_temp_.push_back(
            block_rt_0_alpha_tests_rt_written_end.getId());
        id_vector_temp_.push_back(main_fsi_sample_mask_);
        id_vector_temp_.push_back(
            block_rt_0_alpha_tests_rt_written_head->getId());
        main_fsi_sample_mask_ =
            builder_->createOp(spv::OpPhi, type_uint_, id_vector_temp_);
      } else if (edram_fragment_shader_interlock_) {
        // Demote path: the alpha test demotes instead of touching the mask, but
        // alpha to coverage still modified main_fsi_sample_mask_ inside the
        // written branch. Merge in the pre-branch mask
        // (fsi_sample_mask_in_rt_0_alpha_tests) on the not-written edge so the
        // value dominates the merge. Otherwise it is undefined there (invalid
        // SPIR-V dominance and garbage coverage).
        id_vector_temp_.clear();
        id_vector_temp_.push_back(main_fsi_sample_mask_);
        id_vector_temp_.push_back(
            block_rt_0_alpha_tests_rt_written_end.getId());
        id_vector_temp_.push_back(fsi_sample_mask_in_rt_0_alpha_tests);
        id_vector_temp_.push_back(
            block_rt_0_alpha_tests_rt_written_head->getId());
        main_fsi_sample_mask_ =
            builder_->createOp(spv::OpPhi, type_uint_, id_vector_temp_);
      }
    }
  }

  if (IsZpdTotal()) {
    FBO_AddMSAASamplesToZPDTotal();
  }

  spv::Block* block_fsi_if_after_kill = nullptr;
  spv::Block* block_fsi_if_after_kill_merge = nullptr;

  spv::Block* block_fsi_if_after_depth_stencil = nullptr;
  spv::Block* block_fsi_if_after_depth_stencil_merge = nullptr;

  if (edram_fragment_shader_interlock_) {
    if (!FSI_IsDepthStencilEarly()) {
      FSI_LoadEdramOffsets();
      // Begin the critical section before the kill check, on the outermost
      // control flow level so it's entered exactly once on any control flow
      // path as required by the SPIR-V extension specification.
      builder_->createNoResultOp(spv::OpBeginInvocationInterlockEXT);
    }

    if (fsi_pixel_potentially_killed) {
      if (features_.demote_to_helper_invocation) {
        // Don't do anything related to writing to the EDRAM if the pixel was
        // killed.
        id_vector_temp_.clear();
        // TODO(Triang3l): Use HelperInvocation volatile load on SPIR-V 1.6.
        main_fsi_sample_mask_ = builder_->createTriOp(
            spv::OpSelect, type_uint_,
            builder_->createOp(spv::OpIsHelperInvocationEXT, type_bool_,
                               id_vector_temp_),
            const_uint_0_, main_fsi_sample_mask_);
      }
      // Check the condition before the OpSelectionMerge, which must be the
      // penultimate instruction in a block.
      spv::Id pixel_not_killed = builder_->createBinOp(
          spv::OpINotEqual, type_bool_, main_fsi_sample_mask_, const_uint_0_);
      block_fsi_if_after_kill = &builder_->makeNewBlock();
      block_fsi_if_after_kill_merge = &builder_->makeNewBlock();
      builder_->createSelectionMerge(block_fsi_if_after_kill_merge,
                                     spv::SelectionControlDontFlattenMask);
      builder_->createConditionalBranch(pixel_not_killed,
                                        block_fsi_if_after_kill,
                                        block_fsi_if_after_kill_merge);
      builder_->setBuildPoint(block_fsi_if_after_kill);
    }

    spv::Id color_write_depth_stencil_condition = spv::NoResult;
    if (FSI_IsDepthStencilEarly()) {
      // Perform late depth / stencil writes for samples not discarded.
      for (uint32_t i = 0; i < fsi_sample_count; ++i) {
        spv::Id sample_late_depth_stencil_write_needed = builder_->createBinOp(
            spv::OpINotEqual, type_bool_,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint_, main_fsi_sample_mask_,
                builder_->makeUintConstant(uint32_t(1) << (4 + i))),
            const_uint_0_);
        SpirvBuilder::IfBuilder if_sample_late_depth_stencil_write_needed(
            sample_late_depth_stencil_write_needed,
            spv::SelectionControlDontFlattenMask, *builder_);
        spv::Id depth_stencil_sample_address =
            FSI_AddSampleOffset(main_fsi_address_depth_, i);
        id_vector_temp_.clear();
        // First SSBO structure element.
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(depth_stencil_sample_address);
        builder_->createStore(
            main_fsi_late_write_depth_stencil_[i],
            builder_->createAccessChain(features_.spirv_version >= spv::Spv_1_3
                                            ? spv::StorageClassStorageBuffer
                                            : spv::StorageClassUniform,
                                        buffer_edram_, id_vector_temp_));
        if_sample_late_depth_stencil_write_needed.makeEndIf();
      }
      if (color_targets_written) {
        // Only take the remaining coverage bits, not the late depth / stencil
        // write bits, into account in the check whether anything needs to be
        // done for the color targets.
        color_write_depth_stencil_condition = builder_->createBinOp(
            spv::OpINotEqual, type_bool_,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint_, main_fsi_sample_mask_,
                builder_->makeUintConstant((uint32_t(1) << 4) - 1)),
            const_uint_0_);
      }
    } else {
      // Do the depth / stencil test.
      // The sample mask might have been made narrower than the initially loaded
      // mask by various conditions that discard the whole pixel, as well as by
      // alpha to coverage.
      FSI_DepthStencilTest(fsi_pixel_potentially_killed ||
                           (color_targets_written & 0b1));
      if (color_targets_written) {
        // Only bits 0:3 of main_fsi_sample_mask_ are written by the late
        // depth / stencil test.
        color_write_depth_stencil_condition = builder_->createBinOp(
            spv::OpINotEqual, type_bool_, main_fsi_sample_mask_, const_uint_0_);
      }
    }

    FSI_AddMSAASamplesToZPD(
        true, zpd_full_counters_ && !FSI_IsDepthStencilEarly(), true);

    if (color_write_depth_stencil_condition != spv::NoResult) {
      // Skip all color operations if the pixel has failed the tests entirely.
      block_fsi_if_after_depth_stencil = &builder_->makeNewBlock();
      block_fsi_if_after_depth_stencil_merge = &builder_->makeNewBlock();
      builder_->createSelectionMerge(block_fsi_if_after_depth_stencil_merge,
                                     spv::SelectionControlDontFlattenMask);
      builder_->createConditionalBranch(color_write_depth_stencil_condition,
                                        block_fsi_if_after_depth_stencil,
                                        block_fsi_if_after_depth_stencil_merge);
      builder_->setBuildPoint(block_fsi_if_after_depth_stencil);
    }
  }

  if (color_targets_written) {
    spv::Id fsi_color_targets_written = spv::NoResult;
    spv::Id fsi_const_int_1 = spv::NoResult;
    spv::Id fsi_const_edram_size_dwords = spv::NoResult;
    spv::Id fsi_samples_covered[4] = {};
    if (edram_fragment_shader_interlock_) {
      fsi_color_targets_written =
          builder_->createLoad(var_main_fsi_color_written_, spv::NoPrecision);
      fsi_const_int_1 = builder_->makeIntConstant(1);
      // Apply resolution scaling to EDRAM size.
      fsi_const_edram_size_dwords = builder_->makeUintConstant(
          xenos::kEdramTileWidthSamples * draw_resolution_scale_x_ *
          xenos::kEdramTileHeightSamples * draw_resolution_scale_y_ *
          xenos::kEdramTileCount);
      for (uint32_t i = 0; i < fsi_sample_count; ++i) {
        fsi_samples_covered[i] = builder_->createBinOp(
            spv::OpINotEqual, type_bool_,
            builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                  main_fsi_sample_mask_,
                                  builder_->makeUintConstant(uint32_t(1) << i)),
            const_uint_0_);
      }
    }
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

      if (edram_fragment_shader_interlock_) {
        // Write the color to the target in the EDRAM only it was written on the
        // shader's execution path, according to the Direct3D 9 rules that games
        // rely on.
        spv::Id fsi_color_written = builder_->createBinOp(
            spv::OpINotEqual, type_bool_,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint_, fsi_color_targets_written,
                builder_->makeUintConstant(uint32_t(1) << color_target_index)),
            const_uint_0_);
        // More likely to write to the render target than not.
        SpirvBuilder::IfBuilder if_fsi_color_written(
            fsi_color_written, spv::SelectionControlDontFlattenMask, *builder_,
            2, 1);

        // For accessing uint2 arrays of per-render-target data which are passed
        // as uint4 arrays due to std140 array element alignment.
        spv::Id rt_uint2_index_array =
            builder_->makeIntConstant(color_target_index >> 1);
        spv::Id rt_uint2_index_element[] = {
            builder_->makeIntConstant((color_target_index & 1) << 1),
            builder_->makeIntConstant(((color_target_index & 1) << 1) + 1),
        };

        // Load the mask of the bits of the destination color that should be
        // preserved (in 32-bit halves), which are 0, 0 if the color is fully
        // overwritten, or UINT32_MAX, UINT32_MAX if writing to the target is
        // disabled completely.
        id_vector_temp_.clear();
        id_vector_temp_.push_back(
            builder_->makeIntConstant(kSystemConstantEdramRTKeepMask));
        id_vector_temp_.push_back(rt_uint2_index_array);
        id_vector_temp_.push_back(rt_uint2_index_element[0]);
        spv::Id rt_keep_mask[2];
        rt_keep_mask[0] = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform,
                                        uniform_system_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        id_vector_temp_.back() = rt_uint2_index_element[1];
        rt_keep_mask[1] = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform,
                                        uniform_system_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);

        // Check if writing to the render target is not disabled completely.
        spv::Id const_uint32_max = builder_->makeUintConstant(UINT32_MAX);
        spv::Id rt_write_mask_not_empty = builder_->createBinOp(
            spv::OpLogicalOr, type_bool_,
            builder_->createBinOp(spv::OpINotEqual, type_bool_, rt_keep_mask[0],
                                  const_uint32_max),
            builder_->createBinOp(spv::OpINotEqual, type_bool_, rt_keep_mask[1],
                                  const_uint32_max));
        SpirvBuilder::IfBuilder if_rt_write_mask_not_empty(
            rt_write_mask_not_empty, spv::SelectionControlDontFlattenMask,
            *builder_);

        spv::Id const_int_rt_index =
            builder_->makeIntConstant(color_target_index);

        // Load the information about the render target.

        // Baked into the modification, so the pack and unpack trees collapse
        // to this format's path alone.
        xenos::ColorRenderTargetFormat rt_format =
            FSI_GetRtFormat(color_target_index);
        uint32_t rt_format_flags =
            RenderTargetCache::AddPSIColorFormatFlags(rt_format);
        bool rt_is_64bpp = (rt_format_flags &
                            RenderTargetCache::kPSIColorFormatFlag_64bpp) != 0;
        spv::Id rt_is_64bpp_id = builder_->makeBoolConstant(rt_is_64bpp);

        id_vector_temp_.clear();
        id_vector_temp_.push_back(
            builder_->makeIntConstant(kSystemConstantEdramRTBaseDwordsScaled));
        id_vector_temp_.push_back(const_int_rt_index);
        // EDRAM addresses are wrapped on the Xenos (modulo the EDRAM size).
        spv::Id rt_sample_0_address = builder_->createUnaryOp(
            spv::OpBitcast, type_int_,
            builder_->createBinOp(
                spv::OpUMod, type_uint_,
                builder_->createBinOp(
                    spv::OpIAdd, type_uint_,
                    builder_->createLoad(
                        builder_->createAccessChain(spv::StorageClassUniform,
                                                    uniform_system_constants_,
                                                    id_vector_temp_),
                        spv::NoPrecision),
                    builder_->createTriOp(
                        spv::OpSelect, type_uint_, rt_is_64bpp_id,
                        main_fsi_offset_64bpp_, main_fsi_offset_32bpp_)),
                fsi_const_edram_size_dwords));

        // The overwrite path is emitted on its own when nothing blends, and
        // as the else branch otherwise.
        auto emit_overwrite_path = [&]() {
          {
            // Non-blending paths.

            // Pack the new color for all samples.
            std::array<spv::Id, 2> color_packed =
                FSI_ClampAndPackColor(color, rt_format);

            // Check if need to load the original contents.
            spv::Id rt_keep_mask_not_empty = builder_->createBinOp(
                spv::OpLogicalOr, type_bool_,
                builder_->createBinOp(spv::OpINotEqual, type_bool_,
                                      rt_keep_mask[0], const_uint_0_),
                builder_->createBinOp(spv::OpINotEqual, type_bool_,
                                      rt_keep_mask[1], const_uint_0_));

            SpirvBuilder::IfBuilder if_rt_keep_mask_not_empty(
                rt_keep_mask_not_empty, spv::SelectionControlDontFlattenMask,
                *builder_);
            {
              // Loading and masking path.
              std::array<spv::Id, 2> color_packed_masked;
              for (uint32_t i = 0; i < 2; ++i) {
                color_packed_masked[i] = builder_->createBinOp(
                    spv::OpBitwiseAnd, type_uint_, color_packed[i],
                    builder_->createUnaryOp(spv::OpNot, type_uint_,
                                            rt_keep_mask[i]));
              }
              for (uint32_t i = 0; i < fsi_sample_count; ++i) {
                SpirvBuilder::IfBuilder if_sample_covered(
                    fsi_samples_covered[i],
                    spv::SelectionControlDontFlattenMask, *builder_);
                spv::Id rt_sample_address =
                    FSI_AddSampleOffset(rt_sample_0_address, i, rt_is_64bpp_id);
                id_vector_temp_.clear();
                // First SSBO structure element.
                id_vector_temp_.push_back(const_int_0_);
                id_vector_temp_.push_back(rt_sample_address);
                spv::Id rt_access_chain_0 = builder_->createAccessChain(
                    features_.spirv_version >= spv::Spv_1_3
                        ? spv::StorageClassStorageBuffer
                        : spv::StorageClassUniform,
                    buffer_edram_, id_vector_temp_);
                builder_->createStore(
                    builder_->createBinOp(
                        spv::OpBitwiseOr, type_uint_,
                        builder_->createBinOp(
                            spv::OpBitwiseAnd, type_uint_,
                            builder_->createLoad(rt_access_chain_0,
                                                 spv::NoPrecision),
                            rt_keep_mask[0]),
                        color_packed_masked[0]),
                    rt_access_chain_0);
                if (rt_is_64bpp) {
                  id_vector_temp_.back() =
                      builder_->createBinOp(spv::OpIAdd, type_int_,
                                            rt_sample_address, fsi_const_int_1);
                  spv::Id rt_access_chain_1 = builder_->createAccessChain(
                      features_.spirv_version >= spv::Spv_1_3
                          ? spv::StorageClassStorageBuffer
                          : spv::StorageClassUniform,
                      buffer_edram_, id_vector_temp_);
                  builder_->createStore(
                      builder_->createBinOp(
                          spv::OpBitwiseOr, type_uint_,
                          builder_->createBinOp(
                              spv::OpBitwiseAnd, type_uint_,
                              builder_->createLoad(rt_access_chain_1,
                                                   spv::NoPrecision),
                              rt_keep_mask[1]),
                          color_packed_masked[1]),
                      rt_access_chain_1);
                }
                if_sample_covered.makeEndIf();
              }
            }
            if_rt_keep_mask_not_empty.makeBeginElse();
            {
              // Fully overwriting path.
              for (uint32_t i = 0; i < fsi_sample_count; ++i) {
                SpirvBuilder::IfBuilder if_sample_covered(
                    fsi_samples_covered[i],
                    spv::SelectionControlDontFlattenMask, *builder_);
                spv::Id rt_sample_address =
                    FSI_AddSampleOffset(rt_sample_0_address, i, rt_is_64bpp_id);
                id_vector_temp_.clear();
                // First SSBO structure element.
                id_vector_temp_.push_back(const_int_0_);
                id_vector_temp_.push_back(rt_sample_address);
                builder_->createStore(
                    color_packed[0], builder_->createAccessChain(
                                         features_.spirv_version >= spv::Spv_1_3
                                             ? spv::StorageClassStorageBuffer
                                             : spv::StorageClassUniform,
                                         buffer_edram_, id_vector_temp_));
                if (rt_is_64bpp) {
                  id_vector_temp_.back() = builder_->createBinOp(
                      spv::OpIAdd, type_int_, id_vector_temp_.back(),
                      fsi_const_int_1);
                  builder_->createStore(
                      color_packed[1],
                      builder_->createAccessChain(
                          features_.spirv_version >= spv::Spv_1_3
                              ? spv::StorageClassStorageBuffer
                              : spv::StorageClassUniform,
                          buffer_edram_, id_vector_temp_));
                }
                if_sample_covered.makeEndIf();
              }
            }
            if_rt_keep_mask_not_empty.makeEndIf();
          }
        };
        if (FSI_GetNoBlending()) {
          emit_overwrite_path();
        } else {
          // Only this branch reads the blending parameters.
          id_vector_temp_.clear();
          id_vector_temp_.push_back(
              builder_->makeIntConstant(kSystemConstantEdramRTBlendFactorsOps));
          id_vector_temp_.push_back(const_int_rt_index);
          spv::Id rt_blend_factors_equations = builder_->createLoad(
              builder_->createAccessChain(spv::StorageClassUniform,
                                          uniform_system_constants_,
                                          id_vector_temp_),
              spv::NoPrecision);

          // Check if blending (the blending is not 1 * source + 0 *
          // destination).
          spv::Id rt_blend_enabled = builder_->createBinOp(
              spv::OpINotEqual, type_bool_, rt_blend_factors_equations,
              builder_->makeUintConstant(0x00010001));
          SpirvBuilder::IfBuilder if_rt_blend_enabled(
              rt_blend_enabled, spv::SelectionControlDontFlattenMask,
              *builder_);
          {
            // Blending path.

            spv::Id blend_factor_width = builder_->makeUintConstant(5);
            spv::Id blend_equation_width = builder_->makeUintConstant(3);
            spv::Id rt_color_source_factor = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, rt_blend_factors_equations,
                const_uint_0_, blend_factor_width);
            spv::Id rt_color_equation = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, rt_blend_factors_equations,
                blend_factor_width, blend_equation_width);
            spv::Id rt_color_dest_factor = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, rt_blend_factors_equations,
                builder_->makeUintConstant(8), blend_factor_width);
            spv::Id rt_alpha_source_factor = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, rt_blend_factors_equations,
                builder_->makeUintConstant(16), blend_factor_width);
            spv::Id rt_alpha_equation = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, rt_blend_factors_equations,
                builder_->makeUintConstant(21), blend_equation_width);
            spv::Id rt_alpha_dest_factor = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, rt_blend_factors_equations,
                builder_->makeUintConstant(24), blend_factor_width);

            id_vector_temp_.clear();
            id_vector_temp_.push_back(
                builder_->makeIntConstant(kSystemConstantEdramBlendConstant));
            spv::Id blend_constant_unclamped = builder_->createLoad(
                builder_->createAccessChain(spv::StorageClassUniform,
                                            uniform_system_constants_,
                                            id_vector_temp_),
                spv::NoPrecision);
            bool blend_fixed10 = FSI_BlendsInFixed10(rt_format);
            spv::Id source_fixed10 = spv::NoResult;
            spv::Id constant_fixed10 = spv::NoResult;
            spv::Id rt_color_is_fixed_point = spv::NoResult;
            spv::Id rt_alpha_is_fixed_point = spv::NoResult;
            spv::Id rt_clamp_color_min = spv::NoResult;
            spv::Id rt_clamp_alpha_min = spv::NoResult;
            spv::Id rt_clamp_color_max = spv::NoResult;
            spv::Id rt_clamp_alpha_max = spv::NoResult;
            spv::Id blend_constant_color_clamped = spv::NoResult;
            spv::Id blend_constant_alpha_clamped = spv::NoResult;
            spv::Id source_color_clamped = spv::NoResult;
            spv::Id source_alpha_clamped = spv::NoResult;
            if (blend_fixed10) {
              source_fixed10 = FSI_SourceToFixed10(color, rt_format);
              constant_fixed10 = FloatToUnorm(blend_constant_unclamped, 10);
            } else {
              // Get various parameters used in blending.
              rt_color_is_fixed_point = builder_->makeBoolConstant(
                  (rt_format_flags &
                   RenderTargetCache::kPSIColorFormatFlag_FixedPointColor) !=
                  0);
              rt_alpha_is_fixed_point = builder_->makeBoolConstant(
                  (rt_format_flags &
                   RenderTargetCache::kPSIColorFormatFlag_FixedPointAlpha) !=
                  0);
              id_vector_temp_.clear();
              id_vector_temp_.push_back(
                  builder_->makeIntConstant(kSystemConstantEdramRTClamp));
              id_vector_temp_.push_back(const_int_rt_index);
              spv::Id rt_clamp = builder_->createLoad(
                  builder_->createAccessChain(spv::StorageClassUniform,
                                              uniform_system_constants_,
                                              id_vector_temp_),
                  spv::NoPrecision);
              rt_clamp_color_min = builder_->smearScalar(
                  spv::NoPrecision,
                  builder_->createCompositeExtract(rt_clamp, type_float_, 0),
                  type_float3_);
              rt_clamp_alpha_min =
                  builder_->createCompositeExtract(rt_clamp, type_float_, 1);
              rt_clamp_color_max = builder_->smearScalar(
                  spv::NoPrecision,
                  builder_->createCompositeExtract(rt_clamp, type_float_, 2),
                  type_float3_);
              rt_clamp_alpha_max =
                  builder_->createCompositeExtract(rt_clamp, type_float_, 3);

              uint_vector_temp_.clear();
              uint_vector_temp_.push_back(0);
              uint_vector_temp_.push_back(1);
              uint_vector_temp_.push_back(2);
              spv::Id blend_constant_color_unclamped =
                  builder_->createRvalueSwizzle(spv::NoPrecision, type_float3_,
                                                blend_constant_unclamped,
                                                uint_vector_temp_);
              blend_constant_color_clamped = FSI_FlushNaNClampAndInBlending(
                  blend_constant_color_unclamped, rt_color_is_fixed_point,
                  rt_clamp_color_min, rt_clamp_color_max);
              blend_constant_alpha_clamped = FSI_FlushNaNClampAndInBlending(
                  builder_->createCompositeExtract(blend_constant_unclamped,
                                                   type_float_, 3),
                  rt_alpha_is_fixed_point, rt_clamp_alpha_min,
                  rt_clamp_alpha_max);

              uint_vector_temp_.clear();
              uint_vector_temp_.push_back(0);
              uint_vector_temp_.push_back(1);
              uint_vector_temp_.push_back(2);
              spv::Id source_color_unclamped = builder_->createRvalueSwizzle(
                  spv::NoPrecision, type_float3_, color, uint_vector_temp_);
              source_color_clamped = FSI_FlushNaNClampAndInBlending(
                  source_color_unclamped, rt_color_is_fixed_point,
                  rt_clamp_color_min, rt_clamp_color_max);
              source_alpha_clamped = FSI_FlushNaNClampAndInBlending(
                  builder_->createCompositeExtract(color, type_float_, 3),
                  rt_alpha_is_fixed_point, rt_clamp_alpha_min,
                  rt_clamp_alpha_max);
            }

            std::array<spv::Id, 2> rt_replace_mask;
            for (uint32_t i = 0; i < 2; ++i) {
              rt_replace_mask[i] = builder_->createUnaryOp(
                  spv::OpNot, type_uint_, rt_keep_mask[i]);
            }

            // Blend and mask each sample.
            for (uint32_t i = 0; i < fsi_sample_count; ++i) {
              SpirvBuilder::IfBuilder if_sample_covered(
                  fsi_samples_covered[i], spv::SelectionControlDontFlattenMask,
                  *builder_);

              spv::Id rt_sample_address =
                  FSI_AddSampleOffset(rt_sample_0_address, i, rt_is_64bpp_id);
              id_vector_temp_.clear();
              // First SSBO structure element.
              id_vector_temp_.push_back(const_int_0_);
              id_vector_temp_.push_back(rt_sample_address);
              spv::Id rt_access_chain_0 = builder_->createAccessChain(
                  features_.spirv_version >= spv::Spv_1_3
                      ? spv::StorageClassStorageBuffer
                      : spv::StorageClassUniform,
                  buffer_edram_, id_vector_temp_);
              id_vector_temp_.back() = builder_->createBinOp(
                  spv::OpIAdd, type_int_, rt_sample_address, fsi_const_int_1);
              spv::Id rt_access_chain_1 = builder_->createAccessChain(
                  features_.spirv_version >= spv::Spv_1_3
                      ? spv::StorageClassStorageBuffer
                      : spv::StorageClassUniform,
                  buffer_edram_, id_vector_temp_);

              // Load the destination color.
              std::array<spv::Id, 2> dest_packed;
              dest_packed[0] =
                  builder_->createLoad(rt_access_chain_0, spv::NoPrecision);
              dest_packed[1] = rt_is_64bpp
                                   ? builder_->createLoad(rt_access_chain_1,
                                                          spv::NoPrecision)
                                   : const_uint_0_;
              std::array<spv::Id, 2> result_packed;
              if (blend_fixed10) {
                result_packed[0] = FSI_BlendFixed10(
                    rt_format, source_fixed10,
                    FSI_UnpackToFixed10(dest_packed[0], rt_format),
                    constant_fixed10, rt_color_equation, rt_color_source_factor,
                    rt_color_dest_factor, rt_alpha_equation,
                    rt_alpha_source_factor, rt_alpha_dest_factor);
                result_packed[1] = const_uint_0_;
              } else {
                std::array<spv::Id, 4> dest_unpacked =
                    FSI_UnpackColor(dest_packed, rt_format);
                id_vector_temp_.clear();
                id_vector_temp_.push_back(dest_unpacked[0]);
                id_vector_temp_.push_back(dest_unpacked[1]);
                id_vector_temp_.push_back(dest_unpacked[2]);
                spv::Id dest_color = builder_->createCompositeConstruct(
                    type_float3_, id_vector_temp_);

                // Blend the components.
                spv::Id result_color = FSI_BlendColorOrAlphaWithUnclampedResult(
                    rt_color_is_fixed_point, rt_clamp_color_min,
                    rt_clamp_color_max, source_color_clamped,
                    source_alpha_clamped, dest_color, dest_unpacked[3],
                    blend_constant_color_clamped, blend_constant_alpha_clamped,
                    rt_color_equation, rt_color_source_factor,
                    rt_color_dest_factor);
                spv::Id result_alpha = FSI_BlendColorOrAlphaWithUnclampedResult(
                    rt_alpha_is_fixed_point, rt_clamp_alpha_min,
                    rt_clamp_alpha_max, spv::NoResult, source_alpha_clamped,
                    spv::NoResult, dest_unpacked[3], spv::NoResult,
                    blend_constant_alpha_clamped, rt_alpha_equation,
                    rt_alpha_source_factor, rt_alpha_dest_factor);

                // Pack and store the result.
                // Bypass the `getNumTypeConstituents(typeId) ==
                // (int)constituents.size()` assertion in
                // createCompositeConstruct, OpCompositeConstruct can construct
                // vectors not only from scalars, but also from other vectors.
                spv::Id result_float4;
                {
                  std::unique_ptr<spv::Instruction>
                      result_composite_construct_op =
                          std::make_unique<spv::Instruction>(
                              builder_->getUniqueId(), type_float4_,
                              spv::OpCompositeConstruct);
                  result_composite_construct_op->addIdOperand(result_color);
                  result_composite_construct_op->addIdOperand(result_alpha);
                  result_float4 = result_composite_construct_op->getResultId();
                  builder_->getBuildPoint()->addInstruction(
                      std::move(result_composite_construct_op));
                }
                result_packed = FSI_ClampAndPackColor(result_float4, rt_format);
              }
              builder_->createStore(
                  builder_->createBinOp(
                      spv::OpBitwiseOr, type_uint_,
                      builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                            dest_packed[0], rt_keep_mask[0]),
                      builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                            result_packed[0],
                                            rt_replace_mask[0])),
                  rt_access_chain_0);
              if (rt_is_64bpp) {
                builder_->createStore(
                    builder_->createBinOp(
                        spv::OpBitwiseOr, type_uint_,
                        builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                              dest_packed[1], rt_keep_mask[1]),
                        builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                              result_packed[1],
                                              rt_replace_mask[1])),
                    rt_access_chain_1);
              }

              if_sample_covered.makeEndIf();
            }
          }
          if_rt_blend_enabled.makeBeginElse();
          emit_overwrite_path();
          if_rt_blend_enabled.makeEndIf();
        }

        if_rt_write_mask_not_empty.makeEndIf();
        if_fsi_color_written.makeEndIf();
      } else {
        // How the render target stores the color, from GetColorUnormMax.
        id_vector_temp_.clear();
        id_vector_temp_.push_back(
            builder_->makeIntConstant(kSystemConstantColorUnormMax));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int32_t(color_target_index)));
        spv::Id unorm_max_packed = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform,
                                        uniform_system_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        spv::Id unorm_max_rgb = builder_->createBinOp(
            spv::OpBitwiseAnd, type_uint_, unorm_max_packed,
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
                         builder_->createUnaryOp(spv::OpConvertSToF,
                                                 type_float_, alpha_fixed),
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
            spv::Id rgb_max =
                builder_->smearFloatConstant(31.875f, type_float3_);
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
              builder_->createTriBuiltinCall(
                  type_float4_, ext_inst_glsl_std_450_, GLSLstd450NClamp, color,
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
          spv::Id max_plus_1_unfixed_alpha =
              max_plus_1_unfixed(unorm_max_alpha);
          id_vector_temp_.clear();
          id_vector_temp_.resize(3, max_plus_1_unfixed_rgb);
          id_vector_temp_.push_back(max_plus_1_unfixed_alpha);
          spv::Id color_scaled = builder_->createNoContractionBinOp(
              spv::OpFMul, type_float4_, color_fixed,
              builder_->createCompositeConstruct(type_float4_,
                                                 id_vector_temp_));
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
                          builder_->smearScalar(spv::NoPrecision,
                                                fixed_scale_inv,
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
              builder_->createCompositeConstruct(type_float4_,
                                                 id_vector_temp_));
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
              builder_->createCompositeConstruct(type_float4_,
                                                 id_vector_temp_));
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
          id_vector_temp_.resize(4,
                                 builder_->makeFloatConstant(1.0f / 65535.0f));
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
  }

  if (!edram_fragment_shader_interlock_) {
    // FBO path: Copy from Function-scoped variables to Output variables.
    // This is done at the end after alpha test/coverage so we can read the
    // color values during those operations.
    Modification shader_modification = GetHostRtShaderModification();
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
          // emulation (since Vulkan/D3D12 ignores blend factors for MIN/MAX
          // but Xbox 360 applies them).
          spv::Id alpha =
              builder_->createCompositeExtract(color, type_float_, 3);
          id_vector_temp_.clear();
          id_vector_temp_.resize(3, rt0_rgb_premult ? alpha : const_float_1_);
          id_vector_temp_.push_back(rt0_a_premult ? alpha : const_float_1_);
          color = builder_->createBinOp(spv::OpFMul, type_float4_, color,
                                        builder_->createCompositeConstruct(
                                            type_float4_, id_vector_temp_));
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
          spv::Id alpha =
              builder_->createCompositeExtract(color, type_float_, 3);
          SpirvBuilder::IfBuilder if_companion_blend(
              builder_->createBinOp(spv::OpINotEqual, type_bool_,
                                    companion_blend, const_uint_0_),
              spv::SelectionControlDontFlattenMask, *builder_);
          spv::Id companion_source = alpha;
          for (const auto& sources : kCompanionSources) {
            spv::Id blend_source = builder_->makeFloatConstant(sources.lowest);
            for (uint32_t i = 0; i < sources.step_count; ++i) {
              blend_source = builder_->createTriOp(
                  spv::OpSelect, type_float_,
                  builder_->createBinOp(spv::OpFOrdGreaterThanEqual, type_bool_,
                                        alpha,
                                        builder_->makeFloatConstant(
                                            sources.steps[i][0] / 1024.0f)),
                  builder_->makeFloatConstant(sources.steps[i][1]),
                  blend_source);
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
  }

  // Copies the staged depth to the FBO gl_FragDepth output.
  // No-op for FSI and when no host depth output was declared.
  CompleteFragmentShader_DSV_DepthTo24Bit();

  if (edram_fragment_shader_interlock_) {
    if (block_fsi_if_after_depth_stencil_merge) {
      builder_->createBranch(block_fsi_if_after_depth_stencil_merge);
      builder_->setBuildPoint(block_fsi_if_after_depth_stencil_merge);
    }

    if (block_fsi_if_after_kill_merge) {
      builder_->createBranch(block_fsi_if_after_kill_merge);
      builder_->setBuildPoint(block_fsi_if_after_kill_merge);
    }

    if (FSI_IsDepthStencilEarly()) {
      builder_->createBranch(main_fsi_early_depth_stencil_execute_quad_merge_);
      builder_->setBuildPoint(main_fsi_early_depth_stencil_execute_quad_merge_);
    }

    builder_->createNoResultOp(spv::OpEndInvocationInterlockEXT);
    FSI_AddDeferredSamplesToZPD();
  }
}

void SpirvShaderTranslator::CompleteFragmentShader_DSV_DepthTo24Bit() {
  // FSI manages its own depth via the EDRAM buffer - this hook is FBO-only.
  // Likewise, if no Output FragDepth was declared, there is nothing to write.
  if (edram_fragment_shader_interlock_ ||
      output_fragment_depth_ == spv::NoResult) {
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
      GetHostRtShaderModification().pixel.depth_stencil_mode;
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

void SpirvShaderTranslator::FSI_LoadSampleMask() {
  // On the Xbox 360, 2x MSAA doubles the storage height, 4x MSAA doubles the
  // storage width.
  // Coverage comes from host samples 2 and 1 for 2x as 4x, 1 and 0 for native
  // 2x and 0, 3, 2, 1 for 4x, the pairing in GetHostSampleXenosPositions.

  assert_true(input_sample_mask_ != spv::NoResult);
  main_fsi_z_fail_sample_mask_ = const_uint_0_;
  main_fsi_stencil_fail_sample_mask_ = const_uint_0_;
  id_vector_temp_.clear();
  id_vector_temp_.push_back(const_int_0_);
  spv::Id input_sample_mask_value = builder_->createUnaryOp(
      spv::OpBitcast, type_uint_,
      builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassInput,
                                      input_sample_mask_, id_vector_temp_),
          spv::NoPrecision));

  xenos::MsaaSamples msaa_samples = FSI_GetMsaaSamples();
  if (msaa_samples == xenos::MsaaSamples::k1X) {
    main_fsi_sample_mask_ = input_sample_mask_value;
    return;
  }

  spv::Id const_uint_1 = builder_->makeUintConstant(1);
  if (msaa_samples >= xenos::MsaaSamples::k4X) {
    // Swap the coverage of samples 1 and 3.
    main_fsi_sample_mask_ = builder_->createQuadOp(
        spv::OpBitFieldInsert, type_uint_,
        builder_->createQuadOp(
            spv::OpBitFieldInsert, type_uint_, input_sample_mask_value,
            builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_,
                                  input_sample_mask_value,
                                  builder_->makeUintConstant(3), const_uint_1),
            const_uint_1, const_uint_1),
        builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_,
                              input_sample_mask_value, const_uint_1,
                              const_uint_1),
        builder_->makeUintConstant(3), const_uint_1);
  } else if (native_2x_msaa_no_attachments_) {
    // 1 and 0 to 0 and 1.
    main_fsi_sample_mask_ = builder_->createBinOp(
        spv::OpShiftRightLogical, type_uint_,
        builder_->createUnaryOp(spv::OpBitReverse, type_uint_,
                                input_sample_mask_value),
        builder_->makeUintConstant(32 - 2));
  } else {
    // 2 and 1 to 0 and 1.
    main_fsi_sample_mask_ = builder_->createQuadOp(
        spv::OpBitFieldInsert, type_uint_,
        builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_,
                              input_sample_mask_value,
                              builder_->makeUintConstant(2), const_uint_1),
        builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_,
                              input_sample_mask_value, const_uint_1,
                              const_uint_1),
        const_uint_1, builder_->makeUintConstant(32 - 1));
  }
}

void SpirvShaderTranslator::FSI_LoadEdramOffsets() {
  // Convert the floating-point pixel coordinates to the canonical sample 0
  // coordinates, meaning the coordinates of the pixel's sample 0 in the
  // single sampled view of the EDRAM data. The layout is described in
  // XeEdramOffsetBytes (see edram.xesli). What matters here is that the offsets
  // of the other samples from sample 0 are constant, FSI_AddSampleOffset
  // adds them, and that with resolution scaling the rearrangement happens at
  // guest pixel granularity.
  assert_true(input_fragment_coordinates_ != spv::NoResult);
  spv::Id const_uint_1 = builder_->makeUintConstant(1);
  spv::Id const_uint_2 = builder_->makeUintConstant(2);
  xenos::MsaaSamples msaa_samples = FSI_GetMsaaSamples();
  bool msaa_is_4x = msaa_samples >= xenos::MsaaSamples::k4X;
  bool msaa_is_2x_or_4x = msaa_samples >= xenos::MsaaSamples::k2X;
  const uint32_t resolution_scale[2] = {draw_resolution_scale_x_,
                                        draw_resolution_scale_y_};
  spv::Id guest_pixel[2], guest_subpixel[2];
  for (uint32_t i = 0; i < 2; ++i) {
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(int32_t(i)));
    spv::Id host_pixel = builder_->createUnaryOp(
        spv::OpConvertFToU, type_uint_,
        builder_->createLoad(builder_->createAccessChain(
                                 spv::StorageClassInput,
                                 input_fragment_coordinates_, id_vector_temp_),
                             spv::NoPrecision));
    if (resolution_scale[i] > 1) {
      spv::Id const_scale = builder_->makeUintConstant(resolution_scale[i]);
      guest_pixel[i] = builder_->createBinOp(spv::OpUDiv, type_uint_,
                                             host_pixel, const_scale);
      guest_subpixel[i] = builder_->createBinOp(spv::OpUMod, type_uint_,
                                                host_pixel, const_scale);
    } else {
      guest_pixel[i] = host_pixel;
      guest_subpixel[i] = spv::NoResult;
    }
  }
  // (((x or y) >> 1) << 2) | ((x or y) & 1), the sample 0 part of the
  // rearrangement shared by the 4x u and v and the 2x v.
  auto expand_pixel_low_bit = [&](spv::Id pixel_x_or_y) {
    return builder_->createQuadOp(
        spv::OpBitFieldInsert, type_uint_,
        builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, pixel_x_or_y,
                              const_uint_1),
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                              pixel_x_or_y, const_uint_1),
        const_uint_2, builder_->makeUintConstant(30));
  };
  // u0 is ((x >> 1) << 2) | (x & 1) at 4x, x & ~2 at 2x and plain x at 1x.
  spv::Id sample_u;
  if (msaa_is_4x) {
    sample_u = expand_pixel_low_bit(guest_pixel[0]);
  } else if (msaa_is_2x_or_4x) {
    sample_u =
        builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, guest_pixel[0],
                              builder_->makeUintConstant(~uint32_t(2)));
  } else {
    sample_u = guest_pixel[0];
  }
  // v0 is ((y >> 1) << 2) | (y & 1) at 2x and 4x, with x bit 1 in bit 1 at
  // 2x only. At 1x it's plain y.
  spv::Id sample_v;
  if (msaa_is_2x_or_4x) {
    sample_v = expand_pixel_low_bit(guest_pixel[1]);
    if (!msaa_is_4x) {
      sample_v = builder_->createBinOp(
          spv::OpBitwiseOr, type_uint_, sample_v,
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, guest_pixel[0],
                                const_uint_2));
    }
  } else {
    sample_v = guest_pixel[1];
  }
  // Restore the host pixel granularity.
  spv::Id sample_coordinates[2] = {sample_u, sample_v};
  for (uint32_t i = 0; i < 2; ++i) {
    if (resolution_scale[i] > 1) {
      sample_coordinates[i] = builder_->createBinOp(
          spv::OpIAdd, type_uint_,
          builder_->createBinOp(
              spv::OpIMul, type_uint_, sample_coordinates[i],
              builder_->makeUintConstant(resolution_scale[i])),
          guest_subpixel[i]);
    }
  }

  // Get 40 x 16 x resolution scale 32bpp half-tile or 40x16 64bpp tile index.
  // Working with 40x16-sample portions for 64bpp and for swapping for depth -
  // dividing by 40, not by 80.
  // Apply resolution scaling to tile dimensions.
  uint32_t tile_width =
      xenos::kEdramTileWidthSamples * draw_resolution_scale_x_;
  spv::Id const_tile_half_width = builder_->makeUintConstant(tile_width >> 1);
  uint32_t tile_height =
      xenos::kEdramTileHeightSamples * draw_resolution_scale_y_;
  spv::Id const_tile_height = builder_->makeUintConstant(tile_height);
  spv::Id tile_half_index[2], tile_half_sample_coordinates[2];
  for (uint32_t i = 0; i < 2; ++i) {
    spv::Id sample_x_or_y = sample_coordinates[i];
    spv::Id tile_half_width_or_height =
        i ? const_tile_height : const_tile_half_width;
    tile_half_index[i] = builder_->createBinOp(
        spv::OpUDiv, type_uint_, sample_x_or_y, tile_half_width_or_height);
    tile_half_sample_coordinates[i] = builder_->createBinOp(
        spv::OpUMod, type_uint_, sample_x_or_y, tile_half_width_or_height);
  }

  // Convert the Y sample 0 position within the half-tile or tile to the dword
  // offset of the row within a 80x16 32bpp tile or a 40x16 64bpp half-tile.
  spv::Id const_tile_width = builder_->makeUintConstant(tile_width);
  spv::Id row_offset_in_tile_at_32bpp =
      builder_->createBinOp(spv::OpIMul, type_uint_,
                            tile_half_sample_coordinates[1], const_tile_width);

  // Multiply the Y tile position by the surface tile pitch in dwords at 32bpp
  // to get the address of the origin of the row of tiles within a 32bpp surface
  // in dwords (later it needs to be multiplied by 2 for 64bpp).
  id_vector_temp_.clear();
  id_vector_temp_.push_back(builder_->makeIntConstant(
      kSystemConstantEdram32bppTilePitchDwordsScaled));
  spv::Id tile_row_offset_at_32bpp = builder_->createBinOp(
      spv::OpIMul, type_uint_,
      builder_->createLoad(builder_->createAccessChain(
                               spv::StorageClassUniform,
                               uniform_system_constants_, id_vector_temp_),
                           spv::NoPrecision),
      tile_half_index[1]);

  uint32_t tile_size = tile_width * tile_height;
  spv::Id const_tile_size = builder_->makeUintConstant(tile_size);

  // Get the dword offset of the sample 0 in the first half-tile in the tile
  // within a 32bpp surface.
  spv::Id offset_in_first_tile_half_at_32bpp = builder_->createBinOp(
      spv::OpIAdd, type_uint_,
      builder_->createBinOp(
          spv::OpIAdd, type_uint_, tile_row_offset_at_32bpp,
          builder_->createBinOp(
              spv::OpIAdd, type_uint_,
              builder_->createBinOp(
                  spv::OpIMul, type_uint_, const_tile_size,
                  builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                                        tile_half_index[0], const_uint_1)),
              row_offset_in_tile_at_32bpp)),
      tile_half_sample_coordinates[0]);

  // Get whether the sample is in the second half-tile in a 32bpp surface.
  spv::Id is_second_tile_half = builder_->createBinOp(
      spv::OpINotEqual, type_bool_,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, tile_half_index[0],
                            const_uint_1),
      const_uint_0_);

  // Get the offset of the sample 0 within a depth / stencil surface, with
  // samples 40...79 in the first half-tile, 0...39 in the second (flipped as
  // opposed to color). Then add the EDRAM base for depth / stencil, and wrap
  // addressing.
  id_vector_temp_.clear();
  id_vector_temp_.push_back(
      builder_->makeIntConstant(kSystemConstantEdramDepthBaseDwordsScaled));
  main_fsi_address_depth_ = builder_->createBinOp(
      spv::OpUMod, type_uint_,
      builder_->createBinOp(
          spv::OpIAdd, type_uint_,
          builder_->createLoad(builder_->createAccessChain(
                                   spv::StorageClassUniform,
                                   uniform_system_constants_, id_vector_temp_),
                               spv::NoPrecision),
          builder_->createBinOp(
              spv::OpIAdd, type_uint_, offset_in_first_tile_half_at_32bpp,
              builder_->createTriOp(spv::OpSelect, type_uint_,
                                    is_second_tile_half, const_uint_0_,
                                    const_tile_half_width))),
      builder_->makeUintConstant(tile_size * xenos::kEdramTileCount));

  if (current_shader().writes_color_targets()) {
    // Get the offset of the sample 0 within a 32bpp surface, with samples
    // 0...39 in the first half-tile, 40...79 in the second.
    main_fsi_offset_32bpp_ = builder_->createBinOp(
        spv::OpIAdd, type_uint_, offset_in_first_tile_half_at_32bpp,
        builder_->createTriOp(spv::OpSelect, type_uint_, is_second_tile_half,
                              const_tile_half_width, const_uint_0_));

    // Get the offset of the sample 0 within a 64bpp surface.
    main_fsi_offset_64bpp_ = builder_->createBinOp(
        spv::OpIAdd, type_uint_,
        builder_->createBinOp(
            spv::OpIAdd, type_uint_,
            builder_->createBinOp(spv::OpShiftLeftLogical, type_uint_,
                                  tile_row_offset_at_32bpp, const_uint_1),
            builder_->createBinOp(
                spv::OpIAdd, type_uint_,
                builder_->createBinOp(spv::OpIMul, type_uint_, const_tile_size,
                                      tile_half_index[0]),
                row_offset_in_tile_at_32bpp)),
        builder_->createBinOp(spv::OpShiftLeftLogical, type_uint_,
                              tile_half_sample_coordinates[0], const_uint_1));
  }
}

spv::Id SpirvShaderTranslator::FSI_AddSampleOffset(spv::Id sample_0_address,
                                                   uint32_t sample_index,
                                                   spv::Id is_64bpp) {
  if (!sample_index) {
    return sample_0_address;
  }
  // In the canonical layout, the horizontal (or the only 2x) sample bit is
  // +2 sample columns from sample 0, 2 dwords wide each for 64bpp, and the
  // vertical sample bit is +2 sample rows, all at the guest scale.
  uint32_t tile_width =
      xenos::kEdramTileWidthSamples * draw_resolution_scale_x_;
  uint32_t sample_row_offset =
      2 * draw_resolution_scale_y_ * tile_width * (sample_index >> 1);
  uint32_t sample_column_offset_32bpp =
      2 * draw_resolution_scale_x_ * (sample_index & 1);
  spv::Id sample_offset;
  if ((sample_index & 1) && is_64bpp != spv::NoResult) {
    sample_offset = builder_->createTriOp(
        spv::OpSelect, type_int_, is_64bpp,
        builder_->makeIntConstant(
            int32_t(sample_row_offset + 2 * sample_column_offset_32bpp)),
        builder_->makeIntConstant(
            int32_t(sample_row_offset + sample_column_offset_32bpp)));
  } else {
    sample_offset = builder_->makeIntConstant(
        int32_t(sample_row_offset + sample_column_offset_32bpp));
  }
  return builder_->createBinOp(spv::OpIAdd, type_int_, sample_0_address,
                               sample_offset);
}

void SpirvShaderTranslator::FSI_AddMSAASamplesToZPD(bool count_passed,
                                                    bool count_failed,
                                                    bool deferred) {
  assert_true(edram_fragment_shader_interlock_);
  assert_true(buffer_zpd_counter_ != spv::NoResult);

  ZPDSampleCounts sample_counts;
  sample_counts.fill(spv::NoResult);
  if (count_passed) {
    // Only bits 0:3 are surviving coverage. 4:7 are deferred depth/stencil and
    // don't contribute to the counter.
    sample_counts[XenosZPDReport::kZPass] = builder_->createUnaryOp(
        spv::OpBitCount, type_uint_,
        builder_->createBinOp(
            spv::OpBitwiseAnd, type_uint_, main_fsi_sample_mask_,
            builder_->makeUintConstant((uint32_t(1) << 4) - 1)));
  }
  if (count_failed && !is_viz_survey_fragment_shader_) {
    sample_counts[XenosZPDReport::kZFail] = builder_->createUnaryOp(
        spv::OpBitCount, type_uint_, main_fsi_z_fail_sample_mask_);
    sample_counts[XenosZPDReport::kStencilFail] = builder_->createUnaryOp(
        spv::OpBitCount, type_uint_, main_fsi_stencil_fail_sample_mask_);
  }

  if (!deferred) {
    FSI_AddSampleCountsToZPD(sample_counts);
    return;
  }
  for (uint32_t lane = 0; lane < XenosZPDReport::kCount; ++lane) {
    if (sample_counts[lane] == spv::NoResult) {
      continue;
    }
    spv::Id& var_samples = var_main_fsi_zpd_samples_[lane];
    if (var_samples == spv::NoResult) {
      var_samples = builder_->createVariable(
          spv::NoPrecision, spv::StorageClassFunction, type_uint_,
          "xe_var_zpd_samples", const_uint_0_);
    }
    builder_->createStore(
        builder_->createBinOp(
            spv::OpIAdd, type_uint_,
            builder_->createLoad(var_samples, spv::NoPrecision),
            sample_counts[lane]),
        var_samples);
  }
}

void SpirvShaderTranslator::FSI_AddDeferredSamplesToZPD() {
  ZPDSampleCounts sample_counts;
  sample_counts.fill(spv::NoResult);
  bool any_deferred = false;
  for (uint32_t lane = 0; lane < XenosZPDReport::kCount; ++lane) {
    if (var_main_fsi_zpd_samples_[lane] != spv::NoResult) {
      sample_counts[lane] = builder_->createLoad(
          var_main_fsi_zpd_samples_[lane], spv::NoPrecision);
      any_deferred = true;
    }
  }
  if (any_deferred) {
    FSI_AddSampleCountsToZPD(sample_counts);
  }
}

void SpirvShaderTranslator::FSI_AddSampleCountsToZPD(
    const ZPDSampleCounts& sample_counts) {
  // UINT32_MAX means no ZPD segment is currently open for this draw.
  id_vector_temp_.clear();
  id_vector_temp_.push_back(
      builder_->makeIntConstant(kSystemConstantZpdFsiCounterIndex));
  spv::Id counter_index = builder_->createLoad(
      builder_->createAccessChain(spv::StorageClassUniform,
                                  uniform_system_constants_, id_vector_temp_),
      spv::NoPrecision);
  SpirvBuilder::IfBuilder if_counter_open(
      builder_->createBinOp(spv::OpINotEqual, type_bool_, counter_index,
                            builder_->makeUintConstant(UINT32_MAX)),
      spv::SelectionControlDontFlattenMask, *builder_);

  spv::StorageClass storage_class = features_.spirv_version >= spv::Spv_1_3
                                        ? spv::StorageClassStorageBuffer
                                        : spv::StorageClassUniform;
  spv::Id const_scope_device =
      builder_->makeUintConstant(static_cast<unsigned int>(spv::ScopeDevice));
  spv::Id const_semantics_relaxed = const_uint_0_;

  // One slot holds every ZPD counter.
  spv::Id counter_base = builder_->createBinOp(
      spv::OpIMul, type_uint_,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, counter_index,
                            builder_->makeUintConstant(
                                ~XenosZPDReport::kCounterIndexFirstCopyOnly)),
      builder_->makeUintConstant(XenosZPDReport::kCounterSizeWords));

  // Surveys only store to the first copy. Other shaders pick the copy from the
  // position in a 4x4 pixel tile, unless the index asks for the first one.
  spv::Id spread_base = counter_base;
  if (!is_viz_survey_fragment_shader_) {
    static_assert(XenosZPDReport::kCounterSpread == 4 * 4);
    assert_true(input_fragment_coordinates_ != spv::NoResult);
    spv::Id const_uint_3 = builder_->makeUintConstant(3);
    auto load_tile_coordinate = [&](int component) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->makeIntConstant(component));
      return builder_->createBinOp(
          spv::OpBitwiseAnd, type_uint_,
          builder_->createUnaryOp(
              spv::OpConvertFToU, type_uint_,
              builder_->createLoad(
                  builder_->createAccessChain(spv::StorageClassInput,
                                              input_fragment_coordinates_,
                                              id_vector_temp_),
                  spv::NoPrecision)),
          const_uint_3);
    };
    spv::Id tile_x = load_tile_coordinate(0);
    spv::Id tile_y = load_tile_coordinate(1);
    spv::Id tile_offset = builder_->createBinOp(
        spv::OpIMul, type_uint_,
        builder_->createBinOp(
            spv::OpBitwiseOr, type_uint_, tile_x,
            builder_->createBinOp(spv::OpShiftLeftLogical, type_uint_, tile_y,
                                  builder_->makeUintConstant(2))),
        builder_->makeUintConstant(XenosZPDReport::kCounterSpreadStrideWords));
    spread_base = builder_->createBinOp(
        spv::OpIAdd, type_uint_, counter_base,
        builder_->createTriOp(
            spv::OpSelect, type_uint_,
            builder_->createBinOp(
                spv::OpINotEqual, type_bool_,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, type_uint_, counter_index,
                    builder_->makeUintConstant(
                        XenosZPDReport::kCounterIndexFirstCopyOnly)),
                const_uint_0_),
            const_uint_0_, tile_offset));
  }

  for (uint32_t lane = 0; lane < XenosZPDReport::kCount; ++lane) {
    spv::Id sample_count = sample_counts[lane];
    if (sample_count == spv::NoResult) {
      continue;
    }
    SpirvBuilder::IfBuilder if_any_samples(
        builder_->createBinOp(spv::OpINotEqual, type_bool_, sample_count,
                              const_uint_0_),
        spv::SelectionControlDontFlattenMask, *builder_);
    // For VIZ, an atomic store of 1 replaces the atomic add since the survey's
    // ID consumer only cares about zero vs non-zero.
    bool viz_store =
        lane == XenosZPDReport::kZPass && is_viz_survey_fragment_shader_;
    id_vector_temp_.clear();
    id_vector_temp_.push_back(const_int_0_);
    id_vector_temp_.push_back(builder_->createUnaryOp(
        spv::OpBitcast, type_int_,
        builder_->createBinOp(spv::OpIAdd, type_uint_, spread_base,
                              builder_->makeUintConstant(lane))));
    spv::Id counter_ptr = builder_->createAccessChain(
        storage_class, buffer_zpd_counter_, id_vector_temp_);
    if (viz_store) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(counter_ptr);
      id_vector_temp_.push_back(const_scope_device);
      id_vector_temp_.push_back(const_semantics_relaxed);
      id_vector_temp_.push_back(builder_->makeUintConstant(1));
      builder_->createNoResultOp(spv::OpAtomicStore, id_vector_temp_);
    } else {
      builder_->createQuadOp(spv::OpAtomicIAdd, type_uint_, counter_ptr,
                             const_scope_device, const_semantics_relaxed,
                             sample_count);
    }
    if_any_samples.makeEndIf();
  }

  if_counter_open.makeEndIf();
}

void SpirvShaderTranslator::FBO_AddMSAASamplesToZPDTotal() {
  assert_false(edram_fragment_shader_interlock_);
  assert_true(buffer_zpd_counter_ != spv::NoResult);
  assert_true(var_main_zpd_coverage_ != spv::NoResult);

  id_vector_temp_.clear();
  id_vector_temp_.push_back(
      builder_->makeIntConstant(kSystemConstantZpdFsiCounterIndex));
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

  // Total is the slot's first counter, only the first copy is used here.
  spv::Id counter_offset = builder_->createBinOp(
      spv::OpIMul, type_uint_, counter_index,
      builder_->makeUintConstant(XenosZPDReport::kCounterSizeWords));
  id_vector_temp_.clear();
  id_vector_temp_.push_back(const_int_0_);
  id_vector_temp_.push_back(
      builder_->createUnaryOp(spv::OpBitcast, type_int_, counter_offset));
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

void SpirvShaderTranslator::FSI_DepthStencilTest(
    bool sample_mask_potentially_narrowed_previouly) {
  uint32_t sample_count = FSI_GetSampleCount();
  bool is_early = FSI_IsDepthStencilEarly();
  bool implicit_early_z_write_allowed =
      current_shader().implicit_early_z_write_allowed();
  spv::Id const_uint_1 = builder_->makeUintConstant(1);
  spv::Id const_uint_8 = builder_->makeUintConstant(8);

  // Check if depth or stencil testing is needed.
  spv::Id depth_stencil_enabled = builder_->createBinOp(
      spv::OpINotEqual, type_bool_,
      builder_->createBinOp(
          spv::OpBitwiseAnd, type_uint_, main_system_constant_flags_,
          builder_->makeUintConstant(kSysFlag_FSIDepthStencil)),
      const_uint_0_);
  SpirvBuilder::IfBuilder if_depth_stencil_enabled(
      depth_stencil_enabled, spv::SelectionControlDontFlattenMask, *builder_);

  spv::Id center_depth32_unbiased;
  std::array<spv::Id, 2> depth_dxy;

  // Guest oDepth replaces the depth value FSI tests. It's not the raster depth
  // plane, so don't take FragCoord for it.
  if (current_shader().writes_depth()) {
    assert_false(is_early);
    assert_true(output_or_var_fragment_depth_ != spv::NoResult);
    center_depth32_unbiased =
        builder_->createLoad(output_or_var_fragment_depth_, spv::NoPrecision);
    depth_dxy[0] = const_float_0_;
    depth_dxy[1] = const_float_0_;
  } else {
    // The depth and its derivatives were taken at the start of the shader: the
    // late test may run in the branch on main_fsi_sample_mask_ != 0, which is
    // non-uniform control flow.
    assert_true(main_fbo_depth_unbiased_ != spv::NoResult);
    center_depth32_unbiased = main_fbo_depth_unbiased_;
    depth_dxy = main_fbo_depth_derivatives_;
  }

  // Skip everything if potentially discarded all the samples previously in the
  // shader.
  spv::Block* block_any_sample_covered_head = nullptr;
  spv::Block* block_any_sample_covered = nullptr;
  spv::Block* block_any_sample_covered_merge = nullptr;
  if (sample_mask_potentially_narrowed_previouly) {
    spv::Id any_sample_covered = builder_->createBinOp(
        spv::OpINotEqual, type_bool_, main_fsi_sample_mask_, const_uint_0_);
    block_any_sample_covered_head = builder_->getBuildPoint();
    block_any_sample_covered = &builder_->makeNewBlock();
    block_any_sample_covered_merge = &builder_->makeNewBlock();
    builder_->createSelectionMerge(block_any_sample_covered_merge,
                                   spv::SelectionControlDontFlattenMask);
    builder_->createConditionalBranch(any_sample_covered,
                                      block_any_sample_covered,
                                      block_any_sample_covered_merge);
    builder_->setBuildPoint(block_any_sample_covered);
  }

  // Load values involved in depth and stencil testing.
  xenos::MsaaSamples msaa_samples = FSI_GetMsaaSamples();
  bool msaa_is_2x_4x = msaa_samples >= xenos::MsaaSamples::k2X;
  bool msaa_is_4x = msaa_samples >= xenos::MsaaSamples::k4X;
  spv::Id depth_is_float24 = builder_->createBinOp(
      spv::OpINotEqual, type_bool_,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                            main_system_constant_flags_,
                            builder_->makeUintConstant(kSysFlag_DepthFloat24)),
      const_uint_0_);
  spv::Id depth_pass_if_less = builder_->createBinOp(
      spv::OpINotEqual, type_bool_,
      builder_->createBinOp(
          spv::OpBitwiseAnd, type_uint_, main_system_constant_flags_,
          builder_->makeUintConstant(kSysFlag_FSIDepthPassIfLess)),
      const_uint_0_);
  spv::Id depth_pass_if_equal = builder_->createBinOp(
      spv::OpINotEqual, type_bool_,
      builder_->createBinOp(
          spv::OpBitwiseAnd, type_uint_, main_system_constant_flags_,
          builder_->makeUintConstant(kSysFlag_FSIDepthPassIfEqual)),
      const_uint_0_);
  spv::Id depth_pass_if_greater = builder_->createBinOp(
      spv::OpINotEqual, type_bool_,
      builder_->createBinOp(
          spv::OpBitwiseAnd, type_uint_, main_system_constant_flags_,
          builder_->makeUintConstant(kSysFlag_FSIDepthPassIfGreater)),
      const_uint_0_);
  spv::Id depth_write = builder_->createBinOp(
      spv::OpINotEqual, type_bool_,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                            main_system_constant_flags_,
                            builder_->makeUintConstant(kSysFlag_FSIDepthWrite)),
      const_uint_0_);
  spv::Id stencil_enabled = builder_->createBinOp(
      spv::OpINotEqual, type_bool_,
      builder_->createBinOp(
          spv::OpBitwiseAnd, type_uint_, main_system_constant_flags_,
          builder_->makeUintConstant(kSysFlag_FSIStencilTest)),
      const_uint_0_);
  spv::Id early_write =
      (is_early && implicit_early_z_write_allowed)
          ? builder_->createBinOp(
                spv::OpINotEqual, type_bool_,
                builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                      main_system_constant_flags_,
                                      builder_->makeUintConstant(
                                          kSysFlag_FSIDepthStencilEarlyWrite)),
                const_uint_0_)
          : spv::NoResult;
  spv::Id not_early_write =
      (is_early && implicit_early_z_write_allowed)
          ? builder_->createUnaryOp(spv::OpLogicalNot, type_bool_, early_write)
          : spv::NoResult;
  assert_true(input_front_facing_ != spv::NoResult);
  spv::Id front_facing =
      builder_->createLoad(input_front_facing_, spv::NoPrecision);
  spv::Id poly_offset_scale, poly_offset_offset, stencil_parameters;
  {
    id_vector_temp_.clear();
    id_vector_temp_.push_back(
        builder_->makeIntConstant(kSystemConstantEdramPolyOffsetFrontScale));
    spv::Id poly_offset_front_scale = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform,
                                    uniform_system_constants_, id_vector_temp_),
        spv::NoPrecision);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(
        builder_->makeIntConstant(kSystemConstantEdramPolyOffsetBackScale));
    spv::Id poly_offset_back_scale = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform,
                                    uniform_system_constants_, id_vector_temp_),
        spv::NoPrecision);
    poly_offset_scale =
        builder_->createTriOp(spv::OpSelect, type_float_, front_facing,
                              poly_offset_front_scale, poly_offset_back_scale);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(
        builder_->makeIntConstant(kSystemConstantEdramPolyOffsetFrontOffset));
    spv::Id poly_offset_front_offset = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform,
                                    uniform_system_constants_, id_vector_temp_),
        spv::NoPrecision);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(
        builder_->makeIntConstant(kSystemConstantEdramPolyOffsetBackOffset));
    spv::Id poly_offset_back_offset = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform,
                                    uniform_system_constants_, id_vector_temp_),
        spv::NoPrecision);
    poly_offset_offset = builder_->createTriOp(
        spv::OpSelect, type_float_, front_facing, poly_offset_front_offset,
        poly_offset_back_offset);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(
        builder_->makeIntConstant(kSystemConstantEdramStencilFront));
    spv::Id stencil_parameters_front = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform,
                                    uniform_system_constants_, id_vector_temp_),
        spv::NoPrecision);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(
        builder_->makeIntConstant(kSystemConstantEdramStencilBack));
    spv::Id stencil_parameters_back = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform,
                                    uniform_system_constants_, id_vector_temp_),
        spv::NoPrecision);
    stencil_parameters = builder_->createTriOp(
        spv::OpSelect, type_uint2_,
        builder_->smearScalar(spv::NoPrecision, front_facing, type_bool2_),
        stencil_parameters_front, stencil_parameters_back);
  }
  spv::Id stencil_reference_masks =
      builder_->createCompositeExtract(stencil_parameters, type_uint_, 0);
  spv::Id stencil_reference = builder_->createTriOp(
      spv::OpBitFieldUExtract, type_uint_, stencil_reference_masks,
      const_uint_0_, const_uint_8);
  spv::Id stencil_read_mask = builder_->createTriOp(
      spv::OpBitFieldUExtract, type_uint_, stencil_reference_masks,
      const_uint_8, const_uint_8);
  spv::Id stencil_reference_read_masked = builder_->createBinOp(
      spv::OpBitwiseAnd, type_uint_, stencil_reference, stencil_read_mask);
  spv::Id stencil_write_mask = builder_->createTriOp(
      spv::OpBitFieldUExtract, type_uint_, stencil_reference_masks,
      builder_->makeUintConstant(16), const_uint_8);
  spv::Id stencil_write_keep_mask =
      builder_->createUnaryOp(spv::OpNot, type_uint_, stencil_write_mask);
  spv::Id stencil_func_ops =
      builder_->createCompositeExtract(stencil_parameters, type_uint_, 1);
  spv::Id stencil_pass_if_less = builder_->createBinOp(
      spv::OpINotEqual, type_bool_,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, stencil_func_ops,
                            builder_->makeUintConstant(uint32_t(1) << 0)),
      const_uint_0_);
  spv::Id stencil_pass_if_equal = builder_->createBinOp(
      spv::OpINotEqual, type_bool_,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, stencil_func_ops,
                            builder_->makeUintConstant(uint32_t(1) << 1)),
      const_uint_0_);
  spv::Id stencil_pass_if_greater = builder_->createBinOp(
      spv::OpINotEqual, type_bool_,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, stencil_func_ops,
                            builder_->makeUintConstant(uint32_t(1) << 2)),
      const_uint_0_);

  spv::Id center_depth32_biased;

  // When the guest shader replaces depth, don't apply offset from the original
  // FragCoord.z plane. That would mix two different depth sources.
  if (current_shader().writes_depth()) {
    center_depth32_biased = center_depth32_unbiased;
  } else {
    // Get the maximum depth slope for the polygon offset.
    // https://docs.microsoft.com/en-us/windows/desktop/direct3d9/depth-bias
    std::array<spv::Id, 2> depth_dxy_abs;
    for (uint32_t i = 0; i < 2; ++i) {
      depth_dxy_abs[i] = builder_->createUnaryBuiltinCall(
          type_float_, ext_inst_glsl_std_450_, GLSLstd450FAbs, depth_dxy[i]);
    }
    spv::Id depth_max_slope = builder_->createBinBuiltinCall(
        type_float_, ext_inst_glsl_std_450_, GLSLstd450FMax, depth_dxy_abs[0],
        depth_dxy_abs[1]);
    // Calculate the polygon offset.
    spv::Id slope_scaled_poly_offset = builder_->createNoContractionBinOp(
        spv::OpFMul, type_float_, poly_offset_scale, depth_max_slope);
    spv::Id poly_offset = builder_->createNoContractionBinOp(
        spv::OpFAdd, type_float_, slope_scaled_poly_offset, poly_offset_offset);
    // Apply the post-clip and post-viewport polygon offset to the fragment's
    // depth. Not clamping yet as this is at the center, which is not
    // necessarily covered and not necessarily inside the bounds - derivatives
    // scaled by sample locations will be added to this value, and it must be
    // linear.
    center_depth32_biased = builder_->createNoContractionBinOp(
        spv::OpFAdd, type_float_, center_depth32_unbiased, poly_offset);
  }

  // Perform depth and stencil testing for each covered sample.
  spv::Id new_sample_mask = main_fsi_sample_mask_;
  spv::Id z_fail_sample_mask = const_uint_0_;
  spv::Id stencil_fail_sample_mask = const_uint_0_;
  std::array<spv::Id, 4> late_write_depth_stencil{};
  for (uint32_t i = 0; i < sample_count; ++i) {
    spv::Id sample_covered = builder_->createBinOp(
        spv::OpINotEqual, type_bool_,
        builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, new_sample_mask,
                              builder_->makeUintConstant(uint32_t(1) << i)),
        const_uint_0_);
    SpirvBuilder::IfBuilder if_sample_covered(
        sample_covered, spv::SelectionControlDontFlattenMask, *builder_);

    // Load the original depth and stencil for the sample.
    spv::Id sample_address = FSI_AddSampleOffset(main_fsi_address_depth_, i);
    id_vector_temp_.clear();
    // First SSBO structure element.
    id_vector_temp_.push_back(const_int_0_);
    id_vector_temp_.push_back(sample_address);
    spv::Id sample_access_chain = builder_->createAccessChain(
        features_.spirv_version >= spv::Spv_1_3 ? spv::StorageClassStorageBuffer
                                                : spv::StorageClassUniform,
        buffer_edram_, id_vector_temp_);
    spv::Id old_depth_stencil =
        builder_->createLoad(sample_access_chain, spv::NoPrecision);

    // Calculate the new depth at the sample.
    // interpolateAtSample(gl_FragCoord) is not valid in GLSL because
    // gl_FragCoord is not an interpolator, calculating the depths at the
    // samples manually.
    //
    // Extrapolate depth to the guest sample's position, not the coverage's
    // host sample. Resolves and later depth tests read this depth back, so it
    // should be what real hardware would store.
    //
    // Extrapolate depth to the guest sample's position, not the coverage's
    // host sample. Resolves and later depth tests read this depth back, so it
    // should be what real hardware would store.
    std::array<spv::Id, 2> sample_location;
    if (!msaa_is_2x_4x) {
      // The center sample without MSAA.
      sample_location.fill(const_float_0_);
    } else {
      const int8_t* sample_location_int =
          msaa_is_4x ? draw_util::kXenosSamplePositions4x[i]
                     : draw_util::kXenosSamplePositions2x[i];
      for (uint32_t j = 0; j < 2; ++j) {
        sample_location[j] = builder_->makeFloatConstant(
            sample_location_int[j] * (1.0f / 16.0f));
      }
    }
    std::array<spv::Id, 2> sample_depth_dxy;
    for (uint32_t j = 0; j < 2; ++j) {
      sample_depth_dxy[j] = builder_->createNoContractionBinOp(
          spv::OpFMul, type_float_, sample_location[j], depth_dxy[j]);
    }
    spv::Id sample_depth32 = builder_->createTriBuiltinCall(
        type_float_, ext_inst_glsl_std_450_, GLSLstd450NClamp,
        builder_->createNoContractionBinOp(
            spv::OpFAdd, type_float_, center_depth32_biased,
            builder_->createNoContractionBinOp(spv::OpFAdd, type_float_,
                                               sample_depth_dxy[0],
                                               sample_depth_dxy[1])),
        const_float_0_, const_float_1_);

    // Convert the new depth to 24-bit.
    SpirvBuilder::IfBuilder depth_format_if(
        depth_is_float24, spv::SelectionControlDontFlattenMask, *builder_);
    spv::Id sample_depth_float24 = SpirvShaderTranslator::PreClampedDepthTo20e4(
        *builder_, sample_depth32, true, false, ext_inst_glsl_std_450_);
    depth_format_if.makeBeginElse();
    // Round to the nearest even integer. This seems to be the correct
    // conversion, adding +0.5 and rounding towards zero results in red instead
    // of black in the 4D5307E6 clear shader.
    spv::Id sample_depth_unorm24 = builder_->createUnaryOp(
        spv::OpConvertFToU, type_uint_,
        builder_->createUnaryBuiltinCall(
            type_float_, ext_inst_glsl_std_450_, GLSLstd450RoundEven,
            builder_->createNoContractionBinOp(
                spv::OpFMul, type_float_, sample_depth32,
                builder_->makeFloatConstant(float(0xFFFFFF)))));
    depth_format_if.makeEndIf();
    // Merge between the two formats.
    spv::Id sample_depth24 = depth_format_if.createMergePhi(
        sample_depth_float24, sample_depth_unorm24);

    // Perform the depth test.
    spv::Id old_depth = builder_->createBinOp(
        spv::OpShiftRightLogical, type_uint_, old_depth_stencil, const_uint_8);
    spv::Id depth_passed = builder_->createBinOp(
        spv::OpLogicalAnd, type_bool_, depth_pass_if_less,
        builder_->createBinOp(spv::OpULessThan, type_bool_, sample_depth24,
                              old_depth));
    depth_passed = builder_->createBinOp(
        spv::OpLogicalOr, type_bool_, depth_passed,
        builder_->createBinOp(
            spv::OpLogicalAnd, type_bool_, depth_pass_if_equal,
            builder_->createBinOp(spv::OpIEqual, type_bool_, sample_depth24,
                                  old_depth)));
    depth_passed = builder_->createBinOp(
        spv::OpLogicalOr, type_bool_, depth_passed,
        builder_->createBinOp(
            spv::OpLogicalAnd, type_bool_, depth_pass_if_greater,
            builder_->createBinOp(spv::OpUGreaterThan, type_bool_,
                                  sample_depth24, old_depth)));

    // Perform the stencil test if enabled.
    SpirvBuilder::IfBuilder stencil_if(
        stencil_enabled, spv::SelectionControlDontFlattenMask, *builder_);
    spv::Id stencil_passed_if_enabled;
    spv::Id new_stencil_and_old_depth_if_stencil_enabled;
    {
      // The read mask has zeros in the upper bits, applying it to the combined
      // stencil and depth will remove the depth part.
      spv::Id old_stencil_read_masked = builder_->createBinOp(
          spv::OpBitwiseAnd, type_uint_, old_depth_stencil, stencil_read_mask);
      stencil_passed_if_enabled = builder_->createBinOp(
          spv::OpLogicalAnd, type_bool_, stencil_pass_if_less,
          builder_->createBinOp(spv::OpULessThan, type_bool_,
                                stencil_reference_read_masked,
                                old_stencil_read_masked));
      stencil_passed_if_enabled = builder_->createBinOp(
          spv::OpLogicalOr, type_bool_, stencil_passed_if_enabled,
          builder_->createBinOp(
              spv::OpLogicalAnd, type_bool_, stencil_pass_if_equal,
              builder_->createBinOp(spv::OpIEqual, type_bool_,
                                    stencil_reference_read_masked,
                                    old_stencil_read_masked)));
      stencil_passed_if_enabled = builder_->createBinOp(
          spv::OpLogicalOr, type_bool_, stencil_passed_if_enabled,
          builder_->createBinOp(
              spv::OpLogicalAnd, type_bool_, stencil_pass_if_greater,
              builder_->createBinOp(spv::OpUGreaterThan, type_bool_,
                                    stencil_reference_read_masked,
                                    old_stencil_read_masked)));
      spv::Id stencil_op = builder_->createTriOp(
          spv::OpBitFieldUExtract, type_uint_, stencil_func_ops,
          builder_->createTriOp(
              spv::OpSelect, type_uint_, stencil_passed_if_enabled,
              builder_->createTriOp(spv::OpSelect, type_uint_, depth_passed,
                                    builder_->makeUintConstant(6),
                                    builder_->makeUintConstant(9)),
              builder_->makeUintConstant(3)),
          builder_->makeUintConstant(3));
      spv::Block& block_stencil_op_head = *builder_->getBuildPoint();
      spv::Block& block_stencil_op_keep = builder_->makeNewBlock();
      spv::Block& block_stencil_op_zero = builder_->makeNewBlock();
      spv::Block& block_stencil_op_replace = builder_->makeNewBlock();
      spv::Block& block_stencil_op_increment_clamp = builder_->makeNewBlock();
      spv::Block& block_stencil_op_decrement_clamp = builder_->makeNewBlock();
      spv::Block& block_stencil_op_invert = builder_->makeNewBlock();
      spv::Block& block_stencil_op_increment_wrap = builder_->makeNewBlock();
      spv::Block& block_stencil_op_decrement_wrap = builder_->makeNewBlock();
      spv::Block& block_stencil_op_merge = builder_->makeNewBlock();
      builder_->createSelectionMerge(&block_stencil_op_merge,
                                     spv::SelectionControlDontFlattenMask);
      {
        std::unique_ptr<spv::Instruction> stencil_op_switch_op =
            std::make_unique<spv::Instruction>(spv::OpSwitch);
        stencil_op_switch_op->addIdOperand(stencil_op);
        // Make keep the default.
        stencil_op_switch_op->addIdOperand(block_stencil_op_keep.getId());
        stencil_op_switch_op->addImmediateOperand(
            int32_t(xenos::StencilOp::kZero));
        stencil_op_switch_op->addIdOperand(block_stencil_op_zero.getId());
        stencil_op_switch_op->addImmediateOperand(
            int32_t(xenos::StencilOp::kReplace));
        stencil_op_switch_op->addIdOperand(block_stencil_op_replace.getId());
        stencil_op_switch_op->addImmediateOperand(
            int32_t(xenos::StencilOp::kIncrementClamp));
        stencil_op_switch_op->addIdOperand(
            block_stencil_op_increment_clamp.getId());
        stencil_op_switch_op->addImmediateOperand(
            int32_t(xenos::StencilOp::kDecrementClamp));
        stencil_op_switch_op->addIdOperand(
            block_stencil_op_decrement_clamp.getId());
        stencil_op_switch_op->addImmediateOperand(
            int32_t(xenos::StencilOp::kInvert));
        stencil_op_switch_op->addIdOperand(block_stencil_op_invert.getId());
        stencil_op_switch_op->addImmediateOperand(
            int32_t(xenos::StencilOp::kIncrementWrap));
        stencil_op_switch_op->addIdOperand(
            block_stencil_op_increment_wrap.getId());
        stencil_op_switch_op->addImmediateOperand(
            int32_t(xenos::StencilOp::kDecrementWrap));
        stencil_op_switch_op->addIdOperand(
            block_stencil_op_decrement_wrap.getId());
        builder_->getBuildPoint()->addInstruction(
            std::move(stencil_op_switch_op));
      }
      block_stencil_op_keep.addPredecessor(&block_stencil_op_head);
      block_stencil_op_zero.addPredecessor(&block_stencil_op_head);
      block_stencil_op_replace.addPredecessor(&block_stencil_op_head);
      block_stencil_op_increment_clamp.addPredecessor(&block_stencil_op_head);
      block_stencil_op_decrement_clamp.addPredecessor(&block_stencil_op_head);
      block_stencil_op_invert.addPredecessor(&block_stencil_op_head);
      block_stencil_op_increment_wrap.addPredecessor(&block_stencil_op_head);
      block_stencil_op_decrement_wrap.addPredecessor(&block_stencil_op_head);
      // Keep - will use the old stencil in the phi.
      builder_->setBuildPoint(&block_stencil_op_keep);
      builder_->createBranch(&block_stencil_op_merge);
      // Zero - will use the zero constant in the phi.
      builder_->setBuildPoint(&block_stencil_op_zero);
      builder_->createBranch(&block_stencil_op_merge);
      // Replace - will use the stencil reference in the phi.
      builder_->setBuildPoint(&block_stencil_op_replace);
      builder_->createBranch(&block_stencil_op_merge);
      // Increment and clamp.
      builder_->setBuildPoint(&block_stencil_op_increment_clamp);
      spv::Id new_stencil_in_low_bits_increment_clamp = builder_->createBinOp(
          spv::OpIAdd, type_uint_,
          builder_->createBinBuiltinCall(
              type_uint_, ext_inst_glsl_std_450_, GLSLstd450UMin,
              builder_->makeUintConstant(UINT8_MAX - 1),
              builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                    old_depth_stencil,
                                    builder_->makeUintConstant(UINT8_MAX))),
          const_uint_1);
      builder_->createBranch(&block_stencil_op_merge);
      // Decrement and clamp.
      builder_->setBuildPoint(&block_stencil_op_decrement_clamp);
      spv::Id new_stencil_in_low_bits_decrement_clamp = builder_->createBinOp(
          spv::OpISub, type_uint_,
          builder_->createBinBuiltinCall(
              type_uint_, ext_inst_glsl_std_450_, GLSLstd450UMax, const_uint_1,
              builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                    old_depth_stencil,
                                    builder_->makeUintConstant(UINT8_MAX))),
          const_uint_1);
      builder_->createBranch(&block_stencil_op_merge);
      // Invert.
      builder_->setBuildPoint(&block_stencil_op_invert);
      spv::Id new_stencil_in_low_bits_invert =
          builder_->createUnaryOp(spv::OpNot, type_uint_, old_depth_stencil);
      builder_->createBranch(&block_stencil_op_merge);
      // Increment and wrap.
      // The upper bits containing the old depth have no effect on the behavior.
      builder_->setBuildPoint(&block_stencil_op_increment_wrap);
      spv::Id new_stencil_in_low_bits_increment_wrap = builder_->createBinOp(
          spv::OpIAdd, type_uint_, old_depth_stencil, const_uint_1);
      builder_->createBranch(&block_stencil_op_merge);
      // Decrement and wrap.
      // The upper bits containing the old depth have no effect on the behavior.
      builder_->setBuildPoint(&block_stencil_op_decrement_wrap);
      spv::Id new_stencil_in_low_bits_decrement_wrap = builder_->createBinOp(
          spv::OpISub, type_uint_, old_depth_stencil, const_uint_1);
      builder_->createBranch(&block_stencil_op_merge);
      // Select the new stencil (with undefined data in bits starting from 8)
      // based on the stencil operation.
      builder_->setBuildPoint(&block_stencil_op_merge);
      id_vector_temp_.clear();
      id_vector_temp_.reserve(2 * 8);
      id_vector_temp_.push_back(old_depth_stencil);
      id_vector_temp_.push_back(block_stencil_op_keep.getId());
      id_vector_temp_.push_back(const_uint_0_);
      id_vector_temp_.push_back(block_stencil_op_zero.getId());
      id_vector_temp_.push_back(stencil_reference);
      id_vector_temp_.push_back(block_stencil_op_replace.getId());
      id_vector_temp_.push_back(new_stencil_in_low_bits_increment_clamp);
      id_vector_temp_.push_back(block_stencil_op_increment_clamp.getId());
      id_vector_temp_.push_back(new_stencil_in_low_bits_decrement_clamp);
      id_vector_temp_.push_back(block_stencil_op_decrement_clamp.getId());
      id_vector_temp_.push_back(new_stencil_in_low_bits_invert);
      id_vector_temp_.push_back(block_stencil_op_invert.getId());
      id_vector_temp_.push_back(new_stencil_in_low_bits_increment_wrap);
      id_vector_temp_.push_back(block_stencil_op_increment_wrap.getId());
      id_vector_temp_.push_back(new_stencil_in_low_bits_decrement_wrap);
      id_vector_temp_.push_back(block_stencil_op_decrement_wrap.getId());
      spv::Id new_stencil_in_low_bits_if_enabled =
          builder_->createOp(spv::OpPhi, type_uint_, id_vector_temp_);
      // Merge the old depth / stencil (old depth kept from the old depth /
      // stencil so the separate old depth register is not needed anymore after
      // the depth test) and the new stencil based on the write mask.
      new_stencil_and_old_depth_if_stencil_enabled = builder_->createBinOp(
          spv::OpBitwiseOr, type_uint_,
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                old_depth_stencil, stencil_write_keep_mask),
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                new_stencil_in_low_bits_if_enabled,
                                stencil_write_mask));
    }
    stencil_if.makeEndIf();
    // Choose the result based on whether the stencil test was done.
    // All phi operations must be the first in the block.
    spv::Id stencil_passed = stencil_if.createMergePhi(
        stencil_passed_if_enabled, builder_->makeBoolConstant(true));
    spv::Id new_stencil_and_old_depth = stencil_if.createMergePhi(
        new_stencil_and_old_depth_if_stencil_enabled, old_depth_stencil);

    // Check whether the tests have passed, and exclude the bit from the
    // coverage if not.
    spv::Id depth_stencil_passed = builder_->createBinOp(
        spv::OpLogicalAnd, type_bool_, depth_passed, stencil_passed);
    spv::Id z_fail_sample_mask_after_sample = z_fail_sample_mask;
    spv::Id stencil_fail_sample_mask_after_sample = stencil_fail_sample_mask;
    if (zpd_full_counters_) {
      // Remember the failures for the ZFail and StencilFail counters. Stencil
      // failure takes precedence over depth failure.
      spv::Id sample_bit = builder_->makeUintConstant(uint32_t(1) << i);
      z_fail_sample_mask_after_sample = builder_->createTriOp(
          spv::OpSelect, type_uint_,
          builder_->createBinOp(
              spv::OpLogicalAnd, type_bool_, stencil_passed,
              builder_->createUnaryOp(spv::OpLogicalNot, type_bool_,
                                      depth_passed)),
          builder_->createBinOp(spv::OpBitwiseOr, type_uint_,
                                z_fail_sample_mask, sample_bit),
          z_fail_sample_mask);
      stencil_fail_sample_mask_after_sample = builder_->createTriOp(
          spv::OpSelect, type_uint_,
          builder_->createUnaryOp(spv::OpLogicalNot, type_bool_,
                                  stencil_passed),
          builder_->createBinOp(spv::OpBitwiseOr, type_uint_,
                                stencil_fail_sample_mask, sample_bit),
          stencil_fail_sample_mask);
    }
    spv::Id new_sample_mask_after_sample = builder_->createTriOp(
        spv::OpSelect, type_uint_, depth_stencil_passed, new_sample_mask,
        builder_->createBinOp(spv::OpBitwiseAnd, type_uint_, new_sample_mask,
                              builder_->makeUintConstant(~(uint32_t(1) << i))));

    // Combine the new depth and the new stencil taking into account whether the
    // new depth should be written.
    spv::Id new_stencil_and_unconditional_new_depth = builder_->createQuadOp(
        spv::OpBitFieldInsert, type_uint_, new_stencil_and_old_depth,
        sample_depth24, const_uint_8, builder_->makeUintConstant(24));
    spv::Id new_depth_stencil = builder_->createTriOp(
        spv::OpSelect, type_uint_,
        builder_->createBinOp(spv::OpLogicalAnd, type_bool_,
                              depth_stencil_passed, depth_write),
        new_stencil_and_unconditional_new_depth, new_stencil_and_old_depth);

    // Write (or defer writing if the test is early, but may discard samples
    // later still) the new depth and stencil if they're different.
    spv::Id new_depth_stencil_different = builder_->createBinOp(
        spv::OpINotEqual, type_bool_, new_depth_stencil, old_depth_stencil);
    spv::Id new_depth_stencil_write_condition = spv::NoResult;
    if (is_early) {
      if (implicit_early_z_write_allowed) {
        new_sample_mask_after_sample = builder_->createTriOp(
            spv::OpSelect, type_uint_,
            builder_->createBinOp(spv::OpLogicalAnd, type_bool_,
                                  new_depth_stencil_different, not_early_write),
            builder_->createBinOp(
                spv::OpBitwiseOr, type_uint_, new_sample_mask_after_sample,
                builder_->makeUintConstant(uint32_t(1) << (4 + i))),
            new_sample_mask_after_sample);
        new_depth_stencil_write_condition =
            builder_->createBinOp(spv::OpLogicalAnd, type_bool_,
                                  new_depth_stencil_different, early_write);
      } else {
        // Always need to write late in this shader, as it may do something like
        // explicitly killing pixels.
        new_sample_mask_after_sample = builder_->createTriOp(
            spv::OpSelect, type_uint_, new_depth_stencil_different,
            builder_->createBinOp(
                spv::OpBitwiseOr, type_uint_, new_sample_mask_after_sample,
                builder_->makeUintConstant(uint32_t(1) << (4 + i))),
            new_sample_mask_after_sample);
      }
    } else {
      new_depth_stencil_write_condition = new_depth_stencil_different;
    }
    if (new_depth_stencil_write_condition != spv::NoResult) {
      SpirvBuilder::IfBuilder new_depth_stencil_write_if(
          new_depth_stencil_write_condition,
          spv::SelectionControlDontFlattenMask, *builder_);
      builder_->createStore(new_depth_stencil, sample_access_chain);
      new_depth_stencil_write_if.makeEndIf();
    }

    if_sample_covered.makeEndIf();
    new_sample_mask = if_sample_covered.createMergePhi(
        new_sample_mask_after_sample, new_sample_mask);
    if (zpd_full_counters_) {
      z_fail_sample_mask = if_sample_covered.createMergePhi(
          z_fail_sample_mask_after_sample, z_fail_sample_mask);
      stencil_fail_sample_mask = if_sample_covered.createMergePhi(
          stencil_fail_sample_mask_after_sample, stencil_fail_sample_mask);
    }
    if (is_early) {
      late_write_depth_stencil[i] =
          if_sample_covered.createMergePhi(new_depth_stencil, const_uint_0_);
    }
  }

  // Close the conditionals for whether depth / stencil testing is needed.
  if (block_any_sample_covered_merge) {
    builder_->createBranch(block_any_sample_covered_merge);
    spv::Block& block_any_sample_covered_end = *builder_->getBuildPoint();
    builder_->setBuildPoint(block_any_sample_covered_merge);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(new_sample_mask);
    id_vector_temp_.push_back(block_any_sample_covered_end.getId());
    id_vector_temp_.push_back(main_fsi_sample_mask_);
    id_vector_temp_.push_back(block_any_sample_covered_head->getId());
    new_sample_mask =
        builder_->createOp(spv::OpPhi, type_uint_, id_vector_temp_);
    if (zpd_full_counters_) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(z_fail_sample_mask);
      id_vector_temp_.push_back(block_any_sample_covered_end.getId());
      id_vector_temp_.push_back(const_uint_0_);
      id_vector_temp_.push_back(block_any_sample_covered_head->getId());
      z_fail_sample_mask =
          builder_->createOp(spv::OpPhi, type_uint_, id_vector_temp_);
      id_vector_temp_.clear();
      id_vector_temp_.push_back(stencil_fail_sample_mask);
      id_vector_temp_.push_back(block_any_sample_covered_end.getId());
      id_vector_temp_.push_back(const_uint_0_);
      id_vector_temp_.push_back(block_any_sample_covered_head->getId());
      stencil_fail_sample_mask =
          builder_->createOp(spv::OpPhi, type_uint_, id_vector_temp_);
    }
    if (is_early) {
      for (uint32_t i = 0; i < sample_count; ++i) {
        id_vector_temp_.clear();
        id_vector_temp_.push_back(late_write_depth_stencil[i]);
        id_vector_temp_.push_back(block_any_sample_covered_end.getId());
        id_vector_temp_.push_back(const_uint_0_);
        id_vector_temp_.push_back(block_any_sample_covered_head->getId());
        late_write_depth_stencil[i] =
            builder_->createOp(spv::OpPhi, type_uint_, id_vector_temp_);
      }
    }
  }
  if_depth_stencil_enabled.makeEndIf();
  main_fsi_sample_mask_ = if_depth_stencil_enabled.createMergePhi(
      new_sample_mask, main_fsi_sample_mask_);
  if (zpd_full_counters_) {
    main_fsi_z_fail_sample_mask_ = if_depth_stencil_enabled.createMergePhi(
        z_fail_sample_mask, const_uint_0_);
    main_fsi_stencil_fail_sample_mask_ =
        if_depth_stencil_enabled.createMergePhi(stencil_fail_sample_mask,
                                                const_uint_0_);
  }
  if (is_early) {
    for (uint32_t i = 0; i < sample_count; ++i) {
      main_fsi_late_write_depth_stencil_[i] =
          if_depth_stencil_enabled.createMergePhi(late_write_depth_stencil[i],
                                                  const_uint_0_);
    }
  }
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

std::array<spv::Id, 2> SpirvShaderTranslator::FSI_ClampAndPackColor(
    spv::Id color_float4, xenos::ColorRenderTargetFormat format) {
  bool rt_format_is_64bpp = (RenderTargetCache::AddPSIColorFormatFlags(format) &
                             RenderTargetCache::kPSIColorFormatFlag_64bpp) != 0;
  spv::Id unorm_round_offset_float = builder_->makeFloatConstant(0.5f);
  id_vector_temp_.clear();
  id_vector_temp_.resize(4, unorm_round_offset_float);
  spv::Id unorm_round_offset_float4 =
      builder_->makeCompositeConstant(type_float4_, id_vector_temp_);

  std::array<spv::Id, 2> packed{const_uint_0_, const_uint_0_};
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      packed[0] = FSI_PackUnitColor(color_float4, format);
      break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16: {
      spv::Id packed_2_10_10_10_float;
      std::array<spv::Id, 4> color_components;
      // RGB.
      for (uint32_t i = 0; i < 3; ++i) {
        color_components[i] = UnclampedFloat32To7e3(
            *builder_,
            builder_->createCompositeExtract(color_float4, type_float_, i),
            ext_inst_glsl_std_450_);
      }
      // Alpha.
      spv::Id alpha_scaled = builder_->createNoContractionBinOp(
          spv::OpFMul, type_float_,
          builder_->createTriBuiltinCall(
              type_float_, ext_inst_glsl_std_450_, GLSLstd450NClamp,
              builder_->createCompositeExtract(color_float4, type_float_, 3),
              const_float_0_, const_float_1_),
          builder_->makeFloatConstant(3.0f));
      spv::Id alpha_offset = builder_->createNoContractionBinOp(
          spv::OpFAdd, type_float_, alpha_scaled, unorm_round_offset_float);
      color_components[3] =
          builder_->createUnaryOp(spv::OpConvertFToU, type_uint_, alpha_offset);
      // Pack.
      packed_2_10_10_10_float = color_components[0];
      spv::Id rgb_width = builder_->makeUintConstant(10);
      for (uint32_t i = 1; i < 3; ++i) {
        packed_2_10_10_10_float = builder_->createQuadOp(
            spv::OpBitFieldInsert, type_uint_, packed_2_10_10_10_float,
            color_components[i], builder_->makeUintConstant(10 * i), rgb_width);
      }
      packed_2_10_10_10_float = builder_->createQuadOp(
          spv::OpBitFieldInsert, type_uint_, packed_2_10_10_10_float,
          color_components[3], builder_->makeUintConstant(30),
          builder_->makeUintConstant(2));
      packed[0] = packed_2_10_10_10_float;
    } break;
    case xenos::ColorRenderTargetFormat::k_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16: {
      std::array<spv::Id, 2> packed_16{const_uint_0_, const_uint_0_};
      id_vector_temp_.clear();
      id_vector_temp_.resize(4, builder_->makeFloatConstant(-32.0f));
      spv::Id const_float4_min =
          builder_->makeCompositeConstant(type_float4_, id_vector_temp_);
      id_vector_temp_.clear();
      id_vector_temp_.resize(4,
                             builder_->makeFloatConstant(32767.0f / 1024.0f));
      spv::Id const_float4_max =
          builder_->makeCompositeConstant(type_float4_, id_vector_temp_);
      // NaN clamps by its sign like infinity, +NaN to 0x7FFF, -NaN to 0x8000.
      id_vector_temp_.clear();
      id_vector_temp_.resize(4, builder_->makeUintConstant(UINT32_C(1) << 31));
      spv::Id const_uint4_sign =
          builder_->makeCompositeConstant(type_uint4_, id_vector_temp_);
      id_vector_temp_.clear();
      id_vector_temp_.resize(4, builder_->makeUintConstant(0x7F800000));
      spv::Id const_uint4_infinity =
          builder_->makeCompositeConstant(type_uint4_, id_vector_temp_);
      id_vector_temp_.clear();
      spv::Id color_signed_infinity = builder_->createUnaryOp(
          spv::OpBitcast, type_float4_,
          builder_->createBinOp(
              spv::OpBitwiseOr, type_uint4_,
              builder_->createBinOp(
                  spv::OpBitwiseAnd, type_uint4_,
                  builder_->createUnaryOp(spv::OpBitcast, type_uint4_,
                                          color_float4),
                  const_uint4_sign),
              const_uint4_infinity));
      spv::Id color_scaled = builder_->createNoContractionBinOp(
          spv::OpVectorTimesScalar, type_float4_,
          builder_->createTriBuiltinCall(
              type_float4_, ext_inst_glsl_std_450_, GLSLstd450FClamp,
              builder_->createTriOp(
                  spv::OpSelect, type_float4_,
                  builder_->createUnaryOp(spv::OpIsNan, type_bool4_,
                                          color_float4),
                  color_signed_infinity, color_float4),
              const_float4_min, const_float4_max),
          builder_->makeFloatConstant(1024.0f));
      // Rounded half up (-0.5 packs to 0, -32 to 0x8000).
      spv::Id color_offset = builder_->createUnaryBuiltinCall(
          type_float4_, ext_inst_glsl_std_450_, GLSLstd450Floor,
          builder_->createNoContractionBinOp(spv::OpFAdd, type_float4_,
                                             color_scaled,
                                             unorm_round_offset_float4));
      spv::Id color_uint4 = builder_->createUnaryOp(
          spv::OpBitcast, type_uint4_,
          builder_->createUnaryOp(spv::OpConvertFToS, type_int4_,
                                  color_offset));
      spv::Id component_offset_width = builder_->makeUintConstant(16);
      // The high dword only exists on the 64bpp formats.
      for (uint32_t i = 0; i < (rt_format_is_64bpp ? 2u : 1u); ++i) {
        packed_16[i] = builder_->createQuadOp(
            spv::OpBitFieldInsert, type_uint_,
            builder_->createCompositeExtract(color_uint4, type_uint_, 2 * i),
            builder_->createCompositeExtract(color_uint4, type_uint_,
                                             2 * i + 1),
            component_offset_width, component_offset_width);
      }
      packed = packed_16;
    } break;
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT: {
      std::array<spv::Id, 2> packed_16_float{const_uint_0_, const_uint_0_};
      // The high dword only exists on the 64bpp formats.
      for (uint32_t i = 0; i < (rt_format_is_64bpp ? 2u : 1u); ++i) {
        uint_vector_temp_.clear();
        uint_vector_temp_.push_back(2 * i);
        uint_vector_temp_.push_back(2 * i + 1);
        packed_16_float[i] = PackFloat16x2ExtendedRange(
            builder_->createRvalueSwizzle(spv::NoPrecision, type_float2_,
                                          color_float4, uint_vector_temp_));
      }
      packed = packed_16_float;
    } break;
    // k_32_FLOAT, k_32_32_FLOAT and anything undefined.
    default: {
      std::array<spv::Id, 2> packed_32_float{const_uint_0_, const_uint_0_};
      // The high dword only exists on the 64bpp formats.
      for (uint32_t i = 0; i < (rt_format_is_64bpp ? 2u : 1u); ++i) {
        packed_32_float[i] = builder_->createUnaryOp(
            spv::OpBitcast, type_uint_,
            builder_->createCompositeExtract(color_float4, type_float_, i));
      }
      packed = packed_32_float;
    } break;
  }
  return packed;
}

std::array<spv::Id, 4> SpirvShaderTranslator::FSI_UnpackColor(
    std::array<spv::Id, 2> color_packed,
    xenos::ColorRenderTargetFormat format) {
  // The FSI_BlendsInFixed10 formats are unpacked by FSI_UnpackToFixed10.
  assert_false(FSI_BlendsInFixed10(format));
  std::array<spv::Id, 4> unpacked{const_float_0_, const_float_0_,
                                  const_float_0_, const_float_1_};
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16: {
      std::array<spv::Id, 4> unpacked_2_10_10_10_float;
      spv::Id rgb_width = builder_->makeUintConstant(10);
      for (uint32_t i = 0; i < 3; ++i) {
        unpacked_2_10_10_10_float[i] = Float7e3To32(
            *builder_,
            builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint_, color_packed[0],
                builder_->makeUintConstant(10 * i), rgb_width),
            0, false, ext_inst_glsl_std_450_);
      }
      unpacked_2_10_10_10_float[3] = builder_->createNoContractionBinOp(
          spv::OpFMul, type_float_,
          builder_->createUnaryOp(
              spv::OpConvertUToF, type_float_,
              builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_,
                                    color_packed[0],
                                    builder_->makeUintConstant(30),
                                    builder_->makeUintConstant(2))),
          builder_->makeFloatConstant(1.0f / 3.0f));
      unpacked = unpacked_2_10_10_10_float;
    } break;
    case xenos::ColorRenderTargetFormat::k_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16: {
      const uint32_t i =
          format == xenos::ColorRenderTargetFormat::k_16_16_16_16 ? 1 : 0;
      std::array<std::array<spv::Id, 4>, 2> unpacked_16;
      unpacked_16[0][2] = const_float_0_;
      unpacked_16[0][3] = const_float_1_;
      spv::Id component_width = builder_->makeUintConstant(16);
      // 10 fractional bits. Keep negative values below -1.
      spv::Id component_scale = builder_->makeFloatConstant(1.0f / 1024.0f);
      std::array<spv::Id, 2> color_packed_signed;
      for (uint32_t j = 0; j <= i; ++j) {
        color_packed_signed[j] =
            builder_->createUnaryOp(spv::OpBitcast, type_int_, color_packed[j]);
      }
      for (uint32_t j = 0; j < uint32_t(i ? 4 : 2); ++j) {
        spv::Id component = builder_->createNoContractionBinOp(
            spv::OpFMul, type_float_,
            builder_->createUnaryOp(
                spv::OpConvertSToF, type_float_,
                builder_->createTriOp(spv::OpBitFieldSExtract, type_int_,
                                      color_packed_signed[j >> 1],
                                      builder_->makeUintConstant(16 * (j & 1)),
                                      component_width)),
            component_scale);
        unpacked_16[i][j] = component;
      }
      unpacked = unpacked_16[i];
    } break;
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT: {
      const uint32_t i =
          format == xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT ? 1 : 0;
      std::array<std::array<spv::Id, 4>, 2> unpacked_16_float;
      unpacked_16_float[0][2] = const_float_0_;
      unpacked_16_float[0][3] = const_float_1_;
      for (uint32_t j = 0; j <= i; ++j) {
        spv::Id components_float2 =
            UnpackFloat16x2ExtendedRange(color_packed[j]);
        for (uint32_t k = 0; k < 2; ++k) {
          unpacked_16_float[i][2 * j + k] = builder_->createCompositeExtract(
              components_float2, type_float_, k);
        }
      }
      unpacked = unpacked_16_float[i];
    } break;
    // k_32_FLOAT, k_32_32_FLOAT and anything undefined.
    default: {
      const uint32_t i =
          format == xenos::ColorRenderTargetFormat::k_32_32_FLOAT ? 1 : 0;
      std::array<std::array<spv::Id, 4>, 2> unpacked_32_float;
      unpacked_32_float[0][1] = const_float_0_;
      unpacked_32_float[0][2] = const_float_0_;
      unpacked_32_float[0][3] = const_float_1_;
      unpacked_32_float[1][2] = const_float_0_;
      unpacked_32_float[1][3] = const_float_1_;
      for (uint32_t j = 0; j <= i; ++j) {
        unpacked_32_float[i][j] = builder_->createUnaryOp(
            spv::OpBitcast, type_float_, color_packed[j]);
      }
      unpacked = unpacked_32_float[i];
    } break;
  }
  return unpacked;
}

spv::Id SpirvShaderTranslator::FSI_FlushNaNClampAndInBlending(
    spv::Id color_or_alpha, spv::Id is_fixed_point, spv::Id min_value,
    spv::Id max_value) {
  spv::Id color_or_alpha_type = builder_->getTypeId(color_or_alpha);
  uint32_t component_count =
      uint32_t(builder_->getNumTypeConstituents(color_or_alpha_type));
  assert_true(builder_->isScalarType(color_or_alpha_type) ||
              builder_->isVectorType(color_or_alpha_type));
  assert_true(
      builder_->isFloatType(builder_->getScalarTypeId(color_or_alpha_type)));
  assert_true(builder_->getTypeId(min_value) == color_or_alpha_type);
  assert_true(builder_->getTypeId(max_value) == color_or_alpha_type);

  SpirvBuilder::IfBuilder if_fixed_point(
      is_fixed_point, spv::SelectionControlDontFlattenMask, *builder_);
  spv::Id color_or_alpha_clamped;
  {
    // Flush NaN to 0 even for signed (NMax would flush it to the minimum
    // value).
    color_or_alpha_clamped = builder_->createTriBuiltinCall(
        color_or_alpha_type, ext_inst_glsl_std_450_, GLSLstd450FClamp,
        builder_->createTriOp(
            spv::OpSelect, color_or_alpha_type,
            builder_->createUnaryOp(spv::OpIsNan,
                                    type_bool_vectors_[component_count - 1],
                                    color_or_alpha),
            const_float_vectors_0_[component_count - 1], color_or_alpha),
        min_value, max_value);
  }
  if_fixed_point.makeEndIf();

  return if_fixed_point.createMergePhi(color_or_alpha_clamped, color_or_alpha);
}

spv::Id SpirvShaderTranslator::FSI_ApplyColorBlendFactor(
    spv::Id value, spv::Id is_fixed_point, spv::Id clamp_min_value,
    spv::Id clamp_max_value, spv::Id factor, spv::Id source_color,
    spv::Id source_alpha, spv::Id dest_color, spv::Id dest_alpha,
    spv::Id constant_color, spv::Id constant_alpha) {
  // If the factor is zero, don't use it in the multiplication at all, so that
  // infinity and NaN are not potentially involved in the multiplication.
  // Calculate the condition before the selection merge, which must be the
  // penultimate instruction in the block.
  SpirvBuilder::IfBuilder factor_not_zero_if(
      builder_->createBinOp(
          spv::OpINotEqual, type_bool_, factor,
          builder_->makeUintConstant(uint32_t(xenos::BlendFactor::kZero))),
      spv::SelectionControlDontFlattenMask, *builder_);

  // Non-zero factor case.

  spv::Block& block_factor_head = *builder_->getBuildPoint();
  spv::Block& block_factor_one = builder_->makeNewBlock();
  std::array<spv::Block*, 3> color_factor_blocks;
  std::array<spv::Block*, 3> one_minus_color_factor_blocks;
  std::array<spv::Block*, 3> alpha_factor_blocks;
  std::array<spv::Block*, 3> one_minus_alpha_factor_blocks;
  color_factor_blocks[0] = &builder_->makeNewBlock();
  one_minus_color_factor_blocks[0] = &builder_->makeNewBlock();
  alpha_factor_blocks[0] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[0] = &builder_->makeNewBlock();
  color_factor_blocks[1] = &builder_->makeNewBlock();
  one_minus_color_factor_blocks[1] = &builder_->makeNewBlock();
  alpha_factor_blocks[1] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[1] = &builder_->makeNewBlock();
  color_factor_blocks[2] = &builder_->makeNewBlock();
  one_minus_color_factor_blocks[2] = &builder_->makeNewBlock();
  alpha_factor_blocks[2] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[2] = &builder_->makeNewBlock();
  spv::Block& block_factor_source_alpha_saturate = builder_->makeNewBlock();
  spv::Block& block_factor_merge = builder_->makeNewBlock();
  builder_->createSelectionMerge(&block_factor_merge,
                                 spv::SelectionControlDontFlattenMask);
  {
    std::unique_ptr<spv::Instruction> factor_switch_op =
        std::make_unique<spv::Instruction>(spv::OpSwitch);
    factor_switch_op->addIdOperand(factor);
    // Make one the default factor.
    factor_switch_op->addIdOperand(block_factor_one.getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kSrcColor));
    factor_switch_op->addIdOperand(color_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusSrcColor));
    factor_switch_op->addIdOperand(one_minus_color_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kSrcAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusSrcAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kDstColor));
    factor_switch_op->addIdOperand(color_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusDstColor));
    factor_switch_op->addIdOperand(one_minus_color_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kDstAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusDstAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kConstantColor));
    factor_switch_op->addIdOperand(color_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusConstantColor));
    factor_switch_op->addIdOperand(one_minus_color_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kConstantAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusConstantAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kSrcAlphaSaturate));
    factor_switch_op->addIdOperand(block_factor_source_alpha_saturate.getId());
    builder_->getBuildPoint()->addInstruction(std::move(factor_switch_op));
  }
  block_factor_one.addPredecessor(&block_factor_head);
  for (uint32_t i = 0; i < 3; ++i) {
    color_factor_blocks[i]->addPredecessor(&block_factor_head);
    one_minus_color_factor_blocks[i]->addPredecessor(&block_factor_head);
    alpha_factor_blocks[i]->addPredecessor(&block_factor_head);
    one_minus_alpha_factor_blocks[i]->addPredecessor(&block_factor_head);
  }
  block_factor_source_alpha_saturate.addPredecessor(&block_factor_head);

  // kOne
  builder_->setBuildPoint(&block_factor_one);
  // The result is the value itself.
  builder_->createBranch(&block_factor_merge);

  // k[OneMinus]Src/Dest/ConstantColor/Alpha
  std::array<spv::Id, 3> color_factors = {
      source_color,
      dest_color,
      constant_color,
  };
  std::array<spv::Id, 3> alpha_factors = {
      source_alpha,
      dest_alpha,
      constant_alpha,
  };
  std::array<spv::Id, 3> color_factor_results;
  std::array<spv::Id, 3> one_minus_color_factor_results;
  std::array<spv::Id, 3> alpha_factor_results;
  std::array<spv::Id, 3> one_minus_alpha_factor_results;
  for (uint32_t i = 0; i < 3; ++i) {
    spv::Id color_factor = color_factors[i];
    spv::Id alpha_factor = alpha_factors[i];

    // kSrc/Dst/ConstantColor
    {
      builder_->setBuildPoint(color_factor_blocks[i]);
      color_factor_results[i] = builder_->createNoContractionBinOp(
          spv::OpFMul, type_float3_, value, color_factor);
      builder_->createBranch(&block_factor_merge);
    }

    // kOneMinusSrc/Dst/ConstantColor
    {
      builder_->setBuildPoint(one_minus_color_factor_blocks[i]);
      one_minus_color_factor_results[i] = builder_->createNoContractionBinOp(
          spv::OpFMul, type_float3_, value,
          builder_->createNoContractionBinOp(spv::OpFSub, type_float3_,
                                             const_float3_1_, color_factor));
      builder_->createBranch(&block_factor_merge);
    }

    // kSrc/Dst/ConstantAlpha
    {
      builder_->setBuildPoint(alpha_factor_blocks[i]);
      alpha_factor_results[i] = builder_->createNoContractionBinOp(
          spv::OpVectorTimesScalar, type_float3_, value, alpha_factor);
      builder_->createBranch(&block_factor_merge);
    }

    // kOneMinusSrc/Dst/ConstantAlpha
    {
      builder_->setBuildPoint(one_minus_alpha_factor_blocks[i]);
      one_minus_alpha_factor_results[i] = builder_->createNoContractionBinOp(
          spv::OpVectorTimesScalar, type_float3_, value,
          builder_->createNoContractionBinOp(spv::OpFSub, type_float_,
                                             const_float_1_, alpha_factor));
      builder_->createBranch(&block_factor_merge);
    }
  }

  // kSrcAlphaSaturate
  spv::Id result_source_alpha_saturate;
  {
    builder_->setBuildPoint(&block_factor_source_alpha_saturate);
    result_source_alpha_saturate = builder_->createNoContractionBinOp(
        spv::OpVectorTimesScalar, type_float3_, value,
        builder_->createBinBuiltinCall(
            type_float_, ext_inst_glsl_std_450_, GLSLstd450NMin, source_alpha,
            builder_->createNoContractionBinOp(spv::OpFSub, type_float_,
                                               const_float_1_, dest_alpha)));
    builder_->createBranch(&block_factor_merge);
  }

  // Select the term for the non-zero factor.
  builder_->setBuildPoint(&block_factor_merge);
  id_vector_temp_.clear();
  id_vector_temp_.reserve(2 * 14);
  id_vector_temp_.push_back(value);
  id_vector_temp_.push_back(block_factor_one.getId());
  for (uint32_t i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(color_factor_results[i]);
    id_vector_temp_.push_back(color_factor_blocks[i]->getId());
    id_vector_temp_.push_back(one_minus_color_factor_results[i]);
    id_vector_temp_.push_back(one_minus_color_factor_blocks[i]->getId());
    id_vector_temp_.push_back(alpha_factor_results[i]);
    id_vector_temp_.push_back(alpha_factor_blocks[i]->getId());
    id_vector_temp_.push_back(one_minus_alpha_factor_results[i]);
    id_vector_temp_.push_back(one_minus_alpha_factor_blocks[i]->getId());
  }
  id_vector_temp_.push_back(result_source_alpha_saturate);
  id_vector_temp_.push_back(block_factor_source_alpha_saturate.getId());
  spv::Id result_unclamped =
      builder_->createOp(spv::OpPhi, type_float3_, id_vector_temp_);
  spv::Id result = FSI_FlushNaNClampAndInBlending(
      result_unclamped, is_fixed_point, clamp_min_value, clamp_max_value);

  factor_not_zero_if.makeEndIf();

  // Make the result zero if the factor is zero.
  return factor_not_zero_if.createMergePhi(result, const_float3_0_);
}

spv::Id SpirvShaderTranslator::FSI_ApplyAlphaBlendFactor(
    spv::Id value, spv::Id is_fixed_point, spv::Id clamp_min_value,
    spv::Id clamp_max_value, spv::Id factor, spv::Id source_alpha,
    spv::Id dest_alpha, spv::Id constant_alpha) {
  // If the factor is zero, don't use it in the multiplication at all, so that
  // infinity and NaN are not potentially involved in the multiplication.
  // Calculate the condition before the selection merge, which must be the
  // penultimate instruction in the block.
  SpirvBuilder::IfBuilder factor_not_zero_if(
      builder_->createBinOp(
          spv::OpINotEqual, type_bool_, factor,
          builder_->makeUintConstant(uint32_t(xenos::BlendFactor::kZero))),
      spv::SelectionControlDontFlattenMask, *builder_);

  // Non-zero factor case.

  spv::Block& block_factor_head = *builder_->getBuildPoint();
  spv::Block& block_factor_one = builder_->makeNewBlock();
  std::array<spv::Block*, 3> alpha_factor_blocks;
  std::array<spv::Block*, 3> one_minus_alpha_factor_blocks;
  alpha_factor_blocks[0] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[0] = &builder_->makeNewBlock();
  alpha_factor_blocks[1] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[1] = &builder_->makeNewBlock();
  alpha_factor_blocks[2] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[2] = &builder_->makeNewBlock();
  spv::Block& block_factor_source_alpha_saturate = builder_->makeNewBlock();
  spv::Block& block_factor_merge = builder_->makeNewBlock();
  builder_->createSelectionMerge(&block_factor_merge,
                                 spv::SelectionControlDontFlattenMask);
  {
    std::unique_ptr<spv::Instruction> factor_switch_op =
        std::make_unique<spv::Instruction>(spv::OpSwitch);
    factor_switch_op->addIdOperand(factor);
    // Make one the default factor.
    factor_switch_op->addIdOperand(block_factor_one.getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kSrcColor));
    factor_switch_op->addIdOperand(alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusSrcColor));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kSrcAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusSrcAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kDstColor));
    factor_switch_op->addIdOperand(alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusDstColor));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kDstAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusDstAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kConstantColor));
    factor_switch_op->addIdOperand(alpha_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusConstantColor));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kConstantAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kOneMinusConstantAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        int32_t(xenos::BlendFactor::kSrcAlphaSaturate));
    factor_switch_op->addIdOperand(block_factor_source_alpha_saturate.getId());
    builder_->getBuildPoint()->addInstruction(std::move(factor_switch_op));
  }
  block_factor_one.addPredecessor(&block_factor_head);
  for (uint32_t i = 0; i < 3; ++i) {
    alpha_factor_blocks[i]->addPredecessor(&block_factor_head);
    one_minus_alpha_factor_blocks[i]->addPredecessor(&block_factor_head);
  }
  block_factor_source_alpha_saturate.addPredecessor(&block_factor_head);

  // kOne
  builder_->setBuildPoint(&block_factor_one);
  // The result is the value itself.
  builder_->createBranch(&block_factor_merge);

  // k[OneMinus]Src/Dest/ConstantColor/Alpha
  std::array<spv::Id, 3> alpha_factors = {
      source_alpha,
      dest_alpha,
      constant_alpha,
  };
  std::array<spv::Id, 3> alpha_factor_results;
  std::array<spv::Id, 3> one_minus_alpha_factor_results;
  for (uint32_t i = 0; i < 3; ++i) {
    spv::Id alpha_factor = alpha_factors[i];

    // kSrc/Dst/ConstantColor/Alpha
    {
      builder_->setBuildPoint(alpha_factor_blocks[i]);
      alpha_factor_results[i] = builder_->createNoContractionBinOp(
          spv::OpFMul, type_float_, value, alpha_factor);
      builder_->createBranch(&block_factor_merge);
    }

    // kOneMinusSrc/Dst/ConstantColor/Alpha
    {
      builder_->setBuildPoint(one_minus_alpha_factor_blocks[i]);
      one_minus_alpha_factor_results[i] = builder_->createNoContractionBinOp(
          spv::OpFMul, type_float_, value,
          builder_->createNoContractionBinOp(spv::OpFSub, type_float_,
                                             const_float_1_, alpha_factor));
      builder_->createBranch(&block_factor_merge);
    }
  }

  // kSrcAlphaSaturate
  spv::Id result_source_alpha_saturate;
  {
    builder_->setBuildPoint(&block_factor_source_alpha_saturate);
    result_source_alpha_saturate = builder_->createNoContractionBinOp(
        spv::OpFMul, type_float_, value,
        builder_->createBinBuiltinCall(
            type_float_, ext_inst_glsl_std_450_, GLSLstd450NMin, source_alpha,
            builder_->createNoContractionBinOp(spv::OpFSub, type_float_,
                                               const_float_1_, dest_alpha)));
    builder_->createBranch(&block_factor_merge);
  }

  // Select the term for the non-zero factor.
  builder_->setBuildPoint(&block_factor_merge);
  id_vector_temp_.clear();
  id_vector_temp_.reserve(2 * 8);
  id_vector_temp_.push_back(value);
  id_vector_temp_.push_back(block_factor_one.getId());
  for (uint32_t i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(alpha_factor_results[i]);
    id_vector_temp_.push_back(alpha_factor_blocks[i]->getId());
    id_vector_temp_.push_back(one_minus_alpha_factor_results[i]);
    id_vector_temp_.push_back(one_minus_alpha_factor_blocks[i]->getId());
  }
  id_vector_temp_.push_back(result_source_alpha_saturate);
  id_vector_temp_.push_back(block_factor_source_alpha_saturate.getId());
  spv::Id result_unclamped =
      builder_->createOp(spv::OpPhi, type_float_, id_vector_temp_);
  spv::Id result = FSI_FlushNaNClampAndInBlending(
      result_unclamped, is_fixed_point, clamp_min_value, clamp_max_value);

  factor_not_zero_if.makeEndIf();

  // Make the result zero if the factor is zero.
  return factor_not_zero_if.createMergePhi(result, const_float_0_);
}

spv::Id SpirvShaderTranslator::FSI_BlendColorOrAlphaWithUnclampedResult(
    spv::Id is_fixed_point, spv::Id clamp_min_value, spv::Id clamp_max_value,
    spv::Id source_color_clamped, spv::Id source_alpha_clamped,
    spv::Id dest_color, spv::Id dest_alpha, spv::Id constant_color_clamped,
    spv::Id constant_alpha_clamped, spv::Id equation, spv::Id source_factor,
    spv::Id dest_factor) {
  bool is_alpha = source_color_clamped == spv::NoResult;
  assert_false(!is_alpha && (dest_color == spv::NoResult ||
                             constant_color_clamped == spv::NoResult));
  assert_false(is_alpha && (dest_color != spv::NoResult ||
                            constant_color_clamped != spv::NoResult));
  spv::Id value_type = is_alpha ? type_float_ : type_float3_;

  // Apply blend factors to source and destination first.
  // Note: Unlike Vulkan's VK_BLEND_OP_MIN/MAX which ignore blend factors,
  // the Xbox 360 applies blend factors before the min/max operation.
  // So we apply factors unconditionally, then switch on the equation.
  spv::Id term_source, term_dest;
  if (is_alpha) {
    term_source = FSI_ApplyAlphaBlendFactor(
        source_alpha_clamped, is_fixed_point, clamp_min_value, clamp_max_value,
        source_factor, source_alpha_clamped, dest_alpha,
        constant_alpha_clamped);
    term_dest = FSI_ApplyAlphaBlendFactor(
        dest_alpha, is_fixed_point, clamp_min_value, clamp_max_value,
        dest_factor, source_alpha_clamped, dest_alpha, constant_alpha_clamped);
  } else {
    term_source = FSI_ApplyColorBlendFactor(
        source_color_clamped, is_fixed_point, clamp_min_value, clamp_max_value,
        source_factor, source_color_clamped, source_alpha_clamped, dest_color,
        dest_alpha, constant_color_clamped, constant_alpha_clamped);
    term_dest = FSI_ApplyColorBlendFactor(
        dest_color, is_fixed_point, clamp_min_value, clamp_max_value,
        dest_factor, source_color_clamped, source_alpha_clamped, dest_color,
        dest_alpha, constant_color_clamped, constant_alpha_clamped);
  }

  // Now switch on the blend equation to combine the factored terms.
  spv::Block& block_equation_head = *builder_->getBuildPoint();
  spv::Block& block_equation_add = builder_->makeNewBlock();
  spv::Block& block_equation_subtract = builder_->makeNewBlock();
  spv::Block& block_equation_rev_subtract = builder_->makeNewBlock();
  spv::Block& block_equation_min = builder_->makeNewBlock();
  spv::Block& block_equation_max = builder_->makeNewBlock();
  spv::Block& block_equation_merge = builder_->makeNewBlock();
  builder_->createSelectionMerge(&block_equation_merge,
                                 spv::SelectionControlDontFlattenMask);
  {
    std::unique_ptr<spv::Instruction> equation_switch_op =
        std::make_unique<spv::Instruction>(spv::OpSwitch);
    equation_switch_op->addIdOperand(equation);
    // Make addition the default.
    equation_switch_op->addIdOperand(block_equation_add.getId());
    equation_switch_op->addImmediateOperand(int32_t(xenos::BlendOp::kSubtract));
    equation_switch_op->addIdOperand(block_equation_subtract.getId());
    equation_switch_op->addImmediateOperand(
        int32_t(xenos::BlendOp::kRevSubtract));
    equation_switch_op->addIdOperand(block_equation_rev_subtract.getId());
    equation_switch_op->addImmediateOperand(int32_t(xenos::BlendOp::kMin));
    equation_switch_op->addIdOperand(block_equation_min.getId());
    equation_switch_op->addImmediateOperand(int32_t(xenos::BlendOp::kMax));
    equation_switch_op->addIdOperand(block_equation_max.getId());
    builder_->getBuildPoint()->addInstruction(std::move(equation_switch_op));
  }
  block_equation_add.addPredecessor(&block_equation_head);
  block_equation_subtract.addPredecessor(&block_equation_head);
  block_equation_rev_subtract.addPredecessor(&block_equation_head);
  block_equation_min.addPredecessor(&block_equation_head);
  block_equation_max.addPredecessor(&block_equation_head);

  // Addition case (default).
  builder_->setBuildPoint(&block_equation_add);
  spv::Id result_add = builder_->createNoContractionBinOp(
      spv::OpFAdd, value_type, term_source, term_dest);
  builder_->createBranch(&block_equation_merge);

  // Subtraction case.
  builder_->setBuildPoint(&block_equation_subtract);
  spv::Id result_subtract = builder_->createNoContractionBinOp(
      spv::OpFSub, value_type, term_source, term_dest);
  builder_->createBranch(&block_equation_merge);

  // Reverse subtraction case.
  builder_->setBuildPoint(&block_equation_rev_subtract);
  spv::Id result_rev_subtract = builder_->createNoContractionBinOp(
      spv::OpFSub, value_type, term_dest, term_source);
  builder_->createBranch(&block_equation_merge);

  // Min case.
  builder_->setBuildPoint(&block_equation_min);
  spv::Id result_min =
      builder_->createBinBuiltinCall(value_type, ext_inst_glsl_std_450_,
                                     GLSLstd450FMin, term_source, term_dest);
  builder_->createBranch(&block_equation_merge);

  // Max case.
  builder_->setBuildPoint(&block_equation_max);
  spv::Id result_max =
      builder_->createBinBuiltinCall(value_type, ext_inst_glsl_std_450_,
                                     GLSLstd450FMax, term_source, term_dest);
  builder_->createBranch(&block_equation_merge);

  // Merge and create phi for the result.
  builder_->setBuildPoint(&block_equation_merge);
  id_vector_temp_.clear();
  id_vector_temp_.push_back(result_add);
  id_vector_temp_.push_back(block_equation_add.getId());
  id_vector_temp_.push_back(result_subtract);
  id_vector_temp_.push_back(block_equation_subtract.getId());
  id_vector_temp_.push_back(result_rev_subtract);
  id_vector_temp_.push_back(block_equation_rev_subtract.getId());
  id_vector_temp_.push_back(result_min);
  id_vector_temp_.push_back(block_equation_min.getId());
  id_vector_temp_.push_back(result_max);
  id_vector_temp_.push_back(block_equation_max.getId());
  spv::Id result_unclamped =
      builder_->createOp(spv::OpPhi, value_type, id_vector_temp_);

  return FSI_FlushNaNClampAndInBlending(result_unclamped, is_fixed_point,
                                        clamp_min_value, clamp_max_value);
}

bool SpirvShaderTranslator::FSI_BlendsInFixed10(
    xenos::ColorRenderTargetFormat format) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      return true;
    default:
      return false;
  }
}

bool SpirvShaderTranslator::FSI_Fixed10Is8bpc(
    xenos::ColorRenderTargetFormat format) {
  assert_true(FSI_BlendsInFixed10(format));
  return format == xenos::ColorRenderTargetFormat::k_8_8_8_8 ||
         format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA;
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

spv::Id SpirvShaderTranslator::FSI_Widen8To10(spv::Id value) {
  spv::Id type = builder_->getTypeId(value);
  return builder_->createBinOp(
      spv::OpBitwiseOr, type,
      builder_->createBinOp(spv::OpShiftLeftLogical, type, value,
                            builder_->smearUintConstant(2, type)),
      builder_->createBinOp(spv::OpShiftRightLogical, type, value,
                            builder_->smearUintConstant(6, type)));
}

spv::Id SpirvShaderTranslator::FSI_Gamma8ToLinear10(spv::Id gamma) {
  auto below = [&](uint32_t threshold) {
    return builder_->createBinOp(
        spv::OpULessThan, type_bool3_, gamma,
        builder_->smearUintConstant(threshold, type_uint3_));
  };
  // Each segment scaled back by its shift, plus the bits the shift dropped.
  spv::Id below_64 = below(64), below_96 = below(96), below_192 = below(192);
  auto select = [&](uint32_t value_64, uint32_t value_96, uint32_t value_192,
                    uint32_t value_256) {
    spv::Id value = builder_->createTriOp(
        spv::OpSelect, type_uint3_, below_192,
        builder_->smearUintConstant(value_192, type_uint3_),
        builder_->smearUintConstant(value_256, type_uint3_));
    value = builder_->createTriOp(
        spv::OpSelect, type_uint3_, below_96,
        builder_->smearUintConstant(value_96, type_uint3_), value);
    return builder_->createTriOp(
        spv::OpSelect, type_uint3_, below_64,
        builder_->smearUintConstant(value_64, type_uint3_), value);
  };
  spv::Id shift = select(0, 1, 2, 3);
  spv::Id linear = builder_->createBinOp(
      spv::OpISub, type_uint3_,
      builder_->createBinOp(spv::OpShiftLeftLogical, type_uint3_, gamma, shift),
      select(0, 64, 256, 1024));
  return builder_->createBinOp(
      spv::OpIAdd, type_uint3_, linear,
      builder_->createBinOp(spv::OpShiftRightLogical, type_uint3_,
                            builder_->createBinOp(spv::OpShiftLeftLogical,
                                                  type_uint3_, linear, shift),
                            builder_->smearUintConstant(10, type_uint3_)));
}

spv::Id SpirvShaderTranslator::FSI_SourceToFixed10(
    spv::Id color, xenos::ColorRenderTargetFormat format) {
  assert_true(FSI_BlendsInFixed10(format));
  uint_vector_temp_.clear();
  uint_vector_temp_.push_back(0);
  uint_vector_temp_.push_back(1);
  uint_vector_temp_.push_back(2);
  spv::Id rgb = builder_->createRvalueSwizzle(spv::NoPrecision, type_float3_,
                                              color, uint_vector_temp_);
  spv::Id alpha = builder_->createCompositeExtract(color, type_float_, 3);
  spv::Id rgb10, alpha10;
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
      rgb10 = FSI_Widen8To10(FloatToUnorm(rgb, 8));
      alpha10 = FSI_Widen8To10(FloatToUnorm(alpha, 8));
      break;
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      // Through the stored gamma, then back to linear.
      rgb10 = FSI_Gamma8ToLinear10(
          Linear10ToPWLGamma8(*builder_, FloatToUnorm(rgb, 10)));
      alpha10 = FSI_Widen8To10(FloatToUnorm(alpha, 8));
      break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      rgb10 = FloatToUnorm(rgb, 10);
      alpha10 =
          builder_->createBinOp(spv::OpIMul, type_uint_, FloatToUnorm(alpha, 2),
                                builder_->makeUintConstant(0x155));
      break;
    default:
      // AS_10_10_10_10 keeps the source alpha at 10 bits.
      rgb10 = FloatToUnorm(rgb, 10);
      alpha10 = FloatToUnorm(alpha, 10);
      break;
  }
  id_vector_temp_.clear();
  for (uint32_t i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(
        builder_->createCompositeExtract(rgb10, type_uint_, i));
  }
  id_vector_temp_.push_back(alpha10);
  return builder_->createCompositeConstruct(type_uint4_, id_vector_temp_);
}

spv::Id SpirvShaderTranslator::FSI_UnpackToFixed10(
    spv::Id packed, xenos::ColorRenderTargetFormat format) {
  bool is_8bpc = FSI_Fixed10Is8bpc(format);
  uint32_t width = is_8bpc ? 8 : 10;
  spv::Id width_id = builder_->makeUintConstant(width);
  id_vector_temp_.clear();
  for (uint32_t i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(
        builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_, packed,
                              builder_->makeUintConstant(width * i), width_id));
  }
  spv::Id rgb =
      builder_->createCompositeConstruct(type_uint3_, id_vector_temp_);
  spv::Id alpha =
      builder_->createTriOp(spv::OpBitFieldUExtract, type_uint_, packed,
                            builder_->makeUintConstant(is_8bpc ? 24 : 30),
                            builder_->makeUintConstant(is_8bpc ? 8 : 2));
  if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
    rgb = FSI_Gamma8ToLinear10(rgb);
  } else if (is_8bpc) {
    rgb = FSI_Widen8To10(rgb);
  }
  alpha = is_8bpc ? FSI_Widen8To10(alpha)
                  : builder_->createBinOp(spv::OpIMul, type_uint_, alpha,
                                          builder_->makeUintConstant(0x155));
  id_vector_temp_.clear();
  for (uint32_t i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(
        builder_->createCompositeExtract(rgb, type_uint_, i));
  }
  id_vector_temp_.push_back(alpha);
  return builder_->createCompositeConstruct(type_uint4_, id_vector_temp_);
}

spv::Id SpirvShaderTranslator::FSI_BlendFactorFixed10(spv::Id factor,
                                                      bool is_alpha,
                                                      spv::Id source,
                                                      spv::Id dest,
                                                      spv::Id constant) {
  spv::Id type = is_alpha ? type_uint_ : type_uint3_;
  spv::Id max_value = builder_->smearUintConstant(1023, type);
  auto color_of = [&](spv::Id operand) {
    if (is_alpha) {
      return builder_->createCompositeExtract(operand, type_uint_, 3);
    }
    uint_vector_temp_.clear();
    uint_vector_temp_.push_back(0);
    uint_vector_temp_.push_back(1);
    uint_vector_temp_.push_back(2);
    return builder_->createRvalueSwizzle(spv::NoPrecision, type_uint3_, operand,
                                         uint_vector_temp_);
  };
  auto alpha_of = [&](spv::Id operand) {
    spv::Id alpha = builder_->createCompositeExtract(operand, type_uint_, 3);
    return is_alpha
               ? alpha
               : builder_->smearScalar(spv::NoPrecision, alpha, type_uint3_);
  };
  auto one_minus = [&](spv::Id value) {
    return builder_->createBinOp(spv::OpISub, type, max_value, value);
  };

  SpirvBuilder::SwitchBuilder factor_switch(
      factor, spv::SelectionControlDontFlattenMask, *builder_);
  std::vector<spv::Id> phi_operands;
  // Must be called at the end of the segment for the correct phi parent.
  auto add_case = [&](spv::Id value) {
    phi_operands.push_back(value);
    phi_operands.push_back(builder_->getBuildPoint()->getId());
  };
  // kOne and anything unknown.
  factor_switch.makeBeginDefault();
  add_case(max_value);
  factor_switch.makeBeginCase(uint32_t(xenos::BlendFactor::kZero));
  add_case(builder_->smearUintConstant(0, type));
  const std::array<spv::Id, 3> operands = {source, dest, constant};
  const std::array<std::array<xenos::BlendFactor, 4>, 3> operand_factors = {{
      {xenos::BlendFactor::kSrcColor, xenos::BlendFactor::kOneMinusSrcColor,
       xenos::BlendFactor::kSrcAlpha, xenos::BlendFactor::kOneMinusSrcAlpha},
      {xenos::BlendFactor::kDstColor, xenos::BlendFactor::kOneMinusDstColor,
       xenos::BlendFactor::kDstAlpha, xenos::BlendFactor::kOneMinusDstAlpha},
      {xenos::BlendFactor::kConstantColor,
       xenos::BlendFactor::kOneMinusConstantColor,
       xenos::BlendFactor::kConstantAlpha,
       xenos::BlendFactor::kOneMinusConstantAlpha},
  }};
  for (uint32_t i = 0; i < 3; ++i) {
    factor_switch.makeBeginCase(uint32_t(operand_factors[i][0]));
    add_case(color_of(operands[i]));
    factor_switch.makeBeginCase(uint32_t(operand_factors[i][1]));
    add_case(one_minus(color_of(operands[i])));
    factor_switch.makeBeginCase(uint32_t(operand_factors[i][2]));
    add_case(alpha_of(operands[i]));
    factor_switch.makeBeginCase(uint32_t(operand_factors[i][3]));
    add_case(one_minus(alpha_of(operands[i])));
  }
  // min(source alpha, 1 - destination alpha), for the alpha too.
  factor_switch.makeBeginCase(uint32_t(xenos::BlendFactor::kSrcAlphaSaturate));
  add_case(builder_->createBinBuiltinCall(type, ext_inst_glsl_std_450_,
                                          GLSLstd450UMin, alpha_of(source),
                                          one_minus(alpha_of(dest))));
  factor_switch.makeEndSwitch();
  return builder_->createOp(spv::OpPhi, type, phi_operands);
}

spv::Id SpirvShaderTranslator::FSI_BlendFixed10(
    xenos::ColorRenderTargetFormat format, spv::Id source, spv::Id dest,
    spv::Id constant, spv::Id color_equation, spv::Id color_source_factor,
    spv::Id color_dest_factor, spv::Id alpha_equation,
    spv::Id alpha_source_factor, spv::Id alpha_dest_factor) {
  auto blend = [&](bool is_alpha, spv::Id equation, spv::Id source_factor,
                   spv::Id dest_factor) {
    spv::Id uint_type = is_alpha ? type_uint_ : type_uint3_;
    spv::Id int_type = is_alpha ? type_int_ : type_int3_;
    auto operand = [&](spv::Id value) {
      if (is_alpha) {
        return builder_->createCompositeExtract(value, type_uint_, 3);
      }
      uint_vector_temp_.clear();
      uint_vector_temp_.push_back(0);
      uint_vector_temp_.push_back(1);
      uint_vector_temp_.push_back(2);
      return builder_->createRvalueSwizzle(spv::NoPrecision, type_uint3_, value,
                                           uint_vector_temp_);
    };
    // A factor x is x + (x >> 9), so 1023 is an exact 1.0.
    auto term = [&](spv::Id value, spv::Id factor) {
      spv::Id factor_10 =
          FSI_BlendFactorFixed10(factor, is_alpha, source, dest, constant);
      return builder_->createUnaryOp(
          spv::OpBitcast, int_type,
          builder_->createBinOp(
              spv::OpIMul, uint_type, operand(value),
              builder_->createBinOp(
                  spv::OpIAdd, uint_type, factor_10,
                  builder_->createBinOp(
                      spv::OpShiftRightLogical, uint_type, factor_10,
                      builder_->smearUintConstant(9, uint_type)))));
    };
    spv::Id source_term = term(source, source_factor);
    spv::Id dest_term = term(dest, dest_factor);

    SpirvBuilder::SwitchBuilder equation_switch(
        equation, spv::SelectionControlDontFlattenMask, *builder_);
    std::vector<spv::Id> phi_operands;
    auto add_case = [&](spv::Id value) {
      phi_operands.push_back(value);
      phi_operands.push_back(builder_->getBuildPoint()->getId());
    };
    // kAdd and anything unknown.
    equation_switch.makeBeginDefault();
    add_case(
        builder_->createBinOp(spv::OpIAdd, int_type, source_term, dest_term));
    equation_switch.makeBeginCase(uint32_t(xenos::BlendOp::kSubtract));
    add_case(
        builder_->createBinOp(spv::OpISub, int_type, source_term, dest_term));
    equation_switch.makeBeginCase(uint32_t(xenos::BlendOp::kRevSubtract));
    add_case(
        builder_->createBinOp(spv::OpISub, int_type, dest_term, source_term));
    // Factors apply before MIN and MAX too.
    equation_switch.makeBeginCase(uint32_t(xenos::BlendOp::kMin));
    add_case(builder_->createBinBuiltinCall(int_type, ext_inst_glsl_std_450_,
                                            GLSLstd450SMin, source_term,
                                            dest_term));
    equation_switch.makeBeginCase(uint32_t(xenos::BlendOp::kMax));
    add_case(builder_->createBinBuiltinCall(int_type, ext_inst_glsl_std_450_,
                                            GLSLstd450SMax, source_term,
                                            dest_term));
    equation_switch.makeEndSwitch();
    spv::Id result = builder_->createOp(spv::OpPhi, int_type, phi_operands);
    // One shift for the whole sum, then clamped to 10 bits.
    return builder_->createUnaryOp(
        spv::OpBitcast, uint_type,
        builder_->createTriBuiltinCall(
            int_type, ext_inst_glsl_std_450_, GLSLstd450SClamp,
            builder_->createBinOp(spv::OpShiftRightArithmetic, int_type, result,
                                  builder_->smearIntConstant(10, int_type)),
            builder_->smearIntConstant(0, int_type),
            builder_->smearIntConstant(1023, int_type)));
  };
  spv::Id rgb =
      blend(false, color_equation, color_source_factor, color_dest_factor);
  spv::Id alpha =
      blend(true, alpha_equation, alpha_source_factor, alpha_dest_factor);

  // Narrowed to the stored fields.
  bool is_8bpc = FSI_Fixed10Is8bpc(format);
  if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
    rgb = Linear10ToPWLGamma8(*builder_, rgb);
  } else if (is_8bpc) {
    rgb = builder_->createBinOp(spv::OpShiftRightLogical, type_uint3_, rgb,
                                builder_->smearUintConstant(2, type_uint3_));
  }
  alpha = builder_->createBinOp(spv::OpShiftRightLogical, type_uint_, alpha,
                                builder_->makeUintConstant(is_8bpc ? 2 : 8));
  return FSI_PackUnitFields(rgb, alpha, format);
}

spv::Id SpirvShaderTranslator::FSI_PackUnitFields(
    spv::Id rgb, spv::Id alpha, xenos::ColorRenderTargetFormat format) {
  bool is_8bpc = FSI_Fixed10Is8bpc(format);
  uint32_t width = is_8bpc ? 8 : 10;
  spv::Id width_id = builder_->makeUintConstant(width);
  spv::Id packed = builder_->createCompositeExtract(rgb, type_uint_, 0);
  for (uint32_t i = 1; i < 3; ++i) {
    packed = builder_->createQuadOp(
        spv::OpBitFieldInsert, type_uint_, packed,
        builder_->createCompositeExtract(rgb, type_uint_, i),
        builder_->makeUintConstant(width * i), width_id);
  }
  return builder_->createQuadOp(spv::OpBitFieldInsert, type_uint_, packed,
                                alpha, builder_->makeUintConstant(width * 3),
                                builder_->makeUintConstant(is_8bpc ? 8 : 2));
}

spv::Id SpirvShaderTranslator::FSI_PackUnitColor(
    spv::Id color, xenos::ColorRenderTargetFormat format) {
  assert_true(FSI_BlendsInFixed10(format));
  uint_vector_temp_.clear();
  uint_vector_temp_.push_back(0);
  uint_vector_temp_.push_back(1);
  uint_vector_temp_.push_back(2);
  spv::Id rgb = builder_->createRvalueSwizzle(spv::NoPrecision, type_float3_,
                                              color, uint_vector_temp_);
  spv::Id alpha = builder_->createCompositeExtract(color, type_float_, 3);
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
      rgb = FloatToUnorm(rgb, 8);
      alpha = FloatToUnorm(alpha, 8);
      break;
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      // Rounded to 10-bit linear first, then through the curve.
      rgb = Linear10ToPWLGamma8(*builder_, FloatToUnorm(rgb, 10));
      alpha = FloatToUnorm(alpha, 8);
      break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      rgb = FloatToUnorm(rgb, 10);
      alpha = FloatToUnorm(alpha, 2);
      break;
    default:
      // AS_10_10_10_10 converts the alpha to 10 bits and stores the top 2.
      rgb = FloatToUnorm(rgb, 10);
      alpha = builder_->createBinOp(spv::OpShiftRightLogical, type_uint_,
                                    FloatToUnorm(alpha, 10),
                                    builder_->makeUintConstant(8));
      break;
  }
  return FSI_PackUnitFields(rgb, alpha, format);
}

void SpirvShaderTranslator::FSI_AlphaToMaskSample(
    bool initialize, uint32_t sample_index, float threshold_base,
    spv::Id threshold_offset, float threshold_offset_scale, spv::Id alpha,
    spv::Id& coverage_out) {
  // Based on D3D12's CompletePixelShader_AlphaToMaskSample.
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

  if (edram_fragment_shader_interlock_) {
    // FSI mode: Clear both coverage and deferred depth bits for failed samples.
    // This matches the D3D12 ROV implementation which uses ~(0b00010001 <<
    // sample_index). The test must affect not only the coverage bits (0-3), but
    // also the deferred depth/stencil write bits (4-7) since if a sample is
    // discarded by alpha to coverage, it must not be written at all.

    // Optimized: Pre-compute the clear mask constant
    // clear_mask = ~(0b00010001 << sample_index)
    spv::Id clear_mask =
        builder_->makeUintConstant(~(0b00010001u << sample_index));

    // If test passes, keep all bits; if test fails, apply clear_mask
    // This avoids doing OpNot on every call by pre-computing the clear mask
    spv::Id mask_to_apply = builder_->createTriOp(
        spv::OpSelect, type_uint_, sample_passes,
        builder_->makeUintConstant(0xFFFFFFFFu), clear_mask);

    // Apply mask: coverage &= mask_to_apply
    coverage_out = builder_->createBinOp(spv::OpBitwiseAnd, type_uint_,
                                         coverage_out, mask_to_apply);
  } else {
    // Non-FSI mode: Start with zero coverage, set bits for passed samples.
    if (initialize) {
      coverage_out = builder_->makeUintConstant(0u);
    }

    // If sample passes, set its bit in coverage mask.
    // Create a mask with the sample bit set: (1 << sample_index)
    spv::Id sample_bit = builder_->makeUintConstant(1u << sample_index);

    // coverage = select(sample_passes, coverage | sample_bit, coverage)
    spv::Id coverage_set = builder_->createBinOp(spv::OpBitwiseOr, type_uint_,
                                                 coverage_out, sample_bit);
    coverage_out = builder_->createTriOp(
        spv::OpSelect, type_uint_, sample_passes, coverage_set, coverage_out);
  }
}

spv::Id SpirvShaderTranslator::FSI_AlphaToMaskThresholdOffset(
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

void SpirvShaderTranslator::FSI_AlphaToMask() {
  // Based on D3D12's CompletePixelShader_AlphaToMask.

  // FSI mode implementation
  if (edram_fragment_shader_interlock_) {
    // Check if alpha to coverage can be done at all in this shader.
    if (!current_shader().writes_color_target(0)) {
      return;
    }

    // Check if we have the required variables
    if (main_fsi_sample_mask_ == spv::NoResult) {
      return;  // Sample mask not available
    }
    if (input_fragment_coordinates_ == spv::NoResult) {
      return;  // Fragment coordinates not available
    }
    if (output_or_var_fragment_data_[0] == spv::NoResult) {
      return;  // RT0 not available
    }

    // Load alpha_to_mask constant and check if enabled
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

    // Save the current block for PHI
    spv::Block* block_before = builder_->getBuildPoint();
    spv::Id mask_before = main_fsi_sample_mask_;

    // Create blocks for control flow
    spv::Block& block_alpha_enabled = builder_->makeNewBlock();
    spv::Block& block_merge = builder_->makeNewBlock();

    // Set up the conditional branch
    builder_->createSelectionMerge(&block_merge,
                                   spv::SelectionControlDontFlattenMask);
    builder_->createConditionalBranch(alpha_to_mask_enabled,
                                      &block_alpha_enabled, &block_merge);

    // Alpha to coverage enabled path
    builder_->setBuildPoint(&block_alpha_enabled);

    // Start with the current sample mask (which includes both coverage bits 0-3
    // and deferred depth bits 4-7). Alpha to coverage will clear both the
    // coverage and deferred depth bits for samples that fail the alpha test.
    // This matches the D3D12 ROV implementation.

    spv::Id threshold_offset =
        FSI_AlphaToMaskThresholdOffset(alpha_to_mask_constant);

    // Load alpha from RT0.w (oC0.w) once for all samples (optimization)
    assert_true(output_or_var_fragment_data_[0] != spv::NoResult);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(3));  // W component
    spv::Id alpha = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassFunction,
                                    output_or_var_fragment_data_[0],
                                    id_vector_temp_),
        spv::NoPrecision);

    // Only this shader's own samples and dithering thresholds are emitted.
    spv::Id coverage = main_fsi_sample_mask_;
    switch (FSI_GetMsaaSamples()) {
      case xenos::MsaaSamples::k4X:
        FSI_AlphaToMaskSample(false, 0, 0.25f, threshold_offset, 1.0f / 16.0f,
                              alpha, coverage);
        FSI_AlphaToMaskSample(false, 1, 0.5f, threshold_offset, 1.0f / 16.0f,
                              alpha, coverage);
        FSI_AlphaToMaskSample(false, 2, 0.75f, threshold_offset, 1.0f / 16.0f,
                              alpha, coverage);
        FSI_AlphaToMaskSample(false, 3, 1.0f, threshold_offset, 1.0f / 16.0f,
                              alpha, coverage);
        break;
      case xenos::MsaaSamples::k2X:
        FSI_AlphaToMaskSample(false, 0, 0.5f, threshold_offset, 1.0f / 8.0f,
                              alpha, coverage);
        FSI_AlphaToMaskSample(false, 1, 1.0f, threshold_offset, 1.0f / 8.0f,
                              alpha, coverage);
        break;
      default:
        FSI_AlphaToMaskSample(false, 0, 1.0f, threshold_offset, 1.0f / 4.0f,
                              alpha, coverage);
        break;
    }

    // Branch to main merge
    spv::Block* block_alpha_enabled_end = builder_->getBuildPoint();
    builder_->createBranch(&block_merge);

    // Continue from merge block with PHI for the final mask
    builder_->setBuildPoint(&block_merge);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(coverage);
    id_vector_temp_.push_back(
        block_alpha_enabled_end->getId());  // Coming from the enabled path
    id_vector_temp_.push_back(mask_before);
    id_vector_temp_.push_back(
        block_before->getId());  // Coming from the disabled path
    main_fsi_sample_mask_ =
        builder_->createOp(spv::OpPhi, type_uint_, id_vector_temp_);
  }

  // For FBO mode, ensure gl_SampleMask output was created
  // For depth-only shaders, we don't create gl_SampleMask, so skip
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

  spv::Id threshold_offset =
      FSI_AlphaToMaskThresholdOffset(alpha_to_mask_constant);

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
  FSI_AlphaToMaskSample(true, 0, 0.25f, threshold_offset, 1.0f / 16.0f, alpha,
                        coverage_4x);
  FSI_AlphaToMaskSample(false, 1, 0.5f, threshold_offset, 1.0f / 16.0f, alpha,
                        coverage_4x);
  FSI_AlphaToMaskSample(false, 2, 0.75f, threshold_offset, 1.0f / 16.0f, alpha,
                        coverage_4x);
  FSI_AlphaToMaskSample(false, 3, 1.0f, threshold_offset, 1.0f / 16.0f, alpha,
                        coverage_4x);
  builder_->createBranch(&block_msaa_mode_merge);

  // 2x MSAA
  builder_->setBuildPoint(&block_2x_msaa);
  spv::Id coverage_2x = spv::NoResult;
  // FSI mode uses guest sample indices (0 and 1).
  // FBO mode sample mapping depends on whether native 2x MSAA is supported:
  // - Native 2x: host samples 1, 0 (reversed from guest order)
  // - 2x as 4x: host samples 0, 3
  if (edram_fragment_shader_interlock_) {
    // FSI: Use guest indices 0, 1.
    FSI_AlphaToMaskSample(true, 0, 0.5f, threshold_offset, 1.0f / 8.0f, alpha,
                          coverage_2x);
    FSI_AlphaToMaskSample(false, 1, 1.0f, threshold_offset, 1.0f / 8.0f, alpha,
                          coverage_2x);
  } else {
    // FBO: Account for native 2x vs 2x-as-4x sample mapping. This epilogue only
    // runs when there is a color attachment (sample mask output), so the native
    // 2x decision must use the with-attachments capability, matching the host
    // pipeline's native-vs-emulated 2x choice.
    if (native_2x_msaa_with_attachments_) {
      // Native 2x: D3D10.1+ standard - top is 1, bottom is 0.
      FSI_AlphaToMaskSample(true, 1, 0.5f, threshold_offset, 1.0f / 8.0f, alpha,
                            coverage_2x);
      FSI_AlphaToMaskSample(false, 0, 1.0f, threshold_offset, 1.0f / 8.0f,
                            alpha, coverage_2x);
    } else {
      // 2x as 4x: Use samples 0 and 3.
      FSI_AlphaToMaskSample(true, 0, 0.5f, threshold_offset, 1.0f / 8.0f, alpha,
                            coverage_2x);
      FSI_AlphaToMaskSample(false, 3, 1.0f, threshold_offset, 1.0f / 8.0f,
                            alpha, coverage_2x);
    }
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
  FSI_AlphaToMaskSample(true, 0, 1.0f, threshold_offset, 1.0f / 4.0f, alpha,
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

  // Write coverage to gl_SampleMask and discard if zero (FBO mode only).
  if (!edram_fragment_shader_interlock_) {
    // Write to gl_SampleMask[0].
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(0));
    spv::Id sample_mask_element = builder_->createAccessChain(
        spv::StorageClassOutput, output_fragment_sample_mask_, id_vector_temp_);
    spv::Id coverage_int =
        builder_->createUnaryOp(spv::OpBitcast, type_int_, coverage_final);
    builder_->createStore(coverage_int, sample_mask_element);

    // Discard fragment if coverage is zero.
    spv::Id coverage_zero =
        builder_->createBinOp(spv::OpIEqual, type_bool_, coverage_final,
                              builder_->makeUintConstant(0));
    SpirvBuilder::IfBuilder coverage_discard_if(
        coverage_zero, spv::SelectionControlDontFlattenMask, *builder_);
    builder_->createNoResultOp(spv::OpKill);
    // OpKill terminates the block, so makeEndIf with false to not branch.
    coverage_discard_if.makeEndIf(false);
  }

  builder_->createBranch(&block_alpha_to_mask_merge);
  builder_->setBuildPoint(&block_alpha_to_mask_merge);

  if (!edram_fragment_shader_interlock_ &&
      var_main_zpd_coverage_ != spv::NoResult) {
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
