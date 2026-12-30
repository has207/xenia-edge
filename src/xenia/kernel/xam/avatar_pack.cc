/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/avatar_pack.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <utility>

#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/memory.h"
#include "xenia/cpu/lzx.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/vfs/devices/xcontent_container_device.h"

namespace xe {
namespace kernel {
namespace xam {

uint32_t AvatarBitReader::Read(uint32_t width) {
  uint64_t value = 0;
  const size_t byte = position_ / 8;
  if (byte < data_.size()) {
    std::memcpy(&value, &data_[byte],
                std::min(sizeof(value), data_.size() - byte));
  }
  value >>= position_ % 8;
  position_ += width;
  return uint32_t(value & ((uint64_t(1) << width) - 1));
}

float AvatarBitReader::ReadFloat() { return std::bit_cast<float>(Read(32)); }

std::span<const uint8_t> AvatarBitReader::rest() const {
  return data_.subspan(std::min(position_ / 8, data_.size()));
}

AvatarLattice AvatarLattice::Read(AvatarBitReader& reader) {
  AvatarLattice lattice;
  lattice.scale = reader.ReadFloat();
  for (float& value : lattice.origin) {
    value = reader.ReadFloat();
  }
  for (uint32_t& value : lattice.bits) {
    value = std::min(reader.Read(6), uint32_t(32));
  }
  return lattice;
}

std::array<float, 3> AvatarLattice::ReadVector(AvatarBitReader& reader) const {
  std::array<uint32_t, 3> index;
  std::array<float, 3> step;
  std::array<float, 3> vector;
  for (size_t i = 0; i < 3; ++i) {
    index[i] = reader.Read(bits[i]);
    step[i] = scale * kSteps[i];
    vector[i] = float(index[i]) * step[i] + origin[i];
  }
  // Odd layers fill the gaps of the ones around them.
  if (index[1] & 1) {
    vector[2] += step[2] * (1.0f / 3.0f);
  }
  if ((index[1] ^ index[2]) & 1) {
    vector[0] += step[0] * 0.5f;
  }
  return vector;
}

std::vector<AvatarBlock> ParseAvatarContainer(
    std::span<const uint8_t> container) {
  constexpr size_t kHeaderSize = 26;
  constexpr size_t kAlignedHeaderSize = 30;
  if (container.size() < kAlignedHeaderSize ||
      std::memcmp(container.data(), "STRB", 4)) {
    return {};
  }
  const bool is_aligned = container[4] != 0;
  const bool is_little_endian = container[5] != 0;
  const size_t type_size = container[22];
  const size_t length_size = container[23];
  const size_t alignment = is_aligned ? std::max(container[26], uint8_t(1)) : 1;
  if (!type_size || type_size > 4 || !length_size || length_size > 4) {
    return {};
  }
  const auto read = [&](size_t offset, size_t size) {
    uint32_t value = 0;
    for (size_t i = 0; i < size; ++i) {
      const size_t byte = is_little_endian ? size - 1 - i : i;
      value = value << 8 | container[offset + byte];
    }
    return value;
  };
  std::vector<AvatarBlock> blocks;
  const size_t block_header_size =
      xe::round_up(type_size + 2 * length_size, alignment);
  size_t offset =
      xe::round_up(is_aligned ? kAlignedHeaderSize : kHeaderSize, alignment);
  while (offset + block_header_size <= container.size()) {
    const uint32_t type = read(offset, type_size);
    const size_t length = read(offset + type_size, length_size);
    offset += block_header_size;
    if (length > container.size() - offset) {
      break;
    }
    blocks.push_back(
        {AvatarBlockType(type), container.subspan(offset, length)});
    offset += xe::round_up(length, alignment, false);
  }
  return blocks;
}

// Models, textures and skeletons are LZX chunks with a header of the compressed
// size, the output offset and the output size.
static std::vector<uint8_t> DecompressBlock(std::span<const uint8_t> data) {
  constexpr size_t kChunkHeaderSize = 12;
  constexpr uint32_t kWindowSize = 0x8000;
  constexpr uint32_t kMaxSize = 32 * 1024 * 1024;
  std::vector<uint8_t> output;
  while (data.size() >= kChunkHeaderSize) {
    const uint32_t compressed_size = xe::load<uint32_t>(&data[0]);
    const uint32_t output_offset = xe::load<uint32_t>(&data[4]);
    const uint32_t output_size = xe::load<uint32_t>(&data[8]);
    data = data.subspan(kChunkHeaderSize);
    if (compressed_size > data.size() || !output_size ||
        output_size > kMaxSize || output_offset > kMaxSize) {
      return {};
    }
    output.resize(std::max(output.size(), size_t(output_offset) + output_size));
    if (lzx_decompress(data.data(), compressed_size, &output[output_offset],
                       output_size, kWindowSize, nullptr, 0)) {
      return {};
    }
    data = data.subspan(compressed_size);
  }
  return output;
}

std::optional<AvatarAsset> AvatarAsset::Parse(
    std::span<const uint8_t> container) {
  AvatarAsset asset;
  asset.container = container;
  for (const AvatarBlock& block : ParseAvatarContainer(container)) {
    if (block.type == AvatarBlockType::kMetadataV2 &&
        block.data.size() >= sizeof(X_ASSET_METADATA)) {
      std::memcpy(&asset.metadata, block.data.data(), sizeof(X_ASSET_METADATA));
      return asset;
    }
    // The first version has the same fields between the two version numbers.
    constexpr size_t kV1Offset = offsetof(X_ASSET_METADATA, gender);
    constexpr size_t kV1Size =
        offsetof(X_ASSET_METADATA, skeleton_version) - kV1Offset;
    if (block.type == AvatarBlockType::kMetadataV1 &&
        block.data.size() >= kV1Size) {
      asset.metadata.metadata_version = 1;
      asset.metadata.skeleton_version = X_SKELETON_VERSION::Nxe;
      std::memcpy(reinterpret_cast<uint8_t*>(&asset.metadata) + kV1Offset,
                  block.data.data(), kV1Size);
      return asset;
    }
  }
  return std::nullopt;
}

std::vector<std::vector<uint8_t>> AvatarAsset::ReadBlocks(
    AvatarBlockType type) const {
  std::vector<std::vector<uint8_t>> blocks;
  for (const auto& source : {container, linked_container}) {
    for (const AvatarBlock& block : ParseAvatarContainer(source)) {
      if (block.type != type) {
        continue;
      }
      if (type == AvatarBlockType::kModel ||
          type == AvatarBlockType::kTexture ||
          type == AvatarBlockType::kSkeleton) {
        blocks.push_back(DecompressBlock(block.data));
      } else {
        blocks.emplace_back(block.data.begin(), block.data.end());
      }
    }
  }
  return blocks;
}

// Followed by the offsets of the names by language, then the offset and size of
// the container.
struct AvatarPack::Record {
  static constexpr uint8_t kListed = 1 << 0;
  static constexpr uint8_t kHidden = 1 << 1;

