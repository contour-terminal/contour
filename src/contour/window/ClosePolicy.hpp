// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Whether closing something asks first, and what the question says runs in it: decisions over the
/// `confirm_close` setting, the way the close was asked for, and what is in front of each pane that would
/// end. Pure and Qt-free. The window asks the question (WindowController::askBeforeClosing()).

#include <contour/config/ConfirmClose.hpp>
#include <contour/window/ChromeKeys.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <ranges>
#include <span>
#include <string>
#include <vector>

namespace contour::window
{

/// How a close was asked for: what `confirm_close: sidebar` tells apart.
enum class CloseDoor : uint8_t
{
    Direct = 0,  ///< A shortcut, a tab's close button or middle click, a menu, the window's button, Quit.
    IfBusy,      ///< Backspace on a focused tab, and closing a workspace.
    SidebarMenu, ///< A menu of the sidebar.
};

/// What is in front of one pane that would end.
struct PaneProgram
{
    PaneActivity activity = PaneActivity::Unknown; ///< Whether a program runs in it.
    std::string program {};                        ///< Its name while Running, made safe to show.
};

/// Whether a close asks first.
/// @param policy The `confirm_close` setting.
/// @param door How the close was asked for.
/// @param panes What is in front of every pane that would end; none when nothing would.
/// @return Ask when the question is to be put; None to close at once.
[[nodiscard]] inline CloseConfirmation closeConfirmationFor(config::ConfirmClose policy,
                                                            CloseDoor door,
                                                            std::span<PaneProgram const> panes)
{
    auto const busy = std::ranges::any_of(
        panes, [](PaneProgram const& pane) { return pane.activity != PaneActivity::Idle; });
    auto const whenBusy = busy ? CloseConfirmation::Ask : CloseConfirmation::None;
    switch (policy)
    {
        case config::ConfirmClose::Never: return CloseConfirmation::None;
        case config::ConfirmClose::Running: return whenBusy;
        case config::ConfirmClose::Sidebar:
            switch (door)
            {
                case CloseDoor::Direct: return CloseConfirmation::None;
                case CloseDoor::IfBusy: return whenBusy;
                case CloseDoor::SidebarMenu: return CloseConfirmation::Ask;
            }
            break;
    }
    return whenBusy;
}

/// @param panes What is in front of every pane that would end.
/// @return The first running program's name; empty when none could be named.
[[nodiscard]] inline std::string firstProgramOf(std::span<PaneProgram const> panes)
{
    auto const named = std::ranges::find_if(panes, [](PaneProgram const& pane) {
        return pane.activity == PaneActivity::Running && !pane.program.empty();
    });
    return named != panes.end() ? named->program : std::string {};
}

/// The most programs a close question names; the rest are counted.
inline constexpr auto MostProgramsNamed = size_t { 3 };

/// Says what still runs in the panes that would end, each program once.
/// @param panes What is in front of every one of them.
/// @return `“vim” is still running.`, `“vim”, “ssh” and 2 other programs are still running.`; a sentence that
///         names none when only panes that cannot be told are left; empty when every pane is idle.
[[nodiscard]] inline std::string runningSentence(std::span<PaneProgram const> panes)
{
    auto names = std::vector<std::string> {};
    auto unnamed = size_t { 0 };
    for (auto const& pane: panes)
    {
        if (pane.activity == PaneActivity::Idle)
            continue;
        if (pane.activity == PaneActivity::Unknown || pane.program.empty())
            ++unnamed;
        else if (!std::ranges::contains(names, pane.program))
            names.push_back(pane.program);
    }
    if (names.empty())
        return unnamed == 0 ? std::string {} : std::string { "A program may still be running." };

    auto const named = std::min(names.size(), MostProgramsNamed);
    auto const rest = names.size() - named;
    auto sentence = std::string {};
    for (auto const index: std::views::iota(size_t { 0 }, named))
    {
        if (index > 0)
            sentence += index + 1 == named && rest == 0 ? " and " : ", ";
        sentence += std::format("“{}”", names[index]);
    }
    if (rest > 0)
        sentence += std::format(" and {} other {}", rest, rest == 1 ? "program" : "programs");
    return sentence + (names.size() == 1 ? " is still running." : " are still running.");
}

} // namespace contour::window
