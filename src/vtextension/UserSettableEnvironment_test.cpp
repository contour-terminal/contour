// SPDX-License-Identifier: Apache-2.0
#include <vtpty/PathStyle.hpp>

#include <core/Utils.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <vtextension/SettableEnvironment.hpp>
#include <vtextension/UserSettableEnvironment.hpp>

using vtextension::EnvironmentSet;
using vtextension::SetVariableDecl;
using vtextension::UserValueFault;
using vtextension::UserValueShape;

namespace
{

/// @return What Contour's daemon probe declares (`env-set-var`): the variables the rows below are named
/// after.
[[nodiscard]] std::vector<SetVariableDecl> probeDeclarations()
{
    return {
        { .name = "CLAUDE_CONFIG_DIR", .shape = UserValueShape::AbsolutePath },
        { .name = "COPILOT_HOME", .shape = UserValueShape::AbsolutePath },
        { .name = "ANTHROPIC_BASE_URL", .shape = UserValueShape::LocalOrSecureUrl },
        { .name = "HTTPS_PROXY", .shape = UserValueShape::ProxyUrl },
        { .name = "HTTP_PROXY", .shape = UserValueShape::ProxyUrl },
        { .name = "NO_PROXY", .shape = UserValueShape::HostList },
    };
}

/// @return The shape probeDeclarations() gives @p name, which it must declare.
[[nodiscard]] UserValueShape shapeOf(std::string_view name)
{
    auto const declared = probeDeclarations();
    auto const found = std::ranges::find(declared, name, &SetVariableDecl::name);
    REQUIRE(found != declared.end());
    return found->shape;
}

/// normalisedUserValue() for a variable of probeDeclarations().
[[nodiscard]] std::expected<std::string, UserValueFault> normalised(std::string_view name,
                                                                    std::string_view value,
                                                                    std::string_view home,
                                                                    vtpty::PathStyle style)
{
    return vtextension::normalisedUserValue(shapeOf(name), value, home, style);
}

/// @return The list the contract's README carries between its markers, generated from the tables: a line per
///         row of ForbiddenSetRows, then the names of InheritanceRules and of SettableVariables. A prefix
///         ends in `*`.
[[nodiscard]] std::string forbiddenSetVariablesList()
{
    auto const spelled = [](std::string_view name, bool isPrefix) {
        return std::format("`{}{}`", name, isPrefix ? "*" : "");
    };
    auto text = std::string {};
    for (auto const& row: vtextension::ForbiddenSetRows)
    {
        text += std::format("{}- {}: ", text.empty() ? "" : "\n", row.why);
        for (auto const& [index, name]: core::views::enumerate(row.names))
            text += std::format(
                "{}{}", index == 0 ? "" : ", ", spelled(name, row.match == vtextension::NameMatch::Prefix));
    }
    auto const joined = [](auto const& names) {
        auto list = std::string {};
        for (auto const& name: names)
            list += std::format("{}{}", list.empty() ? "" : ", ", name);
        return list;
    };
    text += std::format("\n- what a command's inheritance rules decide (`InheritanceRules`): {}",
                        joined(vtextension::InheritanceRules | std::views::transform([&](auto const& rule) {
                                   return spelled(rule.name, rule.match == vtextension::NameMatch::Prefix);
                               })));
    text += std::format("\n- what a manifest sets itself (`SettableVariables`): {}",
                        joined(vtextension::SettableVariables | std::views::transform([&](auto const& row) {
                                   return spelled(row.name, row.shape == vtextension::SettableName::Indexed);
                               })));
    return text + "\n";
}

} // namespace

