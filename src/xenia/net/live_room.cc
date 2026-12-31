/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/live_room.h"

#include <array>
#include <atomic>
#include <charconv>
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
#include "xenia/net/nostr/event.h"
#include "xenia/net/nostr/relay_pool.h"
#include "xenia/net/nostr/seal.h"
#include "xenia/net/peer_link.h"
#include "xenia/net/xnet_secure.h"

#include "third_party/libjuice/include/juice/juice.h"

// libjuice's own, which fills its table on first use without a lock.
extern "C" uint32_t juice_crc32(const void* data, size_t size);
#include "third_party/rapidjson/include/rapidjson/document.h"
#include "third_party/rapidjson/include/rapidjson/stringbuffer.h"
#include "third_party/rapidjson/include/rapidjson/writer.h"

namespace xe::net {
namespace {

using Clock = std::chrono::steady_clock;

// Ephemeral, NIP-01's 20000-29999.
constexpr uint32_t kSignalKind = 23360;
// Relays hand out what they still hold to new subscriptions.
constexpr int64_t kFreshSeconds = 60;
constexpr auto kTick = std::chrono::milliseconds(250);
// While something is due on a link.
constexpr auto kLinkTick = std::chrono::milliseconds(20);
constexpr auto kLossReportGap = std::chrono::seconds(10);
// Hellos sent back to newcomers, at most this often.
constexpr auto kHelloReplyGap = std::chrono::seconds(2);
// Ports tried in turn when another program has the room's.
constexpr int kPortAttempts = 5;
// Below libjuice's own server reflexive candidates, which reach the same port.
constexpr uint32_t kForwardedPriority = (100u << 24) | (32767u << 8) | 255u;

// The rooms' ports, so no two rooms in the process share one.
struct Ports {
  std::mutex mutex;
  std::set<uint16_t> taken;
};

Ports& ports() {
  static Ports ports;
  return ports;
}

// A port no other room has, from the dynamic range.
uint16_t TakePort() {
  std::lock_guard lock(ports().mutex);
  while (true) {
    std::array<uint8_t, 2> bytes;
    Random(bytes);
    const uint16_t port =
        uint16_t(49152 + ((bytes[0] << 8 | bytes[1]) % 16384));
    if (ports().taken.insert(port).second) {
      return port;
    }
  }
}

void ReleasePort(uint16_t port) {
  std::lock_guard lock(ports().mutex);
  ports().taken.erase(port);
}

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string PeerName(LiveRoom::PeerId peer) {
  return fmt::format("{:016x}", peer);
}

std::optional<LiveRoom::PeerId> ParsePeer(std::string_view text) {
  LiveRoom::PeerId peer = 0;
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), peer, 16);
  if (text.size() != 16 || error != std::errc() ||
      end != text.data() + text.size()) {
    return std::nullopt;
  }
  return peer;
}

std::span<const uint8_t> AsBytes(std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

// "typ srflx" and the like from a candidate line.
// Offers an internet address, the STUN server's answer or a router's mapping.
bool HasInternetAddress(std::string_view description) {
  return description.find(" typ srflx") != std::string_view::npos;
}

std::string_view CandidateType(std::string_view candidate) {
  const size_t at = candidate.find(" typ ");
  if (at == std::string_view::npos) {
    return "unknown";
  }
  const std::string_view rest = candidate.substr(at + 5);
  return rest.substr(0, rest.find(' '));
}

// Its warnings include sends to addresses this machine has no route to.
void LogJuice(juice_log_level_t level, const char* message) {
  if (level >= JUICE_LOG_LEVEL_ERROR) {
    XELOGW("ICE: {}", message);
  } else {
    XELOGD("ICE: {}", message);
  }
}

struct Signal {
  std::string type;
  LiveRoom::PeerId from = 0;
  std::optional<LiveRoom::PeerId> to;
  std::string description;
  // The sender's NatName.
  std::string nat;
  // Whether the sender puts a PeerLink on the connection.
  bool link = false;
};

std::string EncodeSignal(const Signal& signal) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  writer.StartObject();
  writer.Key("t");
  writer.String(signal.type.c_str());
  writer.Key("from");
  writer.String(PeerName(signal.from).c_str());
  if (signal.to) {
    writer.Key("to");
    writer.String(PeerName(*signal.to).c_str());
  }
  if (!signal.description.empty()) {
    writer.Key("sdp");
    writer.String(signal.description.c_str(),
                  rapidjson::SizeType(signal.description.size()));
  }
  if (!signal.nat.empty()) {
    writer.Key("nat");
    writer.String(signal.nat.c_str(), rapidjson::SizeType(signal.nat.size()));
  }
  if (signal.link) {
    writer.Key("link");
    writer.Bool(true);
  }
  writer.EndObject();
  return {buffer.GetString(), buffer.GetSize()};
}

