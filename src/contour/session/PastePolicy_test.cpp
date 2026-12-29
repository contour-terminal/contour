// SPDX-License-Identifier: Apache-2.0
#include <contour/session/PastePolicy.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace contour::session;
using contour::config::ConfirmPaste;
using enum PasteConcern;

TEST_CASE("PastePolicy.risky asks about what the program would act on, the gravest first", "[pastepolicy]")
{
    auto const check = [](std::string const& text, PasteConcern unbracketed, PasteConcern bracketed) {
        INFO(text);
        for (auto const source: { PasteSource::Clipboard, PasteSource::Selection })
        {
            CHECK(pasteConcernOf(ConfirmPaste::Risky, source, PastedLines::RunAtOnce, text) == unbracketed);
            CHECK(pasteConcernOf(ConfirmPaste::Risky, source, PastedLines::Held, text) == bracketed);
        }
    };
    check("ls", None, None);
    check("ls\n", RunsLines, None);
    check("ls\r", RunsLines, None);
    // Ctrl+O runs a line in bash, Escape starts a key's sequence, DEL is Backspace, U+009B is CSI.
    for (auto const* const text: { "ls\x0F", "\033[A", "ls\x7F", "a\xC2\x9B" })
        check(text, SendsKeys, None);
    // A tab is text; U+00A0 and U+00DB share a byte each with a C1 control.
    for (auto const* const text: { "a\tb", "a\xC2\xA0", "\xC3\x9B" })
        check(text, None, None);
    check("\033\n", RunsLines, None);
    check(std::string(RiskyPasteBytes, 'x'), None, None);
    check(std::string(RiskyPasteBytes + 1, 'x'), Large, Large);
    check(std::string(RiskyPasteBytes, 'x') + "\033", SendsKeys, Large);
}

TEST_CASE("PastePolicy.large is what every release before the setting did, and never asks nothing",
          "[pastepolicy]")
{
    auto const concern = [](ConfirmPaste policy, PasteSource source, std::string const& text) {
        return pasteConcernOf(policy, source, PastedLines::RunAtOnce, text);
    };
    auto const tooLarge = std::string(LargePasteBytes + 1, '\n');
    CHECK(concern(ConfirmPaste::Large, PasteSource::Clipboard, std::string(LargePasteBytes, '\n')) == None);
    CHECK(concern(ConfirmPaste::Large, PasteSource::Clipboard, tooLarge) == Large);
    CHECK(concern(ConfirmPaste::Large, PasteSource::Selection, tooLarge) == None);
    CHECK(concern(ConfirmPaste::Never, PasteSource::Clipboard, tooLarge) == None);
}
