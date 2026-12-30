// SPDX-License-Identifier: Apache-2.0
//
// When a changed configuration counts as saved: the ways editors write a file, as looks at it find them.

#include <contour/config/ConfigSaveSettler.hpp>

#include <core/platform/testing/InMemoryFileSystem.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <ranges>
#include <string>
#include <utility>

using contour::config::ConfigFileContents;
using contour::config::ConfigSaveSettler;
using contour::config::ConfigSaveStep;
using contour::config::readConfigFiles;
using core::platform::testing::InMemoryFileSystem;

namespace
{

/// @return Where contour.yml is in these tests.
[[nodiscard]] std::filesystem::path configFile()
{
    return std::filesystem::path { "/config" } / "contour.yml";
}

/// @param text What contour.yml holds.
/// @return The files of a configuration that has no side files.
[[nodiscard]] std::optional<ConfigFileContents> holding(std::string text)
{
    auto contents = ConfigFileContents {};
    contents.emplace(configFile(), std::move(text));
    return contents;
}

/// @return A settler for a configuration loaded from "old".
[[nodiscard]] ConfigSaveSettler settlerOfOld()
{
    return ConfigSaveSettler { configFile(), holding("old") };
}

/// Looks until @p settler asks for something other than another look, at most as often as it has patience.
/// @param seen What every look finds.
/// @return What it asked for.
[[nodiscard]] ConfigSaveStep settle(ConfigSaveSettler& settler, std::optional<ConfigFileContents> const& seen)
{
    for ([[maybe_unused]] auto const look: std::views::iota(0, ConfigSaveSettler::PatientLooks + 1))
        if (auto const step = settler.look(seen); step != ConfigSaveStep::LookAgain)
            return step;
    return ConfigSaveStep::LookAgain;
}

} // namespace

TEST_CASE("ConfigSaveSettler: a file is loaded once two looks find the same", "[config][live]")
{
    auto settler = settlerOfOld();
    CHECK(settler.look(holding("old")) == ConfigSaveStep::Rest);

    CHECK(settler.look(holding("ne")) == ConfigSaveStep::LookAgain);
    CHECK(settler.look(holding("new")) == ConfigSaveStep::LookAgain); // written on: starts over
    CHECK(settler.look(holding("new")) == ConfigSaveStep::TryLoad);

    settler.noteLoaded(holding("new"));
    CHECK(settler.look(holding("new")) == ConfigSaveStep::Rest);
}

TEST_CASE("ConfigSaveSettler: a file that does not load is told of only once it stays so", "[config][live]")
{
    auto settler = settlerOfOld();
    REQUIRE(settle(settler, holding("half")) == ConfigSaveStep::TryLoad);

    SECTION("the rest of the save arrives in time")
    {
        CHECK(settler.look(holding("half")) == ConfigSaveStep::LookAgain);
        CHECK(settle(settler, holding("whole")) == ConfigSaveStep::TryLoad);
    }
    SECTION("it does not")
    {
        CHECK(settle(settler, holding("half")) == ConfigSaveStep::Load);
        settler.noteLoaded(holding("half"));
        CHECK(settler.look(holding("half")) == ConfigSaveStep::Rest); // told once
        CHECK(settle(settler, holding("old")) == ConfigSaveStep::TryLoad);
    }
    SECTION("the old text is back")
    {
        CHECK(settler.look(holding("old")) == ConfigSaveStep::Rest);
    }
}

TEST_CASE("ConfigSaveSettler: a missing contour.yml is never loaded", "[config][live]")
{
    auto settler = settlerOfOld();

    SECTION("it is back in time")
    {
        CHECK(settler.look(std::nullopt) == ConfigSaveStep::LookAgain);
        CHECK(settler.look(std::nullopt) == ConfigSaveStep::LookAgain);
        CHECK(settle(settler, holding("new")) == ConfigSaveStep::TryLoad);
    }
    SECTION("it is back late")
    {
        CHECK(settle(settler, std::nullopt) == ConfigSaveStep::Rest);
        CHECK(settle(settler, holding("new")) == ConfigSaveStep::TryLoad);
    }
}

TEST_CASE("ConfigSaveSettler: an empty contour.yml is loaded only once it stays empty", "[config][live]")
{
    auto settler = settlerOfOld();
    CHECK(settler.look(holding("\n")) == ConfigSaveStep::LookAgain);
    CHECK(settler.look(holding("\n")) == ConfigSaveStep::LookAgain);
    CHECK(settle(settler, holding("\n")) == ConfigSaveStep::Load);
}

TEST_CASE("readConfigFiles: contour.yml and the side files Settings owns, and no other", "[config][live]")
{
    auto files = InMemoryFileSystem {};
    auto const directory = configFile().parent_path();
    CHECK_FALSE(readConfigFiles(files, configFile()).has_value());

    files.addFile(configFile(), "main");
    files.addFile(directory / "settings.yml", "settings");
    files.addFile(directory / "profiles" / "work.yml", "work");
    files.addFile(directory / "colorschemes" / "mine.yml", "mine");
    files.addFile(directory / "hosts" / "box.yml", "box");
    files.addFile(directory / "layouts.yml", "layouts");
    files.addFile(directory / "profiles" / "work.yml.tmp", "half");

    auto const contents = readConfigFiles(files, configFile());
    REQUIRE(contents.has_value());
    CHECK(contents->size() == 5);
    CHECK(contents->at(configFile()) == "main");
    CHECK(contents->at(directory / "settings.yml") == "settings");
    CHECK(contents->at(directory / "profiles" / "work.yml") == "work");
    CHECK(contents->at(directory / "colorschemes" / "mine.yml") == "mine");
    CHECK(contents->at(directory / "hosts" / "box.yml") == "box");
}

TEST_CASE("configPathsToWatch: the files that exist and the directories they are in", "[config][live]")
{
    auto files = InMemoryFileSystem {};
    auto const directory = configFile().parent_path();
    files.addFile(configFile(), "main");
    files.addFile(directory / "profiles" / "work.yml", "work");

    auto const paths = contour::config::configPathsToWatch(files, configFile());
    CHECK(paths.size() == 4);
    CHECK(std::ranges::contains(paths, directory));
    CHECK(std::ranges::contains(paths, configFile()));
    CHECK(std::ranges::contains(paths, directory / "profiles"));
    CHECK(std::ranges::contains(paths, directory / "profiles" / "work.yml"));
}
