// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace contour::window
{

/// Where a window's toast goes: always in the content, below the title band, never over it. The band holds
/// the window's title, tabs and controls; a toast laid over them hid what it sat on and was drawn on a
/// surface that was not its own.
enum class ToastHost : uint8_t
{
    ContentTop = 0, ///< At the top centre of the terminal content.
    ContentBottom,  ///< At the bottom centre: the cursor is in the rows the top one would cover.
};

/// The name QML reads a toast host by.
/// @param host The host.
/// @return "contentTop" or "contentBottom".
[[nodiscard]] constexpr std::string_view toastHostName(ToastHost host) noexcept
{
    switch (host)
    {
        case ToastHost::ContentTop: return "contentTop";
        case ToastHost::ContentBottom: return "contentBottom";
    }
    return "contentTop";
}

/// Whether the active pane's session has ended: its footer (Restart, Close) then sits at the content's
/// bottom.
enum class PaneFooter : uint8_t
{
    Hidden = 0, ///< The session runs; no footer.
    Shown,      ///< The session ended; its footer is at the bottom.
};

/// The rows at the top of the content a toast there would cover.
inline constexpr int ToastCoveredRows = 2;

/// What decides where the toast goes, as the toast shows.
struct ToastPlacementInputs
{
    int cursorRow = 0;                      ///< The active pane's cursor row, from the top of its page.
    PaneFooter footer = PaneFooter::Hidden; ///< Whether an ended session's footer is at the bottom.
    int coveredRows = ToastCoveredRows;     ///< The rows a toast at the content's top would cover.
};

/// Where the toast goes: at the top centre of the content -- or at its bottom centre when the active pane's
/// cursor is in the rows a toast at the top would cover, so it is never over the prompt row -- unless the
/// session has ended, whose footer at the bottom it must not cover (an ended session has no prompt).
/// @param in What decides it.
/// @return Where the toast goes.
[[nodiscard]] constexpr ToastHost placeToast(ToastPlacementInputs const& in) noexcept
{
    if (in.footer == PaneFooter::Shown)
        return ToastHost::ContentTop;
    return in.cursorRow < in.coveredRows ? ToastHost::ContentBottom : ToastHost::ContentTop;
}

/// Where the toast goes, by name: what the window controller's toastHost() answers, and its test double's.
/// @param cursorRow The active pane's cursor row.
/// @param footer Whether the active pane's session ended.
/// @return The host, by name (toastHostName()).
[[nodiscard]] constexpr std::string_view placeToastNamed(int cursorRow, PaneFooter footer) noexcept
{
    return toastHostName(placeToast(ToastPlacementInputs {
        .cursorRow = cursorRow,
        .footer = footer,
        .coveredRows = ToastCoveredRows,
    }));
}

} // namespace contour::window
