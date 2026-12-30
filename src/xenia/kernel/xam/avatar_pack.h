/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_AVATAR_PACK_H_
#define XENIA_KERNEL_XAM_AVATAR_PACK_H_

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "xenia/kernel/xam/xam_avatar.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xam {

// Reads consecutive fields packed least significant bit first. Past the end
// they read as zeros.
class AvatarBitReader {
 public:
  explicit AvatarBitReader(std::span<const uint8_t> data) : data_(data) {}

  // At most 32 bits.
  uint32_t Read(uint32_t width);
  float ReadFloat();
  void Skip(size_t bits) { position_ += bits; }
  // Moves on to the next whole byte.
  void Align() { position_ = (position_ + 7) & ~size_t(7); }

  // The data from the current byte on.
  std::span<const uint8_t> rest() const;
  bool overrun() const { return position_ > data_.size() * 8; }

 private:
  std::span<const uint8_t> data_;
  size_t position_ = 0;
};

// Three component vectors are packed as indices into a hexagonal close-packed
// lattice.
struct AvatarLattice {
  // The distance between points along each axis, before scaling.
  static constexpr std::array<float, 3> kSteps = {2.0f, 1.63299316f,
                                                  1.73205081f};

  static AvatarLattice Read(AvatarBitReader& reader);
  std::array<float, 3> ReadVector(AvatarBitReader& reader) const;
  uint32_t vector_bits() const { return bits[0] + bits[1] + bits[2]; }

  float scale = 0.0f;
  std::array<float, 3> origin = {};
  std::array<uint32_t, 3> bits = {};
};

enum class AvatarBlockType : uint32_t {
  kAnimation = 1,
  kTexture = 2,
  kModel = 3,
  kShapeOverrides = 4,
  kSkeleton = 5,
  kMetadataV1 = 6,
  kColorTable = 7,
  kMetadataV2 = 8,
};

struct AvatarBlock {
  AvatarBlockType type;
  std::span<const uint8_t> data;
};

// The blocks of an STRB container.
std::vector<AvatarBlock> ParseAvatarContainer(
    std::span<const uint8_t> container);

// An item of a pack, or one a title made. The containers aren't copied.
struct AvatarAsset {
  // Nothing when |container| isn't an avatar asset.
  static std::optional<AvatarAsset> Parse(std::span<const uint8_t> container);

  // The decompressed blocks of the type, those of the linked asset last.
  std::vector<std::vector<uint8_t>> ReadBlocks(AvatarBlockType type) const;

  X_ASSET_METADATA metadata = {};
  std::span<const uint8_t> container;
  // The container of the asset a pack says to use with this one, such as the
  // parts of the body a piece of clothing hides.
  std::span<const uint8_t> linked_container;

  // The rest is only set for a pack's assets.
  uint32_t slots = 0;
  // The body it is styled for, 0 for any.
  uint8_t style = 0;
  // Whether the avatar editor offers it.
  bool listed = false;
  std::vector<std::array<uint32_t, 3>> color_sets;
};

// Which assets of a pack to list.
struct AvatarAssetFilter {
  static constexpr uint32_t kWithNames = 1 << 0;
  // Also what the avatar editor doesn't offer.
  static constexpr uint32_t kUnlisted = 1 << 1;
  // Exactly the slots or the gender instead of any of them.
  static constexpr uint32_t kSameSlots = 1 << 2;
  static constexpr uint32_t kSameGender = 1 << 3;
  // Compare the gender with the style.
  static constexpr uint32_t kByStyle = 1 << 4;
  // Only the awards the user has earned.
  static constexpr uint32_t kEarnedAwards = 1 << 5;

  uint32_t slots;
  uint8_t gender;
  uint32_t flags;
};

// The table of contents of an asset pack, which has the assets in it.
class AvatarPack {
 public:
  // The assets every pack starts with.
  static constexpr size_t kMaleBody = 0;
  static constexpr size_t kFemaleBody = 1;
  static constexpr size_t kHead = 2;

  // Null when |toc| isn't one.
  static std::unique_ptr<AvatarPack> Load(std::vector<uint8_t> toc);

  // Without a container for what the pack leaves out.
  const std::vector<AvatarAsset>& assets() const { return assets_; }
  const AvatarAsset* Find(const X_AVATAR_ASSET_ID& id) const;
  X_AVATAR_ASSET_ID GetId(size_t index) const;
  // Assets without a name in |language| have their English one.
  std::vector<X_AVATAR_ASSET_INFO> List(const AvatarAssetFilter& filter,
                                        XLanguage language) const;

 private:
  struct Record;

  const Record& GetRecord(size_t index) const;
  // The offset and size.
  std::array<uint32_t, 2> GetContainerRange(size_t index) const;
  void ReadName(size_t index, XLanguage language,
                X_AVATAR_ASSET_INFO* info) const;

  std::vector<uint8_t> toc_;
  size_t header_size_ = 0;
  size_t record_size_ = 0;
  std::array<uint32_t, 2> pack_id_ = {};
  std::vector<AvatarAsset> assets_;
};

// The packs of the installed system files. The legacy one has the bodies, the
// head and the animations for the first version of the skeleton.
struct AvatarPacks {
  // Null when the system files aren't installed.
  static const AvatarPacks* Get();

  const AvatarAsset* Find(const X_AVATAR_ASSET_ID& id,
                          X_SKELETON_VERSION skeleton_version) const;

  std::unique_ptr<AvatarPack> main;
  std::unique_ptr<AvatarPack> legacy;
};

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_AVATAR_PACK_H_
