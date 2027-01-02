/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2015 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/shader_translator.h"

#include <algorithm>
#include <cstdarg>
#include <optional>

#include "xenia/base/logging.h"
#include "xenia/gpu/gpu_flags.h"

namespace xe {
namespace gpu {

using namespace ucode;

// The Xbox 360 GPU is effectively an Adreno A200:
// https://github.com/freedreno/freedreno/wiki/A2XX-Shader-Instruction-Set-Architecture
//
// A lot of this information is derived from the freedreno drivers, AMD's
// documentation, publicly available Xbox presentations (from GDC/etc), and
// other reverse engineering.
//
// Naming has been matched as closely as possible to the real thing by using the
// publicly available XNA Game Studio shader assembler.
// You can find a tool for exploring this under tools/shader-playground/,
// allowing interative assembling/disassembling of shader code.
//
// Though the 360's GPU is similar to the Adreno r200, the microcode format is
// slightly different. Though this is a great guide it cannot be assumed it
// matches the 360 in all areas:
// https://github.com/freedreno/freedreno/blob/master/util/disasm-a2xx.c
//
// Lots of naming comes from the disassembly spit out by the XNA GS compiler
// and dumps of d3dcompiler and games: https://pastebin.com/i4kAv7bB

void Shader::AnalyzeUcode(StringBuffer& ucode_disasm_buffer) {
  if (is_ucode_analyzed_) {
    return;
  }

  // Control flow instructions come paired in blocks of 3 dwords and all are
  // listed at the top of the ucode.
  // Each control flow instruction is executed sequentially until the final
  // ending instruction.
  // Gather the upper bound of the control flow instructions, and label
  // addresses, which are needed for disassembly.
  cf_pair_index_bound_ = uint32_t(ucode_data_.size() / 3);
  // Jumps back (source, target) for finding what may reenter a label.
  std::vector<std::pair<uint32_t, uint32_t>> backward_jumps;
  for (uint32_t i = 0; i < cf_pair_index_bound_; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_data_.data() + i * 3, cf_ab);
    for (uint32_t j = 0; j < 2; ++j) {
      // Guess how long the control flow program is by scanning for the first
      // kExec-ish and instruction and using its address as the upper bound.
      // This is what freedreno does.
      const ControlFlowInstruction& cf = cf_ab[j];
      if (IsControlFlowOpcodeExec(cf.opcode())) {
        cf_pair_index_bound_ =
            std::min(cf_pair_index_bound_, cf.exec.address());
      }
      switch (cf.opcode()) {
        case ControlFlowOpcode::kCondCall:
          label_addresses_.insert(cf.cond_call.address());
          // The instruction after the call is the subroutine return point, so
          // it must be a label that ret can jump back to.
          label_addresses_.insert(i * 2 + j + 1);
          uses_subroutine_calls_ = true;
          break;
        case ControlFlowOpcode::kCondJmp:
          label_addresses_.insert(cf.cond_jmp.address());
          if (cf.cond_jmp.address() <= i * 2 + j) {
            backward_jumps.emplace_back(i * 2 + j, cf.cond_jmp.address());
          }
          break;
        case ControlFlowOpcode::kLoopStart:
          label_addresses_.insert(cf.loop_start.address());
          break;
        case ControlFlowOpcode::kLoopEnd:
          label_addresses_.insert(cf.loop_end.address());
          if (cf.loop_end.address() <= i * 2 + j) {
            backward_jumps.emplace_back(i * 2 + j, cf.loop_end.address());
          }
          break;
        default:
          break;
      }
    }
  }

  // In straight-line control flow, an instruction executes after only the ones
  // preceding it.
  r0_x_may_be_written_ = !backward_jumps.empty() || uses_subroutine_calls_;

  // Disassemble and gather information.
  ucode_disasm_buffer.Reset();
  VertexFetchInstruction previous_vfetch_full;
  std::memset(&previous_vfetch_full, 0, sizeof(previous_vfetch_full));
  uint32_t unique_texture_bindings = 0;
  cf_register_components_written_.assign(cf_pair_index_bound_ * 2, 0);
  // Execs before any jump, call, loop, return or end run on every path.
  bool cf_on_every_path = true;
  for (uint32_t i = 0; i < cf_pair_index_bound_; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_data_.data() + i * 3, cf_ab);
    for (uint32_t j = 0; j < 2; ++j) {
      uint32_t cf_index = i * 2 + j;
      if (label_addresses_.find(cf_index) != label_addresses_.end()) {
        ucode_disasm_buffer.AppendFormat("                label L{}\n",
                                         cf_index);
      }
      ucode_disasm_buffer.AppendFormat("/* {:4d}.{} */ ", i, j);

      const ControlFlowInstruction& cf = cf_ab[j];
      uint32_t bool_constant_index = UINT32_MAX;
      switch (cf.opcode()) {
        case ControlFlowOpcode::kNop:
          ucode_disasm_buffer.Append("      cnop\n");
          break;
        case ControlFlowOpcode::kExec:
        case ControlFlowOpcode::kExecEnd: {
          ParsedExecInstruction instr;
          ParseControlFlowExec(cf.exec, cf_index, instr);
          GatherExecInformation(instr, cf_on_every_path, previous_vfetch_full,
                                unique_texture_bindings, ucode_disasm_buffer);
        } break;
        case ControlFlowOpcode::kCondExec:
        case ControlFlowOpcode::kCondExecEnd:
        case ControlFlowOpcode::kCondExecPredClean:
        case ControlFlowOpcode::kCondExecPredCleanEnd: {
          bool_constant_index = cf.cond_exec.bool_address();
          ParsedExecInstruction instr;
          ParseControlFlowCondExec(cf.cond_exec, cf_index, instr);
          GatherExecInformation(instr, false, previous_vfetch_full,
                                unique_texture_bindings, ucode_disasm_buffer);
        } break;
        case ControlFlowOpcode::kCondExecPred:
        case ControlFlowOpcode::kCondExecPredEnd: {
          ParsedExecInstruction instr;
          ParseControlFlowCondExecPred(cf.cond_exec_pred, cf_index, instr);
          GatherExecInformation(instr, false, previous_vfetch_full,
                                unique_texture_bindings, ucode_disasm_buffer);
        } break;
        case ControlFlowOpcode::kLoopStart: {
          ParsedLoopStartInstruction instr;
          ParseControlFlowLoopStart(cf.loop_start, cf_index, instr);
          instr.Disassemble(&ucode_disasm_buffer);
          constant_register_map_.loop_bitmap |= uint32_t(1)
                                                << instr.loop_constant_index;
        } break;
        case ControlFlowOpcode::kLoopEnd: {
          ParsedLoopEndInstruction instr;
          ParseControlFlowLoopEnd(cf.loop_end, cf_index, instr);
          instr.Disassemble(&ucode_disasm_buffer);
          constant_register_map_.loop_bitmap |= uint32_t(1)
                                                << instr.loop_constant_index;
        } break;
        case ControlFlowOpcode::kCondCall: {
          ParsedCallInstruction instr;
          ParseControlFlowCondCall(cf.cond_call, cf_index, instr);
          instr.Disassemble(&ucode_disasm_buffer);
          if (instr.type == ParsedCallInstruction::Type::kConditional) {
            bool_constant_index = instr.bool_constant_index;
          }
        } break;
        case ControlFlowOpcode::kReturn: {
          ParsedReturnInstruction instr;
          ParseControlFlowReturn(cf.ret, cf_index, instr);
          instr.Disassemble(&ucode_disasm_buffer);
        } break;
        case ControlFlowOpcode::kCondJmp: {
          ParsedJumpInstruction instr;
          ParseControlFlowCondJmp(cf.cond_jmp, cf_index, instr);
          instr.Disassemble(&ucode_disasm_buffer);
          if (instr.type == ParsedJumpInstruction::Type::kConditional) {
            bool_constant_index = instr.bool_constant_index;
          }
        } break;
        case ControlFlowOpcode::kAlloc: {
          ParsedAllocInstruction instr;
          ParseControlFlowAlloc(cf.alloc, cf_index,
                                type() == xenos::ShaderType::kVertex, instr);
          instr.Disassemble(&ucode_disasm_buffer);
        } break;
        case ControlFlowOpcode::kMarkVsFetchDone:
          break;
        default:
          assert_unhandled_case(cf.opcode);
          break;
      }
      if (bool_constant_index != UINT32_MAX) {
        constant_register_map_.bool_bitmap[bool_constant_index / 32] |=
            uint32_t(1) << (bool_constant_index % 32);
      }
      switch (cf.opcode()) {
        case ControlFlowOpcode::kLoopStart:
        case ControlFlowOpcode::kLoopEnd:
        case ControlFlowOpcode::kCondCall:
        case ControlFlowOpcode::kReturn:
        case ControlFlowOpcode::kCondJmp:
          cf_on_every_path = false;
          break;
        default:
          if (DoesControlFlowOpcodeEndShader(cf.opcode())) {
            cf_on_every_path = false;
          }
          break;
      }
    }
  }
  ucode_disassembly_ = ucode_disasm_buffer.to_string();

  // A label jumped back to may be reentered after anything within the span of
  // the jumps back overlapping it. With subroutines, anything may be executed
  // before returning to a label.
  auto get_components_written = [this](uint32_t first, uint32_t last) {
    uint64_t components_written = 0;
    for (uint32_t cf_index = first; cf_index <= last; ++cf_index) {
      components_written |= cf_register_components_written_[cf_index];
    }
    return components_written;
  };
  uint32_t cf_index_count = cf_pair_index_bound_ * 2;
  reentered_label_register_components_written_.assign(cf_index_count, 0);
  std::set<uint32_t> reentered_labels;
  for (const auto& backward_jump : backward_jumps) {
    reentered_labels.insert(backward_jump.second);
  }
  if (uses_subroutine_calls_) {
    reentered_labels = label_addresses_;
  }
  for (uint32_t label : reentered_labels) {
    if (label >= cf_index_count) {
      continue;
    }
    uint32_t span_first = label, span_last = label;
    if (uses_subroutine_calls_) {
      span_first = 0;
      span_last = cf_index_count - 1;
    } else {
      bool span_extended;
      do {
        span_extended = false;
        for (const auto& backward_jump : backward_jumps) {
          if (backward_jump.second <= span_last &&
              backward_jump.first >= span_first &&
              (backward_jump.first > span_last ||
               backward_jump.second < span_first)) {
            span_first = std::min(span_first, backward_jump.second);
            span_last = std::max(span_last, backward_jump.first);
            span_extended = true;
          }
        }
      } while (span_extended);
    }
    reentered_label_register_components_written_[label] =
        get_components_written(span_first,
                               std::min(span_last, cf_index_count - 1));
  }

  if (constant_register_map_.float_dynamic_addressing) {
    // All potentially can be referenced.
    constant_register_map_.float_count = 256;
    memset(constant_register_map_.float_bitmap, UINT8_MAX,
           sizeof(constant_register_map_.float_bitmap));
  } else {
    constant_register_map_.float_count = 0;
    for (int i = 0; i < 4; ++i) {
      // Each bit indicates a vec4 (4 floats).
      constant_register_map_.float_count +=
          xe::bit_count(constant_register_map_.float_bitmap[i]);
    }
  }

  if (!cf_memexport_info_.empty()) {
    // Gather potentially "dirty" memexport elements before each control flow
    // instruction. `alloc` (any, not only `export`) flushes the previous memory
    // export. On the guest GPU, yielding / serializing also terminates memory
    // exports, but for simplicity disregarding that, as that functionally does
    // nothing compared to flushing the previous memory export only at `alloc`
    // or even only specifically at `alloc export`, Microsoft's validator checks
    // if eM# aren't written after a `serialize`.
    std::vector<uint32_t> successor_stack;
    for (uint32_t i = 0; i < cf_pair_index_bound_; ++i) {
      ControlFlowInstruction eM_writing_cf_ab[2];
      UnpackControlFlowInstructions(ucode_data_.data() + i * 3,
                                    eM_writing_cf_ab);
      for (uint32_t j = 0; j < 2; ++j) {
        uint32_t eM_writing_cf_index = i * 2 + j;
        uint32_t eM_written_by_cf_instr =
            cf_memexport_info_[eM_writing_cf_index]
                .eM_potentially_written_by_exec;
        if (eM_writing_cf_ab[j].opcode() == ControlFlowOpcode::kCondCall) {
          // Until subroutine calls are handled accurately, assume that all eM#
          // have potentially been written by the subroutine for simplicity.
          eM_written_by_cf_instr = memexport_eM_written_;
        }
        if (!eM_written_by_cf_instr) {
          continue;
        }

        // If the control flow instruction potentially results in any eM# being
        // written, mark those eM# as potentially written before each successor.
        bool is_successor_graph_head = true;
        successor_stack.push_back(eM_writing_cf_index);
        while (!successor_stack.empty()) {
          uint32_t successor_cf_index = successor_stack.back();
          successor_stack.pop_back();

          ControlFlowMemExportInfo& successor_memexport_info =
              cf_memexport_info_[successor_cf_index];
          if ((successor_memexport_info.eM_potentially_written_before &
               eM_written_by_cf_instr) == eM_written_by_cf_instr) {
            // Already marked as written before this instruction (and thus
            // before all its successors too). Possibly this instruction is in a
            // loop, in this case an instruction may succeed itself.
            break;
          }
          // The first instruction in the traversal is the writing instruction
          // itself, not its successor. However, if it has been visited by the
          // traversal twice, it's in a loop, so it succeeds itself, and thus
          // writes from it are potentially done before it too.
          if (!is_successor_graph_head) {
            successor_memexport_info.eM_potentially_written_before |=
                eM_written_by_cf_instr;
          }
          is_successor_graph_head = false;

          ControlFlowInstruction successor_cf_ab[2];
          UnpackControlFlowInstructions(
              ucode_data_.data() + (successor_cf_index >> 1) * 3,
              successor_cf_ab);
          const ControlFlowInstruction& successor_cf =
              successor_cf_ab[successor_cf_index & 1];

          bool next_instr_is_new_successor = true;
          switch (successor_cf.opcode()) {
            case ControlFlowOpcode::kExecEnd:
              // One successor: end.
              memexport_eM_potentially_written_before_end_ |=
                  eM_written_by_cf_instr;
              next_instr_is_new_successor = false;
              break;
            case ControlFlowOpcode::kCondExecEnd:
            case ControlFlowOpcode::kCondExecPredEnd:
            case ControlFlowOpcode::kCondExecPredCleanEnd:
              // Two successors: next, end.
              memexport_eM_potentially_written_before_end_ |=
                  eM_written_by_cf_instr;
              break;
            case ControlFlowOpcode::kLoopStart:
              // Two successors: next, skip.
              successor_stack.push_back(successor_cf.loop_start.address());
              break;
            case ControlFlowOpcode::kLoopEnd:
              // Two successors: next, repeat.
              successor_stack.push_back(successor_cf.loop_end.address());
              break;
            case ControlFlowOpcode::kCondCall:
              // Two successors: next, target.
              successor_stack.push_back(successor_cf.cond_call.address());
              break;
            case ControlFlowOpcode::kReturn:
              // Currently treating all subroutine calls as potentially writing
              // all eM# for simplicity, so just exit the subroutine.
              next_instr_is_new_successor = false;
              break;
            case ControlFlowOpcode::kCondJmp:
              // One or two successors: next if conditional, target.
              successor_stack.push_back(successor_cf.cond_jmp.address());
              if (successor_cf.cond_jmp.is_unconditional()) {
                next_instr_is_new_successor = false;
              }
              break;
            case ControlFlowOpcode::kAlloc:
              // Any `alloc` ends the previous export.
              next_instr_is_new_successor = false;
              break;
            default:
              break;
          }
          if (next_instr_is_new_successor) {
            if (successor_cf_index < (cf_pair_index_bound_ << 1)) {
              successor_stack.push_back(successor_cf_index + 1);
            } else {
              memexport_eM_potentially_written_before_end_ |=
                  eM_written_by_cf_instr;
            }
          }
        }
      }
    }
  }

