/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_WINDOWED_APP_WX_H_
#define XENIA_UI_WINDOWED_APP_WX_H_

#include <memory>
#include <utility>

#include <wx/wx.h>

#include "xenia/ui/windowed_app.h"
#include "xenia/ui/windowed_app_context_wx.h"

namespace xe {
namespace ui {

#if !XE_PLATFORM_WIN32
// Set by main() before wxEntry so OnInit can parse cvars from the original
// argv with proper positional options. Windows uses GetCommandLineW() instead.
extern int g_argc;
extern char** g_argv;
#endif

// Owns the WindowedApp and takes it through its lifecycle for the wx app class
// that runs it.
class WxWindowedAppHost {
 public:
  WxWindowedAppHost();
  ~WxWindowedAppHost();

  // Reads the command line into the cvars, once. Initialize does it if the
  // platform's main didn't need them earlier.
  bool ParseCommandLine();
  bool Initialize(wxAppConsole& wx_app);
  void Shutdown();

 private:
  std::unique_ptr<WxWindowedAppContext> app_context_;
  std::unique_ptr<WindowedApp> app_;
  bool command_line_parsed_ = false;
};

// wxApp subclass that drives the Xenia windowed application lifecycle.
// Platform-specific entry points (wWinMain, main) call wxEntry() which
// creates this app, runs OnInit -> MainLoop -> OnExit.
class XeniaWxApp : public wxApp {
 public:
  explicit XeniaWxApp(std::unique_ptr<WxWindowedAppHost> host =
                          std::make_unique<WxWindowedAppHost>())
      : host_(std::move(host)) {}

  bool OnInit() override;
  int OnExit() override;
  // Force LTR layout regardless of locale; RTL would propagate WS_EX_LAYOUTRTL
  // and reverse Latin text in wxDataView cells.
  wxLayoutDirection GetLayoutDirection() const override {
    return wxLayout_LeftToRight;
  }

 private:
  std::unique_ptr<WxWindowedAppHost> host_;
};

#if XE_PLATFORM_LINUX
// Runs the application with wx's console event loop in place of GTK, which
// can't start without a display.
class XeniaWxConsoleApp final : public wxAppConsole {
 public:
  explicit XeniaWxConsoleApp(std::unique_ptr<WxWindowedAppHost> host)
      : host_(std::move(host)) {}

  bool OnInit() override;
  int OnExit() override;

 private:
  std::unique_ptr<WxWindowedAppHost> host_;
};
#endif

}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_WINDOWED_APP_WX_H_
