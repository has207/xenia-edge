/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <numbers>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/base/math.h"
#include "xenia/base/memory.h"
#include "xenia/kernel/xam/avatar_animation.h"
#include "xenia/kernel/xam/avatar_assets.h"
#include "xenia/kernel/xam/avatar_manifest.h"
#include "xenia/kernel/xam/avatar_pack.h"
#include "xenia/kernel/xam/avatar_skeleton.h"

#include "third_party/catch/include/catch.hpp"

namespace {

using namespace xe::kernel::xam;
using xe::XLanguage;

class BitWriter {
 public:
  void Write(uint32_t value, uint32_t width) {
    for (uint32_t i = 0; i < width; ++i, ++position_) {
      data_.resize(position_ / 8 + 1);
      data_[position_ / 8] |= ((value >> i) & 1) << (position_ % 8);
    }
  }
  void WriteFloat(float value) { Write(std::bit_cast<uint32_t>(value), 32); }
  void WriteLattice(float scale, std::array<float, 3> origin, uint32_t bits) {
    WriteFloat(scale);
    for (const float value : origin) {
      WriteFloat(value);
    }
    for (size_t i = 0; i < 3; ++i) {
      Write(bits, 6);
    }
  }
  const std::vector<uint8_t>& data() const { return data_; }