TEST_CASE("UserSettableEnvironment: no manifest may declare a variable the host keeps for itself",
          "[vtextension][settable][user]")
{
    // withSetEnvironment() appends a set's entries to a template's own, and nothing decides between two
    // entries of one name: refusing every SettableVariables name for a set is what keeps that from arising.
    for (auto const& literal: vtextension::SettableVariables)
    {
        CAPTURE(literal.name);
        CHECK(vtextension::isForbiddenSetVariable(literal.shape == vtextension::SettableName::Exact
                                                      ? std::string { literal.name }
                                                      : std::string { literal.name } + "7"));
    }
    // What a command's inheritance decides is the host's, kept or withheld alike.
    for (auto const& rule: vtextension::InheritanceRules)
    {
        CAPTURE(rule.name);
        CHECK(vtextension::isForbiddenSetVariable(rule.name));
    }
    // Every exact name, in either case; every family, any member of it, in either case.
    auto const lower = [](std::string_view name) {
        auto folded = std::string { name };
        std::ranges::transform(folded, folded.begin(), [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        });
        return folded;
    };
    for (auto const& row: vtextension::ForbiddenSetRows)
    {
        CAPTURE(row.why);
        CHECK_FALSE(row.why.empty());
        CHECK_FALSE(row.names.empty());
        for (auto const name: row.names)
        {
            CAPTURE(name);
            CHECK(vtextension::isForbiddenSetVariable(name));
            CHECK(vtextension::isForbiddenSetVariable(lower(name)));
            if (row.match == vtextension::NameMatch::Prefix)
            {
                CHECK(vtextension::isForbiddenSetVariable(std::string { name } + "ANYTHING"));
                CHECK(vtextension::isForbiddenSetVariable(lower(std::string { name } + "anything")));
            }
        }
    }
    // A member of each family the review named, as an extension would spell it, in mixed case too.
    for (auto const* name: { "SSH_AUTH_SOCK",
                             "Ssh_AskPass",
                             "GIT_SSL_NO_VERIFY",
                             "git_ssl_cainfo",
                             "XDG_DATA_DIRS",
                             "xdg_data_home",
                             "XDG_CONFIG_HOME",
                             "SSL_CERT_FILE",
                             "ssl_cert_dir",
                             "CURL_CA_BUNDLE",
                             "Requests_CA_Bundle",
                             "NODE_EXTRA_CA_CERTS",
                             "NODE_TLS_REJECT_UNAUTHORIZED",
                             "node_tls_reject_unauthorized",
                             "PYTHONPATH",
                             "pythonstartup",
                             "LUA_PATH",
                             "RUSTC_WRAPPER",
                             "RUSTFLAGS",
                             "CARGO_HOME",
                             "NPM_CONFIG_PREFIX",
                             "GOFLAGS",
                             "goproxy",
                             "PS0",
                             "ps1",
                             "PS2",
                             "PS4",
                             "PERL5OPT",
                             "RUBYOPT",
                             "NODE_OPTIONS",
                             "JAVA_TOOL_OPTIONS",
                             "_JAVA_OPTIONS",
                             "DOTNET_STARTUP_HOOKS",
                             "BASH_FUNC_ls%%",
                             "LD_PRELOAD",
                             "Dyld_Insert_Libraries",
                             "GH_CONFIG_DIR",
                             "glab_config_dir",
                             "contour_socket",
                             "path",
                             "OPENSSL_CONF",
                             "openssl_modules",
                             "OPENSSL_ENGINES",
                             "GRADLE_USER_HOME",
                             "GRADLE_OPTS",
                             "RUSTUP_HOME",
                             "RUSTUP_TOOLCHAIN",
                             "JAVA_HOME",
                             "GEM_HOME",
                             "GEM_PATH",
                             "KUBECONFIG",
                             "AWS_CONFIG_FILE",
                             "GNUPGHOME",
                             "PIP_INDEX_URL",
                             "pip_extra_index_url",
                             "UV_INDEX_URL",
                             "COR_ENABLE_PROFILING",
                             "COR_PROFILER",
                             "COR_PROFILER_PATH",
                             "COR_PROFILER_PATH_64",
                             "CORECLR_ENABLE_PROFILING",
                             "CORECLR_PROFILER_PATH",
                             "PSModulePath",
                             "PSMODULEPATH",
                             "psmodulepath",
                             "SUDO_ASKPASS",
                             "sudo_askpass" })
    {
        CAPTURE(name);
        CHECK(vtextension::isForbiddenSetVariable(name));
    }
    // What the daemon probe declares is not the host's.
    for (auto const& variable: probeDeclarations())
    {
        CAPTURE(variable.name);
        CHECK_FALSE(vtextension::isForbiddenSetVariable(variable.name));
    }
    // The Go toolchain's variables are refused by name, so a name that merely starts with GO is not.
    CHECK(vtextension::isForbiddenSetVariable("GOFLAGS"));
    CHECK(vtextension::isForbiddenSetVariable("CGO_LDFLAGS"));
    CHECK_FALSE(vtextension::isForbiddenSetVariable("GOOGLE_APPLICATION_CREDENTIALS"));
    // A name that merely starts like an exact row is not that row.
    CHECK_FALSE(vtextension::isForbiddenSetVariable("PATHS_EXTRA"));
    CHECK_FALSE(vtextension::isForbiddenSetVariable("HOMEBREW_PREFIX"));
    // A family is its tool's own prefix, not every name that merely starts with its letters.
    CHECK_FALSE(vtextension::isForbiddenSetVariable("PIPELINE_ID"));
    CHECK_FALSE(vtextension::isForbiddenSetVariable("UVICORN_PORT"));
    CHECK_FALSE(vtextension::isForbiddenSetVariable("GEMINI_API_KEY"));
    CHECK_FALSE(vtextension::isForbiddenSetVariable("CORPUS_DIR"));
}

