/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/port_mapper.h"

#include <array>
#include <condition_variable>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/net/xnet_secure.h"

#include "miniupnpc.h"
#include "upnpcommands.h"
#include "upnperrors.h"

namespace xe::net {
namespace {

using Clock = std::chrono::steady_clock;

constexpr int kDiscoverMs = 2000;
// What upnpDiscover searches for but its last resort, any UPnP device. Telling
// one of those isn't a router means fetching its description, which Windows
// lets take 20 s and more.
constexpr const char* kRouterTypes[] = {
    "urn:schemas-upnp-org:device:InternetGatewayDevice:1",
    "urn:schemas-upnp-org:service:WANIPConnection:1",
    "urn:schemas-upnp-org:service:WANPPPConnection:1", nullptr};
// A mapping a crash leaves behind lapses after this.
constexpr int kLeaseSeconds = 3600;
constexpr auto kRenewal = std::chrono::seconds(kLeaseSeconds / 2);
constexpr auto kRetry = std::chrono::minutes(1);
// A router that didn't forward is asked again after this.
constexpr auto kRediscovery = std::chrono::minutes(10);
// Other external ports tried when the router gave ours to another machine.
constexpr int kOtherPorts = 3;
constexpr char kDescription[] = "Xenia Edge";
// UPnP errors.
constexpr int kConflictInMappingEntry = 718;
constexpr int kOnlyPermanentLeasesSupported = 725;

// The host of a device's description URL, its address on the LAN.
std::string_view UrlHost(std::string_view url) {
  if (const size_t scheme = url.find("://"); scheme != std::string_view::npos) {
    url.remove_prefix(scheme + 3);
  }
  // An IPv6 host keeps its brackets and colons.
  if (url.starts_with('[')) {
    return url.substr(0, url.find(']') + 1);
  }
  return url.substr(0, url.find_first_of(":/"));
}

uint16_t RandomPort() {
  std::array<uint8_t, 2> bytes;
  Random(bytes);
  return uint16_t(49152 + ((bytes[0] << 8 | bytes[1]) % 16384));
}

}  // namespace

struct PortMapper::State {
  struct Request {
    enum class Kind { kMap, kUnmap, kUnmapAll };
    Kind kind = Kind::kMap;
    uint16_t port = 0;
    Mapped mapped;
    std::shared_ptr<std::promise<void>> done;
  };
  struct Active {
    uint16_t external = 0;
    // A lease, renewed, or a mapping until it's removed.
    bool timed = true;
    Clock::time_point renew_at;
  };

  ~State() {
    if (have_urls) {
      FreeUPNPUrls(&urls);
    }
  }

  void Run() {
    xe::threading::set_name("UPnP");
    std::unique_lock lock(mutex);
    while (true) {
      const auto ready = [&] { return stopping || !requests.empty(); };
      if (const auto renew_at = NextRenewal()) {
        cv.wait_until(lock, *renew_at, ready);
      } else {
        cv.wait(lock, ready);
      }
      auto pending = std::move(requests);
      requests.clear();
      const bool stop = stopping;
      lock.unlock();
      for (auto& request : pending) {
        Handle(request, stop);
      }
      if (stop) {
        RemoveAll();
        return;
      }
      Renew();
      lock.lock();
    }
  }

  // Once stopping, what asked for a mapping may be gone.
  void Handle(Request& request, bool stopping) {
    switch (request.kind) {
      case Request::Kind::kMap:
        if (!stopping) {
          request.mapped(request.port, Add(request.port));
        }
        break;
      case Request::Kind::kUnmap:
        Remove(request.port);
        break;
      case Request::Kind::kUnmapAll:
        RemoveAll();
        request.done->set_value();
        break;
    }
  }

  // None while no lease needs renewing.
  std::optional<Clock::time_point> NextRenewal() const {
    std::optional<Clock::time_point> next;
    for (const auto& [port, mapping] : active) {
      if (mapping.timed && (!next || mapping.renew_at < *next)) {
        next = mapping.renew_at;
      }
    }
    return next;
  }

  // Whether a router that forwards ports to the internet is known.
  bool Discover() {
    if (igd == UPNP_CONNECTED_IGD) {
      return true;
    }
    const auto now = Clock::now();
    if (discovered && now - discovered_at < kRediscovery) {
      return false;
    }
    discovered = true;
    discovered_at = now;
    if (have_urls) {
      FreeUPNPUrls(&urls);
      have_urls = false;
    }
    int error = 0;
    UPNPDev* devices =
        upnpDiscoverDevices(kRouterTypes, kDiscoverMs, nullptr, nullptr,
                            UPNP_LOCAL_PORT_ANY, 0, 2, &error, 0);
    if (!devices) {
      XELOGI("UPnP: no router answered. Is UPnP on in the router's settings?");
      return false;
    }
    std::string answered;
    for (const UPNPDev* device = devices; device; device = device->pNext) {
      const std::string_view host =
          UrlHost(device->descURL ? device->descURL : "");
      XELOGD("UPnP: {} answered from {}", device->st ? device->st : "a device",
             host);
      answered += answered.empty() ? "" : ", ";
      answered += host;
    }
    std::array<char, 64> lan_address{}, wan_address{};
    igd = UPNP_GetValidIGD(devices, &urls, &data, lan_address.data(),
                           int(lan_address.size()), wan_address.data(),
                           int(wan_address.size()));
    freeUPNPDevlist(devices);
    have_urls = igd != UPNP_NO_IGD;
    switch (igd) {
      case UPNP_CONNECTED_IGD:
        lan = lan_address.data();
        wan = wan_address.data();
        if (wan.empty()) {
          std::array<char, 64> external{};
          if (UPNP_GetExternalIPAddress(urls.controlURL, data.first.servicetype,
                                        external.data()) ==
              UPNPCOMMAND_SUCCESS) {
            wan = external.data();
          }
        }
        if (wan.empty()) {
          XELOGI("UPnP: the router doesn't say its internet address");
          igd = UPNP_UNKNOWN_DEVICE;
          return false;
        }
        XELOGI("UPnP: found the router");
        return true;
      case UPNP_PRIVATEIP_IGD:
        XELOGI(
            "UPnP: the router is behind another router or the provider's NAT, "
            "so what it forwards doesn't come from the internet");
        return false;
      case UPNP_DISCONNECTED_IGD:
        XELOGI("UPnP: the router isn't connected to the internet");
        return false;
      default:
        XELOGI("UPnP: none of what answered as a router forwards ports: {}",
               answered);
        return false;
    }
  }

