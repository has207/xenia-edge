/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/message_format.h"

#include <utility>

namespace xe::kernel::xam {

std::optional<MessageFormat> ParseMessageFormat(std::u16string_view message) {
  constexpr size_t kMaxLength = 199;
  MessageFormat result;
  while (!message.empty()) {
    const char16_t c = message.front();
    message.remove_prefix(1);
    result.format += c;
    if (c != u'%') {
      continue;
    }
    if (message.empty()) {
      return std::nullopt;
    }
    const char16_t number = message.front();
    message.remove_prefix(1);
    if (number == u'%') {
      result.format += number;
      continue;
    }
    if (number < u'1' || number > u'9' ||
        result.arguments.size() == kMessageMaxInserts) {
      return std::nullopt;
    }
    result.arguments.push_back(number - u'1');
    if (!message.starts_with(u'!')) {
      result.format += u's';
      continue;
    }
    message.remove_prefix(1);
    const size_t end = message.find(u'!');
    if (end == message.npos) {
      return std::nullopt;
    }
    result.format += message.substr(0, end);
    message.remove_prefix(end + 1);
  }
  return result.format.size() <= kMaxLength ? std::optional(std::move(result))
                                            : std::nullopt;
}

}  // namespace xe::kernel::xam
