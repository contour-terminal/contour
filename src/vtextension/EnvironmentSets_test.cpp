// SPDX-License-Identifier: Apache-2.0
#include <vtpty/PathStyle.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <expected>
#include <optional>
#include <string>
#include <vector>

#include <vtextension/EnvironmentSets.hpp>

using vtextension::ArgumentFault;
using vtextension::ConfigMap;
using vtextension::EnvironmentEntry;
using vtextension::EnvironmentSet;
using vtextension::EnvironmentSetBinding;
using vtextension::SetVariableDecl;
using vtextension::UserValueShape;

namespace
{

constexpr auto Posix = vtpty::PathStyle::Posix;

/// A binding whose `env-set` argument names the set, taking a path and a URL from it, in that order.
[[nodiscard]] EnvironmentSetBinding binding()
{
    return EnvironmentSetBinding {
        .argument = "env-set",
        .variables = { SetVariableDecl { .name = "CLAUDE_CONFIG_DIR", .shape = UserValueShape::AbsolutePath },
                       SetVariableDecl { .name = "ANTHROPIC_BASE_URL",
                                         .shape = UserValueShape::LocalOrSecureUrl } },
    };
}

/// The user's sets: `work` holds both variables (the URL first, against the binding's order) and one the
/// binding does not list; `bare` holds only the path.
[[nodiscard]] std::vector<EnvironmentSet> sets()
{
    return {
        EnvironmentSet { .name = "work",
                         .variables = { { .name = "ANTHROPIC_BASE_URL", .value = "https://example.invalid" },
                                        { .name = "HTTPS_PROXY", .value = "http://localhost:3128" },
                                        { .name = "CLAUDE_CONFIG_DIR", .value = "/home/u/.claude-work" } } },
        EnvironmentSet { .name = "bare",
                         .variables = { { .name = "CLAUDE_CONFIG_DIR", .value = "/home/u/.claude" } } },
    };
}

} // namespace

TEST_CASE("EnvironmentSets: a call without the set argument keeps its arguments and gets no variables",
          "[vtextension][settable][sets]")
{
    auto const args = ConfigMap { { "prompt", "hello" } };
    auto const all = sets();
    for (auto const& bound: { std::optional { binding() }, std::optional<EnvironmentSetBinding> {} })
    {
        auto const selected = vtextension::selectEnvironmentSet(bound, args, all, Posix);
        REQUIRE(selected.has_value());
        CHECK(selected->arguments == args);
        CHECK(selected->environment.empty());
    }
    // Without a binding, an `env-set` argument is no set's: left for the template to refuse.
    auto const unbound = ConfigMap { { "env-set", "work" } };
    auto const selected = vtextension::selectEnvironmentSet(std::nullopt, unbound, all, Posix);
    REQUIRE(selected.has_value());
    CHECK(selected->arguments == unbound);
    CHECK(selected->environment.empty());
}

TEST_CASE(
    "EnvironmentSets: the set argument is taken out, and the listed variables given in the binding's order",
    "[vtextension][settable][sets]")
{
    auto const all = sets();
    auto const selected = vtextension::selectEnvironmentSet(
        binding(), ConfigMap { { "prompt", "hello" }, { "env-set", "work" }, { "model", "m" } }, all, Posix);
    REQUIRE(selected.has_value());
    CHECK(selected->arguments == ConfigMap { { "prompt", "hello" }, { "model", "m" } });
    CHECK(selected->environment
          == std::vector<EnvironmentEntry> {
              { .name = "CLAUDE_CONFIG_DIR", .value = "/home/u/.claude-work" },
              { .name = "ANTHROPIC_BASE_URL", .value = "https://example.invalid" },
          });

    // A listed variable the set does not hold is simply not given.
    auto const bare =
        vtextension::selectEnvironmentSet(binding(), ConfigMap { { "env-set", "bare" } }, all, Posix);
    REQUIRE(bare.has_value());
    CHECK(bare->arguments.empty());
    CHECK(bare->environment
          == std::vector<EnvironmentEntry> { { .name = "CLAUDE_CONFIG_DIR", .value = "/home/u/.claude" } });
}

