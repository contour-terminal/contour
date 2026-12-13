// SPDX-License-Identifier: Apache-2.0
#include <vtpty/NameGrammar.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>

TEST_CASE("a name is a letter or digit, then letters, digits, '.', '_' or '-', at most 64 bytes",
          "[vtpty][namegrammar]")
{
    for (auto const name: { "origin", "claude-opus-5-5", "a.b_c-d", "9lives", "A", "z" })
    {
        CAPTURE(name);
        CHECK(vtpty::isName(name));
    }
    for (auto const name: { "", "-x", ".hidden", "_x", "a/b", "a b", "ext::sh", "caf\u00e9", "a\n" })
    {
        CAPTURE(name);
        CHECK_FALSE(vtpty::isName(name));
    }
    CHECK(vtpty::isName(std::string(vtpty::MaxNameBytes, 'n')));
    CHECK_FALSE(vtpty::isName(std::string(vtpty::MaxNameBytes + 1, 'n')));
}

TEST_CASE("a word takes the punctuation it is given after its first character only", "[vtpty][namegrammar]")
{
    CHECK(vtpty::isWord("a/b", 8, "/"));
    CHECK_FALSE(vtpty::isWord("/ab", 8, "/"));
    CHECK_FALSE(vtpty::isWord("a-b", 8, "/"));
    CHECK_FALSE(vtpty::isWord("abcd", 3, "/"));
}

TEST_CASE("an environment variable's name does not start with a digit and holds no '-'",
          "[vtpty][namegrammar]")
{
    for (auto const name: { "A", "_", "_9", "PATH", "http_proxy", "A1b2" })
    {
        CAPTURE(name);
        CHECK(vtpty::isEnvironmentVariableName(name));
    }
    for (auto const name: { "", "9A", "A-B", "A B", "A=B", "a.b", "caf\u00e9" })
    {
        CAPTURE(name);
        CHECK_FALSE(vtpty::isEnvironmentVariableName(name));
    }
}
