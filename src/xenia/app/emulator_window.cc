/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/app/emulator_window.h"

#include "xenia/app/discord/discord_presence.h"
#include "xenia/app/game_title_db.h"
#include "xenia/app/title_update_check.h"
#include "xenia/ui/advanced_settings_dialog_wx.h"
#include "xenia/ui/app_update_wx.h"
#include "xenia/ui/cover_art_downloader.h"
#include "xenia/ui/game_list_panel_wx.h"
#include "xenia/ui/game_scan_progress_dialog_wx.h"
#include "xenia/ui/install_progress_dialog_wx.h"
#include "xenia/ui/profile_editor_dialog_wx.h"
#include "xenia/ui/quick_settings_dialog_wx.h"
#include "xenia/ui/system_files_installer_wx.h"
#include "xenia/ui/windowed_app_wx.h"
#include "xenia/ui/wx_locale.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <span>
#include <sstream>
#include <thread>
#include <unordered_map>

#include <wx/timer.h>

#include "third_party/fmt/include/fmt/ranges.h"
#include "third_party/imgui/imgui.h"
#include "third_party/stb/stb_image_write.h"
#include "third_party/tomlplusplus/toml.hpp"
#include "xenia/base/assert.h"
#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/debugging.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/base/profiling.h"
#include "xenia/base/system.h"
#include "xenia/base/threading.h"
#include "xenia/config.h"
#include "xenia/ui/imgui_audio_dialog.h"
#include "xenia/ui/imgui_confirm_dialog.h"
#include "xenia/ui/imgui_context_menu.h"
#include "xenia/ui/imgui_debug_dialog.h"
#include "xenia/ui/imgui_music_dialog.h"
#include "xenia/ui/imgui_performance_dialog.h"
#include "xenia/ui/imgui_postprocessing_dialog.h"
#include "xenia/ui/profile_dialogs.h"
#include "xenia/vfs/devices/disc_zarchive_device.h"
#include "xenia/vfs/devices/xcontent_container_device.h"

#if XE_PLATFORM_WIN32
#include <uxtheme.h>
#include <windows.h>
#else
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if XE_PLATFORM_LINUX
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
// X11 headers
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>
// Undefine X11 macros that conflict with our code
#ifdef None
#undef None
#endif
#ifdef Success
#undef Success
#endif
#ifdef CursorShape
#undef CursorShape
#endif
#ifdef Status
#undef Status
#endif
#ifdef Bool
#undef Bool
#endif
// XI.h (transitively included by XTest) defines Absolute=1 which collides
// with wxLayoutConstraints::Absolute().
#ifdef Absolute
#undef Absolute
#endif
// Undefine X11 macros that conflict with wx event constants
#ifdef KeyPress
#undef KeyPress
#endif
#ifdef KeyRelease
#undef KeyRelease
#endif
#ifdef FocusIn
#undef FocusIn
#endif
#ifdef FocusOut
#undef FocusOut
#endif
#ifdef FontChange
#undef FontChange
#endif
#ifdef Expose
#undef Expose
#endif
#endif

#if XE_PLATFORM_MAC
#include <sys/sysctl.h>
#endif

#include "xenia/apu/apu_flags.h"
#include "xenia/apu/audio_system.h"
#include "xenia/cpu/backend/backend.h"
#include "xenia/cpu/processor.h"
#include "xenia/emulator.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/hid/input_system.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/dash_mouse.h"
#include "xenia/kernel/xam/indie_game.h"
#include "xenia/kernel/xam/live_friends.h"
#include "xenia/kernel/xam/profile_manager.h"
#include "xenia/kernel/xam/ui/friends_ui.h"
#include "xenia/kernel/xam/xam_live.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/net/nostr/relay_pool.h"
#include "xenia/net/session_counts.h"
#include "xenia/ui/config_helpers.h"
#include "xenia/ui/file_picker.h"
#include "xenia/ui/graphics_provider.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/imgui_host_notification.h"
#include "xenia/ui/immediate_drawer.h"
#include "xenia/ui/menu_item_wx.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/title_update_dialog_wx.h"
#include "xenia/ui/ui_event.h"
#include "xenia/ui/virtual_key.h"
#include "xenia/ui/window_wx.h"

#include <wx/aboutdlg.h>
#include <wx/arrstr.h>
#include <wx/aui/auibar.h>
#include <wx/aui/framemanager.h>
#include <wx/config.h>
#include <wx/dcmemory.h>
#include <wx/generic/aboutdlgg.h>
#include <wx/graphics.h>
#include <wx/hyperlink.h>
#include <wx/menu.h>
#include <wx/msgdlg.h>
#include <wx/mstream.h>
#include <wx/panel.h>
#include <wx/progdlg.h>
#include <wx/richmsgdlg.h>
#include <wx/settings.h>
#include <wx/slider.h>
#include <wx/statbmp.h>
#include <wx/stattext.h>
#include <wx/textdlg.h>

#include "embedded_app_icon.h"
#include "embedded_icons.h"

// version.h is autogenerated by xenia-build.py into the CMake binary dir.
#include "version.h"

DECLARE_path(target);
DECLARE_bool(apply_title_update);
DECLARE_bool(boot_animation);
DECLARE_string(launch_module);
DECLARE_bool(log_append);
DECLARE_bool(discord);
DECLARE_bool(fps_overlay);
DECLARE_bool(shader_status_overlay);

DECLARE_string(hid);
DECLARE_string(gpu);
DECLARE_string(apu);

DECLARE_string(config);

DECLARE_string(network_transport);
DECLARE_bool(network_live_local_only);
DECLARE_string(network_nostr_relays);

DECLARE_string(camera);
DECLARE_string(headset_microphone);
DECLARE_string(microphone);

DEFINE_transient_bool(return_to_ui, false,
                      "Return to UI process when game exits. Set automatically "
                      "when launching from UI.",
                      "General");

DEFINE_bool(check_for_updates, true,
            "Check for a newer release of Xenia-edge at startup, at most once "
            "a day.",
            "General");

DEFINE_bool(show_network_notice, true,
            "Explain the connections to Nostr relays at startup, before the "
            "game list makes them.",
            "UI");

DEFINE_bool(boot_to_dashboard, false,
            "Start the installed dashboard after the boot animation instead of "
            "showing the game list, and go back to the dashboard when a title "
            "exits.",
            "General");

DEFINE_bool(fullscreen, false, "Whether to launch the emulator in fullscreen.",
            "Display");

DEFINE_bool(guide_button, true,
            "Toggle the context menu with the guide button.", "UI");

DEFINE_string(
    postprocess_antialiasing, "",
    "Post-processing anti-aliasing effect to apply to the image output of the "
    "game.\n"
    "Using post-process anti-aliasing is heavily recommended when AMD "
    "FidelityFX Contrast Adaptive Sharpening or Super Resolution 1.0 is "
    "active.\n"
    "Use: [none, fxaa, fxaa_extreme]\n"
    " none (or any value not listed here):\n"
    "  Don't alter the original image.\n"
    " fxaa:\n"
    "  NVIDIA Fast Approximate Anti-Aliasing 3.11, normal quality preset (12)."
    "\n"
    " fxaa_extreme:\n"
    "  NVIDIA Fast Approximate Anti-Aliasing 3.11, extreme quality preset "
    "(39).",
    "Display");
DEFINE_string(
    postprocess_scaling_and_sharpening, "",
    "Post-processing effect to use for resampling and/or sharpening of the "
    "final display output.\n"
    "Use: [bilinear, cas, fsr]\n"
    " bilinear (or any value not listed here):\n"
    "  Original image at 1:1, simple bilinear stretching for resampling.\n"
    " cas:\n"
    "  Use AMD FidelityFX Contrast Adaptive Sharpening (CAS) for sharpening "
    "at scaling factors of up to 2x2, with additional bilinear stretching for "
    "larger factors.\n"
    " fsr:\n"
    "  Use AMD FidelityFX Super Resolution 1.0 (FSR) for highest-quality "
    "upscaling, or AMD FidelityFX Contrast Adaptive Sharpening for sharpening "
    "while not scaling or downsampling.\n"
    "  For scaling by factors of more than 2x2, multiple FSR passes are done.",
    "Display");
DEFINE_double(
    postprocess_ffx_cas_additional_sharpness,
    xe::ui::Presenter::GuestOutputPaintConfig::kCasAdditionalSharpnessDefault,
    "Additional sharpness for AMD FidelityFX Contrast Adaptive Sharpening "
    "(CAS), from 0 to 1.\n"
    "Higher is sharper.",
    "Display");
DEFINE_uint32(
    postprocess_ffx_fsr_max_upsampling_passes,
    xe::ui::Presenter::GuestOutputPaintConfig::kFsrMaxUpscalingPassesMax,
    "Maximum number of upsampling passes performed in AMD FidelityFX Super "
    "Resolution 1.0 (FSR) before falling back to bilinear stretching after the "
    "final pass.\n"
    "Each pass upscales only to up to 2x2 the previous size. If the game "
    "outputs a 1280x720 image, 1 pass will upscale it to up to 2560x1440 "
    "(below 4K), after 2 passes it will be upscaled to a maximum of 5120x2880 "
    "(including 3840x2160 for 4K), and so on.\n"
    "This variable has no effect if the display resolution isn't very high, "
    "but may be reduced on resolutions like 4K or 8K in case the performance "
    "impact of multiple FSR upsampling passes is too high, or if softer edges "
    "are desired.\n"
    "The default value is the maximum internally supported by Xenia.",
    "Display");
DEFINE_double(
    postprocess_ffx_fsr_sharpness_reduction,
    xe::ui::Presenter::GuestOutputPaintConfig::kFsrSharpnessReductionDefault,
    "Sharpness reduction for AMD FidelityFX Super Resolution 1.0 (FSR), in "
    "stops.\n"
    "Lower is sharper.",
    "Display");
// Dithering to 8bpc is enabled by default since the effect is minor, only
// effects what can't be shown normally by host displays, and nothing is changed
// by it for 8bpc source without resampling.
DEFINE_bool(
    postprocess_dither, true,
    "Dither the final image output from the internal precision to 8 bits per "
    "channel so gradients are smoother.\n"
    "On a 10bpc display, the lower 2 bits will still be kept, but noise will "
    "be added to them - disabling may be recommended for 10bpc, but it "
    "depends on the 10bpc displaying capabilities of the actual display used.",
    "Display");

#if XE_PLATFORM_LINUX
DEFINE_bool(
    use_mangohud, false,
    "Enable MangoHUD overlay when launching games in separate processes.\n"
    "MangoHUD must be installed on your system for this to work.",
    "Linux");
DEFINE_bool(use_gamemode, false,
            "Use Feral GameMode when launching games in separate processes.\n"
            "GameMode must be installed on your system for this to work.",
            "Linux");
#endif
#if XE_PLATFORM_MAC
DEFINE_bool(
    use_metal_hud, false,
    "Enable the Metal performance HUD (MTL_HUD_ENABLED=1) when launching "
    "games in separate processes.",
    "MacOS");
DEFINE_bool(
    use_rosetta, false,
    "Launch games under Rosetta 2 (x86_64) instead of native arm64.\n"
    "Only meaningful on Apple Silicon hosts running a universal app bundle.",
    "MacOS");
#endif
DEFINE_bool(disable_game_window_mouse, false,
            "Disables mouse interactions in the game window, including "
            "double-click to fullscreen, the right-click context menu and "
            "mouse input to the dashboard and the Avatar Editor.",
            "General");
DEFINE_bool(offer_title_updates, false,
            "Offers to install a title update for a game when it's launched.",
            "General");

namespace xe {
namespace app {

struct WxToolbarState {
  ::wxAuiToolBar* toolbar = nullptr;
  wxBitmapBundle open_bundle;
  wxBitmapBundle back_bundle;
  wxBitmapBundle profile_default_bundle;
  wxBitmapBundle audio_no_bundle;
  wxBitmapBundle audio_low_bundle;
  wxBitmapBundle audio_mid_bundle;
  wxBitmapBundle audio_full_bundle;
  wxBitmapBundle microphone_bundle;
  wxBitmapBundle microphone_off_bundle;
  wxBitmapBundle camera_bundle;
  wxBitmapBundle camera_off_bundle;
  wxStaticBitmap* audio_icon = nullptr;
  wxSlider* audio_slider = nullptr;
  // Per-subtype controller icons; picked by RefreshControllerToolbar.
  wxBitmapBundle controller_empty_bundle;
  wxBitmapBundle controller_gamepad_bundle;
  wxBitmapBundle controller_wheel_bundle;
  wxBitmapBundle controller_guitar_bundle;
  wxBitmapBundle controller_drum_bundle;
  wxBitmapBundle controller_keyboard_bundle;
  wxBitmapBundle controller_arcade_stick_bundle;
  wxBitmapBundle controller_flight_stick_bundle;
  wxBitmapBundle controller_dance_pad_bundle;
  wxStaticText* profile_label = nullptr;
};

namespace {

// Arguments that describe only the launch they were passed to, which a launch
// spawned from it doesn't inherit.
bool IsLaunchOnlyArg(std::string_view arg) {
  for (const std::string_view name :
       {"--target=", "--launch_module=", "--launch_flags=", "--launch_data=",
        "--launch_xbox_disc=", "--launch_package=", "--launch_back_uri=",
        "--slot_bindings_passthrough=", "--boot_animation=", "--microphone=",
        "--headset_microphone=", "--camera="}) {
    if (xe::utf8::starts_with(arg, name)) {
      return true;
    }
  }
  return false;
}

#if XE_PLATFORM_WIN32
// Quotes one argument the way CommandLineToArgvW reads it back, where
// backslashes before a quote escape it.
std::u16string QuoteCommandLineArg(std::u16string_view arg) {
  std::u16string quoted = u"\"";
  size_t backslashes = 0;
  for (char16_t c : arg) {
    if (c == u'\\') {
      ++backslashes;
      continue;
    }
    quoted.append(c == u'"' ? backslashes * 2 + 1 : backslashes, u'\\');
    backslashes = 0;
    quoted += c;
  }
  quoted.append(backslashes * 2, u'\\');
  quoted += u'"';
  return quoted;
}
#endif

#if XE_PLATFORM_MAC
// execv of a universal binary inherits the parent's arch; arch(1) is the
// only way to switch (e.g. Rosetta-running game spawning the native arm64
// UI back). Returns "-arm64" / "-x86_64" when a switch is needed, or null
// when default exec already picks the right slice.
const char* RosettaArchFlagIfSwitchNeeded(bool want_rosetta) {
  // arch -x86_64 fails outright on an arm64-only bundle.
  want_rosetta = want_rosetta && ExecutableHasX86_64Slice();
  int translated = 0;
  size_t sz = sizeof(translated);
  // Missing sysctl => assume native; only Rosetta children set this to 1.
  sysctlbyname("sysctl.proc_translated", &translated, &sz, nullptr, 0);
  const bool parent_rosetta = (translated != 0);
  if (parent_rosetta == want_rosetta) {
    return nullptr;
  }
  return want_rosetta ? "-x86_64" : "-arm64";
}
#endif

#if XE_PLATFORM_LINUX
// gamemoderun injects libgamemodeauto via LD_PRELOAD, which fork inherits.
// Strip it so a child spawned to drop GameMode isn't left wrapped.
void StripGameModeFromLdPreload() {
  const char* preload = getenv("LD_PRELOAD");
  if (!preload) {
    return;
  }
  std::string kept;
  std::string_view sv(preload);
  for (size_t i = 0; i < sv.size();) {
    size_t sep = sv.find_first_of(" :", i);
    size_t len = (sep == std::string_view::npos) ? sv.size() - i : sep - i;
    std::string_view tok = sv.substr(i, len);
    if (!tok.empty() && tok.find("gamemodeauto") == std::string_view::npos) {
      if (!kept.empty()) {
        kept += ':';
      }
      kept.append(tok);
    }
    i = (sep == std::string_view::npos) ? sv.size() : sep + 1;
  }
  if (kept.empty()) {
    unsetenv("LD_PRELOAD");
  } else {
    setenv("LD_PRELOAD", kept.c_str(), 1);
  }
}
#endif

// The first tool flips between "Open" (no title) and "Back" (title running).
constexpr int kToolIdOpenBack = 11000;
constexpr int kToolIdSettings = 11001;
constexpr int kToolIdProfile = 11002;
constexpr int kToolIdMicrophone = 11003;
constexpr int kToolIdCamera = 11004;
// Controller tools occupy 11010..11013 (one per guest slot).
constexpr int kToolIdControllerBase = 11010;
constexpr int kToolbarIconSize = 32;
// Smaller than the tool buttons — informative-only, paired with the slider.
constexpr int kAudioIconSize = 24;

// XINPUT_DEVSUBTYPE_* values offered as override choices. Games may check for a
// specific guitar variant, so all three are listed.
constexpr uint8_t kSelectableSubtypes[] = {0x01, 0x02, 0x03, 0x04, 0x05,
                                           0x06, 0x07, 0x0B, 0x08, 0x13};

wxString SubtypeName(uint8_t subtype) {
  switch (subtype) {
    case 0x01:
      return _("Gamepad");
    case 0x02:
      return _("Wheel");
    case 0x03:
      return _("Arcade Stick");
    case 0x04:
      return _("Flight Stick");
    case 0x05:
      return _("Dance Pad");
    case 0x06:
      return _("Guitar");
    case 0x07:
      return _("Alternate Guitar");
    case 0x0B:
      return _("Bass Guitar");
    case 0x08:
      return _("Drum Kit");
    case 0x13:
      return _("Arcade Pad");
    default:
      return _("Gamepad");
  }
}

// Subtype the guest sees for a bound device.
uint8_t EffectiveSubtype(uint8_t detected, uint8_t native_subtype,
                         const hid::InputSystem::SlotBinding& binding) {
  if (binding.subtype_override) {
    return binding.subtype_override;
  }
  return native_subtype ? native_subtype : detected;
}

// The connected devices in a slot, as "A + B".
wxString SlotDeviceNames(
    const std::vector<hid::InputSystem::SlotBinding>& bindings) {
  wxString names;
  for (const auto& binding : bindings) {
    if (!binding.driver) {
      continue;
    }
    if (!names.empty()) {
      names += wxT(" + ");
    }
    names += wxString::FromUTF8(binding.display_name);
  }
  return names;
}

wxString HostDeviceName(const kernel::HostDeviceChoice& choice) {
  return choice.name == kernel::kDefaultHostDevice
             ? _("Default")
             : wxString::FromUTF8(choice.name);
}

// What's selected for |device| and whether it's connected.
wxString HostDeviceLabel(kernel::HostDevice device,
                         const kernel::HostDeviceChoice& selected) {
  const wxString name = HostDeviceName(selected);
  if (device == kernel::HostDevice::kHeadsetOutput) {
    if (name.empty()) {
      return _("Output: None");
    }
    return wxString::Format(
        selected.connected ? _("Output: %s") : _("Output: %s (not connected)"),
        name);
  }
  if (device == kernel::HostDevice::kCamera) {
    if (name.empty()) {
      return _("Camera: None");
    }
    return wxString::Format(
        selected.connected ? _("Camera: %s") : _("Camera: %s (not connected)"),
        name);
  }
  if (name.empty()) {
    return _("Microphone: None");
  }
  return wxString::Format(selected.connected
                              ? _("Microphone: %s")
                              : _("Microphone: %s (not connected)"),
                          name);
}

// The Guide menu's name for |choice|.
std::string GuideHostDeviceName(const kernel::HostDeviceChoice& choice) {
  if (choice.name.empty()) {
    return "None";
  }
  if (choice.name == kernel::kDefaultHostDevice) {
    return "Default";
  }
  return choice.connected ? choice.name : choice.name + " (not connected)";
}

// About dialog with clickable links, which the stock wxAboutBox
// (plain-text description only) cannot render.
class AboutDialog : public wxGenericAboutDialog {
 public:
  AboutDialog(const wxAboutDialogInfo& info, wxWindow* parent) {
    Create(info, parent);
  }

 protected:
  void DoAddCustomControls() override {
    auto* parent = GetCustomControlParent();
    AddControl(new wxHyperlinkCtrl(parent, wxID_ANY,
                                   "https://github.com/has207/xenia-edge",
                                   "https://github.com/has207/xenia-edge"));
    AddText(wxString::Format(_("Branch: %s\nCommit: %s\nBuild Date: %s"),
                             XE_BUILD_BRANCH, XE_BUILD_COMMIT_SHORT,
                             XE_BUILD_DATE));
    AddText("\n");
    AddLinkedLine(_("Xenia is distributed under the %s"),
                  _("BSD 3-Clause License"),
                  "https://github.com/has207/xenia-edge/blob/edge/LICENSE");
    AddText("\n");
    AddLinkedLine(_("UI font: %s (SIL Open Font License 1.1)"),
                  _("Inter by Rasmus Andersson"), "https://rsms.me/inter/");
    AddLinkedLine(_("UI font: %s (SIL Open Font License 1.1)"),
                  _("M PLUS 1p by Coji Morishita"),
                  "https://mplusfonts.github.io/");
    AddLinkedLine(_("System font: %s (SIL Open Font License 1.1)"),
                  _("Pretendard by Kil Hyung-jin"),
                  "https://github.com/orioncactus/pretendard");
    AddLinkedLine(_("System font: %s (SIL Open Font License 1.1)"),
                  _("Noto Sans TC by Adobe"),
                  "https://fonts.google.com/noto/specimen/Noto+Sans+TC");
    AddLinkedLine(_("Icons by %s"), _("Icons8"), "https://icons8.com");
  }

