// SPDX-License-Identifier: Apache-2.0
#include <contour/config/Config.hpp>
#include <contour/config/ConfigReader.hpp>
#include <contour/config/DaemonExtensionConfig.hpp>
#include <contour/test/CoreFixtures.hpp>

#include <core/log/LogSink.hpp>

#include <yaml-cpp/yaml.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <chrono>
#include <expected>
#include <format>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <vthost/SessionSettings.hpp>
#ifdef CONTOUR_EXTENSIONS
    #include <vtpty/PathStyle.hpp>

    #include <vtextension/ArgumentKind.hpp>
#endif

using contour::config::DaemonEnvironmentSet;
using contour::config::DaemonExtensionAutostart;
using contour::config::DaemonExtensionProgram;
using contour::config::DaemonMode;
using contour::config::YamlToJsonError;
using contour::test::loadConfigFromYaml;

TEST_CASE("a key that is no text costs only itself, not the load", "[config][daemon][complexkey]")
{
    // The load compares the file's entries with the defaults' by their dotted names: a key that is no text
    // (`? [a] : x`) names none, and reading it as one must not throw out of loadConfig().
    auto const config = loadConfigFromYaml("? [a, b]\n"
                                           ": x\n"
                                           "daemon:\n"
                                           "  ? [c]\n"
                                           "  : y\n"
                                           "  mode: required\n");
    CHECK(config.daemon.value().mode == DaemonMode::Required);
}

TEST_CASE("daemon section defaults", "[config][daemon]")
{
    auto const config = contour::config::Config {};
    CHECK(config.daemon.value().mode == DaemonMode::Auto);
    CHECK(config.daemon.value().socket.empty());
    CHECK(config.daemon.value().sizePolicy == vthost::ClientSizePolicy::Latest);
    CHECK_FALSE(config.daemon.value().historyLimit.has_value());
}

TEST_CASE("daemon section parses every key", "[config][daemon]")
{
    auto const config =
        loadConfigFromYaml("daemon:\n  mode: required\n  socket: /tmp/x\n  size_policy: smallest\n  "
                           "history_limit: -1\n");
    CHECK(config.daemon.value().mode == DaemonMode::Required);
    CHECK(config.daemon.value().socket == "/tmp/x");
    CHECK(config.daemon.value().sizePolicy == vthost::ClientSizePolicy::Smallest);
    CHECK(config.daemon.value().historyLimit == vtbackend::MaxHistoryLineCount { vtbackend::Infinite {} });
}

TEST_CASE("daemon.history_limit takes a line count", "[config][daemon]")
{
    auto const config = loadConfigFromYaml("daemon:\n  history_limit: 250\n");
    CHECK(config.daemon.value().historyLimit == vtbackend::MaxHistoryLineCount { vtbackend::LineCount(250) });
}

TEST_CASE("an unknown daemon.mode keeps the default", "[config][daemon]")
{
    auto const config = loadConfigFromYaml("daemon:\n  mode: sometimes\n  size_policy: biggest\n");
    CHECK(config.daemon.value().mode == DaemonMode::Auto);
    CHECK(config.daemon.value().sizePolicy == vthost::ClientSizePolicy::Latest);
}

TEST_CASE("every daemon mode name parses to its mode", "[config][daemon]")
{
    for (auto const& [name, mode]: contour::config::DaemonModeNames)
    {
        auto const config = loadConfigFromYaml(std::format("daemon:\n  mode: {}\n", name));
        CHECK(config.daemon.value().mode == mode);
    }
}

TEST_CASE("the daemon's default scrollback is the in-process default", "[config][daemon]")
{
    CHECK(contour::config::HistoryConfig {}.maxHistoryLineCount
          == vtbackend::MaxHistoryLineCount { vtbackend::LineCount(vthost::DefaultSessionHistoryLineCount) });
}

