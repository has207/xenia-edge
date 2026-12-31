/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// Asio must be included before Windows headers to avoid macro conflicts
#include <asio.hpp>

#include "xenia/kernel/xam/xam_xnet.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/cpu/processor.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/xam/profile_manager.h"
#include "xenia/kernel/xam/xam_live.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_crypt.h"
#include "xenia/kernel/xboxkrnl/xecrypt_sha.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/kernel/xevent.h"
#include "xenia/kernel/xthread.h"
#include "xenia/memory.h"
#include "xenia/net/host_interfaces.h"
#include "xenia/net/internet_transport.h"
#include "xenia/net/nostr/relay_pool.h"
#include "xenia/net/packet_transport.h"
#include "xenia/net/title_servers/title_servers.h"
#include "xenia/net/xnet_secure.h"

DEFINE_string(network_transport, "tunnel",
              "How the console's network traffic travels. \"tunnel\" sends "
              "it straight to other Xenia instances on this LAN and, through "
              "network_nostr_relays, to those in this console's Live sessions "
              "over the internet. It is the better choice for Xenia-to-Xenia "
              "play. \"kai\" goes through an XLink Kai engine, which reaches "
              "Xbox 360 consoles and players over the internet in System Link "
              "games. It is the only way to play with real consoles, which "
              "Live sessions can't reach. \"off\" turns "
              "the network off for every title. While "
              "systemlink_cross_platform is on, titles with "
              "cross-platform System Link use the local network in place of "
              "the tunnel or Kai.",
              "Network");
DEFINE_bool(systemlink_cross_platform, false,
            "Lets Shadowrun, Lost Planet Colonies, Aliens: Colonial Marines "
            "and Universe at War: Earth Assault play System Link with Xbox "
            "360 consoles and Windows PCs on the local network. While it is "
            "on, these titles only play on the local network, not over XLink "
            "Kai or the tunnel. Turn it off to play them over Kai or the "
            "tunnel. Other Xenia instances need the same setting to join.",
            "Network");
DEFINE_string(systemlink_cross_platform_interface, "auto",
              "Network interface that cross-platform System Link uses. "
              "\"auto\" picks the one with the default route.",
              "Network");
DEFINE_string(network_kai_engine, "127.0.0.1",
              "IPv4 address of the XLink Kai engine. An engine on another "
              "machine needs \"Allow remote DDS connections\" turned on in its "
              "settings.",
              "Network");
DEFINE_int32(network_tunnel_port, 36020,
             "UDP port of the network tunnel, the same on every instance.",
             "Network");
DEFINE_string(network_tunnel_address, "255.255.255.255",
              "Where the network tunnel sends: the LAN broadcast address "
              "or the IPv4 address of one other instance.",
              "Network");
DEFINE_bool(network_live_local_only, false,
            "Keeps Live sessions on the local network. They aren't listed on "
            "the Nostr relays, searches don't look there and players over "
            "the internet can't join them. Files titles kept on Live aren't "
            "downloaded. Leaderboards show only your own scores, which are "
            "posted once you turn this off.",
            "Network");
DEFINE_bool(network_ignore_xstorage_version, true,
            "Gives titles the files they kept on Live even if the files are "
            "from a newer version of the title. Some titles crash or exit when "
            "they can't read them.",
            "Network");
UPDATE_from_bool(network_ignore_xstorage_version, 2026, 12, 23, 15, false);
DEFINE_string(network_test_room, "",
              "For testing play over the internet: Xenia instances that set "
              "the same room name join each other's network, as if they were "
              "on one LAN. Anyone who knows the name can join. Empty leaves "
              "it off.",
              "Network");
DEFINE_string(network_nostr_relays,
              "wss://nos.lol,wss://nostr.mom,wss://offchain.pub,"
              "wss://nostr.bitcoiner.social,wss://relay.nostr.net,"
              "wss://yabu.me,wss://relay.ditto.pub,wss://relay.snort.social",
              "Nostr relays, separated by commas, through which Xenia "
              "instances find each other to play over the internet.",
              "Network");
UPDATE_from_string(
    network_nostr_relays, 2026, 12, 17, 15,
    "wss://nos.lol wss://nostr.mom wss://offchain.pub "
    "wss://nostr.bitcoiner.social wss://relay.nostr.net "
    "wss://yabu.me wss://relay.ditto.pub wss://relay.snort.social");
DEFINE_bool(network_upnp, true,
            "Asks the router, with UPnP, to forward the ports Live sessions "
            "use from the internet while they last, so players behind "
            "stricter NATs can reach this one.",
            "Network");
