/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/apps/xgi_app.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "xenia/emulator.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/util/game_info_database.h"
#include "xenia/kernel/util/wait_for_result.h"
#include "xenia/kernel/xam/leaderboards.h"
#include "xenia/kernel/xam/live_sessions.h"
#include "xenia/kernel/xam/user_property.h"
#include "xenia/kernel/xam/user_settings.h"
#include "xenia/kernel/xam/xam_live.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xam/xam_xnet.h"
#include "xenia/kernel/xam/xdbf/spa_info.h"
#include "xenia/kernel/xconfig.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/kernel/xsession.h"
#include "xenia/kernel/xthread.h"
#include "xenia/net/leaderboard_store.h"
#include "xenia/net/live_directory.h"

#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/string_util.h"

namespace xe {
namespace kernel {
namespace xam {
namespace apps {
/*
 * Most of the structs below were found in the Source SDK, provided as stubs.
 * Specifically, they can be found in the Source 2007 SDK and the Alien Swarm
 * Source SDK. Both are available on Steam for free. A GitHub mirror of the
 * Alien Swarm SDK can be found here:
 * https://github.com/NicolasDe/AlienSwarm/blob/master/src/common/xbox/xboxstubs.h
 */

struct X_USER_ACHIEVEMENT {
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> achievement_id;
};
static_assert_size(X_USER_ACHIEVEMENT, 0x8);

struct XGI_WRITEACHIEVEMENT {
  xe::be<uint32_t> num_achievements;
  xe::be<uint32_t> achievements_ptr;  // X_USER_ACHIEVEMENT*
};
static_assert_size(XGI_WRITEACHIEVEMENT, 0x8);

struct X_USER_AVATAR_ASSET {
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> award_id;
};
static_assert_size(X_USER_AVATAR_ASSET, 0x8);

struct XGI_AWARD_AVATAR_ASSETS {
  xe::be<uint32_t> num_assets;
  xe::be<uint32_t> assets_ptr;  // X_USER_AVATAR_ASSET*
};
static_assert_size(XGI_AWARD_AVATAR_ASSETS, 0x8);

struct XGI_XUSER_GET_PROPERTY {
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> unused;
  xe::be<uint64_t> xuid;  // If xuid is 0 then user_index is used.
  xe::be<uint32_t>
      property_size_ptr;  // Normally filled with sizeof(XUSER_PROPERTY), with
                          // exception of binary and wstring type.
  xe::be<uint32_t> context_address;
  xe::be<uint32_t> property_address;
};
static_assert_size(XGI_XUSER_GET_PROPERTY, 0x20);

struct XGI_XUSER_SET_CONTEXT {
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> unused;
  xe::be<uint64_t> xuid;
  XUSER_CONTEXT context;
};
static_assert_size(XGI_XUSER_SET_CONTEXT, 0x18);

struct XGI_XUSER_SET_PROPERTY {
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> unused;
  xe::be<uint64_t> xuid;
  xe::be<uint32_t> property_id;
  xe::be<uint32_t> data_size;
  xe::be<uint32_t> data_address;
};
static_assert_size(XGI_XUSER_SET_PROPERTY, 0x20);

struct XUSER_STATS_VIEW {
  xe::be<uint32_t> ViewId;
  xe::be<uint32_t> TotalViewRows;
  xe::be<uint32_t> NumRows;
  xe::be<uint32_t> pRows;
};

struct XUSER_STATS_COLUMN {
  xe::be<uint16_t> ColumnId;
  X_USER_DATA Value;
};

struct XUSER_STATS_RESET {
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> view_id;
};

struct XUSER_ANID {
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> cchAnIdBuffer;
  xe::be<uint32_t> pszAnIdBuffer;
  xe::be<uint32_t> value_const;  // 1
};

// The 17559 dashboard reads the game in the drive from the SPA in its
// executable.
struct XGI_TITLE_INFO_FROM_SPA {
  xe::be<uint32_t> spa_address;
  xe::be<uint32_t> spa_size;
  xe::be<uint32_t> name_length;  // In characters.
  xe::be<uint32_t> name_address;
  // The icon buffer's size going in and the icon's coming out.
  xe::be<uint32_t> icon_size_address;
  xe::be<uint32_t> icon_address;
};
static_assert_size(XGI_TITLE_INFO_FROM_SPA, 0x18);

// XamUserReadUserPreference and XamUserWriteUserPreference send this, with
// the value's address for a read and the value for a write.
struct XGI_USER_PREFERENCE {
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> preference;
  xe::be<uint32_t> value;
};
static_assert_size(XGI_USER_PREFERENCE, 0xC);

// X_CONTEXT_PRESENCE.
constexpr uint32_t kContextPresence = 0x8001;

// The index |user| is signed in at.
static uint32_t UserIndex(KernelState* kernel_state, const UserProfile* user) {
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    if (kernel_state->xam_state()->GetUserProfile(i) == user) {
      return i;
    }
  }
  return XUserIndexNone;
}

// The console keeps user preferences as bits of one of the dashboard's
// profile settings, read and written by mask. Masks 6 and 0x18 have a bit of
// their own that a write sets, and a read of one never written returns 1.
constexpr uint32_t kUserPreferencesSettingId = 0x10040053;

static bool IsUserPreference(uint32_t preference) {
  switch (preference) {
    case 0x1:
    case 0x6:
    case 0x18:
    case 0x20:
    case 0x40:
    case 0x80:
    case 0x100:
    case 0x200:
      return true;
  }
  return false;
}

static uint32_t UserPreferenceWrittenBit(uint32_t preference) {
  switch (preference) {
    case 0x6:
      return 0x4;
    case 0x18:
      return 0x10;
  }
  return 0;
}

static X_HRESULT ReadUserPreferences(KernelState* kernel_state,
                                     uint32_t user_index, uint32_t& bits) {
  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }
  const auto user = kernel_state->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_E_NO_SUCH_USER;
  }
  bits = 0;
  if (const auto setting =
          kernel_state->xam_state()->user_tracker()->GetSetting(
              user, kDashboardID, kUserPreferencesSettingId)) {
    bits = static_cast<uint32_t>(std::get<int32_t>(setting->get_host_data()));
  }
  return X_E_SUCCESS;
}

X_HRESULT XgiApp::ReadUserPreference(uint32_t user_index, uint32_t preference,
                                     uint32_t& value) {
  if (!IsUserPreference(preference)) {
    return X_E_INVALIDARG;
  }
  uint32_t bits = 0;
  if (const X_HRESULT result =
          ReadUserPreferences(kernel_state_, user_index, bits);
      XFAILED(result)) {
    return result;
  }
  value = bits & preference;
  const uint32_t written_bit = UserPreferenceWrittenBit(preference);
  if (!written_bit) {
    return X_E_SUCCESS;
  }
  if (!(value & written_bit)) {
    return 1;
  }
  value &= ~written_bit;
  return X_E_SUCCESS;
}

X_HRESULT XgiApp::WriteUserPreference(uint32_t user_index, uint32_t preference,
                                      uint32_t value) {
  const uint32_t written_bit = UserPreferenceWrittenBit(preference);
  if (user_index >= XUserMaxUserCount || !IsUserPreference(preference) ||
      (value | preference) != preference || (value & written_bit)) {
    return X_E_INVALIDARG;
  }
  uint32_t bits = 0;
  if (const X_HRESULT result =
          ReadUserPreferences(kernel_state_, user_index, bits);
      XFAILED(result)) {
    return result;
  }
  bits = (bits & ~preference) | value | written_bit;
  const auto user = kernel_state_->xam_state()->GetUserProfile(user_index);
  const UserSetting setting(
      static_cast<UserSettingId>(kUserPreferencesSettingId),
      static_cast<int32_t>(bits));
  kernel_state_->xam_state()->user_tracker()->UpsertSetting(
      user->xuid(), kDashboardID, &setting);
  kernel_state_->BroadcastNotification(
      kXNotificationSystemProfileSettingChanged, 1u << user_index);
  return X_E_SUCCESS;
}

XgiApp::XgiApp(KernelState* kernel_state) : App(kernel_state, 0xFB) {}

std::optional<X_HRESULT> XgiApp::StartRequest(uint32_t message,
                                              uint32_t buffer_ptr,
                                              uint32_t buffer_length,
                                              uint32_t overlapped_ptr) {
  switch (message) {
    case 0x000B0016:
    case 0x000B001B:
    case 0x000B001C:
      return SearchSessions(message, buffer_ptr, overlapped_ptr);
    case 0x000B0021:
      return ReadStats(buffer_ptr, overlapped_ptr);
  }
  return std::nullopt;
}

// Attributes as id=value, strings and blobs by their size.
static std::string DescribeAttributes(
    std::span<const SessionAttribute> attributes) {
  std::string text;
  for (const auto& attribute : attributes) {
    text += attribute.data.empty()
                ? fmt::format(" {:08X}={:X}", attribute.id, attribute.value)
                : fmt::format(" {:08X}=[{} bytes]", attribute.id,
                              attribute.data.size());
  }
  return text;
}

// A session a search found: its XNKID, the MAC of its host's XNADDR, its open
// and filled public and private slots, and its attributes.
static std::string DescribeFound(const SessionDescription& session) {
  std::string text;
  for (size_t i = 0; i < 8; ++i) {
    text += fmt::format("{:02x}", session.info[i]);
  }
  text += fmt::format(
      " at {:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}, open {}+{}, filled {}+{}",
      session.info[0x12], session.info[0x13], session.info[0x14],
      session.info[0x15], session.info[0x16], session.info[0x17],
      session.open_public_slots, session.open_private_slots,
      session.filled_public_slots, session.filled_private_slots);
  return text + DescribeAttributes(session.attributes);
}

X_HRESULT XgiApp::SearchSessions(uint32_t message, uint32_t buffer_ptr,
                                 uint32_t overlapped_ptr) {
  constexpr uint32_t kSearchById = 0x000B001B;
  constexpr uint32_t kSearchEx = 0x000B001C;
  struct Search {
    // None looks for the session |id|.
    std::optional<util::MatchmakingQuery> query;
    net::KeyId id{};
    // The title's words for what the query filters by.
    std::map<uint32_t, std::string> names;
    std::vector<SessionAttribute> parameters;
    uint32_t users = 0;
    uint32_t max_results = 0;
    uint32_t results_size = 0;
    uint32_t results_ptr = 0;
  };
  auto search = std::make_shared<Search>();
  auto* xam = kernel_state_->xam_state();
  const uint8_t* buffer = memory_->TranslateVirtual(buffer_ptr);
  uint32_t user_index;
  if (message == kSearchById) {
    user_index = xe::load_and_swap<uint32_t>(buffer);
    std::memcpy(search->id.data(), buffer + 4, search->id.size());
    search->results_size = xe::load_and_swap<uint32_t>(buffer + 0xC);
    search->results_ptr = xe::load_and_swap<uint32_t>(buffer + 0x10);
    search->max_results = 1;
    XELOGD("XSessionSearchByID({}, {:016X})", user_index,
           xe::load_and_swap<uint64_t>(buffer + 4));
  } else {
    const uint32_t procedure = xe::load_and_swap<uint32_t>(buffer);
    user_index = xe::load_and_swap<uint32_t>(buffer + 4);
    search->max_results = xe::load_and_swap<uint32_t>(buffer + 8);
    const uint16_t property_count = xe::load_and_swap<uint16_t>(buffer + 0xC);
    const uint16_t context_count = xe::load_and_swap<uint16_t>(buffer + 0xE);
    const auto* properties = memory_->TranslateVirtual<const XUSER_PROPERTY*>(
        xe::load_and_swap<uint32_t>(buffer + 0x10));
    const auto* contexts = memory_->TranslateVirtual<const XUSER_CONTEXT*>(
        xe::load_and_swap<uint32_t>(buffer + 0x14));
    search->results_size = xe::load_and_swap<uint32_t>(buffer + 0x18);
    search->results_ptr = xe::load_and_swap<uint32_t>(buffer + 0x1C);
    if (message == kSearchEx) {
      search->users = xe::load_and_swap<uint32_t>(buffer + 0x20);
    } else {
      // Every signed-in user searches along.
      for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
        search->users += xam->GetUserProfile(i) ? 1 : 0;
      }
    }
    XELOGD("XSessionSearch({}, {}, {} results, {} users)", procedure,
           user_index, search->max_results, search->users);
    if (const auto* database =
            kernel_state_->emulator()->game_info_database()) {
      search->query = database->GetMatchmakingQuery(procedure);
      if (search->query) {
        for (const auto& filter : search->query->filters) {
          search->names[filter.attribute] =
              database->GetAttributeName(filter.attribute);
        }
      }
    }
    if (!search->query) {
      XELOGW("XSessionSearch: the title has no matchmaking query {}",
             procedure);
      search->query.emplace();
    }
    // The title's parameters, then what Live tells about the searcher.
    for (uint16_t i = 0; i < property_count; ++i) {
      const auto& property = properties[i];
      SessionAttribute parameter{property.property_id};
      switch (property.data.type) {
        case X_USER_DATA_TYPE::WSTRING:
        case X_USER_DATA_TYPE::BINARY: {
          const auto* data = memory_->TranslateVirtual<const uint8_t*>(
              property.data.data.binary.ptr);
          parameter.data.assign(
              data, data + std::min<uint32_t>(property.data.data.binary.size,
                                              kMaxUserDataSize));
          break;
        }
        case X_USER_DATA_TYPE::INT64:
        case X_USER_DATA_TYPE::DOUBLE:
        case X_USER_DATA_TYPE::DATETIME:
          parameter.value = property.data.data.filetime;
          break;
        default:
          parameter.value = property.data.data.u32;
          break;
      }
      search->parameters.push_back(std::move(parameter));
    }
    for (uint16_t i = 0; i < context_count; ++i) {
      search->parameters.push_back(
          {contexts[i].context_id, contexts[i].value, {}});
    }
    XELOGD("XSessionSearch: parameters{}",
           DescribeAttributes(search->parameters));
    for (auto& attribute : GamerAttributes(kernel_state_, user_index, false)) {
      search->parameters.push_back(std::move(attribute));
    }
  }