std::optional<Signal> DecodeSignal(std::span<const uint8_t> json) {
  rapidjson::Document document;
  // Iterative, as nesting too deep would overflow the stack otherwise.
  document.Parse<rapidjson::kParseIterativeFlag>(
      reinterpret_cast<const char*>(json.data()), json.size());
  if (document.HasParseError() || !document.IsObject()) {
    return std::nullopt;
  }
  const auto string = [&](const char* name) -> std::optional<std::string> {
    const auto member = document.FindMember(name);
    if (member == document.MemberEnd() || !member->value.IsString()) {
      return std::nullopt;
    }
    return std::string(member->value.GetString(),
                       member->value.GetStringLength());
  };
  const auto type = string("t");
  const auto from = string("from");
  if (!type || !from) {
    return std::nullopt;
  }
  Signal signal;
  signal.type = *type;
  const auto from_peer = ParsePeer(*from);
  if (!from_peer) {
    return std::nullopt;
  }
  signal.from = *from_peer;
  if (const auto to = string("to")) {
    signal.to = ParsePeer(*to);
    if (!signal.to) {
      return std::nullopt;
    }
  }
  signal.description = string("sdp").value_or("");
  signal.nat = string("nat").value_or("");
  const auto link = document.FindMember("link");
  signal.link = link != document.MemberEnd() && link->value.IsTrue();
  return signal;
}

}  // namespace

struct LiveRoom::State {
  // What a libjuice agent's callbacks need, which outlives none of them.
  struct AgentContext {
    AgentContext(State* state, PeerId peer, uint64_t session, bool linked)
        : state(state),
          peer(peer),
          session(session),
          linked(linked),
          link(state->config.ordered,
               {[this](auto packet) { return connected && Transmit(packet); },
                [this](auto data) { Deliver(data); }}) {}

    void Deliver(std::span<const uint8_t> data) {
      if (state->handlers.received) {
        state->handlers.received(peer, data);
      }
    }

    bool Transmit(std::span<const uint8_t> packet) {
      return juice_send(agent, reinterpret_cast<const char*>(packet.data()),
                        packet.size()) == JUICE_ERR_SUCCESS;
    }

    State* const state;
    const PeerId peer;
    const uint64_t session;
    // Whether the peer has a link too, otherwise data is sent as it is.
    const bool linked;
    // Set before anything arrives.
    juice_agent_t* agent = nullptr;
    std::atomic<bool> connected{false};
    PeerLink link;
    Clock::time_point losses_reported = Clock::now();
  };

  struct Peer {
    juice_agent_t* agent = nullptr;
    std::unique_ptr<AgentContext> context;
    // This side sent the offer.
    bool offering = false;
    bool connected = false;
    Clock::time_point started;
    // What the two sides' details showed, which tells why they didn't
    // connect.
    bool described = false;
    bool local_internet = false;
    bool remote_internet = false;
  };

  // Why a peer isn't connected.
  struct Reason {
    std::string_view detail;
    // For the player, empty when nothing went wrong.
    std::string_view brief = {};
  };

