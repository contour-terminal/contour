// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The Settings window's per-platform help: what a row's help adds on the platform it runs on. A row's own
/// help says what the setting does everywhere; where a platform behaves differently, or names its own
/// launchers, a note here says so on that platform only. Qt-free.

#include <contour/config/WindowControlStyle.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace contour::window
{

/// The platform a help note is written for.
enum class HelpPlatform : uint8_t
{
    Linux = 0, ///< X11 and Wayland desktops, and anything else that is neither of the two below.
    MacOS,     ///< macOS.
    Windows,   ///< Windows.
};

/// The help platform of @p host.
/// @param host The platform the Settings window runs on.
/// @return The platform whose notes it shows.
[[nodiscard]] constexpr HelpPlatform helpPlatformFor(config::HostPlatform host) noexcept
{
    switch (host)
    {
        case config::HostPlatform::MacOS: return HelpPlatform::MacOS;
        case config::HostPlatform::Windows: return HelpPlatform::Windows;
        case config::HostPlatform::KdePlasma:
        case config::HostPlatform::Other: break;
    }
    return HelpPlatform::Linux;
}

/// One platform's addition to a row's help.
struct PlatformHelpNote
{
    std::string_view key {};                     ///< The row's key: `snap_to_rows`.
    HelpPlatform platform = HelpPlatform::Linux; ///< The platform it is shown on.
    std::string_view text {};                    ///< What it adds, a sentence or two.
};

/// Every platform note. A row with no note for a platform shows its own help alone there.
inline constexpr auto PlatformHelpNotes = std::array {
    PlatformHelpNote {
        .key = "snap_to_rows", .platform = HelpPlatform::Linux, .text = "On Wayland, at startup only." },
    PlatformHelpNote { .key = "connect_picker_on_start",
                       .platform = HelpPlatform::MacOS,
                       .text = "For Dock, Spotlight and Launchpad starts, which carry no arguments." },
    PlatformHelpNote { .key = "connect_picker_on_start",
                       .platform = HelpPlatform::Windows,
                       .text = "For Start menu and taskbar starts, which carry no arguments." },
    PlatformHelpNote { .key = "connect_picker_on_start",
                       .platform = HelpPlatform::Linux,
                       .text = "For starts from the application launcher, which carry no arguments." },
    PlatformHelpNote {
        .key = "remember_window_position", .platform = HelpPlatform::MacOS, .text = "Off by default." },
    PlatformHelpNote {
        .key = "remember_window_position", .platform = HelpPlatform::Windows, .text = "On by default." },
    PlatformHelpNote { .key = "remember_window_position",
                       .platform = HelpPlatform::Linux,
                       .text = "Off by default. On Wayland the compositor places windows." },
    PlatformHelpNote { .key = "tab_style.material",
                       .platform = HelpPlatform::MacOS,
                       .text = "Drawn as a blur, as Liquid Glass on macOS 26." },
    PlatformHelpNote { .key = "tab_style.material",
                       .platform = HelpPlatform::Windows,
                       .text = "Drawn as Mica and Acrylic." },
    PlatformHelpNote { .key = "tab_style.material",
                       .platform = HelpPlatform::Linux,
                       .text = "Blurred by KWin on KDE Plasma." },
    PlatformHelpNote { .key = "renderer.gpu",
                       .platform = HelpPlatform::MacOS,
                       .text = "Has no effect on this Mac: macOS picks the GPU." },
    PlatformHelpNote { .key = "renderer.gpu",
                       .platform = HelpPlatform::Windows,
                       .text = "The OpenGL renderer does not honour it." },
    PlatformHelpNote { .key = "secure_input",
                       .platform = HelpPlatform::MacOS,
                       .text = "Secure Keyboard Entry is on while such a pane has focus." },
};

/// A row's help as @p platform shows it: its own help, then the platform's note, if it has one.
/// @param key      The row's key.
/// @param help     The row's own help.
/// @param platform The platform the Settings window runs on.
/// @return The help to show.
[[nodiscard]] inline std::string helpOnPlatform(std::string_view key,
                                                std::string_view help,
                                                HelpPlatform platform)
{
    auto text = std::string { help };
    auto const note = std::ranges::find_if(PlatformHelpNotes, [&](PlatformHelpNote const& row) {
        return row.key == key && row.platform == platform;
    });
    if (note == PlatformHelpNotes.end())
        return text;
    if (!text.empty())
        text += ' ';
    text += note->text;
    return text;
}

} // namespace contour::window
