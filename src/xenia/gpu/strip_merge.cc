/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/strip_merge.h"

#include <algorithm>
#include <iterator>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/render_target_cache.h"
#include "xenia/gpu/shader.h"

DEFINE_bool(
    draw_tiled_frames_once, true,
    "Draw frames too big for the EDRAM once, instead of once for every strip "
    "the game splits them into. Faster, but uses more video memory. Not used "
    "while recording a GPU trace.",
    "GPU");

void SetDrawTiledFramesOnce(bool value) {
  OVERRIDE_bool(draw_tiled_frames_once, value);
}

namespace xe {
namespace gpu {

// Bin select bits of Direct3D's tiling.
constexpr uint32_t kFirstStripBit = uint32_t(1) << 31;
constexpr uint32_t kStripBits = kFirstStripBit - 1;

constexpr uint32_t kPausePasses = 60;

// Those that draws use, the state and the shader constants.
constexpr struct {
  uint32_t first, count;
} kDrawRegisters[] = {
    {0x2000, 0x400},
    {XE_GPU_REG_SHADER_CONSTANT_000_X,
     XE_GPU_REG_SHADER_CONSTANT_LOOP_31 + 1 - XE_GPU_REG_SHADER_CONSTANT_000_X},
};

void StripMerge::SetRenderTargetCache(RenderTargetCache* render_target_cache) {
  strips_.clear();
  mode_ = Mode::kOff;
  render_target_cache_ = render_target_cache;
  if (render_target_cache) {
    render_target_cache->SetStripMerge(this);
  }
}

void StripMerge::OnBinSelect(uint64_t bin_select, bool is_tracing) {
  const uint32_t strip_bits = uint32_t(bin_select) & kStripBits;
  if (in_pass()) {
    if (mode_ == Mode::kMerge && strip_index_ + 1 < strips_.size() &&
        (strip_bits & strips_[strip_index_ + 1].bins)) {
      EndStrip();
      if (later_strips_run_) {
        render_target_cache_->EndStripMerge(strip_index_);
      } else if (!HasDrawnStrip(strip_index_ + 1, strip_bits)) {
        Fail("a later strip isn't the same");
      }
      next_buffer_ = 0;
      strips_[++strip_index_].bins |= strip_bits;
    }
    const uint32_t bins = strips_[strip_index_].bins;
    if (strip_bits && !(strip_bits & ~bins)) {
      selected_bins_ = strip_bits;
      // The first strip selects some of its bins for a Z pass of the frame.
      is_z_pass_ = strip_bits != first_bins_ && (bin_select & kFirstStripBit);
      return;
    }
    EndPass();
  }
  // Merged passes couldn't be played back from a trace as separate strips.
  if (cvars::draw_tiled_frames_once && render_target_cache_ && !is_tracing &&
      (bin_select & kFirstStripBit) && strip_bits && strip_bits != kStripBits) {
    strips_.push_back({strip_bits});
    frame_ = {};
    selected_bins_ = first_bins_ = strip_bits;
    is_z_pass_ = false;
    buffers_.clear();
    resolve_strips_.clear();
    select_depth_ = buffer_depth_;
    strip_index_ = 0;
    held_draws_.clear();
    has_failed_ = false;
    later_strips_run_ = false;
    mode_ = Mode::kReady;
    if (paused_passes_) {
      --paused_passes_;
      mode_ = Mode::kOff;
    }
  }
}

void StripMerge::EndPass() {
  if (!in_pass()) {
    return;
  }
  EndStrip();
  if (mode_ == Mode::kMerge) {
    render_target_cache_->EndStripMerge(strip_index_);
  }
  strips_.clear();
  strip_index_ = 0;
  mode_ = Mode::kOff;
}

void StripMerge::EndStrip() {
  if (!strip_index_) {
    RestoreFirstStrip();
  } else if (is_strip_drawn() && !FindBuffer(strip_index_, next_buffer_)) {
    FailLate();
  }
}

uint32_t StripMerge::BeginIndirectBuffer(uint32_t address, uint32_t length) {
  const bool is_first_strip = is_tracking();
  if (is_first_strip && buffer_depth_ == select_depth_) {
    buffers_.push_back({address, length, selected_bins_});
  } else if (is_strip_drawn() && buffer_depth_ == select_depth_) {
    const Buffer buffer = {address, length, selected_bins_};
    if (!FindBuffer(strip_index_, next_buffer_, &buffer)) {
      FailLate();
    }
  }
  ++buffer_depth_;
  return std::exchange(running_strips_,
                       is_first_strip ? packet_strips_ : running_strips_);
}

bool StripMerge::FindBuffer(uint32_t strip, size_t& index,
                            const Buffer* buffer) const {
  for (; index < buffers_.size(); ++index) {
    const Buffer& drawn = buffers_[index];
    if (buffer && drawn.address == buffer->address &&
        drawn.length == buffer->length &&
        ToBins(drawn.selected_bins, strips_[strip]) == buffer->selected_bins) {
      ++index;
      return true;
    }
    if (drawn.drawn_strips & (uint32_t(1) << strip)) {
      return false;
    }
  }
  return !buffer;
}

bool StripMerge::HasDrawnStrip(uint32_t strip, uint32_t strip_bits) const {
  if (buffer_depth_ != select_depth_) {
    return false;
  }
  RingBuffer reader = command_processor_.reader_;
  if (!buffer_depth_) {
    // Include what was submitted since the reader was created.
    reader.set_write_offset(command_processor_.write_ptr_index_ *
                            sizeof(uint32_t));
  }
  const uint32_t bins = strips_[strip].bins | strip_bits;
  size_t index = 0;
  while (strip_bits && !(strip_bits & ~bins)) {
    if (!reader.read_count()) {
      // The rest may be submitted later.
      return !has_failed_late_;
    }
    const uint32_t packet = reader.ReadAndSwap<uint32_t>();
    const uint32_t opcode = (packet >> 8) & 0x7F;
    if (!packet || packet == xenos::MakePacketType2()) {
      continue;
    }
    if (packet == xenos::MakePacketType3(xenos::PM4_SET_BIN_SELECT_LO, 1)) {
      strip_bits = reader.ReadAndSwap<uint32_t>() & kStripBits;
    } else if ((packet >> 30) == 3 && !(packet & 1) &&
               (opcode == xenos::PM4_INDIRECT_BUFFER ||
                opcode == xenos::PM4_INDIRECT_BUFFER_PFD)) {
      Buffer buffer;
      buffer.address = xenos::CpuToGpu(reader.ReadAndSwap<uint32_t>());
      buffer.length = reader.ReadAndSwap<uint32_t>();
      buffer.selected_bins = strip_bits;
      if (!FindBuffer(strip, index, &buffer)) {
        return false;
      }
    } else {
      return false;
    }
  }
  return FindBuffer(strip, index);
}

void StripMerge::FailLate() {
  has_failed_late_ = true;
  Fail("a skipped strip wasn't the same");
}

void StripMerge::Fail(const char* reason) {
  later_strips_run_ = true;
  if (has_failed_) {
    return;
  }
  has_failed_ = true;
  paused_passes_ = kPausePasses;
  render_target_cache_->EndStripMerge(strip_index_, true);
  XELOGGPU("Strips not merged: {}", reason);
}

uint32_t StripMerge::ToBins(uint32_t first_strip_bins,
                            const Strip& strip) const {
  return first_strip_bins >> xe::tzcnt(strips_[0].bins)
                                 << xe::tzcnt(strip.bins);
}

uint32_t StripMerge::GetStrips(uint64_t bin_mask) const {
  uint32_t strips = (command_processor_.bin_select_ & bin_mask) != 0;
  // Only the low half selects strips.
  const uint64_t high_select =
      command_processor_.bin_select_ & ~uint64_t(UINT32_MAX);
  for (size_t i = 1; i < strips_.size(); ++i) {
    const uint32_t select = ToBins(selected_bins_, strips_[i]);
    strips |= uint32_t((bin_mask & (high_select | select)) != 0) << i;
  }
  return strips;
}

void StripMerge::SwapState(Strip& strip) {
  strip.registers.ForEach([&](uint32_t index, uint32_t& value) {
    const uint32_t old_value = register_file_[index];
    if (old_value != value) {
      command_processor_.WriteRegister(index, value);
      value = old_value;
    }
  });
  for (uint32_t i = 0; i < strip.shaders.size(); ++i) {
    if (!strip.shaders[i]) {
      continue;
    }
    const ActiveShader old_shader = GetActiveShader(i);
    if (!i) {
      command_processor_.active_vertex_shader_ = strip.shaders[i]->shader;
      command_processor_.active_vertex_shader_ucode_address_ =
          strip.shaders[i]->ucode_address;
    } else {
      command_processor_.active_pixel_shader_ = strip.shaders[i]->shader;
    }
    strip.shaders[i] = old_shader;
  }
}

void StripMerge::RestoreFirstStrip() {
  Strip& first_strip = strips_[0];
  for (size_t i = 1; i < strips_.size(); ++i) {
    first_strip.registers.ForEach([&](uint32_t index, uint32_t) {
      strips_[i].registers.TrySet(index, register_file_[index]);
    });
    for (uint32_t j = 0; j < first_strip.shaders.size(); ++j) {
      if (first_strip.shaders[j] && !strips_[i].shaders[j]) {
        strips_[i].shaders[j] = GetActiveShader(j);
      }
    }
  }
  SwapState(first_strip);
  first_strip.registers.Clear();
  first_strip.shaders = {};
}

void StripMerge::DropSameState() {
  for (size_t i = 1; i < strips_.size(); ++i) {
    strips_[i].registers.EraseIf([&](uint32_t index, uint32_t value) {
      return register_file_[index] == value;
    });
    for (uint32_t j = 0; j < strips_[i].shaders.size(); ++j) {
      std::optional<ActiveShader>& shader = strips_[i].shaders[j];
      const ActiveShader first_shader = GetActiveShader(j);
      if (shader == first_shader &&
          shader->ucode_address == first_shader.ucode_address) {
        shader.reset();
      }
    }
  }
}

StripMerge::ActiveShader StripMerge::GetActiveShader(uint32_t index) const {
  if (index) {
    return {command_processor_.active_pixel_shader_};
  }
  return {command_processor_.active_vertex_shader_,
          command_processor_.active_vertex_shader_ucode_address_};
}

bool StripMerge::GetRegistersWritten(uint32_t packet, RingBuffer& reader,
                                     uint32_t& first_out,
                                     uint32_t& count_out) const {
  count_out = ((packet >> 16) & 0x3FFF) + 1;
  if (!(packet >> 30)) {
    first_out = packet & 0x7FFF;
    if (packet & 0x8000) {
      count_out = 1;
    }
    return true;
  }
  const uint32_t opcode = (packet >> 8) & 0x7F;
  switch (opcode) {
    case xenos::PM4_SET_CONSTANT2:
    case xenos::PM4_SET_SHADER_CONSTANTS:
      first_out = reader.ReadAndSwap<uint32_t>() & 0xFFFF;
      --count_out;
      return true;
    case xenos::PM4_SET_CONSTANT:
    case xenos::PM4_LOAD_ALU_CONSTANT: {
      const bool is_load = opcode == xenos::PM4_LOAD_ALU_CONSTANT;
      const uint32_t address = is_load ? reader.ReadAndSwap<uint32_t>() : 0;
      const uint32_t offset_type = reader.ReadAndSwap<uint32_t>();
      static constexpr uint32_t kFirst[] = {
          XE_GPU_REG_SHADER_CONSTANT_000_X,
          XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0,
          XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031,
          XE_GPU_REG_SHADER_CONSTANT_LOOP_00, 0x2000};
      const uint32_t type = (offset_type >> 16) & 0xFF;
      if (type >= xe::countof(kFirst)) {
        return false;
      }
      first_out = kFirst[type] + (offset_type & 0x7FF);
      if (is_load) {
        count_out = reader.ReadAndSwap<uint32_t>() & 0xFFF;
        reader = RingBuffer(
            command_processor_.memory_->TranslatePhysical(address & 0x3FFFFFFF),
            count_out * sizeof(uint32_t));
      } else {
        --count_out;
      }
      return true;
    }
    default:
      return false;
  }
}

bool StripMerge::IsPlaceOfStrip(RingBuffer reader, uint32_t count) const {
  if (!xe::is_pow2(packet_strips_)) {
    return false;
  }
  const Rectangle& place = strips_[xe::tzcnt(packet_strips_)].place;
  for (uint32_t i = 0; i < count; ++i) {
    const float value = reader.ReadAndSwap<float>();
    if (value && (value == float(place.x) || value == float(place.y) ||
                  value == float(place.x) / float(frame_.width) ||
                  value == float(place.y) / float(frame_.height))) {
      return true;
    }
  }
  return false;
}

void StripMerge::SetPlaceOfStrip(RingBuffer reader, uint32_t first) {
  if (!packet_strips_ || !xe::is_pow2(packet_strips_)) {
    return;
  }
  Rectangle& place = strips_[xe::tzcnt(packet_strips_)].place;
  if (place.width) {
    return;
  }
  reader.AdvanceRead((XE_GPU_REG_PA_SC_WINDOW_OFFSET - first) *
                     sizeof(uint32_t));
  reg::PA_SC_WINDOW_OFFSET offset;
  offset.value = reader.ReadAndSwap<uint32_t>();
  reader.AdvanceRead(sizeof(uint32_t));
  reg::PA_SC_WINDOW_SCISSOR_BR scissor_br;
  scissor_br.value = reader.ReadAndSwap<uint32_t>();
  place.x = uint32_t(-offset.window_x_offset);
  place.y = uint32_t(-offset.window_y_offset);
  place.width = scissor_br.br_x - place.x;
  place.height = scissor_br.br_y - place.y;
  frame_.width = std::max(frame_.width, place.x + place.width);
  frame_.height = std::max(frame_.height, place.y + place.height);
}

bool StripMerge::BeginPacket(uint32_t packet, uint64_t bin_mask,
                             RingBuffer reader) {
  const bool is_predicated = (packet >> 30) == 3 && (packet & 1);
  packet_strips_ =
      running_strips_ & (is_predicated ? GetStrips(bin_mask)
                                       : (uint32_t(1) << strips_.size()) - 1);
  const uint32_t opcode = (packet >> 30) == 3 ? (packet >> 8) & 0x7F : 0;
  uint32_t first, count;
  if (GetRegistersWritten(packet, reader, first, count)) {
    if (first <= XE_GPU_REG_SCRATCH_REG7 &&
        first + count > XE_GPU_REG_SCRATCH_REG0) {
      IssueHeldDraws();
    }
    if (is_predicated && first <= XE_GPU_REG_PA_SC_WINDOW_OFFSET &&
        first + count > XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR) {
      // The windows of all strips are set first.
      if (!GetStrips(bin_mask) && (bin_mask & kStripBits)) {
        if (mode_ == Mode::kMerge) {
          Fail("another strip");
        }
        packet_strips_ = uint32_t(1) << strips_.size();
        strips_.push_back({uint32_t(bin_mask) & kStripBits});
      } else if (packet_strips_ == 1) {
        strips_[0].bins |= uint32_t(bin_mask) & kStripBits;
      }
      SetPlaceOfStrip(reader, first);
    }
    if (!packet_strips_) {
      return false;
    }
    const bool is_place = first >= XE_GPU_REG_SHADER_CONSTANT_256_X &&
                          first < XE_GPU_REG_SHADER_CONSTANT_511_W &&
                          IsPlaceOfStrip(reader, std::min(count, uint32_t(4)));
    const uint32_t end =
        std::min(first + count, uint32_t(RegisterFile::kRegisterCount));
    for (size_t i = 0; i < strips_.size(); ++i) {
      RegisterValues& registers = strips_[i].registers;
      if (packet_strips_ & (uint32_t(1) << i)) {
        registers.Erase(first, end);
      } else if (!is_place) {
        for (uint32_t j = first; j < end; ++j) {
          registers.TrySet(j, register_file_[j]);
        }
      }
    }
    return !is_place;
  }
  switch (opcode) {
    case xenos::PM4_IM_LOAD:
    case xenos::PM4_IM_LOAD_IMMEDIATE: {
      const uint32_t index =
          xenos::ShaderType(reader.ReadAndSwap<uint32_t>() & 0x3) !=
          xenos::ShaderType::kVertex;
      for (size_t i = 0; packet_strips_ && i < strips_.size(); ++i) {
        std::optional<ActiveShader>& shader = strips_[i].shaders[index];
        if (packet_strips_ & (uint32_t(1) << i)) {
          shader.reset();
        } else if (!shader) {
          shader = GetActiveShader(index);
        }
      }
      return packet_strips_ != 0;
    }
    case xenos::PM4_INDIRECT_BUFFER:
    case xenos::PM4_INDIRECT_BUFFER_PFD:
      if (!is_predicated) {
        // The windows of the strips may be set in it.
        packet_strips_ = running_strips_;
      }
      return packet_strips_ != 0;
    case xenos::PM4_DRAW_INDX:
    case xenos::PM4_DRAW_INDX_2:
      if (is_z_pass_) {
        packet_strips_ &= 1;
      }
      return packet_strips_ != 0;
    case xenos::PM4_SET_BIN_MASK:
    case xenos::PM4_SET_BIN_MASK_LO:
    case xenos::PM4_SET_BIN_MASK_HI:
      return packet_strips_ != 0;
    case xenos::PM4_VIZ_QUERY:
      IssueHeldDraws();
      return packet_strips_ != 0;
    default:
      // Others may tell the game that the draws are done.
      if (opcode != xenos::PM4_EVENT_WRITE &&
          opcode != xenos::PM4_INVALIDATE_STATE && opcode != xenos::PM4_NOP &&
          opcode != xenos::PM4_WAIT_REG_MEM) {
        IssueHeldDraws();
      }
      if (packet_strips_ & 1) {
        RestoreFirstStrip();
      }
      return packet_strips_ & 1;
  }
}

bool StripMerge::Draw(const std::function<bool()>& issue) {
  if (strip_index_ || mode_ == Mode::kOff) {
    if (is_strip_drawn()) {
      FailLate();
    }
    return issue();
  }
  RestoreFirstStrip();
  DropSameState();
  auto issue_unmerged = [&]() { return !(packet_strips_ & 1) || issue(); };
  // Merging starts with the first draw for several strips. Before it, the first
  // strip may draw other things, such as shadows.
  if (mode_ == Mode::kReady && strips_.size() > 1 && packet_strips_ != 1) {
    if (BeginMerging()) {
      mode_ = Mode::kMerge;
    } else if (running_strips_ & 1) {
      // Otherwise, the rest of a buffer that isn't for the first strip would be
      // run for it.
      mode_ = Mode::kOff;
    }
  }
  if (!is_first_strip_merged()) {
    if (mode_ == Mode::kReady && strips_.size() == 1 && !buffers_.empty()) {
      // This was drawn for the first strip only, so it matches no other.
      buffers_.back().length = UINT32_MAX;
    }
    return issue_unmerged();
  }

  if (buffers_.empty() || buffer_depth_ == select_depth_) {
    Fail("a draw outside of the strips' buffers");
    return issue_unmerged();
  }
  buffers_.back().drawn_strips |= packet_strips_;

  const bool are_surfaces_known = AreSurfacesKnown();
  if (are_surfaces_known && xe::is_pow2(packet_strips_) && HoldDraw(issue)) {
    return true;
  }
  IssueHeldDraws();
  if (has_failed_) {
    return issue_unmerged();
  }
  Strip& strip = strips_[xe::tzcnt(packet_strips_)];
  if (xe::is_pow2(packet_strips_)) {
    if (IsWindowOfFrame(strip)) {
      SwapState(strip);
      is_drawing_frame_ = true;
      render_target_cache_->ClearStrips();
      // Drawn once, over what all strips have drawn.
      const bool succeeded = issue();
      is_drawing_frame_ = false;
      SwapState(strip);
      return succeeded;
    }
  }
  if (!are_surfaces_known) {
    Fail("strips with different surfaces");
    return issue_unmerged();
  }
  return DrawStrips(IsResolve(strip), true, [&](uint32_t) { return issue(); });
}

bool StripMerge::IsResolve(const Strip& strip) const {
  return GetRegister<reg::RB_MODECONTROL>(strip).edram_mode ==
         xenos::EdramMode::kCopy;
}

bool StripMerge::HoldDraw(const std::function<bool()>& issue) {
  const uint32_t index = xe::tzcnt(packet_strips_);
  Strip& strip = strips_[index];
  const bool is_resolve = IsResolve(strip);
  if (IsWindowOfFrame(strip) || command_processor_.IsVIZPredicateArmed() ||
      (is_resolve &&
       resolve_strips_
               .try_emplace(GetRegister(strip, XE_GPU_REG_RB_COPY_DEST_BASE),
                            index)
               .first->second != index)) {
    return false;
  }
  HeldDraw& draw = held_draws_.emplace_back();
  draw.strip = index;
  draw.is_resolve = is_resolve;
  draw.depth_of_frame_base = depth_of_frame_base_;
  for (const auto& range : kDrawRegisters) {
    const uint32_t* const values = register_file_.values + range.first;
    draw.registers.insert(draw.registers.end(), values, values + range.count);
  }
  strip.registers.ForEach([&](uint32_t register_index, uint32_t value) {
    uint32_t offset = 0;
    for (const auto& range : kDrawRegisters) {
      if (register_index - range.first < range.count) {
        draw.registers[offset + register_index - range.first] = value;
      }
      offset += range.count;
    }
  });
  for (uint32_t i = 0; i < xe::countof(draw.shaders); ++i) {
    draw.shaders[i] = GetActiveShader(strip, i);
  }
  draw.issue = issue;
  return true;
}

void StripMerge::IssueHeldDraws() {
  if (held_draws_.empty()) {
    return;
  }
  RestoreFirstStrip();
  const std::vector<HeldDraw> draws = std::exchange(held_draws_, {});
  std::vector<Strip> old_strips =
      std::exchange(strips_, std::move(held_strips_));
  strips_.resize(old_strips.size());
  for (size_t i = 0; i < strips_.size(); ++i) {
    strips_[i].bins = old_strips[i].bins;
    strips_[i].place = old_strips[i].place;
    strips_[i].registers.Clear();
  }
  const uint32_t old_packet_strips = packet_strips_;
  const uint32_t old_depth_of_frame_base = depth_of_frame_base_;
  std::vector<size_t> next_draws(strips_.size());
  while (true) {
    // The next of each strip, if they are alike.
    std::vector<const HeldDraw*> strip_draws(strips_.size());
    const HeldDraw* first_draw = nullptr;
    packet_strips_ = 0;
    for (uint32_t i = 0; i < strips_.size(); ++i) {
      size_t& next = next_draws[i];
      while (next < draws.size() && draws[next].strip != i) {
        ++next;
      }
      if (next == draws.size() ||
          (first_draw && (first_draw->is_resolve != draws[next].is_resolve ||
                          first_draw->depth_of_frame_base !=
                              draws[next].depth_of_frame_base))) {
        continue;
      }
      const HeldDraw& draw = draws[next++];
      strip_draws[i] = &draw;
      if (!first_draw) {
        first_draw = &draw;
      }
      packet_strips_ |= uint32_t(1) << i;
      strips_[i].registers.Clear();
      const uint32_t* values = draw.registers.data();
      for (const auto& range : kDrawRegisters) {
        const uint32_t* const current = register_file_.values + range.first;
        const uint32_t* const current_end = current + range.count;
        for (const uint32_t* it = current;
             (it = std::mismatch(it, current_end, values + (it - current))
                       .first) != current_end;
             ++it) {
          strips_[i].registers.TrySet(range.first + uint32_t(it - current),
                                      values[it - current]);
        }
        values += range.count;
      }
      strips_[i].shaders = {draw.shaders[0], draw.shaders[1]};
    }
    if (!packet_strips_) {
      break;
    }
    depth_of_frame_base_ = first_draw->depth_of_frame_base;
    if (!has_failed_) {
      DrawStrips(first_draw->is_resolve, false,
                 [&](uint32_t strip) { return strip_draws[strip]->issue(); });
    } else {
      IssueFirstStrip(
          [&](uint32_t strip) { return strip_draws[strip]->issue(); });
    }
  }
  held_strips_ = std::exchange(strips_, std::move(old_strips));
  packet_strips_ = old_packet_strips;
  depth_of_frame_base_ = old_depth_of_frame_base;
}

bool StripMerge::IssueFirstStrip(
    const std::function<bool(uint32_t strip)>& issue_strip) {
  if (!(packet_strips_ & 1)) {
    return true;
  }
  SwapState(strips_[0]);
  const bool succeeded = issue_strip(0);
  SwapState(strips_[0]);
  return succeeded;
}

bool StripMerge::DrawStrips(
    bool is_resolve, bool is_same_draw,
    const std::function<bool(uint32_t strip)>& issue_strip) {
  render_target_cache_->ClearStrips();
  const uint32_t first = xe::tzcnt(packet_strips_);
  Strip& first_strip = strips_[first];
  const auto issue_first = [&]() { return issue_strip(first); };
  bool succeeded = true;
  const bool is_alike = AreAlike(is_resolve);
  std::vector<Placement> placements(strips_.size());
  Placement frame = {0, 0, INT32_MAX, INT32_MAX, 0, 0};
  bool is_in_frame = is_same_draw && is_alike && !is_resolve;
  bool is_same_window = true;
  for (size_t i = 0; i < strips_.size(); ++i) {
    Strip& strip = strips_[i];
    if (!(packet_strips_ & (uint32_t(1) << i))) {
      continue;
    }
    is_same_window &= GetRegister(strip, XE_GPU_REG_PA_SC_WINDOW_OFFSET) ==
                      GetRegister(first_strip, XE_GPU_REG_PA_SC_WINDOW_OFFSET);
    placements[i] = GetPlacement(strip);
    const Placement& placement = placements[i];
    if (&strip == &first_strip) {
      frame.vertex_offset_x = placement.vertex_offset_x;
      frame.vertex_offset_y = placement.vertex_offset_y;
    }
    is_in_frame &= frame.vertex_offset_x == placement.vertex_offset_x &&
                   frame.vertex_offset_y == placement.vertex_offset_y;
    if (!placement.IsEmpty()) {
      frame.left = std::min(frame.left, placement.left);
      frame.top = std::min(frame.top, placement.top);
      frame.right = std::max(frame.right, placement.right);
      frame.bottom = std::max(frame.bottom, placement.bottom);
    }
  }
  // One window must cut each strip off where its own does.
  for (size_t i = 0; is_in_frame && i < strips_.size(); ++i) {
    const Placement strip_frame = Clip(frame, strips_[i].place);
    is_in_frame = strip_frame.IsEmpty() ? placements[i].IsEmpty()
                                        : strip_frame == placements[i];
  }

  if (is_in_frame) {
    SwapState(first_strip);
    succeeded = IssueAt(frame, packet_strips_, issue_first);
    SwapState(first_strip);
    return has_failed_ ? IssueFirstStrip(issue_strip) : succeeded;
  }
  if (is_same_draw && is_alike && is_same_window && !is_depth_of_frame() &&
      packet_strips_ + 1 == uint32_t(1) << strips_.size() && !IsOverStrips()) {
    return issue_first();
  }
  for (uint32_t i = 0; is_resolve && i < strips_.size(); ++i) {
    const uint32_t dest = GetRegister(strips_[i], XE_GPU_REG_RB_COPY_DEST_BASE);
    if ((packet_strips_ & (uint32_t(1) << i)) &&
        resolve_strips_.try_emplace(dest, i).first->second != i) {
      Fail("strips resolve to the same texture");
      return IssueFirstStrip(issue_strip);
    }
  }
  // The first moves the contents of the surfaces for all if they use the same.
  uint32_t moved_strips = is_alike ? packet_strips_ : 0;
  for (uint32_t i = 0; i < strips_.size(); ++i) {
    if (!(packet_strips_ & (uint32_t(1) << i)) || (has_failed_ && i)) {
      continue;
    }
    const auto issue = [&]() { return issue_strip(i); };
    SwapState(strips_[i]);
    if (is_resolve) {
      resolving_strip_ = i;
      succeeded &= IssueFor(uint32_t(1) << i, issue);
      resolving_strip_ = UINT32_MAX;
    } else if (!placements[i].IsEmpty()) {
      succeeded &=
          IssueAt(placements[i],
                  std::exchange(moved_strips, 0) | uint32_t(1) << i, issue);
    }
    SwapState(strips_[i]);
    if (has_failed_ && !is_resolve && !i) {
      return IssueFirstStrip(issue_strip);
    }
  }
  return succeeded;
}

bool StripMerge::IsWindowOfFrame(const Strip& strip) const {
  auto offset = GetRegister<reg::PA_SC_WINDOW_OFFSET>(strip);
  auto scissor_tl = GetRegister<reg::PA_SC_WINDOW_SCISSOR_TL>(strip);
  auto scissor_br = GetRegister<reg::PA_SC_WINDOW_SCISSOR_BR>(strip);
  return !offset.window_x_offset && !offset.window_y_offset &&
         !scissor_tl.tl_x && !scissor_tl.tl_y &&
         scissor_br.br_x == frame_.width && scissor_br.br_y == frame_.height;
}

bool StripMerge::BeginMerging() {
  std::vector<Rectangle> places;
  strip_ = {};
  for (const Strip& strip : strips_) {
    const Rectangle& place = strip.place;
    // Strips may overlap by a few rows, but not be at the same place.
    if (!place.width || !place.height ||
        std::any_of(places.cbegin(), places.cend(),
                    [&](const Rectangle& other) {
                      return place.x == other.x && place.y == other.y;
                    })) {
      return false;
    }
    places.push_back(place);
    strip_.width = std::max(strip_.width, place.width);
    strip_.height = std::max(strip_.height, place.height);
  }
  const Strip& strip = strips_[xe::tzcnt(packet_strips_)];
  return render_target_cache_->BeginStripMerge(
      places, {GetRegister(strip, XE_GPU_REG_RB_SURFACE_INFO),
               GetRegister(strip, XE_GPU_REG_RB_COLOR_INFO),
               GetRegister(strip, XE_GPU_REG_RB_DEPTH_INFO)});
}

bool StripMerge::AreAlike(bool is_resolve) {
  Strip& first_strip = strips_[xe::tzcnt(packet_strips_)];
  Shader* const shaders[] = {GetActiveShader(first_strip, 0).shader,
                             GetActiveShader(first_strip, 1).shader};
  for (Shader* shader : shaders) {
    if (shader) {
      shader->AnalyzeUcode(ucode_disasm_buffer_);
    }
  }
  auto is_read_by = [](const Shader& shader, uint32_t index) {
    const Shader::ConstantRegisterMap& map = shader.constant_register_map();
    if (index <= XE_GPU_REG_SHADER_CONSTANT_511_W) {
      const uint32_t constant =
          ((index - XE_GPU_REG_SHADER_CONSTANT_000_X) >> 2) & 255;
      return bool((map.float_bitmap[constant >> 6] >> (constant & 63)) & 1);
    }
    const uint32_t vertex_fetch =
        (index - XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0) >> 1;
    return bool((map.vertex_fetch_bitmap[vertex_fetch >> 5] >>
                 (vertex_fetch & 31)) &
                1) ||
           std::any_of(shader.texture_bindings().cbegin(),
                       shader.texture_bindings().cend(),
                       [&](const Shader::TextureBinding& binding) {
                         return binding.fetch_constant == vertex_fetch / 3;
                       });
  };
  auto is_read = [&](uint32_t index) {
    // Not used by draws, or handled by the merging.
    if (index < 0x2000 || index == XE_GPU_REG_RB_HIZCONTROL ||
        (index == XE_GPU_REG_RB_DEPTH_INFO && is_depth_of_frame()) ||
        index == XE_GPU_REG_RB_SAMPLE_COUNT_ADDR ||
        (index >= XE_GPU_REG_PA_SC_WINDOW_OFFSET &&
         index <= XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR)) {
      return false;
    }
    if (index >= XE_GPU_REG_RB_COPY_CONTROL &&
        index <= XE_GPU_REG_RB_COPY_SURFACE_SLICE) {
      return is_resolve;
    }
    if (index < XE_GPU_REG_SHADER_CONSTANT_000_X ||
        index > XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5) {
      return true;
    }
    return std::any_of(
        std::cbegin(shaders), std::cend(shaders), [&](const Shader* shader) {
          return shader &&
                 (index > XE_GPU_REG_SHADER_CONSTANT_511_W ||
                  (index >= XE_GPU_REG_SHADER_CONSTANT_256_X) ==
                      (shader->type() == xenos::ShaderType::kPixel)) &&
                 is_read_by(*shader, index);
        });
  };
  bool are_alike = true;
  for (size_t i = 0; are_alike && i < strips_.size(); ++i) {
    Strip& strip = strips_[i];
    if (&strip == &first_strip || !(packet_strips_ & (uint32_t(1) << i))) {
      continue;
    }
    are_alike = strip.shaders == first_strip.shaders;
    for (Strip* values : {&first_strip, &strip}) {
      values->registers.ForEach([&](uint32_t index, uint32_t) {
        are_alike = are_alike && (GetRegister(first_strip, index) ==
                                      GetRegister(strip, index) ||
                                  !is_read(index));
      });
    }
  }
  return are_alike;
}

uint32_t StripMerge::GetSurfaces(const Strip& strip) const {
  bool uses_depth;
  uint32_t color_mask = GetRegister(strip, XE_GPU_REG_RB_COLOR_MASK);
  if (IsResolve(strip)) {
    const auto copy_control = GetRegister<reg::RB_COPY_CONTROL>(strip);
    const uint32_t source = copy_control.copy_src_select;
    const bool is_color = source < xenos::kMaxColorRenderTargets;
    uses_depth = !is_color || copy_control.depth_clear_enable;
    color_mask = is_color ? uint32_t(0b1111) << (4 * source) : 0;
  } else {
    const auto depth_control = GetRegister<reg::RB_DEPTHCONTROL>(strip);
    uses_depth = depth_control.z_enable || depth_control.stencil_enable;
  }
  uint32_t surfaces = uint32_t(uses_depth);
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if ((color_mask >> (4 * i)) & 0b1111) {
      surfaces |= uint32_t(1) << (1 + i);
    }
  }
  return surfaces;
}

uint32_t StripMerge::GetSurfaceBase(const Strip& strip,
                                    uint32_t surface) const {
  if (!surface) {
    return GetRegister<reg::RB_DEPTH_INFO>(strip).depth_base;
  }
  reg::RB_COLOR_INFO color_info;
  color_info.value =
      GetRegister(strip, reg::RB_COLOR_INFO::rt_register_indices[surface - 1]);
  return color_info.color_base;
}

bool StripMerge::AreSurfacesKnown() {
  depth_of_frame_base_ = UINT32_MAX;
  uint32_t bases[1 + xenos::kMaxColorRenderTargets];
  std::fill(std::begin(bases), std::end(bases), UINT32_MAX);
  bool has_same_depth = true, is_depth_read_only = true;
  for (size_t i = 0; i < strips_.size(); ++i) {
    if (!(packet_strips_ & (uint32_t(1) << i))) {
      continue;
    }
    const Strip& strip = strips_[i];
    const uint32_t surfaces = GetSurfaces(strip);
    for (uint32_t j = 0; j < xe::countof(bases); ++j) {
      if (!(surfaces & (uint32_t(1) << j))) {
        continue;
      }
      const uint32_t base = GetSurfaceBase(strip, j);
      if (bases[j] != UINT32_MAX && bases[j] != base) {
        if (j) {
          return false;
        }
        has_same_depth = false;
      }
      bases[j] = base;
    }
    const auto depth_control = GetRegister<reg::RB_DEPTHCONTROL>(strip);
    is_depth_read_only &= !IsResolve(strip) && !depth_control.z_write_enable &&
                          !depth_control.stencil_enable;
  }
  // A resolve for one strip may clear a color surface as depth.
  if (bases[0] == UINT32_MAX ||
      (xe::is_pow2(packet_strips_) &&
       IsResolve(strips_[xe::tzcnt(packet_strips_)]))) {
    return true;
  }
  uint32_t frame_base, frame_tiles;
  if (!GetDepthOfFrame(frame_base, frame_tiles)) {
    return has_same_depth;
  }
  // The later strips may be drawn again, so nothing may change it.
  if (!is_depth_read_only ||
      std::any_of(std::begin(bases) + 1, std::end(bases), [&](uint32_t base) {
        return base != UINT32_MAX && base - frame_base < frame_tiles;
      })) {
    return false;
  }
  depth_of_frame_base_ = frame_base;
  return true;
}

bool StripMerge::GetDepthOfFrame(uint32_t& base_out,
                                 uint32_t& tiles_out) const {
  tiles_out = 0;
  uint32_t first_format = 0;
  for (size_t i = 0; i < strips_.size(); ++i) {
    const Strip& strip = strips_[i];
    const auto surface_info = GetRegister<reg::RB_SURFACE_INFO>(strip);
    const auto depth_info = GetRegister<reg::RB_DEPTH_INFO>(strip);
    const uint32_t tile_height =
        xenos::kEdramTileHeightSamples >>
        uint32_t(surface_info.msaa_samples >= xenos::MsaaSamples::k2X);
    const uint32_t pitch_tiles = xenos::GetSurfacePitchTiles(
        surface_info.surface_pitch, surface_info.msaa_samples, false);
    const uint32_t strip_tiles = strip.place.y / tile_height * pitch_tiles;
    if (!pitch_tiles || strip.place.x || strip.place.y % tile_height ||
        depth_info.depth_base < strip_tiles) {
      return false;
    }
    const uint32_t base = depth_info.depth_base - strip_tiles;
    const uint32_t format = uint32_t(depth_info.depth_format);
    if (!i) {
      base_out = base;
      first_format = format;
    } else if (base != base_out || format != first_format) {
      return false;
    }
    tiles_out = std::max(tiles_out, xe::round_up(frame_.height, tile_height) /
                                        tile_height * pitch_tiles);
  }
  return true;
}

bool StripMerge::IsOverStrips() const {
  const uint32_t surfaces = GetSurfaces(strips_[0]);
  for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
    if ((surfaces & (uint32_t(1) << i)) &&
        render_target_cache_->HasStrips(GetSurfaceBase(strips_[0], i))) {
      return true;
    }
  }
  return false;
}

