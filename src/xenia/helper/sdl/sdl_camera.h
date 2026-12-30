/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_HELPER_SDL_SDL_CAMERA_H_
#define XENIA_HELPER_SDL_SDL_CAMERA_H_

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "xenia/base/threading.h"

namespace xe {
namespace helper {
namespace sdl {

// A picture with 2 bytes for each pixel, in Y, Cb, Y, Cr order.
struct CameraFrame {
  int width = 0;
  int height = 0;
  std::vector<uint8_t> pixels;
};

// The part of a camera's picture to keep, as fractions of it.
struct CameraCrop {
  float scale = 1.0f;
  float center_x = 0.5f;
  float center_y = 0.5f;
};

// The mode to capture frames of |width| x |height| in: the smallest that covers
// them or else the largest, then not MJPG, which SDL can't always decode, then
// one that keeps up with |frame_rate|. Null if there are none.
const SDL_CameraSpec* PickCameraSpec(
    std::span<const SDL_CameraSpec* const> specs, int width, int height,
    float frame_rate);

// The part of a |source_width| x |source_height| picture that fills a |width| x
// |height| frame without stretching. |crop| applies to that part.
SDL_Rect GetCameraCropRect(int source_width, int source_height, int width,
                           int height, const CameraCrop& crop);

// Fills |frame|, which has its size set, from |source|.
bool CopyCameraFrame(SDL_Surface* source, const CameraCrop& crop,
                     CameraFrame* frame);

// Picks the frames of a faster camera to keep for one every |interval_ns|.
class CameraFramePacer {
 public:
  explicit CameraFramePacer(uint64_t interval_ns) : interval_ns_(interval_ns) {}
  bool Take(uint64_t timestamp_ns);

 private:
  uint64_t interval_ns_;
  uint64_t next_ns_ = 0;
};

// A host camera.
class SDLCamera {
 public:
  // Null if SDL's camera subsystem doesn't start.
  static std::unique_ptr<SDLCamera> Create();
  ~SDLCamera();

  // Zero if it isn't connected, or if the open one stopped sending frames. A
  // device gets a new ID each time it connects.
  SDL_CameraID FindDevice(const std::string& device_name);

  // |on_frame| runs on a host thread each time a frame arrives, until Close
  // returns.
  bool Open(SDL_CameraID device, int width, int height,
            uint64_t frame_interval_ns, std::function<void()> on_frame);
  // Looks for cameras again if this one stopped sending frames, since SDL still
  // lists a virtual camera that was turned off.
  void Close();

  void SetCrop(const CameraCrop& crop);

  // Takes the latest frame, or returns false if it was taken already. |frame|'s
  // memory is reused.
  bool TakeFrame(CameraFrame* frame);

 private:
  SDLCamera() = default;

  bool HasStopped() const;
  void CaptureFrames(uint64_t frame_interval_ns);

  bool holding_cameras_ = false;
  SDL_Camera* camera_ = nullptr;
  std::unique_ptr<xe::threading::Thread> thread_;
  std::atomic<bool> stopping_ = false;
  // Zero until the first one.
  std::atomic<uint64_t> last_frame_ms_ = 0;
  std::function<void()> on_frame_;
  int width_ = 0;
  int height_ = 0;

  std::mutex mutex_;
  CameraCrop crop_;
  CameraFrame latest_frame_;
  bool has_frame_ = false;
};

}  // namespace sdl
}  // namespace helper
}  // namespace xe

#endif  // XENIA_HELPER_SDL_SDL_CAMERA_H_
