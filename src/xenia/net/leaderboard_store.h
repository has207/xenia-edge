/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_LEADERBOARD_STORE_H_
#define XENIA_NET_LEADERBOARD_STORE_H_

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include "xenia/net/nostr/event.h"
#include "xenia/net/nostr/relay_pool.h"

namespace xe::net {

// Addressable, so relays keep only the newest version of a player's standing
// on a view.
inline constexpr uint32_t kStandingKind = 33537;

// A player's row on a view of a title's leaderboards.
struct Standing {
  struct Column {
    uint16_t id = 0;
    // The XUSER_DATA type the title reads it as.
    uint8_t type = 0;
    std::variant<int64_t, double> value;
    std::string name;
    bool hidden = false;
    bool operator==(const Column&) const = default;
  };

  std::string view_name;
  bool hidden = false;
  // Whether the view ranks low ratings above high ones.
  bool lowest_first = false;
  // Whether the title keeps ratings from players, which often only sort them.
  bool rating_hidden = false;
  uint64_t xuid = 0;
  std::string gamertag;
  // Players without one have no rank.
  std::optional<int64_t> rating;
  std::vector<Column> columns;
  // Filled in by the store.
  int64_t updated_at = 0;
  nostr::PublicKey player{};
  bool operator==(const Standing&) const = default;
};

// The standings of a title's players on its leaderboards, each a record on
// Nostr relays that only its player can sign. Anyone can read them, except for
// the XUID, which takes a copy of the title. The records of this instance's
// players are also kept in a file, to restore those the relays lose. Methods
// are thread safe.
class LeaderboardStore {
 public:
  struct Config {
    // Shared with whatever else uses them.
    std::shared_ptr<nostr::RelayPool> relays;
    uint32_t title_id = 0;
    // What every copy of the title has, which seals XUIDs.
    std::vector<uint8_t> title_secret;
    // What only |player| has, nullopt for one who can't sign.
    std::function<std::optional<nostr::Bytes32>(std::string_view player)>
        player_secret;
    // The file with |player|'s records of the title.
    std::function<std::filesystem::path(std::string_view player)> player_file;
    // A search ends once every connected relay has sent what it holds but not
    // before |min_search|, or at |max_search|.
    std::chrono::milliseconds min_search{1000};
    std::chrono::milliseconds max_search{3000};
  };

  // Gives the player's new standing from their current one, null for none.
  // Nullopt leaves it as it is.
  using Update =
      std::function<std::optional<Standing>(const Standing* current)>;
  // |heard| is false when no relay answered.
  using ReadDone =
      std::function<void(std::vector<Standing> standings, bool heard)>;

  explicit LeaderboardStore(Config config);
  // Finishes pending writes with what the relays sent so far. Those of players
  // without a kept record wait up to |max_search| for a relay to answer, and
  // are dropped when none does. No callback of a pending read runs once it
  // returns.
  ~LeaderboardStore();

  // Publishes the records |player| kept that the relays lost or have older
  // versions of.
  void Restore(std::string_view player);
  // Publishes what |update| makes of |player|'s standing on |view|. It runs on
  // the store's thread. False when they can't sign.
  bool Write(std::string_view player, uint32_t view, Update update);
  // Replaces |player|'s standing on |view| with an empty record.
  bool Reset(std::string_view player, uint32_t view);
  // Gets every standing on |view| in no particular order, one for each XUID:
  // that of this instance's player if they have one, else the newest.
  // |players| are this instance's, whose kept records count too. |done| runs
  // on the store's thread.
  void Read(uint32_t view, const std::vector<std::string>& players,
            ReadDone done);

 private:
  struct State;
  std::unique_ptr<State> state_;
  std::jthread thread_;
};

}  // namespace xe::net

#endif  // XENIA_NET_LEADERBOARD_STORE_H_
