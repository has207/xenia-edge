/**
******************************************************************************
* Xenia : Xbox 360 Emulator Research Project                                 *
******************************************************************************
* Copyright 2020 Ben Vanik. All rights reserved.                             *
* Released under the BSD license - see LICENSE in the root for more details. *
******************************************************************************
*/

#include "discord_presence.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "third_party/discord-rpc/include/discord_rpc.h"
#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/kernel/xam/live_friends.h"

// TODO: This library has been deprecated in favor of Discord's GameSDK.
namespace xe {
namespace discord {
namespace {

constexpr char kApplicationId[] = "1425285186387578910";
constexpr auto kCallbackInterval = std::chrono::milliseconds(250);

struct State {
  std::mutex mutex;
  bool initialized = false;
  // Empty while no title runs.
  std::string title;
  time_t started = 0;
  std::optional<kernel::xam::LiveParty> party;
  std::function<void(const kernel::xam::JoinTicket&)> join;
  std::atomic<bool> stopping{false};
  std::thread callbacks;
};

State& state() {
  static State state;
  return state;
}

// Sends what |state| holds, under its lock.
void Update(State& state) {
  if (state.title.empty()) {
    Discord_ClearPresence();
    return;
  }
  DiscordRichPresence presence = {};
  presence.details = state.title.c_str();
  presence.largeImageKey = "app";
  presence.largeImageText = "Xenia Edge - Experimental Testing branch";
  presence.startTimestamp = state.started;
  presence.instance = 1;
  std::string party_id, join_secret;
  if (state.party) {
    const auto& party = *state.party;
    // XSESSION_INFO starts with the session's XNKID.
    for (size_t i = 0; i < 8; ++i) {
      party_id += fmt::format("{:02x}", party.ticket.session_info[i]);
    }
    presence.state = "In a Live session";
    presence.partyId = party_id.c_str();
    if (party.max_slots && party.filled_slots <= party.max_slots) {
      presence.partySize = int(std::max(party.filled_slots, 1u));
      presence.partyMax = int(party.max_slots);
    }
    // A party that can't be joined stays, so invites to it don't end.
    if (party.joinable) {
      join_secret = kernel::xam::EncodeJoinTicket(party.ticket);
      presence.joinSecret = join_secret.c_str();
    }
  } else {
    presence.state = "In Game";
  }
  Discord_UpdatePresence(&presence);
}

void HandleReady(const DiscordUser*) { XELOGI("Discord: connected"); }

void HandleError(int code, const char* message) {
  XELOGW("Discord: error {}: {}", code, message);
}

void HandleJoinGame(const char* secret) {
  const auto ticket = kernel::xam::DecodeJoinTicket(secret);
  if (!ticket) {
    XELOGW("Discord: the session to join came with a secret that isn't ours");
    return;
  }
  XELOGI("Discord: joining a Live session of title {:08X}",
         ticket->game_title_id);
  std::function<void(const kernel::xam::JoinTicket&)> join;
  {
    std::lock_guard lock(state().mutex);
    join = state().join;
  }
  if (join) {
    join(*ticket);
  }
}

// Sessions are private parties, which only invites reach.
void HandleJoinRequest(const DiscordUser* request) {
  Discord_Respond(request->userId, DISCORD_REPLY_IGNORE);
}

}  // namespace

void DiscordPresence::Initialize(
    std::function<void(const kernel::xam::JoinTicket& ticket)> join) {
  auto& state = discord::state();
  std::lock_guard lock(state.mutex);
  if (state.initialized) {
    return;
  }
  state.join = std::move(join);
  DiscordEventHandlers handlers = {};
  handlers.ready = HandleReady;
  handlers.errored = HandleError;
  handlers.joinGame = HandleJoinGame;
  handlers.joinRequest = HandleJoinRequest;
  // Registered so accepting an invite starts this executable.
  Discord_Initialize(kApplicationId, &handlers, 1, nullptr);
  state.stopping = false;
  state.callbacks = std::thread([&state] {
    xe::threading::set_name("Discord");
    while (!state.stopping) {
      Discord_RunCallbacks();
      std::this_thread::sleep_for(kCallbackInterval);
    }
  });
  state.initialized = true;
}

void DiscordPresence::PlayingTitle(const std::string_view game_title) {
  auto& state = discord::state();
  std::lock_guard lock(state.mutex);
  state.title = game_title;
  state.started = time(nullptr);
  state.party.reset();
  if (state.initialized) {
    Update(state);
  }
}

void DiscordPresence::NotPlaying() {
  auto& state = discord::state();
  std::lock_guard lock(state.mutex);
  state.title.clear();
  state.party.reset();
  if (state.initialized) {
    Update(state);
  }
}

void DiscordPresence::SetParty(const kernel::xam::LiveParty* party) {
  auto& state = discord::state();
  std::lock_guard lock(state.mutex);
  const auto current =
      party ? std::optional(*party) : std::optional<kernel::xam::LiveParty>();
  if (state.party == current) {
    return;
  }
  state.party = current;
  if (state.initialized && !state.title.empty()) {
    Update(state);
  }
}

void DiscordPresence::Shutdown() {
  auto& state = discord::state();
  std::thread callbacks;
  {
    std::lock_guard lock(state.mutex);
    if (!state.initialized) {
      return;
    }
    state.initialized = false;
    state.stopping = true;
    callbacks = std::move(state.callbacks);
  }
  // Outside the lock, which a join running on it takes.
  callbacks.join();
  Discord_Shutdown();
}

}  // namespace discord
}  // namespace xe
