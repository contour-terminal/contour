// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// What a kit tab's icon square is painted in: its fill and the ink of the initial in it. Pure and Qt-free.
///
/// Three tones, one per kind of tab. A coloured tab's square is its colour and the active tab's the accent,
/// each shaded away from the tab where it would vanish into it (config::legibleShadeOn, the mark contract
/// config::markOn keeps for the pane's marks). Every other tab's square is quiet: the dimmed label ink laid
/// over the tab at a share of its own alpha, a light wash that recedes behind the label -- not a solid
/// block of the ink's opaque colour, which is what dropping the label's alpha (it is black or white at a
/// fraction) used to paint.

#include <contour/config/ChromeTokenGroups.hpp>

#include <vtbackend/core/Color.hpp>

#include <cstdint>

namespace contour::window
{

/// Whether a tab carries a colour of its own.
enum class TabColouring : uint8_t
{
    None = 0, ///< The tab has no colour.
    Own,      ///< The tab was given a colour.
};

/// Whether a tab is the window's active one.
enum class TabStanding : uint8_t
{
    Background = 0, ///< Another tab is active.
    Active,         ///< This tab is active.
};

/// What a tab's icon square is filled with.
enum class TabMarkTone : uint8_t
{
    Quiet = 0, ///< A wash of the dimmed label ink: an inactive tab without a colour.
    Accent,    ///< The accent: the active tab without a colour.
    Own,       ///< The tab's own colour.
};

/// @param colouring Whether the tab has a colour of its own.
/// @param standing  Whether the tab is the active one.
/// @return The tone its square is filled with: its colour wherever it has one, else the accent while it is
///         active, else quiet.
[[nodiscard]] constexpr TabMarkTone tabMarkToneOf(TabColouring colouring, TabStanding standing) noexcept
{
    if (colouring == TabColouring::Own)
        return TabMarkTone::Own;
    return standing == TabStanding::Active ? TabMarkTone::Accent : TabMarkTone::Quiet;
}

/// The share of the dimmed label ink's own alpha a quiet square is washed at: a third, so the square reads as
/// a placeholder behind the label rather than as the heaviest mark on the tab.
inline constexpr double QuietMarkShare = 1.0 / 3.0;

/// A tab icon square's paint.
struct TabMarkPaint
{
    vtbackend::RGBColor fill;    ///< The square, opaque: what it looks like over the tab.
    vtbackend::RGBColor initial; ///< The ink of the program's initial set in it.

    bool operator==(TabMarkPaint const&) const = default;
};

/// @param top    A colour drawn at its alpha.
/// @param ground The opaque colour under it.
/// @return What the eye sees: @p top laid over @p ground.
[[nodiscard]] constexpr vtbackend::RGBColor colorOver(vtbackend::RGBAColor top,
                                                      vtbackend::RGBColor ground) noexcept
{
    return vtbackend::mixColor(ground, top.rgb(), static_cast<float>(top.alpha()) / 255.0F);
}

/// Paints a tab's icon square.
/// @param tone   The square's tone (tabMarkToneOf()).
/// @param mark   The colour the tone names: the tab's colour, the accent, or the dimmed label ink, with its
///               alpha.
/// @param ground The opaque colour of the tab under the square.
/// @return For @c Quiet, @p mark at QuietMarkShare of its alpha over @p ground, and @p mark's own hue, shaded
///         to 4.5:1 on that wash, for the initial; for the others, @p mark over @p ground shaded to the mark
///         contrast (config::MinimumMarkContrast) and the black or white that reads on it.
[[nodiscard]] inline TabMarkPaint tabMarkPaint(TabMarkTone tone,
                                               vtbackend::RGBAColor mark,
                                               vtbackend::RGBColor ground) noexcept
{
    switch (tone)
    {
        case TabMarkTone::Quiet: {
            auto const alpha = static_cast<double>(mark.alpha()) * QuietMarkShare;
            auto const fill =
                colorOver(vtbackend::RGBAColor(mark.rgb(), static_cast<uint8_t>(alpha)), ground);
            return { .fill = fill,
                     .initial = config::legibleShadeOn(mark.rgb(), fill, config::MinimumTextContrast) };
        }
        case TabMarkTone::Accent:
        case TabMarkTone::Own: break;
    }
    auto const fill = config::legibleShadeOn(colorOver(mark, ground), ground, config::MinimumMarkContrast);
    return { .fill = fill, .initial = config::monoInkOn(fill) };
}

} // namespace contour::window
