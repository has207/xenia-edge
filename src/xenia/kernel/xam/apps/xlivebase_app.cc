/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/apps/xlivebase_app.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/embedded_bundle.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/filesystem_wildcard.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/utf8.h"
#include "xenia/emulator.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/xex2_info.h"
#include "xenia/kernel/xam/live_friends.h"
#include "xenia/kernel/xam/live_storage.h"
#include "xenia/kernel/xam/live_storage_downloads.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/xam_live.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xam/xam_xnet.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/kernel/xevent.h"
#include "xenia/kernel/xthread.h"
#include "xenia/net/live_directory.h"
#include "xenia/net/title_servers/query_search.h"
#include "xenia/vfs/xex_metadata.h"

#include "embedded_bundle_xstorage.h"

#include <asio.hpp>

DECLARE_bool(network_ignore_xstorage_version);
DECLARE_bool(network_live_local_only);

struct XONLINE_SERVICE_INFO {
  xe::be<uint32_t> id;
  in_addr ip;
  xe::be<uint16_t> port;
  xe::be<uint16_t> reserved;
};

struct X_ARGUMENT_ENTRY {
  xe::be<uint32_t> native_size;
  xe::be<uint64_t> argument_value_ptr;
};
static_assert_size(X_ARGUMENT_ENTRY, 0x10);

