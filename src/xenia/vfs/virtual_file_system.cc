/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/vfs/virtual_file_system.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/vfs/devices/xcontent_container_device.h"

#include "devices/host_path_entry.h"
#include "xenia/base/literals.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/kernel/xfile.h"

namespace xe {
namespace vfs {

using namespace xe::literals;

VirtualFileSystem::VirtualFileSystem() {}

VirtualFileSystem::~VirtualFileSystem() {
  // Delete all devices.
  // This will explode if anyone is still using data from them.
  Clear();
}

void VirtualFileSystem::Clear() {
  // Newest first so a device reading through another's file goes before it.
  while (!devices_.empty()) {
    devices_.pop_back();
  }
  symlinks_.clear();
}

bool VirtualFileSystem::RegisterDevice(std::unique_ptr<Device> device) {
  auto global_lock = global_critical_region_.Acquire();
  devices_.emplace_back(std::move(device));
  return true;
}

bool VirtualFileSystem::UnregisterDevice(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  for (auto it = devices_.begin(); it != devices_.end(); ++it) {
    if ((*it)->mount_path() == path) {
      XELOGD("Unregistered device: {}", (*it)->mount_path());
      devices_.erase(it);
      return true;
    }
  }
  return false;
}

Device* VirtualFileSystem::GetDevice(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  for (auto it = devices_.begin(); it != devices_.end(); ++it) {
    if ((*it)->mount_path() == path) {
      return (*it).get();
    }
  }
  return nullptr;
}

bool VirtualFileSystem::RegisterSymbolicLink(const std::string_view path,
                                             const std::string_view target) {
  auto global_lock = global_critical_region_.Acquire();
  auto it = std::ranges::find_if(std::as_const(symlinks_), [&](const auto& s) {
    return xe::utf8::equal_case(path, s.first);
  });
  if (it != symlinks_.end()) {
    XELOGE("Trying to re-register already registered symbolic link: {} => {}",
           path, target);
    return false;
  }

  symlinks_.insert({std::string(path), std::string(target)});
  XELOGD("Registered symbolic link: {} => {}", path, target);

  return true;
}

bool VirtualFileSystem::UnregisterSymbolicLink(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  auto it = std::ranges::find_if(std::as_const(symlinks_), [&](const auto& s) {
    return xe::utf8::equal_case(path, s.first);
  });
  if (it == symlinks_.end()) {
    return false;
  }
  XELOGD("Unregistered symbolic link: {} => {}", it->first, it->second);

  symlinks_.erase(it);
  return true;
}

bool VirtualFileSystem::IsSymbolicLinkRegistered(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  auto it = std::ranges::find_if(std::as_const(symlinks_), [&](const auto& s) {
    return xe::utf8::equal_case(path, s.first);
  });

  return it != symlinks_.cend();
}

bool VirtualFileSystem::FindSymbolicLink(const std::string_view path,
                                         std::string& target) {
  auto global_lock = global_critical_region_.Acquire();
  auto it = std::ranges::find_if(std::as_const(symlinks_), [&](const auto& s) {
    return xe::utf8::starts_with_case(path, s.first);
  });
  if (it == symlinks_.cend()) {
    return false;
  }
  target = (*it).second;
  return true;
}

bool VirtualFileSystem::ResolveSymbolicLink(const std::string_view path,
                                            std::string& result) {
  result = path;
  bool was_resolved = false;
  while (true) {
    auto it =
        std::ranges::find_if(std::as_const(symlinks_), [&](const auto& s) {
          return xe::utf8::starts_with_case(result, s.first);
        });
    if (it == symlinks_.cend()) {
      break;
    }
    // Found symlink!
    auto target_path = (*it).second;
    auto relative_path = result.substr((*it).first.size());
    result = xe::utf8::fix_guest_path_separators(target_path + relative_path);
    was_resolved = true;
  }
  return was_resolved;
}

namespace {

// A mount path matches only on a whole path component. Without this a device
// mounted at ...\Content also swallows ...\Content_Eng.
bool MountPathMatches(const std::string_view path,
                      const std::string_view mount_path) {
  if (mount_path.empty()) {
    return false;
  }
  const char last = mount_path.back();
  // Links name a \Device\Content\N\ root without the trailing separator.
  if (last == '\\' && path.size() + 1 == mount_path.size()) {
    return xe::utf8::equal_case(path, mount_path.substr(0, path.size()));
  }
  if (!xe::utf8::starts_with_case(path, mount_path)) {
    return false;
  }
  // Mounts ending in a delimiter already sit on a component boundary.
  if (last == '\\' || last == ':') {
    return true;
  }
  return path.size() == mount_path.size() || path[mount_path.size()] == '\\';
}

}  // namespace

X_STATUS VirtualFileSystem::MissingPathStatus(const std::string_view path) {
  const auto base_path = xe::utf8::find_base_guest_path(path);
  return !base_path.empty() && !ResolvePath(base_path)
             ? X_STATUS_OBJECT_PATH_NOT_FOUND
             : X_STATUS_OBJECT_NAME_NOT_FOUND;
}

Entry* VirtualFileSystem::ResolvePath(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();

  // Resolve relative paths
  auto normalized_path(xe::utf8::canonicalize_guest_path(path));

  // Resolve symlinks.
  std::string resolved_path;
  if (ResolveSymbolicLink(normalized_path, resolved_path)) {
    normalized_path = resolved_path;
  }

  // Find the device with the longest matching mount path. Devices nest, e.g.
  // \Device\Harddisk0\Partition1\Content lives inside \Device\Harddisk0, so the
  // most specific mount must win regardless of registration order.
  Device* device = nullptr;
  for (const auto& d : devices_) {
    if (MountPathMatches(normalized_path, d->mount_path()) &&
        (!device || d->mount_path().size() > device->mount_path().size())) {
      device = d.get();
    }
  }
  if (!device) {
    // Supress logging the error for ShaderDumpxe:\CompareBackEnds as this is
    // not an actual problem nor something we care about.
    if (path != "ShaderDumpxe:\\CompareBackEnds") {
      XELOGE("ResolvePath({}) failed - device not found", path);
    }
    return nullptr;
  }

  auto relative_path = normalized_path.substr(
      std::min(normalized_path.size(), device->mount_path().size()));
  return device->ResolvePath(relative_path);
}

X_STATUS VirtualFileSystem::RenameEntry(Entry* entry,
                                        const std::string_view target_path,
                                        bool replace_existing) {
  // One lock, so the new folder can't go away before the entry moves into it.
  auto global_lock = global_critical_region_.Acquire();
  return entry->Rename(ResolvePath(xe::utf8::find_base_guest_path(target_path)),
                       xe::utf8::find_name_from_guest_path(target_path),
                       replace_existing);
}

Entry* VirtualFileSystem::ResolveMountRoot(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  auto normalized_path(xe::utf8::canonicalize_guest_path(path));
  std::string resolved_path;
  if (ResolveSymbolicLink(normalized_path, resolved_path)) {
    normalized_path = resolved_path;
  }
  for (const auto& d : devices_) {
    std::string_view mount_path = d->mount_path();
    if (!mount_path.empty() && mount_path.back() == '\\') {
      mount_path.remove_suffix(1);
    }
    if (xe::utf8::equal_case(normalized_path, mount_path)) {
      return d->ResolvePath("");
    }
  }
  return nullptr;
}

Entry* VirtualFileSystem::CreatePath(const std::string_view path,
                                     uint32_t attributes) {
  auto path_parts = xe::utf8::split_path(path);
  if (path_parts.empty()) {
    return nullptr;
  }

  // A device mount spans several path components, not just the first.
  Entry* parent_entry = nullptr;
  size_t next_part = path_parts.size();
  while (next_part > 0) {
    const auto& part = path_parts[next_part - 1];
    const size_t prefix_length =
        static_cast<size_t>(part.data() + part.size() - path.data());
    parent_entry = ResolvePath(path.substr(0, prefix_length));
    if (parent_entry) {
      break;
    }
    --next_part;
  }
  if (!parent_entry) {
    return nullptr;
  }

  for (size_t i = next_part; i < path_parts.size(); ++i) {
    const bool is_last = i == path_parts.size() - 1;
    auto child_entry = parent_entry->CreateEntry(
        path_parts[i], is_last ? attributes : kFileAttributeDirectory);
    if (!child_entry) {
      return nullptr;
    }
    parent_entry = child_entry;
  }
  return parent_entry;
}

bool VirtualFileSystem::DeletePath(const std::string_view path) {
  auto entry = ResolvePath(path);
  if (!entry) {
    return false;
  }
  auto parent = entry->parent();
  if (!parent) {
    // Can't delete root.
    return false;
  }
  return parent->Delete(entry);
}

X_STATUS VirtualFileSystem::OpenFile(Entry* root_entry,
                                     const std::string_view path,
                                     FileDisposition creation_disposition,
                                     uint32_t desired_access, bool is_directory,
                                     bool is_non_directory, File** out_file,
                                     FileAction* out_action) {
  // TODO(gibbed): should 'is_directory' remain as a bool or should it be
  // flipped to a generic FileAttributeFlags?

  // Cleanup access.
  if (desired_access & FileAccess::kGenericRead) {
    desired_access |= FileAccess::kFileReadData;
  }
  if (desired_access & FileAccess::kGenericWrite) {
    desired_access |= FileAccess::kFileWriteData;
  }
  if (desired_access & FileAccess::kGenericAll) {
    desired_access |= FileAccess::kFileReadData | FileAccess::kFileWriteData;
  }

  // Lookup host device/parent path.
  // If no device or parent, fail.
  Entry* parent_entry = nullptr;
  Entry* entry = nullptr;

  auto base_path = xe::utf8::find_base_guest_path(path);
  if (!base_path.empty()) {
    parent_entry = !root_entry ? ResolvePath(base_path)
                               : root_entry->ResolvePath(base_path);
    if (parent_entry) {
      auto file_name = xe::utf8::find_name_from_guest_path(path);
      entry = parent_entry->GetChild(file_name);
    }
    // A device mounted on a folder of a host device, or on a path whose parent
    // no device holds, is what the path names. A raw partition's stand-in in a
    // NullDevice stays what it is.
    if (!root_entry &&
        (!parent_entry || dynamic_cast<HostPathEntry*>(parent_entry))) {
      if (Entry* mount_root = ResolveMountRoot(path)) {
        // Replacing it would delete the whole device.
        if (creation_disposition == FileDisposition::kSuperscede ||
            creation_disposition == FileDisposition::kOverwrite ||
            creation_disposition == FileDisposition::kOverwriteIf) {
          *out_action = FileAction::kDoesNotExist;
          return X_STATUS_ACCESS_DENIED;
        }
        entry = mount_root;
      }
    }
    if (!parent_entry && !entry) {
      *out_action = FileAction::kDoesNotExist;
      return X_STATUS_OBJECT_PATH_NOT_FOUND;
    }
  } else if (path.empty() && root_entry) {
    // An empty relative path is the root entry itself. Replacing it would
    // delete what the root handle still refers to.
    if (creation_disposition == FileDisposition::kSuperscede ||
        creation_disposition == FileDisposition::kOverwrite ||
        creation_disposition == FileDisposition::kOverwriteIf) {
      *out_action = FileAction::kDoesNotExist;
      return X_STATUS_ACCESS_DENIED;
    }
    entry = root_entry;
  } else {
    entry = !root_entry ? ResolvePath(path) : root_entry->GetChild(path);
  }

  if (entry) {
    if (entry->attributes() & kFileAttributeDirectory && is_non_directory) {
      return X_STATUS_FILE_IS_A_DIRECTORY;
    }

    // If the entry does not exist on the host then remove the cached entry. A
    // device mounted there has its own folder.
    if (parent_entry && entry->device() == parent_entry->device()) {
      const xe::vfs::HostPathEntry* host_path =
          dynamic_cast<const xe::vfs::HostPathEntry*>(parent_entry);

      if (host_path) {
        auto const file_path = host_path->host_path() / entry->name();

        if (!std::filesystem::exists(file_path)) {
          // Remove cached entry
          entry->Delete();
          entry = nullptr;
        }
      }
    }
  }

  // Check if exists (if we need it to), or that it doesn't (if it shouldn't).
  switch (creation_disposition) {
    case FileDisposition::kOpen:
    case FileDisposition::kOverwrite:
      // Must exist.
      if (!entry) {
        *out_action = FileAction::kDoesNotExist;
        return X_STATUS_OBJECT_NAME_NOT_FOUND;
      }
      break;
    case FileDisposition::kCreate:
      // Must not exist.
      if (entry) {
        *out_action = FileAction::kExists;
        return X_STATUS_OBJECT_NAME_COLLISION;
      }
      break;
    default:
      // Either way, ok.
      break;
  }

  // Verify permissions.
  bool wants_write = desired_access & FileAccess::kFileWriteData ||
                     desired_access & FileAccess::kFileAppendData;
  if (wants_write && ((parent_entry && parent_entry->is_read_only()) ||
                      (entry && entry->is_read_only()))) {
    // Fail if read only device and wants write.
    // return X_STATUS_ACCESS_DENIED;
    // TODO(benvanik): figure out why games are opening read-only files with
    // write modes.
    XELOGW("Attempted to open read-only file/dir for write: {}", path);
    desired_access = FileAccess::kGenericRead | FileAccess::kFileReadData;
  }

  bool created = false;
  if (!entry) {
    // Remember that we are creating this new, instead of replacing.
    created = true;
    *out_action = FileAction::kCreated;
  } else {
    // May need to delete, if it exists.
    switch (creation_disposition) {
      case FileDisposition::kCreate:
        // Shouldn't be possible to hit this.
        assert_always();
        return X_STATUS_ACCESS_DENIED;
      case FileDisposition::kSuperscede:
        // Replace (by delete + recreate).
        if (!entry->Delete()) {
          return X_STATUS_ACCESS_DENIED;
        }
        entry = nullptr;
        *out_action = FileAction::kSuperseded;
        break;
      case FileDisposition::kOpen:
      case FileDisposition::kOpenIf:
        // Normal open.
        *out_action = FileAction::kOpened;
        break;
      case FileDisposition::kOverwrite:
      case FileDisposition::kOverwriteIf:
        // In place where the entry can, otherwise by delete + recreate.
        if (!entry->Overwrite()) {
          if (!entry->Delete()) {
            return X_STATUS_ACCESS_DENIED;
          }
          entry = nullptr;
        }
        *out_action = FileAction::kOverwritten;
        break;
    }
  }
  if (!entry) {
    // Create if needed (either new or as a replacement), under the parent
    // resolved above. CreatePath resolves from the top, which a name relative
    // to a root handle isn't.
    const uint32_t attributes =
        !is_directory ? kFileAttributeNormal : kFileAttributeDirectory;
    entry = parent_entry
                ? parent_entry->CreateEntry(
                      xe::utf8::find_name_from_guest_path(path), attributes)
                : CreatePath(path, attributes);
    if (!entry) {
      return X_STATUS_ACCESS_DENIED;
    }
  }

  // Open.
  auto result = entry->Open(desired_access, out_file);
  if (XFAILED(result)) {
    *out_action = FileAction::kDoesNotExist;
  }
  return result;
}

X_STATUS VirtualFileSystem::ExtractContentFile(
    Entry* entry, std::filesystem::path base_path,
    std::atomic<uint64_t>& progress) {
  // Allocate a buffer when needed.
  size_t buffer_size = 0;
  uint8_t* buffer = nullptr;

  XELOGI("Extracting file: {}", entry->path());

  auto dest_name =
      base_path / xe::to_path(utf8::fix_path_separators(entry->path()));

  if (entry->attributes() & kFileAttributeDirectory) {
    std::error_code error_code;
    std::filesystem::create_directories(dest_name, error_code);
    if (error_code) {
      return error_code.value();
    }
    return 0;
  }

  vfs::File* in_file = nullptr;
  X_STATUS result = entry->Open(FileAccess::kFileReadData, &in_file);
  if (result != X_STATUS_SUCCESS) {
    return result;
  }

  auto file = xe::filesystem::OpenFile(dest_name, "wb");
  if (!file) {
    in_file->Destroy();
    return 1;
  }
  constexpr size_t write_buffer_size = 4_MiB;

  if (entry->can_map()) {
    auto map = entry->OpenMapped(xe::MappedMemory::Mode::kRead);

    size_t remaining_size = map->size();
    size_t offset = 0;

    while (remaining_size > 0) {
      const auto bytes_to_read = std::min(write_buffer_size, remaining_size);
      fwrite(map->data() + offset, bytes_to_read, 1, file);
      offset += bytes_to_read;
      remaining_size -= bytes_to_read;
      progress += bytes_to_read;
    }
    map->Close();
  } else {
    size_t remaining_size = entry->size();
    size_t offset = 0;
    buffer = new uint8_t[write_buffer_size];

    while (remaining_size > 0) {
      size_t bytes_read = 0;
      // A package cut short reads back nothing past its end.
      if (XFAILED(
              in_file->ReadSync(std::span<uint8_t>(buffer, write_buffer_size),
                                offset, &bytes_read)) ||
          !bytes_read) {
        result = X_STATUS_END_OF_FILE;
        break;
      }
      fwrite(buffer, bytes_read, 1, file);
      offset += bytes_read;
      remaining_size -= bytes_read;
      progress += bytes_read;
    }
  }

  fclose(file);
  in_file->Destroy();

  if (buffer) {
    delete[] buffer;
  }
  return result;
}

X_STATUS VirtualFileSystem::ExtractContentFiles(
    Device* device, std::filesystem::path base_path,
    std::atomic<uint64_t>& progress, std::function<bool()> should_cancel) {
  // Run through all the files, breadth-first style.
  std::queue<vfs::Entry*> queue;
  auto root = device->ResolvePath("/");
  queue.push(root);

  while (!queue.empty()) {
    // Check for cancellation before processing each file
    if (should_cancel && should_cancel()) {
      return X_ERROR_CANCELLED;
    }

    auto entry = queue.front();
    queue.pop();
    for (auto& entry : entry->children()) {
      queue.push(entry.get());
    }

    if (const X_STATUS result = ExtractContentFile(entry, base_path, progress);
        result != X_STATUS_SUCCESS) {
      return result;
    }
  }
  return X_STATUS_SUCCESS;
}

void VirtualFileSystem::ExtractContentHeader(Device* device,
                                             std::filesystem::path base_path) {
  const XContentContainerDevice* xcontent_device =
      ((XContentContainerDevice*)device);

  if (!std::filesystem::exists(base_path.parent_path())) {
    if (!std::filesystem::create_directories(base_path.parent_path())) {
      return;
    }
  }
  auto header_filename = base_path.filename().concat(".header");
  auto header_path = base_path.parent_path() / header_filename;
  xe::filesystem::CreateEmptyFile(header_path);

  if (std::filesystem::exists(header_path)) {
    auto file = xe::filesystem::OpenFile(header_path, "wb");
    if (xcontent_device->content_type() ==
        static_cast<uint32_t>(XContentType::kAvatarItem)) {
      // The slot, colors and skeleton of the item are only in the metadata.
      fwrite(xcontent_device->GetContainerHeader(), 1,
             sizeof(XContentContainerHeader), file);
      fclose(file);
      return;
    }
    kernel::xam::XCONTENT_AGGREGATE_DATA data =
        xcontent_device->content_header();
    uint32_t license_mask = xcontent_device->license_mask();

    data.set_file_name(xe::path_to_utf8(base_path.filename()));
    fwrite(&data, 1, sizeof(kernel::xam::XCONTENT_AGGREGATE_DATA), file);
    fwrite(&license_mask, 1, sizeof(license_mask), file);
    fclose(file);
  }
  return;
}
}  // namespace vfs
}  // namespace xe
