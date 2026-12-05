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
#include <string>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/emulator.h"
#include "xenia/kernel/xam/live_friends.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/xam_live.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xenumerator.h"

#include <asio.hpp>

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
constexpr uint32_t kStorageEnumerateRequest = 0x0E14;
// Titles of different XDKs send XInviteSend as either.
constexpr uint32_t kInviteSendRequest = 0x0587;
constexpr uint32_t kInviteSendRequestOld = 0x0583;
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
      // Occurs if title calls XOnlineGetServiceInfo, expects dwServiceId
      // and pServiceInfo. pServiceInfo should contain pointer to
      // XONLINE_SERVICE_INFO structure.
      XELOGD("XLiveBaseOnlineGetServiceInfo({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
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
      // Fixes Xbox Live error for 513107D9
      // Required for 534507D4
      XELOGD("XLiveBaseUnk58035({:08X}, {:08X}) unimplemented", buffer_ptr,
             buffer_length);
      return X_E_SUCCESS;
    }
    case 0x00050036: {
      XELOGD("XOnlineQuerySearch({:08X}, {:08X}) unimplemented", buffer_ptr,
             buffer_length);
      return X_E_SUCCESS;
    }
    case 0x00050009: {
      // XStorageDownloadToMemory. There is no storage server so no file is
      // ever found. Success would leave the title's buffer unfilled and
      // 434D083D parses that as its server setup file.
      XELOGD("XStorageDownloadToMemory({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return 0x8015C004;  // X_ONLINE_E_STORAGE_FILE_NOT_FOUND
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
      case kStorageEnumerateRequest:
        XELOGD("XStorageEnumerate({:08X})", task_ptr);
        return XStorageEnumerate(task_ptr);
      case kInviteSendRequest:
      case kInviteSendRequestOld:
        XELOGD("XInviteSend({:08X})", task_ptr);
        return XInviteSend(task_ptr);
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
  // The title ID, flags, the locale's size, then how many strings follow.
  if (!request_ptr || request_size < 12 || !results_ptr) {
    return X_E_INVALIDARG;
  }
  const uint16_t count =
      xe::load_and_swap<uint16_t>(memory_->TranslateVirtual(request_ptr + 10));
  // STRING_VERIFY_RESPONSE, then a result for each string.
  if (results_size < 8 + count * 4u) {
    return X_E_INSUFFICIENT_BUFFER;
  }
  auto results = memory_->TranslateVirtual(results_ptr);
  std::memset(results, 0, 8 + count * 4u);
  xe::store_and_swap<uint16_t>(results, count);
  xe::store_and_swap<uint32_t>(results + 4, results_ptr + 8);
  return X_E_SUCCESS;
}

X_HRESULT XLiveBaseApp::XStorageEnumerate(uint32_t task_ptr) {
  auto task = memory_->TranslateVirtual(task_ptr);
  const uint32_t results_ptr =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset);
  const uint32_t results_size =
      xe::load_and_swap<uint32_t>(task + kTaskResultsOffset + 4);
  if (!results_ptr) {
    return X_E_INVALIDARG;
  }
  // XSTORAGE_ENUMERATE_RESULTS: the total, how many are returned and where.
  // There is no storage server so nothing is ever stored.
  if (results_size < 12) {
    return X_E_INSUFFICIENT_BUFFER;
  }
  auto results = memory_->TranslateVirtual(results_ptr);
  std::memset(results, 0, 12);
  xe::store_and_swap<uint32_t>(results + 8, results_ptr + 12);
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
  // Everyone on the LAN is a friend, so their presence is known.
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
