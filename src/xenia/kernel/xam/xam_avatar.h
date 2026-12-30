/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XAM_AVATAR_H_
#define XENIA_KERNEL_XAM_XAM_AVATAR_H_

#include "xenia/base/byte_order.h"
#include "xenia/kernel/util/xfiletime.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xam {

enum X_AVATAR_SLOT : uint32_t {
  AvatarSlotHead = 0x1,
  AvatarSlotBody = 0x2,
  AvatarSlotHair = 0x4,
  AvatarSlotShirt = 0x8,
  AvatarSlotTrousers = 0x10,
  AvatarSlotShoes = 0x20,
  AvatarSlotHat = 0x40,
  AvatarSlotGloves = 0x80,
  AvatarSlotGlasses = 0x100,
  AvatarSlotWristwear = 0x200,
  AvatarSlotEarrings = 0x400,
  AvatarSlotRing = 0x800,
  AvatarSlotCarryable = 0x1000,
  AvatarSlotEyes = 0x2000,
  AvatarSlotEyebrows = 0x4000,
  AvatarSlotMouth = 0x8000,
  AvatarSlotFacialHair = 0x10000,
  AvatarSlotFacePaint = 0x20000,
  AvatarSlotEyeShadow = 0x40000,
  AvatarSlotNose = 0x80000,
  AvatarSlotChin = 0x100000,
  AvatarSlotEars = 0x200000,
};

struct X_AVATAR_ASSET_ID {
  // Where the asset is, in the low nibble of source.
  static constexpr uint8_t kSourcePack = 0;
  static constexpr uint8_t kSourceAward = 1;
  static constexpr uint8_t kSourceMarketplace = 2;
  static constexpr uint8_t kSourceTitle = 0xF;

  be<uint32_t> slots;  // 0x0 sz:0x4
  be<uint16_t> index;  // 0x4 sz:0x2
  uint8_t source;      // 0x6 sz:0x1
  uint8_t gender;      // 0x7 sz:0x1
  // The ID of the asset's pack. For awards and what the marketplace has, the
  // second is the ID of a title. In the title's memory, 0xC0 with the asset's
  // size in the low 24 bits, then its address.
  be<uint32_t> origin[2];  // 0x8 sz:0x8
};
static_assert_size(X_AVATAR_ASSET_ID, 0x10);

// An asset as titles list them.
struct X_AVATAR_ASSET_INFO {
  static constexpr size_t kNameLength = 64;
  static constexpr size_t kDescriptionLength = 100;

  static constexpr uint32_t kListed = 1 << 0;
  static constexpr uint32_t kColorizable = 1 << 3;
  static constexpr uint32_t kAward = 1 << 8;
  static constexpr uint32_t kEarned = 1 << 9;
  static constexpr uint32_t kInstalled = 1 << 10;
  static constexpr uint32_t kSecret = 1 << 11;

  X_AVATAR_ASSET_ID id;            // 0x0 sz:0x10
  be<uint32_t> slots;              // 0x10 sz:0x4
  uint8_t gender;                  // 0x14 sz:0x1
  uint8_t style;                   // 0x15 sz:0x1 the body it is styled for
  be<uint32_t> flags;              // 0x18 sz:0x4
  uint8_t colors[0x91];            // 0x1C sz:0x91
  uint8_t unkAD[0x13];             // 0xAD sz:0x13
  be<uint32_t> subcategory;        // 0xC0 sz:0x4
  X_AVATAR_ASSET_ID linked;        // 0xC4 sz:0x10
  uint8_t unkD4[0x10];             // 0xD4 sz:0x10
  be<char16_t> name[kNameLength];  // 0xE4 sz:0x80
  be<uint32_t> container_offset;   // 0x164 sz:0x4
  be<uint32_t> container_size;     // 0x168 sz:0x4
  // The next four are only for awards.
  be<char16_t> description[kDescriptionLength];  // 0x16C sz:0xC8
  be<uint32_t> title_id;                         // 0x234 sz:0x4
  be<char16_t> title_name[kNameLength];          // 0x238 sz:0x80
  X_FILETIME unlock_time;                        // 0x2B8 sz:0x8
  uint8_t skeleton_versions;  // 0x2C0 sz:0x1 one bit for each
};
static_assert_size(X_AVATAR_ASSET_INFO, 0x2C4);

