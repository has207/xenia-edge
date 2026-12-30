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

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "xenia/kernel/xam/avatar_pack.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/user_tracker.h"
#include "xenia/kernel/xam/xam_avatar.h"

namespace xe {
namespace kernel {
namespace xam {

// Where an item that isn't in the asset packs is stored, for all users.
XCONTENT_AGGREGATE_DATA GetAvatarItemContent(const X_AVATAR_ASSET_ID& id);

// The files in an item's package.
constexpr std::string_view kAvatarItemAsset = "asset_v2.bin";
constexpr std::string_view kAvatarItemIcon = "icon.png";

// Empty when the item isn't stored.
std::vector<uint8_t> ReadAvatarItemFile(const X_AVATAR_ASSET_ID& id,
                                        std::string_view name);

// The asset in a file from Live, empty when it's damaged or of another item.
std::vector<uint8_t> ReadLiveAvatarAsset(const X_AVATAR_ASSET_ID& id,
                                         std::span<const uint8_t> file);

// An award as titles list it, without what its package tells.
X_AVATAR_ASSET_INFO GetAvatarAwardInfo(const AvatarAward& award,
                                       const TitleInfo& title, bool with_names);

// The user's awards, the running title's first, then marketplace items.
std::vector<X_AVATAR_ASSET_INFO> ListAvatarItems(
    uint32_t user_index, const AvatarAssetFilter& filter);

// Stores the item of an award the running title comes with.
void InstallAvatarAward(const X_AVATAR_ASSET_ID& id);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_AVATAR_ITEMS_H_
