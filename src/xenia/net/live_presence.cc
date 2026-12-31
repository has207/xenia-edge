/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/live_presence.h"

#include <algorithm>
#include <utility>

namespace xe::net {

namespace presence {
namespace {

// Records only Xenia sends: type, size, nonce, attempt, then the body. Session
// info for every edition of a title follows the record, beyond its size, where
// consoles that don't know of it stop reading.
constexpr uint16_t kBeaconType = 0x2258;
constexpr uint16_t kInviteType = 0x2358;
constexpr uint16_t kAnswerType = 0x2458;
constexpr size_t kHeaderSize = 13;
constexpr size_t kTagSize = 12;

class Writer {
 public:
  explicit Writer(uint16_t type) : bytes_(4 + kHeaderSize, 0) {
    bytes_[4] = uint8_t(type >> 8);
    bytes_[5] = uint8_t(type);
  }

  void Integer(uint64_t value, size_t size) {
    for (size_t i = size; i--;) {
      bytes_.push_back(uint8_t(value >> (8 * i)));
    }
  }
  void Bytes(std::span<const uint8_t> bytes) {
    bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
  }
  // Fails when longer than |limit|, which sets the width of the length.
  bool Bytes(std::span<const uint8_t> bytes, size_t limit) {
    if (bytes.size() > limit) {
      return false;
    }
    Integer(bytes.size(), limit > 0xFF ? 2 : 1);
    Bytes(bytes);
    return true;
  }
  bool Text(const std::string& text, size_t limit) {
    return Bytes(
        std::span(reinterpret_cast<const uint8_t*>(text.data()), text.size()),
        limit);
  }
  bool Text(const std::u16string& text, size_t limit) {
    if (text.size() > limit) {
      return false;
    }
    Integer(text.size(), limit > 0xFF ? 2 : 1);
    for (char16_t unit : text) {
      Integer(unit, 2);
    }
    return true;
  }

  // What is written next follows the record.
  void EndRecord() { end_ = bytes_.size(); }

  std::vector<uint8_t> Finish(const secure::Block& nonce, uint8_t attempt) {
    const size_t size = (end_ ? end_ : bytes_.size()) - 4;
    bytes_[6] = uint8_t(size);
    bytes_[7] = uint8_t(size >> 8);
    std::copy(nonce.begin(), nonce.end(), bytes_.begin() + 8);
    bytes_[16] = attempt;
    return std::move(bytes_);
  }

 private:
  std::vector<uint8_t> bytes_;
  size_t end_ = 0;
};

class Reader {
 public:
  explicit Reader(std::span<const uint8_t> body) : body_(body) {}

  template <typename T>
  bool Integer(T& value) {
    if (body_.size() < sizeof(T)) {
      return false;
    }
    value = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
      value = T(T(value << 8) | body_[i]);
    }
    body_ = body_.subspan(sizeof(T));
    return true;
  }
  template <size_t size>
  bool Bytes(std::array<uint8_t, size>& bytes) {
    if (body_.size() < size) {
      return false;
    }
    std::copy_n(body_.begin(), size, bytes.begin());
    body_ = body_.subspan(size);
    return true;
  }
  bool Bytes(std::vector<uint8_t>& bytes, size_t limit) {
    size_t size;
    if (!Length(size, limit) || body_.size() < size) {
      return false;
    }
    bytes.assign(body_.begin(), body_.begin() + size);
    body_ = body_.subspan(size);
    return true;
  }
  bool Text(std::string& text, size_t limit) {
    std::vector<uint8_t> bytes;
    if (!Bytes(bytes, limit)) {
      return false;
    }
    text.assign(bytes.begin(), bytes.end());
    return true;
  }
  bool Text(std::u16string& text, size_t limit) {
    size_t size;
    if (!Length(size, limit)) {
      return false;
    }
    text.resize(size);
    for (char16_t& unit : text) {
      uint16_t value;
      if (!Integer(value)) {
        return false;
      }
      unit = char16_t(value);
    }
    return true;
  }

  bool done() const { return body_.empty(); }

