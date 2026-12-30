/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/avatar_items.h"

#include <string>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/xam_content_device.h"
#include "xenia/vfs/devices/xcontent_container_device.h"
#include "xenia/vfs/virtual_file_system.h"

namespace xe {
namespace kernel {
namespace xam {

XCONTENT_AGGREGATE_DATA GetAvatarItemContent(const X_AVATAR_ASSET_ID& id) {
  XCONTENT_AGGREGATE_DATA data = {};
  data.device_id = static_cast<uint32_t>(DummyDeviceId::HDD);
  data.content_type = XContentType::kAvatarItem;
  data.title_id = id.origin[1];
  const auto id_halves = reinterpret_cast<const xe::be<uint64_t>*>(&id);
  data.set_file_name(
      fmt::format("{:016X}{:016X}", id_halves[0].get(), id_halves[1].get()));
  return data;
}

// The ID in the names of files on Live and in titles.
static std::string FormatAssetId(const X_AVATAR_ASSET_ID& id) {
  return fmt::format("{:08x}-{:04x}-{:02x}{:02x}-{:04x}-{:04x}{:08x}",
                     id.slots.get(), id.index.get(), id.source, id.gender,
                     id.origin[0] >> 16, id.origin[0] & 0xFFFF,
                     id.origin[1].get());
}

void InstallAvatarAward(const X_AVATAR_ASSET_ID& id) {
  // The title has a package with a package for each award in it.
  const std::string name = FormatAssetId(id) + ".acp";
  for (const char* path : {"update:\\AvatarAwards", "game:\\AvatarAwards"}) {
    vfs::Entry* awards = kernel_state()->file_system()->ResolvePath(path);
    if (!awards) {
      continue;
    }
    const auto device =
        vfs::XContentContainerDevice::CreateContentDevice("", awards);
    if (!device || !device->Initialize()) {
      continue;
    }
    const std::vector<uint8_t> package = device->ReadFile(name);
    if (!package.empty()) {
      const X_RESULT result = kernel_state()->content_manager()->StorePackage(
          0, GetAvatarItemContent(id), package);
      XELOGI("Storing avatar award {}: {:08X}", name, result);
      return;
    }
  }
  XELOGW("The title doesn't come with avatar award {}", name);
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
