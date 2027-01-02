/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xboxkrnl/xboxkrnl_memory.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/base/profiling.h"
#include "xenia/cpu/processor.h"
#include "xenia/cpu/xex_module.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_private.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"
#include "xenia/xbox.h"

DECLARE_bool(scribble_heap);

namespace xe {
namespace kernel {
namespace xboxkrnl {

uint32_t ToXdkProtectFlags(uint32_t protect) {
  uint32_t result = 0;
  if (!(protect & kMemoryProtectRead) && !(protect & kMemoryProtectWrite)) {
    result = X_PAGE_NOACCESS;
  } else if ((protect & kMemoryProtectRead) &&
             !(protect & kMemoryProtectWrite)) {
    // A page made read-only reports PAGE_USER_READONLY too.
    result = X_PAGE_READONLY | X_PAGE_USER_READONLY;
  } else {
    result = X_PAGE_READWRITE;
  }
  if (protect & kMemoryProtectNoCache) {
    result |= X_PAGE_NOCACHE;
  }
  if (protect & kMemoryProtectWriteCombine) {
    result |= X_PAGE_WRITECOMBINE;
  }
  return result;
}

uint32_t FromXdkProtectFlags(uint32_t protect) {
  uint32_t result = 0;
  if ((protect & X_PAGE_READONLY) | (protect & X_PAGE_EXECUTE_READ)) {
    result = kMemoryProtectRead;
  } else if ((protect & X_PAGE_READWRITE) |
             (protect & X_PAGE_EXECUTE_READWRITE)) {
    result = kMemoryProtectRead | kMemoryProtectWrite;
  }
  if (protect & X_PAGE_NOCACHE) {
    result |= kMemoryProtectNoCache;
  }
  if (protect & X_PAGE_WRITECOMBINE) {
    result |= kMemoryProtectWriteCombine;
  }
  return result;
}

// The runs of a range that hold no committed pages.
static std::vector<std::pair<uint32_t, uint32_t>> UncommittedRuns(
    BaseHeap* heap, uint32_t address, uint32_t size) {
  std::vector<std::pair<uint32_t, uint32_t>> runs;
  const uint32_t end = address + size;
  while (address < end) {
    HeapAllocationInfo info = {};
    uint32_t length = end - address;
    if (heap->QueryRegionInfo(address, &info, length) && info.region_size) {
      length = std::min(length, info.region_size);
    }
    if (!(info.state & kMemoryAllocationCommit)) {
      runs.emplace_back(address, length);
    }
    address += length;
  }
  return runs;
}

// The title's address spaces as the kernel bounds them, [low, high).
struct TitleSpace {
  uint32_t page_size;
  uint32_t low;
  uint32_t high;
};
constexpr TitleSpace kTitleSpaces[] = {{0x1000, 0x00010000, 0x2FFF0000},
                                       {0x10000, 0x40000000, 0x6FFF0000}};

static const TitleSpace& TitleSpaceFor(uint32_t page_size) {
  return kTitleSpaces[page_size == kTitleSpaces[0].page_size ? 0 : 1];
}

static const TitleSpace* TitleSpaceOf(uint32_t address) {
  for (const auto& space : kTitleSpaces) {
    if (address >= space.low && address < space.high) {
      return &space;
    }
  }
  return nullptr;
}

// The base of the reservation holding an address, if one does.
static std::optional<uint32_t> ReservationOf(BaseHeap* heap, uint32_t address) {
  HeapAllocationInfo info;
  // One page is enough; the scan would otherwise walk the whole reservation.
  if (address - heap->heap_base() >= heap->heap_size() ||
      !heap->QueryRegionInfo(address, &info, 1) || !info.state) {
    return std::nullopt;
  }
  return info.allocation_base;
}

// Zeroes the runs, or fills them.
static void InitializeRuns(
    BaseHeap* heap, const std::vector<std::pair<uint32_t, uint32_t>>& runs,
    uint32_t protect, bool nozero) {
  for (const auto& [start, length] : runs) {
    if (!IsWritableProtect(protect)) {
      heap->Protect(start, length, kMemoryProtectRead | kMemoryProtectWrite);
    }
    if (!nozero) {
      kernel_memory()->Zero(start, length);
    } else if (!cvars::scribble_heap || !IsWritableProtect(protect)) {
      // The console leaves stale data in these pages and titles can read it.
      // scribble_heap has already filled the writable ones.
      auto fill = kernel_memory()->TranslateVirtualBE<uint16_t>(start);
      std::fill_n(fill, length / 2, uint16_t(0x7175));
    }
    if (!IsWritableProtect(protect)) {
      heap->Protect(start, length, protect);
    }
  }
}

dword_result_t NtAllocateVirtualMemory_entry(lpdword_t base_addr_ptr,
                                             lpdword_t region_size_ptr,
                                             dword_t alloc_type,
                                             dword_t protect_bits,
                                             dword_t debug_memory) {
  // NTSTATUS
  // _Inout_  PVOID *BaseAddress,
  // _Inout_  PSIZE_T RegionSize,
  // _In_     ULONG AllocationType,
  // _In_     ULONG Protect
  // _In_     BOOLEAN DebugMemory

  assert_not_null(base_addr_ptr);
  assert_not_null(region_size_ptr);

  // Set to TRUE when allocation is from devkit memory area.
  // We don't support separate devkit memory, so just ignore this flag.
  if (debug_memory) {
    XELOGW(
        "Game is attempting to allocate devkit debug memory (base: {:08X}, "
        "size: {:08X}). Ignoring debug flag and using normal allocation.",
        base_addr_ptr ? base_addr_ptr.value() : 0,
        region_size_ptr ? region_size_ptr.value() : 0);
  }

  // This allocates memory from the kernel heap, which is initialized on startup
  // and shared by both the kernel implementation and user code.
  // The xe_memory_ref object is used to actually get the memory, and although
  // it's simple today we could extend it to do better things in the future.

  // Must request a size.
  if (!base_addr_ptr || !region_size_ptr || !region_size_ptr.value()) {
    return X_STATUS_INVALID_PARAMETER;
  }
  // Check allocation type.
  if (!(alloc_type & (X_MEM_COMMIT | X_MEM_RESET | X_MEM_RESERVE))) {
    return X_STATUS_INVALID_PARAMETER;
  }
  // If MEM_RESET is set only MEM_RESET can be set.
  if (alloc_type & X_MEM_RESET && (alloc_type & ~X_MEM_RESET)) {
    return X_STATUS_INVALID_PARAMETER;
  }
  // Don't allow games to set execute bits.
  if (protect_bits & (X_PAGE_EXECUTE | X_PAGE_EXECUTE_READ |
                      X_PAGE_EXECUTE_READWRITE | X_PAGE_EXECUTE_WRITECOPY)) {
    XELOGW("Game setting EXECUTE bit on allocation");
  }

  const uint32_t base = base_addr_ptr.value();
  BaseHeap* heap = nullptr;
  uint32_t page_size;
  if (base) {
    // ignore specified page size when base address is specified.
    heap = kernel_memory()->LookupHeap(base);
    // Edge case when title can check for XPS/MMIO range and will receive
    // nullptr.
    if (!heap) {
      // Code returned in this case is unknown but probably this one.
      return X_STATUS_INVALID_PARAMETER;
    }

    if (heap->heap_type() != HeapType::kGuestVirtual) {
      return X_STATUS_INVALID_PARAMETER;
    }
    page_size = heap->page_size();
  } else {
    // Adjust size.
    page_size = 4 * 1024;
    if (alloc_type & X_MEM_LARGE_PAGES) {
      page_size = 64 * 1024;
    }
  }

  const uint32_t size = region_size_ptr.value();
  const bool nozero = !!(alloc_type & X_MEM_NOZERO);
  const uint32_t protect = FromXdkProtectFlags(protect_bits);
  uint32_t adjusted_size;
  uint32_t address = 0;
  // What this call initializes: every page it commits when it zeroes them,
  // only the pages no commit has initialized before when it fills them.
  std::vector<std::pair<uint32_t, uint32_t>> init_runs;
  {
    // Held from the checks through the fill so no other call commits or frees
    // these pages in between. The timer covers the time it's held.
    auto global_lock = global_critical_region::AcquireDirect();
    SCOPE_profile_cpu_i("guestmem", "NtAllocateVirtualMemory");
    uint32_t adjusted_base = 0;
    if (base) {
      // The range must fit in the address space its base is in.
      const TitleSpace* space = TitleSpaceOf(base);
      if (!space || size > space->high - base) {
        return X_STATUS_INVALID_PARAMETER;
      }
      const uint32_t end = xe::round_up(base + size, page_size, false);
      if (alloc_type & X_MEM_RESERVE) {
        // A reservation starts on the 64 KB boundary below the base, on pages
        // no other reservation holds.
        adjusted_base = base & ~uint32_t(0xFFFF);
        if (!heap->IsRangeUnallocated(adjusted_base, end - adjusted_base)) {
          return X_STATUS_CONFLICTING_ADDRESSES;
        }
      } else {
        // A commit takes the pages that start inside the range so a range
        // starting mid-page leaves that page alone and one inside a single page
        // commits nothing. One reservation must hold the range, or for an empty
        // one the page holding the base and the next.
        adjusted_base = xe::round_up(base, page_size, false);
        const auto reservation = ReservationOf(heap, adjusted_base);
        if (!reservation || ReservationOf(heap, end - 1) != reservation) {
          return X_STATUS_CONFLICTING_ADDRESSES;
        }
        // A reset changes neither the pages nor the base and size.
        if (alloc_type & X_MEM_RESET) {
          return X_STATUS_SUCCESS;
        }
      }
      adjusted_size = std::max(end, adjusted_base) - adjusted_base;
      if (!adjusted_size) {
        *base_addr_ptr = adjusted_base;
        *region_size_ptr = 0;
        return X_STATUS_SUCCESS;
      }
    } else {
      // The range must fit in the address space for its page size.
      const TitleSpace& space = TitleSpaceFor(page_size);
      if (size > space.high - space.low) {
        return X_STATUS_INVALID_PARAMETER;
      }
      adjusted_size = xe::round_up(size, page_size);
    }

    // Allocate.
    uint32_t allocation_type = 0;
    if (alloc_type & X_MEM_RESERVE) {
      allocation_type |= kMemoryAllocationReserve;
    }
    if (alloc_type & X_MEM_COMMIT) {
      allocation_type |= kMemoryAllocationCommit;
    }
    if (alloc_type & X_MEM_RESET) {
      XELOGE("X_MEM_RESET not implemented");
      assert_always();
    }
    const bool commit = !!(alloc_type & X_MEM_COMMIT);
    // Only the pages this call commits are initialized.
    std::vector<std::pair<uint32_t, uint32_t>> commit_runs;

    if (base) {
      if (commit) {
        commit_runs = UncommittedRuns(heap, adjusted_base, adjusted_size);
      }

      if (heap->AllocFixed(adjusted_base, adjusted_size, page_size,
                           allocation_type, protect)) {
        address = adjusted_base;
      }
    } else {
      bool top_down = !!(alloc_type & X_MEM_TOP_DOWN);
      heap = kernel_memory()->LookupHeapByType(false, page_size);
      // A region starts on a 64 KB boundary whatever its page size, inside the
      // address space for its page size.
      const TitleSpace& space = TitleSpaceFor(page_size);
      heap->AllocRange(space.low, space.high - 1, adjusted_size, 64 * 1024,
                       allocation_type, protect, top_down, &address);
      if (commit) {
        commit_runs.emplace_back(address, adjusted_size);
      }
    }
    if (!address) {
      // Failed - assume no memory available.
      return X_STATUS_NO_MEMORY;
    }

    for (const auto& [start, length] : commit_runs) {
      auto uninitialized = heap->TakeUninitializedRuns(start, length);
      if (!nozero) {
        init_runs.emplace_back(start, length);
      } else {
        init_runs.insert(init_runs.end(), uninitialized.begin(),
                         uninitialized.end());
      }
    }
    // A region this call placed is new to every other call so only a range at a
    // base has to be initialized before the lock is released.
    if (base) {
      InitializeRuns(heap, init_runs, protect, nozero);
    }
  }
  if (!base) {
    InitializeRuns(heap, init_runs, protect, nozero);
  }

  XELOGD("NtAllocateVirtualMemory = {:08X}", address);

  // Stash back.
  // Maybe set X_STATUS_ALREADY_COMMITTED if MEM_COMMIT?
  *base_addr_ptr = address;
  *region_size_ptr = adjusted_size;
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtAllocateVirtualMemory, kMemory, kImplemented);

dword_result_t NtProtectVirtualMemory_entry(lpdword_t base_addr_ptr,
                                            lpdword_t region_size_ptr,
                                            dword_t protect_bits,
                                            lpdword_t old_protect,
                                            dword_t debug_memory) {
  // Set to TRUE when this memory refers to devkit memory area.
  assert_true(debug_memory == 0);

  // Must request a size.
  if (!base_addr_ptr || !region_size_ptr || !region_size_ptr.value()) {
    return X_STATUS_INVALID_PARAMETER;
  }

  // Don't allow games to set execute bits.
  if (protect_bits & (X_PAGE_EXECUTE | X_PAGE_EXECUTE_READ |
                      X_PAGE_EXECUTE_READWRITE | X_PAGE_EXECUTE_WRITECOPY)) {
    XELOGW("Game setting EXECUTE bit on protect");
    return X_STATUS_INVALID_PAGE_PROTECTION;
  }

  auto heap = kernel_memory()->LookupHeap(base_addr_ptr.value());
  if (!heap || heap->heap_type() != HeapType::kGuestVirtual) {
    return X_STATUS_INVALID_PARAMETER;
  }
  // Adjust the base downwards to the nearest page boundary.
  uint32_t adjusted_base =
      base_addr_ptr.value() - (base_addr_ptr.value() % heap->page_size());
  uint32_t adjusted_size =
      xe::round_up(region_size_ptr.value(), heap->page_size());
  uint32_t protect = FromXdkProtectFlags(protect_bits);

  uint32_t tmp_old_protect = 0;

  // FIXME: I think it's valid for NtProtectVirtualMemory to span regions, but
  // as of now our implementation will fail in this case. Need to verify.
  if (!heap->Protect(adjusted_base, adjusted_size, protect, &tmp_old_protect)) {
    return X_STATUS_ACCESS_DENIED;
  }

  // Write back output variables.
  *base_addr_ptr = adjusted_base;
  *region_size_ptr = adjusted_size;

  if (old_protect) {
    *old_protect = ToXdkProtectFlags(tmp_old_protect);
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtProtectVirtualMemory, kMemory, kImplemented);

dword_result_t NtFreeVirtualMemory_entry(lpdword_t base_addr_ptr,
                                         lpdword_t region_size_ptr,
                                         dword_t free_type,
                                         dword_t debug_memory) {
  uint32_t base_addr_value = base_addr_ptr.value();
  uint32_t region_size_value = region_size_ptr.value();
  // X_MEM_DECOMMIT | X_MEM_RELEASE

  // NTSTATUS
  // _Inout_  PVOID *BaseAddress,
  // _Inout_  PSIZE_T RegionSize,
  // _In_     ULONG FreeType
  // _In_     BOOLEAN DebugMemory

  // Set to TRUE when freeing external devkit memory. We don't support a
  // separate devkit region, so just ignore the flag (matches the Alloc path).
  if (debug_memory) {
    XELOGW(
        "NtFreeVirtualMemory: devkit debug flag set (base: {:08X}, "
        "size: {:08X}). Ignoring.",
        base_addr_value, region_size_value);
  }

  if (free_type != X_MEM_DECOMMIT && free_type != X_MEM_RELEASE) {
    return X_STATUS_INVALID_PARAMETER;
  }
  // The range must fit in the address space its base is in.
  const TitleSpace* space = TitleSpaceOf(base_addr_value);
  if (!space || region_size_value > space->high - base_addr_value) {
    return X_STATUS_INVALID_PARAMETER;
  }

  auto heap = kernel_state()->memory()->LookupHeap(base_addr_value);
  if (!heap || heap->heap_type() != HeapType::kGuestVirtual) {
    XELOGW(
        "NtFreeVirtualMemory: address {:08X} does not fall in a guest virtual "
        "heap; returning INVALID_PARAMETER.",
        base_addr_value);
    return X_STATUS_INVALID_PARAMETER;
  }
  auto global_lock = global_critical_region::AcquireDirect();
  SCOPE_profile_cpu_i("guestmem", "NtFreeVirtualMemory");
  // Both take the pages that start inside the range so size 0 decommits
  // nothing. A reservation must hold the first page and the range.
  const uint32_t page_size = heap->page_size();
  const uint32_t end =
      xe::round_up(base_addr_value + region_size_value, page_size, false);
  const uint32_t start = xe::round_up(base_addr_value, page_size, false);
  const uint32_t length = std::max(end, start) - start;
  const auto reservation = ReservationOf(heap, start);
  if (!reservation) {
    return X_STATUS_MEMORY_NOT_ALLOCATED;
  }
  if (length && ReservationOf(heap, end - 1) != reservation) {
    return X_STATUS_UNABLE_TO_FREE_VM;
  }
  if (free_type == X_MEM_RELEASE && !region_size_value) {
    // Size 0 releases the whole reservation, from its base.
    if (base_addr_value >> 12 != *reservation >> 12) {
      return X_STATUS_FREE_VM_NOT_AT_BASE;
    }
    if (!heap->Release(*reservation, &region_size_value)) {
      return X_STATUS_UNSUCCESSFUL;
    }
    base_addr_value = *reservation;
  } else {
    // A release of part of a reservation leaves the rest reserved.
    if (length &&
        !(free_type == X_MEM_DECOMMIT ? heap->Decommit(start, length)
                                      : heap->ReleaseRange(start, length))) {
      return X_STATUS_UNSUCCESSFUL;
    }
    base_addr_value = start;
    region_size_value = length;
  }

  *base_addr_ptr = base_addr_value;
  *region_size_ptr = region_size_value;
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtFreeVirtualMemory, kMemory, kImplemented);

struct X_MEMORY_BASIC_INFORMATION {
  be<uint32_t> base_address;
  be<uint32_t> allocation_base;
  be<uint32_t> allocation_protect;
  be<uint32_t> region_size;
  be<uint32_t> state;
  be<uint32_t> protect;
  be<uint32_t> type;
};
// chrispy: added region_type ? guessed name, havent seen any except 0 used
dword_result_t NtQueryVirtualMemory_entry(
    dword_t base_address,
    pointer_t<X_MEMORY_BASIC_INFORMATION> memory_basic_information_ptr,
    dword_t region_type) {
  switch (region_type) {
    case 0:
    case 1:
    case 2:
      break;
    default:
      return X_STATUS_INVALID_PARAMETER;
  }
  auto heap = kernel_state()->memory()->LookupHeap(base_address);
  HeapAllocationInfo alloc_info;
  if (heap == nullptr || !heap->QueryRegionInfo(base_address, &alloc_info)) {
    return X_STATUS_INVALID_PARAMETER;
  }

  // The base is the address's 4 KB page whatever the heap's page size, and the
  // region runs from it.
  const uint32_t base = base_address & ~0xFFFu;
  const uint32_t region_end =
      (base_address & ~(heap->page_size() - 1)) + alloc_info.region_size;
  memory_basic_information_ptr->base_address = base;
  memory_basic_information_ptr->allocation_base = alloc_info.allocation_base;
  memory_basic_information_ptr->allocation_protect =
      ToXdkProtectFlags(alloc_info.allocation_protect);
  memory_basic_information_ptr->region_size = region_end - base;
  // https://docs.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-memory_basic_information
  // State: ... This member can be one of the following values: MEM_COMMIT,
  // MEM_FREE, MEM_RESERVE.
  // State queried by Beautiful Katamari before displaying the loading screen.
  uint32_t x_state;
  if (alloc_info.state & kMemoryAllocationCommit) {
    assert_not_zero(alloc_info.state & kMemoryAllocationReserve);
    x_state = X_MEM_COMMIT;
  } else if (alloc_info.state & kMemoryAllocationReserve) {
    x_state = X_MEM_RESERVE;
  } else {
    x_state = X_MEM_FREE;
  }
  memory_basic_information_ptr->state = x_state;
  // Only committed pages have a protection.
  memory_basic_information_ptr->protect =
      x_state == X_MEM_COMMIT ? ToXdkProtectFlags(alloc_info.protect) : 0;
  memory_basic_information_ptr->type = X_MEM_PRIVATE;

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtQueryVirtualMemory, kMemory, kImplemented);

// An encrypted memory region, 64 KB pages up to |end|.
struct EncryptedRegion {
  uint32_t start;
  uint32_t end;
  // The block an allocation tries the gap after first, 0 for none. Guarded by
  // the global critical region, and taken as none once no block starts there.
  uint32_t* hint;
};
constexpr uint32_t kEncryptedPageSize = 0x10000;
// EncryptedRegion::hint of the title's and the system's region.
static uint32_t encrypted_region_hints[2] = {};

// The region a type names: 0 the caller's process, 1 the title's, 2 the
// system's.
static std::optional<EncryptedRegion> EncryptedRegionOf(uint32_t type,
                                                        PPCContext* context) {
  if (type == 0) {
    type = xeKeGetCurrentProcessType(context) == X_PROCTYPE_TITLE ? 1 : 2;
  }
  switch (type) {
    case 1:
      return EncryptedRegion{0x8D000000, 0x8DFF0000,
                             &encrypted_region_hints[0]};
    case 2:
      return EncryptedRegion{0x8C000000, 0x8CFF0000,
                             &encrypted_region_hints[1]};
    default:
      return std::nullopt;
  }
}

// The start of the first block at or after |address|, the region's end if
// none. |address| is a block's end or the region's start.
static uint32_t NextEncryptedBlock(BaseHeap* heap,
                                   const EncryptedRegion& region,
                                   uint32_t address) {
  for (; address < region.end; address += kEncryptedPageSize) {
    if (ReservationOf(heap, address)) {
      return address;
    }
  }
  return region.end;
}

// The start of the last block before |address|, 0 if none.
static uint32_t PreviousEncryptedBlock(BaseHeap* heap,
                                       const EncryptedRegion& region,
                                       uint32_t address) {
  while (address > region.start) {
    address -= kEncryptedPageSize;
    if (const auto base = ReservationOf(heap, address)) {
      return *base;
    }
  }
  return 0;
}

static uint32_t EncryptedBlockEnd(BaseHeap* heap, const EncryptedRegion& region,
                                  uint32_t base) {
  uint32_t end = base + kEncryptedPageSize;
  while (end < region.end && ReservationOf(heap, end) == base) {
    end += kEncryptedPageSize;
  }
  return end;
}

struct EncryptedPlacement {
  uint32_t address;
  // Whether the new block becomes the hint, else the hint clears.
  bool hint;
};

// Next fit: the gap after the hint block, else the lowest gap after a block
// that fits. The gap before the lowest block is taken only when larger than
// |size|, and the hint then clears, as it does in an empty region.
static std::optional<EncryptedPlacement> PlaceEncryptedBlock(
    BaseHeap* heap, const EncryptedRegion& region, uint32_t size) {
  const uint32_t hint = *region.hint;
  if (hint && ReservationOf(heap, hint) == hint) {
    const uint32_t after = EncryptedBlockEnd(heap, region, hint);
    if (NextEncryptedBlock(heap, region, after) - after >= size) {
      return EncryptedPlacement{after, true};
    }
  }
  const uint32_t first = NextEncryptedBlock(heap, region, region.start);
  if (first == region.end || first - region.start > size) {
    return EncryptedPlacement{region.start, false};
  }
  for (uint32_t block = first; block < region.end;) {
    const uint32_t after = EncryptedBlockEnd(heap, region, block);
    const uint32_t next = NextEncryptedBlock(heap, region, after);
    if (next - after >= size) {
      return EncryptedPlacement{after, true};
    }
    block = next;
  }
  return std::nullopt;
}

dword_result_t NtAllocateEncryptedMemory_entry(dword_t region_type,
                                               dword_t region_size,
                                               lpdword_t base_addr_ptr,
                                               const ppc_context_t& context) {
  const auto region = EncryptedRegionOf(region_type, context);
  if (!region) {
    return X_STATUS_INVALID_PARAMETER;
  }
  // Wraps to 0 for a size near 4 GB, which fails.
  const uint32_t size =
      xe::round_up(uint32_t(region_size), kEncryptedPageSize, false);
  if (!size || size > region->end - region->start) {
    return X_STATUS_INVALID_PARAMETER;
  }

  auto heap = kernel_memory()->LookupHeap(region->start);
  auto global_lock = global_critical_region::AcquireDirect();
  const auto placement = PlaceEncryptedBlock(heap, *region, size);
  if (!placement ||
      !heap->AllocFixed(placement->address, size, kEncryptedPageSize,
                        MemoryAllocationFlag::kMemoryAllocationReserve |
                            MemoryAllocationFlag::kMemoryAllocationCommit,
                        MemoryProtectFlag::kMemoryProtectRead |
                            MemoryProtectFlag::kMemoryProtectWrite)) {
    return X_STATUS_NO_MEMORY;
  }
  *region->hint = placement->hint ? placement->address : 0;

  XELOGD("NtAllocateEncryptedMemory = {:08X}", placement->address);
  *base_addr_ptr = placement->address;
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtAllocateEncryptedMemory, kMemory, kImplemented);

dword_result_t NtFreeEncryptedMemory_entry(dword_t region_type,
                                           dword_t base_address,
                                           const ppc_context_t& context) {
  const auto region = EncryptedRegionOf(region_type, context);
  const uint32_t address = base_address;
  if (!region || address < region->start || address >= region->end) {
    return X_STATUS_INVALID_PARAMETER;
  }
  auto heap = kernel_memory()->LookupHeap(region->start);
  auto global_lock = global_critical_region::AcquireDirect();
  // The 64 KB page the address rounds up to must start an allocation and hold
  // the address in its first 4 KB, which leaves only the base.
  const uint32_t page = xe::round_up(address, kEncryptedPageSize);
  if (ReservationOf(heap, page) != page) {
    return X_STATUS_INVALID_PARAMETER;
  }
  if (address >> 12 != page >> 12) {
    return X_STATUS_FREE_VM_NOT_AT_BASE;
  }
  if (!heap->Release(page)) {
    return X_STATUS_UNSUCCESSFUL;
  }
  // Freeing the hint block hands the hint to the block before it.
  if (*region->hint == page) {
    *region->hint = PreviousEncryptedBlock(heap, *region, page);
  }
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtFreeEncryptedMemory, kMemory, kImplemented);

uint32_t xeMmAllocatePhysicalMemoryEx(uint32_t type, uint32_t region_size,
                                      uint32_t protect_bits,
                                      uint32_t min_addr_range,
                                      uint32_t max_addr_range,
                                      uint32_t alignment) {
  // Type 1 takes the title's partition, type 2 the system's.
  if (type != 1 && type != 2) {
    return 0;
  }

  // Read-only or read-write, optionally uncached or write-combined, with one
  // page size at most.
  constexpr uint32_t kPageSizeFlags = X_MEM_LARGE_PAGES | X_MEM_16MB_PAGES;
  const uint32_t access = protect_bits & ~kPageSizeFlags;
  if ((protect_bits & kPageSizeFlags) == kPageSizeFlags ||
      (access & ~(X_PAGE_READONLY | X_PAGE_READWRITE | X_PAGE_NOCACHE |
                  X_PAGE_WRITECOMBINE)) ||
      !(access & X_PAGE_READONLY) == !(access & X_PAGE_READWRITE) ||
      ((access & X_PAGE_NOCACHE) && (access & X_PAGE_WRITECOMBINE))) {
    XELOGE("MmAllocatePhysicalMemoryEx: bad protection bits {:08X}",
           protect_bits);
    return 0;
  }

  // Either may be OR'ed into protect_bits:
  // X_PAGE_NOCACHE
  // X_PAGE_WRITECOMBINE
  // We could use this to detect what's likely GPU-synchronized memory
  // and let the GPU know we're messing with it (or even allocate from
  // the GPU). At least the D3D command buffer is X_PAGE_WRITECOMBINE.

  // Calculate page size.
  // Default            = 4KB
  // X_MEM_LARGE_PAGES  = 64KB
  // X_MEM_16MB_PAGES   = 16MB
  uint32_t page_size = 4 * 1024;
  if (protect_bits & X_MEM_LARGE_PAGES) {
    page_size = 64 * 1024;
  } else if (protect_bits & X_MEM_16MB_PAGES) {
    page_size = 16 * 1024 * 1024;
  }

  // The size rounds up to the page, the alignment down to whole 4 KB pages
  // and then up to the page.
  uint32_t adjusted_size = xe::round_up(region_size, page_size);
  uint32_t adjusted_alignment = xe::round_up(alignment & ~0xFFFu, page_size);

  auto heap = static_cast<PhysicalHeap*>(
      kernel_memory()->LookupHeapByType(true, page_size));
  // The bounds are physical, the 4 KB pages holding them, inside the partition
  // and what the heap maps.
  const uint32_t partition_low = type == 1 ? kSystemPhysicalMemoryEnd : 0;
  const uint32_t partition_high =
      type == 1 ? 0x1FFFFFFF : kSystemPhysicalMemoryEnd - 1;
  const uint32_t heap_base = heap->heap_base();
  const uint32_t heap_physical_low = heap->GetPhysicalAddress(heap_base);
  const uint32_t heap_physical_high =
      heap->GetPhysicalAddress(heap_base + (heap->heap_size() - 1));
  const uint32_t low =
      std::max({min_addr_range & ~0xFFFu, partition_low, heap_physical_low});
  const uint32_t high =
      std::min({max_addr_range | 0xFFF, partition_high, heap_physical_high});
  if (low > high) {
    return 0;
  }
  uint32_t base_address;
  if (!heap->AllocRange(heap_base + (low - heap_physical_low),
                        heap_base + (high - heap_physical_low), adjusted_size,
                        adjusted_alignment,
                        kMemoryAllocationReserve | kMemoryAllocationCommit,
                        FromXdkProtectFlags(protect_bits), true,
                        &base_address)) {
    // Failed - assume no memory available.
    XELOGW("MmAllocatePhysicalMemoryEx: Allocation failed: {:08X} Size: {:08X}",
           base_address, adjusted_size);
    return 0;
  }
  XELOGD("MmAllocatePhysicalMemoryEx = {:08X} Size: {:08X}", base_address,
         adjusted_size);

  return base_address;
}

// Type 0 is the caller's own process type.
static uint32_t PartitionType(uint32_t type, const ppc_context_t& context) {
  if (type) {
    return type;
  }
  return xeKeGetCurrentProcessType(context) == X_PROCTYPE_TITLE ? 1 : 2;
}

dword_result_t MmAllocatePhysicalMemoryEx_entry(
    dword_t type, dword_t region_size, dword_t protect_bits,
    dword_t min_addr_range, dword_t max_addr_range, dword_t alignment,
    const ppc_context_t& context) {
  return xeMmAllocatePhysicalMemoryEx(PartitionType(type, context), region_size,
                                      protect_bits, min_addr_range,
                                      max_addr_range, alignment);
}
DECLARE_XBOXKRNL_EXPORT1(MmAllocatePhysicalMemoryEx, kMemory, kImplemented);

dword_result_t MmAllocatePhysicalMemory_entry(dword_t type, dword_t region_size,
                                              dword_t protect_bits,
                                              const ppc_context_t& context) {
  return xeMmAllocatePhysicalMemoryEx(PartitionType(type, context), region_size,
                                      protect_bits, 0, 0xFFFFFFFFu, 0);
}
DECLARE_XBOXKRNL_EXPORT1(MmAllocatePhysicalMemory, kMemory, kImplemented);

// The page of the parent physical heap behind an address in the A0, C0 or E0
// window, which a console's page frame database answers for.
static std::optional<uint32_t> PhysicalWindowPage(uint32_t address) {
  auto heap = kernel_memory()->LookupHeap(address);
  if (!heap || heap->heap_type() != HeapType::kGuestPhysical ||
      heap->heap_base() < 0xA0000000) {
    return std::nullopt;
  }
  return static_cast<PhysicalHeap*>(heap)->GetPhysicalAddress(address) &
         ~0xFFFu;
}

void MmFreePhysicalMemory_entry(dword_t type, dword_t base_address) {
  // base_address = result of MmAllocatePhysicalMemory.

  // The block whose first page the address is in, through any window onto it.
  // An address outside physical memory such as 0 frees nothing.
  auto page = PhysicalWindowPage(base_address);
  if (!page) {
    return;
  }
  for (uint32_t page_size : {0x1000u, 0x10000u, 0x1000000u}) {
    auto heap = static_cast<PhysicalHeap*>(
        kernel_memory()->LookupHeapByType(true, page_size));
    const uint32_t physical_low = heap->GetPhysicalAddress(heap->heap_base());
    if (*page < physical_low || *page - physical_low >= heap->heap_size()) {
      continue;
    }
    const uint32_t address = heap->heap_base() + (*page - physical_low);
    HeapAllocationInfo info;
    if (!heap->QueryRegionInfo(address, &info, page_size) || !info.state ||
        info.allocation_base != address) {
      continue;
    }
    // Xenia's own reservations, the 16 MB window's GPU writeback and XPS block
    // at its base and the reserve-only ones, aren't the guest's to free.
    if (!(info.state & kMemoryAllocationCommit) ||
        (page_size == 0x1000000 && address == heap->heap_base())) {
      return;
    }
    heap->Release(address);
    return;
  }
}
DECLARE_XBOXKRNL_EXPORT1(MmFreePhysicalMemory, kMemory, kImplemented);

dword_result_t MmQueryAddressProtect_entry(dword_t base_address) {
  auto heap = kernel_state()->memory()->LookupHeap(base_address);
  // Only committed pages have a protection.
  uint32_t access;
  if (!heap || !heap->IsPageCommitted(base_address) ||
      !heap->QueryProtect(base_address, &access)) {
    access = 0;
  }
  access = !access ? 0 : ToXdkProtectFlags(access);
  // Physical memory doesn't report PAGE_USER_READONLY.
  if (PhysicalWindowPage(base_address)) {
    access &= ~X_PAGE_USER_READONLY;
  }
  // The 16 MB window maps all of physical memory read-only, except where a
  // block of 16 MB pages sets its own protection. The block at its base is
  // Xenia's reservation for GPU writeback and XPS, not one of those.
  if (heap && heap->page_size() == 16 * 1024 * 1024) {
    HeapAllocationInfo info;
    if (!access || (heap->QueryRegionInfo(base_address, &info, 1) &&
                    info.allocation_base == heap->heap_base())) {
      access = X_PAGE_READONLY;
    }
  }

  return access;
}
DECLARE_XBOXKRNL_EXPORT2(MmQueryAddressProtect, kMemory, kImplemented,
                         kHighFrequency);

void MmSetAddressProtect_entry(lpvoid_t base_address, dword_t region_size,
                               dword_t protect_bits) {
  constexpr uint32_t required_protect_bits =
      X_PAGE_NOACCESS | X_PAGE_READONLY | X_PAGE_READWRITE |
      X_PAGE_EXECUTE_READ | X_PAGE_EXECUTE_READWRITE;

  if (xe::bit_count(protect_bits & required_protect_bits) != 1) {
    // Many titles use invalid combination with zero valid bits set.
    // We're skipping assertion for these cases to prevent unnecessary spam.
    assert_false(xe::bit_count(protect_bits & required_protect_bits) > 1);
    return;
  }

  uint32_t protect = FromXdkProtectFlags(protect_bits);
  auto heap = kernel_memory()->LookupHeap(base_address);

  // More research required: 544307D1 uses it with base_address in xex range,
  // which causes write exception in long term. Probably console disables
  // modification of xex range page protection for security reasons.
  if (!heap || heap->heap_type() == HeapType::kGuestXex) {
    return;
  }

  heap->Protect(base_address.guest_address(), region_size, protect);
}
DECLARE_XBOXKRNL_EXPORT1(MmSetAddressProtect, kMemory, kImplemented);

dword_result_t MmQueryAllocationSize_entry(lpvoid_t base_address) {
  // Only the first 4 KB page of a physical block reports its size.
  if (auto page = PhysicalWindowPage(base_address.guest_address())) {
    HeapAllocationInfo info;
    if (!kernel_memory()->GetPhysicalHeap()->QueryRegionInfo(*page, &info,
                                                             0x1000) ||
        !info.state || info.allocation_base != *page) {
      return 0;
    }
    return info.allocation_size;
  }
  auto heap = kernel_state()->memory()->LookupHeap(base_address);
  uint32_t size;
  if (!heap || !heap->QuerySize(base_address, &size)) {
    size = 0;
  }

  return size;
}
DECLARE_XBOXKRNL_EXPORT1(MmQueryAllocationSize, kMemory, kImplemented);

dword_result_t xeMmQueryStatistics(
    pointer_t<X_MM_QUERY_STATISTICS_RESULT> stats_ptr) {
  if (!stats_ptr) {
    return X_STATUS_INVALID_PARAMETER;
  }

  const uint32_t size = sizeof(X_MM_QUERY_STATISTICS_RESULT);

  // A larger structure is accepted and keeps the caller's length.
  const uint32_t length = stats_ptr->size;
  if (length < size) {
    return X_STATUS_INVALID_PARAMETER;
  }

  // Zero out the struct.
  stats_ptr.Zero();

  // Set the constants the game is likely asking for.
  // These numbers are mostly guessed. If the game is just checking for
  // memory, this should satisfy it. If it's actually verifying things
  // this won't work :/
  stats_ptr->size = length;

  stats_ptr->total_physical_pages = 0x00020000;  // 512mb / 4kb pages
  stats_ptr->kernel_pages = 0x00000100;          // Previous value 0x300

  uint32_t reserved_pages = 0;
  uint32_t unreserved_pages = 0;
  uint32_t used_pages = 0;
  uint32_t reserved_pages_bytes = 0;
  const BaseHeap* physical_heaps[3] = {
      kernel_memory()->LookupHeapByType(true, 0x1000),
      kernel_memory()->LookupHeapByType(true, 0x10000),
      kernel_memory()->LookupHeapByType(true, 0x1000000)};

  kernel_memory()->GetHeapsPageStatsSummary(
      physical_heaps, std::size(physical_heaps), reserved_pages,
      unreserved_pages, used_pages, reserved_pages_bytes);

  assert_true(used_pages < stats_ptr->total_physical_pages);
  // Each partition's free 4 KB frames.
  const BaseHeap* physical =
      static_cast<const PhysicalHeap*>(physical_heaps[0])->parent_heap();
  stats_ptr->title.available_pages = physical->UnreservedPageCountInRange(
      kSystemPhysicalMemoryEnd, 0x1FFFFFFF);
  stats_ptr->title.total_virtual_memory_bytes = 0x2FFE0000;
  stats_ptr->title.reserved_virtual_memory_bytes = reserved_pages_bytes;
  stats_ptr->title.physical_pages = 0x00001000;  // TODO(gibbed): FIXME
  stats_ptr->title.pool_pages = 0x00000010;
  stats_ptr->title.stack_pages = 0x00000100;
  stats_ptr->title.image_pages = 0x00000100;
  stats_ptr->title.heap_pages = 0x00000100;
  stats_ptr->title.virtual_pages = 0x00000100;
  stats_ptr->title.page_table_pages = 0x00000100;
  stats_ptr->title.cache_pages = 0x00000100;

  stats_ptr->system.available_pages =
      physical->UnreservedPageCountInRange(0, kSystemPhysicalMemoryEnd - 1);
  stats_ptr->system.total_virtual_memory_bytes = 0x00000000;
  stats_ptr->system.reserved_virtual_memory_bytes = 0x00000000;
  stats_ptr->system.physical_pages = 0x00000000;
  stats_ptr->system.pool_pages = 0x00000000;
  stats_ptr->system.stack_pages = 0x00000000;
  stats_ptr->system.image_pages = 0x00000000;
  stats_ptr->system.heap_pages = 0x00000000;
  stats_ptr->system.virtual_pages = 0x00000000;
  stats_ptr->system.page_table_pages = 0x00000000;
  stats_ptr->system.cache_pages = 0x00000000;

  stats_ptr->highest_physical_page = 0x0001FFFF;

  return X_STATUS_SUCCESS;
}

dword_result_t MmQueryStatistics_entry(
    pointer_t<X_MM_QUERY_STATISTICS_RESULT> stats_ptr) {
  return xeMmQueryStatistics(stats_ptr);
}
DECLARE_XBOXKRNL_EXPORT2(MmQueryStatistics, kMemory, kImplemented,
                         kHighFrequency);

// https://msdn.microsoft.com/en-us/library/windows/hardware/ff554547(v=vs.85).aspx
dword_result_t MmGetPhysicalAddress_entry(dword_t base_address) {
  // PHYSICAL_ADDRESS MmGetPhysicalAddress(
  //   _In_  PVOID BaseAddress
  // );
  // base_address = result of MmAllocatePhysicalMemory.
  uint32_t physical_address = kernel_memory()->GetPhysicalAddress(base_address);
  assert_true(physical_address != UINT32_MAX);
  if (physical_address == UINT32_MAX) {
    physical_address = 0;
  }
  // The 4 KB and 64 KB windows only map a page of a block allocated in them,
  // the 16 MB window maps all of physical memory.
  if (PhysicalWindowPage(base_address)) {
    auto heap = kernel_memory()->LookupHeap(base_address);
    HeapAllocationInfo info;
    if (heap->page_size() != 16 * 1024 * 1024 &&
        (!heap->QueryRegionInfo(base_address, &info, 1) || !info.state)) {
      return 0;
    }
  }
  return physical_address;
}
DECLARE_XBOXKRNL_EXPORT1(MmGetPhysicalAddress, kMemory, kImplemented);

// A segment array mapping of scattered pages, by the base of its copy.
struct SegmentArrayCopy {
  std::vector<uint32_t> pages;
  // What the mapped bytes held when locked, empty for a read-only mapping.
  std::vector<uint8_t> original;
};
static std::mutex segment_array_mutex;
static std::unordered_map<uint32_t, SegmentArrayCopy> segment_array_copies;

void xeMmForgetSegmentArrays() {
  std::lock_guard<std::mutex> lock(segment_array_mutex);
  segment_array_copies.clear();
}

// Checked before a copy touches a page, as a page the guest cannot access would
// fault in host code.
static bool SegmentPageAccessible(Memory* memory, uint32_t page, bool write) {
  auto heap = memory->LookupHeap(page);
  if (!heap) {
    return false;
  }
  const auto access = heap->QueryRangeAccess(page, page + 0xFFF);
  return write ? access == xe::memory::PageAccess::kReadWrite
               : access != xe::memory::PageAccess::kNoAccess;
}

// Maps the 4 KB pages listed in |segment_array| as one range. |length| includes
// the offset into the first page, which the caller adds to the base itself.
dword_result_t MmLockAndMapSegmentArray_entry(dword_t unk0,
                                              lpdword_t segment_array,
                                              dword_t length,
                                              dword_t read_only) {
  const uint32_t page_count = (length + 0xFFF) >> 12;
  if (!page_count) {
    return 0;
  }
  std::vector<uint32_t> pages(page_count);
  bool contiguous = true;
  for (uint32_t i = 0; i < page_count; ++i) {
    pages[i] = segment_array[i] & ~0xFFFu;
    contiguous &= pages[i] == pages[0] + (i << 12);
  }
  // Pages that already form one range map as themselves.
  if (contiguous) {
    return pages[0];
  }
  // Scattered pages have no contiguous alias in the guest address space, so the
  // caller works on a copy, which goes back on unmap unless it was read-only.
  auto memory = kernel_memory();
  for (uint32_t page : pages) {
    if (!SegmentPageAccessible(memory, page, !read_only)) {
      XELOGE("MmLockAndMapSegmentArray: page {:08X} is not accessible", page);
      return 0;
    }
  }
  const uint32_t copy = memory->SystemHeapAlloc(page_count << 12, 0x1000);
  if (!copy) {
    XELOGE("MmLockAndMapSegmentArray: no memory to copy {} pages", page_count);
    return 0;
  }
  for (uint32_t i = 0; i < page_count; ++i) {
    std::memcpy(memory->TranslateVirtual(copy + (i << 12)),
                memory->TranslateVirtual(pages[i]), 0x1000);
  }
  SegmentArrayCopy entry;
  entry.pages = std::move(pages);
  if (!read_only) {
    const uint8_t* bytes = memory->TranslateVirtual(copy);
    entry.original.assign(bytes, bytes + length);
  }
  std::lock_guard<std::mutex> lock(segment_array_mutex);
  segment_array_copies[copy] = std::move(entry);
  return copy;
}
DECLARE_XBOXKRNL_EXPORT2(MmLockAndMapSegmentArray, kMemory, kImplemented,
                         kSketchy);

void MmUnlockAndUnmapSegmentArray_entry(dword_t base_address) {
  SegmentArrayCopy entry;
  {
    std::lock_guard<std::mutex> lock(segment_array_mutex);
    auto it = segment_array_copies.find(base_address);
    // A contiguous mapping is the pages themselves.
    if (it == segment_array_copies.end()) {
      return;
    }
    entry = std::move(it->second);
    segment_array_copies.erase(it);
  }
  auto memory = kernel_memory();
  // Only the bytes the caller changed go back, so other writes to the pages
  // since the lock stay.
  const uint32_t length = static_cast<uint32_t>(entry.original.size());
  for (uint32_t offset = 0; offset < length; offset += 0x1000) {
    const uint32_t size = std::min(length - offset, 0x1000u);
    const uint8_t* now = memory->TranslateVirtual(base_address + offset);
    const uint8_t* was = entry.original.data() + offset;
    if (!std::memcmp(now, was, size)) {
      continue;
    }
    // Freed since the lock, so nothing is left to write back to.
    const uint32_t page_address = entry.pages[offset >> 12];
    if (!SegmentPageAccessible(memory, page_address, true)) {
      continue;
    }
    uint8_t* page = memory->TranslateVirtual(page_address);
    for (uint32_t i = 0; i < size; ++i) {
      if (now[i] != was[i]) {
        page[i] = now[i];
      }
    }
  }
  memory->SystemHeapFree(base_address);
}
DECLARE_XBOXKRNL_EXPORT2(MmUnlockAndUnmapSegmentArray, kMemory, kImplemented,
                         kSketchy);

dword_result_t MmMapIoSpace_entry(dword_t unk0, lpvoid_t src_address,
                                  dword_t size, dword_t flags) {
  // I've only seen this used to map XMA audio contexts.
  // The code seems fine with taking the src address, so this just returns that.
  // If others start using it there could be problems.
  assert_true(unk0 == 2);
  assert_true(size == 0x40);
  assert_true(flags == 0x404);

  return src_address.guest_address();
}
DECLARE_XBOXKRNL_EXPORT1(MmMapIoSpace, kMemory, kImplemented);

constexpr uint32_t kPoolBlockUnit = 32;

struct X_POOL_ALLOC_HEADER {
  uint8_t unk_0;
  uint8_t block_size;  // in kPoolBlockUnit, with the header
  uint8_t unk_2;       // set this to 170
  uint8_t unk_3;
  xe::be<uint32_t> tag;
};

uint32_t xeAllocatePoolTypeWithTag(PPCContext* context, uint32_t size,
                                   uint32_t tag, uint32_t pool_selector) {
  if (size <= 0xFD8) {
    uint32_t adjusted_size = size + sizeof(X_POOL_ALLOC_HEADER);

    uint32_t addr =
        kernel_state()->memory()->SystemHeapAlloc(adjusted_size, 64);

    auto result_ptr = context->TranslateVirtual<X_POOL_ALLOC_HEADER*>(addr);
    result_ptr->block_size = static_cast<uint8_t>(
        xe::round_up(adjusted_size, kPoolBlockUnit) / kPoolBlockUnit);
    result_ptr->unk_2 = 170;
    result_ptr->tag = tag;

    return addr + sizeof(X_POOL_ALLOC_HEADER);
  } else {
    return kernel_state()->memory()->SystemHeapAlloc(size, 4096);
  }
}

dword_result_t ExAllocatePoolTypeWithTag_entry(dword_t size, dword_t tag,
                                               dword_t pool_selector,
                                               const ppc_context_t& context) {
  return xeAllocatePoolTypeWithTag(context, size, tag, pool_selector);
}
DECLARE_XBOXKRNL_EXPORT1(ExAllocatePoolTypeWithTag, kMemory, kImplemented);

dword_result_t ExAllocatePoolWithTag_entry(dword_t numbytes, dword_t tag,
                                           const ppc_context_t& context) {
  return xeAllocatePoolTypeWithTag(context, numbytes, tag, 0);
}
DECLARE_XBOXKRNL_EXPORT1(ExAllocatePoolWithTag, kMemory, kImplemented);

dword_result_t ExAllocatePool_entry(dword_t size,
                                    const ppc_context_t& context) {
  constexpr fourcc_t none = make_fourcc_le("None");
  return xeAllocatePoolTypeWithTag(context, size, none, 0);
}
DECLARE_XBOXKRNL_EXPORT1(ExAllocatePool, kMemory, kImplemented);

void xeFreePool(PPCContext* context, uint32_t base_address) {
  auto memory = context->kernel_state->memory();
  // if 4kb aligned, there is no pool header!
  if ((base_address & (4096 - 1)) == 0) {
    memory->SystemHeapFree(base_address);
  } else {
    memory->SystemHeapFree(base_address - sizeof(X_POOL_ALLOC_HEADER));
  }
}

void ExFreePool_entry(lpvoid_t base_address, const ppc_context_t& context) {
  xeFreePool(context, base_address.guest_address());
}
DECLARE_XBOXKRNL_EXPORT1(ExFreePool, kMemory, kImplemented);

// hv syscall 15, jumps into (bootloader function table??) alternative table ptr
// offset 224
// this is not a correct implementation. i just wanted to get it to return a
// value thats in the same range as the hv's values that kind of reflects the
// pages index and heap
dword_result_t KeGetImagePageTableEntry_entry(dword_t address,
                                              const ppc_context_t& ctx) {
  auto kernel_state = ctx->kernel_state;
  xe::BaseHeap* image_heap = kernel_state->memory()->LookupHeap(address);
  if (image_heap->heap_type() != HeapType::kGuestXex) {
    return 0;
  }
  uint32_t returned_value = address - image_heap->heap_base();

  // todo: its always a power of two, should shift
  returned_value /= image_heap->page_size();

  if (image_heap->page_size() < 65536) {
    returned_value |= 0x40000000;

    // TODO(Gliniak): Verify if 1 is set when page is marked as read-only. For
    // now there is not enough data, but dashboard 14xxx and above requires that
    // return from this call will have bit 0 set.
    returned_value |= 1;
  }

  // User mode maps a module from the PowerPC page protection in the low bits,
  // PP in bits 0-1 and no-execute in bit 2. Only a title that enters user mode
  // reads them, and bit 0 above means something else to the dashboard.
  if (kernel_state->memory()->user_virtual_membase()) {
    for (auto* module : kernel_state->processor()->GetModules()) {
      auto* xex_module = dynamic_cast<cpu::XexModule*>(module);
      xex2_section_type section_type;
      if (!xex_module || xex_module->is_patch() ||
          !xex_module->GetPageSectionType(address, &section_type)) {
        continue;
      }
      switch (section_type) {
        case XEX_SECTION_CODE:
          returned_value = (returned_value & ~0b111u) | 0b011;
          break;
        case XEX_SECTION_DATA:
          returned_value = (returned_value & ~0b111u) | 0b110;
          break;
        case XEX_SECTION_READONLY_DATA:
          returned_value = (returned_value & ~0b111u) | 0b111;
          break;
      }
      break;
    }
  }

  return returned_value & 0x400FFFFF;  // this is actually the mask it applies
                                       // to the final
  // result before returning it
}
DECLARE_XBOXKRNL_EXPORT1(KeGetImagePageTableEntry, kMemory, kStub);

dword_result_t KeLockL2_entry() {
  // Since the L2 cache isn't emulated, the XPS range is always backed, so
  // there's nothing to lock.
  return 0;
}
DECLARE_XBOXKRNL_EXPORT2(KeLockL2, kMemory, kImplemented, kSketchy);

void KeUnlockL2_entry() {}
DECLARE_XBOXKRNL_EXPORT2(KeUnlockL2, kMemory, kImplemented, kSketchy);

// Kernel stack ranges of the title (type 1) and system (type 2) regions,
// [low, high), for 4 KB and then 64 KB pages.
struct KernelStackSpace {
  uint32_t low;
  uint32_t high;
};
constexpr KernelStackSpace kKernelStackSpaces[2][2] = {
    {{0x30000000, 0x38000000}, {0x70000000, 0x78000000}},
    {{0x3A000000, 0x3FC00000}, {0x7A000000, 0x7F000000}}};

uint32_t xeMmCreateKernelStack(uint32_t stack_size, uint32_t type,
                               uint32_t* out_alloc_base) {
  if (type != 1 && type != 2) {
    return 0;
  }
  const uint32_t size = xe::round_up(stack_size, 0x1000u, false);
  const bool large_pages = !(size & 0xFFFF);
  const uint32_t guard = large_pages ? 0x10000 : 0x1000;
  const KernelStackSpace& space = kKernelStackSpaces[type - 1][large_pages];
  auto heap = kernel_memory()->LookupHeap(space.low);
  uint32_t address;
  if (!heap->AllocRange(space.low, space.high - 1, guard + size, guard,
                        kMemoryAllocationReserve | kMemoryAllocationCommit,
                        kMemoryProtectRead | kMemoryProtectWrite, false,
                        &address)) {
    return 0;
  }
  heap->Protect(address, guard, kMemoryProtectNoAccess);
  if (out_alloc_base) {
    *out_alloc_base = address;
  }
  return address + guard + size;
}
dword_result_t MmCreateKernelStack_entry(dword_t stack_size, dword_t type,
                                         const ppc_context_t& context) {
  // Type 0 is the caller's own process type.
  uint32_t resolved = type;
  if (!resolved) {
    resolved = xeKeGetCurrentProcessType(context) == X_PROCTYPE_TITLE ? 1 : 2;
  }
  return xeMmCreateKernelStack(stack_size, resolved);
}
DECLARE_XBOXKRNL_EXPORT1(MmCreateKernelStack, kMemory, kImplemented);

bool xeMmDeleteKernelStack(Memory* memory, uint32_t stack_base,
                           uint32_t stack_limit) {
  // The guard below the stack is one page of the stack's page size.
  const uint32_t guard = stack_base < 0x40000000 ? 0x1000 : 0x10000;
  const uint32_t address = stack_limit - guard;
  auto heap = memory->LookupHeap(address);
  return heap && heap->Release(address);
}
dword_result_t MmDeleteKernelStack_entry(lpvoid_t stack_base,
                                         lpvoid_t stack_end) {
  if (xeMmDeleteKernelStack(kernel_memory(), stack_base.guest_address(),
                            stack_end.guest_address())) {
    return X_STATUS_SUCCESS;
  }

  return X_STATUS_UNSUCCESSFUL;
}
DECLARE_XBOXKRNL_EXPORT1(MmDeleteKernelStack, kMemory, kImplemented);

dword_result_t MmIsAddressValid_entry(dword_t address,
                                      const ppc_context_t& ctx) {
  auto kernel = ctx->kernel_state;
  auto memory = kernel->memory();
  auto heap = memory->LookupHeap(address);
  if (!heap) {
    return 0;
  }

  return heap->QueryRangeAccess(address, address) !=
         memory::PageAccess::kNoAccess;
}

DECLARE_XBOXKRNL_EXPORT1(MmIsAddressValid, kMemory, kImplemented);

// A guest that writes code sweeps the instruction cache before running it, so
// this is where anything already compiled from that memory has to be dropped.
void KeSweepIcacheRange_entry(lpvoid_t address, dword_t length,
                              const ppc_context_t& ctx) {
  auto processor = ctx->processor;
  const uint32_t start = address.guest_address();
  processor->InvalidateCodeRange(start, length);
  // Code is written through whichever address space the writer runs in and
  // run from the other, so the range has to be forgotten under both names.
  const uint32_t kernel_start =
      ctx->processor->memory()->UserModeKernelAddress(start);
  if (kernel_start != start) {
    processor->InvalidateCodeRange(kernel_start, length);
  }
  const uint32_t user_start = xe::Memory::KernelModeUserAddress(start);
  if (user_start != start) {
    processor->InvalidateCodeRange(user_start, length);
  }
}
DECLARE_XBOXKRNL_EXPORT2(KeSweepIcacheRange, kMemory, kImplemented,
                         kHighFrequency);

// Writes dirty data cache lines back to memory, which host memory never holds
// back. Code written here still goes through KeSweepIcacheRange to be run.
void KeSweepDcacheRange_entry(lpvoid_t address, dword_t length) {}
DECLARE_XBOXKRNL_EXPORT2(KeSweepDcacheRange, kMemory, kImplemented,
                         kHighFrequency);

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe

DECLARE_XBOXKRNL_EMPTY_REGISTER_EXPORTS(Memory);
