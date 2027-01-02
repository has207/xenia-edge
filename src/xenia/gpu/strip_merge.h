/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_STRIP_MERGE_H_
#define XENIA_GPU_STRIP_MERGE_H_

#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "xenia/base/math.h"
#include "xenia/base/memory.h"
#include "xenia/base/ring_buffer.h"
#include "xenia/base/string_buffer.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/xenos.h"

namespace xe {
namespace gpu {

class CommandProcessor;
class RenderTargetCache;
class Shader;

// A frame that doesn't fit in the EDRAM is drawn in strips: the game sends the
// same commands once per strip, and each packet has a mask of the strips it is
// for. This draws the whole frame while the first strip runs, then skips the
// draws of the others.
//
// - A draw that is the same for all strips is done once for the whole frame.
// - Other draws, and resolves, are done strip by strip with the registers of
//   each strip. The first of each strip is done, then the second of each, so
//   that one render pass does for all strips.
// - If that isn't possible, the strips are drawn one after the other as usual.
class StripMerge {
 public:
  struct Rectangle {
    uint32_t x, y, width, height;
    bool operator==(const Rectangle& other) const = default;
  };

  // RB_SURFACE_INFO, RB_COLOR_INFO and RB_DEPTH_INFO.
  using Surfaces = std::array<uint32_t, 3>;

  StripMerge(CommandProcessor& command_processor, RegisterFile& register_file)
      : command_processor_(command_processor), register_file_(register_file) {}

  // Null if the render target cache can't merge strips.
  void SetRenderTargetCache(RenderTargetCache* render_target_cache);

  void OnBinSelect(uint64_t bin_select, bool is_tracing);
  void EndPass();
  bool in_pass() const { return !strips_.empty(); }
  bool is_tracking() const { return mode_ != Mode::kOff && !strip_index_; }

  // Returns whether to run the packet. The reader is after its header.
  bool BeginPacket(uint32_t packet, uint64_t bin_mask, RingBuffer reader);
  // Returns the strips to restore in EndIndirectBuffer.
  uint32_t BeginIndirectBuffer(uint32_t address, uint32_t length);
  void EndIndirectBuffer(uint32_t running_strips) {
    running_strips_ = running_strips;
    --buffer_depth_;
  }
  // Calls issue for a draw or a resolve, once or for each strip.
  bool Draw(const std::function<bool()>& issue);

  bool is_skipping_strip() const {
    return is_strip_drawn() && buffer_depth_ != select_depth_;
  }

  // Whether the current draw goes to the images of the whole frame.
  bool is_drawing_merged() const { return is_drawing_merged_; }
  uint32_t surface_pitch() const { return surface_pitch_; }
  // Whether the current draw covers the frame, not only a strip.
  bool is_drawing_frame() const { return is_drawing_frame_; }
  // Whether the merged draw only tests against the depth in the EDRAM, which
  // was drawn for the whole frame before the strips.
  bool is_depth_of_frame() const { return depth_of_frame_base_ != UINT32_MAX; }
  // Bits of the strips that the current draw or resolve is for.
  uint32_t drawn_strips() const { return drawn_strips_; }
  bool is_resolving_strip() const { return resolving_strip_ != UINT32_MAX; }
  uint32_t resolving_strip() const { return resolving_strip_; }
  bool are_later_strips_run() const { return later_strips_run_; }
  bool is_resolved_again() const {
    return is_resolving_strip() && resolving_strip_ && later_strips_run_;
  }
  // Draws the later strips too, as what the first drew for them may be wrong.
  void RunLaterStrips() { later_strips_run_ = true; }
  // Also stops merging for some passes.
  void Fail(const char* reason);

 private:
  enum class Mode {
    kOff,
    // The places of the strips are known, but nothing has been drawn.
    kReady,
    kMerge,
  };

  struct ActiveShader {
    Shader* shader;
    uint32_t ucode_address = 0;
    bool operator==(const ActiveShader& other) const {
      return shader == other.shader;
    }
  };