  GatherAluRoundingSensitivity();
  if (type() == xenos::ShaderType::kPixel) {
    GatherTextureFetchCoordinateSources();
  }
  GatherMemExportAddressSteps();

  is_ucode_analyzed_ = true;

  // An empty shader can be created internally by shader translators as a dummy,
  // don't dump it.
  if (!cvars::dump_shaders.empty() && !ucode_data().empty()) {
    DumpUcode(cvars::dump_shaders);
  }
}

uint32_t Shader::GetInterpolatorInputMask(reg::SQ_PROGRAM_CNTL sq_program_cntl,
                                          reg::SQ_CONTEXT_MISC sq_context_misc,
                                          uint32_t& param_gen_pos_out) const {
  assert_true(type() == xenos::ShaderType::kPixel);
  uint32_t interpolator_count = std::min(
      xenos::kMaxInterpolators,
      std::max(register_static_address_bound(),
               GetDynamicAddressableRegisterCount(sq_program_cntl.ps_num_reg)));
  uint32_t interpolator_mask = (UINT32_C(1) << interpolator_count) - 1;
  if (sq_program_cntl.param_gen &&
      sq_context_misc.param_gen_pos < interpolator_count) {
    // Will be overwritten by PsParamGen.
    interpolator_mask &= ~(UINT32_C(1) << sq_context_misc.param_gen_pos);
    param_gen_pos_out = sq_context_misc.param_gen_pos;
  } else {
    param_gen_pos_out = UINT32_MAX;
  }
  return interpolator_mask;
}

void Shader::GatherExecInformation(
    const ParsedExecInstruction& instr, bool exec_on_every_path,
    ucode::VertexFetchInstruction& previous_vfetch_full,
    uint32_t& unique_texture_bindings, StringBuffer& ucode_disasm_buffer) {
  instr.Disassemble(&ucode_disasm_buffer);
  uint32_t sequence = instr.sequence;
  for (uint32_t instr_offset = instr.instruction_address;
       instr_offset < instr.instruction_address + instr.instruction_count;
       ++instr_offset, sequence >>= 2) {
    ucode_disasm_buffer.AppendFormat("/* {:4d}   */ ", instr_offset);
    if (sequence & 0b10) {
      ucode_disasm_buffer.Append("         serialize\n             ");
    }
    const uint32_t* op_ptr = ucode_data_.data() + instr_offset * 3;
    if (sequence & 0b01) {
      auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
      if (op.opcode() == FetchOpcode::kVertexFetch) {
        GatherVertexFetchInformation(
            op.vertex_fetch(), instr.dword_index,
            instr.type == ParsedExecInstruction::Type::kUnconditional,
            previous_vfetch_full, ucode_disasm_buffer);
      } else {
        GatherTextureFetchInformation(op.texture_fetch(), instr.dword_index,
                                      unique_texture_bindings,
                                      ucode_disasm_buffer);
      }
    } else {
      auto& op = *reinterpret_cast<const AluInstruction*>(op_ptr);
      GatherAluInstructionInformation(op, instr.dword_index, exec_on_every_path,
                                      ucode_disasm_buffer);
    }
  }
}

void Shader::GatherVertexFetchInformation(
    const VertexFetchInstruction& op, uint32_t exec_cf_index,
    bool exec_is_unconditional, VertexFetchInstruction& previous_vfetch_full,
    StringBuffer& ucode_disasm_buffer) {
  ParsedVertexFetchInstruction fetch_instr;
  if (ParseVertexFetchInstruction(op, previous_vfetch_full, fetch_instr)) {
    previous_vfetch_full = op;
  }
  fetch_instr.Disassemble(&ucode_disasm_buffer);

  // Before the result of this fetch, which may be r0.x itself, is written.
  bool fetched_with_initial_r0_x;
  if (fetch_instr.is_mini_fetch) {
    // The address is from the last vfetch_full that ran. It's the one before
    // this in the ucode if it runs whenever this does: in the same exec, or in
    // an unconditional one with nothing jumping or returning in between.
    fetched_with_initial_r0_x = false;
    if (vfetch_full_fetched_with_initial_r0_x_) {
      if (exec_cf_index == vfetch_full_exec_cf_index_) {
        fetched_with_initial_r0_x = true;
      } else if (vfetch_full_exec_is_unconditional_) {
        auto label_after_full =
            label_addresses_.upper_bound(vfetch_full_exec_cf_index_);
        fetched_with_initial_r0_x =
            label_after_full == label_addresses_.end() ||
            *label_after_full > exec_cf_index;
      }
    }
  } else {
    const InstructionOperand& index_operand = fetch_instr.operands[0];
    fetched_with_initial_r0_x =
        !r0_x_may_be_written_ &&
        index_operand.storage_source == InstructionStorageSource::kRegister &&
        index_operand.storage_addressing_mode ==
            InstructionStorageAddressingMode::kAbsolute &&
        !index_operand.storage_index &&
        index_operand.GetComponent(0) == SwizzleSource::kX &&
        !index_operand.is_negated && !index_operand.is_absolute_value;
    vfetch_full_fetched_with_initial_r0_x_ =
        fetched_with_initial_r0_x && !fetch_instr.is_predicated;
    vfetch_full_exec_cf_index_ = exec_cf_index;
    vfetch_full_exec_is_unconditional_ = exec_is_unconditional;
  }

  GatherFetchResultInformation(fetch_instr.result, exec_cf_index);

  // Mini-fetches inherit the operands from full fetches.
  if (!fetch_instr.is_mini_fetch) {
    for (size_t i = 0; i < fetch_instr.operand_count; ++i) {
      GatherOperandInformation(fetch_instr.operands[i]);
    }
  }

  // Don't bother setting up a binding for an instruction that fetches nothing.
  // In case of vfetch_full, however, it may still be used to set up addressing
  // for the subsequent vfetch_mini, so operand information must still be
  // gathered.
  if (!fetch_instr.result.GetUsedResultComponents()) {
    return;
  }

  // Try to allocate an attribute on an existing binding.
  // If no binding for this fetch slot is found create it. A vfetch_mini's own
  // fetch constant bits are unused, it fetches from the vfetch_full's.
  uint32_t fetch_constant_index = fetch_instr.operands[1].storage_index;
  using VertexBinding = Shader::VertexBinding;
  VertexBinding::Attribute* attrib = nullptr;
  for (auto& vertex_binding : vertex_bindings_) {
    if (vertex_binding.fetch_constant == fetch_constant_index) {
      // It may not hold that all strides are equal, but I hope it does.

      vertex_binding.attributes.push_back({});
      attrib = &vertex_binding.attributes.back();
      break;
    }
  }
  if (!attrib) {
    assert_not_zero(fetch_instr.attributes.stride);
    VertexBinding vertex_binding;
    vertex_binding.binding_index = int(vertex_bindings_.size());
    vertex_binding.fetch_constant = fetch_constant_index;
    vertex_binding.stride_words = fetch_instr.attributes.stride;
    vertex_binding.attributes.push_back({});
    vertex_bindings_.emplace_back(std::move(vertex_binding));
    attrib = &vertex_bindings_.back().attributes.back();
  }

  // Populate attribute.
  attrib->fetch_instr = fetch_instr;
  attrib->fetched_with_initial_r0_x = fetched_with_initial_r0_x;
}

void Shader::GatherTextureFetchInformation(const TextureFetchInstruction& op,
                                           uint32_t exec_cf_index,
                                           uint32_t& unique_texture_bindings,
                                           StringBuffer& ucode_disasm_buffer) {
  TextureBinding binding;
  ParseTextureFetchInstruction(op, binding.fetch_instr);
  binding.fetch_instr.Disassemble(&ucode_disasm_buffer);

  GatherFetchResultInformation(binding.fetch_instr.result, exec_cf_index);
  for (size_t i = 0; i < binding.fetch_instr.operand_count; ++i) {
    GatherOperandInformation(binding.fetch_instr.operands[i]);
  }
  const InstructionOperand& coordinates_operand =
      binding.fetch_instr.operands[0];
  if (binding.fetch_instr.CanSnapToTexelCenter(false) &&
      coordinates_operand.storage_source ==
          InstructionStorageSource::kRegister &&
      coordinates_operand.storage_addressing_mode ==
          InstructionStorageAddressingMode::kAbsolute &&
      coordinates_operand.storage_index < 16) {
    point_fetch_coordinate_registers_ |= UINT32_C(1)
                                         << coordinates_operand.storage_index;
  }

  if (binding.fetch_instr.result.GetUsedResultComponents()) {
    uses_texture_fetch_instruction_results_ = true;
  }

  switch (op.opcode()) {
    case FetchOpcode::kSetTextureLod:
    case FetchOpcode::kSetTextureGradientsHorz:
    case FetchOpcode::kSetTextureGradientsVert:
      // Doesn't use bindings.
      return;
    default:
      // Continue.
      break;
  }
  binding.binding_index = -1;
  binding.fetch_constant = binding.fetch_instr.operands[1].storage_index;

  // Check and see if this fetch constant was previously used...
  for (auto& tex_binding : texture_bindings_) {
    if (tex_binding.fetch_constant == binding.fetch_constant) {
      binding.binding_index = tex_binding.binding_index;
      break;
    }
  }

  if (binding.binding_index == -1) {
    // Assign a unique binding index.
    binding.binding_index = unique_texture_bindings++;
  }

  texture_bindings_.emplace_back(std::move(binding));
}

void Shader::GatherAluInstructionInformation(
    const AluInstruction& op, uint32_t exec_cf_index, bool exec_on_every_path,
    StringBuffer& ucode_disasm_buffer) {
  ParsedAluInstruction instr;
  ParseAluInstruction(op, type(), instr);
  instr.Disassemble(&ucode_disasm_buffer);

  kills_pixels_ =
      kills_pixels_ ||
      (ucode::GetAluVectorOpcodeInfo(op.vector_opcode()).changed_state &
       ucode::kAluOpChangedStatePixelKill) ||
      (ucode::GetAluScalarOpcodeInfo(op.scalar_opcode()).changed_state &
       ucode::kAluOpChangedStatePixelKill);

  bool on_every_path = exec_on_every_path && !instr.is_predicated;
  GatherAluResultInformation(instr.vector_and_constant_result, exec_cf_index,
                             on_every_path);
  GatherAluResultInformation(instr.scalar_result, exec_cf_index, on_every_path);
  for (size_t i = 0; i < instr.vector_operand_count; ++i) {
    GatherOperandInformation(instr.vector_operands[i]);
  }
  for (size_t i = 0; i < instr.scalar_operand_count; ++i) {
    GatherOperandInformation(instr.scalar_operands[i]);
  }

  // Store used memexport constants because CPU code needs addresses and sizes.
  // eA is (hopefully) always written to using:
  // mad eA, r#, const0100, c#
  // (though there are some exceptions, shaders in 4D5307E6 for some reason set
  // eA to zeros, but the swizzle of the constant is not .xyzw in this case, and
  // they don't write to eM#).
  // Export is done to vector_dest of the ucode instruction for both vector and
  // scalar operations - no need to check separately.
  if (instr.vector_and_constant_result.storage_target ==
      InstructionStorageTarget::kExportAddress) {
    uint32_t memexport_stream_constant = instr.GetMemExportStreamConstant();
    if (memexport_stream_constant != UINT32_MAX) {
      memexport_stream_constants_.insert(memexport_stream_constant);
    } else {
      XELOGE(
          "ShaderTranslator::GatherAluInstructionInformation: Couldn't extract "
          "memexport stream constant index");
    }
  }
}

void Shader::GatherOperandInformation(const InstructionOperand& operand) {
  switch (operand.storage_source) {
    case InstructionStorageSource::kRegister:
      if (operand.storage_addressing_mode ==
          InstructionStorageAddressingMode::kAbsolute) {
        register_static_address_bound_ =
            std::max(register_static_address_bound_,
                     operand.storage_index + uint32_t(1));
      } else {
        uses_register_dynamic_addressing_ = true;
      }
      break;
    case InstructionStorageSource::kConstantFloat:
      if (operand.storage_addressing_mode ==
          InstructionStorageAddressingMode::kAbsolute) {
        // Store used float constants before translating so the
        // translator can use tightly packed indices if not dynamically
        // indexed.
        constant_register_map_.float_bitmap[operand.storage_index >> 6] |=
            uint64_t(1) << (operand.storage_index & 63);
      } else {
        constant_register_map_.float_dynamic_addressing = true;
      }
      break;
    case InstructionStorageSource::kVertexFetchConstant:
      constant_register_map_.vertex_fetch_bitmap[operand.storage_index >> 5] |=
          uint32_t(1) << (operand.storage_index & 31);
      break;
    default:
      break;
  }
}

void Shader::GatherFetchResultInformation(const InstructionResult& result,
                                          uint32_t exec_cf_index) {
  if (!result.GetUsedWriteMask()) {
    return;
  }
  // Fetch instructions can't export - don't need the current memexport count
  // operand.
  assert_true(result.storage_target == InstructionStorageTarget::kRegister);
  GatherRegisterWriteInformation(result, exec_cf_index);
  if (result.storage_addressing_mode ==
      InstructionStorageAddressingMode::kAbsolute) {
    register_static_address_bound_ = std::max(
        register_static_address_bound_, result.storage_index + uint32_t(1));
  } else {
    uses_register_dynamic_addressing_ = true;
  }
}

