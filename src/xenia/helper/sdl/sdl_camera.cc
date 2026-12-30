/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/helper/sdl/sdl_camera.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <tuple>
#include <utility>

#include "xenia/base/clock.h"
#include "xenia/base/logging.h"
#include "xenia/base/profiling.h"
#include "xenia/helper/sdl/sdl_helper.h"

namespace xe {
namespace helper {
namespace sdl {

// SDL doesn't tell when a frame arrives.
constexpr auto kPollInterval = std::chrono::milliseconds(4);

// Longer than cameras take between frames in the dark.
constexpr uint64_t kStoppedAfterMs = 2000;

constexpr int kBytesPerPixel = 2;

const SDL_CameraSpec* PickCameraSpec(
    std::span<const SDL_CameraSpec* const> specs, int width, int height,
    float frame_rate) {
  // Lower is better.
  const auto rank = [&](const SDL_CameraSpec* spec) {
    const bool covers = spec->width >= width && spec->height >= height;
    const int64_t area = int64_t(spec->width) * spec->height;
    const float rate =
        spec->framerate_denominator
            ? float(spec->framerate_numerator) / spec->framerate_denominator
            : 0.0f;
    // 29.97 Hz is as good as 30 Hz.
    const bool too_slow = rate < frame_rate * 0.95f;
    return std::tuple(!covers, covers ? area : -area,
                      spec->format == SDL_PIXELFORMAT_MJPG, too_slow,
                      std::abs(rate - frame_rate));
  };
  const auto best = std::ranges::min_element(specs, {}, rank);
  return best != specs.end() ? *best : nullptr;
}

SDL_Rect GetCameraCropRect(int source_width, int source_height, int width,
                           int height, const CameraCrop& crop) {
  SDL_FRect filled = {0.0f, 0.0f, float(source_width), float(source_height)};
  if (int64_t(source_width) * height > int64_t(source_height) * width) {
    filled.w = filled.h * width / height;
    filled.x = (source_width - filled.w) / 2;
  } else {
    filled.h = filled.w * height / width;
    filled.y = (source_height - filled.h) / 2;
  }
  const float cropped_width = filled.w * crop.scale;
  const float cropped_height = filled.h * crop.scale;
  const float x = std::clamp(filled.w * crop.center_x - cropped_width / 2, 0.0f,
                             filled.w - cropped_width);
  const float y = std::clamp(filled.h * crop.center_y - cropped_height / 2,
                             0.0f, filled.h - cropped_height);
  return {int(filled.x + x), int(filled.y + y),
          std::max(int(std::lround(cropped_width)), 1),
          std::max(int(std::lround(cropped_height)), 1)};
}

bool CopyCameraFrame(SDL_Surface* source, const CameraCrop& crop,
                     CameraFrame* frame) {
  const int pitch = frame->width * kBytesPerPixel;
  frame->pixels.resize(size_t(pitch) * frame->height);
  const SDL_Rect rect = GetCameraCropRect(source->w, source->h, frame->width,
                                          frame->height, crop);
  if (source->format == SDL_PIXELFORMAT_YUY2 && source->w == frame->width &&
      source->h == frame->height && rect.w == source->w &&
      rect.h == source->h) {
    for (int y = 0; y < frame->height; ++y) {
      std::memcpy(
          frame->pixels.data() + size_t(y) * pitch,
          static_cast<const uint8_t*>(source->pixels) + y * source->pitch,
          pitch);
    }
    return true;
  }
  if (SDL_ISPIXELFORMAT_FOURCC(source->format) &&
      source->format != SDL_PIXELFORMAT_MJPG) {
    // The same as the frames, so that scaling keeps the colors.
    SDL_SetSurfaceColorspace(source, SDL_COLORSPACE_BT601_LIMITED);
  }
  // SDL overruns its buffer when it converts MJPG to YUY2 directly.
  SDL_Surface* picture = SDL_ConvertSurface(source, SDL_PIXELFORMAT_XRGB8888);
  SDL_Surface* scaled =
      SDL_CreateSurface(frame->width, frame->height, SDL_PIXELFORMAT_XRGB8888);
  const bool copied =
      picture && scaled &&
      SDL_StretchSurface(picture, &rect, scaled, nullptr,
                         SDL_SCALEMODE_LINEAR) &&
      SDL_ConvertPixels(frame->width, frame->height, scaled->format,
                        scaled->pixels, scaled->pitch, SDL_PIXELFORMAT_YUY2,
                        frame->pixels.data(), pitch);
  SDL_DestroySurface(scaled);
  SDL_DestroySurface(picture);
  return copied;
}

bool CameraFramePacer::Take(uint64_t timestamp_ns) {
  if (timestamp_ns + interval_ns_ / 4 < next_ns_) {
    return false;
  }
  const bool is_late = timestamp_ns > next_ns_ + interval_ns_;
  next_ns_ = (is_late ? timestamp_ns : next_ns_) + interval_ns_;
  return true;
}

std::unique_ptr<SDLCamera> SDLCamera::Create() {
  if (!SDLHelper::InitCamera()) {
    return nullptr;
  }
  return std::unique_ptr<SDLCamera>(new SDLCamera());
}

SDLCamera::~SDLCamera() {
  Close();
  SDLHelper::QuitCamera();
}

SDL_CameraID SDLCamera::FindDevice(const std::string& device_name) {
  return HasStopped() ? 0 : SDLHelper::FindCamera(device_name);
}

bool SDLCamera::HasStopped() const {
  const uint64_t last_frame_ms = last_frame_ms_;
  return last_frame_ms &&
         Clock::QueryHostUptimeMillis() - last_frame_ms > kStoppedAfterMs;
}

bool SDLCamera::Open(SDL_CameraID device, int width, int height,
                     uint64_t frame_interval_ns,
                     std::function<void()> on_frame) {
  Close();
  SDLHelper::HoldCameras();
  holding_cameras_ = true;
  // Frames are scaled here, since SDL would stretch them.
  SDL_CameraSpec spec = {SDL_PIXELFORMAT_YUY2, SDL_COLORSPACE_BT601_LIMITED,
                         width, height};
  int count = 0;
  SDL_CameraSpec** specs = SDL_GetCameraSupportedFormats(device, &count);
  if (specs) {
    if (const auto* picked = PickCameraSpec({specs, size_t(count)}, width,
                                            height, 1e9f / frame_interval_ns)) {
      spec = *picked;
    }
    SDL_free(specs);
  }
  camera_ = SDL_OpenCamera(device, &spec);
  const char* name = SDL_GetCameraName(device);
  if (!camera_) {
    XELOGE("SDLCamera: can't open {}: {}", name ? name : "", SDL_GetError());
    Close();
    return false;
  }
  XELOGI("SDLCamera: capturing {}x{} from {} at {}x{}", width, height,
         name ? name : "", spec.width, spec.height);
  width_ = width;
  height_ = height;
  on_frame_ = std::move(on_frame);
  stopping_ = false;
  thread_ = xe::threading::Thread::Create(
      {}, [this, frame_interval_ns]() { CaptureFrames(frame_interval_ns); });
  if (!thread_) {
    Close();
    return false;
  }
  thread_->set_name("SDL Camera");
  return true;
}

void SDLCamera::Close() {
  const bool stopped = HasStopped();
  if (thread_) {
    stopping_ = true;
    xe::threading::Wait(thread_.get());
    thread_.reset();
  }
  if (camera_) {
    SDL_CloseCamera(camera_);
    camera_ = nullptr;
  }
  if (holding_cameras_) {
    SDLHelper::ReleaseCameras();
    holding_cameras_ = false;
  }
  if (stopped) {
    XELOGW("SDLCamera: no more frames arrived");
    SDLHelper::RescanCameras();
  }
  last_frame_ms_ = 0;
  on_frame_ = nullptr;
  std::lock_guard lock(mutex_);
  has_frame_ = false;
}

void SDLCamera::SetCrop(const CameraCrop& crop) {
  std::lock_guard lock(mutex_);
  crop_ = crop;
}

bool SDLCamera::TakeFrame(CameraFrame* frame) {
  std::lock_guard lock(mutex_);
  if (!has_frame_) {
    return false;
  }
  has_frame_ = false;
  std::swap(*frame, latest_frame_);
  return true;
}

void SDLCamera::CaptureFrames(uint64_t frame_interval_ns) {
  CameraFramePacer pacer(frame_interval_ns);
  CameraFrame frame;
  while (!stopping_) {
    // Nothing until the user has allowed it too, on hosts that ask.
    Uint64 timestamp_ns = 0;
    SDL_Surface* surface = SDL_AcquireCameraFrame(camera_, &timestamp_ns);
    if (!surface) {
      xe::threading::Sleep(kPollInterval);
      continue;
    }
    SCOPE_profile_cpu_f("hid");
    last_frame_ms_ = Clock::QueryHostUptimeMillis();
    bool copied = false;
    if (pacer.Take(timestamp_ns)) {
      CameraCrop crop;
      {
        std::lock_guard lock(mutex_);
        crop = crop_;
      }
      frame.width = width_;
      frame.height = height_;
      copied = CopyCameraFrame(surface, crop, &frame);
    }
    SDL_ReleaseCameraFrame(camera_, surface);
    if (copied) {
      {
        std::lock_guard lock(mutex_);
        std::swap(frame, latest_frame_);
        has_frame_ = true;
      }
      on_frame_();
    }
  }
}

}  // namespace sdl
}  // namespace helper
}  // namespace xe