  be<uint32_t> slots;        // 0x0 sz:0x4
  uint8_t gender;            // 0x4 sz:0x1
  uint8_t style;             // 0x5 sz:0x1
  uint8_t flags;             // 0x6 sz:0x1
  uint8_t colors[0x91];      // 0x7 sz:0x91 the number of sets, then the sets
  be<uint32_t> subcategory;  // 0x98 sz:0x4
  X_AVATAR_ASSET_ID linked;  // 0x9C sz:0x10
  uint8_t unkAC[0x10];       // 0xAC sz:0x10
};

const AvatarPack::Record& AvatarPack::GetRecord(size_t index) const {
  static_assert_size(Record, 0xBC);
  return *reinterpret_cast<const Record*>(
      &toc_[header_size_ + index * record_size_]);
}

std::unique_ptr<AvatarPack> AvatarPack::Load(std::vector<uint8_t> toc) {
  // The first bytes of the GUID the table starts with.
  constexpr uint32_t kMagic = 0x580A07D6;
  constexpr uint32_t kLegacyMagic = 0x8A762DF4;
  if (toc.size() < 0x30) {
    return nullptr;
  }
  const uint32_t magic = xe::load_and_swap<uint32_t>(&toc[0]);
  if (magic != kMagic && magic != kLegacyMagic) {
    return nullptr;
  }

  auto pack = std::make_unique<AvatarPack>();
  // The legacy records have names in fewer languages.
  pack->header_size_ = magic == kMagic ? 0x30 : 0x28;
  pack->record_size_ = magic == kMagic ? 0x10C : 0xF8;
  pack->toc_ = std::move(toc);
  const std::span<const uint8_t> data = pack->toc_;
  // IDs of the pack's assets have the top two bits set.
  pack->pack_id_ = {xe::load_and_swap<uint32_t>(&data[0x10]) | 0xC0000000,
                    xe::load_and_swap<uint32_t>(&data[0x14])};
  const uint32_t count = xe::load_and_swap<uint32_t>(&data[0x1C]);
  if (count <= kHead ||
      count > (data.size() - pack->header_size_) / pack->record_size_) {
    return nullptr;
  }
  for (uint32_t i = 0; i < count; ++i) {
    const Record& record = pack->GetRecord(i);
    const auto [offset, size] = pack->GetContainerRange(i);
    std::optional<AvatarAsset> asset;
    if (size && offset <= data.size() && size <= data.size() - offset) {
      asset = AvatarAsset::Parse(data.subspan(offset, size));
    }
    if (asset) {
      asset->slots = record.slots;
      asset->style = record.style;
      asset->listed = (record.flags & (Record::kListed | Record::kHidden)) ==
                      Record::kListed;
      const uint8_t* color = &record.colors[1];
      for (uint32_t set = 0; set < uint32_t(record.colors[0]) >> 4; ++set) {
        std::array<uint32_t, 3>& colors = asset->color_sets.emplace_back();
        for (uint32_t& argb : colors) {
          argb = 0xFF000000 | color[0] << 16 | color[1] << 8 | color[2];
          color += 3;
        }
      }
    }
    pack->assets_.push_back(asset.value_or(AvatarAsset()));
  }
  for (uint32_t i = 0; i < count; ++i) {
    const X_AVATAR_ASSET_ID& linked = pack->GetRecord(i).linked;
    if (!pack->assets_[i].container.empty() && linked.slots &&
        linked.index < count) {
      pack->assets_[i].linked_container = pack->assets_[linked.index].container;
    }
  }
  return pack;
}

const AvatarAsset* AvatarPack::Find(const X_AVATAR_ASSET_ID& id) const {
  if (id.origin[0] != pack_id_[0] || id.origin[1] != pack_id_[1] ||
      id.index >= assets_.size()) {
    return nullptr;
  }
  const AvatarAsset& asset = assets_[id.index];
  return !asset.container.empty() && asset.slots == id.slots ? &asset : nullptr;
}

X_AVATAR_ASSET_ID AvatarPack::GetId(size_t index) const {
  const Record& record = GetRecord(index);
  X_AVATAR_ASSET_ID id = {};
  id.slots = record.slots;
  id.index = uint16_t(index);
  id.gender = record.gender;
  id.origin[0] = pack_id_[0];
  id.origin[1] = pack_id_[1];
  return id;
}

std::array<uint32_t, 2> AvatarPack::GetContainerRange(size_t index) const {
  const uint8_t* record_end =
      &toc_[header_size_ + index * record_size_] + record_size_;
  return {xe::load_and_swap<uint32_t>(record_end - 8),
          xe::load_and_swap<uint32_t>(record_end - 4)};
}

std::vector<X_AVATAR_ASSET_INFO> AvatarPack::List(
    const AvatarAssetFilter& filter, XLanguage language) const {
  std::vector<X_AVATAR_ASSET_INFO> list;
  for (size_t i = 0; i < assets_.size(); ++i) {
    const Record& record = GetRecord(i);
    if (record.flags & Record::kHidden ||
        (!(record.flags & Record::kListed) &&
         !(filter.flags & AvatarAssetFilter::kUnlisted))) {
      continue;
    }
    if (filter.flags & AvatarAssetFilter::kSameSlots
            ? record.slots != filter.slots
            : !(record.slots & filter.slots)) {
      continue;
    }
    const uint8_t gender = filter.flags & AvatarAssetFilter::kByStyle
                               ? record.style
                               : record.gender;
    if (filter.flags & AvatarAssetFilter::kSameGender
            ? gender != filter.gender
            : !(gender & filter.gender)) {
      continue;
    }

    X_AVATAR_ASSET_INFO& info = list.emplace_back();
    info.id = GetId(i);
    info.slots = record.slots;
    info.gender = record.gender;
    info.style = record.style;
    info.flags = record.flags;
    std::ranges::copy(record.colors, info.colors);
    info.subcategory = record.subcategory;
    info.linked = record.linked;
    std::ranges::copy(record.unkAC, info.unkD4);
    const auto [offset, size] = GetContainerRange(i);
    info.container_offset = offset;
    info.container_size = size;
    info.skeleton_versions =
        uint8_t(1u << ((xe::load_and_swap<uint32_t>(&toc_[0x20]) - 1) & 31));
    if (filter.flags & AvatarAssetFilter::kWithNames) {
      ReadName(i, language, &info);
    }
  }
  return list;
}

void AvatarPack::ReadName(size_t index, XLanguage language,
                          X_AVATAR_ASSET_INFO* info) const {
  constexpr size_t kContainerRangeSize = 8;
  const std::span<const uint8_t> offsets =
      std::span(toc_)
          .subspan(header_size_ + index * record_size_, record_size_)
          .subspan(sizeof(Record));
  const size_t language_count =
      (offsets.size() - kContainerRangeSize) / sizeof(uint32_t);
  for (const XLanguage choice : {language, XLanguage::kEnglish}) {
    if (size_t(choice) >= language_count) {
      continue;
    }
    size_t offset = xe::load_and_swap<uint32_t>(
        &offsets[size_t(choice) * sizeof(uint32_t)]);
    if (!offset) {
      continue;
    }
    // The last character stays a terminator.
    for (size_t i = 0; i < X_AVATAR_ASSET_INFO::kNameLength - 1; ++i) {
      if (offset + sizeof(char16_t) > toc_.size()) {
        break;
      }
      const auto character =
          char16_t(xe::load_and_swap<uint16_t>(&toc_[offset]));
      if (!character) {
        break;
      }
      info->name[i] = character;
      offset += sizeof(char16_t);
    }
    return;
  }
}

const AvatarPacks* AvatarPacks::Get() {
  static std::mutex mutex;
  static std::unique_ptr<AvatarPacks> packs;
  std::lock_guard<std::mutex> lock(mutex);
  if (packs) {
    return packs.get();
  }
  const std::filesystem::path path =
      kernel_state()->emulator()->system_files_path() / "sysext" / "Content" /
      "0000000000000000" / "FFFE07DF" / "00008000" / "FFFE07DF00000002";
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    return nullptr;
  }
  const auto device =
      vfs::XContentContainerDevice::CreateContentDevice("", path);
  if (!device || !device->Initialize()) {
    XELOGE("The avatar asset packs of the system files can't be opened");
    return nullptr;
  }
  AvatarPacks loaded;
  loaded.main = AvatarPack::Load(device->ReadFile("AvatarAssetPack.toc"));
  loaded.legacy =
      AvatarPack::Load(device->ReadFile("AvatarAssetPackLegacyV1.toc"));
  if (!loaded.main || !loaded.legacy) {
    XELOGE("The avatar asset packs of the system files can't be read");
    return nullptr;
  }
  packs = std::make_unique<AvatarPacks>(std::move(loaded));
  return packs.get();
}

const AvatarAsset* AvatarPacks::Find(
    const X_AVATAR_ASSET_ID& id, X_SKELETON_VERSION skeleton_version) const {
  if (skeleton_version == X_SKELETON_VERSION::Nxe) {
    if (const AvatarAsset* asset = legacy->Find(id)) {
      return asset;
    }
  }
  return main->Find(id);
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
