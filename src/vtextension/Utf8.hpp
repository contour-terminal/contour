// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <crispy/ASCII.hpp>
#include <crispy/Utf8.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>

namespace vtextension
{

// The decoder and the table of disguising code points are crispy's, shared with every other check of
// untrusted text (vthost's url-open among them) so the checks cannot drift apart.
using crispy::decodeUtf8;
using crispy::disguisesText;
using crispy::DisguisingCodePoints;
using crispy::isValidUtf8;

/// U+FFFD REPLACEMENT CHARACTER, UTF-8 encoded.
inline constexpr std::string_view ReplacementCharacter = "\xEF\xBF\xBD";

/// @p text as valid UTF-8: each byte that does not begin a decodable sequence is replaced by U+FFFD, so a
/// sequence cut short becomes one U+FFFD per byte it kept. Valid text is returned as it is, unallocated.
/// @param text Bytes that should be UTF-8.
/// @return Valid UTF-8.
[[nodiscard]] inline std::string toValidUtf8(std::string text)
{
    if (isValidUtf8(text))
        return text;
    auto result = std::string {};
    result.reserve(text.size() + ReplacementCharacter.size());
    auto rest = std::string_view { text };
    while (!rest.empty())
    {
        if (auto const decoded = decodeUtf8(rest))
        {
            result += rest.substr(0, decoded->second);
            rest.remove_prefix(decoded->second);
        }
        else
        {
            result += ReplacementCharacter;
            rest.remove_prefix(1);
        }
    }
    return result;
}

/// The one ASCII control character above the C0 range.
inline constexpr char32_t DeleteCharacter = 0x7F;

/// The lowest code point that is not a C0 control character.
inline constexpr char32_t FirstNonC0 = 0x20;

/// The last code point of the C1 control range, which follows DeleteCharacter.
inline constexpr char32_t LastC1 = 0x9F;

/// @param byte A byte of UTF-8 text, or of ASCII.
/// @return Whether it is a C0 control character or DEL. @see crispy::ascii::isControl
[[nodiscard]] constexpr bool isControlByte(char byte) noexcept
{
    return crispy::ascii::isControl(byte);
}

/// @param codePoint A code point.
/// @return Whether it is a C0 or C1 control character or DEL.
[[nodiscard]] constexpr bool isControlCodePoint(char32_t codePoint) noexcept
{
    return codePoint < FirstNonC0 || (codePoint >= DeleteCharacter && codePoint <= LastC1);
}

/// Whether @p text is shown as written: valid UTF-8 of at most @p maxCodePoints code points, none that
/// disguises text (DisguisingCodePoints).
/// @param text The text to check.
/// @param maxCodePoints The most code points @p text may hold.
/// @return Whether @p text is shown as written.
[[nodiscard]] constexpr bool isShownAsWritten(std::string_view text, std::size_t maxCodePoints) noexcept
{
    auto count = std::size_t { 0 };
    while (!text.empty())
    {
        auto const decoded = decodeUtf8(text);
        if (!decoded || disguisesText(decoded->first) || ++count > maxCodePoints)
            return false;
        text.remove_prefix(decoded->second);
    }
    return true;
}

} // namespace vtextension
