/**
******************************************************************************
* Xenia : Xbox 360 Emulator Research Project                                 *
******************************************************************************
* Copyright 2020 Ben Vanik. All rights reserved.                             *
* Released under the BSD license - see LICENSE in the root for more details. *
******************************************************************************
*/

#ifndef XENIA_DISCORD_DISCORD_PRESENCE_H_
#define XENIA_DISCORD_DISCORD_PRESENCE_H_

#include <functional>
#include <string_view>

namespace xe {
namespace kernel::xam {
struct JoinTicket;
struct LiveParty;
}  // namespace kernel::xam

namespace discord {

class DiscordPresence {
 public:
  // Connects to Discord, which may also start this executable for the user
  // to join a friend's session. |join| runs on a thread of the presence's own
  // with the session's ticket.
  static void Initialize(
      std::function<void(const kernel::xam::JoinTicket& ticket)> join);
  static void PlayingTitle(const std::string_view game_title);
  static void NotPlaying();
  // The Live session the user is in, null for none, which friends may join
  // from Discord while it's joinable.
  static void SetParty(const kernel::xam::LiveParty* party);
  static void Shutdown();
};

}  // namespace discord
}  // namespace xe

#endif  // XENIA_DISCORD_DISCORD_PRESENCE_H_
