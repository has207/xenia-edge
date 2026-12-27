/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APU_G726_DECODER_H_
#define XENIA_APU_G726_DECODER_H_

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace xe {
namespace apu {

// Decodes mono 32 kbit/s G.726 ADPCM with the first sample in the low half of
// each byte. The state follows the encoder's only if every packet is decoded.
class G726Decoder {
 public:
  void Reset() { *this = {}; }

  // Two samples per byte, valid until the next call.
  std::span<const int16_t> Decode(std::span<const uint8_t> data);

 private:
  // The 11-bit floating point format of the predictor's inputs.
  struct Float {
    bool negative = false;
    int32_t exponent = 0;
    int32_t mantissa = 32;
  };

  static Float ToFloat(int32_t magnitude, bool negative);
  static int32_t Multiply(int32_t coefficient, const Float& value);
  int16_t DecodeSample(uint32_t code);

  // Pole and zero predictor coefficients.
  std::array<int32_t, 2> a_ = {};
  std::array<int32_t, 6> b_ = {};
  // The latest reconstructed samples and quantized differences.
  std::array<Float, 2> reconstructed_ = {};
  std::array<Float, 6> differences_ = {};
  // Whether the latest partial reconstructions were negative.
  std::array<bool, 2> partial_negative_ = {};
  // Short and long term averages of the code magnitudes.
  int32_t short_average_ = 0;
  int32_t long_average_ = 0;
  int32_t speed_control_ = 0;
  int32_t fast_scale_ = 544;
  // With 6 fraction bits.
  int32_t slow_scale_ = 544 << 6;
  bool tone_detected_ = false;

  std::vector<int16_t> samples_;
};

}  // namespace apu
}  // namespace xe

#endif  // XENIA_APU_G726_DECODER_H_