  // Why |peer| didn't connect, as far as the two sides' details and NATs
  // tell. On the room's thread.
  Reason Unreachable(PeerId id, const Peer& peer) const {
    if (!peer.described) {
      return {"didn't answer and may have left the session"};
    }
    if (!peer.local_internet) {
      if (config.stun_host.empty()) {
        return {
            "couldn't connect: no STUN server is set (network_stun_servers), "
            "so only players on this network can reach this PC",
            "Can't reach a player, no STUN server is set"};
      }
      return {
          "couldn't connect: this PC got no internet address from the STUN "
          "server, so players on other networks can't reach this PC. A "
          "firewall may be blocking UDP",
          "Can't reach a player, a firewall may be blocking UDP"};
    }
    if (!peer.remote_internet) {
      return {
          "couldn't connect: their network gave Xenia no internet address, so "
          "they can't be reached from other networks",
          "Can't reach a player, their network may be blocking UDP"};
    }
    const bool local_symmetric = nat == NatType::kSymmetric;
    const auto remote = peer_nats.find(id);
    const bool remote_symmetric =
        remote != peer_nats.end() && remote->second == NatType::kSymmetric;
    if (local_symmetric && remote_symmetric) {
      return {
          "couldn't connect: both networks give each destination its own "
          "internet port (symmetric NAT), so neither can aim at the other. "
          "UPnP or a forwarded port on either side should fix it",
          "Can't reach a player, one of you needs UPnP or a forwarded port"};
    }
    if (local_symmetric) {
      return {
          "couldn't connect: this PC's network gives each destination its own "
          "internet port (symmetric NAT), which their network doesn't let in. "
          "UPnP or a forwarded port on this side should fix it",
          "Can't reach a player, you need UPnP or a forwarded port"};
    }
    if (remote_symmetric) {
      return {
          "couldn't connect: their network gives each destination its own "
          "internet port (symmetric NAT), which this PC's network doesn't let "
          "in. UPnP or a forwarded port on their side should fix it",
          "Can't reach a player, they need UPnP or a forwarded port"};
    }
    return {
        "couldn't connect: neither network lets a direct connection in. "
        "Turning on UPnP on either player's router, or forwarding a port, "
        "should fix it",
        "Can't reach a player, one of you needs UPnP or a forwarded port"};
  }

  State(nostr::RelayPool& relays, std::span<const uint8_t> secret,
        Config config, Handlers handlers)
      : relays(relays),
        config(std::move(config)),
        handlers(std::move(handlers)),
        keys(nostr::Keys::Generate()),
        tag(nostr::ToHex(nostr::Derive(secret, "xenia room tag"))),
        key(nostr::Derive(secret, "xenia room key")) {
    port = TakePort();
    self = this->config.id;
    while (!self) {
      std::array<uint8_t, sizeof(PeerId)> id_bytes;
      Random(id_bytes);
      for (uint8_t byte : id_bytes) {
        self = self << 8 | byte;
      }
    }
  }

  void Post(std::function<void()> task) {
    {
      std::lock_guard lock(tasks_mutex);
      tasks.push_back(std::move(task));
    }
    tasks_cv.notify_one();
  }

  void Run() {
    xe::threading::set_name("Live Room");
    std::unique_lock lock(tasks_mutex);
    while (!stopping) {
      tasks_cv.wait_for(lock, links_due ? kLinkTick : kTick,
                        [&] { return stopping || !tasks.empty(); });
      if (stopping) {
        break;
      }
      auto pending = std::move(tasks);
      tasks.clear();
      lock.unlock();
      for (auto& task : pending) {
        task();
      }
      Tick();
      lock.lock();
    }
  }

  void Tick() {
    const auto now = Clock::now();
    if (now >= next_hello) {
      Publish({"hello", self});
      next_hello = now + config.hello_interval;
    }
    struct Stalled {
      PeerId id;
      Reason reason;
    };
    std::vector<Stalled> stalled;
    {
      std::lock_guard lock(peers_mutex);
      for (const auto& [id, peer] : peers) {
        if (!peer.connected && now - peer.started > config.connect_timeout) {
          stalled.push_back({id, Unreachable(id, peer)});
        }
      }
    }
    for (const auto& peer : stalled) {
      Drop(peer.id, peer.reason);
    }
    TickLinks();
  }

