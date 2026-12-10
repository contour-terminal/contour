// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <chrono>

namespace vtbackend
{

/// Reads an instant's UTC fields shifted by @p OffsetMinutes as local civil time, so a test spells the same
/// text in every time zone it runs in.
/// @tparam OffsetMinutes The zone's fixed offset from UTC, in minutes.
/// @param when The instant to convert.
/// @return @p when in that zone's civil time, to the second.
template <int OffsetMinutes = 0>
[[nodiscard]] std::chrono::local_seconds fixedOffsetLocalTime(
    std::chrono::system_clock::time_point when) noexcept
{
    return std::chrono::local_seconds { std::chrono::floor<std::chrono::seconds>(when).time_since_epoch()
                                        + std::chrono::minutes { OffsetMinutes } };
}

} // namespace vtbackend