 private:
  // Adds a line of text where the segment marked by %s is a link to url. The
  // %s keeps the surrounding sentence one translatable phrase so translators
  // can place the link wherever grammar requires.
  void AddLinkedLine(const wxString& format, const wxString& link_label,
                     const wxString& url) {
    auto* parent = GetCustomControlParent();
    auto* row = new wxPanel(parent, wxID_ANY);
    row->SetBackgroundColour(parent->GetBackgroundColour());
    auto* sizer = new wxBoxSizer(wxHORIZONTAL);
    const int link_pos = format.Find("%s");
    const wxString prefix = format.Left(link_pos);
    const wxString suffix = format.Mid(link_pos + 2);
    const auto flags = wxSizerFlags().Centre();
    if (!prefix.empty()) {
      sizer->Add(new wxStaticText(row, wxID_ANY, prefix), flags);
    }
    sizer->Add(new wxHyperlinkCtrl(row, wxID_ANY, link_label, url), flags);
    if (!suffix.empty()) {
      sizer->Add(new wxStaticText(row, wxID_ANY, suffix), flags);
    }
    row->SetSizerAndFit(sizer);
    AddControl(row);
  }
};

// Shows a message over whatever the window holds. ImGui dialogs draw in the
// render pane, which the game list hides.
void ShowWindowMessage(ui::Window* window, const wxString& caption,
                       const wxString& message, long icon) {
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window);
  if (!wx_window) {
    // wx dialogs need a GUI wxApp, even ones answered without being shown.
    LogUIElement("message box", caption.utf8_string(), message.utf8_string());
    return;
  }
  wxMessageBox(message, caption, wxOK | icon, wx_window->frame());
}

#ifdef XE_BUILD_VERSION
// False when GitHub can't be asked or its answer read.
bool FetchNewestAppRelease(const Emulator::Downloader& downloader,
                           std::optional<AppRelease>& newest) {
  std::vector<uint8_t> json;
  return downloader && downloader(std::string(kAppReleasesUrl), json) &&
         FindNewestAppRelease(
             std::string_view(reinterpret_cast<const char*>(json.data()),
                              json.size()),
             kAppReleaseAssetSuffix, newest);
}

// Any release is newer than a build whose number doesn't read as one.
bool IsNewerRelease(const std::optional<AppRelease>& release) {
  const auto current = ParseAppVersion(XE_BUILD_VERSION);
  return release && (!current || release->version > *current);
}
#endif
}  // namespace

using xe::kernel::HostDevice;
using xe::ui::FileDropEvent;
using xe::ui::KeyEvent;
using xe::ui::MenuItem;
using xe::ui::UIEvent;
using xe::ui::WxMenuItem;

using namespace xe::hid;
using namespace xe::gpu;

constexpr std::string_view kBaseTitle = "Xenia-edge";

EmulatorWindow::EmulatorWindow(Emulator* emulator,
                               ui::WindowedAppContext& app_context,
                               uint32_t width, uint32_t height)
    : emulator_(emulator),
      app_context_(app_context),
      window_listener_(*this),
      window_(ui::Window::Create(app_context, kBaseTitle, width, height)),
      imgui_drawer_(
          std::make_unique<ui::ImGuiDrawer>(window_.get(), kZOrderImGui)) {
  base_title_ = std::string(kBaseTitle) +
#ifdef DEBUG
#if _NO_DEBUG_HEAP == 1
                " DEBUG"
#else
                " CHECKED"
#endif
#endif
#ifdef XE_BUILD_VERSION
                " " XE_BUILD_VERSION;
#else
                " ("
#ifdef XE_BUILD_IS_PR
                "PR#" XE_BUILD_PR_NUMBER " - "
#endif
                XE_BUILD_BRANCH "@" XE_BUILD_COMMIT_SHORT " on " XE_BUILD_DATE
                ")";
#endif
}

std::unique_ptr<EmulatorWindow> EmulatorWindow::Create(
    Emulator* emulator, ui::WindowedAppContext& app_context, uint32_t width,
    uint32_t height) {
  assert_true(app_context.IsInUIThread());
  std::unique_ptr<EmulatorWindow> emulator_window(
      new EmulatorWindow(emulator, app_context, width, height));
  if (!emulator_window->Initialize()) {
    return nullptr;
  }
  return emulator_window;
}

EmulatorWindow::~EmulatorWindow() {
  library_fill_alive_->store(false);
  session_counts_.reset();

  // Stop the gamepad poll thread and wait for it to exit; it touches members of
  // this window and Thread::reset() does not join.
  gamepad_poll_running_ = false;
  if (gamepad_poll_thread_) {
    xe::threading::Wait(gamepad_poll_thread_.get());
    gamepad_poll_thread_.reset();
  }

  // Notify the ImGui drawer that the immediate drawer is being destroyed.
  ShutdownGraphicsSystemPresenterPainting();
}

ui::Presenter* EmulatorWindow::GetGraphicsSystemPresenter() const {
  gpu::GraphicsSystem* graphics_system = emulator_->graphics_system();
  return graphics_system ? graphics_system->presenter() : nullptr;
}

void EmulatorWindow::SetupGraphicsSystemPresenterPainting() {
  if (!window_) {
    return;
  }

  ui::Presenter* presenter = GetGraphicsSystemPresenter();
  // Skip if already wired — rebuilding mid-stream wedges Vulkan's swap chain.
  if (presenter && presenter_painting_ == presenter) {
    return;
  }

  ShutdownGraphicsSystemPresenterPainting();

  if (!presenter) {
    return;
  }

  ApplyDisplayConfigForCvars();

  window_->SetPresenter(presenter);
  presenter_painting_ = presenter;

  immediate_drawer_ =
      emulator_->graphics_system()->provider()->CreateImmediateDrawer();
  if (immediate_drawer_) {
    immediate_drawer_->SetPresenter(presenter);
    imgui_drawer_->SetPresenterAndImmediateDrawer(presenter,
                                                  immediate_drawer_.get());
    Profiler::SetUserIO(kZOrderProfiler, window_.get(), presenter,
                        immediate_drawer_.get());
  }
}

void EmulatorWindow::ShutdownGraphicsSystemPresenterPainting() {
  Profiler::SetUserIO(kZOrderProfiler, window_.get(), nullptr, nullptr);
  imgui_drawer_->SetPresenterAndImmediateDrawer(nullptr, nullptr);
  immediate_drawer_.reset();
  if (window_) {
    window_->SetPresenter(nullptr);
  }
  presenter_painting_ = nullptr;
}

void EmulatorWindow::PublishLibraryTitles() {
  std::vector<Emulator::LibraryTitle> titles;
  const auto indie_games_path =
      emulator_->kernel_state()->content_manager()->IndieGamesPath();
  for (const auto& entry : game_library_->entries()) {
    if (entry.paths.empty()) {
      continue;
    }
    auto path = entry.default_path().path;
    // The dashboard lists an installed indie package itself so a game also
    // added from elsewhere goes by the installed copy.
    if (entry.content_type == XContentType::kMarketplaceContent &&
        entry.paths.size() > 1) {
      for (const auto& other : entry.paths) {
        std::error_code ec;
        if (std::filesystem::equivalent(other.path.parent_path(),
                                        indie_games_path, ec)) {
          path = other.path;
          break;
        }
      }
    }
    titles.push_back({entry.title_id, entry.version, entry.name,
                      std::move(path), game_library_->IconPath(entry.key()),
                      game_library_->BoxArtPath(entry.key()),
                      entry.content_type});
  }
  emulator_->SetLibraryTitles(std::move(titles));
}

void EmulatorWindow::InitializeGameLibrary() {
  const auto library_root = emulator_->storage_root() / "library";

  game_library_ = std::make_unique<GameLibrary>(library_root);
  game_library_->set_language(
      XLanguageFromLocaleCode(ui::GetActiveLocaleCanonicalName()));
  game_library_->set_changed_callback([this]() { PublishLibraryTitles(); });
  game_library_->Load();
  AddInstalledIndieGamesToLibrary();

  // The files are read off the UI thread, and each result is recorded back on
  // it so the library is only ever changed from there.
  if (auto missing = game_library_->FindMissingFields(); !missing.empty()) {
    std::thread([missing = std::move(missing), alive = library_fill_alive_,
                 app_context = &app_context_, this]() {
      for (const auto& release : missing) {
        if (!alive->load(std::memory_order_relaxed)) {
          return;
        }
        auto info = GameLibrary::ReadMissingFields(release);
        if (!info) {
          continue;
        }
        app_context->CallInUIThread([alive, this, key = release.key,
                                     info = std::move(*info)]() {
          if (alive->load(std::memory_order_relaxed) &&
              game_library_->FillMissingFields(key, info) && game_list_panel_) {
            game_list_panel_->RefreshEntry(key);
          }
        });
      }
    }).detach();
  }

  // Load() identifies releases the library recorded before media ids were
  // kept, which separates any title that turned out to hold more than one.
  // That changes what the user sees, so say so once.
  const auto& split = game_library_->split_titles();
  if (!split.empty()) {
    wxArrayString names;
    for (const auto& name : split) {
      names.Add(wxString::FromUTF8(name));
    }
    const wxString message = wxString::Format(
        _("These games were found in more than one version, and each "
          "version now has its own entry in the list. Saves and updates "
          "belong to a single version, so they are kept apart.\n\n%s"),
        wxJoin(names, '\n'));
    // Deferred: this runs partway through OnEmulatorInitialized, and a modal
    // would hold the rest of startup behind it.
    app_context_.CallInUIThreadDeferred([this, message]() {
      ShowWindowMessage(window_.get(), _("Library updated"), message,
                        wxICON_INFORMATION);
    });
  }
}

void EmulatorWindow::AddLaunchedTitleToLibrary(uint32_t title_id,
                                               const std::string& name) {
  if (!game_library_) {
    return;
  }
  // XeFu runs an original Xbox game, which is listed as itself, from the file
  // it was opened from, with its executable's title image.
  if (title_id == kXeFuTitleId) {
    const auto& game = emulator_->xbox_game();
    if (!game) {
      return;
    }
    const auto key = RecordLaunchedDisc(game->title_id, game->title_name,
                                        emulator_->xbox_disc_path());
    std::error_code ec;
    if (key && !game->icon_png.empty() &&
        !std::filesystem::exists(game_library_->IconPath(*key), ec)) {
      game_library_->SetIcon(*key, game->icon_png);
    }
    return;
  }
  // The XNA title launcher runs an indie game, which is listed as itself from
  // its package. The launcher can't run without one so it isn't listed.
  if (title_id == kernel::kXN_2002) {
    if (const auto& game = emulator_->indie_game()) {
      RecordLaunchedDisc(game->title_id, game->name, game->package_path);
      SetIndieGameIcon(*game);
    }
    return;
  }
  // The disc's path belongs to the disc's own title, not the package's.
  if (!emulator_->last_launch_package().empty()) {
    return;
  }
  const auto key =
      RecordLaunchedDisc(title_id, name, emulator_->last_launch_path());
  if (!key) {
    return;
  }

  // Adopt the running title's icon if we have no art yet, the one from its SPA
  // that the window shows.
  std::error_code ec;
  if (title_id == 0 ||
      std::filesystem::exists(game_library_->IconPath(*key), ec)) {
    return;
  }
  auto* game_info = emulator_->game_info_database();
  if (!game_info || !game_info->IsValid()) {
    return;
  }
  auto icon = game_info->GetIcon();
  if (!icon.empty()) {
    game_library_->SetIcon(*key, icon);
  }
}

bool EmulatorWindow::AddInstalledIndieGamesToLibrary() {
  bool changed = false;
  while (const auto* launcher = game_library_->FindByTitle(kernel::kXN_2002)) {
    if (!game_library_->Remove(launcher->key())) {
      break;
    }
    changed = true;
  }
  // A listed package isn't read again, which for one kept as the package file
  // means mounting it.
  std::set<std::filesystem::path> listed;
  for (const auto& entry : game_library_->entries()) {
    if (entry.content_type == XContentType::kMarketplaceContent) {
      for (const auto& path : entry.paths) {
        listed.insert(path.path);
      }
    }
  }
  const auto root =
      emulator_->kernel_state()->content_manager()->IndieGamesPath();
  for (const auto& package : xe::filesystem::ListFiles(root)) {
    const auto path = package.path / package.name;
    if (listed.contains(path)) {
      continue;
    }
    const auto game = kernel::xam::ReadIndieGame(path);
    if (!game ||
        game_library_->FindByPath(game->title_id, game->package_path)) {
      continue;
    }
    if (game_library_->AddDisc(game->title_id, game->name,
                               game->package_path)) {
      SetIndieGameIcon(*game);
      changed = true;
    }
  }
  return changed;
}

void EmulatorWindow::SetIndieGameIcon(const kernel::xam::IndieGame& game) {
  const auto* entry =
      game_library_->FindByPath(game.title_id, game.package_path);
  std::error_code ec;
  if (!entry ||
      std::filesystem::exists(game_library_->IconPath(entry->key()), ec)) {
    return;
  }
  if (!game.icon.empty()) {
    game_library_->SetIcon(entry->key(), game.icon);
  }
}

std::optional<LibraryKey> EmulatorWindow::RecordLaunchedDisc(
    uint32_t title_id, const std::string& name,
    const std::filesystem::path& path) {
  game_library_->AddDisc(title_id, name, path);

  // AddDisc placed it, so ask the library which release holds it rather than
  // guessing. Nothing to point art or a default at if it declined the file,
  // and a made-up key would have us write a folder no entry lives in.
  const auto* entry = game_library_->FindByPath(title_id, path);
  if (!entry) {
    return std::nullopt;
  }
  const LibraryKey key = entry->key();
  // The disc we just booted becomes the default for next launch.
  game_library_->SetDefaultPath(key, path);
  // A launch from outside the list is a play all the same, which the profile
  // can't record for a title with several releases or for one XeFu runs.
  game_library_->MarkPlayed(key, std::time(nullptr));
  return key;
}

void EmulatorWindow::OnEmulatorInitialized() {
  // Ahead of the no-profile prompt, which is modal and offers to import games
  // right there. The import needs the library.
  InitializeGameLibrary();

  if (!emulator_->kernel_state()
           ->xam_state()
           ->profile_manager()
           ->GetAccountCount()) {
    ShowNoProfilePrompt();
  }

  // When a title launches outside of RunTitle (e.g. --target on the command
  // line, or a relaunch from the kernel), ApplyContentVisibility wouldn't
  // otherwise rerun. Hook on_launch to keep the render/list visibility in
  // sync with title state.
  emulator_->on_launch.AddListener(
      [this](uint32_t title_id, const std::string_view title_name) {
        app_context_.CallInUIThread(
            [this, title_id, name = std::string(title_name)]() {
              AddLaunchedTitleToLibrary(title_id, name);
              StartFrameRateTimer();
              UpdateTitle();
              ApplyContentVisibility();
              NoteMissingTitleUpdate(title_id);
            });
      });
  // Sign-in changes come from the title, the ImGui profiles menu and the wx
  // menu alike. Deferred, since the ImGui menu signs in while it draws.
  emulator_->on_signin_changed.AddListener([this]() {
    app_context_.CallInUIThreadDeferred([this]() {
      if (game_list_panel_ && !emulator_->is_title_open()) {
        game_list_panel_->Reload();
      }
      RefreshProfileMenu();
    });
  });
  emulator_->on_gamer_picture_changed.AddListener([this]() {
    app_context_.CallInUIThreadDeferred([this]() { RefreshProfileIcon(); });
  });
  emulator_->on_host_devices_changed.AddListener(
      [this, &app_context = app_context_, alive = library_fill_alive_]() {
        app_context.CallInUIThreadDeferred([this, alive]() {
          if (alive->load(std::memory_order_relaxed)) {
            RefreshDevicesMenu();
          }
        });
      });
  emulator_->on_live_connection_changed.AddListener([this]() {
    app_context_.CallInUIThreadDeferred([this]() { RefreshProfileMenu(); });
  });
  emulator_->on_relaunch_failed.AddListener([this]() {
    app_context_.CallInUIThread([this]() { OnLaunchFailed(); });
  });
  // The title's dialogs close while the threads waiting on them still run.
  emulator_->on_title_closing.AddListener([this]() {
    app_context_.CallInUIThreadSynchronous([this]() { ClearDialogs(); });
  });
  // The title's threads are gone, so it queues no notifications after this.
  // Its GPU is stopped too, which drops any shader report still to come.
  emulator_->on_before_shutdown.AddListener([this]() {
    app_context_.CallInUIThreadSynchronous([this]() {
      imgui_drawer_->ClearNotifications();
      initializing_shader_storage_ = false;
      compiling_shaders_ = false;
      if (compiling_shaders_hide_timer_) {
        compiling_shaders_hide_timer_->Stop();
      }
      if (frame_rate_timer_) {
        frame_rate_timer_->Stop();
      }
      UpdateTitle();
    });
  });

  window_->SetCursorVisibility(ui::Window::CursorVisibility::kAutoHidden);

  emulator_initialized_ = true;
  window_->SetMainMenuEnabled(true);
  RefreshProfileMenu();
  RefreshControllersMenu();
  RefreshDevicesMenu();
  // Live-refresh the Controllers menu on hotplug / auto-bind / detach.
  // Deferred — BindSlot fires this with input_system->lock_ held, and the
  // refresh path needs that lock to enumerate. CallInUIThread would run the
  // refresh synchronously from the same thread, deadlocking the spinlock.
  if (auto* is = emulator_->input_system()) {
    is->SetBindingsChangedCallback([this]() {
      if (window_) {
        window_->app_context().CallInUIThreadDeferred(
            [this]() { RefreshControllersMenu(); });
      }
    });
  }
  emulator_->set_disc_provider([this](uint32_t title_id) {
    std::vector<Emulator::TitleDisc> discs;
    if (game_library_) {
      // Every copy of the title: a swap prompt should offer the disc the user
      // has, not only the ones from the release that happens to be running.
      for (const auto& entry : game_library_->entries()) {
        if (entry.title_id != title_id) {
          continue;
        }
        for (const auto& p : entry.paths) {
          // The set's own numbering names each disc; nothing is stored.
          std::string label;
          if (p.disc_number) {
            label = fmt::format("Disc {}", p.disc_number);
          }
          discs.push_back({std::move(label), p.path});
        }
      }
    }
    return discs;
  });
  emulator_->set_disc_recorder(
      [this](uint32_t title_id, const std::filesystem::path& path) {
        if (game_library_) {
          game_library_->AddDisc(title_id, std::string(), path);
        }
      });
  // Now that the kernel is up and profiles are mounted, populate the list.
  if (game_list_panel_ && !emulator_->is_title_open()) {
    game_list_panel_->Reload();
  }
  if (game_list_panel_) {
    UpdateSessionCounts(game_list_panel_->IsShown());
  }
  // Skip when the game list is up — fullscreen is for the render surface.
  // Entering it activates the window.
  if (cvars::fullscreen && MayTakeFocus() &&
      (target_pending_launch_ || emulator_->is_title_open())) {
    SetFullscreen(true);
  }

  // Poll controllers for the guide button and game list navigation, which also
  // keeps SDL controller input pumped.
  if (cvars::hid == "sdl") {
    gamepad_poll_running_ = true;
    gamepad_poll_thread_ =
        threading::Thread::Create({}, [&] { PollGamepads(); });
    gamepad_poll_thread_->set_name("Gamepad Poll");
  }

  // Register callback for title-to-title launches from the kernel
  emulator_->set_on_launch_new_title(
      [this](const std::string& host_path, const std::string& launch_module,
             uint32_t launch_flags, const std::string& launch_data,
             const std::string& xbox_disc, const std::string& package,
             const std::string& back_uri) {
        XELOGI(
            "Launching new title: host_path={}, launch_module={}, flags={}, "
            "data_len={}, xbox_disc={}, package={}, back_uri={}",
            xe::strip_pii(host_path), launch_module, launch_flags,
            launch_data.length(), xe::strip_pii(xbox_disc), package, back_uri);

        std::vector<std::string> args;
        // Preserve return_to_ui through the title-to-title chain. The game list
        // gets it too, which keeps boot_to_dashboard from starting the
        // dashboard in its place.
        if (cvars::return_to_ui || host_path.empty()) {
          args.push_back("--return_to_ui=true");
        }
        // Preserve fullscreen state, except when returning to UI (no game).
        if (window_->IsFullscreen() && !host_path.empty()) {
          args.push_back("--fullscreen=true");
        }
        if (!launch_module.empty()) {
          args.push_back("--launch_module=" + launch_module);
        }
        if (launch_flags != 0) {
          args.push_back(fmt::format("--launch_flags={}", launch_flags));
        }
        if (!launch_data.empty()) {
          args.push_back("--launch_data=" + launch_data);
        }
        if (!xbox_disc.empty()) {
          args.push_back("--launch_xbox_disc=" + xbox_disc);
        }
        if (!package.empty()) {
          args.push_back("--launch_package=" + package);
        }
        if (!back_uri.empty()) {
          args.push_back("--launch_back_uri=" + back_uri);
        }
        // The exit may skip sending the last scores, and the new process loads
        // those kept.
        auto* kernel_state = emulator_->kernel_state();
        using kernel::xam::XamModule;
        if (auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex")) {
          xam->FinishLeaderboards();
        }
        if (!SpawnEmulatorProcess(args, host_path)) {
          return;
        }
        xe::FlushLog();
        std::thread([]() {
          std::this_thread::sleep_for(std::chrono::seconds(5));
          XELOGW("UI loop drain exceeded watchdog timeout, forcing exit");
          xe::FlushLog();
          std::_Exit(0);
        }).detach();
        // The title runs on into the exit, which deletes the window without
        // closing it, so the title's frames are cut off from the window first.
        // That comes after the quit has run what's queued and stopped taking
        // more, so nothing reattaches them.
        app_context_.CallInUIThreadDeferred([this]() {
          app_context_.QuitFromUIThread();
          ShutdownGraphicsSystemPresenterPainting();
        });
      });

  emulator_->set_on_exit_to_dashboard(
      [this]() { return StopTitleAndReturnHome(); });
  emulator_->set_on_power_off([this]() { return StopTitleAndReturnToList(); });

  // Register callback for disc swap to update title bar
  emulator_->set_on_disc_swap([this](uint8_t) {
    app_context_.CallInUIThread([this]() { UpdateTitle(); });
  });

  // The dashboard's open tray asks for a disc the way File > Open asks for a
  // title.
  emulator_->set_disc_picker([this]() { return PickTitleFile(); });

  // File > Close of a title in its own process starts a new one for the list.
  if (cvars::target.empty() && !cvars::return_to_ui &&
      !emulator_->is_title_open() && DashboardIsHome()) {
    StartDashboard();
  }
}

void EmulatorWindow::EmulatorWindowListener::OnClosing(ui::UIEvent& e) {
  emulator_window_.app_context_.QuitFromUIThread();
}

void EmulatorWindow::EmulatorWindowListener::OnFileDrop(ui::FileDropEvent& e) {
  emulator_window_.FileDrop(e.filename());
}

void EmulatorWindow::EmulatorWindowListener::OnResize(ui::UISetupEvent& e) {
  // Window size persistence is handled by wxWidgets' wxPersistenceManager in
  // window_wx.cc — no per-resize bookkeeping needed here.
}

void EmulatorWindow::EmulatorWindowListener::OnKeyDown(ui::KeyEvent& e) {
  emulator_window_.OnKeyDown(e);
}

void EmulatorWindow::EmulatorWindowListener::OnMouseDown(ui::MouseEvent& e) {
  emulator_window_.OnMouseDown(e);
}

void EmulatorWindow::EmulatorWindowListener::OnMouseUp(ui::MouseEvent& e) {
  emulator_window_.OnMouseUp(e);
}

void EmulatorWindow::EmulatorWindowListener::OnMouseDoubleClick(
    ui::MouseEvent& e) {
  emulator_window_.OnMouseDoubleClick(e);
}

void EmulatorWindow::EmulatorWindowListener::OnMouseMove(ui::MouseEvent& e) {
  emulator_window_.OnMouseMove(e);
}

void EmulatorWindow::EmulatorWindowListener::OnMouseWheel(ui::MouseEvent& e) {
  emulator_window_.OnMouseWheel(e);
}

void EmulatorWindow::EmulatorWindowListener::OnLostFocus(ui::UISetupEvent& e) {
  // A release made while unfocused isn't seen.
  if (kernel::xam::DashMouse* dash_mouse = emulator_window_.GetDashMouse()) {
    dash_mouse->Cancel();
  }
}

void EmulatorWindow::EmulatorWindowListener::OnUsbDeviceChanged(
    bool is_arrival) {
  if (!emulator_window_.emulator()) {
    return;
  }
  if (!emulator_window_.emulator()->input_system()) {
    return;
  }
  auto* portal = emulator_window_.emulator()->input_system()->GetPortal();
  if (!portal) {
    return;
  }
  if (is_arrival) {
    portal->OnDeviceArrival();
  } else {
    portal->OnDeviceRemoval();
  }
}

bool EmulatorWindow::Initialize() {
  window_->AddListener(&window_listener_);
  window_->AddInputListener(&window_listener_, kZOrderEmulatorWindowInput);

  // FIXME: This code is really messy.
  if (dynamic_cast<ui::WxWindow*>(window_.get())) {
    if (auto* config = wxConfigBase::Get()) {
      bool persisted = true;
      if (config->Read("/ui/show_toolbar", &persisted)) {
        show_toolbar_ = persisted;
      }
    }

    auto main_menu = WxMenuItem::Create(MenuItem::Type::kNormal);

    auto file_menu = WxMenuItem::Create(MenuItem::Type::kPopup, _("&File"));
    {
      auto open_item =
          WxMenuItem::Create(MenuItem::Type::kString, _("&Open..."), "Ctrl+O",
                             std::bind(&EmulatorWindow::FileOpen, this));
      file_open_menu_item_ = open_item.get();
      file_menu->AddChild(std::move(open_item));
      auto start_dashboard_item =
          WxMenuItem::Create(MenuItem::Type::kString, _("Start Dashboard"),
                             std::bind(&EmulatorWindow::StartDashboard, this));
      file_start_dashboard_menu_item_ = start_dashboard_item.get();
      file_menu->AddChild(std::move(start_dashboard_item));
      auto add_games_item =
          WxMenuItem::Create(MenuItem::Type::kString, _("&Add Games..."),
                             std::bind(&EmulatorWindow::FileAddGames, this));
      file_add_games_menu_item_ = add_games_item.get();
      file_menu->AddChild(std::move(add_games_item));
      auto stop_item =
          WxMenuItem::Create(MenuItem::Type::kString, _("&Stop Game"),
                             std::bind(&EmulatorWindow::FileClose, this));
      file_stop_menu_item_ = stop_item.get();
      file_menu->AddChild(std::move(stop_item));
      file_menu->AddChild(WxMenuItem::Create(MenuItem::Type::kSeparator));
      file_menu->AddChild(WxMenuItem::Create(
          MenuItem::Type::kString, _("Show content directory..."),
          std::bind(&EmulatorWindow::ShowContentDirectory, this)));
      file_menu->AddChild(WxMenuItem::Create(MenuItem::Type::kSeparator));
      file_menu->AddChild(
          WxMenuItem::Create(MenuItem::Type::kString, _("E&xit"), "Alt+F4",
                             [this]() { window_->RequestClose(); }));
    }
    main_menu->AddChild(std::move(file_menu));

    // Profile Menu
    auto profile_menu =
        WxMenuItem::Create(MenuItem::Type::kPopup, _("&Profile"));
    profile_menu_ = profile_menu.get();
    main_menu->AddChild(std::move(profile_menu));

    // Configuration menu — built from the live cvar registry so platform-only
    // categories (Win32, Linux, MacOS, …) only surface where their cvars are
    // actually compiled in.
    auto config_menu =
        WxMenuItem::Create(MenuItem::Type::kPopup, _("&Configuration"));
    config_menu->AddChild(
        WxMenuItem::Create(MenuItem::Type::kString, _("&Main"), "",
                           [this]() { ShowQuickSettings(); }));
    config_menu->AddChild(WxMenuItem::Create(MenuItem::Type::kSeparator));
    if (cvar::ConfigVars) {
      std::set<std::string> categories;
      for (const auto& [name, var] : *cvar::ConfigVars) {
        if (var->is_transient()) {
          continue;
        }
        if (var->category() == "Config") {
          continue;
        }
        if (!var->category().empty()) {
          categories.insert(var->category());
        }
      }
      for (const auto& category : categories) {
        std::string cat_copy = category;
        config_menu->AddChild(MenuItem::Create(
            MenuItem::Type::kString, category, "",
            [this, cat_copy]() { OpenConfigDialog(cat_copy); }));
      }
    }
    config_menu_ = config_menu.get();
    main_menu->AddChild(std::move(config_menu));

    // View menu — toggles for chrome the user can hide.
    auto view_menu = WxMenuItem::Create(MenuItem::Type::kPopup, _("&View"));
    {
      auto show_toolbar_item = WxMenuItem::CreateCheck(
          _("Show &Toolbar"), show_toolbar_,
          [this](bool checked) { SetToolbarVisible(checked); });
      view_show_toolbar_item_ = show_toolbar_item.get();
      view_menu->AddChild(std::move(show_toolbar_item));
    }
    main_menu->AddChild(std::move(view_menu));

    // In-game volume overlay; enabled only while a title is running.
    auto audio_menu = WxMenuItem::Create(MenuItem::Type::kPopup, _("&Audio"));
    {
      audio_menu->AddChild(
          WxMenuItem::Create(MenuItem::Type::kString, _("&Volume"), "",
                             [this]() { ToggleAudioDialog(); }));
    }
    audio_menu_ = audio_menu.get();
    main_menu->AddChild(std::move(audio_menu));

    // Controllers Menu
    auto controllers_menu =
        WxMenuItem::Create(MenuItem::Type::kPopup, _("C&ontrollers"));
    controllers_menu_ = controllers_menu.get();
    main_menu->AddChild(std::move(controllers_menu));

    // Devices menu, filled in once the emulator is initialized.
    auto devices_menu =
        WxMenuItem::Create(MenuItem::Type::kPopup, _("&Devices"));
    devices_menu_ = devices_menu.get();
    wxMenu* devices_wx_menu =
        static_cast<WxMenuItem*>(devices_menu_)->GetMenu();
    devices_wx_menu->Bind(
        wxEVT_MENU_OPEN, [this, devices_wx_menu](wxMenuEvent& event) {
          event.Skip();
          // Submenus pass their events on to this menu.
          if (event.GetMenu() == devices_wx_menu && emulator_initialized_) {
            emulator_->host_devices()->RescanCameras();
            RefreshDevicesMenu();
          }
        });
    main_menu->AddChild(std::move(devices_menu));

    // Tools menu.
    auto tools_menu = WxMenuItem::Create(MenuItem::Type::kPopup, _("&Tools"));
    {
      tools_menu->AddChild(
          WxMenuItem::Create(MenuItem::Type::kString, _("&Install Content..."),
                             std::bind(&EmulatorWindow::InstallContent, this)));
      auto system_files_menu =
          WxMenuItem::Create(MenuItem::Type::kPopup, _("Install System Files"));
      system_files_menu->AddChild(WxMenuItem::Create(
          MenuItem::Type::kString, _("Download && Install..."),
          std::bind(&EmulatorWindow::DownloadSystemFiles, this)));
      system_files_menu->AddChild(WxMenuItem::Create(
          MenuItem::Type::kString, _("Select File..."),
          std::bind(&EmulatorWindow::SelectSystemFiles, this)));
      tools_menu->AddChild(std::move(system_files_menu));
      tools_menu->AddChild(WxMenuItem::Create(
          MenuItem::Type::kString, _("Download Cover Art..."),
          std::bind(&EmulatorWindow::DownloadCoverArt, this)));
#ifdef XE_BUILD_VERSION
      tools_menu->AddChild(WxMenuItem::Create(
          MenuItem::Type::kString, _("Check for Updates..."),
          std::bind(&EmulatorWindow::CheckForAppUpdate, this)));
#endif
    }
    tools_menu_ = tools_menu.get();
    main_menu->AddChild(std::move(tools_menu));

    // Help menu.
    auto help_menu = WxMenuItem::Create(MenuItem::Type::kPopup, _("&Help"));
    {
      help_menu->AddChild(
          WxMenuItem::Create(MenuItem::Type::kString, _("FA&Q..."),
                             std::bind(&EmulatorWindow::ShowFAQ, this)));
      help_menu->AddChild(WxMenuItem::Create(MenuItem::Type::kSeparator));
      help_menu->AddChild(WxMenuItem::Create(
          MenuItem::Type::kString, _("&Live sessions..."),
          std::bind(&EmulatorWindow::ShowLiveSessions, this)));
      help_menu->AddChild(WxMenuItem::Create(MenuItem::Type::kSeparator));
      help_menu->AddChild(
          WxMenuItem::Create(MenuItem::Type::kString, _("&About..."),
                             std::bind(&EmulatorWindow::ShowAbout, this)));
    }
    main_menu->AddChild(std::move(help_menu));

    window_->SetMainMenu(std::move(main_menu));

    window_->SetMainMenuEnabled(false);
  }

  UpdateTitle();

  if (!window_->Open()) {
    XELOGE("Failed to open the platform window");
    return false;
  }

  if (auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get())) {
    auto* frame = wx_window->frame();
    auto* aui = wx_window->aui_manager();
    if (frame && aui) {
      const bool light_theme = !wxSystemSettings::GetAppearance().IsDark();
      auto load_bundle = [light_theme](const unsigned char* data, size_t size,
                                       int target = kToolbarIconSize) {
        wxMemoryInputStream stream(data, size);
        wxImage image(stream);
        if (light_theme && image.IsOk()) {
          // Toolbar icons are designed for dark backgrounds — invert RGB so
          // they read against a light system theme.
          unsigned char* rgb = image.GetData();
          const size_t pixels =
              static_cast<size_t>(image.GetWidth()) * image.GetHeight();
          for (size_t i = 0; i < pixels * 3; ++i) {
            rgb[i] = static_cast<unsigned char>(255 - rgb[i]);
          }
        }
        if (image.IsOk() &&
            (image.GetWidth() != target || image.GetHeight() != target)) {
          image.Rescale(target, target, wxIMAGE_QUALITY_HIGH);
        }
        return wxBitmapBundle::FromBitmap(wxBitmap(image));
      };
      auto* toolbar =
          new wxAuiToolBar(frame, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                           wxAUI_TB_HORIZONTAL | wxAUI_TB_PLAIN_BACKGROUND);
      toolbar->SetToolBitmapSize(wxSize(kToolbarIconSize, kToolbarIconSize));
      toolbar->SetGripperVisible(false);
      toolbar->SetOverflowVisible(false);
      wx_toolbar_state_ = std::make_unique<WxToolbarState>();
      wx_toolbar_state_->open_bundle =
          load_bundle(ui::embedded_icons::icons8_opened_folder_96_png_data,
                      ui::embedded_icons::icons8_opened_folder_96_png_size);
      wx_toolbar_state_->back_bundle =
          load_bundle(ui::embedded_icons::icons8_back_96_png_data,
                      ui::embedded_icons::icons8_back_96_png_size);
      toolbar->AddTool(kToolIdOpenBack, _("Open"),
                       wx_toolbar_state_->open_bundle, _("Open a title"));
      auto settings_bundle =
          load_bundle(ui::embedded_icons::icons8_settings_96_png_data,
                      ui::embedded_icons::icons8_settings_96_png_size);
      toolbar->AddTool(kToolIdSettings, _("Settings"), settings_bundle,
                       _("Settings"));
      wx_toolbar_state_->audio_no_bundle = load_bundle(
          ui::embedded_icons::icons8_no_audio_96_png_data,
          ui::embedded_icons::icons8_no_audio_96_png_size, kAudioIconSize);
      wx_toolbar_state_->audio_low_bundle = load_bundle(
          ui::embedded_icons::icons8_low_audio_96_png_data,
          ui::embedded_icons::icons8_low_audio_96_png_size, kAudioIconSize);
      wx_toolbar_state_->audio_mid_bundle = load_bundle(
          ui::embedded_icons::icons8_mid_audio_96_png_data,
          ui::embedded_icons::icons8_mid_audio_96_png_size, kAudioIconSize);
      wx_toolbar_state_->audio_full_bundle = load_bundle(
          ui::embedded_icons::icons8_audio_96_png_data,
          ui::embedded_icons::icons8_audio_96_png_size, kAudioIconSize);
      // Group the icon + slider so they read as one volume control;
      // wxAuiToolBar's per-item packing would otherwise space them too far
      // apart. wxControl (not wxPanel) since AddControl wants a wxControl.
      auto* audio_group = new wxControl(toolbar, wxID_ANY, wxDefaultPosition,
                                        wxDefaultSize, wxBORDER_NONE);
      // Own the background paint to avoid the default white erase flashing
      // during toolbar relayouts.
      audio_group->SetBackgroundColour(toolbar->GetBackgroundColour());
      audio_group->SetBackgroundStyle(wxBG_STYLE_PAINT);
      audio_group->Bind(wxEVT_ERASE_BACKGROUND, [](wxEraseEvent&) {});
      audio_group->Bind(wxEVT_PAINT, [audio_group](wxPaintEvent&) {
        wxPaintDC dc(audio_group);
        dc.SetBackground(wxBrush(audio_group->GetBackgroundColour()));
        dc.Clear();
      });
      audio_group->SetDoubleBuffered(true);
      auto* audio_sizer = new wxBoxSizer(wxHORIZONTAL);
      wx_toolbar_state_->audio_icon = new wxStaticBitmap(
          audio_group, wxID_ANY, wx_toolbar_state_->audio_no_bundle);
      wx_toolbar_state_->audio_icon->SetToolTip(_("Mute"));
      wx_toolbar_state_->audio_icon->SetCursor(wxCursor(wxCURSOR_HAND));
      wx_toolbar_state_->audio_icon->Bind(
          wxEVT_LEFT_DOWN, [this](wxMouseEvent&) { ToggleMute(); });
      audio_sizer->Add(wx_toolbar_state_->audio_icon, 0,
                       wxALIGN_CENTER_VERTICAL);
      wx_toolbar_state_->audio_slider = new wxSlider(
          audio_group, wxID_ANY,
          static_cast<int>(cvars::volume > 100 ? 100 : cvars::volume), 0, 100,
          wxDefaultPosition, wxSize(120, -1));
      wx_toolbar_state_->audio_slider->SetToolTip(_("Volume"));
#if XE_PLATFORM_WIN32
      // Strip Win10+ theming — the blue accent fill clashes with the flat
      // toolbar palette; classic gray track fits better.
      SetWindowTheme(
          static_cast<HWND>(wx_toolbar_state_->audio_slider->GetHandle()), L"",
          L"");
#endif
      audio_sizer->Add(wx_toolbar_state_->audio_slider, 0,
                       wxALIGN_CENTER_VERTICAL);
      audio_group->SetSizerAndFit(audio_sizer);
      toolbar->AddControl(audio_group);
      wx_toolbar_state_->microphone_bundle =
          load_bundle(ui::embedded_icons::icons8_mic_96_png_data,
                      ui::embedded_icons::icons8_mic_96_png_size);
      wx_toolbar_state_->microphone_off_bundle =
          load_bundle(ui::embedded_icons::icons8_mic_mute_96_png_data,
                      ui::embedded_icons::icons8_mic_mute_96_png_size);
      toolbar->AddTool(kToolIdMicrophone, _("Microphone"),
                       wx_toolbar_state_->microphone_off_bundle,
                       _("Microphone"));
      wx_toolbar_state_->camera_bundle =
          load_bundle(ui::embedded_icons::webcam_96_png_data,
                      ui::embedded_icons::webcam_96_png_size);
      wx_toolbar_state_->camera_off_bundle =
          load_bundle(ui::embedded_icons::webcam_off_96_png_data,
                      ui::embedded_icons::webcam_off_96_png_size);
      toolbar->AddTool(kToolIdCamera, _("Camera"),
                       wx_toolbar_state_->camera_off_bundle, _("Camera"));
      wx_toolbar_state_->controller_gamepad_bundle =
          load_bundle(ui::embedded_icons::icons8_game_controller_96_png_data,
                      ui::embedded_icons::icons8_game_controller_96_png_size);
      wx_toolbar_state_->controller_wheel_bundle =
          load_bundle(ui::embedded_icons::icons8_steering_wheel_96_png_data,
                      ui::embedded_icons::icons8_steering_wheel_96_png_size);
      wx_toolbar_state_->controller_guitar_bundle =
          load_bundle(ui::embedded_icons::icons8_guitar_96_png_data,
                      ui::embedded_icons::icons8_guitar_96_png_size);
      wx_toolbar_state_->controller_drum_bundle =
          load_bundle(ui::embedded_icons::icons8_drum_set_96_png_data,
                      ui::embedded_icons::icons8_drum_set_96_png_size);
      wx_toolbar_state_->controller_keyboard_bundle =
          load_bundle(ui::embedded_icons::icons8_keyboard_96_png_data,
                      ui::embedded_icons::icons8_keyboard_96_png_size);
      wx_toolbar_state_->controller_arcade_stick_bundle =
          load_bundle(ui::embedded_icons::arcade_stick_png_data,
                      ui::embedded_icons::arcade_stick_png_size);
      wx_toolbar_state_->controller_flight_stick_bundle =
          load_bundle(ui::embedded_icons::flight_stick_png_data,
                      ui::embedded_icons::flight_stick_png_size);
      wx_toolbar_state_->controller_dance_pad_bundle =
          load_bundle(ui::embedded_icons::dance_pad_png_data,
                      ui::embedded_icons::dance_pad_png_size);
      // A fully-transparent placeholder so empty slots reserve space but
      // don't draw an icon.
      {
        wxImage empty(kToolbarIconSize, kToolbarIconSize);
        empty.InitAlpha();
        std::memset(empty.GetAlpha(), 0, kToolbarIconSize * kToolbarIconSize);
        wx_toolbar_state_->controller_empty_bundle =
            wxBitmapBundle::FromBitmap(wxBitmap(empty));
      }
      // Reserve four controller slots before the stretch spacer.
      // They start disabled (and invisible via the transparent bundle) until
      // RefreshControllerToolbar enables the bound ones.
      for (int slot = 0; slot < XUserMaxUserCount; ++slot) {
        toolbar->AddTool(kToolIdControllerBase + slot, wxEmptyString,
                         wx_toolbar_state_->controller_empty_bundle,
                         wxEmptyString);
        toolbar->EnableTool(kToolIdControllerBase + slot, false);
      }
      toolbar->AddStretchSpacer(1);
      wx_toolbar_state_->profile_default_bundle =
          load_bundle(ui::embedded_icons::icons8_user_96_png_data,
                      ui::embedded_icons::icons8_user_96_png_size);
      wx_toolbar_state_->profile_label = new wxStaticText(
          toolbar, wxID_ANY, _("Not logged in"), wxDefaultPosition,
          wxSize(160, -1), wxALIGN_RIGHT | wxST_NO_AUTORESIZE);
      toolbar->AddControl(wx_toolbar_state_->profile_label);
      toolbar->AddTool(kToolIdProfile, _("Profile"),
                       wx_toolbar_state_->profile_default_bundle, _("Profile"));
      toolbar->Realize();
      wx_toolbar_state_->toolbar = toolbar;
      aui->AddPane(toolbar, wxAuiPaneInfo()
                                .Name("toolbar")
                                .Top()
                                .ToolbarPane()
                                .PaneBorder(false)
                                .CaptionVisible(false)
                                .Gripper(false)
                                .CloseButton(false)
                                .DockFixed()
                                .Show(show_toolbar_));
      frame->Bind(
          wxEVT_TOOL,
          [this](wxCommandEvent&) {
            if (emulator_->is_title_open()) {
              ConfirmReturn();
            } else {
              FileOpen();
            }
          },
          kToolIdOpenBack);
      frame->Bind(
          wxEVT_TOOL,
          [this](wxCommandEvent&) {
            // Editing global cvars while a title is running can't take effect
            // until relaunch, so during gameplay the button doubles as the
            // guide button (in-game context menu).
            if (emulator_->is_title_open()) {
              ToggleContextMenu(false);
            } else {
              ShowQuickSettings();
            }
          },
          kToolIdSettings);
      wx_toolbar_state_->audio_slider->Bind(
          wxEVT_SLIDER, [this](wxCommandEvent&) {
            if (!wx_toolbar_state_ || !wx_toolbar_state_->audio_slider) {
              return;
            }
            apu::SetVolumePersistent(static_cast<uint32_t>(
                wx_toolbar_state_->audio_slider->GetValue()));
            RefreshAudioIcon();
          });
      // Save on settle, not every drag tick; THUMBRELEASE covers mouse,
      // SCROLL_CHANGED covers keyboard + track-click on Windows.
      auto save_volume = [](wxScrollEvent&) { config::SaveConfig(); };
      wx_toolbar_state_->audio_slider->Bind(wxEVT_SCROLL_THUMBRELEASE,
                                            save_volume);
      wx_toolbar_state_->audio_slider->Bind(wxEVT_SCROLL_CHANGED, save_volume);
      for (const auto& [tool_id, device] :
           {std::pair(kToolIdMicrophone, HostDevice::kUsbMicrophone),
            std::pair(kToolIdCamera, HostDevice::kCamera)}) {
        frame->Bind(
            wxEVT_TOOL,
            [this, tool_id, device](wxCommandEvent&) {
              ShowHostDevicePopupMenu(tool_id, device);
            },
            tool_id);
        toolbar->Bind(
            wxEVT_AUITOOLBAR_RIGHT_CLICK,
            [this, tool_id, device](wxAuiToolBarEvent&) {
              ShowHostDevicePopupMenu(tool_id, device);
            },
            tool_id);
      }
      frame->Bind(
          wxEVT_TOOL, [this](wxCommandEvent&) { ShowProfilePopupMenu(); },
          kToolIdProfile);
      toolbar->Bind(
          wxEVT_AUITOOLBAR_RIGHT_CLICK,
          [this](wxAuiToolBarEvent&) { ShowProfilePopupMenu(); },
          kToolIdProfile);
      // Any controller-icon click pops the same menu as the bar entry.
      for (int slot = 0; slot < XUserMaxUserCount; ++slot) {
        frame->Bind(
            wxEVT_TOOL, [this](wxCommandEvent&) { ShowControllersPopupMenu(); },
            kToolIdControllerBase + slot);
        toolbar->Bind(
            wxEVT_AUITOOLBAR_RIGHT_CLICK,
            [this](wxAuiToolBarEvent&) { ShowControllersPopupMenu(); },
            kToolIdControllerBase + slot);
      }

      // Frame-level Ctrl+O catches the shortcut even when a child control
      // (game list, search box) has focus and would otherwise eat the key.
      frame->Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& event) {
        if (event.GetKeyCode() == 'O' && event.ControlDown() &&
            !event.AltDown() && !emulator_->is_title_open()) {
          FileOpen();
          return;
        }
        event.Skip();
      });

