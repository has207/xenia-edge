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

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "xenia/net/xnet.h"

namespace xe::net {

// Records of the Live session directory, sent with the title's broadcast keys.
// A console searching broadcasts a query, which the consoles it reaches answer
// with a record for each session they list.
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

}  // namespace directory

// The Live sessions consoles of one title list on its LAN, in place of Live's
// session servers. Consoles list and search while they are online. Methods
// are thread safe and never wait on XNet so they may run under locks that
// XNet's callbacks take. Sessions stay listed until withdrawn.
class LiveDirectory final : public XNetService {
 public:
  using Descriptions = std::vector<std::vector<uint8_t>>;

  // Lists and searches with the title keys of the XNet it serves.
  explicit LiveDirectory(const XNet& xnet);
  ~LiveDirectory() override;

  // Lists the Live session of online key |id|, replacing what it was listed
  // with. Fails with kWsaMessageSize when |description| doesn't fit one frame.
  uint32_t Advertise(const KeyId& id, std::span<const uint8_t> description);
  void Withdraw(const KeyId& id);
  // Collects what the consoles on the LAN list their sessions with, this
  // console's included. |done| runs once with XNet locked and must not call
  // back into it, on XNet's worker or the thread resetting XNet. Offline
  // nothing is found. Once the LAN is down |done| runs before this returns.
  void Search(std::function<void(Descriptions descriptions)> done);

  bool Receive(const Context& context, const secure::Frame& frame) override;
  void Tick(const Context& context, uint64_t now_ms) override;
  void Reset() override;
  void Stop() override;

 private:
  struct Pending {
    secure::Block nonce{};
    unsigned queries = 0;
    uint64_t next_ms = 0;
    std::map<KeyId, std::vector<uint8_t>> found;
    std::function<void(Descriptions)> done;
  };

  const secure::RegistrationKeys keys_;
  const uint32_t mtu_;
  // Never held while a search's |done| runs.
  std::mutex mutex_;
  // Sessions this console lists, by key.
  std::map<KeyId, std::vector<uint8_t>> sessions_;
  std::vector<Pending> searches_;
  bool stopped_ = false;
};

}  // namespace xe::net

#endif  // XENIA_NET_LIVE_DIRECTORY_H_
