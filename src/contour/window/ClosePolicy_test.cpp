// SPDX-License-Identifier: Apache-2.0
#include <contour/window/ClosePolicy.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <utility>
#include <vector>

using namespace contour::window;
using contour::config::ConfirmClose;

namespace
{

[[nodiscard]] PaneProgram idle()
{
    return { .activity = PaneActivity::Idle, .program = {} };
}

[[nodiscard]] PaneProgram running(std::string program)
{
    return { .activity = PaneActivity::Running, .program = std::move(program) };
}

[[nodiscard]] PaneProgram unknown()
{
    return { .activity = PaneActivity::Unknown, .program = {} };
}

} // namespace

TEST_CASE("ClosePolicy.running asks if and only if something runs, whichever way it is closed",
          "[closepolicy]")
{
    for (auto const door: { CloseDoor::Direct, CloseDoor::IfBusy, CloseDoor::SidebarMenu })
    {
        auto const asks = [door](std::vector<PaneProgram> const& panes) {
            return closeConfirmationFor(ConfirmClose::Running, door, panes) == CloseConfirmation::Ask;
        };
        CHECK_FALSE(asks({}));
        CHECK_FALSE(asks({ idle(), idle() }));
        CHECK(asks({ idle(), running("vim") }));
        // What cannot be told may be vim.
        CHECK(asks({ idle(), unknown() }));
    }
}

TEST_CASE("ClosePolicy.what runs matters only where the answer depends on it", "[closepolicy]")
{
    // Where dependsOnPrograms() says no, the answer is the same whatever runs: nobody has to look.
    for (auto const policy: { ConfirmClose::Never, ConfirmClose::Running, ConfirmClose::Sidebar })
        for (auto const door: { CloseDoor::Direct, CloseDoor::IfBusy, CloseDoor::SidebarMenu })
        {
            auto const differs = closeConfirmationFor(policy, door, std::vector { running("vim") })
                                 != closeConfirmationFor(policy, door, {});
            CHECK(dependsOnPrograms(policy, door) == differs);
        }
}

TEST_CASE("ClosePolicy.a program's name is made safe and cut", "[closepolicy]")
{
    CHECK(runningProgram("/usr/bin/vim").program == "vim");
    CHECK_FALSE(runningProgram("a\033[31mb").program.contains('\033'));
    // A daemon's word, which nothing bounds; cut between characters, never inside one.
    auto const longName = runningProgram(std::string(63, 'x') + "ä" + std::string(1000, 'y')).program;
    CHECK(longName == std::string(63, 'x') + "…");

    using vtpty::ForegroundState;
    CHECK(paneProgramOf({ .state = ForegroundState::Idle, .program = {} }).activity == PaneActivity::Idle);
    CHECK(paneProgramOf({ .state = ForegroundState::Running, .program = "ssh" }).program == "ssh");
    CHECK(paneProgramOf({}).activity == PaneActivity::Unknown);
}

TEST_CASE("ClosePolicy.sidebar is what every release before the setting did", "[closepolicy]")
{
    auto const busy = std::vector { running("vim") };
    auto const quiet = std::vector { idle() };
    auto const answer = [](CloseDoor door, std::vector<PaneProgram> const& panes) {
        return closeConfirmationFor(ConfirmClose::Sidebar, door, panes);
    };
    CHECK(answer(CloseDoor::Direct, busy) == CloseConfirmation::None);
    CHECK(answer(CloseDoor::IfBusy, busy) == CloseConfirmation::Ask);
    CHECK(answer(CloseDoor::IfBusy, quiet) == CloseConfirmation::None);
    CHECK(answer(CloseDoor::SidebarMenu, quiet) == CloseConfirmation::Ask);
}

TEST_CASE("ClosePolicy.never asks nothing", "[closepolicy]")
{
    auto const busy = std::vector { running("vim") };
    for (auto const door: { CloseDoor::Direct, CloseDoor::IfBusy, CloseDoor::SidebarMenu })
        CHECK(closeConfirmationFor(ConfirmClose::Never, door, busy) == CloseConfirmation::None);
}

TEST_CASE("ClosePolicy.the sentence names each program once and counts the rest", "[closepolicy]")
{
    auto const said = [](std::vector<PaneProgram> const& panes) {
        return runningSentence(panes);
    };
    CHECK(said({}).empty());
    CHECK(said({ idle() }).empty());
    CHECK(said({ unknown() }) == "A program may still be running.");
    CHECK(said({ running("") }) == "A program may still be running.");
    CHECK(said({ idle(), running("vim"), running("vim") }) == "“vim” is still running.");
    CHECK(said({ running("vim"), unknown(), running("ssh") }) == "“vim” and “ssh” are still running.");
    CHECK(said({ running("a"), running("b"), running("c") }) == "“a”, “b” and “c” are still running.");
    CHECK(said({ running("a"), running("b"), running("c"), running("d") })
          == "“a”, “b”, “c” and 1 other program are still running.");
    CHECK(said({ running("a"), running("b"), running("c"), running("d"), running("e") })
          == "“a”, “b”, “c” and 2 other programs are still running.");
}
