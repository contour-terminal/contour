// SPDX-License-Identifier: Apache-2.0
#include <contour/config/ChromeTokenRows.hpp>
#include <contour/window/SettingsIcons.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <ranges>

using contour::config::ChromeStyle;
using contour::config::ChromeTokenRows;
using contour::config::SettingsIconFace;
using contour::window::SettingsIcon;
using contour::window::SettingsIconCount;
using contour::window::settingsIconDrawn;
using contour::window::SettingsIconFaces;

namespace
{
[[nodiscard]] SettingsIconFace faceOf(ChromeStyle row)
{
    return ChromeTokenRows.at(static_cast<std::size_t>(row)).layout.settingsIcons;
}
} // namespace

TEST_CASE("Settings icons: every icon has a theme name, a bundled copy and a glyph", "[settings]")
{
    for (auto const& row: SettingsIconFaces)
    {
        INFO(row.icon.name);
        CHECK(row.icon.name.ends_with("-symbolic"));
        CHECK(row.icon.bundled.starts_with("qrc:/contour/icons/settings-"));
        CHECK(!row.glyph.empty());
    }
}

TEST_CASE("Settings icons: one face means one thing", "[settings]")
{
    // No two icons share a face in any of their forms: a gear is General's alone (ui-ux.md §1.3).
    for (auto const i: std::views::iota(std::size_t { 0 }, SettingsIconCount))
        for (auto const j: std::views::iota(i + 1, SettingsIconCount))
        {
            INFO(i << " and " << j);
            CHECK(SettingsIconFaces[i].icon.name != SettingsIconFaces[j].icon.name);
            CHECK(SettingsIconFaces[i].icon.bundled != SettingsIconFaces[j].icon.bundled);
            CHECK(SettingsIconFaces[i].glyph != SettingsIconFaces[j].glyph);
        }
}

TEST_CASE("Settings icons: each row draws its own kind of face", "[settings]")
{
    // macOS and Fluent draw the bundled shapes; the Linux header bar asks the theme first; the Terminal row
    // draws cells.
    CHECK(faceOf(ChromeStyle::MacOS) == SettingsIconFace::BundledIcon);
    CHECK(faceOf(ChromeStyle::Fluent) == SettingsIconFace::BundledIcon);
    CHECK(faceOf(ChromeStyle::ContourLinux) == SettingsIconFace::ThemedIcon);
    CHECK(faceOf(ChromeStyle::Terminal) == SettingsIconFace::Glyph);

    auto const mac = settingsIconDrawn(SettingsIconFace::BundledIcon, SettingsIcon::Keyboard);
    CHECK(mac.bundled == "qrc:/contour/icons/settings-keyboard-symbolic.svg");
    CHECK(mac.name.empty());
    CHECK(mac.glyph.empty());
    auto const themed = settingsIconDrawn(SettingsIconFace::ThemedIcon, SettingsIcon::Keyboard);
    CHECK(themed.name == "input-keyboard-symbolic");
    CHECK(!themed.bundled.empty());
    auto const cells = settingsIconDrawn(SettingsIconFace::Glyph, SettingsIcon::Person);
    CHECK(cells.bundled.empty());
    CHECK(cells.glyph == "@");
}