namespace xe {
namespace kernel {
namespace xam {
namespace apps {

// The argument count follows room for 32 arguments.
constexpr uint32_t kArgumentCountOffset = 0x200;
// What titles send a Live request with: its task, then progress counters.
constexpr uint32_t kRequestSize = 0x28;
// The task's request ID, the request it marshalled and the buffer for its
// results, each with its size.
constexpr uint32_t kTaskRequestOffset = 0x18;
constexpr uint32_t kTaskResultsOffset = 0x2C;
constexpr uint32_t kStringVerifyRequest = 0x0801;
constexpr uint32_t kStorageDownloadRequest = 0x0E11;
constexpr uint32_t kStorageUploadRequest = 0x0E13;
constexpr uint32_t kStorageEnumerateRequest = 0x0E14;
constexpr uint32_t kStorageDeleteRequest = 0x0E15;
// XSTORAGE_DOWNLOAD_TO_MEMORY_RESULTS: file size, owner XUID and creation time.
constexpr uint32_t kDownloadResultsSize = 0x14;
constexpr X_HRESULT kStorageFileNotFound = 0x8015C004;
constexpr X_HRESULT kStorageInvalidPath = 0x8015C008;
constexpr X_HRESULT kStorageInvalidFacility = 0x8015C009;
// Titles of different XDKs send XInviteSend as either.
constexpr uint32_t kInviteSendRequest = 0x0587;
constexpr uint32_t kInviteSendRequestOld = 0x0583;
constexpr uint32_t kFindUsersRequest = 0x0A03;
constexpr uint32_t kQuerySearchRequest = 0x0305;
constexpr uint32_t kValidateAvatarManifestRequest = 0x0716;
// XONLINE_SERVICE_INFO: the service's ID, address and port.
constexpr uint32_t kServiceInfoSize = 0xC;
// XUserFindUsers looks up at most this many FIND_USER_INFO: an XUID, then a
// gamertag.
constexpr uint32_t kFindUsersLimit = 100;
constexpr uint32_t kFindUserInfoSize = 0x18;
constexpr uint32_t kGamertagSize = 16;
// When no invite waits to be read.
constexpr X_HRESULT kNoAcceptedInvite = 0x80155A03;
// The most peers a title may subscribe to.
constexpr uint32_t kPresenceSubscriptionLimit = 400;
constexpr X_HRESULT kPresenceSelf = 0x8015200A;
constexpr X_HRESULT kPresenceUninitialized = 0x8015200D;
constexpr X_HRESULT kPresenceTooManySubscriptions = 0x8015200E;

// The online XUID a user signed in to Live has, 0 for others.
static uint64_t LiveXuid(KernelState* kernel_state, uint32_t user_index) {
  const auto* profile =
      user_index < XUserMaxUserCount
          ? kernel_state->xam_state()->GetUserProfile(user_index)
          : nullptr;
  return profile && profile->IsLiveEnabled() ? profile->GetOnlineXUID() : 0;
}

static bool OnlineXuid(uint64_t xuid) { return xuid >> 48 == 0x0009; }

// The task of a Live request, 0 for other messages.
static uint32_t RequestTask(Memory* memory, uint32_t message,
                            uint32_t buffer_ptr, uint32_t buffer_length) {
  if ((message & 0xFFFF8000) != 0x50000 || !buffer_ptr ||
      buffer_length != kRequestSize) {
    return 0;
  }
  return xe::load_and_swap<uint32_t>(memory->TranslateVirtual(buffer_ptr));
}

// A user known on Live: the XUID, then the gamertag.
using LiveUser = std::pair<uint64_t, std::string>;

// A user XUserFindUsers looks up by XUID, or without one by gamertag.
struct FindUser {
  uint64_t xuid = 0;
  std::string gamertag;
  bool found = false;
};

// Fills in each user not found yet whom |known| has.
static void ResolveUsers(std::vector<FindUser>& users,
                         std::span<const LiveUser> known) {
  for (auto& user : users) {
    if (user.found || (!user.xuid && user.gamertag.empty())) {
      continue;
    }
    const auto match = std::ranges::find_if(known, [&user](const LiveUser& k) {
      return user.xuid ? k.first == user.xuid
                       : xe::utf8::equal_case(k.second, user.gamertag);
    });
    if (match != known.end()) {
      std::tie(user.xuid, user.gamertag) = *match;
      user.found = true;
    }
  }
}

// The users of this console signed in to Live and everyone heard from others.
static std::vector<LiveUser> LocalUsers(KernelState* kernel_state) {
  std::vector<LiveUser> users;
  auto* xam = kernel_state->xam_state();
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    if (const uint64_t xuid = LiveXuid(kernel_state, i)) {
      users.emplace_back(xuid, xam->GetUserProfile(i)->name());
    }
  }
  for (const auto& entry : kernel_state->emulator()->live_friends()->Everyone(
           kernel_state->title_id())) {
    users.emplace_back(entry.xuid, entry.gamertag);
  }
  return users;
}

// The hosts of the sessions in |descriptions|.
static std::vector<LiveUser> SessionHosts(
    std::span<const std::vector<uint8_t>> descriptions) {
  // X_PROPERTY_GAMER_PUID and X_PROPERTY_GAMER_HOSTNAME.
  constexpr uint32_t kPuid = 0x20008107, kHostname = 0x40008109;
  std::vector<LiveUser> hosts;
  for (const auto& description : descriptions) {
    const auto session = ParseSession(description);
    if (!session) {
      continue;
    }
    uint64_t xuid = 0;
    std::u16string gamertag;
    for (const auto& attribute : session->attributes) {
      if (attribute.id == kPuid) {
        xuid = attribute.value;
      } else if (attribute.id == kHostname) {
        // A terminated big-endian UTF-16 string.
        for (size_t i = 0; i + 1 < attribute.data.size(); i += 2) {
          const char16_t unit =
              char16_t(attribute.data[i] << 8 | attribute.data[i + 1]);
          if (!unit) {
            break;
          }
          gamertag.push_back(unit);
        }
      }
    }
    if (xuid && !gamertag.empty()) {
      hosts.emplace_back(xuid, xe::to_utf8(gamertag));
    }
  }
  return hosts;
}

// FIND_USERS_RESPONSE, then a FIND_USER_INFO for each user asked about, in
// order, since titles read each user's by its place.
static void WriteFoundUsers(Memory* memory, uint32_t results_ptr,
                            std::span<const FindUser> users) {
  auto results = memory->TranslateVirtual(results_ptr);
  std::memset(results, 0, 8 + users.size() * kFindUserInfoSize);
  xe::store_and_swap<uint32_t>(results, uint32_t(users.size()));
  xe::store_and_swap<uint32_t>(results + 4, results_ptr + 8);
  for (size_t i = 0; i < users.size(); ++i) {
    // Anyone not found stays zeros.
    if (!users[i].found) {
      continue;
    }
    auto info = results + 8 + i * kFindUserInfoSize;
    xe::store_and_swap<uint64_t>(info, users[i].xuid);
    std::memcpy(info + 8, users[i].gamertag.data(),
                std::min<size_t>(users[i].gamertag.size(), kGamertagSize - 1));
  }
}

XLiveBaseApp::XLiveBaseApp(KernelState* kernel_state)
    : App(kernel_state, 0xFC) {}

// http://mb.mirage.org/bugzilla/xliveless/main.c

X_HRESULT XLiveBaseApp::DispatchMessageSync(uint32_t message,
                                            uint32_t buffer_ptr,
                                            uint32_t buffer_length) {
  // NOTE: buffer_length may be zero or valid.
  auto buffer = memory_->TranslateVirtual(buffer_ptr);
  switch (message) {
    case 0x0005008C: {
      // Called on startup of blades dashboard v1888 to v2858
      XELOGD("XLiveBaseUnk5008C, unimplemented");
      return X_E_FAIL;
    }
    case 0x00050094: {
      // Called on startup of blades dashboard v4532 to v4552
      XELOGD("XLiveBaseUnk50094, unimplemented");
      return X_E_FAIL;
    }
    case 0x00058003: {
      /* Notes:
         - Called on startup of dashboard (netplay build)
         - used by other internet funtions to check if online (e.g.
         XamGetLiveHiveValueA)
         - Return is Saved elsewhere and used here
      */
      XELOGD("XLiveBaseLogonGetHR");
      return LogonState(kernel_state_);
    }
    case 0x00058004: {
      /* Notes:
         - Called on startup, seems to just return a bool in the buffer.
         - It is Saved elsewhere and used here
      */
      assert_true(!buffer_length || buffer_length == 4);
      XELOGD("XLiveBaseGetLogonId({:08X})", buffer_ptr);
      xe::store_and_swap<uint32_t>(buffer, 1);  // ?
      return X_E_SUCCESS;
    }
    case 0x00058006: {
      // Buffer only set when online
      assert_true(!buffer_length || buffer_length == 4);
      XELOGD("XLiveBaseGetNatType({:08X})", buffer_ptr);
      if (!LiveConnected(kernel_state_)) {
        return 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
      }
      if (!buffer_ptr) {
        return X_E_INVALIDARG;
      }
      // Instances on one LAN reach each other directly.
      xe::store_and_swap<uint32_t>(buffer, 1);  // XONLINE_NAT_OPEN
      return X_E_SUCCESS;
    }
    case 0x00058007: {
      // XOnlineGetServiceInfo: the service ID, then the XONLINE_SERVICE_INFO to
      // fill. Titles that search for their servers only use this to check that
      // Live is up so the info is left empty.
      XELOGD("XOnlineGetServiceInfo({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      if (!LiveConnected(kernel_state_)) {
        return 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
      }
      if (buffer_length) {
        std::memset(memory_->TranslateVirtual(buffer_length), 0,
                    kServiceInfoSize);
      }
      return X_E_SUCCESS;
    }
    case 0x0005800E: {
      // XUserMuteListQuery. The buffer ends in the result code and
      // buffer_length holds the address of the BOOL result. No mute list is
      // kept so nobody is muted.
      if (buffer_ptr) {
        xe::store_and_swap<uint32_t>(buffer + 0x10, X_ERROR_SUCCESS);
      }
      if (buffer_length) {
        xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(buffer_length),
                                     0);
      }
      return X_E_SUCCESS;
    }
    case 0x00058019: {
      XELOGD("XPresenceCreateEnumerator({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XPresenceCreateEnumerator(buffer_length);
    }
    case 0x0005801E: {
      XELOGD("XPresenceSubscribe({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XPresenceSubscribe(buffer_length, true, true);
    }
    case 0x0005801F: {
      XELOGD("XPresenceUnsubscribe({:08X}, {:08X})", buffer_ptr, buffer_length);
      return XPresenceSubscribe(buffer_length, false, true);
    }
    case 0x00058044: {
      XELOGD("XLiveBasePresenceUnsubscribe({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XPresenceSubscribe(buffer_length, false, false);
    }
    case 0x00058020: {
      XELOGD("XFriendsCreateEnumerator({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XFriendsCreateEnumerator(buffer_length);
    }
    case 0x00058023: {
      XELOGD("XInviteGetAcceptedInfo({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return XInviteGetAcceptedInfo(buffer_length);
    }
    case 0x00058024: {
      // A Live service request. The 17559 dashboard polls its unread message
      // count with one every few seconds.
      XELOGD("XLiveBaseServiceRequest({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
    }
    case 0x00058037:
    case 0x00058046:
    case 0x00058056: {
      XELOGD("XPresenceInitialize({:08X}, {:08X}, {:08X})", message, buffer_ptr,
             buffer_length);
      return XPresenceInitialize(buffer_length);
    }
    case 0x00058017: {
      XELOGD("UserFindUsers({:08X}, {:08X})", buffer_ptr, buffer_length);
      return X_E_SUCCESS;
    }
    case 0x00058035: {
      XELOGD("XStorageBuildServerPath({:08X})", buffer_ptr);
      return XStorageBuildServerPath(buffer_ptr);
    }
  }
  // A title numbers a Live request by its place in the title's own table of
  // them, so only the request's ID names it.
  if (const uint32_t task_ptr =
          RequestTask(memory_, message, buffer_ptr, buffer_length)) {
    const uint32_t request =
        xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(task_ptr));
    switch (request) {
      case kStringVerifyRequest:
        XELOGD("XStringVerify({:08X})", task_ptr);
        return XStringVerify(task_ptr);
      case kStorageDownloadRequest:
        XELOGD("XStorageDownloadToMemory({:08X})", task_ptr);
        return XStorageDownloadToMemory(task_ptr);
      case kStorageUploadRequest:
        XELOGD("XStorageUploadFromMemory({:08X})", task_ptr);
        return XStorageUploadFromMemory(task_ptr);
      case kStorageEnumerateRequest:
        XELOGD("XStorageEnumerate({:08X})", task_ptr);
        return XStorageEnumerate(task_ptr);
      case kStorageDeleteRequest:
        XELOGD("XStorageDelete({:08X})", task_ptr);
        return XStorageDelete(task_ptr);
      case kInviteSendRequest:
      case kInviteSendRequestOld:
        XELOGD("XInviteSend({:08X})", task_ptr);
        return XInviteSend(task_ptr);
      case kQuerySearchRequest:
        XELOGD("XOnlineQuerySearch({:08X})", task_ptr);
        return XOnlineQuerySearch(task_ptr);
      case kValidateAvatarManifestRequest:
        XELOGD("ValidateAvatarManifest({:08X})", task_ptr);
        return ValidateAvatarManifest(task_ptr);
    }
    XELOGE("Unimplemented XLIVEBASE request {:04X}, msg={:08X}, arg1={:08X}",
           request, message, buffer_ptr);
    return X_E_FAIL;
  }
  XELOGE(
      "Unimplemented XLIVEBASE message app={:08X}, msg={:08X}, arg1={:08X}, "
      "arg2={:08X}",
      app_id(), message, buffer_ptr, buffer_length);
  return X_E_FAIL;
}

std::optional<X_HRESULT> XLiveBaseApp::StartRequest(uint32_t message,
                                                    uint32_t buffer_ptr,
                                                    uint32_t buffer_length,
                                                    uint32_t overlapped_ptr) {
  const uint32_t task_ptr =
      RequestTask(memory_, message, buffer_ptr, buffer_length);
  if (!task_ptr) {
    return std::nullopt;
  }
  switch (xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(task_ptr))) {
    case kFindUsersRequest:
      XELOGD("XUserFindUsers({:08X})", task_ptr);
      return XUserFindUsers(task_ptr, overlapped_ptr);
    case kStorageDownloadRequest:
      return StartStorageDownload(task_ptr, overlapped_ptr);
  }
  return std::nullopt;
}

// Titles allocate a started request's task with XamAlloc and leave it to be
// freed once the request has run.
void XLiveBaseApp::FinishRequest(uint32_t message, uint32_t buffer_ptr,
                                 uint32_t buffer_length) {
  if (const uint32_t task_ptr =
          RequestTask(memory_, message, buffer_ptr, buffer_length)) {
    memory_->SystemHeapFree(task_ptr);
  }
}

uint32_t XLiveBaseApp::Argument(uint32_t args_ptr, uint32_t index) const {
  if (!args_ptr || xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(
                       args_ptr + kArgumentCountOffset)) <= index) {
    return 0;
  }
  const auto* entries =
      memory_->TranslateVirtual<const X_ARGUMENT_ENTRY*>(args_ptr);
  return static_cast<uint32_t>(entries[index].argument_value_ptr);
}

uint32_t XLiveBaseApp::ArgumentValue(uint32_t args_ptr, uint32_t index) const {
  const uint32_t address = Argument(args_ptr, index);
  return address
             ? xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(address))
             : 0;
}

// No service judges the strings, so every one passes.
X_HRESULT XLiveBaseApp::XStringVerify(uint32_t task_ptr) {
  auto task = memory_->TranslateVirtual(task_ptr);
  const uint32_t request_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset);
  const uint32_t request_size =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset + 4);
  const uint32_t results_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset);
  const uint32_t results_size =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset + 4);
  // The title ID, flags, the locale's size, then how many strings follow, all
  // little-endian.
  if (!request_ptr || request_size < 12 || !results_ptr) {
    return X_E_INVALIDARG;
  }
  const uint16_t count =
      xe::load<uint16_t>(memory_->TranslateVirtual(request_ptr + 10));
  // STRING_VERIFY_RESPONSE packs the count and where the results are, then a
  // result for each string follows.
  constexpr uint32_t kResponseSize = 6;
  const uint32_t size = kResponseSize + count * 4u;
  if (results_size < size) {
    return X_E_INSUFFICIENT_BUFFER;
  }
  auto results = memory_->TranslateVirtual(results_ptr);
  std::memset(results, 0, size);
  xe::store_and_swap<uint16_t>(results, count);
  xe::store_and_swap<uint32_t>(results + 2, results_ptr + kResponseSize);
  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::ValidateAvatarManifest(uint32_t task_ptr) {
  auto task = memory_->TranslateVirtual(task_ptr);
  const uint32_t results_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset);
  const uint32_t results_size =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset + 4);
  if (!results_ptr || !results_size) {
    return X_E_INVALIDARG;
  }
  // A single byte, whether the avatar is valid.
  *memory_->TranslateVirtual(results_ptr) = 1;
  return X_E_SUCCESS;
}

