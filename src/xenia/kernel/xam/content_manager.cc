/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/content_manager.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <span>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/xam/live_storage_downloads.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/xam_content_device.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xfile.h"
#include "xenia/kernel/xobject.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/host_path_entry.h"
#include "xenia/vfs/devices/xcontent_container_device.h"

DECLARE_int32(license_mask);

namespace xe {
namespace kernel {
namespace xam {

static const char* kGameContentHeaderDirName = "Headers";
static const char* kSpaFilename = "spa.bin";

static std::atomic<int> content_device_id_ = 0;

ContentPackage::ContentPackage(KernelState* kernel_state,
                               const std::string_view root_name,
                               const XCONTENT_AGGREGATE_DATA& data,
                               const std::filesystem::path& package_path,
                               const std::string_view root_path, bool read_only)
    : ContentPackage(kernel_state, root_name, data, root_path) {
  MountHostPath(package_path, read_only);
}

ContentPackage::ContentPackage(KernelState* kernel_state,
                               const std::string_view root_name,
                               const XCONTENT_AGGREGATE_DATA& data,
                               vfs::Entry* package_entry)
    : ContentPackage(kernel_state, root_name, data, std::string_view()) {
  // A host path also mounts an extracted package directory, writable only
  // where the entry is.
  if (auto host_entry = dynamic_cast<vfs::HostPathEntry*>(package_entry)) {
    MountHostPath(host_entry->host_path(), host_entry->is_read_only());
    return;
  }
  MountContainer(vfs::XContentContainerDevice::CreateContentDevice(
                     device_path_, package_entry),
                 package_entry->absolute_path());
}

ContentPackage::ContentPackage(KernelState* kernel_state,
                               const std::string_view root_name,
                               const XCONTENT_AGGREGATE_DATA& data,
                               const std::string_view root_path)
    : kernel_state_(kernel_state),
      root_name_(root_name),
      content_data_(data),
      license_(cvars::license_mask) {
  device_path_ = fmt::format("\\Device\\Content\\{0}\\", ++content_device_id_);
  root_target_ = xe::utf8::join_guest_paths(device_path_, root_path);
}

void ContentPackage::LinkRoot() {
  linked_ = kernel_state_->file_system()->RegisterSymbolicLink(root_name_ + ":",
                                                               root_target_);
}

void ContentPackage::MountHostPath(const std::filesystem::path& package_path,
                                   bool read_only) {
  package_path_ = package_path;
  std::error_code ec;
  if (std::filesystem::is_directory(package_path, ec)) {
    auto device = std::make_unique<vfs::HostPathDevice>(
        device_path_, package_path, read_only, false, "STFS");
    mounted_ = device->Initialize();
    kernel_state_->file_system()->RegisterDevice(std::move(device));
  } else {
    // A title can install content by copying the package file itself, so a
    // package is either an extracted directory or a container.
    MountContainer(vfs::XContentContainerDevice::CreateContentDevice(
                       device_path_, package_path),
                   xe::strip_pii(xe::path_to_utf8(package_path)));
  }
}

void ContentPackage::MountContainer(
    std::unique_ptr<vfs::XContentContainerDevice> device,
    const std::string_view name) {
  if (!device || !device->Initialize()) {
    XELOGE("{}: Cannot mount content container {}", __func__, name);
    return;
  }
  license_ = device->license_mask();
  mounted_ = true;
  kernel_state_->file_system()->RegisterDevice(std::move(device));
}

ContentPackage::~ContentPackage() {
  auto fs = kernel_state_->file_system();
  if (linked_) {
    fs->UnregisterSymbolicLink(root_name_ + ":");
  }
  fs->UnregisterDevice(device_path_);
}

void ContentPackage::LoadPackageLicenseMask(
    const std::filesystem::path header_path) {
  auto header = vfs::XContentContainerDevice::ReadContainerHeader(header_path);
  if (header && header->content_header.is_magic_valid()) {
    license_ = vfs::XContentContainerDevice::LicenseMaskFromHeader(*header);
    return;
  }

  if (!std::filesystem::exists(header_path)) {
    return;
  }

  auto file = xe::filesystem::OpenFile(header_path, "rb");
  auto file_size = std::filesystem::file_size(header_path);
  if (file_size < sizeof(XCONTENT_AGGREGATE_DATA) + sizeof(license_)) {
    fclose(file);
    return;
  }

  fseek(file, sizeof(XCONTENT_AGGREGATE_DATA), SEEK_SET);
  size_t result = fread(&license_, 1, sizeof(license_), file);
  fclose(file);
}

ContentManager::ContentManager(KernelState* kernel_state,
                               const std::filesystem::path& root_path)
    : kernel_state_(kernel_state), root_path_(root_path) {}

ContentManager::~ContentManager() = default;

std::filesystem::path ContentManager::ResolvePackageRoot(
    uint64_t xuid, uint32_t title_id, XContentType content_type) const {
  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }

  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id_str = fmt::format("{:08X}", title_id);
  auto content_type_str =
      fmt::format("{:08X}", static_cast<uint32_t>(content_type));

