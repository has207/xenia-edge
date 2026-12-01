/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "xenia/kernel/xam/live_friends.h"

#include "third_party/catch/include/catch.hpp"

namespace {

using xe::kernel::xam::LiveFriend;
using xe::kernel::xam::LiveFriends;
using xe::kernel::xam::PresenceSession;
using xe::kernel::xam::SessionPresenceState;
using xe::net::presence::User;
namespace xam = xe::kernel::xam;

constexpr uint32_t kPresence = 0x02;
constexpr uint32_t kArbitration = 0x10;
constexpr uint32_t kPeerNetwork = 0x20;
constexpr uint32_t kJoinViaPresenceDisabled = 0x200;
constexpr uint32_t kJoinInProgressDisabled = 0x400;
constexpr uint32_t kFriendsOnly = 0x800;
constexpr uint32_t kTitle = 0x41560817, kOtherTitle = 0x4D5307E6;

User Online(uint64_t xuid, std::string gamertag, uint32_t title_id = kTitle) {
  User user;
  user.xuid = xuid;
  user.gamertag = std::move(gamertag);
  user.state = xam::kFriendOnline;
  user.title_id = title_id;
  return user;
}

uint64_t ReadBig(const std::vector<uint8_t>& bytes, size_t offset,
                 size_t size) {
  uint64_t value = 0;
  for (size_t i = 0; i < size; ++i) {
    value = value << 8 | bytes[offset + i];
  }
  return value;
}

std::u16string ReadText(const std::vector<uint8_t>& bytes, size_t offset,
                        size_t units) {
  std::u16string text;
  for (size_t i = 0; i < units; ++i) {
    text += char16_t(ReadBig(bytes, offset + 2 * i, 2));
  }
  return text;
}

std::vector<std::string> Gamertags(const std::vector<LiveFriend>& friends) {
  std::vector<std::string> gamertags;
  for (const auto& entry : friends) {
    gamertags.push_back(entry.gamertag);
  }
  return gamertags;
}

}  // namespace

TEST_CASE("Live presence sessions tell friends whether to join",
          "[live_friends]") {
  PresenceSession session;
  session.flags = kPresence | kPeerNetwork;
  session.max_public_slots = 4;
  session.filled_public_slots = 1;
  session.game_type = 1;
  CHECK(SessionPresenceState(session) == xam::kFriendJoinable);
  session.in_progress = true;
  CHECK(SessionPresenceState(session) ==
        (xam::kFriendPlaying | xam::kFriendJoinable));

  auto edited = session;
  edited.flags |= kJoinInProgressDisabled;
  CHECK(SessionPresenceState(edited) == xam::kFriendPlaying);
  edited = session;
  edited.flags |= kArbitration;
  CHECK(SessionPresenceState(edited) == xam::kFriendPlaying);
  edited.in_progress = false;
  CHECK(SessionPresenceState(edited) == xam::kFriendJoinable);
  edited = session;
  edited.flags |= kFriendsOnly;
  CHECK(SessionPresenceState(edited) ==
        (xam::kFriendPlaying | xam::kFriendJoinableFriendsOnly));

  // Closed to friends.
  edited = session;
  edited.flags |= kJoinViaPresenceDisabled;
  CHECK(SessionPresenceState(edited) == xam::kFriendPlaying);
  edited = session;
  edited.flags &= ~kPeerNetwork;
  CHECK(SessionPresenceState(edited) == xam::kFriendPlaying);
  edited = session;
  edited.filled_public_slots = 4;
  CHECK(SessionPresenceState(edited) == xam::kFriendPlaying);
  edited = session;
  edited.game_type = 0;
  CHECK(SessionPresenceState(edited) == xam::kFriendPlaying);
  edited = session;
  edited.deleted = true;
  CHECK(SessionPresenceState(edited) == 0);
}

