// SPDX-License-Identifier: Apache-2.0
#include <contour/window/SettingsPlatformNotes.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <string>
#include <string_view>

using contour::window::helpOnPlatform;
using contour::window::HelpPlatform;
using contour::window::PlatformHelpNotes;

namespace
{
/// The words that name one platform's own things, which no other platform's help may carry.
struct PlatformWords
{
    HelpPlatform platform = HelpPlatform::Xkb;
    std::array<std::string_view, 3> words;
};

constexpr auto OwnWords = std::array {
    PlatformWords { .platform = HelpPlatform::Mac, .words = { "Dock", "Spotlight", "macOS" } },
    PlatformWords { .platform = HelpPlatform::Win32, .words = { "Windows", "Mica", "Start menu" } },
    PlatformWords { .platform = HelpPlatform::Xkb, .words = { "Wayland", "X11", "KDE" } },
};
} // namespace

TEST_CASE("Settings help: a platform note follows the row's own help, on its platform only", "[settings]")
{
    auto constexpr Base = std::string_view { "A plain launch first shows the Connect picker." };
    auto const mac = helpOnPlatform("connect_picker_on_start", Base, HelpPlatform::Mac);
    auto const windows = helpOnPlatform("connect_picker_on_start", Base, HelpPlatform::Win32);
    CHECK(mac.starts_with(std::string { Base } + " "));
    CHECK(mac.contains("Spotlight"));
    CHECK(!windows.contains("Spotlight"));
    CHECK(!windows.contains("Dock"));
    CHECK(windows.contains("Start menu"));
    // A row without a note on a platform keeps its help as it is.
    CHECK(helpOnPlatform("secure_input", "Shows a lock.", HelpPlatform::Win32) == "Shows a lock.");
    CHECK(helpOnPlatform("no_such_row", "Help.", HelpPlatform::Xkb) == "Help.");
}

TEST_CASE("Settings help: no note names another platform's things", "[settings]")
{
    for (auto const& note: PlatformHelpNotes)
        for (auto const& own: OwnWords)
            if (own.platform != note.platform)
                for (auto const word: own.words)
                {
                    INFO(note.key << ": " << note.text);
                    CHECK(!note.text.contains(word));
                }
}
