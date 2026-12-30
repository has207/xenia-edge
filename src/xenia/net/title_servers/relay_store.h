/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_TITLE_SERVERS_RELAY_STORE_H_
#define XENIA_NET_TITLE_SERVERS_RELAY_STORE_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "xenia/net/nostr/event.h"
#include "xenia/net/nostr/relay_pool.h"

namespace xe::net::title_servers {

// Regular, so relays keep every post.
inline constexpr uint32_t kPostKind = 3536;
// NIP-09 deletion requests.
inline constexpr uint32_t kDeletionKind = 5;
// Addressable, so relays keep only the newest version of a record: of a post's
// ratings or of a tally.
inline constexpr uint32_t kRecordKind = 33536;
// Ephemeral, so relays pass notices on to those listening and keep none.
inline constexpr uint32_t kNoticeKind = 23536;
// Posts that show their author still plays last this long at most.
inline constexpr std::chrono::minutes kLongestPlaying{10};

// What anyone can read of a post, though not its data.
struct PostSummary {
  uint32_t title_id = 0;
  std::string topic;
  std::string area;
  int64_t created_at = 0;
  // When relays that honor NIP-40 drop it, if it names a time.
  std::optional<int64_t> expiration;
  // Until when it shows its author still plays, for one that does.
  std::optional<int64_t> playing_until;
};

// Nullopt unless |event| is a well-formed post.
std::optional<PostSummary> ReadPostSummary(const nostr::Event& event);
// What relays send the posts of every title that show who plays now for.
nostr::Filter PlayingFilter();

// What the instances of a title post for each other through Nostr relays, for
// their title servers to find by topic and area. Anyone can read a post's
// title, topic and area and what it shows, only copies of the title its data.
// Each author signs with a key of a secret only they have, so only they can
// take a post back, and no one else can post its seal as theirs. Posts of some
// topics expire, some sooner than others of theirs, on relays that honor
// NIP-40 too, and each author keeps up to a topic's limit of them in an area,
// the store taking back the oldest. Who rated a post is in one record that
// every copy of the title can sign, so anyone can add to it, and that its
// author takes back with it. Records name the post, which searches find them
// by, and its author, who hears of them as they come. A tally, such as of the
// title's deaths, is a record of its total, which every copy of the title can
// sign too. Of what's added to one at about the same time, only the last may
// count. Notices go from one author to another as they play, or to all in an
// area, sealed like posts. It keeps nothing the relays hold, each search asks
// them again. Methods are thread safe.
class RelayStore {
 public:
  struct Config {
    // Shared with whatever else uses them.
    std::shared_ptr<nostr::RelayPool> relays;
    uint32_t title_id = 0;
    // What every copy of the title has, which seals the data.
    std::vector<uint8_t> title_secret;
    // What only |author| has, nullopt for one who can't post. Called on the
    // thread posting, outside the store's lock.
    std::function<std::optional<nostr::Bytes32>(std::string_view author)>
        author_secret;
    // How many posts of a topic each author keeps in an area, all of them for
    // a topic not listed.
    std::map<std::string, size_t, std::less<>> limits;
    // How long posts of a topic last, forever for a topic not listed.
    std::map<std::string, std::chrono::seconds, std::less<>> lifetimes;
    // Topics whose posts show their author still plays until they expire,
    // kLongestPlaying after they're made at the latest.
    std::set<std::string, std::less<>> playing;
    // A search ends once every connected relay has sent what it holds but
    // not before |min_search|, or at |max_search|. Its look at what became of
    // the posts it found then ends once they've all answered, or after
    // |max_search| more.
    std::chrono::milliseconds min_search{1000};
    std::chrono::milliseconds max_search{3000};
  };

  struct Post {
    nostr::EventId id{};
    int64_t created_at = 0;
    std::string topic;
    std::string area;
    std::vector<uint8_t> data;
    nostr::PublicKey author{};
    // What anyone can read of it, unlike its data.
    std::vector<uint8_t> shown;
    // When relays that honor NIP-40 drop it, if it names a time.
    std::optional<int64_t> expiration;
    // How many rated it, as far as the search that found it heard.
    uint32_t ratings = 0;
  };

  // Someone rating a post of an author signed in.
  struct Rating {
    std::string author;
    nostr::EventId post{};
    // How the post's rating record names them.
    uint64_t rater = 0;
    // How many rated it now.
    uint32_t ratings = 0;
  };

  // What an author sent another signed in here.
  struct Notice {
    // Who it's for, as they signed in or entered the area.
    std::string to;
    nostr::PublicKey from{};
    std::string topic;
    std::vector<uint8_t> data;
    // The area it went to, empty when it went to them alone.
    std::string area;
  };

  // The posts of |topic| and their ratings, only those in |area| and by
  // |author| unless they're empty, the newest |limit| unless it's 0.
  struct Search {
    std::string topic;
    std::string area;
    std::string author;
    size_t limit = 0;
    // Finds the posts alone, without asking the relays which of them their
    // authors took back or who rated them, so also those relays ignoring
    // deletion still hold. For posts no one rates, of which each author's
    // newest outweighs their older ones.
    bool posts_only = false;
  };
  using SearchId = uint64_t;

  explicit RelayStore(Config config);
  ~RelayStore();

  // |author| names who posts it, such as a player's XUID. It lasts
  // |lifetime| if given, though no longer than posts of its topic do. Nullopt
  // when they have no secret.
  std::optional<Post> Publish(
      std::string_view author, std::string_view topic, std::string_view area,
      std::span<const uint8_t> data, std::span<const uint8_t> shown = {},
      std::optional<std::chrono::seconds> lifetime = std::nullopt);
  // Takes back |post| and its ratings, false unless |author| posted it.
  bool Remove(std::string_view author, const Post& post);
  // Adds |author| rating as |as|, such as one of their characters, to the
  // raters of |post| the relays hold, each once. False when they have no
  // secret.
  bool Rate(std::string_view author, std::string_view as, const Post& post);
  // Sends |data| under |topic| to the author whose posts |to| signs, if
  // they're signed in somewhere now. False when |author| has no secret.
  bool Send(std::string_view author, const nostr::PublicKey& to,
            std::string_view topic, std::span<const uint8_t> data);
  // Sends |data| under |topic| to the other authors in |area| now. False when
  // |author| has no secret.
  bool SendToArea(std::string_view author, std::string_view area,
                  std::string_view topic, std::span<const uint8_t> data);
  // |author| is in |area| now, so the store tells of notices to it from now
  // on, and no longer of those to where they were.
  void Enter(std::string_view author, std::string_view area);
  // |author| plays now, so the store tells of ratings of their posts and
  // notices to them from now on.
  void SignIn(std::string_view author);
  // The ratings told of since the last call.
  std::vector<Rating> TakeRatings();
  // The notices that came since the last call.
  std::vector<Notice> TakeNotices();
  // Asks the relays for what |search| names.
  SearchId Start(const Search& search);
  // Nullopt until search |id| ends. Then what the relays sent, once.
  std::optional<std::vector<Post>> Found(SearchId id);
  // Adds |count| to the total of |tally| the relays hold.
  void Add(std::string_view tally, uint64_t count);
  // Asks the relays for |tally|.
  SearchId Count(std::string_view tally);
  // Nullopt until search |id| ends as Found's do. Then the total of its tally,
  // once.
  std::optional<uint64_t> Counted(SearchId id);

 private:
  struct State;
  std::unique_ptr<State> state_;
  // Ends the searches no one waits for.
  std::jthread ender_;
};

}  // namespace xe::net::title_servers

#endif  // XENIA_NET_TITLE_SERVERS_RELAY_STORE_H_
