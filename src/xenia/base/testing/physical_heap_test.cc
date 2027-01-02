/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/memory.h"

#include "third_party/catch/include/catch.hpp"

#include "xenia/base/memory.h"

namespace xe {
namespace test {

// All tests use kMemoryAllocationReserve which only touches the page table,
// not host memory, so membase can be nullptr. PhysicalHeap allocations notify
// the Memory's invalidation callbacks, so they need an uninitialized Memory
// with none registered.

TEST_CASE("PhysicalHeap::GetPhysicalAddress", "[memory]") {
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);

  SECTION("heap with no offset returns heap-relative address") {
    PhysicalHeap heap;
    heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xA0000000,
                    0x20000000, 64 * 1024, &parent);

    REQUIRE(heap.host_address_offset() == 0);
    REQUIRE(heap.GetPhysicalAddress(0xA0000000) == 0);
    REQUIRE(heap.GetPhysicalAddress(0xA0010000) == 0x10000);
    REQUIRE(heap.GetPhysicalAddress(0xA1000000) == 0x1000000);
  }

  SECTION("0xE0000000 heap always has 0x1000 physical offset") {
    PhysicalHeap heap;
    heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xE0000000,
                    0x1FD00000, 4096, &parent);

    // The 0x1000 physical offset is baked into the view mapping
    // (map_info target_address), not derived from host_address_offset.
    REQUIRE(heap.GetPhysicalAddress(0xE0000000) == 0x1000);
    REQUIRE(heap.GetPhysicalAddress(0xE0001000) == 0x2000);
    REQUIRE(heap.GetPhysicalAddress(0xE0010000) == 0x11000);
  }

  SECTION("0x7F000000 XPS heap overlays the start of physical memory") {
    PhysicalHeap heap;
    heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0x7F000000,
                    0x00C80000, 4096, &parent);

    REQUIRE(heap.host_address_offset() == 0);
    REQUIRE(heap.GetPhysicalAddress(0x7F000000) == 0);
    REQUIRE(heap.GetPhysicalAddress(0x7F001000) == 0x1000);
    REQUIRE(heap.GetPhysicalAddress(0x7FC7F000) == 0xC7F000);
  }
}

TEST_CASE("PhysicalHeap::Alloc alignment", "[memory]") {
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);

  SECTION("returned address is page-aligned") {
    PhysicalHeap heap;
    heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xA0000000,
                    0x20000000, 64 * 1024, &parent);

    uint32_t addr = 0;
    bool ok = heap.Alloc(0x10000, 0x10000, kMemoryAllocationReserve,
                         kMemoryProtectRead, false, &addr);
    REQUIRE(ok);
    REQUIRE(addr != 0);
    REQUIRE(addr % 0x10000 == 0);
    REQUIRE(addr >= 0xA0000000);
    REQUIRE(addr < 0xC0000000);
  }

  SECTION("multiple allocations with different alignments") {
    PhysicalHeap heap;
    heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xA0000000,
                    0x20000000, 64 * 1024, &parent);

    for (uint32_t alignment : {0x10000u, 0x20000u, 0x40000u, 0x100000u}) {
      uint32_t addr = 0;
      bool ok = heap.Alloc(alignment, alignment, kMemoryAllocationReserve,
                           kMemoryProtectRead, false, &addr);
      REQUIRE(ok);
      REQUIRE(addr % alignment == 0);
    }
  }
}

