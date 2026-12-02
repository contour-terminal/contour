// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The operating system's CPU-time records as durations: one conversion each, shared by the thread clock
/// (ThreadCpuClock.cpp) and the process handles that read a host process's time (wasm/remote/process/).

#include <chrono>
#include <cstdint>
#include <ratio>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <ctime>
#endif

namespace vtextension::detail
{

#ifdef _WIN32
/// The unit a FILETIME counts in: 100 nanoseconds.
using FileTimeSteps = std::chrono::duration<std::uint64_t, std::ratio<1, 10'000'000>>;

/// @return The duration @p time holds, as GetThreadTimes() and GetProcessTimes() fill it.
[[nodiscard]] inline std::chrono::nanoseconds durationOf(FILETIME const& time) noexcept
{
    auto const steps = FileTimeSteps { (std::uint64_t { time.dwHighDateTime } << 32U) | time.dwLowDateTime };
    return std::chrono::duration_cast<std::chrono::nanoseconds>(steps);
}
#else
/// @return The duration @p time holds, as clock_gettime() fills it.
[[nodiscard]] inline std::chrono::nanoseconds durationOf(timespec const& time) noexcept
{
    return std::chrono::seconds { time.tv_sec } + std::chrono::nanoseconds { time.tv_nsec };
}
#endif

} // namespace vtextension::detail