struct X_AVATAR_AWARD_DETAILS {
  static constexpr size_t kStringBufferSize = 464;

  be<uint32_t> index;            // 0x0 sz:0x4
  X_AVATAR_ASSET_ID asset_id;    // 0x4 sz:0x10
  be<uint32_t> name_ptr;         // 0x14 sz:0x4
  be<uint32_t> description_ptr;  // 0x18 sz:0x4
  be<uint32_t> unearned_ptr;     // 0x1C sz:0x4
  be<uint32_t> image_id;         // 0x20 sz:0x4
  X_FILETIME unlock_time;        // 0x24 sz:0x8
  be<uint32_t> flags;            // 0x2C sz:0x4
  be<uint32_t> subcategory;      // 0x30 sz:0x4
};
static_assert_size(X_AVATAR_AWARD_DETAILS, 0x34);

struct X_AVATAR_FACE_TEXTURE {
  X_AVATAR_ASSET_ID id;  // 0x0 sz:0x10
  be<float> unk10;       // 0x10 sz:0x4 always 1
  be<uint32_t> unk14[3];
};
static_assert_size(X_AVATAR_FACE_TEXTURE, 0x20);

struct X_AVATAR_COMPONENT {
  X_AVATAR_ASSET_ID id;    // 0x0 sz:0x10
  be<uint16_t> slots;      // 0x10 sz:0x2 the low half of the ID's
  be<uint16_t> unk12;      // 0x12 sz:0x2
  be<uint32_t> colors[3];  // 0x14 sz:0xC ARGB, 0 for the asset's own
};
static_assert_size(X_AVATAR_COMPONENT, 0x20);

// Skin, hair, lips, eyes, eyebrows, eye shadow, facial hair and the two of the
// face paint.
constexpr size_t kAvatarColorCount = 9;
constexpr size_t kAvatarColorSkin = 0;
constexpr size_t kAvatarColorHair = 1;

struct X_AVATAR_METADATA {
  be<uint32_t> unk0;
  be<float> weight;                        // 0x4 sz:0x4 -1 to 1
  be<float> height;                        // 0x8 sz:0x4 -1 to 1
  X_AVATAR_ASSET_ID face_shapes[3];        // 0xC sz:0x30 chin, nose, ears
  X_AVATAR_FACE_TEXTURE face_textures[6];  // 0x3C sz:0xC0
  be<uint32_t> colors[kAvatarColorCount];  // 0xFC sz:0x24 ARGB
  X_AVATAR_COMPONENT body;                 // 0x120 sz:0x20
  X_AVATAR_COMPONENT head;                 // 0x140 sz:0x20
  X_AVATAR_COMPONENT worn[13];             // 0x160 sz:0x1A0
  // The last shoes, trousers, shirt and hair put on, which come back once
  // nothing covers them.
  X_AVATAR_COMPONENT covered[4];  // 0x300 sz:0x80
  uint8_t unk380[0x68];
};
static_assert_size(X_AVATAR_METADATA, 0x3E8);

// https://github.com/hetelek/Velocity/blob/master/XboxInternals/AvatarAsset/AvatarAssetDefinintions.h
enum X_AVATAR_BODY_TYPE : uint8_t { Unknown, Male, Female, All };

// v2 assets its int32_t
enum X_BINARY_ASSET_TYPE : uint32_t {
  Component = 1,
  Texture = 2,
  ShapeOverride = 3,
  Animation = 4,
  ShapeOverridePost = 5,
};

