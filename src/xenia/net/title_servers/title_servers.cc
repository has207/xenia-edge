/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/title_servers/title_servers.h"

#include "xenia/net/title_servers/frpg2_server.h"

namespace xe::net::title_servers {
namespace {

constexpr uint32_t kDarkSoulsII = 0x465307E4;

}  // namespace

std::shared_ptr<TitleServer> Create(
    uint32_t title_id,
    const std::function<std::optional<RelayStore::Config>()>& store) {
  switch (title_id) {
    case kDarkSoulsII:
      return std::make_shared<Frpg2Server>(store());
    default:
      return nullptr;
  }
}

}  // namespace xe::net::title_servers
