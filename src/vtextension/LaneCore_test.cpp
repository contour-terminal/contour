// SPDX-License-Identifier: Apache-2.0
#include <catch2/catch_test_macros.hpp>

#include <chrono>

#include <vtextension/ExtensionLimits.hpp>
#include <vtextension/LaneCore.hpp>

using core::platform::SteadyTimePoint;
using vtextension::ExtensionLimits;
using vtextension::FaultLedger;
using namespace std::chrono_literals;

namespace
{

/// The limits a ledger reads: three faults within a minute disable, backing off 250 ms, doubling.
[[nodiscard]] ExtensionLimits limits()
{
    auto result = ExtensionLimits {};
    result.faultsBeforeDisable = 3;
    result.faultWindow = 60s;
    result.initialBackoff = 250ms;
    return result;
}

} // namespace

TEST_CASE("FaultLedger: each recent fault doubles the back-off, until too many disable",
          "[vtextension][lane]")
{
    auto const policy = limits();
    auto ledger = FaultLedger { policy };
    auto const start = SteadyTimePoint {};

    auto const first = ledger.record(start);
    CHECK(first.verdict == FaultLedger::Verdict::BackOff);
    CHECK(first.faultsInWindow == 1);
    CHECK(first.backoff == 250ms);

    auto const second = ledger.record(start + 1s);
    CHECK(second.verdict == FaultLedger::Verdict::BackOff);
    CHECK(second.faultsInWindow == 2);
    CHECK(second.backoff == 500ms);

    auto const third = ledger.record(start + 2s);
    CHECK(third.verdict == FaultLedger::Verdict::Disable);
    CHECK(third.faultsInWindow == 3);
}

TEST_CASE("FaultLedger: a fault leaves the window after faultWindow", "[vtextension][lane]")
{
    auto const policy = limits();
    auto ledger = FaultLedger { policy };
    auto const start = SteadyTimePoint {};
    CHECK(ledger.record(start).faultsInWindow == 1);
    CHECK(ledger.record(start + 1s).faultsInWindow == 2);
    // The first is more than a minute old by now, the second is not.
    auto const later = ledger.record(start + 60s + 500ms);
    CHECK(later.verdict == FaultLedger::Verdict::BackOff);
    CHECK(later.faultsInWindow == 2);
    CHECK(later.backoff == 500ms);
}

TEST_CASE("FaultLedger: clear starts a fresh window", "[vtextension][lane]")
{
    auto const policy = limits();
    auto ledger = FaultLedger { policy };
    auto const start = SteadyTimePoint {};
    (void) ledger.record(start);
    (void) ledger.record(start + 1s);
    ledger.clear();
    auto const next = ledger.record(start + 2s);
    CHECK(next.verdict == FaultLedger::Verdict::BackOff);
    CHECK(next.faultsInWindow == 1);
    CHECK(next.backoff == 250ms);
}

TEST_CASE("FaultLedger: the back-off doubles at most MaxBackoffDoublings times", "[vtextension][lane]")
{
    auto policy = limits();
    policy.faultsBeforeDisable = 1000;
    policy.faultWindow = 3600s;
    policy.initialBackoff = 1ms;
    auto ledger = FaultLedger { policy };
    auto last = FaultLedger::Outcome {};
    for (auto index = 0; index < 40; ++index)
        last = ledger.record(SteadyTimePoint {} + std::chrono::seconds { index });
    CHECK(last.verdict == FaultLedger::Verdict::BackOff);
    CHECK(last.backoff == std::chrono::milliseconds { 1 } * (1U << FaultLedger::MaxBackoffDoublings));
}