// XSTORAGE_BUILD_SERVER_PATH: user index (or XUserIndexNone and an XUID),
// facility, facility info and its size, file name, then the output path and its
// length in characters including the terminator. When a path buffer is given,
// the length holds its capacity on input.
X_HRESULT XLiveBaseApp::XStorageBuildServerPath(uint32_t args_ptr) {
  if (!args_ptr) {
    return X_E_INVALIDARG;
  }
  if (!LiveConnected(kernel_state_)) {
    return 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
  }
  auto args = memory_->TranslateVirtual(args_ptr);
  const uint32_t user_index = xe::load_and_swap<uint32_t>(args);
  const uint64_t xuid = user_index == XUserIndexNone
                            ? xe::load_and_swap<uint64_t>(args + 0x8)
                            : LiveXuid(kernel_state_, user_index);
  const uint32_t facility = xe::load_and_swap<uint32_t>(args + 0x10);
  const uint32_t info_ptr = xe::load_and_swap<uint32_t>(args + 0x14);
  const uint32_t info_size = xe::load_and_swap<uint32_t>(args + 0x18);
  const uint32_t name_ptr = xe::load_and_swap<uint32_t>(args + 0x1C);
  const uint32_t path_ptr = xe::load_and_swap<uint32_t>(args + 0x20);
  const uint32_t length_ptr = xe::load_and_swap<uint32_t>(args + 0x24);
  if (!xuid || !length_ptr) {
    return X_E_INVALIDARG;
  }
  // A game clip's info is its leaderboard ID.
  uint32_t leaderboard = 0;
  if (facility == xam::kGameClipFacility) {
    if (!info_ptr || info_size != sizeof(uint32_t)) {
      return X_E_INVALIDARG;
    }
    leaderboard =
        xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(info_ptr));
  }
  const std::string name =
      name_ptr ? xe::to_utf8_lossy(xe::load_and_swap<std::u16string>(
                     memory_->TranslateVirtual(name_ptr)))
               : std::string();
  const auto path = xam::BuildServerPath(facility, kernel_state_->title_id(),
                                         xuid, leaderboard, name);
  if (!path) {
    return facility == xam::kTitleFacility || facility == xam::kUserFacility
               ? X_E_INVALIDARG
               : kStorageInvalidFacility;
  }
  const std::u16string terminated = xe::to_utf16(*path) + u'\0';
  auto length = memory_->TranslateVirtual(length_ptr);
  if (path_ptr) {
    if (xe::load_and_swap<uint32_t>(length) < terminated.size()) {
      return X_E_INVALIDARG;
    }
    xe::store_and_swap<std::u16string>(memory_->TranslateVirtual(path_ptr),
                                       terminated);
  }
  xe::store_and_swap<uint32_t>(length, uint32_t(terminated.size()));
  XELOGI("XStorageBuildServerPath: {}", *path);
  return X_E_SUCCESS;
}

