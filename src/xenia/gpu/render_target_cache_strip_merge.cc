/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>

#include "xenia/base/assert.h"
#include "xenia/gpu/render_target_cache.h"

namespace xe {
namespace gpu {

uint32_t RenderTargetCache::GetSurfacePitch() const {
  return strip_merge_ && strip_merge_->is_drawing_merged()
             ? strip_merge_->surface_pitch()
             : register_file().Get<reg::RB_SURFACE_INFO>().surface_pitch;
}

bool RenderTargetCache::BeginStripMerge(
    const std::vector<StripMerge::Rectangle>& strips) {
  auto layout_it = std::find_if(
      strip_layouts_.begin(), strip_layouts_.end(),
      [&](const StripLayout& layout) { return layout.strips == strips; });
  if (layout_it != strip_layouts_.end()) {
    strip_layout_ = &*layout_it;
    strip_layout_->transfers.assign(strips.size(), {});
    return true;
  }
  StripLayout layout;
  layout.strips = strips;
  for (const StripMerge::Rectangle& strip : strips) {
    layout.strip_width = std::max(layout.strip_width, strip.width);
    layout.strip_height = std::max(layout.strip_height, strip.height);
  }
  for (const StripMerge::Rectangle& strip : strips) {
    layout.width = std::max(layout.width, strip.x + layout.strip_width);
    layout.height = std::max(layout.height, strip.y + layout.strip_height);
    layout.frame_height = std::max(layout.frame_height, strip.y + strip.height);
  }
  if (layout.width * draw_resolution_scale_x() > GetMaxRenderTargetWidth() ||
      layout.height * draw_resolution_scale_y() > GetMaxRenderTargetHeight()) {
    return false;
  }
  layout.ownership_ranges.resize(strips.size(), ownership_ranges_);
  layout.transfers.resize(strips.size());
  strip_layouts_.push_back(std::move(layout));
  strip_layout_ = &strip_layouts_.back();
  return true;
}

void RenderTargetCache::SelectStrip(uint32_t strip) {
  if (strip_layout_ && strip != selected_strip_) {
    std::swap(ownership_ranges_,
              strip_layout_->ownership_ranges[selected_strip_]);
    std::swap(ownership_ranges_, strip_layout_->ownership_ranges[strip]);
    selected_strip_ = strip;
  }
}

void RenderTargetCache::EndStripMerge(uint32_t strip, bool has_failed) {
  SelectStrip(0);
  if (!strip_layout_ || !BeginStripCopies()) {
    return;
  }
  bool are_clears_delayed = !has_failed;
  for (const auto* clears : {&strip_clears_, &last_strip_clears_}) {
    for (const StripClear& clear : *clears) {
      are_clears_delayed &= clear.is_whole_strip;
    }
  }
  const StripMerge::Rectangle& last_strip = strip_layout_->strips.back();
  const bool is_last_smaller =
      strip + 1 == strip_layout_->strips.size() &&
      (last_strip.width < strip_layout_->strip_width ||
       last_strip.height < strip_layout_->strip_height);
  if (has_failed || is_last_smaller ||
      std::any_of(
          strip_clears_.cbegin(), strip_clears_.cend(),
          [&](const StripClear& clear) { return clear.strip == strip; })) {
    // The strip to load is cleared too. Otherwise, all are cleared at the end.
    ClearStrips(false, are_clears_delayed);
  }
  // The last strip often relies on the clear done by the one before.
  if (!strip_clears_.empty() || !last_strip_clears_.empty()) {
    const size_t last = strip_layout_->strips.size() - 1;
    strip_layout_->ownership_ranges[last] =
        last > 1 ? strip_layout_->ownership_ranges[last - 1]
                 : ownership_ranges_;
  }
  // The EDRAM has the last strip now, not the cleared first one.
  for (auto& range_pair : ownership_ranges_) {
    OwnershipRange& range = range_pair.second;
    if (range.contents.IsCleared() &&
        strip_layout_->images.count(range.render_target)) {
      range.contents = EdramContents::Written();
    }
  }
  for (auto& image_pair : strip_layout_->images) {
    const RenderTargetKey key = image_pair.first;
    StripImage& image = image_pair.second;
    if (!image.is_in_pass) {
      continue;
    }
    image.is_in_pass = false;
    image.is_start_unknown |= has_failed;
    // Something else may have replaced it in the EDRAM.
    const bool is_in_edram = std::any_of(
        ownership_ranges_.cbegin(), ownership_ranges_.cend(),
        [&](const auto& range_pair) { return range_pair.second.Uses(key); });
    if (!image.is_same_for_all && (is_in_edram || has_failed)) {
      RenderTarget& render_target = *render_targets_.find(key)->second;
      LoadStrip(render_target, image, strip,
                are_clears_delayed && AreStripsInTiles(key));
    }
  }
  ClearStrips(true, are_clears_delayed);
  strip_layout_ = nullptr;
}

void RenderTargetCache::ClearStrips(bool is_end, bool is_delayed) {
  if (!strip_layout_ || (strip_clears_.empty() && !is_end) ||
      !BeginStripCopies()) {
    return;
  }
  const uint32_t last = uint32_t(strip_layout_->strips.size()) - 1;
  for (const StripClear& clear : strip_clears_) {
    if (clear.strip + 1 == last) {
      last_strip_clears_.push_back(clear);
      last_strip_clears_.back().strip = last;
    } else if (clear.strip == last) {
      // Already done by the last strip itself.
      std::erase(last_strip_clears_, clear);
    }
  }
  if (is_end) {
    strip_clears_.insert(strip_clears_.end(), last_strip_clears_.cbegin(),
                         last_strip_clears_.cend());
    last_strip_clears_.clear();
  }
  const std::vector<Transfer> transfers[2];
  // One render pass for each render target.
  for (uint32_t i = 0; i < 2; ++i) {
    for (const StripClear& clear : strip_clears_) {
      Transfer::Rectangle rectangle = clear.rectangle;
      if (clear.images[i] && is_delayed) {
        clear.images[i]->clears[clear.strip] = uint32_t(clear.values[i]);
      } else if (clear.images[i] &&
                 MoveClearToStrip(*clear.images[i], clear.strip, rectangle)) {
        RenderTarget* render_targets[2] = {};
        render_targets[i] = clear.images[i]->render_target;
        TransferAndClearRenderTargets(2, render_targets, transfers,
                                      clear.values, &rectangle);
      }
    }
  }
  strip_clears_.clear();
}

bool RenderTargetCache::HasStrips(uint32_t base_tiles) const {
  auto it = std::prev(ownership_ranges_.upper_bound(WrapEdramBase(base_tiles)));
  return HasStrips(it->second.render_target);
}

bool RenderTargetCache::HasStrips(RenderTargetKey key) const {
  if (!strip_layout_) {
    return false;
  }
  auto it = strip_layout_->images.find(key);
  return it != strip_layout_->images.end() && it->second.is_in_pass &&
         !it->second.is_same_for_all;
}

uint32_t RenderTargetCache::GetOwnRows(const StripImage& image,
                                       uint32_t strip) const {
  const std::vector<StripMerge::Rectangle>& strips = strip_layout_->strips;
  const uint32_t rows =
      std::min(image.strip_height, image.height - strips[strip].y);
  return strip + 1 < strips.size() && strips[strip + 1].y > strips[strip].y &&
                 (strip || !strip_merge_->are_later_strips_run())
             ? std::min(rows, strips[strip + 1].y - strips[strip].y)
             : rows;
}

uint32_t RenderTargetCache::GetOverlapTiles(RenderTargetKey key,
                                            const StripImage& image,
                                            uint32_t strip) const {
  const uint32_t first_rows = GetOwnRows(image, 0);
  const uint32_t y = strip_layout_->strips[strip].y;
  return y && y < first_rows ? key.GetTiles(first_rows) - key.GetTiles(y) : 0;
}

bool RenderTargetCache::AreStripsInTiles(RenderTargetKey key) const {
  return std::none_of(strip_layout_->strips.cbegin(),
                      strip_layout_->strips.cend(),
                      [&](const StripMerge::Rectangle& strip) {
                        return strip.x % key.GetTileWidth();
                      });
}

void RenderTargetCache::AddTransfers(RenderTargetKey dest, uint32_t dest_start,
                                     RenderTarget& source,
                                     uint32_t source_start,
                                     uint32_t length_tiles,
                                     EdramContents contents,
                                     std::vector<Transfer>& transfers) const {
  const uint32_t source_offset_tiles = WrapEdramBase(
      dest.base_tiles + dest_start - source.key().base_tiles - source_start);
  while (length_tiles) {
    const uint32_t tile = WrapEdramBase(dest.base_tiles + dest_start);
    // Split where the EDRAM wraps.
    const uint32_t part_tiles =
        std::min({length_tiles, edram_tile_count_ - tile,
                  edram_tile_count_ - WrapEdramBase(dest_start),
                  edram_tile_count_ - WrapEdramBase(source_start)});
    Transfer& transfer = transfers.emplace_back(tile, tile + part_tiles,
                                                &source, nullptr, contents);
    transfer.is_next_period = dest_start >= edram_tile_count_;
    transfer.is_source_next_period = source_start >= edram_tile_count_;
    transfer.source_offset_tiles = source_offset_tiles;
    dest_start += part_tiles;
    source_start += part_tiles;
    length_tiles -= part_tiles;
  }
}

void RenderTargetCache::AddStripCopy(RenderTarget& render_target,
                                     const StripImage& image, uint32_t strip,
                                     bool is_load, uint32_t start_tiles,
                                     uint32_t end_tiles, EdramContents contents,
                                     std::vector<Transfer>& transfers) const {
  const RenderTargetKey key = render_target.key();
  const RenderTargetKey image_key = image.render_target->key();
  const uint32_t pitch_tiles = key.GetPitchTiles();
  const uint32_t image_pitch_tiles = image_key.GetPitchTiles();
  const StripMerge::Rectangle& place = strip_layout_->strips[strip];
  const uint32_t tile_width = key.GetTileWidth();
  const uint32_t x_in_tile = place.x % tile_width;
  const uint32_t x_shift =
      is_load ? x_in_tile : (tile_width - x_in_tile) % tile_width;
  const uint32_t image_start = image_key.GetTiles(place.y) +
                               (place.x + (is_load ? 0 : x_shift)) / tile_width;
  uint32_t step_tiles = end_tiles - start_tiles;
  uint32_t length_tiles = step_tiles;
  const bool are_in_tiles = AreStripsInTiles(key);
  if (pitch_tiles != image_pitch_tiles || !are_in_tiles) {
    // Row by row.
    step_tiles = pitch_tiles;
    length_tiles = std::min(
        pitch_tiles,
        xe::round_up(strip_layout_->strip_width, tile_width) / tile_width);
  }
  for (; start_tiles < end_tiles; start_tiles += step_tiles) {
    const uint32_t in_image =
        image_start + start_tiles / pitch_tiles * image_pitch_tiles;
    if (!are_in_tiles) {
      const uint32_t y = start_tiles / pitch_tiles * key.GetTileHeight();
      const uint32_t start = WrapEdramBase(key.base_tiles + start_tiles);
      Transfer& transfer = transfers.emplace_back(
          start, start + length_tiles,
          is_load ? image.render_target : &render_target, nullptr, contents);
      transfer.source_offset_tiles =
          is_load ? WrapEdramBase(start_tiles + edram_tile_count_ - in_image)
                  : WrapEdramBase(in_image + edram_tile_count_ - start_tiles);
      transfer.rectangle = {is_load ? 0 : place.x, is_load ? y : place.y + y,
                            strip_layout_->strip_width, key.GetTileHeight()};
      transfer.x_shift_pixels = x_shift;
      continue;
    }
    AddTransfers(is_load ? key : image_key, is_load ? start_tiles : in_image,
                 is_load ? *image.render_target : render_target,
                 is_load ? in_image : start_tiles, length_tiles, contents,
                 transfers);
  }
}

void RenderTargetCache::TransferTo(RenderTarget& render_target,
                                   std::vector<Transfer> transfers) {
  const uint32_t index = !render_target.key().is_depth;
  std::vector<Transfer> target_transfers[2];
  target_transfers[index] = std::move(transfers);
  RenderTarget* render_targets[2] = {};
  render_targets[index] = &render_target;
  TransferAndClearRenderTargets(2, render_targets, target_transfers);
}

void RenderTargetCache::AddOverlaps(const std::vector<Transfer>& transfers,
                                    uint32_t start_tiles, uint32_t end_tiles,
                                    std::vector<Transfer>& overlaps) {
  for (Transfer transfer : transfers) {
    transfer.start_tiles = std::max(transfer.start_tiles, start_tiles);
    transfer.end_tiles = std::min(transfer.end_tiles, end_tiles);
    if (transfer.start_tiles < transfer.end_tiles) {
      overlaps.push_back(transfer);
    }
  }
}

bool RenderTargetCache::DelayLoad(RenderTargetKey key,
                                  RenderTargetKey image_key,
                                  std::vector<Transfer>& transfers) {
  for (const auto& range_pair : ownership_ranges_) {
    if (!range_pair.second.Uses(key)) {
      continue;
    }
    std::vector<Transfer> parts;
    AddOverlaps(transfers, range_pair.first, range_pair.second.end_tiles,
                parts);
    uint32_t tiles_left = range_pair.second.end_tiles - range_pair.first;
    for (const Transfer& part : parts) {
      tiles_left -= part.end_tiles - part.start_tiles;
    }
    if (tiles_left) {
      return false;
    }
  }
  for (auto& range_pair : ownership_ranges_) {
    range_pair.second.ReplaceOwner(key, image_key);
  }
  delayed_loads_[image_key] = {key, std::move(transfers)};
  return true;
}

void RenderTargetCache::DoDelayedLoad(RenderTargetKey image_key) {
  auto it = delayed_loads_.find(image_key);
  if (it == delayed_loads_.end()) {
    return;
  }
  const DelayedLoad load = std::move(it->second);
  delayed_loads_.erase(it);
  std::vector<Transfer> transfers;
  for (auto& range_pair : ownership_ranges_) {
    OwnershipRange& range = range_pair.second;
    if (range.Uses(image_key) && range.render_target != load.key) {
      AddOverlaps(load.transfers, range_pair.first, range.end_tiles, transfers);
    }
    range.ReplaceOwner(image_key, load.key);
  }
  if (!transfers.empty() && BeginStripCopies()) {
    TransferTo(*render_targets_.find(load.key)->second, std::move(transfers));
  }
}

void RenderTargetCache::DoDelayedLoadsTo(RenderTargetKey key) {
  auto it = std::find_if(
      delayed_loads_.cbegin(), delayed_loads_.cend(),
      [&](const auto& load_pair) { return load_pair.second.key == key; });
  if (it != delayed_loads_.cend()) {
    DoDelayedLoad(it->first);
  }
}

void RenderTargetCache::DoAllDelayedLoads() {
  while (!delayed_loads_.empty()) {
    DoDelayedLoad(delayed_loads_.cbegin()->first);
  }
}

void RenderTargetCache::FindDelayedLoads(std::vector<Transfer>& transfers) {
  for (bool is_host_depth : {false, true}) {
    std::vector<Transfer> new_transfers;
    for (const Transfer& transfer : transfers) {
      const RenderTarget* const source =
          is_host_depth ? transfer.host_depth_source : transfer.source;
      auto it =
          source ? delayed_loads_.find(source->key()) : delayed_loads_.end();
      if (it == delayed_loads_.end()) {
        new_transfers.push_back(transfer);
        continue;
      }
      std::vector<Transfer> parts;
      AddOverlaps(it->second.transfers, transfer.start_tiles,
                  transfer.end_tiles, parts);
      for (Transfer& part : parts) {
        if (!is_host_depth) {
          part.host_depth_source = transfer.host_depth_source;
          new_transfers.push_back(part);
          continue;
        }
        Transfer& new_transfer = new_transfers.emplace_back(transfer);
        new_transfer.start_tiles = part.start_tiles;
        new_transfer.end_tiles = part.end_tiles;
        // A cleared depth is exact without it.
        new_transfer.host_depth_source =
            part.source_contents.IsCleared() ? nullptr : part.source;
        new_transfer.is_host_depth_next_period = part.is_source_next_period;
        new_transfer.host_depth_offset_tiles = part.source_offset_tiles;
      }
    }
    transfers = std::move(new_transfers);
  }
}

void RenderTargetCache::LoadStrip(RenderTarget& render_target,
                                  StripImage& image, uint32_t strip,
                                  bool is_delayed) {
  if (image.strip_in_edram == strip) {
    return;
  }
  image.strip_in_edram = strip;
  const RenderTargetKey key = render_target.key();
  const uint32_t tiles = key.GetTiles(std::min(
      image.strip_height, image.height - strip_layout_->strips[strip].y));
  std::vector<Transfer> transfers;
  AddStripCopy(render_target, image, strip, true, 0, tiles,
               image.GetContents(strip), transfers);
  if (strip) {
    // A smaller strip leaves some of the one before.
    AddStripCopy(render_target, image, strip - 1, true, tiles,
                 key.GetTiles(image.strip_height), image.GetContents(strip - 1),
                 transfers);
  }
  if (!is_delayed || !DelayLoad(key, image.render_target->key(), transfers)) {
    TransferTo(render_target, std::move(transfers));
  }
}

bool RenderTargetCache::MoveClearToStrip(const StripImage& image,
                                         uint32_t strip,
                                         Transfer::Rectangle& rectangle) const {
  const StripMerge::Rectangle& place = strip_layout_->strips[strip];
  const uint32_t rows = GetOwnRows(image, strip);
  if (rectangle.y_pixels >= rows) {
    return false;
  }
  rectangle.height_pixels =
      std::min(rectangle.height_pixels, rows - rectangle.y_pixels);
  rectangle.x_pixels += place.x;
  rectangle.y_pixels += place.y;
  return true;
}

void RenderTargetCache::ResolveFromStripImages(
    std::vector<ResolveCopyDumpRectangle>& rectangles) const {
  if (!strip_merge_->is_resolving_strip()) {
    return;
  }
  const StripMerge::Rectangle& place =
      strip_layout_->strips[strip_merge_->resolving_strip()];
  for (ResolveCopyDumpRectangle& rectangle : rectangles) {
    const RenderTargetKey key = rectangle.render_target->key();
    if (!HasStrips(key) || place.x) {
      continue;
    }
    RenderTarget* const image =
        strip_layout_->images.find(key)->second.render_target;
    if (image->key().GetPitchTiles() == key.GetPitchTiles()) {
      rectangle.render_target = image;
      rectangle.strip_tiles = key.GetTiles(place.y);
    }
  }
}

void RenderTargetCache::LoadStripToResolve(uint32_t base, uint32_t row_length,
                                           uint32_t rows, uint32_t pitch) {
  std::vector<ResolveCopyDumpRectangle> rectangles;
  if (!delayed_loads_.empty()) {
    GetResolveCopyRectanglesToDump(base, row_length, rows, pitch, rectangles);
    for (const ResolveCopyDumpRectangle& rectangle : rectangles) {
      DoDelayedLoad(rectangle.render_target->key());
    }
    rectangles.clear();
  }
  if (!strip_layout_) {
    return;
  }
  GetResolveCopyRectanglesToDump(base, row_length, rows, pitch, rectangles);
  for (const ResolveCopyDumpRectangle& rectangle : rectangles) {
    const RenderTargetKey key = rectangle.render_target->key();
    if (!HasStrips(key)) {
      continue;
    }
    if (!strip_merge_->is_resolving_strip()) {
      strip_merge_->Fail("a resolve of something else over the strips");
      return;
    }
    LoadStrip(*rectangle.render_target, strip_layout_->images.find(key)->second,
              strip_merge_->resolving_strip());
  }
}

void RenderTargetCache::ChangeStripOwnership(RenderTargetKey key,
                                             uint32_t start_tiles_base_relative,
                                             uint32_t length_tiles,
                                             bool is_merged,
                                             uint32_t render_target_index,
                                             bool keep_depth_bits) {
  if (is_merged) {
    // The strips may differ.
    SetEdramContents(key, start_tiles_base_relative, length_tiles,
                     EdramContents::Written());
  }
  const uint32_t selected_strip = selected_strip_;
  for (uint32_t i = 0; i < strip_layout_->strips.size(); ++i) {
    if (i != selected_strip &&
        (strip_merge_->drawn_strips() & (uint32_t(1) << i))) {
      SelectStrip(i);
      ChangeOwnership(key, start_tiles_base_relative, length_tiles,
                      is_merged
                          ? &strip_layout_->transfers[i][render_target_index]
                          : nullptr,
                      nullptr, keep_depth_bits);
      SetEdramContents(key, start_tiles_base_relative, length_tiles,
                       EdramContents::Written());
    }
  }
  SelectStrip(selected_strip);
}

RenderTargetCache::StripImage* RenderTargetCache::GetStripImage(
    RenderTargetKey key, uint32_t strip_height, bool& is_new_out) {
  RenderTargetKey image_key = key;
  if (strip_layout_->width > strip_layout_->strip_width) {
    const uint32_t samples_x_log2 =
        uint32_t(key.msaa_samples >= xenos::MsaaSamples::k4X);
    image_key.pitch_tiles_at_32bpp =
        std::max(uint32_t(key.pitch_tiles_at_32bpp),
                 ((strip_layout_->width << samples_x_log2) +
                  (xenos::kEdramTileWidthSamples - 1)) /
                     xenos::kEdramTileWidthSamples);
  }
  image_key.strip_merged = 1;
  // Transfers reach two times the EDRAM, and once in parts of tiles.
  if (image_key.GetTiles(strip_layout_->height) >
          edram_tile_count_ * (AreStripsInTiles(key) ? 2 : 1) ||
      std::any_of(strip_layout_->strips.cbegin(), strip_layout_->strips.cend(),
                  [&](const StripMerge::Rectangle& strip) {
                    return strip.x % 8 || strip.y % key.GetTileHeight();
                  })) {
    return nullptr;
  }
  StripImage& image = strip_layout_->images[key];
  if (!image.is_in_pass || image.is_same_for_all) {
    DoDelayedLoad(image_key);
  }
  const bool is_growing = image.strip_height < strip_height;
  if (is_growing) {
    image.strip_height = strip_height;
    if (HasStrips(key)) {
      // The next pass gets a bigger image.
      return nullptr;
    }
  }
  // Fast clears use surfaces of half the width, with more rows than the strip.
  image.height =
      (key.GetPitchTiles() * key.GetTileWidth() < strip_layout_->strip_width
           ? strip_layout_->height
           : strip_layout_->frame_height) -
      strip_layout_->strip_height + image.strip_height;
  RenderTarget* render_target =
      GetOrCreateRenderTarget(image_key, image.height);
  if (!render_target) {
    return nullptr;
  }
  is_new_out = std::exchange(image.is_start_unknown, false) || is_growing ||
               image.render_target != render_target;
  if (is_new_out) {
    // Another surface may have used it.
    for (StripLayout& layout : strip_layouts_) {
      for (auto it = layout.images.begin(); it != layout.images.end();) {
        if (it->second.render_target != render_target ||
            &it->second == &image) {
          ++it;
        } else if (HasStrips(it->first)) {
          return nullptr;
        } else {
          it = layout.images.erase(it);
        }
      }
    }
    image.render_target = render_target;
  }
  return &image;
}

bool RenderTargetCache::HasStripImage(RenderTargetKey key,
                                      uint32_t strip) const {
  auto it = strip_layout_->images.find(key);
  return it != strip_layout_->images.end() && it->second.render_target &&
         !it->second.is_same_for_all && (strip || it->second.is_in_pass);
}

bool RenderTargetCache::IsStartUnused(const Transfer& transfer,
                                      uint32_t strip) const {
  return strip && !HasStripImage(transfer.source->key(), strip) &&
         !transfer.source_contents.IsCleared();
}

bool RenderTargetCache::FindInStripImage(RenderTargetKey dest, uint32_t strip,
                                         uint32_t start_tiles,
                                         uint32_t& length_tiles,
                                         RenderTarget*& source,
                                         uint32_t& image_start_out) const {
  const RenderTargetKey key = source->key();
  const uint32_t pitch_tiles = key.GetPitchTiles();
  const uint32_t start = WrapEdramBase(dest.base_tiles + start_tiles +
                                       edram_tile_count_ - key.base_tiles);
  image_start_out = start;
  if (!HasStripImage(key, strip)) {
    return !strip;
  }
  const StripImage& image = strip_layout_->images.find(key)->second;
  source = image.render_target;
  image_start_out += key.GetTiles(strip_layout_->strips[strip].y);
  const uint32_t own_tiles = key.GetTiles(GetOwnRows(image, strip));
  const uint32_t tiles_left = own_tiles - std::min(own_tiles, start);
  if (strip + 1 == strip_layout_->strips.size()) {
    // Below it, nothing is of the frame.
    length_tiles = std::min(length_tiles, tiles_left);
  }
  return pitch_tiles == dest.GetPitchTiles() &&
         key.Is64bpp() == dest.Is64bpp() &&
         source->key().GetPitchTiles() == pitch_tiles &&
         length_tiles <= tiles_left;
}

bool RenderTargetCache::GetStripImageTransfers(
    RenderTarget& render_target, const StripImage& image,
    uint32_t render_target_index, std::vector<Transfer>& transfers_out,
    uint32_t& replaced_strips_out, uint32_t& partial_strips_out) const {
  const RenderTargetKey key = render_target.key();
  const uint32_t pitch_tiles = key.GetPitchTiles();
  const std::vector<StripMerge::Rectangle>& strips = strip_layout_->strips;
  for (uint32_t i = 0; i < strips.size(); ++i) {
    const uint32_t strip_tiles = key.GetTiles(GetOwnRows(image, i));
    const uint32_t overlap_tiles = GetOverlapTiles(key, image, i);
    uint32_t tiles_left = strip_tiles - overlap_tiles;
    for (const Transfer& transfer :
         strip_layout_->transfers[i][render_target_index]) {
      if (IsStartUnused(transfer, i)) {
        continue;
      }
      if (key.next_period ||
          image.render_target->key().GetPitchTiles() != pitch_tiles) {
        return false;
      }
      uint32_t start =
          key.GetNonWrappedTileIndex(transfer.start_tiles, edram_tile_count_) -
          key.base_tiles;
      const uint32_t end = std::min(
          start + (transfer.end_tiles - transfer.start_tiles), strip_tiles);
      start = std::max(start, overlap_tiles);
      if (start >= end) {
        continue;
      }
      RenderTarget* source = transfer.source;
      uint32_t source_start = 0;
      uint32_t length_tiles = end - start;
      if (!transfer.source_contents.IsCleared() &&
          !FindInStripImage(key, i, start, length_tiles, source,
                            source_start)) {
        return false;
      }
      tiles_left -= end - start;
      AddTransfers(image.render_target->key(),
                   key.GetTiles(strips[i].y) + start, *source, source_start,
                   length_tiles, transfer.source_contents, transfers_out);
    }
    if (!tiles_left) {
      replaced_strips_out |= uint32_t(1) << i;
    } else if (tiles_left < strip_tiles - overlap_tiles) {
      partial_strips_out |= uint32_t(1) << i;
    }
  }
  return true;
}

bool RenderTargetCache::MergeStrips(uint32_t strip_height,
                                    uint32_t render_target_count,
                                    RenderTarget** render_targets,
                                    std::vector<Transfer>* transfers) {
  assert_true(render_target_count <= 1 + xenos::kMaxColorRenderTargets);
  for (uint32_t i = 0; i < render_target_count; ++i) {
    std::swap(strip_layout_->transfers[selected_strip_][i], transfers[i]);
  }
  auto clear_transfers = [&]() {
    for (auto& strip_transfers : strip_layout_->transfers) {
      for (std::vector<Transfer>& render_target_transfers : strip_transfers) {
        render_target_transfers.clear();
      }
    }
  };
  auto fail = [&](const char* reason) {
    // The first strip goes on in the EDRAM render targets.
    const auto first_transfers = strip_layout_->transfers[0];
    clear_transfers();
    strip_merge_->Fail(reason);
    TransferAndClearRenderTargets(render_target_count, render_targets,
                                  first_transfers.data());
    return false;
  };
  // The images will change, so copy what's still only in them.
  for (uint32_t i = 0; i < render_target_count; ++i) {
    std::vector<Transfer>& first_transfers = strip_layout_->transfers[0][i];
    auto it = std::stable_partition(
        first_transfers.begin(), first_transfers.end(),
        [&](const Transfer& transfer) {
          return !delayed_loads_.count(transfer.source->key()) &&
                 !(transfer.host_depth_source &&
                   delayed_loads_.count(transfer.host_depth_source->key()));
        });
    if (it != first_transfers.end()) {
      TransferTo(*render_targets[i], {it, first_transfers.end()});
      first_transfers.erase(it, first_transfers.end());
    }
  }
  StripImage* images[1 + xenos::kMaxColorRenderTargets] = {};
  // Whether to copy what is in the EDRAM to the first and to the later strips.
  bool starts_first[1 + xenos::kMaxColorRenderTargets] = {};
  bool starts_later[1 + xenos::kMaxColorRenderTargets] = {};
  for (uint32_t i = 0; i < render_target_count; ++i) {
    if (!render_targets[i]) {
      continue;
    }
    bool is_new;
    images[i] = GetStripImage(render_targets[i]->key(), strip_height, is_new);
    if (!images[i]) {
      return fail("no image for the strips");
    }
    starts_first[i] = !images[i]->is_in_pass || images[i]->is_same_for_all;
    starts_later[i] = is_new || images[i]->is_same_for_all;
    if (is_new) {
      images[i]->clears.clear();
    }
    if (is_new && !images[i]->is_same_for_all) {
      // Draw them once to learn what they leave in the EDRAM.
      strip_merge_->RunLaterStrips();
    }
  }
  std::vector<Transfer> image_transfers[1 + xenos::kMaxColorRenderTargets];
  uint32_t replaced_strips[1 + xenos::kMaxColorRenderTargets] = {};
  uint32_t partial_strips[1 + xenos::kMaxColorRenderTargets] = {};
  bool are_to_images = true;
  for (uint32_t i = 0; i < render_target_count && are_to_images; ++i) {
    are_to_images =
        !images[i] || GetStripImageTransfers(
                          *render_targets[i], *images[i], i, image_transfers[i],
                          replaced_strips[i], partial_strips[i]);
  }
  if (!are_to_images) {
    // The first strip can also start in the EDRAM render targets.
    for (uint32_t strip = 0; strip < strip_layout_->strips.size(); ++strip) {
      for (uint32_t i = 0; i < render_target_count; ++i) {
        for (const Transfer& transfer : strip_layout_->transfers[strip][i]) {
          if (strip ? !IsStartUnused(transfer, strip)
                    : !starts_first[i] || HasStrips(transfer.source->key()) ||
                          (transfer.host_depth_source &&
                           HasStrips(transfer.host_depth_source->key()))) {
            return fail("a move between surfaces with different strips");
          }
        }
      }
    }
    for (uint32_t i = 0; i < render_target_count; ++i) {
      image_transfers[i].clear();
      replaced_strips[i] = partial_strips[i] = 0;
    }
    TransferAndClearRenderTargets(render_target_count, render_targets,
                                  strip_layout_->transfers[0].data());
  }
  clear_transfers();
  std::vector<Transfer> start_transfers[1 + xenos::kMaxColorRenderTargets];
  for (uint32_t i = 0; i < render_target_count; ++i) {
    if (images[i]) {
      const RenderTargetKey key = render_targets[i]->key();
      bool has_overlap = false;
      for (uint32_t strip = 0; strip < strip_layout_->strips.size(); ++strip) {
        const uint32_t strip_bit = uint32_t(1) << strip;
        const EdramContents contents =
            (strip ? starts_later[i] : starts_first[i])
                ? EdramContents::Written()
                : images[i]->GetContents(strip);
        if ((replaced_strips[i] & strip_bit) ||
            (!contents.IsCleared() &&
             !(strip ? starts_later[i] : starts_first[i]))) {
          continue;
        }
        AddStripCopy(*render_targets[i], *images[i], strip, false,
                     GetOverlapTiles(key, *images[i], strip),
                     key.GetTiles(GetOwnRows(*images[i], strip)), contents,
                     start_transfers[i]);
        has_overlap |= partial_strips[i] & strip_bit;
      }
      images[i]->clears.clear();
      // One render pass for both, unless something depends on the order.
      if (!has_overlap &&
          std::none_of(image_transfers[i].cbegin(), image_transfers[i].cend(),
                       [&](const Transfer& transfer) {
                         return !transfer.source_contents.IsCleared() &&
                                std::any_of(
                                    std::cbegin(images), std::cend(images),
                                    [&](const StripImage* image) {
                                      return image && image->render_target ==
                                                          transfer.source;
                                    });
                       })) {
        start_transfers[i].insert(start_transfers[i].end(),
                                  image_transfers[i].cbegin(),
                                  image_transfers[i].cend());
        image_transfers[i].clear();
      }
      images[i]->is_in_pass = true;
      images[i]->is_same_for_all = false;
      images[i]->strip_in_edram = UINT32_MAX;
      render_targets[i] = images[i]->render_target;
    }
  }
  TransferAndClearRenderTargets(render_target_count, render_targets,
                                start_transfers);
  TransferAndClearRenderTargets(render_target_count, render_targets,
                                image_transfers);
  return true;
}

void RenderTargetCache::UseForAllStrips(
    uint32_t render_target_count, RenderTarget* const* render_targets,
    const std::vector<Transfer>& transfers) {
  if (!strip_layout_) {
    return;
  }
  // A draw of the whole frame may replace strips, but not read them.
  bool has_strips = !strip_merge_->is_drawing_frame() &&
                    std::any_of(transfers.cbegin(), transfers.cend(),
                                [&](const Transfer& transfer) {
                                  return HasStrips(transfer.source->key());
                                });
  for (uint32_t i = 0; i < render_target_count; ++i) {
    has_strips |= render_targets[i] && HasStrips(render_targets[i]->key());
  }
  if (has_strips) {
    strip_merge_->Fail("a draw to something else over the strips");
    return;
  }
  for (uint32_t i = 0; i < render_target_count; ++i) {
    if (!render_targets[i]) {
      continue;
    }
    StripImage& image = strip_layout_->images[render_targets[i]->key()];
    image.is_in_pass = true;
    image.is_same_for_all = true;
  }
}

void RenderTargetCache::PrepareStripResolveClear(
    const draw_util::ResolveInfo& resolve_info,
    Transfer::Rectangle clear_rectangle, RenderTarget** render_targets,
    std::vector<Transfer>* transfers) {
  const uint64_t values[] = {
      resolve_info.rb_depth_clear,
      resolve_info.color_edram_info.format_is_64bpp
          ? resolve_info.rb_color_clear_lo |
                (uint64_t(resolve_info.rb_color_clear) << 32)
          : resolve_info.rb_color_clear};
  RenderTargetKey keys[2];
  for (uint32_t i = 0; i < 2; ++i) {
    keys[i] = render_targets[i] ? render_targets[i]->key() : RenderTargetKey();
  }
  if (!MergeStrips(strip_layout_->strip_height, 2, render_targets, transfers)) {
    if (!strip_merge_->resolving_strip()) {
      const std::vector<Transfer> no_transfers[2];
      TransferAndClearRenderTargets(2, render_targets, no_transfers, values,
                                    &clear_rectangle);
    }
    return;
  }
  if (clear_rectangle.x_pixels >= strip_layout_->strip_width ||
      clear_rectangle.y_pixels >= strip_layout_->strip_height) {
    return;
  }
  clear_rectangle.width_pixels =
      std::min(clear_rectangle.width_pixels,
               strip_layout_->strip_width - clear_rectangle.x_pixels);
  clear_rectangle.height_pixels =
      std::min(clear_rectangle.height_pixels,
               strip_layout_->strip_height - clear_rectangle.y_pixels);
  StripClear& clear = strip_clears_.emplace_back();
  clear.strip = strip_merge_->resolving_strip();
  clear.rectangle = clear_rectangle;
  const std::vector<StripMerge::Rectangle>& strips = strip_layout_->strips;
  clear.is_whole_strip =
      !clear_rectangle.x_pixels && !clear_rectangle.y_pixels &&
      clear_rectangle.width_pixels == strip_layout_->strip_width &&
      clear_rectangle.height_pixels >= (clear.strip + 1 == strips.size()
                                            ? strips.back().height
                                            : strip_layout_->strip_height);
  for (uint32_t i = 0; i < 2; ++i) {
    clear.images[i] =
        render_targets[i] ? &strip_layout_->images[keys[i]] : nullptr;
    clear.values[i] = values[i];
    clear.is_whole_strip &=
        !clear.images[i] ||
        (keys[i].GetPitchTiles() * keys[i].GetTileWidth() ==
             strip_layout_->strip_width &&
         AreStripsInTiles(keys[i]) &&
         (!keys[i].Is64bpp() ||
          uint32_t(values[i]) == uint32_t(values[i] >> 32)));
  }
}

}  // namespace gpu
}  // namespace xe