TEST_CASE("Config: daemon.restore defaults", "[config][daemon]")
{
    auto const config = contour::config::Config {};
    auto const& c = config.daemon.value().restore;
    CHECK(c.scrollback);
    CHECK(c.scrollbackLines == 1000);
    CHECK(c.rerunPrograms.empty());
    CHECK(c.interval == std::chrono::seconds { 30 });
}

TEST_CASE("Config: daemon.restore reads every key", "[config][daemon]")
{
    auto const config =
        loadConfigFromYaml("daemon:\n  restore:\n    scrollback: false\n    scrollback_lines: 200\n"
                           "    rerun_programs: [vim, htop]\n    interval: 60\n");
    auto const& c = config.daemon.value().restore;
    CHECK_FALSE(c.scrollback);
    CHECK(c.scrollbackLines == 200);
    CHECK(c.rerunPrograms == std::vector<std::string> { "vim", "htop" });
    CHECK(c.interval == std::chrono::seconds { 60 });
}

TEST_CASE("Config: daemon.restore clamps out-of-range values", "[config][daemon]")
{
    auto const config =
        loadConfigFromYaml("daemon:\n  restore:\n    interval: 1\n    scrollback_lines: 999999\n");
    auto const& c = config.daemon.value().restore;
    CHECK(c.interval == contour::config::MinRestoreInterval);
    CHECK(c.scrollbackLines == contour::config::MaxRestoreScrollbackLines);
}

TEST_CASE("Config: a malformed daemon.restore value keeps its default and the keys after it",
          "[config][daemon]")
{
    auto const config =
        loadConfigFromYaml("daemon:\n  restore:\n    scrollback_lines: lots\n"
                           "    rerun_programs: vim\n    interval: soon\n  size_policy: smallest\n");
    auto const& c = config.daemon.value().restore;
    CHECK(c.scrollbackLines == 1000);
    CHECK(c.rerunPrograms.empty());
    CHECK(c.interval == std::chrono::seconds { 30 });
    CHECK(config.daemon.value().sizePolicy == vthost::ClientSizePolicy::Smallest);
}

TEST_CASE("daemon.default_cell_pixel_size defaults to the VT340 text cell", "[config][daemon]")
{
    auto const config = contour::config::Config {};
    CHECK(config.daemon.value().defaultCellPixelSize
          == vtbackend::ImageSize { vtbackend::Width(10), vtbackend::Height(20) });
    CHECK(loadConfigFromYaml("daemon:\n  mode: auto\n").daemon.value().defaultCellPixelSize
          == vtbackend::ImageSize { vtbackend::Width(10), vtbackend::Height(20) });
}

TEST_CASE("daemon.default_cell_pixel_size reads width and height", "[config][daemon]")
{
    auto const config = loadConfigFromYaml("daemon:\n  default_cell_pixel_size: { width: 9, height: 18 }\n");
    CHECK(config.daemon.value().defaultCellPixelSize
          == vtbackend::ImageSize { vtbackend::Width(9), vtbackend::Height(18) });
}

TEST_CASE("an invalid daemon.default_cell_pixel_size keeps the default", "[config][daemon]")
{
    auto const* const text = GENERATE(as<char const*>(),
                                      "{ width: 0, height: 18 }",
                                      "{ width: -1, height: 18 }",
                                      "{ width: 9 }",
                                      "{ height: 18 }",
                                      "{ width: 1025, height: 18 }",
                                      "{ width: nine, height: 18 }",
                                      "\"9x18\"");
    CAPTURE(text);
    auto const config = loadConfigFromYaml(std::format("daemon:\n  default_cell_pixel_size: {}\n", text));
    CHECK(config.daemon.value().defaultCellPixelSize
          == vtbackend::ImageSize { vtbackend::Width(10), vtbackend::Height(20) });
}

TEST_CASE("a null daemon.default_cell_pixel_size keeps the default", "[config][daemon]")
{
    auto const* const text = GENERATE(as<char const*>(), "~", "null", "");
    CAPTURE(text);
    auto const config = loadConfigFromYaml(std::format("daemon:\n  default_cell_pixel_size: {}\n", text));
    CHECK(config.daemon.value().defaultCellPixelSize
          == vtbackend::ImageSize { vtbackend::Width(10), vtbackend::Height(20) });
}

