/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/internet_transport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <utility>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/net/host_interfaces.h"
#include "xenia/net/nostr/relay_pool.h"
#include "xenia/net/port_mapper.h"

namespace xe::net {
namespace {

using Clock = std::chrono::steady_clock;
using secure::Mac;
using PeerId = LiveRoom::PeerId;

constexpr size_t kHeaderSize = 14;
// Frames from either side that wait for Receive.
constexpr size_t kQueueLimit = 512;
constexpr uint32_t kPumpWaitMs = 250;
constexpr auto kListingsTick = std::chrono::milliseconds(100);
// How long no relay may be reachable while one is needed before it's logged.
constexpr auto kRelaysDownWarning = std::chrono::seconds(15);
// A session left this soon after someone connected may be one the title
// refused.
constexpr auto kRefusalWindow = std::chrono::seconds(15);
// One left this long after plays with the host's version.
constexpr auto kAcceptedAfter = std::chrono::minutes(2);
// How long before the player is told the same again.
constexpr auto kWarningGap = std::chrono::minutes(5);
// How long going away waits for the relays to take what it said last.
constexpr auto kFlushTimeout = std::chrono::milliseconds(1000);
// Instances heard on the LAN this recently are reached there, not through the
// rooms as well.
constexpr auto kLanPreference = std::chrono::seconds(10);
// Never a session's, whose keys have the online type bits. It sorts before
// those so frames to a peer that shares a session too go through this room,
// which OnLan relies on.
constexpr KeyId kTestRoom = {};

class InternetTransport;

// Whether |frame| is worth sending again. TCP does that itself, and voice alone
// is of no use late.
bool WantsConfirmation(std::span<const uint8_t> frame) {
  const auto decoded = secure::DecodeFrame(frame);
  return decoded && secure::DatagramWithGameData(decoded->payload);
}

// Every internet transport alive, for LeaveInternet.
struct Registry {
  std::mutex mutex;
  std::set<InternetTransport*> transports;
};

Registry& registry() {
  static Registry registry;
  return registry;
}

// "95 seconds", "12 minutes" or "9 hours".
std::string RoughTime(std::chrono::seconds time) {
  if (time < std::chrono::minutes(2)) {
    return fmt::format("{} seconds", time.count());
  }
  const auto minutes = time.count() / 60;
  return minutes < 120 ? fmt::format("{} minutes", minutes)
                       : fmt::format("{} hours", minutes / 60);
}

void LogNat(NatType nat) {
  switch (nat) {
    case NatType::kOpen:
      XELOGI(
          "NAT: this PC has a public internet address, so players on any "
          "network can reach this PC");
      break;
    case NatType::kCone:
      XELOGI(
          "NAT: this network keeps one internet port for every destination, "
          "so players behind most NATs can connect to this PC");
      break;
    case NatType::kSymmetric:
      XELOGI(
          "NAT: this network gives each destination its own internet port (a "
          "symmetric NAT), so players behind strict NATs can't connect to "
          "this PC. UPnP or a forwarded port would help");
      break;
    case NatType::kNoUdp:
      XELOGW(
          "NAT: no STUN server answered, so players on other networks can't "
          "reach this PC. A firewall may be blocking UDP");
      break;
    default:
      XELOGI("NAT: too few STUN servers answered to tell what NAT this is");
      break;
  }
}

Mac Destination(std::span<const uint8_t> frame) {
  Mac mac;
  std::copy_n(frame.begin(), mac.size(), mac.begin());
  return mac;
}

Mac Source(std::span<const uint8_t> frame) {
  Mac mac;
  std::copy_n(frame.begin() + 6, mac.size(), mac.begin());
  return mac;
}

class InternetTransport final : public secure::PacketTransport {
 public:
  InternetTransport(std::unique_ptr<PacketTransport> lan, InternetConfig config)
      : lan_(std::move(lan)), config_(std::move(config)) {
    while (!config_.room.id) {
      std::array<uint8_t, sizeof(PeerId)> bytes;
      Random(bytes);
      for (uint8_t byte : bytes) {
        config_.room.id = config_.room.id << 8 | byte;
      }
    }
    if (!config_.test_room.empty()) {
      Join(kTestRoom, config_.test_room);
    }
    pump_ = std::thread([this] { Pump(); });
    std::lock_guard lock(registry().mutex);
    registry().transports.insert(this);
  }

