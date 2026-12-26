// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <vtbackend/core/Utf8Prefix.hpp>
#include <vtbackend/shell/CommandLineSanitizer.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace contour::session
{

/// How much of a paste its permission prompt shows.
struct PastePreviewLimits
{
    std::size_t lines = 2;          ///< How many lines are shown, from the top.
    std::size_t bytesPerLine = 160; ///< How many bytes of UTF-8 a shown line keeps, before its ellipsis.
};

/// The top of a paste, made safe and short enough to show: what a large paste's prompt says it pastes.
struct PastePreview
{
    std::vector<std::string> lines {}; ///< The shown lines, sanitized for display, each cut to its limit.
    std::size_t moreLines = 0;         ///< How many lines of the paste are not shown.
};

namespace detail
{
    /// The longest prefix of @p text of at most @p maxBytes that splits no character (vtbackend's cut).
    [[nodiscard]] inline std::string_view cutAtCharacter(std::string_view text, std::size_t maxBytes) noexcept
    {
        return text.substr(0, vtbackend::utf8PrefixLength(text, maxBytes));
    }

    /// @p text with each ASCII control replaced by its picture (ESC becomes ␛, a tab ␉), so that what would
    /// be sent to the program can be seen.
    [[nodiscard]] inline std::string withControlPictures(std::string_view text)
    {
        // U+2400 + the control's code, and U+2421 for DEL: three bytes of UTF-8 that share the first two.
        constexpr auto Prefix = std::string_view { "\xE2\x90" };
        constexpr auto DeletePicture = '\xA1';
        auto pictured = std::string {};
        pictured.reserve(text.size());
        for (auto const ch: text)
        {
            auto const code = static_cast<unsigned char>(ch);
            if (code >= 0x20 && code != 0x7F)
                pictured += ch;
            else
            {
                pictured += Prefix;
                pictured += code == 0x7F ? DeletePicture : static_cast<char>(0x80 + code);
            }
        }
        return pictured;
    }

    /// The ellipsis a cut line ends with.
    inline constexpr auto Ellipsis = std::string_view { "…" };
} // namespace detail

/// Makes the preview a large paste's prompt shows: its first lines, made safe to show and each bounded,
/// and how many lines follow them.
///
/// One pass over @p text, copying only the shown prefixes. A trailing LF opens no line, and the CR of a CRLF
/// is part of the line break. A shown line has its controls drawn as pictures (␛) and is sanitized for
/// display (what else could deceive becomes U+FFFD) from a bounded prefix -- never the whole line -- and the
/// result cut again at a character boundary, so a line of controls, which grows as it is sanitized, still
/// keeps its bound; a line that lost anything ends with "…".
/// @param text The paste, as it would be sent.
/// @param limits How much of it is shown.
/// @return The preview.
[[nodiscard]] inline PastePreview makePastePreview(std::string_view text, PastePreviewLimits limits = {})
{
    auto preview = PastePreview {};
    auto rest = text;
    while (!rest.empty())
    {
        auto const end = rest.find('\n');
        auto line = rest.substr(0, end);
        if (end != std::string_view::npos && line.ends_with('\r'))
            line.remove_suffix(1);
        rest = end == std::string_view::npos ? std::string_view {} : rest.substr(end + 1);

        if (preview.lines.size() == limits.lines)
        {
            // Counted, not copied: one line for this one, one for every LF still ahead, and one more for a
            // last line no LF ends.
            auto const lineFeeds = static_cast<std::size_t>(std::ranges::count(rest, '\n'));
            preview.moreLines = 1 + lineFeeds + ((!rest.empty() && rest.back() != '\n') ? 1 : 0);
            break;
        }

        auto const bounded = detail::cutAtCharacter(line, limits.bytesPerLine);
        auto const sanitized = vtbackend::sanitizeCommandLine(detail::withControlPictures(bounded),
                                                              vtbackend::SanitizePurpose::Display);
        auto const shown = detail::cutAtCharacter(sanitized, limits.bytesPerLine);
        auto shownLine = std::string { shown };
        if (bounded.size() < line.size() || shown.size() < sanitized.size())
            shownLine += detail::Ellipsis;
        preview.lines.push_back(std::move(shownLine));
    }
    return preview;
}

/// A byte count as a prompt says it: "1 byte", "999 bytes", "524.3 kB", "2.4 MB" (decimal units).
/// @param bytes The count.
/// @return Its spelling.
[[nodiscard]] inline std::string formatByteCount(std::size_t bytes)
{
    constexpr auto Kilo = 1000.0;
    constexpr auto Mega = Kilo * Kilo;
    if (bytes == 1)
        return "1 byte";
    if (static_cast<double>(bytes) < Kilo)
        return std::format("{} bytes", bytes);
    // Decided on the figure as it is printed, to one decimal: 999 950 bytes would print as "1000.0 kB".
    auto const kilobytes = static_cast<double>(bytes) / Kilo;
    if (std::round(kilobytes * 10.0) < Kilo * 10.0)
        return std::format("{:.1f} kB", kilobytes);
    return std::format("{:.1f} MB", static_cast<double>(bytes) / Mega);
}

} // namespace contour::session
