/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/avatar_assets.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iterator>
#include <optional>

#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/memory.h"
#include "xenia/gpu/texture_address.h"
#include "xenia/gpu/xenos.h"
#include "xenia/kernel/xam/avatar_animation.h"
#include "xenia/kernel/xam/avatar_manifest.h"
#include "xenia/kernel/xam/avatar_skeleton.h"

namespace xe {
namespace kernel {
namespace xam {

// Texture fetch constants address 4 KB pages.
constexpr uint32_t kGpuAlignment = 0x1000;

AvatarAssetsSize GetAvatarAssetsSize(uint32_t slots) {
  // By slot, from the head on.
  constexpr AvatarAssetsSize kSizes[] = {
      {0x800, 0x53800}, {0x400, 0x12C00}, {0x800, 0xE000}, {0x800, 0x14400},
      {0x800, 0xF000},  {0x800, 0xD400},  {0x800, 0xA400}, {0x800, 0x6800},
      {0x800, 0x8400},  {0x800, 0x5C00},  {0x800, 0x5800}, {0x800, 0x5C00},
      {0x800, 0x19000}};
  AvatarAssetsSize size;
  size.result = xe::round_up(uint32_t(sizeof(X_AVATAR_ASSETS)), 0x10u);
  if (slots & X_AVATAR_SLOT::AvatarSlotCarryable) {
    size.result += uint32_t(sizeof(X_AVATAR_CARRYABLE));
  }
  for (size_t i = 0; i < std::size(kSizes); ++i) {
    if (slots & (1u << i)) {
      size.result += kSizes[i].result;
      size.gpu += xe::round_up(kSizes[i].gpu, kGpuAlignment);
    }
  }
  return size;
}

namespace {

// What a title needs done to the vertices of an asset.
struct VertexChanges {
  bool to_nxe;
  bool flip_z;
};

struct Model {
  X_AVATAR_MODEL header = {};
  // The addresses in these are offsets into the GPU data.
  std::vector<X_AVATAR_TEXTURE> textures;
  std::vector<X_AVATAR_DRAW> draws;
  std::vector<uint8_t> gpu;

  std::span<uint8_t> vertices() {
    return std::span(gpu).subspan(header.vertices_ptr, header.vertices_size);
  }
  std::span<uint8_t> indices() {
    return std::span(gpu).subspan(header.indices_ptr, header.indices_size);
  }
};

// Vertices are packed as a position and what to add to the lowest normal, bone
// weights, bone indices and color.
struct VertexPacking {
  struct Field {
    uint32_t base;
    uint32_t bits;
  };

  static VertexPacking Read(AvatarBitReader& reader) {
    VertexPacking packing;
    packing.positions = AvatarLattice::Read(reader);
    for (Field& field : packing.fields) {
      field.base = reader.Read(32);
      field.bits = std::min(reader.Read(32), uint32_t(32));
    }
    return packing;
  }

  void ReadVertex(AvatarBitReader& reader, const VertexChanges& changes,
                  uint8_t* out) const {
    X_AVATAR_VERTEX vertex;
    std::ranges::copy(positions.ReadVector(reader), vertex.position);
    uint32_t values[4];
    for (size_t i = 0; i < 4; ++i) {
      values[i] = fields[i].base + reader.Read(fields[i].bits);
    }
    vertex.normal = values[0];
    xe::store_and_swap<uint32_t>(vertex.bone_weights, values[1]);
    xe::store_and_swap<uint32_t>(vertex.bones, values[2]);
    vertex.color = values[3];
    if (changes.to_nxe) {
      ConvertAvatarVertexToNxe(&vertex);
    }
    if (changes.flip_z) {
      vertex.position[2] = -vertex.position[2];
      // The normal's z is in the top 10 bits.
      vertex.normal = (0 - (values[0] >> 22)) << 22 | (values[0] & 0x3FFFFF);
    }
    std::memcpy(out, &vertex, sizeof(vertex));
  }

