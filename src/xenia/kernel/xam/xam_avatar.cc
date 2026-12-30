/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/xam_avatar.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <utility>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/avatar_animation.h"
#include "xenia/kernel/xam/avatar_assets.h"
#include "xenia/kernel/xam/avatar_items.h"
#include "xenia/kernel/xam/avatar_manifest.h"
#include "xenia/kernel/xam/avatar_pack.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xam/xam_ui.h"
#include "xenia/kernel/xenumerator.h"

namespace xe {
namespace kernel {
namespace xam {

// What the title initialized avatars with.
static std::atomic<uint32_t> title_version = 3;
static std::atomic<uint32_t> title_coordinate_mode = 1;

static X_SKELETON_VERSION GetTitleSkeletonVersion() {
  return title_version < 3 ? X_SKELETON_VERSION::Nxe
                           : X_SKELETON_VERSION::Natal;
}

static bool IsTitleZFlipped() { return title_coordinate_mode != 1; }
static bool IsTitleAnimationZFlipped() {
  return IsTitleZFlipped() && title_version > 1;
}

// Success only means that the request was queued when there is an overlapped.
static uint32_t CompleteCall(X_HRESULT result, uint32_t overlapped_ptr) {
  if (!overlapped_ptr) {
    return result;
  }
  kernel_state()->CompleteOverlappedImmediateEx(
      overlapped_ptr,
      XFAILED(result) ? X_ERROR_FUNCTION_FAILED : X_ERROR_SUCCESS, result, 0);
  return X_E_SUCCESS;
}

static void NotifyMissingAvatarPacks() {
  if (kernel_state()->xam_state()->missing_avatar_packs_notified_.exchange(
          true)) {
    return;
  }
  XELOGW("Avatars need the asset packs of the system files");
  ShowToast(kernel_state(), "Avatars need the system files",
            "Close the game and pick Install System Files in the Tools menu.");
}

// Start/End
dword_result_t XamAvatarInitialize_entry(
    dword_t version,           // 1, 2, 4, etc
    dword_t coordinate_mode,   // 0 or 1
    dword_t processor_number,  // for thread creation?
    lpdword_t function_ptrs,   // 20b, 5 pointers
    lpdword_t unk5,            // data segment ptr
    dword_t unk6               // flags - 0x00300000, 0x30, etc
) {
  title_version = version;
  title_coordinate_mode = coordinate_mode;
  if (!AvatarPacks::Get()) {
    NotifyMissingAvatarPacks();
    return ~0u;
  }
  return X_STATUS_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamAvatarInitialize, kAvatars, kSketchy);

void XamAvatarShutdown_entry() {
  // Calls XMsgStartIORequestEx(0xf3,0x600002,0,0,0,0).
  // in 12611 its XamUnloadSysApp(0xf2,1)
}
DECLARE_XAM_EXPORT1(XamAvatarShutdown, kAvatars, kStub);

// Get & Set
dword_result_t XamAvatarGetManifestLocalUser_entry(
    dword_t user_index, pointer_t<X_AVATAR_METADATA> avatar_metadata_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = X_ERROR_SUCCESS;
    length = 0;

    if (user_index >= XUserMaxUserCount) {
      extended_error = X_E_INVALIDARG;
      return X_ERROR_INVALID_PARAMETER;
    }

    if (!avatar_metadata_ptr) {
      extended_error = X_E_INVALIDARG;
      return X_ERROR_INVALID_PARAMETER;
    }

    const auto user_profile =
        kernel_state()->xam_state()->GetUserProfile(user_index);

    if (!user_profile) {
      extended_error = X_E_NO_SUCH_USER;
      return X_ERROR_FUNCTION_FAILED;
    }

    const uint32_t avatar_info_id =
        static_cast<uint32_t>(UserSettingId::XPROFILE_GAMERCARD_AVATAR_INFO_1);

    X_USER_PROFILE_SETTING avatar_info_setting_data = {};

    avatar_info_setting_data.user_index = static_cast<uint32_t>(user_index);
    avatar_info_setting_data.setting_id = avatar_info_id;
    avatar_info_setting_data.data.type = X_USER_DATA_TYPE::BINARY;
    avatar_info_setting_data.data.data.binary.size = kMaxUserDataSize;
    avatar_info_setting_data.data.data.binary.ptr = 0;

    uint32_t avatar_metadata_address = avatar_metadata_ptr.guest_address();

    const bool has_avatar_info_setting =
        kernel_state()->xam_state()->user_tracker()->GetUserSetting(
            user_profile, kDashboardID, avatar_info_id,
            &avatar_info_setting_data, avatar_metadata_address);

    // Profile doesn't have avatar info setting
    if (!avatar_info_setting_data.data.data.binary.ptr) {
      const AvatarPacks* packs = AvatarPacks::Get();
      if (!packs) {
        extended_error = X_E_FAIL;
        return X_ERROR_FUNCTION_FAILED;
      }
      // Every title gets the same one.
      *avatar_metadata_ptr = MakeRandomAvatar(
          *packs->main, user_profile->xuid(), X_AVATAR_BODY_TYPE::All);
    }

    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = run(extended_error, length);

    return result == X_ERROR_SUCCESS ? result : extended_error;
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamAvatarGetManifestLocalUser, kAvatars, kStub);

dword_result_t XamAvatarGetManifestsByXuid_entry(
    dword_t user_index, dword_t xuid_count, lpqword_t xuid, dword_t unk,
    dword_t avatar_info_ptr, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  // set unk4 to 0 or 0x80990001 after

  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamAvatarGetManifestsByXuid, kAvatars, kStub)

dword_result_t XamAvatarGetAssetsResultSize_entry(
    dword_t avatar_component_mask, lpdword_t result_buffer_size_ptr,
    lpdword_t gpu_resource_buffer_size_ptr) {
  AvatarAssetsSize size;
  if (AvatarPacks::Get()) {
    size = GetAvatarAssetsSize(avatar_component_mask);
  }
  *result_buffer_size_ptr = size.result;
  *gpu_resource_buffer_size_ptr = size.gpu;

  return X_STATUS_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamAvatarGetAssetsResultSize, kAvatars, kImplemented);

static std::span<const uint8_t> ReadTitleAsset(uint32_t address,
                                               uint32_t size) {
  if (kernel_memory()->QueryRangeAccess(address, size) ==
      xe::memory::PageAccess::kNoAccess) {
    return {};
  }
  return {kernel_memory()->TranslateVirtual<const uint8_t*>(address), size};
}

static std::vector<uint8_t> ReadAssetContainer(const X_AVATAR_ASSET_ID& id) {
  if ((id.source & 0xF) == X_AVATAR_ASSET_ID::kSourceTitle) {
    const std::span<const uint8_t> asset =
        ReadTitleAsset(id.origin[1], id.origin[0] & 0xFFFFFF);
    return {asset.begin(), asset.end()};
  }
  return ReadAvatarItemFile(id, kAvatarItemAsset);
}

dword_result_t XamAvatarGetAssets_entry(
    pointer_t<X_AVATAR_METADATA> avatar_metadata_ptr,
    dword_t avatar_component_mask, dword_t flags, lpvoid_t result_buffer_ptr,
    lpvoid_t gpu_resource_buffer_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  const AvatarPacks* packs = AvatarPacks::Get();
  if (!packs) {
    // 58410907 doesn't crash if we return failure.
    if (overlapped_ptr) {
      kernel_state()->CompleteOverlappedImmediateEx(
          overlapped_ptr, X_ERROR_FUNCTION_FAILED, X_E_FAIL, 0);

      return X_ERROR_IO_PENDING;
    }

    return X_STATUS_SUCCESS;
  }
  if (!avatar_metadata_ptr || !result_buffer_ptr || !gpu_resource_buffer_ptr) {
    return X_E_INVALIDARG;
  }

  AvatarAssetsRequest request;
  request.manifest = *avatar_metadata_ptr;
  request.slots = avatar_component_mask;
  request.skeleton_version = GetTitleSkeletonVersion();
  request.flip_z = IsTitleZFlipped();
  request.flip_animation_z = IsTitleAnimationZFlipped();
  request.result_ptr = result_buffer_ptr.guest_address();
  request.gpu_ptr = gpu_resource_buffer_ptr.guest_address();
  auto run = [packs, request](uint32_t& extended_error,
                              uint32_t& length) -> X_RESULT {
    length = 0;
    const std::optional<AvatarAssets> assets =
        BuildAvatarAssets(*packs, request, ReadAssetContainer);
    if (!assets) {
      extended_error = X_E_OUTOFMEMORY;
      return X_ERROR_FUNCTION_FAILED;
    }
    std::ranges::copy(
        assets->result,
        kernel_memory()->TranslateVirtual<uint8_t*>(request.result_ptr));
    std::ranges::copy(assets->gpu, kernel_memory()->TranslateVirtual<uint8_t*>(
                                       request.gpu_ptr));
    extended_error = X_E_SUCCESS;
    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    run(extended_error, length);
    return extended_error;
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamAvatarGetAssets, kAvatars, kImplemented);

dword_result_t XamAvatarSetCustomAsset_entry(
    dword_t buffer_size, lpvoid_t asset_data_ptr, dword_t custom_color_count,
    lpdword_t custom_colors_ptr, dword_t unk5,
    pointer_t<X_AVATAR_METADATA> avatar_metadata_ptr) {
  if (!AvatarPacks::Get()) {
    return X_STATUS_SUCCESS;
  }
  if (!avatar_metadata_ptr) {
    return X_E_INVALIDARG;
  }

  const uint32_t address = asset_data_ptr.guest_address();
  const auto asset = AvatarAsset::Parse(ReadTitleAsset(address, buffer_size));
  std::vector<uint32_t> colors;
  if (custom_colors_ptr) {
    for (uint32_t i = 0; i < std::min(uint32_t(custom_color_count), 3u); ++i) {
      colors.push_back(custom_colors_ptr[i]);
    }
  }
  if (!asset ||
      !WearTitleAvatarAsset(*asset, address, buffer_size, colors,
                            GetTitleSkeletonVersion(), avatar_metadata_ptr)) {
    return X_E_FAIL;
  }
  return X_STATUS_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamAvatarSetCustomAsset, kAvatars, kSketchy)

dword_result_t XamAvatarSetManifest_entry(
    dword_t user_index, dword_t avatar_info_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = X_ERROR_SUCCESS;
    length = 0;
    // Update and save settings.
    const auto& user_profile =
        kernel_state()->xam_state()->GetUserProfile(user_index);

    // Skip writing data about users with id != 0 they're not supported
    if (!user_profile) {
      extended_error = X_E_NO_SUCH_USER;
      return X_ERROR_FUNCTION_FAILED;
    }

    const uint32_t avatar_info_id =
        static_cast<uint32_t>(UserSettingId::XPROFILE_GAMERCARD_AVATAR_INFO_1);

    X_USER_PROFILE_SETTING setting_data;
    setting_data.user_index = static_cast<uint32_t>(user_index);
    setting_data.setting_id = avatar_info_id;
    setting_data.data.type = X_USER_DATA_TYPE::BINARY;
    setting_data.data.data.binary.size = kMaxUserDataSize;
    setting_data.data.data.binary.ptr = static_cast<uint32_t>(avatar_info_ptr);

    const UserSetting setting = UserSetting(&setting_data);

    kernel_state()->xam_state()->user_tracker()->UpsertSetting(
        user_profile->xuid(), kDashboardID, &setting);

    return X_STATUS_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = run(extended_error, length);

    return result == X_ERROR_SUCCESS ? result : extended_error;
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamAvatarSetManifest, kAvatars, kStub);

// Live checks that the user owns what the avatar wears. Here every item is free
// to use.
dword_result_t XamUserValidateAvatarManifest_entry(
    dword_t user_index, lpvoid_t manifest_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!overlapped_ptr) {
    return X_ERROR_SUCCESS;
  }
  kernel_state()->CompleteOverlappedImmediate(overlapped_ptr, X_ERROR_SUCCESS);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamUserValidateAvatarManifest, kAvatars, kStub);

dword_result_t XamAvatarGetMetadataRandom_entry(
    dword_t body_type, dword_t avatars_count,
    pointer_t<X_AVATAR_METADATA> avatar_metadata_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  constexpr uint32_t kMaxCount = 100;
  if (body_type > X_AVATAR_BODY_TYPE::All || avatars_count > kMaxCount ||
      !avatar_metadata_ptr) {
    return X_E_INVALIDARG;
  }

  if (const AvatarPacks* packs = AvatarPacks::Get()) {
    std::random_device random;
    for (uint32_t i = 0; i < avatars_count; ++i) {
      avatar_metadata_ptr[i] = MakeRandomAvatar(
          *packs->main, random(), X_AVATAR_BODY_TYPE(uint32_t(body_type)));
    }
  }

  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamAvatarGetMetadataRandom, kAvatars, kImplemented);

dword_result_t XamAvatarGetMetadataSignedOutProfileCount_entry(
    lpdword_t profile_count_ptr, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamAvatarGetMetadataSignedOutProfileCount, kAvatars, kStub);

dword_result_t XamAvatarGetMetadataSignedOutProfile_entry(
    dword_t profile_index, pointer_t<X_AVATAR_METADATA> avatar_metadata_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamAvatarGetMetadataSignedOutProfile, kAvatars, kStub);

dword_result_t XamAvatarManifestGetBodyType_entry(
    pointer_t<X_AVATAR_METADATA> avatar_metadata_ptr) {
  return static_cast<uint8_t>(avatar_metadata_ptr
                                  ? GetAvatarBodyType(*avatar_metadata_ptr)
                                  : X_AVATAR_BODY_TYPE::Unknown);
}
DECLARE_XAM_EXPORT1(XamAvatarManifestGetBodyType, kAvatars, kImplemented);

dword_result_t XamAvatarGetInstrumentation_entry(qword_t unk1, lpdword_t unk2) {
  /* Notes:
     - unk1 not used?
     - unk1 recieves values of 1, 2, and 6
     - mark implemented once confirmed first param not used and params named
  */
  if (unk2) {
    *unk2 = 0;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(XamAvatarGetInstrumentation, kAvatars, kStub);

// Copies a file of a stored item's package to the title. |size_ptr| has the
// size of the buffer, then that of the file.
static X_HRESULT CopyItemFile(const X_AVATAR_ASSET_ID* id, uint32_t flags,
                              std::string_view name, be<uint32_t>* size_ptr,
                              uint8_t* buffer) {
  // Not to look in the stored items, only on Live.
  constexpr uint32_t kSkipStored = 0x200000;
  if (!id || !size_ptr || !buffer) {
    return X_E_INVALIDARG;
  }
  const uint8_t source = id->source & 0xF;
  std::vector<uint8_t> file;
  if (!(flags & kSkipStored) &&
      (source == X_AVATAR_ASSET_ID::kSourceAward ||
       source == X_AVATAR_ASSET_ID::kSourceMarketplace)) {
    file = ReadAvatarItemFile(*id, name);
  }
  if (file.empty()) {
    return X_HRESULT_FROM_WIN32(X_ERROR_FILE_NOT_FOUND);
  }
  if (file.size() > *size_ptr) {
    return X_E_OUTOFMEMORY;
  }
  std::ranges::copy(file, buffer);
  *size_ptr = uint32_t(file.size());
  return X_E_SUCCESS;
}

dword_result_t XamAvatarGetAssetIcon_entry(
    pointer_t<X_AVATAR_ASSET_ID> asset_id_ptr, dword_t flags,
    lpdword_t size_ptr, lpvoid_t buffer_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  return CompleteCall(CopyItemFile(asset_id_ptr, flags, kAvatarItemIcon,
                                   size_ptr, buffer_ptr.as<uint8_t*>()),
                      overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamAvatarGetAssetIcon, kAvatars, kSketchy);

dword_result_t XamAvatarGetAssetBinary_entry(
    pointer_t<X_AVATAR_ASSET_ID> asset_id_ptr, dword_t flags,
    lpdword_t size_ptr, lpvoid_t buffer_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  return CompleteCall(CopyItemFile(asset_id_ptr, flags, kAvatarItemAsset,
                                   size_ptr, buffer_ptr.as<uint8_t*>()),
                      overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamAvatarGetAssetBinary, kAvatars, kSketchy);

// Leaves the device for the caller to fill in.
void XamAvatarGetInstalledAssetPackageDescription_entry(
    pointer_t<X_AVATAR_ASSET_ID> asset_id_ptr,
    pointer_t<XCONTENT_DATA_INTERNAL> content_data_ptr) {
  const XCONTENT_AGGREGATE_DATA item = GetAvatarItemContent(*asset_id_ptr);
  XCONTENT_DATA_INTERNAL content_data = {};
  content_data.content_type = item.content_type;
  content_data.set_file_name(item.file_name());
  content_data.title_id = item.title_id;
  *content_data_ptr = content_data;
}
DECLARE_XAM_EXPORT1(XamAvatarGetInstalledAssetPackageDescription, kAvatars,
                    kImplemented);

dword_result_t XamUserCreateAvatarAssetEnumerator_entry(
    dword_t user_index, dword_t title_id, qword_t xuid, dword_t flags,
    dword_t offset, dword_t count, lpdword_t buffer_size_ptr,
    lpdword_t handle_ptr) {
  if (user_index >= XUserMaxUserCount || !count || !buffer_size_ptr ||
      !handle_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  *handle_ptr = X_INVALID_HANDLE_VALUE;
  const auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_FUNCTION_FAILED;
  }

  const auto e = object_ref<XAvatarAwardEnumerator>(
      new XAvatarAwardEnumerator(kernel_state(), count, offset, flags));
  *buffer_size_ptr = uint32_t(e->item_size() * count);
  const X_STATUS result = e->Initialize(user_index, 0xFB, 0xB0070, 0xB000B, 0);
  if (XFAILED(result)) {
    return result;
  }
  // Only Live has the awards of other players.
  if (!xuid || xuid == user->xuid()) {
    e->AppendItems(
        kernel_state()->xam_state()->user_tracker()->GetUserTitleAvatarAwards(
            user->xuid(),
            title_id ? uint32_t(title_id) : kernel_state()->title_id()));
  }
  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCreateAvatarAssetEnumerator, kAvatars, kImplemented);

void XamAvatarSetMocks_entry() {
  // No-op.
}
DECLARE_XAM_EXPORT1(XamAvatarSetMocks, kAvatars, kStub);

// Animation
const static std::map<uint64_t, std::string> XAnimationTypeMap = {
    // Animation Generic Stand
    {0x0040000000030003, "Animation Generic Stand 0"},
    {0x0040000000040003, "Animation Generic Stand 1"},
    {0x0040000000050003, "Animation Generic Stand 2"},
    {0x0040000000270003, "Animation Generic Stand 3"},
    {0x0040000000280003, "Animation Generic Stand 4"},
    {0x0040000000290003, "Animation Generic Stand 5"},
    {0x00400000002A0003, "Animation Generic Stand 6"},
    {0x00400000002B0003, "Animation Generic Stand 7"},
    // Animation Idle
    {0x0040000000130001, "Animation Male Idle Looks Around"},
    {0x0040000000140001, "Animation Male Idle Stretch"},
    {0x0040000000150001, "Animation Male Idle Shifts Weight"},
    {0x0040000000260001, "Animation Male Idle Checks Hand"},
    {0x0040000000090002, "Animation Female Idle Check Nails"},
    {0x00400000000A0002, "Animation Female Idle Looks Around"},
    {0x00400000000B0002, "Animation Female Idle Shifts Weight"},
    {0x00400000000C0002, "Animation Female Idle Fixes Shoe"},
};

static bool LoadAnimation(const AvatarPacks& packs, const X_AVATAR_ASSET_ID& id,
                          X_AVATAR_ANIMATION* animation) {
  if (!animation || !animation->data_ptr) {
    return false;
  }
  const X_SKELETON_VERSION version = GetTitleSkeletonVersion();
  const AvatarAsset* asset = packs.Find(id, version);
  if (!asset || asset->metadata.skeleton_version != version) {
    return false;
  }
  const auto blocks = asset->ReadBlocks(AvatarBlockType::kAnimation);
  return !blocks.empty() &&
         ReadAvatarAnimation(
             blocks.front(), IsTitleAnimationZFlipped(),
             {kernel_memory()->TranslateVirtual<uint8_t*>(animation->data_ptr),
              animation->data_size},
             animation);
}

// https://github.com/xenia-canary/xenia-canary/commit/212c99eee2724de15f471148d10197d89794ff32
dword_result_t XamAvatarLoadAnimation_entry(
    lpqword_t asset_id_ptr, dword_t flags,
    pointer_t<X_AVATAR_ANIMATION> animation_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  /* Notes:
      - unknown[4] & unknown[0] = 0x10000000
      - Calls XMsgStartIORequestEx(0xf3, 0x60000F, overlapped_ptr, stack1, 0x18,
     unknown) 0xf2 12611
  */
  assert_true(asset_id_ptr);

  std::string summary = "Request to load avatar animation: ";

  if (XAnimationTypeMap.contains(*asset_id_ptr)) {
    summary += XAnimationTypeMap.at(*asset_id_ptr);
  } else {
    summary += fmt::format("Unknown animation 0x{:016x}",
                           static_cast<uint64_t>(*asset_id_ptr));
  }

  XELOGD("{}", summary);

  const AvatarPacks* packs = AvatarPacks::Get();
  const bool is_loaded =
      !packs || LoadAnimation(*packs,
                              *reinterpret_cast<const X_AVATAR_ASSET_ID*>(
                                  asset_id_ptr.host_address()),
                              animation_ptr);
  return CompleteCall(is_loaded ? X_E_SUCCESS : X_E_FAIL,
                      overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamAvatarLoadAnimation, kAvatars, kImplemented);

dword_result_t XamAvatarGenerateMipMaps_entry(
    lpdword_t avatar_assets_ptr, dword_t flags, dword_t buffer_size,
    lpdword_t mip_map_buffer_ptr, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamAvatarGenerateMipMaps, kAvatars, kStub);

// Enum
static struct {
  std::mutex mutex;
  std::vector<X_AVATAR_ASSET_INFO> assets;
  size_t next = 0;
  uint32_t max_count = 0;
} asset_enumeration;

dword_result_t XamAvatarBeginEnumAssets_entry(
    dword_t user_index, dword_t max_count, dword_t slots, dword_t gender,
    dword_t flags, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  std::vector<X_AVATAR_ASSET_INFO> assets;
  if (const AvatarPacks* packs = AvatarPacks::Get()) {
    const AvatarAssetFilter filter = {slots, uint8_t(gender), flags};
    assets = packs->main->List(filter, xeGetLanguage(true));
    const auto items = ListAvatarItems(user_index, filter);
    assets.insert(assets.end(), items.begin(), items.end());
  }
  {
    std::lock_guard<std::mutex> lock(asset_enumeration.mutex);
    asset_enumeration.assets = std::move(assets);
    asset_enumeration.next = 0;
    asset_enumeration.max_count = max_count;
  }
  return CompleteCall(X_E_SUCCESS, overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamAvatarBeginEnumAssets, kAvatars, kSketchy);

dword_result_t XamAvatarEnumAssets_entry(
    pointer_t<X_AVATAR_ASSET_INFO> assets_ptr, lpdword_t count_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  const auto enumerate = [&]() -> X_HRESULT {
    if (!AvatarPacks::Get()) {
      return X_E_NO_MORE_FILES;
    }
    if (!assets_ptr || !count_ptr) {
      return X_E_INVALIDARG;
    }
    std::lock_guard<std::mutex> lock(asset_enumeration.mutex);
    if (*count_ptr > asset_enumeration.max_count) {
      return X_E_INVALIDARG;
    }
    const auto left =
        std::span(asset_enumeration.assets).subspan(asset_enumeration.next);
    const auto batch = left.first(std::min(left.size(), size_t(*count_ptr)));
    std::ranges::copy(batch, static_cast<X_AVATAR_ASSET_INFO*>(assets_ptr));
    asset_enumeration.next += batch.size();
    // Titles stop at an empty batch.
    *count_ptr = uint32_t(batch.size());
    return X_E_SUCCESS;
  };
  return CompleteCall(enumerate(), overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamAvatarEnumAssets, kAvatars, kSketchy);

dword_result_t XamAvatarEndEnumAssets_entry(
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  {
    std::lock_guard<std::mutex> lock(asset_enumeration.mutex);
    asset_enumeration.assets.clear();
    asset_enumeration.next = 0;
    asset_enumeration.max_count = 0;
  }
  return CompleteCall(X_E_SUCCESS, overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamAvatarEndEnumAssets, kAvatars, kImplemented);

// Other
dword_result_t XamAvatarWearNow_entry(
    qword_t unk1, lpdword_t unk2, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  X_RESULT result = X_ERROR_SUCCESS;
  if (kernel_state()->title_id() == kAvatarEditorID) {
    /*
      - ops
    XamSendMessageToLoadedApps(0xffffffff8000000e,0xffffffff80050018,lVar5);
    XNotifyBroadcast(0xffffffff80050018,lVar5);
    if (overlapped_ptr) {
      XMsgCompleteIORequest(overlapped_ptr,0,0,0);
    }
    */
  } else {
    // buffer_ptr = concat(unk1, *unk2);
    //  XMsgStartIORequestEx(0xf3,0x600018,overlapped_ptr,&buffer_ptr,0x14,0);
    if (overlapped_ptr) {
      kernel_state()->CompleteOverlappedImmediate(overlapped_ptr, result);
      return X_ERROR_IO_PENDING;
    }
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamAvatarWearNow, kAvatars, kStub);

dword_result_t XamAvatarReinstallAwardedAsset_entry(lpstring_t string_out_ptr,
                                                    dword_t string_size,
                                                    lpdword_t unk_ptr) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamAvatarReinstallAwardedAsset, kAvatars, kStub);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(Avatar);
