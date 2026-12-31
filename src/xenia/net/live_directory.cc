/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/live_directory.h"

#include <algorithm>
#include <utility>

namespace xe::net {

namespace directory {
namespace {

// Records only Xenia sends. A query is its type, size, nonce, attempt and tag.
// An answer has an IV and the padding of its encrypted part in place of the
// attempt.
constexpr uint16_t kQueryType = 0x2058;
constexpr uint16_t kAnswerType = 0x2158;
constexpr size_t kQuerySize = 25;
constexpr size_t kAnswerHeaderSize = 33;
constexpr size_t kTagSize = 12;
// The flags of a listing's details.
constexpr uint8_t kListening = 0x01;
constexpr uint8_t kQosEnabled = 0x02;

uint32_t ReadBig(std::span<const uint8_t> bytes) {
  uint32_t value = 0;
  for (uint8_t byte : bytes) {
    value = (value << 8) | byte;
  }
  return value;
}

size_t ReadSize(std::span<const uint8_t> record) {
  return record[2] | size_t(record[3]) << 8;
}

void WriteHeader(std::span<uint8_t> record, uint16_t type, size_t size) {
  record[0] = uint8_t(type >> 8);
  record[1] = uint8_t(type);
  record[2] = uint8_t(size);
  record[3] = uint8_t(size >> 8);
}

}  // namespace

std::optional<Header> Peek(std::span<const uint8_t> wire) {
  if (wire.size() < 4 || ReadBig(wire.first(4))) {
    return std::nullopt;
  }
  const auto record = wire.subspan(4);
  if (record.size() < kQuerySize) {
    return std::nullopt;
  }
  const uint32_t type = ReadBig(record.first(2));
  if (type != kQueryType && type != kAnswerType) {
    return std::nullopt;
  }
  Header header;
  header.answer = type == kAnswerType;
  std::copy_n(record.begin() + 4, 8, header.nonce.begin());
  return header;
}

std::vector<uint8_t> EncodeQuery(const secure::RegistrationKeys& keys,
                                 const secure::Block& nonce, uint8_t attempt) {
  std::vector<uint8_t> wire(4 + kQuerySize, 0);
  const auto record = std::span(wire).subspan(4);
  WriteHeader(record, kQueryType, kQuerySize);
  std::copy(nonce.begin(), nonce.end(), record.begin() + 4);
  record[12] = attempt;
  const auto tag = secure::HmacSha1(keys.authentication, {record.first(13)});
  std::copy_n(tag.begin(), kTagSize, record.begin() + 13);
  return wire;
}

bool DecodeQuery(const secure::RegistrationKeys& keys,
                 std::span<const uint8_t> wire) {
  const auto header = Peek(wire);
  if (!header || header->answer) {
    return false;
  }
  const auto record = wire.subspan(4);
  if (ReadSize(record) != kQuerySize) {
    return false;
  }
  const auto tag = secure::HmacSha1(keys.authentication, {record.first(13)});
  return secure::ConstantTimeEqual(std::span(tag).first(kTagSize),
                                   record.subspan(13, kTagSize));
}

std::optional<std::vector<uint8_t>> EncodeAnswer(
    const secure::RegistrationKeys& keys, const Answer& answer) {
  std::vector<uint8_t> plain(answer.id.begin(), answer.id.end());
  plain.insert(plain.end(), answer.description.begin(),
               answer.description.end());
  const size_t padding = (8 - plain.size() % 8) % 8;
  plain.resize(plain.size() + padding, 0);
  const size_t size = kAnswerHeaderSize + plain.size();
  if (size > 0xFFFF) {
    return std::nullopt;
  }
  std::vector<uint8_t> wire(4 + size, 0);
  const auto record = std::span(wire).subspan(4);
  WriteHeader(record, kAnswerType, size);
  std::copy(answer.nonce.begin(), answer.nonce.end(), record.begin() + 4);
  secure::Block iv;
  Random(iv);
  std::copy(iv.begin(), iv.end(), record.begin() + 12);
  record[20] = uint8_t(padding);
  const auto ciphertext = secure::TripleDesCbc(keys.cipher, iv, plain, true);
  std::copy(ciphertext.begin(), ciphertext.end(),
            record.begin() + kAnswerHeaderSize);
  const auto tag =
      secure::HmacSha1(keys.authentication,
                       {record.first(21), record.subspan(kAnswerHeaderSize)});
  std::copy_n(tag.begin(), kTagSize, record.begin() + 21);
  return wire;
}

std::optional<Answer> DecodeAnswer(const secure::RegistrationKeys& keys,
                                   std::span<const uint8_t> wire) {
  const auto header = Peek(wire);
  if (!header || !header->answer) {
    return std::nullopt;
  }
  const auto record = wire.subspan(4);
  const size_t size = ReadSize(record);
  if (size < kAnswerHeaderSize + 8 || size > record.size()) {
    return std::nullopt;
  }
  const auto ciphertext =
      record.subspan(kAnswerHeaderSize, size - kAnswerHeaderSize);
  const size_t padding = record[20];
  if (ciphertext.size() % 8 || padding > 7 || padding > ciphertext.size() - 8) {
    return std::nullopt;
  }
  const auto tag =
      secure::HmacSha1(keys.authentication, {record.first(21), ciphertext});
  if (!secure::ConstantTimeEqual(std::span(tag).first(kTagSize),
                                 record.subspan(21, kTagSize))) {
    return std::nullopt;
  }
  secure::Block iv;
  std::copy_n(record.begin() + 12, 8, iv.begin());
  const auto plain = secure::TripleDesCbc(keys.cipher, iv, ciphertext, false);
  Answer answer;
  answer.nonce = header->nonce;
  std::copy_n(plain.begin(), 8, answer.id.begin());
  answer.description.assign(plain.begin() + 8, plain.end() - padding);
  return answer;
}

// The key, whether the host listens and answers QoS probes, the size of its
// QoS data in big endian, the data and the description.
std::vector<uint8_t> EncodeDetails(const KeyId& id, const QosListening* qos,
                                   std::span<const uint8_t> description) {
  std::vector<uint8_t> bytes(id.begin(), id.end());
  const size_t data_size = qos ? std::min(qos->data.size(), kQosDataLimit) : 0;
  bytes.push_back(uint8_t((qos ? kListening : 0) |
                          (qos && qos->enabled ? kQosEnabled : 0)));
  bytes.push_back(uint8_t(data_size >> 8));
  bytes.push_back(uint8_t(data_size));
  if (qos) {
    bytes.insert(bytes.end(), qos->data.begin(), qos->data.begin() + data_size);
  }
  bytes.insert(bytes.end(), description.begin(), description.end());
  return bytes;
}

std::optional<Details> DecodeDetails(std::span<const uint8_t> bytes) {
  constexpr size_t kHeaderSize = 11;
  if (bytes.size() < kHeaderSize) {
    return std::nullopt;
  }
  const uint8_t flags = bytes[8];
  const size_t data_size = size_t(bytes[9]) << 8 | bytes[10];
  if (data_size > kQosDataLimit || bytes.size() < kHeaderSize + data_size ||
      (!(flags & kListening) && (data_size || flags))) {
    return std::nullopt;
  }
  Details details;
  std::copy_n(bytes.begin(), 8, details.id.begin());
  const auto data = bytes.subspan(kHeaderSize, data_size);
  if (flags & kListening) {
    details.qos =
        QosListening{bool(flags & kQosEnabled), {data.begin(), data.end()}};
  }
  const auto description = bytes.subspan(kHeaderSize + data_size);
  details.description.assign(description.begin(), description.end());
  return details;
}

}  // namespace directory

namespace {

constexpr size_t kSessionLimit = 8;
// An IPv4 and a UDP header.
constexpr size_t kIpUdpHeaderSize = 28;
// A search asks this often, waiting as long again for the last answers.
constexpr unsigned kQueries = 3;
constexpr uint64_t kRetryMs = 250;
constexpr secure::Mac kEveryone{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
// How long QoS lookups of a session a search found beyond the LAN are
// answered from its listing, and for at most this many sessions.
constexpr uint64_t kRemoteMs = 120000;
constexpr size_t kRemoteLimit = 64;

secure::RegistrationKeys BroadcastKeys(const XNet& xnet) {
  const auto& keys = xnet.broadcast_keys();
  return {keys.authentication, keys.cipher};
}

}  // namespace

LiveDirectory::LiveDirectory(const XNet& xnet, uint32_t title_id)
    : keys_{BroadcastKeys(xnet), secure::DeriveTitle(title_id)},
      mtu_(xnet.mtu()) {}

// Searches still under way end without a word.
LiveDirectory::~LiveDirectory() = default;

uint32_t LiveDirectory::Advertise(const KeyId& id,
                                  std::span<const uint8_t> description,
                                  std::optional<secure::SessionSlots> slots,
                                  secure::ListingAttributes attributes) {
  if (!secure::OnlineKeyId(id)) {
    return kWsaInvalid;
  }
  directory::Answer answer;
  answer.id = id;
  answer.description.assign(description.begin(), description.end());
  // As large with any keys.
  const auto payload = directory::EncodeAnswer(keys_[0], answer);
  if (!payload || kIpUdpHeaderSize + payload->size() > mtu_) {
    return kWsaMessageSize;
  }
  std::lock_guard lock(mutex_);
  if (!sessions_.contains(id) && sessions_.size() >= kSessionLimit) {
    return kWsaNoBuffers;
  }
  sessions_[id] = {std::move(answer.description), slots, std::move(attributes)};
  return 0;
}

void LiveDirectory::Withdraw(const KeyId& id) {
  std::lock_guard lock(mutex_);
  sessions_.erase(id);
}

void LiveDirectory::Search(std::function<void(Descriptions)> done) {
  {
    std::lock_guard lock(mutex_);
    if (!stopped_) {
      Pending search;
      Random(search.nonce);
      search.done = std::move(done);
      searches_.push_back(std::move(search));
      return;
    }
  }
  done({});
}

bool LiveDirectory::Receive(const Context& context,
                            const secure::Frame& frame) {
  const auto header = directory::Peek(frame.payload);
  if (!header) {
    return false;
  }
  std::lock_guard lock(mutex_);
  if (!header->answer) {
    const auto keys = std::ranges::find_if(keys_, [&](const auto& keys) {
      return directory::DecodeQuery(keys, frame.payload);
    });
    // Only an online console lists its sessions.
    if (context.online && keys != keys_.end()) {
      for (const auto& [id, session] : sessions_) {
        if (auto payload = directory::EncodeAnswer(
                *keys, {header->nonce, id, session.description})) {
          context.outbound.push_back(
              {context.machine, frame.source, false, std::move(*payload)});
        }
      }
    }
    return true;
  }
  auto search = std::ranges::find(searches_, header->nonce, &Pending::nonce);
  if (search != searches_.end()) {
    for (const auto& keys : keys_) {
      if (auto answer = directory::DecodeAnswer(keys, frame.payload)) {
        search->found[answer->id] = std::move(answer->description);
        break;
      }
    }
  }
  return true;
}

void LiveDirectory::Tick(const Context& context) {
  const uint64_t now_ms = context.now_ms;
  std::vector<std::pair<std::function<void(Descriptions)>, Descriptions>>
      finished;
  {
    std::lock_guard lock(mutex_);
    UpdateListings(context);
    std::erase_if(remote_, [&](const auto& remote) {
      return now_ms >= remote.second.expires_ms;
    });
    for (auto search = searches_.begin(); search != searches_.end();) {
      if (context.online && !search->beyond) {
        search->beyond = std::make_shared<Beyond>();
        context.transport.SearchSessions(
            [beyond = search->beyond](Descriptions details) {
              std::lock_guard lock(beyond->mutex);
              beyond->details = std::move(details);
            });
      }
      if (context.online && search->queries < kQueries) {
        if (now_ms >= search->next_ms) {
          for (const auto& keys : keys_) {
            context.outbound.push_back(
                {context.machine, kEveryone, true,
                 directory::EncodeQuery(keys, search->nonce,
                                        uint8_t(search->queries))});
          }
          ++search->queries;
          search->next_ms = now_ms + kRetryMs;
        }
        ++search;
        continue;
      }
      bool found_beyond = true;
      if (context.online) {
        std::lock_guard beyond_lock(search->beyond->mutex);
        found_beyond = search->beyond->details.has_value();
      }
      if (context.online && (now_ms < search->next_ms || !found_beyond)) {
        ++search;
        continue;
      }
      Descriptions descriptions;
      if (context.online) {
        // This console's own sessions as they are now.
        for (const auto& [id, session] : sessions_) {
          search->found[id] = session.description;
        }
        Descriptions details;
        {
          std::lock_guard beyond_lock(search->beyond->mutex);
          details = std::move(*search->beyond->details);
        }
        AddBeyond(*search, details, now_ms);
        for (auto& [id, description] : search->found) {
          descriptions.push_back(std::move(description));
        }
      }
      finished.emplace_back(std::move(search->done), std::move(descriptions));
      search = searches_.erase(search);
    }
  }
  for (auto& [done, descriptions] : finished) {
    done(std::move(descriptions));
  }
}

bool LiveDirectory::AnswerQos(const Context& context, const QosTarget& target,
                              QosResult& result) {
  std::lock_guard lock(mutex_);
  const auto remote = remote_.find(target.id);
  if (remote == remote_.end() || context.now_ms >= remote->second.expires_ms) {
    return false;
  }
  result = remote->second.qos;
  return true;
}

void LiveDirectory::UpdateListings(const Context& context) {
  for (auto listed = listed_.begin(); listed != listed_.end();) {
    const auto session = sessions_.find(listed->first);
    if (context.online && session != sessions_.end() && session->second.slots) {
      ++listed;
      continue;
    }
    context.transport.UnlistSession(listed->first);
    listed = listed_.erase(listed);
  }
  if (!context.online) {
    return;
  }
  for (const auto& [id, session] : sessions_) {
    if (!session.slots) {
      continue;
    }
    const auto qos = context.qos_listens.find(id);
    secure::SessionListing listing{
        *session.slots,
        directory::EncodeDetails(
            id, qos != context.qos_listens.end() ? &qos->second : nullptr,
            session.description),
        session.attributes};
    auto [listed, added] = listed_.try_emplace(id);
    if (added || listed->second != listing) {
      context.transport.ListSession(id, listing);
      listed->second = std::move(listing);
    }
  }
}

void LiveDirectory::AddBeyond(Pending& search, const Descriptions& details,
                              uint64_t now_ms) {
  // What the LAN tells is newer.
  for (const auto& [id, description] : search.found) {
    remote_.erase(id);
  }
  for (const auto& bytes : details) {
    auto session = directory::DecodeDetails(bytes);
    if (!session || !secure::OnlineKeyId(session->id) ||
        search.found.contains(session->id) ||
        (remote_.size() >= kRemoteLimit && !remote_.contains(session->id))) {
      continue;
    }
    remote_[session->id] = {QosAnswer(session->qos ? &*session->qos : nullptr),
                            now_ms + kRemoteMs};
    search.found[session->id] = std::move(session->description);
  }
}

void LiveDirectory::Reset() {
  std::vector<Pending> searches;
  {
    std::lock_guard lock(mutex_);
    searches = std::exchange(searches_, {});
    remote_.clear();
  }
  for (auto& search : searches) {
    search.done({});
  }
}

void LiveDirectory::Stop() {
  {
    std::lock_guard lock(mutex_);
    stopped_ = true;
  }
  Reset();
}

}  // namespace xe::net
