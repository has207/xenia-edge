/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XENUMERATOR_H_
#define XENIA_KERNEL_XENUMERATOR_H_

#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "xenia/kernel/xam/achievement_manager.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/leaderboards.h"
#include "xenia/kernel/xam/user_tracker.h"
#include "xenia/kernel/xam/xam.h"
#include "xenia/kernel/xobject.h"

namespace xe {
namespace kernel {

enum X_ENUMERATION_FLAGS : uint32_t {
  None = 0x0,
  Back = 0x1,
  Foreground = 0x2,
  MatchingInstance = 0x4,
  IncludePartialDownloads = 0x8,
  IncludeCorruptContent = 0x10,
};

struct X_KENUMERATOR {
  be<uint32_t> app_id;
  be<uint32_t> open_message;
  be<uint32_t> close_message;
  be<uint32_t> user_index;
  be<uint32_t> items_per_enumerate;
  be<uint32_t> flags;
};
static_assert_size(X_KENUMERATOR, 0x18);

struct X_ENUMERATE_PARAM {
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> flags;
  xe::be<uint32_t> private_enum_structure_ptr;
  xe::be<uint32_t> buffer_ptr;  // XCONTENT_DATA_INTERNAL
  xe::be<uint32_t> buffer_size;
  xe::be<uint32_t> items_requested;
  xe::be<uint32_t> items_returned_ptr;
};
static_assert_size(X_ENUMERATE_PARAM, 0x1C);

struct X_KENUMERATOR_CONTENT_AGGREGATE {
  be<uint32_t> magic;
  be<uint32_t> handle;
};
static_assert_size(X_KENUMERATOR_CONTENT_AGGREGATE, 0x8);

class XEnumerator : public XObject {
 public:
  static const XObject::Type kObjectType = XObject::Type::Enumerator;

  XEnumerator(KernelState* kernel_state, size_t items_per_enumerate,
              size_t item_size);
  virtual ~XEnumerator();

  X_STATUS Initialize(uint32_t user_index, uint32_t app_id,
                      uint32_t open_message, uint32_t close_message,
                      uint32_t flags, uint32_t extra_size, void** extra_buffer);

  X_STATUS Initialize(uint32_t user_index, uint32_t app_id,
                      uint32_t open_message, uint32_t close_message,
                      uint32_t flags);

  template <typename T>
  X_STATUS Initialize(uint32_t user_index, uint32_t app_id,
                      uint32_t open_message, uint32_t close_message,
                      uint32_t flags, T** extra) {
    void* dummy;
    auto result = Initialize(user_index, app_id, open_message, close_message,
                             flags, static_cast<uint32_t>(sizeof(T)), &dummy);
    if (extra) {
      *extra = XFAILED(result) ? nullptr : static_cast<T*>(dummy);
    }
    return result;
  }

  virtual uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                              uint32_t* written_count) = 0;
  // With the flags of the enumerate call, which only some enumerators use.
  virtual uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                              uint32_t* written_count, uint32_t flags) {
    return WriteItems(buffer_data, buffer_size, written_count);
  }

  // Whether WriteItems would wait for the network.
  virtual bool NeedsLoading() { return false; }
  // Runs |loaded|, on any thread, once it wouldn't.
  virtual void Load(std::function<void()> loaded) { loaded(); }

  size_t item_size() const { return item_size_; }
  size_t items_per_enumerate() const { return items_per_enumerate_; }
  size_t extra_size() const { return extra_size_; }

 protected:
  struct StringBuffer {
    uint8_t* data;
    size_t remaining_bytes;
  };

  uint32_t AppendString(StringBuffer& sb, const std::u16string_view string) {
    const size_t count = string.length() + 1;
    const size_t size = count * sizeof(char16_t);
    if (size > sb.remaining_bytes) {
      assert_always();
      return 0;
    }
    string_util::copy_and_swap_truncating(reinterpret_cast<char16_t*>(sb.data),
                                          string, count);
    sb.data += size;
    sb.remaining_bytes -= size;
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(sb.data - size));
  }

 private:
  size_t items_per_enumerate_;
  size_t item_size_;
  size_t extra_size_;
};

