// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The faces of the Settings sidebar's icons: for each SettingsIcon, the freedesktop icon, its bundled copy
/// and the glyph a cell shows, and which of them a chrome row draws (config::SettingsIconFace). Qt-free.

#include <contour/config/ChromeTokenGroups.hpp>
#include <contour/window/SettingsSections.hpp>

#include <array>
#include <cstddef>
#include <string_view>

namespace contour::window
{

/// One sidebar icon in each of its forms.
struct SettingsIconFaceRow
{
    config::SymbolicIconRef icon {}; ///< The theme's icon by name, and the bundled copy.
    std::string_view glyph {};       ///< What a cell shows, on the Terminal row.
};

/// How many sidebar icons there are.
inline constexpr std::size_t SettingsIconCount = static_cast<std::size_t>(SettingsIcon::More) + 1;

/// Every sidebar icon, indexed by @c SettingsIcon: SF Symbols' gearshape, paintbrush, keyboard, terminal,
/// person.2, doc, globe and a window's tabs, and the list footer's plus, minus and ellipsis, drawn on the
/// freedesktop grid, under the theme names a Linux desktop draws the same things with.
inline constexpr std::array<SettingsIconFaceRow, SettingsIconCount> SettingsIconFaces {
    SettingsIconFaceRow { .icon = { .name = "preferences-system-symbolic",
                                    .bundled = "qrc:/contour/icons/settings-general-symbolic.svg" },
                          .glyph = "⚙" },
    SettingsIconFaceRow { .icon = { .name = "preferences-desktop-appearance-symbolic",
                                    .bundled = "qrc:/contour/icons/settings-appearance-symbolic.svg" },
                          .glyph = "✎" },
    SettingsIconFaceRow { .icon = { .name = "input-keyboard-symbolic",
                                    .bundled = "qrc:/contour/icons/settings-keyboard-symbolic.svg" },
                          .glyph = "⌃" },
    SettingsIconFaceRow { .icon = { .name = "utilities-terminal-symbolic",
                                    .bundled = "qrc:/contour/icons/settings-shell-symbolic.svg" },
                          .glyph = "❯" },
    SettingsIconFaceRow { .icon = { .name = "system-users-symbolic",
                                    .bundled = "qrc:/contour/icons/settings-profiles-symbolic.svg" },
                          .glyph = "@" },
    SettingsIconFaceRow { .icon = { .name = "text-x-generic-symbolic",
                                    .bundled = "qrc:/contour/icons/settings-document-symbolic.svg" },
                          .glyph = "≡" },
    SettingsIconFaceRow { .icon = { .name = "network-server-symbolic",
                                    .bundled = "qrc:/contour/icons/settings-hosts-symbolic.svg" },
                          .glyph = "⇄" },
    SettingsIconFaceRow {
        .icon = { .name = "view-paged-symbolic", .bundled = "qrc:/contour/icons/settings-tabs-symbolic.svg" },
        .glyph = "▭" },
    SettingsIconFaceRow {
        .icon = { .name = "list-add-symbolic", .bundled = "qrc:/contour/icons/settings-add-symbolic.svg" },
        .glyph = "+" },
    SettingsIconFaceRow { .icon = { .name = "list-remove-symbolic",
                                    .bundled = "qrc:/contour/icons/settings-remove-symbolic.svg" },
                          .glyph = "−" },
    SettingsIconFaceRow {
        .icon = { .name = "view-more-symbolic", .bundled = "qrc:/contour/icons/settings-more-symbolic.svg" },
        .glyph = "…" },
};

/// What a sidebar row draws for its icon.
struct SettingsIconDrawn
{
    std::string_view name {};    ///< The theme's icon name; empty where the row does not ask the theme.
    std::string_view bundled {}; ///< The bundled icon's URL; empty where the row draws the glyph.
    std::string_view glyph {};   ///< The glyph; empty where the row draws an icon.
};

/// What @p icon draws under @p face.
/// @param face How the chrome row draws the sidebar's icons.
/// @param icon The icon.
/// @return Its glyph alone under @c SettingsIconFace::Glyph; its bundled copy under BundledIcon; the theme
/// name
///         and the bundled copy under ThemedIcon.
[[nodiscard]] constexpr SettingsIconDrawn settingsIconDrawn(config::SettingsIconFace face,
                                                            SettingsIcon icon) noexcept
{
    auto const& row = SettingsIconFaces[static_cast<std::size_t>(icon)];
    switch (face)
    {
        case config::SettingsIconFace::Glyph: return { .glyph = row.glyph };
        case config::SettingsIconFace::BundledIcon: return { .bundled = row.icon.bundled };
        case config::SettingsIconFace::ThemedIcon:
            return { .name = row.icon.name, .bundled = row.icon.bundled };
    }
    return {};
}

} // namespace contour::window