void Shader::GatherRegisterWriteInformation(const InstructionResult& result,
                                            uint32_t exec_cf_index) {
  uint64_t& cf_components_written =
      cf_register_components_written_[exec_cf_index];
  if (result.storage_addressing_mode !=
          InstructionStorageAddressingMode::kAbsolute ||
      (!result.storage_index && (result.GetUsedWriteMask() & 0b0001))) {
    r0_x_may_be_written_ = true;
  }
  if (result.storage_addressing_mode !=
      InstructionStorageAddressingMode::kAbsolute) {
    cf_components_written = ~UINT64_C(0);
  } else if (result.storage_index < 16) {
    cf_components_written |= uint64_t(result.GetUsedWriteMask())
                             << (result.storage_index * 4);
  }
}

void Shader::GatherAluResultInformation(const InstructionResult& result,
                                        uint32_t exec_cf_index,
                                        bool on_every_path) {
  uint32_t used_write_mask = result.GetUsedWriteMask();
  if (!used_write_mask) {
    return;
  }
  switch (result.storage_target) {
    case InstructionStorageTarget::kRegister:
      GatherRegisterWriteInformation(result, exec_cf_index);
      if (result.storage_addressing_mode ==
          InstructionStorageAddressingMode::kAbsolute) {
        register_static_address_bound_ = std::max(
            register_static_address_bound_, result.storage_index + uint32_t(1));
      } else {
        uses_register_dynamic_addressing_ = true;
      }
      break;
    case InstructionStorageTarget::kInterpolator:
      writes_interpolators_ |= uint32_t(1) << result.storage_index;
      break;
    case InstructionStorageTarget::kPointSizeEdgeFlagKillVertex:
      writes_point_size_edge_flag_kill_vertex_ |= used_write_mask;
      break;
    case InstructionStorageTarget::kExportData:
      memexport_eM_written_ |= uint8_t(1) << result.storage_index;
      if (cf_memexport_info_.empty()) {
        cf_memexport_info_.resize(2 * cf_pair_index_bound_);
      }
      cf_memexport_info_[exec_cf_index].eM_potentially_written_by_exec |=
          uint32_t(1) << result.storage_index;
      break;
    case InstructionStorageTarget::kColor:
      writes_color_targets_ |= uint32_t(1) << result.storage_index;
      if (on_every_path) {
        writes_color_targets_on_every_path_ |= uint32_t(1)
                                               << result.storage_index;
      }
      break;
    case InstructionStorageTarget::kDepth:
      writes_depth_ = true;
      break;
    default:
      break;
  }
}

namespace {

// The uses that the values gathered backward may reach.
enum class ReachedUse {
  kRoundingSensitive,
  // Only vertex fetch addresses.
  kVertexFetchAddress,
  // Only the X and Y coordinates of 2D texture fetches.
  kTextureFetchCoordinates,
  // Any use, except for the operands of frc.
  kAllButFraction,
  // Any use, except for the operands of comparisons returning 0 or 1.
  kAllButComparison,
  // Only the operands of pixel kill operations.
  kPixelKill,
};

constexpr bool IsAllButOneReachedUse(ReachedUse use) {
  return use == ReachedUse::kAllButFraction ||
         use == ReachedUse::kAllButComparison;
}

// Temporary register components, 4 bits per register, and the previous scalar
// result whose values may reach a rounding-sensitive use.
struct RoundingSensitiveValues {
  uint64_t registers[xenos::kMaxShaderTempRegisters / 16] = {};
  bool previous_scalar = false;

  bool operator==(const RoundingSensitiveValues& other) const {
    return !std::memcmp(registers, other.registers, sizeof(registers)) &&
           previous_scalar == other.previous_scalar;
  }
  void Merge(const RoundingSensitiveValues& other) {
    for (size_t i = 0; i < xe::countof(registers); ++i) {
      registers[i] |= other.registers[i];
    }
    previous_scalar = previous_scalar || other.previous_scalar;
  }

  // aL-relative addressing may access any register.
  uint32_t GetComponents(uint32_t reg, bool is_relative,
                         uint32_t components) const {
    if (!is_relative) {
      return uint32_t(registers[reg >> 4] >> ((reg & 15) * 4)) & components;
    }
    uint64_t any_register = 0;
    for (uint64_t registers_16 : registers) {
      any_register |= registers_16;
    }
    any_register |= any_register >> 32;
    any_register |= any_register >> 16;
    any_register |= any_register >> 8;
    any_register |= any_register >> 4;
    return uint32_t(any_register) & components;
  }
  void Add(uint32_t reg, bool is_relative, uint32_t components) {
    if (!is_relative) {
      registers[reg >> 4] |= uint64_t(components) << ((reg & 15) * 4);
      return;
    }
    for (uint64_t& registers_16 : registers) {
      registers_16 |= uint64_t(components) * UINT64_C(0x1111111111111111);
    }
  }

  // Components of a result that may reach the use.
  uint32_t GetResultComponents(const InstructionResult& result,
                               ReachedUse use) const {
    uint32_t components = result.GetUsedResultComponents();
    switch (result.storage_target) {
      case InstructionStorageTarget::kRegister:
        return GetComponents(
            result.storage_index,
            result.storage_addressing_mode ==
                InstructionStorageAddressingMode::kLoopRelative,
            components);
      case InstructionStorageTarget::kExportAddress:
      case InstructionStorageTarget::kExportData:
        return use == ReachedUse::kRoundingSensitive ||
                       IsAllButOneReachedUse(use)
                   ? components
                   : 0;
      case InstructionStorageTarget::kPosition:
        // Z and W are clipped exactly at the near and far planes. Geometry on
        // a plane must not round past it.
        return use == ReachedUse::kRoundingSensitive ? components & 0b1100 : 0;
      case InstructionStorageTarget::kColor:
      case InstructionStorageTarget::kDepth:
        return IsAllButOneReachedUse(use) ? components : 0;
      default:
        return 0;
    }
  }
  void RemoveResult(const InstructionResult& result) {
    if (result.storage_target == InstructionStorageTarget::kRegister &&
        result.storage_addressing_mode ==
            InstructionStorageAddressingMode::kAbsolute) {
      registers[result.storage_index >> 4] &=
          ~(uint64_t(result.GetUsedWriteMask())
            << ((result.storage_index & 15) * 4));
    }
  }
  void AddOperand(const InstructionOperand& operand,
                  uint32_t operand_components) {
    if (operand.storage_source != InstructionStorageSource::kRegister) {
      return;
    }
    uint32_t components = 0;
    for (uint32_t i = 0; i < 4; ++i) {
      SwizzleSource component = operand.GetComponent(i);
      if ((operand_components & (1 << i)) && component <= SwizzleSource::kW) {
        components |= 1 << uint32_t(component);
      }
    }
    Add(operand.storage_index,
        operand.storage_addressing_mode ==
            InstructionStorageAddressingMode::kLoopRelative,
        components);
  }
};

// Goes back over an instruction from the values that may reach the use after
// it, and marks its ALU operations, or its 2D texture fetch for texture fetch
// coordinates, whose results may reach one. If the predicate is known to pass,
// a predicated instruction always replaces its result.
void GatherInstructionRoundingSensitivity(const uint32_t* op_ptr, bool is_fetch,
                                          xenos::ShaderType shader_type,
                                          ReachedUse use, bool predicate_passes,
                                          RoundingSensitiveValues& values,
                                          uint8_t& results) {
  if (is_fetch) {
    auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
    if (op.opcode() == FetchOpcode::kVertexFetch) {
      ParsedVertexFetchInstruction instr;
      ParseVertexFetchInstruction(op.vertex_fetch(), op.vertex_fetch(), instr);
      if (!instr.is_predicated || predicate_passes) {
        values.RemoveResult(instr.result);
      }
      // vfetch_mini reuses the address calculated by vfetch_full.
      if (use != ReachedUse::kTextureFetchCoordinates && !instr.is_mini_fetch) {
        values.AddOperand(instr.operands[0], 0b0001);
      }
    } else {
      ParsedTextureFetchInstruction instr;
      ParseTextureFetchInstruction(op.texture_fetch(), instr);
      bool reaches_coordinates =
          use == ReachedUse::kTextureFetchCoordinates &&
          instr.opcode == FetchOpcode::kTextureFetch &&
          instr.dimension == xenos::FetchOpDimension::k2D;
      if (reaches_coordinates &&
          values.GetResultComponents(instr.result, use)) {
        results |= 0b01;
      }
      if (!instr.is_predicated || predicate_passes) {
        values.RemoveResult(instr.result);
      }
      if (reaches_coordinates) {
        values.AddOperand(instr.operands[0], 0b0011);
      } else if (IsAllButOneReachedUse(use)) {
        values.AddOperand(instr.operands[0], 0b0111);
      }
    }
    return;
  }

  ParsedAluInstruction instr;
  ParseAluInstruction(*reinterpret_cast<const AluInstruction*>(op_ptr),
                      shader_type, instr);

  uint32_t vector_sensitive =
      values.GetResultComponents(instr.vector_and_constant_result, use);
  // Result components whose operands are needed, also for the operation's own
  // rounding-sensitive use of them.
  uint32_t vector_operands_used_for = vector_sensitive;
  bool vector_operands_used = vector_sensitive != 0;
  if (use == ReachedUse::kRoundingSensitive) {
    switch (instr.vector_opcode) {
      case AluVectorOpcode::kFrc:
      case AluVectorOpcode::kTrunc:
      case AluVectorOpcode::kFloor:
        vector_operands_used_for |=
            instr.vector_and_constant_result.GetUsedResultComponents();
        vector_operands_used = vector_operands_used_for != 0;
        break;
      case AluVectorOpcode::kMaxA:
        // a0 is set from W of the first operand.
        vector_operands_used = true;
        break;
      default:
        break;
    }
  } else if (IsAllButOneReachedUse(use)) {
    switch (instr.vector_opcode) {
      case AluVectorOpcode::kFrc:
        if (use == ReachedUse::kAllButFraction) {
          vector_operands_used = false;
        }
        break;
      case AluVectorOpcode::kSeq:
      case AluVectorOpcode::kSgt:
      case AluVectorOpcode::kSge:
      case AluVectorOpcode::kSne:
        if (use == ReachedUse::kAllButComparison) {
          vector_operands_used = false;
        }
        break;
      default:
        if (GetAluVectorOpcodeInfo(instr.vector_opcode).changed_state) {
          vector_operands_used = true;
        }
        break;
    }
  } else if (use == ReachedUse::kPixelKill) {
    if (GetAluVectorOpcodeInfo(instr.vector_opcode).changed_state &
        kAluOpChangedStatePixelKill) {
      vector_operands_used = true;
    }
  }

  // Retaining also passes the previous scalar result on.
  bool scalar_sensitive =
      values.GetResultComponents(instr.scalar_result, use) != 0 ||
      values.previous_scalar;
  bool scalar_operands_used = scalar_sensitive;
  if (use == ReachedUse::kRoundingSensitive) {
    switch (instr.scalar_opcode) {
      case AluScalarOpcode::kMaxAs:
      case AluScalarOpcode::kMaxAsf:
      case AluScalarOpcode::kFrcs:
      case AluScalarOpcode::kTruncs:
      case AluScalarOpcode::kFloors:
        scalar_operands_used = true;
        break;
      default:
        break;
    }
  } else if (IsAllButOneReachedUse(use)) {
    switch (instr.scalar_opcode) {
      case AluScalarOpcode::kFrcs:
        if (use == ReachedUse::kAllButFraction) {
          scalar_operands_used = false;
        }
        break;
      case AluScalarOpcode::kSeqs:
      case AluScalarOpcode::kSgts:
      case AluScalarOpcode::kSges:
      case AluScalarOpcode::kSnes:
        if (use == ReachedUse::kAllButComparison) {
          scalar_operands_used = false;
        }
        break;
      default:
        if (GetAluScalarOpcodeInfo(instr.scalar_opcode).changed_state) {
          scalar_operands_used = true;
        }
        break;
    }
  } else if (use == ReachedUse::kPixelKill) {
    if (GetAluScalarOpcodeInfo(instr.scalar_opcode).changed_state &
        kAluOpChangedStatePixelKill) {
      scalar_operands_used = true;
    }
  }

  // Both operations read their operands before either writes its result.
  if (!instr.is_predicated || predicate_passes) {
    values.RemoveResult(instr.vector_and_constant_result);
    values.RemoveResult(instr.scalar_result);
    if (instr.scalar_opcode != AluScalarOpcode::kRetainPrev) {
      values.previous_scalar = false;
    }
  }
  if (vector_operands_used) {
    for (uint32_t i = 0; i < instr.vector_operand_count; ++i) {
      values.AddOperand(
          instr.vector_operands[i],
          GetAluVectorOpNeededSourceComponents(instr.vector_opcode, i + 1,
                                               vector_operands_used_for));
    }
  }
  if (scalar_operands_used) {
    for (uint32_t i = 0; i < instr.scalar_operand_count; ++i) {
      const InstructionOperand& operand = instr.scalar_operands[i];
      values.AddOperand(operand, (UINT32_C(1) << operand.component_count) - 1);
    }
    switch (instr.scalar_opcode) {
      case AluScalarOpcode::kAddsPrev:
      case AluScalarOpcode::kMulsPrev:
      case AluScalarOpcode::kMulsPrev2:
      case AluScalarOpcode::kSubsPrev:
      case AluScalarOpcode::kRetainPrev:
        values.previous_scalar = true;
        break;
      default:
        break;
    }
  }

  if (vector_sensitive) {
    results |= 0b01;
  }
  if (scalar_sensitive) {
    results |= 0b10;
  }
}

// The exec of each control flow instruction, if it's one, and where control may
// go after each, with subroutines returning to after any call.
void GatherControlFlowGraph(const uint32_t* ucode_dwords,
                            uint32_t cf_pair_index_bound,
                            std::vector<ParsedExecInstruction>& execs,
                            std::vector<std::vector<uint32_t>>& successors) {
  uint32_t cf_index_count = cf_pair_index_bound * 2;
  execs.assign(cf_index_count, ParsedExecInstruction());
  successors.assign(cf_index_count, std::vector<uint32_t>());
  std::vector<uint32_t> returns;
  std::vector<uint32_t> return_targets;
  for (uint32_t i = 0; i < cf_pair_index_bound; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_dwords + i * 3, cf_ab);
    for (uint32_t j = 0; j < 2; ++j) {
      uint32_t cf_index = i * 2 + j;
      const ControlFlowInstruction& cf = cf_ab[j];
      std::vector<uint32_t>& cf_successors = successors[cf_index];
      auto add_successor = [&](uint32_t successor) {
        if (successor < cf_index_count) {
          cf_successors.push_back(successor);
        }
      };
      bool next_is_successor = true;
      switch (cf.opcode()) {
        case ControlFlowOpcode::kExec:
        case ControlFlowOpcode::kExecEnd:
          ParseControlFlowExec(cf.exec, cf_index, execs[cf_index]);
          next_is_successor = cf.opcode() != ControlFlowOpcode::kExecEnd;
          break;
        case ControlFlowOpcode::kCondExec:
        case ControlFlowOpcode::kCondExecEnd:
        case ControlFlowOpcode::kCondExecPredClean:
        case ControlFlowOpcode::kCondExecPredCleanEnd:
          ParseControlFlowCondExec(cf.cond_exec, cf_index, execs[cf_index]);
          break;
        case ControlFlowOpcode::kCondExecPred:
        case ControlFlowOpcode::kCondExecPredEnd:
          ParseControlFlowCondExecPred(cf.cond_exec_pred, cf_index,
                                       execs[cf_index]);
          break;
        case ControlFlowOpcode::kLoopStart:
          add_successor(cf.loop_start.address());
          break;
        case ControlFlowOpcode::kLoopEnd:
          add_successor(cf.loop_end.address());
          break;
        case ControlFlowOpcode::kCondCall:
          add_successor(cf.cond_call.address());
          return_targets.push_back(cf_index + 1);
          break;
        case ControlFlowOpcode::kReturn:
          // A return outside a call is skipped.
          returns.push_back(cf_index);
          break;
        case ControlFlowOpcode::kCondJmp:
          add_successor(cf.cond_jmp.address());
          next_is_successor = !cf.cond_jmp.is_unconditional();
          break;
        default:
          break;
      }
      if (next_is_successor) {
        add_successor(cf_index + 1);
      }
    }
  }
  for (uint32_t cf_index : returns) {
    for (uint32_t return_target : return_targets) {
      if (return_target < cf_index_count) {
        successors[cf_index].push_back(return_target);
      }
    }
  }
}