  AvatarLattice positions;
  Field fields[4];
};

}  // namespace

static uint32_t TextureBlockSize(uint32_t format) {
  switch (gpu::xenos::TextureFormat(format & 0x3F)) {
    case gpu::xenos::TextureFormat::k_DXT1:
      return 8;
    case gpu::xenos::TextureFormat::k_DXT2_3:
    case gpu::xenos::TextureFormat::k_DXT4_5:
      return 16;
    default:
      return 0;
  }
}

// Reads a texture with its tightly packed blocks into |gpu|, where |texture|
// has the offset and size it may take. A texture may have no blocks.
static bool ReadTexture(AvatarBitReader& reader, std::span<uint8_t> gpu,
                        X_AVATAR_TEXTURE* texture) {
  constexpr uint32_t kFormatTiled = 0x100;
  texture->format = reader.Read(32);
  texture->width = reader.Read(32);
  texture->height = reader.Read(32);
  reader.Skip(32);
  texture->slice_size = reader.Read(32);
  texture->slice_count = reader.Read(32);
  texture->level_count = 1;
  const bool is_empty = reader.Read(32) & 1;
  reader.Skip(32 + 8);

  const uint32_t block_size = TextureBlockSize(texture->format);
  if (reader.overrun() || !block_size || !texture->width || !texture->height ||
      texture->width > 4096 || texture->height > 4096 ||
      texture->data_ptr > gpu.size() ||
      texture->size > gpu.size() - texture->data_ptr ||
      uint64_t(texture->slice_size) * texture->slice_count > texture->size) {
    return false;
  }
  if (is_empty) {
    return true;
  }
  const uint32_t width = (texture->width + 3) / 4;
  const uint32_t height = (texture->height + 3) / 4;
  const uint32_t pitch = xe::round_up(
      width, gpu::texture_address::kStoragePitchHeightAlignmentBlocks);
  for (uint32_t slice = 0; slice < texture->slice_count; ++slice) {
    uint8_t* slice_data =
        gpu.data() + texture->data_ptr + slice * texture->slice_size;
    for (uint32_t y = 0; y < height; ++y) {
      for (uint32_t x = 0; x < width; ++x) {
        const std::span<const uint8_t> block = reader.rest();
        const uint32_t offset =
            texture->format & kFormatTiled
                ? gpu::texture_address::Tiled2D(x, y, pitch,
                                                xe::log2_floor(block_size))
                : (y * pitch + x) * block_size;
        if (block.size() < block_size ||
            offset + block_size > texture->slice_size) {
          return false;
        }
        std::memcpy(slice_data + offset, block.data(), block_size);
        reader.Skip(block_size * 8);
      }
    }
  }
  return true;
}

static bool ReadDraw(AvatarBitReader& reader, const VertexChanges& changes,
                     size_t* vertices_used, size_t* indices_used,
                     Model* model) {
  X_AVATAR_DRAW draw = {};
  draw.pass = reader.Read(32);
  reader.Skip(32);
  // In bits, as if it was a buffer of 32-bit values.
  const uint32_t vertex_count = reader.Read(32) / 32;
  draw.vertex_count = vertex_count;
  draw.uv_count = reader.Read(32) / 32;
  reader.Skip(4 * 32 + 8);

  size_t parameter_count = 0;
  while (true) {
    // The parameters end with the vertex count again.
    const uint32_t type = reader.Read(32);
    if (type == vertex_count) {
      break;
    }
    if (parameter_count == std::size(draw.parameters) ||
        (type != X_AVATAR_SHADER_PARAMETER::kTypeTexture &&
         type != X_AVATAR_SHADER_PARAMETER::kTypeColor)) {
      return false;
    }
    X_AVATAR_SHADER_PARAMETER& parameter = draw.parameters[parameter_count++];
    parameter.type = type;
    parameter.id = reader.Read(32);
    for (auto& value : parameter.data) {
      value = reader.Read(32);
    }
    if (type == X_AVATAR_SHADER_PARAMETER::kTypeTexture) {
      // Two 16-bit fields.
      parameter.data[0] = std::rotl(uint32_t(parameter.data[0]), 16);
    }
  }

  const VertexPacking packing = VertexPacking::Read(reader);
  const std::span<uint8_t> vertices = model->vertices().subspan(*vertices_used);
  const uint32_t uv_size = draw.uv_count * uint32_t(sizeof(uint32_t));
  if (reader.overrun() || uv_size > vertices.size()) {
    return false;
  }
  draw.vertex_stride = uint32_t(sizeof(X_AVATAR_VERTEX)) + uv_size;
  if (vertex_count > vertices.size() / draw.vertex_stride) {
    return false;
  }
  uint8_t* vertex = vertices.data();
  for (uint32_t i = 0; i < vertex_count; ++i) {
    packing.ReadVertex(reader, changes, vertex);
    vertex += sizeof(X_AVATAR_VERTEX);
    for (uint32_t uv = 0; uv < uv_size; uv += sizeof(uint16_t)) {
      xe::store_and_swap<uint16_t>(vertex + uv, uint16_t(reader.Read(16)));
    }
    vertex += uv_size;
  }
  reader.Align();

  const uint32_t index_count = reader.Read(32);
  reader.Skip(16);
  const uint32_t index_bits = reader.Read(16);
  const std::span<uint8_t> indices = model->indices().subspan(*indices_used);
  if (reader.overrun() || index_bits > 16 ||
      index_count > indices.size() / sizeof(uint16_t)) {
    return false;
  }
  for (uint32_t i = 0; i < index_count; ++i) {
    const uint32_t index = reader.Read(index_bits);
    if (index >= vertex_count) {
      return false;
    }
    xe::store_and_swap<uint16_t>(&indices[i * sizeof(uint16_t)],
                                 uint16_t(index));
  }
  reader.Align();

  draw.triangle_count = index_count / 3;
  draw.index_size = uint32_t(sizeof(uint16_t));
  draw.vertices_ptr = model->header.vertices_ptr + uint32_t(*vertices_used);
  draw.indices_ptr = model->header.indices_ptr + uint32_t(*indices_used);
  *vertices_used += vertex_count * draw.vertex_stride;
  *indices_used += index_count * sizeof(uint16_t);
  model->draws.push_back(draw);
  return !reader.overrun();
}

// Vertices split where draws or texture coordinates meet are kept together by
// giving the second of each pair the position and bones of the first.
static bool JoinSeams(AvatarBitReader& reader, Model* model) {
  const std::span<uint8_t> vertices = model->vertices();
  while (true) {
    const uint32_t count = reader.Read(32);
    const uint32_t base = reader.Read(32);
    const uint32_t bits = reader.Read(32);
    if (reader.overrun()) {
      return false;
    }
    // An odd count ends the list.
    if (count & 1) {
      return true;
    }
    if (bits > 32 || count > vertices.size()) {
      return false;
    }
    for (uint32_t i = 0; i < count; i += 2) {
      const size_t from = size_t(base) + reader.Read(bits);
      const size_t to = size_t(base) + reader.Read(bits);
      if (reader.overrun() ||
          std::max(from, to) + sizeof(X_AVATAR_VERTEX) > vertices.size()) {
        return false;
      }
      auto* source = reinterpret_cast<X_AVATAR_VERTEX*>(&vertices[from]);
      auto* target = reinterpret_cast<X_AVATAR_VERTEX*>(&vertices[to]);
      std::ranges::copy(source->position, target->position);
      std::ranges::copy(source->bone_weights, target->bone_weights);
      std::ranges::copy(source->bones, target->bones);
    }
    reader.Align();
  }
}

static std::optional<Model> ReadModel(std::span<const uint8_t> data,
                                      const VertexChanges& changes) {
  constexpr uint32_t kMaxGpuSize = 16 * 1024 * 1024;
  AvatarBitReader reader(data);
  Model model;
  X_AVATAR_MODEL& header = model.header;
  header.unk0 = reader.Read(32);
  header.gpu_size = reader.Read(32);
  header.textures_size = reader.Read(32);
  header.vertices_size = reader.Read(32);
  header.indices_size = reader.Read(32);
  header.draw_count = reader.Read(32);
  header.texture_count = reader.Read(32);
  header.vertices_ptr = reader.Read(32);
  header.indices_ptr = reader.Read(32);
  reader.Skip(3 * 32);
  if (reader.overrun() || header.gpu_size > kMaxGpuSize ||
      uint64_t(header.vertices_ptr) + header.vertices_size > header.gpu_size ||
      uint64_t(header.indices_ptr) + header.indices_size > header.gpu_size) {
    return std::nullopt;
  }
  model.gpu.resize(header.gpu_size);

  size_t vertices_used = 0;
  size_t indices_used = 0;
  for (uint32_t i = 0; i < header.draw_count; ++i) {
    if (!ReadDraw(reader, changes, &vertices_used, &indices_used, &model)) {
      return std::nullopt;
    }
  }
  for (uint32_t i = 0; i < header.texture_count; ++i) {
    X_AVATAR_TEXTURE texture = {};
    texture.data_ptr = reader.Read(32);
    texture.size = reader.Read(32);
    if (!ReadTexture(reader, model.gpu, &texture)) {
      return std::nullopt;
    }
    model.textures.push_back(texture);
  }
  if (!JoinSeams(reader, &model)) {
    return std::nullopt;
  }
  return model;
}

// Hides triangles of a model and replaces some of its vertices, if the
// overrides are for |target|.
static bool ApplyShapeOverrides(std::span<const uint8_t> data,
                                const X_AVATAR_ASSET_ID& target,
                                const VertexChanges& changes, Model* model) {
  struct Header {
    uint32_t count;
    uint32_t buffer_size;
    uint32_t slots;
    uint32_t index;
    uint32_t bits;
  };
  const auto read_header = [](AvatarBitReader& reader) {
    Header header;
    header.count = reader.Read(32);
    header.buffer_size = reader.Read(32);
    header.slots = reader.Read(32);
    header.index = reader.Read(16);
    // The rest of the ID of the target.
    reader.Skip(16 + 2 * 32 + 32);
    header.bits = std::min(reader.Read(32), uint32_t(32));
    return header;
  };

  AvatarBitReader reader(data);
  const std::span<uint8_t> indices = model->indices();
  const Header triangles = read_header(reader);
  if (triangles.slots != target.slots || triangles.index != target.index) {
    return true;
  }
  constexpr size_t kTriangleSize = 3 * sizeof(uint16_t);
  if (triangles.buffer_size != indices.size() ||
      triangles.count > indices.size() / kTriangleSize) {
    return false;
  }
  for (uint32_t i = 0; i < triangles.count; ++i) {
    const size_t offset = size_t(reader.Read(triangles.bits)) * kTriangleSize;
    if (reader.overrun() || offset + kTriangleSize > indices.size()) {
      return false;
    }
    std::memset(&indices[offset], 0, kTriangleSize);
  }
  reader.Align();

  const std::span<uint8_t> vertices = model->vertices();
  const Header replaced = read_header(reader);
  const VertexPacking packing = VertexPacking::Read(reader);
  if (replaced.buffer_size != vertices.size() ||
      replaced.count > vertices.size() / sizeof(X_AVATAR_VERTEX)) {
    return false;
  }
  for (uint32_t i = 0; i < replaced.count; ++i) {
    const size_t offset = reader.Read(replaced.bits);
    if (reader.overrun() ||
        offset + sizeof(X_AVATAR_VERTEX) > vertices.size()) {
      return false;
    }
    packing.ReadVertex(reader, changes, &vertices[offset]);
  }
  return !reader.overrun();
}

static void SetColor(X_AVATAR_SHADER_PARAMETER* parameter, uint32_t argb) {
  for (uint32_t i = 0; i < 3; ++i) {
    parameter->color[i] = float((argb >> (16 - 8 * i)) & 0xFF) / 255.0f;
  }
}

// The color of the light on the edges of an avatar, by the closest skin color.
static uint32_t GetRimLightColor(uint32_t skin) {
  constexpr struct {
    uint32_t skin;
    uint32_t light;
  } kRimLights[] = {
      {0x653C23, 0x68402F}, {0xC69D71, 0x8C7869}, {0xE8DCDD, 0x828282},
      {0x5C3C1A, 0x774740}, {0xAF8049, 0x896846}, {0xE5CAB9, 0x82736B},
      {0x3B240D, 0x482D24}, {0x8C5D2E, 0x6D472E}, {0xD4AD8E, 0x82746B},
      {0xCAB7B7, 0x837876}, {0xD19C76, 0x7B6859}, {0xC6AB71, 0x847159},
      {0xDDA593, 0x8C6B68}, {0xCD864D, 0x815036}, {0xB88C4C, 0x7B6F4D},
      {0xD1886B, 0x735052}, {0xC36F3C, 0x766155}, {0x9B733E, 0x75573E},
  };
  const auto distance = [skin](const auto& entry) {
    int32_t sum = 0;
    for (uint32_t shift = 0; shift < 24; shift += 8) {
      const int32_t difference = int32_t((entry.skin >> shift) & 0xFF) -
                                 int32_t((skin >> shift) & 0xFF);
      sum += difference * difference;
    }
    return sum;
  };
  return std::ranges::min_element(kRimLights, {}, distance)->light;
}

// A negative z turns rotations around x and y the other way.
static void WriteSkeleton(std::span<const AvatarBone> bones,
                          const AvatarBoneScales& scales, bool flip_z,
                          X_AVATAR_SKELETON* skeleton) {
  const float z_sign = flip_z ? -1.0f : 1.0f;
  const float signs[] = {1.0f, 1.0f, z_sign};
  const float rotation_signs[] = {z_sign, z_sign, 1.0f, 1.0f};
  skeleton->bone_count = uint32_t(bones.size());
  for (size_t i = 0; i < bones.size(); ++i) {
    const AvatarBone& bone = bones[i];
    X_AVATAR_BONE& out = skeleton->bones[i];
    out.parent = bone.parent;
    out.first_child = bone.first_child;
    out.next_sibling = bone.next_sibling;
    for (size_t axis = 0; axis < 3; ++axis) {
      out.position[axis] = bone.position[axis] * signs[axis];
      out.local_position[axis] = bone.local_position[axis] *
                                 (i ? 1.0f : scales[0][axis]) * signs[axis];
      out.scale[axis] = scales[i][axis];
    }
    for (size_t axis = 0; axis < 4; ++axis) {
      out.rotation[axis] = bone.rotation[axis] * rotation_signs[axis];
      out.local_rotation[axis] =
          bone.local_rotation[axis] * rotation_signs[axis];
    }
    out.position[3] = 1.0f;
    out.local_position[3] = 1.0f;
    out.scale[3] = 1.0f;
  }
}

static X_AVATAR_CARRYABLE& GetCarryable(std::span<uint8_t> result) {
  return *reinterpret_cast<X_AVATAR_CARRYABLE*>(
      &result[sizeof(X_AVATAR_ASSETS)]);
}

namespace {

class AssetsBuilder {
 public:
  AssetsBuilder(const AvatarPacks& packs, const AvatarAssetsRequest& request,
                const AvatarAssetReader& read_asset)
      : packs_(packs), request_(request), read_asset_(read_asset) {}

