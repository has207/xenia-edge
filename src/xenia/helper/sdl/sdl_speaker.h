/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_HELPER_SDL_SDL_SPEAKER_H_
#define XENIA_HELPER_SDL_SDL_SPEAKER_H_

#include <SDL3/SDL.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace xe {
namespace helper {
namespace sdl {

// A host playback device, fed mono little-endian 16-bit samples.
class SDLSpeaker {
 public:
  // Null if SDL's audio subsystem doesn't start.
  static std::unique_ptr<SDLSpeaker> Create();
  ~SDLSpeaker();

  // Zero if it isn't connected. A device gets a new ID each time it connects.
  SDL_AudioDeviceID FindDevice(const std::string& device_name);
  // Zero if there are no devices. What plays on it moves along when another
  // device becomes the default.
  SDL_AudioDeviceID FindDefaultDevice();

  // |on_samples_needed| runs on a host thread each time the device is about to
  // take samples, until Close returns. The device plays silence while none are
  // buffered.
  bool Open(SDL_AudioDeviceID device, uint32_t sample_rate,
            std::function<void()> on_samples_needed);
  void Close();

  // Samples written that the device hasn't taken yet.
  size_t GetBufferedSamples();
  void Write(const int16_t* samples, size_t count, float volume);

 private:
  SDLSpeaker() = default;

  static void SDLCallback(void* userdata, SDL_AudioStream* stream,
                          int additional_amount, int total_amount);

  SDL_AudioStream* stream_ = nullptr;
  std::function<void()> on_samples_needed_;
};

}  // namespace sdl
}  // namespace helper
}  // namespace xe

#endif  // XENIA_HELPER_SDL_SDL_SPEAKER_H_