enum X_ASSET_SUBCATEGORY : int32_t {
  // costume 0x64 - 0x6A
  CostumeShortDress = 0x64,
  CostumeLongDress = 0x65,
  CostumeFormalSuit = 0x67,
  CostumeCasualSuit = 0x68,
  CostumeCostume = 0x69,
  // shirt 0xC8 - 0xD2
  ShirtSportsTee = 0xC8,
  ShirtTee = 0xC9,
  ShirtVest = 0xCA,
  ShirtPolo = 0xCB,
  ShirtLongSleeveTee = 0xCC,
  ShirtShortSleeveShirt = 0xCD,
  ShirtLongSleeveShirt = 0xCE,
  ShirtSweater = 0xCF,
  ShirtHoodie = 0xD0,
  ShirtJacket = 0xD1,
  ShirtCoat = 0xD2,
  // pants 0x12C - 0x135
  PantsHotpants = 0x12C,
  PantsShorts = 0x12D,
  PantsLongShorts = 0x12E,
  PantsLeggings = 0x12F,
  PantsPants = 0x130,
  PantsCargo = 0x131,
  PantsJeans = 0x132,
  PantsShortSkirt = 0x133,
  PantsKilt = 0x134,
  PantsLongSkirt = 0x135,
  // shoes 0x190 - 0x197
  ShoesSandals = 0x190,
  ShoesHeels = 0x191,
  ShoesPumps = 0x192,
  ShoesFormal = 0x193,
  ShoesTrainers = 0x194,
  ShoesShortBoots = 0x195,
  ShoesHighBoots = 0x196,
  ShoesCostume = 0x197,
  // hat 0x1F4 - 0x1FD
  HatBeanie = 0x1F4,
  HatFlatCap = 0x1f5,
  HatBaseballCap = 0x1f6,
  HatPeakCap = 0x1f7,
  HatBrimmed = 0x1f8,
  HatFez = 0x1f9,
  HatHeadwrap = 0x1fa,
  HatCostume = 0x1fb,
  HatBearskin = 0x1fc,
  HatHelmet = 0x1fd,
  // gloves 0x258 - 0x259
  GlovesFingerless = 0x258,
  GlovesFullFingered = 0x259,
  // glasses 0x2BC - 0x2BE
  GlassesGlasses = 0x2BC,
  GlassesSunglasses = 0x2BD,
  GlassesCostume = 0x2BE,
  // wrist 0x320 - 0x323
  WristwearBracelet = 0x320,
  WristwearWatch = 0x321,
  WristwearBands = 0x322,
  WristwearSweatbands = 0x323,
  // earrings 0x384 - 0x38B
  EarringsSingleStud = 0x384,
  EarringsStuds = 0x385,
  EarringsSingleDangler = 0x386,
  EarringsDanglers = 0x387,
  EarringsSingleSmallHoop = 0x388,
  EarringsSmallHoops = 0x389,
  EarringsSingleLargeHoop = 0x38a,
  EarringsLargehoops = 0x38b,
  // ring 0x3E8 - 0x3EA
  RingRight = 0x3e8,
  RingLeft = 0x3e9,
  // carryable 0x44C - 0x44C
  Carryable = 0x44c,
};

enum X_SKELETON_VERSION : uint8_t {
  Nxe = 1,
  Natal,
  NxeAndNatal,
};

#pragma pack(push, 1)
struct X_ASSET_METADATA {
  uint8_t metadata_version;
  X_AVATAR_BODY_TYPE gender;
  X_BINARY_ASSET_TYPE type;
  uint32_t asset_type_details;
  X_ASSET_SUBCATEGORY category;
  X_SKELETON_VERSION skeleton_version;
};
static_assert_size(X_ASSET_METADATA, 15);
#pragma pack(pop)

struct X_RGB_COLOR {
  uint8_t blue;
  uint8_t green;
  uint8_t red;
  uint8_t alpha;
};
static_assert_size(X_RGB_COLOR, 4);

struct X_COLOR_GROUP {
  X_RGB_COLOR color;
  uint32_t unknown;
};
static_assert_size(X_COLOR_GROUP, 8);

struct X_COLOR_TABLE_ENTRY {
  X_COLOR_GROUP color[3];
};
static_assert_size(X_COLOR_TABLE_ENTRY, 24);

struct X_COLOR_TABLE {
  uint32_t count;
  uint32_t entries_ptr;  // X_COLOR_TABLE_ENTRY*
};
static_assert_size(X_COLOR_TABLE, 8);

// How a list of three component vectors is packed, on a hexagonal lattice.
struct X_AVATAR_LATTICE {
  be<float> scale;      // 0x0 sz:0x4
  be<float> step[3];    // 0x4 sz:0xC
  be<float> origin[3];  // 0x10 sz:0xC
  uint32_t unk1C[3];
  be<uint32_t> bits[3];  // 0x28 sz:0xC
};
static_assert_size(X_AVATAR_LATTICE, 0x34);