  // Package root path:
  // content_root/title_id/content_type/
  return root_path_ / xuid_str / title_id_str / content_type_str;
}

// The error a package's file name fails with in FATX, if any.
static X_RESULT CheckFileName(const std::string_view name) {
  // FATX refuses "." and ".." and these characters in any component.
  constexpr std::string_view kInvalidCharacters = "\"*+,/:;<=>?|";
  size_t component_start = 0;
  for (size_t i = 0; i <= name.size(); ++i) {
    if (i < name.size() && name[i] != '\\') {
      if (uint8_t(name[i]) < 0x20 ||
          kInvalidCharacters.find(name[i]) != std::string_view::npos) {
        return X_ERROR_INVALID_NAME;
      }
      continue;
    }
    const std::string_view component =
        name.substr(component_start, i - component_start);
    if (component == "." || component == "..") {
      return X_ERROR_INVALID_NAME;
    }
    component_start = i + 1;
  }
  // A package is a file in FATX so a name with a separator in it names none.
  // Only the first byte may be non-ASCII so a name with any other doesn't
  // either.
  if (name.empty() || name.find('\\') != std::string_view::npos ||
      std::any_of(name.begin(), name.end(),
                  [](const char c) { return uint8_t(c) >= 0x80; })) {
    return X_ERROR_PATH_NOT_FOUND;
  }
  return X_ERROR_SUCCESS;
}

bool ContentManager::IsValidPackageFileName(std::string_view name) {
  return name == xe::string_util::trim(std::string(name)) &&
         CheckFileName(name) == X_ERROR_SUCCESS;
}

// The name a package is stored under and the XUID it's stored for.
static X_RESULT ResolveStoredPackageName(const uint64_t xuid,
                                         const XCONTENT_AGGREGATE_DATA& data,
                                         std::string& file_name,
                                         uint64_t& stored_xuid) {
  file_name = data.file_name();
  const bool shared =
      !file_name.empty() && (uint8_t(file_name[0]) & kSharedContentFileNameBit);
  if (shared) {
    file_name[0] = char(uint8_t(file_name[0]) & ~kSharedContentFileNameBit);
  }
  file_name = xe::string_util::trim(file_name);
  if (const X_RESULT result = CheckFileName(file_name)) {
    return result;
  }

  stored_xuid = (data.xuid != -1 && data.xuid != 0) ? data.xuid.get() : xuid;
  // All DLCs are stored in common directory, so we need to override xuid for
  // them and probably some other types.
  if (shared || data.content_type == XContentType::kMarketplaceContent) {
    stored_xuid = 0;
  }
  return X_ERROR_SUCCESS;
}

static bool IsDiscContent(const XCONTENT_AGGREGATE_DATA& data) {
  return data.device_id == static_cast<uint32_t>(DummyDeviceId::ODD);
}

// The game library stands in for the dashboard's game packages with a record
// per release, named after it.
static constexpr std::string_view kLibraryFileNamePrefix = "XLIB";

std::string ContentManager::LibraryContentFileName(uint32_t title_id,
                                                   uint32_t version) {
  return fmt::format("{}{:08X}{:08X}", kLibraryFileNamePrefix, title_id,
                     version);
}

static std::optional<Emulator::LibraryTitle> FindLibraryTitle(
    Emulator* emulator, const XCONTENT_AGGREGATE_DATA& data) {
  const std::string file_name = data.file_name();
  if (data.device_id != static_cast<uint32_t>(DummyDeviceId::HDD) ||
      file_name.size() != kLibraryFileNamePrefix.size() + 16 ||
      !file_name.starts_with(kLibraryFileNamePrefix)) {
    return std::nullopt;
  }
  auto parse_hex = [&](size_t offset) -> std::optional<uint32_t> {
    uint32_t value = 0;
    const char* begin = file_name.data() + offset;
    const auto [end, error] = std::from_chars(begin, begin + 8, value, 16);
    if (error != std::errc() || end != begin + 8) {
      return std::nullopt;
    }
    return value;
  };
  const auto title_id = parse_hex(kLibraryFileNamePrefix.size());
  const auto version = parse_hex(kLibraryFileNamePrefix.size() + 8);
  if (!title_id || !version) {
    return std::nullopt;
  }
  // An indie game launched from outside the XNA title launcher's content.
  if (const auto& game = emulator->indie_package();
      game && game->title_id == *title_id && *version == 0) {
    return Emulator::LibraryTitle{game->title_id,
                                  0,
                                  game->name,
                                  game->package_path,
                                  {},
                                  {},
                                  XContentType::kMarketplaceContent};
  }
  const auto titles = emulator->LibraryTitles();
  if (!titles) {
    return std::nullopt;
  }
  for (const auto& title : *titles) {
    if (title.title_id == *title_id && title.version == *version) {
      return title;
    }
  }
  return std::nullopt;
}

X_RESULT ContentManager::ResolvePackagePath(const uint64_t xuid,
                                            const XCONTENT_AGGREGATE_DATA& data,
                                            std::filesystem::path& path) {
  std::string file_name;
  uint64_t used_xuid = 0;
  if (const X_RESULT result =
          ResolveStoredPackageName(xuid, data, file_name, used_xuid)) {
    return result;
  }
  // The host has to keep the name as it is, which Windows doesn't for one
  // ending in a dot.
  const std::filesystem::path folder_name = xe::to_path(file_name);
  std::error_code ec;
  if (std::filesystem::absolute(root_path_ / folder_name, ec) !=
      std::filesystem::absolute(root_path_, ec) / folder_name) {
    return X_ERROR_INVALID_NAME;
  }

  // Content path:
  // content_root/title_id/content_type/data_file_name/
  auto get_package_path = [&](const uint32_t title_id) {
    auto package_root =
        ResolvePackageRoot(used_xuid, title_id, data.content_type);
    std::filesystem::path package_path = package_root / folder_name;

    // FATX is case-insensitive so on a case-sensitive host filesystem (Linux)
    // fall back to a package directory that differs only in case.
    if (!std::filesystem::exists(package_path)) {
      auto existing =
          xe::filesystem::FindChildIgnoringCase(package_root, file_name);
      if (!existing.empty()) {
        package_path = existing;
      }
    }

    return package_path;
  };

  if (data.content_type == XContentType::kPublisher) {
    const std::unordered_set<uint32_t> title_ids =
        FindPublisherTitleIds(xuid, data.title_id);

    for (const auto& title_id : title_ids) {
      auto package_path = get_package_path(title_id);

      if (!std::filesystem::exists(package_path)) {
        continue;
      }
      path = package_path;
      return X_ERROR_SUCCESS;
    }
  }

  // Default handling for current title
  path = get_package_path(data.title_id);
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::CheckPackageName(const uint64_t xuid,
                                          const XCONTENT_AGGREGATE_DATA& data) {
  std::filesystem::path path;
  return ResolvePackagePath(xuid, data, path);
}

X_RESULT ContentManager::ResolvePackageRelativePath(
    const uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
    std::string& relative_path) {
  std::filesystem::path path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, path)) {
    return result;
  }
  relative_path = xe::path_to_utf8(path.lexically_relative(root_path_));
  std::replace(relative_path.begin(), relative_path.end(), '/', '\\');
  return X_ERROR_SUCCESS;
}

static std::filesystem::path PackageHeaderPath(
    const std::filesystem::path& package_path) {
  // Header path:
  // content_root/xuid/title_id/Headers/content_type/package_name.header
  const auto content_type_path = package_path.parent_path();
  return content_type_path.parent_path() / kGameContentHeaderDirName /
         content_type_path.filename() /
         package_path.filename().concat(".header");
}

std::unordered_set<uint32_t> ContentManager::FindPublisherTitleIds(
    const uint64_t xuid, uint32_t base_title_id) const {
  if (base_title_id == kCurrentlyRunningTitleId) {
    base_title_id = kernel_state_->title_id();
  }
  std::unordered_set<uint32_t> title_ids = {};

  std::string publisher_id_regex =
      fmt::format("^{:04X}.*", static_cast<uint16_t>(base_title_id >> 16));
  // Get all publisher entries
  auto publisher_entries = xe::filesystem::FilterByName(
      xe::filesystem::ListDirectories(root_path_ /
                                      fmt::format("{:016X}", xuid)),
      std::regex(publisher_id_regex));

  for (const auto& entry : publisher_entries) {
    std::filesystem::path path_to_publisher_dir =
        entry.path / entry.name /
        fmt::format("{:08X}", static_cast<uint32_t>(XContentType::kPublisher));

    if (!std::filesystem::exists(path_to_publisher_dir)) {
      continue;
    }

    title_ids.insert(xe::string_util::from_string<uint32_t>(
        xe::path_to_utf8(entry.name), true));
  }

  // Always remove current title. It will be handled differently
  if (title_ids.count(base_title_id)) {
    title_ids.erase(base_title_id);
  }
  return title_ids;
}

// The name in a package's header, or |file_name| if that's empty.
static std::u16string PackageDisplayName(
    const vfs::XContentContainerHeader& header,
    const std::u16string& file_name) {
  auto name = vfs::XContentContainerDevice::ContentDataFromHeader(header)
                  .display_name();
  return name.empty() ? file_name : name;
}

std::vector<XCONTENT_AGGREGATE_DATA> ContentManager::ListContent(
    const uint32_t device_id, const uint64_t xuid, const uint32_t title_id,
    const XContentType content_type) const {
  std::vector<XCONTENT_AGGREGATE_DATA> result;

  std::unordered_set<uint32_t> title_ids = {title_id};

  if (content_type == XContentType::kPublisher) {
    title_ids = FindPublisherTitleIds(xuid, title_id);
  }

  for (const uint32_t& title_id : title_ids) {
    // Search path:
    // content_root/xuid/title_id/type_name/*
    auto package_root = ResolvePackageRoot(xuid, title_id, content_type);
    auto file_infos = xe::filesystem::ListFiles(package_root);

    for (const auto& file_info : file_infos) {
      // An SVOD package (Games on Demand) keeps its data in a folder named
      // after the package file with .data added, which is part of it.
      if (file_info.type == xe::filesystem::FileInfo::Type::kDirectory &&
          file_info.name.extension() == ".data" &&
          std::filesystem::is_regular_file(file_info.path /
                                           file_info.name.stem())) {
        continue;
      }
      XCONTENT_AGGREGATE_DATA content_data;
      if (XSUCCEEDED(ReadContentHeaderFile(file_info.path / file_info.name,
                                           xuid, title_id, content_type,
                                           content_data))) {
        result.emplace_back(std::move(content_data));
        continue;
      }

      std::u16string display_name = xe::path_to_utf16(file_info.name);
      if (file_info.type != xe::filesystem::FileInfo::Type::kDirectory) {
        // A title can install content by copying the package file itself, so
        // take the name a container carries instead of the extracted layout's
        // directory name.
        auto header = vfs::XContentContainerDevice::ReadContainerHeader(
            file_info.path / file_info.name);
        if (!header || !header->content_header.is_magic_valid()) {
          continue;
        }
        display_name = PackageDisplayName(*header, display_name);
      }

      content_data.device_id = device_id;
      content_data.content_type = content_type;
      content_data.set_display_name(display_name);
      content_data.set_file_name(xe::path_to_utf8(file_info.name));
      content_data.title_id = title_id;
      content_data.xuid = xuid;
      result.emplace_back(std::move(content_data));
    }
  }
  return result;
}

std::vector<uint32_t> ContentManager::ListHexFolders(
    const uint32_t device_id, const uint64_t xuid,
    const std::optional<uint32_t> title_id) const {
  std::vector<std::string> names;
  if (device_id == static_cast<uint32_t>(DummyDeviceId::ODD)) {
    std::string path = fmt::format("{}\\content\\{:016X}",
                                   kernel_state_->title_mount_path_, xuid);
    if (title_id) {
      path += fmt::format("\\{:08X}", *title_id);
    }
    if (const vfs::Entry* entry =
            kernel_state_->file_system()->ResolvePath(path)) {
      for (const auto& child : entry->children()) {
        if (child->attributes() & vfs::kFileAttributeDirectory) {
          names.push_back(child->name());
        }
      }
    }
  } else {
    std::filesystem::path path = root_path_ / fmt::format("{:016X}", xuid);
    if (title_id) {
      path /= fmt::format("{:08X}", *title_id);
    }
    for (const auto& file_info : xe::filesystem::ListFiles(path)) {
      if (file_info.type == xe::filesystem::FileInfo::Type::kDirectory) {
        names.push_back(xe::path_to_utf8(file_info.name));
      }
    }
  }
  std::vector<uint32_t> result;
  for (const std::string& name : names) {
    if (name.size() == 8 && std::ranges::all_of(name, [](char c) {
          return std::isxdigit(static_cast<unsigned char>(c));
        })) {
      result.push_back(xe::string_util::from_string<uint32_t>(name, true));
    }
  }
  return result;
}

std::vector<uint64_t> ContentManager::ListContentXuids() const {
  std::vector<uint64_t> result;
  for (const auto& file_info : xe::filesystem::ListFiles(root_path_)) {
    const std::string name = xe::path_to_utf8(file_info.name);
    if (file_info.type == xe::filesystem::FileInfo::Type::kDirectory &&
        name.size() == 16 && std::ranges::all_of(name, [](char c) {
          return std::isxdigit(static_cast<unsigned char>(c));
        })) {
      result.push_back(xe::string_util::from_string<uint64_t>(name, true));
    }
  }
  return result;
}

std::vector<uint32_t> ContentManager::ListContentTitleIds(
    const uint32_t device_id, const uint64_t xuid) const {
  return ListHexFolders(device_id, xuid, std::nullopt);
}

std::vector<XContentType> ContentManager::ListContentTypes(
    const uint32_t device_id, const uint64_t xuid,
    const uint32_t title_id) const {
  std::vector<XContentType> result;
  for (const uint32_t type : ListHexFolders(device_id, xuid, title_id)) {
    result.push_back(static_cast<XContentType>(type));
  }
  return result;
}

std::vector<XCONTENT_AGGREGATE_DATA> ContentManager::ListContentODD(
    const uint32_t device_id, const uint64_t xuid, const uint32_t title_id,
    const XContentType content_type) const {
  std::vector<XCONTENT_AGGREGATE_DATA> result;

  auto entry = kernel_state_->file_system()->ResolvePath(
      ResolveDiscPackageRoot(xuid, title_id, content_type));

  if (!entry) {
    return {};
  }

  for (const auto& child : entry->children()) {
    XCONTENT_AGGREGATE_DATA content_data;

    std::u16string display_name = xe::to_utf16(child->name());
    const auto header =
        vfs::XContentContainerDevice::ReadContainerHeader(child.get());
    if (header && header->content_header.is_magic_valid()) {
      display_name = PackageDisplayName(*header, display_name);
    }

    content_data.device_id = device_id;
    content_data.content_type = content_type;
    content_data.set_display_name(display_name);
    content_data.set_file_name(xe::path_to_utf8(child->name()));
    content_data.title_id = title_id;
    content_data.xuid = xuid;
    result.emplace_back(std::move(content_data));
  }

  return result;
}

std::string ContentManager::ResolveDiscPackageRoot(
    const uint64_t xuid, uint32_t title_id,
    const XContentType content_type) const {
  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }
  return fmt::format("{}\\content\\{:016X}\\{:08X}\\{:08X}",
                     kernel_state_->title_mount_path_, xuid, title_id,
                     static_cast<uint32_t>(content_type));
}