StripMerge::Placement StripMerge::Clip(Placement placement,
                                       const Rectangle& rectangle) {
  placement.left = std::max(placement.left, int32_t(rectangle.x));
  placement.top = std::max(placement.top, int32_t(rectangle.y));
  placement.right =
      std::min(placement.right, int32_t(rectangle.x + rectangle.width));
  placement.bottom =
      std::min(placement.bottom, int32_t(rectangle.y + rectangle.height));
  return placement;
}

StripMerge::Placement StripMerge::GetPlacement(const Strip& strip) const {
  auto offset = GetRegister<reg::PA_SC_WINDOW_OFFSET>(strip);
  auto scissor_tl = GetRegister<reg::PA_SC_WINDOW_SCISSOR_TL>(strip);
  auto scissor_br = GetRegister<reg::PA_SC_WINDOW_SCISSOR_BR>(strip);
  const int32_t x = int32_t(strip.place.x), y = int32_t(strip.place.y);
  Placement placement = {x, y};
  if (GetRegister<reg::PA_SU_SC_MODE_CNTL>(strip).vtx_window_offset_enable) {
    placement.vertex_offset_x += offset.window_x_offset;
    placement.vertex_offset_y += offset.window_y_offset;
  }
  if (scissor_tl.window_offset_disable) {
    offset.value = 0;
  }
  placement.left = int32_t(scissor_tl.tl_x) + offset.window_x_offset + x;
  placement.top = int32_t(scissor_tl.tl_y) + offset.window_y_offset + y;
  placement.right = int32_t(scissor_br.br_x) + offset.window_x_offset + x;
  placement.bottom = int32_t(scissor_br.br_y) + offset.window_y_offset + y;
  return Clip(placement,
              {strip.place.x, strip.place.y, strip_.width, strip_.height});
}