  const auto* profile = user_index < XUserMaxUserCount
                            ? xam->GetUserProfile(user_index)
                            : nullptr;
  std::shared_ptr<net::LiveDirectory> directory;
  std::shared_ptr<net::XNet> xnet;
  X_HRESULT error = X_E_SUCCESS;
  if (!search->results_ptr) {
    error = X_E_INVALIDARG;
  } else if (!profile) {
    error = X_E_NOTFOUND;
  } else if (profile->signin_state() !=
             static_cast<uint32_t>(SignInState::SignedInToLive)) {
    error = 0x80155209;  // X_ONLINE_E_SESSION_NOT_LOGGED_ON
  } else {
    directory = GetLiveDirectory(kernel_state_);
    xnet = GetXNet(kernel_state_);
    if (!directory || !xnet || !LiveConnected(kernel_state_)) {
      // Live isn't connected.
      error = 0x80150005;
    }
  }
  if (error) {
    if (!overlapped_ptr) {
      return error;
    }
    const auto completion = CompleteRequest(error);
    kernel_state_->CompleteOverlappedImmediateEx(
        overlapped_ptr, completion.result, completion.extended_error,
        completion.length);
    return X_ERROR_IO_PENDING;
  }

  auto write = [memory = memory_, identity = xnet->online_identity(),
                search](std::vector<std::vector<uint8_t>> descriptions) {
    std::vector<SessionDescription> sessions;
    for (const auto& description : descriptions) {
      if (auto session = ParseSession(description)) {
        sessions.push_back(std::move(*session));
      }
    }
    const size_t described = sessions.size();
    std::vector<SessionDescription> found;
    if (search->query) {
      found = FindSessions(*search->query, sessions, search->parameters,
                           search->users, search->max_results);
      // By the MAC in the host's XNADDR. The title can't join these, so they
      // don't count.
      const auto is_own = [&](const SessionDescription& session) {
        return std::equal(identity.begin() + 10, identity.begin() + 16,
                          session.info.begin() + 0x12);
      };
      std::erase_if(sessions, is_own);
      const auto reasons =
          HeldBack(*search->query, sessions, search->parameters, search->users,
                   [&](uint32_t id) {
                     const std::string& name = search->names[id];
                     return name.empty() ? fmt::format("{:08X}", id) : name;
                   });
      std::string text;
      for (const auto& [reason, count] : reasons) {
        text +=
            fmt::format("{}{} x{}", text.empty() ? "" : ", ", reason, count);
      }
      if (!text.empty() && std::ranges::all_of(found, is_own)) {
        XELOGI("XSessionSearch: the title's search left out every session: {}",
               text);
      } else if (!text.empty()) {
        XELOGD("XSessionSearch: left out {}", text);
      }
    } else {
      for (auto& session : sessions) {
        if (std::equal(search->id.begin(), search->id.end(),
                       session.info.begin())) {
          session.attributes.clear();
          found.push_back(std::move(session));
          break;
        }
      }
    }
    XELOGD("XSessionSearch: {} of {} sessions found", found.size(), described);
    for (const auto& session : found) {
      XELOGD("XSessionSearch: {}", DescribeFound(session));
    }
    // The size counts from the results, which follow the header.
    const std::span<uint8_t> results(
        memory->TranslateVirtual<uint8_t*>(search->results_ptr),
        size_t(search->results_size) + 8);
    return X_HRESULT(WriteSearchResults(found, results, search->results_ptr));
  };
  return RunRequest(
      overlapped_ptr, [directory = std::move(directory), write](Finish finish) {
        directory->Search([write, finish = std::move(finish)](
                              std::vector<std::vector<uint8_t>> descriptions) {
          finish([write, descriptions = std::move(descriptions)] {
            return write(descriptions);
          });
        });
      });
}

