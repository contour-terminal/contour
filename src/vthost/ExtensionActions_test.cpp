// SPDX-License-Identifier: Apache-2.0
#include <core/platform/Clock.hpp>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <vthost/ConnectionId.hpp>
#include <vthost/ExtensionActions.hpp>
#include <vthost/ExtensionHosting.hpp>

using vtcontrol::ExtensionState;
using vthost::ConnectionId;
using vthost::ExtensionActions;
using vthost::InvocationEffect;
using vthost::Origin;
using vthost::ServedHint;

namespace
{

/// One expected effect, by state.
struct EffectRow
{
    vtcontrol::ExtensionState state;
    InvocationEffect effect;
};

constexpr auto EffectRows = std::array {
    EffectRow { .state = vtcontrol::ExtensionState::Running, .effect = InvocationEffect::Deliver },
    EffectRow { .state = vtcontrol::ExtensionState::Stopped, .effect = InvocationEffect::StartThenDeliver },
    EffectRow { .state = vtcontrol::ExtensionState::Pending, .effect = InvocationEffect::AskAgain },
    EffectRow { .state = vtcontrol::ExtensionState::Disabled, .effect = InvocationEffect::Restart },
    EffectRow { .state = vtcontrol::ExtensionState::Denied, .effect = InvocationEffect::Ignore },
    EffectRow { .state = vtcontrol::ExtensionState::Failed, .effect = InvocationEffect::Ignore },
};

/// @return The connection numbered @p index on the native endpoint.
[[nodiscard]] ConnectionId connection(uint64_t index)
{
    return ConnectionId { .endpoint = "native", .index = index, .peer = {} };
}

/// An ExtensionActions that records every hint it raises.
struct Recorder
{
    std::vector<std::pair<std::string, ServedHint>> raised;
    core::platform::ManualClock clock {
        core::platform::SteadyTimePoint {}
    }; ///< When an action was invoked, and a reveal asked for.
    ExtensionActions actions {
        [this](std::string_view extension, ServedHint hint) {
            raised.emplace_back(std::string(extension), hint);
        },
        clock,
    };
};

} // namespace

TEST_CASE("invocationEffectOf: one row per state", "[daemon][presence]")
{
    STATIC_CHECK(vthost::InvocationRows.size() == EffectRows.size());
    for (auto const& row: EffectRows)
    {
        CAPTURE(std::to_underlying(row.state));
        CHECK(vthost::invocationEffectOf(row.state) == row.effect);
    }
}

TEST_CASE("ExtensionActions: an origin is stable per connection, distinct across, never reused",
          "[daemon][presence]")
{
    auto recorder = Recorder {};
    auto& actions = recorder.actions;
    auto const first = actions.originOf(connection(1));
    auto const second = actions.originOf(connection(2));
    CHECK(actions.originOf(connection(1)) == first);
    CHECK(first != second);
    actions.deliver("example", "open", first);
    actions.deliver("example", "open", second);
    REQUIRE(actions.take("example").size() == 2);
    CHECK(actions.connectionOf("example", first) == connection(1));
    CHECK(actions.connectionOf("example", second) == connection(2));

    actions.forget(connection(1));
    CHECK(actions.connectionOf("example", first) == std::nullopt);
    // The same connection attaching again -- or another -- gets a fresh origin: the old one names nothing.
    auto const again = actions.originOf(connection(1));
    CHECK(again != first);
    CHECK(again != second);
    CHECK(actions.connectionOf("example", first) == std::nullopt);
    CHECK(actions.connectionOf("example", Origin { 999 }) == std::nullopt);
}

TEST_CASE("ExtensionActions: an origin acts only for the extension it was handed to", "[daemon][presence]")
{
    auto recorder = Recorder {};
    auto& actions = recorder.actions;
    auto const origin = actions.originOf(connection(1));
    // Not handed out yet: no extension may act through it.
    CHECK(actions.connectionOf("example", origin) == std::nullopt);
    actions.deliver("example", "open", origin);
    REQUIRE(actions.take("example").size() == 1);
    CHECK(actions.connectionOf("example", origin) == connection(1));
    // Another extension, which was never handed it, cannot borrow it.
    CHECK(actions.connectionOf("notes", origin) == std::nullopt);
    actions.deliver("notes", "open", origin);
    REQUIRE(actions.take("notes").size() == 1);
    CHECK(actions.connectionOf("notes", origin) == connection(1));
}