TEST_CASE("UserSettableEnvironment: the contract lists every variable the host keeps for itself",
          "[vtextension][settable][user][contract]")
{
    // The list in the contract's README is the table's: generated, and compared here.
    auto file = std::ifstream { std::filesystem::path { VTEXTENSION_CONTRACT_DIR } / "README.md" };
    REQUIRE(file.good());
    auto const readme = std::string { std::istreambuf_iterator<char> { file }, {} };
    constexpr auto Begin = std::string_view { "<!-- forbidden-set-variables: generated, do not edit -->\n" };
    constexpr auto End = std::string_view { "<!-- /forbidden-set-variables -->" };
    auto const begin = readme.find(Begin);
    auto const end = readme.find(End);
    REQUIRE(begin != std::string::npos);
    REQUIRE(end != std::string::npos);
    auto const listed = readme.substr(begin + Begin.size(), end - begin - Begin.size());
    INFO("expected between the markers:\n" << forbiddenSetVariablesList());
    CHECK(listed == forbiddenSetVariablesList());
}

TEST_CASE("UserSettableEnvironment: values are normalised or refused by their row's shape",
          "[vtextension][settable][user]")
{
    using vtpty::PathStyle;
    struct Row
    {
        std::string_view name, value, home;
        PathStyle style;
        std::expected<std::string, UserValueFault> expected;
    };
    auto const rows = std::array {
        Row { "CLAUDE_CONFIG_DIR", "~/.claude-work", "/home/u", PathStyle::Posix, "/home/u/.claude-work" },
        Row { "CLAUDE_CONFIG_DIR",
              "C:/Users/me/.claude-work",
              R"(C:\Users\me)",
              PathStyle::Windows,
              R"(C:\Users\me\.claude-work)" },
        Row { "COPILOT_HOME",
              R"(~\.copilot-work)",
              R"(C:\Users\me)",
              PathStyle::Windows,
              R"(C:\Users\me\.copilot-work)" },
        Row { "CLAUDE_CONFIG_DIR",
              ".claude-work",
              "/home/u",
              PathStyle::Posix,
              std::unexpected(UserValueFault::NotAbsolutePath) },
        Row { "CLAUDE_CONFIG_DIR",
              "~/.claude-work",
              "",
              PathStyle::Posix,
              std::unexpected(UserValueFault::NotAbsolutePath) },
        Row { "ANTHROPIC_BASE_URL",
              "https://llm.example.com/v1",
              "",
              PathStyle::Posix,
              "https://llm.example.com/v1" },
        Row { "ANTHROPIC_BASE_URL", "http://localhost:8080", "", PathStyle::Posix, "http://localhost:8080" },
        Row { "ANTHROPIC_BASE_URL",
              "http://127.0.0.1:4000/x",
              "",
              PathStyle::Posix,
              "http://127.0.0.1:4000/x" },
        Row { "ANTHROPIC_BASE_URL", "http://[::1]:4000", "", PathStyle::Posix, "http://[::1]:4000" },
        Row { "ANTHROPIC_BASE_URL",
              "http://llm.example.com",
              "",
              PathStyle::Posix,
              std::unexpected(UserValueFault::NotAllowedUrl) },
        Row { "ANTHROPIC_BASE_URL",
              "https://me:pw@llm.example.com",
              "",
              PathStyle::Posix,
              std::unexpected(UserValueFault::NotAllowedUrl) },
        Row { "ANTHROPIC_BASE_URL",
              "https://",
              "",
              PathStyle::Posix,
              std::unexpected(UserValueFault::NotAllowedUrl) },
        Row { "HTTPS_PROXY",
              "http://proxy.example.com:3128",
              "",
              PathStyle::Posix,
              "http://proxy.example.com:3128" },
        Row { "HTTP_PROXY", "socks5://127.0.0.1:1080", "", PathStyle::Posix, "socks5://127.0.0.1:1080" },
        Row { "HTTPS_PROXY",
              "proxy.example.com:3128",
              "",
              PathStyle::Posix,
              std::unexpected(UserValueFault::NotUrl) },
        Row { "HTTPS_PROXY",
              "http://u:p@proxy.example.com",
              "",
              PathStyle::Posix,
              std::unexpected(UserValueFault::NotUrl) },
        Row { "HTTPS_PROXY",
              "http://proxy example",
              "",
              PathStyle::Posix,
              std::unexpected(UserValueFault::NotUrl) },
        Row { "NO_PROXY",
              "localhost, .example.com,10.0.0.0/8",
              "",
              PathStyle::Posix,
              "localhost,.example.com,10.0.0.0/8" },
        Row { "NO_PROXY", "*", "", PathStyle::Posix, "*" },
        Row { "NO_PROXY", "a,,b", "", PathStyle::Posix, std::unexpected(UserValueFault::NotHostList) },
        Row { "NO_PROXY", "a;b", "", PathStyle::Posix, std::unexpected(UserValueFault::NotHostList) },
    };
    for (auto const& row: rows)
    {
        CAPTURE(row.name, row.value);
        CHECK(normalised(row.name, row.value, row.home, row.style) == row.expected);
    }
    CHECK(vtextension::isNormalisedUserValue(UserValueShape::HostList, "a,b", vtpty::PathStyle::Posix));
    CHECK_FALSE(
        vtextension::isNormalisedUserValue(UserValueShape::HostList, "a, b", vtpty::PathStyle::Posix));
    CHECK_FALSE(
        vtextension::isNormalisedUserValue(UserValueShape::AbsolutePath, "~/x", vtpty::PathStyle::Posix));
}

