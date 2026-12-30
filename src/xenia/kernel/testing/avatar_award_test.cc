/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <concepts>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "xenia/kernel/xam/xdbf/gpd_info_title.h"
#include "xenia/kernel/xam/xdbf/spa_info.h"

#include "third_party/catch/include/catch.hpp"

namespace {

using namespace xe::kernel::xam;
using xe::XLanguage;

constexpr uint32_t kTitleId = 0x12345678;
constexpr uint32_t kAchieved = uint32_t(AchievementFlags::kAchieved);
constexpr uint32_t kAchievedOnline =
    uint32_t(AchievementFlags::kAchievedOnline);
constexpr uint32_t kNotAchievable = uint32_t(AchievementFlags::kNotAchievable);

// Big-endian data.
struct Bytes : std::vector<uint8_t> {
  Bytes& Add(std::integral auto value) {
    for (size_t i = sizeof(value); i--;) {
      push_back(uint8_t(value >> (8 * i)));
    }
    return *this;
  }
  Bytes& Add(std::string_view text) {
    insert(end(), text.begin(), text.end());
    return *this;
  }
};

X_AVATAR_ASSET_ID MakeId(uint16_t index, uint8_t gender) {
  X_AVATAR_ASSET_ID id = {};
  id.slots = AvatarSlotShirt;
  id.index = index;
  id.source = 0x81;
  id.gender = uint8_t(0xC0 | gender);
  id.origin[0] = 0xC1C2C3C4;
  id.origin[1] = kTitleId;
  return id;
}

struct Award {
  uint16_t index;
  uint8_t gender;
  uint32_t flags;
};

// The data of a title with the awards, which all have the same strings.
std::vector<uint8_t> TitleData(std::span<const Award> awards) {
  Bytes text;
  text.Add("XSTR").Add(1u).Add(0u).Add(uint16_t(3));
  for (const auto& [id, string] :
       {std::pair<uint16_t, std::string_view>{1, "Shirt"},
        {2, "You did it"},
        {3, "Do it"}}) {
    text.Add(id).Add(uint16_t(string.size())).Add(string);
  }
  Bytes table;
  table.Add("XGAA").Add(1u).Add(0u).Add(uint16_t(awards.size()));
  for (const Award& award : awards) {
    const X_AVATAR_ASSET_ID id = MakeId(award.index, award.gender);
    table.Add(id.slots.get()).Add(id.index.get()).Add(id.source).Add(id.gender);
    table.Add(id.origin[0].get()).Add(id.origin[1].get());
    table.Add(uint16_t(1)).Add(uint16_t(2)).Add(uint16_t(3)).Add(uint16_t(0));
    table.Add(9u).Add(award.flags).Add(0x64u);
  }
  Bytes file;
  file.Add("XDBF").Add(0x10000u).Add(2u).Add(2u).Add(0u).Add(0u);
  file.Add(uint16_t(3)).Add(uint64_t(1)).Add(0u).Add(uint32_t(text.size()));
  file.Add(uint16_t(1)).Add(uint64_t(0x58474141));
  file.Add(uint32_t(text.size())).Add(uint32_t(table.size()));
  file.insert(file.end(), text.begin(), text.end());
  file.insert(file.end(), table.begin(), table.end());
  return file;
}

TEST_CASE("Avatar awards of a title", "[avatar_award]") {
  constexpr Award kAwards[] = {{2, 1, 8}, {2, 2, 8}, {3, 3, kNotAchievable}};
  std::vector<uint8_t> data = TitleData(kAwards);
  SpaInfo spa(data);
  spa.Load();
  REQUIRE(spa.GetAvatarAwards().size() == 3);

  GpdInfoTitle gpd(kTitleId);
  for (const auto* award : spa.GetAvatarAwards()) {
    gpd.AddAvatarAward(award, &spa, XLanguage::kEnglish);
  }
  // Reads the awards back as the next start of the title does.
  const auto reload = [&gpd] { gpd = GpdInfoTitle(kTitleId, gpd.Serialize()); };
  reload();

  SECTION("Each body has an award of its own to earn") {
    REQUIRE(gpd.GetAvatarAwards().size() == 3);
    CHECK(gpd.EarnAvatarAward(MakeId(2, 1), false, 5));
    reload();
    const auto* male = gpd.GetAvatarAwardEntry(MakeId(2, 1));
    const auto* female = gpd.GetAvatarAwardEntry(MakeId(2, 2));
    REQUIRE(male);
    REQUIRE(female);
    CHECK((male->flags & kAchieved) != 0);
    CHECK((male->flags & kAchievedOnline) == 0);
    CHECK(male->unlock_time.low_part == 5);
    CHECK((female->flags & kAchieved) == 0);
    CHECK(female->unlock_time.low_part == 0);
  }

  SECTION("An award is earned once") {
    CHECK(gpd.EarnAvatarAward(MakeId(2, 2), true, 5));
    CHECK_FALSE(gpd.EarnAvatarAward(MakeId(2, 2), false, 6));
    const auto* award = gpd.GetAvatarAwardEntry(MakeId(2, 2));
    REQUIRE(award);
    CHECK((award->flags & kAchievedOnline) != 0);
    CHECK(award->unlock_time.low_part == 5);
  }

  SECTION("Awards that can't be earned") {
    CHECK_FALSE(gpd.EarnAvatarAward(MakeId(3, 3), false, 5));
    CHECK_FALSE(gpd.EarnAvatarAward(MakeId(4, 3), false, 5));
  }

  SECTION("Adding the awards again keeps the earned ones") {
    REQUIRE(gpd.EarnAvatarAward(MakeId(2, 1), false, 5));
    for (const auto* award : spa.GetAvatarAwards()) {
      gpd.AddAvatarAward(award, &spa, XLanguage::kEnglish);
    }
    const auto awards = gpd.GetAvatarAwards();
    REQUIRE(awards.size() == 3);
    CHECK((gpd.GetAvatarAwardEntry(MakeId(2, 1))->flags & kAchieved) != 0);
    for (const AvatarAward& award : awards) {
      CHECK(award.name == u"Shirt");
      CHECK(award.earned_description == u"You did it");
      CHECK(award.unearned_description == u"Do it");
    }
  }
}

}  // namespace
