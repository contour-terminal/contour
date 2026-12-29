// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

namespace contour::platform
{

/// Who asked the application to quit.
enum class QuitOrigin : uint8_t
{
    User = 0, ///< The user, through the Dock, the tray, or an application command; or not known.
    System,   ///< The system, to log out, restart or shut down: it must not be kept waiting.
};

#ifdef __APPLE__
/// @return Who asked for the quit being delivered now, by the reason in its Apple event. GUI thread.
[[nodiscard]] QuitOrigin currentQuitOrigin();
#else
/// @return User: elsewhere the session manager announces the end of the session (commitDataRequest).
[[nodiscard]] constexpr QuitOrigin currentQuitOrigin() noexcept
{
    return QuitOrigin::User;
}
#endif

} // namespace contour::platform