      // Lock the frame to the correct size before introducing the second
      // center pane (game list); render is the only center pane right now,
      // so its measured size is accurate for the grow calculation.
      aui->Update();
      wx_window->EnsureInitialRenderSurfaceSize();

      // Game list shares the center area with the render surface; only one is
      // visible at a time, controlled by ApplyContentVisibility().
      game_list_panel_ = new GameListPanel(frame, this);
      game_list_panel_->SetLaunchCallback(
          [this](const std::filesystem::path& path) { RunTitle(path); });
      // Added hidden, since showing both center panes at once moves one off
      // dock position 0 and wx then ignores Show() on it.
      aui->AddPane(game_list_panel_,
                   wxAuiPaneInfo().Name("game_list").CenterPane().Hide());
      aui->Update();
      wx_window->SetContentVisibilityCallback(
          [this]() { ApplyContentVisibility(); });
      target_pending_launch_ = !cvars::target.empty();
      // Processes a running xenia starts belong to a session already told.
      if (cvars::show_network_notice && !cvars::log_append &&
          !xe::IsUnattended()) {
        network_notice_ = NetworkNotice::kPending;
      }
      default_logical_width_ = window_->GetDesiredLogicalWidth();
      default_logical_height_ = window_->GetDesiredLogicalHeight();
      ApplyContentVisibility();
    }
  }

  Profiler::SetUserIO(kZOrderProfiler, window_.get(), nullptr, nullptr);

  return true;
}

const char* EmulatorWindow::GetCvarValueForSwapPostEffect(
    gpu::CommandProcessor::SwapPostEffect effect) {
  switch (effect) {
    case gpu::CommandProcessor::SwapPostEffect::kFxaa:
      return "fxaa";
    case gpu::CommandProcessor::SwapPostEffect::kFxaaExtreme:
      return "fxaa_extreme";
    default:
      return "";
  }
}

gpu::CommandProcessor::SwapPostEffect
EmulatorWindow::GetSwapPostEffectForCvarValue(const std::string& cvar_value) {
  if (cvar_value == GetCvarValueForSwapPostEffect(
                        gpu::CommandProcessor::SwapPostEffect::kFxaa)) {
    return gpu::CommandProcessor::SwapPostEffect::kFxaa;
  }
  if (cvar_value == GetCvarValueForSwapPostEffect(
                        gpu::CommandProcessor::SwapPostEffect::kFxaaExtreme)) {
    return gpu::CommandProcessor::SwapPostEffect::kFxaaExtreme;
  }
  return gpu::CommandProcessor::SwapPostEffect::kNone;
}

const char* EmulatorWindow::GetCvarValueForGuestOutputPaintEffect(
    ui::Presenter::GuestOutputPaintConfig::Effect effect) {
  switch (effect) {
    case ui::Presenter::GuestOutputPaintConfig::Effect::kCas:
      return "cas";
    case ui::Presenter::GuestOutputPaintConfig::Effect::kFsr:
      return "fsr";
    default:
      return "";
  }
}

ui::Presenter::GuestOutputPaintConfig::Effect
EmulatorWindow::GetGuestOutputPaintEffectForCvarValue(
    const std::string& cvar_value) {
  if (cvar_value == GetCvarValueForGuestOutputPaintEffect(
                        ui::Presenter::GuestOutputPaintConfig::Effect::kCas)) {
    return ui::Presenter::GuestOutputPaintConfig::Effect::kCas;
  }
  if (cvar_value == GetCvarValueForGuestOutputPaintEffect(
                        ui::Presenter::GuestOutputPaintConfig::Effect::kFsr)) {
    return ui::Presenter::GuestOutputPaintConfig::Effect::kFsr;
  }
  return ui::Presenter::GuestOutputPaintConfig::Effect::kBilinear;
}

