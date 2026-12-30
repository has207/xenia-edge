/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/live_storage_downloads.h"

#include <array>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "third_party/mbedtls/include/mbedtls/sha1.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/threading.h"

namespace xe::kernel::xam {
namespace {

constexpr auto kRetryDelay = std::chrono::minutes(1);

bool HasContents(const TitleFile& live, std::span<const uint8_t> data) {
  std::array<uint8_t, 20> sha1;
  return data.size() == live.size &&
         !mbedtls_sha1(data.data(), data.size(), sha1.data()) &&
         sha1 == live.sha1;
}

// Gives the file at |path| the times it had on Live.
void SetLiveTimes(const TitleFile& live, const std::filesystem::path& path) {
  const auto file = xe::filesystem::FileHandle::OpenExisting(
      path, xe::filesystem::FileAccess::kFileWriteAttributes);
  if (!file || !file->SetTimes(live.created, 0, live.modified)) {
    XELOGW("XStorage: couldn't set the times of {}", live.name);
  }
}

bool Download(const StorageDownloads::Downloader& downloader,
              const std::string& url, const TitleFile& live,
              const std::filesystem::path& path) {
  std::vector<uint8_t> data;
  if (!downloader(url, data)) {
    XELOGW("XStorage: couldn't download {}", live.name);
    return false;
  }
  if (!HasContents(live, data)) {
    XELOGW("XStorage: {} isn't the file Live had", url);
    return false;
  }
  if (!SaveStoredFile(path, data)) {
    XELOGE("XStorage: couldn't keep {}", live.name);
    return false;
  }
  SetLiveTimes(live, path);
  XELOGI("XStorage: downloaded {}, {} bytes", live.name, data.size());
  return true;
}

}  // namespace

bool SaveStoredFile(const std::filesystem::path& path,
                    std::span<const uint8_t> data) {
  // Two writers of one file would share its temporary file.
  static std::mutex mutex;
  std::lock_guard lock(mutex);
  auto partial = path;
  partial += ".partial";
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  if (!ec && xe::filesystem::WriteAllBytes(partial, data)) {
    std::filesystem::rename(partial, path, ec);
    if (!ec) {
      return true;
    }
  }
  std::filesystem::remove(partial, ec);
  return false;
}

bool HasLiveContents(const TitleFile& live, const std::filesystem::path& path) {
  return HasContents(live, xe::filesystem::ReadAllBytes(path));
}

bool NeedsDownload(const TitleFile& live, const std::filesystem::path& path) {
  const auto info = xe::filesystem::GetInfo(path);
  if (!info || info->type != xe::filesystem::FileInfo::Type::kFile) {
    return true;
  }
  TitleFile local;
  local.modified = info->write_timestamp;
  return !NewerThanLive(local, live) && !HasLiveContents(live, path);
}

bool StorageDownloads::Start(Downloader downloader, std::string url,
                             const TitleFile& live, std::filesystem::path path,
                             std::function<void()> done) {
  auto download = [downloader = std::move(downloader), url, live,
                   path = std::move(path)] {
    return !NeedsDownload(live, path) || Download(downloader, url, live, path);
  };
  return Start(std::move(url), std::move(download), std::move(done));
}

bool StorageDownloads::Start(std::string url, std::function<bool()> download,
                             std::function<void()> done) {
  uint64_t id;
  {
    std::lock_guard lock(mutex_);
    if (FailedRecently(url)) {
      return false;
    }
    id = next_id_++;
    pending_.emplace(id, std::move(done));
  }
  std::thread([self = shared_from_this(), id, url = std::move(url),
               download = std::move(download)] {
    xe::threading::set_name("Live Storage Download");
    self->Run(id, url, download);
  }).detach();
  return true;
}

void StorageDownloads::Run(uint64_t id, const std::string& url,
                           const std::function<bool()>& download) {
  {
    std::lock_guard download_lock(download_mutex_);
    // One queued ahead may have been for the same file.
    bool failed;
    {
      std::lock_guard lock(mutex_);
      if (!pending_.contains(id)) {
        return;
      }
      failed = FailedRecently(url);
    }
    if (!failed && !download()) {
      std::lock_guard lock(mutex_);
      retry_at_[url] = std::chrono::steady_clock::now() + kRetryDelay;
    }
  }
  std::lock_guard lock(mutex_);
  const auto done = pending_.find(id);
  if (done == pending_.end()) {
    return;
  }
  // Stop waits for this, so the title is still there.
  done->second();
  pending_.erase(done);
}

bool StorageDownloads::FailedRecently(const std::string& url) const {
  const auto retry = retry_at_.find(url);
  return retry != retry_at_.end() &&
         std::chrono::steady_clock::now() < retry->second;
}

void StorageDownloads::Stop() {
  std::lock_guard lock(mutex_);
  pending_.clear();
}

}  // namespace xe::kernel::xam