  void TickLinks() {
    // They stay without the lock as only this thread drops peers.
    std::vector<AgentContext*> linked;
    {
      std::lock_guard lock(peers_mutex);
      for (const auto& [id, peer] : peers) {
        if (peer.connected && peer.context->linked) {
          linked.push_back(peer.context.get());
        }
      }
    }
    links_due = false;
    const auto now = Clock::now();
    for (AgentContext* context : linked) {
      if (context->link.Tick(now)) {
        links_due = true;
      }
      if (now - context->losses_reported >= kLossReportGap) {
        context->losses_reported = now;
        ReportLosses(*context);
      }
    }
  }

  // Has the room's thread tick the links soon.
  void LinkDue() {
    if (!links_due.exchange(true)) {
      Post([] {});
    }
  }

  static void ReportLosses(AgentContext& context) {
    const auto losses = context.link.TakeLosses();
    if (losses.lost) {
      XELOGI(
          "ICE: {} of the last {} packets from peer {} got lost, up to {} in a "
          "row. {} arrived when sent again",
          losses.lost, losses.packets, PeerName(context.peer), losses.longest,
          losses.recovered);
    }
  }

  // Under the peers' lock.
  bool SendTo(const Peer& peer, std::span<const uint8_t> data, bool confirm) {
    AgentContext& context = *peer.context;
    if (!context.linked) {
      return context.Transmit(data);
    }
    const bool sent = context.link.Send(data, confirm, Clock::now());
    if (confirm) {
      LinkDue();
    }
    return sent;
  }

  void Publish(Signal signal) {
    signal.nat = NatName(nat);
    signal.link = true;
    nostr::Event event;
    event.created_at = Now();
    event.kind = kSignalKind;
    event.tags = {{"x", tag}};
    event.content = nostr::Seal(key, AsBytes(EncodeSignal(signal)),
                                AsBytes(std::to_string(kSignalKind)));
    nostr::Sign(event, keys);
    relays.Publish(event);
  }

  void Received(const nostr::Event& event) {
    const int64_t now = Now();
    if (event.created_at < now - kFreshSeconds ||
        event.created_at > now + kFreshSeconds) {
      return;
    }
    const auto plain =
        nostr::Open(key, event.content, AsBytes(std::to_string(kSignalKind)));
    const auto signal = plain ? DecodeSignal(*plain) : std::nullopt;
    if (!signal || signal->from == self ||
        (signal->to && *signal->to != self)) {
      return;
    }
    if (!signal->nat.empty()) {
      peer_nats[signal->from] = ParseNat(signal->nat);
    }
    if (signal->type == "hello") {
      Hello(signal->from, signal->link);
    } else if (signal->type == "offer") {
      Offer(signal->from, signal->description, signal->link);
    } else if (signal->type == "answer") {
      Answer(signal->from, signal->description);
    } else if (signal->type == "bye") {
      Drop(signal->from, {"left"});
    }
  }

  bool Known(PeerId id) {
    std::lock_guard lock(peers_mutex);
    return peers.contains(id);
  }

  // The larger id offers so two peers never both do.
  void Hello(PeerId from, bool linked) {
    if (Known(from)) {
      return;
    }
    if (self > from) {
      Start(from, true, {}, linked);
      return;
    }
    const auto now = Clock::now();
    if (now - last_hello_reply >= kHelloReplyGap) {
      last_hello_reply = now;
      Publish({"hello", self});
    }
  }

  void Offer(PeerId from, const std::string& description, bool linked) {
    bool restart = false;
    {
      std::lock_guard lock(peers_mutex);
      const auto found = peers.find(from);
      if (found != peers.end()) {
        if (found->second.offering && self > from) {
          return;
        }
        restart = true;
      }
    }
    if (restart) {
      Drop(from, {"started over"});
    }
    Start(from, false, description, linked);
  }

  void Answer(PeerId from, const std::string& description) {
    juice_agent_t* agent = nullptr;
    {
      std::lock_guard lock(peers_mutex);
      const auto found = peers.find(from);
      if (found == peers.end() || !found->second.offering) {
        return;
      }
      agent = found->second.agent;
      found->second.described = true;
      found->second.remote_internet = HasInternetAddress(description);
    }
    // Only this thread destroys agents.
    if (juice_set_remote_description(agent, description.c_str()) < 0) {
      Drop(from, {"sent an answer that doesn't parse"});
      return;
    }
    juice_set_remote_gathering_done(agent);
  }