// Fetch results may vary between pixels like any interpolant.
constexpr uint32_t kFetchResultCoordinateSources = UINT32_C(0xFFFF0000);

// Values on entry that may reach each temporary register component and the
// previous scalar result (see Shader::texture_fetch_coordinate_sources_).
struct CoordinateSourceValues {
  uint32_t registers[xenos::kMaxShaderTempRegisters][4] = {};
  uint32_t previous_scalar = 0;

  bool operator==(const CoordinateSourceValues& other) const {
    return !std::memcmp(registers, other.registers, sizeof(registers)) &&
           previous_scalar == other.previous_scalar;
  }
  void Merge(const CoordinateSourceValues& other) {
    for (uint32_t i = 0; i < xenos::kMaxShaderTempRegisters; ++i) {
      for (uint32_t j = 0; j < 4; ++j) {
        registers[i][j] |= other.registers[i][j];
      }
    }
    previous_scalar |= other.previous_scalar;
  }

  // aL-relative addressing may access any register.
  uint32_t GetOperandComponent(const InstructionOperand& operand,
                               uint32_t component_index) const {
    if (operand.storage_source != InstructionStorageSource::kRegister) {
      return 0;
    }
    SwizzleSource component = operand.GetComponent(component_index);
    if (component > SwizzleSource::kW) {
      return 0;
    }
    if (operand.storage_addressing_mode !=
        InstructionStorageAddressingMode::kLoopRelative) {
      return registers[operand.storage_index][uint32_t(component)];
    }
    uint32_t any_register = 0;
    for (const uint32_t (&register_components)[4] : registers) {
      any_register |= register_components[uint32_t(component)];
    }
    return any_register;
  }
  // Takes the sources of the result components before swizzling.
  void SetResult(const InstructionResult& result,
                 const uint32_t (&result_sources)[4], bool is_predicated) {
    if (result.storage_target != InstructionStorageTarget::kRegister) {
      return;
    }
    uint32_t used_write_mask = result.GetUsedWriteMask();
    for (uint32_t i = 0; i < 4; ++i) {
      if (!(used_write_mask & (1 << i))) {
        continue;
      }
      SwizzleSource component = result.components[i];
      uint32_t sources = component <= SwizzleSource::kW
                             ? result_sources[uint32_t(component)]
                             : 0;
      if (result.storage_addressing_mode ==
          InstructionStorageAddressingMode::kLoopRelative) {
        // Not knowing the register written, treat all as varying.
        for (uint32_t (&register_components)[4] : registers) {
          register_components[i] |= sources | kFetchResultCoordinateSources;
        }
        continue;
      }
      uint32_t& register_component = registers[result.storage_index][i];
      register_component =
          is_predicated ? register_component | sources : sources;
    }
  }
};

// Goes forward over an instruction from the values on entry that may reach the
// registers before it, and gathers those reaching the coordinates if it's a 2D
// texture fetch.
void GatherInstructionCoordinateSources(const uint32_t* op_ptr, bool is_fetch,
                                        xenos::ShaderType shader_type,
                                        CoordinateSourceValues& values,
                                        uint64_t& coordinate_sources) {
  static const uint32_t kFetchResultSources[4] = {
      kFetchResultCoordinateSources, kFetchResultCoordinateSources,
      kFetchResultCoordinateSources, kFetchResultCoordinateSources};
  if (is_fetch) {
    auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
    if (op.opcode() == FetchOpcode::kVertexFetch) {
      ParsedVertexFetchInstruction instr;
      ParseVertexFetchInstruction(op.vertex_fetch(), op.vertex_fetch(), instr);
      values.SetResult(instr.result, kFetchResultSources, instr.is_predicated);
    } else {
      ParsedTextureFetchInstruction instr;
      ParseTextureFetchInstruction(op.texture_fetch(), instr);
      if (instr.opcode == FetchOpcode::kTextureFetch &&
          instr.dimension == xenos::FetchOpDimension::k2D) {
        coordinate_sources |=
            values.GetOperandComponent(instr.operands[0], 0) |
            (uint64_t(values.GetOperandComponent(instr.operands[0], 1)) << 32);
      }
      values.SetResult(instr.result, kFetchResultSources, instr.is_predicated);
    }
    return;
  }

  ParsedAluInstruction instr;
  ParseAluInstruction(*reinterpret_cast<const AluInstruction*>(op_ptr),
                      shader_type, instr);

  uint32_t vector_sources[4] = {};
  uint32_t vector_result_components =
      instr.vector_and_constant_result.GetUsedResultComponents();
  for (uint32_t i = 0; i < 4; ++i) {
    if (!(vector_result_components & (1 << i))) {
      continue;
    }
    for (uint32_t j = 0; j < instr.vector_operand_count; ++j) {
      uint32_t operand_components = GetAluVectorOpNeededSourceComponents(
          instr.vector_opcode, j + 1, UINT32_C(1) << i);
      for (uint32_t k = 0; k < 4; ++k) {
        if (operand_components & (1 << k)) {
          vector_sources[i] |=
              values.GetOperandComponent(instr.vector_operands[j], k);
        }
      }
    }
  }

  uint32_t scalar_sources = 0;
  for (uint32_t i = 0; i < instr.scalar_operand_count; ++i) {
    const InstructionOperand& operand = instr.scalar_operands[i];
    for (uint32_t j = 0; j < operand.component_count; ++j) {
      scalar_sources |= values.GetOperandComponent(operand, j);
    }
  }
  switch (instr.scalar_opcode) {
    case AluScalarOpcode::kAddsPrev:
    case AluScalarOpcode::kMulsPrev:
    case AluScalarOpcode::kMulsPrev2:
    case AluScalarOpcode::kSubsPrev:
    case AluScalarOpcode::kRetainPrev:
      scalar_sources |= values.previous_scalar;
      break;
    default:
      break;
  }

  // Both operations read their operands before either writes its result.
  values.SetResult(instr.vector_and_constant_result, vector_sources,
                   instr.is_predicated);
  const uint32_t scalar_result_sources[4] = {scalar_sources, scalar_sources,
                                             scalar_sources, scalar_sources};
  values.SetResult(instr.scalar_result, scalar_result_sources,
                   instr.is_predicated);
  values.previous_scalar = instr.is_predicated
                               ? values.previous_scalar | scalar_sources
                               : scalar_sources;
}

// Finds the execs that are never skipped, and the predicated instructions in
// each exec, 1 bit per instruction, that always run if the exec does. The
// predicate value is known after a jump on the opposite one isn't taken, until
// an instruction changes it or another jump may lead there.
void GatherKnownPredicates(const uint32_t* ucode_dwords,
                           uint32_t instruction_bound,
                           const std::vector<ParsedExecInstruction>& execs,
                           const std::vector<std::vector<uint32_t>>& successors,
                           std::vector<uint8_t>& never_skipped,
                           std::vector<uint32_t>& known_to_pass_predicate) {
  uint32_t cf_index_count = uint32_t(execs.size());
  std::vector<uint32_t> predecessor_counts(cf_index_count);
  for (const std::vector<uint32_t>& cf_successors : successors) {
    for (uint32_t successor : cf_successors) {
      ++predecessor_counts[successor];
    }
  }
  std::optional<bool> predicate;
  for (uint32_t cf_index = 0; cf_index < cf_index_count; ++cf_index) {
    if (!cf_index || predecessor_counts[cf_index] != 1 ||
        std::find(successors[cf_index - 1].cbegin(),
                  successors[cf_index - 1].cend(),
                  cf_index) == successors[cf_index - 1].cend()) {
      predicate.reset();
    }
    const ParsedExecInstruction& exec = execs[cf_index];
    std::optional<bool> predicate_if_skipped = predicate;
    if (exec.type == ParsedExecInstruction::Type::kPredicated) {
      never_skipped[cf_index] = predicate == exec.condition;
      predicate = exec.condition;
    }
    for (uint32_t i = 0; i < exec.instruction_count; ++i) {
      uint32_t address = exec.instruction_address + i;
      if (address >= instruction_bound) {
        break;
      }
      const uint32_t* op_ptr = ucode_dwords + address * 3;
      if ((exec.sequence >> (i * 2)) & 0b01) {
        auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
        if (op.is_predicated() && predicate == op.predicate_condition()) {
          known_to_pass_predicate[cf_index] |= UINT32_C(1) << i;
        }
        continue;
      }
      auto& op = *reinterpret_cast<const AluInstruction*>(op_ptr);
      if (op.is_predicated() && predicate == op.predicate_condition()) {
        known_to_pass_predicate[cf_index] |= UINT32_C(1) << i;
      }
      if ((GetAluVectorOpcodeInfo(op.vector_opcode()).changed_state |
           GetAluScalarOpcodeInfo(op.scalar_opcode()).changed_state) &
          kAluOpChangedStatePredicate) {
        predicate.reset();
      }
    }
    if (exec.type != ParsedExecInstruction::Type::kUnconditional &&
        !never_skipped[cf_index] && predicate != predicate_if_skipped) {
      predicate.reset();
    }
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_dwords + (cf_index >> 1) * 3, cf_ab);
    const ControlFlowInstruction& cf = cf_ab[cf_index & 1];
    if (cf.opcode() == ControlFlowOpcode::kCondJmp &&
        !cf.cond_jmp.is_unconditional() && cf.cond_jmp.is_predicated()) {
      predicate = !cf.cond_jmp.condition();
    }
  }
}

// Whether an exec and all its instructions are predicated on the same
// condition, and none of them changes the predicate, so a pixel runs either all
// of them or none.
bool IsExecPredicatedAsWhole(const uint32_t* ucode_dwords,
                             uint32_t instruction_bound,
                             const ParsedExecInstruction& exec) {
  if (exec.type != ParsedExecInstruction::Type::kPredicated) {
    return false;
  }
  for (uint32_t i = 0; i < exec.instruction_count; ++i) {
    uint32_t address = exec.instruction_address + i;
    if (address >= instruction_bound) {
      return false;
    }
    const uint32_t* op_ptr = ucode_dwords + address * 3;
    if ((exec.sequence >> (i * 2)) & 0b01) {
      auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
      if (!op.is_predicated() || op.predicate_condition() != exec.condition) {
        return false;
      }
    } else {
      auto& op = *reinterpret_cast<const AluInstruction*>(op_ptr);
      if (!op.is_predicated() || op.predicate_condition() != exec.condition ||
          ((GetAluVectorOpcodeInfo(op.vector_opcode()).changed_state |
            GetAluScalarOpcodeInfo(op.scalar_opcode()).changed_state) &
           kAluOpChangedStatePredicate)) {
        return false;
      }
    }
  }
  return true;
}

// Backward data flow over the control flow graph to the values on entry that
// may reach the use.
void GatherEntryRoundingSensitivity(
    const uint32_t* ucode_dwords, xenos::ShaderType shader_type,
    const std::vector<ParsedExecInstruction>& execs,
    const std::vector<std::vector<uint32_t>>& successors, ReachedUse use,
    uint64_t (&entry_registers)[xenos::kMaxShaderTempRegisters / 16],
    std::vector<uint8_t>& results) {
  uint32_t cf_index_count = uint32_t(execs.size());

  std::vector<uint8_t> predicated_as_whole(cf_index_count);
  for (uint32_t cf_index = 0; cf_index < cf_index_count; ++cf_index) {
    predicated_as_whole[cf_index] = IsExecPredicatedAsWhole(
        ucode_dwords, uint32_t(results.size()), execs[cf_index]);
  }

  // Consecutive execs conditional on the same bool constant, or predicated as a
  // whole on the same condition, with only instructionless control flow between
  // them, either all run or all are skipped. Whether control flow goes on
  // within such a run after each, and where the run ends.
  auto goes_only_to_next = [&](uint32_t cf_index) {
    return successors[cf_index].size() == 1 &&
           successors[cf_index][0] == cf_index + 1;
  };
  std::vector<uint8_t> runs_into_next(cf_index_count, 0);
  for (uint32_t cf_index = 0; cf_index < cf_index_count; ++cf_index) {
    const ParsedExecInstruction& exec = execs[cf_index];
    if ((exec.type != ParsedExecInstruction::Type::kConditional &&
         !predicated_as_whole[cf_index]) ||
        !goes_only_to_next(cf_index)) {
      continue;
    }
    uint32_t next = cf_index + 1;
    while (next < cf_index_count &&
           execs[next].type == ParsedExecInstruction::Type::kUnconditional &&
           !execs[next].instruction_count && goes_only_to_next(next)) {
      ++next;
    }
    if (next < cf_index_count && execs[next].type == exec.type &&
        execs[next].condition == exec.condition &&
        (predicated_as_whole[cf_index]
             ? predicated_as_whole[next]
             : execs[next].bool_constant_index == exec.bool_constant_index)) {
      std::fill(runs_into_next.begin() + cf_index,
                runs_into_next.begin() + next, uint8_t(1));
    }
  }
  std::vector<uint32_t> run_ends(cf_index_count);
  for (uint32_t cf_index = cf_index_count; cf_index-- > 0;) {
    run_ends[cf_index] =
        runs_into_next[cf_index] ? run_ends[cf_index + 1] : cf_index;
  }

  std::vector<uint8_t> never_skipped(cf_index_count);
  std::vector<uint32_t> known_to_pass_predicate(cf_index_count);
  // The other uses assume that predicated instructions may always be skipped.
  if (IsAllButOneReachedUse(use) || use == ReachedUse::kPixelKill) {
    GatherKnownPredicates(ucode_dwords, uint32_t(results.size()), execs,
                          successors, never_skipped, known_to_pass_predicate);
  }

  std::vector<RoundingSensitiveValues> values_before(cf_index_count);
  // If the exec runs, for the one before it in its run.
  std::vector<RoundingSensitiveValues> values_before_if_run(cf_index_count);
  bool values_changed;
  do {
    values_changed = false;
    for (uint32_t cf_index = cf_index_count; cf_index-- > 0;) {
      RoundingSensitiveValues values;
      if (runs_into_next[cf_index]) {
        values = values_before_if_run[cf_index + 1];
      } else {
        for (uint32_t successor : successors[cf_index]) {
          values.Merge(values_before[successor]);
        }
      }
      const ParsedExecInstruction& exec = execs[cf_index];
      bool may_skip =
          !never_skipped[cf_index] &&
          (exec.type != ParsedExecInstruction::Type::kUnconditional ||
           runs_into_next[cf_index]);
      // Skipping also skips the rest of the run.
      RoundingSensitiveValues values_if_skipped;
      if (may_skip) {
        for (uint32_t successor : successors[run_ends[cf_index]]) {
          values_if_skipped.Merge(values_before[successor]);
        }
      }
      for (uint32_t i = exec.instruction_count; i-- > 0;) {
        uint32_t address = exec.instruction_address + i;
        if (address >= results.size()) {
          continue;
        }
        GatherInstructionRoundingSensitivity(
            ucode_dwords + address * 3,
            ((exec.sequence >> (i * 2)) & 0b01) != 0, shader_type, use,
            predicated_as_whole[cf_index] ||
                ((known_to_pass_predicate[cf_index] >> i) & 1),
            values, results[address]);
      }
      if (!(values == values_before_if_run[cf_index])) {
        values_before_if_run[cf_index] = values;
        values_changed = true;
      }
      if (may_skip) {
        values.Merge(values_if_skipped);
      }
      if (!(values == values_before[cf_index])) {
        values_before[cf_index] = values;
        values_changed = true;
      }
    }
  } while (values_changed);

  if (cf_index_count) {
    std::memcpy(entry_registers, values_before[0].registers,
                sizeof(entry_registers));
  }
}

}  // namespace

