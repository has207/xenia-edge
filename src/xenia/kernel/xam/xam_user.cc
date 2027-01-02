/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "xenia/base/logging.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/leaderboards.h"
#include "xenia/kernel/xam/live_friends.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/user_settings.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/kernel/xsession.h"
#include "xenia/xbox.h"

#include "third_party/stb/stb_image.h"

#include "xenia/kernel/xconfig.h"

enum X_USER_AGE_GROUP : uint32_t { CHILD, TEEN, ADULT };

namespace xe {
namespace kernel {
namespace xam {

X_HRESULT_result_t XamUserGetXUID_entry(dword_t user_index, dword_t type_mask,
                                        lpqword_t xuid_ptr) {
  assert_true(type_mask == 1 || type_mask == 2 || type_mask == 3 ||
              type_mask == 4 || type_mask == 7);
  if (!xuid_ptr) {
    return X_E_INVALIDARG;
  }

  *xuid_ptr = 0;

  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  // Only a user signed in to Live has an online XUID to give.
  uint32_t types = X_USER_XUID_OFFLINE;
  if (user_profile->signin_state() ==
      static_cast<uint32_t>(SignInState::SignedInToLive)) {
    types |= X_USER_XUID_ONLINE;
  }
  types &= type_mask;

  if (types & X_USER_XUID_ONLINE) {
    *xuid_ptr = user_profile->GetOnlineXUID();
  } else if (types & X_USER_XUID_OFFLINE) {
    *xuid_ptr = user_profile->xuid();
  } else {
    return X_E_NO_SUCH_USER;
  }
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetXUID, kUserProfiles, kImplemented);

dword_result_t XamUserGetIndexFromXUID_entry(qword_t xuid, dword_t flags,
                                             lpdword_t index) {
  if (!index) {
    return X_E_INVALIDARG;
  }

  const uint8_t user_index = kernel_state()
                                 ->xam_state()
                                 ->profile_manager()
                                 ->GetUserIndexAssignedToProfile(xuid);

  if (user_index == XUserIndexAny) {
    return X_E_NO_SUCH_USER;
  }

  *index = user_index;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetIndexFromXUID, kUserProfiles, kImplemented);

dword_result_t XamUserGetSigninState_entry(dword_t user_index) {
  uint32_t signin_state = 0;
  if (user_index >= XUserMaxUserCount) {
    return signin_state;
  }

  if (kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    const auto& user_profile =
        kernel_state()->xam_state()->GetUserProfile(user_index);
    signin_state = user_profile->signin_state();
  }
  return signin_state;
}
DECLARE_XAM_EXPORT2(XamUserGetSigninState, kUserProfiles, kImplemented,
                    kHighFrequency);

X_HRESULT_result_t XamUserGetSigninInfo_entry(
    dword_t user_index, dword_t flags, pointer_t<X_USER_SIGNIN_INFO> info) {
  if (!info) {
    return X_E_INVALIDARG;
  }

  info.Zero();
  info->sponsor_user_index = XUserIndexNone;

  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  xe::string_util::copy_truncating(info->name, user_profile->name(),
                                   xe::countof(info->name));

  if (user_profile->IsLiveEnabled()) {
    info->flags = X_USER_INFO_FLAG_LIVE_ENABLED;
  }

  // ONLINE_XUID_ONLY wins when both are set.
  if (flags & X_USER_GET_SIGNIN_INFO_ONLINE_XUID_ONLY) {
    info->xuid = user_profile->GetOnlineXUID();
  } else if (flags & X_USER_GET_SIGNIN_INFO_OFFLINE_XUID_ONLY) {
    info->xuid = user_profile->xuid();
  } else {
    info->xuid = user_profile->GetLogonXUID();
  }

  info->signin_state = user_profile->signin_state();
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetSigninInfo, kUserProfiles, kImplemented);

dword_result_t XamUserGetName_entry(dword_t user_index, dword_t buffer,
                                    dword_t buffer_len) {
  // Based on XAM only first byte is cleared on failure.
  if (user_index >= XUserMaxUserCount) {
    kernel_memory()->Zero(buffer, 1);
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    kernel_memory()->Zero(buffer, 1);
    return X_ERROR_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  // Because name is always limited to 15 characters we can assume length will
  // never exceed that limit.
  const auto& user_name = user_profile->name();

  // buffer_len counts the null terminator that user_name lacks.
  // A buffer_len of 0 takes the whole name.
  const uint32_t name_bytes = static_cast<uint32_t>(user_name.length()) + 1;
  const uint32_t bytes_to_copy =
      buffer_len ? std::min(buffer_len.value(), name_bytes) : name_bytes;

  char* str_buffer = kernel_memory()->TranslateVirtual<char*>(buffer);
  xe::string_util::copy_truncating(str_buffer, user_name, bytes_to_copy);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetName, kUserProfiles, kImplemented);

dword_result_t XamUserGetGamerTag_entry(dword_t user_index, dword_t buffer,
                                        dword_t buffer_len) {
  if (!buffer || buffer_len < 16) {
    return X_E_INVALIDARG;
  }

  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);
  auto user_name = xe::to_utf16(user_profile->name());

  char16_t* str_buffer = kernel_memory()->TranslateVirtual<char16_t*>(buffer);

  xe::string_util::copy_and_swap_truncating(
      str_buffer, user_name, std::min(buffer_len.value(), uint32_t(16)));
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetGamerTag, kUserProfiles, kImplemented);

// https://github.com/oukiar/freestyledash/blob/master/Freestyle/Tools/Generic/xboxtools.cpp
uint32_t XamUserReadProfileSettingsEx(
    uint32_t title_id, uint32_t user_index, uint32_t xuid_count,
    be<uint64_t>* xuids, uint32_t setting_count, be<uint32_t>* setting_ids,
    uint32_t unused, be<uint32_t>* buffer_size_ptr, uint8_t* buffer,
    lpvoid_t overlapped_ptr) {
  // must have at least 1 to 32 settings
  if (setting_count < 1 || setting_count > 32) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // buffer size pointer must be valid
  if (!buffer_size_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // if buffer size is non-zero, buffer pointer must be valid
  auto buffer_size = static_cast<uint32_t>(*buffer_size_ptr);
  if (buffer_size && !buffer) {
    return X_ERROR_INVALID_PARAMETER;
  }

  uint32_t needed_header_size = 0;
  uint32_t needed_data_size = 0;
  for (uint32_t i = 0; i < setting_count; ++i) {
    needed_header_size += sizeof(X_USER_PROFILE_SETTING);
    const AttributeKey setting_key =
        UserData::get_attribute_key(static_cast<uint32_t>(setting_ids[i]));
    switch (static_cast<X_USER_DATA_TYPE>(setting_key.type)) {
      case X_USER_DATA_TYPE::WSTRING:
      case X_USER_DATA_TYPE::BINARY:
        needed_data_size += setting_key.size;
        break;
      default:
        break;
    }
  }
  if (xuids) {
    needed_header_size *= xuid_count;
    needed_data_size *= xuid_count;
  }
  needed_header_size += sizeof(X_USER_READ_PROFILE_SETTINGS);

  uint32_t needed_size = needed_header_size + needed_data_size;
  if (!buffer || buffer_size < needed_size) {
    if (!buffer_size) {
      *buffer_size_ptr = needed_size;
    }
    return X_ERROR_INSUFFICIENT_BUFFER;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = 0;
    length = 0;

    // An XUID array with no XUIDs or more than 16 fails after the buffer size
    // check.
    if (xuids && (!xuid_count || xuid_count > 16)) {
      extended_error = X_E_INVALIDARG;
      return X_ERROR_FUNCTION_FAILED;
    }

    auto* xam_state = kernel_state()->xam_state();
    const uint32_t settings_title =
        title_id ? title_id : kernel_state()->title_id();
    const uint64_t requested_xuid = xuids ? uint64_t(xuids[0]) : 0;
    UserProfile* user_profile = xuids
                                    ? xam_state->GetUserProfile(requested_xuid)
                                    : xam_state->GetUserProfile(user_index);
    std::unique_ptr<UserProfile> signed_out_profile;
    if (!user_profile && xuids) {
      signed_out_profile = xam_state->profile_manager()->LoadSignedOutProfile(
          requested_xuid, settings_title);
      user_profile = signed_out_profile.get();
    }

    if (!user_profile) {
      extended_error = X_E_NO_SUCH_USER;
      return X_ERROR_FUNCTION_FAILED;
    }

    auto out_header = reinterpret_cast<X_USER_READ_PROFILE_SETTINGS*>(buffer);
    auto out_setting =
        reinterpret_cast<X_USER_PROFILE_SETTING*>(&out_header[1]);
    out_header->setting_count = static_cast<uint32_t>(setting_count);
    out_header->settings_ptr =
        kernel_state()->memory()->HostToGuestVirtual(out_setting);

    uint32_t additional_data_buffer_ptr =
        out_header->settings_ptr +
        (setting_count * sizeof(X_USER_PROFILE_SETTING));

    std::fill_n(out_setting, setting_count, X_USER_PROFILE_SETTING{});

    for (uint32_t n = 0; n < setting_count; ++n) {
      const uint32_t setting_id = setting_ids[n];
      if (!UserSetting::is_setting_valid(setting_id)) {
        if (setting_id != 0) {
          XELOGE(
              "xeXamUserReadProfileSettingsEx requested unimplemented setting "
              "{:08X}",
              setting_id);
        }
        --out_header->setting_count;
        continue;
      }

      const bool is_valid = xam_state->user_tracker()->GetUserSetting(
          user_profile, settings_title, setting_id, out_setting,
          additional_data_buffer_ptr);

      if (is_valid) {
        if (xuids) {
          // Titles look the setting up by the XUID they asked for, which can be
          // the online one.
          out_setting->xuid = requested_xuid;
        } else {
          out_setting->xuid = -1;
          out_setting->user_index = user_index;
        }
      }
      ++out_setting;
    }

    extended_error = X_HRESULT_FROM_WIN32(X_STATUS_SUCCESS);
    length = 0;
    return X_STATUS_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}

dword_result_t XamUserReadProfileSettings_entry(
    dword_t title_id, dword_t user_index, dword_t xuid_count, lpqword_t xuids,
    dword_t setting_count, lpdword_t setting_ids, lpdword_t buffer_size_ptr,
    lpvoid_t buffer_ptr, lpvoid_t overlapped) {
  return XamUserReadProfileSettingsEx(title_id, user_index, xuid_count, xuids,
                                      setting_count, setting_ids, 0,
                                      buffer_size_ptr, buffer_ptr, overlapped);
}
DECLARE_XAM_EXPORT1(XamUserReadProfileSettings, kUserProfiles, kImplemented);

dword_result_t XamUserReadProfileSettingsEx_entry(
    dword_t title_id, dword_t user_index, dword_t xuid_count, lpqword_t xuids,
    dword_t setting_count, lpdword_t setting_ids, lpdword_t buffer_size_ptr,
    lpdword_t unkn_buffer_size_ptr, lpvoid_t buffer_ptr, lpvoid_t overlapped) {
  return XamUserReadProfileSettingsEx(
      title_id, user_index, xuid_count, xuids, setting_count, setting_ids, 0,
      buffer_size_ptr ? buffer_size_ptr : unkn_buffer_size_ptr, buffer_ptr,
      overlapped);
}
DECLARE_XAM_EXPORT1(XamUserReadProfileSettingsEx, kUserProfiles, kImplemented);

dword_result_t XamUserWriteProfileSettings_entry(
    dword_t title_id, dword_t user_index, dword_t setting_count,
    pointer_t<X_USER_PROFILE_SETTING> settings, lpvoid_t overlapped) {
  if (!setting_count || !settings) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    bool was_avatar_setting_changed = false;
    const uint8_t user_index_bit = (1 << user_index) & 0xF;
    // Update and save settings.
    const auto& user_profile =
        kernel_state()->xam_state()->GetUserProfile(user_index);

    // Skip writing data about users with id != 0 they're not supported
    if (!user_profile) {
      extended_error = X_HRESULT_FROM_WIN32(X_ERROR_NO_SUCH_USER);
      length = 0;
      return X_ERROR_NO_SUCH_USER;
    }

    for (uint32_t n = 0; n < setting_count; ++n) {
      const UserSetting setting = UserSetting(&settings[n]);
      if (setting.get_setting_id() ==
          static_cast<uint32_t>(
              UserSettingId::XPROFILE_GAMERCARD_AVATAR_INFO_1)) {
        was_avatar_setting_changed = true;
      }

      if (!setting.is_valid_type()) {
        continue;
      }

      kernel_state()->xam_state()->user_tracker()->UpsertSetting(
          user_profile->xuid(), title_id, &setting);
    }

    kernel_state()->BroadcastNotification(
        kXNotificationSystemProfileSettingChanged, user_index_bit);
    if (was_avatar_setting_changed) {
      kernel_state()->BroadcastNotification(kXNotificationSystemAvatarChanged,
                                            user_index_bit);
    }

    extended_error = X_HRESULT_FROM_WIN32(X_STATUS_SUCCESS);
    length = 0;
    return X_STATUS_SUCCESS;
  };

  if (!overlapped) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamUserWriteProfileSettings, kUserProfiles, kImplemented);

// Settings are saved as they're written, which leaves nothing to sync.
dword_result_t XamUserProfileSync_entry(
    dword_t user_mask, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!overlapped_ptr) {
    return X_ERROR_SUCCESS;
  }
  kernel_state()->CompleteOverlappedImmediate(overlapped_ptr, X_ERROR_SUCCESS);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamUserProfileSync, kUserProfiles, kImplemented);

// The console sends user preference requests to the XGI app and returns a
// Win32 error from the result.
static dword_result_t SendUserPreferenceRequest(uint32_t message,
                                                uint32_t user_index,
                                                uint32_t preference,
                                                uint32_t value,
                                                uint32_t overlapped_ptr) {
  const uint32_t request_ptr = kernel_memory()->SystemHeapAlloc(0xC);
  auto* request =
      kernel_memory()->TranslateVirtual<xe::be<uint32_t>*>(request_ptr);
  request[0] = user_index;
  request[1] = preference;
  request[2] = value;
  const X_HRESULT result = kernel_state()->app_manager()->DispatchMessageAsync(
      0xFB, message, request_ptr, 0xC, overlapped_ptr);
  kernel_memory()->SystemHeapFree(request_ptr);
  if (result == X_ERROR_IO_PENDING ||
      result == X_HRESULT_FROM_WIN32(X_ERROR_IO_PENDING)) {
    return X_ERROR_IO_PENDING;
  }
  // A title gets the app's S_FALSE as ERROR_NO_MORE_ITEMS.
  if (result == 1) {
    return 0x103;
  }
  return XFAILED(result) ? X_ERROR_FUNCTION_FAILED : X_ERROR_SUCCESS;
}

dword_result_t XamUserReadUserPreference_entry(
    dword_t user_index, dword_t preference, lpdword_t value_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (user_index >= XUserMaxUserCount || !value_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  return SendUserPreferenceRequest(0x000B0082, user_index, preference,
                                   value_ptr.guest_address(),
                                   overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamUserReadUserPreference, kUserProfiles, kImplemented);

dword_result_t XamUserWriteUserPreference_entry(
    dword_t user_index, dword_t preference, dword_t value,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }
  return SendUserPreferenceRequest(0x000B0083, user_index, preference, value,
                                   overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamUserWriteUserPreference, kUserProfiles, kImplemented);

X_RESULT CheckUserPrivilege(uint32_t user_index, uint32_t mask,
                            uint32_t* out_value) {
  *out_value = 0;

  // With no Live service, a user signed in to Live holds every Live privilege.
  const bool granted = mask >= 0xD1 && mask <= 0xFF;

  // Every Live user holds the same privileges so the first one answers.
  if (user_index == XUserIndexAny) {
    X_RESULT result = X_ERROR_NO_SUCH_USER;
    for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
      const auto user_profile = kernel_state()->xam_state()->GetUserProfile(i);
      if (!user_profile) {
        continue;
      }
      if (user_profile->signin_state() ==
          static_cast<uint32_t>(SignInState::SignedInToLive)) {
        *out_value = granted;
        return X_ERROR_SUCCESS;
      }
      result = X_ERROR_NOT_LOGGED_ON;
    }
    return result;
  }

  if (user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }

  if (kernel_state()->xam_state()->GetUserProfile(user_index)->signin_state() !=
      static_cast<uint32_t>(SignInState::SignedInToLive)) {
    return X_ERROR_NOT_LOGGED_ON;
  }

  *out_value = granted;
  return X_ERROR_SUCCESS;
}

dword_result_t XamUserCheckPrivilege_entry(dword_t user_index, dword_t mask,
                                           lpdword_t out_value) {
  uint32_t value;
  const X_RESULT result = CheckUserPrivilege(user_index, mask, &value);
  *out_value = value;
  return result;
}
DECLARE_XAM_EXPORT1(XamUserCheckPrivilege, kUserProfiles, kSketchy);

constexpr uint32_t kNetworkStoragePrivilege = 0xD1;
constexpr uint32_t kNetworkStoragePreference = 0x20;

dword_result_t XamNetworkStorageUserHasPrivilege_entry(dword_t user_index) {
  uint32_t has_privilege = 0;
  if (user_index < XUserMaxUserCount) {
    CheckUserPrivilege(user_index, kNetworkStoragePrivilege, &has_privilege);
  } else if (user_index == XUserIndexAny) {
    for (uint32_t i = 0; i < XUserMaxUserCount && !has_privilege; ++i) {
      CheckUserPrivilege(i, kNetworkStoragePrivilege, &has_privilege);
    }
  }
  return has_privilege;
}
DECLARE_XAM_EXPORT1(XamNetworkStorageUserHasPrivilege, kUserProfiles,
                    kImplemented);

// Storage not yet on is turned on only while network storage reports itself
// available. It never does here so the preference decides.
dword_result_t XamNetworkStorageHasUserEnabledStorage_entry(
    dword_t user_index) {
  if (user_index >= XUserMaxUserCount) {
    return false;
  }
  const uint32_t value_ptr = kernel_memory()->SystemHeapAlloc(4);
  auto* value = kernel_memory()->TranslateVirtual<xe::be<uint32_t>*>(value_ptr);
  *value = 0;
  const uint32_t result = SendUserPreferenceRequest(
      0x000B0082, user_index, kNetworkStoragePreference, value_ptr, 0);
  const bool enabled =
      result == X_ERROR_SUCCESS && (*value & kNetworkStoragePreference);
  kernel_memory()->SystemHeapFree(value_ptr);
  return enabled;
}
DECLARE_XAM_EXPORT1(XamNetworkStorageHasUserEnabledStorage, kUserProfiles,
                    kImplemented);

dword_result_t XamUserContentRestrictionGetFlags_entry(dword_t user_index,
                                                       lpdword_t out_flags) {
  if (user_index >= XUserMaxUserCount && user_index != XUserIndexAny) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // No restrictions? Written before the user is checked.
  *out_flags = 0;

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserContentRestrictionGetFlags, kUserProfiles, kStub);

// The rating system and highest allowed rating settings per content type:
// games, movies, TV, explicit video and unrated video.
constexpr std::pair<uint16_t, uint16_t> kContentRestrictionSettings[] = {
    {XCONFIG_USER_PC_GAME_RATING, XCONFIG_USER_PC_GAME},
    {XCONFIG_USER_PC_MOVIE_RATING, XCONFIG_USER_PC_MOVIE},
    {XCONFIG_USER_PC_TV_RATING, XCONFIG_USER_PC_TV},
    {XCONFIG_USER_PC_EXPLICIT_VIDEO_RATING, XCONFIG_USER_PC_EXPLICIT_VIDEO},
    {XCONFIG_USER_PC_UNRATED_VIDEO_RATING, XCONFIG_USER_PC_UNRATED_VIDEO}};
constexpr uint32_t kContentTypeExplicitVideo = 3;
// Explicit video also needs this privilege.
constexpr uint32_t kExplicitVideoPrivilege = 0xED;

X_RESULT GetContentRestrictionRating(uint32_t user_index, uint32_t content_type,
                                     uint32_t* rating_system,
                                     uint32_t* max_rating) {
  if (user_index >= XUserMaxUserCount && user_index != XUserIndexAny) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto xconfig = kernel_state()->xconfig();
  const bool pc_enabled = (xconfig->ReadSetting<uint8_t>(
                               XCONFIG_USER_CATEGORY, XCONFIG_USER_PC_FLAGS) &
                           X_PC_FLAGS::PCEnabled) != 0;
  // Without parental controls only explicit video has a rating, and the user
  // isn't looked up for the others.
  if (!pc_enabled && content_type != kContentTypeExplicitVideo) {
    return X_ERROR_NOT_FOUND;
  }
  if (content_type >= std::size(kContentRestrictionSettings)) {
    return X_ERROR_INVALID_PARAMETER;
  }

  uint32_t system = 0;
  uint32_t max = 0;
  if (pc_enabled) {
    system = xconfig->ReadSetting<uint32_t>(
        XCONFIG_USER_CATEGORY, kContentRestrictionSettings[content_type].first);
    max = xconfig->ReadSetting<uint32_t>(
        XCONFIG_USER_CATEGORY,
        kContentRestrictionSettings[content_type].second);
  }
  if (content_type == kContentTypeExplicitVideo) {
    uint32_t granted;
    if (CheckUserPrivilege(user_index, kExplicitVideoPrivilege, &granted)) {
      // With parental controls the settings stand alone.
      if (!pc_enabled) {
        return X_ERROR_INVALID_PARAMETER;
      }
    } else {
      const uint32_t system_mask = granted ? 7 : 0;
      const uint32_t max_mask = granted ? 0xFF : 0;
      system = pc_enabled ? system & system_mask : system_mask;
      max = pc_enabled ? max & max_mask : max_mask;
    }
  }
  *rating_system = system;
  *max_rating = max;
  return X_ERROR_SUCCESS;
}

dword_result_t XamUserContentRestrictionGetRating_entry(
    dword_t user_index, dword_t content_type, lpdword_t rating_system_ptr,
    lpdword_t max_rating_ptr) {
  if (!rating_system_ptr || !max_rating_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  uint32_t rating_system, max_rating;
  const X_RESULT result = GetContentRestrictionRating(
      user_index, content_type, &rating_system, &max_rating);
  if (result) {
    return result;
  }
  *rating_system_ptr = rating_system;
  *max_rating_ptr = max_rating;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserContentRestrictionGetRating, kUserProfiles, kStub);

dword_result_t XamUserContentRestrictionCheckAccess_entry(
    dword_t user_index, dword_t mode, dword_t content_type,
    dword_t rating_system, dword_t rating, lpdword_t access_ptr,
    dword_t overlapped_ptr) {
  if (!access_ptr ||
      (user_index >= XUserMaxUserCount && user_index != XUserIndexAny) ||
      mode > 3) {
    return X_ERROR_INVALID_PARAMETER;
  }

  uint32_t user_rating_system, max_rating;
  const X_RESULT result = GetContentRestrictionRating(
      user_index, content_type, &user_rating_system, &max_rating);
  // Nothing rated is allowed.
  if (result == X_ERROR_NOT_FOUND) {
    *access_ptr = 1;
    return X_ERROR_SUCCESS;
  }
  if (result) {
    return result;
  }

  if (rating_system !=
      (user_rating_system > 0x40 ? 0x3F : user_rating_system)) {
    return X_ERROR_INVALID_PARAMETER;
  }
  // Unrated explicit video is denied too. A denied request in modes 1 and 2
  // asks for the passcode on a console, pending on the overlapped. Xenia has
  // no passcode, so it stays denied.
  *access_ptr = rating <= max_rating &&
                !(content_type == kContentTypeExplicitVideo && !rating);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserContentRestrictionCheckAccess, kUserProfiles, kStub);

dword_result_t XamUserIsOnlineEnabled_entry(dword_t user_index) {
  if (user_index >= XUserMaxUserCount) {
    return 0;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return 0;
  }

  return kernel_state()
      ->xam_state()
      ->GetUserProfile(user_index)
      ->IsLiveEnabled();
}
DECLARE_XAM_EXPORT1(XamUserIsOnlineEnabled, kUserProfiles, kImplemented);

dword_result_t XamUserGetMembershipTier_entry(dword_t user_index) {
  if (user_index >= XUserMaxUserCount) {
    return X_XAMACCOUNTINFO::AccountSubscriptionTier::kSubscriptionTierNone;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_XAMACCOUNTINFO::AccountSubscriptionTier::kSubscriptionTierNone;
  }

  return kernel_state()
      ->xam_state()
      ->GetUserProfile(user_index)
      ->GetSubscriptionTier();
}
DECLARE_XAM_EXPORT1(XamUserGetMembershipTier, kUserProfiles, kImplemented);

dword_result_t XamUserGetMembershipTierFromXUID_entry(qword_t xuid) {
  const auto profile = kernel_state()->xam_state()->GetUserProfile(xuid);
  if (!profile) {
    return X_XAMACCOUNTINFO::AccountSubscriptionTier::kSubscriptionTierNone;
  }

  return profile->GetSubscriptionTier();
}
DECLARE_XAM_EXPORT1(XamUserGetMembershipTierFromXUID, kUserProfiles,
                    kImplemented);

dword_result_t XamUserAreUsersFriends_entry(
    dword_t user_index, lpqword_t xuids_ptr, dword_t xuids_count,
    lpdword_t are_friends_ptr, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  X_RESULT result = X_ERROR_SUCCESS;
  bool are_friends = false;

  // 415607D2 provides are_friends_ptr and overlapped_ptr possibly a bug?
  assert_true(!overlapped_ptr);

  if (are_friends_ptr) {
    *are_friends_ptr = 0;
  }

  if (user_index >= XUserMaxUserCount) {
    result = X_ERROR_INVALID_PARAMETER;
  } else {
    if (kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
      const auto& user_profile =
          kernel_state()->xam_state()->GetUserProfile(user_index);

      // Check if we are signed into live
      if (user_profile->signin_state() != 2) {
        result = X_ERROR_NOT_LOGGED_ON;
      } else {
        // Everyone seen on the LAN is a friend.
        const auto* friends = kernel_state()->emulator()->live_friends();
        const xe::be<uint64_t>* xuids = xuids_ptr;
        are_friends = xuids && xuids_count > 0;
        for (uint32_t i = 0; are_friends && i < xuids_count; ++i) {
          are_friends = friends->Contains(xuids[i]);
        }
      }
    } else {
      result = X_ERROR_NO_SUCH_USER;
    }
  }

  if (overlapped_ptr) {
    assert_true(!are_friends_ptr);
    kernel_state()->CompleteOverlappedImmediateEx(
        overlapped_ptr,
        result == X_ERROR_SUCCESS ? X_ERROR_SUCCESS : X_ERROR_FUNCTION_FAILED,
        X_HRESULT_FROM_WIN32(result), are_friends);

    return X_ERROR_SUCCESS;
  }

  if (!overlapped_ptr && are_friends_ptr) {
    *are_friends_ptr = are_friends;
  }

  return result;
}
DECLARE_XAM_EXPORT1(XamUserAreUsersFriends, kUserProfiles, kSketchy);

dword_result_t XamUserGetAgeGroup_entry(
    dword_t user_index, lpdword_t age_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!age_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }

  auto run = [user_index, age_ptr, overlapped_ptr](
                 uint32_t& extended_error, uint32_t& length) -> X_RESULT {
    X_RESULT result = X_ERROR_SUCCESS;

    *age_ptr = X_USER_AGE_GROUP::ADULT;

    extended_error = X_HRESULT_FROM_WIN32(result);
    length = 0;

    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  } else {
    kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
    return X_ERROR_IO_PENDING;
  }
}
DECLARE_XAM_EXPORT1(XamUserGetAgeGroup, kUserProfiles, kImplemented);

dword_result_t XamUserCreateAchievementEnumerator_entry(
    dword_t title_id, dword_t user_index, qword_t xuid, dword_t flags,
    dword_t offset, dword_t count, lpdword_t buffer_size_ptr,
    lpdword_t handle_ptr) {
  if (!count || !buffer_size_ptr || !handle_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }

  size_t entry_size = sizeof(X_ACHIEVEMENT_DETAILS);
  if (flags & 7) {
    entry_size += X_ACHIEVEMENT_DETAILS::kStringBufferSize;
  }

  *buffer_size_ptr = static_cast<uint32_t>(entry_size * count);

  auto e = object_ref<XAchievementEnumerator>(
      new XAchievementEnumerator(kernel_state(), count, offset, flags));
  auto result = e->Initialize(user_index, 0xFB, 0xB000A, 0xB000B, 0);
  if (XFAILED(result)) {
    return result;
  }

  const auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_INVALID_PARAMETER;
  }

  uint64_t requester_xuid = user->xuid();
  if (xuid) {
    requester_xuid = xuid;
  }

  const uint32_t title_id_ =
      title_id ? static_cast<uint32_t>(title_id) : kernel_state()->title_id();

  const auto user_title_achievements =
      kernel_state()->achievement_manager()->GetTitleAchievements(
          requester_xuid, title_id_);

  for (const auto& entry : user_title_achievements) {
    auto unlock_time = X_FILETIME();
    if (entry.IsUnlocked() && entry.unlock_time.is_valid()) {
      unlock_time = entry.unlock_time;
    }

    auto item = AchievementDetails(
        entry.achievement_id, entry.achievement_name.c_str(),
        entry.unlocked_description.c_str(), entry.locked_description.c_str(),
        entry.image_id, entry.gamerscore, unlock_time, entry.flags);

    e->AppendItem(item);
  }

  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCreateAchievementEnumerator, kUserProfiles,
                    kSketchy);

dword_result_t XamUserCreateTitlesPlayedEnumerator_entry(
    dword_t title_id, dword_t user_index, qword_t xuid, dword_t starting_index,
    dword_t game_count, lpdword_t buffer_size_ptr, lpdword_t handle_ptr) {
  if (user_index >= XUserMaxUserCount || !game_count || !buffer_size_ptr ||
      !handle_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // Both are written before the user is looked up.
  *buffer_size_ptr = game_count * sizeof(XTitleEnumerator::XTITLE_PLAYED);
  *handle_ptr = X_INVALID_HANDLE_VALUE;

  const auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_FUNCTION_FAILED;
  }

  uint64_t requester_xuid = user->xuid();
  if (xuid) {
    requester_xuid = xuid;
  }

  auto e = object_ref<XTitleEnumerator>(
      new XTitleEnumerator(kernel_state(), game_count, starting_index));

  auto result =
      e->Initialize(user_index, 0xFB, 0xB0050, 0xB000B, 0, 0x28, nullptr);

  if (XFAILED(result)) {
    return result;
  }

  const auto user_titles =
      kernel_state()->xam_state()->user_tracker()->GetPlayedTitles(
          requester_xuid);

  for (const auto& title : user_titles) {
    e->AppendItem(title);
  }

  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCreateTitlesPlayedEnumerator, kUserProfiles, kStub);

dword_result_t XamReadTile_entry(dword_t tile_type, dword_t title_id,
                                 qword_t item_id, dword_t user_index,
                                 lpdword_t output_ptr,
                                 lpdword_t buffer_size_ptr,
                                 pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  // The console reads through it unchecked.
  if (!buffer_size_ptr) {
    return X_ERROR_FUNCTION_FAILED;
  }

  auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    user = kernel_state()->xam_state()->GetUserProfile(item_id);
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    // Without a user the console only searches caches that aren't kept here.
    std::span<const uint8_t> tile;
    if (user) {
      tile = kernel_state()->xam_state()->user_tracker()->GetIcon(
          user->xuid(), title_id, static_cast<XTileType>(tile_type.value()),
          item_id);
    }

    auto result = X_ERROR_SUCCESS;

    if (tile.empty()) {
      result = X_ERROR_FILE_NOT_FOUND;
    }

    // The buffer's size in, the tile's out.
    const uint32_t buffer_size = *buffer_size_ptr;
    *buffer_size_ptr = static_cast<uint32_t>(tile.size());

    if (output_ptr && buffer_size >= tile.size()) {
      memcpy(output_ptr, tile.data(), tile.size());
    } else if (result == X_ERROR_SUCCESS) {
      result = X_ERROR_INSUFFICIENT_BUFFER;
    }

    // Every failure is ERROR_FUNCTION_FAILED, the extended error says why.
    extended_error = X_HRESULT_FROM_WIN32(result);
    length = 0;
    return result ? X_ERROR_FUNCTION_FAILED : X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamReadTile, kUserProfiles, kSketchy);

dword_result_t XamReadTileEx_entry(dword_t tile_type, dword_t game_id,
                                   qword_t item_id, dword_t offset,
                                   dword_t unk1, dword_t unk2,
                                   lpdword_t output_ptr,
                                   lpdword_t buffer_size_ptr,
                                   pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  return XamReadTile_entry(tile_type, game_id, item_id, offset, output_ptr,
                           buffer_size_ptr, overlapped_ptr);
}
DECLARE_XAM_EXPORT1(XamReadTileEx, kUserProfiles, kSketchy);

// The default gamer picture's title, big picture and small picture IDs.
constexpr std::array<uint32_t, 3> kDefaultGamerTileIds = {
    kDashboardID, 0x00020000, 0x00010000};

// The title, big picture and small picture IDs a gamer picture key names.
// Each is an 8 character hex field at a fixed offset that ends at a null so a
// short or non-hex key still parses. An avatar key names the default picture.
static std::array<uint32_t, 3> ParseGamerTileKey(std::u16string_view key) {
  std::array<uint32_t, 3> ids = {};
  for (size_t i = 0; i < ids.size(); ++i) {
    std::string field;
    for (size_t j = i * 8; j < std::min(key.size(), i * 8 + 8) && key[j]; ++j) {
      field.push_back(key[j] < 0x80 ? char(key[j]) : '?');
    }
    ids[i] = uint32_t(std::strtoul(field.c_str(), nullptr, 16));
  }
  return IsGamerPictureAvatar(ids[0]) ? kDefaultGamerTileIds : ids;
}

dword_result_t XamParseGamerTileKey_entry(pointer_t<X_USER_DATA> key_ptr,
                                          lpdword_t title_id_ptr,
                                          lpdword_t big_tile_id_ptr,
                                          lpdword_t small_tile_id_ptr) {
  if (!key_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // xam ignores the type and the size it's given. It sets the size from the
  // string, up to 48 characters.
  const uint32_t string_address = key_ptr->data.unicode.ptr;
  const auto* string =
      string_address ? kernel_memory()->TranslateVirtual<const be<char16_t>*>(
                           string_address)
                     : nullptr;
  uint32_t length = 0;
  while (string && length < 48 && string[length]) {
    ++length;
  }
  key_ptr->data.unicode.size = string ? (length + 1) * sizeof(char16_t) : 0;

  // No string gives the default picture.
  std::array<uint32_t, 3> ids = kDefaultGamerTileIds;
  if (string) {
    // Only each field up to its null is read.
    std::u16string fields(24, u'\0');
    for (size_t i = 0; i < fields.size(); ++i) {
      if (i % 8 == 0 || fields[i - 1]) {
        fields[i] = string[i];
      }
    }
    ids = ParseGamerTileKey(fields);
  }

  if (title_id_ptr) {
    *title_id_ptr = ids[0];
  }
  if (big_tile_id_ptr) {
    *big_tile_id_ptr = ids[1];
  }
  if (small_tile_id_ptr) {
    *small_tile_id_ptr = ids[2];
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamParseGamerTileKey, kUserProfiles, kImplemented);

// The gamer picture with |image_id| of |title_id|, from the signed-in profile
// whose picture key names the image. Edge has no gamer picture packs.
static std::span<const uint8_t> GetGamerPictureByImageId(uint32_t title_id,
                                                         uint64_t image_id) {
  auto* xam_state = kernel_state()->xam_state();
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    UserProfile* user = xam_state->GetUserProfile(i);
    if (!user) {
      continue;
    }
    const auto setting = xam_state->user_tracker()->GetSetting(
        user, kDashboardID,
        static_cast<uint32_t>(UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY));
    if (!setting) {
      continue;
    }
    const auto data = setting->get_host_data();
    const auto* key = std::get_if<std::u16string>(&data);
    if (!key) {
      continue;
    }
    const auto ids = ParseGamerTileKey(*key);
    if (ids[0] != title_id) {
      continue;
    }
    std::span<const uint8_t> picture;
    if (image_id == ids[1]) {
      picture = user->GetProfileIcon(XTileType::kGamerTile);
    } else if (image_id == ids[2]) {
      picture = user->GetProfileIcon(XTileType::kGamerTileSmall);
    }
    if (!picture.empty()) {
      return picture;
    }
  }
  return {};
}

dword_result_t XamReadTileToTexture_entry(dword_t tile_type, dword_t title_id,
                                          qword_t tile_id, dword_t user_index,
                                          lpvoid_t buffer_ptr, dword_t stride,
                                          dword_t tile_height,
                                          dword_t overlapped_ptr) {
  // Every failure is ERROR_FUNCTION_FAILED and leaves the texture untouched.
  // The extended error says where the read stopped. A gamer picture read by
  // its image ID belongs to no user and passes XUSER_INDEX_NONE.
  X_HRESULT extended_error = X_E_SUCCESS;
  std::span<const uint8_t> tile;
  if (static_cast<XTileType>(tile_type.value()) ==
      XTileType::kGamerTileByImageId) {
    tile = GetGamerPictureByImageId(title_id, tile_id);
  } else if (auto user =
                 kernel_state()->xam_state()->GetUserProfile(user_index)) {
    tile = kernel_state()->xam_state()->user_tracker()->GetIcon(
        user->xuid(), title_id, static_cast<XTileType>(tile_type.value()),
        tile_id);
  } else {
    extended_error = user_index < XUserMaxUserCount
                         ? X_E_NO_SUCH_USER
                         : X_HRESULT_FROM_WIN32(X_ERROR_FILE_NOT_FOUND);
  }
  if (!extended_error) {
    if (tile.empty()) {
      extended_error = X_HRESULT_FROM_WIN32(X_ERROR_FILE_NOT_FOUND);
    } else if (!buffer_ptr) {
      extended_error = X_E_INVALIDARG;
    }
  }

  int width = 0, height = 0, channels = 0;
  unsigned char* imageData =
      extended_error
          ? nullptr
          : stbi_load_from_memory(tile.data(), static_cast<int>(tile.size()),
                                  &width, &height, &channels, STBI_rgb_alpha);
  if (!extended_error && !imageData) {
    extended_error = X_E_FAIL;
  }

  if (imageData) {
    const size_t icon_dimmension_size = size_t(width) * size_t(height);
    for (size_t i = 0; i < icon_dimmension_size; i++) {
      unsigned char* pixel = &imageData[i * sizeof(uint32_t)];

      // RGBA to ARGB. TODO: Find faster method!
      // RGBA->AGBR
      std::swap(pixel[0], pixel[3]);
      // AGBR->ARBG
      std::swap(pixel[1], pixel[3]);
      // ARBG->ARGB
      std::swap(pixel[2], pixel[3]);
    }

    const uint32_t row_size = std::min<uint32_t>(
        stride, uint32_t(width) * uint32_t(sizeof(uint32_t)));
    const uint32_t rows = std::min<uint32_t>(tile_height, uint32_t(height));
    auto dest = reinterpret_cast<uint8_t*>(buffer_ptr.host_address());
    for (uint32_t y = 0; y < rows; y++) {
      std::memcpy(dest + size_t(y) * stride,
                  imageData + size_t(y) * width * sizeof(uint32_t), row_size);
    }

    stbi_image_free(imageData);
  }

  const X_RESULT result =
      extended_error ? X_ERROR_FUNCTION_FAILED : X_ERROR_SUCCESS;
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediateEx(overlapped_ptr, result,
                                                  extended_error, 0);
    return X_ERROR_IO_PENDING;
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamReadTileToTexture, kUserProfiles, kStub);

using GuestPng = std::span<const uint8_t>;

static std::u16string MakeGamerPictureKey(uint32_t title_id,
                                          uint32_t big_tile_id,
                                          uint32_t small_tile_id) {
  std::u16string key = xe::to_utf16(
      fmt::format("{:08x}{:08x}{:08x}", title_id, big_tile_id, small_tile_id));
  // Settings keep strings in the byte order of the guest.
  for (char16_t& character : key) {
    character = xe::byte_swap(character);
  }
  return key;
}

static void SetGamerPictureKey(uint64_t xuid, UserSettingId id,
                               const std::u16string& key) {
  const UserSetting setting(id, key);
  kernel_state()->xam_state()->user_tracker()->UpsertSetting(xuid, kDashboardID,
                                                             &setting);
}

static void NotifyGamerPictureChanged(uint32_t user_index) {
  kernel_state()->BroadcastNotification(
      kXNotificationSystemProfileSettingChanged, 1 << user_index);
  kernel_state()->emulator()->on_gamer_picture_changed();
}

// Alias XUserAwardGamerPicture
dword_result_t XamWriteGamerTile_entry(
    dword_t user_index, dword_t title_id, dword_t big_tile_id,
    dword_t small_tile_id, dword_t is_award,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  auto run = [=](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
    length = 0;
    auto* xam_state = kernel_state()->xam_state();
    auto user = user_index < XUserMaxUserCount
                    ? xam_state->GetUserProfile(user_index)
                    : nullptr;
    if (!user) {
      extended_error = X_E_NOTFOUND;
      return X_ERROR_FUNCTION_FAILED;
    }

    const uint32_t content_title_id =
        title_id ? title_id.value() : kernel_state()->title_id();
    // Awarded pictures are common content owned by the dashboard.
    const std::filesystem::path award_path =
        kernel_state()->emulator()->content_root() / fmt::format("{:016X}", 0) /
        kDashboardStringID /
        fmt::format("{:08X}", uint32_t(XContentType::kGamerPicture)) /
        fmt::format("{:08x}", content_title_id);
    const auto tile_path = [&](XTileType tile_type) {
      return award_path /
             fmt::format(fmt::runtime(kTileFileNames.at(tile_type)),
                         content_title_id, big_tile_id.value(),
                         small_tile_id.value());
    };
    const std::filesystem::path big_path =
        tile_path(XTileType::kAwardedGamerTile);
    const std::filesystem::path small_path =
        tile_path(XTileType::kAwardedGamerTileSmall);

    // An award comes from the title. Without one, the user's picture is set to
    // one awarded before.
    const auto read_tile = [&](uint32_t tile_id,
                               const std::filesystem::path& path) {
      if (!is_award) {
        return xe::filesystem::ReadAllBytes(path);
      }
      const SpaInfo* spa_info = xam_state->spa_info();
      const GuestPng png = spa_info ? spa_info->GetIcon(tile_id) : GuestPng();
      return std::vector<uint8_t>(png.begin(), png.end());
    };
    const std::vector<uint8_t> big_png = read_tile(big_tile_id, big_path);
    const std::vector<uint8_t> small_png = read_tile(small_tile_id, small_path);
    if (big_png.empty() || small_png.empty()) {
      extended_error = X_HRESULT_FROM_WIN32(X_ERROR_FILE_NOT_FOUND);
      return X_ERROR_FUNCTION_FAILED;
    }

    if (is_award) {
      std::error_code error;
      const bool is_new = !std::filesystem::exists(small_path, error);
      if (xe::filesystem::CreateFolder(award_path) ||
          !xe::filesystem::WriteAllBytes(big_path, big_png) ||
          !xe::filesystem::WriteAllBytes(small_path, small_png)) {
        extended_error = X_E_FUNCTION_FAILED;
        return X_ERROR_FUNCTION_FAILED;
      }
      XELOGI("{} unlocked gamerpic {:08X} of title {:08X}", user->name(),
             big_tile_id.value(), content_title_id);
      if (is_new) {
        xam_state->achievement_manager()->ShowGamerPictureEarnedNotification();
      }
    } else {
      auto* user_tracker = xam_state->user_tracker();
      user_tracker->WriteIcon(user->xuid(), content_title_id,
                              XTileType::kGamerTile, big_png);
      user_tracker->WriteIcon(user->xuid(), content_title_id,
                              XTileType::kGamerTileSmall, small_png);
      SetGamerPictureKey(
          user->xuid(), UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY,
          MakeGamerPictureKey(content_title_id, big_tile_id, small_tile_id));
      NotifyGamerPictureChanged(user_index);
    }
    extended_error = X_E_SUCCESS;
    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamWriteGamerTile, kUserProfiles, kSketchy);

dword_result_t XamWriteTile_entry(dword_t tile_type, dword_t title_id,
                                  qword_t item_id, dword_t user_index,
                                  lpvoid_t png_ptr, dword_t png_size,
                                  pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  auto run = [=](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
    length = 0;
    auto user = user_index < XUserMaxUserCount
                    ? kernel_state()->xam_state()->GetUserProfile(user_index)
                    : nullptr;
    if (!user) {
      extended_error = X_E_NO_SUCH_USER;
      return X_ERROR_FUNCTION_FAILED;
    }
    if (!png_ptr || !kernel_state()->xam_state()->user_tracker()->WriteIcon(
                        user->xuid(), title_id, XTileType(uint32_t(tile_type)),
                        GuestPng(png_ptr.as<const uint8_t*>(), png_size))) {
      extended_error = X_E_FAIL;
      return X_ERROR_FUNCTION_FAILED;
    }
    kernel_state()->BroadcastNotification(
        kXNotificationSystemProfileSettingChanged, 1 << user_index);
    extended_error = X_E_SUCCESS;
    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamWriteTile, kUserProfiles, kSketchy);

// Every picture of the avatar gets a new gamer picture key.
static std::u16string MakeAvatarPictureKey() {
  const uint32_t id = std::random_device()();
  return MakeGamerPictureKey(kAvatarGamerPictureID, 0x10000 | id >> 16,
                             0x10000 | (id & 0xFFFF));
}

dword_result_t XamWriteGamerTileEx_entry(
    dword_t user_index, dword_t flags, dword_t title_id, dword_t big_tile_id,
    dword_t small_tile_id, dword_t unk6, lpvoid_t big_png_ptr,
    dword_t big_png_size, lpvoid_t small_png_ptr, dword_t small_png_size,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  constexpr uint32_t kMakeGamerPicture = 0x10;
  constexpr uint32_t kMakePersonalPicture = 0x20;

  auto run = [=](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
    length = 0;
    auto user = user_index < XUserMaxUserCount
                    ? kernel_state()->xam_state()->GetUserProfile(user_index)
                    : nullptr;
    if (!user) {
      extended_error = X_E_NO_SUCH_USER;
      return X_ERROR_FUNCTION_FAILED;
    }
    if (title_id != kAvatarGamerPictureID || !big_png_ptr || !small_png_ptr) {
      XELOGW("XamWriteGamerTileEx: only pictures of avatars are supported");
      extended_error = X_E_FAIL;
      return X_ERROR_FUNCTION_FAILED;
    }

    auto* user_tracker = kernel_state()->xam_state()->user_tracker();
    const auto write = [&](XTileType big_type, XTileType small_type) {
      return user_tracker->WriteIcon(
                 user->xuid(), title_id, big_type,
                 GuestPng(big_png_ptr.as<const uint8_t*>(), big_png_size)) &&
             user_tracker->WriteIcon(
                 user->xuid(), title_id, small_type,
                 GuestPng(small_png_ptr.as<const uint8_t*>(), small_png_size));
    };
    const std::u16string key = MakeAvatarPictureKey();
    bool is_written =
        write(XTileType::kAvatarGamerTile, XTileType::kAvatarGamerTileSmall);
    if (is_written && flags & kMakeGamerPicture) {
      is_written = write(XTileType::kGamerTile, XTileType::kGamerTileSmall);
      SetGamerPictureKey(user->xuid(),
                         UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY, key);
    }
    if (is_written && flags & kMakePersonalPicture) {
      is_written = write(XTileType::kPersonalGamerTile,
                         XTileType::kPersonalGamerTileSmall);
      SetGamerPictureKey(user->xuid(),
                         UserSettingId::XPROFILE_GAMERCARD_PERSONAL_PICTURE,
                         key);
    }
    if (!is_written) {
      extended_error = X_E_FAIL;
      return X_ERROR_FUNCTION_FAILED;
    }
    NotifyGamerPictureChanged(user_index);
    extended_error = X_E_SUCCESS;
    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamWriteGamerTileEx, kUserProfiles, kSketchy);

dword_result_t XamSessionCreateHandle_entry(lpdword_t handle_ptr) {
  auto session = object_ref<XSession>(new XSession(kernel_state()));
  const X_STATUS result = session->Initialize();
  if (XFAILED(result)) {
    return result;
  }
  *handle_ptr = session->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamSessionCreateHandle, kUserProfiles, kImplemented);

// The caller drops the reference with ObDereferenceObject.
dword_result_t XamSessionRefObjByHandle_entry(dword_t handle,
                                              lpdword_t obj_ptr) {
  *obj_ptr = 0;
  auto session = kernel_state()->object_table()->LookupObject<XSession>(handle);
  if (!session) {
    return X_STATUS_INVALID_HANDLE;
  }
  session->RetainHandle();
  *obj_ptr = session->guest_object();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamSessionRefObjByHandle, kUserProfiles, kImplemented);

dword_result_t XamUserIsUnsafeProgrammingAllowed_entry(dword_t user_index,
                                                       dword_t pc_check,
                                                       lpdword_t result_ptr) {
  if (!result_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (user_index != XUserIndexAny && user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }
  // ExGetXConfigSetting(3,0xf,&pc_flags,1,*size_out);
  // uint32_t result = XamUserCheckPrivilege_entry(user_index, 0xD4u,
  // result_ptr);

  *result_ptr = 1;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserIsUnsafeProgrammingAllowed, kUserProfiles, kStub);

dword_result_t XamUserGetSubscriptionType_entry(
    dword_t user_index, lpdword_t subscription_length_ptr,
    lpdword_t subscription_payment_ptr) {
  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!subscription_length_ptr || !subscription_payment_ptr) {
    return X_E_INVALIDARG;
  }

  const auto user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  if (!user_profile) {
    return X_E_NO_SUCH_USER;
  }

  const auto [subscription_period, subscription_payment] =
      kernel_state()->xam_state()->user_tracker()->GetUserSubscriptionData(
          user_profile);

  *subscription_length_ptr = subscription_period;
  *subscription_payment_ptr = subscription_payment;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetSubscriptionType, kUserProfiles, kImplemented);

dword_result_t XamUserGetCachedUserFlags_entry(dword_t user_index) {
  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return 0;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  return user_profile->GetCachedFlags();
}
DECLARE_XAM_EXPORT1(XamUserGetCachedUserFlags, kUserProfiles, kImplemented);

dword_result_t XamUserGetUserFlags_entry(dword_t user_index) {
  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return 0;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  return user_profile->GetCachedFlags();
}
DECLARE_XAM_EXPORT1(XamUserGetUserFlags, kUserProfiles, kImplemented);

dword_result_t XamUserGetUserFlagsFromXUID_entry(qword_t xuid) {
  const auto& user_profile = kernel_state()->xam_state()->GetUserProfile(xuid);
  if (!user_profile) {
    return 0;
  }

  return user_profile->GetCachedFlags();
}
DECLARE_XAM_EXPORT1(XamUserGetUserFlagsFromXUID, kUserProfiles, kImplemented);

// A profile without a language or country, like an offline one, gets the
// console's setting.
dword_result_t XamUserGetOnlineLanguageFromXUID_entry(qword_t xuid) {
  const auto& user = kernel_state()->xam_state()->GetUserProfile(xuid);
  if (!user || !user->GetLanguage()) {
    return kernel_state()->xconfig()->ReadSetting<uint32_t>(
        XCONFIG_USER_CATEGORY, XCONFIG_USER_LANGUAGE);
  }
  return user->GetLanguage();
}
DECLARE_XAM_EXPORT1(XamUserGetOnlineLanguageFromXUID, kUserProfiles,
                    kImplemented);

dword_result_t XamUserGetOnlineCountryFromXUID_entry(qword_t xuid) {
  const auto& user = kernel_state()->xam_state()->GetUserProfile(xuid);
  if (!user || !user->GetCountry()) {
    return kernel_state()->xconfig()->ReadSetting<uint8_t>(
        XCONFIG_USER_CATEGORY, XCONFIG_USER_COUNTRY);
  }
  return user->GetCountry();
}
DECLARE_XAM_EXPORT1(XamUserGetOnlineCountryFromXUID, kUserProfiles,
                    kImplemented);

dword_result_t XamUserIsParentalControlled_entry(dword_t user_index) {
  /* Notes:
      - if (data_address < 1 || XamExecutingOnBehalfOfTitle == 0 || title id ==
     kDashboardID || user_type != offline) (type mask used in XamUserGetXUID) go
     forward else return false
  */
  const auto& user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user || !user->IsParentalControlled()) {
    return false;
  }
  return true;
}
DECLARE_XAM_EXPORT1(XamUserIsParentalControlled, kUserProfiles, kImplemented);

dword_result_t XamUserIsGuest_entry(dword_t user_index) {
  if (user_index >= XUserMaxUserCount) {
    return false;
  }

  return false;
}
DECLARE_XAM_EXPORT1(XamUserIsGuest, kUserProfiles, kStub);

dword_result_t XamUserCreateStatsEnumerator_entry(
    dword_t title_id, dword_t type, qword_t pivot, dword_t num_rows,
    dword_t num_specs, pointer_t<XUSER_STATS_SPEC> specs_ptr,
    lpdword_t buffer_size_ptr, lpdword_t handle_ptr) {
  if (!num_specs || !specs_ptr || !num_rows || num_rows > 100 ||
      !buffer_size_ptr || !handle_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // The buffer has room for every requested row: 0x30 bytes per row and 0x1C
  // per column.
  const XUSER_STATS_SPEC* first_spec = specs_ptr;
  const std::span specs(first_spec, num_specs);
  uint32_t buffer_size = sizeof(XUserStatsEnumerator::XUSER_STATS_READ_RESULTS);
  for (const XUSER_STATS_SPEC& spec : specs) {
    buffer_size += sizeof(XUserStatsEnumerator::XUSER_STATS_VIEW) +
                   num_rows * (0x30 + spec.column_count * 0x1C);
  }

  auto e = object_ref<XUserStatsEnumerator>(new XUserStatsEnumerator(
      kernel_state(), title_id, num_rows,
      StatsListing(static_cast<StatsListing::Pivot>(uint32_t(type)), pivot,
                   num_rows, ReadStatsSpecs(specs)),
      buffer_size));
  const X_STATUS result =
      e->Initialize(XUserIndexNone, 0xFB, 0xB0023, 0xB0024, 0);
  if (XFAILED(result)) {
    return result;
  }

  *buffer_size_ptr = buffer_size;
  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCreateStatsEnumerator, kUserProfiles, kSketchy);

dword_result_t XamUserGetUserTenure_entry(
    dword_t user_index, lpdword_t tenure_level_ptr, lpdword_t milestone_ptr,
    lpqword_t milestone_date_ptr, pointer_t<XAM_OVERLAPPED> overlap_ptr) {
  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  if (const auto setting =
          kernel_state()->xam_state()->user_tracker()->GetSetting(
              user_profile, kDashboardID,
              static_cast<uint32_t>(UserSettingId::XPROFILE_TENURE_LEVEL))) {
    *tenure_level_ptr = std::get<int32_t>(setting->get_host_data());
  }

  if (const auto setting =
          kernel_state()->xam_state()->user_tracker()->GetSetting(
              user_profile, kDashboardID,
              static_cast<uint32_t>(
                  UserSettingId::XPROFILE_TENURE_MILESTONE))) {
    *milestone_ptr = std::get<int32_t>(setting->get_host_data());
  }

  if (const auto setting =
          kernel_state()->xam_state()->user_tracker()->GetSetting(
              user_profile, kDashboardID,
              static_cast<uint32_t>(
                  UserSettingId::XPROFILE_TENURE_NEXT_MILESTONE_DATE))) {
    *milestone_date_ptr = std::get<int64_t>(setting->get_host_data());
  }

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetUserTenure, kUserProfiles, kImplemented);

// Signs in or out the profile of each slot with a XUID, one XUID per slot.
static X_RESULT UserLogon(const std::vector<uint64_t>& xuids, uint32_t flags,
                          uint32_t overlapped_ptr) {
  auto run = [xuids, flags](uint32_t& extended_error,
                            uint32_t& length) -> X_RESULT {
    auto const profile_manager = kernel_state()->xam_state()->profile_manager();

    X_STATUS result = X_ERROR_SUCCESS;

    // The console adds each profile to the slot its XUID is in.
    if (flags & static_cast<uint32_t>(UserLogonFlags::AddUser)) {
      for (uint8_t user_index = 0; user_index < XUserMaxUserCount;
           user_index++) {
        if (xuids[user_index]) {
          profile_manager->Login(xuids[user_index], user_index, true);
        }
      }
    }

    if (flags & static_cast<uint32_t>(UserLogonFlags::RemoveUser)) {
      for (auto& xuid : xuids) {
        const uint8_t assigned_index =
            profile_manager->GetUserIndexAssignedToProfile(xuid);

        if (xuid) {
          if (kernel_state()->xam_state()->IsUserSignedIn(xuid)) {
            profile_manager->Logout(assigned_index, true);
          }
        }
      }
    }

    // Without Add or Remove the array is one XUID per slot, and only
    // ForceLiveLogOff signs out an empty slot.
    if (!(flags & (static_cast<uint32_t>(UserLogonFlags::AddUser) |
                   static_cast<uint32_t>(UserLogonFlags::RemoveUser)))) {
      const bool sign_out_empty =
          flags & static_cast<uint32_t>(UserLogonFlags::ForceLiveLogOff);
      for (uint8_t user_index = 0; user_index < XUserMaxUserCount;
           user_index++) {
        if (!xuids[user_index] && sign_out_empty &&
            kernel_state()->xam_state()->IsUserSignedIn(
                static_cast<uint32_t>(user_index))) {
          profile_manager->Logout(user_index, true);
        }
      }
      for (uint8_t user_index = 0; user_index < XUserMaxUserCount;
           user_index++) {
        if (xuids[user_index]) {
          profile_manager->Login(xuids[user_index], user_index, true);
        }
      }
    }

    extended_error = X_HRESULT_FROM_WIN32(result);
    length = 0;

    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length = 0;
    return run(extended_error, length);
  } else {
    kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
    return X_ERROR_IO_PENDING;
  }
}

// https://github.com/TeaModz/XeLiveStealth-Full-Source/blob/d4a7439ac6241c4a13e883a6f156623d1c08f6eb/XeLive/Utils.cpp#L416
dword_result_t XamUserLogon_entry(lpqword_t xuids_ptr, dword_t flags,
                                  pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!xuids_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  const auto host_xuids_ptr =
      kernel_memory()->TranslateVirtual<xe::be<uint64_t>*>(xuids_ptr);
  return UserLogon(
      std::vector<uint64_t>(host_xuids_ptr, host_xuids_ptr + XUserMaxUserCount),
      flags, overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamUserLogon, kUserProfiles, kImplemented);

// Completes after the sign-ins queued before it, as deferred requests run in
// order. Without an overlapped it returns at once.
dword_result_t XamUserFlushLogonQueue_entry(
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedDeferredEx(
        [](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
          extended_error = 0;
          length = 0;
          return X_ERROR_SUCCESS;
        },
        overlapped_ptr.guest_address());
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserFlushLogonQueue, kUserProfiles, kImplemented);

// The console's XamUserLogon puts each XUID in an otherwise empty profile
// record and logs on with those as this does, so this takes a record per slot
// and logs on the profiles they name the same way. The dashboard signs in the
// profile chosen on its sign-in screen with it.
dword_result_t XamUserLogonEx_entry(pointer_t<X_PROFILEENUMRESULT> profiles_ptr,
                                    dword_t flags,
                                    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!profiles_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  std::vector<uint64_t> xuids;
  for (uint32_t i = 0; i < XUserMaxUserCount; i++) {
    xuids.push_back(profiles_ptr[i].xuid_offline);
  }
  return UserLogon(xuids, flags, overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamUserLogonEx, kUserProfiles, kImplemented);

// The last active user data is 8 bytes handed from one title to the next; a
// get consumes it.
static std::mutex last_active_user_data_mutex_;
static bool last_active_user_data_valid_ = false;
static uint64_t last_active_user_data_ = 0;

dword_result_t XamSetLastActiveUserData_entry(lpqword_t data_ptr) {
  std::lock_guard<std::mutex> lock(last_active_user_data_mutex_);
  if (data_ptr) {
    last_active_user_data_valid_ = true;
    last_active_user_data_ = *data_ptr;
  } else {
    last_active_user_data_valid_ = false;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(XamSetLastActiveUserData, kUserProfiles, kImplemented);

dword_result_t XamGetLastActiveUserData_entry(lpqword_t data_ptr) {
  std::lock_guard<std::mutex> lock(last_active_user_data_mutex_);
  if (!data_ptr || !last_active_user_data_valid_) {
    return 0;
  }
  *data_ptr = last_active_user_data_;
  last_active_user_data_valid_ = false;
  return 1;
}
DECLARE_XAM_EXPORT1(XamGetLastActiveUserData, kUserProfiles, kImplemented);

constexpr uint32_t kXamTokenMaxAppliesToLength = 0x400;
constexpr X_RESULT kErrorBufferOverflow = 0x6F;

// A token and the data its pointer leads to share one allocation.
struct X_XAM_TOKEN {
  xe::be<uint32_t> type;
  xe::be<uint32_t> data_length;
  xe::be<uint32_t> data_ptr;
};
static_assert_size(X_XAM_TOKEN, 0xC);

// No service issues tokens so every request gets this one.
constexpr std::string_view kPlaceholderToken = "MOCK_XBOX_STS_TOKEN";

static bool XAuthStarted() {
  auto xam_state = kernel_state()->xam_state();
  std::lock_guard<std::mutex> lock(xam_state->xauth_mutex_);
  return xam_state->xauth_start_count_ > 0;
}

dword_result_t XamGetAppliesTo_entry(lpvoid_t url_ptr, dword_t url_length,
                                     lpdword_t token_ptr) {
  if (!url_ptr || !token_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  // The URL needs a scheme followed by "//" at its first slash.
  const std::string_view url(url_ptr.as<const char*>(), url_length);
  const size_t slash = url.find('/');
  if (url_length < 4 || url_length > kXamTokenMaxAppliesToLength ||
      slash == std::string_view::npos || !slash || url[slash - 1] != ':' ||
      url.substr(slash, 2) != "//") {
    return kErrorBufferOverflow;
  }
  if (!XAuthStarted()) {
    return X_ERROR_NOT_READY;
  }
  // The title's relying parties aren't read so no URL maps to one.
  *token_ptr = 0;
  return X_ERROR_FUNCTION_FAILED;
}
DECLARE_XAM_EXPORT1(XamGetAppliesTo, kUserProfiles, kSketchy);

dword_result_t XamGetToken_entry(dword_t user_index, lpvoid_t applies_to_ptr,
                                 dword_t applies_to_length, lpdword_t token_ptr,
                                 pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  // User index 4 gets past this and fails later, after XAuth's check.
  if ((user_index > XUserMaxUserCount && user_index != XUserIndexAny) ||
      !token_ptr || !applies_to_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  *token_ptr = 0;
  if (applies_to_length > kXamTokenMaxAppliesToLength) {
    return kErrorBufferOverflow;
  }
  // This fails before anything is queued and leaves the overlapped alone.
  if (!XAuthStarted()) {
    return X_ERROR_NOT_READY;
  }
  // A token goes to a user signed in to Live, or to no user at all.
  if (user_index != XUserIndexAny) {
    if (user_index >= XUserMaxUserCount) {
      return X_ERROR_INVALID_PARAMETER;
    }
    auto profile = kernel_state()->xam_state()->GetUserProfile(user_index);
    if (!profile || profile->signin_state() !=
                        static_cast<uint32_t>(SignInState::SignedInToLive)) {
      return X_ERROR_NO_SUCH_USER;
    }
  }

  XELOGI("XamGetToken: user {:X} asks for a token for {}",
         static_cast<uint32_t>(user_index),
         std::string_view(applies_to_ptr.as<const char*>(), applies_to_length));

  const uint32_t token_out = token_ptr.guest_address();
  auto run = [token_out](uint32_t& extended_error, uint32_t& length) {
    auto memory = kernel_state()->memory();
    const uint32_t header_size = sizeof(X_XAM_TOKEN);
    const uint32_t data_length =
        static_cast<uint32_t>(kPlaceholderToken.size());
    const uint32_t token_address =
        memory->SystemHeapAlloc(header_size + data_length + 1);
    auto token = memory->TranslateVirtual<X_XAM_TOKEN*>(token_address);
    token->type = 0;
    token->data_length = data_length;
    token->data_ptr = token_address + header_size;
    auto data = memory->TranslateVirtual<char*>(token->data_ptr);
    std::memcpy(data, kPlaceholderToken.data(), data_length);
    data[data_length] = 0;
    *memory->TranslateVirtual<xe::be<uint32_t>*>(token_out) = token_address;

    extended_error = 0;
    length = data_length;
    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }
  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamGetToken, kUserProfiles, kSketchy);

void XamFreeToken_entry(dword_t token_ptr) {
  if (token_ptr) {
    kernel_state()->memory()->SystemHeapFree(token_ptr);
  }
}
DECLARE_XAM_EXPORT1(XamFreeToken, kUserProfiles, kImplemented);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(User);