// Where Xenia keeps the files titles keep on Live.
static std::filesystem::path StorageFolder(KernelState* kernel_state) {
  return kernel_state->emulator()->storage_root() / "xstorage";
}

// The shared files Live had, none when the build had no index of them.
static const xam::LiveFiles& LiveIndex() {
  static const xam::LiveFiles index = [] {
    std::optional<xam::LiveFiles> parsed;
    xe::EmbeddedBundle(xe::embedded_bundle_xstorage::kBundleData,
                       xe::embedded_bundle_xstorage::kBundleSize)
        .ForEach([&parsed](std::string_view, std::string_view json) {
          parsed = xam::LiveFiles::Parse(json);
        });
    if (!parsed) {
      XELOGW("XStorage: this build doesn't know the files Live had");
      return xam::LiveFiles();
    }
    return *std::move(parsed);
  }();
  return index;
}

static bool CanDownload(KernelState* kernel_state) {
  return !cvars::network_live_local_only &&
         kernel_state->emulator()->downloader();
}

// The version of the running title, or nullopt if it isn't |title_id|.
static std::optional<uint32_t> RunningVersion(KernelState* kernel_state,
                                              uint32_t title_id) {
  const auto module = kernel_state->GetExecutableModule();
  xex2_opt_execution_info* execution = nullptr;
  if (module) {
    module->GetOptHeader(XEX_HEADER_EXECUTION_INFO, &execution);
  }
  if (!execution || execution->title_id != title_id) {
    return std::nullopt;
  }
  return execution->version().value;
}

// Whether the running title may be too old to read the files Live had for it.
static bool TooOldForLiveFiles(KernelState* kernel_state, uint32_t title_id) {
  const auto version = RunningVersion(kernel_state, title_id);
  return version && LiveIndex().NeedsUpdate(title_id, *version);
}

static bool SkipsLiveFiles(KernelState* kernel_state, uint32_t title_id) {
  return !cvars::network_ignore_xstorage_version &&
         TooOldForLiveFiles(kernel_state, title_id);
}

// The shared files of title |title_id| Xenia keeps.
static std::vector<xam::TitleFile> KeptTitleFiles(KernelState* kernel_state,
                                                  uint32_t title_id) {
  std::vector<xam::TitleFile> files;
  for (const auto& info : xe::filesystem::ListFiles(
           StorageFolder(kernel_state) / xam::TitleFolder(title_id))) {
    std::string name = xe::path_to_utf8(info.name);
    if (info.type == xe::filesystem::FileInfo::Type::kFile &&
        info.name.extension() != ".partial" && xam::IsTitleFileName(name)) {
      files.push_back({.name = std::move(name),
                       .size = uint32_t(info.total_size),
                       .created = info.create_timestamp,
                       .modified = info.write_timestamp});
    }
  }
  return files;
}

// A storage request and the file it names.
struct StorageTask {
  xam::StorageRequest request;
  // The server path.
  std::string path;
  xam::StoredFile file;
};

