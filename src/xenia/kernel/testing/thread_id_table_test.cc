/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/thread_id_table.h"

#include "third_party/catch/include/catch.hpp"

namespace {

using xe::kernel::util::ThreadIdTable;

TEST_CASE("Thread IDs are slots of 4 under the high byte", "[thread_id]") {
  ThreadIdTable table(0xF9);
  REQUIRE(table.Allocate() == 0xF9000000);
  REQUIRE(table.Allocate() == 0xF9000004);
  REQUIRE(table.Allocate() == 0xF9000008);
}

TEST_CASE("Thread ID tables number independently", "[thread_id]") {
  ThreadIdTable system(0xFB);
  REQUIRE(system.Allocate() == 0xFB000000);
  REQUIRE(system.Allocate() == 0xFB000004);
  ThreadIdTable title(0xF9);
  REQUIRE(title.Allocate() == 0xF9000000);
}

TEST_CASE("Freed thread IDs are reused most recent first", "[thread_id]") {
  ThreadIdTable table(0xF9);
  for (int i = 0; i < 4; ++i) {
    table.Allocate();
  }
  table.Release(0xF9000004);
  table.Release(0xF900000C);
  REQUIRE(table.Allocate() == 0xF900000C);
  REQUIRE(table.Allocate() == 0xF9000004);
  REQUIRE(table.Allocate() == 0xF9000010);
}

TEST_CASE("Thread IDs grow past a freed first slot", "[thread_id]") {
  ThreadIdTable table(0xF9);
  table.Allocate();
  table.Release(0xF9000000);
  REQUIRE(table.Allocate() == 0xF9000000);
  REQUIRE(table.Allocate() == 0xF9000004);
}

}  // namespace