TEST_CASE("daemon.keeper.restart_hung is on unless turned off", "[config][daemon]")
{
    CHECK(contour::config::Config {}.daemon.value().keeper.restartHung);
    CHECK(
        loadConfigFromYaml("daemon:\n  keeper:\n    restart_hung: true\n").daemon.value().keeper.restartHung);
    CHECK_FALSE(loadConfigFromYaml("daemon:\n  keeper:\n    restart_hung: false\n")
                    .daemon.value()
                    .keeper.restartHung);
}

TEST_CASE("daemon.keeper's crash-loop numbers are read in whole seconds", "[config][daemon]")
{
    auto const defaults = vthost::keeper::RestartPolicyConfig {};
    auto const config = loadConfigFromYaml("daemon:\n"
                                           "  keeper:\n"
                                           "    give_up_crashes: 3\n"
                                           "    give_up_window: 60\n"
                                           "    backoff_start: 2\n"
                                           "    backoff_cap: 10\n"
                                           "    startup_timeout: 45\n"
                                           "    stop_timeout: 20\n");
    auto const& policy = config.daemon.value().keeper.restartPolicy;
    CHECK(policy.giveUpCrashes == 3);
    CHECK(policy.giveUpWindow == std::chrono::seconds { 60 });
    CHECK(policy.backoffStart == std::chrono::seconds { 2 });
    CHECK(policy.backoffCap == std::chrono::seconds { 10 });
    CHECK(policy.restartStartupBound == std::chrono::seconds { 45 });
    CHECK(policy.daemonExitBound == std::chrono::seconds { 20 });
    // What the keys do not name keeps its default.
    CHECK(policy.quickRepeat == defaults.quickRepeat);
    CHECK(policy.grace == defaults.grace);
}

TEST_CASE("daemon.keeper's crash-loop numbers keep their defaults where unreadable", "[config][daemon]")
{
    auto const defaults = vthost::keeper::RestartPolicyConfig {};
    CHECK(contour::config::Config {}.daemon.value().keeper.restartPolicy.giveUpCrashes
          == defaults.giveUpCrashes);
    auto const config = loadConfigFromYaml("daemon:\n"
                                           "  keeper:\n"
                                           "    give_up_crashes: 0\n"
                                           "    give_up_window: soon\n"
                                           "    startup_timeout: -5\n");
    auto const& policy = config.daemon.value().keeper.restartPolicy;
    CHECK(policy.giveUpCrashes == defaults.giveUpCrashes);
    CHECK(policy.giveUpWindow == defaults.giveUpWindow);
    CHECK(policy.restartStartupBound == defaults.restartStartupBound);
}

TEST_CASE("daemon.keeper.backoff_cap is never below backoff_start", "[config][daemon]")
{
    auto const config = loadConfigFromYaml("daemon:\n  keeper:\n    backoff_start: 40\n    backoff_cap: 5\n");
    auto const& policy = config.daemon.value().keeper.restartPolicy;
    CHECK(policy.backoffStart == std::chrono::seconds { 40 });
    CHECK(policy.backoffCap == std::chrono::seconds { 40 });
}

namespace
{

/// The example extension's configuration, as the user writes it.
constexpr auto ExampleYaml = R"(daemon:
  extensions:
    example:
      autostart: true
      config:
        worktree_root: ~/worktrees
        models: [opus, sonnet, haiku]
        max_agents: 4
        max_agents_per_repo: 2
        poll_every: 2m
        status_board_after: 15m
        finished_retention: 30d
        repos:
          - path: ~/repo/contour
            forge: github
            remote: origin            # default
            base: master              # optional; default: the forge's default branch
            issues:
              - { source: forge, query: "assignee:@me" }
        tasks:                        # one row per task; a new task is a new row
          - { id: fix_ci,         key: f, label: "fix CI",         applies_to: pr,    model: sonnet,
              prompt: "/contour-workflows:fix-ci {url}" }
          - { id: address_review, key: r, label: "address review", applies_to: pr,    model: opus,
              prompt: "/contour-workflows:address-review {url}" }
          - { id: issue,          key: w, label: "work on issue",  applies_to: issue, model: opus,
              prompt: "/contour-workflows:work-issue {url}" }
)";

