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

using xe::kernel::xam::AcceptedInvite;
using xe::kernel::xam::LiveFriend;
using xe::kernel::xam::LiveFriends;
using xe::kernel::xam::PresenceSession;
using xe::kernel::xam::SessionInviteError;
using xe::kernel::xam::SessionPresenceState;
using xe::net::presence::User;
namespace xam = xe::kernel::xam;

constexpr uint32_t kPresence = 0x02;
constexpr uint32_t kArbitration = 0x10;
constexpr uint32_t kPeerNetwork = 0x20;
constexpr uint32_t kInvitesDisabled = 0x100;
constexpr uint32_t kJoinViaPresenceDisabled = 0x200;
constexpr uint32_t kJoinInProgressDisabled = 0x400;
constexpr uint32_t kFriendsOnly = 0x800;
constexpr uint32_t kTitle = 0x41560817, kOtherTitle = 0x4D5307E6;
// Every indie game runs as the XNA title launcher.
constexpr uint32_t kLauncher = 0x584E07D2, kIndieGame = 0x58550001,
                   kOtherIndieGame = 0x58550002;

User Online(uint64_t xuid, std::string gamertag, uint32_t title_id = kTitle) {
  User user;
  user.xuid = xuid;
  user.gamertag = std::move(gamertag);
  user.state = xam::kFriendOnline;
  user.title_id = title_id;
  user.game_title_id = title_id;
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

TEST_CASE("Live presence sessions take invites to private slots",
          "[live_friends]") {
  constexpr uint32_t kIllegal = 0x80155203, kFull = 0x80155202;
  PresenceSession session;
  session.flags = kPresence | kPeerNetwork | kJoinViaPresenceDisabled;
  session.max_private_slots = 2;
  session.filled_private_slots = 1;
  session.game_type = 1;
  CHECK(SessionPresenceState(session) == 0);
  CHECK(SessionInviteError(session) == 0);
  session.in_progress = true;
  CHECK(SessionInviteError(session) == 0);

  auto edited = session;
  edited.flags |= kInvitesDisabled;
  CHECK(SessionInviteError(edited) == kIllegal);
  edited = session;
  edited.flags &= ~kPeerNetwork;
  CHECK(SessionInviteError(edited) == kIllegal);
  edited = session;
  edited.game_type = 0;
  CHECK(SessionInviteError(edited) == kIllegal);
  edited = session;
  edited.flags |= kJoinInProgressDisabled;
  CHECK(SessionInviteError(edited) == kIllegal);
  edited.in_progress = false;
  CHECK(SessionInviteError(edited) == 0);
  edited = session;
  edited.flags |= kArbitration;
  CHECK(SessionInviteError(edited) == kIllegal);

  // Public and private slots fill up together.
  edited = session;
  edited.max_public_slots = 1;
  edited.filled_public_slots = 1;
  CHECK(SessionInviteError(edited) == 0);
  edited.filled_private_slots = 2;
  CHECK(SessionInviteError(edited) == kFull);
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
  alice.title_session_info = {4, 5};
  CHECK(friends.Update(alice, true, 400).changed);
  CHECK(friends.Find(1)->session_info == alice.title_session_info);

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

TEST_CASE("Live friends leave out players met over the internet",
          "[live_friends]") {
  LiveFriends friends;
  auto alice = Online(1, "Alice");
  auto change = friends.Update(alice, true, 100, {}, false);
  CHECK_FALSE(change.added);
  CHECK_FALSE(change.changed);
  CHECK_FALSE(change.came_online);
  CHECK_FALSE(friends.Contains(1));
  CHECK(friends.OnlineCount() == 0);
  CHECK(friends.List(kTitle).empty());
  // They can still be looked up.
  CHECK(friends.Find(1)->state == xam::kFriendOnline);
  CHECK(Gamertags(friends.Everyone(kTitle)) ==
        std::vector<std::string>{"Alice"});

  // The Friends page has them while their invite stands.
  alice.session = {0x80, 1};
  friends.Update(alice, true, 200, {}, false);
  CHECK_FALSE(friends.Find(1)->listed());
  xe::net::presence::Invite invite;
  invite.inviter = 1;
  invite.session = alice.session;
  friends.ReceiveInvite(invite, 300);
  CHECK(friends.Find(1)->listed());
  CHECK(friends.OnlineCount() == 1);
  CHECK_FALSE(friends.Contains(1));
  CHECK(friends.List(kTitle).empty());
  REQUIRE(friends.AnswerInvite(1, false));
  CHECK_FALSE(friends.Find(1)->listed());

  // Turning up on the LAN makes a friend of someone already online, also when
  // this console stopped hearing them in between.
  SECTION("while heard") {}
  SECTION("after a title change") { friends.SetAllOffline(400); }
  change = friends.Update(alice, true, 500, {}, true);
  CHECK(change.added);
  CHECK(change.changed);
  CHECK(change.came_online);
  CHECK(friends.Contains(1));
  CHECK(friends.List(kTitle).size() == 1);

  // For good, however they're heard later.
  friends.Update(alice, false, 600, {}, false);
  change = friends.Update(alice, true, 700, {}, false);
  CHECK_FALSE(change.added);
  CHECK(change.came_online);
  CHECK(friends.Contains(1));
}

TEST_CASE("Live friends list a stranger's invite while they're heard",
          "[live_friends]") {
  LiveFriends friends;
  auto alice = Online(1, "Alice"), bob = Online(2, "Bob");
  alice.session = bob.session = {0x80, 1};
  friends.Update(alice, true, 100, {}, false);
  friends.Update(bob, true, 100);
  xe::net::presence::Invite invite;
  invite.session = alice.session;
  for (uint64_t inviter : {1, 2}) {
    invite.inviter = inviter;
    friends.ReceiveInvite(invite, 200);
    CHECK(friends.Find(inviter)->listed());
  }

  friends.SetAllOffline(300);
  CHECK_FALSE(friends.Find(1)->listed());
  CHECK(friends.Find(2)->listed());
  // Back in the same session.
  friends.Update(alice, true, 400, {}, false);
  CHECK(friends.Find(1)->listed());
}

TEST_CASE("Live friends keep their places among many strangers",
          "[live_friends]") {
  LiveFriends friends;
  for (uint64_t xuid = 1; xuid <= 2 * xam::kFriendsLimit; ++xuid) {
    friends.Update(Online(xuid, "A" + std::to_string(xuid)), true, 1, {},
                   false);
  }
  friends.Update(Online(1000, "Zoe"), true, 1);
  CHECK(Gamertags(friends.List(kTitle)) == std::vector<std::string>{"Zoe"});
  CHECK(friends.Everyone(kTitle).size() == 2 * xam::kFriendsLimit + 1);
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

TEST_CASE("Live friends keep the invites they send", "[live_friends]") {
  LiveFriends friends;
  auto alice = Online(1, "Alice");
  alice.session = {0x80, 1};
  friends.Update(alice, true, 100);

  xe::net::presence::Invite invite;
  invite.inviter = 1;
  invite.invitee = 9;
  invite.gamertag = "Alice";
  invite.title_id = kTitle;
  invite.session = alice.session;
  invite.text = u"Come";
  invite.session_info = {1, 2};
  friends.ReceiveInvite(invite, 500);
  auto entry = friends.Find(1);
  REQUIRE(entry);
  CHECK(entry->state & xam::kFriendReceivedInvite);
  CHECK(entry->invite_session == invite.session);
  CHECK(entry->invite_time == 500);
  CHECK(entry->invite_title_id == kTitle);
  CHECK(entry->invite_session_info == invite.session_info);
  CHECK(entry->invite_text == u"Come");
  invite.title_session_info = {3, 4, 5};
  friends.ReceiveInvite(invite, 500);
  CHECK(friends.Find(1)->invite_session_info == invite.title_session_info);

  // Presence keeps the invite while the inviter stays in its session.
  alice.rich_presence = u"Lobby";
  friends.Update(alice, true, 600);
  CHECK(friends.Find(1)->state & xam::kFriendReceivedInvite);
  alice.session = {0x80, 2};
  friends.Update(alice, true, 700);
  CHECK_FALSE(friends.Find(1)->state & xam::kFriendReceivedInvite);
  CHECK(friends.Find(1)->invite_session == invite.session);
  alice.session = invite.session;
  friends.Update(alice, true, 800);
  CHECK(friends.Find(1)->state & xam::kFriendReceivedInvite);

  // Answering takes the invite away, and accepting ends every sent one.
  friends.Update(Online(2, "Bob"), true, 100);
  friends.SentInvite(2);
  const auto answered = friends.AnswerInvite(1, true);
  REQUIRE(answered);
  CHECK(answered->invite_session_info == invite.title_session_info);
  entry = friends.Find(1);
  CHECK_FALSE(entry->state & xam::kFriendReceivedInvite);
  CHECK(entry->invite_session == xe::net::KeyId{});
  CHECK(entry->invite_time == 0);
  CHECK(entry->invite_session_info.empty());
  CHECK_FALSE(friends.Find(2)->state & xam::kFriendSentInvite);
  CHECK_FALSE(friends.AnswerInvite(1, true));

  // From someone not heard from yet too.
  invite.inviter = 5;
  invite.gamertag = "Eve";
  friends.ReceiveInvite(invite, 900);
  entry = friends.Find(5);
  REQUIRE(entry);
  CHECK(entry->gamertag == "Eve");
  CHECK(entry->state == xam::kFriendReceivedInvite);
}

TEST_CASE("Live friends track the invites local users send", "[live_friends]") {
  LiveFriends friends;
  friends.Update(Online(2, "Carol"), true, 100);
  friends.SentInvite(2);
  CHECK(friends.Find(2)->state ==
        (xam::kFriendOnline | xam::kFriendSentInvite));
  friends.ReceiveAnswer({2, 9, {0x80, 1}, true});
  CHECK(friends.Find(2)->state ==
        (xam::kFriendOnline | xam::kFriendInviteAccepted));
  friends.SentInvite(2);
  CHECK(friends.Find(2)->state ==
        (xam::kFriendOnline | xam::kFriendSentInvite));
  friends.ReceiveAnswer({2, 9, {0x80, 1}, false});
  CHECK(friends.Find(2)->state ==
        (xam::kFriendOnline | xam::kFriendInviteRejected));
  // Presence leaves them alone.
  friends.Update(Online(2, "Carol"), true, 200);
  CHECK(friends.Find(2)->state ==
        (xam::kFriendOnline | xam::kFriendInviteRejected));
  // Nobody to invite.
  friends.SentInvite(7);
  CHECK_FALSE(friends.Contains(7));
}

TEST_CASE("Live friends hand out an accepted invite once", "[live_friends]") {
  // FILETIME units.
  constexpr uint64_t kMinute = 600000000;
  LiveFriends friends;
  const AcceptedInvite invite{9, 1, kTitle, kTitle, {1, 2, 3}, true, 1000};
  friends.Accept(invite);
  CHECK(friends.PendingAccepted(kTitle, 1000) == 9);
  CHECK_FALSE(friends.PendingAccepted(kOtherTitle, 1000));
  CHECK_FALSE(friends.TakeAccepted(8, kTitle, 1000));
  CHECK_FALSE(friends.TakeAccepted(9, kOtherTitle, 1000));
  CHECK(friends.TakeAccepted(9, kTitle, 1000 + 16 * kMinute - 1) == invite);
  CHECK_FALSE(friends.TakeAccepted(9, kTitle, 1000));
  CHECK_FALSE(friends.PendingAccepted(kTitle, 1000));

  // For 15 whole minutes.
  friends.Accept(invite);
  CHECK_FALSE(friends.PendingAccepted(kTitle, 1000 + 16 * kMinute));
  CHECK_FALSE(friends.TakeAccepted(9, kTitle, 1000 + 16 * kMinute));
}

TEST_CASE("Live friends hand an invite for anyone to whoever reads it",
          "[live_friends]") {
  LiveFriends friends;
  AcceptedInvite invite{0, 1, kTitle, kTitle, {1, 2, 3}, true, 1000};
  invite.open = true;
  friends.Accept(invite);
  CHECK(friends.PendingAccepted(kTitle, 1000) == uint64_t(0));
  CHECK_FALSE(friends.TakeAccepted(8, kOtherTitle, 1000));
  CHECK(friends.TakeAccepted(8, kTitle, 1000) == invite);
  CHECK_FALSE(friends.PendingAccepted(kTitle, 1000));
}

TEST_CASE("Live friends hand an indie game's invite to that game only",
          "[live_friends]") {
  LiveFriends friends;
  AcceptedInvite invite{9, 1, kLauncher, kIndieGame, {1, 2, 3}, true, 1000};
  friends.Accept(invite);
  CHECK_FALSE(friends.PendingAccepted(kLauncher, 1000));
  CHECK_FALSE(friends.PendingAccepted(kOtherIndieGame, 1000));
  CHECK(friends.PendingAccepted(kIndieGame, 1000) == 9);
  CHECK_FALSE(friends.TakeAccepted(9, kOtherIndieGame, 1000));
  // The title still reads the launcher's.
  CHECK(friends.TakeAccepted(9, kIndieGame, 1000) == invite);
}

TEST_CASE("Live friends know the indie game a friend plays", "[live_friends]") {
  LiveFriends friends;
  auto alice = Online(1, "Alice", kLauncher);
  alice.game_title_id = kIndieGame;
  alice.session = {0x80, 1};
  friends.Update(alice, true, 100);
  CHECK(friends.Find(1)->title_id == kLauncher);
  CHECK(friends.Find(1)->game_title_id == kIndieGame);
  friends.Update(alice, false, 200);
  CHECK(friends.Find(1)->game_title_id == 0);
  friends.Update(alice, true, 300);
  friends.SetAllOffline(400);
  CHECK(friends.Find(1)->game_title_id == 0);

  xe::net::presence::Invite invite;
  invite.inviter = 1;
  invite.invitee = 9;
  invite.gamertag = "Alice";
  invite.title_id = kLauncher;
  invite.game_title_id = kIndieGame;
  invite.session = alice.session;
  friends.ReceiveInvite(invite, 500);
  CHECK(friends.Find(1)->game_title_id == kIndieGame);
  CHECK(friends.Find(1)->invite_game_title_id == kIndieGame);
  const auto answered = friends.AnswerInvite(1, true);
  REQUIRE(answered);
  CHECK(answered->invite_game_title_id == kIndieGame);
  CHECK(friends.Find(1)->invite_game_title_id == 0);
}

TEST_CASE("Join tickets fit a Discord join secret", "[live_friends]") {
  xam::JoinTicket ticket;
  ticket.title_id = kLauncher;
  ticket.game_title_id = kIndieGame;
  ticket.host = 0x0009000012345678;
  for (size_t i = 0; i < ticket.session_info.size(); ++i) {
    ticket.session_info[i] = uint8_t(i * 7 + 3);
  }
  const std::string text = xam::EncodeJoinTicket(ticket);
  CHECK(text.size() <= 128);
  CHECK(xam::DecodeJoinTicket(text) == ticket);

  CHECK_FALSE(xam::DecodeJoinTicket(""));
  CHECK_FALSE(xam::DecodeJoinTicket("not a ticket"));
  CHECK_FALSE(xam::DecodeJoinTicket(text.substr(0, text.size() - 4)));
  // Another version.
  std::string other = text;
  other[0] = other[0] == 'B' ? 'C' : 'B';
  CHECK_FALSE(xam::DecodeJoinTicket(other));
}

TEST_CASE("Live friends end invites once they share a session",
          "[live_friends]") {
  LiveFriends friends;
  auto alice = Online(1, "Alice");
  alice.session = {0x80, 1};
  friends.Update(alice, true, 100);
  friends.SentInvite(1);
  friends.ReceiveAnswer({1, 9, {0x80, 2}, true});
  REQUIRE(friends.Find(1)->state & xam::kFriendInviteAccepted);
  // Not while they're elsewhere.
  const std::vector<xe::net::KeyId> own{{0x80, 2}};
  friends.Update(alice, true, 200, own);
  CHECK(friends.Find(1)->state & xam::kFriendInviteAccepted);
  alice.session = own[0];
  friends.Update(alice, true, 300, own);
  CHECK(friends.Find(1)->state == xam::kFriendOnline);
}

TEST_CASE("Live friends tell when friends come online", "[live_friends]") {
  LiveFriends friends;
  auto alice = Online(1, "Alice");
  CHECK(friends.Update(alice, true, 100).came_online);
  CHECK(friends.OnlineCount() == 1);
  alice.rich_presence = u"Lobby";
  CHECK_FALSE(friends.Update(alice, true, 200).came_online);
  CHECK_FALSE(friends.Update(alice, false, 300).came_online);
  CHECK(friends.OnlineCount() == 0);
  CHECK(friends.Update(alice, true, 400).came_online);

  // Not when this console only stopped hearing them for a while.
  friends.Update(Online(2, "Bob"), false, 500);
  friends.SetAllOffline(600);
  CHECK(friends.OnlineCount() == 0);
  CHECK_FALSE(friends.Update(alice, true, 700).came_online);
  CHECK(friends.OnlineCount() == 1);
  CHECK(friends.Update(Online(2, "Bob"), true, 800).came_online);
}
