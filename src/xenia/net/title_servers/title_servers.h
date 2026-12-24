/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_TITLE_SERVERS_TITLE_SERVERS_H_
#define XENIA_NET_TITLE_SERVERS_TITLE_SERVERS_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include "xenia/net/title_servers/relay_store.h"
#include "xenia/net/xnet.h"

// The servers Xenia runs in-process in place of publishers' servers that are
// gone.
namespace xe::net::title_servers {

// Where titles find their server, an address no host has.
inline constexpr uint32_t kAddress = 0xC0000201;

// Null for a title without one. Players share what they leave for each other
// through a relay store of the config |store| gives, called only for a title
// with a server, when it gives one.
std::shared_ptr<TitleServer> Create(
    uint32_t title_id,
    const std::function<std::optional<RelayStore::Config>()>& store);

}  // namespace xe::net::title_servers

#endif  // XENIA_NET_TITLE_SERVERS_TITLE_SERVERS_H_