TEST_CASE("PhysicalHeap::AllocRange alignment", "[memory]") {
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);

  SECTION("returned address respects alignment within range") {
    PhysicalHeap heap;
    heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xA0000000,
                    0x20000000, 64 * 1024, &parent);

    uint32_t addr = 0;
    bool ok = heap.AllocRange(0xA0000000, 0xBFFFFFFF, 0x10000, 0x10000,
                              kMemoryAllocationReserve, kMemoryProtectRead,
                              false, &addr);
    REQUIRE(ok);
    REQUIRE(addr % 0x10000 == 0);
    REQUIRE(addr >= 0xA0000000);
    REQUIRE(addr <= 0xBFFFFFFF);
  }

  SECTION("large alignment preserved through translation") {
    PhysicalHeap heap;
    heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xC0000000,
                    0x20000000, 16 * 1024 * 1024, &parent);

    uint32_t addr = 0;
    bool ok = heap.AllocRange(0xC0000000, 0xDFFFFFFF, 0x1000000, 0x1000000,
                              kMemoryAllocationReserve, kMemoryProtectRead,
                              false, &addr);
    REQUIRE(ok);
    REQUIRE(addr % 0x1000000 == 0);
  }
}

TEST_CASE("PhysicalHeap::AllocFixed alignment", "[memory]") {
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);

  PhysicalHeap heap;
  heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xA0000000,
                  0x20000000, 64 * 1024, &parent);

  // AllocFixed at a specific aligned address must succeed
  bool ok = heap.AllocFixed(0xA0100000, 0x10000, 0x10000,
                            kMemoryAllocationReserve, kMemoryProtectRead);
  REQUIRE(ok);
}

TEST_CASE("PhysicalHeap vE0000000 alignment", "[memory]") {
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);

  PhysicalHeap heap;
  heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xE0000000,
                  0x1FD00000, 4096, &parent);

  // The 0xE0000000 heap always has a 0x1000 physical offset, so the
  // translation offset is 0xE0000000 - 0x1000 = 0xDFFFF000, which is
  // 4KB-aligned but not 64KB-aligned. This is true on all platforms.
  uint32_t physical_base = heap.GetPhysicalAddress(heap.heap_base());
  REQUIRE(physical_base == 0x1000);

  SECTION("page-size allocation preserves alignment") {
    uint32_t addr = 0;
    bool ok = heap.Alloc(0x1000, 0x1000, kMemoryAllocationReserve,
                         kMemoryProtectRead, false, &addr);
    REQUIRE(ok);
    REQUIRE(addr % 0x1000 == 0);
    REQUIRE(addr >= 0xE0000000);
  }

  SECTION("translation offset is 4KB-aligned") {
    uint32_t translation_offset = heap.heap_base() - physical_base;
    REQUIRE(translation_offset % heap.page_size() == 0);
  }

  SECTION("alloc with alignment larger than page_size is physically aligned") {
    // The alignment is a physical one and the guest reads it back through
    // MmGetPhysicalAddress. The 0x1000 translation offset means the guest
    // address itself cannot carry it.
    uint32_t alignment = 0x10000;  // 64KB
    uint32_t size = 0x10000;
    uint32_t addr = 0;
    bool ok = heap.Alloc(size, alignment, kMemoryAllocationReserve,
                         kMemoryProtectRead, false, &addr);
    REQUIRE(ok);
    REQUIRE(heap.GetPhysicalAddress(addr) % alignment == 0);
    REQUIRE(addr + size - 1 <= heap.heap_base() + heap.heap_size() - 1);
  }
}

TEST_CASE("PhysicalHeap vE0000000 AllocRange alignment", "[memory]") {
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);

  PhysicalHeap heap;
  heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xE0000000,
                  0x1FD00000, 4096, &parent);

  SECTION("page-aligned AllocRange succeeds") {
    uint32_t addr = 0;
    bool ok = heap.AllocRange(0xE0000000, 0xFFFCFFFF, 0x1000, 0x1000,
                              kMemoryAllocationReserve, kMemoryProtectRead,
                              false, &addr);
    REQUIRE(ok);
    REQUIRE(addr % 0x1000 == 0);
  }

  SECTION("AllocRange with large alignment succeeds via bottom-up") {
    // Bottom-up search picks a low parent address that translates to a
    // guest address inside the child heap. The PhysicalHeap alignment
    // check is physical-based (GetPhysicalAddress(addr) % alignment), so
    // the guest misalignment introduced by the 0x1000 physical offset is
    // not rejected — the physical address itself is correctly aligned.
    uint32_t alignment = 0x10000;
    uint32_t addr = 0;
    bool ok = heap.AllocRange(0xE0000000, 0xFFFCFFFF, 0x10000, alignment,
                              kMemoryAllocationReserve, kMemoryProtectRead,
                              false, &addr);
    REQUIRE(ok);
    REQUIRE(addr >= 0xE0000000);
  }
}