void Shader::GatherAluRoundingSensitivity() {
  std::vector<ParsedExecInstruction> execs;
  std::vector<std::vector<uint32_t>> successors;
  GatherControlFlowGraph(ucode_data_.data(), cf_pair_index_bound_, execs,
                         successors);
  std::vector<uint8_t> alu_results(ucode_data_.size() / 3, 0);
  GatherEntryRoundingSensitivity(ucode_data_.data(), type(), execs, successors,
                                 ReachedUse::kRoundingSensitive,
                                 entry_rounding_sensitive_registers_,
                                 alu_results);
  // Only vertex shaders translate the operations themselves differently.
  if (type() == xenos::ShaderType::kVertex) {
    alu_rounding_sensitive_results_ = std::move(alu_results);
  } else if (type() == xenos::ShaderType::kPixel) {
    GatherEntryRoundingSensitivity(ucode_data_.data(), type(), execs,
                                   successors, ReachedUse::kVertexFetchAddress,
                                   entry_vertex_fetch_address_registers_,
                                   alu_results);
    for (ReachedUse use :
         {ReachedUse::kAllButFraction, ReachedUse::kAllButComparison,
          ReachedUse::kPixelKill}) {
      uint64_t entry_registers[xenos::kMaxShaderTempRegisters / 16] = {};
      GatherEntryRoundingSensitivity(ucode_data_.data(), type(), execs,
                                     successors, use, entry_registers,
                                     alu_results);
      for (size_t i = 0; i < xe::countof(entry_registers); ++i) {
        entry_not_only_dithering_registers_[i] |= entry_registers[i];
      }
    }
  }
}

bool Shader::IsEntryXYOnlyDitheringDependentFetches(uint32_t reg) const {
  if (!(GetEntryRoundingSensitiveComponents(reg) & 0b0011) ||
      (GetEntryRegisterComponents(entry_not_only_dithering_registers_, reg) &
       0b0011)) {
    return false;
  }
  bool any_fetch_reached = false;
  for (uint32_t address = 0; address < texture_fetch_coordinate_sources_.size();
       ++address) {
    if (!GetTextureFetchAxesReachedByEntryXY(address, reg)) {
      continue;
    }
    any_fetch_reached = true;
    uint64_t sources = texture_fetch_coordinate_sources_[address];
    if ((uint32_t(sources | (sources >> 32)) & kFetchResultCoordinateSources) !=
        kFetchResultCoordinateSources) {
      return false;
    }
  }
  return any_fetch_reached;
}

void Shader::GatherMemExportAddressSteps() {
  if (type() != xenos::ShaderType::kVertex || !memexport_eM_written_) {
    return;
  }

  // Only unconditional execs and loops of them are followed so every
  // instruction outside the loops runs once in the stored order.
  struct Instruction {
    bool is_alu = false;
    bool is_in_loop = false;
    // The loop constant aL comes from, UINT32_MAX if not in exactly one loop
    // starting with its own aL.
    uint32_t loop_constant = UINT32_MAX;
    // How many export allocations are before the instruction.
    uint32_t memexport_alloc_count = 0;
    ParsedAluInstruction alu;
    InstructionResult fetch_result;
  };
  std::vector<Instruction> instructions;
  struct Loop {
    uint32_t start_index;
    uint32_t skip_address;
    uint32_t loop_constant;
    bool is_repeat;
  };
  std::vector<Loop> loops;
  uint32_t memexport_alloc_count = 0;
  VertexFetchInstruction previous_vfetch_full;
  std::memset(&previous_vfetch_full, 0, sizeof(previous_vfetch_full));
  bool is_ended = false;
  for (uint32_t i = 0; i < cf_pair_index_bound_ * 2 && !is_ended; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_data_.data() + (i >> 1) * 3, cf_ab);
    const ControlFlowInstruction& cf = cf_ab[i & 1];
    switch (cf.opcode()) {
      case ControlFlowOpcode::kNop:
        continue;
      case ControlFlowOpcode::kAlloc:
        memexport_alloc_count += cf.alloc.alloc_type() == AllocType::kMemory;
        continue;
      case ControlFlowOpcode::kExec:
      case ControlFlowOpcode::kExecEnd:
        break;
      case ControlFlowOpcode::kLoopStart:
        loops.push_back({i, cf.loop_start.address(), cf.loop_start.loop_id(),
                         cf.loop_start.is_repeat()});
        continue;
      case ControlFlowOpcode::kLoopEnd:
        // Entered and left only through its own start and end, which use the
        // same loop constant.
        if (loops.empty() ||
            cf.loop_end.address() != loops.back().start_index + 1 ||
            loops.back().skip_address != i + 1 ||
            cf.loop_end.loop_id() != loops.back().loop_constant) {
          return;
        }
        loops.pop_back();
        continue;
      default:
        return;
    }
    ParsedExecInstruction exec;
    ParseControlFlowExec(cf.exec, i, exec);
    is_ended = exec.is_end;
    uint32_t sequence = exec.sequence;
    for (uint32_t instr_offset = exec.instruction_address;
         instr_offset < exec.instruction_address + exec.instruction_count;
         ++instr_offset, sequence >>= 2) {
      const uint32_t* op_ptr = ucode_data_.data() + instr_offset * 3;
      Instruction& instruction = instructions.emplace_back();
      instruction.is_in_loop = !loops.empty();
      if (loops.size() == 1 && !loops.back().is_repeat) {
        instruction.loop_constant = loops.back().loop_constant;
      }
      instruction.memexport_alloc_count = memexport_alloc_count;
      if (sequence & 0b01) {
        auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
        if (op.opcode() == FetchOpcode::kVertexFetch) {
          ParsedVertexFetchInstruction fetch_instr;
          if (ParseVertexFetchInstruction(op.vertex_fetch(),
                                          previous_vfetch_full, fetch_instr)) {
            previous_vfetch_full = op.vertex_fetch();
          }
          instruction.fetch_result = fetch_instr.result;
        } else {
          ParsedTextureFetchInstruction fetch_instr;
          ParseTextureFetchInstruction(op.texture_fetch(), fetch_instr);
          instruction.fetch_result = fetch_instr.result;
        }
      } else {
        instruction.is_alu = true;
        ParseAluInstruction(*reinterpret_cast<const AluInstruction*>(op_ptr),
                            type(), instruction.alu);
      }
    }
  }
  if (!loops.empty()) {
    return;
  }

  // Backward from the eA writes, through the instructions writing what's needed
  // by the ones gathered already. False if the eA components can't be followed.
  auto gather_steps = [&instructions](
                          uint32_t eA_components,
                          std::vector<MemExportAddressStep>& steps) {
    uint8_t needed[xenos::kMaxShaderTempRegisters] = {};
    bool ps_needed = false;
    auto need_operand = [&needed](const InstructionOperand& operand,
                                  uint32_t component_index) {
      if (operand.storage_source != InstructionStorageSource::kRegister ||
          operand.storage_addressing_mode !=
              InstructionStorageAddressingMode::kAbsolute) {
        return;
      }
      SwizzleSource component = operand.GetComponent(component_index);
      if (component >= SwizzleSource::kX && component <= SwizzleSource::kW) {
        needed[operand.storage_index] |=
            1 << (uint32_t(component) - uint32_t(SwizzleSource::kX));
      }
    };
    auto is_written_register_absolute = [](const InstructionResult& result) {
      return result.storage_target != InstructionStorageTarget::kRegister ||
             !result.GetUsedWriteMask() ||
             result.storage_addressing_mode ==
                 InstructionStorageAddressingMode::kAbsolute;
    };
    // What a write to a register relative to aL reaches depends on the loop
    // constant so what it writes before is still followed.
    auto add_relative_write = [&steps](const InstructionResult& result,
                                       const Instruction& instruction) {
      if (result.storage_addressing_mode !=
              InstructionStorageAddressingMode::kLoopRelative ||
          instruction.loop_constant == UINT32_MAX) {
        return false;
      }
      MemExportAddressStep& step = steps.emplace_back();
      step.unknown_register = result.storage_index;
      step.unknown_components = result.GetUsedWriteMask();
      step.unknown_loop_constant = instruction.loop_constant;
      return true;
    };
    for (size_t i = instructions.size(); i-- > 0;) {
      const Instruction& instruction = instructions[i];
      if (!instruction.is_alu) {
        const InstructionResult& result = instruction.fetch_result;
        if (!is_written_register_absolute(result)) {
          if (!add_relative_write(result, instruction)) {
            return false;
          }
          continue;
        }
        if (result.storage_target != InstructionStorageTarget::kRegister) {
          continue;
        }
        uint32_t unknown_components =
            needed[result.storage_index] & result.GetUsedWriteMask();
        if (unknown_components) {
          needed[result.storage_index] &= ~unknown_components;
          MemExportAddressStep& step = steps.emplace_back();
          step.unknown_register = result.storage_index;
          step.unknown_components = unknown_components;
        }
        continue;
      }
      const ParsedAluInstruction& alu = instruction.alu;
      if (alu.IsNop()) {
        continue;
      }
      const InstructionResult& vector_result = alu.vector_and_constant_result;
      const InstructionResult& scalar_result = alu.scalar_result;
      bool is_vector_relative = !is_written_register_absolute(vector_result);
      bool is_scalar_relative = !is_written_register_absolute(scalar_result);
      if ((is_scalar_relative &&
           !add_relative_write(scalar_result, instruction)) ||
          (is_vector_relative &&
           !add_relative_write(vector_result, instruction))) {
        return false;
      }
      uint32_t stream_constant = UINT32_MAX;
      uint32_t vector_needed = 0b0000;
      uint32_t scalar_needed = 0b0000;
      if (vector_result.storage_target ==
          InstructionStorageTarget::kExportAddress) {
        if (!vector_result.GetUsedWriteMask() &&
            !scalar_result.GetUsedWriteMask()) {
          continue;
        }
        stream_constant = alu.GetMemExportStreamConstant();
        if (stream_constant == UINT32_MAX || scalar_result.GetUsedWriteMask() ||
            (vector_result.GetUsedWriteMask() & eA_components) !=
                eA_components) {
          return false;
        }
        vector_needed = eA_components;
      } else {
        // The scalar result is written after the vector one.
        if (!is_scalar_relative && scalar_result.storage_target ==
                                       InstructionStorageTarget::kRegister) {
          scalar_needed = needed[scalar_result.storage_index] &
                          scalar_result.GetUsedWriteMask();
          needed[scalar_result.storage_index] &= ~scalar_needed;
        }
        if (!is_vector_relative && vector_result.storage_target ==
                                       InstructionStorageTarget::kRegister) {
          vector_needed = needed[vector_result.storage_index] &
                          vector_result.GetUsedWriteMask();
          needed[vector_result.storage_index] &= ~vector_needed;
        }
      }
      bool is_ps_written = alu.scalar_opcode != AluScalarOpcode::kRetainPrev;
      bool is_scalar_needed = scalar_needed || (ps_needed && is_ps_written);
      if (!vector_needed && !is_scalar_needed) {
        continue;
      }
      // Has to run once.
      if (alu.is_predicated || instruction.is_in_loop) {
        return false;
      }
      for (uint32_t j = 0; j < 4; ++j) {
        if (!(vector_needed & (1 << j)) ||
            vector_result.components[j] > SwizzleSource::kW) {
          continue;
        }
        for (uint32_t k = 0; k < alu.vector_operand_count; ++k) {
          need_operand(alu.vector_operands[k], j);
        }
      }
      if (is_scalar_needed) {
        if (is_ps_written) {
          ps_needed = alu.scalar_opcode == AluScalarOpcode::kMulsPrev;
          for (uint32_t j = 0; j < alu.scalar_operand_count; ++j) {
            const InstructionOperand& operand = alu.scalar_operands[j];
            for (uint32_t k = 0; k < operand.component_count; ++k) {
              need_operand(operand, k);
            }
          }
        } else {
          ps_needed = true;
        }
      }
      MemExportAddressStep& step = steps.emplace_back();
      step.is_alu = true;
      step.alu = alu;
      step.alu_vector_components = vector_needed;
      step.alu_scalar = is_scalar_needed;
      step.stream_constant = stream_constant;
    }
    std::reverse(steps.begin(), steps.end());
    return true;
  };
  // The index is in Y. X, Z and W have to be the stream's for the export to
  // be done.
  std::vector<MemExportAddressStep> steps;
  bool is_eA_followed = gather_steps(0b1111, steps);
  if (!is_eA_followed) {
    steps.clear();
    if (!gather_steps(0b0010, steps)) {
      return;
    }
  }
  memexport_address_steps_ = std::move(steps);
  if (!is_eA_followed) {
    return;
  }

  // The eA writes run once each as they have steps, which are in the same
  // order. An export allocation resets the address.
  MemExportAddressStep* eA_step = nullptr;
  auto next_step = memexport_address_steps_.begin();
  uint32_t eA_memexport_alloc_count = 0;
  uint8_t eM_written_after_eA = 0;
  for (const Instruction& instruction : instructions) {
    if (!instruction.is_alu) {
      continue;
    }
    const ParsedAluInstruction& alu = instruction.alu;
    for (const InstructionResult* result :
         {&alu.vector_and_constant_result, &alu.scalar_result}) {
      if (!result->GetUsedWriteMask()) {
        continue;
      }
      if (result->storage_target == InstructionStorageTarget::kExportAddress) {
        if (eA_step &&
            (!eA_step->eM_written ||
             instruction.memexport_alloc_count == eA_memexport_alloc_count)) {
          return;
        }
        next_step = std::find_if(next_step, memexport_address_steps_.end(),
                                 [](const MemExportAddressStep& step) {
                                   return step.stream_constant != UINT32_MAX;
                                 });
        if (next_step == memexport_address_steps_.end()) {
          return;
        }
        eA_step = &*next_step++;
        eA_memexport_alloc_count = instruction.memexport_alloc_count;
      } else if (result->storage_target ==
                 InstructionStorageTarget::kExportData) {
        if (!eA_step || alu.is_predicated || instruction.is_in_loop ||
            instruction.memexport_alloc_count != eA_memexport_alloc_count) {
          return;
        }
        eA_step->eM_written |= uint8_t(1) << result->storage_index;
        eM_written_after_eA |= uint8_t(1) << result->storage_index;
      }
    }
  }
  is_memexport_unconditional_ = eA_step && eA_step->eM_written &&
                                eM_written_after_eA == memexport_eM_written_;
}