  // Values of some registers, quick to go through if they are few.
  class RegisterValues {
   public:
    const uint32_t* Find(uint32_t index) const {
      return (words_[index / 64] >> (index % 64)) & 1 ? &values_[index]
                                                      : nullptr;
    }
    // Keeps the value if there is one.
    void TrySet(uint32_t index, uint32_t value) {
      const uint64_t bit = uint64_t(1) << (index % 64);
      if (words_[index / 64] & bit) {
        return;
      }
      if (values_.empty()) {
        values_.resize(RegisterFile::kRegisterCount);
      }
      words_[index / 64] |= bit;
      used_words_[index / 64 / 64] |= uint64_t(1) << (index / 64 % 64);
      values_[index] = value;
    }
    void Erase(uint32_t first, uint32_t end) {
      for (uint32_t next; first < end; first = next) {
        next = std::min((first / 64 + 1) * 64, end);
        uint64_t& word = words_[first / 64];
        word &= ~((UINT64_MAX >> (64 - (next - first))) << (first % 64));
        if (!word) {
          used_words_[first / 64 / 64] &= ~(uint64_t(1) << (first / 64 % 64));
        }
      }
    }
    void Clear() {
      EraseIf([](uint32_t, uint32_t) { return true; });
    }
    template <typename Function>
    void ForEach(Function function) {
      EraseIf([&](uint32_t index, uint32_t& value) {
        function(index, value);
        return false;
      });
    }
    template <typename Predicate>
    void EraseIf(Predicate predicate) {
      for (uint32_t i = 0; i < used_words_.size(); ++i) {
        for (uint64_t words = used_words_[i]; words; words &= words - 1) {
          const uint32_t word_index = i * 64 + xe::tzcnt(words);
          uint64_t& word = words_[word_index];
          for (uint64_t bits = word; bits; bits &= bits - 1) {
            const uint32_t index = word_index * 64 + xe::tzcnt(bits);
            if (predicate(index, values_[index])) {
              word &= ~(bits & (~bits + 1));
            }
          }
          if (!word) {
            used_words_[i] &= ~(words & (~words + 1));
          }
        }
      }
    }

   private:
    static constexpr size_t kWordCount =
        (RegisterFile::kRegisterCount + 63) / 64;
    std::array<uint64_t, kWordCount> words_ = {};
    // Bits of the words that aren't 0.
    std::array<uint64_t, (kWordCount + 63) / 64> used_words_ = {};
    std::vector<uint32_t> values_;
  };

  struct Strip {
    uint32_t bins;
    // In the frame.
    Rectangle place = {};
    // Only those different from the register file.
    RegisterValues registers;
    // Vertex and pixel, only those different from the active ones.
    std::array<std::optional<ActiveShader>, 2> shaders;
  };
  // An indirect buffer that the first strip has run.
  struct Buffer {
    uint32_t address, length;
    uint32_t selected_bins;
    uint32_t drawn_strips = 0;
  };
  // A draw or a resolve of one strip, waiting for those of the others.
  struct HeldDraw {
    uint32_t strip;
    bool is_resolve;
    uint32_t depth_of_frame_base;
    // Those in kDrawRegisters.
    std::vector<uint32_t> registers;
    ActiveShader shaders[2];
    std::function<bool()> issue;
  };
  // Where a strip draws in the frame, in pixels.
  struct Placement {
    int32_t vertex_offset_x, vertex_offset_y;
    int32_t left, top, right, bottom;
    bool operator==(const Placement& other) const = default;
    bool IsEmpty() const { return left >= right || top >= bottom; }
  };

  bool is_first_strip_merged() const {
    return mode_ == Mode::kMerge && !strip_index_ && !has_failed_;
  }

  uint32_t ToBins(uint32_t first_strip_bins, const Strip& strip) const;
  uint32_t GetStrips(uint64_t bin_mask) const;
  uint32_t GetRegister(const Strip& strip, uint32_t index) const {
    const uint32_t* const value = strip.registers.Find(index);
    return value ? *value : register_file_[index];
  }
  template <typename T>
  T GetRegister(const Strip& strip) const {
    return xe::memory::Reinterpret<T>(GetRegister(strip, T::register_index));
  }
  // The index is 0 for the vertex and 1 for the pixel shader.
  ActiveShader GetActiveShader(uint32_t index) const;
  ActiveShader GetActiveShader(const Strip& strip, uint32_t index) const {
    return strip.shaders[index].value_or(GetActiveShader(index));
  }
  // Exchanges the registers and shaders with those of the strip.
  void SwapState(Strip& strip);
  void RestoreFirstStrip();
  // Drops what the later strips have the same as the first.
  void DropSameState();
  // Leaves the reader at the values.
  bool GetRegistersWritten(uint32_t packet, RingBuffer& reader,
                           uint32_t& first_out, uint32_t& count_out) const;
  // Whether the values are the offset of a strip, for pixel shaders to get the
  // position in the frame. When merged, that of the first strip suits all.
  bool IsPlaceOfStrip(RingBuffer reader, uint32_t count) const;
  void SetPlaceOfStrip(RingBuffer reader, uint32_t first);
  bool is_strip_drawn() const {
    return mode_ == Mode::kMerge && strip_index_ && !later_strips_run_;
  }

