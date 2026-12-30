// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <functional>
#include <string_view>

namespace crispy::ascii
{

/// Locale-free ASCII character predicates, for text whose vocabulary the program itself fixes.
///
/// Identifiers a codebase writes down itself — action names, command titles, config keys — have their
/// case and word boundaries decided by the character alone. Deliberately NOT std::tolower /
/// std::isupper (nor core::toLower, which is built on them): those consult the C locale, so the
/// same title could split into different words — or match a filter differently — depending on where
/// the program happens to be running. These also stay constexpr and per-character, where
/// core::toLower allocates a whole string.

[[nodiscard]] constexpr bool isUpper(char ch) noexcept
{
    return 'A' <= ch && ch <= 'Z';
}

[[nodiscard]] constexpr bool isLower(char ch) noexcept
{
    return 'a' <= ch && ch <= 'z';
}

[[nodiscard]] constexpr bool isDigit(char ch) noexcept
{
    return '0' <= ch && ch <= '9';
}

/// @param ch A character.
/// @return Whether it is a lower-case hexadecimal digit: `0`-`9` or `a`-`f`, as a canonical UUID or a hex
///         digest is spelled.
[[nodiscard]] constexpr bool isLowerHexDigit(char ch) noexcept
{
    return isDigit(ch) || ('a' <= ch && ch <= 'f');
}

/// Judges a byte of text that need not be decoded first: a byte of UTF-8 at 0x80 or above is part of a
/// multi-byte sequence, never a control character of its own, so only the ASCII ones are.
/// @param ch A byte of ASCII or UTF-8 text.
/// @return Whether it is a C0 control character (TAB and the line ends among them) or DEL.
[[nodiscard]] constexpr bool isControl(char ch) noexcept
{
    constexpr auto Delete = 0x7F;
    auto const byte = static_cast<unsigned char>(ch);
    return byte < static_cast<unsigned char>(' ') || byte == Delete;
}

/// A letter or a digit — i.e. not a separator. Used to find word boundaries.
[[nodiscard]] constexpr bool isWordCharacter(char ch) noexcept
{
    return isLower(ch) || isUpper(ch) || isDigit(ch);
}

/// @return @p ch lower-cased, for case-insensitive comparison.
[[nodiscard]] constexpr char fold(char ch) noexcept
{
    return isUpper(ch) ? static_cast<char>(ch - 'A' + 'a') : ch;
}

/// @return @p ch upper-cased, for callers that must normalize onto the upper case.
///
/// Codepoint-wide, and deliberately still US-ASCII only: a caller normalizing text it did not author
/// must not fold the rest of Unicode along with it, because simple case mapping is not
/// locale-neutral there — Turkish dotless 'ı' upper-cases onto 'I', colliding with 'i', and MICRO
/// SIGN 'µ' becomes GREEK CAPITAL MU. @see config::foldedBindingCodepoint for the one caller.
[[nodiscard]] constexpr char32_t foldUpper(char32_t ch) noexcept
{
    return U'a' <= ch && ch <= U'z' ? ch - (U'a' - U'A') : ch;
}

/// @return @p ch upper-cased if it is an ASCII lower-case letter; as it is otherwise.
[[nodiscard]] constexpr char upper(char ch) noexcept
{
    return isLower(ch) ? static_cast<char>(ch - ('a' - 'A')) : ch;
}

/// @return Whether @p ch is an ASCII letter, the drive letters of a Windows path among them.
[[nodiscard]] constexpr bool isLetter(char ch) noexcept
{
    return isLower(ch) || isUpper(ch);
}

/// Every byte outside `A`-`Z` and `a`-`z`, the UTF-8 ones among them, is left as it is, so a non-ASCII case
/// difference never matches.
/// @return Whether @p text and @p other are equal once their ASCII letters are folded.
[[nodiscard]] constexpr bool equalsIgnoringCase(std::string_view text, std::string_view other) noexcept
{
    return std::ranges::equal(text, other, std::ranges::equal_to {}, fold, fold);
}

} // namespace crispy::ascii
