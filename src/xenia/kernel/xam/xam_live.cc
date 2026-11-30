/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/xam_live.h"

#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xam/xam_xnet.h"

namespace xe {
namespace kernel {
namespace xam {

bool LiveProfileSignedIn(KernelState* kernel_state) {
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    const auto* profile = kernel_state->xam_state()->GetUserProfile(i);
    if (profile && profile->IsLiveEnabled()) {
      return true;
    }
  }
  return false;
}

bool LiveConnected(KernelState* kernel_state) {
  if (!LiveProfileSignedIn(kernel_state)) {
    return false;
  }
  auto xnet = GetXNet(kernel_state);
  return xnet && xnet->online();
}

void UpdateLiveConnection(KernelState* kernel_state) {
  if (!XNetEnabled()) {
    return;
  }
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  const bool online = LiveProfileSignedIn(kernel_state);
  bool changed;
  if (auto xnet = xam->started_xnet()) {
    changed = xnet->SetOnline(online);
  } else {
    // Signing in to Live starts the title's XNet online, which needs the title
    // loaded.
    changed = online && kernel_state->GetExecutableModule() && xam->xnet();
  }
  if (changed) {
    kernel_state->BroadcastNotification(
        kXNotificationLiveConnectionChanged,
        online ? kLogonConnected : kLogonDisconnected);
  }
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
