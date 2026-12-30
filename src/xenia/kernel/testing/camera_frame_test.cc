/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/helper/sdl/sdl_camera.h"

#include <vector>

#include "third_party/catch/include/catch.hpp"

namespace xe::kernel::test {

using namespace xe::helper::sdl;

static SDL_CameraSpec Spec(int width, int height, int fps,
                           SDL_PixelFormat format = SDL_PIXELFORMAT_YUY2) {
  return {format, SDL_COLORSPACE_BT601_LIMITED, width, height, fps, 1};
}

static const SDL_CameraSpec* Pick(const std::vector<SDL_CameraSpec>& specs,
                                  int width, int height, float fps) {
  std::vector<const SDL_CameraSpec*> pointers;
  for (const auto& spec : specs) {
    pointers.push_back(&spec);
  }
  return PickCameraSpec(pointers, width, height, fps);
}

TEST_CASE("The smallest webcam mode that covers a frame is picked",
          "[camera_frame]") {
  const std::vector<SDL_CameraSpec> specs = {
      Spec(1920, 1080, 30), Spec(320, 240, 30), Spec(1280, 720, 30),
      Spec(640, 360, 30)};
  CHECK(Pick(specs, 640, 480, 30) == &specs[2]);
  CHECK(Pick(specs, 160, 120, 30) == &specs[1]);
  // None covers it, so the largest.
  CHECK(Pick(specs, 2560, 1920, 30) == &specs[0]);
  CHECK(Pick({}, 640, 480, 30) == nullptr);
}

TEST_CASE("Of the webcam modes of a size the best rate is picked",
          "[camera_frame]") {
  const std::vector<SDL_CameraSpec> specs = {
      Spec(640, 480, 60), Spec(640, 480, 10), Spec(640, 480, 30)};
  CHECK(Pick(specs, 640, 480, 30) == &specs[2]);
  CHECK(Pick(specs, 640, 480, 10) == &specs[1]);
  CHECK(Pick(specs, 640, 480, 60) == &specs[0]);
  // Too fast is better than too slow.
  CHECK(Pick(specs, 640, 480, 20) == &specs[2]);
}

TEST_CASE("An MJPG webcam mode is only picked for its size", "[camera_frame]") {
  const std::vector<SDL_CameraSpec> specs = {
      Spec(640, 480, 30, SDL_PIXELFORMAT_MJPG), Spec(640, 480, 15),
      Spec(320, 240, 30, SDL_PIXELFORMAT_MJPG)};
  CHECK(Pick(specs, 640, 480, 30) == &specs[1]);
  CHECK(Pick(specs, 320, 240, 30) == &specs[2]);
}

static bool IsRect(const SDL_Rect& rect, const SDL_Rect& expected) {
  return SDL_RectsEqual(&rect, &expected);
}

TEST_CASE("A webcam picture is cropped to the frame's proportions",
          "[camera_frame]") {
  CHECK(IsRect(GetCameraCropRect(640, 480, 320, 240, {}), {0, 0, 640, 480}));
  CHECK(IsRect(GetCameraCropRect(1280, 720, 640, 480, {}), {160, 0, 960, 720}));
  CHECK(IsRect(GetCameraCropRect(480, 640, 640, 480, {}), {0, 140, 480, 360}));
}

TEST_CASE("Zooming crops around the center it's given", "[camera_frame]") {
  CHECK(IsRect(GetCameraCropRect(1280, 960, 640, 480, {0.5f, 0.5f, 0.5f}),
               {320, 240, 640, 480}));
  CHECK(IsRect(GetCameraCropRect(1280, 960, 640, 480, {0.5f, 0.25f, 0.75f}),
               {0, 480, 640, 480}));
  // Past the edge of the cropped picture.
  CHECK(IsRect(GetCameraCropRect(1280, 720, 640, 480, {0.5f, 0.0f, 1.0f}),
               {160, 360, 480, 360}));
}

TEST_CASE("Webcam frames are dropped down to the rate asked for",
          "[camera_frame]") {
  const auto count = [](uint64_t source_ns, uint64_t wanted_ns) {
    CameraFramePacer pacer(wanted_ns);
    int taken = 0;
    for (uint64_t i = 1; i <= 60; ++i) {
      // Webcams don't keep perfect time.
      const uint64_t jitter = i % 2 * source_ns / 10;
      taken += pacer.Take(1000000000 + i * source_ns + jitter);
    }
    return taken;
  };
  CHECK(count(33333333, 33333333) == 60);
  CHECK(count(16666667, 33333333) == 30);
  CHECK(count(40000000, 33333333) == 60);
}

TEST_CASE("A webcam picture is converted to the frame's size",
          "[camera_frame]") {
  constexpr int kWidth = 64;
  constexpr int kHeight = 48;
  std::vector<uint8_t> pixels(kWidth * kHeight * 2);
  for (size_t i = 0; i < pixels.size(); i += 4) {
    // Bright on the left half and dark on the right half.
    const uint8_t luma = i / 2 % kWidth < kWidth / 2 ? 200 : 50;
    pixels[i] = pixels[i + 2] = luma;
    pixels[i + 1] = pixels[i + 3] = 128;
  }
  SDL_Surface* source = SDL_CreateSurfaceFrom(
      kWidth, kHeight, SDL_PIXELFORMAT_YUY2, pixels.data(), kWidth * 2);
  REQUIRE(source);

  CameraFrame frame = {kWidth, kHeight, {}};
  REQUIRE(CopyCameraFrame(source, {}, &frame));
  CHECK(frame.pixels == pixels);

  frame = {32, 24, {}};
  REQUIRE(CopyCameraFrame(source, {}, &frame));
  REQUIRE(frame.pixels.size() == 32 * 24 * 2);
  CHECK(frame.pixels[4 * 2] == Approx(200).margin(3));
  CHECK(frame.pixels[4 * 2 + 1] == Approx(128).margin(3));
  CHECK(frame.pixels[28 * 2] == Approx(50).margin(3));

  // Only the left half.
  REQUIRE(CopyCameraFrame(source, {0.5f, 0.25f, 0.5f}, &frame));
  CHECK(frame.pixels[28 * 2] == Approx(200).margin(3));
  SDL_DestroySurface(source);
}

TEST_CASE("Zooming keeps a webcam picture's colors", "[camera_frame]") {
  constexpr int kWidth = 64;
  constexpr int kHeight = 48;
  const uint8_t color[] = {110, 90, 110, 170};
  std::vector<uint8_t> pixels(kWidth * kHeight * 2);
  for (size_t i = 0; i < pixels.size(); ++i) {
    pixels[i] = color[i % 4];
  }
  SDL_Surface* source = SDL_CreateSurfaceFrom(
      kWidth, kHeight, SDL_PIXELFORMAT_YUY2, pixels.data(), kWidth * 2);
  REQUIRE(source);
  const auto colorspace =
      GENERATE(SDL_COLORSPACE_BT601_LIMITED, SDL_COLORSPACE_BT709_LIMITED,
               SDL_COLORSPACE_SRGB);
  REQUIRE(SDL_SetSurfaceColorspace(source, colorspace));

  CameraFrame frame = {kWidth, kHeight, {}};
  REQUIRE(CopyCameraFrame(source, {0.5f, 0.5f, 0.5f}, &frame));
  const size_t middle = (kHeight / 2 * kWidth + kWidth / 2) * 2;
  for (int i = 0; i < 4; ++i) {
    CHECK(frame.pixels[middle + i] == Approx(color[i]).margin(3));
  }
  SDL_DestroySurface(source);
}

TEST_CASE("An RGB webcam picture is converted", "[camera_frame]") {
  SDL_Surface* source = SDL_CreateSurface(64, 48, SDL_PIXELFORMAT_XRGB8888);
  REQUIRE(source);
  REQUIRE(SDL_FillSurfaceRect(source, nullptr, 0xFFFFFFFF));
  CameraFrame frame = {64, 48, {}};
  REQUIRE(CopyCameraFrame(source, {}, &frame));
  CHECK(frame.pixels[0] == Approx(235).margin(3));
  CHECK(frame.pixels[1] == Approx(128).margin(3));
  SDL_DestroySurface(source);
}

}  // namespace xe::kernel::test
