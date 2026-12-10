// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// What a user-given name of a workspace, a tab or a pane may hold, decided once for every place one is set:
/// the GUI, the control API, a layout, a tmux client.

#include <crispy/ASCII.hpp>

#include <algorithm>
#include <string>
#include <string_view>

namespace vtworkspace
{

/// @param c A byte of a name.
/// @return Whether @p c is blank, as a name of nothing but blanks names nothing.
[[nodiscard]] constexpr bool isNameBlank(char c) noexcept
{
    return c == ' ';
}

/// Normalises a name where it is set, so every setter holds and compares the same text.
/// @param name A name as the user gave it.
/// @return @p name without its control characters (C0 and DEL); empty, which clears the name, when nothing
///         but blanks remains. Multi-byte UTF-8 is kept as is: none of its bytes is a control character.
[[nodiscard]] constexpr std::string normalizedName(std::string_view name)
{
    auto normalized = std::string {};
    normalized.reserve(name.size());
    for (auto const c: name)
        if (!crispy::ascii::isControl(c))
            normalized += c;
    if (std::ranges::all_of(normalized, isNameBlank))
        normalized.clear();
    return normalized;
}

} // namespace vtworkspace
