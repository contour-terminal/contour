// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// What the chrome inside a window calls a tab and a pane, decided once for every place that names them: the
/// tab strip, the band's breadcrumb, the sidebar's rows and the pane headers. Pure and Qt-free.
///
/// Only the OS window title carries the application's name (osWindowTitle()); every label inside the window
/// is the session's own title, so a pane never reads "zsh - Contour" in a window that already says Contour.

#include <cstdint>
#include <string>
#include <string_view>

#include <vtworkspace/TabName.hpp>

namespace contour::window
{

/// What a tab is called when nothing names it yet: no user-given name, no pane title, no program.
inline constexpr std::string_view DefaultTabTitle = "Terminal";

/// What could name a tab, in precedence order. An empty one names nothing.
struct TabTitleInputs
{
    std::string_view name {};    ///< The user-given name, which names the tab over everything else.
    std::string_view pane {};    ///< The focused pane's label (its title, through the profile's template).
    std::string_view program {}; ///< What runs in the focused pane, for a pane that has no title yet.
};

/// The one decision of what a tab is called, wherever the window shows it.
///
/// The precedence is vtworkspace's (vtworkspace::tabNameOf(), vtworkspace::Tab::title()): a name, else the
/// focused pane, split or not -- what the status line and the control API say too. The window adds only what
/// names a pane that has no title yet.
/// @param inputs What could name the tab.
/// @return The name, else the pane, else the program, else DefaultTabTitle: never empty.
[[nodiscard]] constexpr std::string_view chromeTabTitle(TabTitleInputs const& inputs) noexcept
{
    for (auto const candidate:
         { vtworkspace::tabNameOf({ .name = inputs.name }, inputs.pane), inputs.program })
        if (!candidate.empty())
            return candidate;
    return DefaultTabTitle;
}

namespace detail
{
    /// @return Whether @p ch may stand right before a path a title shows: `user@host:~`, `vim (~/src)`.
    [[nodiscard]] constexpr bool opensPath(char ch) noexcept
    {
        return ch == ' ' || ch == '\t' || ch == ':' || ch == '(' || ch == '[' || ch == '"' || ch == '\'';
    }

    /// @return Whether @p ch may stand right after a path a title shows. Not `/`: `~` is not shown by
    /// `~/src`.
    [[nodiscard]] constexpr bool closesPath(char ch) noexcept
    {
        return ch == ' ' || ch == '\t' || ch == ')' || ch == ']' || ch == '"' || ch == '\'' || ch == ':';
    }
} // namespace detail

/// Whether a title already shows a folder, as a whole path: a shell's `user@host:~/src` shows `~/src`, so a
/// label that put the folder beside it would say it twice. `~/src` is not shown by a title naming
/// `~/src/app`.
/// @param title The title as shown.
/// @param folder The folder as shown (home-abbreviated).
/// @return Whether @p folder appears in @p title bounded by the start or end, a space, a colon or a bracket.
[[nodiscard]] constexpr bool titleShowsFolder(std::string_view title, std::string_view folder) noexcept
{
    if (folder.empty())
        return false;
    for (auto at = title.find(folder); at != std::string_view::npos; at = title.find(folder, at + 1))
    {
        auto const end = at + folder.size();
        auto const opened = at == 0 || detail::opensPath(title[at - 1]);
        auto const closed = end == title.size() || detail::closesPath(title[end]);
        if (opened && closed)
            return true;
    }
    return false;
}

/// The folder a label shows beside a title: none where the title already shows it.
/// @param title The title shown before it.
/// @param folder The folder as shown.
/// @return @p folder, or empty when titleShowsFolder().
[[nodiscard]] constexpr std::string_view folderBeside(std::string_view title,
                                                      std::string_view folder) noexcept
{
    return titleShowsFolder(title, folder) ? std::string_view {} : folder;
}

/// Which build the application is: a debug build says so in its window title.
enum class BuildFlavor : uint8_t
{
    Release = 0, ///< A release build.
    Debug,       ///< A debug build (`NDEBUG` unset).
};

/// The build this translation unit is compiled as.
inline constexpr BuildFlavor ThisBuild =
#if defined(NDEBUG)
    BuildFlavor::Release;
#else
    BuildFlavor::Debug;
#endif

/// The application's name as the OS window title carries it, per build.
/// @param flavor The build.
/// @return `Contour`, or `Contour (DEBUG)`.
[[nodiscard]] constexpr std::string_view applicationTitle(BuildFlavor flavor) noexcept
{
    switch (flavor)
    {
        case BuildFlavor::Release: return "Contour";
        case BuildFlavor::Debug: return "Contour (DEBUG)";
    }
    return "Contour";
}

/// What stands between a window's content and the application's name in its OS title.
inline constexpr std::string_view ApplicationTitleSeparator = " - ";

/// The OS window title: what the window shows, then the application's name.
/// @param shown What the window shows (remoteWindowTitle(): the host and the session's title); may be empty.
/// @param flavor The build.
/// @return `{shown} - Contour`, or the application's name alone when @p shown is empty.
[[nodiscard]] inline std::string osWindowTitle(std::string_view shown, BuildFlavor flavor)
{
    auto const application = applicationTitle(flavor);
    if (shown.empty())
        return std::string { application };
    auto title = std::string { shown };
    title += ApplicationTitleSeparator;
    title += application;
    return title;
}

} // namespace contour::window
