/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/apu/g726_decoder.h"

#include <algorithm>
#include <bit>
#include <cstdlib>

namespace xe {
namespace apu {

// Indexed by the code's magnitude.
constexpr int32_t kLogDifferences[] = {-2048, 4, 135, 213, 273, 323, 373, 425};
constexpr int32_t kScaleMultipliers[] = {-12, 18, 41, 64, 112, 198, 355, 1122};
constexpr int32_t kAverageWeights[] = {0, 0, 0, 512, 512, 512, 1536, 3584};

std::span<const int16_t> G726Decoder::Decode(std::span<const uint8_t> data) {
  samples_.resize(data.size() * 2);
  for (size_t i = 0; i < data.size(); ++i) {
    samples_[i * 2] = DecodeSample(data[i] & 0xF);
    samples_[i * 2 + 1] = DecodeSample(data[i] >> 4);
  }
  return samples_;
}

G726Decoder::Float G726Decoder::ToFloat(int32_t magnitude, bool negative) {
  const int32_t exponent = std::bit_width(static_cast<uint32_t>(magnitude));
  return {negative, exponent, magnitude ? (magnitude << 6) >> exponent : 32};
}

int32_t G726Decoder::Multiply(int32_t coefficient, const Float& value) {
  const bool negative = coefficient < 0;
  coefficient >>= 2;
  const Float factor = ToFloat(negative ? -coefficient : coefficient, negative);
  const int32_t exponent = factor.exponent + value.exponent;
  const int32_t mantissa = ((factor.mantissa * value.mantissa + 48) >> 4) << 7;
  const int32_t product = exponent <= 26
                              ? mantissa >> (26 - exponent)
                              : (mantissa << (exponent - 26)) & 0x7FFF;
  return negative != value.negative ? -product : product;
}

int16_t G726Decoder::DecodeSample(uint32_t code) {
  const bool negative = (code & 8) != 0;
  const uint32_t index = negative ? code ^ 0xF : code;

  // Predict the sample.
  int32_t zero_sum = 0;
  for (size_t i = 0; i < b_.size(); ++i) {
    zero_sum += Multiply(b_[i], differences_[i]);
  }
  zero_sum = static_cast<int16_t>(zero_sum);
  const int32_t zero_estimate = zero_sum >> 1;
  const int32_t estimate =
      static_cast<int16_t>(zero_sum + Multiply(a_[0], reconstructed_[0]) +
                           Multiply(a_[1], reconstructed_[1])) >>
      1;

  // Mix the two scale factors.
  const int32_t slow_scale = slow_scale_ >> 6;
  const int32_t mix = speed_control_ >= 256 ? 64 : speed_control_ >> 2;
  // Rounds toward zero.
  const int32_t scale = slow_scale + (fast_scale_ - slow_scale) * mix / 64;

  // Dequantize the difference.
  const int32_t log_difference = kLogDifferences[index] + (scale >> 2);
  const int32_t magnitude = log_difference < 0
                                ? 0
                                : (((log_difference & 0x7F) + 0x80)
                                   << ((log_difference >> 7) & 0xF)) >>
                                      7;
  const int32_t difference = negative ? -magnitude : magnitude;
  const int32_t reconstructed = static_cast<int16_t>(estimate + difference);
  const int32_t partial = static_cast<int16_t>(zero_estimate + difference);

  // A large difference during a tone resets the predictor.
  const int32_t threshold_exponent = slow_scale >> 9;
  const int32_t threshold = threshold_exponent > 8
                                ? 0x3E00
                                : (((slow_scale >> 4) & 0x1F) + 0x20)
                                      << threshold_exponent;
  const bool transition =
      tone_detected_ && magnitude > (threshold + (threshold >> 1)) >> 1;

  // Adapt the scale factors.
  fast_scale_ = std::clamp(
      scale + ((kScaleMultipliers[index] * 32 - scale) >> 5), 544, 5120);
  slow_scale_ += fast_scale_ + (-slow_scale_ >> 6);

  // Adapt the predictor.
  const bool partial_negative = partial < 0;
  const bool sign_changed = partial_negative != partial_negative_[0];
  if (transition) {
    a_ = {};
    b_ = {};
    tone_detected_ = false;
  } else {
    const int32_t zero_step = magnitude ? 128 : 0;
    for (size_t i = 0; i < b_.size(); ++i) {
      b_[i] -= (b_[i] >> 8) +
               (negative != differences_[i].negative ? zero_step : -zero_step);
    }
    const int32_t limited_a = std::clamp(a_[0], -0x1FFF, 0x1FFF);
    int32_t second_step = 0;
    int32_t first_step = 0;
    if (partial) {
      second_step = partial_negative != partial_negative_[1] ? -0x1000 : 0x1000;
      second_step += sign_changed ? limited_a : -limited_a;
      second_step >>= 5;
      first_step = sign_changed ? -192 : 192;
    }
    a_[1] = std::clamp(a_[1] - (a_[1] >> 7) + second_step, -0x3000, 0x3000);
    const int32_t limit = 0x3C00 - a_[1];
    a_[0] = std::clamp(a_[0] - (a_[0] >> 8) + first_step, -limit, limit);
    tone_detected_ = a_[1] < -0x2E00;
  }
  std::shift_right(differences_.begin(), differences_.end(), 1);
  differences_[0] = ToFloat(magnitude, negative);
  reconstructed_[1] = reconstructed_[0];
  reconstructed_[0] = ToFloat(std::abs(reconstructed), reconstructed < 0);
  partial_negative_ = {partial_negative, partial_negative_[0]};

  // Adapt the speed between the scale factors.
  const int32_t weight = kAverageWeights[index];
  short_average_ += (weight - short_average_) >> 5;
  long_average_ += (weight * 4 - long_average_) >> 7;
  const bool changing =
      scale < 0x600 || tone_detected_ ||
      std::abs(short_average_ * 4 - long_average_) >= long_average_ >> 3;
  speed_control_ =
      transition
          ? 256
          : speed_control_ + (((changing ? 512 : 0) - speed_control_) >> 4);

  // Samples are 14 bits.
  return static_cast<int16_t>(std::clamp(reconstructed, -0x2000, 0x1FFF) * 4);
}

}  // namespace apu
}  // namespace xe
