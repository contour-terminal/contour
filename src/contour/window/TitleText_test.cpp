// SPDX-License-Identifier: Apache-2.0
#include <contour/window/TitleText.hpp>

#include <catch2/catch_test_macros.hpp>

using contour::window::BuildFlavor;
using contour::window::chromeTabTitle;
using contour::window::DefaultTabTitle;
using contour::window::folderBeside;
using contour::window::osWindowTitle;
using contour::window::titleShowsFolder;

TEST_CASE("chromeTabTitle: a name, else the focused pane, else its program", "[contour][window][title]")
{
    // A tab the user renamed is called that, whatever runs in it.
    STATIC_CHECK(chromeTabTitle({ .name = "build", .pane = "vim", .program = "zsh" }) == "build");
    // Split or not, an unnamed tab is called after its focused pane: never "Multiple panes".
    STATIC_CHECK(chromeTabTitle({ .pane = "yaraslau@Green:~", .program = "zsh" }) == "yaraslau@Green:~");
    // A brand-new pane has no title yet: its program names it, in the strip, the breadcrumb and the sidebar.
    STATIC_CHECK(chromeTabTitle({ .program = "zsh" }) == "zsh");
    // Nothing known at all: one placeholder, never an empty tab.
    STATIC_CHECK(chromeTabTitle({}) == DefaultTabTitle);
}

TEST_CASE("titleShowsFolder: a shell's title already says where it is", "[contour][window][title]")
{
    STATIC_CHECK(titleShowsFolder("yaraslau@Green:~", "~"));
    STATIC_CHECK(titleShowsFolder("me@host:~/src/app", "~/src/app"));
    STATIC_CHECK(titleShowsFolder("vim (~/src)", "~/src"));
    STATIC_CHECK(titleShowsFolder("~/src", "~/src"));
    // A deeper folder is not the folder: `~` is not shown by `~/src`.
    STATIC_CHECK_FALSE(titleShowsFolder("me@host:~/src", "~"));
    // Nor a word that merely contains it.
    STATIC_CHECK_FALSE(titleShowsFolder("srcmap", "src"));
    STATIC_CHECK_FALSE(titleShowsFolder("vim", "~"));
    STATIC_CHECK_FALSE(titleShowsFolder("anything", ""));
}

TEST_CASE("folderBeside: a label never says its folder twice", "[contour][window][title]")
{
    STATIC_CHECK(folderBeside("yaraslau@Green:~", "~").empty());
    STATIC_CHECK(folderBeside("vim", "~/src") == "~/src");
}

TEST_CASE("osWindowTitle: only the OS window title names the application", "[contour][window][title]")
{
    CHECK(osWindowTitle("yaraslau@Green:~", BuildFlavor::Release) == "yaraslau@Green:~ - Contour");
    CHECK(osWindowTitle("zsh", BuildFlavor::Debug) == "zsh - Contour (DEBUG)");
    // Before the first session has a title, the window is the application's.
    CHECK(osWindowTitle("", BuildFlavor::Release) == "Contour");
}
