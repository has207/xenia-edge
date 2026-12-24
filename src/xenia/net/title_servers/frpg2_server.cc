/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/title_servers/frpg2_server.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <set>
#include <utility>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/net/title_servers/protobuf.h"

namespace xe::net::title_servers {
namespace {

// Sign-in requests, which go to the first port.
constexpr uint32_t kQueryLoginServerInfo = 0x05;
constexpr uint32_t kGetServiceStatus = 0x02;
constexpr uint32_t kSignIn = 0x03;
// Game server requests.
constexpr uint32_t kWaitForUserLogin = 0x386;
constexpr uint32_t kUpdateLoginPlayerCharacter = 0x3B6;
constexpr uint32_t kGetAnnounceMessageList = 0x3EC;
constexpr uint32_t kUpdatePlayerStatus = 0x3B8;
constexpr uint32_t kUpdatePlayerCharacter = 0x3A8;
// Another player's character, which a sign shows.
constexpr uint32_t kGetLoginPlayerCharacter = 0x3B3;
constexpr uint32_t kCreateBloodstain = 0x391;
constexpr uint32_t kGetBloodstainList = 0x392;
constexpr uint32_t kGetDeadingGhost = 0x393;
constexpr uint32_t kCreateGhostData = 0x3B1;
constexpr uint32_t kGetGhostDataList = 0x3B2;
constexpr uint32_t kCreateBloodMessage = 0x3AB;
constexpr uint32_t kRemoveBloodMessage = 0x3AC;
constexpr uint32_t kReentryBloodMessage = 0x3AD;
constexpr uint32_t kGetBloodMessageList = 0x3AE;
constexpr uint32_t kEvaluateBloodMessage = 0x3AF;
constexpr uint32_t kGetBloodMessageEvaluation = 0x3B0;
// The player dying, how often they died offline when they come online, and
// how often every player died, which a pillar in Majula shows. The base game
// saves its count of deaths offline but doesn't seem to send it.
constexpr uint32_t kNotifyDeath = 0x3F1;
constexpr uint32_t kNotifyOfflineDeathCount = 0x3F2;
constexpr uint32_t kGetTotalDeathCount = 0x3F0;
constexpr uint32_t kNotifyKillEnemy = 0x3F6;
// Awestones offered at the Victor's Stone, and the ranking of the characters
// who offered the most, which the Champion's Tablet shows: a page of it, where
// one of the player's characters stands and how many it ranks.
constexpr uint32_t kRegisterPowerStoneData = 0x3F3;
constexpr uint32_t kGetPowerStoneRanking = 0x3F4;
constexpr uint32_t kGetPowerStoneMyRanking = 0x3F5;
constexpr uint32_t kGetPowerStoneRankingRecordCount = 0x3F8;
// Guests joining the player's world and leaving, the player joining another's
// and leaving, and the game losing its connection to another player in the
// session, whom it names by number.
constexpr uint32_t kNotifyJoinGuestPlayer = 0x3E8;
constexpr uint32_t kNotifyLeaveGuestPlayer = 0x3E9;
constexpr uint32_t kNotifyJoinSession = 0x3EA;
constexpr uint32_t kNotifyLeaveSession = 0x3EB;
constexpr uint32_t kNotifyDisconnectSession = 0x3F9;
// Summon signs, and what the game sends every so often while its sign is
// down.
constexpr uint32_t kCreateSign = 0x394;
constexpr uint32_t kUpdateSign = 0x395;
constexpr uint32_t kRemoveSign = 0x396;
constexpr uint32_t kGetSignList = 0x397;
constexpr uint32_t kSummonSign = 0x398;
constexpr uint32_t kRejectSign = 0x39A;
// Mirror knight signs, which the Looking Glass Knight summons with from any
// area, and turned down as other signs are.
constexpr uint32_t kCreateMirrorSign = 0x39E;
constexpr uint32_t kUpdateMirrorSign = 0x39F;
constexpr uint32_t kRemoveMirrorSign = 0x3A0;
constexpr uint32_t kGetMirrorSignList = 0x3A1;
constexpr uint32_t kSummonMirrorSign = 0x3A2;
constexpr uint32_t kRejectMirrorSign = 0x3A4;
// Where players near the player's soul memory are, which the warp menu marks.
constexpr uint32_t kGetRightMatchingArea = 0x3FA;
constexpr uint32_t kGetBreakInTargetList = 0x3D2;
constexpr uint32_t kBreakInTarget = 0x3D3;
constexpr uint32_t kRejectBreakInTarget = 0x3D4;
// Visits: a host asking who may visit, having one visit, the visitor's game
// turning them down, and a bell rung.
constexpr uint32_t kGetVisitorList = 0x3D5;
constexpr uint32_t kVisit = 0x3D6;
constexpr uint32_t kRejectVisit = 0x3D7;
constexpr uint32_t kNotifyRingBell = 0x3EE;
// Arenas: a host waiting for challengers, giving up and keeping the match up,
// a challenger looking for hosts and asking one to take them on, and the
// host's game turning them down.
constexpr uint32_t kRegisterQuickMatch = 0x3D9;
constexpr uint32_t kUnregisterQuickMatch = 0x3DA;
constexpr uint32_t kUpdateQuickMatch = 0x3DB;
constexpr uint32_t kSearchQuickMatch = 0x3DC;
constexpr uint32_t kJoinQuickMatch = 0x3DD;
constexpr uint32_t kRejectQuickMatch = 0x3DE;
// A push for the server to pass on to other players.
constexpr uint32_t kSendMessageToPlayers = 0x320;
// What the server sends unasked, the first field of each push.
constexpr uint32_t kPushSummonSign = 0x39B;
constexpr uint32_t kPushRejectSign = 0x39C;
constexpr uint32_t kPushRemoveSign = 0x39D;
constexpr uint32_t kPushSummonMirrorSign = 0x3A5;
constexpr uint32_t kPushRejectMirrorSign = 0x3A6;
constexpr uint32_t kPushRemoveMirrorSign = 0x3A7;
constexpr uint32_t kPushEvaluateBloodMessage = 0x3AA;
// Invasions', four for each type and numbered unlike the PC's: the target's,
// the invader's when turned away and what the target's game sends an invader
// to let them in.
constexpr uint32_t kPushBreakIn = 0x3B9;
constexpr uint32_t kTargetPush = 0;
constexpr uint32_t kRejectPush = 1;
constexpr uint32_t kAllowPush = 2;
// Visits', three for each type: the visitor's and the host's when turned
// down.
constexpr uint32_t kPushVisit = 0x3C9;
constexpr uint32_t kVisitorPush = 0;
constexpr uint32_t kRejectVisitPush = 1;
// A bell rung in another world.
constexpr uint32_t kPushRingBell = 0x3EF;
// Arenas', a pair of each for the two modes, Blue Sentinels' odd and
// Brotherhood of Blood's even, though the game takes either: the host's when a
// challenger asks to join, the challenger's when turned down and what the
// host's game sends to let them in.
constexpr uint32_t kPushQuickMatch = 0x3E0;
constexpr uint32_t kJoinMatchPush = 0;
constexpr uint32_t kRejectMatchPush = 1;
constexpr uint32_t kAllowMatchPush = 2;

// What players post, each post the request that made it.
constexpr std::string_view kBloodstains = "bloodstain";
constexpr std::string_view kMessages = "message";
constexpr std::string_view kSigns = "sign";
constexpr std::string_view kMirrorSigns = "mirror sign";
// What players post as they play, the ghosts the game records. They show
// who plays now, and the game asks for them about every 2 minutes.
constexpr std::string_view kGhosts = "ghost";
// Where players who can be invaded are, who may visit hosts and who hosts
// arena matches.
constexpr std::string_view kPlayers = "player";
constexpr std::string_view kVisitors = "visitor";
constexpr std::string_view kMatches = "match";
// The tally of every player's deaths.
constexpr std::string_view kDeaths = "deaths";
// How many Awestones each character offered in all, posted again as they
// offer more.
constexpr std::string_view kOfferings = "offering";
// The tally of every Awestone offered.
constexpr std::string_view kAwestones = "awestones";
// What a server sends another's player.
constexpr std::string_view kInvasion = "invasion";
constexpr std::string_view kRefusal = "refusal";
constexpr std::string_view kAllowance = "allowance";
constexpr std::string_view kSummon = "summon";
constexpr std::string_view kSummonRefusal = "summon refusal";
constexpr std::string_view kMirrorSummon = "mirror summon";
constexpr std::string_view kMirrorSummonRefusal = "mirror summon refusal";
constexpr std::string_view kVisiting = "visit";
constexpr std::string_view kVisitRefusal = "visit refusal";
constexpr std::string_view kSignRemoval = "sign removal";
constexpr std::string_view kMirrorSignRemoval = "mirror sign removal";
constexpr std::string_view kMatchJoin = "match join";
constexpr std::string_view kMatchRefusal = "match refusal";
constexpr std::string_view kMatchAllowance = "match allowance";
// What a server sends the other players in an area.
constexpr std::string_view kBell = "bell";
// As many of each as ds3os keeps in an area, the newest.
constexpr size_t kHeldPerArea = 50;
// Dark Souls II's online areas, named as ds3os does (MIT).
constexpr std::pair<uint64_t, std::string_view> kAreaNames[] = {
    {10020000, "Things Betwixt"},
    {10040000, "Majula"},
    {10100000, "Forest of Fallen Giants"},
    {10140000, "Brightstone Cove Tseldora"},
    {10150000, "Aldia's Keep"},
    {10160000, "The Lost Bastille, Sinner's Rise"},
    {10170000, "Harvest Valley"},
    {10180000, "No-man's Wharf"},
    {10190000, "Iron Keep"},
    {10230000, "Huntsman's Copse"},
    {10250000, "The Gutter"},
    {10270000, "Dragon Aerie"},
    {10290000, "Shaded Woods"},
    {10300000, "Path to No-man's Wharf"},
    {10310000, "Heide's Tower of Flame"},
    {10320000, "Ruined Fork Road"},
    {10330000, "Doors of Pharros"},
    {10340000, "Grave of Saints"},
    {20110000, "Shrine of Amana"},
    {20210000, "Drangleic Castle"},
    {20240000, "Undead Crypt"},
    {50350000, "Shulva, Sanctum City"},
    {50360000, "Brume Tower"},
    {50370000, "Frozen Eleum Loyce"},
};
// The announcement's lines are about this long.
constexpr size_t kLineLength = 64;
// The game neither keeps a bloodstain's id nor ever removes one, so they last
// this long.
constexpr std::chrono::days kBloodstainLifetime{10};
constexpr std::chrono::minutes kGhostLifetime{3};
// The game tells of the player's status about every 20 seconds, and they're
// posted again this often while nothing changes.
constexpr uint64_t kPresentEveryMs = 60000;
constexpr std::chrono::minutes kPresenceLifetime{2};
// Signs last 2 minutes until heartbeats show how often the game sends them,
// then half again as long as from one to the next, though not less than 30
// seconds nor more than 10 minutes, as far back as searches look.
constexpr uint64_t kFirstSignLifetimeMs = 120000;
constexpr uint64_t kShortestSignLifetimeMs = 30000;
constexpr std::chrono::minutes kLongestSignLifetime{10};
constexpr uint64_t kLongestSignLifetimeMs =
    std::chrono::milliseconds(kLongestSignLifetime).count();
// How long the posts of each topic last, those of others until taken back.
constexpr std::pair<std::string_view, std::chrono::seconds> kLifetimes[] = {
    {kBloodstains, kBloodstainLifetime},  {kGhosts, kGhostLifetime},
    {kPlayers, kPresenceLifetime},        {kVisitors, kPresenceLifetime},
    {kMatches, kPresenceLifetime},        {kSigns, kLongestSignLifetime},
    {kMirrorSigns, kLongestSignLifetime},
};
// Why a summon failed, as the game numbers the reasons.
constexpr uint64_t kSignAlreadyUsed = 1;
constexpr uint64_t kSignHasDisappeared = 2;
// The highest soul memory of each tier, as ds3os has them (MIT).
constexpr uint64_t kSoulMemoryTiers[] = {
    9999,     19999,    29999,   39999,    49999,    69999,    89999,
    109999,   129999,   149999,  179999,   209999,   239999,   269999,
    299999,   349999,   399999,  449999,   499999,   599999,   699999,
    799999,   899999,   999999,  1099999,  1199999,  1299999,  1399999,
    1499999,  1749999,  1999999, 2249999,  2499999,  2749999,  2999999,
    4999999,  6999999,  8999999, 11999999, 14999999, 19999999, 29999999,
    44999999, 999999999};
// The invasions served, how many tiers below and above an invader's their
// targets may be and how much sin targets need, as players measured them on the
// original servers: red eye orbs, red eye orbs in a dark chasm, blue eye orbs
// and red eye orbs near the Looking Glass Knight.
struct InvasionRange {
  uint64_t type;
  int below;
  int above;
  uint64_t sin;
};
constexpr InvasionRange kInvasionRanges[] = {
    {0, 0, 4, 0}, {1, 0, 4, 0}, {2, 3, 3, 10}, {3, 0, 5, 0}};
// How many tiers below and above a player others count toward the areas the
// warp menu marks, as ds3os has them (MIT).
constexpr size_t kMatchingAreaTiers = 5;
// How many tiers below and above a player another may be for what |type|
// numbers, and with a name-engraved ring.
struct TierRange {
  uint64_t type;
  int below;
  int above;
  int ring_below;
  int ring_above;
};
// What mirror knight signs are among others, as ds3os has them (MIT).
constexpr uint64_t kMirrorSignType = 99;
// For those whose signs a host finds, as players measured them on the original
// servers: white signs, small white signs, red signs, dragon signs and mirror
// knight signs. Others match anyone.
constexpr TierRange kSignRanges[] = {{0, 1, 3, 4, 6},
                                     {1, 1, 3, 4, 6},
                                     {2, 2, 4, 5, 7},
                                     {3, 2, 4, 5, 7},
                                     {4, 2, 5, 2, 5},
                                     {6, 5, 5, 5, 5},
                                     {kMirrorSignType, 6, 0, 6, 0}};
// Covenants whose members hosts may have visit with their seals.
constexpr uint64_t kBlueSentinels = 2;
constexpr uint64_t kBellKeepers = 6;
// Visits of whom the Rat King covenant pulls in, anyone who can be invaded
// where its host is.
constexpr uint64_t kRatVisit = 2;
// How many tiers below and above a host those who visit may be, and with a
// name-engraved ring, as players measured them on the original servers: blue
// sentinels, bell keepers and whom the Rat King covenant pulls in.
constexpr TierRange kVisitRanges[] = {
    {0, 6, 7, 6, 7}, {1, 3, 1, 3, 1}, {kRatVisit, 3, 1, 3, 1}};

// The status that lets clients sign in.
constexpr uint32_t kServiceAvailable = 2;
// The sign-in request: the player's XUID in hex and gamertag.
constexpr size_t kXuidSize = 18;
constexpr size_t kGamertagSize = 17;
// What the game server tells clients about pacing, which they need to play.
constexpr uint32_t kGameServerLimits[] = {0x8000, 0x8000, 0xA000, 0xA000, 0x80,
                                          0x8000, 0xA000, 300000, 25000,  12};
// Clients put this ahead of each packet to the game server: 1 and the
// sign-in request on the first, 0 on the rest, padded to 8 bytes, then the
// token.
constexpr size_t kGameHeaderSize = 8;
constexpr size_t kTokenSize = 8;
constexpr uint32_t kTickMs = 100;
// Tokens no game server link used for this long are dropped.
constexpr uint64_t kTokenUnusedMs = 60000;

uint64_t Now() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

void Append(std::vector<uint8_t>& out, uint64_t value, size_t size) {
  for (size_t i = size; i--;) {
    out.push_back(uint8_t(value >> (8 * i)));
  }
}

// |number| with commas between the thousands.
std::string Grouped(uint64_t number) {
  std::string digits = std::to_string(number);
  for (size_t at = digits.size(); at > 3; at -= 3) {
    digits.insert(at - 3, ",");
  }
  return digits;
}

// How long ago |time|, in seconds since 1970, was, roughly.
std::string Ago(int64_t time) {
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const int64_t minutes = std::max<int64_t>(0, now - time) / 60;
  const auto ago = [](int64_t count, std::string_view unit) {
    return fmt::format("{} {}{} ago", count, unit, count == 1 ? "" : "s");
  };
  if (!minutes) {
    return "just now";
  }
  if (minutes < 60) {
    return ago(minutes, "minute");
  }
  if (minutes < 24 * 60) {
    return ago(minutes / 60, "hour");
  }
  return ago(minutes / (24 * 60), "day");
}

std::string Text(std::span<const uint8_t> bytes) {
  const auto end = std::find(bytes.begin(), bytes.end(), 0);
  return std::string(bytes.begin(), end);
}

bool IsPacket(std::span<const uint8_t> datagram) {
  return datagram.size() >= 2 && datagram[0] == 0xF5 && datagram[1] == 0x02;
}

// The number a player is known by, from the XUID in hex.
uint32_t PlayerId(const std::string& xuid) {
  const uint64_t value = std::strtoull(xuid.c_str(), nullptr, 16);
  return std::max<uint32_t>(uint32_t(value) & 0x7FFFFFFF, 1);
}

// The number clients know a post by.
uint32_t ShortId(const nostr::EventId& id) {
  const uint32_t value = uint32_t(id[0]) << 24 | uint32_t(id[1]) << 16 |
                         uint32_t(id[2]) << 8 | id[3];
  return std::max<uint32_t>(value & 0x7FFFFFFF, 1);
}

// The first varint numbered |number|, 0 without one.
uint64_t Value(std::span<const uint8_t> message, uint32_t number) {
  const auto fields = protobuf::Parse(message);
  const protobuf::Field* field =
      fields ? protobuf::Find(*fields, number) : nullptr;
  return field ? field->value : 0;
}

std::vector<uint8_t> Bytes(std::span<const uint8_t> message, uint32_t number) {
  const auto fields = protobuf::Parse(message);
  const protobuf::Field* field =
      fields ? protobuf::Find(*fields, number) : nullptr;
  return field ? std::vector<uint8_t>(field->bytes.begin(), field->bytes.end())
               : std::vector<uint8_t>();
}

size_t Tier(uint64_t soul_memory) {
  return size_t(std::lower_bound(std::begin(kSoulMemoryTiers),
                                 std::end(kSoulMemoryTiers), soul_memory) -
                std::begin(kSoulMemoryTiers));
}

// The push numbered |which| of invasions of |type|.
uint32_t BreakInPush(uint64_t type, uint32_t which) {
  return kPushBreakIn + uint32_t(type) * 4 + which;
}

// Whether an invader with |invader| soul memory may invade with |type| a player
// with |target| soul memory and |sin|.
bool MayInvade(uint64_t type, uint64_t target, uint64_t sin, uint64_t invader) {
  const auto range = std::find_if(
      std::begin(kInvasionRanges), std::end(kInvasionRanges),
      [&](const InvasionRange& known) { return known.type == type; });
  if (range == std::end(kInvasionRanges) || sin < range->sin) {
    return false;
  }
  const int tier = int(Tier(invader));
  const int target_tier = int(Tier(target));
  return target_tier >= tier - range->below &&
         target_tier <= tier + range->above;
}

// The push numbered |which| of visits of |type|.
uint32_t VisitPush(uint64_t type, uint32_t which) {
  return kPushVisit + uint32_t(type) * 3 + which;
}

// Whether a player with |soul_memory|, wearing a name-engraved ring or not,
// matches one with |owner| soul memory in what |ranges| has for |type|.
bool InRange(std::span<const TierRange> ranges, uint64_t type,
             uint64_t soul_memory, bool ring, uint64_t owner) {
  const auto range =
      std::find_if(ranges.begin(), ranges.end(),
                   [&](const TierRange& known) { return known.type == type; });
  if (range == ranges.end()) {
    return true;
  }
  const int tier = int(Tier(soul_memory));
  const int owner_tier = int(Tier(owner));
  return owner_tier >= tier - (ring ? range->ring_below : range->below) &&
         owner_tier <= tier + (ring ? range->ring_above : range->above);
}

// Sets |value| to the varint numbered |number| of |fields|, if they have one.
template <typename T>
void Take(const std::vector<protobuf::Field>& fields, uint32_t number,
          T& value) {
  if (const protobuf::Field* field = protobuf::Find(fields, number)) {
    value = T(field->value);
  }
}

// A post telling invaders where a player is.
struct Presence {
  uint64_t soul_memory = 0;
  uint32_t player_id = 0;
  std::string xuid;
  uint64_t sin = 0;
  uint64_t activity_area = 0;
};

std::vector<uint8_t> PresenceData(const Presence& presence) {
  return protobuf::Writer()
      .Varint(1, presence.soul_memory)
      .Varint(2, presence.player_id)
      .String(3, presence.xuid)
      .Varint(4, presence.sin)
      .Varint(5, presence.activity_area)
      .bytes();
}

std::optional<Presence> ReadPresence(const RelayStore::Post& post) {
  const auto fields = protobuf::Parse(post.data);
  const protobuf::Field* xuid = fields ? protobuf::Find(*fields, 3) : nullptr;
  if (!xuid) {
    return std::nullopt;
  }
  Presence presence{0, 0, std::string(xuid->bytes.begin(), xuid->bytes.end())};
  Take(*fields, 1, presence.soul_memory);
  Take(*fields, 2, presence.player_id);
  Take(*fields, 4, presence.sin);
  Take(*fields, 5, presence.activity_area);
  return presence;
}

// What tells an invader that the player numbered |player_id| turned away
// their invasion of |type|.
std::vector<uint8_t> Refusal(uint64_t type, uint32_t player_id,
                             std::string_view xuid) {
  return protobuf::Writer()
      .Varint(1, BreakInPush(type, kRejectPush))
      .Varint(2, player_id)
      .Varint(3, 1)
      .String(4, xuid)
      .Varint(5, 0)
      .bytes();
}

// The push numbered |which| of arena matches of |mode|.
uint32_t MatchPush(uint64_t mode, uint32_t which) {
  return kPushQuickMatch + which * 2 + (mode == 0 ? 1 : 0);
}

// Whether |push| is what a host's game sends to let a challenger into its
// arena match, of either mode.
bool LetsJoin(uint64_t push) {
  return push == MatchPush(0, kAllowMatchPush) ||
         push == MatchPush(1, kAllowMatchPush);
}

// A post telling challengers where a player hosts an arena match.
struct Match {
  uint32_t player_id = 0;
  std::string xuid;
  uint64_t area = 0;
  uint64_t cell = 0;
  std::vector<uint8_t> matching;
  uint64_t mode = 0;
};

std::vector<uint8_t> MatchData(const Match& match) {
  return protobuf::Writer()
      .Varint(1, match.player_id)
      .String(2, match.xuid)
      .Varint(3, match.area)
      .Varint(4, match.cell)
      .Bytes(5, match.matching)
      .Varint(6, match.mode)
      .bytes();
}

std::optional<Match> ReadMatch(const RelayStore::Post& post) {
  const auto fields = protobuf::Parse(post.data);
  const protobuf::Field* xuid = fields ? protobuf::Find(*fields, 2) : nullptr;
  if (!xuid) {
    return std::nullopt;
  }
  Match match{0, std::string(xuid->bytes.begin(), xuid->bytes.end())};
  Take(*fields, 1, match.player_id);
  Take(*fields, 3, match.area);
  Take(*fields, 4, match.cell);
  Take(*fields, 6, match.mode);
  if (const protobuf::Field* matching = protobuf::Find(*fields, 5)) {
    match.matching.assign(matching->bytes.begin(), matching->bytes.end());
  }
  return match;
}

// A post of how many Awestones a character offered in all.
struct Offerings {
  uint32_t player_id = 0;
  std::string xuid;
  uint32_t character_id = 0;
  uint32_t score = 0;
  // What the game shows the character by.
  std::vector<uint8_t> shown;
  int64_t created_at = 0;
};

std::vector<uint8_t> OfferingsData(const Offerings& offerings) {
  return protobuf::Writer()
      .Varint(1, offerings.player_id)
      .String(2, offerings.xuid)
      .Varint(3, offerings.character_id)
      .Varint(4, offerings.score)
      .Bytes(5, offerings.shown)
      .bytes();
}

std::optional<Offerings> ReadOfferings(const RelayStore::Post& post) {
  const auto fields = protobuf::Parse(post.data);
  const protobuf::Field* xuid = fields ? protobuf::Find(*fields, 2) : nullptr;
  if (!xuid) {
    return std::nullopt;
  }
  Offerings offerings{0, std::string(xuid->bytes.begin(), xuid->bytes.end())};
  Take(*fields, 1, offerings.player_id);
  Take(*fields, 3, offerings.character_id);
  Take(*fields, 4, offerings.score);
  if (const protobuf::Field* shown = protobuf::Find(*fields, 5)) {
    offerings.shown.assign(shown->bytes.begin(), shown->bytes.end());
  }
  offerings.created_at = post.created_at;
  return offerings;
}

// A character's place in the ranking. Its serial rank counts down the
// ranking from 1, and characters with the same score share a rank, the next
// score's one higher, as ds3os ranks them (MIT).
struct Ranked {
  Offerings offerings;
  uint32_t serial_rank = 0;
  uint32_t rank = 0;
};

// The characters |found| ranks, those who offered the most first and of
// them, whoever got there first.
std::vector<Ranked> Ranking(const std::vector<RelayStore::Post>& found) {
  // The most each character offered, as older posts may not be gone yet.
  std::map<std::pair<std::string, uint32_t>, Offerings> most;
  for (const RelayStore::Post& post : found) {
    auto offerings = ReadOfferings(post);
    if (!offerings) {
      continue;
    }
    auto [kept, added] = most.try_emplace(
        {offerings->xuid, offerings->character_id}, *offerings);
    if (!added && offerings->score > kept->second.score) {
      kept->second = std::move(*offerings);
    }
  }
  std::vector<Ranked> ranking;
  for (auto& [character, offerings] : most) {
    ranking.push_back({std::move(offerings)});
  }
  std::sort(ranking.begin(), ranking.end(),
            [](const Ranked& a, const Ranked& b) {
              return a.offerings.score != b.offerings.score
                         ? a.offerings.score > b.offerings.score
                         : a.offerings.created_at < b.offerings.created_at;
            });
  for (size_t i = 0; i < ranking.size(); ++i) {
    Ranked& ranked = ranking[i];
    ranked.serial_rank = uint32_t(i + 1);
    ranked.rank = 1;
    if (i) {
      const Ranked& above = ranking[i - 1];
      ranked.rank =
          above.rank + (ranked.offerings.score < above.offerings.score ? 1 : 0);
    }
  }
  return ranking;
}

// What tells the game of |ranked|.
protobuf::Writer RankingData(const Ranked& ranked) {
  return protobuf::Writer()
      .Varint(1, ranked.offerings.player_id)
      .Varint(2, ranked.offerings.character_id)
      .Varint(3, ranked.serial_rank)
      .Varint(4, ranked.rank)
      .Varint(5, ranked.offerings.score)
      .Bytes(6, ranked.offerings.shown);
}

// What tells a challenger that the host numbered |player_id| with |xuid|
// turned them down in |area| and |cell| for |reason|, in a match of |mode|.
std::vector<uint8_t> MatchRefusal(uint64_t mode, uint32_t player_id,
                                  std::string_view xuid, uint64_t area,
                                  uint64_t cell, uint64_t reason) {
  return protobuf::Writer()
      .Varint(1, MatchPush(mode, kRejectMatchPush))
      .Varint(2, player_id)
      .String(3, xuid)
      .Varint(4, area)
      .Varint(5, cell)
      .Varint(6, mode)
      .Varint(7, reason)
      .bytes();
}

// What tells a challenger's server that the host with |xuid| turned them down
// in |area| and |cell| for |reason|, in a match of |mode|.
std::vector<uint8_t> MatchTurnedDown(const std::string& xuid, uint64_t mode,
                                     uint64_t area, uint64_t cell,
                                     uint64_t reason) {
  return protobuf::Writer()
      .Varint(1, PlayerId(xuid))
      .String(2, xuid)
      .Varint(3, area)
      .Varint(4, cell)
      .Varint(5, mode)
      .Varint(6, reason)
      .bytes();
}

// What tells a host that the player numbered |player_id| with |xuid| turned
// down their visit of |type| for |reason|.
std::vector<uint8_t> VisitRefusal(uint64_t type, uint32_t player_id,
                                  uint64_t reason, std::string_view xuid) {
  return protobuf::Writer()
      .Varint(1, VisitPush(type, kRejectVisitPush))
      .Varint(2, player_id)
      .Varint(3, reason)
      .String(4, xuid)
      .Varint(5, type)
      .bytes();
}

// What tells a summoner that the player numbered |player_id| with |xuid| didn't
// come with sign |id|, for |reason|, in |push|.
std::vector<uint8_t> SignRefusal(uint32_t push, uint32_t player_id, uint32_t id,
                                 uint64_t reason, std::string_view xuid) {
  return protobuf::Writer()
      .Varint(1, push)
      .Message(2, protobuf::Writer().Varint(1, player_id).Varint(2, id))
      .Varint(3, reason)
      .String(4, xuid)
      .bytes();
}

// What tells a player that sign |id| of the player numbered |player_id| with
// |xuid| is gone, in |push|.
std::vector<uint8_t> SignRemoval(uint32_t push, uint32_t player_id, uint32_t id,
                                 std::string_view xuid) {
  return protobuf::Writer()
      .Varint(1, push)
      .Varint(2, player_id)
      .Varint(3, id)
      .String(4, xuid)
      .bytes();
}

// What tells a summoner's server that the owner of sign |id|, with |xuid|,
// turned them away for |reason|.
std::vector<uint8_t> TurnedAway(const std::string& xuid, uint32_t id,
                                uint64_t reason) {
  return protobuf::Writer()
      .Varint(1, PlayerId(xuid))
      .String(2, xuid)
      .Varint(3, id)
      .Varint(4, reason)
      .bytes();
}

// A sign list request: the area, each cell with how many it takes and the
// signs, by player and number, that the game shows there, at most how many in
// all and whom they're for.
struct SignListRequest {
  struct Cell {
    uint64_t id = 0;
    size_t limit = 0;
    std::set<std::pair<uint32_t, uint32_t>> shown;
  };
  uint64_t area = 0;
  std::vector<Cell> cells;
  size_t limit = 0;
  uint64_t soul_memory = 0;
  // The god the host's name-engraved ring names, 0 without one.
  uint64_t ring = 0;
};

SignListRequest ReadSignList(std::span<const uint8_t> body) {
  SignListRequest list;
  const auto fields = protobuf::Parse(body);
  if (!fields) {
    return list;
  }
  for (const protobuf::Field& field : *fields) {
    if (field.number == 1) {
      list.area = field.value;
    } else if (field.number == 3) {
      list.limit = size_t(field.value);
    } else if (field.number == 4 && field.wire_type == 2) {
      list.soul_memory = Value(field.bytes, 12);
      list.ring = Value(field.bytes, 11);
    } else if (field.number == 2 && field.wire_type == 2) {
      const auto cell_fields = protobuf::Parse(field.bytes);
      if (!cell_fields) {
        continue;
      }
      SignListRequest::Cell cell;
      for (const protobuf::Field& cell_field : *cell_fields) {
        if (cell_field.number == 1) {
          cell.id = cell_field.value;
        } else if (cell_field.number == 3) {
          cell.limit = size_t(cell_field.value);
        } else if (cell_field.number == 2 && cell_field.wire_type == 2) {
          cell.shown.emplace(uint32_t(Value(cell_field.bytes, 1)),
                             uint32_t(Value(cell_field.bytes, 2)));
        }
      }
      list.cells.push_back(std::move(cell));
    }
  }
  return list;
}

// A list request: the area, at most how many in all and how many of each cell.
struct ListRequest {
  uint64_t area = 0;
  size_t limit = 0;
  std::map<uint64_t, uint64_t> cells;
};

ListRequest ReadList(std::span<const uint8_t> body) {
  ListRequest list;
  const auto fields = protobuf::Parse(body);
  if (!fields) {
    return list;
  }
  for (const protobuf::Field& field : *fields) {
    if (field.number == 1) {
      list.area = field.value;
    } else if (field.number == 2) {
      list.limit = size_t(field.value);
    } else if (field.number == 3 && field.wire_type == 2) {
      // A cell, then one count, or two that messages split by kind.
      const auto cell = protobuf::Parse(field.bytes);
      if (!cell) {
        continue;
      }
      uint64_t id = 0;
      uint64_t count = 0;
      for (const protobuf::Field& cell_field : *cell) {
        if (cell_field.number == 1) {
          id = cell_field.value;
        } else {
          count += cell_field.value;
        }
      }
      list.cells[id] += count;
    }
  }
  return list;
}

// What a list request asks the store for of |topic|.
RelayStore::Search ListSearch(std::string_view topic,
                              const ReliableRequest& request) {
  return {std::string(topic), std::to_string(ReadList(request.body).area), "",
          kHeldPerArea};
}

// What the store finds of the offerings, all of them unless it's those of
// |character| of the player |xuid| names.
RelayStore::Search OfferingsSearch(std::string character = {},
                                   std::string xuid = {}) {
  // No one rates offerings, and a character's newest post holds the most it
  // offered, so those before it make no difference.
  return {.topic = std::string(kOfferings),
          .area = std::move(character),
          .author = std::move(xuid),
          .posts_only = true};
}

}  // namespace

struct Frpg2Server::Entry {
  // The number clients know it by.
  uint32_t id = 0;
  // Who posted it.
  uint32_t player_id = 0;
  std::string xuid;
  uint64_t cell = 0;
  std::vector<uint8_t> request;
  uint32_t ratings = 0;
};

Frpg2Server::Frpg2Server(std::optional<RelayStore::Config> store,
                         std::function<uint64_t()> clock)
    : clock_(clock ? std::move(clock) : Now) {
  if (store) {
    store->limits = {{std::string(kOfferings), 1}};
    for (const auto& [topic, lifetime] : kLifetimes) {
      store->lifetimes.emplace(topic, lifetime);
    }
    store->playing = {std::string(kGhosts)};
    store_ = std::make_unique<RelayStore>(std::move(*store));
  }
  thread_ = std::jthread([this](std::stop_token stop) {
    threading::set_name("Title server");
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    while (true) {
      wake.wait_for(lock, stop, std::chrono::milliseconds(kTickMs),
                    [] { return false; });
      if (stop.stop_requested()) {
        break;
      }
      Tick();
    }
  });
}

Frpg2Server::~Frpg2Server() {
  thread_.request_stop();
  thread_.join();
}

void Frpg2Server::Receive(const std::shared_ptr<Client>& client, uint16_t port,
                          std::span<const uint8_t> datagram) {
  std::lock_guard lock(mutex_);
  now_ms_ = clock_();
  Player* player = nullptr;
  if (!IsPacket(datagram)) {
    if (datagram.size() < kGameHeaderSize + kTokenSize) {
      return;
    }
    uint64_t token = 0;
    for (size_t i = 0; i < kTokenSize; ++i) {
      token = token << 8 | datagram[kGameHeaderSize + i];
    }
    auto found = players_.find(token);
    if (found == players_.end()) {
      return;
    }
    found->second.used_ms = now_ms_;
    player = &found->second;
    size_t skip = kGameHeaderSize + kTokenSize;
    if (datagram[0] == 1) {
      skip += kXuidSize + kGamertagSize;
    }
    if (datagram.size() < skip) {
      return;
    }
    datagram = datagram.subspan(skip);
  }
  const auto key = std::make_pair(client.get(), port);
  auto found = links_.find(key);
  if (found == links_.end() || found->second.connection->closed()) {
    // Only a SYN opens one.
    if (datagram.size() < 6 || datagram[5] != 0x02) {
      return;
    }
    if (found != links_.end()) {
      links_.erase(found);
    }
    Link& link = links_[key];
    link.client = client;
    link.port = port;
    link.player = player;
    link.serial = ++links_opened_;
    ReliableUdpConnection::Handlers handlers;
    handlers.send = [&link](std::span<const uint8_t> packet) {
      link.client->Send(link.port, packet);
    };
    handlers.request = [this, &link](ReliableRequest request) {
      Answer(link, request);
    };
    link.connection = std::make_unique<ReliableUdpConnection>(
        std::move(handlers), uint16_t(random_()));
    found = links_.find(key);
  }
  found->second.connection->Receive(datagram, now_ms_);
}

void Frpg2Server::Tick() {
  std::lock_guard lock(mutex_);
  // Read under the lock, or a packet taken in between is newer.
  const uint64_t now_ms = now_ms_ = clock_();
  std::set<const Player*> playing;
  std::vector<Player*> left;
  for (auto it = links_.begin(); it != links_.end();) {
    it->second.connection->Tick(now_ms);
    if (it->second.connection->closed()) {
      if (it->second.player) {
        left.push_back(it->second.player);
      }
      it = links_.erase(it);
      continue;
    }
    playing.insert(it->second.player);
    ++it;
  }
  // The signs of players whose game left go with it, and whoever is summoning
  // with one hears that it's gone, which ends their summon. Not when the game
  // takes a sign down itself, as it does once it takes a summon.
  for (Player* player : left) {
    if (playing.contains(player)) {
      continue;
    }
    while (!player->signs.empty()) {
      const uint32_t id = player->signs.begin()->first;
      const Sign& sign = player->signs.begin()->second;
      if (sign.summoner) {
        store_->Send(player->xuid, *sign.summoner,
                     sign.mirror ? kMirrorSignRemoval : kSignRemoval,
                     protobuf::Writer()
                         .Varint(1, PlayerId(player->xuid))
                         .String(2, player->xuid)
                         .Varint(3, id)
                         .bytes());
      }
      TakeDown(*player, id);
      XELOGI("Title server: took down sign {:08X} of {}, who left", id,
             player->gamertag);
    }
    if (player->hosting) {
      StopHosting(*player);
      XELOGI("Title server: took down the arena match of {}, who left",
             player->gamertag);
    }
    // Nobody can invade them or have them visit any more.
    if (store_) {
      KeepPosted(*player, player->presence, kPlayers, std::nullopt, {});
      KeepPosted(*player, player->pool, kVisitors, std::nullopt, {});
    }
  }
  if (store_) {
    for (const RelayStore::Rating& rating : store_->TakeRatings()) {
      TellRated(rating, now_ms);
    }
    for (const RelayStore::Notice& notice : store_->TakeNotices()) {
      Deliver(notice, now_ms);
    }
    for (size_t i = 0; i < asked_.size();) {
      auto found = store_->Found(asked_[i].search);
      if (!found) {
        ++i;
        continue;
      }
      const Asked asked = std::move(asked_[i]);
      asked_.erase(asked_.begin() + i);
      for (const RelayStore::Post& post : *found) {
        if (post.topic == kBloodstains || post.topic == kMessages) {
          numbered_[{post.topic, ShortId(post.id)}] = {post, now_ms};
        }
      }
      if (Link* link = AskedOn(asked)) {
        AnswerFound(*link, *asked.request, *found);
      }
    }
    for (size_t i = 0; i < counting_.size();) {
      const auto total = store_->Counted(counting_[i].search);
      if (!total) {
        ++i;
        continue;
      }
      const Asked asked = std::move(counting_[i]);
      counting_.erase(counting_.begin() + i);
      if (Link* link = AskedOn(asked)) {
        TellDeaths(*link, *asked.request, *total);
      }
    }
    for (size_t i = 0; i < announcing_.size();) {
      if (!Gathered(announcing_[i])) {
        ++i;
        continue;
      }
      const Announcing announcing = std::move(announcing_[i]);
      announcing_.erase(announcing_.begin() + i);
      if (Link* link = AskedOn(announcing.asked)) {
        Announce(*link, *announcing.asked.request, announcing.world);
      }
    }
  }
  std::erase_if(players_, [&](const auto& entry) {
    return now_ms - entry.second.used_ms >= kTokenUnusedMs &&
           !playing.contains(&entry.second);
  });
  // What the game was shown so long ago that it's gone, whether or not the
  // game would still name it.
  std::erase_if(numbered_, [&](const auto& entry) {
    const auto lifetime = std::ranges::find_if(
        kLifetimes,
        [&](const auto& known) { return known.first == entry.first.first; });
    return lifetime != std::end(kLifetimes) &&
           now_ms - entry.second.shown_ms >=
               uint64_t(std::chrono::milliseconds(lifetime->second).count());
  });
}

void Frpg2Server::Answer(Link& link, const ReliableRequest& request) {
  switch (request.type) {
    case kQueryLoginServerInfo:
      // Signing in goes on at the port asked.
      Reply(link, request,
            protobuf::Writer().Varint(1, 1).Varint(3, link.port).bytes());
      break;
    case kGetServiceStatus:
      Reply(link, request,
            protobuf::Writer()
                .Varint(1, kServiceAvailable)
                .String(2, "")
                .bytes());
      break;
    case kSignIn: {
      if (request.body.size() < kXuidSize + kGamertagSize) {
        break;
      }
      const auto body = std::span(request.body);
      Player player{Text(body.first(kXuidSize)),
                    Text(body.subspan(kXuidSize, kGamertagSize)), now_ms_};
      uint64_t token;
      do {
        token = random_();
      } while (!token || players_.contains(token));
      XELOGI("Title server: {} ({}) signed in", player.gamertag, player.xuid);
      if (store_) {
        store_->SignIn(player.xuid);
        // For the numbers the game knows its messages by.
        asked_.push_back(
            {store_->Start({std::string(kMessages), "", player.xuid}), {}});
      }
      players_[token] = std::move(player);
      std::vector<uint8_t> reply;
      Append(reply, token, 8);
      // An address and port that go unused.
      Append(reply, 0x7F000001, 4);
      Append(reply, 0, 2);
      Append(reply, uint16_t(link.port + 1), 2);
      for (uint32_t limit : kGameServerLimits) {
        Append(reply, limit, 4);
      }
      Reply(link, request, reply);
      break;
    }
    case kWaitForUserLogin: {
      // The player's own ID string, as it was asked, and a number for the
      // player.
      const auto fields = protobuf::Parse(request.body);
      const protobuf::Field* id = fields ? protobuf::Find(*fields, 1) : nullptr;
      if (!id || !link.player) {
        break;
      }
      Reply(link, request,
            protobuf::Writer()
                .Bytes(1, id->bytes)
                .Varint(2, PlayerId(link.player->xuid))
                .bytes());
      break;
    }
    case kUpdateLoginPlayerCharacter: {
      // 0 asks for a number, the time so none comes back once its character
      // is deleted.
      const auto asked = uint32_t(Value(request.body, 1));
      const uint32_t id =
          asked ? asked
                : uint32_t(
                      std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count());
      XELOGI("Title server: the game logged in character {}, asked for {}", id,
             asked);
      if (link.player) {
        link.player->character_id = id;
      }
      Reply(link, request, protobuf::Writer().Varint(1, id).bytes());
      break;
    }
    case kGetAnnounceMessageList:
      if (!store_) {
        Announce(link, request, {});
        break;
      }
      // The newest message and bloodstain, taken back or not.
      announcing_.push_back(
          {{store_->Start({std::string(kGhosts)}),
            {link.client.get(), link.port},
            link.serial,
            request},
           store_->Start({std::string(kMessages), "", "", 1, true}),
           store_->Start({std::string(kBloodstains), "", "", 1, true}),
           store_->Count(kDeaths),
           store_->Count(kAwestones)});
      break;
    case kUpdatePlayerStatus:
      if (link.player) {
        if (!link.player->status) {
          link.player->status.emplace();
        }
        ReadStatus(request.body, *link.player->status);
        Present(link);
      }
      Reply(link, request, {});
      break;
    case kUpdatePlayerCharacter:
      if (link.player && link.player->character != request.body) {
        link.player->character = request.body;
        XELOGI("Title server: the player's character is {} bytes",
               Bytes(request.body, 2).size());
      }
      Reply(link, request, {});
      break;
    case kGetLoginPlayerCharacter: {
      const auto player_id = uint32_t(Value(request.body, 1));
      const auto character = Character(player_id);
      if (character.empty()) {
        XELOGI("Title server: no character of player {:08X} to send",
               player_id);
      } else {
        XELOGI("Title server: sent the character of player {:08X}, {} bytes",
               player_id, Bytes(character, 2).size());
      }
      Reply(link, request,
            protobuf::Writer()
                .Varint(1, player_id)
                .Varint(2, Value(character, 1))
                .Bytes(3, Bytes(character, 2))
                .bytes());
      break;
    }
    case kNotifyDeath:
      XELOGI("Title server: the player died in area {}",
             Value(request.body, 1));
      if (store_ && link.player) {
        store_->Add(link.player->xuid, kDeaths, 1);
      }
      Reply(link, request, {});
      break;
    case kNotifyOfflineDeathCount: {
      const uint64_t count = Value(request.body, 1);
      XELOGI("Title server: the player's offline deaths came to {}", count);
      if (store_ && link.player && count) {
        store_->Add(link.player->xuid, kDeaths, count);
      }
      Reply(link, request, {});
      break;
    }
    case kGetTotalDeathCount:
      if (!store_) {
        TellDeaths(link, request, 0);
        break;
      }
      counting_.push_back({store_->Count(kDeaths),
                           {link.client.get(), link.port},
                           link.serial,
                           request});
      break;
    case kRegisterPowerStoneData:
      if (!link.player) {
        Reply(link, request, {});
        break;
      }
      // What the character offered before, which this adds to.
      Ask(link, request,
          OfferingsSearch(std::to_string(Value(request.body, 1)),
                          link.player->xuid));
      break;
    case kGetPowerStoneRanking:
    case kGetPowerStoneMyRanking:
    case kGetPowerStoneRankingRecordCount:
      Ask(link, request, OfferingsSearch());
      break;
    case kNotifyRingBell: {
      // A belfry bell rung in a dead host's world. Whom it rings for is a
      // pure guess, as the game doesn't say and the server that chose is
      // gone: only the belfries' own maps play the bell, and other maps may
      // keep it for the next time the player enters one, so it goes to the
      // players in the ringer's area alone, the narrowest choice that fits.
      const uint64_t area = Value(request.body, 1);
      XELOGI("Title server: a bell rang in the player's world in area {}",
             area);
      if (store_ && link.player) {
        store_->SendToArea(
            link.player->xuid, std::to_string(area), kBell,
            protobuf::Writer().Varint(1, PlayerId(link.player->xuid)).bytes());
      }
      Reply(link, request, {});
      break;
    }
    case kNotifyKillEnemy:
    case kNotifyJoinGuestPlayer:
    case kNotifyLeaveGuestPlayer:
    case kNotifyJoinSession:
    case kNotifyLeaveSession:
      Reply(link, request, {});
      break;
    case kNotifyDisconnectSession:
      XELOGI("Title server: the game lost its connection to player {:08X}",
             Value(request.body, 1));
      Reply(link, request, {});
      break;
    case kRemoveBloodMessage: {
      const auto id = uint32_t(Value(request.body, 3));
      const RelayStore::Post* message = Numbered(kMessages, id);
      if (link.player && message &&
          store_->Remove(link.player->xuid, *message)) {
        numbered_.erase({std::string(kMessages), id});
        XELOGI("Title server: removed message {:08X}", id);
      } else {
        XELOGI("Title server: no message {:08X} of the player's to remove", id);
      }
      Reply(link, request, {});
      break;
    }
    case kReentryBloodMessage:
      XELOGI("Title server: the player still has message {:08X}",
             uint32_t(Value(request.body, 3)));
      Reply(link, request, {});
      break;
    case kCreateBloodstain:
      // Not answered.
      Post(link, kBloodstains, request);
      break;
    case kGetBloodstainList:
      Ask(link, request, ListSearch(kBloodstains, request));
      break;
    case kGetDeadingGhost: {
      // The ghost of how a bloodstain's player died.
      const uint64_t id = Value(request.body, 3);
      const RelayStore::Post* post = Numbered(kBloodstains, uint32_t(id));
      const auto entry = post ? ReadEntry(*post) : std::nullopt;
      if (entry) {
        XELOGI("Title server: sent the ghost of bloodstain {:08X}, {} bytes",
               id, Bytes(entry->request, 4).size());
      } else {
        XELOGI("Title server: no bloodstain {:08X} to send the ghost of", id);
      }
      Reply(link, request,
            protobuf::Writer()
                .Varint(1, Value(request.body, 1))
                .Varint(2, Value(request.body, 2))
                .Varint(3, id)
                .Bytes(4, entry ? Bytes(entry->request, 4)
                                : std::vector<uint8_t>())
                .bytes());
      break;
    }
    case kCreateGhostData:
      Post(link, kGhosts, request);
      if (link.player) {
        link.player->ghost = request;
        link.player->moved = true;
      }
      Reply(link, request, {});
      break;
    case kGetGhostDataList:
      // The game posts ghosts only as players move, and asks for them more
      // often than they last, so this keeps those standing still in sight.
      if (link.player && !link.player->moved && link.player->ghost &&
          Value(link.player->ghost->body, 1) == Value(request.body, 1)) {
        XELOGI(
            "Title server: the player stands still, posting their last "
            "ghost again");
        Post(link, kGhosts, *link.player->ghost);
      }
      if (link.player) {
        link.player->moved = false;
      }
      Ask(link, request, ListSearch(kGhosts, request));
      break;
    case kCreateBloodMessage:
      Reply(
          link, request,
          protobuf::Writer()
              .Varint(1, Post(link, kMessages, request, Bytes(request.body, 4)))
              .bytes());
      break;
    case kGetBloodMessageList:
      Ask(link, request, ListSearch(kMessages, request));
      break;
    case kEvaluateBloodMessage: {
      const uint64_t id = Value(request.body, 3);
      const RelayStore::Post* message = Numbered(kMessages, uint32_t(id));
      if (link.player && message &&
          store_->Rate(link.player->xuid,
                       std::to_string(link.player->character_id), *message)) {
        XELOGI("Title server: rated message {:08X} as character {}", id,
               link.player->character_id);
      } else {
        XELOGI("Title server: no message {:08X} to rate", id);
      }
      Reply(link, request, {});
      break;
    }
    case kGetBloodMessageEvaluation: {
      const uint64_t id = Value(request.body, 3);
      const RelayStore::Post* message = Numbered(kMessages, uint32_t(id));
      const uint32_t ratings = message ? message->ratings : 0;
      XELOGI("Title server: message {:08X} has {} ratings", id, ratings);
      Reply(link, request,
            protobuf::Writer().Varint(1, id).Varint(2, ratings).bytes());
      break;
    }
    case kCreateSign:
    case kCreateMirrorSign: {
      // Numbered here, so the number stays as it's posted again.
      const bool mirror = request.type == kCreateMirrorSign;
      uint32_t id = 0;
      if (link.player) {
        do {
          id = uint32_t(random_()) & 0x7FFFFFFF;
        } while (!id || link.player->signs.contains(id));
        Sign& sign = link.player->signs[id];
        sign.request = request.body;
        sign.mirror = mirror;
        PostSign(*link.player, id, sign, kFirstSignLifetimeMs);
        if (mirror) {
          XELOGI(
              "Title server: the player placed mirror knight sign {:08X}, {} "
              "bytes of player data",
              id, Bytes(request.body, 2).size());
        } else {
          XELOGI(
              "Title server: the player placed sign {:08X} of type {} in area "
              "{}, {} bytes of player data",
              id, Value(request.body, 5), Value(request.body, 1),
              Bytes(request.body, 3).size());
        }
      }
      Reply(link, request, protobuf::Writer().Varint(1, id).bytes());
      break;
    }
    case kUpdateSign:
    case kUpdateMirrorSign: {
      // Before posting, since the game waits for it to start toward the next
      // one.
      Reply(link, request, {});
      const auto id = uint32_t(
          Value(request.body, request.type == kUpdateMirrorSign ? 1 : 2));
      if (!link.player) {
        break;
      }
      const auto sign = link.player->signs.find(id);
      if (sign == link.player->signs.end()) {
        XELOGI("Title server: no sign {:08X} of the player's to keep up", id);
        break;
      }
      KeepUp(*link.player, id, sign->second);
      break;
    }
    case kRemoveSign:
    case kRemoveMirrorSign: {
      const auto id = uint32_t(
          Value(request.body, request.type == kRemoveMirrorSign ? 1 : 2));
      if (link.player && TakeDown(*link.player, id)) {
        XELOGI("Title server: took down sign {:08X}", id);
      } else {
        XELOGI("Title server: no sign {:08X} of the player's to take down", id);
      }
      Reply(link, request, {});
      break;
    }
    case kGetSignList:
      Ask(link, request,
          {std::string(kSigns), std::to_string(Value(request.body, 1)), "",
           kHeldPerArea});
      break;
    case kGetMirrorSignList:
      Ask(link, request, {std::string(kMirrorSigns), "", "", kHeldPerArea});
      break;
    case kSummonSign:
    case kSummonMirrorSign: {
      // The game waits for the reply, and hears what came of it later.
      Reply(link, request, {});
      const bool mirror = request.type == kSummonMirrorSign;
      const auto sign = Bytes(request.body, mirror ? 1 : 2);
      const auto owner = uint32_t(Value(sign, 1));
      const auto id = uint32_t(Value(sign, 2));
      const auto player_data = Bytes(request.body, mirror ? 2 : 3);
      const RelayStore::Post* post =
          Numbered(mirror ? kMirrorSigns : kSigns, id);
      const auto entry = post ? ReadEntry(*post) : std::nullopt;
      if (link.player && entry && entry->player_id == owner &&
          store_->Send(link.player->xuid, post->author,
                       mirror ? kMirrorSummon : kSummon,
                       protobuf::Writer()
                           .Varint(1, PlayerId(link.player->xuid))
                           .String(2, link.player->xuid)
                           .Varint(3, id)
                           .Bytes(4, player_data)
                           .bytes())) {
        link.player->summoning.emplace(post->author, id);
        XELOGI(
            "Title server: asked {} to come with sign {:08X}, {} bytes of "
            "player data",
            entry->xuid, id, player_data.size());
      } else {
        XELOGI("Title server: no sign {:08X} to summon with", id);
        link.connection->Push(
            SignRefusal(mirror ? kPushRejectMirrorSign : kPushRejectSign, owner,
                        id, kSignHasDisappeared, entry ? entry->xuid : ""),
            now_ms_);
      }
      break;
    }
    case kRejectSign:
    case kRejectMirrorSign: {
      const auto id = uint32_t(Value(request.body, 2));
      const uint64_t reason = Value(request.body, 3);
      XELOGI(
          "Title server: the game turned the summon with sign {:08X} down, "
          "reason {}",
          id, reason);
      if (link.player) {
        const auto sign = link.player->signs.find(id);
        if (sign != link.player->signs.end() && sign->second.summoner) {
          store_->Send(
              link.player->xuid, *sign->second.summoner,
              sign->second.mirror ? kMirrorSummonRefusal : kSummonRefusal,
              TurnedAway(link.player->xuid, id, reason));
          sign->second.summoner.reset();
        }
      }
      Reply(link, request, {});
      break;
    }
    case kGetRightMatchingArea:
      Ask(link, request, {std::string(kPlayers)});
      break;
    case kGetVisitorList: {
      const uint64_t type = Value(request.body, 5);
      if (type == kRatVisit) {
        Ask(link, request,
            {std::string(kPlayers), std::to_string(Value(request.body, 1))});
      } else {
        Ask(link, request, {std::string(kVisitors), std::to_string(type)});
      }
      break;
    }
    case kVisit: {
      // The game waits for the reply, and hears what came of it later.
      Reply(link, request, {});
      const uint64_t type = Value(request.body, 3);
      const auto player_id = uint32_t(Value(request.body, 4));
      const RelayStore::Post* visitor = Numbered(kVisitors, player_id);
      const auto presence = visitor ? ReadPresence(*visitor) : std::nullopt;
      if (presence && link.player &&
          store_->Send(link.player->xuid, visitor->author, kVisiting,
                       protobuf::Writer()
                           .Varint(1, PlayerId(link.player->xuid))
                           .String(2, link.player->xuid)
                           .Varint(3, type)
                           .Varint(4, Value(request.body, 1))
                           .Varint(5, Value(request.body, 2))
                           .Bytes(6, Bytes(request.body, 5))
                           .bytes())) {
        link.player->visiting = std::pair(visitor->author, type);
        XELOGI("Title server: asked {} to visit the player, type {}",
               presence->xuid, type);
      } else {
        XELOGI("Title server: no player {:08X} to visit the player, type {}",
               player_id, type);
        link.connection->Push(
            VisitRefusal(type, player_id, 0, presence ? presence->xuid : ""),
            now_ms_);
      }
      break;
    }
    case kRejectVisit: {
      const auto host = uint32_t(Value(request.body, 1));
      const uint64_t reason = Value(request.body, 2);
      XELOGI("Title server: the game turned host {:08X} down, reason {}", host,
             reason);
      if (const auto from = hosts_.find(host);
          link.player && from != hosts_.end()) {
        store_->Send(link.player->xuid, from->second.first, kVisitRefusal,
                     protobuf::Writer()
                         .Varint(1, PlayerId(link.player->xuid))
                         .String(2, link.player->xuid)
                         .Varint(3, from->second.second)
                         .Varint(4, reason)
                         .bytes());
        hosts_.erase(from);
      }
      Reply(link, request, {});
      break;
    }
    case kRegisterQuickMatch:
      XELOGI(
          "Title server: the player hosts an arena match in area {}, mode {}",
          Value(request.body, 1), Value(request.body, 4));
      if (link.player) {
        if (!link.player->hosting) {
          link.player->hosting.emplace();
        }
        link.player->hosting->request = request.body;
        Host(*link.player);
      }
      Reply(link, request, {});
      break;
    case kUpdateQuickMatch:
      if (link.player && link.player->hosting) {
        Host(*link.player);
      }
      Reply(link, request, {});
      break;
    case kUnregisterQuickMatch:
      if (link.player && link.player->hosting) {
        StopHosting(*link.player);
        XELOGI("Title server: the player stopped hosting an arena match");
      }
      Reply(link, request, {});
      break;
    case kSearchQuickMatch:
      Ask(link, request,
          {std::string(kMatches), std::to_string(Value(request.body, 1))});
      break;
    case kJoinQuickMatch: {
      // The game waits for the reply, and hears what came of it later.
      Reply(link, request, {});
      const uint64_t area = Value(request.body, 1);
      const uint64_t cell = Value(request.body, 2);
      const auto host = uint32_t(Value(request.body, 3));
      const uint64_t mode = Value(request.body, 4);
      const RelayStore::Post* post = Numbered(kMatches, host);
      const auto match = post ? ReadMatch(*post) : std::nullopt;
      if (match && link.player &&
          store_->Send(link.player->xuid, post->author, kMatchJoin,
                       protobuf::Writer()
                           .Varint(1, PlayerId(link.player->xuid))
                           .String(2, link.player->xuid)
                           .Varint(3, mode)
                           .Varint(4, area)
                           .Varint(5, cell)
                           .bytes())) {
        link.player->joining = std::pair(post->author, mode);
        XELOGI("Title server: asked {} to take the player on, mode {}",
               match->xuid, mode);
      } else {
        XELOGI("Title server: no arena match of player {:08X} to join, mode {}",
               host, mode);
        link.connection->Push(
            MatchRefusal(mode, host, match ? match->xuid : "", area, cell, 0),
            now_ms_);
      }
      break;
    }
    case kRejectQuickMatch: {
      const auto challenger = uint32_t(Value(request.body, 3));
      const uint64_t reason = Value(request.body, 4);
      XELOGI("Title server: the game turned challenger {:08X} down, reason {}",
             challenger, reason);
      if (const auto to = challengers_.find(challenger);
          link.player && to != challengers_.end()) {
        store_->Send(link.player->xuid, to->second.first, kMatchRefusal,
                     MatchTurnedDown(link.player->xuid, to->second.second,
                                     Value(request.body, 1),
                                     Value(request.body, 2), reason));
        challengers_.erase(to);
      }
      Reply(link, request, {});
      break;
    }
    case kGetBreakInTargetList:
      Ask(link, request,
          {std::string(kPlayers), std::to_string(Value(request.body, 1))});
      break;
    case kBreakInTarget: {
      // The game waits for the reply, and hears what came of it later.
      Reply(link, request, {});
      const auto player_id = uint32_t(Value(request.body, 3));
      const uint64_t type = Value(request.body, 4);
      const RelayStore::Post* target = Numbered(kPlayers, player_id);
      const auto presence = target ? ReadPresence(*target) : std::nullopt;
      if (presence && link.player &&
          store_->Send(link.player->xuid, target->author, kInvasion,
                       protobuf::Writer()
                           .Varint(1, PlayerId(link.player->xuid))
                           .String(2, link.player->xuid)
                           .Varint(3, type)
                           .Varint(4, Value(request.body, 1))
                           .Varint(5, Value(request.body, 2))
                           .Varint(6, link.player->status
                                          ? link.player->status->soul_memory
                                          : 0)
                           .bytes())) {
        link.player->invading = std::pair(target->author, type);
        XELOGI("Title server: asked {} to let the player invade, type {}",
               presence->xuid, type);
      } else {
        XELOGI("Title server: no player {:08X} to invade, type {}", player_id,
               type);
        link.connection->Push(
            Refusal(type, player_id, presence ? presence->xuid : ""), now_ms_);
      }
      break;
    }
    case kRejectBreakInTarget: {
      const auto invader = uint32_t(Value(request.body, 1));
      XELOGI("Title server: the game turned invader {:08X} away, reason {}",
             invader, Value(request.body, 2));
      if (const auto from = invaders_.find(invader);
          link.player && from != invaders_.end()) {
        store_->Send(link.player->xuid, from->second.first, kRefusal,
                     protobuf::Writer()
                         .Varint(1, PlayerId(link.player->xuid))
                         .String(2, link.player->xuid)
                         .Varint(3, from->second.second)
                         .bytes());
        invaders_.erase(from);
      }
      Reply(link, request, {});
      break;
    }
    case kSendMessageToPlayers: {
      // Only invaders and challengers let through hear from the player, and
      // only what lets them in, since their games take whatever comes.
      const auto to = uint32_t(Value(request.body, 1));
      const auto message = Bytes(request.body, 2);
      const auto push = Value(message, 1);
      const auto invader = invaders_.find(to);
      const auto challenger = challengers_.find(to);
      if (link.player && invader != invaders_.end() &&
          push == BreakInPush(invader->second.second, kAllowPush)) {
        store_->Send(link.player->xuid, invader->second.first, kAllowance,
                     message);
        XELOGI("Title server: let invader {:08X} in with {} bytes", to,
               message.size());
      } else if (link.player && challenger != challengers_.end() &&
                 LetsJoin(push)) {
        store_->Send(link.player->xuid, challenger->second.first,
                     kMatchAllowance, message);
        challengers_.erase(challenger);
        XELOGI("Title server: let challenger {:08X} join with {} bytes", to,
               message.size());
      } else {
        XELOGI("Title server: kept push {:04X} for {:08X}", push, to);
      }
      Reply(link, request, {});
      break;
    }
    default:
      XELOGI("Title server: nothing answers request {:04X} of {} bytes",
             request.type, request.body.size());
      break;
  }
}

void Frpg2Server::Ask(Link& link, const ReliableRequest& request,
                      const RelayStore::Search& search) {
  if (!store_) {
    AnswerFound(link, request, {});
    return;
  }
  asked_.push_back({store_->Start(search),
                    {link.client.get(), link.port},
                    link.serial,
                    request});
}

Frpg2Server::Link* Frpg2Server::AskedOn(const Asked& asked) {
  const auto link = links_.find(asked.link);
  // Not on a link that replaced the one asked on.
  if (!asked.request || link == links_.end() ||
      link->second.serial != asked.link_serial) {
    return nullptr;
  }
  return &link->second;
}

void Frpg2Server::TellDeaths(Link& link, const ReliableRequest& request,
                             uint64_t total) {
  XELOGI("Title server: every player's deaths come to {}", total);
  Reply(link, request,
        protobuf::Writer()
            .Varint(1, std::min<uint64_t>(total, UINT32_MAX))
            .bytes());
}

void Frpg2Server::AnswerFound(Link& link, const ReliableRequest& request,
                              const std::vector<RelayStore::Post>& found) {
  const ListRequest list = ReadList(request.body);
  protobuf::Writer reply;
  switch (request.type) {
    case kGetBreakInTargetList: {
      const uint64_t area = Value(request.body, 1);
      const auto most = size_t(Value(request.body, 3));
      const uint64_t soul_memory = Value(Bytes(request.body, 4), 12);
      const uint64_t type = Value(request.body, 5);
      reply.Varint(1, area).Varint(2, Value(request.body, 2));
      // The newest of each player, who may not be gone from older posts yet.
      std::vector<std::pair<Presence, const RelayStore::Post*>> players;
      std::set<std::string> seen;
      for (const RelayStore::Post& post : found) {
        auto presence = ReadPresence(post);
        if (presence && seen.insert(presence->xuid).second &&
            (!link.player || presence->xuid != link.player->xuid) &&
            MayInvade(type, presence->soul_memory, presence->sin,
                      soul_memory)) {
          players.emplace_back(std::move(*presence), &post);
        }
      }
      std::shuffle(players.begin(), players.end(), random_);
      if (players.size() > most) {
        players.resize(most);
      }
      for (const auto& [presence, post] : players) {
        numbered_[{std::string(kPlayers), presence.player_id}] = {*post,
                                                                  now_ms_};
        reply.Message(3, protobuf::Writer()
                             .Varint(1, presence.player_id)
                             .String(2, presence.xuid));
      }
      XELOGI(
          "Title server: listed {} players to invade of the {} found in "
          "area {}, type {}, covenant {}",
          players.size(), found.size(), area, type,
          Value(Bytes(request.body, 4), 6));
      break;
    }
    case kSearchQuickMatch: {
      const auto most = size_t(Value(request.body, 4));
      const uint64_t mode = Value(request.body, 5);
      // The newest of each other host of the mode. Arenas take on anyone, in
      // any of the area's arenas.
      std::vector<std::pair<Match, const RelayStore::Post*>> matches;
      std::set<std::string> seen;
      for (const RelayStore::Post& post : found) {
        auto match = ReadMatch(post);
        if (match && seen.insert(match->xuid).second && match->mode == mode &&
            (!link.player || match->xuid != link.player->xuid)) {
          matches.emplace_back(std::move(*match), &post);
        }
      }
      std::shuffle(matches.begin(), matches.end(), random_);
      if (matches.size() > most) {
        matches.resize(most);
      }
      for (const auto& [match, post] : matches) {
        numbered_[{std::string(kMatches), match.player_id}] = {*post, now_ms_};
        reply.Message(1, protobuf::Writer()
                             .Varint(1, match.player_id)
                             .Varint(2, match.area)
                             .Varint(3, match.cell)
                             .Bytes(4, match.matching)
                             .String(5, match.xuid));
      }
      XELOGI(
          "Title server: listed {} arena matches of the {} found in area {}, "
          "mode {}",
          matches.size(), found.size(), Value(request.body, 1), mode);
      break;
    }
    case kGetVisitorList: {
      const uint64_t type = Value(request.body, 5);
      const uint64_t cell = Value(request.body, 2);
      const auto matching = Bytes(request.body, 4);
      reply.Varint(1, Value(request.body, 1)).Varint(2, cell);
      // The newest of each player, who may not be gone from older posts yet.
      std::vector<std::pair<Presence, const RelayStore::Post*>> visitors;
      std::set<std::string> seen;
      for (const RelayStore::Post& post : found) {
        auto presence = ReadPresence(post);
        if (presence && seen.insert(presence->xuid).second &&
            (!link.player || presence->xuid != link.player->xuid) &&
            (type != kRatVisit || presence->activity_area == cell) &&
            InRange(kVisitRanges, type, Value(matching, 12),
                    Value(matching, 11), presence->soul_memory)) {
          visitors.emplace_back(std::move(*presence), &post);
        }
      }
      std::shuffle(visitors.begin(), visitors.end(), random_);
      if (visitors.size() > Value(request.body, 3)) {
        visitors.resize(size_t(Value(request.body, 3)));
      }
      for (const auto& [presence, post] : visitors) {
        numbered_[{std::string(kVisitors), presence.player_id}] = {*post,
                                                                   now_ms_};
        reply.Message(3, protobuf::Writer()
                             .Varint(1, presence.player_id)
                             .String(2, presence.xuid));
      }
      XELOGI("Title server: listed {} visitors of the {} found, type {}",
             visitors.size(), found.size(), type);
      break;
    }
    case kGetMirrorSignList: {
      const auto matching = Bytes(request.body, 2);
      const auto signs = NewestSigns(link, kMirrorSigns, found);
      std::vector<const Entry*> picked;
      for (const auto& [key, entry] : signs) {
        if (InRange(kSignRanges, kMirrorSignType, Value(matching, 12),
                    Value(matching, 11), Value(Bytes(entry.request, 1), 12))) {
          picked.push_back(&entry);
        }
      }
      std::shuffle(picked.begin(), picked.end(), random_);
      if (picked.size() > Value(request.body, 1)) {
        picked.resize(size_t(Value(request.body, 1)));
      }
      for (const Entry* entry : picked) {
        reply.Message(2, protobuf::Writer()
                             .Message(1, protobuf::Writer()
                                             .Varint(1, entry->player_id)
                                             .Varint(2, entry->id))
                             .Varint(2, 0)
                             .Bytes(3, Bytes(entry->request, 1))
                             .Bytes(4, Bytes(entry->request, 2))
                             .String(5, entry->xuid)
                             .Varint(6, 0)
                             .Varint(7, kMirrorSignType));
      }
      XELOGI("Title server: sent {} mirror knight signs of the {} found",
             picked.size(), signs.size());
      break;
    }
    case kGetSignList: {
      const SignListRequest asked = ReadSignList(request.body);
      const auto signs = NewestSigns(link, kSigns, found);
      size_t left = asked.limit;
      size_t sent = 0;
      size_t kept = 0;
      size_t gone = 0;
      for (const SignListRequest::Cell& cell : asked.cells) {
        std::vector<const Entry*> picked;
        for (const auto& [key, entry] : signs) {
          // Only those whose ring names the same god as the host's, or who
          // wear none when the host doesn't, since the game shows no others.
          const auto matching = Bytes(entry.request, 2);
          if (entry.cell == cell.id && Value(matching, 11) == asked.ring &&
              InRange(kSignRanges, Value(entry.request, 5), asked.soul_memory,
                      asked.ring != 0, Value(matching, 12))) {
            picked.push_back(&entry);
          }
        }
        std::shuffle(picked.begin(), picked.end(), random_);
        // Those the game shows first, so it keeps them.
        std::stable_partition(picked.begin(), picked.end(), [&](auto entry) {
          return cell.shown.contains({entry->player_id, entry->id});
        });
        size_t take = std::min(left, cell.limit ? cell.limit : left);
        for (const Entry* entry : picked) {
          if (!take) {
            break;
          }
          --take;
          --left;
          const auto number = protobuf::Writer()
                                  .Varint(1, entry->player_id)
                                  .Varint(2, entry->id);
          if (cell.shown.contains({entry->player_id, entry->id})) {
            reply.Message(1, number);
            ++kept;
            continue;
          }
          reply.Message(2, protobuf::Writer()
                               .Message(1, number)
                               .Varint(2, Value(entry->request, 1))
                               .Bytes(3, Bytes(entry->request, 2))
                               .Bytes(4, Bytes(entry->request, 3))
                               .String(5, entry->xuid)
                               .Varint(6, entry->cell)
                               .Varint(7, Value(entry->request, 5)));
          ++sent;
        }
        // Those gone from the relays, which the game would show on, but for
        // the player's own.
        for (const auto& [player_id, id] : cell.shown) {
          if (signs.contains({player_id, id}) ||
              (link.player && player_id == PlayerId(link.player->xuid))) {
            continue;
          }
          const RelayStore::Post* post = Numbered(kSigns, id);
          const auto entry = post ? ReadEntry(*post) : std::nullopt;
          link.connection->Push(SignRemoval(kPushRemoveSign, player_id, id,
                                            entry ? entry->xuid : ""),
                                now_ms_);
          ++gone;
        }
      }
      XELOGI(
          "Title server: sent {} new and {} shown signs of the {} found in "
          "area {}, told of {} gone",
          sent, kept, signs.size(), asked.area, gone);
      break;
    }
    case kGetRightMatchingArea: {
      const size_t tier = Tier(Value(Bytes(request.body, 1), 12));
      // The newest of each other player, counted where they are.
      std::set<std::string> seen;
      std::map<uint64_t, uint64_t> areas;
      for (const RelayStore::Post& post : found) {
        const auto presence = ReadPresence(post);
        if (!presence || !seen.insert(presence->xuid).second ||
            (link.player && presence->xuid == link.player->xuid)) {
          continue;
        }
        const size_t other = Tier(presence->soul_memory);
        if (std::max(tier, other) - std::min(tier, other) <=
            kMatchingAreaTiers) {
          ++areas[std::strtoull(post.area.c_str(), nullptr, 10)];
        }
      }
      for (const auto& [area, players] : areas) {
        reply.Group(1, protobuf::Writer().Varint(1, area).Varint(2, players));
      }
      XELOGI("Title server: told of players near the player in {} areas",
             areas.size());
      break;
    }
    case kRegisterPowerStoneData: {
      if (!link.player) {
        break;
      }
      const auto character = uint32_t(Value(request.body, 1));
      const uint64_t count = Value(request.body, 2);
      uint64_t score = count;
      for (const RelayStore::Post& post : found) {
        const auto offerings = ReadOfferings(post);
        if (offerings && offerings->xuid == link.player->xuid &&
            offerings->character_id == character) {
          score = std::max(score, offerings->score + count);
        }
      }
      score = std::min<uint64_t>(score, UINT32_MAX);
      XELOGI("Title server: character {} offered {} more, {} Awestones in all",
             character, count, score);
      if (store_) {
        store_->Publish(
            link.player->xuid, kOfferings, std::to_string(character),
            OfferingsData({PlayerId(link.player->xuid), link.player->xuid,
                           character, uint32_t(score),
                           Bytes(request.body, 3)}));
        store_->Add(link.player->xuid, kAwestones, count);
      }
      break;
    }
    case kGetPowerStoneRanking: {
      const uint64_t first = std::max<uint64_t>(Value(request.body, 1), 1);
      const uint64_t most = Value(request.body, 2);
      const auto ranking = Ranking(found);
      size_t listed = 0;
      for (uint64_t i = first - 1; i < ranking.size() && listed < most; ++i) {
        reply.Message(1, RankingData(ranking[i]));
        ++listed;
      }
      XELOGI(
          "Title server: listed {} of the {} characters ranked, from rank {} "
          "on",
          listed, ranking.size(), first);
      break;
    }
    case kGetPowerStoneMyRanking: {
      const auto character = uint32_t(Value(request.body, 1));
      const std::string xuid = link.player ? link.player->xuid : "";
      const auto ranking = Ranking(found);
      const auto mine = std::find_if(
          ranking.begin(), ranking.end(), [&](const Ranked& ranked) {
            return ranked.offerings.xuid == xuid &&
                   ranked.offerings.character_id == character;
          });
      if (mine != ranking.end()) {
        XELOGI("Title server: character {} ranks {} having offered {}",
               character, mine->rank, mine->offerings.score);
        reply.Message(1, RankingData(*mine));
      } else {
        XELOGI("Title server: character {} isn't ranked", character);
        reply.Message(1, RankingData({{xuid.empty() ? 0 : PlayerId(xuid), xuid,
                                       character}}));
      }
      break;
    }
    case kGetPowerStoneRankingRecordCount: {
      const size_t ranked = Ranking(found).size();
      XELOGI("Title server: {} characters are ranked", ranked);
      reply.Varint(1, ranked);
      break;
    }
    case kGetBloodstainList:
      for (const Entry& entry :
           Pick(link, kBloodstains, found, list.area, list.cells, list.limit)) {
        reply.Message(1, protobuf::Writer()
                             .Varint(1, list.area)
                             .Varint(2, entry.cell)
                             .Varint(3, entry.id)
                             .Bytes(4, Bytes(entry.request, 3)));
      }
      break;
    case kGetGhostDataList:
      reply.Varint(1, list.area);
      for (const Entry& entry :
           Pick(link, kGhosts, found, list.area, list.cells, list.limit)) {
        reply.Message(2, protobuf::Writer()
                             .Varint(1, entry.cell)
                             .Varint(2, entry.id)
                             .Bytes(3, Bytes(entry.request, 3)));
      }
      break;
    case kGetBloodMessageList:
      reply.Varint(1, list.area);
      for (const Entry& entry :
           Pick(link, kMessages, found, list.area, list.cells, list.limit)) {
        reply.Message(2, protobuf::Writer()
                             .Varint(1, entry.player_id)
                             .Varint(2, Value(entry.request, 3))
                             .Varint(3, entry.id)
                             .Varint(4, entry.ratings)
                             .Bytes(5, Bytes(entry.request, 4))
                             .String(6, entry.xuid)
                             .Varint(7, entry.cell));
      }
      break;
  }
  Reply(link, request, reply.bytes());
}

std::optional<Frpg2Server::Entry> Frpg2Server::ReadEntry(
    const RelayStore::Post& post) {
  const auto fields = protobuf::Parse(post.data);
  if (!fields) {
    return std::nullopt;
  }
  const protobuf::Field* request = protobuf::Find(*fields, 1);
  const protobuf::Field* player_id = protobuf::Find(*fields, 2);
  const protobuf::Field* xuid = protobuf::Find(*fields, 3);
  if (!request || !player_id || !xuid) {
    return std::nullopt;
  }
  // Signs are numbered by their owner's server, the same in each post of one.
  const bool sign = post.topic == kSigns || post.topic == kMirrorSigns;
  Entry entry;
  entry.id = sign ? uint32_t(Value(post.data, 4)) : ShortId(post.id);
  if (!entry.id) {
    return std::nullopt;
  }
  entry.player_id = uint32_t(player_id->value);
  entry.xuid.assign(xuid->bytes.begin(), xuid->bytes.end());
  entry.request.assign(request->bytes.begin(), request->bytes.end());
  // What a message shows is its message data, so a seal can't be shown with
  // other words.
  if (!post.shown.empty() && post.shown != Bytes(entry.request, 4)) {
    return std::nullopt;
  }
  entry.cell = Value(entry.request, sign ? 4 : 2);
  entry.ratings = post.ratings;
  return entry;
}

uint32_t Frpg2Server::Post(const Link& link, std::string_view topic,
                           const ReliableRequest& request,
                           std::span<const uint8_t> shown) {
  const auto fields = protobuf::Parse(request.body);
  const protobuf::Field* area = fields ? protobuf::Find(*fields, 1) : nullptr;
  if (!store_ || !area || !link.player) {
    return 0;
  }
  const auto post =
      store_->Publish(link.player->xuid, topic, std::to_string(area->value),
                      protobuf::Writer()
                          .Bytes(1, request.body)
                          .Varint(2, PlayerId(link.player->xuid))
                          .String(3, link.player->xuid)
                          .bytes(),
                      shown);
  if (!post) {
    XELOGW("Title server: {} has no key to post with", link.player->xuid);
    return 0;
  }
  XELOGI("Title server: posted a {} of {} bytes", topic, request.body.size());
  const uint32_t id = ShortId(post->id);
  if (topic != kGhosts) {
    numbered_[{std::string(topic), id}] = {*post, now_ms_};
  }
  return id;
}

std::vector<Frpg2Server::Entry> Frpg2Server::Pick(
    const Link& link, std::string_view topic,
    std::vector<RelayStore::Post> posts, uint64_t area,
    const std::map<uint64_t, uint64_t>& cells, size_t limit) {
  std::shuffle(posts.begin(), posts.end(), random_);
  std::vector<Entry> picked;
  std::map<uint64_t, uint64_t> taken;
  // Why the others weren't sent.
  size_t own = 0;
  size_t elsewhere = 0;
  size_t full = 0;
  for (const RelayStore::Post& post : posts) {
    if (picked.size() >= limit) {
      break;
    }
    auto entry = ReadEntry(post);
    if (!entry) {
      continue;
    }
    // A player's own are in the world already.
    if (link.player && entry->xuid == link.player->xuid) {
      ++own;
      continue;
    }
    if (!cells.empty()) {
      const auto cell = cells.find(entry->cell);
      if (cell == cells.end()) {
        ++elsewhere;
        continue;
      }
      if (taken[entry->cell] >= cell->second) {
        ++full;
        continue;
      }
    }
    ++taken[entry->cell];
    picked.push_back(std::move(*entry));
  }
  XELOGI(
      "Title server: sent {} of the {} {} posts found in area {}, {} cells "
      "asked ({} the player's, {} in other cells, {} over a cell's count)",
      picked.size(), posts.size(), topic, area, cells.size(), own, elsewhere,
      full);
  return picked;
}

std::vector<uint8_t> Frpg2Server::Character(uint32_t player_id) const {
  for (const auto& [token, player] : players_) {
    if (PlayerId(player.xuid) == player_id && !player.character.empty()) {
      return player.character;
    }
  }
  // The newest post of their signs.
  const RelayStore::Post* newest = nullptr;
  for (const auto& [key, shown] : numbered_) {
    const RelayStore::Post& post = shown.post;
    const auto entry = key.first == kSigns ? ReadEntry(post) : std::nullopt;
    if (entry && entry->player_id == player_id &&
        (!newest || post.created_at > newest->created_at)) {
      newest = &post;
    }
  }
  return newest ? Bytes(newest->data, 5) : std::vector<uint8_t>();
}

const RelayStore::Post* Frpg2Server::Numbered(std::string_view topic,
                                              uint32_t id) const {
  const auto found = numbered_.find({std::string(topic), id});
  return found == numbered_.end() ? nullptr : &found->second.post;
}

void Frpg2Server::TellRated(const RelayStore::Rating& rating, uint64_t now_ms) {
  const uint32_t id = ShortId(rating.post);
  if (const auto message = numbered_.find({std::string(kMessages), id});
      message != numbered_.end()) {
    message->second.post.ratings =
        std::max(message->second.post.ratings, rating.ratings);
  }
  // The store names raters, not their XUIDs.
  const std::string rater = fmt::format("0x{:016X}", rating.rater);
  const auto push = protobuf::Writer()
                        .Varint(1, kPushEvaluateBloodMessage)
                        .Varint(2, PlayerId(rater))
                        .Varint(3, id)
                        .String(4, rater)
                        .bytes();
  for (auto& [key, link] : links_) {
    if (link.player && link.player->xuid == rating.author) {
      link.connection->Push(push, now_ms);
      XELOGI("Title server: told {} someone rated message {:08X}",
             link.player->gamertag, id);
    }
  }
}

void Frpg2Server::ReadStatus(std::span<const uint8_t> body, Status& status) {
  const auto bytes = Bytes(body, 1);
  const auto all = protobuf::Parse(bytes);
  if (!all) {
    return;
  }
  const protobuf::Field* location = protobuf::Find(*all, 1);
  if (const auto fields =
          location ? protobuf::Parse(location->bytes) : std::nullopt) {
    Take(*fields, 1, status.area);
    Take(*fields, 3, status.activity_area);
  }
  const protobuf::Field* player = protobuf::Find(*all, 2);
  if (const auto fields =
          player ? protobuf::Parse(player->bytes) : std::nullopt) {
    Take(*fields, 7, status.resting);
    Take(*fields, 11, status.warded);
    Take(*fields, 19, status.soul_memory);
  }
  if (const auto fields =
          player ? protobuf::Parse(player->bytes) : std::nullopt) {
    Take(*fields, 3, status.covenant);
  }
  const protobuf::Field* used = protobuf::Find(*all, 3);
  if (const auto fields = used ? protobuf::Parse(used->bytes) : std::nullopt) {
    Take(*fields, 4, status.guardian_seal);
    Take(*fields, 5, status.bell_keeper_seal);
  }
  const protobuf::Field* stats = protobuf::Find(*all, 4);
  if (const auto fields =
          stats ? protobuf::Parse(stats->bytes) : std::nullopt) {
    Take(*fields, 3, status.sin);
  }
}

std::optional<uint64_t> Frpg2Server::Status::Pool() const {
  if (!activity_area) {
    return std::nullopt;
  }
  if (covenant == kBlueSentinels && guardian_seal) {
    return 0;
  }
  if (covenant == kBellKeepers && bell_keeper_seal) {
    return 1;
  }
  return std::nullopt;
}

void Frpg2Server::Present(Link& link) {
  Player& player = *link.player;
  if (!store_) {
    return;
  }
  const Status& status = *player.status;
  const std::string area = std::to_string(status.area);
  // For bells rung there.
  store_->Enter(player.xuid, area);
  const auto data =
      PresenceData({status.soul_memory, PlayerId(player.xuid), player.xuid,
                    status.sin, status.activity_area});
  const bool invadable = status.Invadable();
  const bool was_invadable = player.presence.post.has_value();
  if (KeepPosted(player, player.presence, kPlayers,
                 invadable ? std::optional(area) : std::nullopt, data)) {
    XELOGI("Title server: the player can be invaded in area {}", area);
  } else if (was_invadable && !invadable) {
    XELOGI("Title server: the player can't be invaded now");
  }
  const auto pool = status.Pool();
  const bool was_pooled = player.pool.post.has_value();
  if (KeepPosted(player, player.pool, kVisitors,
                 pool ? std::optional(std::to_string(*pool)) : std::nullopt,
                 data)) {
    XELOGI("Title server: hosts may have the player visit, type {}", *pool);
  } else if (was_pooled && !pool) {
    XELOGI("Title server: hosts can't have the player visit now");
  }
}

bool Frpg2Server::KeepPosted(Player& player, Posted& posted,
                             std::string_view topic,
                             const std::optional<std::string>& area,
                             const std::vector<uint8_t>& data) {
  if (area && posted.post && posted.post->area == *area &&
      posted.post->data == data &&
      now_ms_ - posted.posted_ms < kPresentEveryMs) {
    return false;
  }
  const bool moved = !posted.post || !area || posted.post->area != *area;
  if (posted.post) {
    store_->Remove(player.xuid, *posted.post);
    posted.post.reset();
  }
  if (!area) {
    return false;
  }
  posted.post = store_->Publish(player.xuid, topic, *area, data);
  posted.posted_ms = now_ms_;
  return posted.post && moved;
}

void Frpg2Server::Host(Player& player) {
  if (!store_) {
    return;
  }
  const auto& request = player.hosting->request;
  const uint64_t area = Value(request, 1);
  KeepPosted(
      player, player.hosting->posted, kMatches, std::to_string(area),
      MatchData({PlayerId(player.xuid), player.xuid, area, Value(request, 2),
                 Bytes(request, 3), Value(request, 4)}));
}

void Frpg2Server::StopHosting(Player& player) {
  if (store_) {
    KeepPosted(player, player.hosting->posted, kMatches, std::nullopt, {});
  }
  player.hosting.reset();
}

std::map<std::pair<uint32_t, uint32_t>, Frpg2Server::Entry>
Frpg2Server::NewestSigns(const Link& link, std::string_view topic,
                         const std::vector<RelayStore::Post>& found) {
  std::map<std::pair<uint32_t, uint32_t>, Entry> signs;
  for (const RelayStore::Post& post : found) {
    auto entry = ReadEntry(post);
    if (!entry || post.topic != topic ||
        (link.player && entry->xuid == link.player->xuid)) {
      continue;
    }
    const std::pair key(entry->player_id, entry->id);
    if (signs.try_emplace(key, std::move(*entry)).second) {
      numbered_[{std::string(topic), key.second}] = {post, now_ms_};
    }
  }
  return signs;
}

void Frpg2Server::PostSign(Player& player, uint32_t id, Sign& sign,
                           uint64_t lifetime_ms) {
  if (!store_) {
    return;
  }
  auto post =
      store_->Publish(player.xuid, sign.mirror ? kMirrorSigns : kSigns,
                      sign.mirror ? "" : std::to_string(Value(sign.request, 1)),
                      protobuf::Writer()
                          .Bytes(1, sign.request)
                          .Varint(2, PlayerId(player.xuid))
                          .String(3, player.xuid)
                          .Varint(4, id)
                          .Bytes(5, player.character)
                          .bytes(),
                      {}, std::chrono::seconds((lifetime_ms + 500) / 1000));
  if (!post) {
    XELOGW("Title server: {} has no key to post with", player.xuid);
    return;
  }
  // After the new post, so searches find one of them in between.
  if (sign.post) {
    store_->Remove(player.xuid, *sign.post);
  }
  sign.post = std::move(post);
  sign.expires_ms = now_ms_ + lifetime_ms;
}

void Frpg2Server::KeepUp(Player& player, uint32_t id, Sign& sign) {
  const uint64_t since_ms = sign.kept_ms ? now_ms_ - sign.kept_ms : 0;
  sign.kept_ms = now_ms_;
  // When the next heartbeat should have come, with time to spare.
  const uint64_t due_ms = since_ms ? since_ms * 3 / 2 : kFirstSignLifetimeMs;
  if (sign.post && sign.expires_ms > now_ms_ + due_ms) {
    XELOGI("Title server: the game kept sign {:08X} up {} ms after it last did",
           id, since_ms);
    return;
  }
  const uint64_t lifetime_ms =
      std::clamp(due_ms, kShortestSignLifetimeMs, kLongestSignLifetimeMs);
  PostSign(player, id, sign, lifetime_ms);
  XELOGI(
      "Title server: the game kept sign {:08X} up {}, posted it again for {} s",
      id,
      since_ms ? fmt::format("{} ms after it last did", since_ms)
               : "for the first time",
      (lifetime_ms + 500) / 1000);
}

bool Frpg2Server::TakeDown(Player& player, uint32_t id) {
  const auto sign = player.signs.find(id);
  if (sign == player.signs.end()) {
    return false;
  }
  if (sign->second.post) {
    store_->Remove(player.xuid, *sign->second.post);
  }
  player.signs.erase(sign);
  return true;
}

void Frpg2Server::Deliver(const RelayStore::Notice& notice, uint64_t now_ms) {
  // The game that last reached the server, as one that started again can
  // leave a connection behind for a while.
  Link* to = nullptr;
  for (auto& [key, link] : links_) {
    if (link.player && link.player->xuid == notice.to &&
        (!to || link.player->used_ms >= to->player->used_ms)) {
      to = &link;
    }
  }
  if (notice.topic == kAllowance) {
    // Only from whom the player asked, once.
    const auto& invading = to ? to->player->invading : std::nullopt;
    if (invading && invading->first == notice.from &&
        Value(notice.data, 1) == BreakInPush(invading->second, kAllowPush)) {
      to->player->invading.reset();
      to->connection->Push(notice.data, now_ms);
      XELOGI("Title server: {:08X} let the player invade",
             Value(notice.data, 2));
    }
    return;
  }
  if (notice.topic == kBell) {
    const Status* status =
        to && to->player->status ? &*to->player->status : nullptr;
    // Still in the area.
    if (status && notice.area == std::to_string(status->area)) {
      // What the push holds is a pure guess too, as the game only checks that
      // its fields are there: the ringer and the area, as other pushes name
      // them, and the request's bytes, which are always empty.
      to->connection->Push(protobuf::Writer()
                               .Varint(1, kPushRingBell)
                               .Varint(2, Value(notice.data, 1))
                               .Varint(3, status->area)
                               .Bytes(4, {})
                               .bytes(),
                           now_ms);
      XELOGI("Title server: player {:08X} rang a bell in area {}",
             Value(notice.data, 1), status->area);
    }
    return;
  }
  if (notice.topic == kMatchAllowance) {
    // Only from whom the player asked, once.
    const auto& joining = to ? to->player->joining : std::nullopt;
    if (joining && joining->first == notice.from &&
        LetsJoin(Value(notice.data, 1))) {
      to->player->joining.reset();
      to->connection->Push(notice.data, now_ms);
      XELOGI("Title server: {:08X} let the player join", Value(notice.data, 2));
    }
    return;
  }
  const auto xuid = Bytes(notice.data, 2);
  const std::string from(xuid.begin(), xuid.end());
  if (notice.topic == kMatchJoin) {
    const auto challenger = uint32_t(Value(notice.data, 1));
    const uint64_t mode = Value(notice.data, 3);
    const Hosting* hosting =
        to && to->player->hosting ? &*to->player->hosting : nullptr;
    if (hosting && Value(hosting->request, 4) == mode) {
      challengers_[challenger] = std::pair(notice.from, mode);
      to->connection->Push(protobuf::Writer()
                               .Varint(1, MatchPush(mode, kJoinMatchPush))
                               .Varint(2, challenger)
                               .String(3, from)
                               .Varint(4, Value(hosting->request, 1))
                               .Varint(5, Value(hosting->request, 2))
                               .Varint(6, mode)
                               .bytes(),
                           now_ms);
      XELOGI("Title server: {} asks to take the player on, mode {}", from,
             mode);
    } else {
      XELOGI("Title server: turned challenger {} down, mode {}", from, mode);
      store_->Send(notice.to, notice.from, kMatchRefusal,
                   MatchTurnedDown(notice.to, mode, Value(notice.data, 4),
                                   Value(notice.data, 5), 0));
    }
    return;
  }
  if (notice.topic == kMatchRefusal) {
    // Only from whom the player asked, once.
    const auto& joining = to ? to->player->joining : std::nullopt;
    if (joining && joining->first == notice.from) {
      to->player->joining.reset();
      to->connection->Push(
          MatchRefusal(Value(notice.data, 5), uint32_t(Value(notice.data, 1)),
                       from, Value(notice.data, 3), Value(notice.data, 4),
                       Value(notice.data, 6)),
          now_ms);
      XELOGI("Title server: {} turned the player down", from);
    }
    return;
  }
  if (notice.topic == kVisiting) {
    const uint64_t type = Value(notice.data, 3);
    const auto host = uint32_t(Value(notice.data, 1));
    const Status* status =
        to && to->player->status ? &*to->player->status : nullptr;
    // Still where the host found them.
    if (status &&
        (type == kRatVisit ? status->Invadable() &&
                                 status->activity_area == Value(notice.data, 5)
                           : status->Pool() == type)) {
      hosts_[host] = std::pair(notice.from, type);
      to->connection->Push(protobuf::Writer()
                               .Varint(1, VisitPush(type, kVisitorPush))
                               .Varint(2, host)
                               .String(3, from)
                               .Bytes(4, Bytes(notice.data, 6))
                               .Varint(5, type)
                               .Varint(6, Value(notice.data, 4))
                               .Varint(7, Value(notice.data, 5))
                               .bytes(),
                           now_ms);
      XELOGI("Title server: {} has the player visit, type {}", from, type);
    } else {
      XELOGI("Title server: turned host {} down, type {}", from, type);
      store_->Send(notice.to, notice.from, kVisitRefusal,
                   protobuf::Writer()
                       .Varint(1, PlayerId(notice.to))
                       .String(2, notice.to)
                       .Varint(3, type)
                       .Varint(4, 0)
                       .bytes());
    }
    return;
  }
  if (notice.topic == kVisitRefusal) {
    // Only from whom the player asked, once.
    const auto& visiting = to ? to->player->visiting : std::nullopt;
    if (visiting && visiting->first == notice.from) {
      to->player->visiting.reset();
      to->connection->Push(
          VisitRefusal(Value(notice.data, 3), uint32_t(Value(notice.data, 1)),
                       Value(notice.data, 4), from),
          now_ms);
      XELOGI("Title server: {} didn't visit the player", from);
    }
    return;
  }
  if (notice.topic == kSummon || notice.topic == kMirrorSummon) {
    const bool mirror = notice.topic == kMirrorSummon;
    const auto id = uint32_t(Value(notice.data, 3));
    Sign* sign = nullptr;
    if (to) {
      const auto found = to->player->signs.find(id);
      if (found != to->player->signs.end() && found->second.mirror == mirror) {
        sign = &found->second;
      }
    }
    if (sign && !sign->summoner) {
      sign->summoner = notice.from;
      to->connection->Push(
          protobuf::Writer()
              .Varint(1, mirror ? kPushSummonMirrorSign : kPushSummonSign)
              .Varint(2, Value(notice.data, 1))
              .Varint(3, id)
              .Bytes(4, Bytes(notice.data, 4))
              .String(5, from)
              .bytes(),
          now_ms);
      XELOGI("Title server: {} summons the player with sign {:08X}", from, id);
    } else {
      store_->Send(notice.to, notice.from,
                   mirror ? kMirrorSummonRefusal : kSummonRefusal,
                   TurnedAway(notice.to, id,
                              sign ? kSignAlreadyUsed : kSignHasDisappeared));
      XELOGI("Title server: turned {} away from sign {:08X}", from, id);
    }
    return;
  }
  if (notice.topic == kSignRemoval || notice.topic == kMirrorSignRemoval) {
    // Only of the sign the player is summoning with.
    const auto id = uint32_t(Value(notice.data, 3));
    if (to && to->player->summoning == std::pair(notice.from, id)) {
      to->player->summoning.reset();
      to->connection->Push(
          SignRemoval(notice.topic == kMirrorSignRemoval ? kPushRemoveMirrorSign
                                                         : kPushRemoveSign,
                      uint32_t(Value(notice.data, 1)), id, from),
          now_ms);
      XELOGI("Title server: {} left with sign {:08X} before coming", from, id);
    }
    return;
  }
  if (notice.topic == kSummonRefusal || notice.topic == kMirrorSummonRefusal) {
    // Only from whom the player asked, once.
    const auto id = uint32_t(Value(notice.data, 3));
    if (to && to->player->summoning == std::pair(notice.from, id)) {
      to->player->summoning.reset();
      to->connection->Push(SignRefusal(notice.topic == kMirrorSummonRefusal
                                           ? kPushRejectMirrorSign
                                           : kPushRejectSign,
                                       uint32_t(Value(notice.data, 1)), id,
                                       Value(notice.data, 4), from),
                           now_ms);
      XELOGI("Title server: {} didn't come with sign {:08X}", from, id);
    }
    return;
  }
  if (notice.topic == kRefusal) {
    // Only from whom the player tried to invade.
    const auto& invading = to ? to->player->invading : std::nullopt;
    if (invading && invading->first == notice.from) {
      to->player->invading.reset();
      to->connection->Push(
          Refusal(Value(notice.data, 3), uint32_t(Value(notice.data, 1)), from),
          now_ms);
      XELOGI("Title server: {} turned the player away", from);
    }
    return;
  }
  if (notice.topic != kInvasion) {
    return;
  }
  const auto invader = uint32_t(Value(notice.data, 1));
  const uint64_t type = Value(notice.data, 3);
  const uint64_t area = Value(notice.data, 4);
  const Status* status =
      to && to->player->status ? &*to->player->status : nullptr;
  if (status && status->Invadable() && status->area == area &&
      MayInvade(type, status->soul_memory, status->sin,
                Value(notice.data, 6))) {
    invaders_[invader] = std::pair(notice.from, type);
    to->connection->Push(protobuf::Writer()
                             .Varint(1, BreakInPush(type, kTargetPush))
                             .Varint(2, invader)
                             .String(3, from)
                             .Varint(4, type)
                             .Varint(5, area)
                             .Varint(6, Value(notice.data, 5))
                             .bytes(),
                         now_ms);
    XELOGI("Title server: let {} invade the player, type {}", from, type);
    return;
  }
  XELOGI("Title server: turned invader {} away, type {}", from, type);
  store_->Send(notice.to, notice.from, kRefusal,
               protobuf::Writer()
                   .Varint(1, PlayerId(notice.to))
                   .String(2, notice.to)
                   .Varint(3, type)
                   .bytes());
}

bool Frpg2Server::Gathered(Announcing& announcing) {
  World& world = announcing.world;
  if (auto& id = announcing.asked.search) {
    if (auto found = store_->Found(id)) {
      world.ghosts = std::move(*found);
      id = 0;
    }
  }
  const auto newest = [&](RelayStore::SearchId& id,
                          std::optional<int64_t>& time) {
    if (auto found = id ? store_->Found(id) : std::nullopt) {
      for (const RelayStore::Post& post : *found) {
        time = std::max(time.value_or(post.created_at), post.created_at);
      }
      id = 0;
    }
  };
  newest(announcing.messages, world.message);
  newest(announcing.bloodstains, world.bloodstain);
  const auto count = [&](RelayStore::SearchId& id, uint64_t& total) {
    if (auto counted = id ? store_->Counted(id) : std::nullopt) {
      total = *counted;
      id = 0;
    }
  };
  count(announcing.deaths, world.deaths);
  count(announcing.awestones, world.awestones);
  return !announcing.asked.search && !announcing.messages &&
         !announcing.bloodstains && !announcing.deaths && !announcing.awestones;
}

void Frpg2Server::Announce(Link& link, const ReliableRequest& request,
                           const World& world) {
  const auto now = std::chrono::system_clock::now();
  const auto today = std::chrono::floor<std::chrono::days>(now);
  const std::chrono::year_month_day date(today);
  const std::chrono::hh_mm_ss time(
      std::chrono::floor<std::chrono::seconds>(now - today));
  const auto item = protobuf::Writer()
                        .Varint(1, 1)
                        .Varint(2, 0)
                        .Varint(3, 1)
                        .String(4, "Welcome!")
                        .String(5, Announcement(link, world))
                        .Message(6, protobuf::Writer()
                                        .Varint(1, int(date.year()))
                                        .Varint(2, unsigned(date.month()))
                                        .Varint(3, unsigned(date.day()))
                                        .Varint(4, time.hours().count())
                                        .Varint(5, time.minutes().count())
                                        .Varint(6, time.seconds().count())
                                        .Varint(7, 0));
  // News, then notices.
  Reply(link, request,
        protobuf::Writer()
            .Message(1, protobuf::Writer().Message(1, item))
            .Message(2, protobuf::Writer())
            .bytes());
}

std::string Frpg2Server::Announcement(const Link& link, const World& world) {
  // Lines are broken by hand, the game doesn't wrap them.
  if (!store_) {
    return "This is the Dark Souls II server built into Xenia Edge, running on "
           "this PC.\n\n"
           "It isn't connected to the internet, so you won't see what other\n"
           "players leave and nobody sees yours. Set network_transport to\n"
           "tunnel to share messages, bloodstains and ghosts with other\n"
           "Xenia Edge players.";
  }
  std::string state =
      fmt::format("Player deaths: {}\nAwestones offered: {}",
                  Grouped(world.deaths), Grouped(world.awestones));
  if (world.message) {
    state += "\nLast message: " + Ago(*world.message);
  }
  if (world.bloodstain) {
    state += "\nLast bloodstain: " + Ago(*world.bloodstain);
  }
  const std::string whereabouts = Whereabouts(link, world.ghosts);
  return "This Dark Souls II online server is built into Xenia Edge, which\n"
         "emulates its functionality locally while storing all world data\n"
         "in Nostr relays. This makes it possible to run the game in\n"
         "online mode with full connectivity with other Dark Souls II\n"
         "players using the same emulator. All multi-player functionality\n"
         "is emulated as faithfully as possible given the limitation of\n"
         "not having access to the original official server, so some\n"
         "deviations from original behavior are to be expected.\n\n"
         "Summons, invasions, messages and ratings, bloodstains, and all\n"
         "the lesser known esoteric pvp features should work much as they\n"
         "did when the official server was still available, based on\n"
         "reverse engineering information still available now that it\n"
         "is gone.\n\n"
         "World stats:\n\n" +
         state + (whereabouts.empty() ? "" : "\n\n" + whereabouts) +
         "\n\nHave a lot of fun!";
}

std::string Frpg2Server::Whereabouts(
    const Link& link, const std::vector<RelayStore::Post>& ghosts) {
  std::map<std::string, std::set<std::string>> players;
  for (const RelayStore::Post& post : ghosts) {
    const auto entry = ReadEntry(post);
    if (entry && (!link.player || entry->xuid != link.player->xuid)) {
      players[post.area].insert(entry->xuid);
    }
  }
  if (players.empty()) {
    return {};
  }
  std::vector<std::pair<size_t, std::string>> areas;
  for (const auto& [area, who] : players) {
    const uint64_t id = std::strtoull(area.c_str(), nullptr, 10);
    const auto name =
        std::find_if(std::begin(kAreaNames), std::end(kAreaNames),
                     [&](const auto& known) { return known.first == id; });
    areas.emplace_back(who.size(), name != std::end(kAreaNames)
                                       ? std::string(name->second)
                                       : "area " + area);
  }
  // The busiest first.
  std::sort(areas.begin(), areas.end(), [](const auto& a, const auto& b) {
    return a.first != b.first ? a.first > b.first : a.second < b.second;
  });
  std::string text = fmt::format("Players seen in the last {} minutes:\n",
                                 kGhostLifetime.count());
  size_t line = 0;
  for (size_t i = 0; i < areas.size(); ++i) {
    const std::string item =
        fmt::format("{} ({}){}", areas[i].second, areas[i].first,
                    i + 1 < areas.size() ? "," : "");
    if (line && line + 1 + item.size() > kLineLength) {
      text += '\n';
      line = 0;
    } else if (line) {
      text += ' ';
      ++line;
    }
    text += item;
    line += item.size();
  }
  return text;
}

void Frpg2Server::Reply(Link& link, const ReliableRequest& request,
                        std::span<const uint8_t> body) {
  link.connection->Reply(request, body, now_ms_);
}

}  // namespace xe::net::title_servers
