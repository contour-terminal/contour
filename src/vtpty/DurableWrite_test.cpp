// SPDX-License-Identifier: Apache-2.0
#include <vtpty/DurableWrite.hpp>

#include <core/platform/NativeFileSystem.hpp>
#include <core/testing/ScopedTempDir.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace
{
[[nodiscard]] std::string contentOf(std::filesystem::path const& file)
{
    auto in = std::ifstream { file, std::ios::binary };
    return std::string { std::istreambuf_iterator<char> { in }, std::istreambuf_iterator<char> {} };
}
} // namespace

TEST_CASE("writeFileDurably makes the directory and replaces the file, leaving no temporary",
          "[vtpty][durablewrite]")
{
    auto const scratch = core::testing::ScopedTempDir { "vtpty-durable" };
    auto const& fileSystem = core::platform::NativeFileSystem::instance();
    auto const file = scratch.path() / "made" / "state.txt";

    REQUIRE(vtpty::writeFileDurably(fileSystem, file, "first").has_value());
    CHECK(contentOf(file) == "first");
    REQUIRE(vtpty::writeFileDurably(fileSystem, file, "second").has_value());
    CHECK(contentOf(file) == "second");
    CHECK_FALSE(std::filesystem::exists(file.parent_path() / ".state.txt.tmp"));
}

TEST_CASE("writeFileDurably drops the temporary a crash left behind", "[vtpty][durablewrite]")
{
    auto const scratch = core::testing::ScopedTempDir { "vtpty-durable" };
    auto const& fileSystem = core::platform::NativeFileSystem::instance();
    auto const file = scratch.path() / "state.txt";
    std::ofstream { scratch.path() / ".state.txt.tmp" } << "half";

    REQUIRE(vtpty::writeFileDurably(fileSystem, file, "whole").has_value());
    CHECK(contentOf(file) == "whole");
    CHECK_FALSE(std::filesystem::exists(scratch.path() / ".state.txt.tmp"));
}

TEST_CASE("writeFileDurably goes through the temporary it is given", "[vtpty][durablewrite]")
{
    auto const scratch = core::testing::ScopedTempDir { "vtpty-durable" };
    auto const& fileSystem = core::platform::NativeFileSystem::instance();
    auto const file = scratch.path() / "registry";
    auto const temporary = scratch.path() / "registry.tmp";

    REQUIRE(vtpty::writeFileDurably(fileSystem, file, temporary, "kept").has_value());
    CHECK(contentOf(file) == "kept");
    CHECK_FALSE(std::filesystem::exists(temporary));
    CHECK_FALSE(std::filesystem::exists(scratch.path() / ".registry.tmp"));
}