// Reads the storage request in |task_ptr|, which has a buffer when |has_buffer|
// is set.
static X_HRESULT ReadStorageTask(KernelState* kernel_state, uint32_t task_ptr,
                                 bool has_buffer, StorageTask& storage) {
  if (!LiveConnected(kernel_state)) {
    return 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
  }
  Memory* memory = kernel_state->memory();
  auto task = memory->TranslateVirtual(task_ptr);
  const uint32_t request_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset);
  const uint32_t request_size =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset + 4);
  if (!request_ptr) {
    return X_E_INVALIDARG;
  }
  const auto request = xam::ParseStorageRequest(
      {memory->TranslateVirtual<const uint8_t*>(request_ptr), request_size},
      has_buffer);
  if (!request || (has_buffer && !request->buffer_address)) {
    return X_E_INVALIDARG;
  }
  storage.path = xe::to_utf8_lossy(request->path);
  const auto file = xam::FindStoredFile(storage.path);
  if (!file) {
    XELOGW("XStorage: Live keeps no file at {}", storage.path);
    return kStorageInvalidPath;
  }
  storage.request = *request;
  storage.file = *file;
  return X_E_SUCCESS;
}

void XLiveBaseApp::ReportNewerLiveFiles(uint32_t title_id) {
  if (newer_live_files_reported_.exchange(true)) {
    return;
  }
  const bool skipped = !cvars::network_ignore_xstorage_version;
  const auto running = RunningVersion(kernel_state_, title_id);
  XELOGW("XStorage: {} the files Live had for {:08X} {}, but this is {}. {}",
         skipped ? "skipping" : "using", title_id,
         vfs::XexVersion::FromValue(LiveIndex().Version(title_id)).ToString(),
         vfs::XexVersion::FromValue(running.value_or(0)).ToString(),
         skipped ? "Install a newer title update to use them, or turn on "
                   "network_ignore_xstorage_version."
                 : "If the title crashes, install a newer title update or turn "
                   "off network_ignore_xstorage_version.");
  ShowLiveToast(kernel_state_,
                skipped ? "Online files skipped, they need a newer title update"
                        : "Online files are from a newer version, may crash");
}

bool XLiveBaseApp::SkipsLiveFile(std::string_view server_path,
                                 const std::filesystem::path& path) {
  const auto title = xam::ParseTitlePath(server_path);
  const auto* live =
      title ? LiveIndex().Find(title->title_id, title->name) : nullptr;
  if (!live || !TooOldForLiveFiles(kernel_state_, title->title_id)) {
    return false;
  }
  // Other files the user or title put there are still used.
  if (xe::filesystem::GetInfo(path) ? !xam::HasLiveContents(*live, path)
                                    : !CanDownload(kernel_state_)) {
    return false;
  }
  ReportNewerLiveFiles(title->title_id);
  return !cvars::network_ignore_xstorage_version;
}

X_HRESULT XLiveBaseApp::XStorageDownloadToMemory(uint32_t task_ptr) {
  StorageTask storage;
  if (const X_HRESULT error =
          ReadStorageTask(kernel_state_, task_ptr, true, storage)) {
    return error;
  }
  auto task = memory_->TranslateVirtual(task_ptr);
  const uint32_t results_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset);
  const uint32_t results_size =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset + 4);
  if (!results_ptr || results_size < kDownloadResultsSize) {
    return X_E_INVALIDARG;
  }
  const auto path = StorageFolder(kernel_state_) / storage.file.path;
  const auto info = xe::filesystem::GetInfo(path);
  if (SkipsLiveFile(storage.path, path) || !info ||
      info->type != xe::filesystem::FileInfo::Type::kFile) {
    XELOGI("XStorageDownloadToMemory: no {}", storage.path);
    return kStorageFileNotFound;
  }
  if (info->total_size > storage.request.buffer_size) {
    XELOGW("XStorageDownloadToMemory: {} has {} bytes, more than {}",
           storage.path, info->total_size, storage.request.buffer_size);
    return X_E_INSUFFICIENT_BUFFER;
  }
  std::ifstream file(path, std::ios::binary);
  if (!file.read(reinterpret_cast<char*>(
                     memory_->TranslateVirtual(storage.request.buffer_address)),
                 std::streamsize(info->total_size))) {
    XELOGE("XStorageDownloadToMemory: couldn't read {}", storage.path);
    return X_E_FAIL;
  }
  auto results = memory_->TranslateVirtual(results_ptr);
  xe::store_and_swap<uint32_t>(results, uint32_t(info->total_size));
  xe::store_and_swap<uint64_t>(results + 4, storage.file.owner);
  xe::store_and_swap<uint64_t>(results + 12, info->create_timestamp);
  XELOGI("XStorageDownloadToMemory: {}, {} bytes", storage.path,
         info->total_size);
  return X_E_SUCCESS;
}

std::optional<X_HRESULT> XLiveBaseApp::StartStorageDownload(
    uint32_t task_ptr, uint32_t overlapped_ptr) {
  StorageTask storage;
  if (!CanDownload(kernel_state_) ||
      ReadStorageTask(kernel_state_, task_ptr, true, storage)) {
    return std::nullopt;
  }
  const auto title = xam::ParseTitlePath(storage.path);
  const auto* live =
      title ? LiveIndex().Find(title->title_id, title->name) : nullptr;
  auto path = StorageFolder(kernel_state_) / storage.file.path;
  if (!live || SkipsLiveFiles(kernel_state_, title->title_id) ||
      !xam::NeedsDownload(*live, path)) {
    return std::nullopt;
  }
  auto finish = [this, task_ptr] {
    const X_HRESULT result = XStorageDownloadToMemory(task_ptr);
    memory_->SystemHeapFree(task_ptr);
    return result;
  };
  auto start = [&](std::function<void()> done) {
    return kernel_state_->GetKernelModule<XamModule>("xam.xex")
        ->storage_downloads()
        .Start(kernel_state_->emulator()->downloader(),
               LiveIndex().Url(title->title_id, *live), *live, std::move(path),
               std::move(done));
  };
  if (overlapped_ptr) {
    kernel_state_->PendOverlapped(overlapped_ptr);
    const X_HANDLE thread = XThread::GetCurrentThreadHandle();
    if (!start([this, finish, overlapped_ptr, thread] {
          const auto completion = CompleteRequest(finish());
          kernel_state_->CompleteOverlappedEx(overlapped_ptr, completion.result,
                                              completion.extended_error,
                                              completion.length, thread);
        })) {
      return std::nullopt;
    }
    return X_ERROR_IO_PENDING;
  }
  auto done = object_ref<XEvent>(new XEvent(kernel_state_, true));
  done->Initialize(true, false);
  auto result = std::make_shared<X_HRESULT>(X_E_FAIL);
  if (!start([finish, done, result] {
        *result = finish();
        done->Set(0, false);
      })) {
    return std::nullopt;
  }
  // The results may be in this thread's stack.
  done->Wait(0, 0, 0, nullptr, false);
  return *result;
}

