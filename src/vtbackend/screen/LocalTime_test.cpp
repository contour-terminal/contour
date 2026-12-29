// SPDX-License-Identifier: Apache-2.0
#include <vtbackend/screen/LocalTime.hpp>
#include <vtbackend/testing/LocalTimes.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>

using namespace vtbackend;
using namespace std::chrono_literals;

namespace
{

using std::chrono::local_seconds;
using std::chrono::system_clock;

/// 2026-03-08 10:00 UTC, when US Pacific time springs forward from -8:00 to -7:00.
constexpr auto SpringForward = std::chrono::sys_days { 2026y / std::chrono::March / 8 } + 10h;
/// 2026-11-01 09:00 UTC, when it falls back to -8:00.
constexpr auto FallBack = std::chrono::sys_days { 2026y / std::chrono::November / 1 } + 9h;

/// @return @p when in US Pacific time of 2026: -7:00 between SpringForward and FallBack, -8:00 otherwise.
[[nodiscard]] local_seconds pacific(system_clock::time_point when) noexcept
{
    auto const daylight = when >= SpringForward && when < FallBack;
    auto const utc = std::chrono::floor<std::chrono::seconds>(when).time_since_epoch();
    return local_seconds { utc + (daylight ? -7h : -8h) };
}

constexpr auto Noon = std::chrono::sys_days { 2026y / std::chrono::June / 15 } + 12h;

} // namespace

TEST_CASE("LocalTime.utcOffsetAt", "[localtime]")
{
    SECTION("a zone east of Greenwich, off the hour: +5:30")
    {
        CHECK(utcOffsetAt(&fixedOffsetLocalTime<330>, Noon) == 5h + 30min);
    }

    SECTION("a zone west of Greenwich is negative: -8:00")
    {
        CHECK(utcOffsetAt(&fixedOffsetLocalTime<-480>, Noon) == -8h);
    }

    SECTION("UTC itself is no offset")
    {
        CHECK(utcOffsetAt(&fixedOffsetLocalTime<0>, Noon) == 0min);
    }

    SECTION("a fraction of a second in the instant does not skew the offset")
    {
        // The conversion truncates to the second; the offset is still whole minutes on either side of zero.
        CHECK(utcOffsetAt(&fixedOffsetLocalTime<330>, Noon + 999ms) == 5h + 30min);
        CHECK(utcOffsetAt(&fixedOffsetLocalTime<-480>, Noon + 999ms) == -8h);
        CHECK(utcOffsetAt(&fixedOffsetLocalTime<-480>, system_clock::time_point {} - 1ms) == -8h);
    }

    SECTION("the offset is the one in force at the instant, across daylight saving")
    {
        CHECK(utcOffsetAt(&pacific, SpringForward - 1s) == -8h);
        CHECK(utcOffsetAt(&pacific, SpringForward) == -7h);
        CHECK(utcOffsetAt(&pacific, Noon) == -7h);
        CHECK(utcOffsetAt(&pacific, FallBack - 1s) == -7h);
        CHECK(utcOffsetAt(&pacific, FallBack) == -8h);
    }
}