TEST_CASE("PhysicalHeap aligned allocations keep the one above intact",
          "[memory]") {
  // Release goes through the memory's invalidation callbacks.
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);

  PhysicalHeap heap;
  heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xE0000000,
                  0x1FD00000, 4096, &parent);

  const bool use_range = GENERATE(false, true);

  for (uint32_t i = 0; i < 8; ++i) {
    uint32_t neighbor = 0;
    REQUIRE(heap.Alloc(0x1000, 0x1000, kMemoryAllocationReserve,
                       kMemoryProtectRead, true, &neighbor));

    uint32_t aligned = 0;

    if (use_range) {
      REQUIRE(heap.AllocRange(0xE0000000, 0xFFCFFFFF, 0x1000, 0x20000,
                              kMemoryAllocationReserve, kMemoryProtectRead,
                              true, &aligned));
    } else {
      REQUIRE(heap.Alloc(0x1000, 0x20000, kMemoryAllocationReserve,
                         kMemoryProtectRead, true, &aligned));
    }

    uint32_t size = 0;
    REQUIRE(heap.QuerySize(aligned, &size));
    REQUIRE(size == 0x1000);
    REQUIRE(heap.Release(aligned));
    REQUIRE(heap.QuerySize(neighbor, &size));
    REQUIRE(size == 0x1000);
  }
}

TEST_CASE("PhysicalHeap::AllocRange stays within the requested range",
          "[memory]") {
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);

  PhysicalHeap heap;
  heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xA0000000,
                  0x20000000, 64 * 1024, &parent);

  // A ceiling that is not a multiple of the alignment must not be rounded up
  // to the next one, which would place the allocation above it.
  const uint32_t size = 0x10000;
  const uint32_t alignment = 0x10000;
  const uint32_t high_address = 0xA0FF8000;
  uint32_t addr = 0;
  bool ok = heap.AllocRange(0xA0000000, high_address, size, alignment,
                            kMemoryAllocationReserve, kMemoryProtectRead, true,
                            &addr);
  REQUIRE(ok);
  REQUIRE(heap.GetPhysicalAddress(addr) % alignment == 0);
  REQUIRE(addr + size - 1 <= high_address);
}

// The bounds MmAllocatePhysicalMemoryEx gives the heap, with the physical
// addresses a console returns for them.
TEST_CASE("PhysicalHeap vE0000000 AllocRange placement", "[memory]") {
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);

  PhysicalHeap heap;
  heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xE0000000,
                  0x1FD00000, 4096, &parent);

  uint32_t addr = 0;
  SECTION("the page holding the floor starts the block") {
    REQUIRE(heap.AllocRange(0xF02FF800, 0xF030EFFF, 0x10000, 0x1000,
                            kMemoryAllocationReserve, kMemoryProtectRead, true,
                            &addr));
    CHECK(addr == 0xF02FF000);
    CHECK(heap.GetPhysicalAddress(addr) == 0x10300000);
  }

  SECTION("a block of less than the alignment takes the ceiling's stride") {
    REQUIRE(heap.AllocRange(0xF03FF000, 0xF040FFFF, 0x1000, 0x10000,
                            kMemoryAllocationReserve, kMemoryProtectRead, true,
                            &addr));
    CHECK(addr == 0xF040F000);
    CHECK(heap.GetPhysicalAddress(addr) == 0x10410000);
    // The block holds its own pages only, so the next page is free in both
    // heaps.
    uint32_t size = 0;
    REQUIRE(heap.QuerySize(addr, &size));
    CHECK(size == 0x1000);
    uint32_t next = 0;
    REQUIRE(heap.AllocRange(0xF040F000, 0xF0410FFF, 0x1000, 0x1000,
                            kMemoryAllocationReserve, kMemoryProtectRead, true,
                            &next));
    CHECK(next == 0xF0410000);
  }

  SECTION("a block of less than the alignment over the whole heap") {
    REQUIRE(heap.AllocRange(0xE0000000, 0xFFCFFFFF, 0x1000, 0x10000,
                            kMemoryAllocationReserve, kMemoryProtectRead, true,
                            &addr));
    CHECK(addr == 0xFFCFF000);
    CHECK(heap.GetPhysicalAddress(addr) == 0x1FD00000);
  }
}

