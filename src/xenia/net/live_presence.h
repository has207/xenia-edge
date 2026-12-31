/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_LIVE_PRESENCE_H_
#define XENIA_NET_LIVE_PRESENCE_H_

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "xenia/net/xnet.h"

namespace xe::net {

// Records of Live presence and game invites, which consoles read whatever
// title they run. Each console broadcasts the presence of its online users
// and sends invites and answers to the console of the user they are for.
namespace presence {

inline constexpr size_t kUserLimit = 4;
inline constexpr size_t kGamertagLimit = 15;
// In UTF-16 units.
inline constexpr size_t kRichPresenceLimit = 63;
inline constexpr size_t kInviteTextLimit = 255;
inline constexpr size_t kSessionInfoLimit = 128;

// What a console publishes for one of its online users.
struct User {
  uint64_t xuid = 0;
  std::string gamertag;
  // XONLINE_FRIENDSTATE bits.
  uint32_t state = 0;
  KeyId session{};
  uint32_t title_id = 0;
  // The game the title runs, which is not |title_id| for an indie game.
  uint32_t game_title_id = 0;
  std::u16string rich_presence;
  // The session to join, from SealSessionInfo, empty for none.
  std::vector<uint8_t> session_info;
  // The same for every edition of the title, sealed with DeriveTitle's keys of
  // |game_title_id|. Empty from consoles that don't send it.
  std::vector<uint8_t> title_session_info;
  bool operator==(const User&) const = default;
};

struct Invite {
  uint64_t inviter = 0;
  uint64_t invitee = 0;
  // The inviter's.
  std::string gamertag;
  uint32_t title_id = 0;
  // As User's.
  uint32_t game_title_id = 0;
  KeyId session{};
  std::u16string text;
  // As User's.
  std::vector<uint8_t> session_info;
  std::vector<uint8_t> title_session_info;
  bool operator==(const Invite&) const = default;
};

struct Answer {
  uint64_t invitee = 0;
  uint64_t inviter = 0;
  KeyId session{};
  bool accepted = false;
  bool operator==(const Answer&) const = default;
};

enum class Kind { kBeacon, kInvite, kAnswer };

struct Header {
  Kind kind = Kind::kBeacon;
  // Per record and repeated by its copies.
  secure::Block nonce{};
};

std::optional<Header> Peek(std::span<const uint8_t> wire);
// Copies of a record differ by |attempt| so none repeats another. Encoding
// fails when a field is over its limit.
std::optional<std::vector<uint8_t>> EncodeBeacon(const secure::Block& nonce,
                                                 std::span<const User> users);
std::optional<std::vector<User>> DecodeBeacon(std::span<const uint8_t> wire);
std::optional<std::vector<uint8_t>> EncodeInvite(const secure::Block& nonce,
                                                 uint8_t attempt,
                                                 const Invite& invite);
std::optional<Invite> DecodeInvite(std::span<const uint8_t> wire);
std::optional<std::vector<uint8_t>> EncodeAnswer(const secure::Block& nonce,
                                                 uint8_t attempt,
                                                 const Answer& answer);
std::optional<Answer> DecodeAnswer(std::span<const uint8_t> wire);

// Session info that only consoles of the title with |keys| open.
std::vector<uint8_t> SealSessionInfo(const secure::RegistrationKeys& keys,
                                     std::span<const uint8_t> info);
std::optional<std::vector<uint8_t>> OpenSessionInfo(
    const secure::RegistrationKeys& keys, std::span<const uint8_t> sealed);

}  // namespace presence

// Where a console's presence, invites and answers go, and where those of
// others come from.
class PresenceBackend {
 public:
  virtual ~PresenceBackend() = default;
  // Replaces the users this console publishes. Fails when there are too many
  // or a field is over its limit.
  virtual bool Publish(std::vector<presence::User> users) = 0;
  // Sends to the console of the invitee, false when none publishes it.
  virtual bool SendInvite(const presence::Invite& invite) = 0;
  // Sends to the console of the inviter, false when none publishes it.
  virtual bool SendAnswer(const presence::Answer& answer) = 0;
};

// Presence and invites between the consoles on the LAN and those XNet's
// transport reaches beyond it. Methods are thread safe and never wait on XNet
// so they may run under locks that XNet's callbacks take.
class LivePresence final : public XNetService, public PresenceBackend {
 public:
  // Run with XNet locked on its worker, or the thread stopping it, and must
  // not call back into XNet. They may call this.
  struct Handlers {
    // A user of another console appeared or changed, or went away when
    // |online| is false. |on_lan| is whether the console was heard on the LAN,
    // which may change too.
    std::function<void(const presence::User& user, bool online, bool on_lan)>
        presence;
    std::function<void(const presence::Invite& invite)> invite;
    std::function<void(const presence::Answer& answer)> answer;
  };

  explicit LivePresence(Handlers handlers);
  ~LivePresence() override;

  bool Publish(std::vector<presence::User> users) override;
  bool SendInvite(const presence::Invite& invite) override;
  bool SendAnswer(const presence::Answer& answer) override;

  bool Receive(const Context& context, const secure::Frame& frame) override;
  void Tick(const Context& context) override;
  void Reset() override;
  void Stop() override;

 private:
  struct Remote {
    secure::Mac machine{};
    presence::User user;
    bool on_lan = false;
    uint64_t heard_ms = 0;
  };
  struct Sending {
    secure::Mac destination{};
    // Those still to go.
    std::vector<std::vector<uint8_t>> copies;
    uint64_t next_ms = 0;
  };
  // A handler call, made once mutex_ is released.
  using Event = std::function<void()>;

  // Queues copies of a record for the console of |xuid|.
  bool Queue(uint64_t xuid,
             const std::function<std::optional<std::vector<uint8_t>>(
                 const secure::Block& nonce, uint8_t copy)>& encode);
  bool Published(uint64_t xuid) const;
  // Whether a record with |nonce| arrived before.
  bool Seen(const secure::Block& nonce, uint64_t now_ms);
  // A beacon of |machine| listed |users|.
  void Heard(const secure::Mac& machine, bool on_lan,
             std::vector<presence::User> users, uint64_t now_ms,
             std::vector<Event>& events);
  // Hands |remote| to the presence handler.
  void Report(const Remote& remote, bool online, std::vector<Event>& events);
  void Run(std::vector<Event> events);

  const Handlers handlers_;
  // Never held while a handler runs.
  std::mutex mutex_;
  std::vector<presence::User> published_;
  // Beacons left that tell the LAN this console has no users any more.
  unsigned farewells_ = 0;
  uint64_t last_beacon_ms_ = 0;
  uint64_t next_beacon_ms_ = 0;
  std::map<uint64_t, Remote> remotes_;
  std::vector<Sending> sending_;
  // When each invite and answer that arrived did.
  std::map<secure::Block, uint64_t> seen_;
  bool stopped_ = false;
};

}  // namespace xe::net

#endif  // XENIA_NET_LIVE_PRESENCE_H_
