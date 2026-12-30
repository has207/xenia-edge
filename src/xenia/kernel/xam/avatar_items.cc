/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/avatar_items.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/mbedtls/include/mbedtls/sha1.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/base/string_util.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/live_storage_downloads.h"
#include "xenia/kernel/xam/xam_content_device.h"
#include "xenia/kernel/xam/xam_live.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/vfs/devices/xcontent_container_device.h"
#include "xenia/vfs/virtual_file_system.h"

namespace xe {
namespace kernel {
namespace xam {

// The name of an item's package is its ID in hexadecimal.
static std::optional<X_AVATAR_ASSET_ID> ParseAvatarItemName(
    std::string_view name) {
  xe::be<uint64_t> halves[2];
  if (name.size() != 2 * sizeof(halves)) {
    return std::nullopt;
  }
  for (size_t i = 0; i < 2; ++i) {
    uint64_t half;
    const char* begin = name.data() + i * 16;
    const auto [end, error] = std::from_chars(begin, begin + 16, half, 16);
    if (error != std::errc() || end != begin + 16) {
      return std::nullopt;
    }
    halves[i] = half;
  }
  return std::bit_cast<X_AVATAR_ASSET_ID>(halves);
}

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

struct X_LIVE_AVATAR_ASSET {
  be<fourcc_t> magic;          // 0x0 sz:0x4
  le<uint32_t> version;        // 0x4 sz:0x4
  le<uint32_t> header_size;    // 0x8 sz:0x4
  le<uint32_t> time[2];        // 0xC sz:0x8
  le<uint32_t> contents_size;  // 0x14 sz:0x4
  uint32_t unk18;              // 0x18 sz:0x4
  uint8_t sha1[0x14];          // 0x1C sz:0x14 of the contents
  uint8_t signature[0x100];    // 0x30 sz:0x100
  // The contents, with the asset after this.
  X_AVATAR_ASSET_ID id;  // 0x130 sz:0x10
};
static_assert_size(X_LIVE_AVATAR_ASSET, 0x140);

std::vector<uint8_t> ReadLiveAvatarAsset(const X_AVATAR_ASSET_ID& id,
                                         std::span<const uint8_t> file) {
  constexpr size_t kHeaderSize = offsetof(X_LIVE_AVATAR_ASSET, id);
  X_LIVE_AVATAR_ASSET header;
  if (file.size() < sizeof(header)) {
    return {};
  }
  std::memcpy(&header, file.data(), sizeof(header));
  const std::span<const uint8_t> contents = file.subspan(kHeaderSize);
  std::array<uint8_t, sizeof(header.sha1)> sha1;
  if (header.magic != make_fourcc("YTGR") ||
      header.header_size != kHeaderSize ||
      header.contents_size != contents.size() ||
      std::memcmp(&header.id, &id, sizeof(id)) ||
      mbedtls_sha1(contents.data(), contents.size(), sha1.data()) ||
      !std::ranges::equal(sha1, header.sha1)) {
    return {};
  }
  const auto asset = file.subspan(sizeof(header));
  return {asset.begin(), asset.end()};
}

// Where the asset Live has for the item is kept once downloaded.
static std::filesystem::path GetLiveAssetPath(const X_AVATAR_ASSET_ID& id) {
  return StorageFolder(kernel_state()) / "avataritems" /
         fmt::format("{:08X}", id.origin[1].get()) /
         (FormatAssetId(id) + ".bin");
}

static bool HasLiveAsset(const X_AVATAR_ASSET_ID& id) {
  return xe::filesystem::GetInfo(GetLiveAssetPath(id)).has_value();
}

// Runs |done| after trying. False when it can't start now.
static bool DownloadLiveAsset(const X_AVATAR_ASSET_ID& id,
                              std::function<void()> done) {
  if (!CanDownload(kernel_state())) {
    return false;
  }
  std::string url = fmt::format(
      "http://download.xboxlive.com/content/{:08x}/avataritems/v2/{}.bin",
      id.origin[1].get(), FormatAssetId(id));
  auto download = [downloader = kernel_state()->emulator()->downloader(), url,
                   id, path = GetLiveAssetPath(id)] {
    if (xe::filesystem::GetInfo(path)) {
      return true;
    }
    std::vector<uint8_t> file;
    if (!downloader(url, file) || ReadLiveAvatarAsset(id, file).empty() ||
        !SaveStoredFile(path, file)) {
      XELOGW("Can't download the avatar item {}", url);
      return false;
    }
    XELOGI("Downloaded the avatar item {}", url);
    return true;
  };
  return kernel_state()
      ->GetKernelModule<XamModule>("xam.xex")
      ->storage_downloads()
      .Start(std::move(url), std::move(download), std::move(done));
}

std::vector<uint8_t> ReadAvatarItemFile(const X_AVATAR_ASSET_ID& id,
                                        std::string_view name) {
  std::vector<uint8_t> file =
      kernel_state()->content_manager()->ReadPackageFile(
          0, GetAvatarItemContent(id), name);
  if (file.empty() && name == kAvatarItemAsset) {
    file = ReadLiveAvatarAsset(
        id, xe::filesystem::ReadAllBytes(GetLiveAssetPath(id)));
  }
  return file;
}

template <size_t kCount>
static void CopyString(std::u16string_view string,
                       be<char16_t> (&out)[kCount]) {
  xe::string_util::copy_and_swap_truncating(reinterpret_cast<char16_t*>(out),
                                            string, kCount);
}

static bool IsListed(const X_AVATAR_ASSET_ID& id,
                     const AvatarAssetFilter& filter) {
  return id.slots & filter.slots && id.gender & filter.gender & 0xF;
}

static X_AVATAR_ASSET_INFO GetItemInfo(const X_AVATAR_ASSET_ID& id) {
  X_AVATAR_ASSET_INFO info = {};
  info.id = id;
  info.slots = id.slots;
  info.gender = id.gender & 0xF;
  info.flags = X_AVATAR_ASSET_INFO::kListed;
  return info;
}

// Adds what the item's package has to |info|, null when it isn't stored.
static std::unique_ptr<vfs::XContentMetadata> ReadItemPackage(
    X_AVATAR_ASSET_INFO* info) {
  std::vector<uint8_t> buffer;
  if (kernel_state()->content_manager()->GetContentMetadata(
          0, GetAvatarItemContent(info->id), &buffer)) {
    return nullptr;
  }
  auto metadata = std::make_unique<vfs::XContentMetadata>();
  std::memcpy(metadata.get(), buffer.data(), sizeof(*metadata));
  info->flags = info->flags | X_AVATAR_ASSET_INFO::kInstalled;
  const uint8_t versions =
      metadata->metadata_v2.avatar_asset_data.skeleton_version_mask;
  info->skeleton_versions = versions ? versions : X_SKELETON_VERSION::Nxe;
  return metadata;
}

X_AVATAR_ASSET_INFO GetAvatarAwardInfo(const AvatarAward& award,
                                       const TitleInfo& title,
                                       bool with_names) {
  const auto has_flag = [&](AchievementFlags flag) {
    return (award.info.flags & static_cast<uint32_t>(flag)) != 0;
  };
  const bool earned = has_flag(AchievementFlags::kAchieved);

  X_AVATAR_ASSET_INFO info = GetItemInfo(award.info.asset_id);
  uint32_t flags = info.flags | X_AVATAR_ASSET_INFO::kAward;
  if (has_flag(AchievementFlags::kColorizable)) {
    flags |= X_AVATAR_ASSET_INFO::kColorizable;
  }
  if (earned) {
    flags |= X_AVATAR_ASSET_INFO::kEarned;
  }
  info.subcategory = award.info.subcategory;
  info.title_id = title.id;
  info.unlock_time = award.online_unlock_time();
  if (with_names) {
    CopyString(award.name, info.name);
    CopyString(title.title_name, info.title_name);
    if (earned) {
      CopyString(award.earned_description, info.description);
    } else if (has_flag(AchievementFlags::kShowUnachieved)) {
      CopyString(award.unearned_description, info.description);
    } else {
      flags |= X_AVATAR_ASSET_INFO::kSecret;
    }
  }
  info.flags = flags;
  return info;
}

// Older packages only have the first skeleton's asset, Live has the second's.
// TODO: Convert the first one offline, once there are more pairs to compare.
static void UpdateOldItems(std::span<X_AVATAR_ASSET_INFO> items) {
  std::vector<X_AVATAR_ASSET_INFO*> old_items;
  for (X_AVATAR_ASSET_INFO& item : items) {
    if (item.flags & X_AVATAR_ASSET_INFO::kInstalled &&
        !(item.skeleton_versions & X_SKELETON_VERSION::Natal)) {
      old_items.push_back(&item);
    }
  }
  if (old_items.empty()) {
    return;
  }

  // The future is ready once the last download drops the promise.
  auto pending = std::make_shared<std::promise<void>>();
  const auto all_done = pending->get_future();
  bool is_downloading = false;
  for (const X_AVATAR_ASSET_INFO* item : old_items) {
    if (!HasLiveAsset(item->id)) {
      is_downloading |= DownloadLiveAsset(item->id, [pending] {});
    }
  }
  pending.reset();
  if (is_downloading) {
    // The rest is there the next time the items are listed.
    kernel_state()->RunBlockingIo(
        [&all_done] { all_done.wait_for(std::chrono::seconds(10)); },
        GuestScheduler::BlockingCallClass::kConcurrent);
  }
  for (X_AVATAR_ASSET_INFO* item : old_items) {
    if (HasLiveAsset(item->id)) {
      item->skeleton_versions |= X_SKELETON_VERSION::Natal;
    }
  }
}

std::vector<X_AVATAR_ASSET_INFO> ListAvatarItems(
    uint32_t user_index, const AvatarAssetFilter& filter) {
  const bool with_names = filter.flags & AvatarAssetFilter::kWithNames;
  std::vector<X_AVATAR_ASSET_INFO> items;

  if (const auto user =
          kernel_state()->xam_state()->GetUserProfile(user_index)) {
    const auto user_tracker = kernel_state()->xam_state()->user_tracker();
    std::vector<TitleInfo> titles = user_tracker->GetPlayedTitles(user->xuid());
    std::ranges::stable_partition(titles, [](const TitleInfo& title) {
      return title.id == kernel_state()->title_id();
    });
    for (const TitleInfo& title : titles) {
      for (const AvatarAward& award :
           user_tracker->GetUserTitleAvatarAwards(user->xuid(), title.id)) {
        if (!IsListed(award.info.asset_id, filter) ||
            (filter.flags & AvatarAssetFilter::kEarnedAwards &&
             !(award.info.flags &
               static_cast<uint32_t>(AchievementFlags::kAchieved)))) {
          continue;
        }
        ReadItemPackage(
            &items.emplace_back(GetAvatarAwardInfo(award, title, with_names)));
      }
    }
  }

  constexpr uint32_t kDevice = static_cast<uint32_t>(DummyDeviceId::HDD);
  const auto content_manager = kernel_state()->content_manager();
  for (const uint32_t title_id :
       content_manager->ListContentTitleIds(kDevice, 0)) {
    for (const auto& content : content_manager->ListContent(
             kDevice, 0, title_id, XContentType::kAvatarItem)) {
      const auto id = ParseAvatarItemName(content.file_name());
      if (!id || (id->source & 0xF) != X_AVATAR_ASSET_ID::kSourceMarketplace ||
          !IsListed(*id, filter)) {
        continue;
      }
      X_AVATAR_ASSET_INFO info = GetItemInfo(*id);
      const auto metadata = ReadItemPackage(&info);
      if (!metadata) {
        continue;
      }
      const auto& asset = metadata->metadata_v2.avatar_asset_data;
      if (asset.colorizable) {
        info.flags = info.flags | X_AVATAR_ASSET_INFO::kColorizable;
      }
      info.subcategory = asset.sub_category.get();
      if (with_names) {
        CopyString(metadata->display_name(xeGetLanguage(true)), info.name);
      }
      items.push_back(info);
    }
  }
  UpdateOldItems(items);
  return items;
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