X_HRESULT XLiveBaseApp::XStorageEnumerate(uint32_t task_ptr) {
  auto task = memory_->TranslateVirtual(task_ptr);
  const uint32_t request_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset);
  const uint32_t request_size =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset + 4);
  const uint32_t results_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset);
  const uint32_t results_size =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset + 4);
  if (!request_ptr || !results_ptr) {
    return X_E_INVALIDARG;
  }
  const auto request = xam::ParseListRequest(
      {memory_->TranslateVirtual<const uint8_t*>(request_ptr), request_size});
  if (!request) {
    return X_E_INVALIDARG;
  }
  const std::string path = xe::to_utf8_lossy(request->path);
  // Users' own files aren't listed.
  const auto title = xam::ParseTitlePath(path);
  std::vector<xam::TitleFile> files;
  if (title && LiveConnected(kernel_state_)) {
    const uint32_t title_id = title->title_id;
    std::vector<xam::TitleFile> live;
    if (CanDownload(kernel_state_)) {
      const auto listed = LiveIndex().List(title_id);
      live.assign(listed.begin(), listed.end());
    }
    auto kept = KeptTitleFiles(kernel_state_, title_id);
    xe::filesystem::WildcardEngine pattern;
    pattern.SetRule(title->name);
    const auto unlisted = [&pattern](const xam::TitleFile& file) {
      return !pattern.Match(file.name);
    };
    std::erase_if(live, unlisted);
    std::erase_if(kept, unlisted);
    if (SkipsLiveFiles(kernel_state_, title_id)) {
      const auto folder =
          StorageFolder(kernel_state_) / xam::TitleFolder(title_id);
      const size_t erased =
          std::erase_if(kept, [&](const xam::TitleFile& file) {
            const auto* same = LiveIndex().Find(title_id, file.name);
            return same &&
                   xam::HasLiveContents(*same, folder / xe::to_path(file.name));
          });
      const bool replaced =
          std::ranges::all_of(live, [&kept](const xam::TitleFile& file) {
            return std::ranges::any_of(kept, [&](const xam::TitleFile& other) {
              return xe::utf8::equal_case(file.name, other.name);
            });
          });
      live.clear();
      if (erased || !replaced) {
        ReportNewerLiveFiles(title_id);
      }
    }
    files = xam::MergeTitleFiles(live, kept);
  }
  XELOGI("XStorageEnumerate: {}, {} files", path, files.size());
  return xam::WriteTitleFiles(
             {memory_->TranslateVirtual(results_ptr), results_size},
             results_ptr, title ? title->title_id : 0, files, request->start,
             request->limit)
             ? X_E_SUCCESS
             : X_E_INSUFFICIENT_BUFFER;
}

X_HRESULT XLiveBaseApp::XStorageUploadFromMemory(uint32_t task_ptr) {
  StorageTask storage;
  if (const X_HRESULT error =
          ReadStorageTask(kernel_state_, task_ptr, true, storage)) {
    return error;
  }
  if (!xam::SaveStoredFile(StorageFolder(kernel_state_) / storage.file.path,
                           {memory_->TranslateVirtual<const uint8_t*>(
                                storage.request.buffer_address),
                            storage.request.buffer_size})) {
    XELOGE("XStorageUploadFromMemory: couldn't keep {}", storage.path);
    return X_E_FAIL;
  }
  XELOGI("XStorageUploadFromMemory: {}, {} bytes", storage.path,
         storage.request.buffer_size);
  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XStorageDelete(uint32_t task_ptr) {
  StorageTask storage;
  if (const X_HRESULT error =
          ReadStorageTask(kernel_state_, task_ptr, false, storage)) {
    return error;
  }
  const auto path = StorageFolder(kernel_state_) / storage.file.path;
  const auto info = xe::filesystem::GetInfo(path);
  if (!info || info->type != xe::filesystem::FileInfo::Type::kFile) {
    XELOGI("XStorageDelete: no {}", storage.path);
    return kStorageFileNotFound;
  }
  std::error_code ec;
  if (!std::filesystem::remove(path, ec)) {
    XELOGE("XStorageDelete: couldn't delete {}", storage.path);
    return X_E_FAIL;
  }
  XELOGI("XStorageDelete: {}", storage.path);
  return X_E_SUCCESS;
}

// Searches for title servers return the servers in network_title_servers. Other
// searches return nothing.
X_HRESULT XLiveBaseApp::XOnlineQuerySearch(uint32_t task_ptr) {
  if (!LiveConnected(kernel_state_)) {
    return 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
  }
  auto task = memory_->TranslateVirtual(task_ptr);
  const uint32_t request_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset);
  const uint32_t request_size =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset + 4);
  const uint32_t results_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset);
  const uint32_t results_size =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset + 4);
  if (!request_ptr || !results_ptr) {
    return X_E_INVALIDARG;
  }
  const auto search = net::title_servers::ParseQuerySearch(
      {memory_->TranslateVirtual<const uint8_t*>(request_ptr), request_size});
  if (!search) {
    return X_E_INVALIDARG;
  }
  std::vector<uint32_t> servers;
  for (const ListedTitleServer& server : ListTitleServers(kernel_state_)) {
    servers.push_back(server.address);
  }
  if (!net::title_servers::WriteQueryResults(
          *search, servers, results_ptr,
          {memory_->TranslateVirtual(results_ptr), results_size})) {
    return X_E_INSUFFICIENT_BUFFER;
  }
  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XInviteSend(uint32_t task_ptr) {
  auto task = memory_->TranslateVirtual(task_ptr);
  const uint32_t request_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset);
  const uint32_t request_size =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset + 4);
  if (!request_ptr) {
    return X_E_INVALIDARG;
  }
  // The user, the invitees' XUIDs, the text and a message handle.
  auto request = memory_->TranslateVirtual(request_ptr);
  size_t offset = 0;
  auto fits = [&](size_t size) { return offset + size <= request_size; };
  if (!fits(8)) {
    return X_E_INVALIDARG;
  }
  const uint32_t user_index = xe::load_and_swap<uint32_t>(request);
  const uint32_t count = xe::load_and_swap<uint32_t>(request + 4);
  offset = 8;
  if (count > kFriendsLimit || !fits(count * 8 + 4)) {
    return X_E_INVALIDARG;
  }
  std::vector<uint64_t> xuids(count);
  for (uint64_t& xuid : xuids) {
    xuid = xe::load_and_swap<uint64_t>(request + offset);
    offset += 8;
  }
  const uint32_t length = xe::load_and_swap<uint32_t>(request + offset);
  offset += 4;
  if (!fits(length * 2)) {
    return X_E_INVALIDARG;
  }
  std::u16string text(length, u'\0');
  for (char16_t& unit : text) {
    unit = char16_t(xe::load_and_swap<uint16_t>(request + offset));
    offset += 2;
  }
  text.resize(std::min(text.find(u'\0'), text.size()));
  SendInvites(kernel_state_, user_index, xuids, text);
  return X_E_SUCCESS;
}