class XStaticUntypedEnumerator : public XEnumerator {
 public:
  XStaticUntypedEnumerator(KernelState* kernel_state,
                           size_t items_per_enumerate, size_t item_size)
      : XEnumerator(kernel_state, items_per_enumerate, item_size),
        item_count_(0),
        current_item_(0) {}

  size_t item_count() const { return item_count_; }

  uint8_t* AppendItem();

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  size_t item_count_;
  size_t current_item_;
  std::vector<uint8_t> buffer_;
};

template <typename T>
class XStaticEnumerator : public XStaticUntypedEnumerator {
 public:
  XStaticEnumerator(KernelState* kernel_state, size_t items_per_enumerate)
      : XStaticUntypedEnumerator(kernel_state, items_per_enumerate, sizeof(T)) {
  }

  T* AppendItem() {
    return reinterpret_cast<T*>(XStaticUntypedEnumerator::AppendItem());
  }

  void AppendItem(const T& item) {
    auto ptr = AppendItem();
    item.Write(ptr);
  }
};

class XAchievementEnumerator : public XEnumerator {
 public:
  XAchievementEnumerator(KernelState* kernel_state, size_t items_per_enumerate,
                         size_t enumeration_offset, uint32_t flags)
      : XEnumerator(
            kernel_state, items_per_enumerate,
            sizeof(xam::X_ACHIEVEMENT_DETAILS) +
                (!!(flags & 7) ? xam::X_ACHIEVEMENT_DETAILS::kStringBufferSize
                               : 0)),
        current_item_(enumeration_offset),
        flags_(flags) {}

  void AppendItem(xam::AchievementDetails item) {
    items_.push_back(std::move(item));
  }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  uint32_t flags_;
  std::vector<xam::AchievementDetails> items_;
  size_t current_item_ = 0;
};

class XAvatarAwardEnumerator : public XEnumerator {
 public:
  XAvatarAwardEnumerator(KernelState* kernel_state, size_t items_per_enumerate,
                         size_t enumeration_offset, uint32_t flags)
      : XEnumerator(
            kernel_state, items_per_enumerate,
            sizeof(xam::X_AVATAR_AWARD_DETAILS) +
                (flags & 7 ? xam::X_AVATAR_AWARD_DETAILS::kStringBufferSize
                           : 0)),
        flags_(flags),
        current_item_(enumeration_offset) {}

  void AppendItems(std::vector<xam::AvatarAward> items) {
    items_ = std::move(items);
  }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  uint32_t flags_;
  std::vector<xam::AvatarAward> items_;
  size_t current_item_;
};

class XTitleEnumerator : public XEnumerator {
 public:
  struct XTITLE_PLAYED {
    xam::X_XDBF_GPD_TITLE_PLAYED base;
    xe::be<char16_t> title_name[64];
  };

  XTitleEnumerator(KernelState* kernel_state, size_t items_per_enumerate,
                   size_t enumeration_offset)
      : XEnumerator(kernel_state, items_per_enumerate, sizeof(XTITLE_PLAYED)),
        current_item_(enumeration_offset) {}

  void AppendItem(const xam::TitleInfo& item) { items_.push_back(item); }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  std::vector<xam::TitleInfo> items_;
  size_t current_item_ = 0;
};

class XUserStatsEnumerator : public XEnumerator {
 public:
  struct XUSER_STATS_READ_RESULTS {
    xe::be<uint32_t> num_views;
    xe::be<uint32_t> views_ptr;
  };
  static_assert_size(XUSER_STATS_READ_RESULTS, 0x8);

