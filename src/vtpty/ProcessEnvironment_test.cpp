// SPDX-License-Identifier: Apache-2.0
#include <vtpty/ProcessEnvironment.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace
{

/// @return Whether @p entries holds a variable named @p name, the name compared as the platform compares it.
[[nodiscard]] bool hasVariable(std::vector<std::string> const& entries, std::string_view name)
{
    return std::ranges::any_of(entries, [name](std::string const& entry) {
        auto const equals = entry.find('=');
        if (equals != name.size())
            return false;
#ifdef _WIN32
        return std::ranges::equal(std::string_view { entry }.substr(0, equals), name, [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
        });
#else
        return std::string_view { entry }.substr(0, equals) == name;
#endif
    });
}

} // namespace

TEST_CASE("processEnvironmentEntries holds this process's PATH, as NAME=value", "[vtpty][environment]")
{
    auto const entries = vtpty::processEnvironmentEntries();
    REQUIRE_FALSE(entries.empty());
    CHECK(hasVariable(entries, "PATH"));
    CHECK(std::ranges::all_of(entries, [](std::string const& entry) { return entry.find('=') != 0; }));
#ifdef _WIN32
    // Runtimes such as Bun and Node refuse network requests without it; git needs it too.
    CHECK(hasVariable(entries, "SystemRoot"));
#endif
}

TEST_CASE("processEnvironmentEntries keeps the hidden entries only when asked to", "[vtpty][environment]")
{
    // What tells the two apart is the entries whose names begin with `=`, which only Windows has.
    auto const dropped = vtpty::processEnvironmentEntries(vtpty::HiddenEntries::Dropped);
    auto kept = vtpty::processEnvironmentEntries(vtpty::HiddenEntries::Kept);
    CHECK(kept.size() >= dropped.size());
    std::erase_if(kept, [](std::string const& entry) { return entry.starts_with('='); });
    CHECK(kept == dropped);
}
