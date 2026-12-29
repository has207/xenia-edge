/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/base/png_utils.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xam {

constexpr uint32_t kMaxPngSize = 2048;

static X_HRESULT CompletePngCall(X_HRESULT result, uint32_t length,
                                 uint32_t overlapped_ptr) {
  if (!overlapped_ptr) {
    return result;
  }
  kernel_state()->CompleteOverlappedImmediateEx(
      overlapped_ptr,
      XFAILED(result) ? X_ERROR_FUNCTION_FAILED : X_ERROR_SUCCESS, result,
      length);
  return X_HRESULT_FROM_WIN32(X_ERROR_IO_PENDING);
}

// To rows of A, R, G and B bytes without padding.
static X_HRESULT DecodePngToArgb(std::span<const uint8_t> png,
                                 std::span<uint8_t> output) {
  constexpr uint8_t kSignature[] = {0x89, 'P',  'N',  'G',
                                    '\r', '\n', 0x1A, '\n'};
  if (png.size() < sizeof(kSignature) ||
      !std::ranges::equal(png.first(sizeof(kSignature)), kSignature)) {
    return X_E_FAIL;
  }
  const std::optional<RgbaImage> image = xe::DecodeImage(png, kMaxPngSize);
  if (!image) {
    return X_E_FAIL;
  }
  const std::vector<uint8_t>& pixels = image->pixels;
  if (pixels.size() > output.size()) {
    return X_E_OUTOFMEMORY;
  }
  for (size_t i = 0; i < pixels.size(); i += 4) {
    output[i] = pixels[i + 3];
    std::copy_n(&pixels[i], 3, &output[i + 1]);
  }
  return X_E_SUCCESS;
}

dword_result_t XamPngDecode_entry(lpvoid_t png_ptr, dword_t png_size,
                                  lpvoid_t output_ptr, dword_t output_size,
                                  lpvoid_t texture_ptr, lpvoid_t object_ptr,
                                  pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  X_HRESULT result = X_E_FAIL;
  if (texture_ptr) {
    XELOGW("XamPngDecode: decoding to a texture is not supported");
  } else if (png_ptr && output_ptr) {
    result = DecodePngToArgb({png_ptr.as<const uint8_t*>(), png_size},
                             {output_ptr.as<uint8_t*>(), output_size});
  }
  return CompletePngCall(result, 0, overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamPngDecode, kNone, kSketchy);

// From R, G, B and A bytes, or from an unused byte, R, G and B without alpha.
static std::vector<uint8_t> EncodeGuestPng(const uint8_t* pixels,
                                           uint32_t width, uint32_t height,
                                           uint32_t pitch, bool has_alpha) {
  if (!width || !height || width > kMaxPngSize || height > kMaxPngSize) {
    return {};
  }
  const uint32_t channels = has_alpha ? 4 : 3;
  std::vector<uint8_t> packed;
  packed.reserve(size_t(width) * height * channels);
  for (uint32_t y = 0; y < height; ++y) {
    const uint8_t* row = pixels + size_t(y) * pitch;
    for (uint32_t x = 0; x < width; ++x) {
      const uint8_t* pixel = row + x * 4 + (4 - channels);
      packed.insert(packed.end(), pixel, pixel + channels);
    }
  }
  return xe::EncodePng(packed, width, height, channels);
}

dword_result_t XamPngEncodeEx_entry(lpvoid_t pixels_ptr, dword_t width,
                                    dword_t height, dword_t pitch,
                                    lpvoid_t output_ptr,
                                    lpdword_t output_size_ptr,
                                    dword_t has_alpha,
                                    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  X_HRESULT result = X_E_FAIL;
  uint32_t length = 0;
  if (pixels_ptr && output_ptr && output_size_ptr) {
    const std::vector<uint8_t> png = EncodeGuestPng(
        pixels_ptr.as<const uint8_t*>(), width, height, pitch, has_alpha != 0);
    if (!png.empty() && png.size() <= *output_size_ptr) {
      std::ranges::copy(png, output_ptr.as<uint8_t*>());
      length = uint32_t(png.size());
      *output_size_ptr = length;
      result = X_E_SUCCESS;
    }
  }
  return CompletePngCall(result, length, overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamPngEncodeEx, kNone, kImplemented);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(Image);
