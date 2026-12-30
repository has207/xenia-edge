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

#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/render_target_cache.h"
#include "xenia/gpu/shader.h"

namespace xe {
namespace gpu {

// Bin select bits of Direct3D's tiling.
constexpr uint32_t kFirstStripBit = uint32_t(1) << 31;
constexpr uint32_t kStripBits = kFirstStripBit - 1;

constexpr uint32_t kPausePasses = 60;

// The first of those that draws use.
constexpr uint32_t kFirstHeldRegister = 0x2000;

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
  if (render_target_cache_ && !is_tracing && (bin_select & kFirstStripBit) &&
      strip_bits && strip_bits != kStripBits) {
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

uint32_t StripMerge::GetRegister(const Strip& strip, uint32_t index) const {
  auto it = strip.registers.find(index);
  return it != strip.registers.end() ? it->second : register_file_[index];
}

void StripMerge::SwapState(Strip& strip) {
  for (auto& [index, value] : strip.registers) {
    const uint32_t old_value = register_file_[index];
    if (old_value != value) {
      command_processor_.WriteRegister(index, value);
      value = old_value;
    }
  }
  for (auto& [type, shader] : strip.shaders) {
    const ActiveShader old_shader = GetActiveShader(type);
    if (xenos::ShaderType(type) == xenos::ShaderType::kVertex) {
      command_processor_.active_vertex_shader_ = shader.shader;
      command_processor_.active_vertex_shader_ucode_address_ =
          shader.ucode_address;
    } else {
      command_processor_.active_pixel_shader_ = shader.shader;
    }
    shader = old_shader;
  }
}

void StripMerge::RestoreFirstStrip() {
  Strip& first_strip = strips_[0];
  for (size_t i = 1; i < strips_.size(); ++i) {
    for (const auto& [index, value] : first_strip.registers) {
      strips_[i].registers.try_emplace(index, register_file_[index]);
    }
    for (const auto& [type, shader] : first_strip.shaders) {
      strips_[i].shaders.try_emplace(type, GetActiveShader(type));
    }
  }
  SwapState(first_strip);
  first_strip.registers.clear();
  first_strip.shaders.clear();
}

StripMerge::ActiveShader StripMerge::GetActiveShader(uint32_t type) const {
  if (xenos::ShaderType(type) != xenos::ShaderType::kVertex) {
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
    for (size_t i = 0; i < strips_.size(); ++i) {
      std::map<uint32_t, uint32_t>& registers = strips_[i].registers;
      if (packet_strips_ & (uint32_t(1) << i)) {
        registers.erase(registers.lower_bound(first),
                        registers.lower_bound(first + count));
      } else if (!is_place) {
        for (uint32_t j = first; j < first + count; ++j) {
          registers.try_emplace(j, register_file_[j]);
        }
      }
    }
    return !is_place;
  }
  switch (opcode) {
    case xenos::PM4_IM_LOAD:
    case xenos::PM4_IM_LOAD_IMMEDIATE: {
      const uint32_t type = reader.ReadAndSwap<uint32_t>() & 0x3;
      for (size_t i = 0; packet_strips_ && i < strips_.size(); ++i) {
        if (packet_strips_ & (uint32_t(1) << i)) {
          strips_[i].shaders.erase(type);
        } else {
          strips_[i].shaders.try_emplace(type, GetActiveShader(type));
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
  auto issue_unmerged = [&]() { return !(packet_strips_ & 1) || issue(); };
  // Merging starts with the first draw for several strips. Before it, the first
  // strip may draw other things, such as shadows.
  if (mode_ == Mode::kReady && strips_.size() > 1 && packet_strips_ != 1) {
    mode_ = BeginMerging() ? Mode::kMerge : Mode::kOff;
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

  if (xe::is_pow2(packet_strips_) && HoldDraw(issue)) {
    return true;
  }
  IssueHeldDraws();
  if (has_failed_) {
    return issue_unmerged();
  }
  bool succeeded = true;
  if (xe::is_pow2(packet_strips_)) {
    Strip& strip = strips_[xe::tzcnt(packet_strips_)];
    SwapState(strip);
    is_drawing_frame_ = IsWindowOfFrame();
    if (is_drawing_frame_) {
      render_target_cache_->ClearStrips();
      // Drawn once, over what all strips have drawn.
      succeeded = issue();
    }
    SwapState(strip);
    if (std::exchange(is_drawing_frame_, false)) {
      return succeeded;
    }
  }
  return DrawStrips(IsResolve(), true, [&](uint32_t strip) { return issue(); });
}

bool StripMerge::IsResolve() const {
  return register_file_.Get<reg::RB_MODECONTROL>().edram_mode ==
         xenos::EdramMode::kCopy;
}

bool StripMerge::HoldDraw(const std::function<bool()>& issue) {
  const uint32_t index = xe::tzcnt(packet_strips_);
  Strip& strip = strips_[index];
  const uint32_t resolve_dest =
      GetRegister(strip, XE_GPU_REG_RB_COPY_DEST_BASE);
  SwapState(strip);
  const bool is_resolve = IsResolve();
  const bool is_held =
      !IsWindowOfFrame() && !command_processor_.IsVIZPredicateArmed() &&
      (!is_resolve ||
       resolve_strips_.try_emplace(resolve_dest, index).first->second == index);
  if (is_held) {
    held_draws_.push_back(
        {index,
         is_resolve,
         {register_file_.values + kFirstHeldRegister,
          register_file_.values + RegisterFile::kRegisterCount},
         {GetActiveShader(0), GetActiveShader(1)},
         issue});
  }
  SwapState(strip);
  return is_held;
}

void StripMerge::IssueHeldDraws() {
  if (held_draws_.empty()) {
    return;
  }
  RestoreFirstStrip();
  const std::vector<HeldDraw> draws = std::exchange(held_draws_, {});
  const std::vector<Strip> old_strips = strips_;
  const uint32_t old_packet_strips = packet_strips_;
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
          (first_draw && first_draw->is_resolve != draws[next].is_resolve)) {
        continue;
      }
      const HeldDraw& draw = draws[next++];
      strip_draws[i] = &draw;
      if (!first_draw) {
        first_draw = &draw;
      }
      packet_strips_ |= uint32_t(1) << i;
      strips_[i].registers.clear();
      for (uint32_t j = 0; j < draw.registers.size(); ++j) {
        const uint32_t register_index = kFirstHeldRegister + j;
        if (register_file_[register_index] != draw.registers[j]) {
          strips_[i].registers.emplace(register_index, draw.registers[j]);
        }
      }
      strips_[i].shaders = {{0, draw.shaders[0]}, {1, draw.shaders[1]}};
    }
    if (!packet_strips_) {
      break;
    }
    if (!has_failed_) {
      DrawStrips(first_draw->is_resolve, false,
                 [&](uint32_t strip) { return strip_draws[strip]->issue(); });
    } else {
      IssueFirstStrip(
          [&](uint32_t strip) { return strip_draws[strip]->issue(); });
    }
  }
  strips_ = old_strips;
  packet_strips_ = old_packet_strips;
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
    SwapState(strip);
    placements[i] = GetPlacement(strip);
    SwapState(strip);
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
  if (is_same_draw && is_alike && is_same_window &&
      packet_strips_ + 1 == uint32_t(1) << strips_.size() &&
      !IsOverStrips(is_resolve)) {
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

bool StripMerge::IsWindowOfFrame() const {
  auto offset = register_file_.Get<reg::PA_SC_WINDOW_OFFSET>();
  auto scissor_tl = register_file_.Get<reg::PA_SC_WINDOW_SCISSOR_TL>();
  auto scissor_br = register_file_.Get<reg::PA_SC_WINDOW_SCISSOR_BR>();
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
  return render_target_cache_->BeginStripMerge(places);
}

bool StripMerge::AreAlike(bool is_resolve) {
  Shader* const shaders[] = {command_processor_.active_vertex_shader_,
                             command_processor_.active_pixel_shader_};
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
  const Strip& first_strip = strips_[xe::tzcnt(packet_strips_)];
  for (size_t i = 0; i < strips_.size(); ++i) {
    const Strip& strip = strips_[i];
    if (!(packet_strips_ & (uint32_t(1) << i))) {
      continue;
    }
    if (strip.shaders != first_strip.shaders) {
      return false;
    }
    for (const Strip* values : {&first_strip, &strip}) {
      for (const auto& [index, value] : values->registers) {
        if (GetRegister(first_strip, index) != GetRegister(strip, index) &&
            is_read(index)) {
          return false;
        }
      }
    }
  }
  return true;
}

bool StripMerge::IsOverStrips(bool is_resolve) const {
  bool uses_depth;
  uint32_t color_mask = register_file_[XE_GPU_REG_RB_COLOR_MASK];
  if (is_resolve) {
    auto copy_control = register_file_.Get<reg::RB_COPY_CONTROL>();
    const uint32_t source = copy_control.copy_src_select;
    const bool is_color = source < xenos::kMaxColorRenderTargets;
    uses_depth = !is_color || copy_control.depth_clear_enable;
    color_mask = is_color ? uint32_t(0b1111) << (4 * source) : 0;
  } else {
    auto depth_control = register_file_.Get<reg::RB_DEPTHCONTROL>();
    uses_depth = depth_control.z_enable || depth_control.stencil_enable;
  }
  if (uses_depth && render_target_cache_->HasStrips(
                        register_file_.Get<reg::RB_DEPTH_INFO>().depth_base)) {
    return true;
  }
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (((color_mask >> (4 * i)) & 0b1111) &&
        render_target_cache_->HasStrips(
            register_file_
                .Get<reg::RB_COLOR_INFO>(
                    reg::RB_COLOR_INFO::rt_register_indices[i])
                .color_base)) {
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
  auto offset = register_file_.Get<reg::PA_SC_WINDOW_OFFSET>();
  auto scissor_tl = register_file_.Get<reg::PA_SC_WINDOW_SCISSOR_TL>();
  auto scissor_br = register_file_.Get<reg::PA_SC_WINDOW_SCISSOR_BR>();
  const int32_t x = int32_t(strip.place.x), y = int32_t(strip.place.y);
  Placement placement = {x, y};
  if (register_file_.Get<reg::PA_SU_SC_MODE_CNTL>().vtx_window_offset_enable) {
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
      &register_file_[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR]};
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
