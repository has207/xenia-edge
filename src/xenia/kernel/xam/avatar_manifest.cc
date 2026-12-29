/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/avatar_manifest.h"

#include <algorithm>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <random>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {

// The slots of what X_AVATAR_METADATA::covered has.
constexpr uint32_t kCoveredSlots[] = {
    X_AVATAR_SLOT::AvatarSlotShoes, X_AVATAR_SLOT::AvatarSlotTrousers,
    X_AVATAR_SLOT::AvatarSlotShirt, X_AVATAR_SLOT::AvatarSlotHair};

X_AVATAR_BODY_TYPE GetAvatarBodyType(const X_AVATAR_METADATA& manifest) {
  const X_AVATAR_ASSET_ID& id = manifest.body.id;
  if (id.slots != X_AVATAR_SLOT::AvatarSlotBody || id.index > 1) {
    return X_AVATAR_BODY_TYPE::Unknown;
  }
  return id.index ? X_AVATAR_BODY_TYPE::Female : X_AVATAR_BODY_TYPE::Male;
}

static bool AddComponent(const X_AVATAR_COMPONENT& component,
                         X_AVATAR_METADATA* manifest) {
  for (X_AVATAR_COMPONENT& worn : manifest->worn) {
    if (!worn.id.slots) {
      worn = component;
      return true;
    }
  }
  return false;
}

bool WearAvatarComponent(const X_AVATAR_COMPONENT& component,
                         X_AVATAR_METADATA* manifest) {
  for (size_t i = 0; i < std::size(kCoveredSlots); ++i) {
    if (component.slots == kCoveredSlots[i]) {
      manifest->covered[i] = component;
    }
  }
  const auto removed = std::ranges::remove_if(
      manifest->worn,
      [&](const auto& worn) { return (worn.slots & component.slots) != 0; });
  std::ranges::fill(removed, X_AVATAR_COMPONENT{});
  if (!AddComponent(component, manifest)) {
    return false;
  }
  uint32_t worn_slots = 0;
  for (const X_AVATAR_COMPONENT& worn : manifest->worn) {
    worn_slots |= worn.slots;
  }
  for (size_t i = 0; i < std::size(kCoveredSlots); ++i) {
    if (!(worn_slots & kCoveredSlots[i]) && manifest->covered[i].id.slots &&
        !AddComponent(manifest->covered[i], manifest)) {
      return false;
    }
  }
  return true;
}

bool WearTitleAvatarAsset(const AvatarAsset& asset, uint32_t address,
                          uint32_t size, std::span<const uint32_t> colors,
                          X_SKELETON_VERSION skeleton_version,
                          X_AVATAR_METADATA* manifest) {
  const X_ASSET_METADATA& metadata = asset.metadata;
  const uint32_t slots = metadata.asset_type_details;
  if (metadata.type != X_BINARY_ASSET_TYPE::Component || !slots ||
      slots & (X_AVATAR_SLOT::AvatarSlotHead | X_AVATAR_SLOT::AvatarSlotBody) ||
      metadata.skeleton_version != skeleton_version ||
      !(metadata.gender & GetAvatarBodyType(*manifest))) {
    return false;
  }
  X_AVATAR_COMPONENT component = {};
  component.id.slots = slots;
  component.id.source = X_AVATAR_ASSET_ID::kSourceTitle;
  component.id.gender = metadata.gender;
  component.id.origin[0] = 0xC0000000 | (size & 0xFFFFFF);
  component.id.origin[1] = address;
  component.slots = uint16_t(slots);
  component.colors[0] = 0xFFFF0000;
  component.colors[1] = 0xFF00FF00;
  component.colors[2] = 0xFF0000FF;
  std::ranges::copy(
      colors.first(std::min(colors.size(), std::size(component.colors))),
      component.colors);
  return WearAvatarComponent(component, manifest);
}

namespace {
// The chance in percent that a random avatar has something in a slot.
struct SlotChance {
  uint32_t slot;
  uint8_t male;
  uint8_t female;
};
}  // namespace

// In the order of X_AVATAR_METADATA::face_shapes.
constexpr SlotChance kFaceShapes[] = {
    {X_AVATAR_SLOT::AvatarSlotChin, 100, 100},
    {X_AVATAR_SLOT::AvatarSlotNose, 100, 100},
    {X_AVATAR_SLOT::AvatarSlotEars, 100, 100},
};
// In the order of X_AVATAR_METADATA::face_textures.
constexpr SlotChance kFaceTextures[] = {
    {X_AVATAR_SLOT::AvatarSlotMouth, 100, 100},
    {X_AVATAR_SLOT::AvatarSlotEyes, 100, 100},
    {X_AVATAR_SLOT::AvatarSlotEyebrows, 100, 100},
    {X_AVATAR_SLOT::AvatarSlotFacialHair, 10, 0},
    {X_AVATAR_SLOT::AvatarSlotEyeShadow, 0, 0},
    {X_AVATAR_SLOT::AvatarSlotFacePaint, 20, 40},
};
constexpr SlotChance kClothes[] = {
    {X_AVATAR_SLOT::AvatarSlotHair, 100, 100},
    {X_AVATAR_SLOT::AvatarSlotShirt, 100, 100},
    {X_AVATAR_SLOT::AvatarSlotTrousers, 100, 100},
    {X_AVATAR_SLOT::AvatarSlotShoes, 100, 100},
    {X_AVATAR_SLOT::AvatarSlotHat, 20, 5},
    {X_AVATAR_SLOT::AvatarSlotGloves, 5, 5},
    {X_AVATAR_SLOT::AvatarSlotGlasses, 10, 10},
    {X_AVATAR_SLOT::AvatarSlotWristwear, 5, 20},
    {X_AVATAR_SLOT::AvatarSlotEarrings, 1, 75},
    {X_AVATAR_SLOT::AvatarSlotRing, 5, 75},
};

