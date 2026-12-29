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

} // namespace

TEST_CASE("ClosePolicy.whether a close asks", "[closepolicy]")
{
    auto const asks = [](ConfirmClose policy, CloseDoor door, std::vector<PaneProgram> const& panes) {
        return closeConfirmationFor(policy, door, panes) == CloseConfirmation::Ask;
    };
    auto const quiet = std::vector { idle(), idle() };
    auto const busy = std::vector { idle(), running("vim") };
    for (auto const door: { CloseDoor::Direct, CloseDoor::IfBusy, CloseDoor::SidebarMenu })
    {
        CHECK_FALSE(asks(ConfirmClose::Running, door, {}));
        CHECK_FALSE(asks(ConfirmClose::Running, door, quiet));
        CHECK(asks(ConfirmClose::Running, door, busy));
        // What cannot be told may be vim.
        CHECK(asks(ConfirmClose::Running, door, { idle(), PaneProgram {} }));
        CHECK_FALSE(asks(ConfirmClose::Never, door, busy));
    }
    // What every release before the setting did.
    CHECK_FALSE(asks(ConfirmClose::Sidebar, CloseDoor::Direct, busy));
    CHECK(asks(ConfirmClose::Sidebar, CloseDoor::IfBusy, busy));
    CHECK_FALSE(asks(ConfirmClose::Sidebar, CloseDoor::IfBusy, quiet));
    CHECK(asks(ConfirmClose::Sidebar, CloseDoor::SidebarMenu, quiet));
}

TEST_CASE("ClosePolicy.a program's name is made safe and cut", "[closepolicy]")
{
    CHECK(runningProgram("/usr/bin/vim").program == "vim");
    CHECK_FALSE(runningProgram("a\033[31mb").program.contains('\033'));
    // A daemon's word, which nothing bounds; cut between characters, never inside one.
    CHECK(runningProgram(std::string(63, 'x') + "ä" + std::string(1000, 'y')).program
          == std::string(63, 'x') + "…");
}

TEST_CASE("ClosePolicy.the sentence names each program once and counts the rest", "[closepolicy]")
{
    CHECK(runningSentence(std::vector { idle() }).empty());
    CHECK(runningSentence(std::vector { running("") }) == "A program may still be running.");
    CHECK(runningSentence(std::vector { idle(), running("vim"), running("vim") })
          == "“vim” is still running.");
    CHECK(runningSentence(std::vector { running("vim"), PaneProgram {}, running("ssh") })
          == "“vim” and “ssh” are still running.");
    CHECK(runningSentence(std::vector { running("a"), running("b"), running("c"), running("d") })
          == "“a”, “b”, “c” and 1 other program are still running.");
}
