/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2024 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/xdbf/gpd_info_title.h"
#include <ranges>

namespace xe {
namespace kernel {
namespace xam {

X_XDBF_GPD_ACHIEVEMENT* GpdInfoTitle::GetAchievementEntry(const uint32_t id) {
  Entry* entry = GetEntry(static_cast<uint16_t>(GpdSection::kAchievement), id);

  if (!entry) {
    return nullptr;
  }

  return reinterpret_cast<X_XDBF_GPD_ACHIEVEMENT*>(entry->data.data());
}

std::u16string GpdInfoTitle::GetEntryString(const Entry* entry,
                                            size_t info_size, uint32_t index) {
  if (!entry || entry->data.size() < info_size) {
    return std::u16string();
  }

  std::u16string_view strings(
      reinterpret_cast<const char16_t*>(entry->data.data() + info_size),
      (entry->data.size() - info_size) / sizeof(char16_t));

  for (uint32_t i = 0; i < index; ++i) {
    const size_t terminator = strings.find(u'\0');

    if (terminator == std::u16string_view::npos) {
      return std::u16string();
    }

    strings.remove_prefix(terminator + 1);
  }

  return string_util::read_u16string_and_swap(strings.data(), strings.size());
}

std::u16string GpdInfoTitle::GetAchievementString(const uint32_t id,
                                                  uint32_t index) {
  return GetEntryString(
      GetEntry(static_cast<uint16_t>(GpdSection::kAchievement), id),
      sizeof(X_XDBF_GPD_ACHIEVEMENT), index);
}

std::u16string GpdInfoTitle::GetAchievementTitle(const uint32_t id) {
  return GetAchievementString(id, 0);
}

std::u16string GpdInfoTitle::GetAchievementDescription(const uint32_t id) {
  return GetAchievementString(id, 1);
}

std::u16string GpdInfoTitle::GetAchievementUnachievedDescription(
    const uint32_t id) {
  return GetAchievementString(id, 2);
}

std::vector<uint32_t> GpdInfoTitle::GetAchievementsIds() const {
  std::vector<uint32_t> ids;

  auto achievements =
      entries_ | std::views::filter([](const auto& entry) {
        return !IsSyncEntry(&entry);
      }) |
      std::views::filter([](const auto& entry) {
        return IsEntryOfSection(&entry, GpdSection::kAchievement);
      });

  for (const auto& achievement : achievements) {
    ids.push_back(static_cast<uint32_t>(achievement.info.id));
  }
  return ids;
}

void GpdInfoTitle::AddAchievement(const AchievementDetails* header) {
  Entry* entry =
      GetEntry(static_cast<uint16_t>(GpdSection::kAchievement), header->id);

  if (entry) {
    return;
  }

  X_XDBF_GPD_ACHIEVEMENT internal_info;
  internal_info.magic = sizeof(X_XDBF_GPD_ACHIEVEMENT);
  internal_info.id = header->id;
  internal_info.image_id = header->image_id;
  internal_info.gamerscore = header->gamerscore;
  internal_info.flags = header->flags;
  internal_info.unlock_time = 0;

  AddEntry(GpdSection::kAchievement, header->id,
           {reinterpret_cast<const uint8_t*>(&internal_info),
            sizeof(X_XDBF_GPD_ACHIEVEMENT)},
           {header->label, header->description, header->unachieved});
}

void GpdInfoTitle::AddEntry(GpdSection section, uint64_t id,
                            std::span<const uint8_t> info,
                            std::initializer_list<std::u16string> strings) {
  size_t entry_size = info.size();
  for (const std::u16string& string : strings) {
    entry_size += string_util::size_in_bytes(string);
  }

  Entry new_entry(id, static_cast<uint16_t>(section),
                  static_cast<uint32_t>(entry_size));

  uint8_t* write_ptr = new_entry.data.data();
  memcpy(write_ptr, info.data(), info.size());

  write_ptr += info.size();

  for (const std::u16string& string : strings) {
    string_util::copy_and_swap_truncating(
        reinterpret_cast<char16_t*>(write_ptr), string, string.length() + 1);

    write_ptr += string_util::size_in_bytes(string);
  }

  UpsertEntry(&new_entry);
}

uint32_t GpdInfoTitle::GetTotalGamerscore() const {
  const auto ids = GetAchievementsIds();

  uint32_t gamerscore = 0;
  for (const auto id : ids) {
    gamerscore +=
        const_cast<GpdInfoTitle*>(this)->GetAchievementEntry(id)->gamerscore;
  }

  return gamerscore;
}
uint32_t GpdInfoTitle::GetGamerscore() const {
  const auto ids = GetAchievementsIds();
  uint32_t gamerscore = 0;
  for (const auto id : ids) {
    const auto entry = const_cast<GpdInfoTitle*>(this)->GetAchievementEntry(id);
    if (entry->is_achievement_unlocked()) {
      gamerscore += entry->gamerscore;
    }
  }
  return gamerscore;
}

uint32_t GpdInfoTitle::GetAchievementCount() const {
  return static_cast<uint32_t>(GetAchievementsIds().size());
}

uint32_t GpdInfoTitle::GetUnlockedAchievementCount() const {
  const auto ids = GetAchievementsIds();
  uint32_t count = 0;
  for (const auto id : ids) {
    const auto entry = const_cast<GpdInfoTitle*>(this)->GetAchievementEntry(id);
    if (entry->is_achievement_unlocked()) {
      count += 1;
    }
  }
  return count;
}

static uint64_t GetAvatarAwardEntryId(const X_AVATAR_ASSET_ID& id) {
  return uint64_t(id.origin[1]) << 32 | uint64_t(id.index) << 16 |
         uint64_t(id.gender & 0xF) << 8;
}

std::vector<AvatarAward> GpdInfoTitle::GetAvatarAwards() const {
  std::vector<AvatarAward> awards;
  for (const Entry& entry : entries_) {
    if (IsSyncEntry(&entry) ||
        !IsEntryOfSection(&entry, GpdSection::kAvatarAward) ||
        entry.data.size() < sizeof(X_XDBF_GPD_AVATAR_AWARD)) {
      continue;
    }
    AvatarAward& award = awards.emplace_back();
    memcpy(&award.info, entry.data.data(), sizeof(award.info));
    award.name = GetEntryString(&entry, sizeof(award.info), 0);
    award.earned_description = GetEntryString(&entry, sizeof(award.info), 1);
    award.unearned_description = GetEntryString(&entry, sizeof(award.info), 2);
  }
  return awards;
}

X_XDBF_GPD_AVATAR_AWARD* GpdInfoTitle::GetAvatarAwardEntry(
    const X_AVATAR_ASSET_ID& id) {
  Entry* entry = GetEntry(static_cast<uint16_t>(GpdSection::kAvatarAward),
                          GetAvatarAwardEntryId(id));

  if (!entry || entry->data.size() < sizeof(X_XDBF_GPD_AVATAR_AWARD)) {
    return nullptr;
  }

  return reinterpret_cast<X_XDBF_GPD_AVATAR_AWARD*>(entry->data.data());
}

void GpdInfoTitle::AddAvatarAward(const AvatarAwardTableEntry* award,
                                  const SpaInfo* spa_data,
                                  const XLanguage language) {
  if (GetAvatarAwardEntry(award->asset_id)) {
    return;
  }

  X_XDBF_GPD_AVATAR_AWARD info = {};
  info.magic = sizeof(X_XDBF_GPD_AVATAR_AWARD);
  info.asset_id = award->asset_id;
  info.image_id = award->image_id;
  info.flags = award->flags;
  info.subcategory = award->subcategory;

  const auto get_string = [&](uint16_t id) {
    return xe::to_utf16(spa_data->GetStringTableEntry(language, id));
  };
  AddEntry(GpdSection::kAvatarAward, GetAvatarAwardEntryId(award->asset_id),
           {reinterpret_cast<const uint8_t*>(&info), sizeof(info)},
           {get_string(award->label_id), get_string(award->description_id),
            get_string(award->unearned_id)});
}

bool GpdInfoTitle::EarnAvatarAward(const X_AVATAR_ASSET_ID& id, bool online,
                                   uint64_t unlock_time) {
  constexpr uint32_t kAchieved =
      static_cast<uint32_t>(AchievementFlags::kAchieved);
  auto award = GetAvatarAwardEntry(id);
  if (!award || award->flags &
                    (kAchieved |
                     static_cast<uint32_t>(AchievementFlags::kNotAchievable))) {
    return false;
  }

  award->flags =
      award->flags | kAchieved |
      static_cast<uint32_t>(AchievementPlatform::kX360) |
      (online ? static_cast<uint32_t>(AchievementFlags::kAchievedOnline) : 0);
  award->unlock_time = unlock_time;
  return true;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