// Live finds users among everyone it knows, which here is this console's
// users, everyone heard from others and the hosts of the Live sessions a
// search finds.
X_HRESULT XLiveBaseApp::XUserFindUsers(uint32_t task_ptr,
                                       uint32_t overlapped_ptr) {
  auto task = memory_->TranslateVirtual(task_ptr);
  const uint32_t request_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset);
  const uint32_t request_size =
      xe::load_and_swap<uint32_t>(task + kTaskRequestOffset + 4);
  const uint32_t results_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset);
  const uint32_t results_size =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset + 4);
  // The presence message header, the issuer's XUID and how many users follow.
  // The request is little-endian, the results native.
  constexpr uint32_t kUsersOffset = 0x2C;
  auto users = std::make_shared<std::vector<FindUser>>();
  X_HRESULT error = X_E_SUCCESS;
  if (!request_ptr || request_size < kUsersOffset || !results_ptr) {
    error = X_E_INVALIDARG;
  } else {
    const uint8_t* request = memory_->TranslateVirtual(request_ptr);
    const uint32_t count = xe::load<uint32_t>(request + kUsersOffset - 4);
    if (count > kFindUsersLimit ||
        request_size < kUsersOffset + count * kFindUserInfoSize) {
      error = X_E_INVALIDARG;
    } else if (results_size < 8 + count * kFindUserInfoSize) {
      error = X_E_INSUFFICIENT_BUFFER;
    } else if (!LiveConnected(kernel_state_)) {
      // Live isn't connected.
      error = 0x80150005;
    } else {
      for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* info = request + kUsersOffset + i * kFindUserInfoSize;
        const auto* gamertag = reinterpret_cast<const char*>(info + 8);
        users->push_back(
            {xe::load<uint64_t>(info),
             std::string(gamertag, strnlen(gamertag, kGamertagSize))});
      }
      ResolveUsers(*users, LocalUsers(kernel_state_));
    }
  }
  auto finish = [memory = memory_, task_ptr, results_ptr, users,
                 error](std::span<const std::vector<uint8_t>> descriptions) {
    if (!error) {
      ResolveUsers(*users, SessionHosts(descriptions));
      for (const auto& user : *users) {
        XELOGD("XUserFindUsers: {} {:016X}{}", user.gamertag, user.xuid,
               user.found ? "" : " not found");
      }
      WriteFoundUsers(memory, results_ptr, *users);
    } else {
      XELOGD("XUserFindUsers failed with {:08X}", error);
    }
    memory->SystemHeapFree(task_ptr);
    return error;
  };

  std::shared_ptr<net::LiveDirectory> directory;
  if (!error && !std::ranges::all_of(*users, &FindUser::found)) {
    directory = GetLiveDirectory(kernel_state_);
  }
  if (!directory) {
    const X_HRESULT result = finish({});
    if (!overlapped_ptr) {
      return result;
    }
    const auto completion = CompleteRequest(result);
    kernel_state_->CompleteOverlappedImmediateEx(
        overlapped_ptr, completion.result, completion.extended_error,
        completion.length);
    return X_ERROR_IO_PENDING;
  }
  if (overlapped_ptr) {
    kernel_state_->PendOverlapped(overlapped_ptr);
    const X_HANDLE thread = XThread::GetCurrentThreadHandle();
    directory->Search([this, finish, overlapped_ptr,
                       thread](std::vector<std::vector<uint8_t>> descriptions) {
      const auto completion = CompleteRequest(finish(descriptions));
      kernel_state_->CompleteOverlappedEx(overlapped_ptr, completion.result,
                                          completion.extended_error,
                                          completion.length, thread);
    });
    return X_ERROR_IO_PENDING;
  }
  auto done = std::make_shared<std::promise<X_HRESULT>>();
  auto result = done->get_future();
  directory->Search(
      [finish, done](std::vector<std::vector<uint8_t>> descriptions) {
        done->set_value(finish(descriptions));
      });
  // A directory going away while this waits drops the search.
  directory.reset();
  kernel_state_->RunBlockingIo([&result] { result.wait(); },
                               GuestScheduler::BlockingCallClass::kConcurrent);
  try {
    return result.get();
  } catch (const std::future_error&) {
    memory_->SystemHeapFree(task_ptr);
    return X_E_FAIL;
  }
}