namespace {

struct StatsRead {
  std::vector<StatsUser> users;
  // Without rows until they are read.
  std::vector<StatsViewRows> views;
  uint32_t results_size = 0;
  uint32_t results_ptr = 0;
};

StatsRead ParseStatsRead(KernelState* kernel_state, const uint8_t* buffer) {
  Memory* memory = kernel_state->memory();
  const uint32_t user_count = xe::load_and_swap<uint32_t>(buffer + 0x4);
  const uint32_t spec_count = xe::load_and_swap<uint32_t>(buffer + 0xC);
  StatsRead read;
  read.results_size = xe::load_and_swap<uint32_t>(buffer + 0x14);
  read.results_ptr = xe::load_and_swap<uint32_t>(buffer + 0x18);
  const auto* xuids = memory->TranslateVirtual<const xe::be<uint64_t>*>(
      xe::load_and_swap<uint32_t>(buffer + 0x8));
  for (uint32_t i = 0; i < user_count; ++i) {
    StatsUser user{xuids[i]};
    if (const auto* profile =
            kernel_state->xam_state()->GetUserProfileLive(user.xuid)) {
      user.gamertag = profile->name();
    }
    read.users.push_back(std::move(user));
  }
  const std::span specs(memory->TranslateVirtual<const XUSER_STATS_SPEC*>(
                            xe::load_and_swap<uint32_t>(buffer + 0x10)),
                        spec_count);
  for (StatsSpec& spec : ReadStatsSpecs(specs)) {
    read.views.push_back({std::move(spec)});
  }
  return read;
}

X_HRESULT WriteStatsRead(Memory* memory, const StatsRead& read) {
  return WriteStatsResults(
             read.views,
             {memory->TranslateVirtual<uint8_t*>(read.results_ptr),
              read.results_size},
             read.results_ptr)
             ? X_E_SUCCESS
             : X_E_INSUFFICIENT_BUFFER;
}

}  // namespace

