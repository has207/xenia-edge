/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_HELPER_SDL_SDL_MICROPHONE_H_
#define XENIA_HELPER_SDL_SDL_MICROPHONE_H_

#include <SDL3/SDL.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace xe {
namespace helper {
namespace sdl {

// A host recording device, read as mono little-endian 16-bit samples.
class SDLMicrophone {
 public:
  // Null if SDL's audio subsystem doesn't start. |on_devices_changed| runs on
  // the thread that pumps SDL events after a recording device connects or
  // disconnects.
  static std::unique_ptr<SDLMicrophone> Create(
      std::function<void()> on_devices_changed = nullptr);
  ~SDLMicrophone();

  // Names of the recording devices connected now, in UTF-8.
  std::vector<std::string> GetDeviceNames();
  // Zero if it isn't connected. A device gets a new ID each time it connects.
  SDL_AudioDeviceID FindDevice(const std::string& device_name);

  // |on_samples| runs on a host thread each time samples arrive, until Close
  // returns.
  bool Open(SDL_AudioDeviceID device, uint32_t sample_rate,
            std::function<void()> on_samples);
  void Close();

  // Takes |count| samples, or takes none and returns false while fewer are
  // buffered.
  bool Read(int16_t* samples, size_t count);

 private:
  explicit SDLMicrophone(std::function<void()> on_devices_changed);

  static bool SDLEventWatch(void* userdata, SDL_Event* event);
  static void SDLCallback(void* userdata, SDL_AudioStream* stream,
                          int additional_amount, int total_amount);

  const std::function<void()> on_devices_changed_;
  SDL_AudioStream* stream_ = nullptr;
  std::function<void()> on_samples_;
  int max_buffered_bytes_ = 0;
};

}  // namespace sdl
}  // namespace helper
}  // namespace xe

#endif  // XENIA_HELPER_SDL_SDL_MICROPHONE_H_
