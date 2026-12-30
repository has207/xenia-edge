/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <array>
#include <concepts>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "xenia/kernel/xam/avatar_items.h"
#include "xenia/kernel/xam/xdbf/gpd_info_title.h"
#include "xenia/kernel/xam/xdbf/spa_info.h"

#include "third_party/catch/include/catch.hpp"
#include "third_party/mbedtls/include/mbedtls/sha1.h"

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

std::u16string Text(std::span<const xe::be<char16_t>> characters) {
  std::u16string text;
  for (const char16_t character : characters) {
    if (!character) {
      break;
    }
    text += character;
  }
  return text;
}

TEST_CASE("An avatar award in the list of items", "[avatar_award]") {
  constexpr Award kAwards[] = {{1, 1, 8}, {2, 2, 0}, {3, 3, 0x1000008}};
  std::vector<uint8_t> data = TitleData(kAwards);
  SpaInfo spa(data);
  spa.Load();
  GpdInfoTitle gpd(kTitleId);
  for (const auto* award : spa.GetAvatarAwards()) {
    gpd.AddAvatarAward(award, &spa, XLanguage::kEnglish);
  }
  TitleInfo title = {};
  title.id = kTitleId;
  title.title_name = u"Title";
  const auto get_info = [&](size_t index, bool with_names) {
    return GetAvatarAwardInfo(gpd.GetAvatarAwards()[index], title, with_names);
  };
  using Info = X_AVATAR_ASSET_INFO;

  SECTION("Unearned") {
    const Info info = get_info(0, true);
    CHECK(info.flags == (Info::kListed | Info::kAward));
    CHECK(info.slots == AvatarSlotShirt);
    CHECK(info.gender == X_AVATAR_BODY_TYPE::Male);
    CHECK(info.title_id == kTitleId);
    CHECK(Text(info.name) == u"Shirt");
    CHECK(Text(info.title_name) == u"Title");
    CHECK(Text(info.description) == u"Do it");
  }

  SECTION("Unearned and secret") {
    const Info info = get_info(1, true);
    CHECK((info.flags & Info::kSecret) != 0);
    CHECK(Text(info.description).empty());
  }

  SECTION("Earned") {
    REQUIRE(gpd.EarnAvatarAward(MakeId(2, 2), true, 5));
    REQUIRE(gpd.EarnAvatarAward(MakeId(3, 3), false, 5));
    const Info online = get_info(1, true);
    CHECK((online.flags & Info::kEarned) != 0);
    CHECK((online.flags & Info::kSecret) == 0);
    CHECK(Text(online.description) == u"You did it");
    CHECK(online.unlock_time.low_part == 5);
    const Info offline = get_info(2, true);
    CHECK((offline.flags & Info::kColorizable) != 0);
    CHECK(offline.unlock_time.low_part == 0);
  }

  SECTION("Without names") {
    const Info info = get_info(1, false);
    CHECK((info.flags & Info::kSecret) == 0);
    CHECK(Text(info.name).empty());
    CHECK(Text(info.title_name).empty());
  }
}

TEST_CASE("The avatar asset in a file from Live", "[avatar_award]") {
  const X_AVATAR_ASSET_ID id = MakeId(2, 1);
  const std::vector<uint8_t> asset = {'S', 'T', 'R', 'B', 1, 2, 3};
  Bytes contents;
  contents.Add(id.slots.get())
      .Add(id.index.get())
      .Add(id.source)
      .Add(id.gender);
  contents.Add(id.origin[0].get()).Add(id.origin[1].get());
  contents.insert(contents.end(), asset.begin(), asset.end());
  std::array<uint8_t, 20> sha1;
  REQUIRE(!mbedtls_sha1(contents.data(), contents.size(), sha1.data()));

  // Little-endian, unlike the ID.
  static constexpr size_t kHeaderSize = 0x130;
  Bytes file;
  file.Add("YTGR").Add(0x01000000u).Add(0x30010000u).Add(uint64_t(0));
  file.Add(uint8_t(contents.size())).Add(uint8_t(0)).Add(uint16_t(0)).Add(0u);
  file.insert(file.end(), sha1.begin(), sha1.end());
  file.resize(kHeaderSize);
  file.insert(file.end(), contents.begin(), contents.end());

  CHECK(ReadLiveAvatarAsset(id, file) == asset);
  SECTION("of another item") {
    CHECK(ReadLiveAvatarAsset(MakeId(3, 1), file).empty());
  }
  SECTION("damaged") {
    file.back() ^= 1;
    CHECK(ReadLiveAvatarAsset(id, file).empty());
  }
  SECTION("cut off") {
    const size_t size =
        GENERATE(size_t(0), size_t(0x20), kHeaderSize, kHeaderSize + 0x10);
    CHECK(ReadLiveAvatarAsset(id, std::span(file).first(size)).empty());
  }
}

}  // namespace
