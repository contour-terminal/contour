// SPDX-License-Identifier: Apache-2.0
#include <crispy/ASCII.hpp>

#include <catch2/catch_test_macros.hpp>

using crispy::ascii::equalsIgnoringCase;
using crispy::ascii::fold;
using crispy::ascii::isLetter;
using crispy::ascii::upper;

static_assert(isLetter('a') && isLetter('z') && isLetter('A') && isLetter('Z'));
static_assert(!isLetter('@') && !isLetter('[') && !isLetter('`') && !isLetter('{'));
static_assert(!isLetter('0') && !isLetter('\xc3'));
static_assert(upper('a') == 'A' && upper('z') == 'Z' && upper('A') == 'A');
static_assert(upper('{') == '{' && upper('\xa4') == '\xa4');
static_assert(fold('A') == 'a' && fold('Z') == 'z' && fold('a') == 'a');
static_assert(fold('@') == '@' && fold('\x84') == '\x84');

TEST_CASE("ASCII: only ASCII letters fold", "[crispy]")
{
    CHECK(equalsIgnoringCase("Git_Dir", "GIT_DIR"));
    CHECK(equalsIgnoringCase("", ""));
    CHECK_FALSE(equalsIgnoringCase("PATH", "PATHS"));
    CHECK_FALSE(equalsIgnoringCase("a@", "a`"));
    CHECK_FALSE(equalsIgnoringCase("\xc3\x84", "\xc3\xa4")); // Ä and ä
}
