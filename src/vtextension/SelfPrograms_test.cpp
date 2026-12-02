// SPDX-License-Identifier: Apache-2.0
#include <core/Utf8Path.hpp>
#include <core/Utils.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>
#include <vector>

#include <vtextension/SelfPrograms.hpp>

using vtextension::ProgramPath;
using vtextension::SelfProgram;

TEST_CASE("SelfPrograms: every self program name runs the daemon's own executable", "[vtextension][programs]")
{
    auto const executable = std::filesystem::path { "/opt/contour/bin/contour" };
    auto const programs = vtextension::selfProgramsOf(executable);
    REQUIRE(programs.size() == vtextension::SelfProgramNames.size());
    for (auto const& [index, program]: core::views::enumerate(programs))
    {
        CHECK(program.name == vtextension::SelfProgramNames.at(index));
        CHECK(program.path == core::pathToUtf8(executable));
    }
}

TEST_CASE("SelfPrograms: the user's programs come first, then the self programs, each in order",
          "[vtextension][programs]")
{
    auto const configured =
        std::vector<ProgramPath> { { .name = "claude", .path = "/home/u/.local/bin/claude" },
                                   { .name = "contour", .path = "/home/u/bin/contour" } };
    auto const self = std::vector<SelfProgram> { { .name = "contour", .path = "/opt/contour/bin/contour" } };
    CHECK(vtextension::programTableOf(configured, self)
          == std::vector<ProgramPath> { { .name = "claude", .path = "/home/u/.local/bin/claude" },
                                        { .name = "contour", .path = "/home/u/bin/contour" },
                                        { .name = "contour", .path = "/opt/contour/bin/contour" } });
    CHECK(vtextension::programTableOf({}, self)
          == std::vector<ProgramPath> { { .name = "contour", .path = "/opt/contour/bin/contour" } });
    CHECK(vtextension::programTableOf(configured, {}) == configured);
    CHECK(vtextension::programTableOf({}, {}).empty());
}

TEST_CASE("SelfPrograms: the program is replaced by the first entry naming it", "[vtextension][programs]")
{
    auto const table = std::vector<ProgramPath> { { .name = "contour", .path = "/home/u/bin/contour" },
                                                  { .name = "contour", .path = "/opt/contour/bin/contour" },
                                                  { .name = "gh", .path = "/usr/local/bin/gh" } };

    // The user's entry wins over the self program's, which follows it in the table.
    auto argv = std::vector<std::string> { "contour", "agent", "stats", "contour" };
    vtextension::resolveProgram(argv, table);
    CHECK(argv == std::vector<std::string> { "/home/u/bin/contour", "agent", "stats", "contour" });

    // Only the program is replaced: an argument that names a program is left as it is.
    argv = { "gh", "pr", "list" };
    vtextension::resolveProgram(argv, table);
    CHECK(argv == std::vector<std::string> { "/usr/local/bin/gh", "pr", "list" });
}

TEST_CASE("SelfPrograms: a program no entry names is left to the PATH search", "[vtextension][programs]")
{
    auto const table = std::vector<ProgramPath> { { .name = "contour", .path = "/opt/contour/bin/contour" } };

    auto argv = std::vector<std::string> { "git", "status" };
    vtextension::resolveProgram(argv, table);
    CHECK(argv == std::vector<std::string> { "git", "status" });

    // Names are compared exactly: neither a case difference nor a path is a match.
    for (auto const* program: { "Contour", "./contour", "/usr/bin/contour", "contour.exe" })
    {
        CAPTURE(program);
        argv = { program };
        vtextension::resolveProgram(argv, table);
        CHECK(argv == std::vector<std::string> { program });
    }

    // An empty argv, or an empty table, changes nothing.
    auto empty = std::vector<std::string> {};
    vtextension::resolveProgram(empty, table);
    CHECK(empty.empty());
    argv = { "contour" };
    vtextension::resolveProgram(argv, {});
    CHECK(argv == std::vector<std::string> { "contour" });
}
