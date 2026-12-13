// SPDX-License-Identifier: Apache-2.0
#include <contour/window/SettingsPlatformNotes.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <string>
#include <string_view>

using contour::config::HostPlatform;
using contour::window::helpOnPlatform;
using contour::window::HelpPlatform;
using contour::window::helpPlatformFor;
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
    PlatformWords { .platform = HelpPlatform::MacOS, .words = { "Dock", "Spotlight", "macOS" } },
    PlatformWords { .platform = HelpPlatform::Windows, .words = { "Windows", "Mica", "Start menu" } },
    PlatformWords { .platform = HelpPlatform::Linux, .words = { "Wayland", "X11", "KDE" } },
};
} // namespace

TEST_CASE("Settings help: each host reads its own platform's notes", "[settings]")
{
    CHECK(helpPlatformFor(HostPlatform::MacOS) == HelpPlatform::MacOS);
    CHECK(helpPlatformFor(HostPlatform::Windows) == HelpPlatform::Windows);
    CHECK(helpPlatformFor(HostPlatform::KdePlasma) == HelpPlatform::Linux);
    CHECK(helpPlatformFor(HostPlatform::Other) == HelpPlatform::Linux);
}

TEST_CASE("Settings help: a platform note follows the row's own help, on its platform only", "[settings]")
{
    auto constexpr Base = std::string_view { "A plain launch first shows the Connect picker." };
    auto const mac = helpOnPlatform("connect_picker_on_start", Base, HelpPlatform::MacOS);
    auto const windows = helpOnPlatform("connect_picker_on_start", Base, HelpPlatform::Windows);
    CHECK(mac.starts_with(std::string { Base } + " "));
    CHECK(mac.contains("Spotlight"));
    CHECK(!windows.contains("Spotlight"));
    CHECK(!windows.contains("Dock"));
    CHECK(windows.contains("Start menu"));
    // A row without a note on a platform keeps its help as it is.
    CHECK(helpOnPlatform("secure_input", "Shows a lock.", HelpPlatform::Windows) == "Shows a lock.");
    CHECK(helpOnPlatform("no_such_row", "Help.", HelpPlatform::Linux) == "Help.");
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