ui::Presenter::GuestOutputPaintConfig
EmulatorWindow::GetGuestOutputPaintConfigForCvars() {
  ui::Presenter::GuestOutputPaintConfig paint_config;
  paint_config.SetAllowOverscanCutoff(true);
  paint_config.SetEffect(GetGuestOutputPaintEffectForCvarValue(
      cvars::postprocess_scaling_and_sharpening));
  paint_config.SetCasAdditionalSharpness(
      float(cvars::postprocess_ffx_cas_additional_sharpness));
  paint_config.SetFsrMaxUpsamplingPasses(
      cvars::postprocess_ffx_fsr_max_upsampling_passes);
  paint_config.SetFsrSharpnessReduction(
      float(cvars::postprocess_ffx_fsr_sharpness_reduction));
  paint_config.SetDither(cvars::postprocess_dither);
  return paint_config;
}

void EmulatorWindow::ApplyDisplayConfigForCvars() {
  gpu::GraphicsSystem* graphics_system = emulator_->graphics_system();
  if (!graphics_system) {
    return;
  }

  gpu::CommandProcessor* command_processor =
      graphics_system->command_processor();
  if (command_processor) {
    command_processor->SetDesiredSwapPostEffect(
        GetSwapPostEffectForCvarValue(cvars::postprocess_antialiasing));
  }

  ui::Presenter* presenter = graphics_system->presenter();
  if (presenter) {
    presenter->SetGuestOutputPaintConfigFromUIThread(
        GetGuestOutputPaintConfigForCvars());
  }
}

void EmulatorWindow::UpdateAntiAliasingCvar(
    gpu::CommandProcessor::SwapPostEffect effect) {
  if (GetSwapPostEffectForCvarValue(cvars::postprocess_antialiasing) !=
      effect) {
    OVERRIDE_PERSIST_string(postprocess_antialiasing,
                            GetCvarValueForSwapPostEffect(effect));
  }
}

void EmulatorWindow::UpdateScalingAndSharpeningCvar(
    ui::Presenter::GuestOutputPaintConfig::Effect effect) {
  auto cvars_config = GetGuestOutputPaintConfigForCvars();
  if (cvars_config.GetEffect() != effect) {
    OVERRIDE_PERSIST_string(postprocess_scaling_and_sharpening,
                            GetCvarValueForGuestOutputPaintEffect(effect));
  }
}

void EmulatorWindow::UpdateFsrSharpnessCvar(float value) {
  auto cvars_config = GetGuestOutputPaintConfigForCvars();
  if (cvars_config.GetFsrSharpnessReduction() != value) {
    OVERRIDE_PERSIST_double(postprocess_ffx_fsr_sharpness_reduction, value);
  }
}

void EmulatorWindow::UpdateCasSharpnessCvar(float value) {
  auto cvars_config = GetGuestOutputPaintConfigForCvars();
  if (cvars_config.GetCasAdditionalSharpness() != value) {
    OVERRIDE_PERSIST_double(postprocess_ffx_cas_additional_sharpness, value);
  }
}

void EmulatorWindow::UpdateDitherCvar(bool value) {
  auto cvars_config = GetGuestOutputPaintConfigForCvars();
  if (cvars_config.GetDither() != value) {
    OVERRIDE_PERSIST_bool(postprocess_dither, value);
  }
}

void EmulatorWindow::UpdateFsrMaxUpsamplingPassesCvar(uint32_t value) {
  auto cvars_config = GetGuestOutputPaintConfigForCvars();
  if (cvars_config.GetFsrMaxUpsamplingPasses() != value) {
    OVERRIDE_PERSIST_uint32(postprocess_ffx_fsr_max_upsampling_passes, value);
  }
}

void EmulatorWindow::OnKeyDown(ui::KeyEvent& e) {
  if (!emulator_initialized_) {
    return;
  }

  // A held hotkey acts once and its repeats are swallowed with it.
  if (e.prev_state()) {
    if (hotkeys_down_.count(e.virtual_key())) {
      e.set_handled(true);
    }
    return;
  }
  hotkeys_down_.erase(e.virtual_key());

  switch (e.virtual_key()) {
    case ui::VirtualKey::kO: {
      if (!e.is_ctrl_pressed() || emulator_->is_title_open()) {
        return;
      }
      FileOpen();
    } break;
    case ui::VirtualKey::kMultiply: {
      CpuTimeScalarReset();
    } break;
    case ui::VirtualKey::kSubtract: {
      CpuTimeScalarSetHalf();
    } break;
    case ui::VirtualKey::kAdd: {
      CpuTimeScalarSetDouble();
    } break;

    case ui::VirtualKey::kF3: {
      Profiler::ToggleDisplay();
    } break;

    case ui::VirtualKey::kF4: {
      GpuTraceFrame();
    } break;
    case ui::VirtualKey::kF5: {
      GpuClearCaches();
    } break;

    case ui::VirtualKey::kF6: {
      ToggleDisplayConfigDialog();
    } break;
    case ui::VirtualKey::kF7: {
      TogglePerformanceTuningDialog();
    } break;
    case ui::VirtualKey::kF8: {
      ToggleDebugSettingsDialog();
    } break;
    case ui::VirtualKey::kF11: {
      ToggleFullscreen();
    } break;
    case ui::VirtualKey::kF12: {
      TakeScreenshot();
    } break;

    case ui::VirtualKey::kEscape: {
      // In game and while one loads, Esc toggles the context menu, which offers
      // leaving fullscreen. Other open dialogs keep Esc to cancel.
      if (target_pending_launch_ || emulator_->is_title_open()) {
        if (!context_menu_ && HasOpenDialogs()) {
          return;
        }
        ToggleContextMenu(false);
        break;
      }
      // Allow users to escape fullscreen (but not enter it).
      if (!window_->IsFullscreen()) {
        return;
      }
      SetFullscreen(false);
    } break;

    case ui::VirtualKey::kCancel: {
      CpuBreakIntoHostDebugger();
    } break;

    default:
      return;
  }

  hotkeys_down_.insert(e.virtual_key());
  e.set_handled(true);
}

kernel::xam::DashMouse* EmulatorWindow::GetDashMouse() const {
  // A relaunch frees the kernel state on another thread.
  if (cvars::disable_game_window_mouse || !emulator_ ||
      !emulator_->is_title_open() || emulator_->is_relaunching() ||
      !emulator_->kernel_state()) {
    return nullptr;
  }
  auto dash_mouse = emulator_->kernel_state()->xam_state()->dash_mouse();
  return dash_mouse->active() ? dash_mouse : nullptr;
}

bool EmulatorWindow::HasOpenDialogs() const {
  return imgui_drawer_ && imgui_drawer_->HasOpenDialogs();
}

bool EmulatorWindow::GetGuestOutputMousePosition(const ui::MouseEvent& e,
                                                 float& x_out, float& y_out,
                                                 bool& inside_out) const {
  ui::Presenter* presenter = GetGraphicsSystemPresenter();
  const uint32_t window_width = window_->GetActualPhysicalWidth();
  const uint32_t window_height = window_->GetActualPhysicalHeight();
  float left, top, width, height;
  if (!presenter || !window_width || !window_height ||
      !presenter->GetGuestOutputPaintArea(left, top, width, height) ||
      width <= 0.0f || height <= 0.0f) {
    return false;
  }
  const float x = ((float(e.x()) + 0.5f) / float(window_width) - left) / width;
  const float y = ((float(e.y()) + 0.5f) / float(window_height) - top) / height;
  inside_out = x >= 0.0f && x < 1.0f && y >= 0.0f && y < 1.0f;
  x_out = std::clamp(x, 0.0f, 1.0f);
  y_out = std::clamp(y, 0.0f, 1.0f);
  return true;
}

void EmulatorWindow::OnMouseMove(const ui::MouseEvent& e) {
  kernel::xam::DashMouse* dash_mouse = GetDashMouse();
  if (!dash_mouse) {
    return;
  }
  float x, y;
  bool inside;
  if (HasOpenDialogs()) {
    dash_mouse->Cancel();
  } else if (GetGuestOutputMousePosition(e, x, y, inside)) {
    dash_mouse->Move(x, y);
  }
}

void EmulatorWindow::OnMouseWheel(const ui::MouseEvent& e) {
  kernel::xam::DashMouse* dash_mouse = GetDashMouse();
  if (!dash_mouse || !e.scroll_y() || HasOpenDialogs()) {
    return;
  }
  // Touchpads and smooth wheels turn by parts of a detent.
  if ((dash_mouse_wheel_ < 0) != (e.scroll_y() < 0)) {
    dash_mouse_wheel_ = 0;
  }
  dash_mouse_wheel_ += e.scroll_y();
  constexpr int32_t kDetent = int32_t(ui::MouseEvent::kScrollPerDetent);
  while (std::abs(dash_mouse_wheel_) >= kDetent) {
    dash_mouse->Wheel(dash_mouse_wheel_ > 0);
    dash_mouse_wheel_ -= dash_mouse_wheel_ > 0 ? kDetent : -kDetent;
  }
}

void EmulatorWindow::OnMouseDown(const ui::MouseEvent& e) {
  // The title takes the mouse unless a dialog is over it, with right and the
  // back button going back in place of the context menu.
  kernel::xam::DashMouse* dash_mouse = GetDashMouse();
  if (dash_mouse && !HasOpenDialogs()) {
    float x, y;
    bool inside;
    switch (e.button()) {
      case ui::MouseEvent::Button::kLeft:
        if (GetGuestOutputMousePosition(e, x, y, inside) && inside) {
          dash_mouse->Press(x, y);
        }
        return;
      case ui::MouseEvent::Button::kRight:
      case ui::MouseEvent::Button::kX1:
        dash_mouse->Back();
        return;
      default:
        break;
    }
  }
  if (e.button() == ui::MouseEvent::Button::kRight) {
    if (cvars::disable_game_window_mouse) {
      return;
    }
    // Don't show context menu if a dialog (other than context menu) is open
    if (!context_menu_ && HasOpenDialogs()) {
      return;
    }
    ToggleContextMenu();
  }
}

void EmulatorWindow::ToggleContextMenu(bool use_cursor_position) {
  // If menu is already open, close it instead of opening a new one
  if (context_menu_) {
    context_menu_->CloseMenu();
    context_menu_ = nullptr;
    return;
  }

  auto input_sys = emulator()->input_system();
  auto* context_menu = CreateGuideMenu();

  context_menu->AddAction(
      window_->IsFullscreen() ? "Exit Fullscreen" : "Fullscreen",
      [this]() { ToggleFullscreen(); }, "F11");

  // Get current vibration state
  bool vibration_enabled = false;
  if (input_sys) {
    vibration_enabled = input_sys->GetVibrationCvar();
  }

  std::string vibration_text =
      std::string("Vibration: ") + (vibration_enabled ? "On" : "Off");
  context_menu->AddAction(vibration_text,
                          [this]() { ToggleControllerVibration(); });

  context_menu->AddAction(
      std::string("FPS Counter: ") + (cvars::fps_overlay ? "On" : "Off"), []() {
        ui::Presenter::ToggleFrameRateOverlay();
        config::SaveConfig();
      });

  context_menu->AddAction(std::string("Shader Status: ") +
                              (cvars::shader_status_overlay ? "On" : "Off"),
                          []() {
                            ui::Presenter::ToggleShaderStatusOverlay();
                            config::SaveConfig();
                          });

  context_menu->AddAction(
      "Take Screenshot", [this]() { TakeScreenshot(); }, "F12");

  context_menu->AddSeparator();

  context_menu->AddAction(
      "Post-Processing", [this]() { ToggleDisplayConfigDialog(); }, "F6");

  context_menu->AddAction(
      "Performance Settings", [this]() { TogglePerformanceTuningDialog(); },
      "F7");

  context_menu->AddAction(
      "Debug Settings", [this]() { ToggleDebugSettingsDialog(); }, "F8");

  context_menu->AddSeparator();

  context_menu->AddAction("Profiles Menu",
                          [this]() { ToggleProfilesConfigDialog(); });

  // Only with someone to see, counting those online.
  if (const size_t online = emulator()->live_friends()->OnlineCount()) {
    context_menu->AddAction(fmt::format("Friends ({})", online),
                            [this]() { ToggleFriendsDialog(); });
  }

  context_menu->AddAction("Volume", [this]() { ToggleAudioDialog(); });

  context_menu->AddAction("Voice Chat", [this]() { ShowVoiceChatMenu(); });

  if (emulator()->host_media_session()) {
    context_menu->AddAction("Select Music", [this]() { ToggleMusicDialog(); });
  }

  context_menu->AddSeparator();

  context_menu->AddAction(GetReturnLabel(), [this]() { ConfirmReturn(); });

  context_menu->AddAction("Quit Xenia", [this, input_sys]() {
    new ui::ImGuiConfirmDialog(
        imgui_drawer(), "Quit Xenia",
        "Really quit Xenia? Unsaved progress will be lost.",
        [this](bool confirmed) {
          if (!confirmed) {
            return;
          }
          app_context_.CallInUIThreadDeferred(
              [this]() { window_->RequestClose(); });
        },
        input_sys);
  });

  // Show menu centered (ImGui handles positioning)
  context_menu->Show();
}

ui::ImGuiContextMenu* EmulatorWindow::CreateGuideMenu() {
  // Gamepad navigation, and no game input while it's open.
  auto* menu =
      new ui::ImGuiContextMenu(imgui_drawer(), emulator()->input_system());
  context_menu_ = menu;
  menu->SetOnCloseCallback([this]() { context_menu_ = nullptr; });
  return menu;
}

void EmulatorWindow::OnMouseUp(const ui::MouseEvent& e) {
  kernel::xam::DashMouse* dash_mouse = GetDashMouse();
  if (dash_mouse && e.button() == ui::MouseEvent::Button::kLeft) {
    float x, y;
    bool inside;
    if (!HasOpenDialogs() && GetGuestOutputMousePosition(e, x, y, inside)) {
      const int double_click_time =
          wxSystemSettings::GetMetric(wxSYS_DCLICK_MSEC);
      dash_mouse->Release(x, y,
                          std::chrono::milliseconds(
                              double_click_time > 0 ? double_click_time : 500));
    } else {
      dash_mouse->Cancel();
    }
  }
  last_mouse_up = steady_clock::now();
}

void EmulatorWindow::TakeScreenshot() {
  ui::Presenter* presenter = GetGraphicsSystemPresenter();
  if (!presenter) {
    XELOGE("Failed to capture guest output for screenshot");
    return;
  }

  xe::ui::RawImage image;

  imgui_drawer_->EnableNotifications(false);
  const bool captured = presenter->CaptureGuestOutput(image);
  imgui_drawer_->EnableNotifications(true);

  if (!captured) {
    XELOGE("Failed to capture guest output for screenshot");
    return;
  }

  ExportScreenshot(image);
}

void EmulatorWindow::ExportScreenshot(const xe::ui::RawImage& image) {
  auto t = std::time(nullptr);

  // The format is: Year-Month-DayTHours-Minutes-Seconds based off ISO 8601
  std::string datetime =
      fmt::format("{:%Y-%m-%dT%H-%M-%S}", *std::localtime(&t));

  // Get the title id of the game because some titles contain characters that
  // cannot be used as a directory
  std::string title_id;
  if (emulator()->title_id()) {
    title_id = fmt::format("{:08X}", emulator()->title_id());
  } else {
    XELOGE("Failed to get the current title id");
    return;
  }

  auto screenshot_path = emulator()->storage_root() / "screenshots" / title_id;
  std::error_code error;
  std::filesystem::create_directories(screenshot_path, error);
  if (error) {
    XELOGE("Failed to create screenshot directory {}: {}",
           xe::strip_pii(xe::path_to_utf8(screenshot_path)), error.message());
    return;
  }

  std::string filename = fmt::format("{} - {}.png", title_id, datetime);
  if (!SaveImage(screenshot_path / filename, image)) {
    return;
  }

  const std::string notification_text =
      fmt::format("Screenshot saved: {}", filename);

  app_context_.CallInUIThread([this, notification_text]() {
    if (imgui_drawer()) {
      new ui::HostNotificationWindow(imgui_drawer(), "Screenshot Created!",
                                     notification_text, 0);
    }
  });
}

// Converts a RawImage into a PNG file
bool EmulatorWindow::SaveImage(const std::filesystem::path& filepath,
                               const xe::ui::RawImage& image) {
  auto file = std::ofstream(filepath, std::ios::binary);
  if (!file.is_open()) {
    XELOGE("Failed to open file for writing: {}",
           xe::strip_pii(xe::path_to_utf8(filepath)));
    return false;
  }

  auto result = stbi_write_png_to_func(
      [](void* context, void* data, int size) {
        auto file = reinterpret_cast<std::ofstream*>(context);
        file->write(reinterpret_cast<const char*>(data), size);
      },
      &file, image.width, image.height, 4, image.data.data(),
      (int)image.stride);
  file.close();
  if (result == 0 || !file) {
    XELOGE("Failed to write PNG to file: {}",
           xe::strip_pii(xe::path_to_utf8(filepath)));
    return false;
  }
  return true;
}

void EmulatorWindow::OnMouseDoubleClick(ui::MouseEvent& e) {
  // A handled double click keeps the window from toggling fullscreen.
  if (e.button() != ui::MouseEvent::Button::kLeft) {
    return;
  }
  if (cvars::disable_game_window_mouse || HasOpenDialogs()) {
    e.set_handled(true);
    return;
  }
  if (kernel::xam::DashMouse* dash_mouse = GetDashMouse()) {
    dash_mouse->DoubleClick();
    e.set_handled(true);
  }
}

void EmulatorWindow::FileDrop(const std::filesystem::path& path) {
  if (!emulator_initialized_) {
    return;
  }

  RunTitle(path);
}

void EmulatorWindow::FileOpen() {
  const std::filesystem::path path = PickTitleFile();
  if (!path.empty()) {
    RunTitle(path);
  }
}

std::filesystem::path EmulatorWindow::PickTitleFile() {
  auto file_picker = xe::ui::FilePicker::Create();
  file_picker->set_mode(ui::FilePicker::Mode::kOpen);
  file_picker->set_type(ui::FilePicker::Type::kFile);
  file_picker->set_multi_selection(false);
  file_picker->set_title("Select Content Package");

  auto initial_dir = GetFilePickerInitialDirectory();
  if (!initial_dir.empty()) {
    file_picker->set_initial_directory(initial_dir);
  }

  // The first pattern of the first filter must be '*' (no extension) so
  // wxFileDialog passes an empty default extension to the native MSW dialog.
  // Otherwise the native dialog appends the first pattern's extension (e.g.
  // .iso) to extensionless filenames like GOD content packages.
  file_picker->set_extensions({
      {"Supported Files", "*;*.iso;*.xex;*.zar"},
      {"Disc Image (*.iso)", "*.iso"},
      {"Disc Archive (*.zar)", "*.zar"},
      {"Xbox Executable (*.xex)", "*.xex"},
      //{"Content Package (*.xcp)", "*.xcp" },
      {"All Files", "*"},
  });
  if (!file_picker->Show(window_.get()) ||
      file_picker->selected_files().empty()) {
    return {};
  }
  return file_picker->selected_files().front();
}

void EmulatorWindow::StartDashboard() {
  RunTitle(GetInstalledDashboardPath(), /*boot_animation=*/true);
}

std::filesystem::path EmulatorWindow::GetInstalledDashboardPath() const {
  return emulator_->system_files_path() / "flash" / "dash.xex";
}

bool EmulatorWindow::DashboardIsHome() const {
  std::error_code ec;
  return (cvars::boot_to_dashboard || !emulator_->back_uri().empty()) &&
         std::filesystem::exists(GetInstalledDashboardPath(), ec);
}

void EmulatorWindow::FileAddGames() {
  auto file_picker = xe::ui::FilePicker::Create();
  file_picker->set_mode(ui::FilePicker::Mode::kOpen);
  file_picker->set_type(ui::FilePicker::Type::kDirectory);
  file_picker->set_title("Select directory to scan for games");

  auto initial_dir = GetFilePickerInitialDirectory();
  if (!initial_dir.empty()) {
    file_picker->set_initial_directory(initial_dir);
  }

  if (!file_picker->Show(window_.get())) {
    return;
  }
  auto selected = file_picker->selected_files();
  if (selected.empty()) {
    return;
  }
  std::filesystem::path root = selected[0];

  ui::GameScanProgressDialog::InstalledTitleMap already_installed;
  if (auto* library = game_library()) {
    for (const auto& g : library->entries()) {
      auto& discs = already_installed[g.title_id];
      for (const auto& p : g.paths) {
        discs.push_back({p.path});
      }
    }
  }

  using PendingImport = ui::GameScanProgressDialog::PendingImport;
  auto import_cb =
      [this](std::vector<std::vector<PendingImport>> groups) -> bool {
    auto* library = game_library();
    if (!library) {
      XELOGE("FileAddGames: game library not initialized");
      wxMessageBox(_("Xenia is not fully initialized yet. Try again "
                     "after the app finishes starting up."),
                   _("Import failed"), wxOK | wxICON_ERROR);
      return false;
    }
    size_t imported = 0;
    for (const auto& group : groups) {
      if (group.empty()) {
        continue;
      }
      const auto& primary = group.front().game;
      bool changed = false;
      for (const auto& pi : group) {
        changed |= library->AddDisc(primary.title_id, {}, pi.game.path);
      }
      if (!changed) {
        continue;
      }
      // A row can span releases, so each is pruned and given its own art
      // rather than the row's first source standing in for all of them.
      // AddDisc decided where each source landed, so ask for the key instead
      // of rebuilding it: a disc of a set is filed under its first disc's.
      std::set<uint32_t> pruned;
      std::set<uint32_t> arted;
      for (const auto& pi : group) {
        const auto* entry = library->FindByPath(primary.title_id, pi.game.path);
        if (!entry) {
          continue;
        }
        const LibraryKey key = entry->key();
        // A moved file reimports at its new path, so drop now-missing ones.
        if (pruned.insert(key.version).second) {
          library->PruneMissingPaths(key);
        }
        // STFS provides an icon; XEX/ISO don't. Only set when we have one,
        // and only from the first source of the release that carries one.
        if (!pi.game.icon_png.empty() && arted.insert(key.version).second) {
          library->SetIcon(key, pi.game.icon_png);
        }
      }
      ++imported;
    }
    XELOGI("FileAddGames: imported {} title(s)", imported);
    if (game_list_panel_ && !emulator_->is_title_open()) {
      game_list_panel_->Reload();
    }
    return true;
  };

  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  ui::GameScanProgressDialog dlg(wx_window ? wx_window->frame() : nullptr, root,
                                 std::move(already_installed),
                                 std::move(import_cb), wxString());
  dlg.ShowModal();
}

bool EmulatorWindow::ReturnsToDashboard() const {
  return emulator_->title_id() != kernel::kDashboardID && DashboardIsHome();
}

const char* EmulatorWindow::GetReturnLabel() const {
  return ReturnsToDashboard() ? "Return to Dashboard" : "Return to Game List";
}

void EmulatorWindow::ConfirmReturn() {
  ConfirmStopTitle(GetReturnLabel(), ReturnsToDashboard());
}

void EmulatorWindow::FileClose() {
  ConfirmStopTitle("Stop title", /*to_dashboard=*/false);
}

void EmulatorWindow::ConfirmStopTitle(const char* title, bool to_dashboard) {
  // Another click on the toolbar or menu, which stay live under ImGui dialogs,
  // mustn't open a second confirmation.
  if (!emulator_->is_title_open() || stop_title_dialog_) {
    return;
  }
  // Render the confirmation through ImGui so it stacks correctly with any
  // open ImGui dialogs and doesn't deadlock the render panel's paint loop.
  stop_title_dialog_ = new ui::ImGuiConfirmDialog(
      imgui_drawer(), title,
      "Really stop title? Unsaved progress will be lost.",
      [this, to_dashboard](bool confirmed) {
        stop_title_dialog_ = nullptr;
        if (!confirmed) {
          return;
        }
        if (to_dashboard) {
          StopTitleAndReturnHome();
        } else {
          StopTitleAndReturnToList();
        }
      },
      emulator_->input_system());
}