X_HRESULT XLiveBaseApp::XInviteGetAcceptedInfo(uint32_t args_ptr) {
  const uint32_t info_ptr = Argument(args_ptr, 1);
  if (!Argument(args_ptr, 0) || !info_ptr) {
    return X_E_INVALIDARG;
  }
  const uint32_t user_index = ArgumentValue(args_ptr, 0);
  if (!LiveXuid(kernel_state_, user_index)) {
    return X_E_INVALIDARG;
  }
  auto out = memory_->TranslateVirtual(info_ptr);
  std::memset(out, 0, std::tuple_size_v<InviteInfo>);
  const auto info = TakeAcceptedInvite(kernel_state_, user_index);
  if (!info) {
    return kNoAcceptedInvite;
  }
  std::memcpy(out, info->data(), info->size());
  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XFriendsCreateEnumerator(uint32_t args_ptr) {
  const uint32_t buffer_size_ptr = Argument(args_ptr, 3);
  const uint32_t handle_ptr = Argument(args_ptr, 4);
  if (!Argument(args_ptr, 0) || !Argument(args_ptr, 1) ||
      !Argument(args_ptr, 2) || !buffer_size_ptr || !handle_ptr) {
    return X_E_INVALIDARG;
  }
  // Some titles use the handle even when this fails.
  xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(handle_ptr), 0);
  const uint32_t user_index = ArgumentValue(args_ptr, 0);
  const uint32_t starting_index = ArgumentValue(args_ptr, 1);
  const uint32_t amount = ArgumentValue(args_ptr, 2);
  if (starting_index >= kFriendsLimit || amount > kFriendsLimit ||
      !LiveXuid(kernel_state_, user_index)) {
    return X_E_INVALIDARG;
  }

  // Everyone on the LAN.
  auto e = make_object<XStaticUntypedEnumerator>(kernel_state_, amount,
                                                 kOnlineFriendSize);
  auto result = e->Initialize(user_index, app_id(), 0x58021, 0x58022, 0);
  if (XFAILED(result)) {
    return result;
  }
  const auto friends = kernel_state_->emulator()->live_friends()->List(
      kernel_state_->title_id());
  for (size_t i = starting_index; i < friends.size(); ++i) {
    WriteOnlineFriend(friends[i],
                      std::span(e->AppendItem(), kOnlineFriendSize));
  }

  xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(buffer_size_ptr),
                               amount * kOnlineFriendSize);
  xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(handle_ptr),
                               e->handle());
  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XPresenceInitialize(uint32_t args_ptr) {
  if (!Argument(args_ptr, 0)) {
    return X_E_INVALIDARG;
  }
  const uint32_t limit = ArgumentValue(args_ptr, 0);
  if (!limit) {
    return X_E_INVALIDARG;
  }
  if (limit > kPresenceSubscriptionLimit) {
    return kPresenceTooManySubscriptions;
  }
  std::lock_guard lock(presence_mutex_);
  if (presence_limit_) {
    return X_E_FAIL;
  }
  presence_limit_ = limit;
  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XPresenceSubscribe(uint32_t args_ptr, bool subscribe,
                                           bool from_title) {
  const uint32_t peers_ptr = Argument(args_ptr, 2);
  if (!Argument(args_ptr, 0) || !Argument(args_ptr, 1)) {
    return X_E_INVALIDARG;
  }
  const uint32_t user_index = ArgumentValue(args_ptr, 0);
  const uint32_t count = ArgumentValue(args_ptr, 1);
  if (count && !peers_ptr) {
    return X_E_INVALIDARG;
  }
  const uint64_t xuid = LiveXuid(kernel_state_, user_index);
  if (!xuid) {
    return X_E_NO_SUCH_USER;
  }
  std::vector<uint64_t> peers;
  for (uint32_t i = 0; i < count; ++i) {
    const uint64_t peer = xe::load_and_swap<uint64_t>(
        memory_->TranslateVirtual(peers_ptr + i * 8));
    if (peer == xuid && subscribe) {
      return kPresenceSelf;
    }
    if (OnlineXuid(peer)) {
      peers.push_back(peer);
    }
  }
  std::lock_guard lock(presence_mutex_);
  if (from_title && !presence_limit_) {
    return kPresenceUninitialized;
  }
  if (!subscribe) {
    for (uint64_t peer : peers) {
      subscriptions_.erase({user_index, peer});
    }
    return X_E_SUCCESS;
  }
  auto subscriptions = subscriptions_;
  for (uint64_t peer : peers) {
    subscriptions.insert({user_index, peer});
  }
  if (subscriptions.size() > presence_limit_.value_or(0)) {
    return kPresenceTooManySubscriptions;
  }
  subscriptions_ = std::move(subscriptions);
  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XPresenceCreateEnumerator(uint32_t args_ptr) {
  const uint32_t peers_ptr = Argument(args_ptr, 2);
  const uint32_t buffer_size_ptr = Argument(args_ptr, 5);
  const uint32_t handle_ptr = Argument(args_ptr, 6);
  if (!Argument(args_ptr, 0) || !Argument(args_ptr, 1) ||
      !Argument(args_ptr, 3) || !Argument(args_ptr, 4) || !buffer_size_ptr ||
      !handle_ptr) {
    return X_E_INVALIDARG;
  }
  xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(handle_ptr), 0);
  const uint32_t user_index = ArgumentValue(args_ptr, 0);
  const uint32_t count = ArgumentValue(args_ptr, 1);
  const uint32_t starting_index = ArgumentValue(args_ptr, 3);
  const uint32_t amount = ArgumentValue(args_ptr, 4);
  if (!count || count > kFriendsLimit || !peers_ptr || starting_index > count ||
      amount > kFriendsLimit) {
    return X_E_INVALIDARG;
  }
  if (!LiveXuid(kernel_state_, user_index)) {
    return X_E_NO_SUCH_USER;
  }

  auto e = make_object<XStaticUntypedEnumerator>(kernel_state_, amount,
                                                 kOnlinePresenceSize);
  auto result = e->Initialize(user_index, app_id(), 0x5801A, 0x5801B, 0);
  if (XFAILED(result)) {
    return result;
  }
  // Known for friends and whoever shares an internet session.
  const auto* friends = kernel_state_->emulator()->live_friends();
  for (uint32_t i = starting_index; i < count; ++i) {
    LiveFriend entry;
    entry.xuid = xe::load_and_swap<uint64_t>(
        memory_->TranslateVirtual(peers_ptr + i * 8));
    if (auto found = friends->Find(entry.xuid)) {
      entry = std::move(*found);
    }
    WriteOnlinePresence(entry, std::span(e->AppendItem(), kOnlinePresenceSize));
  }

  xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(buffer_size_ptr),
                               amount * kOnlinePresenceSize);
  xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(handle_ptr),
                               e->handle());
  return X_E_SUCCESS;
}

}  // namespace apps
}  // namespace xam
}  // namespace kernel
}  // namespace xe