  void Start(PeerId peer, bool offering, const std::string& offer,
             bool linked) {
    for (int attempt = 0; attempt < kPortAttempts; ++attempt) {
      auto context =
          std::make_unique<AgentContext>(this, peer, ++next_session, linked);
      juice_config_t juice_config = {};
      // The room's agents share its port, which a router may forward.
      juice_config.concurrency_mode = JUICE_CONCURRENCY_MODE_MUX;
      juice_config.local_port_range_begin = port;
      juice_config.local_port_range_end = port;
      if (!config.stun_host.empty()) {
        juice_config.stun_server_host = config.stun_host.c_str();
        juice_config.stun_server_port = config.stun_port;
      }
      juice_config.cb_state_changed = StateChanged;
      juice_config.cb_gathering_done = GatheringDone;
      juice_config.cb_recv = DataReceived;
      juice_config.user_ptr = context.get();
      juice_agent_t* agent = juice_create(&juice_config);
      if (!agent) {
        XELOGW("ICE: can't create an agent for peer {}", PeerName(peer));
        return;
      }
      context->agent = agent;
      if (!offering) {
        if (juice_set_remote_description(agent, offer.c_str()) < 0) {
          XELOGD("ICE: peer {} sent an offer that doesn't parse",
                 PeerName(peer));
          juice_destroy(agent);
          return;
        }
        juice_set_remote_gathering_done(agent);
      }
      // Binds the port, so it fails when another program has it. The
      // callbacks it starts run on this thread, after the peer is recorded.
      if (juice_gather_candidates(agent) < 0) {
        juice_destroy(agent);
        const uint16_t taken = port;
        port = TakePort();
        ReleasePort(taken);
        XELOGD("ICE: UDP port {} is taken, the room moves to {}", taken,
               uint16_t(port));
        if (handlers.moved) {
          handlers.moved(taken, port);
        }
        continue;
      }
      std::lock_guard lock(peers_mutex);
      Peer& entry = peers[peer];
      entry.agent = agent;
      entry.context = std::move(context);
      entry.offering = offering;
      entry.started = Clock::now();
      if (!offering) {
        entry.described = true;
        entry.remote_internet = HasInternetAddress(offer);
      }
      return;
    }
    XELOGW("ICE: no UDP port for peer {}", PeerName(peer));
    Failed(peer, "Can't reach a player, no UDP port is free");
  }

  // The agent of |peer| that |session| was made for, if it's still there.
  juice_agent_t* Current(PeerId peer, uint64_t session) {
    std::lock_guard lock(peers_mutex);
    const auto found = peers.find(peer);
    return found != peers.end() && found->second.context->session == session
               ? found->second.agent
               : nullptr;
  }

  void Gathered(PeerId peer, uint64_t session) {
    juice_agent_t* agent = Current(peer, session);
    if (!agent) {
      return;
    }
    std::array<char, JUICE_MAX_SDP_STRING_LEN> description;
    if (juice_get_local_description(agent, description.data(),
                                    description.size()) < 0) {
      Drop(peer, {"has no local description"});
      return;
    }
    std::string sent = description.data();
    {
      std::lock_guard lock(forwarded_mutex);
      if (!forwarded_address.empty()) {
        sent = AddForwardedCandidate(sent, forwarded_address, forwarded_port);
      }
    }
    bool offering;
    {
      std::lock_guard lock(peers_mutex);
      Peer& entry = peers[peer];
      offering = entry.offering;
      entry.local_internet = HasInternetAddress(sent);
    }
    Publish({offering ? "offer" : "answer", self, peer, std::move(sent)});
  }