TEST_CASE("Live friends are everyone seen on the LAN", "[live_friends]") {
  LiveFriends friends;
  auto alice = Online(1, "Alice");
  auto change = friends.Update(alice, true, 100);
  CHECK(change.added);
  CHECK(change.changed);
  change = friends.Update(alice, true, 200);
  CHECK_FALSE(change.added);
  CHECK_FALSE(change.changed);
  CHECK(friends.Contains(1));
  CHECK_FALSE(friends.Contains(2));
  CHECK(friends.Find(1)->user_time == 100);

  // Rich presence alone keeps the time the state last changed.
  alice.rich_presence = u"In a lobby";
  CHECK(friends.Update(alice, true, 300).changed);
  CHECK(friends.Find(1)->rich_presence == u"In a lobby");
  CHECK(friends.Find(1)->user_time == 100);
  alice.state |= xam::kFriendPlaying;
  alice.session = {0x80, 1};
  alice.session_info = {1, 2, 3};
  CHECK(friends.Update(alice, true, 400).changed);
  const auto playing = friends.Find(1);
  CHECK(playing->state == (xam::kFriendOnline | xam::kFriendPlaying));
  CHECK(playing->session == alice.session);
  CHECK(playing->session_info == alice.session_info);
  CHECK(playing->user_time == 400);

  // Going offline keeps them listed.
  change = friends.Update(alice, false, 500);
  CHECK(change.changed);
  CHECK_FALSE(change.added);
  const auto offline = friends.Find(1);
  REQUIRE(offline);
  CHECK(offline->gamertag == "Alice");
  CHECK_FALSE(offline->state & xam::kFriendOnline);
  CHECK(offline->session_info.empty());
  CHECK(offline->user_time == 500);
  CHECK(friends.List(kTitle).size() == 1);
  CHECK_FALSE(friends.Update(alice, false, 600).changed);
  change = friends.Update(alice, true, 700);
  CHECK(change.changed);
  CHECK_FALSE(change.added);

  friends.Update(Online(2, "Bob"), true, 800);
  CHECK(friends.SetAllOffline(900));
  CHECK_FALSE(friends.SetAllOffline(1000));
  CHECK(friends.Find(2)->user_time == 900);
  for (const auto& entry : friends.List(kTitle)) {
    CHECK_FALSE(entry.state & xam::kFriendOnline);
  }
}

TEST_CASE("Live friends come in xam's order", "[live_friends]") {
  LiveFriends friends;
  friends.Update(Online(1, "Carol"), false, 1);
  friends.Update(Online(2, "Bob", kOtherTitle), true, 1);
  friends.Update(Online(3, "Dave"), true, 1);
  friends.Update(Online(4, "Alice"), true, 1);
  auto eve = Online(5, "Eve");
  eve.state |= xam::kFriendCloaked;
  friends.Update(eve, true, 1);
  CHECK(Gamertags(friends.List(kTitle)) ==
        std::vector<std::string>{"Alice", "Dave", "Bob", "Eve", "Carol"});
  CHECK(Gamertags(friends.List(kOtherTitle)) ==
        std::vector<std::string>{"Bob", "Alice", "Dave", "Carol", "Eve"});

  for (uint64_t xuid = 10; xuid < 110; ++xuid) {
    friends.Update(Online(xuid, "Z" + std::to_string(xuid)), true, 1);
  }
  CHECK(friends.List(kTitle).size() == xam::kFriendsLimit);
}

