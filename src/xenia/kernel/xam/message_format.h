/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_MESSAGE_FORMAT_H_
#define XENIA_KERNEL_XAM_MESSAGE_FORMAT_H_

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace xe::kernel::xam {

inline constexpr size_t kMessageMaxInserts = 9;

struct MessageFormat {
  // For printf.
  std::u16string format;
  // The index of the argument of each insert.
  std::vector<size_t> arguments;
};

// Reads a message whose inserts are numbered from 1, "%1" for a string and
// "%1!d!" for others. Nullopt if it's too long or has too many inserts.
std::optional<MessageFormat> ParseMessageFormat(std::u16string_view message);

}  // namespace xe::kernel::xam

#endif  // XENIA_KERNEL_XAM_MESSAGE_FORMAT_H_
