/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/voice_devices.h"

#include <algorithm>
#include <utility>

#include "xenia/base/cvar.h"
#include "xenia/emulator.h"
#include "xenia/helper/sdl/sdl_helper.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/usb_microphone.h"
#include "xenia/kernel/voice_headset.h"

DECLARE_string(headset_microphone);
DECLARE_string(headset_output);
DECLARE_string(microphone);

namespace xe {
namespace kernel {

static const std::string& GetSelectedName(VoiceDevice device) {
  switch (device) {
    case VoiceDevice::kHeadsetMicrophone:
      return cvars::headset_microphone;
    case VoiceDevice::kHeadsetOutput:
      return cvars::headset_output;
    default:
      return cvars::microphone;
  }
}

VoiceDevices::VoiceDevices(Emulator* emulator) : emulator_(emulator) {}

VoiceDevices::~VoiceDevices() {
  if (audio_initialized_) {
    // Waits for a running callback.
    SDL_RemoveEventWatch(SDLEventWatch, this);
    helper::sdl::SDLHelper::QuitAudio();
  }
}

VoiceDeviceChoice VoiceDevices::GetSelected(VoiceDevice device) {
  const std::string& name = GetSelectedName(device);
  const auto names = GetConnectedNames(device);
  return {name, std::ranges::find(names, name) != names.end(), true};
}

std::vector<VoiceDeviceChoice> VoiceDevices::GetChoices(
    VoiceDevice device, const std::string& selected) {
  std::vector<VoiceDeviceChoice> choices = {{"", false, selected.empty()}};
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

std::vector<VoiceDeviceChoice> VoiceDevices::GetChoices(VoiceDevice device) {
  return GetChoices(device, GetSelectedName(device));
}

void VoiceDevices::Select(VoiceDevice device, const std::string& name) {
  auto* kernel_state = emulator_->kernel_state();
  if (!kernel_state) {
    return;
  }
  switch (device) {
    case VoiceDevice::kHeadsetMicrophone:
      kernel_state->voice_headset()->SelectMicrophone(name);
      break;
    case VoiceDevice::kHeadsetOutput:
      kernel_state->voice_headset()->SelectOutput(name);
      break;
    case VoiceDevice::kUsbMicrophone:
      kernel_state->usb_microphone()->SelectDevice(name);
      break;
  }
}

std::vector<std::string> VoiceDevices::GetConnectedNames(VoiceDevice device) {
  if (!audio_initialized_) {
    if (!helper::sdl::SDLHelper::InitAudio()) {
      return {};
    }
    audio_initialized_ = true;
    SDL_AddEventWatch(SDLEventWatch, this);
  }
  return helper::sdl::SDLHelper::GetAudioDeviceNames(
      device != VoiceDevice::kHeadsetOutput);
}

bool VoiceDevices::SDLEventWatch(void* userdata, SDL_Event* event) {
  if (event->type == SDL_EVENT_AUDIO_DEVICE_ADDED ||
      event->type == SDL_EVENT_AUDIO_DEVICE_REMOVED) {
    static_cast<VoiceDevices*>(userdata)->emulator_->on_voice_devices_changed();
  }
  return true;
}

}  // namespace kernel
}  // namespace xe