 private:
  bool Length(size_t& size, size_t limit) {
    if (limit > 0xFF) {
      uint16_t length;
      if (!Integer(length)) {
        return false;
      }
      size = length;
    } else {
      uint8_t length;
      if (!Integer(length)) {
        return false;
      }
      size = length;
    }
    return size <= limit;
  }

  std::span<const uint8_t> body_;
};

uint16_t ReadType(std::span<const uint8_t> record) {
  return uint16_t(record[0] << 8 | record[1]);
}

size_t ReadSize(std::span<const uint8_t> record) {
  return record[2] | size_t(record[3]) << 8;
}

// The body of a record of |type|.
std::optional<Reader> Open(std::span<const uint8_t> wire, uint16_t type) {
  if (!Peek(wire)) {
    return std::nullopt;
  }
  const auto record = wire.subspan(4);
  const size_t size = ReadSize(record);
  if (ReadType(record) != type || size < kHeaderSize || size > record.size()) {
    return std::nullopt;
  }
  return Reader(record.subspan(kHeaderSize, size - kHeaderSize));
}

// What follows the record that Open read from |wire|.
Reader AfterRecord(std::span<const uint8_t> wire) {
  const auto record = wire.subspan(4);
  return Reader(record.subspan(ReadSize(record)));
}

bool WriteUser(Writer& writer, const User& user) {
  writer.Integer(user.xuid, 8);
  if (!writer.Text(user.gamertag, kGamertagLimit)) {
    return false;
  }
  writer.Integer(user.state, 4);
  writer.Bytes(user.session);
  writer.Integer(user.title_id, 4);
  writer.Integer(user.game_title_id, 4);
  return writer.Text(user.rich_presence, kRichPresenceLimit) &&
         writer.Bytes(user.session_info, kSessionInfoLimit);
}

bool ReadUser(Reader& reader, User& user) {
  return reader.Integer(user.xuid) &&
         reader.Text(user.gamertag, kGamertagLimit) &&
         reader.Integer(user.state) && reader.Bytes(user.session) &&
         reader.Integer(user.title_id) && reader.Integer(user.game_title_id) &&
         reader.Text(user.rich_presence, kRichPresenceLimit) &&
         reader.Bytes(user.session_info, kSessionInfoLimit);
}

}  // namespace

std::optional<Header> Peek(std::span<const uint8_t> wire) {
  if (wire.size() < 4 + kHeaderSize ||
      std::any_of(wire.begin(), wire.begin() + 4,
                  [](uint8_t byte) { return byte != 0; })) {
    return std::nullopt;
  }
  const auto record = wire.subspan(4);
  Header header;
  switch (ReadType(record)) {
    case kBeaconType:
      header.kind = Kind::kBeacon;
      break;
    case kInviteType:
      header.kind = Kind::kInvite;
      break;
    case kAnswerType:
      header.kind = Kind::kAnswer;
      break;
    default:
      return std::nullopt;
  }
  std::copy_n(record.begin() + 4, 8, header.nonce.begin());
  return header;
}

std::optional<std::vector<uint8_t>> EncodeBeacon(const secure::Block& nonce,
                                                 std::span<const User> users) {
  if (users.size() > kUserLimit) {
    return std::nullopt;
  }
  Writer writer(kBeaconType);
  writer.Integer(users.size(), 1);
  for (const User& user : users) {
    if (!WriteUser(writer, user)) {
      return std::nullopt;
    }
  }
  if (std::ranges::any_of(users, [](const User& user) {
        return !user.title_session_info.empty();
      })) {
    writer.EndRecord();
    for (const User& user : users) {
      if (!writer.Bytes(user.title_session_info, kSessionInfoLimit)) {
        return std::nullopt;
      }
    }
  }
  return writer.Finish(nonce, 0);
}

std::optional<std::vector<User>> DecodeBeacon(std::span<const uint8_t> wire) {
  auto reader = Open(wire, kBeaconType);
  uint8_t count;
  if (!reader || !reader->Integer(count) || count > kUserLimit) {
    return std::nullopt;
  }
  std::vector<User> users(count);
  for (User& user : users) {
    if (!ReadUser(*reader, user)) {
      return std::nullopt;
    }
  }
  if (!reader->done()) {
    return std::nullopt;
  }
  Reader after = AfterRecord(wire);
  for (User& user : users) {
    if (!after.Bytes(user.title_session_info, kSessionInfoLimit)) {
      break;
    }
  }
  return users;
}

std::optional<std::vector<uint8_t>> EncodeInvite(const secure::Block& nonce,
                                                 uint8_t attempt,
                                                 const Invite& invite) {
  Writer writer(kInviteType);
  writer.Integer(invite.inviter, 8);
  writer.Integer(invite.invitee, 8);
  if (!writer.Text(invite.gamertag, kGamertagLimit)) {
    return std::nullopt;
  }
  writer.Integer(invite.title_id, 4);
  writer.Integer(invite.game_title_id, 4);
  writer.Bytes(invite.session);
  if (!writer.Text(invite.text, kInviteTextLimit) ||
      !writer.Bytes(invite.session_info, kSessionInfoLimit)) {
    return std::nullopt;
  }
  if (!invite.title_session_info.empty()) {
    writer.EndRecord();
    if (!writer.Bytes(invite.title_session_info, kSessionInfoLimit)) {
      return std::nullopt;
    }
  }
  return writer.Finish(nonce, attempt);
}

std::optional<Invite> DecodeInvite(std::span<const uint8_t> wire) {
  auto reader = Open(wire, kInviteType);
  Invite invite;
  if (!reader || !reader->Integer(invite.inviter) ||
      !reader->Integer(invite.invitee) ||
      !reader->Text(invite.gamertag, kGamertagLimit) ||
      !reader->Integer(invite.title_id) ||
      !reader->Integer(invite.game_title_id) ||
      !reader->Bytes(invite.session) ||
      !reader->Text(invite.text, kInviteTextLimit) ||
      !reader->Bytes(invite.session_info, kSessionInfoLimit) ||
      !reader->done()) {
    return std::nullopt;
  }
  AfterRecord(wire).Bytes(invite.title_session_info, kSessionInfoLimit);
  return invite;
}

std::optional<std::vector<uint8_t>> EncodeAnswer(const secure::Block& nonce,
                                                 uint8_t attempt,
                                                 const Answer& answer) {
  Writer writer(kAnswerType);
  writer.Integer(answer.invitee, 8);
  writer.Integer(answer.inviter, 8);
  writer.Bytes(answer.session);
  writer.Integer(answer.accepted, 1);
  return writer.Finish(nonce, attempt);
}

std::optional<Answer> DecodeAnswer(std::span<const uint8_t> wire) {
  auto reader = Open(wire, kAnswerType);
  Answer answer;
  uint8_t accepted;
  if (!reader || !reader->Integer(answer.invitee) ||
      !reader->Integer(answer.inviter) || !reader->Bytes(answer.session) ||
      !reader->Integer(accepted) || accepted > 1 || !reader->done()) {
    return std::nullopt;
  }
  answer.accepted = accepted;
  return answer;
}

// An IV, the padding of the encrypted part, the encrypted part and a tag.
std::vector<uint8_t> SealSessionInfo(const secure::RegistrationKeys& keys,
                                     std::span<const uint8_t> info) {
  std::vector<uint8_t> plain(info.begin(), info.end());
  const size_t padding = (8 - plain.size() % 8) % 8;
  plain.resize(plain.size() + padding, 0);
  secure::Block iv;
  Random(iv);
  std::vector<uint8_t> sealed(iv.begin(), iv.end());
  sealed.push_back(uint8_t(padding));
  const auto ciphertext = secure::TripleDesCbc(keys.cipher, iv, plain, true);
  sealed.insert(sealed.end(), ciphertext.begin(), ciphertext.end());
  const auto tag = secure::HmacSha1(keys.authentication, {sealed});
  sealed.insert(sealed.end(), tag.begin(), tag.begin() + kTagSize);
  return sealed;
}

std::optional<std::vector<uint8_t>> OpenSessionInfo(
    const secure::RegistrationKeys& keys, std::span<const uint8_t> sealed) {
  if (sealed.size() < 9 + 8 + kTagSize) {
    return std::nullopt;
  }
  const auto authenticated = sealed.first(sealed.size() - kTagSize);
  const auto ciphertext = authenticated.subspan(9);
  const size_t padding = sealed[8];
  if (ciphertext.size() % 8 || padding > 7) {
    return std::nullopt;
  }
  const auto tag = secure::HmacSha1(keys.authentication, {authenticated});
  if (!secure::ConstantTimeEqual(std::span(tag).first(kTagSize),
                                 sealed.last(kTagSize))) {
    return std::nullopt;
  }
  secure::Block iv;
  std::copy_n(sealed.begin(), 8, iv.begin());
  auto plain = secure::TripleDesCbc(keys.cipher, iv, ciphertext, false);
  plain.resize(plain.size() - padding);
  return plain;
}

}  // namespace presence

