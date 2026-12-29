// SPDX-License-Identifier: Apache-2.0
#include <vtpty/ForegroundProcess.hpp>

#include <vtpty/ProgramName.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace vtpty
{

namespace
{
    /// The interactive shells, by programStem(): a shell waits for the command it runs, so the walk goes on
    /// below one. Not `wsl` (nor `wslhost`): it runs another system's programs, a relay rather than a shell,
    /// and is named as such.
    constexpr auto Shells = std::array<std::string_view, 14> {
        "bash", "cmd",        "csh",  "dash", "elvish", "fish",  "ksh",
        "nu",   "powershell", "pwsh", "sh",   "tcsh",   "xonsh", "zsh",
    };

    [[nodiscard]] bool isShell(std::string_view name) noexcept
    {
        return std::ranges::any_of(Shells,
                                   [name](std::string_view shell) { return isSameProgram(name, shell); });
    }

    /// Programs a terminal is started with that only relay a shell running elsewhere (on a Flatpak's host,
    /// in a WSL distribution), where its foreground cannot be asked for.
    constexpr auto Relays = std::array<std::string_view, 3> { "flatpak-spawn", "wsl", "wslhost" };

    [[nodiscard]] bool isRelay(std::string_view name) noexcept
    {
        return std::ranges::any_of(Relays,
                                   [name](std::string_view relay) { return isSameProgram(name, relay); });
    }
} // namespace

ForegroundActivity foregroundActivityOf(ForegroundLeader leader,
                                        std::optional<std::string> name,
                                        std::string_view loginShell)
{
    // A platform that names no process still tells the terminal's own one: nearly always its shell.
    if (leader == ForegroundLeader::Spawned)
    {
        if (!name)
            return { .state = ForegroundState::Idle, .program = {} };
        if (isRelay(*name))
            return {};
        // A login shell's argv[0] starts with a dash, which some systems report as the name.
        auto const shown = std::string_view { *name }.substr(name->starts_with('-') ? 1 : 0);
        if (isShell(shown) || isSameProgram(shown, loginShell))
            return { .state = ForegroundState::Idle, .program = {} };
    }
    return { .state = ForegroundState::Running, .program = std::move(name).value_or(std::string {}) };
}

std::optional<std::string> foregroundProcessOf(std::span<ProcessEntry const> processes, uint32_t rootPid)
{
    auto const root = std::ranges::find(processes, rootPid, &ProcessEntry::pid);
    if (root == processes.end())
        return std::nullopt;

    auto const* current = &*root;
    // Each step goes to a strictly newer process, so the walk ends; the bound guards a snapshot whose times
    // are all equal.
    for ([[maybe_unused]] auto const step: std::views::iota(size_t { 0 }, processes.size()))
    {
        if (!isShell(current->name))
            break;
        auto const isChild = [current](ProcessEntry const& entry) {
            return entry.parentPid == current->pid && entry.pid != current->pid && entry.creationTime != 0
                   && entry.creationTime > current->creationTime;
        };
        auto children = processes | std::views::filter(isChild);
        auto const newest = std::ranges::max_element(children, {}, &ProcessEntry::creationTime);
        if (newest == children.end())
            break;
        current = &*newest;
    }
    return current->name;
}

ForegroundActivity foregroundActivityIn(std::span<ProcessEntry const> processes, uint32_t rootPid)
{
    auto name = foregroundProcessOf(processes, rootPid);
    if (!name)
        return {};
    // The walk leaves the first process only where that is a shell, so one named as it is has no child.
    auto const root = std::ranges::find(processes, rootPid, &ProcessEntry::pid);
    auto const leader =
        *name == root->name || isShell(*name) ? ForegroundLeader::Spawned : ForegroundLeader::Other;
    return foregroundActivityOf(leader, std::move(name), {});
}

} // namespace vtpty
