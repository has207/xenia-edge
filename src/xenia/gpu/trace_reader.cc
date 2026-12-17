/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/trace_reader.h"

#include "third_party/snappy/snappy.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/mapped_memory.h"
#include "xenia/base/math.h"
#include "xenia/base/platform.h"
#include "xenia/gpu/packet_disassembler.h"
#include "xenia/gpu/trace_protocol.h"
#include "xenia/memory.h"

namespace xe {
namespace gpu {

bool TraceReader::Open(const std::string_view path) {
  Close();

  mmap_.reset();
#if XE_PLATFORM_ANDROID
  if (xe::filesystem::IsAndroidContentUri(path)) {
    mmap_ =
        MappedMemory::OpenForAndroidContentUri(path, MappedMemory::Mode::kRead);
  }
#endif  // XE_PLATFORM_ANDROID
  if (!mmap_) {
    mmap_ = MappedMemory::Open(xe::to_path(path), MappedMemory::Mode::kRead);
  }
  if (!mmap_) {
    return false;
  }

  trace_data_ = reinterpret_cast<const uint8_t*>(mmap_->data());
  trace_size_ = mmap_->size();

  // Verify version.
  auto header = reinterpret_cast<const TraceHeader*>(trace_data_);
  if (header->version != kTraceFormatVersion) {
    XELOGE("Trace format version mismatch, code has {}, file has {}",
           kTraceFormatVersion, header->version);
    if (header->version < kTraceFormatVersion) {
      XELOGE("You need to regenerate your trace for the latest version");
    }
    return false;
  }

  XELOGI("Mapped {}b trace from {}", trace_size_, xe::strip_pii(path));
  XELOGI("   Version: {}", header->version);
  auto commit_str = std::string(header->build_commit_sha,
                                xe::countof(header->build_commit_sha));
  XELOGI("    Commit: {}", commit_str);
  XELOGI("  Title ID: {}", header->title_id);

  ParseTrace();

  return true;
}

void TraceReader::Close() {
  mmap_.reset();
  trace_data_ = nullptr;
  trace_size_ = 0;
}

namespace {
// The size of the record at ptr, or 0 if its type is unknown or it doesn't fit
// in the available bytes. An indirect buffer end includes the packet end after
// it.
size_t GetTraceRecordSize(const uint8_t* ptr, size_t available) {
  if (available < sizeof(TraceCommandType)) {
    return 0;
  }
  auto type = static_cast<TraceCommandType>(xe::load<uint32_t>(ptr));
  size_t header_size;
  switch (type) {
    case TraceCommandType::kPrimaryBufferStart:
      header_size = sizeof(PrimaryBufferStartCommand);
      break;
    case TraceCommandType::kPrimaryBufferEnd:
      header_size = sizeof(PrimaryBufferEndCommand);
      break;
    case TraceCommandType::kIndirectBufferStart:
      header_size = sizeof(IndirectBufferStartCommand);
      break;
    case TraceCommandType::kIndirectBufferEnd:
      header_size = sizeof(IndirectBufferEndCommand) + sizeof(PacketEndCommand);
      break;
    case TraceCommandType::kPacketStart:
      header_size = sizeof(PacketStartCommand);
      break;
    case TraceCommandType::kPacketEnd:
      header_size = sizeof(PacketEndCommand);
      break;
    case TraceCommandType::kMemoryRead:
    case TraceCommandType::kMemoryWrite:
      header_size = sizeof(MemoryCommand);
      break;
    case TraceCommandType::kEdramSnapshot:
      header_size = sizeof(EdramSnapshotCommand);
      break;
    case TraceCommandType::kEvent:
      header_size = sizeof(EventCommand);
      break;
    case TraceCommandType::kRegisters:
      header_size = sizeof(RegistersCommand);
      break;
    case TraceCommandType::kGammaRamp:
      header_size = sizeof(GammaRampCommand);
      break;
    default:
      return 0;
  }
  if (available < header_size) {
    return 0;
  }
  size_t payload_size = 0;
  switch (type) {
    case TraceCommandType::kPrimaryBufferStart:
      payload_size =
          size_t(
              reinterpret_cast<const PrimaryBufferStartCommand*>(ptr)->count) *
          4;
      break;
    case TraceCommandType::kIndirectBufferStart:
      payload_size =
          size_t(
              reinterpret_cast<const IndirectBufferStartCommand*>(ptr)->count) *
          4;
      break;
    case TraceCommandType::kPacketStart:
      payload_size =
          size_t(reinterpret_cast<const PacketStartCommand*>(ptr)->count) * 4;
      break;
    case TraceCommandType::kMemoryRead:
    case TraceCommandType::kMemoryWrite:
      payload_size =
          reinterpret_cast<const MemoryCommand*>(ptr)->encoded_length;
      break;
    case TraceCommandType::kEdramSnapshot:
      payload_size =
          reinterpret_cast<const EdramSnapshotCommand*>(ptr)->encoded_length;
      break;
    case TraceCommandType::kRegisters:
      payload_size =
          reinterpret_cast<const RegistersCommand*>(ptr)->encoded_length;
      break;
    case TraceCommandType::kGammaRamp:
      payload_size =
          reinterpret_cast<const GammaRampCommand*>(ptr)->encoded_length;
      break;
    default:
      break;
  }
  if (available - header_size < payload_size) {
    return 0;
  }
  return header_size + payload_size;
}
}  // namespace

void TraceReader::ParseTrace() {
  // Skip file header.
  auto trace_ptr = trace_data_;
  trace_ptr += sizeof(TraceHeader);
  const uint8_t* trace_end = trace_data_ + trace_size_;

  Frame current_frame;
  current_frame.start_ptr = trace_ptr;
  const PacketStartCommand* packet_start = nullptr;
  const uint8_t* packet_start_ptr = nullptr;
  const uint8_t* last_ptr = trace_ptr;
  bool pending_break = false;
  auto current_command_buffer = new CommandBuffer();
  current_frame.command_tree =
      std::unique_ptr<CommandBuffer>(current_command_buffer);

  while (trace_ptr < trace_end) {
    size_t record_size =
        GetTraceRecordSize(trace_ptr, size_t(trace_end - trace_ptr));
    if (!record_size) {
      // A capture cut off mid-record, or a corrupt one. The last frame ends
      // before it so playback doesn't read past the file.
      XELOGW(
          "Trace record at offset {:#x} is partial or unknown, ignoring it "
          "and the rest of the trace",
          size_t(trace_ptr - trace_data_));
      break;
    }
    const uint8_t* record_ptr = trace_ptr;
    trace_ptr += record_size;
    ++current_frame.command_count;
    auto type = static_cast<TraceCommandType>(xe::load<uint32_t>(record_ptr));
    switch (type) {
      case TraceCommandType::kPrimaryBufferStart:
      case TraceCommandType::kPrimaryBufferEnd:
        break;
      case TraceCommandType::kIndirectBufferStart: {
        // Traverse down a level.
        auto sub_command_buffer = new CommandBuffer();
        sub_command_buffer->parent = current_command_buffer;
        current_command_buffer->commands.push_back(
            CommandBuffer::Command(sub_command_buffer));
        current_command_buffer = sub_command_buffer;
        break;
      }
      case TraceCommandType::kIndirectBufferEnd: {
        // IB packet is wrapped in a kPacketStart/kPacketEnd and the record
        // includes the end.
        auto end_cmd = reinterpret_cast<const PacketEndCommand*>(
            record_ptr + sizeof(IndirectBufferEndCommand));
        assert_true(end_cmd->type == TraceCommandType::kPacketEnd);

        // Go back up a level. If parent is null, this frame started in an
        // indirect buffer.
        if (current_command_buffer->parent) {
          current_command_buffer = current_command_buffer->parent;
        }
        break;
      }
      case TraceCommandType::kPacketStart: {
        packet_start_ptr = record_ptr;
        packet_start = reinterpret_cast<const PacketStartCommand*>(record_ptr);
        break;
      }
      case TraceCommandType::kPacketEnd: {
        if (!packet_start_ptr) {
          continue;
        }
        auto packet_category = PacketDisassembler::GetPacketCategory(
            packet_start_ptr + sizeof(*packet_start));
        switch (packet_category) {
          case PacketCategory::kDraw: {
            Frame::Command command;
            command.type = Frame::Command::Type::kDraw;
            command.head_ptr = packet_start_ptr;
            command.start_ptr = last_ptr;
            command.end_ptr = trace_ptr;
            current_frame.commands.push_back(std::move(command));
            last_ptr = trace_ptr;
            current_command_buffer->commands.push_back(CommandBuffer::Command(
                uint32_t(current_frame.commands.size() - 1)));
            break;
          }
          case PacketCategory::kSwap: {
            Frame::Command command;
            command.type = Frame::Command::Type::kSwap;
            command.head_ptr = packet_start_ptr;
            command.start_ptr = last_ptr;
            command.end_ptr = trace_ptr;
            current_frame.commands.push_back(std::move(command));
            last_ptr = trace_ptr;
            current_command_buffer->commands.push_back(CommandBuffer::Command(
                uint32_t(current_frame.commands.size() - 1)));
          } break;
          case PacketCategory::kGeneric: {
            // Ignored.
            break;
          }
        }
        if (pending_break) {
          current_frame.end_ptr = trace_ptr;
          frames_.push_back(std::move(current_frame));
          current_command_buffer = new CommandBuffer();
          current_frame.command_tree =
              std::unique_ptr<CommandBuffer>(current_command_buffer);
          current_frame.start_ptr = trace_ptr;
          current_frame.end_ptr = nullptr;
          current_frame.command_count = 0;
          pending_break = false;
        }
        break;
      }
      case TraceCommandType::kMemoryRead:
      case TraceCommandType::kMemoryWrite:
      case TraceCommandType::kEdramSnapshot:
      case TraceCommandType::kRegisters:
      case TraceCommandType::kGammaRamp:
        break;
      case TraceCommandType::kEvent: {
        auto cmd = reinterpret_cast<const EventCommand*>(record_ptr);
        switch (cmd->event_type) {
          case EventCommand::Type::kSwap: {
            pending_break = true;
            break;
          }
        }
        break;
      }
    }
  }
  if (pending_break || current_frame.command_count) {
    current_frame.end_ptr = trace_ptr;
    frames_.push_back(std::move(current_frame));
  }
}

size_t TraceReader::GetDecodedLength(MemoryEncodingFormat encoding_format,
                                     const void* src, size_t src_size) {
  switch (encoding_format) {
    case MemoryEncodingFormat::kNone:
      return src_size;
    case MemoryEncodingFormat::kSnappy: {
      size_t decoded_length;
      return snappy::GetUncompressedLength(reinterpret_cast<const char*>(src),
                                           src_size, &decoded_length)
                 ? decoded_length
                 : 0;
    }
    default:
      assert_unhandled_case(encoding_format);
      return 0;
  }
}

bool TraceReader::DecompressMemory(MemoryEncodingFormat encoding_format,
                                   const void* src, size_t src_size, void* dest,
                                   size_t dest_size) {
  switch (encoding_format) {
    case MemoryEncodingFormat::kNone:
      assert_true(src_size == dest_size);
      std::memcpy(dest, src, src_size);
      return true;
    case MemoryEncodingFormat::kSnappy:
      return snappy::RawUncompress(reinterpret_cast<const char*>(src), src_size,
                                   reinterpret_cast<char*>(dest));
    default:
      assert_unhandled_case(encoding_format);
      return false;
  }
}

}  // namespace gpu
}  // namespace xe
