/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/helper/sdl/sdl_speaker.h"

#include <utility>

#include "xenia/base/logging.h"
#include "xenia/base/profiling.h"
#include "xenia/helper/sdl/sdl_helper.h"

namespace xe {
namespace helper {
namespace sdl {

std::unique_ptr<SDLSpeaker> SDLSpeaker::Create() {
  if (!SDLHelper::InitAudio()) {
    return nullptr;
  }
  return std::unique_ptr<SDLSpeaker>(new SDLSpeaker());
}

SDLSpeaker::~SDLSpeaker() {
  Close();
  SDLHelper::QuitAudio();
}

SDL_AudioDeviceID SDLSpeaker::FindDevice(const std::string& device_name) {
  return SDLHelper::FindAudioDevice(false, device_name);
}

SDL_AudioDeviceID SDLSpeaker::FindDefaultDevice() {
  return SDLHelper::GetAudioDeviceNames(false).empty()
             ? 0
             : SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
}

bool SDLSpeaker::Open(SDL_AudioDeviceID device, uint32_t sample_rate,
                      std::function<void()> on_samples_needed) {
  Close();
  on_samples_needed_ = std::move(on_samples_needed);
  SDL_AudioSpec spec = {};
  spec.format = SDL_AUDIO_S16LE;
  spec.channels = 1;
  spec.freq = static_cast<int>(sample_rate);
  stream_ = SDL_OpenAudioDeviceStream(device, &spec, SDLCallback, this);
  if (!stream_ || !SDL_ResumeAudioStreamDevice(stream_)) {
    XELOGE("SDLSpeaker: can't play at {} Hz: {}", sample_rate, SDL_GetError());
    Close();
    return false;
  }
  const char* name = SDL_GetAudioDeviceName(device);
  XELOGI("SDLSpeaker: playing on {} at {} Hz", name ? name : "", sample_rate);
  return true;
}

void SDLSpeaker::Close() {
  if (stream_) {
    // Closes the device too, which waits for a running callback.
    SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
  }
  on_samples_needed_ = nullptr;
}

size_t SDLSpeaker::GetBufferedSamples() {
  const int bytes = SDL_GetAudioStreamQueued(stream_);
  return bytes > 0 ? bytes / sizeof(int16_t) : 0;
}

void SDLSpeaker::Write(const int16_t* samples, size_t count, float volume) {
  SDL_SetAudioStreamGain(stream_, volume);
  SDL_PutAudioStreamData(stream_, samples,
                         static_cast<int>(count * sizeof(int16_t)));
}

void SDLSpeaker::SDLCallback(void* userdata, SDL_AudioStream* stream,
                             int additional_amount, int total_amount) {
  SCOPE_profile_cpu_f("apu");
  static_cast<SDLSpeaker*>(userdata)->on_samples_needed_();
}

}  // namespace sdl
}  // namespace helper
}  // namespace xe
