/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/helper/sdl/sdl_microphone.h"

#include <algorithm>
#include <mutex>
#include <utility>

#include "xenia/base/logging.h"
#include "xenia/base/profiling.h"
#include "xenia/helper/sdl/sdl_helper.h"

namespace xe {
namespace helper {
namespace sdl {

// Older samples are dropped past this, so a title that stops reading for a
// while doesn't fall behind.
constexpr uint32_t kMaxBufferedMs = 100;

// SDL's subsystem reference counts aren't thread-safe.
static std::mutex subsystem_mutex;

std::unique_ptr<SDLMicrophone> SDLMicrophone::Create(
    std::function<void()> on_devices_changed) {
  std::lock_guard lock(subsystem_mutex);
  if (!SDLHelper::Prepare() || !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    XELOGE("SDLMicrophone: no SDL audio: {}", SDL_GetError());
    return nullptr;
  }
  return std::unique_ptr<SDLMicrophone>(
      new SDLMicrophone(std::move(on_devices_changed)));
}

SDLMicrophone::SDLMicrophone(std::function<void()> on_devices_changed)
    : on_devices_changed_(std::move(on_devices_changed)) {
  if (on_devices_changed_) {
    SDL_AddEventWatch(SDLEventWatch, this);
  }
}

SDLMicrophone::~SDLMicrophone() {
  if (on_devices_changed_) {
    // Waits for a running callback.
    SDL_RemoveEventWatch(SDLEventWatch, this);
  }
  Close();
  std::lock_guard lock(subsystem_mutex);
  SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

SDL_AudioDeviceID SDLMicrophone::FindDevice(const std::string& device_name) {
  SDL_AudioDeviceID found = 0;
  int count = 0;
  SDL_AudioDeviceID* devices = SDL_GetAudioRecordingDevices(&count);
  for (int i = 0; i < count && !found; ++i) {
    const char* name = SDL_GetAudioDeviceName(devices[i]);
    if (name && device_name == name) {
      found = devices[i];
    }
  }
  SDL_free(devices);
  return found;
}

std::vector<std::string> SDLMicrophone::GetDeviceNames() {
  std::vector<std::string> names;
  int count = 0;
  SDL_AudioDeviceID* devices = SDL_GetAudioRecordingDevices(&count);
  for (int i = 0; i < count; ++i) {
    if (const char* name = SDL_GetAudioDeviceName(devices[i])) {
      names.emplace_back(name);
    }
  }
  SDL_free(devices);
  return names;
}

bool SDLMicrophone::Open(SDL_AudioDeviceID device, uint32_t sample_rate,
                         std::function<void()> on_samples) {
  Close();
  on_samples_ = std::move(on_samples);
  max_buffered_bytes_ =
      static_cast<int>(sample_rate * sizeof(int16_t) * kMaxBufferedMs / 1000);
  SDL_AudioSpec spec = {};
  spec.format = SDL_AUDIO_S16LE;
  spec.channels = 1;
  spec.freq = static_cast<int>(sample_rate);
  stream_ = SDL_OpenAudioDeviceStream(device, &spec, SDLCallback, this);
  if (!stream_ || !SDL_ResumeAudioStreamDevice(stream_)) {
    XELOGE("SDLMicrophone: can't record at {} Hz: {}", sample_rate,
           SDL_GetError());
    Close();
    return false;
  }
  const char* name = SDL_GetAudioDeviceName(device);
  XELOGI("SDLMicrophone: recording from {} at {} Hz", name ? name : "",
         sample_rate);
  return true;
}

void SDLMicrophone::Close() {
  if (stream_) {
    // Closes the device too, which waits for a running callback.
    SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
  }
  on_samples_ = nullptr;
}

bool SDLMicrophone::Read(int16_t* samples, size_t count) {
  const int bytes = static_cast<int>(count * sizeof(int16_t));
  return SDL_GetAudioStreamAvailable(stream_) >= bytes &&
         SDL_GetAudioStreamData(stream_, samples, bytes) == bytes;
}

bool SDLMicrophone::SDLEventWatch(void* userdata, SDL_Event* event) {
  if ((event->type == SDL_EVENT_AUDIO_DEVICE_ADDED ||
       event->type == SDL_EVENT_AUDIO_DEVICE_REMOVED) &&
      event->adevice.recording) {
    static_cast<SDLMicrophone*>(userdata)->on_devices_changed_();
  }
  return true;
}

void SDLMicrophone::SDLCallback(void* userdata, SDL_AudioStream* stream,
                                int additional_amount, int total_amount) {
  SCOPE_profile_cpu_f("apu");
  auto microphone = static_cast<SDLMicrophone*>(userdata);
  int excess =
      SDL_GetAudioStreamAvailable(stream) - microphone->max_buffered_bytes_;
  while (excess > 0) {
    uint8_t dropped[1024];
    const int read = SDL_GetAudioStreamData(
        stream, dropped, std::min(excess, static_cast<int>(sizeof(dropped))));
    if (read <= 0) {
      break;
    }
    excess -= read;
  }
  microphone->on_samples_();
}

}  // namespace sdl
}  // namespace helper
}  // namespace xe
