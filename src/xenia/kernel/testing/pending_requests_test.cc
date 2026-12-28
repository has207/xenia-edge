/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/pending_requests.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::kernel::test {

using util::PendingRequests;

constexpr uint32_t kOverlapped = 0x40001000;
constexpr X_HANDLE kThread = 0xF8000010;

TEST_CASE("A pending request is answered once", "[pending_requests]") {
  PendingRequests requests;
  const auto id = requests.Add(kOverlapped, kThread);
  CHECK(requests.Claim(kOverlapped, id));
  CHECK_FALSE(requests.Claim(kOverlapped, id));
  CHECK_FALSE(requests.Cancel(kOverlapped));
}

TEST_CASE("A canceled request isn't answered", "[pending_requests]") {
  PendingRequests requests;
  const auto id = requests.Add(kOverlapped, kThread);
  const auto other = requests.Add(kOverlapped + 0x20, kThread);
  CHECK(requests.Cancel(kOverlapped) == kThread);
  CHECK_FALSE(requests.Cancel(kOverlapped));
  CHECK_FALSE(requests.Claim(kOverlapped, id));
  CHECK(requests.Claim(kOverlapped + 0x20, other));
}

TEST_CASE("A request replaces the one before it on its overlapped",
          "[pending_requests]") {
  PendingRequests requests;
  const auto first = requests.Add(kOverlapped, kThread);
  requests.Cancel(kOverlapped);
  const auto second = requests.Add(kOverlapped, kThread);
  const auto third = requests.Add(kOverlapped, kThread);
  CHECK_FALSE(requests.Claim(kOverlapped, first));
  CHECK_FALSE(requests.Claim(kOverlapped, second));
  CHECK(requests.Claim(kOverlapped, third));
}

}  // namespace xe::kernel::test