/// What the example is loaded with.
constexpr auto ExampleJson =
    R"({"worktree_root":"~/worktrees","models":["opus","sonnet","haiku"],"max_agents":4,"max_agents_per_repo":2,"poll_every":"2m","status_board_after":"15m","finished_retention":"30d","repos":[{"path":"~/repo/contour","forge":"github","remote":"origin","base":"master","issues":[{"source":"forge","query":"assignee:@me"}]}],"tasks":[{"id":"fix_ci","key":"f","label":"fix CI","applies_to":"pr","model":"sonnet","prompt":"/contour-workflows:fix-ci {url}"},{"id":"address_review","key":"r","label":"address review","applies_to":"pr","model":"opus","prompt":"/contour-workflows:address-review {url}"},{"id":"issue","key":"w","label":"work on issue","applies_to":"issue","model":"opus","prompt":"/contour-workflows:work-issue {url}"}]})";

} // namespace

TEST_CASE("daemon.extensions round-trips the example extension", "[config][daemon]")
{
    auto const config = loadConfigFromYaml(ExampleYaml);
    REQUIRE(config.daemon.value().extensions.size() == 1);
    auto const& example = config.daemon.value().extensions.front();
    CHECK(example.name == "example");
    CHECK(example.path.empty());
    CHECK(example.autostart == DaemonExtensionAutostart::AtDaemonStart);
    CHECK(example.configJson == ExampleJson);

    SECTION("and through the writer")
    {
        auto const written = contour::config::createString<contour::config::YAMLConfigWriter>(config);
        auto const reread = loadConfigFromYaml(written);
        CHECK(reread.daemon.value().extensions == config.daemon.value().extensions);
    }
}

TEST_CASE("daemon.extensions: an entry's defaults", "[config][daemon]")
{
    auto const config =
        loadConfigFromYaml("daemon:\n  extensions:\n    example:\n    other:\n      path: x.wasm\n");
    REQUIRE(config.daemon.value().extensions.size() == 2);
    auto const& example = config.daemon.value().extensions[0];
    CHECK(example.autostart == DaemonExtensionAutostart::OnDemand);
    CHECK(example.configJson == "{}");
    CHECK(config.daemon.value().extensions[1].path.filename() == "x.wasm");
    CHECK(config.daemon.value().extensions[1].path.is_absolute());
}

namespace
{
#ifdef _WIN32
/// An absolute path on this platform: POSIX ones are not absolute on Windows.
constexpr auto AbsoluteClaudeDir = "C:/opt/claude";
constexpr auto AbsoluteOtherDir = "C:/opt/other";
#else
/// An absolute path on this platform.
constexpr auto AbsoluteClaudeDir = "/opt/claude";
constexpr auto AbsoluteOtherDir = "/opt/other";
#endif
} // namespace

TEST_CASE("daemon.extensions: programs name the executables an extension runs", "[config][daemon]")
{
    auto const config = loadConfigFromYaml(std::format("daemon:\n"
                                                       "  extensions:\n"
                                                       "    example:\n"
                                                       "      programs:\n"
                                                       "        claude: {}/bin/claude\n"
                                                       "        gh: ~/bin/gh\n",
                                                       AbsoluteClaudeDir));
    REQUIRE(config.daemon.value().extensions.size() == 1);
    auto const& programs = config.daemon.value().extensions.front().programs;
    REQUIRE(programs.size() == 2);
    CHECK(programs[0]
          == DaemonExtensionProgram { .name = "claude",
                                      .path = std::format("{}/bin/claude", AbsoluteClaudeDir) });
    CHECK(programs[1].name == "gh");
    // `~/` is the home directory: absolute, and no longer spelled with a tilde.
    CHECK(programs[1].path.is_absolute());
    CHECK(programs[1].path.filename() == "gh");

    SECTION("and through the writer")
    {
        auto const written = contour::config::createString<contour::config::YAMLConfigWriter>(config);
        auto const reread = loadConfigFromYaml(written);
        CHECK(reread.daemon.value().extensions == config.daemon.value().extensions);
    }
}