 private:
  std::vector<uint8_t> data_;
  size_t position_ = 0;
};

void AppendBlock(std::vector<uint8_t>& container, AvatarBlockType type,
                 std::span<const uint8_t> data) {
  container.push_back(uint8_t(type));
  for (uint32_t i = 0; i < 4; ++i) {
    container.push_back(uint8_t(data.size() >> (8 * i)));
  }
  container.insert(container.end(), 4, 0);
  container.insert(container.end(), data.begin(), data.end());
}

// Little-endian, with 1-byte types and 4-byte lengths and no alignment.
std::vector<uint8_t> MakeContainer() {
  std::vector<uint8_t> container(26);
  std::memcpy(container.data(), "STRB", 4);
  container[5] = 1;
  container[22] = 1;
  container[23] = 4;
  return container;
}

// As a chunk whose LZX data isn't compressed.
std::vector<uint8_t> MakeChunk(std::span<const uint8_t> data) {
  const uint32_t size = uint32_t(data.size());
  const uint32_t padded_size = xe::round_up(size, 2u);
  constexpr uint32_t kHeaderSize = 2 * sizeof(uint16_t) + 3 * sizeof(uint32_t);
  BitWriter writer;
  writer.Write(kHeaderSize + padded_size, 32);
  writer.Write(0, 32);
  writer.Write(size, 32);
  // The type and size of the block, then the last three offsets.
  writer.Write(0x3000 | size >> 12, 16);
  writer.Write((size & 0xFFF) << 4, 16);
  for (uint32_t i = 0; i < 3; ++i) {
    writer.Write(1, 32);
  }
  std::vector<uint8_t> chunk = writer.data();
  chunk.insert(chunk.end(), data.begin(), data.end());
  chunk.resize(chunk.size() + padded_size - size);
  return chunk;
}

std::vector<uint8_t> MakeAsset(X_AVATAR_BODY_TYPE gender,
                               X_BINARY_ASSET_TYPE type, uint32_t details,
                               std::span<const uint8_t> colors = {}) {
  X_ASSET_METADATA metadata = {};
  metadata.metadata_version = 2;
  metadata.gender = gender;
  metadata.type = type;
  metadata.asset_type_details = details;
  metadata.skeleton_version = X_SKELETON_VERSION::Natal;
  std::vector<uint8_t> container = MakeContainer();
  AppendBlock(container, AvatarBlockType::kMetadataV2,
              {reinterpret_cast<const uint8_t*>(&metadata), sizeof(metadata)});
  if (!colors.empty()) {
    AppendBlock(container, AvatarBlockType::kColorTable, colors);
  }
  return container;
}

// A bone at x 1 turned by a quarter around x, and one that isn't 2 further on
// z.
std::vector<uint8_t> MakeRotatedSkeleton() {
  BitWriter writer;
  writer.Write(2, 32);
  writer.WriteLattice(1.0f / AvatarLattice::kSteps[2], {1.0f, 0.0f, 0.0f}, 2);
  // Rotations are the axis times half the angle.
  writer.WriteLattice(std::numbers::pi_v<float> / 8.0f, {0.0f, 0.0f, 0.0f}, 1);
  const auto write_bone = [&](uint32_t parent, uint32_t z, uint32_t rotation) {
    writer.Write(parent, 8);
    writer.Write(0, 4);
    writer.Write(z, 2);
    writer.Write(rotation, 3);
  };
  write_bone(0xFF, 0, 1);
  write_bone(0, 2, 0);
  return writer.data();
}

X_AVATAR_COMPONENT MakeComponent(uint32_t slots, uint16_t index) {
  X_AVATAR_COMPONENT component = {};
  component.id.slots = slots;
  component.id.index = index;
  component.slots = uint16_t(slots);
  return component;
}

std::vector<uint32_t> WornIndices(const X_AVATAR_METADATA& manifest) {
  std::vector<uint32_t> indices;
  for (const X_AVATAR_COMPONENT& component : manifest.worn) {
    if (component.id.slots) {
      indices.push_back(component.id.index);
    }
  }
  return indices;
}

TEST_CASE("Avatar bit reader", "[avatar]") {
  BitWriter writer;
  writer.Write(5, 3);
  writer.Write(0x89ABCDEF, 32);
  writer.Write(1, 1);
  AvatarBitReader reader(writer.data());
  REQUIRE(reader.Read(3) == 5);
  REQUIRE(reader.Read(32) == 0x89ABCDEF);
  REQUIRE(reader.Read(0) == 0);
  reader.Align();
  REQUIRE(reader.rest().empty());
  REQUIRE_FALSE(reader.overrun());
  REQUIRE(reader.Read(32) == 0);
  REQUIRE(reader.overrun());
}

TEST_CASE("Avatar lattice", "[avatar]") {
  BitWriter writer;
  writer.WriteLattice(0.5f, {1.0f, 2.0f, 3.0f}, 4);
  const std::array<uint32_t, 3> indices[] = {{2, 0, 0}, {0, 1, 1}, {0, 2, 1}};
  for (const auto& index : indices) {
    for (const uint32_t value : index) {
      writer.Write(value, 4);
    }
  }
  AvatarBitReader reader(writer.data());
  const AvatarLattice lattice = AvatarLattice::Read(reader);
  REQUIRE(lattice.vector_bits() == 12);

  std::array<float, 3> vector = lattice.ReadVector(reader);
  REQUIRE(vector[0] == Approx(3.0f));
  REQUIRE(vector[1] == Approx(2.0f));
  REQUIRE(vector[2] == Approx(3.0f));
  // An odd layer moves by a third of a row.
  vector = lattice.ReadVector(reader);
  REQUIRE(vector[0] == Approx(1.0f));
  REQUIRE(vector[1] == Approx(2.0f + 0.5f * 1.632993f));
  REQUIRE(vector[2] == Approx(3.0f + 0.5f * 1.732051f * 4.0f / 3.0f));
  // An odd row of an even layer moves by half a point.
  vector = lattice.ReadVector(reader);
  REQUIRE(vector[0] == Approx(1.5f));
  REQUIRE(vector[2] == Approx(3.0f + 0.5f * 1.732051f));
}

TEST_CASE("Avatar asset container", "[avatar]") {
  const std::array<uint8_t, 3> colors = {1, 2, 3};
  std::vector<uint8_t> container =
      MakeAsset(X_AVATAR_BODY_TYPE::Female, X_BINARY_ASSET_TYPE::Component,
                X_AVATAR_SLOT::AvatarSlotHat, colors);
  const auto blocks = ParseAvatarContainer(container);
  REQUIRE(blocks.size() == 2);
  REQUIRE(blocks[1].type == AvatarBlockType::kColorTable);
  REQUIRE(std::ranges::equal(blocks[1].data, colors));

  const auto asset = AvatarAsset::Parse(container);
  REQUIRE(asset);
  REQUIRE(asset->metadata.gender == X_AVATAR_BODY_TYPE::Female);
  REQUIRE(asset->metadata.type == X_BINARY_ASSET_TYPE::Component);
  REQUIRE(asset->metadata.asset_type_details == X_AVATAR_SLOT::AvatarSlotHat);
  REQUIRE(asset->metadata.skeleton_version == X_SKELETON_VERSION::Natal);

  SECTION("cut short") {
    container.pop_back();
    REQUIRE(ParseAvatarContainer(container).size() == 1);
  }
  SECTION("not a container") {
    container[0] = 'X';
    REQUIRE(ParseAvatarContainer(container).empty());
    REQUIRE_FALSE(AvatarAsset::Parse(container));
  }
  SECTION("first metadata version") {
    container = MakeContainer();
    std::array<uint8_t, 13> metadata = {};
    metadata[0] = X_AVATAR_BODY_TYPE::Male;
    metadata[1] = X_BINARY_ASSET_TYPE::Animation;
    AppendBlock(container, AvatarBlockType::kMetadataV1, metadata);
    const auto first = AvatarAsset::Parse(container);
    REQUIRE(first);
    REQUIRE(first->metadata.gender == X_AVATAR_BODY_TYPE::Male);
    REQUIRE(first->metadata.type == X_BINARY_ASSET_TYPE::Animation);
    REQUIRE(first->metadata.skeleton_version == X_SKELETON_VERSION::Nxe);
  }
}

TEST_CASE("Avatar container alignment and byte order", "[avatar]") {
  std::vector<uint8_t> container(32);
  std::memcpy(container.data(), "STRB", 4);
  container[4] = 1;
  container[22] = 2;
  container[23] = 2;
  container[26] = 8;
  // Block headers and data are padded to 8 bytes.
  const uint8_t blocks[] = {0, 7, 0, 3, 0, 0, 0, 0, 1, 2, 3, 0, 0, 0, 0, 0,
                            0, 5, 0, 1, 0, 0, 0, 0, 4, 0, 0, 0, 0, 0, 0, 0};
  container.insert(container.end(), std::begin(blocks), std::end(blocks));
  const auto parsed = ParseAvatarContainer(container);
  REQUIRE(parsed.size() == 2);
  REQUIRE(parsed[0].type == AvatarBlockType(7));
  REQUIRE(parsed[0].data.size() == 3);
  REQUIRE(parsed[1].type == AvatarBlockType(5));
  REQUIRE(parsed[1].data.size() == 1);
  REQUIRE(parsed[1].data[0] == 4);
}

TEST_CASE("Avatar pack", "[avatar]") {
  constexpr size_t kHeaderSize = 0x30;
  constexpr size_t kRecordSize = 0x10C;
  constexpr uint32_t kCount = 3;
  const std::array<uint8_t, 1> own = {1};
  const std::array<uint8_t, 1> linked = {2};
  const std::vector<uint8_t> containers[kCount] = {
      MakeAsset(X_AVATAR_BODY_TYPE::All, X_BINARY_ASSET_TYPE::Component,
                X_AVATAR_SLOT::AvatarSlotHair, own),
      {},
      MakeAsset(X_AVATAR_BODY_TYPE::All, X_BINARY_ASSET_TYPE::Component,
                X_AVATAR_SLOT::AvatarSlotHair, linked)};

  std::vector<uint8_t> toc(kHeaderSize + kCount * kRecordSize);
  xe::store_and_swap<uint32_t>(&toc[0], 0x580A07D6);
  xe::store_and_swap<uint32_t>(&toc[0x10], 0x01234567);
  xe::store_and_swap<uint32_t>(&toc[0x14], 0x89ABCDEF);
  xe::store_and_swap<uint32_t>(&toc[0x1C], kCount);
  for (uint32_t i = 0; i < kCount; ++i) {
    uint8_t* record = &toc[kHeaderSize + i * kRecordSize];
    xe::store_and_swap<uint32_t>(record, X_AVATAR_SLOT::AvatarSlotHair);
    record[4] = X_AVATAR_BODY_TYPE::All;
    xe::store_and_swap<uint32_t>(record + kRecordSize - 8,
                                 uint32_t(toc.size()));
    xe::store_and_swap<uint32_t>(record + kRecordSize - 4,
                                 uint32_t(containers[i].size()));
    toc.insert(toc.end(), containers[i].begin(), containers[i].end());
  }
  uint8_t* first = &toc[kHeaderSize];
  first[6] = 1;
  // Two color sets, the second of which starts with this color.
  first[7] = 2 << 4;
  first[5] = X_AVATAR_BODY_TYPE::Female;
  first[8 + 9] = 0x12;
  first[8 + 10] = 0x34;
  first[8 + 11] = 0x56;
  xe::store_and_swap<uint32_t>(first + 0x9C, X_AVATAR_SLOT::AvatarSlotHair);
  xe::store_and_swap<uint32_t>(first + 0xA0, 2 << 16);
  // The second skeleton, a hidden asset, then an unlisted one.
  xe::store_and_swap<uint32_t>(&toc[0x20], 2);
  first[6 + kRecordSize] = 3;
  first[6 + 2 * kRecordSize] = 0;
  xe::store_and_swap<uint32_t>(
      first + 2 * kRecordSize,
      X_AVATAR_SLOT::AvatarSlotHair | X_AVATAR_SLOT::AvatarSlotHat);
  // English and Norwegian names, the first without a terminator in the space a
  // title has for it.
  const auto add_name = [&](XLanguage language, std::u16string_view name) {
    xe::store_and_swap<uint32_t>(
        &toc[kHeaderSize + 0xBC + size_t(language) * 4], uint32_t(toc.size()));
    for (const char16_t character : name) {
      toc.push_back(uint8_t(character >> 8));
      toc.push_back(uint8_t(character));
    }
    toc.insert(toc.end(), 2, 0);
  };
  const std::u16string english(100, u'a');
  add_name(XLanguage::kEnglish, english);
  add_name(XLanguage::kNorwegian, u"\u00E5b");
  first = &toc[kHeaderSize];

  REQUIRE_FALSE(AvatarPack::Load({}));
  REQUIRE_FALSE(AvatarPack::Load(std::vector<uint8_t>(kHeaderSize)));
  std::vector<uint8_t> without_head = toc;
  xe::store_and_swap<uint32_t>(&without_head[0x1C], kCount - 1);
  REQUIRE_FALSE(AvatarPack::Load(without_head));
  const auto pack = AvatarPack::Load(toc);
  REQUIRE(pack);
  REQUIRE(pack->assets().size() == kCount);

  X_AVATAR_ASSET_ID id = pack->GetId(0);
  REQUIRE(id.origin[0] == 0xC1234567);
  REQUIRE(id.origin[1] == 0x89ABCDEF);
  const AvatarAsset* asset = pack->Find(id);
  REQUIRE(asset == &pack->assets()[0]);
  REQUIRE(asset->listed);
  REQUIRE(asset->color_sets.size() == 2);
  REQUIRE(asset->color_sets[1][0] == 0xFF123456);
  const auto blocks = asset->ReadBlocks(AvatarBlockType::kColorTable);
  REQUIRE(blocks.size() == 2);
  REQUIRE(blocks[0][0] == 1);
  REQUIRE(blocks[1][0] == 2);

  SECTION("random avatar") {
    const auto make = [&](uint64_t seed, X_AVATAR_BODY_TYPE body_type) {
      return MakeRandomAvatar(*pack, seed, body_type);
    };
    const X_AVATAR_METADATA avatar = make(5, X_AVATAR_BODY_TYPE::Female);
    const X_AVATAR_METADATA same = make(5, X_AVATAR_BODY_TYPE::Female);
    const X_AVATAR_METADATA other = make(6, X_AVATAR_BODY_TYPE::Female);
    REQUIRE_FALSE(std::memcmp(&avatar, &same, sizeof(avatar)));
    REQUIRE(std::memcmp(&avatar, &other, sizeof(avatar)));
    REQUIRE(avatar.body.id.index == 1);
    REQUIRE(avatar.head.id.index == 2);
    REQUIRE(make(5, X_AVATAR_BODY_TYPE::Male).body.id.index == 0);
  }
  SECTION("listed") {
    using Filter = AvatarAssetFilter;
    constexpr uint32_t kHair = X_AVATAR_SLOT::AvatarSlotHair;
    constexpr uint32_t kHat = X_AVATAR_SLOT::AvatarSlotHat;
    const auto indices = [&](uint32_t slots, uint8_t gender, uint32_t flags) {
      std::vector<uint32_t> result;
      for (const auto& info :
           pack->List({slots, gender, flags}, XLanguage::kEnglish)) {
        result.push_back(info.id.index);
      }
      return result;
    };
    using Indices = std::vector<uint32_t>;
    constexpr uint8_t kMale = X_AVATAR_BODY_TYPE::Male;
    constexpr uint8_t kAll = X_AVATAR_BODY_TYPE::All;
    REQUIRE(indices(kHair | kHat, kMale, 0) == Indices{0});
    REQUIRE(indices(kHair, kMale, Filter::kUnlisted) == Indices{0, 2});
    REQUIRE(indices(kHat, kMale, Filter::kUnlisted) == Indices{2});
    REQUIRE(indices(kHair, kMale, Filter::kUnlisted | Filter::kSameSlots) ==
            Indices{0});
    REQUIRE(indices(kHair, kMale, Filter::kSameGender).empty());
    REQUIRE(indices(kHair, kAll, Filter::kSameGender) == Indices{0});
    REQUIRE(indices(kHair, kMale, Filter::kByStyle).empty());

    const auto list =
        pack->List({kHair, kMale, Filter::kWithNames}, XLanguage::kNorwegian);
    REQUIRE(list.size() == 1);
    const X_AVATAR_ASSET_INFO& info = list[0];
    REQUIRE(!std::memcmp(&info.id, &id, sizeof(id)));
    REQUIRE(info.slots == kHair);
    REQUIRE(info.gender == kAll);
    REQUIRE(info.style == X_AVATAR_BODY_TYPE::Female);
    REQUIRE(info.flags == 1);
    REQUIRE(info.colors[0] == 2 << 4);
    REQUIRE(info.colors[10] == 0x12);
    REQUIRE(info.linked.index == 2);
    REQUIRE(info.container_size == containers[0].size());
    REQUIRE(info.skeleton_versions == 2);
    REQUIRE(info.name[0] == u'\u00E5');
    REQUIRE(info.name[1] == u'b');
    REQUIRE(info.name[2] == 0);

    // Without a Dutch name.
    const X_AVATAR_ASSET_INFO dutch =
        pack->List({kHair, kMale, Filter::kWithNames}, XLanguage::kDutch)[0];
    REQUIRE(dutch.name[62] == u'a');
    REQUIRE(dutch.name[63] == 0);
    REQUIRE(pack->List({kHair, kMale, 0}, XLanguage::kEnglish)[0].name[0] == 0);
  }
  SECTION("not in the pack") {
    id.index = 1;
    REQUIRE_FALSE(pack->Find(id));
    id.index = kCount;
    REQUIRE_FALSE(pack->Find(id));
  }
  SECTION("other slots") {
    id.slots = X_AVATAR_SLOT::AvatarSlotHat;
    REQUIRE_FALSE(pack->Find(id));
  }
  SECTION("another pack") {
    id.origin[1] = 0;
    REQUIRE_FALSE(pack->Find(id));
  }
  SECTION("cut short") {
    toc.resize(kHeaderSize + kRecordSize);
    REQUIRE_FALSE(AvatarPack::Load(toc));
  }
}

TEST_CASE("Avatar skeleton", "[avatar]") {
  BitWriter writer;
  writer.Write(4, 32);
  writer.WriteLattice(0.5f, {0.0f, 0.0f, 0.0f}, 5);
  writer.WriteLattice(1.0f, {0.0f, 0.0f, 0.0f}, 2);
  const std::array<uint32_t, 2> bones[] = {{0xFF, 1}, {0, 3}, {0, 4}, {2, 9}};
  for (const auto& [parent, x] : bones) {
    writer.Write(parent, 8);
    writer.Write(x, 5);
    writer.Write(0, 10);
    writer.Write(0, 6);
  }
  const std::vector<AvatarBone> skeleton = ReadAvatarSkeleton(writer.data());
  REQUIRE(skeleton.size() == 4);
  constexpr uint8_t kNone = AvatarBone::kNone;
  REQUIRE(skeleton[0].parent == kNone);
  REQUIRE(skeleton[0].first_child == 2);
  REQUIRE(skeleton[0].next_sibling == kNone);
  REQUIRE(skeleton[0].local_position[0] == Approx(1.0f));
  REQUIRE(skeleton[1].parent == 0);
  REQUIRE(skeleton[1].first_child == kNone);
  REQUIRE(skeleton[1].next_sibling == kNone);
  REQUIRE(skeleton[2].first_child == 3);
  REQUIRE(skeleton[2].next_sibling == 1);
  REQUIRE(skeleton[3].position[0] == Approx(9.0f));
  REQUIRE(skeleton[3].local_position[0] == Approx(5.0f));

  const std::span<const uint8_t> data = writer.data();
  REQUIRE(ReadAvatarSkeleton(data.first(data.size() - 1)).empty());
}

TEST_CASE("Rotated avatar bones", "[avatar]") {
  const std::vector<AvatarBone> skeleton =
      ReadAvatarSkeleton(MakeRotatedSkeleton());
  REQUIRE(skeleton.size() == 2);
  const float half = std::sqrt(0.5f);
  REQUIRE(skeleton[0].rotation[0] == Approx(half));
  REQUIRE(skeleton[0].rotation[3] == Approx(half));
  REQUIRE(skeleton[0].local_rotation == skeleton[0].rotation);
  REQUIRE(skeleton[1].rotation == std::array<float, 4>{0, 0, 0, 1});
  REQUIRE(skeleton[1].local_rotation[0] == Approx(-half));
  REQUIRE(skeleton[1].local_rotation[3] == Approx(half));
  REQUIRE(skeleton[1].position[2] == Approx(2.0f));
  // The parent's y axis is along z.
  REQUIRE(skeleton[1].local_position[1] == Approx(2.0f));
  REQUIRE(skeleton[1].local_position[2] == Approx(0.0f).margin(1e-6));
}

TEST_CASE("Item an avatar holds", "[avatar]") {
  constexpr uint32_t kResult = 0x40000000;
  constexpr uint32_t kSlot = X_AVATAR_SLOT::AvatarSlotCarryable;
  AvatarPacks packs;
  packs.main = std::make_unique<AvatarPack>();
  packs.legacy = std::make_unique<AvatarPack>();
  AvatarAssetsRequest request = {};
  request.slots = kSlot;
  request.skeleton_version = X_SKELETON_VERSION::Natal;
  request.flip_z = GENERATE(false, true);
  request.result_ptr = kResult;
  request.gpu_ptr = 0xA0000000;
  request.manifest.height = 1.0f;

  std::vector<uint8_t> container =
      MakeAsset(X_AVATAR_BODY_TYPE::All, X_BINARY_ASSET_TYPE::Component, kSlot);
  const auto build = [&] {
    const auto assets = BuildAvatarAssets(
        packs, request, [&](const X_AVATAR_ASSET_ID&) { return container; });
    REQUIRE(assets);
    REQUIRE(assets->result.size() <= GetAvatarAssetsSize(request.slots).result);
    return assets->result;
  };
  // Null when the avatar holds nothing.
  const auto get_item =
      [](std::span<const uint8_t> result) -> const X_AVATAR_CARRYABLE* {
    const auto* assets =
        reinterpret_cast<const X_AVATAR_ASSETS*>(result.data());
    REQUIRE(assets->model_count == 0);
    return assets->carryable_ptr ? reinterpret_cast<const X_AVATAR_CARRYABLE*>(
                                       &result[assets->carryable_ptr - kResult])
                                 : nullptr;
  };

  SECTION("empty hands") { REQUIRE(get_item(build()) == nullptr); }
  SECTION("held") {
    request.manifest.worn[0] = MakeComponent(kSlot, 1);
    request.manifest.worn[0].id.source = X_AVATAR_ASSET_ID::kSourceAward;
    // No draws or textures and an odd count of seams.
    BitWriter model;
    for (uint32_t i = 0; i < 12; ++i) {
      model.Write(0, 32);
    }
    model.Write(1, 32);
    model.Write(0, 32);
    model.Write(0, 32);
    AppendBlock(container, AvatarBlockType::kModel, MakeChunk(model.data()));

    SECTION("without a skeleton") { REQUIRE(get_item(build()) == nullptr); }
    SECTION("with one") {
      AppendBlock(container, AvatarBlockType::kSkeleton,
                  MakeChunk(MakeRotatedSkeleton()));
      const std::vector<uint8_t> result = build();
      const X_AVATAR_CARRYABLE* item = get_item(result);
      REQUIRE(item);
      REQUIRE(item->component.id.index == 1);
      REQUIRE(item->animation_ptr == 0);
      const auto* skeleton = reinterpret_cast<const X_AVATAR_SKELETON*>(
          &result[item->skeleton_ptr - kResult]);
      REQUIRE(skeleton->bone_count == 2);
      const auto* bones = reinterpret_cast<const X_AVATAR_BONE*>(
          &result[skeleton->bones_ptr - kResult]);
      // The root is scaled like the avatar's.
      const float scale =
          reinterpret_cast<const X_AVATAR_ASSETS*>(result.data())
              ->skeleton.bones[0]
              .scale[0];
      REQUIRE(scale > 1.0f);
      REQUIRE(bones[0].scale[0] == scale);
      REQUIRE(bones[0].position[0] == Approx(1.0f));
      REQUIRE(bones[0].local_position[0] == Approx(scale));
      REQUIRE(bones[1].scale[0] == 1.0f);
      const float sign = request.flip_z ? -1.0f : 1.0f;
      REQUIRE(bones[1].position[2] == Approx(2.0f * sign));
      REQUIRE(bones[0].rotation[0] == Approx(std::sqrt(0.5f) * sign));
      REQUIRE(bones[0].rotation[3] == Approx(std::sqrt(0.5f)));
      REQUIRE(bones[1].local_position[1] == Approx(2.0f));
    }
    SECTION("made for the other skeleton") {
      AppendBlock(container, AvatarBlockType::kSkeleton,
                  MakeChunk(MakeRotatedSkeleton()));
      request.skeleton_version = X_SKELETON_VERSION::Nxe;
      REQUIRE(get_item(build()) == nullptr);
    }
    SECTION("not asked for") {
      AppendBlock(container, AvatarBlockType::kSkeleton,
                  MakeChunk(MakeRotatedSkeleton()));
      request.slots = X_AVATAR_SLOT::AvatarSlotHat;
      REQUIRE(get_item(build()) == nullptr);
    }
    SECTION("also worn") {
      AppendBlock(container, AvatarBlockType::kSkeleton,
                  MakeChunk(MakeRotatedSkeleton()));
      request.slots = X_AVATAR_SLOT::AvatarSlotHat;
      request.manifest.worn[0].id.slots = kSlot | request.slots;
      const std::vector<uint8_t> result = build();
      const auto* assets =
          reinterpret_cast<const X_AVATAR_ASSETS*>(result.data());
      REQUIRE(assets->carryable_ptr == 0);
      REQUIRE(assets->model_count == 1);
    }
  }
  SECTION("without a model") {
    request.manifest.worn[0] = MakeComponent(kSlot, 1);
    request.manifest.worn[0].id.source = X_AVATAR_ASSET_ID::kSourceAward;
    AppendBlock(container, AvatarBlockType::kSkeleton,
                MakeChunk(MakeRotatedSkeleton()));
    REQUIRE(get_item(build()) == nullptr);
  }
}

TEST_CASE("Avatar vertices follow the skeleton version", "[avatar]") {
  const auto& from = GetAvatarSkeleton(X_SKELETON_VERSION::Natal);
  const auto& to = GetAvatarSkeleton(X_SKELETON_VERSION::Nxe);
  REQUIRE(from.size() == to.size());
  for (size_t i = 0; i < from.size(); ++i) {
    X_AVATAR_VERTEX vertex = {};
    std::ranges::copy(from[i].position, vertex.position);
    vertex.bone_weights[1] = 255;
    vertex.bones[1] = uint8_t(i);
    ConvertAvatarVertexToNxe(&vertex);
    for (size_t axis = 0; axis < 3; ++axis) {
      REQUIRE(vertex.position[axis] ==
              Approx(to[i].position[axis]).margin(0.0005));
    }
  }
}

TEST_CASE("Avatar clothes", "[avatar]") {
  using enum X_AVATAR_SLOT;
  X_AVATAR_METADATA manifest = {};
  REQUIRE(WearAvatarComponent(MakeComponent(AvatarSlotShirt, 1), &manifest));
  REQUIRE(WearAvatarComponent(MakeComponent(AvatarSlotTrousers, 2), &manifest));
  REQUIRE(WearAvatarComponent(MakeComponent(AvatarSlotHat, 3), &manifest));
  REQUIRE(WornIndices(manifest) == std::vector<uint32_t>{1, 2, 3});

  // A costume takes the place of both.
  REQUIRE(WearAvatarComponent(
      MakeComponent(AvatarSlotShirt | AvatarSlotTrousers, 4), &manifest));
  REQUIRE(WornIndices(manifest) == std::vector<uint32_t>{3, 4});

  // The trousers come back once only a shirt covers the avatar.
  REQUIRE(WearAvatarComponent(MakeComponent(AvatarSlotShirt, 5), &manifest));
  REQUIRE(WornIndices(manifest) == std::vector<uint32_t>{3, 5, 2});
}

TEST_CASE("Avatar asset of a title", "[avatar]") {
  const std::vector<uint8_t> container =
      MakeAsset(X_AVATAR_BODY_TYPE::Female, X_BINARY_ASSET_TYPE::Component,
                X_AVATAR_SLOT::AvatarSlotHat);
  const auto asset = AvatarAsset::Parse(container);
  REQUIRE(asset);
  X_AVATAR_METADATA manifest = {};
  manifest.body = MakeComponent(X_AVATAR_SLOT::AvatarSlotBody, 1);
  REQUIRE(GetAvatarBodyType(manifest) == X_AVATAR_BODY_TYPE::Female);
  const uint32_t color = 0xFF112233;
  const auto wear = [&](X_SKELETON_VERSION version) {
    return WearTitleAvatarAsset(*asset, 0x82001000, 0x1234, {&color, 1},
                                version, &manifest);
  };

  SECTION("fits") {
    REQUIRE(wear(X_SKELETON_VERSION::Natal));
    const X_AVATAR_COMPONENT& worn = manifest.worn[0];
    REQUIRE(worn.id.slots == X_AVATAR_SLOT::AvatarSlotHat);
    REQUIRE(worn.slots == X_AVATAR_SLOT::AvatarSlotHat);
    REQUIRE(worn.id.source == X_AVATAR_ASSET_ID::kSourceTitle);
    REQUIRE(worn.id.origin[0] == 0xC0001234);
    REQUIRE(worn.id.origin[1] == 0x82001000);
    REQUIRE(worn.colors[0] == color);
    REQUIRE(worn.colors[1] == 0xFF00FF00);
  }
  SECTION("other skeleton") {
    REQUIRE_FALSE(wear(X_SKELETON_VERSION::Nxe));
    REQUIRE(WornIndices(manifest).empty());
  }
  SECTION("other body") {
    manifest.body.id.index = 0;
    REQUIRE_FALSE(wear(X_SKELETON_VERSION::Natal));
  }
  SECTION("slots that can't be worn") {
    for (const uint32_t slots :
         {uint32_t(0), uint32_t(X_AVATAR_SLOT::AvatarSlotHead),
          uint32_t(X_AVATAR_SLOT::AvatarSlotBody |
                   X_AVATAR_SLOT::AvatarSlotHat)}) {
      const auto other = AvatarAsset::Parse(MakeAsset(
          X_AVATAR_BODY_TYPE::Female, X_BINARY_ASSET_TYPE::Component, slots));
      REQUIRE(other);
      REQUIRE_FALSE(WearTitleAvatarAsset(*other, 0x82001000, 0x1234, {},
                                         X_SKELETON_VERSION::Natal, &manifest));
    }
  }
}

TEST_CASE("Avatar animation", "[avatar]") {
  BitWriter bone_tracks;
  bone_tracks.Write(0, 32);
  bone_tracks.Write(2, 32);
  for (uint32_t track = 0; track < 2; ++track) {
    for (uint32_t i = 0; i < 3; ++i) {
      bone_tracks.WriteLattice(0.5f, {1.0f, 2.0f, 3.0f + float(track)}, i + 1);
    }
  }
  const std::vector<uint8_t> no_tracks(8);
  BitWriter pairs;
  for (const uint32_t value : {0, 2, 10, 11, 20, 21}) {
    pairs.Write(value, 32);
  }
  std::vector<uint8_t> data = bone_tracks.data();
  const uint32_t bone_tracks_end = uint32_t(data.size());
  data.insert(data.end(), no_tracks.begin(), no_tracks.end());
  const uint32_t second_tracks_end = uint32_t(data.size());
  data.insert(data.end(), no_tracks.begin(), no_tracks.end());
  const uint32_t third_tracks_end = uint32_t(data.size());
  data.insert(data.end(), pairs.data().begin(), pairs.data().end());

  BitWriter header;
  header.Write(100, 32);
  header.WriteFloat(20.0f);
  for (const uint32_t count : {2, 0, 0, 2}) {
    header.Write(count, 32);
  }
  header.Write(bone_tracks_end, 32);
  header.Write(third_tracks_end, 32);
  header.Write(second_tracks_end, 32);
  header.Write(uint32_t(data.size()), 32);
  std::vector<uint8_t> block = header.data();
  block.insert(block.end(), data.begin(), data.end());

  const auto animation = std::make_unique<X_AVATAR_ANIMATION>();
  std::vector<uint8_t> buffer(data.size());
  const bool flip_z = GENERATE(false, true);
  REQUIRE(ReadAvatarAnimation(block, flip_z, buffer, animation.get()));
  REQUIRE(buffer == data);
  REQUIRE(animation->frame_count == 100);
  REQUIRE(animation->frames_per_second == 20.0f);
  REQUIRE(animation->data_size == data.size());
  REQUIRE(animation->bone_tracks.count == 2);
  REQUIRE(animation->bone_tracks.frame_bits == 2 * 3 * (1 + 2 + 3));
  const float sign = flip_z ? -1.0f : 1.0f;
  // Stored from the last track to the first.
  const X_AVATAR_LATTICE* track = animation->bone_tracks.tracks[1];
  REQUIRE(track[0].origin[0] == 1.0f);
  REQUIRE(track[0].origin[2] == 3.0f * sign);
  REQUIRE(track[0].step[0] == 1.0f);
  REQUIRE(track[1].origin[0] == 1.0f * sign);
  REQUIRE(track[1].step[0] == 1.0f * sign);
  REQUIRE(track[1].origin[2] == 3.0f);
  REQUIRE(track[2].origin[2] == 3.0f);
  REQUIRE(track[2].bits[0] == 3);
  REQUIRE(animation->bone_tracks.tracks[0][2].origin[2] == 4.0f);
  REQUIRE(animation->pair_count == 2);
  REQUIRE(animation->pair_total == 32);
  REQUIRE(animation->pairs[1][0] == 11);
  REQUIRE(animation->pairs[1][1] == 10);

  buffer.pop_back();
  REQUIRE_FALSE(ReadAvatarAnimation(block, flip_z, buffer, animation.get()));
  block.pop_back();
  buffer.resize(data.size());
  REQUIRE_FALSE(ReadAvatarAnimation(block, flip_z, buffer, animation.get()));
}

}  // namespace