TEST_CASE("UserSettableEnvironment: a set keeps what may be set and reports the rest",
          "[vtextension][settable][user]")
{
    auto const sets = std::vector {
        EnvironmentSet { .name = "work",
                         .variables = { { "CLAUDE_CONFIG_DIR", "~/.claude-work" },
                                        { "PATH", "/bin" },
                                        { "claude_config_dir", "/x" } } },
        EnvironmentSet { .name = "empty", .variables = { { "HTTPS_PROXY", "nope" } } },
        EnvironmentSet { .name = "bad\tname", .variables = { { "CLAUDE_CONFIG_DIR", "~/.claude-bad" } } },
    };
    auto const checked =
        vtextension::checkEnvironmentSets(sets, probeDeclarations(), "/home/u", vtpty::PathStyle::Posix);
    // A name that is no ArgumentKind::Name would break the grant digest's framing: the set is dropped.
    CHECK(checked.refusedSets == std::vector { std::string { "bad\tname" } });
    REQUIRE(checked.sets.size() == 2);
    CHECK(checked.sets[0]
          == EnvironmentSet { .name = "work",
                              .variables = { { "CLAUDE_CONFIG_DIR", "/home/u/.claude-work" } } });
    CHECK(checked.sets[1].name == "empty");
    CHECK(checked.sets[1].variables.empty());
    // What the manifest does not declare is not taken, a name of another case included.
    REQUIRE(checked.problems.size() == 3);
    CHECK(checked.problems[0].set == "work");
    CHECK(checked.problems[0].variable == "PATH");
    CHECK(checked.problems[0].fault == UserValueFault::NotSettable);
    CHECK(checked.problems[1].variable == "claude_config_dir");
    CHECK(checked.problems[1].fault == UserValueFault::NotSettable);
    CHECK(checked.problems[2].fault == UserValueFault::NotUrl);
    // A manifest that declares none takes nothing from any set.
    auto const none = vtextension::checkEnvironmentSets(sets, {}, "/home/u", vtpty::PathStyle::Posix);
    REQUIRE(none.sets.size() == 2);
    CHECK(none.sets[0].variables.empty());
}

