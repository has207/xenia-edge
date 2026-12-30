/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_HELPER_SDL_SDL_HELPER_H_
#define XENIA_HELPER_SDL_SDL_HELPER_H_

#include <SDL3/SDL.h>

#include <string>
#include <vector>

namespace xe {
namespace helper {
namespace sdl {
// This helper class exists to independently use SDL from different parts of
// xenia.
class SDLHelper {
 public:
  // To configure the SDL library for use in xenia call this function before
  // SDL_InitSubSystem() is called.
  static bool Prepare();
  static bool IsPrepared() { return is_prepared_; }

  // Prepares SDL and starts its audio subsystem. Each success needs a
  // QuitAudio call. SDL's subsystem reference counts aren't thread-safe, so
  // these take a lock.
  static bool InitAudio();
  static void QuitAudio();

  // Names of the recording or playback devices connected now, in UTF-8. These
  // need the audio subsystem started.
  static std::vector<std::string> GetAudioDeviceNames(bool recording);
  // Zero if it isn't connected. A device gets a new ID each time it connects.
  static SDL_AudioDeviceID FindAudioDevice(bool recording,
                                           const std::string& device_name);

  // The same for the camera subsystem.
  static bool InitCamera();
  static void QuitCamera();
  static std::vector<std::string> GetCameraNames();
  static SDL_CameraID FindCamera(const std::string& device_name);
  // Looks for cameras again, since SDL misses most of those connected later.
  // This restarts the camera subsystem, so it does nothing while one is held.
  static void RescanCameras();
  static void HoldCameras();
  static void ReleaseCameras();

  // Call this instead of SDL_PumpEvents, which reads the cameras without
  // checking that the subsystem isn't stopping.
  static void PumpEvents();

 private:
  static bool InitSubsystem(SDL_InitFlags subsystem, const char* name);
  static void QuitSubsystem(SDL_InitFlags subsystem);
  static bool SetHints();
  static bool RedirectLog();

 private:
  static bool is_prepared_;
};
}  // namespace sdl
}  // namespace helper
}  // namespace xe

#endif  // XENIA_HELPER_SDL_SDL_HELPER_H_
