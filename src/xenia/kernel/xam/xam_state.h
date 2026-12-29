/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2024 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XAM_STATE_H_
#define XENIA_KERNEL_XAM_XAM_STATE_H_

#include <array>
#include <memory>
#include <mutex>
#include <optional>

#include "xenia/kernel/xam/achievement_manager.h"
#include "xenia/kernel/xam/app_manager.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/dash_mouse.h"
#include "xenia/kernel/xam/profile_manager.h"
#include "xenia/kernel/xam/user_tracker.h"
#include "xenia/kernel/xam/xam.h"

namespace xe {
class Emulator;
};

namespace xe {
namespace kernel {
class KernelState;
}
}  // namespace xe

namespace xe {
namespace kernel {
namespace xam {

class XamState {
 public:
  XamState(Emulator* emulator, KernelState* kernel_state);
  ~XamState() = default;

  AppManager* app_manager() const { return app_manager_.get(); }
  ContentManager* content_manager() const { return content_manager_.get(); }
  AchievementManager* achievement_manager() const {
    return achievement_manager_.get();
  }
  ProfileManager* profile_manager() const { return profile_manager_.get(); }

  UserTracker* user_tracker() const { return user_tracker_.get(); }
  DashMouse* dash_mouse() const { return dash_mouse_.get(); }
  SpaInfo* spa_info() const { return spa_info_.get(); }

  UserProfile* GetUserProfile(uint32_t user_index) const;
  UserProfile* GetUserProfile(uint64_t xuid) const;
  UserProfile* GetUserProfileLive(uint64_t xuid) const;

  bool IsUserSignedIn(uint32_t user_index) const;
  bool IsUserSignedIn(uint64_t xuid) const;

  void LoadSpaInfo(const SpaInfo* info);

  void SetContentRegisterCallback(uint32_t callback);

  bool IsUIActive() const { return is_xam_dialog_present_.load(); }

  uint32_t GetLanguageFallbackAddress(uint32_t index) const {
    return language_fallback_address_[index];
  }

  uint32_t GetLanguageTypefacePatch(uint32_t language) const;

  uint32_t GetIptvNameAddress() const { return iptv_name_address_; }

  X_DASH_APP_INFO dash_app_info_ = {};
  uint32_t content_register_callback = 0;

  std::atomic<bool> is_xam_dialog_present_ = false;

  // Packet number of the last controller state the title read, per user,
  // which it keeps reading while xam's UI holds the input.
  std::array<uint32_t, XUserMaxUserCount> title_input_packet_numbers_ = {};

  // The online schema XamGetOnlineSchema hands out, made on first use.
  uint32_t online_schema_address_ = 0;
  // xam's string table XamLookupCommonStringByIndex reads, loaded on first use.
  // 0 when it can't be loaded.
  std::optional<uint32_t> common_string_table_;

  // Set between XCustomRegisterDynamicActions and its unregister call.
  std::atomic<bool> dynamic_actions_registered_ = false;

  // Whether the user was told that avatars need the system files.
  std::atomic<bool> missing_avatar_packs_notified_ = false;

  // XAuth's state from the title's XampXAuthStartup calls. The count goes
  // negative on a shutdown without a matching startup.
  std::mutex xauth_mutex_;
  int32_t xauth_start_count_ = 0;
  uint32_t xauth_title_buffer_ = 0;

 private:
  void LoadLanguageLocaleFallback();
  void LoadLanguageTypefacePatch();
  void LoadIptvServiceName();

  KernelState* kernel_state_;

  std::unique_ptr<AppManager> app_manager_;
  std::unique_ptr<ContentManager> content_manager_;
  std::unique_ptr<UserTracker> user_tracker_;
  std::unique_ptr<AchievementManager> achievement_manager_;
  std::unique_ptr<ProfileManager> profile_manager_;
  std::unique_ptr<DashMouse> dash_mouse_;

  std::unique_ptr<SpaInfo> spa_info_;

  // Custom XAM stuff
  std::array<uint32_t, 0x12> language_fallback_address_{};
  std::array<uint32_t, 0x7> language_type_face_patch_{};
  uint32_t iptv_name_address_{};
};

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif
