// SPDX-License-Identifier: Apache-2.0
#include <contour/session/PastePolicy.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace contour::session;
using contour::config::ConfirmPaste;

TEST_CASE("PastePolicy.risky asks about lines the program would run", "[pastepolicy]")
{
    auto const concern = [](PastedLines lines, std::string const& text) {
        return pasteConcernOf(ConfirmPaste::Risky, PasteSource::Clipboard, lines, text);
    };
    CHECK(concern(PastedLines::RunAtOnce, "ls") == PasteConcern::None);
    CHECK(concern(PastedLines::RunAtOnce, "ls\n") == PasteConcern::RunsLines);
    CHECK(concern(PastedLines::RunAtOnce, "ls\r") == PasteConcern::RunsLines);
    CHECK(concern(PastedLines::RunAtOnce, "a\nb") == PasteConcern::RunsLines);
    CHECK(concern(PastedLines::Held, "a\nb\n") == PasteConcern::None);
}

TEST_CASE("PastePolicy.risky asks above 5 KiB, from either source", "[pastepolicy]")
{
    for (auto const source: { PasteSource::Clipboard, PasteSource::Selection })
    {
        auto const concern = [source](std::string const& text) {
            return pasteConcernOf(ConfirmPaste::Risky, source, PastedLines::Held, text);
        };
        CHECK(concern(std::string(RiskyPasteBytes, 'x')) == PasteConcern::None);
        CHECK(concern(std::string(RiskyPasteBytes + 1, 'x')) == PasteConcern::Large);
    }
}

TEST_CASE("PastePolicy.large is what every release before the setting did", "[pastepolicy]")
{
    auto const concern = [](PasteSource source, std::string const& text) {
        return pasteConcernOf(ConfirmPaste::Large, source, PastedLines::RunAtOnce, text);
    };
    CHECK(concern(PasteSource::Clipboard, "a\nb\n") == PasteConcern::None);
    CHECK(concern(PasteSource::Clipboard, std::string(LargePasteBytes, 'x')) == PasteConcern::None);
    CHECK(concern(PasteSource::Clipboard, std::string(LargePasteBytes + 1, 'x')) == PasteConcern::Large);
    CHECK(concern(PasteSource::Selection, std::string(LargePasteBytes + 1, 'x')) == PasteConcern::None);
}

TEST_CASE("PastePolicy.never asks nothing", "[pastepolicy]")
{
    CHECK(pasteConcernOf(ConfirmPaste::Never,
                         PasteSource::Clipboard,
                         PastedLines::RunAtOnce,
                         std::string(LargePasteBytes + 1, '\n'))
          == PasteConcern::None);
}