TEST_CASE("Live friends read as titles expect", "[live_friends]") {
  LiveFriend entry;
  entry.xuid = 0x0009000000000001;
  entry.gamertag = "Alice";
  entry.state = xam::kFriendOnline | xam::kFriendJoinable;
  entry.session = {0x80, 1, 2, 3, 4, 5, 6, 7};
  entry.title_id = kTitle;
  entry.user_time = 0x01D0000012345678;
  entry.invite_session = {0x80, 9};
  entry.invite_time = 0x01D0000087654321;
  entry.rich_presence = u"Racing";

  std::vector<uint8_t> out(xam::kOnlineFriendSize, 0xCD);
  xam::WriteOnlineFriend(entry, out);
  CHECK(ReadBig(out, 0, 8) == entry.xuid);
  CHECK(std::string(reinterpret_cast<const char*>(&out[8])) == "Alice");
  CHECK(ReadBig(out, 0x08 + 5, 11) == 0);
  CHECK(ReadBig(out, 0x18, 4) == entry.state);
  CHECK(ReadBig(out, 0x1C, 8) == ReadBig({0x80, 1, 2, 3, 4, 5, 6, 7}, 0, 8));
  CHECK(ReadBig(out, 0x24, 4) == kTitle);
  CHECK(ReadBig(out, 0x28, 8) == entry.user_time);
  CHECK(ReadBig(out, 0x30, 1) == 0x80);
  CHECK(ReadBig(out, 0x38, 8) == entry.invite_time);
  CHECK(ReadBig(out, 0x40, 4) == 6);
  CHECK(ReadText(out, 0x44, 7) == std::u16string(u"Racing\0", 7));
  CHECK(ReadBig(out, 0xC2, 2) == 0);

  std::vector<uint8_t> presence(xam::kOnlinePresenceSize, 0xCD);
  xam::WriteOnlinePresence(entry, presence);
  CHECK(ReadBig(presence, 0, 8) == entry.xuid);
  CHECK(ReadBig(presence, 0x08, 4) == entry.state);
  CHECK(ReadBig(presence, 0x0C, 1) == 0x80);
  CHECK(ReadBig(presence, 0x14, 4) == kTitle);
  CHECK(ReadBig(presence, 0x18, 8) == entry.user_time);
  CHECK(ReadBig(presence, 0x20, 4) == 6);
  CHECK(ReadText(presence, 0x24, 7) == std::u16string(u"Racing\0", 7));
  CHECK(ReadBig(presence, 0xA2, 2) == 0);

  // Presence leaves invites and requests out.
  entry.state |= xam::kFriendReceivedInvite | xam::kFriendSentRequest;
  xam::WriteOnlinePresence(entry, presence);
  CHECK(ReadBig(presence, 0x08, 4) ==
        (xam::kFriendOnline | xam::kFriendJoinable));
  entry.state |= xam::kFriendCloaked;
  xam::WriteOnlinePresence(entry, presence);
  CHECK(ReadBig(presence, 0x08, 4) == 0);

  // Offline friends show only who they are and their invites.
  entry.state = xam::kFriendReceivedInvite | xam::kFriendSentInvite |
                xam::kFriendSentRequest | xam::kFriendJoinable;
  xam::WriteOnlineFriend(entry, out);
  CHECK(ReadBig(out, 0x18, 4) ==
        (xam::kFriendSentInvite | xam::kFriendSentRequest));
  CHECK(ReadBig(out, 0x1C, 8) == 0);
  CHECK(ReadBig(out, 0x24, 4) == 0);
  CHECK(ReadBig(out, 0x28, 8) == entry.user_time);
  CHECK(ReadBig(out, 0x30, 1) == 0x80);
  CHECK(ReadBig(out, 0x38, 8) == 0);
  CHECK(ReadBig(out, 0x40, 4) == 0);
  CHECK(ReadBig(out, 0x44, 2) == 0);

  // Cloaked ones look offline, but for their invites.
  entry.state = xam::kFriendOnline | xam::kFriendCloaked | xam::kFriendPlaying |
                xam::kFriendSentInvite;
  xam::WriteOnlineFriend(entry, out);
  CHECK(ReadBig(out, 0x18, 4) == xam::kFriendSentInvite);
  entry.state |= xam::kFriendReceivedInvite;
  xam::WriteOnlineFriend(entry, out);
  CHECK(ReadBig(out, 0x18, 4) ==
        (xam::kFriendOnline | xam::kFriendPlaying | xam::kFriendSentInvite |
         xam::kFriendReceivedInvite));
}

TEST_CASE("Live rich presence fills in a title's fields", "[live_friends]") {
  const auto context = [](uint32_t id) -> std::u16string {
    switch (id) {
      case 3:
        return u"Docks";
      case 11:
        return u"Racing";
      default:
        return u"";
    }
  };
  const auto property = [](uint32_t id) -> std::u16string {
    return id == 0x1000000A ? u"250" : u"";
  };
  CHECK(xam::RenderRichPresence(u"{c11} at {c3}\n{p0x1000000a} pts", context,
                                property) == u"Racing at Docks\n250 pts");
  CHECK(xam::RenderRichPresence(u"Lap {c9}{p0x10000001}", context, property) ==
        u"Lap ");
  CHECK(xam::RenderRichPresence(u"{c}{x1}{c3", context, property) ==
        u"{c}{x1}{c3");
  CHECK(xam::RenderRichPresence(std::u16string(70, u'a'), context, property)
            .size() == 63);
}
