// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The grammars of the names an extension's manifest and the configuration that feeds it both spell: a
/// name, and an environment variable's name. Dependency-free (crispy's ASCII predicates alone), so that
/// the configuration reader and the manifest reader judge the same text by the same rule, not by two
/// copies that must be kept equal.

#include <crispy/ASCII.hpp>

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace vtpty
{

/// The longest name, in bytes: a manifest argument of kind Name, a set's name in `env_sets`.
inline constexpr std::size_t MaxNameBytes = 64;

/// @param value The text to judge.
/// @param maxBytes The most bytes it may have.
/// @param punctuation The characters, besides ASCII letters and digits, it may hold after its first.
/// @return Whether @p value is one letter or digit followed by at most @p maxBytes - 1 characters that are
///         letters, digits or among @p punctuation.
[[nodiscard]] constexpr bool isWord(std::string_view value,
                                    std::size_t maxBytes,
                                    std::string_view punctuation) noexcept
{
    return !value.empty() && value.size() <= maxBytes && crispy::ascii::isWordCharacter(value.front())
           && std::ranges::all_of(
               value, [&](char c) { return crispy::ascii::isWordCharacter(c) || punctuation.contains(c); });
}

/// @param value The text to judge.
/// @return Whether @p value is a name: `[A-Za-z0-9][A-Za-z0-9._-]{0,63}`.
[[nodiscard]] constexpr bool isName(std::string_view value) noexcept
{
    return isWord(value, MaxNameBytes, "._-");
}

/// @param name The text to judge.
/// @return Whether @p name is an environment variable's name: `[A-Za-z_][A-Za-z0-9_]*`.
[[nodiscard]] constexpr bool isEnvironmentVariableName(std::string_view name) noexcept
{
    return !name.empty() && !crispy::ascii::isDigit(name.front())
           && std::ranges::all_of(name, [](char c) { return crispy::ascii::isWordCharacter(c) || c == '_'; });
}

} // namespace vtpty