TEST_CASE("EnvironmentSets: a set argument passed twice is refused", "[vtextension][settable][sets]")
{
    auto const all = sets();
    CHECK(vtextension::selectEnvironmentSet(
              binding(), ConfigMap { { "env-set", "work" }, { "env-set", "bare" } }, all, Posix)
          == std::unexpected(ArgumentFault::NotAPlaceholder));
    CHECK(vtextension::selectEnvironmentSet(
              binding(), ConfigMap { { "env-set", "work" }, { "env-set", "work" } }, all, Posix)
          == std::unexpected(ArgumentFault::NotAPlaceholder));
}

TEST_CASE("EnvironmentSets: a set argument that names no set, or is no name, is refused",
          "[vtextension][settable][sets]")
{
    auto const all = sets();
    for (auto const* value: { "home", "Work", "", "-work", "../work", "a b" })
    {
        CAPTURE(value);
        CHECK(vtextension::selectEnvironmentSet(binding(), ConfigMap { { "env-set", value } }, all, Posix)
              == std::unexpected(ArgumentFault::NotItsKind));
    }
    CHECK(vtextension::selectEnvironmentSet(binding(), ConfigMap { { "env-set", "work" } }, {}, Posix)
          == std::unexpected(ArgumentFault::NotItsKind));
}

TEST_CASE("EnvironmentSets: a value that fails its declared shape is refused",
          "[vtextension][settable][sets]")
{
    // checkEnvironmentSets() normalises every value it keeps; a set that did not come through it is judged
    // again here, against the shape the binding carries.
    for (auto const& variable:
         { EnvironmentEntry { .name = "CLAUDE_CONFIG_DIR", .value = "relative/dir" },
           EnvironmentEntry { .name = "CLAUDE_CONFIG_DIR", .value = "~/.claude" },
           EnvironmentEntry { .name = "ANTHROPIC_BASE_URL", .value = "http://example.invalid" },
           EnvironmentEntry { .name = "ANTHROPIC_BASE_URL", .value = "https://user@example.invalid" } })
    {
        CAPTURE(variable.name, variable.value);
        auto const unchecked = std::array { EnvironmentSet { .name = "raw", .variables = { variable } } };
        CHECK(
            vtextension::selectEnvironmentSet(binding(), ConfigMap { { "env-set", "raw" } }, unchecked, Posix)
            == std::unexpected(ArgumentFault::NotItsKind));
    }
    // A variable the binding does not list is never judged: it is not given.
    auto const unlisted = std::array { EnvironmentSet {
        .name = "raw", .variables = { { .name = "HTTPS_PROXY", .value = "not a URL" } } } };
    auto const selected =
        vtextension::selectEnvironmentSet(binding(), ConfigMap { { "env-set", "raw" } }, unlisted, Posix);
    REQUIRE(selected.has_value());
    CHECK(selected->environment.empty());
}

TEST_CASE("EnvironmentSets: the template's own layer comes first, then the set's, each in order",
          "[vtextension][settable][sets]")
{
    auto const declared = std::vector<EnvironmentEntry> { { .name = "GIT_TERMINAL_PROMPT", .value = "0" },
                                                          { .name = "LC_ALL", .value = "C" } };
    auto const selected =
        std::vector<EnvironmentEntry> { { .name = "CLAUDE_CONFIG_DIR", .value = "/c" },
                                        { .name = "ANTHROPIC_BASE_URL", .value = "https://a" } };
    CHECK(vtextension::withSetEnvironment(declared, selected)
          == std::vector<EnvironmentEntry> { declared[0], declared[1], selected[0], selected[1] });
    CHECK(vtextension::withSetEnvironment(declared, {}) == declared);
    CHECK(vtextension::withSetEnvironment({}, selected) == selected);
    CHECK(vtextension::withSetEnvironment({}, {}).empty());
}
