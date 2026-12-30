/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/helper/sdl/sdl_helper.h"

#include <mutex>

#include "xenia/base/assert.h"
#include "xenia/base/logging.h"

namespace xe {
namespace helper {
namespace sdl {
bool SDLHelper::is_prepared_ = false;

static std::mutex subsystem_mutex;

// Locked before |subsystem_mutex|.
static std::mutex camera_mutex;
static uint32_t held_cameras = 0;

bool SDLHelper::Prepare() {
  if (is_prepared_) {
    return true;
  }
  is_prepared_ = true;

  is_prepared_ &= SetHints();
  is_prepared_ &= RedirectLog();

  const int ver = SDL_GetVersion();
  XELOGI("SDL Version {}.{}.{} initialized.", SDL_VERSIONNUM_MAJOR(ver),
         SDL_VERSIONNUM_MINOR(ver), SDL_VERSIONNUM_MICRO(ver));

  return is_prepared_;
}

bool SDLHelper::InitSubsystem(SDL_InitFlags subsystem, const char* name) {
  std::lock_guard lock(subsystem_mutex);
  if (!Prepare() || !SDL_InitSubSystem(subsystem)) {
    XELOGE("SDLHelper: no SDL {}: {}", name, SDL_GetError());
    return false;
  }
  return true;
}

void SDLHelper::QuitSubsystem(SDL_InitFlags subsystem) {
  std::lock_guard lock(subsystem_mutex);
  SDL_QuitSubSystem(subsystem);
}

bool SDLHelper::InitAudio() { return InitSubsystem(SDL_INIT_AUDIO, "audio"); }

void SDLHelper::QuitAudio() { QuitSubsystem(SDL_INIT_AUDIO); }

std::vector<std::string> SDLHelper::GetAudioDeviceNames(bool recording) {
  std::vector<std::string> names;
  int count = 0;
  SDL_AudioDeviceID* devices = recording ? SDL_GetAudioRecordingDevices(&count)
                                         : SDL_GetAudioPlaybackDevices(&count);
  for (int i = 0; i < count; ++i) {
    if (const char* name = SDL_GetAudioDeviceName(devices[i])) {
      names.emplace_back(name);
    }
  }
  SDL_free(devices);
  return names;
}

SDL_AudioDeviceID SDLHelper::FindAudioDevice(bool recording,
                                             const std::string& device_name) {
  SDL_AudioDeviceID found = 0;
  int count = 0;
  SDL_AudioDeviceID* devices = recording ? SDL_GetAudioRecordingDevices(&count)
                                         : SDL_GetAudioPlaybackDevices(&count);
  for (int i = 0; i < count && !found; ++i) {
    const char* name = SDL_GetAudioDeviceName(devices[i]);
    if (name && device_name == name) {
      found = devices[i];
    }
  }
  SDL_free(devices);
  return found;
}

bool SDLHelper::InitCamera() {
  std::lock_guard lock(camera_mutex);
  return InitSubsystem(SDL_INIT_CAMERA, "camera");
}

void SDLHelper::QuitCamera() {
  std::lock_guard lock(camera_mutex);
  QuitSubsystem(SDL_INIT_CAMERA);
}

std::vector<std::string> SDLHelper::GetCameraNames() {
  std::lock_guard lock(camera_mutex);
  std::vector<std::string> names;
  int count = 0;
  SDL_CameraID* cameras = SDL_GetCameras(&count);
  for (int i = 0; i < count; ++i) {
    if (const char* name = SDL_GetCameraName(cameras[i])) {
      names.emplace_back(name);
    }
  }
  SDL_free(cameras);
  return names;
}

SDL_CameraID SDLHelper::FindCamera(const std::string& device_name) {
  std::lock_guard lock(camera_mutex);
  SDL_CameraID found = 0;
  int count = 0;
  SDL_CameraID* cameras = SDL_GetCameras(&count);
  for (int i = 0; i < count && !found; ++i) {
    const char* name = SDL_GetCameraName(cameras[i]);
    if (name && device_name == name) {
      found = cameras[i];
    }
  }
  SDL_free(cameras);
  return found;
}

void SDLHelper::RescanCameras() {
  std::lock_guard lock(camera_mutex);
  if (held_cameras) {
    return;
  }
  int count = 0;
  SDL_CameraID* cameras = SDL_GetCameras(&count);
  uint32_t users = 0;
  while (SDL_WasInit(SDL_INIT_CAMERA)) {
    QuitSubsystem(SDL_INIT_CAMERA);
    ++users;
  }
  for (; users; --users) {
    InitSubsystem(SDL_INIT_CAMERA, "camera");
  }
  // SDL only reports the cameras it finds.
  for (int i = 0; i < count; ++i) {
    SDL_Event event = {};
    event.cdevice.type = SDL_EVENT_CAMERA_DEVICE_REMOVED;
    event.cdevice.which = cameras[i];
    SDL_PushEvent(&event);
  }
  SDL_free(cameras);
}

void SDLHelper::HoldCameras() {
  std::lock_guard lock(camera_mutex);
  ++held_cameras;
}

void SDLHelper::ReleaseCameras() {
  std::lock_guard lock(camera_mutex);
  --held_cameras;
}

void SDLHelper::PumpEvents() {
  std::lock_guard lock(camera_mutex);
  SDL_PumpEvents();
}

bool SDLHelper::SetHints() {
  bool suc = true;

  const auto setHint = [](const char* name, const char* value,
                          bool override_ = false) -> bool {
    // Setting hints with normal priority fails when the hint is set via env
    // vars or a hint with override priority is set, which does not conclude a
    // failure.
    if (!SDL_SetHintWithPriority(
            name, value, override_ ? SDL_HINT_OVERRIDE : SDL_HINT_NORMAL)) {
      const char* msg_fmt =
          "SDLHelper: Unable to set hint \"{}\" to value \"{}\".";
      if (override_) {
        XELOGE(msg_fmt, name, value);
        return false;
      } else {
        XELOGI(msg_fmt, name, value);
      }
    }
    return true;
  };

  suc &= setHint(SDL_HINT_AUDIO_CATEGORY, "playback");

  // SDL3 replaced SDL_HINT_AUDIO_DEVICE_APP_NAME with app metadata. Backends
  // (PulseAudio, PipeWire, WASAPI session names, etc.) read this for the
  // user-facing device label.
  SDL_SetAppMetadata("xenia emulator", nullptr, nullptr);

  // On Windows, SDL's joystick subsystem creates a hidden device-notification
  // window (WM_DEVICECHANGE + raw-input dispatch) on whichever thread inits
  // it. Without this hint that window lives on our SDL worker thread, which
  // doesn't pump Win32 messages — leaving the queue and STA apartment state
  // in a broken state that destabilises the UI thread via cross-apartment
  // marshaling. With it, SDL spawns its own thread that owns and pumps the
  // window. No-op on non-Windows platforms.
  suc &= setHint(SDL_HINT_JOYSTICK_THREAD, "1", true);

  // Force SDL's XInput backend over RAWINPUT: it bakes the XInput SubType
  // into the joystick name (e.g. "XInput Guitar #1"), letting us classify
  // form factor by name.
  suc &= setHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");

  return suc;
}

bool SDLHelper::RedirectLog() {
  // Redirect SDL_Log* output (internal library stuff) to our log system.
  SDL_SetLogOutputFunction(
      [](void* userdata, int category, SDL_LogPriority priority,
         const char* message) {
        const char* msg_fmt = "SDL: {}";
        switch (priority) {
          case SDL_LOG_PRIORITY_VERBOSE:
          case SDL_LOG_PRIORITY_DEBUG:
            XELOGD(msg_fmt, message);
            break;
          case SDL_LOG_PRIORITY_INFO:
            XELOGI(msg_fmt, message);
            break;
          case SDL_LOG_PRIORITY_WARN:
            XELOGW(msg_fmt, message);
            break;
          case SDL_LOG_PRIORITY_ERROR:
          case SDL_LOG_PRIORITY_CRITICAL:
            XELOGE(msg_fmt, message);
            break;
          default:
            XELOGI(msg_fmt, message);
            assert_always("SDL: Unknown log priority");
            break;
        }
      },
      nullptr);
  // SDL itself isn't that talkative. Additionally to this settings there are
  // hints that can be switched on to output additional internal logging
  // information.
  SDL_SetLogPriorities(SDL_LOG_PRIORITY_VERBOSE);
  return true;
}
}  // namespace sdl
}  // namespace helper
}  // namespace xe
