/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2015 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_APPS_XLIVEBASE_APP_H_
#define XENIA_KERNEL_XAM_APPS_XLIVEBASE_APP_H_

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/app_manager.h"

namespace xe {
namespace kernel {
namespace xam {
namespace apps {

class XLiveBaseApp : public App {
 public:
  explicit XLiveBaseApp(KernelState* kernel_state);

  X_HRESULT DispatchMessageSync(uint32_t message, uint32_t buffer_ptr,
                                uint32_t buffer_length) override;
  std::optional<X_HRESULT> StartRequest(uint32_t message, uint32_t buffer_ptr,
                                        uint32_t buffer_length,
                                        uint32_t overlapped_ptr) override;
  void FinishRequest(uint32_t message, uint32_t buffer_ptr,
                     uint32_t buffer_length) override;

 private:
  // The address of argument |index| of an in-process call: of its value, or
  // of the buffer it names. 0 when the call has fewer arguments.
  uint32_t Argument(uint32_t args_ptr, uint32_t index) const;
  uint32_t ArgumentValue(uint32_t args_ptr, uint32_t index) const;

  // Live requests by their tasks.
  X_HRESULT XStringVerify(uint32_t task_ptr);
  X_HRESULT ValidateAvatarManifest(uint32_t task_ptr);
  X_HRESULT XStorageEnumerate(uint32_t task_ptr);
  X_HRESULT XInviteSend(uint32_t task_ptr);
  X_HRESULT XOnlineQuerySearch(uint32_t task_ptr);
  X_HRESULT XStorageBuildServerPath(uint32_t args_ptr);
  X_HRESULT XStorageDownloadToMemory(uint32_t task_ptr);
  // Downloads the file XStorageDownloadToMemory asks for first when Live had a
  // newer one than Xenia keeps. None when no download started, otherwise this
  // finishes the request and frees its task.
  std::optional<X_HRESULT> StartStorageDownload(uint32_t task_ptr,
                                                uint32_t overlapped_ptr);
  // Whether to act as if Live had no file at |server_path|, kept at |path| if
  // it was downloaded before. Reports one the title is too old for.
  bool SkipsLiveFile(std::string_view server_path,
                     const std::filesystem::path& path);
  // Logs that the title is too old for the files Live had for |title_id| and
  // shows it, only the first time.
  void ReportNewerLiveFiles(uint32_t title_id);
  X_HRESULT XStorageUploadFromMemory(uint32_t task_ptr);
  X_HRESULT XStorageDelete(uint32_t task_ptr);
  // Frees the task once done, since it finishes by itself.
  X_HRESULT XUserFindUsers(uint32_t task_ptr, uint32_t overlapped_ptr);

  X_HRESULT XInviteGetAcceptedInfo(uint32_t args_ptr);
  X_HRESULT XFriendsCreateEnumerator(uint32_t args_ptr);
  X_HRESULT XPresenceInitialize(uint32_t args_ptr);
  // XPresenceSubscribe and XPresenceUnsubscribe, which check more when the
  // title calls them.
  X_HRESULT XPresenceSubscribe(uint32_t args_ptr, bool subscribe,
                               bool from_title);
  X_HRESULT XPresenceCreateEnumerator(uint32_t args_ptr);

  std::atomic<bool> newer_live_files_reported_ = false;

  std::mutex presence_mutex_;
  // How many peers XPresenceInitialize lets users subscribe to, none before.
  std::optional<uint32_t> presence_limit_;
  // Users and the peers they subscribed to.
  std::set<std::pair<uint32_t, uint64_t>> subscriptions_;
};

}  // namespace apps
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_APPS_XLIVEBASE_APP_H_
