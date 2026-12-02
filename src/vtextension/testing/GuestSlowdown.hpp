// SPDX-License-Identifier: Apache-2.0
//
// Test-only: the guest's deadlines, stretched in a ThreadSanitizer build.
#pragma once

#include <crispy/ThreadSanitizer.hpp>

#include <vtextension/DaemonLimits.hpp>
#include <vtextension/ExtensionLimits.hpp>

namespace vtextension::testing
{

/// How many times longer the guest's deadlines are in this build than the daemon's own. ThreadSanitizer runs
/// code 5 to 15 times slower (its documentation) -- the WebAssembly interpreter included, which runs the
/// guest -- so a guest that keeps to the daemon's 200 ms in a release build overruns it there, and is
/// disabled: the upper end of that range. AddressSanitizer runs it within the daemon's own limits, and keeps
/// them.
inline constexpr auto GuestSlowdown = crispy::IsThreadSanitized ? 15 : 1;

/// @return The daemon world's limits, their call and load deadlines stretched by GuestSlowdown.
[[nodiscard]] constexpr ExtensionLimits guestTestLimits() noexcept
{
    auto limits = daemonWorldLimits();
    limits.callDeadline *= GuestSlowdown;
    limits.loadDeadline *= GuestSlowdown;
    return limits;
}

} // namespace vtextension::testing