namespace {

// Consoles beacon this often while they have users, and sooner when they
// change, but no sooner than kChangeMs after the last beacon. A console
// missing three beacons is gone.
constexpr uint64_t kBeaconMs = 2000;
constexpr uint64_t kChangeMs = 250;
constexpr uint64_t kTimeoutMs = 3 * kBeaconMs + 1000;
// Invites, answers and the beacons of a console whose users left go out this
// many times, kChangeMs apart.
constexpr unsigned kCopies = 3;
// Longer than the copies of an invite or answer take to arrive.
constexpr uint64_t kSeenMs = 5000;
constexpr secure::Mac kEveryone{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

}  // namespace

LivePresence::LivePresence(Handlers handlers)
    : handlers_(std::move(handlers)) {}

LivePresence::~LivePresence() = default;

bool LivePresence::Publish(std::vector<presence::User> users) {
  if (!presence::EncodeBeacon({}, users)) {
    return false;
  }
  std::lock_guard lock(mutex_);
  if (users == published_) {
    return true;
  }
  farewells_ = users.empty() ? kCopies : 0;
  published_ = std::move(users);
  next_beacon_ms_ = last_beacon_ms_ + kChangeMs;
  return true;
}

bool LivePresence::SendInvite(const presence::Invite& invite) {
  return Queue(invite.invitee, [&](const secure::Block& nonce, uint8_t copy) {
    return presence::EncodeInvite(nonce, copy, invite);
  });
}

bool LivePresence::SendAnswer(const presence::Answer& answer) {
  return Queue(answer.inviter, [&](const secure::Block& nonce, uint8_t copy) {
    return presence::EncodeAnswer(nonce, copy, answer);
  });
}

bool LivePresence::Queue(
    uint64_t xuid, const std::function<std::optional<std::vector<uint8_t>>(
                       const secure::Block& nonce, uint8_t copy)>& encode) {
  Sending sending;
  secure::Block nonce;
  Random(nonce);
  for (unsigned copy = 0; copy < kCopies; ++copy) {
    auto wire = encode(nonce, uint8_t(copy));
    if (!wire) {
      return false;
    }
    sending.copies.push_back(std::move(*wire));
  }
  std::lock_guard lock(mutex_);
  auto remote = remotes_.find(xuid);
  if (stopped_ || remote == remotes_.end()) {
    return false;
  }
  sending.destination = remote->second.machine;
  sending_.push_back(std::move(sending));
  return true;
}

bool LivePresence::Published(uint64_t xuid) const {
  return std::ranges::any_of(published_, [&](const presence::User& user) {
    return user.xuid == xuid;
  });
}

bool LivePresence::Seen(const secure::Block& nonce, uint64_t now_ms) {
  return !seen_.try_emplace(nonce, now_ms).second;
}

bool LivePresence::Receive(const Context& context, const secure::Frame& frame) {
  const auto header = presence::Peek(frame.payload);
  if (!header) {
    return false;
  }
  std::vector<Event> events;
  {
    std::lock_guard lock(mutex_);
    if (stopped_ || frame.source == context.machine) {
      return true;
    }
    switch (header->kind) {
      case presence::Kind::kBeacon:
        if (auto users = presence::DecodeBeacon(frame.payload)) {
          Heard(frame.source, context.transport.OnLan(frame.source),
                std::move(*users), context.now_ms, events);
        }
        break;
      case presence::Kind::kInvite: {
        auto invite = presence::DecodeInvite(frame.payload);
        if (invite && Published(invite->invitee) &&
            !Seen(header->nonce, context.now_ms) && handlers_.invite) {
          events.push_back([this, invite = std::move(*invite)] {
            handlers_.invite(invite);
          });
        }
        break;
      }
      case presence::Kind::kAnswer: {
        auto answer = presence::DecodeAnswer(frame.payload);
        if (answer && Published(answer->inviter) &&
            !Seen(header->nonce, context.now_ms) && handlers_.answer) {
          events.push_back(
              [this, answer = *answer] { handlers_.answer(answer); });
        }
        break;
      }
    }
  }
  Run(std::move(events));
  return true;
}

void LivePresence::Heard(const secure::Mac& machine, bool on_lan,
                         std::vector<presence::User> users, uint64_t now_ms,
                         std::vector<Event>& events) {
  // Users the console no longer publishes left.
  for (auto remote = remotes_.begin(); remote != remotes_.end();) {
    if (remote->second.machine == machine &&
        std::ranges::none_of(users, [&](const presence::User& user) {
          return user.xuid == remote->first;
        })) {
      Report(remote->second, false, events);
      remote = remotes_.erase(remote);
    } else {
      ++remote;
    }
  }
  for (auto& user : users) {
    if (!user.xuid || Published(user.xuid)) {
      continue;
    }
    auto [remote, added] = remotes_.try_emplace(user.xuid);
    remote->second.machine = machine;
    remote->second.heard_ms = now_ms;
    if (added || remote->second.user != user ||
        remote->second.on_lan != on_lan) {
      remote->second.user = std::move(user);
      remote->second.on_lan = on_lan;
      Report(remote->second, true, events);
    }
  }
}

void LivePresence::Report(const Remote& remote, bool online,
                          std::vector<Event>& events) {
  if (handlers_.presence) {
    events.push_back(
        [this, user = remote.user, online, on_lan = remote.on_lan] {
          handlers_.presence(user, online, on_lan);
        });
  }
}

void LivePresence::Tick(const Context& context) {
  const uint64_t now = context.now_ms;
  std::vector<Event> events;
  {
    std::lock_guard lock(mutex_);
    if (stopped_) {
      return;
    }
    if ((!published_.empty() || farewells_) && now >= next_beacon_ms_) {
      secure::Block nonce;
      Random(nonce);
      if (auto beacon = presence::EncodeBeacon(nonce, published_)) {
        context.outbound.push_back(
            {context.machine, kEveryone, true, std::move(*beacon)});
      }
      last_beacon_ms_ = now;
      if (published_.empty()) {
        --farewells_;
        next_beacon_ms_ = now + kChangeMs;
      } else {
        next_beacon_ms_ = now + kBeaconMs;
      }
    }
    for (auto sending = sending_.begin(); sending != sending_.end();) {
      if (now >= sending->next_ms) {
        context.outbound.push_back({context.machine, sending->destination,
                                    false, std::move(sending->copies.front())});
        sending->copies.erase(sending->copies.begin());
        sending->next_ms = now + kChangeMs;
      }
      if (sending->copies.empty()) {
        sending = sending_.erase(sending);
      } else {
        ++sending;
      }
    }
    for (auto remote = remotes_.begin(); remote != remotes_.end();) {
      if (now - remote->second.heard_ms > kTimeoutMs) {
        Report(remote->second, false, events);
        remote = remotes_.erase(remote);
      } else {
        ++remote;
      }
    }
    std::erase_if(
        seen_, [&](const auto& entry) { return now - entry.second > kSeenMs; });
  }
  Run(std::move(events));
}

// Presence isn't the title's, so it outlasts XNetCleanup.
void LivePresence::Reset() {}

void LivePresence::Stop() {
  std::vector<Event> events;
  {
    std::lock_guard lock(mutex_);
    stopped_ = true;
    for (const auto& [xuid, remote] : remotes_) {
      Report(remote, false, events);
    }
    remotes_.clear();
    sending_.clear();
  }
  Run(std::move(events));
}

void LivePresence::Run(std::vector<Event> events) {
  for (const auto& event : events) {
    event();
  }
}

}  // namespace xe::net