vfs::Entry* ContentManager::ResolveDiscPackage(
    const XCONTENT_AGGREGATE_DATA& data) const {
  std::string file_name;
  uint64_t used_xuid = 0;
  if (ResolveStoredPackageName(0, data, file_name, used_xuid)) {
    return nullptr;
  }
  // A disc holds no user's content, only XUID 0's.
  return kernel_state_->file_system()->ResolvePath(xe::utf8::join_guest_paths(
      ResolveDiscPackageRoot(0, data.title_id, data.content_type), file_name));
}

std::unique_ptr<ContentPackage> ContentManager::ResolvePackage(
    const std::string_view root_name, const uint64_t xuid,
    const XCONTENT_AGGREGATE_DATA& data, const uint32_t disc_number) {
  std::filesystem::path package_path;
  bool library = false;
  std::error_code ec;
  if (ResolveReadPath(xuid, data, package_path, &library) ||
      !std::filesystem::exists(package_path, ec)) {
    return nullptr;
  }
  // A release played from a disc image or a bare executable has no package.
  if (library && !std::filesystem::is_directory(package_path, ec) &&
      !vfs::XContentContainerDevice::IsContainerFile(package_path)) {
    return nullptr;
  }

  // A multi-disc title's update ships as one package holding a discNNN
  // directory per disc; mount the one this disc needs.
  const std::string root_path =
      disc_number != -1 ? fmt::format("disc{:03}", disc_number) : "";

  auto package = std::make_unique<ContentPackage>(
      kernel_state_, root_name, data, package_path, root_path, library);
  if (!package->is_mounted()) {
    return nullptr;
  }
  return package;
}