DEFINE_bool(network_ordered_delivery, false,
            "When a packet from another player over the internet gets lost, "
            "keeps the ones after it for up to half a second until it is sent "
            "again, so the title gets them in order. It helps slow titles, "
            "such as turn-based ones, that stop when packets come out of "
            "order, and can add lag to fast ones. Packets with nothing but "
            "voice aren't sent again and never wait. TCP connections never "
            "wait either. It only affects what this PC receives, so each "
            "player should turn it on. Players with an older version of Xenia "
            "don't send lost packets again. Set it in the game's config.",
            "Network");
DEFINE_string(network_stun_servers,
              "stun.cloudflare.com:3478,stun.l.google.com:19302",
              "STUN servers, as host:port separated by commas, that tell "
              "Xenia its public address for play over the internet. "
              "Connections use the first. The first two that answer also "
              "tell what kind of NAT this network has. Empty reaches only "
              "instances on the same network.",
              "Network");
UPDATE_from_string(network_stun_servers, 2026, 12, 17, 15,
                   "stun.cloudflare.com:3478 stun.l.google.com:19302");
DEFINE_string(network_title_servers, "",
              "Servers, as host names or IPv4 addresses separated by commas, "
              "that titles find in place of their publisher's servers on "
              "Live and of the server Xenia runs for some titles. Titles reach "
              "no others. Set it in the game's config.",
              "Network");