bool EmulatorWindow::StopTitleAndReturnToList() {
  if (!emulator_->is_title_open()) {
    return false;
  }
  // Clear Discord presence as the game stops, before we return to the list.
  if (cvars::discord) {
    discord::DiscordPresence::NotPlaying();
  }
  target_pending_launch_ = false;
  // When in-process relaunch is off, spawn a fresh process with no target.
  if (!Emulator::CanRelaunchInProcess()) {
    if (auto cb = emulator_->on_launch_new_title()) {
      cb(/*host_path=*/{}, /*launch_module=*/{}, /*launch_flags=*/0,
         /*launch_data=*/{}, /*xbox_disc=*/{}, /*package=*/{},
         /*back_uri=*/{});
    }
    return false;
  }
  // ResetTitle terminates guest threads, so it must run off the UI thread.
  std::thread([this]() {
    emulator_->ResetTitle();
    app_context_.CallInUIThread([this]() {
      RestoreListWindow();
      // XeFu exits when the build it picked for the game isn't there.
      if (const std::string file = emulator_->TakeMissingXeFuFile();
          !file.empty()) {
        ShowMissingXeFuFile(file);
      }
    });
  }).detach();
  return true;
}

bool EmulatorWindow::StopTitleAndReturnHome() {
  if (!DashboardIsHome()) {
    return StopTitleAndReturnToList();
  }
  if (!emulator_->is_title_open()) {
    return false;
  }
  std::vector<uint8_t> launch_data;
  if (const std::string uri = emulator_->back_uri(); !uri.empty()) {
    XELOGI("Going back to {}", uri);
    launch_data = kernel::xam::GetDashboardUriLaunchData(/*user_index=*/0, uri);
  }
  // Deferred, since the context menu asks from inside a draw. The dashboard's
  // launch clears the file XeFu found missing, so it's taken first.
  return app_context_.CallInUIThreadDeferred(
      [this, launch_data = std::move(launch_data),
       missing_xefu_file = emulator_->TakeMissingXeFuFile()]() {
        RunTitle(GetInstalledDashboardPath(), /*boot_animation=*/false,
                 launch_data);
        if (!missing_xefu_file.empty()) {
          ShowMissingXeFuFile(missing_xefu_file);
        }
      });
}

void EmulatorWindow::OnLaunchFailed() {
  if (xe::IsUnattended()) {
    xe::ExitUnattended(EXIT_FAILURE, "launch failed");
  }
  // Presence still shows the title a failed relaunch replaced.
  if (cvars::discord) {
    discord::DiscordPresence::NotPlaying();
  }
  RestoreListWindow();
  if (const std::string missing_xefu_file = emulator_->TakeMissingXeFuFile();
      !missing_xefu_file.empty()) {
    ShowMissingXeFuFile(missing_xefu_file);
  } else {
    ShowWindowMessage(window_.get(), _("Title Launch Failed!"),
                      _("Failed to launch title.\n\nCheck xenia.log for "
                        "technical details."),
                      wxICON_ERROR);
  }
}

void EmulatorWindow::ShowMissingXeFuFile(const std::string& file) {
  const wxString message = wxString::Format(
      _("Original Xbox games run through XeFu, the Xbox 360's backward "
        "compatibility emulator, and %s is missing from its folder:\n\n%s\n\n"
        "Copy xbox.xex and the xefu*.xex files there from the Compatibility "
        "folder of an Xbox 360 hard drive."),
      wxString::FromUTF8(file),
      wxString::FromUTF8(xe::path_to_utf8(emulator_->xefu_path())));
  ShowWindowMessage(window_.get(), _("XeFu not found"), message,
                    wxICON_WARNING);
}

void EmulatorWindow::RestoreListWindow() {
  if (game_list_panel_) {
    game_list_panel_->Reload();
  }
  UpdateTitle();
  window_->ResetIcon();
  // The game list only shows windowed.
  if (window_->IsFullscreen()) {
    SetFullscreen(false);
  }
  window_->SetDesiredLogicalSize(default_logical_width_,
                                 default_logical_height_);
  // Render must be the visible center pane while we measure.
  target_pending_launch_ = true;
  ApplyContentVisibility();
  if (auto* wx = dynamic_cast<ui::WxWindow*>(window_.get())) {
    wx->EnsureInitialRenderSurfaceSize();
  }
  target_pending_launch_ = false;
  ApplyContentVisibility();
}

bool EmulatorWindow::MayTakeFocus() const {
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  wxFrame* frame = wx_window ? wx_window->frame() : nullptr;
  if (!frame || !frame->IsShown()) {
    return false;
  }
  return !xe::IsUnattended() || frame->IsActive();
}

void EmulatorWindow::UpdateSessionCounts(bool library_shown) {
  auto relays = net::nostr::SplitRelayList(cvars::network_nostr_relays);
  const bool wanted = library_shown && game_list_panel_ &&
                      cvars::network_transport == "tunnel" &&
                      !cvars::network_live_local_only && !relays.empty();
  if (wanted == static_cast<bool>(session_counts_)) {
    return;
  }
  if (wanted && network_notice_ != NetworkNotice::kDone) {
    if (network_notice_ == NetworkNotice::kPending && emulator_initialized_) {
      network_notice_ = NetworkNotice::kShowing;
      // Deferred, since the caller is still laying out the window.
      app_context_.CallInUIThreadDeferred([this]() { ShowNetworkNotice(); });
    }
    return;
  }
  ++session_counts_generation_;
  if (!wanted) {
    session_counts_.reset();
    if (game_list_panel_) {
      game_list_panel_->SetOnline(std::nullopt);
    }
    return;
  }
  net::SessionCounts::Config config;
  config.relays = std::move(relays);
  session_counts_ = std::make_unique<net::SessionCounts>(
      std::move(config), [this, alive = library_fill_alive_,
                          generation = session_counts_generation_](
                             const net::SessionCounts::Counts& counts) {
        std::map<uint32_t, uint32_t> online;
        for (const auto& [title_id, title] : counts) {
          online[title_id] = title.players;
        }
        app_context_.CallInUIThread([this, alive, generation,
                                     online = std::move(online)]() mutable {
          if (alive->load(std::memory_order_relaxed) &&
              generation == session_counts_generation_ && game_list_panel_) {
            game_list_panel_->SetOnline(std::move(online));
          }
        });
      });
  game_list_panel_->SetOnline(std::map<uint32_t, uint32_t>());
}

void EmulatorWindow::ShowNetworkNotice() {
  // A title may have launched since.
  if (!game_list_panel_->IsShown()) {
    network_notice_ = NetworkNotice::kPending;
    return;
  }
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  wxString text =
      _("In order to support online multiplayer features, Xenia Edge connects "
        "to several public servers on the internet. These are called Nostr "
        "relays and are used to facilitate matchmaking to find other players "
        "online in each game. The app also uses these to identify games with "
        "players who are currently online.\n\n"
        "Like any server you connect to, the relays can see your IP address. "
        "As can the players with whom you establish an online session, as Live "
        "connections are P2P. Simply checking how many players are online does "
        "not connect to other players.\n\n"
        "Scores from games with Live leaderboards are posted to the relays "
        "along with your gamertag, where anyone can see them.\n\n"
        "To play only on your local network and not connect to the public "
        "servers, turn on network_live_local_only. To turn off networking "
        "entirely set network_transport = \"off\".");
  // The message dialog leaves out empty lines.
  text.Replace("\n\n", "\n \n");
  wxRichMessageDialog notice(wx_window ? wx_window->frame() : nullptr,
                             ui::WithLineBreaks(text), _("Network Usage"),
                             wxOK | wxICON_INFORMATION);
  notice.ShowCheckBox(_("Don't show this again"));
  notice.ShowModal();
  network_notice_ = NetworkNotice::kDone;
  if (notice.IsCheckBoxChecked()) {
    OVERRIDE_PERSIST_bool(show_network_notice, false);
    config::SaveConfig();
  }
  UpdateSessionCounts(game_list_panel_->IsShown());
}

void EmulatorWindow::ApplyContentVisibility() {
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  if (!wx_window) {
    return;
  }
  auto* aui = wx_window->aui_manager();
  auto* render_pane = wx_window->render_panel();
  if (!aui || !render_pane || !game_list_panel_) {
    return;
  }

  bool fullscreen = window_->IsFullscreen();
  bool title_open = emulator_ && emulator_->is_title_open();
  bool render_active = title_open || target_pending_launch_;
  bool show_render = fullscreen || render_active;
  bool show_list = !fullscreen && !render_active;

  auto& render_info = aui->GetPane(render_pane);
  auto& list_info = aui->GetPane(game_list_panel_);
  if (render_info.IsOk()) {
    render_info.Show(show_render);
  }
  if (list_info.IsOk()) {
    list_info.Show(show_list);
  }
  // Hide the toolbar in fullscreen so only the render surface is visible;
  // outside fullscreen, honor the user's View > Show Toolbar preference.
  wxWindow* toolbar_window =
      wx_toolbar_state_ ? wx_toolbar_state_->toolbar : nullptr;
  for (size_t i = 0; i < aui->GetAllPanes().GetCount(); ++i) {
    auto& pane = aui->GetAllPanes().Item(i);
    if (pane.window == render_pane || pane.window == game_list_panel_) {
      continue;
    }
    bool visible = !fullscreen;
    if (pane.window == toolbar_window) {
      visible = visible && show_toolbar_;
    }
    pane.Show(visible);
  }
  aui->Update();
  // AUI's pane.Show() doesn't always hide the underlying wxWindow.
  render_pane->Show(show_render);
  game_list_panel_->Show(show_list);
  UpdateSessionCounts(show_list);
  // Focusing a child activates its frame, even a hidden one, taking the focus
  // from whatever the user is working in.
  const bool may_take_focus = MayTakeFocus();
  if (may_take_focus && show_render) {
    render_pane->Raise();
    render_pane->SetFocus();
  } else if (may_take_focus && show_list) {
    game_list_panel_->Raise();
    game_list_panel_->FocusSearch();
  }

  if (wx_toolbar_state_ && wx_toolbar_state_->toolbar) {
    auto* tb = wx_toolbar_state_->toolbar;
    if (title_open) {
      tb->SetToolBitmap(kToolIdOpenBack, wx_toolbar_state_->back_bundle);
      tb->SetToolShortHelp(
          kToolIdOpenBack,
          ReturnsToDashboard()
              ? _("Stop the running title and return to the dashboard")
              : _("Stop the running title and return to the list"));
    } else {
      tb->SetToolBitmap(kToolIdOpenBack, wx_toolbar_state_->open_bundle);
      tb->SetToolShortHelp(kToolIdOpenBack, _("Open a title"));
    }
    // Settings tool stays visible during gameplay; its click handler
    // dispatches to the guide-button context menu when a title is running.
    if (auto* settings_item = tb->FindTool(kToolIdSettings)) {
      tb->SetToolShortHelp(kToolIdSettings,
                           title_open ? _("Guide") : _("Settings"));
    }
    RefreshAudioIcon();
    RefreshControllersMenu();
    // The title's config can select other devices.
    RefreshDevicesMenu();
    tb->Refresh();
  }

  if (file_open_menu_item_) {
    file_open_menu_item_->SetEnabled(!title_open);
  }
  if (file_stop_menu_item_) {
    file_stop_menu_item_->SetEnabled(title_open);
  }
  UpdateAddGamesMenuState();
  UpdateStartDashboardMenuState();
  // Subsystem-affecting cvars and tools (install/zar) only make sense between
  // launches.
  if (config_menu_) {
    config_menu_->SetEnabled(!title_open);
  }
  if (tools_menu_) {
    tools_menu_->SetEnabled(!title_open);
  }
  if (audio_menu_) {
    audio_menu_->SetEnabled(title_open);
  }
}

void EmulatorWindow::ShowQuickSettings() {
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  int rc;
  {
    QuickSettingsDialog dlg(wx_window ? wx_window->frame() : nullptr, this);
    rc = dlg.ShowModal();
  }
  if (rc == QuickSettingsDialog::kReturnAdvancedRequested) {
    config::ReloadConfig();
    ToggleConfigDialog();
  }
}

void EmulatorWindow::SetToolbarVisible(bool visible) {
  show_toolbar_ = visible;
  if (auto* config = wxConfigBase::Get()) {
    config->Write("/ui/show_toolbar", visible);
    config->Flush();
  }
  if (view_show_toolbar_item_) {
    view_show_toolbar_item_->SetChecked(visible);
  }

  // Shrink/grow the frame by the toolbar height so the render surface keeps
  // its size — otherwise the swap chain letterboxes in the freed band.
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  wxFrame* frame = wx_window ? wx_window->frame() : nullptr;
  wxWindow* render_panel = wx_window ? wx_window->render_panel() : nullptr;
  const bool can_resize_frame = frame && render_panel &&
                                render_panel->IsShown() &&
                                !frame->IsMaximized() && !frame->IsFullScreen();
  wxSize preserved_render_size =
      can_resize_frame ? render_panel->GetClientSize() : wxSize(-1, -1);

  ApplyContentVisibility();

  if (can_resize_frame) {
    wxSize client_size = frame->GetClientSize();
    wxSize render_size_now = render_panel->GetClientSize();
    int target_w =
        preserved_render_size.x + (client_size.x - render_size_now.x);
    int target_h =
        preserved_render_size.y + (client_size.y - render_size_now.y);
    if (target_w != client_size.x || target_h != client_size.y) {
      frame->SetClientSize(target_w, target_h);
    }
  }
}

void EmulatorWindow::InstallContent() {
  std::vector<std::filesystem::path> paths;

  auto file_picker = xe::ui::FilePicker::Create();
  file_picker->set_mode(ui::FilePicker::Mode::kOpen);
  file_picker->set_type(ui::FilePicker::Type::kFile);
  file_picker->set_multi_selection(true);
  file_picker->set_title("Select Content Package(s)");

  auto initial_dir = GetFilePickerInitialDirectory();
  if (!initial_dir.empty()) {
    file_picker->set_initial_directory(initial_dir);
  }

  file_picker->set_extensions({
      {"All Files", "*"},
  });
  if (file_picker->Show(window_.get())) {
    paths = file_picker->selected_files();
  }

  if (paths.empty()) {
    return;
  }

  std::shared_ptr<std::vector<Emulator::ContentInstallEntry>>
      content_installation_status =
          std::make_shared<std::vector<Emulator::ContentInstallEntry>>();

  for (const auto& path : paths) {
    content_installation_status->push_back({path});
  }

  for (auto& entry : *content_installation_status) {
    emulator_->ProcessContentPackageHeader(entry.path_, entry);
  }

  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  ui::InstallProgressDialog dlg(wx_window ? wx_window->frame() : nullptr,
                                emulator_->content_root(),
                                content_installation_status);
  dlg.StartWhenShown([this, content_installation_status] {
    std::thread([this, content_installation_status, alive = library_fill_alive_,
                 app_context = &app_context_] {
      for (auto& entry : *content_installation_status) {
        emulator_->InstallContentPackage(entry.path_, entry);
      }
      // The dialog can close before the packages are in place.
      app_context->CallInUIThread([this, alive]() {
        if (alive->load(std::memory_order_relaxed) && game_library_ &&
            AddInstalledIndieGamesToLibrary() && game_list_panel_ &&
            !emulator_->is_title_open()) {
          game_list_panel_->Reload();
        }
      });
    }).detach();
  });
  dlg.ShowModal();
}

void EmulatorWindow::DownloadCoverArt() {
  if (!game_library_) {
    return;
  }
  // One download per game, saved into each of its releases without a cover.
  std::vector<ui::CoverArtDownload> downloads;
  std::unordered_map<uint32_t, size_t> by_game;
  std::error_code ec;
  for (const auto& entry : game_library_->entries()) {
    const auto file = game_library_->BoxArtPath(entry.key());
    if (entry.paths.empty() || std::filesystem::exists(file, ec)) {
      continue;
    }
    const std::vector<uint32_t>* ids = GetTitleIdGroup(entry.title_id);
    const uint32_t game = ids ? ids->front() : entry.title_id;
    auto it = by_game.find(game);
    if (it == by_game.end()) {
      auto urls = GetBoxArtUrls(entry.title_id);
      // A game the title database doesn't know has nowhere to get one from.
      if (urls.empty()) {
        continue;
      }
      it = by_game.emplace(game, downloads.size()).first;
      downloads.push_back({std::move(urls), {}});
    }
    downloads[it->second].files.push_back(file);
  }
  if (downloads.empty()) {
    ShowWindowMessage(window_.get(), _("Download Cover Art"),
                      _("There's no cover art to download."),
                      wxICON_INFORMATION);
    return;
  }

  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  ui::CoverArtResult result;
  {
    wxProgressDialog progress(_("Download Cover Art"),
                              _("Downloading cover art..."), 100,
                              wx_window ? wx_window->frame() : nullptr,
                              wxPD_APP_MODAL | wxPD_CAN_ABORT | wxPD_AUTO_HIDE);
    result =
        ui::DownloadCoverArt(downloads, [&progress](size_t done, size_t total) {
          return progress.Update(int(done * 100 / total));
        });
  }
  if (result.downloaded && game_list_panel_) {
    game_list_panel_->Reload();
  }
  if (result.cancelled) {
    return;
  }
  wxString message =
      wxString::Format(_("Covers downloaded: %d"), int(result.downloaded));
  if (result.not_downloaded) {
    message += "\n";
    message +=
        wxString::Format(_("Games whose cover couldn't be downloaded: %d"),
                         int(result.not_downloaded));
  }
  if (result.not_saved) {
    message += "\n";
    message += wxString::Format(_("Covers that couldn't be saved: %d"),
                                int(result.not_saved));
  }
  ShowWindowMessage(window_.get(), _("Download Cover Art"), message,
                    wxICON_INFORMATION);
}