TEST_CASE("UserSettableEnvironment: every shape has a word, and every fault a text", "[vtextension][user]")
{
    for (auto const& [shape, word]: vtextension::UserValueShapeNames)
    {
        CAPTURE(word);
        CHECK(vtextension::userValueShapeOf(word) == shape);
        CHECK(vtextension::userValueShapeWord(shape) == word);
    }
    CHECK_FALSE(vtextension::userValueShapeOf("secret").has_value());
    for (auto const& row: vtextension::UserValueFaultTexts)
        CHECK_FALSE(vtextension::userValueFaultText(row.fault).empty());
    CHECK(vtextension::userValueFaultText(UserValueFault::NotUrl)
          == "is not an http, https or socks5 URL without credentials");
}

TEST_CASE("UserSettableEnvironment: a value over the length limit is refused", "[vtextension][user]")
{
    auto const longHosts = std::string(vtextension::MaxUserValueBytes + 1U, 'a');
    CHECK(normalised("NO_PROXY", longHosts, "", vtpty::PathStyle::Posix)
          == std::unexpected(UserValueFault::NotHostList));
    auto const longUrl = "https://" + std::string(vtextension::MaxUserValueBytes, 'a');
    CHECK(normalised("ANTHROPIC_BASE_URL", longUrl, "", vtpty::PathStyle::Posix)
          == std::unexpected(UserValueFault::NotAllowedUrl));
}

TEST_CASE(
    "UserSettableEnvironment: an absolute path is bounded, and a control byte is refused on every platform",
    "[vtextension][user]")
{
    using vtpty::PathStyle;
    auto const exact = "/" + std::string(vtextension::MaxUserValueBytes - 1U, 'a');
    auto const over = "/" + std::string(vtextension::MaxUserValueBytes, 'a');
    CHECK(normalised("CLAUDE_CONFIG_DIR", exact, "", PathStyle::Posix) == exact);
    CHECK(normalised("CLAUDE_CONFIG_DIR", over, "", PathStyle::Posix)
          == std::unexpected(UserValueFault::NotAbsolutePath));
    auto const windowsOver = "C:\\" + std::string(vtextension::MaxUserValueBytes - 2U, 'a');
    CHECK(normalised("COPILOT_HOME", windowsOver, "", PathStyle::Windows)
          == std::unexpected(UserValueFault::NotAbsolutePath));

    auto const controls =
        std::array<std::string, 5> { "/x\ny", "/x\ty", std::string("/x\0y", 4), "/x\x7f", "/x\r" };
    for (auto const& value: controls)
    {
        CAPTURE(value);
        CHECK(normalised("CLAUDE_CONFIG_DIR", value, "", PathStyle::Posix)
              == std::unexpected(UserValueFault::NotAbsolutePath));
    }
    CHECK(normalised("COPILOT_HOME", "C:\\x\r", "", PathStyle::Windows)
          == std::unexpected(UserValueFault::NotAbsolutePath));
}