namespace xe {
namespace kernel {
namespace xam {
namespace {

// An Ethernet header and a 1500 byte payload.
constexpr uint32_t kEthernetFrameLimit = 1514;
// Frames that arrived and wait for the title's callback.
constexpr size_t kReceiveQueueLimit = 256;

// Titles with cross-platform System Link derive their broadcast keys from
// their LAN key AES-CBC encrypted with key 0x43 and a zero IV, which only a
// console can compute.
struct CrossPlatformKey {
  net::Key lan_key;
  net::Key encrypted;
};
constexpr CrossPlatformKey kCrossPlatformKeys[] = {
    // Lost Planet Colonies.
    {{0xBF, 0xB2, 0x96, 0x96, 0x23, 0x9F, 0x88, 0xBF, 0x5F, 0x20, 0x0E, 0x47,
      0x96, 0x66, 0x47, 0xC6},
     {0xCF, 0x04, 0x4B, 0xED, 0x8C, 0xC1, 0xFF, 0x2E, 0x00, 0x70, 0x77, 0xA9,
      0xB7, 0x05, 0xDE, 0xD6}},
    // Shadowrun and Aliens: Colonial Marines.
    {{0xFE, 0xEF, 0xF0, 0x0D, 0x01, 0x02, 0x03, 0x04, 0x50, 0x60, 0x71, 0x72,
      0x8A, 0x8D, 0xA9, 0x9A},
     {0x85, 0x02, 0x0A, 0x99, 0x03, 0x67, 0x63, 0x69, 0x90, 0x09, 0x14, 0xC8,
      0xD8, 0x2C, 0x1B, 0x12}},
};

std::string KeyText(const net::Key& key) {
  std::string text;
  for (uint8_t byte : key) {
    text += fmt::format("{:02X}", byte);
  }
  return text;
}

std::optional<net::secure::ProtectionKeys> DeriveBroadcast(
    const net::Key& lan_key, bool cross_platform) {
  if (cross_platform) {
    const auto known = std::ranges::find(kCrossPlatformKeys, lan_key,
                                         &CrossPlatformKey::lan_key);
    if (known != std::end(kCrossPlatformKeys)) {
      return net::secure::DeriveBroadcast(
          known->encrypted,
          [](std::span<const uint8_t> input, net::secure::Sha1Digest& digest) {
            xboxkrnl::XeCryptSha(input.data(), uint32_t(input.size()), nullptr,
                                 0, nullptr, 0, digest.data(),
                                 uint32_t(digest.size()));
            return true;
          });
    }
    XELOGE(
        "System Link: LAN key {} has no cross-platform key so consoles won't "
        "see this title. On a modded console, call XeKeysAesCbc (xboxkrnl "
        "ordinal 587) with key 0x43, this LAN key as the 16-byte input, an "
        "output buffer, 16 zero bytes as the IV and 1 to encrypt, then add the "
        "LAN key and the output to kCrossPlatformKeys.",
        KeyText(lan_key));
  }
  return net::secure::DeriveBroadcast(
      lan_key,
      [](std::span<const uint8_t> input, net::secure::Sha1Digest& digest) {
        return xboxkrnl::XeKeysHmacSha(
            0x19, input.data(), uint32_t(input.size()), nullptr, 0, nullptr, 0,
            digest.data(), uint32_t(digest.size()));
      });
}

std::optional<uint32_t> ParseAddress(const std::string& text) {
  asio::error_code ec;
  const auto address = asio::ip::make_address_v4(text, ec);
  if (ec) {
    XELOGE("XNet: \"{}\" is not an IPv4 address", text);
    return std::nullopt;
  }
  return address.to_uint();
}

std::unique_ptr<net::secure::PacketTransport> OpenTransport(
    const net::secure::Mac& mac) {
  const std::string& name = cvars::network_transport;
  std::string error;
  std::unique_ptr<net::secure::PacketTransport> transport;
  if (name == "kai") {
    const auto engine = ParseAddress(cvars::network_kai_engine);
    if (!engine) {
      return nullptr;
    }
    transport = net::secure::OpenKaiTransport(
        mac, {*engine, net::secure::kKaiEngine.port}, error);
  } else if (name == "tunnel") {
    const auto destination = ParseAddress(cvars::network_tunnel_address);
    const int32_t port = cvars::network_tunnel_port;
    if (!destination) {
      return nullptr;
    }
    if (port <= 0 || port > 0xFFFF) {
      XELOGE("XNet: tunnel port {} is out of range", port);
      return nullptr;
    }
    transport = net::secure::OpenUdpTunnelTransport(
        mac, uint16_t(port), {{*destination, uint16_t(port)}}, error);
  } else {
    XELOGE("XNet: unknown transport \"{}\"", name);
    return nullptr;
  }
  if (!transport) {
    XELOGE("XNet: {}", error);
  }
  return transport;
}

// Adds the instances in this console's Live sessions and network_test_room to
// |lan| unless there are no relays or the STUN server doesn't parse. Sessions
// are listed under |title_id|, sealed with it and with |lan_key|.
std::unique_ptr<net::secure::PacketTransport> AddInternet(
    KernelState* kernel_state,
    std::unique_ptr<net::secure::PacketTransport> lan, uint32_t title_id,
    const net::Key& lan_key) {
  net::InternetConfig config;
  config.relays = net::nostr::SplitRelayList(cvars::network_nostr_relays);
  if (config.relays.empty()) {
    XELOGE("XNet: no Nostr relays to find other instances through");
    return lan;
  }
  // Separated like relays.
  for (const std::string& stun :
       net::nostr::SplitRelayList(cvars::network_stun_servers)) {
    const size_t colon = stun.rfind(':');
    uint32_t port = 0;
    bool valid = colon != std::string::npos && colon;
    if (valid) {
      const char* digits_end = stun.data() + stun.size();
      const auto [end, error] =
          std::from_chars(stun.data() + colon + 1, digits_end, port);
      valid =
          error == std::errc() && end == digits_end && port && port <= 0xFFFF;
    }
    if (!valid) {
      XELOGE("XNet: \"{}\" is not a STUN server as host:port", stun);
      return lan;
    }
    config.stun_servers.push_back({stun.substr(0, colon), uint16_t(port)});
  }
  if (!config.stun_servers.empty()) {
    config.room.stun_host = config.stun_servers[0].host;
    config.room.stun_port = config.stun_servers[0].port;
  }
  XELOGI("XNet: Live sessions reach the internet through {} Nostr relays",
         config.relays.size());
  config.room.ordered = cvars::network_ordered_delivery;
  const std::string& room = cvars::network_test_room;
  config.test_room.assign(room.begin(), room.end());
  config.listings.title_id = title_id;
  config.listings.title_version = kernel_state->emulator()->title_version();
  config.listings.title_secret.assign(lan_key.begin(), lan_key.end());
  config.upnp = cvars::network_upnp;
  config.relays_reached = [kernel_state] {
    ShowLiveToast(kernel_state, "Relay Connected");
  };
  config.warned = [kernel_state](std::string text) {
    ShowLiveToast(kernel_state, std::move(text));
  };
  return net::OpenInternetTransport(std::move(lan), std::move(config));
}

// Titles with cross-platform System Link play on the host network as a
// machine of the interface's subnet.
std::unique_ptr<net::secure::PacketTransport> OpenCrossPlatformTransport(
    net::secure::CrossPlatform& cross_platform, uint16_t port) {
  const std::string& name = cvars::systemlink_cross_platform_interface;
  const bool automatic = name.empty() || name == "auto";
  const auto host = net::FindHostInterface(automatic ? "" : name);
  if (!host) {
    std::string names;
    for (const auto& known : net::HostInterfaceNames()) {
      names += fmt::format("{}\"{}\"", names.empty() ? "" : ", ", known);
    }
    if (names.empty()) {
      XELOGE("System Link: no network interface that can broadcast is up");
    } else if (automatic) {
      XELOGE(
          "System Link: the default route doesn't lead through an interface "
          "that can broadcast. Set systemlink_cross_platform_interface to one "
          "of {}.",
          names);
    } else {
      XELOGE(
          "System Link: no interface named \"{}\" is up. Set "
          "systemlink_cross_platform_interface to one of {}.",
          name, names);
    }
    return nullptr;
  }
  // Peers come from the subnet so a /31, /32 or /0 has none.
  if (!host->mask || host->mask >= 0xFFFFFFFE) {
    XELOGE("System Link: interface \"{}\" is a /{} with no room for peers",
           host->name, std::popcount(host->mask));
    return nullptr;
  }
  std::string error;
  auto transport = net::secure::OpenHostTransport(*host, port, error);
  if (!transport) {
    XELOGE("System Link: {}", error);
    return nullptr;
  }
  const auto& mac = host->mac;
  XELOGI(
      "System Link: cross-platform on \"{}\", {}/{}, UDP port {}, MAC "
      "{:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",
      host->name, asio::ip::address_v4(host->address).to_string(),
      std::popcount(host->mask), port, mac[0], mac[1], mac[2], mac[3], mac[4],
      mac[5]);
  cross_platform = {host->address, host->mask, port};
  return transport;
}

// XTITLE_SERVER_INFO.
struct X_TITLE_SERVER_INFO {
  xe::be<uint32_t> server;
  xe::be<uint32_t> flags;
  char info[200];
};
static_assert_size(X_TITLE_SERVER_INFO, 0xD0);

// What XTitleServerCreateEnumerator leaves in its enumerator.
struct X_TITLE_SERVER_REQUEST {
  // Lists only servers with this info, all when empty.
  char info[200];
  xe::be<uint32_t> unknown;
  // A buffer for Live's answer, which the title allocates and leaves to xam.
  xe::be<uint32_t> response_size;
  xe::be<uint32_t> response_ptr;
};
static_assert_size(X_TITLE_SERVER_REQUEST, 0xD4);

// The IPv4 address of a host name or dotted address.
std::optional<uint32_t> ResolveIPv4(const std::string& host) {
  asio::error_code ec;
  const auto address = asio::ip::make_address_v4(host, ec);
  if (!ec) {
    return address.to_uint();
  }
  asio::io_context io;
  asio::ip::udp::resolver resolver(io);
  const auto results = resolver.resolve(asio::ip::udp::v4(), host, "", ec);
  if (ec || results.empty()) {
    return std::nullopt;
  }
  return results.begin()->endpoint().address().to_v4().to_uint();
}

// Lists network_title_servers once the title enumerates, after it filled in
// the request. All are listed whatever info the title asks for. The info is
// what Live's servers registered with.
class TitleServerEnumerator final : public XStaticUntypedEnumerator {
 public:
  TitleServerEnumerator(KernelState* kernel_state, size_t items_per_enumerate)
      : XStaticUntypedEnumerator(kernel_state, items_per_enumerate,
                                 sizeof(X_TITLE_SERVER_INFO)) {}
  ~TitleServerEnumerator() override {
    if (request_ && request_->response_ptr) {
      memory()->SystemHeapFree(request_->response_ptr);
    }
  }