// SystemHeapAlloc with kSystemHeapPhysical: top-down in the system partition
// on the 4KB heap.
TEST_CASE("PhysicalHeap vE0000000 system heap", "[memory]") {
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);

  PhysicalHeap heap;
  heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xE0000000,
                  0x1FD00000, 4096, &parent);

  uint32_t addr = 0;
  REQUIRE(heap.AllocSystemHeap(0x20, 0x20, kMemoryAllocationReserve,
                               kMemoryProtectRead, false, &addr));
  CHECK(addr == 0xE1FFE000);
  CHECK(heap.GetPhysicalAddress(addr) == kSystemPhysicalMemoryEnd - 0x1000);
  REQUIRE(heap.AllocSystemHeap(0x1C, 0x20, kMemoryAllocationReserve,
                               kMemoryProtectRead, false, &addr));
  CHECK(addr == 0xE1FFD000);
}

// The range and size MmAllocatePhysicalMemoryEx gives the heap for the
// persisted display, under the last 64KB of physical memory that Memory
// reserves.
TEST_CASE("PhysicalHeap 64KB pages AllocRange", "[memory]") {
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);
  REQUIRE(parent.AllocFixed(0x1FFF0000, 0x10000, 0x10000,
                            kMemoryAllocationReserve, kMemoryProtectNoAccess));

  PhysicalHeap heap;
  heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xA0000000,
                  0x20000000, 64 * 1024, &parent);

  uint32_t addr = 0;
  REQUIRE(heap.AllocRange(0xA2000000, 0xBFFFFFFF, 0x3A0000, 0x10000,
                          kMemoryAllocationReserve, kMemoryProtectRead, true,
                          &addr));
  CHECK(addr == 0xBFC50000);
}

TEST_CASE("PhysicalHeap vE0000000 release", "[memory]") {
  Memory memory;
  VirtualHeap parent;
  parent.Initialize(nullptr, nullptr, HeapType::kGuestPhysical, 0x00000000,
                    0x20000000, 4096);

  PhysicalHeap heap;
  heap.Initialize(&memory, nullptr, HeapType::kGuestPhysical, 0xE0000000,
                  0x1FD00000, 4096, &parent);

  const uint32_t parent_free = parent.unreserved_page_count();
  uint32_t addr = 0;
  REQUIRE(heap.Alloc(0x3000, 0x1000, kMemoryAllocationReserve,
                     kMemoryProtectRead, false, &addr));
  REQUIRE(parent.unreserved_page_count() == parent_free - 3);
  // The parent holds the pages 0x1000 above the heap-relative address.
  const uint32_t physical_address = heap.GetPhysicalAddress(addr);
  REQUIRE(physical_address == addr - 0xE0000000 + 0x1000);

  uint32_t size = 0;
  REQUIRE(heap.Release(addr, &size));
  CHECK(size == 0x3000);
  CHECK(parent.unreserved_page_count() == parent_free);
  // Both page tables hold the pages as free.
  CHECK_FALSE(heap.Release(addr));
  CHECK_FALSE(parent.Release(physical_address));
  CHECK(parent.unreserved_page_count() == parent_free);
}

}  // namespace test
}  // namespace xe