bool ContentManager::ContentExists(const uint64_t xuid,
                                   const XCONTENT_AGGREGATE_DATA& data) {
  if (IsDiscContent(data)) {
    return ResolveDiscPackage(data) != nullptr;
  }
  std::filesystem::path path;
  std::error_code ec;
  return !ResolveReadPath(xuid, data, path) &&
         std::filesystem::exists(path, ec);
}

X_RESULT ContentManager::WriteContentHeaderFile(const uint64_t xuid,
                                                XCONTENT_AGGREGATE_DATA data) {
  if (data.title_id == -1) {
    data.title_id = kernel_state_->title_id();
  }
  if (data.xuid == -1) {
    data.xuid = xuid;
  }

  std::filesystem::path package_path;
  if (ResolvePackagePath(xuid, data, package_path)) {
    return X_STATUS_NO_SUCH_FILE;
  }
  // The header names the package as it's stored.
  data.file_name_raw[0] =
      char(uint8_t(data.file_name_raw[0]) & ~kSharedContentFileNameBit);
  auto header_path = PackageHeaderPath(package_path);
  auto parent_path = header_path.parent_path();

  if (!std::filesystem::exists(parent_path)) {
    if (!std::filesystem::create_directories(parent_path)) {
      return X_STATUS_ACCESS_DENIED;
    }
  }

  xe::filesystem::CreateEmptyFile(header_path);

  if (std::filesystem::exists(header_path)) {
    auto file = xe::filesystem::OpenFile(header_path, "wb");
    fwrite(&data, 1, sizeof(XCONTENT_AGGREGATE_DATA), file);
    fclose(file);
    return X_STATUS_SUCCESS;
  }
  return X_STATUS_NO_SUCH_FILE;
}

X_RESULT ContentManager::ReadContentHeaderFile(
    const std::filesystem::path& package_path, const uint64_t xuid,
    const uint32_t title_id, XContentType content_type,
    XCONTENT_AGGREGATE_DATA& data) const {
  auto header_file_path = PackageHeaderPath(package_path);
  constexpr uint32_t header_size = sizeof(XCONTENT_AGGREGATE_DATA);

  if (std::filesystem::exists(header_file_path)) {
    auto file = xe::filesystem::OpenFile(header_file_path, "rb");
    if (!file) {
      return X_STATUS_NO_SUCH_FILE;
    }

    // Upstream canary rewrites the header file as the whole container header,
    // followed by the file name the save was created with.
    auto header = vfs::XContentContainerDevice::ReadContainerHeader(file);
    if (header && header->content_header.is_magic_valid()) {
      char saved_name[sizeof(XCONTENT_DATA::file_name_raw)] = {};
      fread(saved_name, 1, sizeof(saved_name), file);
      fclose(file);
      data = vfs::XContentContainerDevice::ContentDataFromHeader(*header);
      // Identify the package by its location, as listing without a header does.
      data.content_type = content_type;
      data.title_id = title_id;
      data.xuid = xuid;
      const std::string file_name = xe::path_to_utf8(package_path.filename());
      // Only a save has its name there, an extracted package has other data.
      data.set_file_name(
          content_type == XContentType::kSavedGame && saved_name[0]
              ? std::string_view(saved_name,
                                 strnlen(saved_name, sizeof(saved_name)))
              : std::string_view(file_name));
      return X_STATUS_SUCCESS;
    }
    fseek(file, 0, SEEK_SET);

    std::array<uint8_t, header_size> buffer;

    auto file_size = std::filesystem::file_size(header_file_path);
    if (file_size < header_size) {
      fclose(file);
      return X_STATUS_END_OF_FILE;
    }

    size_t result = fread(buffer.data(), 1, header_size, file);
    if (result != header_size) {
      fclose(file);
      return X_STATUS_END_OF_FILE;
    }

    fclose(file);
    std::memcpy(&data, buffer.data(), buffer.size());
    return X_STATUS_SUCCESS;
  }
  return X_STATUS_NO_SUCH_FILE;
}