void Shader::GatherTextureFetchCoordinateSources() {
  // Forward data flow over the control flow graph.
  std::vector<ParsedExecInstruction> execs;
  std::vector<std::vector<uint32_t>> successors;
  GatherControlFlowGraph(ucode_data_.data(), cf_pair_index_bound_, execs,
                         successors);
  uint32_t cf_index_count = uint32_t(execs.size());
  std::vector<std::vector<uint32_t>> predecessors(cf_index_count);
  for (uint32_t cf_index = 0; cf_index < cf_index_count; ++cf_index) {
    for (uint32_t successor : successors[cf_index]) {
      predecessors[successor].push_back(cf_index);
    }
  }

  CoordinateSourceValues values_on_entry;
  for (uint32_t i = 0; i < 16; ++i) {
    values_on_entry.registers[i][0] = UINT32_C(1) << i;
    values_on_entry.registers[i][1] = UINT32_C(1) << i;
    values_on_entry.registers[i][2] = UINT32_C(1) << (16 + i);
    values_on_entry.registers[i][3] = UINT32_C(1) << (16 + i);
  }

  std::vector<uint64_t> coordinate_sources(ucode_data_.size() / 3, 0);
  std::vector<CoordinateSourceValues> values_after(cf_index_count);
  bool values_changed;
  do {
    values_changed = false;
    for (uint32_t cf_index = 0; cf_index < cf_index_count; ++cf_index) {
      CoordinateSourceValues values;
      if (!cf_index) {
        values = values_on_entry;
      }
      for (uint32_t predecessor : predecessors[cf_index]) {
        values.Merge(values_after[predecessor]);
      }
      const ParsedExecInstruction& exec = execs[cf_index];
      CoordinateSourceValues values_if_skipped = values;
      for (uint32_t i = 0; i < exec.instruction_count; ++i) {
        uint32_t address = exec.instruction_address + i;
        if (address >= coordinate_sources.size()) {
          continue;
        }
        GatherInstructionCoordinateSources(
            ucode_data_.data() + address * 3,
            ((exec.sequence >> (i * 2)) & 0b01) != 0, type(), values,
            coordinate_sources[address]);
      }
      if (exec.type != ParsedExecInstruction::Type::kUnconditional) {
        values.Merge(values_if_skipped);
      }
      if (!(values == values_after[cf_index])) {
        values_after[cf_index] = values;
        values_changed = true;
      }
    }
  } while (values_changed);

  texture_fetch_coordinate_sources_ = std::move(coordinate_sources);

  // Backward, the texture fetch results reaching the coordinates.
  std::vector<uint8_t> results(ucode_data_.size() / 3, 0);
  uint64_t entry_registers[xenos::kMaxShaderTempRegisters / 16] = {};
  GatherEntryRoundingSensitivity(ucode_data_.data(), type(), execs, successors,
                                 ReachedUse::kTextureFetchCoordinates,
                                 entry_registers, results);
  do_texture_fetch_results_reach_coordinates_ = false;
  for (const ParsedExecInstruction& exec : execs) {
    for (uint32_t i = 0; i < exec.instruction_count; ++i) {
      uint32_t address = exec.instruction_address + i;
      if (((exec.sequence >> (i * 2)) & 0b01) && address < results.size() &&
          results[address]) {
        do_texture_fetch_results_reach_coordinates_ = true;
      }
    }
  }
  texture_fetch_coordinate_results_ = std::move(results);
}

ShaderTranslator::ShaderTranslator() = default;

ShaderTranslator::~ShaderTranslator() = default;

void ShaderTranslator::Reset() {
  errors_.clear();
  std::memset(&previous_vfetch_full_, 0, sizeof(previous_vfetch_full_));
}

bool ShaderTranslator::TranslateAnalyzedShader(
    Shader::Translation& translation) {
  const Shader& shader = translation.shader();
  assert_true(shader.is_ucode_analyzed());
  if (!shader.is_ucode_analyzed()) {
    XELOGE("AnalyzeUcode must be done on the shader before translation");
    return false;
  }
  translation_ = &translation;

  Reset();

  register_count_ = shader.register_static_address_bound();
  if (shader.uses_register_dynamic_addressing()) {
    // An array of registers at the end of the r# space may be dynamically
    // addressable - ensure enough space, as specified in SQ_PROGRAM_CNTL, is
    // allocated.
    register_count_ = std::max(register_count_, GetModificationRegisterCount());
  }

  StartTranslation();

  const uint32_t* ucode_dwords = shader.ucode_data().data();

  // TODO(Triang3l): Remove when the old SPIR-V shader translator is deleted.
  uint32_t cf_pair_index_bound = shader.cf_pair_index_bound();
  std::vector<ControlFlowInstruction> cf_instructions;
  for (uint32_t i = 0; i < cf_pair_index_bound; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_dwords + i * 3, cf_ab);
    cf_instructions.push_back(cf_ab[0]);
    cf_instructions.push_back(cf_ab[1]);
  }
  PreProcessControlFlowInstructions(cf_instructions);

  // Translate all instructions.
  const std::set<uint32_t>& label_addresses = shader.label_addresses();
  for (uint32_t i = 0; i < cf_pair_index_bound; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(ucode_dwords + i * 3, cf_ab);
    for (uint32_t j = 0; j < 2; ++j) {
      uint32_t cf_index = i * 2 + j;
      cf_index_ = cf_index;
      if (label_addresses.find(cf_index) != label_addresses.end()) {
        ProcessLabel(cf_index);
      }
      ProcessControlFlowInstructionBegin(cf_index);
      TranslateControlFlowInstruction(cf_ab[j]);
      ProcessControlFlowInstructionEnd(cf_index);
    }
  }

  translation.errors_ = std::move(errors_);
  translation.translated_binary_ = CompleteTranslation();

  bool is_valid = true;
  for (const auto& error : translation.errors_) {
    if (error.is_fatal) {
      is_valid = false;
      break;
    }
  }
  translation.is_valid_.store(is_valid, std::memory_order_relaxed);

  PostTranslation();

  // Publish last: a thread that lost TryClaimTranslation spins on
  // is_translated() and reads the validity and the binary right after, so all
  // of the above has to be visible once it observes this.
  translation.is_translated_.store(true, std::memory_order_release);

  // In case is_valid_ is modified by PostTranslation, reload.
  if (translation.is_valid()) {
    XELOGI("Shader {:016X} {} translated successfully ({} bytes)",
           shader.ucode_data_hash(),
           shader.type() == xenos::ShaderType::kVertex ? "vertex" : "pixel",
           translation.translated_binary_.size());
  }

  return translation.is_valid();
}

void ShaderTranslator::EmitTranslationError(const char* message,
                                            bool is_fatal) {
  Shader::Error error;
  error.is_fatal = is_fatal;
  error.message = message;
  // TODO(benvanik): location information.
  errors_.push_back(std::move(error));
  XELOGE("Shader translation {}error: {}", is_fatal ? "fatal " : "", message);
}

void ShaderTranslator::TranslateControlFlowInstruction(
    const ControlFlowInstruction& cf) {
  switch (cf.opcode()) {
    case ControlFlowOpcode::kNop:
      ProcessControlFlowNopInstruction(cf_index_);
      break;
    case ControlFlowOpcode::kExec:
    case ControlFlowOpcode::kExecEnd: {
      ParsedExecInstruction instr;
      ParseControlFlowExec(cf.exec, cf_index_, instr);
      TranslateExecInstructions(instr);
    } break;
    case ControlFlowOpcode::kCondExec:
    case ControlFlowOpcode::kCondExecEnd:
    case ControlFlowOpcode::kCondExecPredClean:
    case ControlFlowOpcode::kCondExecPredCleanEnd: {
      ParsedExecInstruction instr;
      ParseControlFlowCondExec(cf.cond_exec, cf_index_, instr);
      TranslateExecInstructions(instr);
    } break;
    case ControlFlowOpcode::kCondExecPred:
    case ControlFlowOpcode::kCondExecPredEnd: {
      ParsedExecInstruction instr;
      ParseControlFlowCondExecPred(cf.cond_exec_pred, cf_index_, instr);
      TranslateExecInstructions(instr);
    } break;
    case ControlFlowOpcode::kLoopStart: {
      ParsedLoopStartInstruction instr;
      ParseControlFlowLoopStart(cf.loop_start, cf_index_, instr);
      ProcessLoopStartInstruction(instr);
    } break;
    case ControlFlowOpcode::kLoopEnd: {
      ParsedLoopEndInstruction instr;
      ParseControlFlowLoopEnd(cf.loop_end, cf_index_, instr);
      ProcessLoopEndInstruction(instr);
    } break;
    case ControlFlowOpcode::kCondCall: {
      ParsedCallInstruction instr;
      ParseControlFlowCondCall(cf.cond_call, cf_index_, instr);
      ProcessCallInstruction(instr);
    } break;
    case ControlFlowOpcode::kReturn: {
      ParsedReturnInstruction instr;
      ParseControlFlowReturn(cf.ret, cf_index_, instr);
      ProcessReturnInstruction(instr);
    } break;
    case ControlFlowOpcode::kCondJmp: {
      ParsedJumpInstruction instr;
      ParseControlFlowCondJmp(cf.cond_jmp, cf_index_, instr);
      ProcessJumpInstruction(instr);
    } break;
    case ControlFlowOpcode::kAlloc: {
      ParsedAllocInstruction instr;
      ParseControlFlowAlloc(cf.alloc, cf_index_, is_vertex_shader(), instr);
      const std::vector<Shader::ControlFlowMemExportInfo>& cf_memexport_info =
          current_shader().cf_memexport_info();
      ProcessAllocInstruction(instr,
                              instr.dword_index < cf_memexport_info.size()
                                  ? cf_memexport_info[instr.dword_index]
                                        .eM_potentially_written_before
                                  : 0);
    } break;
    case ControlFlowOpcode::kMarkVsFetchDone:
      break;
    default:
      assert_unhandled_case(cf.opcode);
      break;
  }
  // TODO(benvanik): return if (DoesControlFlowOpcodeEndShader(cf.opcode()))?
}

void ParseControlFlowExec(const ControlFlowExecInstruction& cf,
                          uint32_t cf_index, ParsedExecInstruction& instr) {
  instr.dword_index = cf_index;
  instr.opcode = cf.opcode();
  instr.opcode_name =
      cf.opcode() == ControlFlowOpcode::kExecEnd ? "exece" : "exec";
  instr.instruction_address = cf.address();
  instr.instruction_count = cf.count();
  instr.type = ParsedExecInstruction::Type::kUnconditional;
  instr.is_end = cf.opcode() == ControlFlowOpcode::kExecEnd;
  instr.is_predicate_clean = cf.is_predicate_clean();
  instr.is_yield = cf.is_yield();
  instr.sequence = cf.sequence();
}

void ParseControlFlowCondExec(const ControlFlowCondExecInstruction& cf,
                              uint32_t cf_index, ParsedExecInstruction& instr) {
  instr.dword_index = cf_index;
  instr.opcode = cf.opcode();
  instr.opcode_name = "cexec";
  switch (cf.opcode()) {
    case ControlFlowOpcode::kCondExecEnd:
    case ControlFlowOpcode::kCondExecPredCleanEnd:
      instr.opcode_name = "cexece";
      instr.is_end = true;
      break;
    default:
      break;
  }
  instr.instruction_address = cf.address();
  instr.instruction_count = cf.count();
  instr.type = ParsedExecInstruction::Type::kConditional;
  instr.bool_constant_index = cf.bool_address();
  instr.condition = cf.condition();
  switch (cf.opcode()) {
    case ControlFlowOpcode::kCondExec:
    case ControlFlowOpcode::kCondExecEnd:
      instr.is_predicate_clean = false;
      break;
    default:
      break;
  }
  instr.is_yield = cf.is_yield();
  instr.sequence = cf.sequence();
}

void ParseControlFlowCondExecPred(const ControlFlowCondExecPredInstruction& cf,
                                  uint32_t cf_index,
                                  ParsedExecInstruction& instr) {
  instr.dword_index = cf_index;
  instr.opcode = cf.opcode();
  instr.opcode_name =
      cf.opcode() == ControlFlowOpcode::kCondExecPredEnd ? "exece" : "exec";
  instr.instruction_address = cf.address();
  instr.instruction_count = cf.count();
  instr.type = ParsedExecInstruction::Type::kPredicated;
  instr.condition = cf.condition();
  instr.is_end = cf.opcode() == ControlFlowOpcode::kCondExecPredEnd;
  instr.is_predicate_clean = cf.is_predicate_clean();
  instr.is_yield = cf.is_yield();
  instr.sequence = cf.sequence();
}

void ParseControlFlowLoopStart(const ControlFlowLoopStartInstruction& cf,
                               uint32_t cf_index,
                               ParsedLoopStartInstruction& instr) {
  instr.dword_index = cf_index;
  instr.loop_constant_index = cf.loop_id();
  instr.is_repeat = cf.is_repeat();
  instr.loop_skip_address = cf.address();
}

