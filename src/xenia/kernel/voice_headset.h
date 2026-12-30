/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_VOICE_HEADSET_H_
#define XENIA_KERNEL_VOICE_HEADSET_H_

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "xenia/apu/g726_decoder.h"
#include "xenia/xbox.h"

namespace xe {
namespace helper {
namespace sdl {
class SDLMicrophone;
class SDLSpeaker;
}  // namespace sdl
}  // namespace helper
namespace kernel {

class KernelState;
struct X_VOICE_PACKET;

// The first user's voice chat headset, which titles drive through XamVoice. It
// records from the host device the |headset_microphone| setting names and plays
// on the one |headset_output| names. Titles see it plugged in while either is
// set and each one set is connected. Without a microphone they get silence, and
// without an output what they play is dropped. The devices are open only while
// a title has the user's voice open, and one that doesn't open counts as
// disconnected. Packets complete on the DPC thread of processor 2.
class VoiceHeadset {
 public:
  explicit VoiceHeadset(KernelState* kernel_state);
  ~VoiceHeadset();

  // These change the |headset_microphone| or |headset_output| setting to
  // another host device, or to none if |device_name| is empty. The microphone
  // is only kept until edge closes. Titles see the headset being replugged.
  void SelectMicrophone(const std::string& device_name);
  void SelectOutput(const std::string& device_name);

  // Returns the guest's voice handle, or zero if there's no such user.
  uint32_t OpenVoice(uint32_t user_index, uint32_t max_packets);
  // Returns once every packet is complete.
  void CloseVoice(uint32_t voice_ptr);

  bool IsPresent(uint32_t voice_ptr);
  X_HRESULT SubmitPacket(uint32_t voice_ptr, bool record, uint32_t packet_ptr);

 private:
  // SDL's IDs of the host devices, zero for those not set.
  struct Devices {
    uint32_t recording = 0;
    uint32_t playback = 0;
    bool plugged_in = false;

    bool operator==(const Devices&) const = default;
  };

  // Unlocks |lock|.
  void Replug(std::unique_lock<std::mutex>& lock);
  bool IsPluggedIn();
  bool HasPendingPackets();

  void QueueDpc();
  void RunDpc();
  // Opens |devices|, or only closes the open ones if they're unplugged.
  void SwitchDevices(const Devices& devices);
  // Completes queued packets until one has to wait. Fails them if |run| is
  // null.
  void RunPackets(std::deque<uint32_t>& packets,
                  bool (VoiceHeadset::*run)(X_VOICE_PACKET*));
  // These return false if the packet has to wait.
  bool RecordPacket(X_VOICE_PACKET* packet);
  bool PlayPacket(X_VOICE_PACKET* packet);
  // Paces the packets of a side without a device by the host clock, moving
  // |due_ms| on by |duration_ms| when one is due.
  static bool IsPacketDue(uint64_t& due_ms, uint64_t duration_ms);

  KernelState* kernel_state_;
  uint32_t voices_ptr_ = 0;
  std::atomic<bool> dpc_queued_ = false;

  std::unique_ptr<helper::sdl::SDLMicrophone> microphone_;
  std::unique_ptr<helper::sdl::SDLSpeaker> speaker_;

  // Never held across a guest memory access.
  std::mutex mutex_;
  bool voice_open_ = false;
  Devices devices_;
  uint64_t next_device_check_ms_ = 0;
  bool looking_for_devices_ = false;
  // The last devices that didn't open. Retried once other devices are selected,
  // one of them reconnects or voice is opened again.
  Devices failed_devices_;
  bool reset_decoder_ = false;
  bool switching_devices_ = false;
  std::deque<uint32_t> record_packets_;
  std::deque<uint32_t> play_packets_;
  // Submitted packets that may still be accessed.
  uint32_t pending_packets_ = 0;

  // Only the thread that set |looking_for_devices_| accesses this.
  bool host_audio_created_ = false;

  // Only the DPC accesses these, or SwitchDevices' host call while
  // |switching_devices_| is set.

  Devices open_devices_;
  bool recording_ = false;
  bool playing_ = false;
  uint64_t silence_due_ms_ = 0;
  uint64_t drop_due_ms_ = 0;
  std::vector<int16_t> recorded_samples_;
  apu::G726Decoder decoder_;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_VOICE_HEADSET_H_
