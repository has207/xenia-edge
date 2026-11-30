/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XAM_LIVE_H_
#define XENIA_KERNEL_XAM_XAM_LIVE_H_

#include <cstdint>

namespace xe {
namespace kernel {

class KernelState;

namespace xam {

// X_ONLINE_S_LOGON_CONNECTION_ESTABLISHED and X_ONLINE_S_LOGON_DISCONNECTED.
inline constexpr uint32_t kLogonConnected = 0x001510F0;
inline constexpr uint32_t kLogonDisconnected = 0x001510F1;

// Whether a Live-enabled profile is signed in.
bool LiveProfileSignedIn(KernelState* kernel_state);
// Live is connected while a Live-enabled profile is signed in and the title's
// XNet runs, which carries Live sessions to other instances.
bool LiveConnected(KernelState* kernel_state);
// Takes the title's XNet online or offline with the profiles signed in and
// tells titles when the Live connection changes.
void UpdateLiveConnection(KernelState* kernel_state);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_XAM_LIVE_H_
