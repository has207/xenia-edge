/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_LIVE_STORAGE_DOWNLOADS_H_
#define XENIA_KERNEL_XAM_LIVE_STORAGE_DOWNLOADS_H_

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "xenia/kernel/xam/live_storage.h"

namespace xe::kernel::xam {

// Writes |data| as the whole file at |path|, which keeps its old contents if
// that fails.
bool SaveStoredFile(const std::filesystem::path& path,
                    std::span<const uint8_t> data);

// Whether the file at |path| has the contents of |live|.
bool HasLiveContents(const TitleFile& live, const std::filesystem::path& path);

// Whether |live| replaces the file at |path|, which it doesn't when that has
// the same contents or is newer.
bool NeedsDownload(const TitleFile& live, const std::filesystem::path& path);

// Downloads the shared files Live had in the background, one at a time.
class StorageDownloads : public std::enable_shared_from_this<StorageDownloads> {
 public:
  // GETs a URL into memory, blocking. False if that fails.
  using Downloader =
      std::function<bool(const std::string& url, std::vector<uint8_t>& out)>;

  // Downloads |live| from |url| to |path|, then runs |done| whether that worked
  // or not. False if the URL failed a moment ago.
  bool Start(Downloader downloader, std::string url, const TitleFile& live,
             std::filesystem::path path, std::function<void()> done);
  // The same with |download|, which returns whether it has the file at |url|
  // and may run after another download of it.
  bool Start(std::string url, std::function<bool()> download,
             std::function<void()> done);
  // Drops every download but one under way, which still saves its file. No
  // |done| runs or exists once this returns.
  void Stop();

 private:
  void Run(uint64_t id, const std::string& url,
           const std::function<bool()>& download);
  // With mutex_ held.
  bool FailedRecently(const std::string& url) const;

  // Held for the length of a download.
  std::mutex download_mutex_;
  std::mutex mutex_;
  // What to run once each download is over.
  std::map<uint64_t, std::function<void()>> pending_;
  uint64_t next_id_ = 0;
  // When each URL that failed may be tried again.
  std::map<std::string, std::chrono::steady_clock::time_point> retry_at_;
};

}  // namespace xe::kernel::xam

#endif  // XENIA_KERNEL_XAM_LIVE_STORAGE_DOWNLOADS_H_
