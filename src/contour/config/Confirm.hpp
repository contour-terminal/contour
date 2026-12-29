// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <contour/config/ConfigEnumInfo.hpp>

#include <array>
#include <cstdint>
#include <span>

namespace contour::config
{

/// When closing a pane, a tab, a workspace or a window, or quitting, asks first (`confirm_close`).
enum class ConfirmClose : uint8_t
{
    Never = 0, //!< Nothing asks.
    Sidebar,   //!< The sidebar's menus always ask; Backspace on a tab, and closing a workspace, when busy.
    Running,   //!< Every way of closing asks while a program runs in what would end, and only then.
};

/// When pasting asks first, showing what would be pasted (`confirm_paste`).
enum class ConfirmPaste : uint8_t
{
    Never = 0, //!< Nothing asks.
    Large,     //!< A clipboard text above 512 KiB.
    Risky,     //!< A text whose lines or control characters the program may act on, and one above 5 KiB.
};

namespace detail
{
    inline constexpr auto ConfirmCloseTable = std::array {
        ConfigEnumInfo<ConfirmClose> { ConfirmClose::Never, "never", "Never" },
        ConfigEnumInfo<ConfirmClose> { ConfirmClose::Sidebar, "sidebar", "From the sidebar" },
        ConfigEnumInfo<ConfirmClose> { ConfirmClose::Running, "running", "While a program runs" },
    };
    inline constexpr auto ConfirmPasteTable = std::array {
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Never, "never", "Never" },
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Large, "large", "Only a very large text" },
        ConfigEnumInfo<ConfirmPaste> { ConfirmPaste::Risky, "risky", "Several lines or a large text" },
    };
} // namespace detail

template <>
constexpr std::span<ConfigEnumInfo<ConfirmClose> const> configEnumValues() noexcept
{
    return detail::ConfirmCloseTable;
}

template <>
constexpr std::span<ConfigEnumInfo<ConfirmPaste> const> configEnumValues() noexcept
{
    return detail::ConfirmPasteTable;
}

} // namespace contour::config
