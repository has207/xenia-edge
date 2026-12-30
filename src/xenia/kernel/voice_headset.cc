/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/voice_headset.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <span>
#include <utility>

#include "xenia/apu/apu_flags.h"
#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/memory.h"
#include "xenia/base/profiling.h"
#include "xenia/helper/sdl/sdl_microphone.h"
#include "xenia/helper/sdl/sdl_speaker.h"
#include "xenia/kernel/host_devices.h"
#include "xenia/kernel/kernel_state.h"

DEFINE_transient_string(
    headset_microphone, "",
    "Name of the recording device for the voice chat headset's microphone. "
    "Other players in a game's voice chat hear what it records. Empty for "
    "none. Games see a headset while this or headset_output is set.",
    "Voice Chat");
DEFINE_string(headset_output, "default",
              "Name of the playback device the voice chat headset plays other "
              "players on, or \"default\" for the one games play on. Empty for "
              "none. Games see a headset while this or headset_microphone is "
              "set.",
              "Voice Chat");
UPDATE_from_string(headset_output, 2026, 12, 30, 15, "");

namespace xe {
namespace kernel {

// Titles treat this as an opaque handle.
struct X_VOICE {
  xe::be<uint32_t> user_index;   // 0x0
  xe::be<uint32_t> max_packets;  // 0x4
};
static_assert_size(X_VOICE, 0x8);

struct X_VOICE_PACKET {
  xe::be<uint32_t> status;       // 0x00
  xe::be<uint32_t> transferred;  // 0x04
  xe::be<uint32_t> buffer_ptr;   // 0x08
  xe::be<uint32_t> size;         // 0x0C
  xe::be<uint32_t> unk_10;       // 0x10
  xe::be<uint32_t> format;       // 0x14
};
static_assert_size(X_VOICE_PACKET, 0x18);

constexpr uint32_t kUserIndex = 0;
constexpr uint8_t kDpcProcessor = 2;

// 100 ms of recording, as much as the microphone buffers. Titles use 160 bytes
// or less.
constexpr uint32_t kMaxPacketSize = 800;

// Titles check for the headset every frame. Long enough for them to see it
// unplugged when another device is selected.
constexpr uint64_t kDeviceCheckIntervalMs = 500;

// Titles ask for recordings in 4-bit G.726 or 8-bit mu-law, and expand either
// in place to four times the size, 16-bit PCM at 16 kHz. They also accept
// packets that are already expanded.
constexpr uint32_t kPcmFormat = 0;
constexpr uint32_t kRecordSampleRate = 16000;
// They play 4-bit G.726 at 8 kHz.
constexpr uint32_t kPlaySampleRate = 8000;
// A packet to play is taken whenever less than this is buffered.
constexpr size_t kPlayBufferSamples = kPlaySampleRate * 40 / 1000;

VoiceHeadset::VoiceHeadset(KernelState* kernel_state)
    : kernel_state_(kernel_state),
      voices_ptr_(kernel_state->memory()->SystemHeapAlloc(sizeof(X_VOICE) *
                                                          XUserMaxUserCount)) {}

VoiceHeadset::~VoiceHeadset() {
  microphone_.reset();
  speaker_.reset();
  kernel_state_->memory()->SystemHeapFree(voices_ptr_);
}

void VoiceHeadset::SelectMicrophone(const std::string& device_name) {
  std::unique_lock lock(mutex_);
  if (device_name == cvars::headset_microphone) {
    return;
  }
  OVERRIDE_PERSIST_string(headset_microphone, device_name);
  Replug(lock);
}

void VoiceHeadset::SelectOutput(const std::string& device_name) {
  std::unique_lock lock(mutex_);
  if (device_name == cvars::headset_output) {
    return;
  }
  OVERRIDE_PERSIST_string(headset_output, device_name);
  Replug(lock);
}

void VoiceHeadset::Replug(std::unique_lock<std::mutex>& lock) {
  devices_ = {};
  failed_devices_ = {};
  next_device_check_ms_ =
      Clock::QueryHostUptimeMillis() + kDeviceCheckIntervalMs;
  const bool voice_open = voice_open_;
  lock.unlock();
  if (voice_open) {
    QueueDpc();
  }
}

uint32_t VoiceHeadset::OpenVoice(uint32_t user_index, uint32_t max_packets) {
  if (user_index >= XUserMaxUserCount) {
    return 0;
  }
  const uint32_t voice_ptr = voices_ptr_ + user_index * sizeof(X_VOICE);
  auto voice = kernel_state_->memory()->TranslateVirtual<X_VOICE*>(voice_ptr);
  voice->user_index = user_index;
  voice->max_packets = max_packets;
  if (user_index == kUserIndex) {
    kernel_state_->StartProcessorDpcThread(kDpcProcessor);
    std::lock_guard lock(mutex_);
    reset_decoder_ = true;
    failed_devices_ = {};
    voice_open_ = true;
  }
  return voice_ptr;
}

void VoiceHeadset::CloseVoice(uint32_t voice_ptr) {
  if (!voice_ptr) {
    return;
  }
  auto voice = kernel_state_->memory()->TranslateVirtual<X_VOICE*>(voice_ptr);
  if (voice->user_index != kUserIndex) {
    return;
  }
  {
    std::lock_guard lock(mutex_);
    if (!voice_open_) {
      return;
    }
    voice_open_ = false;
  }
  QueueDpc();
  while (HasPendingPackets()) {
    GuestScheduler::SpinYield(std::chrono::milliseconds(1));
  }
}

bool VoiceHeadset::IsPresent(uint32_t voice_ptr) {
  if (!voice_ptr) {
    return false;
  }
  auto voice = kernel_state_->memory()->TranslateVirtual<X_VOICE*>(voice_ptr);
  return voice->user_index == kUserIndex && IsPluggedIn();
}

X_HRESULT VoiceHeadset::SubmitPacket(uint32_t voice_ptr, bool record,
                                     uint32_t packet_ptr) {
  if (!packet_ptr) {
    return X_E_INVALIDARG;
  }
  if (!IsPresent(voice_ptr)) {
    return X_HRESULT_FROM_NT(X_STATUS_DEVICE_NOT_CONNECTED);
  }
  auto memory = kernel_state_->memory();
  auto packet = memory->TranslateVirtual<X_VOICE_PACKET*>(packet_ptr);
  if (packet->size > kMaxPacketSize) {
    return X_E_INVALIDARG;
  }
  const uint32_t max_packets =
      memory->TranslateVirtual<X_VOICE*>(voice_ptr)->max_packets;
  {
    std::lock_guard lock(mutex_);
    if (record_packets_.size() + play_packets_.size() >= max_packets) {
      return X_HRESULT_FROM_WIN32(X_ERROR_BUSY);
    }
    ++pending_packets_;
  }
  packet->status = X_STATUS_PENDING;
  packet->transferred = 0;
  packet->unk_10 = 0;
  {
    std::lock_guard lock(mutex_);
    (record ? record_packets_ : play_packets_).push_back(packet_ptr);
  }
  QueueDpc();
  return X_E_SUCCESS;
}

bool VoiceHeadset::HasPendingPackets() {
  std::lock_guard lock(mutex_);
  return pending_packets_ != 0;
}

bool VoiceHeadset::IsPluggedIn() {
  std::string microphone_name;
  std::string output_name;
  {
    std::lock_guard lock(mutex_);
    const uint64_t now = Clock::QueryHostUptimeMillis();
    if (looking_for_devices_ || now < next_device_check_ms_) {
      return devices_.plugged_in;
    }
    next_device_check_ms_ = now + kDeviceCheckIntervalMs;
    microphone_name = cvars::headset_microphone;
    output_name = cvars::headset_output;
    looking_for_devices_ = true;
  }
  Devices devices;
  if (!microphone_name.empty() || !output_name.empty()) {
    if (!host_audio_created_) {
      host_audio_created_ = true;
      kernel_state_->RunBlockingIo(
          [this]() {
            microphone_ = helper::sdl::SDLMicrophone::Create();
            speaker_ = helper::sdl::SDLSpeaker::Create();
          },
          GuestScheduler::BlockingCallClass::kConcurrent);
    }
    if (microphone_ && speaker_) {
      if (!microphone_name.empty()) {
        devices.recording = microphone_->FindDevice(microphone_name);
      }
      if (!output_name.empty()) {
        devices.playback = output_name == kDefaultHostDevice
                               ? speaker_->FindDefaultDevice()
                               : speaker_->FindDevice(output_name);
      }
      // Unplugged if either one set is missing, like a whole headset.
      devices.plugged_in = (microphone_name.empty() || devices.recording) &&
                           (output_name.empty() || devices.playback);
      if (!devices.plugged_in) {
        devices = {};
      }
    }
  }
  {
    std::lock_guard lock(mutex_);
    looking_for_devices_ = false;
    // Other devices may have been selected since.
    if (microphone_name != cvars::headset_microphone ||
        output_name != cvars::headset_output) {
      return devices_.plugged_in;
    }
    if (devices == failed_devices_) {
      devices = {};
    }
    if (devices == devices_) {
      return devices_.plugged_in;
    }
    devices_ = devices;
    if (!voice_open_) {
      return devices.plugged_in;
    }
  }
  QueueDpc();
  return devices.plugged_in;
}

void VoiceHeadset::QueueDpc() {
  if (dpc_queued_.exchange(true)) {
    return;
  }
  kernel_state_->QueueProcessorHostDpc(
      kDpcProcessor, [this](cpu::ppc::PPCContext*) { RunDpc(); });
}

void VoiceHeadset::RunDpc() {
  SCOPE_profile_cpu_f("kernel");
  dpc_queued_.store(false);
  Devices devices;
  bool switching_devices;
  bool reset_decoder;
  {
    std::lock_guard lock(mutex_);
    reset_decoder = std::exchange(reset_decoder_, false);
    if (voice_open_) {
      devices = devices_;
    }
    switching_devices = switching_devices_;
    if (!switching_devices && devices != open_devices_) {
      switching_devices_ = true;
    }
  }
  if (reset_decoder) {
    decoder_.Reset();
  }
  if (!devices.plugged_in) {
    RunPackets(record_packets_, nullptr);
    RunPackets(play_packets_, nullptr);
  }
  // The switch queues another DPC when it's done.
  if (switching_devices) {
    return;
  }
  if (devices != open_devices_) {
    SwitchDevices(devices);
    return;
  }
  RunPackets(record_packets_, &VoiceHeadset::RecordPacket);
  RunPackets(play_packets_, &VoiceHeadset::PlayPacket);
}

void VoiceHeadset::SwitchDevices(const Devices& devices) {
  kernel_state_->guest_scheduler()->PostHostCall(
      [this, devices]() {
        microphone_->Close();
        speaker_->Close();
        recording_ = devices.recording &&
                     microphone_->Open(devices.recording, kRecordSampleRate,
                                       [this]() { QueueDpc(); });
        playing_ = devices.playback &&
                   speaker_->Open(devices.playback, kPlaySampleRate,
                                  [this]() { QueueDpc(); });
        const bool failed = (devices.recording && !recording_) ||
                            (devices.playback && !playing_);
        if (failed) {
          microphone_->Close();
          speaker_->Close();
          recording_ = false;
          playing_ = false;
        }
        open_devices_ = failed ? Devices() : devices;
        {
          std::lock_guard lock(mutex_);
          if (failed && devices_ == devices) {
            failed_devices_ = devices;
            devices_ = {};
          }
          switching_devices_ = false;
        }
        QueueDpc();
      },
      GuestScheduler::BlockingCallClass::kConcurrent);
}

void VoiceHeadset::RunPackets(std::deque<uint32_t>& packets,
                              bool (VoiceHeadset::*run)(X_VOICE_PACKET*)) {
  while (true) {
    uint32_t packet_ptr;
    {
      std::lock_guard lock(mutex_);
      if (packets.empty()) {
        return;
      }
      packet_ptr = packets.front();
    }
    auto packet =
        kernel_state_->memory()->TranslateVirtual<X_VOICE_PACKET*>(packet_ptr);
    if (run && !(this->*run)(packet)) {
      return;
    }
    packet->transferred = packet->size;
    {
      // Titles may submit another packet as soon as the status changes.
      std::lock_guard lock(mutex_);
      packets.pop_front();
    }
    std::atomic_thread_fence(std::memory_order_release);
    packet->status = run ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
    std::lock_guard lock(mutex_);
    --pending_packets_;
  }
}

bool VoiceHeadset::RecordPacket(X_VOICE_PACKET* packet) {
  const uint32_t size = packet->size * 4;
  const uint32_t count = size / sizeof(int16_t);
  uint8_t* buffer =
      kernel_state_->memory()->TranslateVirtual(packet->buffer_ptr);
  if (recording_) {
    recorded_samples_.resize(count);
    if (!microphone_->Read(recorded_samples_.data(), count)) {
      return false;
    }
    xe::copy_and_swap(reinterpret_cast<int16_t*>(buffer),
                      recorded_samples_.data(), count);
  } else {
    if (!IsPacketDue(silence_due_ms_, count * 1000 / kRecordSampleRate)) {
      return false;
    }
    std::memset(buffer, 0, size);
  }
  packet->size = size;
  packet->format = kPcmFormat;
  return true;
}

bool VoiceHeadset::PlayPacket(X_VOICE_PACKET* packet) {
  // Two samples a byte.
  if (playing_ ? speaker_->GetBufferedSamples() >= kPlayBufferSamples
               : !IsPacketDue(drop_due_ms_,
                              packet->size * 2 * 1000 / kPlaySampleRate)) {
    return false;
  }
  // The decoder needs the dropped packets too.
  const auto samples = decoder_.Decode(std::span<const uint8_t>(
      kernel_state_->memory()->TranslateVirtual(packet->buffer_ptr),
      packet->size));
  if (playing_) {
    speaker_->Write(samples.data(), samples.size(),
                    std::min(cvars::headset_volume, 100u) / 100.0f);
  }
  return true;
}

bool VoiceHeadset::IsPacketDue(uint64_t& due_ms, uint64_t duration_ms) {
  // The DPC runs often enough for this on the callbacks of the other device.
  const uint64_t now = Clock::QueryHostUptimeMillis();
  // Time no packet was waiting for isn't made up.
  if (due_ms + duration_ms < now) {
    due_ms = now;
  }
  if (now < due_ms) {
    return false;
  }
  due_ms += duration_ms;
  return true;
}

}  // namespace kernel
}  // namespace xe
