/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_AVATAR_ITEMS_H_
#define XENIA_KERNEL_XAM_AVATAR_ITEMS_H_

#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/xam_avatar.h"

namespace xe {
namespace kernel {
namespace xam {

// Where an item that isn't in the asset packs is stored, for all users.
XCONTENT_AGGREGATE_DATA GetAvatarItemContent(const X_AVATAR_ASSET_ID& id);

// Stores the item of an award the running title comes with.
void InstallAvatarAward(const X_AVATAR_ASSET_ID& id);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_AVATAR_ITEMS_H_
