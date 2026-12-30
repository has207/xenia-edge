/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/host_devices.h"

#include <algorithm>
#include <utility>

#include "xenia/base/cvar.h"
#include "xenia/emulator.h"
#include "xenia/helper/sdl/sdl_helper.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/usb_camera.h"
#include "xenia/kernel/usb_microphone.h"
#include "xenia/kernel/voice_headset.h"

DECLARE_string(camera);
DECLARE_string(headset_microphone);
DECLARE_string(headset_output);
DECLARE_string(microphone);

namespace xe {
namespace kernel {

static const std::string& GetSelectedName(HostDevice device) {
  switch (device) {
    case HostDevice::kHeadsetMicrophone:
      return cvars::headset_microphone;
    case HostDevice::kHeadsetOutput:
      return cvars::headset_output;
    case HostDevice::kCamera:
      return cvars::camera;
    default:
      return cvars::microphone;
  }
}

HostDevices::HostDevices(Emulator* emulator) : emulator_(emulator) {}

HostDevices::~HostDevices() {
  if (audio_initialized_ || camera_initialized_) {
    // Waits for a running callback.
    SDL_RemoveEventWatch(SDLEventWatch, this);
  }
  if (audio_initialized_) {
    helper::sdl::SDLHelper::QuitAudio();
  }
  if (camera_initialized_) {
    helper::sdl::SDLHelper::QuitCamera();
  }
}

HostDeviceChoice HostDevices::GetSelected(HostDevice device) {
  const std::string& name = GetSelectedName(device);
  if (name.empty()) {
    return {"", false, true};
  }
  const auto names = GetConnectedNames(device);
  return {name, std::ranges::find(names, name) != names.end(), true};
}

std::vector<HostDeviceChoice> HostDevices::GetChoices(
    HostDevice device, const std::string& selected) {
  std::vector<HostDeviceChoice> choices = {{"", false, selected.empty()}};
  bool found = selected.empty();
  for (std::string& name : GetConnectedNames(device)) {
    const bool is_selected = name == selected;
    found |= is_selected;
    choices.push_back({std::move(name), true, is_selected});
  }
  if (!found) {
    choices.push_back({selected, false, true});
  }
  return choices;
}

std::vector<HostDeviceChoice> HostDevices::GetChoices(HostDevice device) {
  return GetChoices(device, GetSelectedName(device));
}

void HostDevices::RescanCameras() {
  if (!GetSelected(HostDevice::kCamera).connected) {
    helper::sdl::SDLHelper::RescanCameras();
  }
}

void HostDevices::Select(HostDevice device, const std::string& name) {
  auto* kernel_state = emulator_->kernel_state();
  if (!kernel_state) {
    return;
  }
  switch (device) {
    case HostDevice::kHeadsetMicrophone:
      kernel_state->voice_headset()->SelectMicrophone(name);
      break;
    case HostDevice::kHeadsetOutput:
      kernel_state->voice_headset()->SelectOutput(name);
      break;
    case HostDevice::kUsbMicrophone:
      kernel_state->usb_microphone()->SelectDevice(name);
      break;
    case HostDevice::kCamera:
      kernel_state->usb_camera()->SelectDevice(name);
      break;
  }
}

std::vector<std::string> HostDevices::GetConnectedNames(HostDevice device) {
  const bool is_camera = device == HostDevice::kCamera;
  bool& initialized = is_camera ? camera_initialized_ : audio_initialized_;
  if (!initialized) {
    if (is_camera ? !helper::sdl::SDLHelper::InitCamera()
                  : !helper::sdl::SDLHelper::InitAudio()) {
      return {};
    }
    if (!audio_initialized_ && !camera_initialized_) {
      SDL_AddEventWatch(SDLEventWatch, this);
    }
    initialized = true;
  }
  if (is_camera) {
    return helper::sdl::SDLHelper::GetCameraNames();
  }
  const bool is_output = device == HostDevice::kHeadsetOutput;
  auto names = helper::sdl::SDLHelper::GetAudioDeviceNames(!is_output);
  if (is_output && !names.empty()) {
    names.insert(names.begin(), kDefaultHostDevice);
  }
  return names;
}

bool HostDevices::SDLEventWatch(void* userdata, SDL_Event* event) {
  if (event->type == SDL_EVENT_AUDIO_DEVICE_ADDED ||
      event->type == SDL_EVENT_AUDIO_DEVICE_REMOVED ||
      event->type == SDL_EVENT_CAMERA_DEVICE_ADDED ||
      event->type == SDL_EVENT_CAMERA_DEVICE_REMOVED) {
    static_cast<HostDevices*>(userdata)->emulator_->on_host_devices_changed();
  }
  return true;
}

}  // namespace kernel
}  // namespace xe