  struct XUSER_STATS_VIEW {
    xe::be<uint32_t> view_id;
    xe::be<uint32_t> total_view_rows;
    xe::be<uint32_t> num_rows;
    xe::be<uint32_t> rows_ptr;
  };
  static_assert_size(XUSER_STATS_VIEW, 0x10);

  XUserStatsEnumerator(KernelState* kernel_state, uint32_t title_id,
                       size_t items_per_enumerate, xam::StatsListing listing,
                       uint32_t buffer_size)
      : XEnumerator(kernel_state, items_per_enumerate, 0),
        title_id_(title_id),
        listing_(std::move(listing)),
        buffer_size_(buffer_size) {}

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;
  // The first page waits for the leaderboards, which the others are from too.
  bool NeedsLoading() override { return UnreadLeaderboards() != nullptr; }
  void Load(std::function<void()> loaded) override;

 private:
  // What the listing is still to be read from, null once it is or without any.
  std::shared_ptr<net::LeaderboardStore> UnreadLeaderboards();

  const uint32_t title_id_;
  // The first page can arrive while the title asks for the next.
  std::mutex mutex_;
  xam::StatsListing listing_;
  // The size reported to the title, which leaves room for every row.
  const uint32_t buffer_size_;
};

class XMPCreateUserPlaylistEnumerator : public XEnumerator {
 public:
  XMPCreateUserPlaylistEnumerator(KernelState* kernel_state,
                                  size_t items_per_enumerate)
      : XEnumerator(kernel_state, items_per_enumerate,
                    sizeof(xam::XMP_USER_PLAYLIST_INFO)) {}

  size_t item_count() const { return items_.size(); }

  void AppendItem(const xam::XMP_USER_PLAYLIST_INFO& item) {
    items_.push_back(item);
  }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  std::vector<xam::XMP_USER_PLAYLIST_INFO> items_;
  size_t current_item_ = 0;
};

class ProfileEnumerator : public XEnumerator {
 public:
  ProfileEnumerator(KernelState* kernel_state, size_t items_per_enumerate)
      : XEnumerator(kernel_state, items_per_enumerate,
                    sizeof(xam::X_PROFILEENUMRESULT)) {}

  size_t item_count() const { return items_.size(); }

  void AppendItem(const xam::X_PROFILEENUMRESULT& item) {
    items_.push_back(item);
  }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  std::vector<xam::X_PROFILEENUMRESULT> items_;
  size_t current_item_ = 0;
};

class ContentEnumerator : public XEnumerator {
 public:
  ContentEnumerator(KernelState* kernel_state, size_t items_per_enumerate)
      : XEnumerator(kernel_state, items_per_enumerate,
                    sizeof(xam::XCONTENT_DATA)) {}

  size_t item_count() const { return items_.size(); }

  void AppendItem(const xam::XCONTENT_DATA& item) { items_.push_back(item); }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  std::vector<xam::XCONTENT_DATA> items_;
  size_t current_item_ = 0;
};

// Content across titles, for XamContentAggregateCreateEnumerator.
class ContentAggregateEnumerator : public XEnumerator {
 public:
  // Enumerates the content of other titles too.
  static constexpr uint32_t kAllTitlesFlag = 0x80000000;

  // Writes the first |record_size| bytes of each XCONTENT_DATA_INTERNAL.
  ContentAggregateEnumerator(KernelState* kernel_state,
                             size_t items_per_enumerate, size_t record_size)
      : XEnumerator(kernel_state, items_per_enumerate, record_size) {}

  size_t item_count() const { return items_.size(); }

  // |other_title| content is skipped without kAllTitlesFlag.
  void AppendItem(const xam::XCONTENT_AGGREGATE_DATA& item, bool other_title) {
    items_.push_back({item, other_title});
  }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;
  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count, uint32_t flags) override;

 private:
  struct Item {
    xam::XCONTENT_AGGREGATE_DATA data;
    bool other_title;
  };
  std::vector<Item> items_;
  size_t current_item_ = 0;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XENUMERATOR_H_
