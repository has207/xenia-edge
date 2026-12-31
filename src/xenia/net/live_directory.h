/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_LIVE_DIRECTORY_H_
#define XENIA_NET_LIVE_DIRECTORY_H_

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "xenia/net/xnet.h"

namespace xe::net {

// Records of the Live session directory, sent with the title's broadcast keys
// and with keys from its title ID, as editions of a title may have broadcast
// keys of their own. A console searching broadcasts a query with each, which
// the consoles it reaches answer in kind with a record for each session they
// list.
namespace directory {

struct Header {
  bool answer = false;
  // Per search and echoed by answers.
  secure::Block nonce{};
};

struct Answer {
  secure::Block nonce{};
  KeyId id{};
  std::vector<uint8_t> description;
};

std::optional<Header> Peek(std::span<const uint8_t> wire);
// Queries of one search differ by |attempt| so none repeats another.
std::vector<uint8_t> EncodeQuery(const secure::RegistrationKeys& keys,
                                 const secure::Block& nonce, uint8_t attempt);
// Checks the tag.
bool DecodeQuery(const secure::RegistrationKeys& keys,
                 std::span<const uint8_t> wire);
std::optional<std::vector<uint8_t>> EncodeAnswer(
    const secure::RegistrationKeys& keys, const Answer& answer);
std::optional<Answer> DecodeAnswer(const secure::RegistrationKeys& keys,
                                   std::span<const uint8_t> wire);

// A session as it's listed beyond the LAN, where its host isn't probed for
// QoS.
struct Details {
  KeyId id{};
  // What the host answers QoS probes with, none when it doesn't listen.
  std::optional<QosListening> qos;
  std::vector<uint8_t> description;
};

std::vector<uint8_t> EncodeDetails(const KeyId& id, const QosListening* qos,
                                   std::span<const uint8_t> description);
std::optional<Details> DecodeDetails(std::span<const uint8_t> bytes);

}  // namespace directory

// The Live sessions consoles of one title list on its LAN, in place of Live's
// session servers, and through XNet's transport beyond it. Consoles list and
// search while they are online. Methods are thread safe and never wait on XNet
// so they may run under locks that XNet's callbacks take. Sessions stay listed
// until withdrawn.
class LiveDirectory final : public XNetService {
 public:
  using Descriptions = std::vector<std::vector<uint8_t>>;

  // Lists and searches with the broadcast keys of the XNet it serves and those
  // of |title_id|.
  LiveDirectory(const XNet& xnet, uint32_t title_id);
  ~LiveDirectory() override;

  // Lists the Live session of online key |id|, replacing what it was listed
  // with. Fails with kWsaMessageSize when |description| doesn't fit one frame.
  // With |slots| it's listed beyond the LAN too, where anyone can read them
  // and |attributes|.
  uint32_t Advertise(const KeyId& id, std::span<const uint8_t> description,
                     std::optional<secure::SessionSlots> slots = std::nullopt,
                     secure::ListingAttributes attributes = {});
  void Withdraw(const KeyId& id);
  // Collects what the consoles on the LAN and the transport's listings
  // describe their sessions with, this console's included. A session found
  // both ways is taken from the LAN. |done| runs once with XNet locked and
  // must not call back into it, on XNet's worker or the thread resetting
  // XNet. Offline nothing is found. Once the LAN is down |done| runs before
  // this returns.
  void Search(std::function<void(Descriptions descriptions)> done);

  bool Receive(const Context& context, const secure::Frame& frame) override;
  void Tick(const Context& context) override;
  // For a while after a search found the target's session only beyond the
  // LAN, with what its listing says.
  bool AnswerQos(const Context& context, const QosTarget& target,
                 QosResult& result) override;
  void Reset() override;
  void Stop() override;

 private:
  struct Session {
    std::vector<uint8_t> description;
    std::optional<secure::SessionSlots> slots;
    secure::ListingAttributes attributes;
  };
  // What the transport found, set on its thread.
  struct Beyond {
    std::mutex mutex;
    std::optional<Descriptions> details;
  };
  struct Pending {
    secure::Block nonce{};
    unsigned queries = 0;
    uint64_t next_ms = 0;
    std::map<KeyId, std::vector<uint8_t>> found;
    std::shared_ptr<Beyond> beyond;
    std::function<void(Descriptions)> done;
  };
  struct Remote {
    QosResult qos;
    uint64_t expires_ms = 0;
  };

  // Under the lock.
  void UpdateListings(const Context& context);
  void AddBeyond(Pending& search, const Descriptions& details, uint64_t now_ms);

  const std::array<secure::RegistrationKeys, 2> keys_;
  const uint32_t mtu_;
  // Never held while a search's |done| runs.
  std::mutex mutex_;
  // Sessions this console lists, by key.
  std::map<KeyId, Session> sessions_;
  // What the transport lists them with.
  std::map<KeyId, secure::SessionListing> listed_;
  // Sessions searches found only beyond the LAN.
  std::map<KeyId, Remote> remote_;
  std::vector<Pending> searches_;
  bool stopped_ = false;
};

}  // namespace xe::net

#endif  // XENIA_NET_LIVE_DIRECTORY_H_