  void Changed(PeerId peer, uint64_t session, juice_state_t juice_state) {
    juice_agent_t* agent = Current(peer, session);
    if (!agent) {
      return;
    }
    if (juice_state == JUICE_STATE_FAILED) {
      Reason reason;
      {
        std::lock_guard lock(peers_mutex);
        const Peer& entry = peers[peer];
        reason = entry.connected
                     ? Reason{"lost the connection, they may have quit or lost "
                              "their network",
                              "Lost the connection to a player"}
                     : Unreachable(peer, entry);
      }
      Drop(peer, reason);
      return;
    }
    if (juice_state != JUICE_STATE_CONNECTED &&
        juice_state != JUICE_STATE_COMPLETED) {
      return;
    }
    bool linked;
    {
      std::lock_guard lock(peers_mutex);
      Peer& entry = peers[peer];
      if (std::exchange(entry.connected, true)) {
        return;
      }
      entry.context->connected = true;
      linked = entry.context->linked;
    }
    std::array<char, JUICE_MAX_CANDIDATE_SDP_STRING_LEN> local, remote;
    if (juice_get_selected_candidates(agent, local.data(), local.size(),
                                      remote.data(), remote.size()) == 0) {
      XELOGI("ICE: connected to peer {}, {} to {}", PeerName(peer),
             CandidateType(local.data()), CandidateType(remote.data()));
    } else {
      XELOGI("ICE: connected to peer {}", PeerName(peer));
    }
    if (!linked) {
      XELOGI(
          "ICE: peer {} runs an older Xenia, so packets that get lost aren't "
          "sent again",
          PeerName(peer));
    }
    if (handlers.connected) {
      handlers.connected(peer);
    }
  }

  void Failed(PeerId peer, std::string_view reason) {
    told_failure = true;
    if (handlers.failed) {
      handlers.failed(peer, reason);
    }
  }

  void Drop(PeerId peer, Reason reason) {
    Peer dropped;
    {
      std::lock_guard lock(peers_mutex);
      const auto found = peers.find(peer);
      if (found == peers.end()) {
        return;
      }
      dropped = std::move(found->second);
      peers.erase(found);
    }
    // No callback runs once this returns.
    juice_destroy(dropped.agent);
    ReportLosses(*dropped.context);
    if (reason.brief.empty()) {
      XELOGI("ICE: peer {} {}", PeerName(peer), reason.detail);
    } else {
      XELOGW("ICE: peer {} {}", PeerName(peer), reason.detail);
      Failed(peer, reason.brief);
    }
    if (dropped.connected && handlers.gone) {
      handlers.gone(peer);
    }
  }

  static void StateChanged(juice_agent_t*, juice_state_t juice_state,
                           void* user) {
    const auto& context = *static_cast<AgentContext*>(user);
    State* state = context.state;
    state->Post([state, peer = context.peer, session = context.session,
                 juice_state] { state->Changed(peer, session, juice_state); });
  }

  static void GatheringDone(juice_agent_t*, void* user) {
    const auto& context = *static_cast<AgentContext*>(user);
    State* state = context.state;
    state->Post([state, peer = context.peer, session = context.session] {
      state->Gathered(peer, session);
    });
  }

  static void DataReceived(juice_agent_t*, const char* data, size_t size,
                           void* user) {
    auto& context = *static_cast<AgentContext*>(user);
    const std::span bytes(reinterpret_cast<const uint8_t*>(data), size);
    if (context.linked) {
      if (context.link.Arrived(bytes, Clock::now())) {
        context.state->LinkDue();
      }
    } else {
      context.Deliver(bytes);
    }
  }

  nostr::RelayPool& relays;
  const Config config;
  const Handlers handlers;
  const nostr::Keys keys;
  const std::string tag;
  const nostr::Bytes32 key;
  PeerId self = 0;
  nostr::RelayPool::SubscriptionId subscription = 0;

  std::mutex tasks_mutex;
  std::condition_variable tasks_cv;
  std::deque<std::function<void()>> tasks;
  bool stopping = false;
  // Whether something is due on a link.
  std::atomic<bool> links_due{false};

  // Used on the room's thread only.
  Clock::time_point next_hello;
  Clock::time_point last_hello_reply;
  uint64_t next_session = 0;

  // Changed on the room's thread only.
  std::atomic<uint16_t> port{0};

  std::mutex forwarded_mutex;
  std::string forwarded_address;
  uint16_t forwarded_port = 0;

  std::atomic<NatType> nat{NatType::kUnknown};
  // What NAT each peer said it's behind. On the room's thread only.
  std::map<PeerId, NatType> peer_nats;

