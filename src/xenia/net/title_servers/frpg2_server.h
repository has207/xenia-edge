/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_TITLE_SERVERS_FRPG2_SERVER_H_
#define XENIA_NET_TITLE_SERVERS_FRPG2_SERVER_H_

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "xenia/net/title_servers/relay_store.h"
#include "xenia/net/title_servers/reliable_udp.h"
#include "xenia/net/xnet.h"

namespace xe::net::title_servers {

// Outside the server class, as clang can't use the default member initializers
// of its nested types within it, where std::optional needs them.
namespace frpg2 {

// What the game tells of where the player is and whether they can be
// invaded.
struct Status {
  uint64_t area = 0;
  // Where online play goes on, 0 where none does.
  uint64_t activity_area = 0;
  // At a bonfire.
  bool resting = false;
  // Burning an effigy keeps invaders out for a while.
  bool warded = false;
  uint64_t soul_memory = 0;
  // What blue eye orbs find.
  uint64_t sin = 0;
  uint64_t covenant = 0;
  // Seals that let covenants pull the player into others' worlds.
  bool guardian_seal = false;
  bool bell_keeper_seal = false;

  bool Invadable() const {
    return area && activity_area && !resting && !warded;
  }
  // The type of the visits hosts may have the player make, from a pool of
  // their covenant: blue sentinels' or bell keepers'.
  std::optional<uint64_t> Pool() const;
};
// What a player is posted as while it holds, and when it was posted.
struct Posted {
  std::optional<RelayStore::Post> post;
  uint64_t posted_ms = 0;
};
// An arena match a player hosts, what registered it and its post.
struct Hosting {
  std::vector<uint8_t> request;
  Posted posted;
};

}  // namespace frpg2

// FromSoftware's online service for titles on its Frpg2 protocol. A client
// signs in on one port, which hands it a token and the port of the game
// server, the next one, where it then plays. What players leave in the world
// for others goes through a relay store of |store|, without which they find
// nothing, and so do invasions, which the target's server lets through only
// while its player can be invaded, and summon signs, which last as long as
// the game keeps them up.
class Frpg2Server final : public TitleServer {
 public:
  // |clock| tells the milliseconds of a steady clock, for tests.
  explicit Frpg2Server(std::optional<RelayStore::Config> store = std::nullopt,
                       std::function<uint64_t()> clock = {});
  ~Frpg2Server() override;

  std::string_view name() const override { return "Dark Souls II"; }
  void Receive(const std::shared_ptr<Client>& client, uint16_t port,
               std::span<const uint8_t> datagram) override;

 private:
  using Status = frpg2::Status;
  using Posted = frpg2::Posted;
  using Hosting = frpg2::Hosting;

