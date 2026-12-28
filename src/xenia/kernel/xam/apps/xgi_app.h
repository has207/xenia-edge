/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2015 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_APPS_XGI_APP_H_
#define XENIA_KERNEL_XAM_APPS_XGI_APP_H_

#include <functional>
#include <optional>

#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/app_manager.h"

namespace xe {
namespace kernel {
namespace xam {
namespace apps {

class XgiApp : public App {
 public:
  explicit XgiApp(KernelState* kernel_state);

  X_HRESULT DispatchMessageSync(uint32_t message, uint32_t buffer_ptr,
                                uint32_t buffer_length) override;
  std::optional<X_HRESULT> StartRequest(uint32_t message, uint32_t buffer_ptr,
                                        uint32_t buffer_length,
                                        uint32_t overlapped_ptr) override;

 private:
  // XSessionSearch, XSessionSearchEx and XSessionSearchByID.
  X_HRESULT SearchSessions(uint32_t message, uint32_t buffer_ptr,
                           uint32_t overlapped_ptr);
  // XUserReadStats from the title's leaderboards, none without them.
  std::optional<X_HRESULT> ReadStats(uint32_t buffer_ptr,
                                     uint32_t overlapped_ptr);
  // Runs |start|, which gets what to call once with the request's result.
  // Completes |overlapped_ptr| with that, or without one waits for it.
  // Takes what writes the results for the title.
  using Finish = std::function<void(std::function<X_HRESULT()> write)>;
  X_HRESULT RunRequest(uint32_t overlapped_ptr,
                       std::function<void(Finish finish)> start);
  X_HRESULT ReadUserPreference(uint32_t user_index, uint32_t preference,
                               uint32_t& value);
  X_HRESULT WriteUserPreference(uint32_t user_index, uint32_t preference,
                                uint32_t value);
};

}  // namespace apps
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_APPS_XGI_APP_H_