TEST_CASE("daemon.extensions: a program that names no executable costs only itself", "[config][daemon]")
{
    auto const config =
        loadConfigFromYaml(std::format("daemon:\n"
                                       "  extensions:\n"
                                       "    example:\n"
                                       "      autostart: true\n"
                                       "      programs:\n"
                                       "        bin/claude: {0}\n"      // a path, not a program name
                                       "        relative: bin/claude\n" // found on the PATH it bypasses
                                       "        empty: ''\n"
                                       "        listed: [/a, /b]\n"
                                       "        claude: {0}\n"
                                       "        claude: {1}\n", // the first one stands
                                       AbsoluteClaudeDir,
                                       AbsoluteOtherDir));
    REQUIRE(config.daemon.value().extensions.size() == 1);
    auto const& example = config.daemon.value().extensions.front();
    CHECK(example.autostart == DaemonExtensionAutostart::AtDaemonStart);
    CHECK(example.programs
          == std::vector { DaemonExtensionProgram { .name = "claude", .path = AbsoluteClaudeDir } });

    SECTION("a programs that is no map is ignored, the entry kept")
    {
        auto const list =
            loadConfigFromYaml("daemon:\n  extensions:\n    example:\n      programs: [claude]\n");
        REQUIRE(list.daemon.value().extensions.size() == 1);
        CHECK(list.daemon.value().extensions.front().programs.empty());
    }
}

TEST_CASE("daemon.extensions: env_sets name the variables a worker runs with", "[config][daemon]")
{
    auto const config =
        loadConfigFromYaml("daemon:\n"
                           "  extensions:\n"
                           "    example:\n"
                           "      env_sets:\n"
                           "        claude-work: { CLAUDE_CONFIG_DIR: '~/.claude-work', HTTPS_PROXY: "
                           "'http://proxy.example.com:3128' }\n"
                           "        claude-personal: { CLAUDE_CONFIG_DIR: '~/.claude-personal' }\n");
    auto const& sets = config.daemon.value().extensions.front().environmentSets;
    REQUIRE(sets.size() == 2);
    CHECK(sets[0]
          == DaemonEnvironmentSet { .name = "claude-work",
                                    .variables = { { "CLAUDE_CONFIG_DIR", "~/.claude-work" },
                                                   { "HTTPS_PROXY", "http://proxy.example.com:3128" } } });
    CHECK(sets[1].name == "claude-personal");

    SECTION("and through the writer")
    {
        auto const written = contour::config::createString<contour::config::YAMLConfigWriter>(config);
        CHECK(loadConfigFromYaml(written).daemon.value().extensions == config.daemon.value().extensions);
    }
}

TEST_CASE("daemon.extensions: a malformed set or variable costs only itself", "[config][daemon]")
{
    auto capture = core::log::ScopedCapture { "error" };
    auto const config =
        loadConfigFromYaml("daemon:\n"
                           "  extensions:\n"
                           "    example:\n"
                           "      env_sets:\n"
                           "        'bad name': { CLAUDE_CONFIG_DIR: /x }\n"
                           "        listed: [a, b]\n"
                           "        ok: { 'not-a-var': x, NESTED: { a: b }, CLAUDE_CONFIG_DIR: /x }\n");
    auto const& sets = config.daemon.value().extensions.front().environmentSets;
    REQUIRE(sets.size() == 1);
    CHECK(sets[0] == DaemonEnvironmentSet { .name = "ok", .variables = { { "CLAUDE_CONFIG_DIR", "/x" } } });
    CHECK(capture.text().contains("set 'ok'"));
    CHECK(capture.text().contains("kept without it"));

    SECTION("an env_sets that is no map is ignored, the entry kept")
    {
        auto const list = loadConfigFromYaml("daemon:\n  extensions:\n    example:\n      env_sets: [a]\n");
        REQUIRE(list.daemon.value().extensions.size() == 1);
        CHECK(list.daemon.value().extensions.front().environmentSets.empty());
    }
}

