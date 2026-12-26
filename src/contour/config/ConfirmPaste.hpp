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

/// When pasting asks first, showing what would be pasted (`confirm_paste`).
///
/// Zero is `Never`. The Classic edition's default is `Large`, what every release before the setting did;
/// Native2026 defaults to `Risky`.
enum class ConfirmPaste : uint8_t
{
    Never = 0, //!< Nothing asks.
    Large,     //!< A clipboard text above 512 KiB.
    Risky,     //!< Lines the program would run as they arrive, and any text above 5 KiB.
};

/// The number of ConfirmPaste enumerators, derived from the last one.
inline constexpr size_t ConfirmPasteCount = static_cast<size_t>(ConfirmPaste::Risky) + 1;

namespace detail
{
    /// The spellings. The tokens are written into the configuration, so once shipped they are fixed.
    inline constexpr auto ConfirmPasteTable = std::array {
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Never, "never", "Never" },
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Large, "large", "Only a very large text" },
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Risky, "risky", "Several lines or a large text" },
    };
    static_assert(ConfirmPasteTable.size() == ConfirmPasteCount, "every ConfirmPaste needs a spelling");

    /// Spellings read as a value but never written: a YAML user's words for a switch.
    inline constexpr auto ConfirmPasteAliases = std::array {
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Never, "off", "Never" },
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Never, "false", "Never" },
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Never, "no", "Never" },
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Risky, "on", "Several lines or a large text" },
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Risky, "true", "Several lines or a large text" },
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Risky, "yes", "Several lines or a large text" },
    };
} // namespace detail

template <>
constexpr std::span<ConfigEnumInfo<ConfirmPaste> const> configEnumValues() noexcept
{
    return detail::ConfirmPasteTable;
}

/// Reads a `confirm_paste` spelling: a token of the table, or an alias, ignoring ASCII case.
/// @param token The spelling.
/// @return The value; none for a spelling neither the table nor the aliases know.
[[nodiscard]] constexpr std::optional<ConfirmPaste> confirmPasteFrom(std::string_view token) noexcept
{
    if (auto const value = configEnumFromToken<ConfirmPaste>(token))
        return value;
    for (auto const& row: detail::ConfirmPasteAliases)
        if (detail::equalsIgnoreCase(row.token, token))
            return row.value;
    return std::nullopt;
}

} // namespace contour::config