TEST_CASE("UserSettableEnvironment: URL shapes are judged at their edges", "[vtextension][user]")
{
    using vtpty::PathStyle;
    struct Row
    {
        std::string_view name, value;
        std::expected<std::string, UserValueFault> expected;
    };
    auto const rows = std::array {
        Row {
            "ANTHROPIC_BASE_URL", "HTTPS://llm.example.com", std::unexpected(UserValueFault::NotAllowedUrl) },
        Row { "ANTHROPIC_BASE_URL", "https://llm.example.com/", "https://llm.example.com/" },
        Row { "ANTHROPIC_BASE_URL", "https://[::1]:443", "https://[::1]:443" },
        Row { "ANTHROPIC_BASE_URL", "http://localhost", "http://localhost" },
        Row { "ANTHROPIC_BASE_URL", "http://localhost:8080/", "http://localhost:8080/" },
        Row { "ANTHROPIC_BASE_URL",
              "http://localhost.example.com",
              std::unexpected(UserValueFault::NotAllowedUrl) },
        Row { "ANTHROPIC_BASE_URL", "http://127.0.0.1:", std::unexpected(UserValueFault::NotAllowedUrl) },
        Row { "ANTHROPIC_BASE_URL", "http://[::1", std::unexpected(UserValueFault::NotAllowedUrl) },
        Row { "ANTHROPIC_BASE_URL", "https://[]", std::unexpected(UserValueFault::NotAllowedUrl) },
        Row { "ANTHROPIC_BASE_URL", "https://a\x01", std::unexpected(UserValueFault::NotAllowedUrl) },
        Row { "ANTHROPIC_BASE_URL", "https://llm example", std::unexpected(UserValueFault::NotAllowedUrl) },
        Row { "ANTHROPIC_BASE_URL", "ftp://llm.example.com", std::unexpected(UserValueFault::NotAllowedUrl) },
        Row { "HTTPS_PROXY", "socks5h://proxy.example.com:1080", "socks5h://proxy.example.com:1080" },
        Row { "HTTP_PROXY", "http://localhost", "http://localhost" },
        Row { "HTTPS_PROXY", "ftp://proxy.example.com", std::unexpected(UserValueFault::NotUrl) },
        Row { "HTTPS_PROXY", "HTTP://proxy.example.com", std::unexpected(UserValueFault::NotUrl) },
        Row { "HTTPS_PROXY", "https://[]", std::unexpected(UserValueFault::NotUrl) },
        Row { "HTTPS_PROXY", "http://a\x7f", std::unexpected(UserValueFault::NotUrl) },
    };
    for (auto const& row: rows)
    {
        CAPTURE(row.name, row.value);
        CHECK(normalised(row.name, row.value, "", PathStyle::Posix) == row.expected);
    }
}

TEST_CASE("UserSettableEnvironment: a URL is bounded at exactly MaxUserValueBytes", "[vtextension][user]")
{
    using vtpty::PathStyle;
    auto const limit = vtextension::MaxUserValueBytes;
    auto const exact = "https://" + std::string(limit - 8U, 'a');
    auto const over = "https://" + std::string(limit - 7U, 'a');
    CHECK(normalised("ANTHROPIC_BASE_URL", exact, "", PathStyle::Posix) == exact);
    CHECK(normalised("ANTHROPIC_BASE_URL", over, "", PathStyle::Posix)
          == std::unexpected(UserValueFault::NotAllowedUrl));

    auto const proxyExact = "http://" + std::string(limit - 7U, 'a');
    auto const proxyOver = "http://" + std::string(limit - 6U, 'a');
    CHECK(normalised("HTTPS_PROXY", proxyExact, "", PathStyle::Posix) == proxyExact);
    CHECK(normalised("HTTPS_PROXY", proxyOver, "", PathStyle::Posix)
          == std::unexpected(UserValueFault::NotUrl));
}

TEST_CASE("UserSettableEnvironment: a host list is trimmed, and refused when empty or malformed",
          "[vtextension][user]")
{
    using vtpty::PathStyle;
    struct Row
    {
        std::string_view value;
        std::expected<std::string, UserValueFault> expected;
    };
    auto const rows = std::array {
        Row { "", std::unexpected(UserValueFault::NotHostList) },
        Row { "a,", std::unexpected(UserValueFault::NotHostList) },
        Row { " ", std::unexpected(UserValueFault::NotHostList) },
        Row { " a , b ", "a,b" },
        Row { "*.example.com", std::unexpected(UserValueFault::NotHostList) },
        Row { "a b", std::unexpected(UserValueFault::NotHostList) },
        Row { "[::1],10.0.0.0/8", "[::1],10.0.0.0/8" },
    };
    for (auto const& row: rows)
    {
        CAPTURE(row.value);
        CHECK(normalised("NO_PROXY", row.value, "", PathStyle::Posix) == row.expected);
    }
    auto const exact = std::string(vtextension::MaxUserValueBytes, 'a');
    auto const over = std::string(vtextension::MaxUserValueBytes + 1U, 'a');
    CHECK(normalised("NO_PROXY", exact, "", PathStyle::Posix) == exact);
    CHECK(normalised("NO_PROXY", over, "", PathStyle::Posix) == std::unexpected(UserValueFault::NotHostList));
}