TEST_CASE("daemon.extensions: env_sets errors name the set that is skipped", "[config][daemon]")
{
    auto capture = core::log::ScopedCapture { "error" };
    auto const config = loadConfigFromYaml("daemon:\n"
                                           "  extensions:\n"
                                           "    example:\n"
                                           "      env_sets:\n"
                                           "        'bad name': { CLAUDE_CONFIG_DIR: /x }\n"
                                           "        listed: [a, b]\n");
    CHECK(config.daemon.value().extensions.front().environmentSets.empty());
    CHECK(capture.text().contains("Skipping env set 'bad name' of extension 'example'"));
    CHECK(capture.text().contains("Skipping env set 'listed' of extension 'example'"));
}

TEST_CASE("daemon.extensions: a duplicate set or variable keeps the first", "[config][daemon]")
{
    auto capture = core::log::ScopedCapture { "error" };
    auto const config =
        loadConfigFromYaml("daemon:\n"
                           "  extensions:\n"
                           "    example:\n"
                           "      env_sets:\n"
                           "        dup: { CLAUDE_CONFIG_DIR: /first }\n"
                           "        dup: { CLAUDE_CONFIG_DIR: /second }\n"
                           "        twice: { CLAUDE_CONFIG_DIR: /a, CLAUDE_CONFIG_DIR: /b }\n");
    auto const& sets = config.daemon.value().extensions.front().environmentSets;
    REQUIRE(sets.size() == 2);
    CHECK(sets[0]
          == DaemonEnvironmentSet { .name = "dup", .variables = { { "CLAUDE_CONFIG_DIR", "/first" } } });
    CHECK(sets[1]
          == DaemonEnvironmentSet { .name = "twice", .variables = { { "CLAUDE_CONFIG_DIR", "/a" } } });
    CHECK(capture.text().contains("env set 'dup'"));
    CHECK(capture.text().contains("Skipping variable 'CLAUDE_CONFIG_DIR' of set 'twice'"));
    CHECK(capture.text().contains("the first one stands"));
}

TEST_CASE("daemon.extensions: a null value is refused, an empty text kept", "[config][daemon]")
{
    auto capture = core::log::ScopedCapture { "error" };
    auto const config = loadConfigFromYaml("daemon:\n"
                                           "  extensions:\n"
                                           "    example:\n"
                                           "      env_sets:\n"
                                           "        nulls: { CLAUDE_CONFIG_DIR: , HTTPS_PROXY: ~ }\n"
                                           "        empty: { HTTPS_PROXY: '' }\n");
    auto const& sets = config.daemon.value().extensions.front().environmentSets;
    REQUIRE(sets.size() == 2);
    CHECK(sets[0] == DaemonEnvironmentSet { .name = "nulls", .variables = {} });
    CHECK(sets[1] == DaemonEnvironmentSet { .name = "empty", .variables = { { "HTTPS_PROXY", "" } } });
    CHECK(capture.text().contains("Skipping variable 'CLAUDE_CONFIG_DIR' of set 'nulls'"));
    CHECK(capture.text().contains("its value is not a text"));
}

