/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_LIVE_SESSIONS_H_
#define XENIA_KERNEL_XAM_LIVE_SESSIONS_H_

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace xe {
namespace kernel {
namespace util {
struct MatchmakingQuery;
}  // namespace util

namespace xam {

// A context, or a property whose id carries its type in the top four bits.
struct SessionAttribute {
  uint32_t id = 0;
  // A context's value or a number's bits, a 32-bit one in the low half.
  uint64_t value = 0;
  // A string's or binary property's bytes, laid out as the guest has them.
  std::vector<uint8_t> data;
  bool operator==(const SessionAttribute&) const = default;
};

// What the host of a Live session lists it with.
struct SessionDescription {
  // XSESSION_INFO, laid out as the guest has it.
  std::array<uint8_t, 0x3C> info{};
  uint32_t flags = 0;
  uint32_t open_public_slots = 0, open_private_slots = 0;
  uint32_t filled_public_slots = 0, filled_private_slots = 0;
  std::vector<SessionAttribute> attributes;
  bool operator==(const SessionDescription&) const = default;
};

std::vector<uint8_t> SerializeSession(const SessionDescription& session);
std::optional<SessionDescription> ParseSession(std::span<const uint8_t> bytes);

// The matchmaking sessions with public room for |users| that |query| finds,
// in its order and with the attributes it returns, at most |max_results|. A
// filter holds a session back only when it has the attribute and the search
// gave the parameter.
std::vector<SessionDescription> FindSessions(
    const util::MatchmakingQuery& query,
    std::vector<SessionDescription> sessions,
    std::span<const SessionAttribute> parameters, uint32_t users,
    uint32_t max_results);

// Lays |sessions| out as an XSESSION_SEARCHRESULT_HEADER at the start of
// |buffer|, which the guest sees at |guest_address|, with the results and
// their attributes after it. Fails with
// X_ONLINE_E_SESSION_INSUFFICIENT_BUFFER when they don't fit.
uint32_t WriteSearchResults(std::span<const SessionDescription> sessions,
                            std::span<uint8_t> buffer, uint32_t guest_address);

// Lays out XUSER_STATS_READ_RESULTS at the start of |buffer|, which the guest
// sees at |guest_address|, with a view for each of |view_ids| holding no rows.
// Titles read a view's first row without checking how many there are so the
// rest of the buffer is zeroed and each view's rows point past the views.
// False when the views don't fit.
bool WriteStatsResults(std::span<const uint32_t> view_ids,
                       std::span<uint8_t> buffer, uint32_t guest_address);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_LIVE_SESSIONS_H_