  ~InternetTransport() override {
    {
      // Waits for a LeaveInternet under way.
      std::lock_guard lock(registry().mutex);
      registry().transports.erase(this);
    }
    stopping_ = true;
    lan_->Wake();
    pump_.join();
    // It tells the rooms what it found.
    if (nat_probe_.joinable()) {
      nat_probe_.join();
    }
    std::unique_ptr<PortMapper> mapper;
    {
      std::lock_guard lock(mutex_);
      mapper = std::move(mapper_);
    }
    // Removes the mappings, and runs nothing for this once it's gone.
    mapper.reset();
    std::map<KeyId, std::shared_ptr<LiveRoom>> rooms;
    {
      std::lock_guard lock(mutex_);
      rooms.swap(rooms_);
    }
    // The rooms use the relays and call back into this until they're gone.
    rooms.clear();
    listings_.reset();
    // So members hear the rooms' goodbyes and searches the listings close.
    if (relays_) {
      relays_->Flush(kFlushTimeout);
    }
    relays_.reset();
  }

  std::shared_ptr<nostr::RelayPool> SharedRelays() {
    std::lock_guard lock(mutex_);
    Relays();
    return relays_;
  }

  secure::Mac identity() const override { return lan_->identity(); }
  uint32_t mtu() const override { return lan_->mtu(); }
  bool healthy() const override { return lan_->healthy(); }

  int Send(std::span<const uint8_t> frame) override {
    if (frame.size() < kHeaderSize) {
      return lan_->Send(frame);
    }
    const Mac destination = Destination(frame);
    if (destination[0] & 1) {
      // Each instance once, however many rooms it shares with this one.
      std::set<PeerId> sent;
      for (const auto& room : Rooms()) {
        for (PeerId peer : room->connected()) {
          if (sent.insert(peer).second) {
            room->Send(peer, frame);
          }
        }
      }
      return lan_->Send(frame);
    }
    std::optional<PeerId> peer;
    {
      std::lock_guard lock(mutex_);
      const auto found = peers_.find(destination);
      if (found != peers_.end()) {
        peer = found->second;
      }
    }
    if (!peer) {
      return lan_->Send(frame);
    }
    // A peer that just left takes the frame nowhere, as a LAN without the
    // machine would.
    const bool confirm = WantsConfirmation(frame);
    for (const auto& room : Rooms()) {
      if (room->Send(*peer, frame, confirm)) {
        break;
      }
    }
    return int(frame.size());
  }

  bool Receive(std::vector<uint8_t>& frame, uint32_t timeout_ms) override {
    std::unique_lock lock(mutex_);
    cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                 [&] { return woken_ || !frames_.empty(); });
    if (std::exchange(woken_, false) || frames_.empty()) {
      return false;
    }
    frame = std::move(frames_.front());
    frames_.pop_front();
    return true;
  }

  void Wake() override {
    {
      std::lock_guard lock(mutex_);
      woken_ = true;
    }
    cv_.notify_all();
  }

  bool OnLan(const Mac& machine) const override {
    std::lock_guard lock(mutex_);
    return lan_heard_.contains(machine) || test_room_heard_.contains(machine);
  }

  bool SetPort(uint16_t port) override { return lan_->SetPort(port); }

  void JoinSession(const KeyId& id, const Key& key) override {
    std::vector<uint8_t> secret(id.begin(), id.end());
    secret.insert(secret.end(), key.begin(), key.end());
    const auto listings = Listings(false);
    const std::string host = listings ? listings->HostVersion(id) : "";
    const std::string& own = config_.listings.title_version;
    if (!host.empty() && !own.empty() && host != own) {
      XELOGI(
          "XNet: the session's host runs version {} of the title and this "
          "console {}, which not every title lets play together",
          host, own);
      std::lock_guard lock(mutex_);
      other_versions_[id] = {host, {}};
    }
    Join(id, secret);
  }

  void LeaveSession(const KeyId& id) override {
    std::shared_ptr<LiveRoom> room;
    std::string refused;
    {
      std::lock_guard lock(mutex_);
      const auto found = rooms_.find(id);
      if (found == rooms_.end()) {
        return;
      }
      room = std::move(found->second);
      rooms_.erase(found);
      if (mapper_) {
        mapper_->Unmap(room->port());
      }
      const auto other = other_versions_.extract(id);
      if (other && other.mapped().connected) {
        const auto& [version, connected] = other.mapped();
        const auto stayed = Clock::now() - *connected;
        if (stayed >= kAcceptedAfter) {
          accepted_versions_.insert(version);
        } else if (stayed < kRefusalWindow &&
                   !accepted_versions_.contains(version)) {
          refused = version;
        }
      }
    }
    if (!refused.empty()) {
      Warn(fmt::format(
          "If you couldn't join, the host has version {} and you have {}",
          refused, config_.listings.title_version));
    }
    // Gone here unless a Send still holds it, outside the lock its threads
    // take.
  }