  // A summon sign the player placed, posted again as the game keeps it up.
  struct Sign {
    // What placed it.
    std::vector<uint8_t> request;
    std::optional<RelayStore::Post> post;
    // When the post expires, and when the game last kept the sign up, 0
    // before it first did.
    uint64_t expires_ms = 0;
    uint64_t kept_ms = 0;
    // Whose server asked to summon the player with it, until the game
    // answers.
    std::optional<nostr::PublicKey> summoner;
    // One the Looking Glass Knight summons with, from any area.
    bool mirror = false;
  };
  struct Player {
    std::string xuid;
    std::string gamertag;
    // When it signed in or last reached the game server.
    uint64_t used_ms = 0;
    // The last ghost the game posted, and whether it posted one since it last
    // asked for ghosts.
    std::optional<ReliableRequest> ghost;
    bool moved = false;
    std::optional<Status> status;
    // What tells invaders where the player is, and hosts that they may
    // visit.
    Posted presence;
    Posted pool;
    // Whom the player asked to let them invade and with which type of
    // invasion, until they answer.
    std::optional<std::pair<nostr::PublicKey, uint64_t>> invading;
    // What the game last told of the player's character, which their signs
    // show.
    std::vector<uint8_t> character;
    // The number of the character the game logged in, which rates messages.
    uint32_t character_id = 0;
    // By the number clients know them by.
    std::map<uint32_t, Sign> signs;
    // Whose sign the player asked to summon with and its number, until
    // they're turned away.
    std::optional<std::pair<nostr::PublicKey, uint32_t>> summoning;
    // Whom the player asked to visit and with which type of visit, until
    // they're turned away.
    std::optional<std::pair<nostr::PublicKey, uint64_t>> visiting;
    // The arena match the player hosts, until they give it up.
    std::optional<Hosting> hosting;
    // Whose arena match the player asked to join and its mode, until they're
    // let in or turned down.
    std::optional<std::pair<nostr::PublicKey, uint64_t>> joining;
  };
  struct Link {
    std::shared_ptr<Client> client;
    uint16_t port = 0;
    std::unique_ptr<ReliableUdpConnection> connection;
    // The player a game server link signed in as.
    Player* player = nullptr;
    // Which link it is, as one opened later can take a closed one's place.
    uint64_t serial = 0;
  };
  // A search of the store, and the request on a link that waits for it.
  struct Asked {
    RelayStore::SearchId search = 0;
    std::pair<Client*, uint16_t> link{};
    uint64_t link_serial = 0;
    std::optional<ReliableRequest> request;
  };
  // A post the game knows by number and when the server last showed it.
  struct Shown {
    RelayStore::Post post;
    uint64_t shown_ms = 0;
  };
  // What an announcement tells of the world.
  struct World {
    // Where others' ghosts are.
    std::vector<RelayStore::Post> ghosts;
    uint64_t deaths = 0;
    uint64_t awestones = 0;
    // When the newest of each was posted, if any is left.
    std::optional<int64_t> message;
    std::optional<int64_t> bloodstain;
  };
  // An announcement waiting for the searches for what it tells, each 0 once
  // what it found is in |world|.
  struct Announcing {
    // Finds the ghosts.
    Asked asked;
    RelayStore::SearchId messages = 0;
    RelayStore::SearchId bloodstains = 0;
    RelayStore::SearchId deaths = 0;
    RelayStore::SearchId awestones = 0;
    World world;
  };

  // A post as a request made it.
  struct Entry;