constexpr float kBuilds[] = {-1.0f, -0.5f, 0.0f, 0.5f, 1.0f};

constexpr uint32_t kLipColors[] = {
    0xFFFD6A68, 0xFFE58995, 0xFFD59282, 0xFFD00E0E, 0xFFC65265, 0xFFB56157,
    0xFFAD2D2D, 0xFF9F5D69, 0xFF83463F, 0xFFCF8562, 0xFFEB7D80, 0xFFEFC28B,
    0xFF875741, 0xFFF5686B, 0xFFECA853, 0xFF5C3B2C, 0xFFCB6758, 0xFFBC7535,
    0xFFD46552, 0xFFB14A37, 0xFF8A1A0E,
};
constexpr uint32_t kEyeColors[] = {
    0xFF92B2CA, 0xFF88B049, 0xFFAE9843, 0xFF6381A7, 0xFF727F35,
    0xFF82501D, 0xFF2A72A4, 0xFF37512A, 0xFF5B351E, 0xFF917A51,
    0xFFCECECC, 0xFF312114, 0xFF595D5C, 0xFF212121, 0xFF243F53,
};
constexpr uint32_t kEyeShadowColors[] = {
    0xFFBA72B6, 0xFFF75A87, 0xFF9A2F7D, 0xFFC5496D, 0xFF631A46, 0xFFAAA6C9,
    0xFF776DD3, 0xFF6E50A4, 0xFFA9CEF0, 0xFF5395CA, 0xFF195381, 0xFFB2B05D,
    0xFFC1C335, 0xFF61701F, 0xFFFFE2A3, 0xFFFEC854, 0xFFE06E32, 0xFFF3BC7B,
    0xFFC08950, 0xFF904F33, 0xFFC1A590, 0xFFB37D59, 0xFF6A3919, 0xFFFFFFFF,
    0xFFA2A89B, 0xFF000000,
};
constexpr uint32_t kFacePaintColors[] = {
    0xFFE8C84F, 0xFFE18417, 0xFFD13927, 0xFFE673B8, 0xFF7F3979, 0xFF5F4294,
    0xFF66BCDC, 0xFF2AB0AB, 0xFF4265BC, 0xFF8ABF55, 0xFF399251, 0xFF4D5523,
    0xFFBCAE89, 0xFF8C603A, 0xFF654428, 0xFFFFFFFF, 0xFF8B8B8B, 0xFF616161,
    0xFFAA7C65, 0xFFAD5F47, 0xFF59332F, 0xFFD75F47, 0xFFAA1D26, 0xFF81271F,
    0xFFECB6BE, 0xFFCF5969, 0xFFB24F7D,
};
constexpr uint32_t kDarkHairColors[] = {
    0xFF6E5326, 0xFF745131, 0xFF553921, 0xFF372116, 0xFF493421, 0xFF1F120B,
    0xFF0D0D0D, 0xFF92340E, 0xFF682618, 0xFF523436, 0xFF4F463D,
};
constexpr uint32_t kDarkestHairColors[] = {
    0xFF553921, 0xFF372116, 0xFF493421, 0xFF1F120B, 0xFF0D0D0D,
    0xFF92340E, 0xFF682618, 0xFF523436, 0xFF4F463D,
};
constexpr uint32_t kMediumHairColors[] = {
    0xFFDCB74F, 0xFFBD934B, 0xFF906636, 0xFF85541A, 0xFF6E5326, 0xFF745131,
    0xFF553921, 0xFF372116, 0xFF493421, 0xFF1F120B, 0xFF0D0D0D, 0xFF92340E,
    0xFFB85E22, 0xFF682618, 0xFF753E1F, 0xFF523436, 0xFF4F463D,
};
constexpr uint32_t kFairHairColors[] = {
    0xFFDECFBA, 0xFFDCB74F, 0xFFBFA783, 0xFFBD934B, 0xFF988054, 0xFF906636,
    0xFF85541A, 0xFF6E5326, 0xFF745131, 0xFF553921, 0xFF372116, 0xFF493421,
    0xFF1F120B, 0xFF0D0D0D, 0xFFE3802F, 0xFF92340E, 0xFFB85E22, 0xFF682618,
    0xFF8E8274, 0xFF753E1F, 0xFF523436, 0xFF4F463D,
};
constexpr uint32_t kLightHairColors[] = {
    0xFFE4D381, 0xFFDCB74F, 0xFFBD934B, 0xFF988054, 0xFF906636, 0xFF85541A,
    0xFF6E5326, 0xFF745131, 0xFF553921, 0xFF372116, 0xFF493421, 0xFF1F120B,
    0xFF0D0D0D, 0xFFE3802F, 0xFF92340E, 0xFFB85E22, 0xFF682618, 0xFF8E8274,
    0xFF753E1F, 0xFF523436, 0xFF4F463D,
};
constexpr uint32_t kLightestHairColors[] = {
    0xFFE4D381, 0xFFFEEF7C, 0xFFDCB74F, 0xFFBFA783, 0xFFF7D748, 0xFFBD934B,
    0xFF988054, 0xFF906636, 0xFF85541A, 0xFF6E5326, 0xFF745131, 0xFF553921,
    0xFF372116, 0xFF493421, 0xFF1F120B, 0xFF0D0D0D, 0xFFE3802F, 0xFF92340E,
    0xFFB85E22, 0xFF682618, 0xFF8E8274, 0xFF753E1F, 0xFF523436, 0xFF4F463D,
};
constexpr struct {
  uint32_t skin;
  std::span<const uint32_t> hair;
} kSkinColors[] = {
    {0xFF6E4124, kDarkHairColors},     {0xFFD7AA71, kDarkestHairColors},
    {0xFF64411B, kFairHairColors},     {0xFFBE8749, kMediumHairColors},
    {0xFF98652F, kLightestHairColors}, {0xFFE6BC8E, kLightHairColors},
    {0xFFE3A976, kLightestHairColors}, {0xFFD7B971, kLightHairColors},
    {0xFFF0B393, kFairHairColors},     {0xFFDE914D, kMediumHairColors},
    {0xFFC7984C, kDarkHairColors},     {0xFFA87D3F, kDarkHairColors},
};