bool EmulatorWindow::ConfirmReplaceSystemFiles() {
  if (!ui::HasSystemFiles(emulator_->system_files_path())) {
    return true;
  }
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  wxMessageDialog prompt(
      wx_window ? wx_window->frame() : nullptr,
      _("System files are already installed. Do you want to replace them?"),
      _("Install System Files"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
  return prompt.ShowModal() == wxID_YES;
}

void EmulatorWindow::DownloadSystemFiles() {
  if (!ConfirmReplaceSystemFiles()) {
    return;
  }
  const auto system_path = emulator_->system_files_path();
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  ui::SystemUpdateDownload result;
  {
    wxProgressDialog progress(_("Install System Files"),
                              _("Downloading the system update..."), 100,
                              wx_window ? wx_window->frame() : nullptr,
                              wxPD_APP_MODAL | wxPD_CAN_ABORT | wxPD_AUTO_HIDE);
    result = ui::DownloadSystemUpdate(
        system_path, [&progress](uint64_t received, uint64_t size) {
          // The dialog closes itself at 100, which must wait for the update
          // to be verified.
          return progress.Update(
              int(std::min(received * 100 / size, uint64_t(99))));
        });
  }
  switch (result) {
    case ui::SystemUpdateDownload::kDownloaded:
      break;
    case ui::SystemUpdateDownload::kCancelled:
      return;
    case ui::SystemUpdateDownload::kFailed:
      ShowWindowMessage(
          window_.get(), _("Install System Files"),
          _("Download failed. Check your internet connection and try again."),
          wxICON_ERROR);
      return;
    case ui::SystemUpdateDownload::kNotVerified:
      ShowWindowMessage(window_.get(), _("Install System Files"),
                        _("The downloaded file failed integrity verification "
                          "and was discarded."),
                        wxICON_ERROR);
      return;
    case ui::SystemUpdateDownload::kWriteFailed:
      ShowWindowMessage(window_.get(), _("Install System Files"),
                        _("Failed to write the system files."), wxICON_ERROR);
      return;
  }
  // Kept until it's installed, so a failed install doesn't download it again.
  const auto zip_path = ui::GetSystemUpdateDownloadPath(system_path);
  if (InstallSystemFiles(zip_path)) {
    std::error_code ec;
    std::filesystem::remove(zip_path, ec);
  }
}

void EmulatorWindow::SelectSystemFiles() {
  if (!ConfirmReplaceSystemFiles()) {
    return;
  }
  auto file_picker = xe::ui::FilePicker::Create();
  file_picker->set_mode(ui::FilePicker::Mode::kOpen);
  file_picker->set_type(ui::FilePicker::Type::kFile);
  file_picker->set_title(_("Select a USB System Update").utf8_string());
  file_picker->set_extensions({
      {"Zip Archives (*.zip)", "*.zip"},
      {"All Files", "*"},
  });
  if (!file_picker->Show(window_.get()) ||
      file_picker->selected_files().empty()) {
    return;
  }
  InstallSystemFiles(file_picker->selected_files().front());
}

bool EmulatorWindow::InstallSystemFiles(const std::filesystem::path& zip_path) {
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  ui::SystemFilesResult result;
  {
    wxProgressDialog progress(_("Install System Files"),
                              _("Installing the system files..."), 100,
                              wx_window ? wx_window->frame() : nullptr,
                              wxPD_APP_MODAL | wxPD_CAN_ABORT | wxPD_AUTO_HIDE);
    result = ui::InstallSystemFiles(
        zip_path, emulator_->system_files_path(),
        [&progress](size_t done, size_t total) {
          return progress.Update(int(done * 100 / total));
        });
  }
  UpdateStartDashboardMenuState();

  switch (result) {
    case ui::SystemFilesResult::kSuccess:
      ShowWindowMessage(
          window_.get(), _("System files installed"),
          wxString::Format(_("The system files are installed in:\n%s"),
                           wxString::FromUTF8(xe::path_to_utf8(
                               emulator_->system_files_path()))),
          wxICON_INFORMATION);
      break;
    case ui::SystemFilesResult::kCancelled:
      break;
    case ui::SystemFilesResult::kNotSystemUpdate:
      ShowWindowMessage(window_.get(), _("Install System Files"),
                        _("This file isn't a USB system update."),
                        wxICON_WARNING);
      break;
    case ui::SystemFilesResult::kReadFailed:
      ShowWindowMessage(window_.get(), _("Install System Files"),
                        _("Failed to read the system update."), wxICON_ERROR);
      break;
    case ui::SystemFilesResult::kWriteFailed:
      ShowWindowMessage(window_.get(), _("Install System Files"),
                        _("Failed to write the system files."), wxICON_ERROR);
      break;
    case ui::SystemFilesResult::kRestoreFailed:
      ShowWindowMessage(
          window_.get(), _("Install System Files"),
          wxString::Format(
              _("The previous system files couldn't be put back in place. "
                "Move their folders back or delete them to install again. "
                "They are in:\n%s"),
              wxString::FromUTF8(
                  xe::path_to_utf8(ui::GetUnrestoredSystemFilesPath(
                      emulator_->system_files_path())))),
          wxICON_ERROR);
      break;
  }
  return result == ui::SystemFilesResult::kSuccess;
}

bool EmulatorWindow::CheckForAppUpdateAtStartup() {
#ifdef XE_BUILD_VERSION
  CleanUpAppUpdate();
  // Processes a running xenia starts belong to a session already checked.
  if (!cvars::check_for_updates || cvars::log_append || xe::IsUnattended()) {
    return false;
  }
  bool due = false;
  app_context_.CallInUIThreadSynchronous(
      [&due]() { due = TakeDailyAppUpdateCheck(); });
  if (!due) {
    return false;
  }
  std::optional<AppRelease> release;
  if (!FetchNewestAppRelease(emulator_->downloader(), release)) {
    XELOGW("Update: couldn't check for a newer release");
    return false;
  }
  if (!IsNewerRelease(release)) {
    return false;
  }
  bool quitting = false;
  app_context_.CallInUIThreadSynchronous([this, &release, &quitting]() {
    quitting = OfferAppUpdate(*release, true);
  });
  return quitting;
#else
  return false;
#endif
}

void EmulatorWindow::CheckForAppUpdate() {
#ifdef XE_BUILD_VERSION
  std::optional<AppRelease> release;
  bool fetched;
  {
    wxBusyCursor busy;
    fetched = FetchNewestAppRelease(emulator_->downloader(), release);
  }
  if (!fetched) {
    ShowWindowMessage(window_.get(), _("Check for Updates"),
                      _("Couldn't check for updates. Check your internet "
                        "connection and try again."),
                      wxICON_ERROR);
    return;
  }
  if (!IsNewerRelease(release)) {
    ShowWindowMessage(
        window_.get(), _("Check for Updates"),
        wxString::Format(_("Xenia-edge %s is the newest version."),
                         XE_BUILD_VERSION),
        wxICON_INFORMATION);
    return;
  }
  OfferAppUpdate(*release, false);
#endif
}

bool EmulatorWindow::OfferAppUpdate(const AppRelease& release,
                                    bool at_startup) {
#ifdef XE_BUILD_VERSION
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  std::filesystem::path executable;
  switch (app::OfferAppUpdate(wx_window ? wx_window->frame() : nullptr, release,
                              XE_BUILD_VERSION, executable)) {
    case app::AppUpdateResult::kNone:
      return false;
    case app::AppUpdateResult::kOpenedReleasePage:
      if (!at_startup) {
        return false;
      }
      break;
    case app::AppUpdateResult::kInstalled: {
      std::vector<std::string> args;
      std::string target;
      if (at_startup) {
        // SpawnEmulatorProcess drops launch options, but the update starts
        // this launch over.
        if (!cvars::launch_module.empty()) {
          args.push_back("--launch_module=" + cvars::launch_module);
        }
        if (cvars::boot_animation) {
          args.push_back("--boot_animation=true");
        }
        target = xe::path_to_utf8(cvars::target);
      }
      if (!SpawnEmulatorProcess(args, target, executable)) {
        ShowWindowMessage(
            window_.get(), _("Xenia-edge Update"),
            _("The update is installed. Start Xenia-edge again to use it."),
            wxICON_INFORMATION);
        return false;
      }
      break;
    }
  }
  xe::FlushLog();
  app_context_.QuitFromUIThread();
  return true;
#else
  return false;
#endif
}

void EmulatorWindow::ShowContentDirectory() {
  auto content_root = emulator_->content_root();

  if (!std::filesystem::exists(content_root)) {
    std::filesystem::create_directories(content_root);
  }

  LaunchFileExplorer(content_root);
}

void EmulatorWindow::CpuTimeScalarReset() {
  Clock::set_guest_time_scalar(1.0);
  UpdateTitle();
}

void EmulatorWindow::CpuTimeScalarSetHalf() {
  Clock::set_guest_time_scalar(Clock::guest_time_scalar() / 2.0);
  UpdateTitle();
}

void EmulatorWindow::CpuTimeScalarSetDouble() {
  Clock::set_guest_time_scalar(Clock::guest_time_scalar() * 2.0);
  UpdateTitle();
}

void EmulatorWindow::CpuBreakIntoHostDebugger() { xe::debugging::Break(); }

void EmulatorWindow::GpuTraceFrame() {
  emulator()->graphics_system()->RequestFrameTrace();
}

void EmulatorWindow::GpuClearCaches() {
  auto graphics_system = emulator()->graphics_system();
  graphics_system->ClearCaches();
  graphics_system->InvalidateGpuMemory();

  graphics_system->command_processor()->CallInThread([graphics_system]() {
    graphics_system->command_processor()->ClearReadbackBuffers();
  });
}

void EmulatorWindow::SetFullscreen(bool fullscreen) {
  if (window_->IsFullscreen() == fullscreen) {
    return;
  }
  window_->SetFullscreen(fullscreen);
}

void EmulatorWindow::ToggleFullscreen() {
  SetFullscreen(!window_->IsFullscreen());
}

void EmulatorWindow::ToggleDisplayConfigDialog() {
  if (postprocessing_dialog_) {
    postprocessing_dialog_->CloseDialog();
    postprocessing_dialog_ = nullptr;
    return;
  }

  postprocessing_dialog_ = new ui::ImGuiPostProcessingDialog(
      imgui_drawer(), this, emulator()->input_system());
  postprocessing_dialog_->SetOnCloseCallback(
      [this]() { postprocessing_dialog_ = nullptr; });
}

void EmulatorWindow::TogglePerformanceTuningDialog() {
  if (performance_dialog_) {
    performance_dialog_->CloseDialog();
    performance_dialog_ = nullptr;
    return;
  }

  performance_dialog_ = new ui::ImGuiPerformanceDialog(
      imgui_drawer(), this, emulator()->input_system());
  performance_dialog_->SetOnCloseCallback(
      [this]() { performance_dialog_ = nullptr; });
}

void EmulatorWindow::ToggleDebugSettingsDialog() {
  if (debug_dialog_) {
    debug_dialog_->CloseDialog();
    debug_dialog_ = nullptr;
    return;
  }

  debug_dialog_ = new ui::ImGuiDebugDialog(imgui_drawer(), this,
                                           emulator()->input_system());
  debug_dialog_->SetOnCloseCallback([this]() { debug_dialog_ = nullptr; });
}

void EmulatorWindow::RefreshProfileMenu() {
  if (!profile_menu_) {
    return;
  }
  while (profile_menu_->child_count() > 0) {
    profile_menu_->RemoveChild(profile_menu_->child(0));
  }
  PopulateProfileMenu(profile_menu_);
  window_->CompleteMainMenuItemsUpdate();
  RefreshProfileIcon();
  UpdateAddGamesMenuState();
}

void EmulatorWindow::UpdateAddGamesMenuState() {
  if (!file_add_games_menu_item_) {
    return;
  }
  const bool title_open = emulator_ && emulator_->is_title_open();
  file_add_games_menu_item_->SetEnabled(!title_open);
}

void EmulatorWindow::UpdateStartDashboardMenuState() {
  if (!file_start_dashboard_menu_item_ || !emulator_) {
    return;
  }
  std::error_code ec;
  file_start_dashboard_menu_item_->SetEnabled(
      !emulator_->is_title_open() &&
      std::filesystem::exists(GetInstalledDashboardPath(), ec));
}

void EmulatorWindow::PopulateProfileMenu(ui::MenuItem* parent) {
  if (!parent) {
    return;
  }
  auto* kernel_state = emulator_->kernel_state();
  auto* xam_state = kernel_state ? kernel_state->xam_state() : nullptr;
  auto* pm = xam_state ? xam_state->profile_manager() : nullptr;
  if (pm) {
    const auto* accounts = pm->GetAccounts();
    if (accounts) {
      for (const auto& [xuid, account_info] : *accounts) {
        std::string gamertag = account_info.GetGamertagString();
        if (gamertag.empty()) {
          gamertag = fmt::format("{:016X}", xuid);
        }
        uint8_t logged_slot = pm->GetUserIndexAssignedToProfile(xuid);
        bool signed_in = logged_slot < 4;
        wxString entry_label =
            signed_in ? wxString::Format(_("%s (Slot %d)"),
                                         wxString::FromUTF8(gamertag),
                                         logged_slot + 1)
                      : wxString::FromUTF8(gamertag);
        auto entry =
            ui::WxMenuItem::Create(ui::MenuItem::Type::kPopup, entry_label);

        wxString live_label;
        if (!account_info.IsLiveEnabled()) {
          live_label = _("Xbox Live: Not enabled");
        } else if (signed_in && kernel::xam::LiveConnectionUp(kernel_state)) {
          live_label = _("Xbox Live: Connected");
        } else {
          live_label = _("Xbox Live: Not connected");
        }
        auto live =
            ui::WxMenuItem::Create(ui::MenuItem::Type::kString, live_label);
        auto* live_ptr = live.get();
        entry->AddChild(std::move(live));
        live_ptr->SetEnabled(false);
        entry->AddChild(ui::WxMenuItem::Create(ui::MenuItem::Type::kSeparator));

        auto login =
            ui::WxMenuItem::Create(ui::MenuItem::Type::kPopup, _("Login"));
        for (uint8_t slot = 0; slot < 4; ++slot) {
          uint64_t this_xuid = xuid;
          uint8_t this_slot = slot;
          wxString slot_label = wxString::Format(_("Slot %d"), slot + 1);
          if (signed_in && slot == logged_slot) {
            slot_label = wxT("✓ ") + slot_label;
          }
          login->AddChild(ui::WxMenuItem::Create(
              ui::MenuItem::Type::kString, slot_label, "",
              [this, this_xuid, this_slot]() {
                if (auto* xs = emulator_->kernel_state()
                                   ? emulator_->kernel_state()->xam_state()
                                   : nullptr) {
                  if (auto* m = xs->profile_manager()) {
                    m->Login(this_xuid, this_slot);
                  }
                }
              }));
        }
        entry->AddChild(std::move(login));

        uint64_t this_xuid = xuid;
        auto logout = ui::WxMenuItem::Create(
            ui::MenuItem::Type::kString, _("Logout"), "", [this, this_xuid]() {
              if (auto* xs = emulator_->kernel_state()
                                 ? emulator_->kernel_state()->xam_state()
                                 : nullptr) {
                if (auto* m = xs->profile_manager()) {
                  uint8_t s = m->GetUserIndexAssignedToProfile(this_xuid);
                  if (s < 4) {
                    m->Logout(s);
                  }
                }
              }
            });
        auto* logout_ptr = logout.get();
        entry->AddChild(std::move(logout));
        logout_ptr->SetEnabled(signed_in);

        uint64_t edit_xuid = xuid;
        auto edit_item = ui::WxMenuItem::Create(
            ui::MenuItem::Type::kString, _("Edit..."), "", [this, edit_xuid]() {
              auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
              auto* dlg = new ProfileEditorDialog(
                  wx_window ? wx_window->frame() : nullptr, this, edit_xuid);
              if (dlg->ShowModal() == wxID_OK) {
                RefreshProfileMenu();
              }
              dlg->Destroy();
            });
        auto* edit_ptr = edit_item.get();
        entry->AddChild(std::move(edit_item));
        edit_ptr->SetEnabled(signed_in);

        parent->AddChild(std::move(entry));
      }
    }
  }

  parent->AddChild(ui::WxMenuItem::Create(ui::MenuItem::Type::kSeparator));
  parent->AddChild(ui::WxMenuItem::Create(
      ui::MenuItem::Type::kString, _("Create new..."), "", [this]() {
        auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
        wxTextEntryDialog dlg(wx_window ? wx_window->frame() : nullptr,
                              _("Enter gamertag for new profile:"),
                              _("Create profile"));
        // Match the ImGui CreateProfileUI input cap (gamertag_[16]).
        dlg.SetMaxLength(15);
        if (dlg.ShowModal() != wxID_OK) {
          return;
        }
        wxString gamertag = dlg.GetValue();
        if (gamertag.IsEmpty()) {
          return;
        }
        std::string gt = gamertag.utf8_string();
        if (!kernel::xam::ProfileManager::IsGamertagValid(gt)) {
          wxMessageBox(_("Invalid gamertag."), _("Create profile"),
                       wxOK | wxICON_ERROR,
                       wx_window ? wx_window->frame() : nullptr);
          return;
        }
        if (auto* xs = emulator_->kernel_state()
                           ? emulator_->kernel_state()->xam_state()
                           : nullptr) {
          if (auto* m = xs->profile_manager()) {
            m->CreateProfile(gt, /*autologin=*/true);
          }
        }
        RefreshProfileMenu();
      }));
}

void EmulatorWindow::ShowProfilePopupMenu() {
  if (!wx_toolbar_state_ || !wx_toolbar_state_->toolbar) {
    return;
  }
  // Build a fresh, detached menu — wxWidgets forbids popping up a wxMenu
  // while it's attached to the menu bar.
  auto popup = ui::MenuItem::Create(ui::MenuItem::Type::kPopup, "");
  PopulateProfileMenu(popup.get());
  auto* wx_popup = dynamic_cast<ui::WxMenuItem*>(popup.get());
  if (!wx_popup) {
    return;
  }
  auto* menu = wx_popup->GetMenu();
  if (!menu) {
    return;
  }
  auto* tb = wx_toolbar_state_->toolbar;
  auto rect = tb->GetToolRect(kToolIdProfile);
  tb->PopupMenu(menu, rect.GetLeft(), rect.GetBottom());
}

void EmulatorWindow::RefreshControllersMenu() {
  if (!emulator_initialized_ || !controllers_menu_) {
    return;
  }
  while (controllers_menu_->child_count() > 0) {
    controllers_menu_->RemoveChild(controllers_menu_->child(0));
  }
  PopulateControllersMenu(controllers_menu_);
  window_->CompleteMainMenuItemsUpdate();
  RefreshControllerToolbar();
}

void EmulatorWindow::RefreshControllerToolbar() {
  if (!wx_toolbar_state_ || !wx_toolbar_state_->toolbar) {
    return;
  }
  auto* tb = wx_toolbar_state_->toolbar;
  auto& s = *wx_toolbar_state_;

  // Fetch current bindings.
  std::vector<InputSystem::EnumeratedDevice> devices;
  std::array<std::vector<InputSystem::SlotBinding>, XUserMaxUserCount> bindings;
  if (auto* is = emulator_ ? emulator_->input_system() : nullptr) {
    auto lock = is->lock();
    devices = is->EnumerateDevices();
    for (uint32_t slot = 0; slot < XUserMaxUserCount; ++slot) {
      bindings[slot] = is->GetSlotBindings(slot);
    }
  }

  // Update each fixed controller slot's bitmap — bound slot gets the
  // appropriate type icon, empty slot keeps a transparent placeholder so the
  // toolbar geometry never changes.
  for (uint32_t slot = 0; slot < XUserMaxUserCount; ++slot) {
    const int id = kToolIdControllerBase + static_cast<int>(slot);
    const wxString names = SlotDeviceNames(bindings[slot]);
    if (names.empty()) {
      tb->SetToolBitmap(id, s.controller_empty_bundle);
      tb->SetToolShortHelp(id, wxEmptyString);
      tb->EnableTool(id, false);
      continue;
    }
    // The icon shows the type the guest sees, which the first device that
    // isn't a plain gamepad sets, and the keyboard only when it's alone.
    bool keyboard_only = true;
    uint8_t effective = 0x01;
    for (const auto& binding : bindings[slot]) {
      if (!binding.driver) {
        continue;
      }
      auto d =
          std::find_if(devices.begin(), devices.end(), [&](const auto& dev) {
            return dev.driver == binding.driver &&
                   dev.info.driver_slot == binding.driver_slot;
          });
      if (d == devices.end() || d->info.stable_id == "keyboard") {
        continue;
      }
      keyboard_only = false;
      if (effective == 0x01) {
        // User override takes precedence over the device's detected subtype.
        effective =
            EffectiveSubtype(d->info.subtype, d->info.native_subtype, binding);
      }
    }
    const wxBitmapBundle* bundle = &s.controller_gamepad_bundle;
    if (keyboard_only) {
      bundle = &s.controller_keyboard_bundle;
    } else {
      switch (effective) {
        case 0x02:  // WHEEL
          bundle = &s.controller_wheel_bundle;
          break;
        case 0x03:  // ARCADE_STICK
          bundle = &s.controller_arcade_stick_bundle;
          break;
        case 0x04:  // FLIGHT_STICK
          bundle = &s.controller_flight_stick_bundle;
          break;
        case 0x05:  // DANCE_PAD
          bundle = &s.controller_dance_pad_bundle;
          break;
        case 0x06:  // GUITAR
        case 0x07:  // GUITAR_ALTERNATE
        case 0x0B:  // GUITAR_BASS
          bundle = &s.controller_guitar_bundle;
          break;
        case 0x08:  // DRUM_KIT
          bundle = &s.controller_drum_bundle;
          break;
        default:
          break;
      }
    }
    tb->SetToolBitmap(id, *bundle);
    tb->SetToolShortHelp(
        id, wxString::Format(_("Slot %d"), slot + 1) + ": " + names);
    tb->EnableTool(id, true);
  }
  tb->Refresh();
}

void EmulatorWindow::ShowControllersPopupMenu() {
  if (!wx_toolbar_state_ || !wx_toolbar_state_->toolbar) {
    return;
  }
  // Detached menu like ShowProfilePopupMenu — wx forbids popping up a wxMenu
  // that's currently attached to the menu bar.
  auto popup = ui::MenuItem::Create(ui::MenuItem::Type::kPopup, "");
  PopulateControllersMenu(popup.get());
  auto* wx_popup = dynamic_cast<ui::WxMenuItem*>(popup.get());
  if (!wx_popup) {
    return;
  }
  auto* menu = wx_popup->GetMenu();
  if (!menu) {
    return;
  }
  auto* tb = wx_toolbar_state_->toolbar;
  // Anchor on slot 0's tool (always present).
  auto rect = tb->GetToolRect(kToolIdControllerBase);
  tb->PopupMenu(menu, rect.GetLeft(), rect.GetBottom());
}

void EmulatorWindow::PopulateControllersMenu(ui::MenuItem* parent) {
  if (!parent) {
    return;
  }
  auto* input_sys = emulator_ ? emulator_->input_system() : nullptr;
  if (!input_sys) {
    return;
  }

  auto lock = input_sys->lock();
  auto devices = input_sys->EnumerateDevices();

  // A bound device's "Disconnect" action and type override.
  auto add_device_items = [this, &devices](
                              ui::MenuItem* menu,
                              const InputSystem::SlotBinding& binding) {
    InputDriver* driver = binding.driver;
    uint8_t driver_slot = binding.driver_slot;
    menu->AddChild(ui::WxMenuItem::Create(
        ui::MenuItem::Type::kString, _("Disconnect"), "",
        [this, driver, driver_slot]() {
          auto* is = emulator_ ? emulator_->input_system() : nullptr;
          if (!is) {
            return;
          }
          auto l = is->lock();
          is->UnbindDevice(driver, driver_slot);
        }));

    // "Type: <effective>" submenu lets the user override the subtype the
    // guest sees (e.g. expose a regular pad as a wheel or drum kit).
    uint8_t detected = 0x01;
    uint8_t native_subtype = 0;
    for (const auto& dev : devices) {
      if (dev.driver == driver && dev.info.driver_slot == driver_slot) {
        detected = dev.info.subtype;
        native_subtype = dev.info.native_subtype;
        break;
      }
    }
    wxString type_label = wxString::Format(
        _("Type: %s"),
        SubtypeName(EffectiveSubtype(detected, native_subtype, binding)));
    auto type_entry =
        ui::WxMenuItem::Create(ui::MenuItem::Type::kPopup, type_label);

    // Auto reads a device with a native mode through XInput, an override
    // through SDL's mapping.
    wxString auto_label = wxString::Format(
        _("Auto (%s)"),
        native_subtype ? wxString(wxT("XInput")) : SubtypeName(detected));
    if (binding.subtype_override == 0) {
      auto_label = wxT("✓ ") + auto_label;
    }
    type_entry->AddChild(ui::WxMenuItem::Create(
        ui::MenuItem::Type::kString, auto_label, "",
        [this, driver, driver_slot]() {
          auto* is = emulator_ ? emulator_->input_system() : nullptr;
          if (!is) {
            return;
          }
          auto l = is->lock();
          is->SetSubtypeOverride(driver, driver_slot, 0);
        }));
    for (uint8_t st : kSelectableSubtypes) {
      const bool active = binding.subtype_override == st;
      wxString item_label =
          active ? wxT("✓ ") + SubtypeName(st) : SubtypeName(st);
      uint8_t captured = st;
      type_entry->AddChild(ui::WxMenuItem::Create(
          ui::MenuItem::Type::kString, item_label, "",
          [this, driver, driver_slot, captured]() {
            auto* is = emulator_ ? emulator_->input_system() : nullptr;
            if (!is) {
              return;
            }
            auto l = is->lock();
            is->SetSubtypeOverride(driver, driver_slot, captured);
          }));
    }
    menu->AddChild(std::move(type_entry));
  };

  for (uint32_t slot = 0; slot < XUserMaxUserCount; ++slot) {
    const auto& bindings = input_sys->GetSlotBindings(slot);
    wxString slot_label = wxString::Format(_("Slot %d"), slot + 1);
    const wxString names = SlotDeviceNames(bindings);
    if (!names.empty()) {
      slot_label += ": " + names;
    }
    auto slot_entry =
        ui::WxMenuItem::Create(ui::MenuItem::Type::kPopup, slot_label);

    // A slot with one device lists its actions directly, one with several
    // gets a submenu per device, and an empty slot goes straight to the
    // device list.
    std::vector<const InputSystem::SlotBinding*> bound;
    for (const auto& binding : bindings) {
      if (binding.driver) {
        bound.push_back(&binding);
      }
    }
    if (bound.size() == 1) {
      add_device_items(slot_entry.get(), *bound[0]);
    } else {
      for (const auto* binding : bound) {
        auto device_entry =
            ui::WxMenuItem::Create(ui::MenuItem::Type::kPopup,
                                   wxString::FromUTF8(binding->display_name));
        add_device_items(device_entry.get(), *binding);
        slot_entry->AddChild(std::move(device_entry));
      }
    }

    // One entry per enumerated device, which picking adds to the slot.
    for (const auto& dev : devices) {
      const bool here = dev.bound_slot == static_cast<int>(slot);
      wxString device_label =
          here ? wxT("✓ ") + wxString::FromUTF8(dev.info.display_name)
               : wxString::FromUTF8(dev.info.display_name);
      InputDriver* driver = dev.driver;
      uint8_t driver_slot = dev.info.driver_slot;
      std::string stable_id = dev.info.stable_id;
      std::string display_name = dev.info.display_name;
      slot_entry->AddChild(ui::WxMenuItem::Create(
          ui::MenuItem::Type::kString, device_label, "",
          [this, slot, driver, driver_slot, stable_id, display_name]() {
            auto* is = emulator_ ? emulator_->input_system() : nullptr;
            if (!is) {
              return;
            }
            auto l = is->lock();
            is->BindSlot(slot, driver, driver_slot, stable_id, display_name);
          }));
    }

    parent->AddChild(std::move(slot_entry));
  }
}

void EmulatorWindow::RefreshProfileIcon() {
  if (!wx_toolbar_state_ || !wx_toolbar_state_->toolbar) {
    return;
  }
  auto* tb = wx_toolbar_state_->toolbar;

  auto* kernel_state = emulator_->kernel_state();
  auto* xs = kernel_state ? kernel_state->xam_state() : nullptr;
  auto* pm = xs ? xs->profile_manager() : nullptr;
  kernel::xam::UserProfile* signed_in = nullptr;
  if (pm) {
    for (uint8_t i = 0; i < XUserMaxUserCount; ++i) {
      if (auto* p = pm->GetProfile(i)) {
        signed_in = p;
        break;
      }
    }
  }

  auto decode_to_bundle = [](std::span<const uint8_t> data) -> wxBitmapBundle {
    if (data.empty()) {
      return {};
    }
    wxMemoryInputStream stream(data.data(), data.size());
    wxImage img;
    if (!img.LoadFile(stream, wxBITMAP_TYPE_ANY)) {
      return {};
    }
    if (img.GetWidth() != kToolbarIconSize ||
        img.GetHeight() != kToolbarIconSize) {
      img.Rescale(kToolbarIconSize, kToolbarIconSize, wxIMAGE_QUALITY_HIGH);
    }
    return wxBitmapBundle::FromBitmap(wxBitmap(img));
  };

  wxBitmapBundle bundle;
  if (signed_in) {
    // decode_to_bundle upscales a 32 px picture.
    bundle = decode_to_bundle(pm->GetAccountIcon(signed_in->xuid()));
  }
  if (!bundle.IsOk()) {
    bundle = wx_toolbar_state_->profile_default_bundle;
  }
  tb->SetToolBitmap(kToolIdProfile, bundle);

  if (wx_toolbar_state_->profile_label) {
    wxString text = _("Not logged in");
    if (signed_in && pm) {
      auto* accounts = pm->GetAccounts();
      auto it = accounts ? accounts->find(signed_in->xuid())
                         : decltype(accounts->end())();
      if (accounts && it != accounts->end()) {
        std::string gt = it->second.GetGamertagString();
        if (!gt.empty()) {
          text = wxString::FromUTF8(gt);
        }
      }
    }
    wx_toolbar_state_->profile_label->SetLabel(text);
  }
  tb->Refresh();
}

void EmulatorWindow::ShowNoProfilePrompt() {
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  if (!wx_window) {
    // wx dialogs need a GUI wxApp, even ones answered without being shown.
    XELOGI("No profile available");
    return;
  }
  wxWindow* parent = wx_window->frame();

  const bool offer_migration = emulator_->HasDataToMigrate();

  wxMessageDialog prompt(
      parent,
      _("There is no profile available. You will not be able to save "
        "without one.\n\nWould you like to create one now?"),
      _("No Profiles Found"), wxYES_NO | wxICON_QUESTION);
  // wxWidgets treats `&` as a mnemonic; `&&` renders as a single `&`.
  prompt.SetYesNoLabels(offer_migration ? _("Create profile && migrate data")
                                        : _("Create profile"),
                        _("Not now"));
  if (prompt.ShowModal() != wxID_YES) {
    return;
  }

  wxTextEntryDialog name_dlg(parent, _("Enter gamertag for new profile:"),
                             _("Create profile"));
  // Match the ImGui CreateProfileUI input cap (gamertag_[16]).
  name_dlg.SetMaxLength(15);
  if (name_dlg.ShowModal() != wxID_OK) {
    return;
  }
  wxString gamertag = name_dlg.GetValue();
  if (gamertag.IsEmpty()) {
    return;
  }
  std::string gt = gamertag.utf8_string();
  if (!kernel::xam::ProfileManager::IsGamertagValid(gt)) {
    wxMessageBox(_("Invalid gamertag."), _("Create profile"),
                 wxOK | wxICON_ERROR, parent);
    return;
  }

  auto* xs = emulator_->kernel_state() ? emulator_->kernel_state()->xam_state()
                                       : nullptr;
  auto* pm = xs ? xs->profile_manager() : nullptr;
  if (!pm) {
    return;
  }
  const bool created = pm->CreateProfile(gt, /*autologin=*/true,
                                         /*default_xuid=*/offer_migration);
  if (created && offer_migration) {
    const uint32_t failures = emulator_->DataMigration(0xB13EBABEBABEBABE);
    ShowWindowMessage(
        window_.get(), _("Data migration"),
        failures ? wxString::Format(
                       _("Some of your existing data couldn't be migrated to "
                         "the new profile. Items that failed: %u\n\nCheck "
                         "xenia.log for technical details."),
                       failures)
                 : _("Your existing data was migrated to the new profile."),
        failures ? wxICON_WARNING : wxICON_INFORMATION);
  }
  if (!created) {
    return;
  }

  wxMessageDialog add_games_prompt(
      parent,
      _("Would you like to add games now?\n\nYou can also do this later "
        "from File -> Add games."),
      _("Add Games"), wxYES_NO | wxICON_QUESTION);
  add_games_prompt.SetYesNoLabels(_("Add games"), _("Not now"));
  if (add_games_prompt.ShowModal() == wxID_YES) {
    FileAddGames();
  }
}

void EmulatorWindow::ToggleProfilesConfigDialog() {
  if (profile_dialog_) {
    profile_dialog_->CloseDialog();
    return;
  }

  profile_dialog_ =
      new ProfileConfigDialog(imgui_drawer(), this, emulator()->input_system());
  profile_dialog_->SetOnCloseCallback([this]() { profile_dialog_ = nullptr; });
}

void EmulatorWindow::ToggleFriendsDialog() {
  if (friends_dialog_) {
    friends_dialog_->CloseDialog();
    return;
  }

  friends_dialog_ =
      new kernel::xam::ui::FriendsUI(imgui_drawer(), emulator()->input_system(),
                                     emulator()->live_friends(), XUserIndexAny);
  friends_dialog_->set_close_callback([this]() { friends_dialog_ = nullptr; });
}

void EmulatorWindow::ToggleConfigDialog() { OpenConfigDialog(""); }

void EmulatorWindow::OpenConfigDialog(const std::string& category) {
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  AdvancedSettingsDialog dlg(wx_window ? wx_window->frame() : nullptr, this);
  if (!category.empty()) {
    dlg.SelectCategory(category);
  }
  dlg.ShowModal();
  RefreshControllersMenu();
  RefreshDevicesMenu();
}

void EmulatorWindow::ToggleAudioDialog() {
  if (audio_dialog_) {
    audio_dialog_->CloseDialog();
    audio_dialog_ = nullptr;
    return;
  }

  audio_dialog_ =
      new ui::ImGuiAudioDialog(imgui_drawer(), emulator()->input_system());
  audio_dialog_->SetOnCloseCallback([this, alive = library_fill_alive_]() {
    audio_dialog_ = nullptr;
    RefreshAudioIcon();
    if (alive->load(std::memory_order_relaxed)) {
      RefreshDevicesMenu();
    }
  });
  // The dialog draws on the UI thread, so refresh the icon directly (live).
  audio_dialog_->SetOnChangeCallback([this]() { RefreshAudioIcon(); });
}

void EmulatorWindow::ToggleMusicDialog() {
  if (music_dialog_) {
    music_dialog_->CloseDialog();
    music_dialog_ = nullptr;
    return;
  }

  music_dialog_ =
      new ui::ImGuiMusicDialog(imgui_drawer(), emulator()->input_system(),
                               emulator()->host_media_session());
  music_dialog_->SetOnCloseCallback([this]() { music_dialog_ = nullptr; });
}

void EmulatorWindow::ToggleMute() {
  uint32_t current = cvars::volume > 100 ? 100 : cvars::volume;
  if (current > 0) {
    pre_mute_volume_ = current;
    apu::SetVolume(0);
  } else {
    apu::SetVolume(pre_mute_volume_ > 0 ? pre_mute_volume_ : 100);
  }
  RefreshAudioIcon();
}

void EmulatorWindow::RefreshAudioIcon() {
  if (!wx_toolbar_state_ || !wx_toolbar_state_->toolbar) {
    return;
  }

  int percent = cvars::volume > 100 ? 100 : static_cast<int>(cvars::volume);

  // 0 = mute, 1 = low, 2 = mid, 3 = full.
  int bucket = 0;
  if (percent > 0) {
    bucket = percent <= 33 ? 1 : (percent <= 67 ? 2 : 3);
  }

  if (bucket != audio_icon_key_ && wx_toolbar_state_->audio_icon) {
    audio_icon_key_ = bucket;
    const wxBitmapBundle* bundle = &wx_toolbar_state_->audio_no_bundle;
    switch (bucket) {
      case 1:
        bundle = &wx_toolbar_state_->audio_low_bundle;
        break;
      case 2:
        bundle = &wx_toolbar_state_->audio_mid_bundle;
        break;
      case 3:
        bundle = &wx_toolbar_state_->audio_full_bundle;
        break;
      default:
        break;
    }
    wx_toolbar_state_->audio_icon->SetBitmap(*bundle);
    wx_toolbar_state_->audio_icon->SetToolTip(bucket == 0 ? _("Unmute")
                                                          : _("Mute"));
  }

  // HasFocus filters out the user-drag case: the slider already shows the
  // right value, and re-painting per drag tick lags noticeably.
  if (wx_toolbar_state_->audio_slider) {
    auto* slider = wx_toolbar_state_->audio_slider;
    if (!slider->HasFocus() && slider->GetValue() != percent) {
      slider->SetValue(percent);
    }
  }
}

void EmulatorWindow::RefreshHostDeviceIcons() {
  if (!emulator_initialized_ || !wx_toolbar_state_ ||
      !wx_toolbar_state_->toolbar) {
    return;
  }
  auto* tb = wx_toolbar_state_->toolbar;
  const auto refresh = [this, tb](int tool_id, HostDevice device,
                                  const wxBitmapBundle& bundle,
                                  const wxBitmapBundle& off_bundle) {
    const auto selected = emulator_->host_devices()->GetSelected(device);
    tb->SetToolBitmap(tool_id, selected.connected ? bundle : off_bundle);
    tb->SetToolShortHelp(tool_id, HostDeviceLabel(device, selected));
  };
  refresh(kToolIdMicrophone, HostDevice::kUsbMicrophone,
          wx_toolbar_state_->microphone_bundle,
          wx_toolbar_state_->microphone_off_bundle);
  refresh(kToolIdCamera, HostDevice::kCamera, wx_toolbar_state_->camera_bundle,
          wx_toolbar_state_->camera_off_bundle);
  tb->Refresh();
}

void EmulatorWindow::ShowHostDevicePopupMenu(int tool_id, HostDevice device) {
  if (!emulator_initialized_ || !wx_toolbar_state_ ||
      !wx_toolbar_state_->toolbar) {
    return;
  }
  if (device == HostDevice::kCamera) {
    emulator_->host_devices()->RescanCameras();
  }
  // Detached menu like ShowControllersPopupMenu.
  auto popup = ui::MenuItem::Create(ui::MenuItem::Type::kPopup, "");
  PopulateHostDeviceMenu(popup.get(), device);
  auto* wx_popup = dynamic_cast<ui::WxMenuItem*>(popup.get());
  auto* menu = wx_popup ? wx_popup->GetMenu() : nullptr;
  if (!menu) {
    return;
  }
  auto* tb = wx_toolbar_state_->toolbar;
  auto rect = tb->GetToolRect(tool_id);
  tb->PopupMenu(menu, rect.GetLeft(), rect.GetBottom());
}

void EmulatorWindow::PopulateHostDeviceMenu(ui::MenuItem* parent,
                                            HostDevice device) {
  for (const auto& choice : emulator_->host_devices()->GetChoices(device)) {
    wxString label = _("None");
    if (!choice.name.empty()) {
      label = wxControl::EscapeMnemonics(HostDeviceName(choice));
      if (!choice.connected) {
        label = wxString::Format(_("%s (not connected)"), label);
      }
    }
    parent->AddChild(
        ui::WxMenuItem::Create(ui::MenuItem::Type::kString,
                               choice.selected ? wxT("✓ ") + label : label, "",
                               [this, device, name = choice.name]() {
                                 SelectHostDevice(device, name);
                               }));
  }
}

std::vector<std::string> EmulatorWindow::GetSettingChoices(
    const std::string& name, const std::string& value) {
  std::vector<std::string> choices;
  if (const auto device = kernel::FindHostDevice(name)) {
    for (const auto& choice : emulator_->host_devices()->GetChoices(
             *device, ui::DisplayNameToCvarValue(name, value))) {
      choices.push_back(ui::CvarValueToDisplayName(name, choice.name));
    }
    return choices;
  }
  const auto& options = ui::GetKnownEnumOptions();
  auto it = options.find(name);
  if (it == options.end()) {
    return choices;
  }
  choices = it->second;
  // A network interface that is down stays a choice, so saving other settings
  // keeps it.
  if (name == "systemlink_cross_platform_interface" && !value.empty() &&
      std::ranges::find(choices, value) == choices.end()) {
    choices.push_back(value);
  }
  return choices;
}

void EmulatorWindow::RefreshDevicesMenu() {
  if (!emulator_initialized_ || !devices_menu_) {
    return;
  }
  RefreshHostDeviceIcons();
  const uint32_t volume = std::min(cvars::headset_volume, 100u);
  std::vector<std::vector<kernel::HostDeviceChoice>> choices;
  for (const auto device :
       {HostDevice::kHeadsetMicrophone, HostDevice::kHeadsetOutput,
        HostDevice::kUsbMicrophone, HostDevice::kCamera}) {
    choices.push_back(emulator_->host_devices()->GetChoices(device));
  }
  if (choices == devices_menu_choices_ && volume == devices_menu_volume_) {
    return;
  }
  devices_menu_choices_ = std::move(choices);
  devices_menu_volume_ = volume;
  while (devices_menu_->child_count() > 0) {
    devices_menu_->RemoveChild(devices_menu_->child(0));
  }
  auto headset_entry =
      ui::WxMenuItem::Create(ui::MenuItem::Type::kPopup, _("Headset"));
  auto add_device_menu = [this](ui::MenuItem* parent, HostDevice device) {
    auto entry = ui::WxMenuItem::Create(
        ui::MenuItem::Type::kPopup,
        wxControl::EscapeMnemonics(HostDeviceLabel(
            device, emulator_->host_devices()->GetSelected(device))));
    PopulateHostDeviceMenu(entry.get(), device);
    parent->AddChild(std::move(entry));
  };
  add_device_menu(headset_entry.get(), HostDevice::kHeadsetMicrophone);
  add_device_menu(headset_entry.get(), HostDevice::kHeadsetOutput);

  auto volume_entry = ui::WxMenuItem::Create(
      ui::MenuItem::Type::kPopup, wxString::Format(_("Volume: %u%%"), volume));
  for (uint32_t step = 0; step <= 10; ++step) {
    const uint32_t percent = 100 - step * 10;
    const wxString label = wxString::Format("%u%%", percent);
    volume_entry->AddChild(ui::WxMenuItem::Create(
        ui::MenuItem::Type::kString,
        percent == volume ? wxT("✓ ") + label : label, "",
        [this, percent]() { SelectHeadsetVolume(percent); }));
  }
  headset_entry->AddChild(std::move(volume_entry));
  devices_menu_->AddChild(std::move(headset_entry));

  add_device_menu(devices_menu_, HostDevice::kUsbMicrophone);
  add_device_menu(devices_menu_, HostDevice::kCamera);
  window_->CompleteMainMenuItemsUpdate();
}

void EmulatorWindow::ShowVoiceChatMenu() {
  auto* menu = CreateGuideMenu();
  auto add_device = [this, menu](const std::string& label, HostDevice device) {
    menu->AddAction(label + GuideHostDeviceName(
                                emulator_->host_devices()->GetSelected(device)),
                    [this, device]() { ShowVoiceChatDeviceMenu(device); });
  };
  add_device("Microphone: ", HostDevice::kHeadsetMicrophone);
  add_device("Output: ", HostDevice::kHeadsetOutput);
  menu->Show();
}

void EmulatorWindow::ShowVoiceChatDeviceMenu(HostDevice device) {
  auto* menu = CreateGuideMenu();
  for (const auto& choice : emulator_->host_devices()->GetChoices(device)) {
    const std::string label = GuideHostDeviceName(choice);
    // Back to the voice chat menu, to show what's selected now.
    menu->AddAction(choice.selected ? "✓ " + label : label,
                    [this, device, name = choice.name]() {
                      SelectHostDevice(device, name);
                      ShowVoiceChatMenu();
                    });
  }
  menu->Show();
}

void EmulatorWindow::SelectHostDevice(HostDevice device,
                                      const std::string& name) {
  emulator_->host_devices()->Select(device, name);
  config::SaveConfig();
  // Deferred, since it destroys the menu item this is called from.
  app_context_.CallInUIThreadDeferred([this]() { RefreshDevicesMenu(); });
}

void EmulatorWindow::SelectHeadsetVolume(uint32_t percent) {
  apu::SetHeadsetVolumePersistent(percent);
  config::SaveConfig();
  // Deferred, since it destroys the menu item this is called from.
  app_context_.CallInUIThreadDeferred([this]() { RefreshDevicesMenu(); });
}

void EmulatorWindow::ToggleControllerVibration() {
  auto input_sys = emulator()->input_system();
  if (input_sys) {
    auto input_lock = input_sys->lock();

    input_sys->ToggleVibration();

    if (emulator_->kernel_state()) {
      emulator_->kernel_state()->BroadcastNotification(
          kXNotificationSystemProfileSettingChanged,
          static_cast<uint32_t>(input_sys->GetConnectedSlots().count()));
    }

    // Save the config to disk
    config::SaveConfig();

    // Show notification
    bool vibration_enabled = input_sys->GetVibrationCvar();
    std::string status = vibration_enabled ? "On" : "Off";

    app_context_.CallInUIThread([this, status]() {
      if (imgui_drawer()) {
        new ui::HostNotificationWindow(
            imgui_drawer(), "Controller Vibration",
            fmt::format("Vibration is now {}", status), 0);
      }
    });
  }
}

// The Live sessions hosted over the internet now, by title.
void EmulatorWindow::ShowLiveSessions() {
  LaunchWebBrowser("https://has207.github.io/xenia-edge/sessions/");
}

void EmulatorWindow::ShowFAQ() {
  LaunchWebBrowser("https://github.com/has207/xenia-edge#faq");
}

void EmulatorWindow::ShowBuildCommit() {
#ifdef XE_BUILD_IS_PR
  LaunchWebBrowser(
      "https://github.com/has207/xenia-edge/pull/" XE_BUILD_PR_NUMBER);
#else
  LaunchWebBrowser(
      "https://github.com/has207/xenia-edge/commit/" XE_BUILD_COMMIT);
#endif
}

void EmulatorWindow::ShowAbout() {
  wxAboutDialogInfo info;
  {
    wxMemoryInputStream stream(ui::embedded_app_icon::_256_png_data,
                               ui::embedded_app_icon::_256_png_size);
    wxImage image(stream);
    if (image.IsOk()) {
      wxIcon icon;
      icon.CopyFromBitmap(wxBitmap(image));
      info.SetIcon(icon);
    }
  }
  info.SetName("Xenia Edge");
#ifdef XE_BUILD_VERSION
  info.SetVersion(XE_BUILD_VERSION);
#else
  info.SetVersion(wxString::Format("%s@%s (%s)", XE_BUILD_BRANCH,
                                   XE_BUILD_COMMIT_SHORT, XE_BUILD_DATE));
#endif
  info.SetDescription(_("Experimental fork of Xenia Canary."));

  auto* wx_window = static_cast<ui::WxWindow*>(window_.get());
  wxWindow* parent = wx_window ? wx_window->frame() : nullptr;
#if wxUSE_MODAL_ABOUT_DIALOG
  AboutDialog dlg(info, parent);
  dlg.ShowModal();
#else
  (new AboutDialog(info, parent))->Show();
#endif
}

void EmulatorWindow::UpdateTitle() {
  xe::StringBuffer sb;
  sb.Append(base_title_);

  // Title information, if available
  if (emulator()->is_title_open()) {
    uint32_t title_id = emulator()->title_id();
    std::string title_version = emulator()->title_version();
    // XeFu shows the original Xbox game it runs, its build as the module. A
    // title update of the game shows its own version. Another executable keeps
    // the game's title id, which its per-game config is kept under.
    if (title_id == kXeFuTitleId) {
      const auto& game = emulator()->xbox_game();
      const auto running = emulator()->running_xbe();
      const vfs::XbeMetadata* shown = game ? &*game : nullptr;
      if (running && (!game || running->title_id == game->title_id)) {
        shown = &*running;
      }
      if (shown) {
        title_id = shown->title_id;
        title_version = shown->version ? VersionToString(shown->version) : "";
      }
    }
    sb.AppendFormat(" [{:08X}", title_id);
    if (!title_version.empty()) {
      sb.Append(" v");
      sb.Append(title_version);
    }

    // Show disc number for multi-disc titles and non-default XEX name
    auto executable_module = emulator()->kernel_state()->GetExecutableModule();
    if (executable_module) {
      if (executable_module->is_multi_disc_title()) {
        sb.AppendFormat(" Disc {}", emulator()->current_disc_number());
      }

      // Show XEX name if it's not default.xex
      auto module_name = executable_module->name();
      auto module_name_lower = xe::utf8::lower_ascii(module_name);
      if (!module_name.empty() && module_name_lower != "default") {
        sb.Append(" ");
        sb.Append(module_name);
      }
    }

    sb.Append("]");

    auto title_name = emulator()->title_name();
    if (!title_name.empty()) {
      sb.Append(" ");
      sb.Append(title_name);
    }
  }

  std::string graphics_name;
  std::string graphics_suffix;
  auto graphics_system = emulator()->graphics_system();
  if (graphics_system) {
    graphics_name = graphics_system->name();
    auto command_processor = graphics_system->command_processor();
    if (command_processor) {
      graphics_suffix = command_processor->GetTitleStateSuffix();
    }
  }
  std::string audio_name;
  auto audio_system = emulator()->audio_system();
  if (audio_system) {
    audio_name = audio_system->name();
  }
  std::string cpu_name;
  auto processor = emulator()->processor();
  if (processor && processor->backend()) {
    cpu_name = processor->backend()->name();
  }
  if (!graphics_name.empty() || !cpu_name.empty()) {
    sb.Append(" <");
    if (!graphics_name.empty()) {
      sb.Append(graphics_name);
      sb.Append(graphics_suffix);
      if (!audio_name.empty()) {
        sb.Append(" - ");
        sb.Append(audio_name);
      }
    }
    if (!cpu_name.empty()) {
      if (!graphics_name.empty()) {
        sb.Append(" - ");
      }
      sb.Append(cpu_name);
    }
    sb.Append(">");
  }

  if (graphics_system && emulator()->is_title_open()) {
    sb.AppendFormat(" {:.2f} FPS", graphics_system->GetFramesPerSecond());
  }

  if (Clock::guest_time_scalar() != 1.0) {
    sb.AppendFormat(" (@{:.2f}x)", Clock::guest_time_scalar());
  }

  const char* shader_status = nullptr;
  if (initializing_shader_storage_) {
    sb.Append(" (Preloading shaders\u2026)");
    shader_status = "Preloading shaders...";
  } else if (compiling_shaders_) {
    sb.Append(" (Compiling shaders\u2026)");
    shader_status = "Compiling shaders...";
  }
  if (presenter_painting_) {
    presenter_painting_->SetShaderStatusFromUIThread(shader_status);
  }

  patcher::Patcher* patcher = emulator()->patcher();
  if (patcher && patcher->IsAnyPatchApplied()) {
    sb.Append(" [Patches Applied]");
  }

  patcher::PluginLoader* pluginloader = emulator()->plugin_loader();
  if (pluginloader && pluginloader->IsAnyPluginLoaded()) {
    sb.Append(" [Plugins Loaded]");
  }

  window_->SetTitle(sb.to_string_view());
}

void EmulatorWindow::SetInitializingShaderStorage(bool initializing) {
  if (initializing_shader_storage_ == initializing) {
    return;
  }
  initializing_shader_storage_ = initializing;
  UpdateTitle();
}

void EmulatorWindow::StartFrameRateTimer() {
  if (!frame_rate_timer_) {
    frame_rate_timer_ = std::make_unique<wxTimer>();
    frame_rate_timer_->Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
      UpdateTitle();
      if (presenter_painting_) {
        presenter_painting_->RefreshFrameRateOverlayFromUIThread();
      }
    });
  }
  // The frame rate is measured over half a second.
  constexpr int kFrameRateUpdateMs = 500;
  frame_rate_timer_->Start(kFrameRateUpdateMs);
}

