/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XAM_MODULE_H_
#define XENIA_KERNEL_XAM_XAM_MODULE_H_

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "xenia/cpu/export_resolver.h"
#include "xenia/kernel/kernel_module.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/live_storage_downloads.h"
#include "xenia/kernel/xam/xam_live.h"
#include "xenia/kernel/xam/xam_task.h"
#include "xenia/kernel/xam/xam_xhttp.h"
#include "xenia/kernel/xam/xam_xnet.h"
#include "xenia/net/leaderboard_store.h"
#include "xenia/net/live_directory.h"
#include "xenia/net/live_presence.h"
#include "xenia/net/xnet.h"

namespace xe {
namespace kernel {
namespace xam {

// The launch data that opens |uri|, an Emulator::back_uri(), in the dashboard.
std::vector<uint8_t> GetDashboardUriLaunchData(uint32_t user_index,
                                               std::string_view uri);

class XamModule : public KernelModule {
 public:
  XamModule(Emulator* emulator, KernelState* kernel_state);
  virtual ~XamModule();

  static void RegisterExportTable(xe::cpu::ExportResolver* export_resolver);

  struct LoaderData {
    bool launch_data_present = false;
    std::string host_path;  // Full host path to next title to load
    // The package inside the disc at host_path that the title runs from.
    std::string package_path;
    std::string
        launch_path;  // Full guest path to next xex. might be default.xex

    uint32_t launch_flags = 0;
    std::vector<uint8_t> launch_data;
  };

  void SetLaunchCallback(uint32_t callback) { callback_ = callback; }

  const LoaderData& loader_data() const { return loader_data_; }
  LoaderData& loader_data() { return loader_data_; }

  // Started on first use, see GetXNet.
  std::shared_ptr<net::XNet> xnet();
  // Null before XNet starts and when it could not start.
  std::shared_ptr<net::XNet> started_xnet();
  // Serves Live sessions on the XNet from first use, see GetLiveDirectory.
  std::shared_ptr<net::LiveDirectory> live_directory();
  // Opened on first use, see GetLeaderboards.
  std::shared_ptr<net::LeaderboardStore> leaderboards();
  // Has the relays take back the records of whoever is signed in to Live that
  // they lost.
  void RestoreLeaderboards();
  // Sends the scores that are still pending, which waits for the relays a
  // little.
  void FinishLeaderboards();
  // Carries presence and invites over the LAN from when XNet starts. Never
  // waits on XNet, as presence changes under the global critical region.
  std::shared_ptr<net::PresenceBackend> presence_backend();
  // The keys that seal sessions for consoles with the title's LAN key, none
  // before XNet starts.
  std::optional<net::secure::RegistrationKeys> title_keys();
  // Stops XNet for good, joining its worker, whose callbacks into the
  // kernel take the global critical region.
  void ShutdownXNet();
  // Moves XNet's System Link port to the resolved UDP |port|, or picks the port
  // it starts on when it hasn't started yet.
  uint32_t SetSystemLinkPort(uint16_t port);
  uint16_t system_link_port();
  EthernetIntercept& ethernet_intercept() { return ethernet_intercept_; }
  TaskPool& task_pool() { return task_pool_; }

  // XNetStartup, or WSAStartup with |wsa| and no |params|. Only the first
  // start since everything was cleaned up takes its parameters.
  void StartXNet(bool wsa, std::span<const uint8_t> params);
  // XNetCleanup, or WSACleanup with |wsa|.
  void CleanupXNet(bool wsa);
  net::StartupParams xnet_startup_params();

  // Blocks XNet hands the title for it to release.
  enum class XNetBlock { kQos, kDns };
  // Records a block of |kind| handed to the title.
  void AddXNetBlock(XNetBlock kind, uint32_t guest_address);
  // Forgets a block, false when the title got no block of |kind| there.
  bool RemoveXNetBlock(XNetBlock kind, uint32_t guest_address);

  const std::shared_ptr<XHttpState>& xhttp_state() const {
    return xhttp_state_;
  }

  StorageDownloads& storage_downloads() { return *storage_downloads_; }

  using LocalPresences = std::array<LocalPresence, XUserMaxUserCount>;
  LocalPresences local_presence();
  // Changes user |user_index|'s presence with it locked. |edit| must not call
  // into XNet.
  void EditLocalPresence(uint32_t user_index,
                         const std::function<void(LocalPresence&)>& edit);
  // Bit i is set while user i is signed in to Live, as of the presence last
  // published.
  uint32_t live_users() const { return live_users_; }
  void set_live_users(uint32_t users) { live_users_ = users; }

 private:
  uint32_t callback_ = 0;
  LoaderData loader_data_;

  std::mutex xnet_mutex_;
  bool xnet_started_ = false;
  std::shared_ptr<net::XNet> xnet_;
  std::shared_ptr<net::LiveDirectory> live_directory_;
  std::shared_ptr<net::LeaderboardStore> leaderboards_;
  uint16_t system_link_port_ = net::secure::kSystemLinkPort;
  EthernetIntercept ethernet_intercept_;
  TaskPool task_pool_;

  std::mutex xnet_wsa_startup_mutex_;
  uint32_t xnet_starts_ = 0, wsa_starts_ = 0;
  net::StartupParams xnet_startup_params_ = net::NormalizeStartupParams({});

  std::mutex xnet_blocks_mutex_;
  std::unordered_map<uint32_t, XNetBlock> xnet_blocks_;

  std::shared_ptr<XHttpState> xhttp_state_ = CreateXHttpState();
  const std::shared_ptr<StorageDownloads> storage_downloads_ =
      std::make_shared<StorageDownloads>();

  // Never held while waiting on anything else.
  std::mutex presence_mutex_;
  std::shared_ptr<net::LivePresence> live_presence_;
  std::optional<net::secure::RegistrationKeys> title_keys_;
  LocalPresences local_presence_;
  std::atomic<uint32_t> live_users_{0};
};

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_XAM_MODULE_H_
