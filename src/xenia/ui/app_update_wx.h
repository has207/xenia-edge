/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_APP_UPDATE_WX_H_
#define XENIA_UI_APP_UPDATE_WX_H_

#include <filesystem>
#include <string_view>

#include "xenia/app/app_update.h"

class wxWindow;

namespace xe {
namespace app {

// Whether a day has passed since the last daily update check, which then
// counts as made now. On the UI thread.
bool TakeDailyAppUpdateCheck();

enum class AppUpdateResult {
  kNone,
  kOpenedReleasePage,
  // |executable| starts the update.
  kInstalled,
};

// Offers |release| over |parent| in place of the running |current_tag|, and
// installs it when asked, or opens its release page when this copy can't
// replace itself.
AppUpdateResult OfferAppUpdate(wxWindow* parent, const AppRelease& release,
                               std::string_view current_tag,
                               std::filesystem::path& executable);

// Removes what an update left behind, which the copy it replaced may still
// have held open.
void CleanUpAppUpdate();

}  // namespace app
}  // namespace xe

#endif  // XENIA_UI_APP_UPDATE_WX_H_