X_RESULT ContentManager::CreatePackage(const uint64_t xuid,
                                       const XCONTENT_AGGREGATE_DATA& data) {
  auto global_lock = global_critical_region_.Acquire();

  // A game library release is never written to.
  if (FindLibraryTitle(kernel_state_->emulator(), data)) {
    return X_ERROR_ACCESS_DENIED;
  }

  std::filesystem::path package_path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  if (std::filesystem::exists(package_path)) {
    // Exists, must not!
    return X_ERROR_ALREADY_EXISTS;
  }

  if (!std::filesystem::create_directories(package_path)) {
    return X_ERROR_ACCESS_DENIED;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::StorePackage(const uint64_t xuid,
                                      const XCONTENT_AGGREGATE_DATA& data,
                                      std::span<const uint8_t> package) {
  auto global_lock = global_critical_region_.Acquire();

  std::filesystem::path package_path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  std::error_code ec;
  if (std::filesystem::exists(package_path, ec)) {
    return X_ERROR_ALREADY_EXISTS;
  }

  return SaveStoredFile(package_path, package) ? X_ERROR_SUCCESS
                                               : X_ERROR_ACCESS_DENIED;
}

std::vector<uint8_t> ContentManager::ReadPackageFile(
    const uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
    const std::string_view name) {
  auto global_lock = global_critical_region_.Acquire();

  std::filesystem::path package_path;
  std::error_code ec;
  if (ResolvePackagePath(xuid, data, package_path) ||
      !std::filesystem::exists(package_path, ec)) {
    return {};
  }
  if (std::filesystem::is_directory(package_path, ec)) {
    const std::filesystem::path path =
        xe::filesystem::FindChildIgnoringCase(package_path, name);
    return path.empty() ? std::vector<uint8_t>()
                        : xe::filesystem::ReadAllBytes(path);
  }
  const auto device =
      vfs::XContentContainerDevice::CreateContentDevice("", package_path);
  return device && device->Initialize() ? device->ReadFile(name)
                                        : std::vector<uint8_t>();
}

X_RESULT ContentManager::CreateContent(const std::string_view root_name,
                                       const uint64_t xuid,
                                       const XCONTENT_AGGREGATE_DATA& data) {
  auto global_lock = global_critical_region_.Acquire();

  if (IsRootTaken(root_name)) {
    // Already content open with this root name.
    return X_ERROR_ALREADY_EXISTS;
  }

  if (const X_RESULT result = CreatePackage(xuid, data)) {
    return result;
  }

  auto package = ResolvePackage(root_name, xuid, data);
  if (!package) {
    return X_ERROR_ACCESS_DENIED;
  }
  package->LinkRoot();

  open_packages_.insert(
      {string_key_insensitive::create(root_name), package.release()});

  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::OpenContent(const std::string_view root_name,
                                     const uint64_t xuid,
                                     const XCONTENT_AGGREGATE_DATA& data,
                                     uint32_t& content_license,
                                     const uint32_t disc_number) {
  auto global_lock = global_critical_region_.Acquire();

  if (IsRootTaken(root_name)) {
    // Already content open with this root name.
    return X_ERROR_ALREADY_EXISTS;
  }

  std::unique_ptr<ContentPackage> package;
  if (IsDiscContent(data)) {
    // Kept under the lock, which holds off closing the device it's read from.
    vfs::Entry* package_entry = ResolveDiscPackage(data);
    if (!package_entry) {
      return X_ERROR_FILE_NOT_FOUND;
    }
    package = std::make_unique<ContentPackage>(kernel_state_, root_name, data,
                                               package_entry);
    if (!package->is_mounted()) {
      return X_ERROR_FILE_NOT_FOUND;
    }
  } else {
    std::filesystem::path package_path;
    bool library = false;
    if (const X_RESULT result =
            ResolveReadPath(xuid, data, package_path, &library)) {
      return result;
    }
    // The package can be on slow storage, so it's mounted on an I/O worker
    // without the lock, the root and package claimed meanwhile.
    opening_.emplace(string_key_insensitive::create(root_name), package_path);
    global_lock.unlock();
    X_RESULT result = X_ERROR_SUCCESS;
    kernel_state_->RunBlockingIo(
        [&]() {
          std::error_code ec;
          if (!std::filesystem::exists(package_path, ec)) {
            // Does not exist, must be created.
            result = X_ERROR_FILE_NOT_FOUND;
            return;
          }

          // Open package.
          package = ResolvePackage(root_name, xuid, data, disc_number);
          if (!package) {
            result = X_ERROR_FILE_NOT_FOUND;
            return;
          }

          // A game library release mounted from its own header has its
          // license, and an extracted package has it in its header file.
          if (!library || std::filesystem::is_directory(package_path, ec)) {
            package->LoadPackageLicenseMask(PackageHeaderPath(package_path));
          }
        },
        GuestScheduler::BlockingCallClass::kConcurrent);
    global_lock.lock();
    opening_.erase(string_key_insensitive(root_name));
    if (result) {
      return result;
    }
  }
  package->LinkRoot();

  content_license = package->GetPackageLicense();
  if (static_cast<uint32_t>(cvars::license_mask) > 0) {
    content_license |= cvars::license_mask;
  }

  // Check for SPA file in package. Check it only for DLCs
  if (data.content_type == XContentType::kMarketplaceContent) {
    std::string spa_path = fmt::format("{}:\\{}", root_name, kSpaFilename);
    auto spa_update = kernel_state_->file_system()->ResolvePath(spa_path);
    if (spa_update) {
      UpdateSpaData(spa_update);
    }
  }

  open_packages_.insert(
      {string_key_insensitive::create(root_name), package.release()});

  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::OpenContentFile(const std::string_view root_name,
                                         vfs::Entry* package_entry) {
  auto global_lock = global_critical_region_.Acquire();

  if (IsRootTaken(root_name)) {
    return X_ERROR_ALREADY_EXISTS;
  }

  auto package = std::make_unique<ContentPackage>(
      kernel_state_, root_name, XCONTENT_AGGREGATE_DATA(), package_entry);
  if (!package->is_mounted()) {
    return X_ERROR_FILE_CORRUPT;
  }
  package->LinkRoot();

  open_packages_.insert(
      {string_key_insensitive::create(root_name), package.release()});
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::CloseContent(const std::string_view root_name) {
  auto global_lock = global_critical_region_.Acquire();

  // 415607D6 - Uses XamContentCreate with name "save", but XamContentClose with
  // "SAVE".
  auto it = open_packages_.find(string_key_insensitive(root_name));
  if (it == open_packages_.end()) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  ClosePackage(it->second);
  return X_ERROR_SUCCESS;
}

void ContentManager::ClosePackage(ContentPackage* package) {
  // Packages mounted from files in this package read through this package's
  // device.
  ClosePackagesMountedFrom(
      kernel_state_->file_system()->GetDevice(package->device_path()));
  CloseOpenedFilesFromContent(*package);
  std::erase_if(open_packages_,
                [package](const auto& open) { return open.second == package; });
  delete package;
}

void ContentManager::ClosePackagesMountedFrom(const vfs::Device* device) {
  auto global_lock = global_critical_region_.Acquire();
  if (!device) {
    return;
  }
  std::vector<std::pair<std::string, ContentPackage*>> mounted;
  for (const auto& open : open_packages_) {
    auto container = dynamic_cast<const vfs::XContentContainerDevice*>(
        kernel_state_->file_system()->GetDevice(open.second->device_path()));
    const vfs::Entry* source = container ? container->package_entry() : nullptr;
    if (source && source->device() == device) {
      mounted.emplace_back(std::string(open.first.view()), open.second);
    }
  }
  for (const auto& [root_name, package] : mounted) {
    XELOGW("Closing {}: the device it was mounted from is going away",
           root_name);
    ClosePackage(package);
  }
}

X_RESULT ContentManager::GetContentThumbnail(
    const uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
    std::vector<uint8_t>* buffer) {
  auto global_lock = global_critical_region_.Acquire();

  std::filesystem::path package_path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  auto thumb_path = package_path / vfs::kPackageThumbnailFileName;
  if (std::filesystem::exists(thumb_path)) {
    auto file = xe::filesystem::OpenFile(thumb_path, "rb");
    size_t file_len = std::filesystem::file_size(thumb_path);
    buffer->resize(file_len);
    fread(const_cast<uint8_t*>(buffer->data()), 1, buffer->size(), file);
    fclose(file);
    return X_ERROR_SUCCESS;
  }

  // A package can be gone with its header still there.
  if (!std::filesystem::exists(package_path)) {
    return X_ERROR_PATH_NOT_FOUND;
  }

  // Upstream canary moves the thumbnail into the header file.
  auto header = vfs::XContentContainerDevice::ReadContainerHeader(
      PackageHeaderPath(package_path));
  if (!header || !header->content_header.is_magic_valid()) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  const auto& metadata = header->content_metadata;
  const uint32_t max_thumbnail_size =
      metadata.metadata_version >= 2 ? vfs::XContentMetadata::kThumbLengthV2
                                     : vfs::XContentMetadata::kThumbLengthV1;
  if (metadata.thumbnail_size == 0 ||
      metadata.thumbnail_size > max_thumbnail_size) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  buffer->assign(metadata.thumbnail,
                 metadata.thumbnail + metadata.thumbnail_size);
  return X_ERROR_SUCCESS;
}

// A disc image or bare executable has no type of its own and counts as a
// title.
static XContentType LibraryContentType(const Emulator::LibraryTitle& title) {
  return title.content_type == XContentType::kInvalid
             ? XContentType::kXbox360Title
             : title.content_type;
}

std::vector<XCONTENT_AGGREGATE_DATA> ContentManager::ListLibraryContent()
    const {
  std::vector<XCONTENT_AGGREGATE_DATA> content;
  const auto titles = kernel_state_->emulator()->LibraryTitles();
  if (!titles) {
    return content;
  }
  const auto indie_games_path = IndieGamesPath();
  for (const auto& title : *titles) {
    // A release without a name, like a loose executable, isn't listed.
    if (title.name.empty()) {
      continue;
    }
    XCONTENT_AGGREGATE_DATA data{};
    data.device_id = static_cast<uint32_t>(DummyDeviceId::HDD);
    data.content_type = LibraryContentType(title);
    data.set_display_name(xe::to_utf16(title.name));
    data.set_file_name(LibraryContentFileName(title.title_id, title.version));
    data.title_id = title.title_id;
    // An indie game is the XNA title launcher's content, which the dashboard
    // lists itself where indie games are installed.
    if (title.content_type == XContentType::kMarketplaceContent) {
      std::error_code ec;
      if (std::filesystem::equivalent(title.path.parent_path(),
                                      indie_games_path, ec)) {
        continue;
      }
      data.title_id = kXN_2002;
    }
    content.push_back(data);
  }
  return content;
}

std::optional<std::filesystem::path> ContentManager::LibraryContentPath(
    const XCONTENT_AGGREGATE_DATA& data) const {
  if (auto title = FindLibraryTitle(kernel_state_->emulator(), data)) {
    return std::move(title->path);
  }
  return std::nullopt;
}

std::filesystem::path ContentManager::IndieGamesPath() const {
  return ResolvePackageRoot(0, kXN_2002, XContentType::kMarketplaceContent);
}

std::filesystem::path ContentManager::IndieGamePackagePath(
    std::string_view file_name) const {
  XCONTENT_AGGREGATE_DATA data{};
  data.device_id = static_cast<uint32_t>(DummyDeviceId::HDD);
  data.content_type = XContentType::kMarketplaceContent;
  data.title_id = kXN_2002;
  data.set_file_name(file_name);
  if (auto title = FindLibraryTitle(kernel_state_->emulator(), data)) {
    return std::move(title->path);
  }
  return xe::filesystem::FindChildIgnoringCase(IndieGamesPath(), file_name);
}

X_RESULT ContentManager::ResolveReadPath(const uint64_t xuid,
                                         const XCONTENT_AGGREGATE_DATA& data,
                                         std::filesystem::path& path,
                                         bool* library) {
  auto title = FindLibraryTitle(kernel_state_->emulator(), data);
  if (library) {
    *library = title.has_value();
  }
  if (title) {
    path = std::move(title->path);
    return X_ERROR_SUCCESS;
  }
  return ResolvePackagePath(xuid, data, path);
}

// The header of content without one of its own to take the metadata from.
static std::unique_ptr<vfs::XContentContainerHeader> MakeContentHeader(
    const XContentType content_type, const uint32_t title_id,
    const std::u16string_view name, const std::span<const uint8_t> thumbnail) {
  auto header = std::make_unique<vfs::XContentContainerHeader>();
  auto& metadata = header->content_metadata;
  metadata.content_type = content_type;
  metadata.execution_info.title_id = title_id;
  for (auto& display_name : metadata.display_name_raw.chars) {
    xe::string_util::copy_and_swap_truncating(display_name, name,
                                              xe::countof(display_name));
  }
  xe::string_util::copy_and_swap_truncating(
      metadata.title_name_raw.chars, name,
      xe::countof(metadata.title_name_raw.chars));
  if (!thumbnail.empty() &&
      thumbnail.size() <= vfs::XContentMetadata::kThumbLengthV2) {
    std::memcpy(metadata.thumbnail, thumbnail.data(), thumbnail.size());
    std::memcpy(metadata.title_thumbnail, thumbnail.data(), thumbnail.size());
    metadata.thumbnail_size = static_cast<uint32_t>(thumbnail.size());
    metadata.title_thumbnail_size = static_cast<uint32_t>(thumbnail.size());
  }
  return header;
}

X_RESULT ContentManager::GetContentMetadata(const uint64_t xuid,
                                            const XCONTENT_AGGREGATE_DATA& data,
                                            std::vector<uint8_t>* buffer) {
  auto global_lock = global_critical_region_.Acquire();
  const auto title = FindLibraryTitle(kernel_state_->emulator(), data);
  std::filesystem::path package_path;
  if (title) {
    package_path = title->path;
  } else if (const X_RESULT result =
                 ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  std::error_code ec;
  if (!std::filesystem::exists(package_path, ec)) {
    return X_ERROR_PATH_NOT_FOUND;
  }
  // A package kept as a file is its own header. An extracted one keeps it in
  // the header file, which a game library release has none of.
  const bool extracted = std::filesystem::is_directory(package_path, ec);
  std::unique_ptr<vfs::XContentContainerHeader> header;
  if (!extracted || !title) {
    header = vfs::XContentContainerDevice::ReadContainerHeader(
        extracted ? PackageHeaderPath(package_path) : package_path);
  }
  if (title && (!header || !header->content_header.is_magic_valid())) {
    // A disc image or executable has only what the game library knows.
    // An indie game is the XNA title launcher's content.
    header = MakeContentHeader(
        LibraryContentType(*title),
        title->content_type == XContentType::kMarketplaceContent
            ? kXN_2002
            : title->title_id,
        xe::to_utf16(title->name),
        xe::filesystem::ReadAllBytes(title->icon_path));
  } else if (!header || !header->content_header.is_magic_valid()) {
    // A header file with only the package's content data gives its type,
    // title and name.
    XCONTENT_AGGREGATE_DATA stored;
    if (!extracted || ReadContentHeaderFile(package_path, xuid, data.title_id,
                                            data.content_type, stored)) {
      return X_ERROR_FILE_NOT_FOUND;
    }
    header = MakeContentHeader(stored.content_type, stored.title_id,
                               stored.display_name(), {});
  }
  // Every string ends in a terminator, whatever the header holds.
  auto& metadata = header->content_metadata;
  for (uint32_t i = 0; i < vfs::XContentMetadata::kNumLanguagesV1; ++i) {
    metadata.display_name_raw.uint[i][127] = 0;
    metadata.description_raw.uint[i][127] = 0;
  }
  metadata.publisher_raw.uint[63] = 0;
  metadata.title_name_raw.uint[63] = 0;
  const auto* bytes = reinterpret_cast<const uint8_t*>(&metadata);
  buffer->assign(bytes, bytes + sizeof(metadata));
  return X_ERROR_SUCCESS;
}

// Games, demos and the like keep their data in files beside the package.
static bool HasDataFiles(const XContentType content_type) {
  switch (content_type) {
    case XContentType::kMarketplaceContent:
    case XContentType::kInstalledGame:
    case XContentType::kXboxTitle:
    case XContentType::kXbox360Title:
    case XContentType::kGameDemo:
    case XContentType::kArcadeTitle:
      return true;
    default:
      return (static_cast<uint32_t>(content_type) & 0xFFF00000) != 0;
  }
}

static uint64_t FileSize(const std::filesystem::path& path) {
  std::error_code ec;
  if (!std::filesystem::is_directory(path, ec)) {
    const auto size = std::filesystem::file_size(path, ec);
    return ec ? 0 : size;
  }
  // An extracted package is as big as its files.
  uint64_t total = 0;
  std::filesystem::recursive_directory_iterator it(path, ec), end;
  for (; !ec && it != end; it.increment(ec)) {
    // A file it can't read leaves out only that file.
    std::error_code entry_ec;
    if (it->is_regular_file(entry_ec)) {
      const auto size = it->file_size(entry_ec);
      if (!entry_ec) {
        total += size;
      }
    }
  }
  return total;
}

X_RESULT ContentManager::GetContentAttributes(
    const uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
    ContentAttributes* attributes) {
  std::filesystem::path package_path;
  {
    auto global_lock = global_critical_region_.Acquire();
    if (IsDiscContent(data)) {
      const vfs::Entry* entry = ResolveDiscPackage(data);
      if (!entry) {
        return X_ERROR_FILE_NOT_FOUND;
      }
      attributes->creation_time = entry->create_timestamp();
      attributes->last_access_time = entry->access_timestamp();
      attributes->last_write_time = entry->write_timestamp();
      attributes->size = entry->size();
      return X_ERROR_SUCCESS;
    }
    if (const X_RESULT result = ResolveReadPath(xuid, data, package_path)) {
      return result;
    }
  }
  // Without the lock, which a large extracted package would hold for long.
  const auto info = xe::filesystem::GetInfo(package_path);
  if (!info) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  attributes->creation_time = info->create_timestamp;
  attributes->last_access_time = info->access_timestamp;
  attributes->last_write_time = info->write_timestamp;
  attributes->size = FileSize(package_path);
  // An extracted package's size already counts its data.
  if (!HasDataFiles(data.content_type) ||
      info->type == xe::filesystem::FileInfo::Type::kDirectory) {
    return X_ERROR_SUCCESS;
  }
  const auto header =
      vfs::XContentContainerDevice::ReadContainerHeader(package_path);
  if (header && header->content_header.is_magic_valid()) {
    attributes->size += header->content_metadata.data_file_size;
    return X_ERROR_SUCCESS;
  }
  // Without a header, count the data files there are.
  auto data_path = package_path;
  data_path += ".data";
  for (uint32_t i = 0;; ++i) {
    const auto data_file = data_path / fmt::format("Data{:04}", i);
    std::error_code ec;
    if (!std::filesystem::exists(data_file, ec)) {
      break;
    }
    attributes->size += FileSize(data_file);
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::SetContentThumbnail(
    const uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
    std::vector<uint8_t> buffer) {
  auto global_lock = global_critical_region_.Acquire();
  std::filesystem::path package_path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  if (!std::filesystem::exists(package_path)) {
    return X_ERROR_PATH_NOT_FOUND;
  }
  auto file = xe::filesystem::OpenFile(
      package_path / vfs::kPackageThumbnailFileName, "wb");
  if (!file) {
    return X_ERROR_ACCESS_DENIED;
  }
  fwrite(buffer.data(), 1, buffer.size(), file);
  fclose(file);
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::TruncateContent(const uint64_t xuid,
                                         const XCONTENT_AGGREGATE_DATA& data) {
  auto global_lock = global_critical_region_.Acquire();

  std::filesystem::path package_path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  if (IsContentOpen(package_path)) {
    return X_ERROR_SHARING_VIOLATION;
  }
  std::error_code ec;
  // A package stored as a container file becomes an empty directory.
  if (!std::filesystem::is_directory(package_path, ec)) {
    if (!std::filesystem::remove(package_path, ec) ||
        !std::filesystem::create_directory(package_path, ec)) {
      return X_ERROR_ACCESS_DENIED;
    }
    return X_ERROR_SUCCESS;
  }
  std::vector<std::filesystem::path> entries;
  for (const auto& entry :
       std::filesystem::directory_iterator(package_path, ec)) {
    if (entry.path().filename() != vfs::kPackageThumbnailFileName) {
      entries.push_back(entry.path());
    }
  }
  if (ec) {
    return X_ERROR_ACCESS_DENIED;
  }
  for (const auto& entry : entries) {
    if (std::filesystem::remove_all(entry, ec) == static_cast<uintmax_t>(-1)) {
      return X_ERROR_ACCESS_DENIED;
    }
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::DeleteContent(const uint64_t xuid,
                                       const XCONTENT_AGGREGATE_DATA& data) {
  auto global_lock = global_critical_region_.Acquire();

  std::filesystem::path package_path;
  if (const X_RESULT result = ResolvePackagePath(xuid, data, package_path)) {
    return result;
  }
  if (IsContentOpen(package_path)) {
    return X_ERROR_SHARING_VIOLATION;
  }
  // A host failure is reported, not thrown through the export.
  std::error_code ec;
  const auto removed = std::filesystem::remove_all(package_path, ec);
  if (ec) {
    XELOGE("{}: Cannot delete {}: {}", __func__,
           xe::strip_pii(xe::path_to_utf8(package_path)), ec.message());
    return X_ERROR_ACCESS_DENIED;
  }
  if (!removed) {
    return X_ERROR_PATH_NOT_FOUND;
  }
  // A header left behind would list again for a package copied in under the
  // same name.
  std::filesystem::remove(PackageHeaderPath(package_path), ec);
  return X_ERROR_SUCCESS;
}

std::filesystem::path ContentManager::ResolveGameUserContentPath(
    const uint64_t xuid) {
  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id = fmt::format("{:08X}", kernel_state_->title_id());

  return root_path_ / xuid_str / kDashboardStringID / "00010000" / xuid_str /
         title_id;
}

bool ContentManager::IsRootTaken(const std::string_view root_name) const {
  auto global_lock = global_critical_region_.Acquire();
  const string_key_insensitive key(root_name);
  return open_packages_.count(key) || opening_.count(key);
}

bool ContentManager::IsContentOpen(
    const std::filesystem::path& package_path) const {
  // A name in another case, with the shared bit or for another user can reach
  // the same package so open ones are matched by their host files.
  auto same = [&](const std::filesystem::path& open_path) {
    std::error_code ec;
    return std::filesystem::equivalent(package_path, open_path, ec);
  };
  return std::ranges::any_of(open_packages_,
                             [&](const auto& content) {
                               return same(content.second->package_path());
                             }) ||
         std::ranges::any_of(opening_, [&](const auto& opening) {
           return same(opening.second);
         });
}

void ContentManager::CloseOpenedFilesFromContent(
    const ContentPackage& package) {
  // TODO(Gliniak): Cleanup this code to care only about handles
  // related to provided content
  const std::vector<object_ref<XFile>> all_files_handles =
      kernel_state_->object_table()->GetObjectsByType<XFile>(
          XObject::Type::File);

  for (const object_ref<XFile>& file : all_files_handles) {
    std::string file_path = file->entry()->absolute_path();
    bool is_file_inside_content =
        utf8::starts_with(file_path, package.device_path());

    if (is_file_inside_content) {
      file->ReleaseHandle();
    }
  }
}

uint64_t ContentManager::GetContentTotalSpace() const {
  std::error_code ec;
  const auto drive_stats = std::filesystem::space(root_path_, ec);
  if (ec) {
    XELOGW("{}: {} (:08X)", __func__, ec.message(), ec.value());
    return 0;
  }

  return drive_stats.capacity;
}

uint64_t ContentManager::GetContentFreeSpace() const {
  std::error_code ec;
  const auto drive_stats = std::filesystem::space(root_path_, ec);
  if (ec) {
    XELOGW("{}: {} (:08X)", __func__, ec.message(), ec.value());
    return 0;
  }

  return drive_stats.free;
}

bool ContentManager::UpdateSpaData(vfs::Entry* spa_file_update) {
  vfs::File* file;
  if (spa_file_update->Open(vfs::FileAccess::kFileReadData, &file) !=
      X_STATUS_SUCCESS) {
    return false;
  }

  std::vector<uint8_t> data(spa_file_update->size());

  size_t read_bytes = 0;
  if (file->ReadSync(std::span<uint8_t>(data.data(), spa_file_update->size()),
                     0, &read_bytes) != X_STATUS_SUCCESS) {
    return false;
  }

  xam::SpaInfo new_spa_data(std::span<uint8_t>(data.data(), data.size()));
  kernel_state_->xam_state()->LoadSpaInfo(&new_spa_data);
  kernel_state_->emulator()->game_info_database()->Update(&new_spa_data);
  return true;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