TEST_CASE("daemon.extensions: an empty env set is written as {}", "[config][daemon]")
{
    auto const config = loadConfigFromYaml("daemon:\n"
                                           "  extensions:\n"
                                           "    example:\n"
                                           "      env_sets:\n"
                                           "        empty: {}\n");
    CHECK(config.daemon.value().extensions.front().environmentSets
          == std::vector { DaemonEnvironmentSet { .name = "empty", .variables = {} } });
    auto const written = contour::config::createString<contour::config::YAMLConfigWriter>(config);
    CHECK(written.contains("'empty': {}"));
    CHECK(loadConfigFromYaml(written).daemon.value().extensions == config.daemon.value().extensions);
}

TEST_CASE("daemon.extensions: a config that has no JSON spelling costs the entry", "[config][daemon]")
{
    auto const config = loadConfigFromYaml(
        "daemon:\n  extensions:\n    bad:\n      config: { x: .inf }\n    good:\n      autostart: maybe\n");
    REQUIRE(config.daemon.value().extensions.size() == 1);
    CHECK(config.daemon.value().extensions[0].name == "good");
    CHECK(config.daemon.value().extensions[0].autostart == DaemonExtensionAutostart::OnDemand);
}

TEST_CASE("yamlToJson", "[config][daemon]")
{
    struct Row
    {
        std::string_view yaml;
        std::expected<std::string, YamlToJsonError> json;
    };
    for (auto const& row: std::array {
             Row { .yaml = R"("4")", .json = R"("4")" },
             Row { .yaml = "4", .json = "4" },
             Row { .yaml = "-4", .json = "-4" },
             Row { .yaml = "0x1f", .json = "31" },
             Row { .yaml = "1.5", .json = "1.5" },
             Row { .yaml = "-1.5", .json = "-1.5" },
             Row { .yaml = "1e3", .json = "1000" },
             Row { .yaml = ".5", .json = "0.5" },
             Row { .yaml = "1e999", .json = std::unexpected(YamlToJsonError::NotRepresentable) },
             Row { .yaml = "true", .json = "true" },
             Row { .yaml = "'true'", .json = R"("true")" },
             Row { .yaml = "~", .json = "null" },
             Row { .yaml = "~/w", .json = R"("~/w")" },
             Row { .yaml = "two words", .json = R"("two words")" },
             Row { .yaml = R"("a\"b\\c\nd")", .json = R"("a\"b\\c\nd")" },
             Row { .yaml = R"("tab\there\u0001\u007f")", .json = R"("tab\there\u0001\u007f")" },
             Row { .yaml = "[1, a, {b: c}]", .json = R"([1,"a",{"b":"c"}])" },
             Row { .yaml = "-.inf", .json = std::unexpected(YamlToJsonError::NotRepresentable) },
             Row { .yaml = "99999999999999999999",
                   .json = std::unexpected(YamlToJsonError::NotRepresentable) },
             Row { .yaml = "{a: 1, a: 2}", .json = std::unexpected(YamlToJsonError::NotRepresentable) },
             Row { .yaml = "{[a]: 1}", .json = std::unexpected(YamlToJsonError::NotRepresentable) },
         })
    {
        INFO(row.yaml);
        CHECK(contour::config::yamlToJson(YAML::Load(std::string(row.yaml))) == row.json);
    }

    auto const nested = [](int depth) {
        auto yaml = std::string { "1" };
        for ([[maybe_unused]] auto const _: std::views::iota(0, depth))
            yaml = std::format("{{a: {}}}", yaml);
        return YAML::Load(yaml);
    };
    CHECK(contour::config::yamlToJson(nested(16)).has_value());
    CHECK(contour::config::yamlToJson(nested(17)) == std::unexpected(YamlToJsonError::TooDeep));
}