std::optional<X_HRESULT> XgiApp::ReadStats(uint32_t buffer_ptr,
                                           uint32_t overlapped_ptr) {
  const uint8_t* buffer = memory_->TranslateVirtual(buffer_ptr);
  auto store = GetReadableLeaderboards(kernel_state_,
                                       xe::load_and_swap<uint32_t>(buffer));
  if (!store) {
    return std::nullopt;
  }
  auto read =
      std::make_shared<StatsRead>(ParseStatsRead(kernel_state_, buffer));
  if (read->views.empty()) {
    return std::nullopt;
  }
  XELOGD("XUserReadStats: {} users on {} views", read->users.size(),
         read->views.size());
  return RunRequest(overlapped_ptr, [this, read,
                                     store = std::move(store)](Finish finish) {
    std::vector<uint32_t> view_ids;
    for (const StatsViewRows& rows : read->views) {
      view_ids.push_back(rows.spec.view_id);
    }
    ReadLeaderboards(
        kernel_state_, *store, view_ids,
        [memory = memory_, read, finish](std::vector<StatsBoard> boards) {
          for (size_t i = 0; i < boards.size(); ++i) {
            StatsViewRows& rows = read->views[i];
            rows = StatsRowsFor(read->users, rows.spec, std::move(boards[i]));
          }
          finish([memory, read] { return WriteStatsRead(memory, *read); });
        });
  });
}

X_HRESULT XgiApp::RunRequest(uint32_t overlapped_ptr,
                             std::function<void(Finish finish)> start) {
  if (overlapped_ptr) {
    start([this, complete = kernel_state_->PendCancelableOverlapped(
                     overlapped_ptr)](std::function<X_HRESULT()> write) {
      complete([this, &write](uint32_t& extended_error, uint32_t& length) {
        const auto completion = CompleteRequest(write());
        extended_error = completion.extended_error;
        length = completion.length;
        return completion.result;
      });
    });
    return X_ERROR_IO_PENDING;
  }
  return util::WaitForResult<X_HRESULT>(
             kernel_state_,
             [start = std::move(start)](std::function<void(X_HRESULT)> finish) {
               start([finish =
                          std::move(finish)](std::function<X_HRESULT()> write) {
                 finish(write());
               });
             })
      .value_or(X_E_FAIL);
}