  void EndStrip();
  // Whether the buffer, or the end if null, is the next that the first strip
  // has drawn for this one. Moves the index past it.
  bool FindBuffer(uint32_t strip, size_t& index,
                  const Buffer* buffer = nullptr) const;
  // Whether the buffers submitted for the strip are those already drawn for it.
  bool HasDrawnStrip(uint32_t strip, uint32_t strip_bits) const;
  // The strip was skipped, but what came later was different.
  void FailLate();
  bool BeginMerging();
  bool IsWindowOfFrame(const Strip& strip) const;
  // Whether the strips of the packet only differ in the window.
  bool AreAlike(bool is_resolve);
  // Bits of the surfaces used with the registers of the strip, 0 is depth.
  uint32_t GetSurfaces(const Strip& strip) const;
  uint32_t GetSurfaceBase(const Strip& strip, uint32_t surface) const;
  // Whether what the strips of the packet start with is known. The registers of
  // the other strips may be from before they change surfaces.
  bool AreSurfacesKnown();
  // Whether the depth of each strip is its own part of that of the frame.
  bool GetDepthOfFrame(uint32_t& base_out, uint32_t& tiles_out) const;
  // Whether the draw is to surfaces that hold strips.
  bool IsOverStrips() const;
  static Placement Clip(Placement placement, const Rectangle& rectangle);
  Placement GetPlacement(const Strip& strip) const;
  bool IsResolve(const Strip& strip) const;
  // Returns whether the draw waits for those of the other strips.
  bool HoldDraw(const std::function<bool()>& issue);
  void IssueHeldDraws();
  bool DrawStrips(bool is_resolve, bool is_same_draw,
                  const std::function<bool(uint32_t strip)>& issue_strip);
  // After merging has failed.
  bool IssueFirstStrip(const std::function<bool(uint32_t strip)>& issue_strip);
  bool IssueFor(uint32_t strips, const std::function<bool()>& issue);
  bool IssueAt(const Placement& placement, uint32_t strips,
               const std::function<bool()>& issue);

  CommandProcessor& command_processor_;
  RegisterFile& register_file_;
  RenderTargetCache* render_target_cache_ = nullptr;
  StringBuffer ucode_disasm_buffer_;

  std::vector<Strip> strips_;
  uint32_t strip_index_ = 0;
  uint32_t selected_bins_ = 0;
  uint32_t first_bins_ = 0;
  bool is_z_pass_ = false;
  // Run by the first strip.
  std::vector<Buffer> buffers_;
  uint32_t buffer_depth_ = 0;
  uint32_t select_depth_ = 0;
  // Index of the one expected next in the current strip.
  size_t next_buffer_ = 0;
  // Which strips have resolved to each address.
  std::map<uint32_t, uint32_t> resolve_strips_;
  std::vector<HeldDraw> held_draws_;
  // Kept for the memory.
  std::vector<Strip> held_strips_;
  // Bits of the strips the indirect buffer and the packet are for.
  uint32_t running_strips_ = UINT32_MAX;
  uint32_t packet_strips_ = 0;

  Mode mode_ = Mode::kOff;
  bool has_failed_ = false;
  // Since then, only strips submitted completely are skipped.
  bool has_failed_late_ = false;
  bool later_strips_run_ = false;
  uint32_t drawn_strips_ = UINT32_MAX;
  uint32_t resolving_strip_ = UINT32_MAX;
  bool is_drawing_merged_ = false;
  bool is_drawing_frame_ = false;
  uint32_t depth_of_frame_base_ = UINT32_MAX;
  uint32_t surface_pitch_ = 0;
  Rectangle strip_ = {};
  Rectangle frame_ = {};
  uint32_t paused_passes_ = 0;
};

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_STRIP_MERGE_H_