  // False when the models don't fit.
  bool Build(AvatarAssets* assets);

 private:
  struct Part {
    X_AVATAR_COMPONENT component;
    AvatarAsset asset;
  };

  std::optional<AvatarAsset> FindAsset(const X_AVATAR_ASSET_ID& id);
  void AddPart(const X_AVATAR_COMPONENT& component);
  std::optional<Model> BuildModel(const Part& part);
  bool SetCarryable(const Part& part, std::span<uint8_t> result) const;
  void ApplyFace(Model* model);
  void SetColors(const Part& part, Model* model) const;
  VertexChanges GetVertexChanges(const AvatarAsset& asset) const {
    return {request_.skeleton_version == X_SKELETON_VERSION::Nxe &&
                asset.metadata.skeleton_version == X_SKELETON_VERSION::Natal,
            request_.flip_z};
  }

  const AvatarPacks& packs_;
  const AvatarAssetsRequest& request_;
  const AvatarAssetReader& read_asset_;
  // The containers of the assets that aren't in the packs.
  std::vector<std::vector<uint8_t>> containers_;
  std::vector<Part> parts_;
};

std::optional<AvatarAsset> AssetsBuilder::FindAsset(
    const X_AVATAR_ASSET_ID& id) {
  if ((id.source & 0xF) != X_AVATAR_ASSET_ID::kSourcePack) {
    return AvatarAsset::Parse(containers_.emplace_back(read_asset_(id)));
  }
  const AvatarAsset* asset = packs_.Find(id, request_.skeleton_version);
  return asset ? std::optional(*asset) : std::nullopt;
}

void AssetsBuilder::AddPart(const X_AVATAR_COMPONENT& component) {
  if (!(component.id.slots & request_.slots)) {
    return;
  }
  const std::optional<AvatarAsset> asset = FindAsset(component.id);
  if (!asset || asset->metadata.type != X_BINARY_ASSET_TYPE::Component) {
    XELOGW("No avatar asset {:04X} for slots {:X}", component.id.index.get(),
           component.id.slots.get());
    return;
  }
  parts_.push_back({component, *asset});
}

void AssetsBuilder::ApplyFace(Model* model) {
  for (const X_AVATAR_ASSET_ID& id : request_.manifest.face_shapes) {
    const std::optional<AvatarAsset> asset = FindAsset(id);
    if (!asset) {
      continue;
    }
    for (const auto& block :
         asset->ReadBlocks(AvatarBlockType::kShapeOverrides)) {
      if (!ApplyShapeOverrides(block, request_.manifest.head.id,
                               GetVertexChanges(*asset), model)) {
        XELOGW("Can't apply avatar face shape {:04X}", id.index.get());
      }
    }
  }
  // The head has room for each kind of texture, layered in this order.
  constexpr size_t kLayers[] = {4, 3, 2, 1, 5, 0};
  for (size_t i = 0; i < std::size(request_.manifest.face_textures); ++i) {
    const X_AVATAR_ASSET_ID& id = request_.manifest.face_textures[i].id;
    const std::optional<AvatarAsset> asset = FindAsset(id);
    if (!asset || kLayers[i] >= model->textures.size()) {
      continue;
    }
    const auto blocks = asset->ReadBlocks(AvatarBlockType::kTexture);
    if (blocks.empty()) {
      continue;
    }
    AvatarBitReader reader(blocks.front());
    X_AVATAR_TEXTURE texture = model->textures[kLayers[i]];
    if (ReadTexture(reader, model->gpu, &texture)) {
      model->textures[kLayers[i]] = texture;
    } else {
      XELOGW("Can't apply avatar face texture {:04X}", id.index.get());
    }
  }
}

void AssetsBuilder::SetColors(const Part& part, Model* model) const {
  // Shader parameters that take the colors of the avatar, then those of the
  // part.
  constexpr uint32_t kFirstAvatarColor = 0xD;
  constexpr uint32_t kFirstPartColor = 0x16;
  constexpr uint32_t kRimLightColor = 0x1B;
  constexpr float kRimLightPower = 1.6f;

  const auto& avatar_colors = request_.manifest.colors;
  std::array<uint32_t, 3> colors = {};
  if (part.component.id.slots & X_AVATAR_SLOT::AvatarSlotBody) {
    colors.fill(avatar_colors[kAvatarColorSkin]);
  } else if (part.component.id.slots & X_AVATAR_SLOT::AvatarSlotHair) {
    colors.fill(avatar_colors[kAvatarColorHair]);
  } else {
    std::ranges::copy(part.component.colors, colors.begin());
    if (colors == std::array<uint32_t, 3>{}) {
      const auto tables = part.asset.ReadBlocks(AvatarBlockType::kColorTable);
      if (!tables.empty()) {
        // The first of the sets, as pairs of a color and something else.
        AvatarBitReader reader(tables.front());
        reader.Skip(32);
        for (uint32_t& color : colors) {
          color = reader.Read(32);
          reader.Skip(32);
        }
      }
    }
  }
  for (X_AVATAR_DRAW& draw : model->draws) {
    for (X_AVATAR_SHADER_PARAMETER& parameter : draw.parameters) {
      if (parameter.type != X_AVATAR_SHADER_PARAMETER::kTypeColor) {
        continue;
      }
      const uint32_t id = parameter.id;
      if (id - kFirstAvatarColor < kAvatarColorCount) {
        SetColor(&parameter, avatar_colors[id - kFirstAvatarColor]);
      } else if (id - kFirstPartColor < colors.size()) {
        SetColor(&parameter, colors[id - kFirstPartColor]);
      } else if (id == kRimLightColor) {
        SetColor(&parameter, GetRimLightColor(avatar_colors[kAvatarColorSkin]));
        parameter.color[3] = kRimLightPower;
      }
    }
  }
}

std::optional<Model> AssetsBuilder::BuildModel(const Part& part) {
  const uint32_t slots = part.component.id.slots;
  const auto blocks = part.asset.ReadBlocks(AvatarBlockType::kModel);
  if (blocks.empty()) {
    return std::nullopt;
  }
  // The second model of hair is what fits under a hat.
  const bool is_under_hat =
      slots & X_AVATAR_SLOT::AvatarSlotHair && blocks.size() > 1 &&
      std::ranges::any_of(parts_, [](const Part& other) {
        return other.component.id.slots & X_AVATAR_SLOT::AvatarSlotHat;
      });
  std::optional<Model> model =
      ReadModel(blocks[is_under_hat ? 1 : 0], GetVertexChanges(part.asset));
  if (!model) {
    XELOGW("Can't read the model of avatar asset {:04X}",
           part.component.id.index.get());
    return std::nullopt;
  }
  if (slots & X_AVATAR_SLOT::AvatarSlotHead) {
    ApplyFace(&*model);
  }
  if (slots & X_AVATAR_SLOT::AvatarSlotBody) {
    for (const Part& other : parts_) {
      for (const auto& block :
           other.asset.ReadBlocks(AvatarBlockType::kShapeOverrides)) {
        if (!ApplyShapeOverrides(block, part.component.id,
                                 GetVertexChanges(other.asset), &*model)) {
          XELOGW("Can't fit the avatar's body under asset {:04X}",
                 other.component.id.index.get());
        }
      }
    }
  }
  SetColors(part, &*model);
  return model;
}

// Items the avatar holds have their own skeleton and may move.
bool AssetsBuilder::SetCarryable(const Part& part,
                                 std::span<uint8_t> result) const {
  const auto skeletons = part.asset.ReadBlocks(AvatarBlockType::kSkeleton);
  if (skeletons.empty() ||
      part.asset.metadata.skeleton_version != request_.skeleton_version) {
    return false;
  }
  const std::vector<AvatarBone> bones = ReadAvatarSkeleton(skeletons.front());
  if (bones.empty()) {
    return false;
  }
  auto& assets = *reinterpret_cast<X_AVATAR_ASSETS*>(result.data());
  X_AVATAR_CARRYABLE& carryable = GetCarryable(result);
  const uint32_t ptr = request_.result_ptr + uint32_t(sizeof(X_AVATAR_ASSETS));
  assets.carryable_ptr = ptr;
  carryable.component = part.component;
  carryable.skeleton_ptr =
      ptr + uint32_t(offsetof(X_AVATAR_CARRYABLE, skeleton));
  carryable.skeleton.bones_ptr =
      carryable.skeleton_ptr + uint32_t(offsetof(X_AVATAR_SKELETON, bones));
  // The item is as large as the avatar.
  AvatarBoneScales scales;
  scales.fill({1.0f, 1.0f, 1.0f});
  std::copy_n(assets.skeleton.bones[0].scale, 3, scales[0].begin());
  WriteSkeleton(bones, scales, request_.flip_z, &carryable.skeleton);

  carryable.animation.data_size = uint32_t(sizeof(carryable.animation_data));
  carryable.animation.data_ptr =
      ptr + uint32_t(offsetof(X_AVATAR_CARRYABLE, animation_data));
  const auto animations = part.asset.ReadBlocks(AvatarBlockType::kAnimation);
  if (!animations.empty() &&
      ReadAvatarAnimation(animations.front(), request_.flip_animation_z,
                          carryable.animation_data, &carryable.animation)) {
    carryable.animation_ptr =
        ptr + uint32_t(offsetof(X_AVATAR_CARRYABLE, animation));
  }
  return true;
}

bool AssetsBuilder::Build(AvatarAssets* assets) {
  const X_AVATAR_METADATA& manifest = request_.manifest;
  AddPart(manifest.body);
  AddPart(manifest.head);
  for (const X_AVATAR_COMPONENT& component : manifest.worn) {
    AddPart(component);
  }

  std::vector<uint8_t>& result = assets->result;
  std::vector<uint8_t>& gpu = assets->gpu;
  const auto append = [&](const auto& items) {
    const size_t offset = result.size();
    const auto bytes = std::as_bytes(std::span(items));
    result.resize(offset + bytes.size());
    std::memcpy(result.data() + offset, bytes.data(), bytes.size());
    return request_.result_ptr + uint32_t(offset);
  };
  uint32_t count = 0;
  for (const Part& part : parts_) {
    std::optional<Model> model = BuildModel(part);
    if (!model) {
      continue;
    }
    const bool is_carryable =
        part.component.id.slots == X_AVATAR_SLOT::AvatarSlotCarryable;
    if (is_carryable && !SetCarryable(part, result)) {
      XELOGW("Can't have the avatar hold asset {:04X}",
             part.component.id.index.get());
      continue;
    }
    if (!is_carryable && count == kAvatarMaxModels) {
      return false;
    }
    gpu.resize(xe::round_up(gpu.size(), kGpuAlignment, false));
    const uint32_t gpu_ptr = request_.gpu_ptr + uint32_t(gpu.size());
    gpu.insert(gpu.end(), model->gpu.begin(), model->gpu.end());
    for (X_AVATAR_TEXTURE& texture : model->textures) {
      texture.data_ptr += gpu_ptr;
    }
    for (X_AVATAR_DRAW& draw : model->draws) {
      draw.vertices_ptr += gpu_ptr;
      draw.indices_ptr += gpu_ptr;
    }
    X_AVATAR_MODEL& header = model->header;
    header.gpu_ptr = gpu_ptr;
    header.vertices_ptr += gpu_ptr;
    header.indices_ptr += gpu_ptr;
    header.textures_ptr = append(model->textures);
    header.textures_ptr2 = header.textures_ptr;
    header.draws_ptr = append(model->draws);

    if (is_carryable) {
      GetCarryable(result).model = header;
      continue;
    }
    auto* out = reinterpret_cast<X_AVATAR_ASSETS*>(result.data());
    out->components[count] = part.component;
    out->models[count] = header;
    out->model_count = ++count;
  }
  const AvatarAssetsSize size = GetAvatarAssetsSize(request_.slots);
  return result.size() <= size.result && gpu.size() <= size.gpu;
}

}  // namespace

// The skeleton without models, and room for an item the avatar holds.
static std::vector<uint8_t> MakeResult(const AvatarAssetsRequest& request) {
  const bool has_carryable = request.slots & X_AVATAR_SLOT::AvatarSlotCarryable;
  std::vector<uint8_t> result(sizeof(X_AVATAR_ASSETS) +
                              (has_carryable ? sizeof(X_AVATAR_CARRYABLE) : 0));
  const X_AVATAR_METADATA& manifest = request.manifest;
  auto& assets = *reinterpret_cast<X_AVATAR_ASSETS*>(result.data());
  assets.skeleton_ptr =
      request.result_ptr + uint32_t(offsetof(X_AVATAR_ASSETS, skeleton));
  assets.components_ptr =
      request.result_ptr + uint32_t(offsetof(X_AVATAR_ASSETS, components));
  assets.models_ptr =
      request.result_ptr + uint32_t(offsetof(X_AVATAR_ASSETS, models));
  assets.skeleton.bones_ptr =
      assets.skeleton_ptr + uint32_t(offsetof(X_AVATAR_SKELETON, bones));
  WriteSkeleton(GetAvatarSkeleton(request.skeleton_version),
                GetAvatarBoneScales(manifest.weight, manifest.height,
                                    GetAvatarBodyType(manifest),
                                    request.skeleton_version),
                request.flip_z, &assets.skeleton);
  return result;
}

std::optional<AvatarAssets> BuildAvatarAssets(
    const AvatarPacks& packs, const AvatarAssetsRequest& request,
    const AvatarAssetReader& read_asset) {
  AvatarAssets assets;
  assets.result = MakeResult(request);
  if (!AssetsBuilder(packs, request, read_asset).Build(&assets)) {
    XELOGE("The avatar's models don't fit in what the title has for them");
    return std::nullopt;
  }
  return assets;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