  void Unanswered(const KeyId& id) override {
    bool alone;
    {
      std::lock_guard lock(mutex_);
      const auto found = rooms_.find(id);
      // Nobody is heard without a relay, which is told by itself.
      alone = found != rooms_.end() && found->second->alone() &&
              relays_->connected();
    }
    // A room that heard someone tells why they don't connect itself.
    if (alone) {
      Warn("Nobody in the session answered, the host may have left");
    }
  }

  void ListSession(const KeyId& id,
                   const secure::SessionListing& listing) override {
    if (auto listings = Listings(true)) {
      listings->List(id, listing);
    }
  }

  void UnlistSession(const KeyId& id) override {
    if (auto listings = Listings(false)) {
      listings->Unlist(id);
    }
  }

  void SearchSessions(
      std::function<void(std::vector<std::vector<uint8_t>> details)> done)
      override {
    if (auto listings = Listings(true)) {
      listings->Search(std::move(done));
    } else {
      done({});
    }
  }

  // What the destructor does but the relays, which stay for whatever still
  // runs.
  void Leave(std::chrono::milliseconds timeout) {
    std::map<KeyId, std::shared_ptr<LiveRoom>> rooms;
    std::shared_ptr<SessionListings> listings;
    nostr::RelayPool* relays;
    PortMapper* mapper;
    {
      std::lock_guard lock(mutex_);
      left_ = true;
      rooms.swap(rooms_);
      listings = std::move(listings_);
      relays = relays_.get();
      mapper = mapper_.get();
    }
    // Outside the lock, which the rooms' threads take.
    rooms.clear();
    listings.reset();
    if (relays) {
      relays->Flush(timeout);
    }
    if (mapper) {
      mapper->UnmapAll(timeout);
    }
  }

 private:
  // Under the lock.
  nostr::RelayPool& Relays() {
    if (!relays_) {
      relays_ = std::make_shared<nostr::RelayPool>(config_.relays);
    }
    return *relays_;
  }

  // Null without the title's secret, once left or, unless |make|, before the
  // first use.
  std::shared_ptr<SessionListings> Listings(bool make) {
    std::lock_guard lock(mutex_);
    if (!listings_ && make && !left_ &&
        !config_.listings.title_secret.empty()) {
      listings_ = std::make_shared<SessionListings>(Relays(), config_.listings);
    }
    return listings_;
  }

  void Join(const KeyId& id, std::span<const uint8_t> secret) {
    std::lock_guard lock(mutex_);
    if (left_ || rooms_.contains(id)) {
      return;
    }
    auto room = std::make_shared<LiveRoom>(
        Relays(), secret, config_.room,
        LiveRoom::Handlers{
            [this, id](PeerId peer, std::span<const uint8_t> frame) {
              Arrived(frame, peer, id == kTestRoom);
            },
            [this, id](PeerId) {
              std::lock_guard lock(mutex_);
              const auto other = other_versions_.find(id);
              if (other != other_versions_.end() && !other->second.connected) {
                other->second.connected = Clock::now();
              }
            },
            [this](PeerId peer) { Forget(peer); },
            [this, id](uint16_t from, uint16_t to) {
              std::lock_guard lock(mutex_);
              if (mapper_) {
                mapper_->Unmap(from);
                Forward(id, to);
              }
            },
            [this](PeerId peer, std::string_view reason) {
              if (!InReach(peer)) {
                Warn(reason);
              }
            }});
    if (config_.upnp && !mapper_) {
      mapper_ = std::make_unique<PortMapper>();
    }
    if (!nat_probe_.joinable() && !config_.stun_servers.empty()) {
      nat_probe_ = std::thread([this] { ProbeNat(); });
    }
    room->SetNat(nat_);
    const uint16_t port = room->port();
    rooms_[id] = std::move(room);
    Forward(id, port);
  }

  // Tells the rooms what NAT this machine is behind.
  void ProbeNat() {
    xe::threading::set_name("NAT Probe");
    std::vector<uint32_t> local;
    for (const auto& host : HostInterfaces()) {
      local.push_back(host.address);
    }
    const NatType nat = net::ProbeNat(config_.stun_servers, local);
    LogNat(nat);
    std::lock_guard lock(mutex_);
    nat_ = nat;
    for (const auto& [id, room] : rooms_) {
      room->SetNat(nat);
    }
  }