TEST_CASE("ExtensionActions: an origin reveals once, and only just after the action that produced it",
          "[daemon][presence]")
{
    auto recorder = Recorder {};
    auto& actions = recorder.actions;
    auto& clock = recorder.clock;
    auto const origin = actions.originOf(connection(1));
    // Never handed out: no user action is behind it.
    CHECK(actions.claimReveal("example", origin) == std::nullopt);
    actions.deliver("example", "open", origin);
    REQUIRE(actions.take("example").size() == 1);

    SECTION("within the grace, once")
    {
        clock.advance(vthost::ServedInputGrace);
        CHECK(actions.claimReveal("example", origin) == connection(1));
        // Consumed by the first reveal: a second one has no user action behind it.
        CHECK(actions.claimReveal("example", origin) == std::nullopt);
        // The origin still names its window for what is not a reveal.
        CHECK(actions.connectionOf("example", origin) == connection(1));
        // The next action the user invokes through it allows the next reveal.
        actions.deliver("example", "open", origin);
        REQUIRE(actions.take("example").size() == 1);
        CHECK(actions.claimReveal("example", origin) == connection(1));
    }
    SECTION("past the grace, never: hours later the user is doing something else")
    {
        clock.advance(vthost::ServedInputGrace + std::chrono::milliseconds { 1 });
        CHECK(actions.claimReveal("example", origin) == std::nullopt);
        clock.advance(std::chrono::hours { 3 });
        CHECK(actions.claimReveal("example", origin) == std::nullopt);
    }
    SECTION("its connection detached, never")
    {
        actions.forget(connection(1));
        CHECK(actions.claimReveal("example", origin) == std::nullopt);
    }
    SECTION("for another extension, or as 0, never")
    {
        CHECK(actions.claimReveal("notes", origin) == std::nullopt);
        CHECK(actions.claimReveal("example", 0) == std::nullopt);
        // Nor did that consume the example extension's.
        CHECK(actions.claimReveal("example", origin) == connection(1));
    }
}

TEST_CASE("ExtensionActions: every delivery raises Actions", "[daemon][presence]")
{
    // The runner coalesces hints; raising only when a queue fills from empty would lose the wakeup of an
    // extension that faulted before it took what was queued.
    auto recorder = Recorder {};
    auto& actions = recorder.actions;
    auto const origin = actions.originOf(connection(1));
    CHECK_FALSE(actions.holdsActionsFor("example"));
    actions.deliver("example", "open", origin);
    actions.deliver("example", "refresh", origin);
    actions.deliver("notes", "open", origin);
    CHECK(recorder.raised
          == std::vector<std::pair<std::string, ServedHint>> { { "example", ServedHint::Actions },
                                                               { "example", ServedHint::Actions },
                                                               { "notes", ServedHint::Actions } });
    CHECK(actions.holdsActionsFor("example"));

    using Taken = std::vector<std::pair<std::string, Origin>>;
    CHECK(actions.take("example") == Taken { { "open", origin }, { "refresh", origin } });
    CHECK_FALSE(actions.holdsActionsFor("example"));
    CHECK(actions.take("example").empty());
    CHECK(actions.take("unknown").empty());

    actions.deliver("example", "open", origin);
    CHECK(recorder.raised.size() == 4);
}

TEST_CASE("ExtensionActions: beyond the bound the oldest is dropped", "[daemon][presence]")
{
    auto recorder = Recorder {};
    auto& actions = recorder.actions;
    auto const origin = actions.originOf(connection(1));
    for (auto const index: std::views::iota(std::size_t { 0 }, vthost::MaxQueuedActions + 1))
        actions.deliver("example", std::to_string(index), origin);

    auto const taken = actions.take("example");
    REQUIRE(taken.size() == vthost::MaxQueuedActions);
    CHECK(taken.front().first == "1");
    CHECK(taken.back().first == std::to_string(vthost::MaxQueuedActions));
    CHECK(recorder.raised.size() == vthost::MaxQueuedActions + 1);
}
