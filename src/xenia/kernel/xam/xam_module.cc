/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2019 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/xam_module.h"

#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

#include "xenia/base/clock.h"
#include "xenia/base/math.h"
#include "xenia/base/string_util.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/live_friends.h"
#include "xenia/kernel/xam/xam_live.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xam_xnet.h"

namespace xe {
namespace kernel {
namespace xam {

XamModule::XamModule(Emulator* emulator, KernelState* kernel_state)
    : KernelModule(kernel_state, "xe:\\xam.xex"),
      loader_data_(),
      ethernet_intercept_(kernel_state),
      task_pool_(kernel_state) {
  RegisterExportTable(export_resolver_);

  // Register all exported functions.
#define XE_MODULE_EXPORT_GROUP(m, n) \
  Register##n##Exports(export_resolver_, kernel_state_);
#include "xam_module_export_groups.inc"
#undef XE_MODULE_EXPORT_GROUP
}

static auto& get_xam_exports() {
  static std::vector<xe::cpu::Export*> xam_exports(4096);
  return xam_exports;
}

xe::cpu::Export* RegisterExport_xam(xe::cpu::Export* export_entry) {
  auto& xam_exports = get_xam_exports();
  assert_true(export_entry->ordinal < xam_exports.size());
  xam_exports[export_entry->ordinal] = export_entry;
  return export_entry;
}
// Build the export table used for resolution.
#include "xenia/kernel/util/export_table_pre.inc"
static constexpr xe::cpu::Export xam_export_table[] = {
#include "xenia/kernel/xam/xam_table.inc"
};
#include "xenia/kernel/util/export_table_post.inc"
void XamModule::RegisterExportTable(xe::cpu::ExportResolver* export_resolver) {
  assert_not_null(export_resolver);
  auto& xam_exports = get_xam_exports();

  for (size_t i = 0; i < xe::countof(xam_export_table); ++i) {
    auto& export_entry = xam_export_table[i];
    assert_true(export_entry.ordinal < xam_exports.size());
    if (!xam_exports[export_entry.ordinal]) {
      xam_exports[export_entry.ordinal] =
          const_cast<xe::cpu::Export*>(&export_entry);
    }
  }
  export_resolver->RegisterTable("xam.xex", &get_xam_exports());
}

XamModule::~XamModule() {}

std::shared_ptr<net::XNet> XamModule::xnet() {
  std::shared_ptr<net::XNet> xnet;
  bool started = false;
  bool online = false;
  {
    std::lock_guard lock(xnet_mutex_);
    if (!xnet_started_) {
      xnet_started_ = true;
      xnet_ = CreateXNet(kernel_state_, system_link_port_);
      if (xnet_) {
        online = xnet_->SetOnline(LiveProfileSignedIn(kernel_state_));
        net::LivePresence::Handlers handlers;
        handlers.presence = [this](const net::presence::User& user, bool online,
                                   bool on_lan) {
          UpdateFriend(kernel_state_, live_users_, user, online, on_lan);
        };
        handlers.invite = [this](const net::presence::Invite& invite) {
          ReceiveFriendInvite(kernel_state_, invite);
        };
        handlers.answer = [this](const net::presence::Answer& answer) {
          ReceiveInviteAnswer(kernel_state_, answer);
        };
        auto presence = std::make_shared<net::LivePresence>(handlers);
        xnet_->AddService(presence);
        const auto& keys = xnet_->broadcast_keys();
        std::lock_guard presence_lock(presence_mutex_);
        live_presence_ = std::move(presence);
        title_keys_ = {keys.authentication, keys.cipher};
        started = true;
      }
    }
    xnet = xnet_;
  }
  // It comes up with the title's networking, which a toast wouldn't tell
  // anything about.
  if (online) {
    ReportLiveConnection(kernel_state_, true, /*show=*/false);
  }
  // Users already signed in to Live show up on the LAN.
  if (started) {
    PublishPresence(kernel_state_);
    RestoreLeaderboards();
  }
  return xnet;
}

std::shared_ptr<net::XNet> XamModule::started_xnet() {
  std::lock_guard lock(xnet_mutex_);
  return xnet_;
}

std::shared_ptr<net::LiveDirectory> XamModule::live_directory() {
  auto xnet = this->xnet();
  std::lock_guard lock(xnet_mutex_);
  // Not once XNet shut down.
  if (!live_directory_ && xnet && xnet == xnet_) {
    live_directory_ = std::make_shared<net::LiveDirectory>(
        *xnet, kernel_state_->emulator()->game_title_id());
    xnet->AddService(live_directory_);
  }
  return live_directory_;
}

std::shared_ptr<net::LeaderboardStore> XamModule::leaderboards() {
  auto xnet = this->xnet();
  {
    std::lock_guard lock(xnet_mutex_);
    if (leaderboards_ || !xnet) {
      return leaderboards_;
    }
  }
  // Made outside xnet_mutex_, as this takes the transport's own.
  auto leaderboards = CreateLeaderboards(kernel_state_, *xnet);
  std::lock_guard lock(xnet_mutex_);
  // Not once XNet shut down.
  if (!leaderboards_ && xnet == xnet_) {
    leaderboards_ = std::move(leaderboards);
  }
  return leaderboards_;
}

void XamModule::RestoreLeaderboards() {
  for (const std::string& player : LeaderboardPlayers(kernel_state_)) {
    std::error_code error;
    if (!std::filesystem::exists(LeaderboardFile(kernel_state_, player),
                                 error)) {
      continue;
    }
    if (auto store = leaderboards()) {
      store->Restore(player);
    }
  }
}

void XamModule::FinishLeaderboards() {
  // Destroyed once the mutex is released, as that waits.
  std::shared_ptr<net::LeaderboardStore> leaderboards;
  std::lock_guard lock(xnet_mutex_);
  leaderboards = std::move(leaderboards_);
}

std::shared_ptr<net::PresenceBackend> XamModule::presence_backend() {
  std::lock_guard lock(presence_mutex_);
  return live_presence_;
}

std::optional<net::secure::RegistrationKeys> XamModule::title_keys() {
  std::lock_guard lock(presence_mutex_);
  return title_keys_;
}

void XamModule::ShutdownXNet() {
  storage_downloads_->Stop();
  // Asked outside xnet_mutex_, as online() takes the XNet's own. The
  // reference goes before the move below, so the XNet still ends there.
  bool online;
  {
    const auto current = started_xnet();
    online = current && current->online();
  }
  {
    // Destroyed once the mutexes are released, as that joins the worker.
    std::shared_ptr<net::XNet> xnet;
    std::shared_ptr<net::LiveDirectory> live_directory;
    std::shared_ptr<net::LivePresence> live_presence;
    std::shared_ptr<net::LeaderboardStore> leaderboards;
    std::scoped_lock lock(xnet_mutex_, presence_mutex_);
    xnet_started_ = true;
    xnet = std::move(xnet_);
    live_directory = std::move(live_directory_);
    live_presence = std::move(live_presence_);
    leaderboards = std::move(leaderboards_);
  }
  // Nobody's presence is heard until the next title's XNet starts.
  kernel_state_->emulator()->live_friends()->SetAllOffline(
      Clock::QueryGuestSystemTime());
  // The title is closing, which needs no toast.
  if (online) {
    ReportLiveConnection(kernel_state_, false, /*show=*/false);
  }
}

XamModule::LocalPresences XamModule::local_presence() {
  std::lock_guard lock(presence_mutex_);
  return local_presence_;
}

void XamModule::EditLocalPresence(
    uint32_t user_index, const std::function<void(LocalPresence&)>& edit) {
  if (user_index >= XUserMaxUserCount) {
    return;
  }
  std::lock_guard lock(presence_mutex_);
  edit(local_presence_[user_index]);
}

uint32_t XamModule::SetSystemLinkPort(uint16_t port) {
  std::lock_guard lock(xnet_mutex_);
  if (xnet_) {
    return xnet_->SetSystemLinkPort(port);
  }
  system_link_port_ = port;
  return 0;
}

uint16_t XamModule::system_link_port() {
  std::lock_guard lock(xnet_mutex_);
  return xnet_ ? xnet_->system_link_port() : system_link_port_;
}

void XamModule::StartXNet(bool wsa, std::span<const uint8_t> params) {
  std::lock_guard lock(xnet_wsa_startup_mutex_);
  if (!xnet_starts_ && !wsa_starts_) {
    xnet_startup_params_ = net::NormalizeStartupParams(params);
  }
  ++(wsa ? wsa_starts_ : xnet_starts_);
}

void XamModule::CleanupXNet(bool wsa) {
  std::lock_guard lock(xnet_wsa_startup_mutex_);
  auto& starts = wsa ? wsa_starts_ : xnet_starts_;
  if (starts) {
    --starts;
  }
}

net::StartupParams XamModule::xnet_startup_params() {
  std::lock_guard lock(xnet_wsa_startup_mutex_);
  return xnet_startup_params_;
}

void XamModule::AddXNetBlock(XNetBlock kind, uint32_t guest_address) {
  std::lock_guard lock(xnet_blocks_mutex_);
  xnet_blocks_[guest_address] = kind;
}

bool XamModule::RemoveXNetBlock(XNetBlock kind, uint32_t guest_address) {
  std::lock_guard lock(xnet_blocks_mutex_);
  auto found = xnet_blocks_.find(guest_address);
  if (found == xnet_blocks_.end() || found->second != kind) {
    return false;
  }
  xnet_blocks_.erase(found);
  return true;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
