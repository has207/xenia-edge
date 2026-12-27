/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_VOICE_DEVICES_H_
#define XENIA_KERNEL_VOICE_DEVICES_H_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

union SDL_Event;

namespace xe {
class Emulator;
namespace kernel {

// What a host audio device can be selected for.
enum class VoiceDevice {
  kHeadsetMicrophone,
  kHeadsetOutput,
  kUsbMicrophone,
};

// The device a setting selects a host audio device for, if it's one of those.
inline std::optional<VoiceDevice> FindVoiceDevice(std::string_view setting) {
  if (setting == "headset_microphone") {
    return VoiceDevice::kHeadsetMicrophone;
  }
  if (setting == "headset_output") {
    return VoiceDevice::kHeadsetOutput;
  }
  if (setting == "microphone") {
    return VoiceDevice::kUsbMicrophone;
  }
  return std::nullopt;
}

struct VoiceDeviceChoice {
  // In UTF-8, empty for none.
  std::string name;
  bool connected = false;
  bool selected = false;
};

// Lists and selects the host audio devices titles use for voice. Reports
// devices connecting and disconnecting on Emulator::on_voice_devices_changed
// once either has been asked for.
class VoiceDevices {
 public:
  explicit VoiceDevices(Emulator* emulator);
  ~VoiceDevices();

  VoiceDeviceChoice GetSelected(VoiceDevice device);
  // None, then the devices connected now, then |selected| if it's missing.
  std::vector<VoiceDeviceChoice> GetChoices(VoiceDevice device,
                                            const std::string& selected);
  // The same with the device selected now.
  std::vector<VoiceDeviceChoice> GetChoices(VoiceDevice device);
  // Changes the setting. An empty name selects none.
  void Select(VoiceDevice device, const std::string& name);

 private:
  std::vector<std::string> GetConnectedNames(VoiceDevice device);
  static bool SDLEventWatch(void* userdata, SDL_Event* event);

  Emulator* emulator_;
  bool audio_initialized_ = false;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_VOICE_DEVICES_H_
