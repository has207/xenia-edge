/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_REDIST_INSTALLER_WX_H_
#define XENIA_UI_REDIST_INSTALLER_WX_H_

#include <filesystem>

namespace xe {
namespace ui {

// Runtime-dependency installer (prompt + download + extract), Windows-only. On
// other platforms the entry points are no-ops.

// If the Vulkan loader (vulkan-1.dll) isn't loadable from vulkan_dir or the
// system, prompts once and downloads it into vulkan_dir (loaded in-process, no
// restart). Returns true if present already or after a successful install. The
// loader still needs a GPU Vulkan driver behind it. This supplies only the
// loader, not a device.
bool EnsureVulkanLoader(const std::filesystem::path& vulkan_dir);

// If the Microsoft Visual C++ runtime isn't installed (a missing/outdated one
// crashes deep in the CRT during startup), prompts once, downloads
// vc_redist from Microsoft, verifies it carries a Microsoft Authenticode
// signature, runs it elevated, and restarts. Returns true if already present;
// on a successful install it relaunches and never returns; on decline or any
// failure it returns false and startup should continue.
bool EnsureVCRuntime();

}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_REDIST_INSTALLER_WX_H_
