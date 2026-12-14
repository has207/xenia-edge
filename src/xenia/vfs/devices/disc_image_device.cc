/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/vfs/devices/disc_image_device.h"

#include "xenia/base/literals.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/vfs/devices/disc_image_entry.h"
#include "xenia/vfs/gdfx_util.h"

namespace xe {
namespace vfs {

using namespace xe::literals;

DiscImageDevice::DiscImageDevice(const std::string_view mount_path,
                                 const std::filesystem::path& host_path)
    : Device(mount_path), name_("GDFX"), host_path_(host_path) {}

DiscImageDevice::~DiscImageDevice() = default;

bool DiscImageDevice::Initialize() {
  mmap_ = MappedMemory::Open(host_path_, MappedMemory::Mode::kRead);
  if (!mmap_) {
    XELOGE("Disc image could not be mapped");
    return false;
  } else {
    XELOGFS("DiscImageDevice::Initialize");
  }

  ParseState state = {0};
  state.ptr = mmap_->data();
  state.size = mmap_->size();
  auto result = Verify(&state);
  if (result != Error::kSuccess) {
    XELOGE("Failed to verify disc image header: {}",
           static_cast<int32_t>(result));
    return false;
  }

  result = ReadAllEntries(&state);
  if (result != Error::kSuccess) {
    XELOGE("Failed to read all GDFX entries: {}", static_cast<int32_t>(result));
    return false;
  }

  return true;
}

void DiscImageDevice::Dump(StringBuffer* string_buffer) {
  auto global_lock = global_critical_region_.Acquire();
  root_entry_->Dump(string_buffer, 0);
}

Entry* DiscImageDevice::ResolvePath(const std::string_view path) {
  // The filesystem will have stripped our prefix off already, so the path will
  // be in the form:
  // some\PATH.foo
  XELOGFS("DiscImageDevice::ResolvePath({})", path);
  return root_entry_->ResolvePath(path);
}

DiscImageDevice::Error DiscImageDevice::Verify(ParseState* state) {
  // Use shared GDFX utility to find the game partition.
  auto partition = GdfxFindPartition(state->ptr, state->size);
  if (!partition) {
    return Error::kErrorFileMismatch;
  }

  state->game_offset = partition->game_offset;
  state->root_sector = partition->root_sector;
  state->root_size = partition->root_size;
  state->creation_time = partition->creation_time;

  return Error::kSuccess;
}

bool DiscImageDevice::VerifyMagic(ParseState* state, size_t offset) {
  return GdfxVerifyMagic(state->ptr, state->size, offset);
}

DiscImageDevice::Error DiscImageDevice::ReadAllEntries(ParseState* state) {
  auto root_entry = new DiscImageEntry(this, nullptr, "", mmap_.get());
  root_entry->attributes_ = kFileAttributeDirectory;
  root_entry->create_timestamp_ = state->creation_time;
  root_entry->access_timestamp_ = state->creation_time;
  root_entry->write_timestamp_ = state->creation_time;
  root_entry_ = std::unique_ptr<Entry>(root_entry);

  if (!ReadDirectory(state, state->root_sector, state->root_size, root_entry)) {
    return Error::kErrorOutOfMemory;
  }

  return Error::kSuccess;
}

bool DiscImageDevice::ReadDirectory(ParseState* state, size_t sector,
                                    size_t length, DiscImageEntry* parent) {
  const size_t offset = state->game_offset + (sector * kGdfxSectorSize);
  if (offset + xe::round_up(length, kGdfxSectorSize) > state->size) {
    // Out of bounds read.
    return false;
  }
  for (size_t read = 0; read < length; read += kGdfxSectorSize) {
    if (!GdfxForEachSectorEntry(state->ptr + offset + read,
                                std::min(length - read, kGdfxSectorSize),
                                [&](const GdfxDirectoryEntry& gdfx_entry) {
                                  return ReadEntry(state, gdfx_entry, parent);
                                })) {
      return false;
    }
  }
  return true;
}

bool DiscImageDevice::ReadEntry(ParseState* state,
                                const GdfxDirectoryEntry& gdfx_entry,
                                DiscImageEntry* parent) {
  const size_t sector = gdfx_entry.sector;
  const size_t length = gdfx_entry.length;

  // Filename is stored as Windows-1252, convert it to UTF-8.
  auto name = xe::win1252_to_utf8(gdfx_entry.name);

  auto entry = DiscImageEntry::Create(this, parent, name, mmap_.get());
  entry->attributes_ = gdfx_entry.attributes | kFileAttributeReadOnly;
  entry->size_ = length;
  entry->allocation_size_ = xe::round_up(length, bytes_per_sector());

  // The volume's time, as on a console. Games check cached copies against it.
  entry->create_timestamp_ = state->creation_time;
  entry->access_timestamp_ = state->creation_time;
  entry->write_timestamp_ = state->creation_time;

  if (gdfx_entry.attributes & kFileAttributeDirectory) {
    // Folder.
    entry->data_offset_ = 0;
    entry->data_size_ = 0;
    // Not a leaf - read in children.
    if (length && !ReadDirectory(state, sector, length, entry.get())) {
      return false;
    }
  } else {
    // File.
    entry->data_offset_ = state->game_offset + (sector * kGdfxSectorSize);
    entry->data_size_ = length;
  }

  // Add to parent.
  parent->children_.emplace_back(std::move(entry));

  return true;
}

}  // namespace vfs
}  // namespace xe