void EmulatorWindow::SetCompilingShaders(bool compiling) {
  if (!compiling_shaders_hide_timer_) {
    compiling_shaders_hide_timer_ = std::make_unique<wxTimer>();
    compiling_shaders_hide_timer_->Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
      compiling_shaders_ = false;
      UpdateTitle();
    });
  }
  if (!compiling) {
    // Held a moment, a game drawing new shaders every frame drains the queue
    // in between.
    if (compiling_shaders_) {
      constexpr int kHoldMs = 500;
      compiling_shaders_hide_timer_->StartOnce(kHoldMs);
    }
    return;
  }
  compiling_shaders_hide_timer_->Stop();
  if (!compiling_shaders_) {
    compiling_shaders_ = true;
    UpdateTitle();
  }
}

void EmulatorWindow::PollGamepads() {
  X_INPUT_STATE state;

  constexpr std::chrono::milliseconds thread_delay(75);

  auto input_sys = emulator_->input_system();

  // Last-seen button mask per user, for rising-edge detection of the guide and
  // activate buttons (which must never repeat).
  std::array<uint16_t, XUserMaxUserCount> previous_buttons{};

  // A held direction repeats like a key: one move, a pause, then a steady
  // stream, so crossing a long list doesn't mean tapping. Timed rather than
  // counted in ticks so the rate holds if thread_delay changes.
  constexpr std::chrono::milliseconds nav_repeat_delay(400);
  constexpr std::chrono::milliseconds nav_repeat_interval(120);
  std::array<uint16_t, XUserMaxUserCount> nav_held{};
  std::array<std::chrono::steady_clock::time_point, XUserMaxUserCount>
      nav_repeat_at{};

  if (input_sys) {
    while (gamepad_poll_running_) {
      // Collect controller states while holding the lock
      std::array<std::pair<bool, X_INPUT_STATE>, XUserMaxUserCount>
          controller_states;
      {
        auto input_lock = input_sys->lock();
        for (uint32_t user_index = 0; user_index < XUserMaxUserCount;
             ++user_index) {
          X_RESULT result = input_sys->GetState(
              user_index, X_INPUT_FLAG::X_INPUT_FLAG_GAMEPAD, &state);
          controller_states[user_index] = {result == X_ERROR_SUCCESS, state};
        }
      }  // Lock is released here when input_lock goes out of scope

      // Process input without holding the lock
      for (uint32_t user_index = 0; user_index < XUserMaxUserCount;
           ++user_index) {
        if (controller_states[user_index].first) {
          uint16_t buttons =
              controller_states[user_index].second.gamepad.buttons;
          // Guide alone toggles the context menu, once per press.
          if (cvars::guide_button && buttons == X_INPUT_GAMEPAD_GUIDE &&
              previous_buttons[user_index] != X_INPUT_GAMEPAD_GUIDE) {
            app_context_.CallInUIThread([this]() { ToggleContextMenu(false); });
          }

          // Game list navigation: only when no title is running. Edge-detect
          // against the previous tick so a held d-pad doesn't run away.
          if (!emulator_->is_title_open() && game_list_panel_) {
            uint16_t pressed = buttons & ~previous_buttons[user_index];
            // Cards are a grid, so all four directions carry meaning: sideways
            // within a row, up and down by a whole row.
            constexpr uint16_t kNavigationDirections =
                X_INPUT_GAMEPAD_DPAD_UP | X_INPUT_GAMEPAD_DPAD_DOWN |
                X_INPUT_GAMEPAD_DPAD_LEFT | X_INPUT_GAMEPAD_DPAD_RIGHT;

            const uint16_t held = buttons & kNavigationDirections;
            const auto now = std::chrono::steady_clock::now();
            uint16_t navigate = 0;
            if (!held) {
              nav_held[user_index] = 0;
            } else if (held != nav_held[user_index]) {
              // A new direction moves at once, then waits out the delay.
              nav_held[user_index] = held;
              nav_repeat_at[user_index] = now + nav_repeat_delay;
              navigate = held;
            } else if (now >= nav_repeat_at[user_index]) {
              nav_repeat_at[user_index] = now + nav_repeat_interval;
              navigate = held;
            }

            // Launching is edge-triggered: repeating it would relaunch.
            const bool activate = (pressed & X_INPUT_GAMEPAD_A) != 0;
            if (navigate || activate) {
              app_context_.CallInUIThread([this, navigate, activate]() {
                // A launch hides the list before the title is open, and a
                // press then would relaunch the selected title.
                if (!game_list_panel_ || !game_list_panel_->IsShownOnScreen()) {
                  return;
                }
                using Direction = GameListPanel::Direction;
                if (navigate & X_INPUT_GAMEPAD_DPAD_UP) {
                  game_list_panel_->MoveSelection(Direction::kUp);
                } else if (navigate & X_INPUT_GAMEPAD_DPAD_DOWN) {
                  game_list_panel_->MoveSelection(Direction::kDown);
                } else if (navigate & X_INPUT_GAMEPAD_DPAD_LEFT) {
                  game_list_panel_->MoveSelection(Direction::kLeft);
                } else if (navigate & X_INPUT_GAMEPAD_DPAD_RIGHT) {
                  game_list_panel_->MoveSelection(Direction::kRight);
                }
                if (activate) {
                  game_list_panel_->ActivateSelected();
                }
              });
            }
          }
          previous_buttons[user_index] = buttons;
        } else {
          previous_buttons[user_index] = 0;
        }
      }

      xe::threading::Sleep(thread_delay);
    }
  }
}