template <size_t kMaxTracks, size_t kLatticesPerTrack>
struct X_AVATAR_TRACKS {
  be<uint32_t> unk0;
  be<uint32_t> count;                                      // 0x4 sz:0x4
  be<uint32_t> frame_bits;                                 // 0x8 sz:0x4
  X_AVATAR_LATTICE tracks[kMaxTracks][kLatticesPerTrack];  // 0xC
};

struct X_AVATAR_ANIMATION {
  X_AVATAR_TRACKS<72, 3> bone_tracks;    // 0x0 sz:0x2BEC
  X_AVATAR_TRACKS<72, 3> second_tracks;  // 0x2BEC sz:0x2BEC
  X_AVATAR_TRACKS<3, 2> third_tracks;    // 0x57D8 sz:0x144
  be<uint32_t> unk591C;
  be<uint32_t> pair_count;       // 0x5920 sz:0x4
  be<uint32_t> pair_total;       // 0x5924 sz:0x4 the sum of their first values
  be<uint32_t> pairs[5][3];      // 0x5928 sz:0x3C
  be<uint32_t> frame_count;      // 0x5964 sz:0x4
  be<float> frames_per_second;   // 0x5968 sz:0x4
  be<uint32_t> track_counts[4];  // 0x596C sz:0x10
  // Where each list ends in the data.
  be<uint32_t> bone_tracks_end;    // 0x597C sz:0x4
  be<uint32_t> second_tracks_end;  // 0x5980 sz:0x4
  be<uint32_t> third_tracks_end;   // 0x5984 sz:0x4
  // The size of the title's buffer, then of the data in it.
  be<uint32_t> data_size;  // 0x5988 sz:0x4
  be<uint32_t> data_ptr;   // 0x598C sz:0x4
};
static_assert_size(X_AVATAR_ANIMATION, 0x5990);

constexpr size_t kAvatarMaxBones = 72;

struct X_AVATAR_BONE {
  be<uint32_t> parent;        // 0x0 sz:0x4 0xFF for none
  be<uint32_t> first_child;   // 0x4 sz:0x4 0xFF for none
  be<uint32_t> next_sibling;  // 0x8 sz:0x4 0xFF for none
  be<uint32_t> unkC;
  be<float> position[4];        // 0x10 sz:0x10
  be<float> rotation[4];        // 0x20 sz:0x10
  be<float> local_position[4];  // 0x30 sz:0x10
  be<float> local_rotation[4];  // 0x40 sz:0x10
  be<float> scale[4];           // 0x50 sz:0x10
};
static_assert_size(X_AVATAR_BONE, 0x60);

struct X_AVATAR_SKELETON {
  be<uint32_t> bone_count;  // 0x0 sz:0x4
  be<uint32_t> bones_ptr;   // 0x4 sz:0x4
  be<uint32_t> unk8[2];
  X_AVATAR_BONE bones[kAvatarMaxBones];  // 0x10 sz:0x1B00
};
static_assert_size(X_AVATAR_SKELETON, 0x1B10);

struct X_AVATAR_TEXTURE {
  be<uint32_t> format;  // 0x0 sz:0x4 D3DFORMAT
  be<uint32_t> width;   // 0x4 sz:0x4
  be<uint32_t> height;  // 0x8 sz:0x4
  be<uint32_t> size;    // 0xC sz:0x4
  be<uint32_t> unk10;
  be<uint32_t> slice_size;  // 0x14 sz:0x4
  be<uint32_t> unk18;
  be<uint32_t> level_count;  // 0x1C sz:0x4
  be<uint32_t> slice_count;  // 0x20 sz:0x4
  be<uint32_t> data_ptr;     // 0x24 sz:0x4
  be<uint32_t> unk28;
};
static_assert_size(X_AVATAR_TEXTURE, 0x2C);

struct X_AVATAR_SHADER_PARAMETER {
  static constexpr uint32_t kTypeTexture = 1;
  static constexpr uint32_t kTypeColor = 3;

  be<uint32_t> type;  // 0x0 sz:0x4
  be<uint32_t> id;    // 0x4 sz:0x4
  union {
    be<uint16_t> texture_index;  // 0x8 sz:0x2
    be<float> color[4];          // 0x8 sz:0x10
    be<uint32_t> data[4];
  };
};
static_assert_size(X_AVATAR_SHADER_PARAMETER, 0x18);