// http://mb.mirage.org/bugzilla/xliveless/main.c

X_HRESULT XgiApp::DispatchMessageSync(uint32_t message, uint32_t buffer_ptr,
                                      uint32_t buffer_length) {
  // NOTE: buffer_length may be zero or valid.
  auto buffer = memory_->TranslateVirtual(buffer_ptr);
  switch (message) {
    case 0x000B0006: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XGI_XUSER_SET_CONTEXT));
      const XGI_XUSER_SET_CONTEXT* xgi_context =
          reinterpret_cast<const XGI_XUSER_SET_CONTEXT*>(buffer);

      XELOGD("XGIUserSetContext({:08X}, ID: {:08X}, Value: {:08X})",
             xgi_context->user_index.get(),
             xgi_context->context.context_id.get(),
             xgi_context->context.value.get());

      UserProfile* user = nullptr;
      if (xgi_context->xuid != 0) {
        user = kernel_state_->xam_state()->GetUserProfile(xgi_context->xuid);
      } else {
        user =
            kernel_state_->xam_state()->GetUserProfile(xgi_context->user_index);
      }

      if (user) {
        const uint32_t id = xgi_context->context.context_id;
        const uint32_t value = xgi_context->context.value;
        kernel_state_->xam_state()->user_tracker()->UpdateContext(user->xuid(),
                                                                  id, value);
        const uint32_t user_index = UserIndex(kernel_state_, user);
        if (id == kContextPresence) {
          SetPresenceMode(kernel_state_, user_index, value);
        } else {
          UpdateRichPresence(kernel_state_, user_index, id);
        }
        XSession::SettingChanged(kernel_state_, user_index, id);
      }
      return X_E_SUCCESS;
    }
    case 0x000B0007: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XGI_XUSER_SET_PROPERTY));
      const XGI_XUSER_SET_PROPERTY* xgi_property =
          reinterpret_cast<const XGI_XUSER_SET_PROPERTY*>(buffer);

      XELOGD("XGIUserSetPropertyEx({:08X}, {:08X}, {}, {:08X})",
             xgi_property->user_index.get(), xgi_property->property_id.get(),
             xgi_property->data_size.get(), xgi_property->data_address.get());

      UserProfile* user = nullptr;
      if (xgi_property->xuid != 0) {
        user = kernel_state_->xam_state()->GetUserProfile(xgi_property->xuid);
      } else {
        user = kernel_state_->xam_state()->GetUserProfile(
            xgi_property->user_index);
      }

      if (user) {
        Property property(
            xgi_property->property_id,
            Property::get_valid_data_size(xgi_property->property_id,
                                          xgi_property->data_size),
            memory_->TranslateVirtual<uint8_t*>(xgi_property->data_address));

        kernel_state_->xam_state()->user_tracker()->AddProperty(user->xuid(),
                                                                &property);
        const uint32_t user_index = UserIndex(kernel_state_, user);
        UpdateRichPresence(kernel_state_, user_index,
                           xgi_property->property_id);
        XSession::SettingChanged(kernel_state_, user_index,
                                 xgi_property->property_id);
      }
      return X_E_SUCCESS;
    }
    case 0x000B0008: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(X_USER_ACHIEVEMENT));

      const XGI_WRITEACHIEVEMENT* write_achievements =
          reinterpret_cast<const XGI_WRITEACHIEVEMENT*>(buffer);

      const X_USER_ACHIEVEMENT* achievements =
          memory_->TranslateVirtual<X_USER_ACHIEVEMENT*>(
              write_achievements->achievements_ptr);

      XELOGD("XGIUserWriteAchievements({:08X}, {:08X})",
             write_achievements->num_achievements.get(),
             write_achievements->achievements_ptr.get());

      for (uint32_t i = 0; i < write_achievements->num_achievements; i++) {
        const X_USER_ACHIEVEMENT& achievement = achievements[i];

        kernel_state_->achievement_manager()->EarnAchievement(
            achievement.user_index, kernel_state_->title_id(),
            achievement.achievement_id);
      }

      return X_E_SUCCESS;
    }
    case 0x000B0010: {
      XELOGD("XSessionCreate({:08X}, {:08X})", buffer_ptr, buffer_length);
      assert_true(!buffer_length || buffer_length == 28);
      // Sequence:
      // - XamSessionCreateHandle
      // - XamSessionRefObjByHandle
      // - [this]
      // - CloseHandle
      uint32_t session_ptr = xe::load_and_swap<uint32_t>(buffer + 0x0);
      uint32_t flags = xe::load_and_swap<uint32_t>(buffer + 0x4);
      uint32_t num_slots_public = xe::load_and_swap<uint32_t>(buffer + 0x8);
      uint32_t num_slots_private = xe::load_and_swap<uint32_t>(buffer + 0xC);
      uint32_t user_index = xe::load_and_swap<uint32_t>(buffer + 0x10);
      uint32_t session_info_ptr = xe::load_and_swap<uint32_t>(buffer + 0x14);
      uint32_t nonce_ptr = xe::load_and_swap<uint32_t>(buffer + 0x18);

      XELOGD(
          "XGISessionCreateImpl({:08X}, {:08X}, {}, {}, {:08X}, {:08X}, "
          "{:08X})",
          session_ptr, flags, num_slots_public, num_slots_private, user_index,
          session_info_ptr, nonce_ptr);

      // 584107FB expects offline session creation using flags 0 to succeed
      // while offline.
      // 58410889 expects stats session creation failure while offline.
      //
      // Presence, stats and matchmaking need the creating user signed in to
      // Live.
      constexpr uint32_t kLiveFlags = SessionFlags::PRESENCE |
                                      SessionFlags::STATS |
                                      SessionFlags::MATCHMAKING;
      const UserProfile* user =
          kernel_state_->xam_state()->GetUserProfile(user_index);
      const bool live =
          user && user->signin_state() ==
                      static_cast<uint32_t>(SignInState::SignedInToLive);
      if (flags & kLiveFlags && !live) {
        return 0x80155209;  // X_ONLINE_E_SESSION_NOT_LOGGED_ON
      }
      // Arbitrated peer networking needs the multiplayer privilege, which only
      // Live users hold.
      if (flags & SessionFlags::PEER_NETWORK &&
          flags & SessionFlags::ARBITRATION && !live) {
        return 0x80155201;  // X_ONLINE_E_SESSION_INSUFFICIENT_PRIVILEGES
      }

      auto session = XSession::FromGuest(kernel_state_, session_ptr);
      if (!session) {
        return X_E_INVALIDARG;
      }
      return session->Create(flags, user_index, num_slots_public,
                             num_slots_private, session_info_ptr, nonce_ptr);
    }
    case 0x000B0011: {
      XELOGD("XGISessionDelete({:08X}, {:08X})", buffer_ptr, buffer_length);
      auto session = XSession::FromGuest(kernel_state_,
                                         xe::load_and_swap<uint32_t>(buffer));
      if (!session) {
        return X_E_INVALIDARG;
      }
      return session->DeleteSession();
    }
    case 0x000B0012: {
      assert_true(buffer_length == 0x14);
      uint32_t session_ptr = xe::load_and_swap<uint32_t>(buffer + 0x0);
      uint32_t user_count = xe::load_and_swap<uint32_t>(buffer + 0x4);
      uint32_t xuid_array = xe::load_and_swap<uint32_t>(buffer + 0x8);
      uint32_t user_index_array = xe::load_and_swap<uint32_t>(buffer + 0xC);
      uint32_t private_slots_array = xe::load_and_swap<uint32_t>(buffer + 0x10);

      // No user indices means remote users join by XUID.
      XELOGD("XGISessionJoin({:08X}, {}, {:08X}, {:08X}, {:08X})", session_ptr,
             user_count, xuid_array, user_index_array, private_slots_array);
      if (auto session = XSession::FromGuest(kernel_state_, session_ptr)) {
        session->Join(user_count, xuid_array, user_index_array,
                      private_slots_array);
      }
      return X_E_SUCCESS;
    }
    case 0x000B0013: {
      assert_true(buffer_length == 0x14);
      uint32_t session_ptr = xe::load_and_swap<uint32_t>(buffer + 0x0);
      uint32_t count = xe::load_and_swap<uint32_t>(buffer + 0x4);
      uint32_t xuid_array = xe::load_and_swap<uint32_t>(buffer + 0x8);
      uint32_t user_index_array = xe::load_and_swap<uint32_t>(buffer + 0xC);

      // No user indices means remote users leave by XUID.
      XELOGD("XGISessionLeave({:08X}, {}, {:08X}, {:08X})", session_ptr, count,
             xuid_array, user_index_array);
      if (auto session = XSession::FromGuest(kernel_state_, session_ptr)) {
        session->Leave(count, xuid_array, user_index_array);
      }
      return X_E_SUCCESS;
    }
    case 0x000B0014: {
      XELOGD("XSessionStart({:08X})", buffer_ptr);
      if (auto session = XSession::FromGuest(
              kernel_state_, xe::load_and_swap<uint32_t>(buffer))) {
        session->Start();
      }
      return X_STATUS_SUCCESS;
    }
    case 0x000B0015: {
      XELOGD("XSessionEnd({:08X}, {:08X})", buffer_ptr, buffer_length);
      if (auto session = XSession::FromGuest(
              kernel_state_, xe::load_and_swap<uint32_t>(buffer))) {
        session->End();
      }
      return X_STATUS_SUCCESS;
    }
    case 0x000B0018: {
      assert_true(!buffer_length || buffer_length == 0x10);
      uint32_t session_ptr = xe::load_and_swap<uint32_t>(buffer + 0x0);
      uint32_t flags = xe::load_and_swap<uint32_t>(buffer + 0x4);
      uint32_t max_public_slots = xe::load_and_swap<uint32_t>(buffer + 0x8);
      uint32_t max_private_slots = xe::load_and_swap<uint32_t>(buffer + 0xC);
      XELOGD("XSessionModify({:08X}, {:08X}, {}, {})", session_ptr, flags,
             max_public_slots, max_private_slots);
      auto session = XSession::FromGuest(kernel_state_, session_ptr);
      if (!session) {
        return X_E_INVALIDARG;
      }
      return session->Modify(flags, max_public_slots, max_private_slots);
    }
    case 0x000B0019: {
      assert_true(!buffer_length || buffer_length == 8);
      const uint32_t user_index = xe::load_and_swap<uint32_t>(buffer + 0x0);
      const uint32_t info_ptr = xe::load_and_swap<uint32_t>(buffer + 0x4);
      XELOGD("XSessionGetInvitationData({}, {:08X})", user_index, info_ptr);
      return XSession::GetInvitationData(kernel_state_, user_index, info_ptr);
    }
    case 0x000B001A: {
      assert_true(!buffer_length || buffer_length == 0x20);
      const uint32_t session_ptr = xe::load_and_swap<uint32_t>(buffer + 0x0);
      const uint64_t nonce = xe::load_and_swap<uint64_t>(buffer + 0x8);
      XELOGD("XSessionArbitrationRegister({:08X}, {:016X})", session_ptr,
             nonce);
      auto session = XSession::FromGuest(kernel_state_, session_ptr);
      if (!session) {
        return X_E_INVALIDARG;
      }
      return session->RegisterArbitration();
    }
    case 0x000B001E: {
      assert_true(!buffer_length || buffer_length == 0x18);
      const uint32_t session_ptr = xe::load_and_swap<uint32_t>(buffer + 0x0);
      const uint32_t info_ptr = xe::load_and_swap<uint32_t>(buffer + 0x4);
      const uint32_t user_index = xe::load_and_swap<uint32_t>(buffer + 0x8);
      XELOGD("XSessionMigrateHost({:08X}, {}, {:08X})", session_ptr, user_index,
             info_ptr);
      auto session = XSession::FromGuest(kernel_state_, session_ptr);
      if (!session) {
        return X_E_INVALIDARG;
      }
      return session->MigrateHost(user_index, info_ptr);
    }
    case 0x000B0025: {
      assert_true(!buffer_length || buffer_length == 0x18);
      const uint32_t session_ptr = xe::load_and_swap<uint32_t>(buffer + 0x0);
      const uint64_t xuid = xe::load_and_swap<uint64_t>(buffer + 0x8);
      XELOGD("XSessionWriteStats({:08X}, {:016X})", session_ptr, xuid);
      auto session = XSession::FromGuest(kernel_state_, session_ptr);
      if (!session) {
        return X_E_INVALIDARG;
      }
      return session->WriteStats(xuid,
                                 xe::load_and_swap<uint32_t>(buffer + 0x10),
                                 xe::load_and_swap<uint32_t>(buffer + 0x14));
    }
    case 0x000B0026: {
      const uint32_t session_ptr = xe::load_and_swap<uint32_t>(buffer + 0x0);
      XELOGD("XSessionFlushStats({:08X})", session_ptr);
      auto session = XSession::FromGuest(kernel_state_, session_ptr);
      if (!session) {
        return X_E_INVALIDARG;
      }
      return session->FlushStats();
    }
    case 0x000B001D: {
      assert_true(!buffer_length || buffer_length == 0x18);
      uint32_t session_ptr = xe::load_and_swap<uint32_t>(buffer + 0x0);
      uint32_t size_ptr = xe::load_and_swap<uint32_t>(buffer + 0x4);
      uint32_t details_ptr = xe::load_and_swap<uint32_t>(buffer + 0x8);
      XELOGD("XSessionGetDetails({:08X}, {:08X}, {:08X})", session_ptr,
             size_ptr, details_ptr);
      auto session = XSession::FromGuest(kernel_state_, session_ptr);
      if (!session) {
        return X_E_INVALIDARG;
      }
      return session->GetDetails(size_ptr, details_ptr);
    }
    case 0x000B0020: {
      const uint32_t user_index = xe::load_and_swap<uint32_t>(buffer + 0x0);
      const uint32_t view_id = xe::load_and_swap<uint32_t>(buffer + 0x4);
      XELOGD("XUserResetStatsView({:08X}, {:08X})", user_index, view_id);
      const auto* profile =
          user_index < XUserMaxUserCount
              ? kernel_state_->xam_state()->GetUserProfile(user_index)
              : nullptr;
      // XUserResetStatsViewAllUsers names no user.
      if (user_index != 0xFFFFFFFF) {
        if (!profile ||
            profile->signin_state() !=
                static_cast<uint32_t>(SignInState::SignedInToLive)) {
          return X_E_NOTFOUND;
        }
      }
      if (!LiveConnected(kernel_state_)) {
        // Live isn't connected.
        return 0x80150005;
      }
      // Only players can replace their records, so one for all users does
      // nothing.
      const auto store = profile ? GetLeaderboards(kernel_state_) : nullptr;
      if (store && store->Reset(LeaderboardPlayer(*profile), view_id)) {
        XELOGI("Leaderboards: view {:08X} reset for {}", view_id,
               profile->name());
      }
      return X_E_SUCCESS;
    }
    case 0x000B0021: {
      assert_true(!buffer_length || buffer_length == 0x1C);
      if (!LiveConnected(kernel_state_)) {
        // Live isn't connected.
        return 0x80150005;
      }
      // Without leaderboards each user reads back unranked.
      StatsRead read = ParseStatsRead(kernel_state_, buffer);
      XELOGD("XUserReadStats: no leaderboards for {} users on {} views",
             read.users.size(), read.views.size());
      for (StatsViewRows& rows : read.views) {
        rows = StatsRowsFor(read.users, rows.spec, {});
      }
      return WriteStatsRead(memory_, read);
    }
    case 0x000B0036: {
      // Called after opening xbox live arcade and clicking on xbox live v5759
      // to 5787 and called after clicking xbox live in the game library from
      // v6683 to v6717
      // Does not get sent a buffer
      XELOGD("XInvalidateGamerTileCache, unimplemented");
      return X_E_FAIL;
    }
    case 0x000B003C: {
      if (buffer_length != sizeof(XGI_TITLE_INFO_FROM_SPA)) {
        return X_E_INVALIDARG;
      }
      const auto* args = reinterpret_cast<XGI_TITLE_INFO_FROM_SPA*>(buffer);
      if (!args->spa_address || !args->name_address ||
          !args->icon_size_address || !args->icon_address) {
        return X_E_INVALIDARG;
      }
      SpaInfo spa(std::span<uint8_t>(
          memory_->TranslateVirtual<uint8_t*>(args->spa_address),
          args->spa_size));
      spa.Load();
      const XLanguage language = spa.GetExistingLanguage(static_cast<XLanguage>(
          kernel_state_->xconfig()->ReadSetting<uint32_t>(
              XCONFIG_USER_CATEGORY, XCONFIG_USER_LANGUAGE)));
      string_util::copy_and_swap_truncating(
          memory_->TranslateVirtual<char16_t*>(args->name_address),
          xe::to_utf16(spa.title_name(language)), args->name_length);
      const std::span<const uint8_t> icon = spa.title_icon();
      auto* icon_size =
          memory_->TranslateVirtual<xe::be<uint32_t>*>(args->icon_size_address);
      const bool fits = icon.size() <= *icon_size;
      *icon_size = static_cast<uint32_t>(icon.size());
      if (!fits) {
        return X_E_INSUFFICIENT_BUFFER;
      }
      std::memcpy(memory_->TranslateVirtual(args->icon_address), icon.data(),
                  icon.size());
      return X_E_SUCCESS;
    }
    case 0x000B003D: {
      // Used in 5451082A, 5553081E
      // XUserGetCachedANID
      XELOGI("XUserGetANID({:08X}, {:08X}), implemented in netplay", buffer_ptr,
             buffer_length);
      return X_E_FAIL;
    }
    case 0x000B0041: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XGI_XUSER_GET_PROPERTY));
      const XGI_XUSER_GET_PROPERTY* xgi_property =
          reinterpret_cast<const XGI_XUSER_GET_PROPERTY*>(buffer);

      UserProfile* user = nullptr;
      if (xgi_property->xuid != 0) {
        user = kernel_state_->xam_state()->GetUserProfile(xgi_property->xuid);
      } else {
        user = kernel_state_->xam_state()->GetUserProfile(
            xgi_property->user_index);
      }

      if (!user) {
        XELOGD(
            "XGIUserGetProperty - Invalid user provided: Index: {:08X} XUID: "
            "{:16X}",
            xgi_property->user_index.get(), xgi_property->xuid.get());
        return X_E_NOTFOUND;
      }

      // Process context
      if (xgi_property->context_address) {
        XUSER_CONTEXT* context = memory_->TranslateVirtual<XUSER_CONTEXT*>(
            xgi_property->context_address);

        XELOGD("XGIUserGetProperty - Context requested: {:08X} XUID: {:16X}",
               context->context_id.get(), user->xuid());

        auto context_value =
            kernel_state_->xam_state()->user_tracker()->GetUserContext(
                user->xuid(), context->context_id);

        if (!context_value) {
          return X_E_INVALIDARG;
        }

        context->value = context_value.value();
        return X_E_SUCCESS;
      }

      if (!xgi_property->property_size_ptr || !xgi_property->property_address) {
        return X_E_INVALIDARG;
      }

      // Process property
      XUSER_PROPERTY* property = memory_->TranslateVirtual<XUSER_PROPERTY*>(
          xgi_property->property_address);

      XELOGD("XGIUserGetProperty - Property requested: {:08X} XUID: {:16X}",
             property->property_id.get(), user->xuid());

      return kernel_state_->xam_state()->user_tracker()->GetProperty(
          user->xuid(),
          memory_->TranslateVirtual<uint32_t*>(xgi_property->property_size_ptr),
          property);
    }
    case 0x000B0071: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XGI_AWARD_AVATAR_ASSETS));
      const XGI_AWARD_AVATAR_ASSETS* award_avatar_assets =
          reinterpret_cast<const XGI_AWARD_AVATAR_ASSETS*>(buffer);

      XELOGD("XUserAwardAvatarAssets({:08X}, {:08X})",
             award_avatar_assets->num_assets.get(),
             award_avatar_assets->assets_ptr.get());

      const std::span<const X_USER_AVATAR_ASSET> avatar_assets(
          memory_->TranslateVirtual<X_USER_AVATAR_ASSET*>(
              award_avatar_assets->assets_ptr),
          award_avatar_assets->num_assets);

      for (const X_USER_AVATAR_ASSET& avatar_asset : avatar_assets) {
        if (!kernel_state_->xam_state()->IsUserSignedIn(
                avatar_asset.user_index)) {
          return X_E_NOTFOUND;
        }
      }

      for (const X_USER_AVATAR_ASSET& avatar_asset : avatar_assets) {
        kernel_state_->achievement_manager()->EarnAvatarAward(
            avatar_asset.user_index, avatar_asset.award_id);
      }

      return X_E_SUCCESS;
    }
    case 0x000B0082: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XGI_USER_PREFERENCE));
      const auto* request =
          reinterpret_cast<const XGI_USER_PREFERENCE*>(buffer);
      if (!request->value) {
        return X_E_INVALIDARG;
      }
      uint32_t value = 0;
      const X_HRESULT result =
          ReadUserPreference(request->user_index, request->preference, value);
      if (XSUCCEEDED(result)) {
        xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(request->value),
                                     value);
      }
      return result;
    }
    case 0x000B0083: {
      assert_true(!buffer_length ||
                  buffer_length == sizeof(XGI_USER_PREFERENCE));
      const auto* request =
          reinterpret_cast<const XGI_USER_PREFERENCE*>(buffer);
      return WriteUserPreference(request->user_index, request->preference,
                                 request->value);
    }
  }
  XELOGE(
      "Unimplemented XGI message app={:08X}, msg={:08X}, arg1={:08X}, "
      "arg2={:08X}",
      app_id(), message, buffer_ptr, buffer_length);
  return X_E_FAIL;
}

}  // namespace apps
}  // namespace xam
}  // namespace kernel
}  // namespace xe