  // Has the router forward the port of room |id| and offers peers what it
  // forwards. Under the lock.
  void Forward(const KeyId& id, uint16_t port) {
    if (!mapper_) {
      return;
    }
    mapper_->Map(port, [this, id](uint16_t port,
                                  std::optional<PortMapper::Mapping> mapping) {
      if (!mapping) {
        return;
      }
      std::lock_guard lock(mutex_);
      const auto room = rooms_.find(id);
      if (room != rooms_.end() && room->second->port() == port) {
        room->second->SetForwarded(mapping->address, mapping->port);
      }
    });
  }

  // Whether |peer| is connected in any room.
  bool InReach(PeerId peer) {
    std::lock_guard lock(mutex_);
    return std::ranges::any_of(rooms_, [&](const auto& room) {
      const auto connected = room.second->connected();
      return std::ranges::find(connected, peer) != connected.end();
    });
  }

  std::vector<std::shared_ptr<LiveRoom>> Rooms() {
    std::lock_guard lock(mutex_);
    std::vector<std::shared_ptr<LiveRoom>> rooms;
    for (const auto& [id, room] : rooms_) {
      rooms.push_back(room);
    }
    return rooms;
  }

  void Pump() {
    xe::threading::set_name("Internet Transport LAN");
    std::vector<uint8_t> frame;
    auto next_tick = Clock::now();
    while (!stopping_) {
      if (lan_->Receive(frame, kPumpWaitMs)) {
        Arrived(frame, std::nullopt);
      }
      if (Clock::now() >= next_tick) {
        next_tick = Clock::now() + kListingsTick;
        if (auto listings = Listings(false)) {
          listings->Tick();
        }
        WatchRelays();
        WatchNat();
        WatchClock();
        TellWarnings();
      }
    }
  }

  // Tells the player |text| from the pump thread, as a room's thread may be
  // waited for under locks that |warned| would take.
  void Warn(std::string_view text) {
    std::lock_guard lock(mutex_);
    // Leaving closes every room, which is no news to a player who quits.
    if (!left_) {
      warnings_.emplace_back(text);
    }
  }

  void TellWarnings() {
    std::vector<std::string> warnings;
    {
      std::lock_guard lock(mutex_);
      warnings.swap(warnings_);
    }
    const auto now = Clock::now();
    for (const auto& text : warnings) {
      const auto [told, first] = warnings_told_.try_emplace(text, now);
      if (!first && now - told->second < kWarningGap) {
        continue;
      }
      told->second = now;
      if (config_.warned) {
        config_.warned(text);
      }
    }
  }

  // Warns once when nothing gets in over UDP though the internet is in reach.
  // On the pump thread.
  void WatchNat() {
    if (nat_warned_) {
      return;
    }
    {
      std::lock_guard lock(mutex_);
      if (nat_ != NatType::kNoUdp || !relays_->connected()) {
        return;
      }
    }
    nat_warned_ = true;
    Warn("Players can't reach you, a firewall may be blocking UDP");
  }

  // Warns once when the clock is so far off that others miss sessions this
  // machine lists, or this one theirs. On the pump thread.
  void WatchClock() {
    if (clock_warned_) {
      return;
    }
    nostr::RelayPool* relays;
    {
      std::lock_guard lock(mutex_);
      relays = relays_.get();
    }
    const auto offset = relays ? relays->clock_offset() : std::nullopt;
    if (!offset || std::chrono::abs(*offset) <=
                       config_.listings.freshness - config_.listings.refresh) {
      return;
    }
    clock_warned_ = true;
    const std::string off =
        fmt::format("{} {}", RoughTime(std::chrono::abs(*offset)),
                    offset->count() > 0 ? "fast" : "slow");
    XELOGW(
        "Nostr: this PC's clock is {}, so sessions over the internet may not "
        "show up or connect. Syncing the clock in the system's settings should "
        "fix it",
        off);
    Warn(fmt::format("This PC's clock is {}, sync it to play online", off));
  }

  // Logs once when rooms or listings need the relays and none is reachable,
  // and again when one is. On the pump thread.
  void WatchRelays() {
    nostr::RelayPool* relays;
    bool needed;
    {
      std::lock_guard lock(mutex_);
      relays = relays_.get();
      needed = !rooms_.empty() || listings_;
    }
    const bool reachable = relays && relays->connected();
    if (reachable && !relays_reached_) {
      relays_reached_ = true;
      if (config_.relays_reached) {
        config_.relays_reached();
      }
    }
    if (!needed || reachable) {
      if (relays_unreachable_since_ && relays_warned_ && reachable) {
        XELOGI("Nostr: the relays can be reached again");
      }
      relays_unreachable_since_.reset();
      relays_warned_ = false;
      return;
    }
    const auto now = Clock::now();
    if (!relays_unreachable_since_) {
      relays_unreachable_since_ = now;
    } else if (!relays_warned_ &&
               now - *relays_unreachable_since_ >= kRelaysDownWarning) {
      XELOGW(
          "Nostr: no relay can be reached, so sessions over the internet "
          "can't be listed, found or joined. Check the internet connection or "
          "network_nostr_relays.");
      Warn("No relay can be reached, so online sessions won't work");
      relays_warned_ = true;
      // Reaching them again is told as at first.
      relays_reached_ = false;
    }
  }