struct X_AVATAR_DRAW {
  be<uint32_t> pass;                         // 0x0 sz:0x4
  X_AVATAR_SHADER_PARAMETER parameters[20];  // 0x4 sz:0x1E0
  be<uint32_t> triangle_count;               // 0x1E4 sz:0x4
  be<uint32_t> vertex_count;                 // 0x1E8 sz:0x4
  be<uint32_t> uv_count;                     // 0x1EC sz:0x4
  be<uint32_t> vertex_stride;                // 0x1F0 sz:0x4
  be<uint32_t> index_size;                   // 0x1F4 sz:0x4
  be<uint32_t> vertices_ptr;                 // 0x1F8 sz:0x4
  be<uint32_t> indices_ptr;                  // 0x1FC sz:0x4
};
static_assert_size(X_AVATAR_DRAW, 0x200);

// Two half floats per set of texture coordinates follow.
struct X_AVATAR_VERTEX {
  be<float> position[3];    // 0x0 sz:0xC
  be<uint32_t> normal;      // 0xC sz:0x4 11:11:10
  uint8_t bone_weights[4];  // 0x10 sz:0x4
  uint8_t bones[4];         // 0x14 sz:0x4
  be<uint32_t> color;       // 0x18 sz:0x4
};
static_assert_size(X_AVATAR_VERTEX, 0x1C);

struct X_AVATAR_MODEL {
  be<uint32_t> unk0;
  be<uint32_t> gpu_size;       // 0x4 sz:0x4
  be<uint32_t> textures_size;  // 0x8 sz:0x4
  be<uint32_t> vertices_size;  // 0xC sz:0x4
  be<uint32_t> indices_size;   // 0x10 sz:0x4
  be<uint32_t> draw_count;     // 0x14 sz:0x4
  be<uint32_t> texture_count;  // 0x18 sz:0x4
  be<uint32_t> textures_ptr;   // 0x1C sz:0x4
  be<uint32_t> gpu_ptr;        // 0x20 sz:0x4
  be<uint32_t> vertices_ptr;   // 0x24 sz:0x4
  be<uint32_t> indices_ptr;    // 0x28 sz:0x4
  be<uint32_t> draws_ptr;      // 0x2C sz:0x4
  be<uint32_t> textures_ptr2;  // 0x30 sz:0x4
};
static_assert_size(X_AVATAR_MODEL, 0x34);

constexpr size_t kAvatarMaxModels = 13;

// The textures and draws of every model follow.
struct X_AVATAR_ASSETS {
  be<uint32_t> skeleton_ptr;    // 0x0 sz:0x4
  be<uint32_t> carryable_ptr;   // 0x4 sz:0x4
  be<uint32_t> model_count;     // 0x8 sz:0x4
  be<uint32_t> components_ptr;  // 0xC sz:0x4
  be<uint32_t> models_ptr;      // 0x10 sz:0x4
  be<uint32_t> unk14[3];
  X_AVATAR_SKELETON skeleton;                       // 0x20 sz:0x1B10
  X_AVATAR_COMPONENT components[kAvatarMaxModels];  // 0x1B30 sz:0x1A0
  X_AVATAR_MODEL models[kAvatarMaxModels];          // 0x1CD0 sz:0x2A4
};
static_assert_size(X_AVATAR_ASSETS, 0x1F74);

// What the avatar holds, right after X_AVATAR_ASSETS.
struct X_AVATAR_CARRYABLE {
  be<uint32_t> skeleton_ptr;        // 0x0 sz:0x4
  X_AVATAR_COMPONENT component;     // 0x4 sz:0x20
  X_AVATAR_MODEL model;             // 0x24 sz:0x34
  be<uint32_t> animation_ptr;       // 0x58 sz:0x4 0 for none
  X_AVATAR_SKELETON skeleton;       // 0x5C sz:0x1B10
  X_AVATAR_ANIMATION animation;     // 0x1B6C sz:0x5990
  uint8_t animation_data[0x28000];  // 0x74FC sz:0x28000
};
static_assert_size(X_AVATAR_CARRYABLE, 0x2F4FC);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_XAM_AVATAR_H_