void ParseControlFlowLoopEnd(const ControlFlowLoopEndInstruction& cf,
                             uint32_t cf_index,
                             ParsedLoopEndInstruction& instr) {
  instr.dword_index = cf_index;
  instr.is_predicated_break = cf.is_predicated_break();
  instr.predicate_condition = cf.condition();
  instr.loop_constant_index = cf.loop_id();
  instr.loop_body_address = cf.address();
}

void ParseControlFlowCondCall(const ControlFlowCondCallInstruction& cf,
                              uint32_t cf_index, ParsedCallInstruction& instr) {
  instr.dword_index = cf_index;
  instr.target_address = cf.address();
  if (cf.is_unconditional()) {
    instr.type = ParsedCallInstruction::Type::kUnconditional;
  } else if (cf.is_predicated()) {
    instr.type = ParsedCallInstruction::Type::kPredicated;
    instr.condition = cf.condition();
  } else {
    instr.type = ParsedCallInstruction::Type::kConditional;
    instr.bool_constant_index = cf.bool_address();
    instr.condition = cf.condition();
  }
}

void ParseControlFlowReturn(const ControlFlowReturnInstruction& cf,
                            uint32_t cf_index, ParsedReturnInstruction& instr) {
  instr.dword_index = cf_index;
}

void ParseControlFlowCondJmp(const ControlFlowCondJmpInstruction& cf,
                             uint32_t cf_index, ParsedJumpInstruction& instr) {
  instr.dword_index = cf_index;
  instr.target_address = cf.address();
  if (cf.is_unconditional()) {
    instr.type = ParsedJumpInstruction::Type::kUnconditional;
  } else if (cf.is_predicated()) {
    instr.type = ParsedJumpInstruction::Type::kPredicated;
    instr.condition = cf.condition();
  } else {
    instr.type = ParsedJumpInstruction::Type::kConditional;
    instr.bool_constant_index = cf.bool_address();
    instr.condition = cf.condition();
  }
}

void ParseControlFlowAlloc(const ControlFlowAllocInstruction& cf,
                           uint32_t cf_index, bool is_vertex_shader,
                           ParsedAllocInstruction& instr) {
  instr.dword_index = cf_index;
  instr.type = cf.alloc_type();
  instr.count = cf.size();
  instr.is_vertex_shader = is_vertex_shader;
}

void ShaderTranslator::TranslateExecInstructions(
    const ParsedExecInstruction& instr) {
  ProcessExecInstructionBegin(instr);

  const std::vector<Shader::ControlFlowMemExportInfo>& cf_memexport_info =
      current_shader().cf_memexport_info();
  uint8_t eM_potentially_written_before =
      instr.dword_index < cf_memexport_info.size()
          ? cf_memexport_info[instr.dword_index].eM_potentially_written_before
          : 0;

  const uint32_t* ucode_dwords = current_shader().ucode_data().data();
  uint32_t sequence = instr.sequence;
  for (uint32_t instr_offset = instr.instruction_address;
       instr_offset < instr.instruction_address + instr.instruction_count;
       ++instr_offset, sequence >>= 2) {
    instruction_address_ = instr_offset;
    const uint32_t* op_ptr = ucode_dwords + instr_offset * 3;
    if (sequence & 0b01) {
      auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
      if (op.opcode() == FetchOpcode::kVertexFetch) {
        const VertexFetchInstruction& vfetch_op = op.vertex_fetch();
        ParsedVertexFetchInstruction vfetch_instr;
        if (ParseVertexFetchInstruction(vfetch_op, previous_vfetch_full_,
                                        vfetch_instr)) {
          previous_vfetch_full_ = vfetch_op;
        }
        ProcessVertexFetchInstruction(vfetch_instr);
      } else {
        ParsedTextureFetchInstruction tfetch_instr;
        ParseTextureFetchInstruction(op.texture_fetch(), tfetch_instr);
        ProcessTextureFetchInstruction(tfetch_instr);
      }
    } else {
      auto& op = *reinterpret_cast<const AluInstruction*>(op_ptr);
      ParsedAluInstruction alu_instr;
      ParseAluInstruction(op, current_shader().type(), alu_instr);
      ProcessAluInstruction(alu_instr, eM_potentially_written_before);
      if (alu_instr.vector_and_constant_result.storage_target ==
              InstructionStorageTarget::kExportData &&
          alu_instr.vector_and_constant_result.GetUsedWriteMask()) {
        eM_potentially_written_before |=
            uint8_t(1) << alu_instr.vector_and_constant_result.storage_index;
      }
      if (alu_instr.scalar_result.storage_target ==
              InstructionStorageTarget::kExportData &&
          alu_instr.scalar_result.GetUsedWriteMask()) {
        eM_potentially_written_before |=
            uint8_t(1) << alu_instr.scalar_result.storage_index;
      }
    }
  }

  ProcessExecInstructionEnd(instr);
}

static void ParseFetchInstructionResult(uint32_t dest, uint32_t swizzle,
                                        bool is_relative,
                                        InstructionResult& result) {
  result.storage_target = InstructionStorageTarget::kRegister;
  result.storage_index = dest;
  result.is_clamped = false;
  result.storage_addressing_mode =
      is_relative ? InstructionStorageAddressingMode::kLoopRelative
                  : InstructionStorageAddressingMode::kAbsolute;
  result.original_write_mask = 0b1111;
  for (int i = 0; i < 4; ++i) {
    SwizzleSource component_source = SwizzleSource::k0;
    ucode::FetchDestinationSwizzle component_swizzle =
        ucode::GetFetchDestinationComponentSwizzle(swizzle, i);
    switch (component_swizzle) {
      case ucode::FetchDestinationSwizzle::kX:
        component_source = SwizzleSource::kX;
        break;
      case ucode::FetchDestinationSwizzle::kY:
        component_source = SwizzleSource::kY;
        break;
      case ucode::FetchDestinationSwizzle::kZ:
        component_source = SwizzleSource::kZ;
        break;
      case ucode::FetchDestinationSwizzle::kW:
        component_source = SwizzleSource::kW;
        break;
      case ucode::FetchDestinationSwizzle::k1:
        component_source = SwizzleSource::k1;
        break;
      case ucode::FetchDestinationSwizzle::kKeep:
        result.original_write_mask &= ~(UINT32_C(1) << i);
        break;
      default:
        // ucode::FetchDestinationSwizzle::k0 or the invalid swizzle 6.
        // TODO(Triang3l): Find the correct handling of the invalid swizzle 6.
        assert_true(component_swizzle == ucode::FetchDestinationSwizzle::k0);
        component_source = SwizzleSource::k0;
        break;
    }
    result.components[i] = component_source;
  }
}

bool ParseVertexFetchInstruction(const VertexFetchInstruction& op,
                                 const VertexFetchInstruction& previous_full_op,
                                 ParsedVertexFetchInstruction& instr) {
  instr.opcode = FetchOpcode::kVertexFetch;
  instr.opcode_name = op.is_mini_fetch() ? "vfetch_mini" : "vfetch_full";
  instr.is_mini_fetch = op.is_mini_fetch();
  instr.is_predicated = op.is_predicated();
  instr.predicate_condition = op.predicate_condition();

  ParseFetchInstructionResult(op.dest(), op.dest_swizzle(),
                              op.is_dest_relative(), instr.result);

  // Reuse previous vfetch_full if this is a mini.
  const auto& full_op = op.is_mini_fetch() ? previous_full_op : op;
  auto& src_op = instr.operands[instr.operand_count++];
  src_op.storage_source = InstructionStorageSource::kRegister;
  src_op.storage_index = full_op.src();
  src_op.storage_addressing_mode =
      full_op.is_src_relative()
          ? InstructionStorageAddressingMode::kLoopRelative
          : InstructionStorageAddressingMode::kAbsolute;
  src_op.is_negated = false;
  src_op.is_absolute_value = false;
  src_op.component_count = 1;
  uint32_t swizzle = full_op.src_swizzle();
  for (uint32_t j = 0; j < src_op.component_count; ++j, swizzle >>= 2) {
    src_op.components[j] = GetSwizzleFromComponentIndex(swizzle & 0x3);
  }

  auto& const_op = instr.operands[instr.operand_count++];
  const_op.storage_source = InstructionStorageSource::kVertexFetchConstant;
  const_op.storage_index = full_op.fetch_constant_index();

  instr.attributes.data_format = op.data_format();
  instr.attributes.offset = op.offset();
  instr.attributes.stride = full_op.stride();
  instr.attributes.exp_adjust = op.exp_adjust();
  instr.attributes.prefetch_count = op.prefetch_count();
  instr.attributes.is_index_rounded = full_op.is_index_rounded();
  instr.attributes.is_signed = op.is_signed();
  instr.attributes.is_integer = !op.is_normalized();

  return !op.is_mini_fetch();
}

void ParseTextureFetchInstruction(const TextureFetchInstruction& op,
                                  ParsedTextureFetchInstruction& instr) {
  struct TextureFetchOpcodeInfo {
    const char* name;
    bool has_dest;
    bool has_const;
    bool has_attributes;
    uint32_t override_component_count;
  } opcode_info;
  switch (op.opcode()) {
    case FetchOpcode::kTextureFetch: {
      static const char* kNames[] = {"tfetch1D", "tfetch2D", "tfetch3D",
                                     "tfetchCube"};
      opcode_info = {kNames[static_cast<int>(op.dimension())], true, true, true,
                     0};
    } break;
    case FetchOpcode::kGetTextureBorderColorFrac: {
      static const char* kNames[] = {"getBCF1D", "getBCF2D", "getBCF3D",
                                     "getBCFCube"};
      opcode_info = {kNames[static_cast<int>(op.dimension())], true, true, true,
                     0};
    } break;
    case FetchOpcode::kGetTextureComputedLod: {
      static const char* kNames[] = {"getCompTexLOD1D", "getCompTexLOD2D",
                                     "getCompTexLOD3D", "getCompTexLODCube"};
      opcode_info = {kNames[static_cast<int>(op.dimension())], true, true, true,
                     0};
    } break;
    case FetchOpcode::kGetTextureGradients:
      opcode_info = {"getGradients", true, true, true, 2};
      break;
    case FetchOpcode::kGetTextureWeights: {
      static const char* kNames[] = {"getWeights1D", "getWeights2D",
                                     "getWeights3D", "getWeightsCube"};
      opcode_info = {kNames[static_cast<int>(op.dimension())], true, true, true,
                     0};
    } break;
    case FetchOpcode::kSetTextureLod:
      opcode_info = {"setTexLOD", false, false, false, 1};
      break;
    case FetchOpcode::kSetTextureGradientsHorz:
      opcode_info = {"setGradientH", false, false, false, 3};
      break;
    case FetchOpcode::kSetTextureGradientsVert:
      opcode_info = {"setGradientV", false, false, false, 3};
      break;
    default:
      assert_unhandled_case(fetch_opcode);
      return;
  }

  instr.opcode = op.opcode();
  instr.opcode_name = opcode_info.name;
  instr.dimension = op.dimension();
  instr.is_predicated = op.is_predicated();
  instr.predicate_condition = op.predicate_condition();

  if (opcode_info.has_dest) {
    ParseFetchInstructionResult(op.dest(), op.dest_swizzle(),
                                op.is_dest_relative(), instr.result);
  } else {
    instr.result.storage_target = InstructionStorageTarget::kNone;
  }

  auto& src_op = instr.operands[instr.operand_count++];
  src_op.storage_source = InstructionStorageSource::kRegister;
  src_op.storage_index = op.src();
  src_op.storage_addressing_mode =
      op.is_src_relative() ? InstructionStorageAddressingMode::kLoopRelative
                           : InstructionStorageAddressingMode::kAbsolute;
  src_op.is_negated = false;
  src_op.is_absolute_value = false;
  src_op.component_count =
      opcode_info.override_component_count
          ? opcode_info.override_component_count
          : xenos::GetFetchOpDimensionComponentCount(op.dimension());
  // getBCF goes with a tfetch and needs the same coordinates.
  if ((op.opcode() == FetchOpcode::kTextureFetch ||
       op.opcode() == FetchOpcode::kGetTextureBorderColorFrac) &&
      op.dimension() == xenos::FetchOpDimension::k1D) {
    uint32_t src_swizzle = op.src_swizzle();
    uint32_t src_select_x = src_swizzle & 0x3;
    if (((src_swizzle >> 2) & 0x3) != src_select_x ||
        ((src_swizzle >> 4) & 0x3) != src_select_x) {
      // 1D may provide XY for a 2D fetch constant. 545407D4's UI shader does
      // this, and it seems like we have to support it, even if it doesn't
      // make sense on paper.
      src_op.component_count = 2;
    }
  }
  // All three, also past the dimension's, which a 2D fetch from a 3D texture
  // uses as Z.
  uint32_t swizzle = op.src_swizzle();
  for (uint32_t j = 0; j < 3; ++j, swizzle >>= 2) {
    src_op.components[j] = GetSwizzleFromComponentIndex(swizzle & 0x3);
  }

  if (opcode_info.has_const) {
    auto& const_op = instr.operands[instr.operand_count++];
    const_op.storage_source = InstructionStorageSource::kTextureFetchConstant;
    const_op.storage_index = op.fetch_constant_index();
  }

  if (opcode_info.has_attributes) {
    instr.attributes.fetch_valid_only = op.fetch_valid_only();
    instr.attributes.unnormalized_coordinates = op.unnormalized_coordinates();
    instr.attributes.mag_filter = op.mag_filter();
    instr.attributes.min_filter = op.min_filter();
    instr.attributes.mip_filter = op.mip_filter();
    instr.attributes.aniso_filter = op.aniso_filter();
    instr.attributes.vol_mag_filter = op.vol_mag_filter();
    instr.attributes.vol_min_filter = op.vol_min_filter();
    instr.attributes.use_computed_lod = op.use_computed_lod();
    instr.attributes.use_register_lod = op.use_register_lod();
    instr.attributes.use_register_gradients = op.use_register_gradients();
    instr.attributes.lod_bias = op.lod_bias();
    instr.attributes.offset_x = op.offset_x();
    instr.attributes.offset_y = op.offset_y();
    instr.attributes.offset_z = op.offset_z();
  }
}