  // From the LAN when |peer| is empty.
  void Arrived(std::span<const uint8_t> frame, std::optional<PeerId> peer,
               bool test_room = false) {
    if (frame.size() < kHeaderSize) {
      return;
    }
    {
      std::lock_guard lock(mutex_);
      const Mac source = Source(frame);
      const auto now = Clock::now();
      if (peer) {
        const auto heard = lan_heard_.find(source);
        if (heard != lan_heard_.end() && now - heard->second < kLanPreference) {
          return;
        }
        peers_[source] = *peer;
        if (test_room) {
          test_room_heard_.insert(source);
        }
      } else {
        lan_heard_[source] = now;
        peers_.erase(source);
      }
      if (frames_.size() == kQueueLimit) {
        frames_.pop_front();
      }
      frames_.emplace_back(frame.begin(), frame.end());
    }
    cv_.notify_one();
  }

  // Unless another room still reaches the peer. On a room's thread so it
  // takes no reference that could be the room's last.
  void Forget(PeerId peer) {
    std::lock_guard lock(mutex_);
    for (const auto& [id, room] : rooms_) {
      const auto connected = room->connected();
      if (std::find(connected.begin(), connected.end(), peer) !=
          connected.end()) {
        return;
      }
    }
    std::erase_if(peers_,
                  [&](const auto& entry) { return entry.second == peer; });
  }

  std::unique_ptr<PacketTransport> lan_;
  InternetConfig config_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::vector<uint8_t>> frames_;
  bool woken_ = false;
  // Where each MAC heard from a room was last heard.
  std::map<Mac, PeerId> peers_;
  // When each MAC heard on the LAN last was.
  std::map<Mac, Clock::time_point> lan_heard_;
  // The MACs heard in the test room, whose members are as if on the LAN.
  std::set<Mac> test_room_heard_;
  // Made on first use. These are only changed under the lock.
  std::shared_ptr<nostr::RelayPool> relays_;
  std::map<KeyId, std::shared_ptr<LiveRoom>> rooms_;
  std::shared_ptr<SessionListings> listings_;
  // The sessions whose host runs another version of the title.
  struct OtherVersion {
    std::string version;
    // When the first member connected.
    std::optional<Clock::time_point> connected;
  };
  std::map<KeyId, OtherVersion> other_versions_;
  // Those the title stayed in a session with.
  std::set<std::string> accepted_versions_;
  // Made with the first room when UPnP is on.
  std::unique_ptr<PortMapper> mapper_;
  // Unknown until the probe the first room starts is done.
  NatType nat_ = NatType::kUnknown;
  std::thread nat_probe_;
  // By LeaveInternet, after which nothing is joined or listed.
  bool left_ = false;
  // What the pump has yet to tell the player.
  std::vector<std::string> warnings_;

  std::atomic<bool> stopping_{false};
  std::thread pump_;
  // The pump's own.
  std::optional<Clock::time_point> relays_unreachable_since_;
  bool relays_warned_ = false;
  bool relays_reached_ = false;
  bool nat_warned_ = false;
  bool clock_warned_ = false;
  // When the player was last told each.
  std::map<std::string, Clock::time_point> warnings_told_;
};

}  // namespace

std::unique_ptr<secure::PacketTransport> OpenInternetTransport(
    std::unique_ptr<secure::PacketTransport> lan, InternetConfig config) {
  return std::make_unique<InternetTransport>(std::move(lan), std::move(config));
}

std::shared_ptr<nostr::RelayPool> InternetRelays(
    const secure::PacketTransport& transport) {
  std::lock_guard lock(registry().mutex);
  for (InternetTransport* internet : registry().transports) {
    if (internet == &transport) {
      return internet->SharedRelays();
    }
  }
  return nullptr;
}

void LeaveInternet(std::chrono::milliseconds timeout) {
  std::lock_guard lock(registry().mutex);
  for (InternetTransport* transport : registry().transports) {
    transport->Leave(timeout);
  }
}

}  // namespace xe::net