X_AVATAR_METADATA MakeRandomAvatar(const AvatarPack& pack, uint64_t seed,
                                   X_AVATAR_BODY_TYPE body_type) {
  std::mt19937_64 random(seed);
  const auto pick = [&random](const auto& items) {
    return items[random() % std::size(items)];
  };
  if (body_type != X_AVATAR_BODY_TYPE::Male &&
      body_type != X_AVATAR_BODY_TYPE::Female) {
    body_type =
        random() % 2 ? X_AVATAR_BODY_TYPE::Female : X_AVATAR_BODY_TYPE::Male;
  }
  const bool is_male = body_type == X_AVATAR_BODY_TYPE::Male;
  const std::vector<AvatarAsset>& assets = pack.assets();
  // Nothing when the chance doesn't come up.
  const auto pick_asset = [&](const SlotChance& chance) {
    std::vector<size_t> choices;
    if (random() % 100 < (is_male ? chance.male : chance.female)) {
      for (size_t i = 0; i < assets.size(); ++i) {
        const AvatarAsset& asset = assets[i];
        if (asset.slots == chance.slot && asset.listed &&
            asset.metadata.gender & body_type &&
            (!asset.style || asset.style & body_type)) {
          choices.push_back(i);
        }
      }
    }
    return choices.empty() ? std::nullopt : std::optional(pick(choices));
  };

  X_AVATAR_METADATA manifest = {};
  manifest.weight = pick(kBuilds);
  manifest.height = pick(kBuilds);
  const auto& skin = pick(kSkinColors);
  const uint32_t hair = pick(skin.hair);
  const uint32_t lips = pick(kLipColors);
  const uint32_t eyes = pick(kEyeColors);
  const uint32_t eye_shadow = pick(kEyeShadowColors);
  const uint32_t face_paint = pick(kFacePaintColors);
  std::ranges::copy(
      std::initializer_list<uint32_t>{skin.skin, hair, lips, eyes, hair,
                                      eye_shadow, hair, face_paint, face_paint},
      manifest.colors);
  for (size_t i = 0; i < std::size(kFaceShapes); ++i) {
    if (const auto asset = pick_asset(kFaceShapes[i])) {
      manifest.face_shapes[i] = pack.GetId(*asset);
    }
  }
  for (size_t i = 0; i < std::size(kFaceTextures); ++i) {
    if (const auto asset = pick_asset(kFaceTextures[i])) {
      manifest.face_textures[i].id = pack.GetId(*asset);
      manifest.face_textures[i].unk10 = 1.0f;
    }
  }
  const auto make_component = [&](size_t asset) {
    X_AVATAR_COMPONENT component = {};
    component.id = pack.GetId(asset);
    component.slots = uint16_t(assets[asset].slots);
    if (!assets[asset].color_sets.empty()) {
      std::ranges::copy(pick(assets[asset].color_sets), component.colors);
    }
    return component;
  };
  manifest.body =
      make_component(is_male ? AvatarPack::kMaleBody : AvatarPack::kFemaleBody);
  manifest.head = make_component(AvatarPack::kHead);
  for (const SlotChance& chance : kClothes) {
    if (const auto asset = pick_asset(chance)) {
      WearAvatarComponent(make_component(*asset), &manifest);
    }
  }
  return manifest;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