uint32_t ParsedTextureFetchInstruction::GetNonZeroResultComponents() const {
  uint32_t components = 0b0000;
  switch (opcode) {
    case FetchOpcode::kTextureFetch:
    case FetchOpcode::kGetTextureGradients:
    case FetchOpcode::kGetTextureBorderColorFrac:
      components = 0b1111;
      break;
    case FetchOpcode::kGetTextureComputedLod:
      // Not checking if the MipFilter is basemap because XNA doesn't accept
      // MipFilter for getCompTexLOD.
      components = 0b0001;
      break;
    case FetchOpcode::kGetTextureWeights:
      // FIXME(Triang3l): Not caring about mag/min filters currently for
      // simplicity. It's very unlikely that this instruction is ever seriously
      // used to retrieve weights of zero though.
      switch (dimension) {
        case xenos::FetchOpDimension::k1D:
          components = 0b1001;
          break;
        case xenos::FetchOpDimension::k2D:
        case xenos::FetchOpDimension::kCube:
          // TODO(Triang3l): Is the depth lerp factor always 0 for cube maps?
          components = 0b1011;
          break;
        case xenos::FetchOpDimension::k3DOrStacked:
          components = 0b1111;
          break;
      }
      if (attributes.mip_filter == xenos::TextureFilter::kBaseMap ||
          attributes.mip_filter == xenos::TextureFilter::kPoint) {
        components &= ~uint32_t(0b1000);
      }
      break;
    case FetchOpcode::kSetTextureLod:
    case FetchOpcode::kSetTextureGradientsHorz:
    case FetchOpcode::kSetTextureGradientsVert:
      components = 0b0000;
      break;
    default:
      assert_unhandled_case(opcode);
  }
  return result.GetUsedResultComponents() & components;
}

static void ParseAluInstructionOperand(const AluInstruction& op, uint32_t i,
                                       uint32_t swizzle_component_count,
                                       InstructionOperand& out_op,
                                       uint32_t scalar_second_component = 0) {
  out_op.is_negated = op.src_negate(i);
  uint32_t reg = op.src_reg(i);
  if (op.src_is_temp(i)) {
    out_op.storage_source = InstructionStorageSource::kRegister;
    out_op.storage_index = AluInstruction::src_temp_reg(reg);
    out_op.is_absolute_value = AluInstruction::is_src_temp_value_absolute(reg);
    out_op.storage_addressing_mode =
        AluInstruction::is_src_temp_relative(reg)
            ? InstructionStorageAddressingMode::kLoopRelative
            : InstructionStorageAddressingMode::kAbsolute;
  } else {
    out_op.storage_source = InstructionStorageSource::kConstantFloat;
    out_op.storage_index = reg;
    if (op.src_const_is_addressed(i)) {
      if (op.is_const_address_register_relative()) {
        out_op.storage_addressing_mode =
            InstructionStorageAddressingMode::kAddressRegisterRelative;
      } else {
        out_op.storage_addressing_mode =
            InstructionStorageAddressingMode::kLoopRelative;
      }
    } else {
      out_op.storage_addressing_mode =
          InstructionStorageAddressingMode::kAbsolute;
    }
    out_op.is_absolute_value = op.abs_constants();
  }
  out_op.component_count = swizzle_component_count;
  uint32_t swizzle = op.src_swizzle(i);
  if (swizzle_component_count == 1) {
    // Scalar `a` (W).
    out_op.components[0] = GetSwizzledAluSourceComponent(swizzle, 3);
  } else if (swizzle_component_count == 2) {
    // Scalar left-hand `a` (W) and right-hand `b` (X or Z).
    out_op.components[0] = GetSwizzledAluSourceComponent(swizzle, 3);
    out_op.components[1] =
        GetSwizzledAluSourceComponent(swizzle, scalar_second_component);
  } else if (swizzle_component_count == 3) {
    assert_always();
  } else if (swizzle_component_count == 4) {
    for (uint32_t j = 0; j < swizzle_component_count; ++j) {
      out_op.components[j] = GetSwizzledAluSourceComponent(swizzle, j);
    }
  }
}

bool ParsedAluInstruction::IsVectorOpDefaultNop() const {
  if (vector_opcode != ucode::AluVectorOpcode::kMax ||
      vector_and_constant_result.original_write_mask ||
      vector_and_constant_result.is_clamped ||
      vector_operands[0].storage_source !=
          InstructionStorageSource::kRegister ||
      vector_operands[0].storage_index != 0 ||
      vector_operands[0].storage_addressing_mode !=
          InstructionStorageAddressingMode::kAbsolute ||
      vector_operands[0].is_negated || vector_operands[0].is_absolute_value ||
      !vector_operands[0].IsStandardSwizzle() ||
      vector_operands[1].storage_source !=
          InstructionStorageSource::kRegister ||
      vector_operands[1].storage_index != 0 ||
      vector_operands[1].storage_addressing_mode !=
          InstructionStorageAddressingMode::kAbsolute ||
      vector_operands[1].is_negated || vector_operands[1].is_absolute_value ||
      !vector_operands[1].IsStandardSwizzle()) {
    return false;
  }
  if (vector_and_constant_result.storage_target ==
      InstructionStorageTarget::kRegister) {
    if (vector_and_constant_result.storage_index != 0 ||
        vector_and_constant_result.storage_addressing_mode !=
            InstructionStorageAddressingMode::kAbsolute) {
      return false;
    }
  } else {
    // In case both vector and scalar operations are nop, still need to write
    // somewhere that it's an export, not mov r0._, r0 + retain_prev r0._.
    // Accurate round trip is possible only if the target is o0 or oC0, because
    // if the total write mask is empty, the XNA assembler forces the
    // destination to be o0/oC0, but this doesn't really matter in this case.
    if (IsScalarOpDefaultNop()) {
      return false;
    }
  }
  return true;
}

void ParseAluInstruction(const AluInstruction& op,
                         xenos::ShaderType shader_type,
                         ParsedAluInstruction& instr) {
  instr.is_predicated = op.is_predicated();
  instr.predicate_condition = op.predicate_condition();

  bool is_export = op.is_export();

  InstructionStorageTarget storage_target = InstructionStorageTarget::kRegister;
  uint32_t storage_index_export = 0;
  if (is_export) {
    storage_target = InstructionStorageTarget::kNone;
    // Both vector and scalar operation export to vector_dest.
    ExportRegister export_register = ExportRegister(op.vector_dest());
    if (export_register == ExportRegister::kExportAddress) {
      storage_target = InstructionStorageTarget::kExportAddress;
    } else if (export_register >= ExportRegister::kExportData0 &&
               export_register <= ExportRegister::kExportData4) {
      storage_target = InstructionStorageTarget::kExportData;
      storage_index_export =
          uint32_t(export_register) - uint32_t(ExportRegister::kExportData0);
    } else if (shader_type == xenos::ShaderType::kVertex) {
      if (export_register >= ExportRegister::kVSInterpolator0 &&
          export_register <= ExportRegister::kVSInterpolator15) {
        storage_target = InstructionStorageTarget::kInterpolator;
        storage_index_export = uint32_t(export_register) -
                               uint32_t(ExportRegister::kVSInterpolator0);
      } else if (export_register == ExportRegister::kVSPosition) {
        storage_target = InstructionStorageTarget::kPosition;
      } else if (export_register ==
                 ExportRegister::kVSPointSizeEdgeFlagKillVertex) {
        storage_target = InstructionStorageTarget::kPointSizeEdgeFlagKillVertex;
      }
    } else if (shader_type == xenos::ShaderType::kPixel) {
      if (export_register >= ExportRegister::kPSColor0 &&
          export_register <= ExportRegister::kPSColor3) {
        storage_target = InstructionStorageTarget::kColor;
        storage_index_export =
            uint32_t(export_register) - uint32_t(ExportRegister::kPSColor0);
      } else if (export_register == ExportRegister::kPSDepth) {
        storage_target = InstructionStorageTarget::kDepth;
      }
    }
    if (storage_target == InstructionStorageTarget::kNone) {
      assert_always();
      XELOGE(
          "ShaderTranslator::ParseAluInstruction: Unsupported write to export "
          "{}",
          uint32_t(export_register));
    }
  }

  // Vector operation and constant 0/1 writes.

  ucode::AluVectorOpcode vector_opcode = op.vector_opcode();
  instr.vector_opcode = vector_opcode;
  const ucode::AluVectorOpcodeInfo& vector_opcode_info =
      ucode::GetAluVectorOpcodeInfo(vector_opcode);
  instr.vector_opcode_name = vector_opcode_info.name;

  instr.vector_and_constant_result.storage_target = storage_target;
  instr.vector_and_constant_result.storage_addressing_mode =
      InstructionStorageAddressingMode::kAbsolute;
  if (is_export) {
    instr.vector_and_constant_result.storage_index = storage_index_export;
  } else {
    instr.vector_and_constant_result.storage_index = op.vector_dest();
    if (op.is_vector_dest_relative()) {
      instr.vector_and_constant_result.storage_addressing_mode =
          InstructionStorageAddressingMode::kLoopRelative;
    }
  }
  instr.vector_and_constant_result.is_clamped = op.vector_clamp();
  uint32_t constant_0_mask = op.GetConstant0WriteMask();
  uint32_t constant_1_mask = op.GetConstant1WriteMask();
  instr.vector_and_constant_result.original_write_mask =
      op.GetVectorOpResultWriteMask() | constant_0_mask | constant_1_mask;
  for (uint32_t i = 0; i < 4; ++i) {
    SwizzleSource component = GetSwizzleFromComponentIndex(i);
    if (constant_0_mask & (1 << i)) {
      component = SwizzleSource::k0;
    } else if (constant_1_mask & (1 << i)) {
      component = SwizzleSource::k1;
    }
    instr.vector_and_constant_result.components[i] = component;
  }

  instr.vector_operand_count = vector_opcode_info.GetOperandCount();
  for (uint32_t i = 0; i < instr.vector_operand_count; ++i) {
    InstructionOperand& vector_operand = instr.vector_operands[i];
    ParseAluInstructionOperand(op, i + 1, 4, vector_operand);
  }

  // Scalar operation.

  ucode::AluScalarOpcode scalar_opcode = op.scalar_opcode();
  instr.scalar_opcode = scalar_opcode;
  const ucode::AluScalarOpcodeInfo& scalar_opcode_info =
      ucode::GetAluScalarOpcodeInfo(scalar_opcode);
  instr.scalar_opcode_name = scalar_opcode_info.name;

  instr.scalar_result.storage_target = storage_target;
  instr.scalar_result.storage_addressing_mode =
      InstructionStorageAddressingMode::kAbsolute;
  if (is_export) {
    instr.scalar_result.storage_index = storage_index_export;
  } else {
    instr.scalar_result.storage_index = op.scalar_dest();
    if (op.is_scalar_dest_relative()) {
      instr.scalar_result.storage_addressing_mode =
          InstructionStorageAddressingMode::kLoopRelative;
    }
  }
  instr.scalar_result.is_clamped = op.scalar_clamp();
  instr.scalar_result.original_write_mask = op.GetScalarOpResultWriteMask();
  for (uint32_t i = 0; i < 4; ++i) {
    instr.scalar_result.components[i] = GetSwizzleFromComponentIndex(i);
  }

  instr.scalar_operand_count = scalar_opcode_info.operand_count;
  if (instr.scalar_operand_count) {
    if (instr.scalar_operand_count == 1) {
      // The scalar operation shares source 3 with the vector operation. If the
      // vector operation uses source 3, the scalar `b` component is Z;
      // otherwise it is X.
      ParseAluInstructionOperand(
          op, 3, scalar_opcode_info.single_operand_is_two_component ? 2 : 1,
          instr.scalar_operands[0],
          vector_opcode_info.GetOperandCount() == 3 ? 2 : 0);
    } else {
      // Constant and temporary register.

      bool src3_negate = op.src_negate(3);
      uint32_t src3_swizzle = op.src_swizzle(3);

      // Left-hand constant operand (`a` - W swizzle).
      InstructionOperand& const_op = instr.scalar_operands[0];
      const_op.is_negated = src3_negate;
      const_op.is_absolute_value = op.abs_constants();
      const_op.storage_source = InstructionStorageSource::kConstantFloat;
      const_op.storage_index = op.src_reg(3);
      if (op.src_const_is_addressed(3)) {
        if (op.is_const_address_register_relative()) {
          const_op.storage_addressing_mode =
              InstructionStorageAddressingMode::kAddressRegisterRelative;
        } else {
          const_op.storage_addressing_mode =
              InstructionStorageAddressingMode::kLoopRelative;
        }
      } else {
        const_op.storage_addressing_mode =
            InstructionStorageAddressingMode::kAbsolute;
      }
      const_op.component_count = 1;
      const_op.components[0] = GetSwizzledAluSourceComponent(src3_swizzle, 3);

      // Right-hand temporary register operand (`b` - X swizzle).
      InstructionOperand& temp_op = instr.scalar_operands[1];
      temp_op.is_negated = src3_negate;
      temp_op.is_absolute_value = op.abs_constants();
      temp_op.storage_source = InstructionStorageSource::kRegister;
      temp_op.storage_index = op.scalar_const_reg_op_src_temp_reg();
      temp_op.storage_addressing_mode =
          InstructionStorageAddressingMode::kAbsolute;
      temp_op.component_count = 1;
      temp_op.components[0] = GetSwizzledAluSourceComponent(src3_swizzle, 0);
    }
  }
}

bool ParsedAluInstruction::IsScalarOpDefaultNop() const {
  if (scalar_opcode != ucode::AluScalarOpcode::kRetainPrev ||
      scalar_result.original_write_mask || scalar_result.is_clamped) {
    return false;
  }
  if (scalar_result.storage_target == InstructionStorageTarget::kRegister) {
    if (scalar_result.storage_index != 0 ||
        scalar_result.storage_addressing_mode !=
            InstructionStorageAddressingMode::kAbsolute) {
      return false;
    }
  }
  // For exports, if both are nop, the vector operation will be kept to state in
  // the microcode that the destination in the microcode is an export.
  return true;
}

bool ParsedAluInstruction::IsNop() const {
  return scalar_opcode == ucode::AluScalarOpcode::kRetainPrev &&
         !scalar_result.GetUsedWriteMask() &&
         !vector_and_constant_result.GetUsedWriteMask() &&
         !ucode::GetAluVectorOpcodeInfo(vector_opcode).changed_state;
}

uint32_t ParsedAluInstruction::GetMemExportStreamConstant() const {
  if (vector_and_constant_result.storage_target ==
          InstructionStorageTarget::kExportAddress &&
      vector_opcode == ucode::AluVectorOpcode::kMad &&
      vector_and_constant_result.GetUsedResultComponents() == 0b1111 &&
      !vector_and_constant_result.is_clamped &&
      vector_operands[2].storage_source ==
          InstructionStorageSource::kConstantFloat &&
      vector_operands[2].storage_addressing_mode ==
          InstructionStorageAddressingMode::kAbsolute &&
      vector_operands[2].IsStandardSwizzle() &&
      !vector_operands[2].is_negated && !vector_operands[2].is_absolute_value) {
    return vector_operands[2].storage_index;
  }
  return UINT32_MAX;
}

}  // namespace gpu
}  // namespace xe