  X_STATUS Open(uint32_t user_index, uint32_t flags) {
    return Initialize(user_index, kXLiveBaseApp, kTitleServerEnumerateMessage,
                      kTitleServerCloseMessage, flags, &request_);
  }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override {
    if (!listed_) {
      listed_ = true;
      List();
    }
    return XStaticUntypedEnumerator::WriteItems(buffer_data, buffer_size,
                                                written_count);
  }

 private:
  static constexpr uint32_t kXLiveBaseApp = 0xFC;
  static constexpr uint32_t kTitleServerCloseMessage = 0x5803A;

  void List() {
    for (const ListedTitleServer& server : ListTitleServers(kernel_state())) {
      auto* item = reinterpret_cast<X_TITLE_SERVER_INFO*>(AppendItem());
      item->server = server.address;
      std::memcpy(item->info, server.info.data(),
                  std::min(server.info.size(), sizeof(item->info) - 1));
    }
  }

  X_TITLE_SERVER_REQUEST* request_ = nullptr;
  bool listed_ = false;
};

std::optional<uint64_t> ParseXuid(std::string_view text) {
  if (text.starts_with("0x") || text.starts_with("0X")) {
    text.remove_prefix(2);
  }
  uint64_t xuid = 0;
  const auto parsed =
      std::from_chars(text.data(), text.data() + text.size(), xuid, 16);
  if (parsed.ec != std::errc() || parsed.ptr != text.data() + text.size()) {
    return std::nullopt;
  }
  return xuid;
}

// What the profile titles know by |xuid| signs its relay store posts with,
// kept in its folder from the first time.
std::optional<net::nostr::Bytes32> RelayStoreSecret(KernelState* kernel_state,
                                                    std::string_view xuid) {
  const auto value = ParseXuid(xuid);
  if (!value) {
    return std::nullopt;
  }
  auto* profiles = kernel_state->xam_state()->profile_manager();
  const UserProfile* profile = profiles->GetProfileLive(*value);
  if (!profile) {
    profile = profiles->GetProfile(*value);
  }
  if (!profile) {
    return std::nullopt;
  }
  const auto path =
      profiles->GetProfilePath(profile->xuid()) / "relay_store.key";
  net::nostr::Bytes32 secret;
  std::error_code error;
  if (std::filesystem::exists(path, error) || error) {
    // Never replaced, as what the profile posted with it is the key's.
    std::ifstream in(path, std::ios::binary);
    if (std::filesystem::file_size(path, error) != secret.size() ||
        !in.read(reinterpret_cast<char*>(secret.data()), secret.size())) {
      XELOGE("XNet: can't read the profile's relay store key from {}",
             xe::strip_pii(xe::path_to_utf8(path)));
      return std::nullopt;
    }
    return secret;
  }
  net::Random(secret);
  // Whole or not at all.
  auto partial = path;
  partial += ".partial";
  {
    std::ofstream out(partial, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(secret.data()), secret.size());
    out.flush();
    if (!out) {
      error = std::make_error_code(std::errc::io_error);
    }
  }
  if (!error) {
    std::filesystem::rename(partial, path, error);
  }
  if (error) {
    std::filesystem::remove(partial, error);
    XELOGW("XNet: the profile's relay store key can't be kept in {}",
           xe::strip_pii(xe::path_to_utf8(path)));
    return std::nullopt;
  }
  return secret;
}

std::optional<net::Key> TitleLanKey(KernelState* kernel_state) {
  auto module = kernel_state->GetExecutableModule();
  xex2_opt_lan_key* lan_key = nullptr;
  if (!module ||
      !module->xex_module()->GetOptHeader(XEX_HEADER_LAN_KEY, &lan_key) ||
      !lan_key) {
    return std::nullopt;
  }
  net::Key key;
  std::copy_n(lan_key->key, key.size(), key.begin());
  return key;
}

}  // namespace

bool XNetEnabled() { return cvars::network_transport != "off"; }

bool CrossPlatformTitle(KernelState* kernel_state) {
  auto module = kernel_state->GetExecutableModule();
  if (!module) {
    return false;
  }
  uint32_t system_flags = 0;
  module->GetOptHeader<uint32_t>(XEX_HEADER_SYSTEM_FLAGS, &system_flags);
  return system_flags & XEX_SYSTEM_CROSS_PLATFORM_SYSTEM_LINK;
}

bool CrossPlatformSystemLink(KernelState* kernel_state) {
  return cvars::systemlink_cross_platform && CrossPlatformTitle(kernel_state);
}

std::unique_ptr<net::XNet> CreateXNet(KernelState* kernel_state,
                                      uint16_t port) {
  if (!XNetEnabled()) {
    return nullptr;
  }
  auto module = kernel_state->GetExecutableModule();
  const xex2_opt_execution_info* execution =
      module ? module->xex_module()->opt_execution_info() : nullptr;
  const auto lan_key = TitleLanKey(kernel_state);
  if (!execution || !lan_key) {
    XELOGE("XNet: the title has no LAN key");
    return nullptr;
  }
  const net::Key& key = *lan_key;
  const bool cross_platform = CrossPlatformSystemLink(kernel_state);
  if (!cross_platform && CrossPlatformTitle(kernel_state)) {
    XELOGI(
        "System Link: the title has cross-platform System Link. Turn on "
        "systemlink_cross_platform to play it with consoles and PCs.");
  }
  auto broadcast = DeriveBroadcast(key, cross_platform);
  if (!broadcast) {
    XELOGE("XNet: no platform key to derive the LAN keys");
    return nullptr;
  }

  net::secure::AssociationConfig association;
  std::unique_ptr<net::secure::PacketTransport> transport;
  const bool internet = !cross_platform &&
                        cvars::network_transport == "tunnel" &&
                        !cvars::network_live_local_only;
  if (cross_platform) {
    association.cross_platform.emplace();
    transport = OpenCrossPlatformTransport(*association.cross_platform, port);
  } else {
    transport = OpenTransport(kernel_state->xconfig()->mac_address());
    if (transport && internet) {
      transport = AddInternet(kernel_state, std::move(transport),
                              kernel_state->emulator()->game_title_id(), key);
    }
  }
  if (!transport) {
    return nullptr;
  }
  // What players leave for each other goes over its relays.
  const net::secure::PacketTransport* internet_transport =
      internet ? transport.get() : nullptr;
  const auto mac = transport->identity();

  association.broadcast = *broadcast;
  association.freshness_time = [] { return Clock::QueryGuestSystemTime(); };
  const auto* version = kernel_state->GetKernelVersion();
  association.metadata = net::secure::MakeMetadata(
      execution->title_id, execution->version_value, version->major,
      version->minor, version->build, uint8_t(version->qfe));
  association.mtu = transport->mtu();
  uint32_t address;
  if (association.cross_platform) {
    address = association.cross_platform->address;
  } else {
    // A console without DHCP picks an RFC 3927 address. Peers only display
    // it since frames go by MAC.
    address = 0xA9FE0000 | (uint32_t(1 + mac[4] % 254) << 8) | mac[5];
    XELOGI(
        "XNet: {} transport, MAC "
        "{:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",
        cvars::network_transport, mac[0], mac[1], mac[2], mac[3], mac[4],
        mac[5]);
  }
  auto xnet = std::make_unique<net::XNet>(address, std::move(transport),
                                          std::move(association));
  xnet->SetSystemLinkPort(port);
  if (cvars::network_title_servers.empty()) {
    const auto store =
        [&]() -> std::optional<net::title_servers::RelayStore::Config> {
      auto relays = internet_transport
                        ? net::InternetRelays(*internet_transport)
                        : nullptr;
      if (!relays) {
        return std::nullopt;
      }
      net::title_servers::RelayStore::Config config;
      config.relays = std::move(relays);
      config.title_id = execution->title_id;
      config.title_secret.assign(key.begin(), key.end());
      config.author_secret = [kernel_state](std::string_view author) {
        return RelayStoreSecret(kernel_state, author);
      };
      return config;
    };
    if (auto server = net::title_servers::Create(execution->title_id, store)) {
      XELOGI("XNet: in-process title server for {} started", server->name());
      xnet->ServeTitle(net::title_servers::kAddress, std::move(server));
    }
  }
  return xnet;
}

std::shared_ptr<net::XNet> GetXNet(KernelState* kernel_state) {
  if (!XNetEnabled()) {
    return nullptr;
  }
  return kernel_state->GetKernelModule<XamModule>("xam.xex")->xnet();
}

std::shared_ptr<net::LeaderboardStore> CreateLeaderboards(
    KernelState* kernel_state, const net::XNet& xnet) {
  const auto key = TitleLanKey(kernel_state);
  if (!key) {
    return nullptr;
  }
  net::LeaderboardStore::Config config;
  config.relays = net::InternetRelays(xnet.transport());
  if (!config.relays) {
    config.relays =
        std::make_shared<net::nostr::RelayPool>(std::vector<std::string>());
  }
  config.title_id = kernel_state->title_id();
  config.title_secret.assign(key->begin(), key->end());
  config.player_secret = [kernel_state](std::string_view player) {
    return RelayStoreSecret(kernel_state, player);
  };
  config.player_file = [kernel_state](std::string_view player) {
    return LeaderboardFile(kernel_state, player);
  };
  config.combine = [kernel_state](uint32_t view_id, const net::Standing& older,
                                  const net::Standing& newer) {
    const auto* database = kernel_state->emulator()->game_info_database();
    const auto view =
        database ? database->GetEnglishStatsView(view_id) : std::nullopt;
    return view ? std::optional(CombineStandings(*view, older, newer))
                : std::nullopt;
  };
  return std::make_shared<net::LeaderboardStore>(std::move(config));
}

std::shared_ptr<net::LeaderboardStore> GetLeaderboards(
    KernelState* kernel_state) {
  if (!XNetEnabled()) {
    return nullptr;
  }
  return kernel_state->GetKernelModule<XamModule>("xam.xex")->leaderboards();
}

std::shared_ptr<net::LeaderboardStore> GetReadableLeaderboards(
    KernelState* kernel_state, uint32_t title_id) {
  if ((title_id && title_id != kernel_state->title_id()) ||
      !LiveConnected(kernel_state)) {
    return nullptr;
  }
  return GetLeaderboards(kernel_state);
}

void ReadLeaderboards(
    KernelState* kernel_state, net::LeaderboardStore& store,
    const std::vector<uint32_t>& view_ids,
    std::function<void(std::vector<StatsBoard> boards)> done) {
  struct Reading {
    std::vector<StatsBoard> boards;
    std::vector<std::optional<util::GameInfoDatabase::StatsView>> views;
    size_t left;
    std::function<void(std::vector<StatsBoard> boards)> done;
  };
  auto reading = std::make_shared<Reading>(
      Reading{std::vector<StatsBoard>(view_ids.size()),
              {},
              view_ids.size(),
              std::move(done)});
  const auto* database = kernel_state->emulator()->game_info_database();
  const auto players = LeaderboardPlayers(kernel_state);
  for (size_t i = 0; i < view_ids.size(); ++i) {
    const auto& view = reading->views.emplace_back(
        database ? database->GetStatsView(view_ids[i]) : std::nullopt);
    reading->boards[i].lowest_first = view && RanksLowestFirst(*view);
  }
  // Each comes on the store's thread, once every board above is set up.
  for (size_t i = 0; i < view_ids.size(); ++i) {
    store.Read(view_ids[i], players,
               [reading, i, view_id = view_ids[i]](
                   std::vector<net::Standing> standings, bool heard) {
                 XELOGI("Leaderboards: view {:08X} has {} players{}", view_id,
                        standings.size(), heard ? "" : ", no relay answered");
                 const auto& view = reading->views[i];
                 for (net::Standing& standing : standings) {
                   if (view) {
                     KeepViewColumns(*view, standing);
                   } else {
                     standing.columns.clear();
                   }
                 }
                 reading->boards[i].standings = std::move(standings);
                 if (--reading->left == 0) {
                   reading->done(std::move(reading->boards));
                 }
               });
  }
}

std::string LeaderboardPlayer(const UserProfile& profile) {
  return fmt::format("{:016X}", profile.xuid());
}

std::vector<std::string> LeaderboardPlayers(KernelState* kernel_state) {
  std::vector<std::string> players;
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    const auto* profile = kernel_state->xam_state()->GetUserProfile(i);
    if (profile && profile->IsLiveEnabled()) {
      players.push_back(LeaderboardPlayer(*profile));
    }
  }
  return players;
}

std::filesystem::path LeaderboardFile(KernelState* kernel_state,
                                      std::string_view player) {
  return kernel_state->xam_state()->profile_manager()->GetProfilePath(
             ParseXuid(player).value_or(0)) /
         "leaderboards" / fmt::format("{:08X}.jsonl", kernel_state->title_id());
}

std::vector<ListedTitleServer> ListTitleServers(KernelState* kernel_state) {
  std::vector<ListedTitleServer> servers;
  if (cvars::network_title_servers.empty()) {
    auto xnet = GetXNet(kernel_state);
    if (xnet && xnet->Serves(net::title_servers::kAddress)) {
      servers.push_back({net::title_servers::kAddress, ""});
    }
    return servers;
  }
  for (const std::string& host :
       net::nostr::SplitRelayList(cvars::network_title_servers)) {
    const auto server = ResolveIPv4(host);
    if (!server) {
      XELOGW("Title servers: {} has no IPv4 address", host);
      continue;
    }
    servers.push_back({*server, host});
  }
  return servers;
}

X_STATUS CreateTitleServerEnumerator(KernelState* kernel_state,
                                     uint32_t user_index, uint32_t item_count,
                                     uint32_t flags, uint32_t extra_size,
                                     uint32_t& handle) {
  if (extra_size != sizeof(X_TITLE_SERVER_REQUEST)) {
    XELOGW("XTitleServerCreateEnumerator: request of {} bytes", extra_size);
    return X_ERROR_INVALID_PARAMETER;
  }
  auto e = object_ref<TitleServerEnumerator>(
      new TitleServerEnumerator(kernel_state, item_count));
  const X_STATUS result = e->Open(user_index, flags);
  if (XFAILED(result)) {
    return result;
  }
  handle = e->handle();
  return X_ERROR_SUCCESS;
}

struct EthernetIntercept::Queue {
  std::mutex mutex;
  // The XNCALLER that set the callback, 0 without one.
  uint32_t caller = 0;
  uint32_t receive = 0;
  uint32_t context = 0;
  std::deque<std::vector<uint8_t>> frames;
  object_ref<XEvent> arrived;
};

EthernetIntercept::EthernetIntercept(KernelState* kernel_state)
    : kernel_state_(kernel_state), queue_(std::make_shared<Queue>()) {}

EthernetIntercept::~EthernetIntercept() {
  {
    // XNet can outlive this and still hand frames over.
    std::lock_guard lock(queue_->mutex);
    queue_->receive = 0;
    queue_->frames.clear();
  }
  if (buffer_) {
    kernel_state_->memory()->SystemHeapFree(buffer_);
  }
}

uint32_t EthernetIntercept::SetCallbacks(net::XNet& xnet, uint32_t caller,
                                         uint32_t receive, uint32_t context) {
  std::lock_guard lock(queue_->mutex);
  if (!receive) {
    if (queue_->caller != caller) {
      return net::kWsaSystemNotReady;
    }
    queue_->caller = queue_->receive = queue_->context = 0;
    queue_->frames.clear();
    xnet.SetFrameReceiver(nullptr);
    return 0;
  }
  if (queue_->caller) {
    return net::kWsaAlready;
  }
  if (!thread_ && !Start()) {
    return net::kWsaNoBuffers;
  }
  queue_->caller = caller;
  queue_->receive = receive;
  queue_->context = context;
  xnet.SetFrameReceiver([queue = queue_](std::span<const uint8_t> frame) {
    {
      std::lock_guard lock(queue->mutex);
      // A full receive ring drops what arrives.
      if (!queue->receive || frame.size() > kEthernetFrameLimit ||
          queue->frames.size() >= kReceiveQueueLimit) {
        return;
      }
      queue->frames.emplace_back(frame.begin(), frame.end());
    }
    queue->arrived->Set(0, false);
  });
  return 0;
}

bool EthernetIntercept::Start() {
  buffer_ = kernel_state_->memory()->SystemHeapAlloc(kEthernetFrameLimit);
  if (!buffer_) {
    return false;
  }
  queue_->arrived = object_ref<XEvent>(new XEvent(kernel_state_, true));
  queue_->arrived->Initialize(false, false);
  thread_ = object_ref<XHostThread>(new XHostThread(
      kernel_state_, 128 * 1024, 0,
      [kernel_state = kernel_state_, queue = queue_, buffer = buffer_]() {
        Deliver(kernel_state, *queue, buffer);
        return 0;
      },
      kernel_state_->GetSystemProcess(), true));
  thread_->set_name("XNet Ethernet Intercept");
  if (XFAILED(thread_->Create())) {
    thread_.reset();
    kernel_state_->memory()->SystemHeapFree(buffer_);
    buffer_ = 0;
    return false;
  }
  // At the top priority, as xam's receive DPC interrupts what runs below
  // DISPATCH_LEVEL.
  thread_->SetPriority(31);
  return true;
}

void EthernetIntercept::Deliver(KernelState* kernel_state, Queue& queue,
                                uint32_t buffer) {
  auto thread_state = XThread::GetCurrentThread()->thread_state();
  auto context = thread_state->context();
  while (true) {
    queue.arrived->Wait(0, 0, 0, nullptr);
    DPCImpersonationScope dpc_scope{};
    kernel_state->BeginDPCImpersonation(context, dpc_scope);
    while (true) {
      std::vector<uint8_t> frame;
      uint32_t receive, receive_context;
      {
        std::lock_guard lock(queue.mutex);
        if (queue.frames.empty()) {
          break;
        }
        frame = std::move(queue.frames.front());
        queue.frames.pop_front();
        receive = queue.receive;
        receive_context = queue.context;
      }
      std::memcpy(kernel_state->memory()->TranslateVirtual(buffer),
                  frame.data(), frame.size());
      uint64_t args[] = {receive_context, buffer, frame.size()};
      kernel_state->processor()->Execute(thread_state, receive, args,
                                         std::size(args));
    }
    kernel_state->EndDPCImpersonation(context, dpc_scope);
  }
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
