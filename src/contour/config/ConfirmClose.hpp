// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <contour/config/ConfigEnumInfo.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace contour::config
{

/// When closing a pane, a tab, a workspace or a window, or quitting, asks first (`confirm_close`).
///
/// Zero is `Never`. The Classic edition's default is `Sidebar`, what every release before the setting did;
/// Native2026 defaults to `Running`.
enum class ConfirmClose : uint8_t
{
    Never = 0, //!< Nothing asks.
    Sidebar,   //!< The sidebar's menus always ask; Backspace on a tab, and closing a workspace, when busy.
    Running,   //!< Every way of closing asks while a program runs in what would end, and only then.
};

/// The number of ConfirmClose enumerators, derived from the last one.
inline constexpr size_t ConfirmCloseCount = static_cast<size_t>(ConfirmClose::Running) + 1;

namespace detail
{
    /// The spellings. The tokens are written into the configuration, so once shipped they are fixed.
    inline constexpr auto ConfirmCloseTable = std::array {
        ConfigEnumInfo<ConfirmClose> { ConfirmClose::Never, "never", "Never" },
        ConfigEnumInfo<ConfirmClose> { ConfirmClose::Sidebar, "sidebar", "From the sidebar" },
        ConfigEnumInfo<ConfirmClose> { ConfirmClose::Running, "running", "While a program runs" },
    };
    static_assert(ConfirmCloseTable.size() == ConfirmCloseCount, "every ConfirmClose needs a spelling");

    /// Spellings read as a value but never written: a YAML user's words for a switch turned off.
    inline constexpr auto ConfirmCloseAliases = std::array {
        ConfigEnumInfo<ConfirmClose> { ConfirmClose::Never, "off", "Never" },
        ConfigEnumInfo<ConfirmClose> { ConfirmClose::Never, "false", "Never" },
        ConfigEnumInfo<ConfirmClose> { ConfirmClose::Never, "no", "Never" },
    };
} // namespace detail

template <>
constexpr std::span<ConfigEnumInfo<ConfirmClose> const> configEnumValues() noexcept
{
    return detail::ConfirmCloseTable;
}

/// Reads a `confirm_close` spelling: a token of the table, or an alias, ignoring ASCII case.
/// @param token The spelling.
/// @return The value; none for a spelling neither the table nor the aliases know.
[[nodiscard]] constexpr std::optional<ConfirmClose> confirmCloseFrom(std::string_view token) noexcept
{
    if (auto const value = configEnumFromToken<ConfirmClose>(token))
        return value;
    for (auto const& row: detail::ConfirmCloseAliases)
        if (detail::equalsIgnoreCase(row.token, token))
            return row.value;
    return std::nullopt;
}

} // namespace contour::config