#ifdef _WIN32
TEST_CASE("daemon.extensions: a program that is no .exe is kept, and warned about, on Windows",
          "[config][daemon]")
{
    auto capture = core::log::ScopedCapture { "error" };
    auto const config = loadConfigFromYaml("daemon:\n"
                                           "  extensions:\n"
                                           "    example:\n"
                                           "      programs:\n"
                                           "        tool: 'C:\\Users\\me\\AppData\\Roaming\\npm\\tool.cmd'\n"
                                           "        gh: 'C:\\Program Files\\GitHub CLI\\gh.exe'\n"
                                           "        git: 'C:/Program Files/Git/cmd/git'\n");
    REQUIRE(config.daemon.value().extensions.size() == 1);
    CHECK(config.daemon.value().extensions.front().programs.size()
          == 3); // kept: the host refuses it at start
    auto const& log = capture.text();
    CHECK(log.contains("Program 'tool' of extension 'example'"));
    CHECK(log.contains("only an .exe"));
    CHECK_FALSE(log.contains("'gh'"));  // an .exe
    CHECK_FALSE(log.contains("'git'")); // no extension: .exe is appended
}

TEST_CASE("daemon.extensions: npm's tool.cmd is kept, and warned about, on Windows", "[config][daemon]")
{
    auto capture = core::log::ScopedCapture { "error" };
    auto const config =
        loadConfigFromYaml("daemon:\n"
                           "  extensions:\n"
                           "    example:\n"
                           "      programs:\n"
                           "        helper: 'C:\\Users\\me\\AppData\\Roaming\\npm\\helper.cmd'\n");
    REQUIRE(config.daemon.value().extensions.size() == 1);
    // Kept: the host refuses it when it is run.
    CHECK(config.daemon.value().extensions.front().programs.size() == 1);
    auto const& log = capture.text();
    CHECK(log.contains("Program 'helper' of extension 'example'"));
    CHECK(log.contains("only an .exe"));
    // The host names no program's installer: what to point it at is the extension's own documentation.
    CHECK_FALSE(log.contains("installer"));
}

TEST_CASE("daemon.extensions: a program may start with ~\\ on Windows", "[config][daemon]")
{
    auto const config = loadConfigFromYaml(
        "daemon:\n  extensions:\n    example:\n      programs:\n        gh: '~\\bin\\gh.exe'\n");
    auto const& programs = config.daemon.value().extensions.front().programs;
    REQUIRE(programs.size() == 1);
    CHECK(programs.front().path.is_absolute());
    CHECK(programs.front().path.filename() == "gh.exe");
}
#endif

#ifdef CONTOUR_EXTENSIONS
TEST_CASE("daemon.extensions: an env set's name is judged as a manifest's name argument is",
          "[config][daemon][env_sets]")
{
    // Both read vtpty::isName(), so the two cannot drift; the table holds that the wiring stays so.
    auto capture = core::log::ScopedCapture { "error" };
    for (auto const name: { "origin",
                            "claude-opus-5-5",
                            "a.b_c-d",
                            "9lives",
                            "ext::sh",
                            "-x",
                            ".hidden",
                            "_x",
                            "a/b",
                            "a b",
                            "https://evil",
                            "caf\u00e9",
                            "A",
                            "z" })
    {
        CAPTURE(name);
        auto const accepted =
            vtextension::argumentAccepts(vtextension::ArgumentKind::Name, name, vtpty::PathStyle::Posix);
        auto const config = loadConfigFromYaml(std::format(
            "daemon:\n  extensions:\n    example:\n      env_sets:\n        '{}': {{ A: b }}\n", name));
        auto const& sets = config.daemon.value().extensions.front().environmentSets;
        CHECK((sets.size() == 1) == accepted);
    }
    for (auto const length: { std::size_t { 1 }, std::size_t { 63 }, std::size_t { 64 }, std::size_t { 65 } })
    {
        auto const name = std::string(length, 'n');
        CAPTURE(length);
        auto const accepted =
            vtextension::argumentAccepts(vtextension::ArgumentKind::Name, name, vtpty::PathStyle::Posix);
        auto const config = loadConfigFromYaml(std::format(
            "daemon:\n  extensions:\n    example:\n      env_sets:\n        '{}': {{ A: b }}\n", name));
        CHECK((config.daemon.value().extensions.front().environmentSets.size() == 1) == accepted);
    }
}
#endif