bool StripMerge::IssueFor(uint32_t strips, const std::function<bool()>& issue) {
  drawn_strips_ = strips;
  render_target_cache_->SelectStrip(xe::tzcnt(strips));
  const bool succeeded = issue();
  render_target_cache_->SelectStrip(0);
  drawn_strips_ = UINT32_MAX;
  return succeeded;
}

bool StripMerge::IssueAt(const Placement& placement, uint32_t strips,
                         const std::function<bool()>& issue) {
  uint32_t* const registers[] = {
      &register_file_[XE_GPU_REG_PA_SU_SC_MODE_CNTL],
      &register_file_[XE_GPU_REG_RB_SURFACE_INFO],
      &register_file_[XE_GPU_REG_PA_SC_WINDOW_OFFSET],
      &register_file_[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_TL],
      &register_file_[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR],
      &register_file_[XE_GPU_REG_RB_DEPTH_INFO]};
  uint32_t old_values[xe::countof(registers)];
  for (size_t i = 0; i < xe::countof(registers); ++i) {
    old_values[i] = *registers[i];
  }
  auto mode = register_file_.Get<reg::PA_SU_SC_MODE_CNTL>();
  mode.vtx_window_offset_enable = 1;
  *registers[0] = mode.value;
  auto surface_info = register_file_.Get<reg::RB_SURFACE_INFO>();
  surface_pitch_ = surface_info.surface_pitch;
  if (frame_.width > strip_.width) {
    surface_info.surface_pitch = std::max(surface_pitch_, frame_.width);
  }
  *registers[1] = surface_info.value;
  reg::PA_SC_WINDOW_OFFSET offset = {};
  offset.window_x_offset = placement.vertex_offset_x;
  offset.window_y_offset = placement.vertex_offset_y;
  *registers[2] = offset.value;
  reg::PA_SC_WINDOW_SCISSOR_TL scissor_tl = {};
  scissor_tl.tl_x = placement.left;
  scissor_tl.tl_y = placement.top;
  scissor_tl.window_offset_disable = 1;
  *registers[3] = scissor_tl.value;
  reg::PA_SC_WINDOW_SCISSOR_BR scissor_br = {};
  scissor_br.br_x = placement.right;
  scissor_br.br_y = placement.bottom;
  *registers[4] = scissor_br.value;
  if (is_depth_of_frame()) {
    auto depth_info = register_file_.Get<reg::RB_DEPTH_INFO>();
    depth_info.depth_base = depth_of_frame_base_;
    *registers[5] = depth_info.value;
  }
  is_drawing_merged_ = true;
  const bool succeeded = IssueFor(strips, issue);
  is_drawing_merged_ = false;
  for (size_t i = 0; i < xe::countof(registers); ++i) {
    *registers[i] = old_values[i];
  }
  return succeeded;
}

}  // namespace gpu
}  // namespace xe
