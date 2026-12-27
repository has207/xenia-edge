/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/voice_headset.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xam {

dword_result_t XamVoiceIsActiveProcess_entry() {
  // Only voice chat run by the system takes the headset from the title.
  return 1;
}
DECLARE_XAM_EXPORT2(XamVoiceIsActiveProcess, kNone, kImplemented,
                    kHighFrequency);

dword_result_t XamVoiceCreate_entry(dword_t user_index, dword_t max_packets,
                                    lpdword_t out_voice_ptr) {
  const uint32_t voice_ptr =
      kernel_state()->voice_headset()->OpenVoice(user_index, max_packets);
  *out_voice_ptr = voice_ptr;
  return voice_ptr ? X_E_SUCCESS : X_E_INVALIDARG;
}
DECLARE_XAM_EXPORT1(XamVoiceCreate, kNone, kImplemented);

dword_result_t XamVoiceClose_entry(lpunknown_t voice_ptr) {
  kernel_state()->voice_headset()->CloseVoice(voice_ptr.guest_address());
  return 1;
}
DECLARE_XAM_EXPORT1(XamVoiceClose, kNone, kImplemented);

dword_result_t XamVoiceHeadsetPresent_entry(lpunknown_t voice_ptr) {
  return kernel_state()->voice_headset()->IsPresent(voice_ptr.guest_address());
}
DECLARE_XAM_EXPORT2(XamVoiceHeadsetPresent, kNone, kImplemented,
                    kHighFrequency);

dword_result_t XamVoiceSubmitPacket_entry(lpunknown_t voice_ptr, dword_t record,
                                          lpunknown_t packet_ptr) {
  return kernel_state()->voice_headset()->SubmitPacket(
      voice_ptr.guest_address(), record != 0, packet_ptr.guest_address());
}
DECLARE_XAM_EXPORT2(XamVoiceSubmitPacket, kNone, kImplemented, kHighFrequency);

dword_result_t XamVoiceGetMicArrayStatus_entry() {
  // Returning 0 here tells caller mic is not connected
  return 0;
}
DECLARE_XAM_EXPORT1(XamVoiceGetMicArrayStatus, kNone, kStub);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(Voice);
