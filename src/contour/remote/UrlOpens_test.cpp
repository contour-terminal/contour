// SPDX-License-Identifier: Apache-2.0
#include <contour/remote/UrlOpens.hpp>

#include <core/platform/Clock.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace std::chrono_literals;
constexpr auto Start = core::platform::SteadyTimePoint {} + 1h;

/// @return @p urls as links that arrived at @p arrived.
[[nodiscard]] std::vector<contour::remote::PendingUrlOpen> arrivedAt(std::vector<std::string> const& urls,
                                                                     core::platform::SteadyTimePoint arrived)
{
    auto pending = std::vector<contour::remote::PendingUrlOpen> {};
    for (auto const& url: urls)
        pending.push_back(contour::remote::PendingUrlOpen { .url = url, .arrived = arrived });
    return pending;
}
} // namespace

TEST_CASE("UrlOpens: a window opens the web links a daemon asks for, and nothing else", "[remote][url-open]")
{
    auto const asked = std::vector<std::string> { "https://github.com/contour-terminal/contour/pull/2369",
                                                  "file:///etc/passwd",
                                                  "http://example.org/" };
    auto opened = std::vector<std::string> {};
    auto refused = std::vector<std::string> {};
    auto budget = contour::remote::UrlOpenBudget {};
    contour::remote::followUrlOpens(
        arrivedAt(asked, Start),
        budget,
        Start,
        [&](std::string_view url) { opened.emplace_back(url); },
        [&](std::string_view url, std::string_view why) {
            refused.push_back(std::string(url) + ": " + std::string(why));
        });
    CHECK(opened
          == std::vector<std::string> { "https://github.com/contour-terminal/contour/pull/2369",
                                        "http://example.org/" });
    CHECK(refused == std::vector<std::string> { "file:///etc/passwd: only http and https links open" });
}

TEST_CASE("UrlOpens: a daemon cannot have more than a few links opened within a window of time",
          "[remote][url-open]")
{
    using contour::remote::MaxUrlOpensPerWindow;
    using contour::remote::UrlOpenWindow;
    auto const asked = std::vector<std::string>(MaxUrlOpensPerWindow + 2, "https://example.org/");
    auto budget = contour::remote::UrlOpenBudget {};
    auto opened = std::size_t { 0 };
    auto refused = std::vector<std::string> {};
    auto const follow = [&](core::platform::SteadyTimePoint now) {
        contour::remote::followUrlOpens(
            arrivedAt(asked, now),
            budget,
            now,
            [&](std::string_view) { ++opened; },
            [&](std::string_view, std::string_view why) { refused.emplace_back(why); });
    };

    follow(Start);
    CHECK(opened == MaxUrlOpensPerWindow);
    CHECK(refused == std::vector<std::string>(2, "too many links asked for at once"));

    // Still inside the window: nothing more opens.
    follow(Start + UrlOpenWindow - 1ms);
    CHECK(opened == MaxUrlOpensPerWindow);

    // Once the window has passed, the budget is whole again.
    follow(Start + UrlOpenWindow);
    CHECK(opened == 2 * MaxUrlOpensPerWindow);
}

TEST_CASE("UrlOpens: a link that waited past its patience is dropped, not opened later", "[remote][url-open]")
{
    using contour::remote::UrlOpenPatience;
    auto budget = contour::remote::UrlOpenBudget {};
    auto opened = std::vector<std::string> {};
    auto refused = std::vector<std::string> {};
    auto const asked = std::vector<contour::remote::PendingUrlOpen> {
        { .url = "https://example.org/stale", .arrived = Start },
        { .url = "https://example.org/just-in-time", .arrived = Start + 1ms },
    };
    // Taken once the window's link is live again, UrlOpenPatience and a moment after the first arrived.
    contour::remote::followUrlOpens(
        asked,
        budget,
        Start + UrlOpenPatience + 1ms,
        [&](std::string_view url) { opened.emplace_back(url); },
        [&](std::string_view url, std::string_view why) {
            refused.push_back(std::string(url) + ": " + std::string(why));
        });
    CHECK(opened == std::vector<std::string> { "https://example.org/just-in-time" });
    CHECK(refused == std::vector<std::string> { "https://example.org/stale: asked for too long ago" });
}
