// SPDX-License-Identifier: Apache-2.0
//
// The shapes a value from a user's variable set may have, as a manifest's `env-set-var` line names them: the
// vocabulary the manifest declares a variable in, and the host checks the user's value by.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <string_view>
#include <utility>

namespace vtextension
{

/// What a user-set variable's value must be.
enum class UserValueShape : uint8_t
{
    AbsolutePath,     ///< A directory: rootSpellingOf() spells it, and it must be absolute.
    LocalOrSecureUrl, ///< An https:// URL, or an http:// one to the loopback host.
    ProxyUrl,         ///< A http, https, socks5 or socks5h URL without credentials.
    HostList,         ///< A comma-separated list of host names, domains or addresses.
};

/// One row of the shape table: the word a manifest names a shape by.
struct UserValueShapeName
{
    UserValueShape shape;  ///< The shape.
    std::string_view word; ///< What `env-set-var <NAME> = <word>` spells it as.
};

/// Every shape and its word, indexed by the enumerator's value.
inline constexpr auto UserValueShapeNames = std::array {
    UserValueShapeName { .shape = UserValueShape::AbsolutePath, .word = "path" },
    UserValueShapeName { .shape = UserValueShape::LocalOrSecureUrl, .word = "secure-url" },
    UserValueShapeName { .shape = UserValueShape::ProxyUrl, .word = "proxy-url" },
    UserValueShapeName { .shape = UserValueShape::HostList, .word = "host-list" },
};

static_assert(UserValueShapeNames.size() == std::to_underlying(UserValueShape::HostList) + 1U,
              "every UserValueShape has a word");
static_assert(std::ranges::all_of(std::views::iota(std::size_t { 0 }, UserValueShapeNames.size()),
                                  [](std::size_t index) {
                                      return std::to_underlying(UserValueShapeNames.at(index).shape) == index;
                                  }),
              "UserValueShapeNames is indexed by the enumerator's value");

/// Reads the shape an `env-set-var` line names.
/// @param word The line's value.
/// @return The shape; std::nullopt for a word the table does not hold.
[[nodiscard]] constexpr std::optional<UserValueShape> userValueShapeOf(std::string_view word) noexcept
{
    auto const known = std::ranges::find(UserValueShapeNames, word, &UserValueShapeName::word);
    return known != UserValueShapeNames.end() ? std::optional { known->shape } : std::nullopt;
}

/// @param shape A shape.
/// @return The word a manifest names it by.
[[nodiscard]] constexpr std::string_view userValueShapeWord(UserValueShape shape) noexcept
{
    return UserValueShapeNames.at(std::to_underlying(shape)).word;
}

} // namespace vtextension
