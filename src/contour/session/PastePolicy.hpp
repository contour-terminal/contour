// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Whether a paste asks first, and why: a decision over the `confirm_paste` setting, where the text comes
/// from, and whether the program holds pasted lines back. Pure and Qt-free. TerminalSession asks the
/// question.

#include <contour/config/ConfirmPaste.hpp>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace contour::session
{

/// Where a pasted text comes from.
enum class PasteSource : uint8_t
{
    Clipboard = 0, ///< The clipboard, or a drop.
    Selection,     ///< The primary selection: the middle mouse button.
};

/// What the program does with the lines of a paste.
enum class PastedLines : uint8_t
{
    Held = 0,  ///< It has bracketed paste on, so it can tell them from typing.
    RunAtOnce, ///< It cannot: each line break is a press of Return.
};

/// Why a paste asks first.
enum class PasteConcern : uint8_t
{
    None = 0,  ///< It does not.
    RunsLines, ///< It has a line break, and the program may run each line as it arrives.
    Large,     ///< It is larger than the setting lets through unasked.
};

/// The size above which `confirm_paste: large` asks.
inline constexpr auto LargePasteBytes = std::size_t { 512 } * 1024;
/// The size above which `confirm_paste: risky` asks.
inline constexpr auto RiskyPasteBytes = std::size_t { 5 } * 1024;
/// How many lines of a paste `confirm_paste: risky` shows.
inline constexpr auto RiskyPreviewLines = std::size_t { 8 };

/// Why pasting @p text asks first, if it does. Any line break counts, a single trailing one too.
/// @param policy The `confirm_paste` setting.
/// @param source Where the text comes from; `large` never asked about the primary selection.
/// @param lines What the program does with the text's lines.
/// @param text The text, as it would be sent.
/// @return The concern; None to paste at once.
[[nodiscard]] constexpr PasteConcern pasteConcernOf(config::ConfirmPaste policy,
                                                    PasteSource source,
                                                    PastedLines lines,
                                                    std::string_view text) noexcept
{
    switch (policy)
    {
        case config::ConfirmPaste::Never: return PasteConcern::None;
        case config::ConfirmPaste::Large:
            return source == PasteSource::Clipboard && text.size() > LargePasteBytes ? PasteConcern::Large
                                                                                     : PasteConcern::None;
        case config::ConfirmPaste::Risky:
            if (lines == PastedLines::RunAtOnce && text.find_first_of("\r\n") != std::string_view::npos)
                return PasteConcern::RunsLines;
            return text.size() > RiskyPasteBytes ? PasteConcern::Large : PasteConcern::None;
    }
    return PasteConcern::None;
}

} // namespace contour::session
