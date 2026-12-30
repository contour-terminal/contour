// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Whether a paste asks first, and why: a decision over the `confirm_paste` setting, where the text comes
/// from, and whether the program holds pasted lines back. Pure and Qt-free. TerminalSession asks the
/// question.

#include <contour/config/Confirm.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace contour::session
{

/// Where a pasted text comes from.
enum class PasteSource : uint8_t
{
    Clipboard = 0,      ///< The clipboard, or a drop.
    Selection,          ///< The primary selection: the middle mouse button.
    EvaluatedSelection, ///< The same, typed with a Return after it (`evaluate_in_shell`).
};

/// What the program does with the lines of a paste.
enum class PastedLines : uint8_t
{
    Held = 0,  ///< It has bracketed paste on, so it can tell them from typing.
    RunAtOnce, ///< It cannot: each line break is a press of Return.
};

/// Why a paste asks first, the graver the later: an answer given for one does not cover those after it.
enum class PasteConcern : uint8_t
{
    None = 0,  ///< It does not.
    Large,     ///< It is larger than the setting lets through unasked.
    SendsKeys, ///< It has a control character, which the program may take for a key press.
    RunsLines, ///< It has a line break, and the program may run each line as it arrives.
};

/// The size above which `confirm_paste: large` asks.
inline constexpr auto LargePasteBytes = std::size_t { 512 } * 1024;
/// The size above which `confirm_paste: risky` asks.
inline constexpr auto RiskyPasteBytes = std::size_t { 5 } * 1024;
/// How many lines of a paste `confirm_paste: risky` shows.
inline constexpr auto RiskyPreviewLines = std::size_t { 8 };

/// @param text UTF-8.
/// @return Whether @p text has a control character other than a tab: C0, DEL, or C1 (C2 80 to C2 9F).
[[nodiscard]] constexpr bool hasControlCharacter(std::string_view text) noexcept
{
    auto const isControl = [](char ch) {
        auto const code = static_cast<uint8_t>(ch);
        return (code < 0x20 && ch != '\t') || code == 0x7F;
    };
    auto const isC1 = [](char lead, char trail) {
        auto const code = static_cast<uint8_t>(trail);
        return lead == '\xC2' && code >= 0x80 && code <= 0x9F;
    };
    return std::ranges::any_of(text, isControl) || std::ranges::adjacent_find(text, isC1) != text.end();
}

/// Why pasting @p text asks first, if it does: the gravest reason. Any line break counts, a single trailing
/// one too. With bracketed paste on, no control character is a concern: what could end the paste early is
/// taken out as it is sent (InputGenerator::generatePaste()).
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
            if (lines == PastedLines::RunAtOnce)
            {
                if (text.find_first_of("\r\n") != std::string_view::npos)
                    return PasteConcern::RunsLines;
                if (hasControlCharacter(text))
                    return PasteConcern::SendsKeys;
            }
            return text.size() > RiskyPasteBytes ? PasteConcern::Large : PasteConcern::None;
    }
    return PasteConcern::None;
}

} // namespace contour::session
