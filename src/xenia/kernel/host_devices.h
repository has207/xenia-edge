/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_HOST_DEVICES_H_
#define XENIA_KERNEL_HOST_DEVICES_H_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

union SDL_Event;

namespace xe {
class Emulator;
namespace kernel {

// What a host device can be selected for.
enum class HostDevice {
  kHeadsetMicrophone,
  kHeadsetOutput,
  kUsbMicrophone,
  kCamera,
};

// The headset output's name for the device the title's own audio plays on.
inline constexpr char kDefaultHostDevice[] = "default";

// The device a saved setting selects a host device for, if it's one of those.
inline std::optional<HostDevice> FindHostDevice(std::string_view setting) {
  if (setting == "headset_output") {
    return HostDevice::kHeadsetOutput;
  }
  return std::nullopt;
}

struct HostDeviceChoice {
  // In UTF-8, empty for none.
  std::string name;
  bool connected = false;
  bool selected = false;

  bool operator==(const HostDeviceChoice&) const = default;
};

// Lists and selects the host audio devices and cameras titles use. Reports ones
// connecting and disconnecting on Emulator::on_host_devices_changed once
// devices of their kind have been looked for.
class HostDevices {
 public:
  explicit HostDevices(Emulator* emulator);
  ~HostDevices();

  HostDeviceChoice GetSelected(HostDevice device);
  // None, then the devices connected now, then |selected| if it's missing.
  std::vector<HostDeviceChoice> GetChoices(HostDevice device,
                                           const std::string& selected);
  // The same with the device selected now.
  std::vector<HostDeviceChoice> GetChoices(HostDevice device);
  // Updates the cameras connected now. Does nothing while the selected one is.
  void RescanCameras();
  // Changes the setting. An empty name selects none.
  void Select(HostDevice device, const std::string& name);

 private:
  std::vector<std::string> GetConnectedNames(HostDevice device);
  static bool SDLEventWatch(void* userdata, SDL_Event* event);

  Emulator* emulator_;
  bool audio_initialized_ = false;
  bool camera_initialized_ = false;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_HOST_DEVICES_H_