  // The router's answer, or none if it took the mapping.
  int AddMapping(uint16_t port, uint16_t external, bool timed) {
    const std::string in = std::to_string(port);
    const std::string out = std::to_string(external);
    const std::string lease = timed ? std::to_string(kLeaseSeconds) : "0";
    return UPNP_AddPortMapping(urls.controlURL, data.first.servicetype,
                               out.c_str(), in.c_str(), lan.c_str(),
                               kDescription, "UDP", nullptr, lease.c_str());
  }

  std::optional<Mapping> Add(uint16_t port) {
    if (!Discover()) {
      return std::nullopt;
    }
    if (const auto found = active.find(port); found != active.end()) {
      return Mapping{wan, found->second.external};
    }
    uint16_t external = port;
    bool timed = true;
    for (int other = 0; other <= kOtherPorts;) {
      int result = AddMapping(port, external, timed);
      if (result == kOnlyPermanentLeasesSupported && timed) {
        timed = false;
        result = AddMapping(port, external, timed);
      }
      if (result == UPNPCOMMAND_SUCCESS) {
        active[port] = {external, timed, Clock::now() + kRenewal};
        XELOGI("UPnP: the router forwards UDP port {} from the internet", port);
        return Mapping{wan, external};
      }
      if (result != kConflictInMappingEntry) {
        XELOGI("UPnP: the router won't forward UDP port {}: {}", port,
               strupnperror(result));
        return std::nullopt;
      }
      // Another machine has it.
      external = RandomPort();
      ++other;
    }
    XELOGI("UPnP: the router has no external port free for UDP port {}", port);
    return std::nullopt;
  }

  void Remove(uint16_t port) {
    const auto found = active.find(port);
    if (found == active.end()) {
      return;
    }
    const std::string external = std::to_string(found->second.external);
    UPNP_DeletePortMapping(urls.controlURL, data.first.servicetype,
                           external.c_str(), "UDP", nullptr);
    active.erase(found);
  }

  void RemoveAll() {
    while (!active.empty()) {
      Remove(active.begin()->first);
    }
  }

  void Renew() {
    const auto now = Clock::now();
    for (auto& [port, mapping] : active) {
      if (!mapping.timed || now < mapping.renew_at) {
        continue;
      }
      if (AddMapping(port, mapping.external, true) == UPNPCOMMAND_SUCCESS) {
        mapping.renew_at = now + kRenewal;
      } else {
        mapping.renew_at = now + kRetry;
      }
    }
  }

  std::mutex mutex;
  std::condition_variable cv;
  std::deque<Request> requests;
  bool stopping = false;
  std::thread thread;

  // The rest only on the thread.
  bool discovered = false;
  Clock::time_point discovered_at;
  int igd = UPNP_NO_IGD;
  bool have_urls = false;
  UPNPUrls urls{};
  IGDdatas data{};
  // This machine's address on the router's network, and the router's on the
  // internet.
  std::string lan;
  std::string wan;
  // By local port.
  std::map<uint16_t, Active> active;
};

PortMapper::PortMapper() : state_(std::make_unique<State>()) {
  State* state = state_.get();
  state->thread = std::thread([state] { state->Run(); });
}

PortMapper::~PortMapper() {
  {
    std::lock_guard lock(state_->mutex);
    state_->stopping = true;
  }
  state_->cv.notify_one();
  state_->thread.join();
}

void PortMapper::Map(uint16_t port, Mapped mapped) {
  {
    std::lock_guard lock(state_->mutex);
    state_->requests.push_back(
        {State::Request::Kind::kMap, port, std::move(mapped), nullptr});
  }
  state_->cv.notify_one();
}

void PortMapper::Unmap(uint16_t port) {
  {
    std::lock_guard lock(state_->mutex);
    state_->requests.push_back(
        {State::Request::Kind::kUnmap, port, nullptr, nullptr});
  }
  state_->cv.notify_one();
}

void PortMapper::UnmapAll(std::chrono::milliseconds timeout) {
  auto done = std::make_shared<std::promise<void>>();
  auto removed = done->get_future();
  {
    std::lock_guard lock(state_->mutex);
    state_->requests.push_back(
        {State::Request::Kind::kUnmapAll, 0, nullptr, std::move(done)});
  }
  state_->cv.notify_one();
  removed.wait_for(timeout);
}

}  // namespace xe::net