  // Sends again what wasn't acknowledged, drops closed connections and answers
  // what searches found, on a thread of the server's own.
  void Tick();
  // Under the lock, as are those below.
  void Answer(Link& link, const ReliableRequest& request);
  // Answers |request| with what the store finds of |search| once it does, at
  // once with nothing without a store.
  void Ask(Link& link, const ReliableRequest& request,
           const RelayStore::Search& search);
  void AnswerFound(Link& link, const ReliableRequest& request,
                   const std::vector<RelayStore::Post>& found);
  // The link |asked| waits on, null once it's gone or its connection was
  // replaced.
  Link* AskedOn(const Asked& asked);
  // Answers |request| with |total| deaths of every player.
  void TellDeaths(Link& link, const ReliableRequest& request, uint64_t total);
  // Posts |request| under |topic| in the area it names, showing |shown|,
  // returns the number clients know the post by.
  uint32_t Post(const Link& link, std::string_view topic,
                const ReliableRequest& request,
                std::span<const uint8_t> shown = {});
  // Up to |limit| of |posts| that other players posted under |topic| in
  // |area|, at random, and only as many of each cell as |cells| asks unless
  // it's empty.
  std::vector<Entry> Pick(const Link& link, std::string_view topic,
                          std::vector<RelayStore::Post> posts, uint64_t area,
                          const std::map<uint64_t, uint64_t>& cells,
                          size_t limit);
  // What the game told of the character of the player numbered |player_id|,
  // one here or the owner of a sign found, empty for neither.
  std::vector<uint8_t> Character(uint32_t player_id) const;
  // The post found or posted under |topic| that clients know by |id|.
  const RelayStore::Post* Numbered(std::string_view topic, uint32_t id) const;
  static std::optional<Entry> ReadEntry(const RelayStore::Post& post);
  // Takes what the searches for |announcing| found, true once they all ended.
  bool Gathered(Announcing& announcing);
  // Answers |request| with the announcement telling |link|'s player of
  // |world|.
  void Announce(Link& link, const ReliableRequest& request, const World& world);
  // What |link|'s player is told when they go online.
  std::string Announcement(const Link& link, const World& world);
  // Where players other than |link|'s left |ghosts|, the busiest areas first,
  // empty when none did.
  std::string Whereabouts(const Link& link,
                          const std::vector<RelayStore::Post>& ghosts);
  // Tells the author of the message |rating| is of, if they play here, that
  // someone rated it.
  void TellRated(const RelayStore::Rating& rating, uint64_t now_ms);
  // Takes what a status update's |body| tells into |status|, keeping what it
  // leaves out.
  static void ReadStatus(std::span<const uint8_t> body, Status& status);
  // Keeps |link|'s player posted for invaders while they can be invaded and
  // for hosts while they're in a pool of visitors, and only then.
  void Present(Link& link);
  // Keeps |player| posted as |posted| under |topic| in |area| with |data|
  // while |area| has a value, posting again every so often. True when it
  // posts where it didn't.
  bool KeepPosted(Player& player, Posted& posted, std::string_view topic,
                  const std::optional<std::string>& area,
                  const std::vector<uint8_t>& data);
  // Keeps the arena match |player| hosts posted for challengers.
  void Host(Player& player);
  // Takes the arena match |player| hosts down.
  void StopHosting(Player& player);
  // The newest post of each sign others posted of what |found| holds under
  // |topic|, by the numbers of its owner and itself, which the game knows
  // them by.
  std::map<std::pair<uint32_t, uint32_t>, Entry> NewestSigns(
      const Link& link, std::string_view topic,
      const std::vector<RelayStore::Post>& found);
  // Posts |player|'s |sign| numbered |id| to last |lifetime_ms|, taking back
  // its last post.
  void PostSign(Player& player, uint32_t id, Sign& sign, uint64_t lifetime_ms);
  // Posts |sign| again when its post may expire before the game next keeps
  // it up.
  void KeepUp(Player& player, uint32_t id, Sign& sign);
  // Takes |player|'s sign numbered |id| down, false without one.
  bool TakeDown(Player& player, uint32_t id);
  // Lets an invasion through to its target here if they can be invaded, a
  // summon to the owner of the sign if no one else's is and a challenger to
  // the host of an arena match of their mode, and tells players here they
  // were turned away.
  void Deliver(const RelayStore::Notice& notice, uint64_t now_ms);
  void Reply(Link& link, const ReliableRequest& request,
             std::span<const uint8_t> body);

  std::unique_ptr<RelayStore> store_;
  std::function<uint64_t()> clock_;
  std::mutex mutex_;
  std::map<std::pair<Client*, uint16_t>, Link> links_;
  // Who each token was handed to.
  std::map<uint64_t, Player> players_;
  std::vector<Asked> asked_;
  // Searches for the tally of deaths, and the requests that wait for them.
  std::vector<Asked> counting_;
  std::vector<Announcing> announcing_;
  // What the game knows by number, of what searches found and players posted.
  std::map<std::pair<std::string, uint32_t>, Shown> numbered_;
  uint64_t links_opened_ = 0;
  // Where what the game sends invaders it let through goes and the type of
  // their invasions, by the number clients know them by.
  std::map<uint32_t, std::pair<nostr::PublicKey, uint64_t>> invaders_;
  // Where the game's refusals of visits go and the types of the visits, by
  // the number clients know hosts by.
  std::map<uint32_t, std::pair<nostr::PublicKey, uint64_t>> hosts_;
  // Where what the game sends those it lets join its arena match goes and the
  // modes of the matches, by the number clients know them by.
  std::map<uint32_t, std::pair<nostr::PublicKey, uint64_t>> challengers_;
  std::mt19937_64 random_{std::random_device()()};
  uint64_t now_ms_ = 0;
  std::jthread thread_;
};

}  // namespace xe::net::title_servers

#endif  // XENIA_NET_TITLE_SERVERS_FRPG2_SERVER_H_
