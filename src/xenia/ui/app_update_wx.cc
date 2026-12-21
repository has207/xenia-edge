/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/ui/app_update_wx.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <system_error>
#include <vector>

#include <wx/button.h>
#include <wx/config.h>
#include <wx/dialog.h>
#include <wx/intl.h>
#include <wx/msgdlg.h>
#include <wx/progdlg.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/utils.h>

#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/ui/http_download.h"

#if XE_PLATFORM_WIN32
#include <memory>

#include <wx/log.h>
#include <wx/wfstream.h>
#include <wx/zipstrm.h>
#endif

namespace xe {
namespace app {

namespace {

constexpr char kLastCheckKey[] = "/update/last_check";
constexpr int64_t kCheckInterval = 24 * 60 * 60;

// What an update replaces: the executable's folder, the app bundle or the
// AppImage. Empty when this copy isn't one of those.
std::filesystem::path InstallTarget() {
#if XE_PLATFORM_WIN32
  return xe::filesystem::GetExecutableFolder();
#elif XE_PLATFORM_MAC
  // <bundle>/Contents/MacOS/<executable>
  auto bundle = xe::filesystem::GetExecutablePath()
                    .parent_path()
                    .parent_path()
                    .parent_path();
  return bundle.extension() == ".app" ? bundle : std::filesystem::path();
#else
  const char* appimage = std::getenv("APPIMAGE");
  return appimage && *appimage ? std::filesystem::path(appimage)
                               : std::filesystem::path();
#endif
}

// Beside what it replaces, so it can be moved into place.
std::filesystem::path DownloadPath(const std::filesystem::path& target) {
#if XE_PLATFORM_WIN32
  return target / "xenia-update.zip";
#elif XE_PLATFORM_MAC
  return target.parent_path() / ".xenia-update.dmg";
#else
  return target.parent_path() / ".xenia-update.AppImage";
#endif
}

#if XE_PLATFORM_WIN32
// Where the files an update replaced wait to be removed.
std::filesystem::path ReplacedPath(const std::filesystem::path& target) {
  return target / "xenia-update-old";
}
#elif XE_PLATFORM_MAC
constexpr char kBundleName[] = "Xenia-edge.app";

std::filesystem::path StagedPath(const std::filesystem::path& target) {
  return target.parent_path() / ".xenia-update.app";
}

std::filesystem::path ReplacedPath(const std::filesystem::path& target) {
  return target.parent_path() / ".xenia-update-old.app";
}
#endif

bool CanReplace(const std::filesystem::path& target) {
  if (target.empty()) {
    return false;
  }
  const auto path = DownloadPath(target);
  FILE* file = xe::filesystem::OpenFile(path, "wb");
  if (!file) {
    return false;
  }
  std::fclose(file);
  std::error_code ec;
  std::filesystem::remove(path, ec);
  return true;
}

#if XE_PLATFORM_WIN32
// Extracts the zip at |zip_path| over |folder|, moving the files it replaces
// aside, since running ones can be renamed but not overwritten. Puts them back
// when it fails.
bool InstallZip(const std::filesystem::path& zip_path,
                const std::filesystem::path& folder) {
  const auto replaced_folder = ReplacedPath(folder);
  std::error_code ec;
  std::filesystem::remove_all(replaced_folder, ec);
  if (ec) {
    XELOGE("Update: failed to clear {}",
           xe::strip_pii(xe::path_to_utf8(replaced_folder)));
    return false;
  }
  // Problems come back as the result, not as wx error dialogs.
  wxLogNull no_wx_log;
  wxFFileInputStream input(wxString::FromUTF8(xe::path_to_utf8(zip_path)));
  wxZipInputStream zip(input);
  if (!input.IsOk() || !zip.IsOk()) {
    XELOGE("Update: failed to open the downloaded archive");
    return false;
  }
  std::vector<std::filesystem::path> replaced;
  std::vector<std::filesystem::path> written;
  const auto fail = [&]() {
    for (const auto& relative : written) {
      std::filesystem::remove(folder / relative, ec);
      if (ec) {
        XELOGE("Update: failed to remove the new {}, {}",
               xe::strip_pii(xe::path_to_utf8(relative)), ec.message());
      }
    }
    for (auto it = replaced.rbegin(); it != replaced.rend(); ++it) {
      std::filesystem::rename(replaced_folder / *it, folder / *it, ec);
      if (ec) {
        XELOGE("Update: failed to put {} back, {}",
               xe::strip_pii(xe::path_to_utf8(*it)), ec.message());
      }
    }
    return false;
  };
  std::vector<char> buffer(1024 * 1024);
  for (std::unique_ptr<wxZipEntry> entry(zip.GetNextEntry()); entry;
       entry.reset(zip.GetNextEntry())) {
    const std::string name = entry->GetInternalName().utf8_string();
    const auto relative = xe::to_path(name).lexically_normal();
    if (relative.empty() || relative.has_root_path() ||
        *relative.begin() == "..") {
      XELOGE("Update: the archive has an entry outside its folder, {}", name);
      return fail();
    }
    const auto path = folder / relative;
    if (entry->IsDir()) {
      std::filesystem::create_directories(path, ec);
      continue;
    }
    if (std::filesystem::exists(path, ec)) {
      const auto aside = replaced_folder / relative;
      std::filesystem::create_directories(aside.parent_path(), ec);
      std::filesystem::rename(path, aside, ec);
      if (ec) {
        XELOGE("Update: failed to move {} aside, {}", name, ec.message());
        return fail();
      }
      replaced.push_back(relative);
    } else {
      std::filesystem::create_directories(path.parent_path(), ec);
    }
    FILE* file = xe::filesystem::OpenFile(path, "wb");
    if (!file) {
      XELOGE("Update: failed to create {}", name);
      return fail();
    }
    written.push_back(relative);
    uint64_t size = 0;
    bool write_failed = false;
    while (!write_failed) {
      zip.Read(buffer.data(), buffer.size());
      const size_t read = zip.LastRead();
      if (!read) {
        break;
      }
      write_failed = std::fwrite(buffer.data(), 1, read, file) != read;
      size += read;
    }
    write_failed = std::fclose(file) != 0 || write_failed;
    // The CRC is checked once a read runs past the end of the entry.
    if (write_failed || size != uint64_t(entry->GetSize()) ||
        zip.GetLastError() != wxSTREAM_EOF) {
      XELOGE("Update: failed to extract {}", name);
      return fail();
    }
  }
  // The entries end at the end of the central directory, or else at an error.
  if (zip.GetLastError() != wxSTREAM_EOF) {
    XELOGE("Update: failed to read the downloaded archive");
    return fail();
  }
  return true;
}
#elif XE_PLATFORM_MAC
bool Run(const std::vector<std::string>& args) {
  std::vector<const char*> argv;
  for (const std::string& arg : args) {
    argv.push_back(arg.c_str());
  }
  argv.push_back(nullptr);
  const long code = wxExecute(argv.data(), wxEXEC_SYNC | wxEXEC_NOEVENTS);
  if (code != 0) {
    XELOGE("Update: {} exited with {}", args.front(), code);
  }
  return code == 0;
}

// Copies the app out of the disk image at |dmg| to beside |bundle|, then swaps
// the two. The bundle it replaced is left for CleanUpAppUpdate, since this
// process still runs from it.
bool InstallDmg(const std::filesystem::path& dmg,
                const std::filesystem::path& bundle) {
  std::error_code ec;
  const auto temp = std::filesystem::temp_directory_path(ec);
  if (ec) {
    XELOGE("Update: no temporary folder to mount the disk image in");
    return false;
  }
  const auto mount = temp / "xenia-edge-update";
  const auto staged = StagedPath(bundle);
  const auto replaced = ReplacedPath(bundle);
  std::filesystem::remove_all(staged, ec);
  std::filesystem::remove_all(replaced, ec);
  std::filesystem::create_directories(mount, ec);
  if (!Run({"hdiutil", "attach", "-nobrowse", "-readonly", "-noautoopen",
            "-mountpoint", mount.string(), dmg.string()})) {
    return false;
  }
  const bool copied =
      Run({"ditto", (mount / kBundleName).string(), staged.string()});
  // A mount left behind would block the mount point for every later update.
  Run({"hdiutil", "detach", "-force", mount.string()});
  std::filesystem::remove(mount, ec);
  if (!copied) {
    std::filesystem::remove_all(staged, ec);
    return false;
  }
  std::filesystem::rename(bundle, replaced, ec);
  if (ec) {
    XELOGE("Update: failed to move the app aside, {}", ec.message());
    std::filesystem::remove_all(staged, ec);
    return false;
  }
  std::filesystem::rename(staged, bundle, ec);
  if (ec) {
    XELOGE("Update: failed to move the new app in, {}", ec.message());
    std::filesystem::rename(replaced, bundle, ec);
    std::filesystem::remove_all(staged, ec);
    return false;
  }
  return true;
}
#else
// A running AppImage keeps its mounted image when the file is replaced.
bool InstallAppImage(const std::filesystem::path& download,
                     const std::filesystem::path& appimage) {
  using std::filesystem::perms;
  std::error_code ec;
  std::filesystem::permissions(download,
                               perms::owner_all | perms::group_read |
                                   perms::group_exec | perms::others_read |
                                   perms::others_exec,
                               ec);
  if (!ec) {
    std::filesystem::rename(download, appimage, ec);
  }
  if (ec) {
    XELOGE("Update: failed to replace the AppImage, {}", ec.message());
    return false;
  }
  return true;
}
#endif

void ShowError(wxWindow* parent, const wxString& message) {
  wxMessageBox(message, _("Xenia-edge Update"), wxOK | wxICON_ERROR, parent);
}

std::filesystem::path Install(wxWindow* parent, const AppRelease& release,
                              const std::filesystem::path& target) {
  const auto download_path = DownloadPath(target);
  ui::DownloadResult result;
  {
    wxProgressDialog progress(
        _("Xenia-edge Update"),
        wxString::Format(_("Downloading Xenia-edge %s..."),
                         wxString::FromUTF8(release.tag)),
        100, parent, wxPD_APP_MODAL | wxPD_CAN_ABORT | wxPD_AUTO_HIDE);
    result = ui::DownloadFile(
        release.asset_url, download_path,
        [&progress](uint64_t received, uint64_t size) {
          // The dialog closes itself at 100, which must wait for the install.
          return size ? progress.Update(
                            int(std::min(received * 100 / size, uint64_t(99))))
                      : progress.Pulse();
        });
  }
  switch (result) {
    case ui::DownloadResult::kSuccess:
      break;
    case ui::DownloadResult::kCancelled:
      return {};
    case ui::DownloadResult::kFailed:
      ShowError(parent, _("Download failed. Check your internet connection "
                          "and try again."));
      return {};
    case ui::DownloadResult::kWriteFailed:
      ShowError(parent, _("The update couldn't be installed."));
      return {};
  }
  std::error_code ec;
  if (!ui::FileHasSha256(download_path, release.asset_sha256)) {
    XELOGE("Update: the download doesn't match its SHA-256");
    std::filesystem::remove(download_path, ec);
    ShowError(parent,
              _("The downloaded file failed integrity verification and was "
                "discarded."));
    return {};
  }
  bool installed;
#if XE_PLATFORM_WIN32
  const auto executable =
      target / xe::filesystem::GetExecutablePath().filename();
#elif XE_PLATFORM_MAC
  const auto executable = xe::filesystem::GetExecutablePath();
#else
  const auto executable = target;
#endif
  {
    wxBusyCursor busy;
#if XE_PLATFORM_WIN32
    installed = InstallZip(download_path, target);
#elif XE_PLATFORM_MAC
    installed = InstallDmg(download_path, target);
#else
    installed = InstallAppImage(download_path, target);
#endif
    std::filesystem::remove(download_path, ec);
  }
  if (!installed) {
    ShowError(parent, _("The update couldn't be installed."));
    return {};
  }
  XELOGI("Update: installed {}", release.tag);
  return executable;
}

class AppUpdateDialog : public wxDialog {
 public:
  AppUpdateDialog(wxWindow* parent, const AppRelease& release,
                  std::string_view current_tag)
      : wxDialog(parent, wxID_ANY, _("Xenia-edge Update"), wxDefaultPosition,
                 wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER) {
    const int gap = FromDIP(8);
    const int width = FromDIP(560);
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    auto* available = new wxStaticText(
        this, wxID_ANY,
        wxString::Format(_("Xenia-edge %s is available. You have %s."),
                         wxString::FromUTF8(release.tag),
                         wxString::FromUTF8(current_tag)));
    available->Wrap(width);
    sizer->Add(available, 0, wxLEFT | wxRIGHT | wxTOP, gap * 2);
    if (!release.notes.empty()) {
      auto* notes = new wxTextCtrl(
          this, wxID_ANY, wxString::FromUTF8(release.notes), wxDefaultPosition,
          wxSize(width, FromDIP(280)), wxTE_MULTILINE | wxTE_READONLY);
      sizer->Add(notes, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, gap * 2);
    }
    auto* buttons = new wxStdDialogButtonSizer();
    auto* accept = new wxButton(this, wxID_OK, _("&Download"));
    buttons->AddButton(accept);
    buttons->AddButton(new wxButton(this, wxID_CANCEL, _("&Not Now")));
    buttons->Realize();
    sizer->Add(buttons, 0, wxEXPAND | wxALL, gap * 2);
    accept->SetDefault();
    SetSizerAndFit(sizer);
    CentreOnParent();
  }
};

}  // namespace

bool TakeDailyAppUpdateCheck() {
  auto* config = wxConfigBase::Get();
  if (!config) {
    return false;
  }
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  wxString last_text;
  wxLongLong_t last = 0;
  if (config->Read(kLastCheckKey, &last_text)) {
    last_text.ToLongLong(&last);
  }
  // A time ahead of now, left by a clock that was set back, doesn't hold the
  // check off.
  if (last <= now && now - last < kCheckInterval) {
    return false;
  }
  config->Write(kLastCheckKey,
                wxString::Format("%lld", static_cast<long long>(now)));
  config->Flush();
  return true;
}

AppUpdateResult OfferAppUpdate(wxWindow* parent, const AppRelease& release,
                               std::string_view current_tag,
                               std::filesystem::path& executable) {
  executable.clear();
  {
    AppUpdateDialog dialog(parent, release, current_tag);
    if (dialog.ShowModal() != wxID_OK) {
      return AppUpdateResult::kNone;
    }
  }
  const auto target = InstallTarget();
  if (release.asset_sha256.empty() || !CanReplace(target)) {
    XELOGI("Update: can't install {} here, opening its release page",
           release.tag);
    if (!wxLaunchDefaultBrowser(wxString::FromUTF8(release.page_url))) {
      XELOGE("Update: failed to open the release page");
      return AppUpdateResult::kNone;
    }
    return AppUpdateResult::kOpenedReleasePage;
  }
  executable = Install(parent, release, target);
  return executable.empty() ? AppUpdateResult::kNone
                            : AppUpdateResult::kInstalled;
}

void CleanUpAppUpdate() {
  const auto target = InstallTarget();
  if (target.empty()) {
    return;
  }
  std::error_code ec;
  std::filesystem::remove(DownloadPath(target), ec);
#if XE_PLATFORM_WIN32
  std::filesystem::remove_all(ReplacedPath(target), ec);
#elif XE_PLATFORM_MAC
  std::filesystem::remove_all(StagedPath(target), ec);
  std::filesystem::remove_all(ReplacedPath(target), ec);
#endif
}

}  // namespace app
}  // namespace xe
