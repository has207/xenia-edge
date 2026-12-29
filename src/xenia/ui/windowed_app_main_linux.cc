/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <signal.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <utility>

#include <wx/wx.h>

#include "xenia/base/cvar.h"
#include "xenia/base/platform.h"
#include "xenia/ui/windowed_app_wx.h"

DECLARE_bool(disable_ui);

static std::unique_ptr<xe::ui::WxWindowedAppHost> app_host;

static wxAppConsole* CreateWxApp() {
  wxAppConsole::CheckBuildOptions(WX_BUILD_OPTIONS_SIGNATURE, "xenia");
  if (cvars::disable_ui) {
    return new xe::ui::XeniaWxConsoleApp(std::move(app_host));
  }
  return new xe::ui::XeniaWxApp(std::move(app_host));
}

int main(int argc, char** argv) {
  // If spawned by an outgoing xenia process, wait for it to exit before we
  // open our own window so the compositor doesn't briefly show both.
  if (const char* wait_pid_str = secure_getenv("XENIA_WAIT_FOR_PID")) {
    pid_t wait_pid = static_cast<pid_t>(std::atoi(wait_pid_str));
    if (wait_pid > 0) {
      for (int waited_us = 0; waited_us < 5'000'000; waited_us += 20'000) {
        if (kill(wait_pid, 0) != 0) {
          break;
        }
        usleep(20'000);
      }
    }
    unsetenv("XENIA_WAIT_FOR_PID");
  }

  // Force GTK onto the X11 backend by default — under XWayland the X11 path
  // is more stable for our render-surface lifecycle than the native Wayland
  // one. Respect an explicit user override.
  if (!secure_getenv("GDK_BACKEND")) {
    setenv("GDK_BACKEND", "x11", 1);
  }

  // Downloads tell curl to leave signals alone, so a write to a socket the
  // other end closed must fail rather than end the process.
  signal(SIGPIPE, SIG_IGN);

  xe::ui::g_argc = argc;
  xe::ui::g_argv = argv;

  // wxApp connects to the display before its OnInit, too late to find out there
  // that none is wanted.
  app_host = std::make_unique<xe::ui::WxWindowedAppHost>();
  if (!app_host->ParseCommandLine()) {
    return EXIT_FAILURE;
  }
  if (cvars::disable_ui) {
    // SDL would turn SIGINT and SIGTERM into a quit event that nothing handles,
    // and there is no window to close instead.
    setenv("SDL_NO_SIGNAL_HANDLERS", "1", 0);
  }
  wxApp::SetInitializerFunction(CreateWxApp);

  return wxEntry(argc, argv);
}
