// SPDX-License-Identifier: Apache-2.0
#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>

#include <vthost/UrlToOpen.hpp>

using vthost::checkUrlToOpen;
using vthost::UrlRefusal;

namespace
{
/// One link and what the rule says of it.
struct UrlCase
{
    std::string_view url;
    std::expected<void, UrlRefusal> verdict;
};
} // namespace

TEST_CASE("url-open takes http and https links that name a host, and nothing else", "[vthost][url-open]")
{
    auto const cases = {
        UrlCase { .url = "https://github.com/contour-terminal/contour/pull/2369", .verdict = {} },
        UrlCase { .url = "http://example.org", .verdict = {} },
        UrlCase { .url = "HTTPS://example.org/a?b=c#d", .verdict = {} },
        UrlCase { .url = "file:///etc/passwd", .verdict = std::unexpected(UrlRefusal::NotWeb) },
        UrlCase { .url = "javascript://alert(1)", .verdict = std::unexpected(UrlRefusal::NotWeb) },
        UrlCase { .url = "example.org", .verdict = std::unexpected(UrlRefusal::NotWeb) },
        UrlCase { .url = "httpss://example.org", .verdict = std::unexpected(UrlRefusal::NotWeb) },
        UrlCase { .url = "https://", .verdict = std::unexpected(UrlRefusal::NoHost) },
        UrlCase { .url = "https:///path", .verdict = std::unexpected(UrlRefusal::NoHost) },
        // Not ASCII, but readable: kept.
        UrlCase { .url = "https://bücher.example/straße", .verdict = {} },
        UrlCase { .url = "https://example.org/\xF0\x9F\x98\x80", .verdict = {} },
    };
    for (auto const& [url, verdict]: cases)
    {
        CAPTURE(url);
        CHECK(checkUrlToOpen(url) == verdict);
    }
}

TEST_CASE("url-open refuses a link that could read as other than what it opens", "[vthost][url-open]")
{
    auto const disguisedUrls = {
        std::string_view { "https://a.org/x y" },
        std::string_view { "https://a.org/\x1b]8;;" },
        std::string_view { "https://a.org/\x7f" },
        // C1 controls (U+0080, U+009B CSI, U+009F).
        std::string_view { "https://a.org/\xC2\x80" },
        std::string_view { "https://a.org/\xC2\x9B" },
        std::string_view { "https://a.org/\xC2\x9F" },
        // Bidi marks, embeddings, overrides and isolates.
        std::string_view { "https://a.org/\xD8\x9C" },
        std::string_view { "https://a.org/\xE2\x80\x8E" },
        std::string_view { "https://a.org/\xE2\x80\x8F" },
        // An embedding, override or isolate is closed within its literal (PDF U+202C, PDI U+2069): an open
        // one would reorder the source text after it. The URL is refused for the opener all the same.
        std::string_view { "https://a.org/\xE2\x80\xAA\xE2\x80\xAC" },
        std::string_view { "https://evil\xE2\x80\xAEgro.a\xE2\x80\xAC" },
        std::string_view { "https://a.org/\xE2\x81\xA6\xE2\x81\xA9" },
        std::string_view { "https://a.org/\xE2\x80\xAC" },
        std::string_view { "https://a.org/\xE2\x81\xA9" },
        // Zero-width characters.
        std::string_view { "https://a\xE2\x80\x8B.org" },
        std::string_view { "https://a\xE2\x80\x8D.org" },
        std::string_view { "https://a\xE2\x81\xA0.org" },
        std::string_view { "https://a\xEF\xBB\xBF.org" },
        // Soft hyphen, Mongolian vowel separator, line and paragraph separators, invisible operators,
        // deprecated format characters, interlinear annotation and tag characters.
        std::string_view { "https://pay\xC2\xADpal.com" },
        std::string_view { "https://a\xE1\xA0\x8E.org" },
        std::string_view { "https://a.org/\xE2\x80\xA8" },
        std::string_view { "https://a.org/\xE2\x80\xA9" },
        std::string_view { "https://a\xE2\x81\xA1.org" },
        std::string_view { "https://a\xE2\x81\xA4.org" },
        std::string_view { "https://a.org/\xE2\x81\xAA" },
        std::string_view { "https://a.org/\xE2\x81\xAF" },
        std::string_view { "https://a.org/\xEF\xBF\xB9" },
        std::string_view { "https://a.org/\xEF\xBF\xBB" },
        std::string_view { "https://a.org/\xF3\xA0\x80\x81" },
        std::string_view { "https://a.org/\xF3\xA0\x81\xBF" },
        // Not UTF-8: a stray continuation, a truncated sequence, an overlong space, a surrogate.
        std::string_view { "https://a.org/\x80" },
        std::string_view { "https://a.org/\xE2\x80" },
        std::string_view { "https://a.org/\xC0\xA0" },
        std::string_view { "https://a.org/\xED\xA0\x80" },
    };
    for (auto const url: disguisedUrls)
    {
        CAPTURE(url);
        CHECK(checkUrlToOpen(url)
              == std::expected<void, UrlRefusal> { std::unexpect, UrlRefusal::Disguised });
    }
}

TEST_CASE("url-open takes a link of at most 2 KiB", "[vthost][url-open]")
{
    auto const prefix = std::string { "https://example.org/" };
    auto const longest = prefix + std::string(vthost::MaxUrlToOpenBytes - prefix.size(), 'a');
    CHECK(checkUrlToOpen(longest).has_value());
    CHECK(checkUrlToOpen(longest + "a")
          == std::expected<void, UrlRefusal> { std::unexpect, UrlRefusal::TooLong });
    CHECK(vthost::wordsOf(UrlRefusal::NotWeb) == "only http and https links open");
}