std::string EmulatorWindow::CanonicalizeFileExtension(
    const std::filesystem::path& path) {
  return xe::utf8::lower_ascii(xe::path_to_utf8(path.extension()));
}

bool EmulatorWindow::SpawnEmulatorProcess(
    const std::vector<std::string>& args, const std::string& target,
    const std::filesystem::path& program) {
  const std::filesystem::path executable_path =
      program.empty() ? xe::filesystem::GetExecutablePath() : program;

  // The new process continues this session: it takes this one's options and
  // appends to the log rather than truncating it. Positional arguments are the
  // game file, which |target| replaces.
  std::vector<std::string> child_args;
  auto forward_arg = [&](std::string arg) {
    if (!IsLaunchOnlyArg(arg)) {
      child_args.push_back(std::move(arg));
    }
  };
#if XE_PLATFORM_WIN32
  int parent_argc = 0;
  wchar_t** parent_argv = CommandLineToArgvW(GetCommandLineW(), &parent_argc);
  if (parent_argv) {
    for (int i = 1; i < parent_argc; ++i) {
      if (parent_argv[i][0] == L'-') {
        forward_arg(
            xe::to_utf8(reinterpret_cast<const char16_t*>(parent_argv[i])));
      }
    }
    LocalFree(parent_argv);
  }
#else
  for (int i = 1; i < xe::ui::g_argc; ++i) {
    if (xe::ui::g_argv[i][0] == '-') {
      forward_arg(xe::ui::g_argv[i]);
    }
  }
#endif
  child_args.push_back("--log_append=true");
  child_args.insert(child_args.end(), args.begin(), args.end());
  if (auto* input_system = emulator_ ? emulator_->input_system() : nullptr) {
    auto lock = input_system->lock();
    std::string slot_bindings =
        input_system->SerializeSlotBindingsForPassthrough();
    if (!slot_bindings.empty()) {
      child_args.push_back("--slot_bindings_passthrough=" + slot_bindings);
    }
  }
  if (!cvars::microphone.empty()) {
    child_args.push_back("--microphone=" + cvars::microphone);
  }
  if (!cvars::headset_microphone.empty()) {
    child_args.push_back("--headset_microphone=" + cvars::headset_microphone);
  }
  if (!cvars::camera.empty()) {
    child_args.push_back("--camera=" + cvars::camera);
  }
  if (!target.empty()) {
    child_args.push_back(target);
  }

#if XE_PLATFORM_WIN32
  std::u16string command_line =
      QuoteCommandLineArg(xe::path_to_utf16(executable_path));
  for (const std::string& arg : child_args) {
    command_line += u' ';
    command_line += QuoteCommandLineArg(xe::to_utf16(arg));
  }
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi = {};
  if (!CreateProcessW(nullptr, reinterpret_cast<wchar_t*>(command_line.data()),
                      nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr,
                      nullptr, &si, &pi)) {
    XELOGE("Failed to launch new process: {}", GetLastError());
    return false;
  }
  // Allow the new process to bring itself to the foreground
  AllowSetForegroundWindow(pi.dwProcessId);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
#else
  std::string gamemode_cmd;
#if XE_PLATFORM_LINUX
  if (cvars::use_gamemode) {
    gamemode_cmd = "gamemoderun";
  }
#endif
#if XE_PLATFORM_MAC
  // Returning to the game list, the per-title rosetta override shouldn't follow
  // back, so use native there.
  const char* arch_flag =
      RosettaArchFlagIfSwitchNeeded(!target.empty() && cvars::use_rosetta);
#else
  const char* arch_flag = nullptr;
#endif
  // Built before the fork, so the child only adjusts its environment and
  // execs.
  std::string executable = executable_path.string();
  std::vector<const char*> argv;
  if (!gamemode_cmd.empty()) {
    argv.push_back(gamemode_cmd.c_str());
  }
  if (arch_flag) {
    argv.push_back("arch");
    argv.push_back(arch_flag);
  }
  argv.push_back(executable.c_str());
  for (const std::string& arg : child_args) {
    argv.push_back(arg.c_str());
  }
  argv.push_back(nullptr);

  setenv("XENIA_WAIT_FOR_PID",
         std::to_string(static_cast<long>(getpid())).c_str(), 1);
  pid_t pid = fork();
  if (pid == 0) {
#if XE_PLATFORM_LINUX
    // unsetenv on the false branch: the env var is inherited across the
    // UI <-> title spawn chain, so a stale "1" from a previous launch would
    // otherwise outlive the unchecked cvar.
    if (cvars::use_mangohud) {
      setenv("MANGOHUD", "1", 1);
    } else {
      unsetenv("MANGOHUD");
    }
    if (!cvars::use_gamemode) {
      StripGameModeFromLdPreload();  // GameMode off → drop any inherited wrap
    }
#endif
#if XE_PLATFORM_MAC
    if (cvars::use_metal_hud) {
      setenv("MTL_HUD_ENABLED", "1", 1);
    } else {
      unsetenv("MTL_HUD_ENABLED");
    }
#endif
    if (!gamemode_cmd.empty()) {
      execvp(gamemode_cmd.c_str(), const_cast<char**>(argv.data()));
    } else if (arch_flag) {
      execvp("arch", const_cast<char**>(argv.data()));
    } else {
      execv(executable.c_str(), const_cast<char**>(argv.data()));
    }
    _exit(1);
  }
  if (pid < 0) {
    XELOGE("Failed to fork process");
    return false;
  }
#endif
  return true;
}

void EmulatorWindow::LaunchTitleInNewProcess(
    const std::filesystem::path& path_to_file, bool boot_animation) {
  // Verify the file exists
  if (!path_to_file.empty() && !std::filesystem::exists(path_to_file)) {
    XELOGE("Cannot launch title - file not found: {}",
           xe::strip_pii(xe::path_to_utf8(path_to_file)));
    return;
  }

  // Tell game process to return to UI when it exits
  std::vector<std::string> args = {"--return_to_ui=true"};
  if (boot_animation) {
    args.push_back("--boot_animation=true");
  }
  if (!SpawnEmulatorProcess(args, xe::path_to_utf8(path_to_file))) {
    return;
  }

  XELOGI("Launched title in new process: {}",
         xe::strip_pii(xe::path_to_utf8(path_to_file)));

  // Exit UI process - game process will spawn new UI when it exits
  xe::FlushLog();
  app_context_.QuitFromUIThread();
}

void EmulatorWindow::NoteMissingTitleUpdate(uint32_t title_id) {
  auto* kernel_state = emulator_->kernel_state();
  auto* profiles =
      kernel_state ? kernel_state->xam_state()->profile_manager() : nullptr;
  if (!cvars::apply_title_update || !profiles || !imgui_drawer() ||
      kernel::IsSystemTitle(title_id) ||
      GetKnownTitleUpdates(title_id).empty()) {
    return;
  }
  const auto folder =
      profiles->GetProfileContentPath(0, title_id, XContentType::kInstaller);
  std::error_code ec;
  if (std::filesystem::exists(folder, ec) &&
      !std::filesystem::is_empty(folder, ec)) {
    return;
  }
  new ui::HostNotificationWindow(
      imgui_drawer(), "Title Update",
      "An update exists for this game but none is installed.", 0);
}

void EmulatorWindow::OfferTitleUpdate(const std::filesystem::path& path) {
  auto* kernel_state = emulator_->kernel_state();
  auto* profiles =
      kernel_state ? kernel_state->xam_state()->profile_manager() : nullptr;
  if (!cvars::apply_title_update || !cvars::offer_title_updates || !profiles) {
    return;
  }
  // A release the library lists is known without reading its file.
  const LibraryEntry* entry = nullptr;
  std::optional<TitleUpdateRelease> release;
  if (game_library_) {
    for (const auto& candidate : game_library_->entries()) {
      const auto disc =
          std::ranges::find(candidate.paths, path, &LibraryPath::path);
      if (disc != candidate.paths.end()) {
        entry = &candidate;
        release = LibraryTitleUpdateRelease(candidate, *disc);
        break;
      }
    }
  }
  if (!entry) {
    release = ReadTitleUpdateRelease(path);
  }
  if (!release || kernel::IsSystemTitle(release->title_id)) {
    return;
  }
  const auto& known = GetKnownTitleUpdates(release->title_id);
  if (known.empty()) {
    return;
  }
  const auto folder = profiles->GetProfileContentPath(0, release->title_id,
                                                      XContentType::kInstaller);
  const uint32_t installed =
      InstalledTitleUpdateNumber(folder, release->version);
  // A title known for other releases only is offered too while none is
  // installed, since xboxunity.net can have one for this release.
  std::error_code ec;
  if (!FindNewerTitleUpdate(known, *release, installed) &&
      std::filesystem::exists(folder, ec) &&
      !std::filesystem::is_empty(folder, ec)) {
    return;
  }

  std::string name;
  if (entry) {
    name = entry->name;
  } else if (const auto* info = GetGameTitleInfo(release->title_id)) {
    name = info->name;
  }
  if (name.empty()) {
    name = fmt::format("{:08X}", release->title_id);
  }
  auto* wx_window = dynamic_cast<ui::WxWindow*>(window_.get());
  ShowTitleUpdateDialog(wx_window ? wx_window->frame() : nullptr, *release,
                        installed, path, wxString::FromUTF8(name), folder,
                        /*at_launch=*/true);
}

void EmulatorWindow::JoinFromDiscord(const kernel::xam::JoinTicket& ticket) {
  auto* kernel_state = emulator_->kernel_state();
  if (!kernel_state) {
    return;
  }
  kernel::xam::AcceptJoin(kernel_state, ticket);
  // The running game is told of the invite.
  if (emulator_->is_title_open() &&
      emulator_->game_title_id() == ticket.game_title_id) {
    return;
  }
  const auto* entry = game_library_
                          ? game_library_->FindByTitle(ticket.game_title_id)
                          : nullptr;
  if (!entry || entry->paths.empty()) {
    XELOGW("Discord: title {:08X} to join isn't in the library",
           ticket.game_title_id);
    if (imgui_drawer()) {
      new ui::HostNotificationWindow(
          imgui_drawer(), "Can't join",
          fmt::format("Title {:08X} isn't in your library",
                      ticket.game_title_id),
          0);
    }
    return;
  }
  RunTitle(entry->default_path().path);
}

xe::X_STATUS EmulatorWindow::RunTitle(const std::filesystem::path& path_to_file,
                                      bool boot_animation,
                                      std::vector<uint8_t> launch_data) {
  std::error_code ec = {};
  bool titleExists = std::filesystem::exists(path_to_file, ec);

  if (path_to_file.empty() || !titleExists) {
    std::string log_msg =
        fmt::format("Failed to launch title path is {}.",
                    path_to_file.empty() ? "empty" : "invalid");

    if (!path_to_file.empty() && !titleExists) {
      log_msg.append(fmt::format("\nProvided Path: {}", path_to_file));
    }

    if (ec) {
      log_msg.append(fmt::format("\nExtended message info: {} ({:08X})",
                                 ec.message(), ec.value()));
    }

    XELOGE("{}", log_msg);

    ShowWindowMessage(
        window_.get(), _("Title not found"),
        path_to_file.empty()
            ? _("No file path is set for this title.")
            : wxString::Format(
                  _("File not found:\n%s"),
                  wxString::FromUTF8(xe::path_to_utf8(path_to_file))),
        wxICON_WARNING);

    return X_STATUS_NO_SUCH_FILE;
  }

  // Launching now would race the relaunch or reset under way.
  if (emulator_->is_relaunching()) {
    XELOGW("RunTitle: relaunch or reset in progress, ignoring");
    return X_STATUS_UNSUCCESSFUL;
  }

  if (emulator_->is_title_open()) {
    auto abs_path = std::filesystem::absolute(path_to_file);
    config::ReloadConfig();
    const uint32_t title_id = config::LoadGameConfigForFile(abs_path);
    OfferTitleUpdate(abs_path);
    {
      auto res = xe::gpu::GraphicsSystem::GetInternalDisplayResolution();
      window_->SetDesiredLogicalSize(res.first, res.second);
      if (auto* wx = dynamic_cast<ui::WxWindow*>(window_.get())) {
        wx->EnsureInitialRenderSurfaceSize();
      }
    }
    auto host_path = xe::path_to_utf8(abs_path);
    if (Emulator::CanRelaunchInProcess()) {
      emulator_->set_launching_title_id(title_id);
      // Detached non-guest thread: RelaunchTitle terminates all guest threads.
      auto* emulator = emulator_;
      std::thread([emulator, host_path = std::move(host_path),
                   launch_data = std::move(launch_data)]() mutable {
        emulator->RelaunchTitle(host_path, /*launch_module=*/{},
                                /*launch_flags=*/0, std::move(launch_data),
                                /*from_title=*/false);
      }).detach();
      return X_STATUS_SUCCESS;
    }
    // Otherwise spawn a fresh process (same path as the kernel relaunch).
    auto cb = emulator_->on_launch_new_title();
    if (cb) {
      cb(host_path, /*launch_module=*/{}, /*launch_flags=*/0,
         fmt::format("{:02X}", fmt::join(launch_data, "")), /*xbox_disc=*/{},
         /*package=*/{}, /*back_uri=*/{});
    }
    return X_STATUS_UNSUCCESSFUL;
  }

  // Guard against re-entry — a rapid double-click would otherwise spawn
  // two concurrent LaunchPath threads.
  if (target_pending_launch_) {
    XELOGW("RunTitle: launch already in progress, ignoring");
    return X_STATUS_UNSUCCESSFUL;
  }

  // Prevent crashing the emulator by not loading a game if a game is already
  // loaded.
  auto abs_path = std::filesystem::absolute(path_to_file);

  auto extension = CanonicalizeFileExtension(abs_path);

  if (extension == ".7z" || extension == ".zip" || extension == ".rar" ||
      extension == ".tar" || extension == ".gz") {
    xe::ShowSimpleMessageBox(
        xe::SimpleMessageBoxType::Error,
        fmt::format(
            "Unsupported format!\n"
            "Xenia does not support running software in an archived format."));

    return X_STATUS_UNSUCCESSFUL;
  }

  bool spawn_fresh = !Emulator::CanRelaunchInProcess();
#if XE_PLATFORM_LINUX
  // gamemoderun wraps the process via LD_PRELOAD (which fork inherits) and an
  // in-process launch can't add or drop it. Like the gpu/apu respawn below,
  // spawn when the desired state (cvar) differs from the actual (already
  // wrapped?), so toggling GameMode takes effect on the next launch.
  const char* ld_preload = std::getenv("LD_PRELOAD");
  const bool already_under_gamemode =
      ld_preload && std::strstr(ld_preload, "gamemodeauto");
  spawn_fresh |= cvars::use_gamemode != already_under_gamemode;
  // MangoHud reads MANGOHUD at Vulkan init, so an in-process launch can't turn
  // it on. Spawn when the cvar wants it but it's not already in the environment
  // (inherited from an earlier launch, or set externally).
  const char* mangohud = std::getenv("MANGOHUD");
  const bool mangohud_active = mangohud && mangohud[0] != '0';
  spawn_fresh |= cvars::use_mangohud && !mangohud_active;
#endif
#if XE_PLATFORM_MAC
  // The Metal HUD reads MTL_HUD_ENABLED at Metal init, so an in-process launch
  // can't turn it on. Spawn when the cvar wants it but it's not already set
  // (inherited from an earlier launch, or set externally).
  const char* mtl_hud = std::getenv("MTL_HUD_ENABLED");
  const bool mtl_hud_active = mtl_hud && mtl_hud[0] != '0';
  spawn_fresh |= cvars::use_metal_hud && !mtl_hud_active;
#endif
  if (spawn_fresh) {
    // Per-game overrides first — the spawned child inherits the resulting
    // cvars.
    config::ReloadConfig();
    config::LoadGameConfigForFile(abs_path);
    OfferTitleUpdate(abs_path);
    LaunchTitleInNewProcess(abs_path, boot_animation);
    return X_STATUS_SUCCESS;
  }

  // Drop the previous title's subsystems (if any) and pick up current cvars
  // — including per-game gpu/apu overrides applied by LoadGameConfigForFile —
  // before bringing graphics/audio back up.
  ShutdownGraphicsSystemPresenterPainting();
  emulator_->ShutdownSubsystems();
  config::ReloadConfig();
  const uint32_t title_id = config::LoadGameConfigForFile(abs_path);
  OfferTitleUpdate(abs_path);
  // Backend switches in-process leave residual driver/loader state behind, so
  // when the gpu/apu cvar (after per-game overrides) doesn't match the live
  // backend, restart the process cleanly via the spawn path.
  const auto& last_gpu = emulator_->active_gpu_backend();
  const auto& last_apu = emulator_->active_apu_backend();
  if ((!last_gpu.empty() && last_gpu != cvars::gpu) ||
      (!last_apu.empty() && last_apu != cvars::apu)) {
    XELOGI("RunTitle: backend changed (gpu {} -> {}, apu {} -> {}); respawning",
           last_gpu, cvars::gpu, last_apu, cvars::apu);
    LaunchTitleInNewProcess(abs_path, boot_animation);
    return X_STATUS_SUCCESS;
  }
  if (auto status = emulator_->SetupSubsystems(); XFAILED(status)) {
    XELOGE("Failed to setup subsystems: {:08X}", status);
    OnLaunchFailed();
    return status;
  }
  // Toggle before swap chain creation so it picks up the right size. Entering
  // fullscreen activates the window.
  if (cvars::fullscreen && !window_->IsFullscreen() && MayTakeFocus()) {
    SetFullscreen(true);
  }
  {
    auto res = xe::gpu::GraphicsSystem::GetInternalDisplayResolution();
    window_->SetDesiredLogicalSize(res.first, res.second);
    // Render must be the visible center pane before swap chain creation —
    // otherwise the surface has zero area and vkCreateSwapchainKHR fails.
    target_pending_launch_ = true;
    ApplyContentVisibility();
    if (auto* wx = dynamic_cast<ui::WxWindow*>(window_.get())) {
      wx->EnsureInitialRenderSurfaceSize();
    }
  }
  SetupGraphicsSystemPresenterPainting();
  // LaunchPath blocks for seconds; run it off the UI thread so the
  // toolbar/render transition paints immediately. Post-launch work goes
  // back to the UI thread via CallAfter.
  auto* emulator = emulator_;
  emulator->set_launching_title_id(title_id);
  if (boot_animation) {
    emulator->RequestBootAnimation();
  }
  std::thread([this, emulator, abs_path]() {
    auto result = emulator->LaunchPath(abs_path);
    if (result) {
      XELOGE("Failed to launch target: {:08X}", result);
      // Whatever of the title loaded goes, as when one stops.
      emulator->ResetTitle();
    }
    wxTheApp->CallAfter([this, result, abs_path]() {
      if (result) {
        OnLaunchFailed();
      } else {
        auto xam =
            emulator_->kernel_state()->GetKernelModule<kernel::xam::XamModule>(
                "xam.xex");
        xam->loader_data().host_path = xe::path_to_utf8(abs_path);
        ApplyContentVisibility();
      }
    });
  }).detach();

  return X_STATUS_SUCCESS;
}

std::filesystem::path EmulatorWindow::GetFilePickerInitialDirectory() const {
  auto kernel_state = emulator_->kernel_state();
  auto xam_state = kernel_state ? kernel_state->xam_state() : nullptr;
  auto profile_manager = xam_state ? xam_state->profile_manager() : nullptr;
  if (!profile_manager || !game_library_) {
    return {};
  }

  // Recency from play data (newest first); the launch path from the library.
  for (const auto& title : profile_manager->ScanAllProfilesForTitles()) {
    auto* entry = game_library_->FindByTitle(title.title_id);
    if (!entry || entry->paths.empty()) {
      continue;
    }
    const auto& path = entry->default_path().path;
    std::error_code ec;
    if (!path.empty() && std::filesystem::exists(path, ec)) {
      auto parent_dir = path.parent_path();
      if (!parent_dir.empty() && std::filesystem::exists(parent_dir, ec)) {
        return parent_dir;
      }
    }
  }

  return {};
}

void EmulatorWindow::ClearDialogs() {
  if (postprocessing_dialog_) {
    postprocessing_dialog_->CloseDialog();
    postprocessing_dialog_ = nullptr;
  }
  if (performance_dialog_) {
    performance_dialog_->CloseDialog();
    performance_dialog_ = nullptr;
  }
  if (debug_dialog_) {
    debug_dialog_->CloseDialog();
    debug_dialog_ = nullptr;
  }
  if (profile_dialog_) {
    profile_dialog_->CloseDialog();
    profile_dialog_ = nullptr;
  }
  if (audio_dialog_) {
    audio_dialog_->CloseDialog();
    audio_dialog_ = nullptr;
  }
  if (music_dialog_) {
    music_dialog_->CloseDialog();
    music_dialog_ = nullptr;
  }
  // Destroyed below without running its callback.
  stop_title_dialog_ = nullptr;

  imgui_drawer_.get()->ClearDialogs();
  emulator_->kernel_state()->xam_state()->is_xam_dialog_present_.store(false);
}

}  // namespace app
}  // namespace xe