  // Changed on the room's thread only and read under the lock elsewhere.
  mutable std::mutex peers_mutex;
  std::map<PeerId, Peer> peers;
  // Whether |failed| was called.
  std::atomic<bool> told_failure{false};

  std::thread thread;
};

LiveRoom::LiveRoom(nostr::RelayPool& relays, std::span<const uint8_t> secret,
                   Config config, Handlers handlers)
    : state_(std::make_unique<State>(relays, secret, std::move(config),
                                     std::move(handlers))) {
  static std::once_flag juice_once;
  std::call_once(juice_once, [] {
    juice_set_log_handler(LogJuice);
    // Before any of libjuice's socket threads, which would race to fill it.
    juice_crc32(nullptr, 0);
  });
  nostr::Filter filter;
  filter.kinds = {kSignalKind};
  filter.tags = {{'x', {state_->tag}}};
  filter.since = Now() - kFreshSeconds;
  State* state = state_.get();
  state->subscription = relays.Subscribe(
      {filter}, {.event = [state](const nostr::Event& event) {
        state->Post([state, event] { state->Received(event); });
      }});
  state->thread = std::thread([state] { state->Run(); });
}

LiveRoom::~LiveRoom() {
  State& state = *state_;
  state.relays.Unsubscribe(state.subscription);
  {
    std::lock_guard lock(state.tasks_mutex);
    state.stopping = true;
  }
  state.tasks_cv.notify_one();
  state.thread.join();
  state.Publish({"bye", state.self});
  std::map<PeerId, State::Peer> peers;
  {
    std::lock_guard lock(state.peers_mutex);
    peers.swap(state.peers);
  }
  for (auto& [id, peer] : peers) {
    juice_destroy(peer.agent);
    State::ReportLosses(*peer.context);
    // One that never answered may have left before.
    if (!peer.connected && peer.described) {
      XELOGW("ICE: peer {} was still connecting when the session closed",
             PeerName(id));
      state.Failed(id,
                   "The session closed while a player was still connecting");
    }
  }
  ReleasePort(state.port);
}

LiveRoom::PeerId LiveRoom::id() const { return state_->self; }

uint16_t LiveRoom::port() const { return state_->port; }

void LiveRoom::SetNat(NatType nat) { state_->nat = nat; }

void LiveRoom::SetForwarded(std::string address, uint16_t port) {
  std::lock_guard lock(state_->forwarded_mutex);
  state_->forwarded_address = std::move(address);
  state_->forwarded_port = port;
}

std::string AddForwardedCandidate(std::string_view description,
                                  std::string_view address, uint16_t port) {
  const std::string line =
      fmt::format("a=candidate:forwarded 1 UDP {} {} {} typ srflx\r\n",
                  kForwardedPriority, address, port);
  std::string result(description);
  const size_t end = result.find("a=end-of-candidates");
  if (end != std::string::npos) {
    result.insert(end, line);
    return result;
  }
  if (!result.empty() && !result.ends_with("\r\n")) {
    result += "\r\n";
  }
  return result + line;
}

bool LiveRoom::Send(PeerId peer, std::span<const uint8_t> data, bool confirm) {
  std::lock_guard lock(state_->peers_mutex);
  const auto found = state_->peers.find(peer);
  return found != state_->peers.end() && found->second.connected &&
         state_->SendTo(found->second, data, confirm);
}

void LiveRoom::SendAll(std::span<const uint8_t> data) {
  std::lock_guard lock(state_->peers_mutex);
  for (const auto& [id, peer] : state_->peers) {
    if (peer.connected) {
      state_->SendTo(peer, data, false);
    }
  }
}

std::vector<LiveRoom::PeerId> LiveRoom::connected() const {
  std::lock_guard lock(state_->peers_mutex);
  std::vector<PeerId> ids;
  for (const auto& [id, peer] : state_->peers) {
    if (peer.connected) {
      ids.push_back(id);
    }
  }
  return ids;
}

bool LiveRoom::alone() const {
  std::lock_guard lock(state_->peers_mutex);
  return state_->peers.empty() && !state_->told_failure;
}

}  // namespace xe::net
