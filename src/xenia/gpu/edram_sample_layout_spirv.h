/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_EDRAM_SAMPLE_LAYOUT_SPIRV_H_
#define XENIA_GPU_EDRAM_SAMPLE_LAYOUT_SPIRV_H_

#include <cstdint>

#include "xenia/base/assert.h"
#include "xenia/gpu/spirv_builder.h"
#include "xenia/gpu/spirv_compatibility.h"
#include "xenia/gpu/xenos.h"

namespace xe {
namespace gpu {

// Conversions between the pixels and samples of host render targets and the
// canonical EDRAM sample coordinates (see XeEdramOffsetBytes in edram.xesli),
// for the ownership transfer and render target dump shaders.

struct CanonicalSampleCoords {
  spv::Id u_guest;
  spv::Id v_guest;
  // Subpixel offsets in the single sampled view under resolution scaling,
  // spv::NoResult when the axis isn't scaled.
  spv::Id sub_x;
  spv::Id sub_y;
};

// Converts the host sample bit along an axis and the host subpixel offset to
// the guest sample bit and the subpixel offset in the single sampled view,
// splitting the position 2 * subpixel + sample among the 2 * scale sample
// positions across the guest pixel by the scale (see XeEdramOffsetBytes).
inline void HostToGuestSampleBit(SpirvBuilder& builder, spv::Id type_uint,
                                 uint32_t scale, spv::Id& sample_bit,
                                 spv::Id& subpixel) {
  if (scale <= 1) {
    return;
  }
  spv::Id position = builder.createBinOp(
      spv::OpBitwiseOr, type_uint,
      builder.createBinOp(spv::OpShiftLeftLogical, type_uint, subpixel,
                          builder.makeUintConstant(1)),
      sample_bit);
  spv::Id const_scale = builder.makeUintConstant(scale);
  sample_bit =
      builder.createBinOp(spv::OpUDiv, type_uint, position, const_scale);
  subpixel = builder.createBinOp(spv::OpUMod, type_uint, position, const_scale);
}

// The inverse of HostToGuestSampleBit.
inline void GuestToHostSampleBit(SpirvBuilder& builder, spv::Id type_uint,
                                 uint32_t scale, spv::Id& sample_bit,
                                 spv::Id& subpixel) {
  if (scale <= 1) {
    return;
  }
  spv::Id position = builder.createBinOp(
      spv::OpIAdd, type_uint,
      builder.createBinOp(spv::OpIMul, type_uint, sample_bit,
                          builder.makeUintConstant(scale)),
      subpixel);
  spv::Id const_uint_1 = builder.makeUintConstant(1);
  sample_bit =
      builder.createBinOp(spv::OpBitwiseAnd, type_uint, position, const_uint_1);
  subpixel = builder.createBinOp(spv::OpShiftRightLogical, type_uint, position,
                                 const_uint_1);
}

// Indices of host samples that the sample remap helpers use:
// - First sample bit of 4x - horizontal sample.
// - Second sample bit of 4x - vertical sample.
// - 2x:
//   - Native 2x - top sample is 1 with the standard sample locations, bottom
//     sample is 0.
//   - 2x as 4x - top sample is 0, bottom sample is 3.

// Converts the view pixel coordinates and host sample index to canonical
// guest sample coordinates, with the subpixel offsets in the single sampled
// view in case of scaling.
inline CanonicalSampleCoords CanonicalizeSample(
    SpirvBuilder& builder, spv::Id type_uint, xenos::MsaaSamples msaa_samples,
    bool msaa_2x_attachments_supported, spv::Id pixel_x, spv::Id pixel_y,
    spv::Id host_sample_id, uint32_t scale_x, uint32_t scale_y) {
  CanonicalSampleCoords result;
  result.sub_x = spv::NoResult;
  result.sub_y = spv::NoResult;
  spv::Id guest_x = pixel_x;
  spv::Id guest_y = pixel_y;
  if (scale_x > 1) {
    spv::Id const_scale_x = builder.makeUintConstant(scale_x);
    guest_x =
        builder.createBinOp(spv::OpUDiv, type_uint, pixel_x, const_scale_x);
    result.sub_x =
        builder.createBinOp(spv::OpUMod, type_uint, pixel_x, const_scale_x);
  }
  if (scale_y > 1) {
    spv::Id const_scale_y = builder.makeUintConstant(scale_y);
    guest_y =
        builder.createBinOp(spv::OpUDiv, type_uint, pixel_y, const_scale_y);
    result.sub_y =
        builder.createBinOp(spv::OpUMod, type_uint, pixel_y, const_scale_y);
  }
  spv::Id const_uint_1 = builder.makeUintConstant(1);
  spv::Id const_uint_2 = builder.makeUintConstant(2);
  spv::Id const_uint_30 = builder.makeUintConstant(30);
  if (msaa_samples >= xenos::MsaaSamples::k4X) {
    // Bit 0 of the host sample index is horizontal and bit 1 is vertical, the
    // same as of the guest one.
    spv::Id sample_x = builder.createBinOp(spv::OpBitwiseAnd, type_uint,
                                           host_sample_id, const_uint_1);
    spv::Id sample_y =
        builder.createTriOp(spv::OpBitFieldUExtract, type_uint, host_sample_id,
                            const_uint_1, const_uint_1);
    HostToGuestSampleBit(builder, type_uint, scale_x, sample_x, result.sub_x);
    HostToGuestSampleBit(builder, type_uint, scale_y, sample_y, result.sub_y);
    // u = ((x >> 1) << 2) | (sample_x << 1) | (x & 1)
    result.u_guest = builder.createQuadOp(
        spv::OpBitFieldInsert, type_uint,
        builder.createQuadOp(spv::OpBitFieldInsert, type_uint, guest_x,
                             sample_x, const_uint_1, const_uint_1),
        builder.createBinOp(spv::OpShiftRightLogical, type_uint, guest_x,
                            const_uint_1),
        const_uint_2, const_uint_30);
    // v = ((y >> 1) << 2) | (sample_y << 1) | (y & 1)
    result.v_guest = builder.createQuadOp(
        spv::OpBitFieldInsert, type_uint,
        builder.createQuadOp(spv::OpBitFieldInsert, type_uint, guest_y,
                             sample_y, const_uint_1, const_uint_1),
        builder.createBinOp(spv::OpShiftRightLogical, type_uint, guest_y,
                            const_uint_1),
        const_uint_2, const_uint_30);
  } else if (msaa_samples == xenos::MsaaSamples::k2X) {
    // Guest sample 0 is the top one. Native 2x has the top at host sample
    // 1, and 2x emulated as 4x has it at host sample 0.
    spv::Id guest_sample;
    if (msaa_2x_attachments_supported) {
      guest_sample = builder.createBinOp(spv::OpBitwiseXor, type_uint,
                                         host_sample_id, const_uint_1);
    } else {
      guest_sample = builder.createBinOp(spv::OpShiftRightLogical, type_uint,
                                         host_sample_id, const_uint_1);
    }
    // The samples are vertical.
    HostToGuestSampleBit(builder, type_uint, scale_y, guest_sample,
                         result.sub_y);
    // u = (x & ~2) | (sample << 1)
    result.u_guest =
        builder.createQuadOp(spv::OpBitFieldInsert, type_uint, guest_x,
                             guest_sample, const_uint_1, const_uint_1);
    // v = ((y >> 1) << 2) | (x & 2) | (y & 1)
    result.v_guest = builder.createQuadOp(
        spv::OpBitFieldInsert, type_uint,
        builder.createQuadOp(
            spv::OpBitFieldInsert, type_uint, guest_y,
            builder.createBinOp(spv::OpShiftRightLogical, type_uint, guest_x,
                                const_uint_1),
            const_uint_1, const_uint_1),
        builder.createBinOp(spv::OpShiftRightLogical, type_uint, guest_y,
                            const_uint_1),
        const_uint_2, const_uint_30);
  } else {
    result.u_guest = guest_x;
    result.v_guest = guest_y;
  }
  return result;
}

// Converts the canonical guest sample coordinates, along with the subpixel
// offsets in case of scaling, back to view pixels and host sample index.
// host_sample_id_out remains spv::NoResult for a single sampled view.
inline void DecanonicalizeSample(SpirvBuilder& builder, spv::Id type_uint,
                                 xenos::MsaaSamples msaa_samples,
                                 bool msaa_2x_attachments_supported,
                                 const CanonicalSampleCoords& coords,
                                 uint32_t scale_x, uint32_t scale_y,
                                 spv::Id& pixel_x_out, spv::Id& pixel_y_out,
                                 spv::Id& host_sample_id_out) {
  assert_true(scale_x <= 1 || coords.sub_x != spv::NoResult);
  assert_true(scale_y <= 1 || coords.sub_y != spv::NoResult);
  spv::Id const_uint_1 = builder.makeUintConstant(1);
  spv::Id const_uint_2 = builder.makeUintConstant(2);
  spv::Id const_uint_31 = builder.makeUintConstant(31);
  spv::Id guest_x, guest_y;
  spv::Id sub_x = coords.sub_x, sub_y = coords.sub_y;
  host_sample_id_out = spv::NoResult;
  if (msaa_samples >= xenos::MsaaSamples::k4X) {
    // x = ((u >> 2) << 1) | (u & 1)
    guest_x = builder.createQuadOp(
        spv::OpBitFieldInsert, type_uint, coords.u_guest,
        builder.createBinOp(spv::OpShiftRightLogical, type_uint, coords.u_guest,
                            const_uint_2),
        const_uint_1, const_uint_31);
    // y = ((v >> 2) << 1) | (v & 1)
    guest_y = builder.createQuadOp(
        spv::OpBitFieldInsert, type_uint, coords.v_guest,
        builder.createBinOp(spv::OpShiftRightLogical, type_uint, coords.v_guest,
                            const_uint_2),
        const_uint_1, const_uint_31);
    // sample_x = (u >> 1) & 1, sample_y = (v >> 1) & 1
    spv::Id sample_x =
        builder.createTriOp(spv::OpBitFieldUExtract, type_uint, coords.u_guest,
                            const_uint_1, const_uint_1);
    spv::Id sample_y =
        builder.createTriOp(spv::OpBitFieldUExtract, type_uint, coords.v_guest,
                            const_uint_1, const_uint_1);
    GuestToHostSampleBit(builder, type_uint, scale_x, sample_x, sub_x);
    GuestToHostSampleBit(builder, type_uint, scale_y, sample_y, sub_y);
    // sample = sample_x | (sample_y << 1)
    host_sample_id_out =
        builder.createQuadOp(spv::OpBitFieldInsert, type_uint, sample_x,
                             sample_y, const_uint_1, const_uint_1);
  } else if (msaa_samples == xenos::MsaaSamples::k2X) {
    // x = (u & ~3) | (v & 2) | (u & 1)
    guest_x = builder.createQuadOp(
        spv::OpBitFieldInsert, type_uint, coords.u_guest,
        builder.createBinOp(spv::OpShiftRightLogical, type_uint, coords.v_guest,
                            const_uint_1),
        const_uint_1, const_uint_1);
    // y = ((v >> 2) << 1) | (v & 1)
    guest_y = builder.createQuadOp(
        spv::OpBitFieldInsert, type_uint, coords.v_guest,
        builder.createBinOp(spv::OpShiftRightLogical, type_uint, coords.v_guest,
                            const_uint_2),
        const_uint_1, const_uint_31);
    // Guest sample 0 is the top one.
    // sample = (u >> 1) & 1
    spv::Id guest_sample =
        builder.createTriOp(spv::OpBitFieldUExtract, type_uint, coords.u_guest,
                            const_uint_1, const_uint_1);
    // The samples are vertical.
    GuestToHostSampleBit(builder, type_uint, scale_y, guest_sample, sub_y);
    if (msaa_2x_attachments_supported) {
      host_sample_id_out = builder.createBinOp(spv::OpBitwiseXor, type_uint,
                                               guest_sample, const_uint_1);
    } else {
      // The guest sample 1 is the host sample 3 when 2x is emulated as 4x.
      host_sample_id_out =
          builder.createQuadOp(spv::OpBitFieldInsert, type_uint, guest_sample,
                               guest_sample, const_uint_1, const_uint_1);
    }
  } else {
    guest_x = coords.u_guest;
    guest_y = coords.v_guest;
  }
  pixel_x_out = guest_x;
  if (scale_x > 1) {
    pixel_x_out = builder.createBinOp(
        spv::OpIAdd, type_uint,
        builder.createBinOp(spv::OpIMul, type_uint, guest_x,
                            builder.makeUintConstant(scale_x)),
        sub_x);
  }
  pixel_y_out = guest_y;
  if (scale_y > 1) {
    pixel_y_out = builder.createBinOp(
        spv::OpIAdd, type_uint,
        builder.createBinOp(spv::OpIMul, type_uint, guest_y,
                            builder.makeUintConstant(scale_y)),
        sub_y);
  }
}

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_EDRAM_SAMPLE_LAYOUT_SPIRV_H_
