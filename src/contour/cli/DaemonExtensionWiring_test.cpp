// SPDX-License-Identifier: Apache-2.0
//
// What `contour daemon` decides when it wires its daemon-scoped extensions: the runtime configuration, the
// agent panes' files and the process runner made on first use, over fakes of every ambient thing.

#include <contour/cli/DaemonExtensionWiring.hpp>

#include <core/Utf8Path.hpp>
#include <core/testing/Environment.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <vthost/SessionSnapshotStore.hpp>
#include <vthost/StatePath.hpp>

using contour::cli::DaemonWorldSurroundings;
using contour::cli::OnFirstStartProcessRunner;

namespace
{

/// A daemon named @p name at a socket of its own, in a directory this test names.
[[nodiscard]] vtextension::DaemonIdentity daemonNamed(std::string_view name)
{
    return vtextension::DaemonIdentity { .name = name,
                                         .defaultName = "default",
                                         .socketPath = std::filesystem::path { "/run/daemon.sock" },
                                         .nameSocketPath = std::filesystem::path { "/run/named.sock" } };
}

/// Surroundings of the daemon named "work", the configuration in /etc and nothing inherited.
[[nodiscard]] DaemonWorldSurroundings bareSurroundings()
{
    return DaemonWorldSurroundings { .configFile = "/etc/c.yml",
                                     .daemon = daemonNamed("work"),
                                     .executableDirectory = "/opt/contour/bin",
                                     .inheritedEnvironment = {},
                                     .selfPrograms = {} };
}

[[nodiscard]] contour::config::DaemonExtensionConfig extensionNamed(std::string name)
{
    return contour::config::DaemonExtensionConfig { .name = std::move(name),
                                                    .path = {},
                                                    .autostart =
                                                        contour::config::DaemonExtensionAutostart::OnDemand,
                                                    .configJson = R"({"k":1})" };
}

[[nodiscard]] core::testing::FakeEnvironment userEnvironment()
{
    return core::testing::FakeEnvironment { std::map<std::string, std::string, std::less<>> {
        { "HOME", "/home/user" },
        { "XDG_STATE_HOME", "/home/user/state" },
        { "LOCALAPPDATA", "C:\\Users\\user" } } };
}

/// Counts the starts and cancels it is given; completes none.
class CountingRunner final: public vtpty::IProcessRunner
{
  public:
    [[nodiscard]] std::expected<vtpty::ProcessToken, vtpty::ProcessStartError> start(
        vtpty::ProcessSpec /*spec*/, vtpty::CompletionHandler /*done*/) override
    {
        ++starts;
        return vtpty::ProcessToken { starts };
    }

    void cancel(vtpty::ProcessToken token) override { cancelled.push_back(token); }

    uint64_t starts = 0;
    std::vector<vtpty::ProcessToken> cancelled;
};

/// @return A spec for a runner that only counts its starts: what it names is never run.
[[nodiscard]] vtpty::ProcessSpec countedSpec()
{
    return vtpty::ProcessSpec { .argv = {},
                                .workingDirectory = std::nullopt,
                                .environment = {},
                                .timeout = vtpty::ProcessTimeout { std::chrono::seconds { 1 } } };
}

} // namespace

TEST_CASE("daemonWorldConfigOf: each declaration gets the store its daemon and name give it",
          "[cli][daemon][extensions]")
{
    auto const env = userEnvironment();
    auto const daemon = daemonNamed("work");
    auto const extensions = std::array { extensionNamed("alpha"), extensionNamed("beta") };
    auto const config =
        contour::cli::daemonWorldConfigOf(extensions,
                                          DaemonWorldSurroundings { .configFile = "/etc/contour/contour.yml",
                                                                    .daemon = daemon,
                                                                    .executableDirectory = "/opt/contour/bin",
                                                                    .inheritedEnvironment = { "A=1", "B=2" },
                                                                    .selfPrograms = {} },
                                          env);

    REQUIRE(config.declarations.size() == 2);
    CHECK(config.declarations[0].name == "alpha");
    CHECK(config.declarations[1].name == "beta");
    CHECK(config.declarations[0].configJson == R"({"k":1})");
    for (auto const& declaration: config.declarations)
    {
        auto const expected = vthost::daemonExtensionStoreDirectory(vthost::daemonStateDirectory(env),
                                                                    daemon.name,
                                                                    daemon.socketPath,
                                                                    daemon.nameSocketPath,
                                                                    declaration.name);
        REQUIRE(expected.has_value());
        CHECK(declaration.storeDirectory == *expected);
    }
    CHECK(config.declarations[0].storeDirectory != config.declarations[1].storeDirectory);
    CHECK(config.grantsFile.parent_path() == std::filesystem::path { "/etc/contour" });
    CHECK(config.grantsFile.filename()
          == vtextension::daemonExtensionGrantsFileName(daemon, vtextension::DaemonScopedGrantsFileName));
    CHECK(config.home == "/home/user");
    CHECK(config.inheritedEnvironment == std::vector<std::string> { "A=1", "B=2" });
}

TEST_CASE("daemonWorldConfigOf: a name no file can be named for is left without a store",
          "[cli][daemon][extensions]")
{
    auto const env = userEnvironment();
    auto const extensions = std::array { extensionNamed("a/b") };
    auto const config = contour::cli::daemonWorldConfigOf(extensions, bareSurroundings(), env);
    REQUIRE(config.declarations.size() == 1);
    CHECK(config.declarations[0].storeDirectory.empty());
}

TEST_CASE("daemonWorldConfigOf: without a home directory the extensions' home is empty",
          "[cli][daemon][extensions]")
{
    auto const env = core::testing::FakeEnvironment {};
    auto const config = contour::cli::daemonWorldConfigOf({}, bareSurroundings(), env);
    CHECK(config.home.empty());
    CHECK(config.declarations.empty());
}

TEST_CASE("ownedPaneFilesOf: one file per extension that can be named, beside its store",
          "[cli][daemon][extensions]")
{
    auto const env = userEnvironment();
    auto const daemon = daemonNamed("work");
    auto const extensions =
        std::array { extensionNamed("alpha"), extensionNamed("a/b"), extensionNamed("beta") };
    auto const files = contour::cli::ownedPaneFilesOf(extensions, daemon, env);

    REQUIRE(files.size() == 2);
    CHECK_FALSE(files.contains("a/b"));
    CHECK(files.at("alpha")
          == *vthost::daemonExtensionPanesFile(vthost::daemonStateDirectory(env),
                                               daemon.name,
                                               daemon.socketPath,
                                               daemon.nameSocketPath,
                                               "alpha"));
    CHECK(files.at("alpha") != files.at("beta"));
}

TEST_CASE("OnFirstStartProcessRunner: made on the first start, once, and cancelled through",
          "[cli][daemon][extensions]")
{
    auto made = 0;
    auto* counting = static_cast<CountingRunner*>(nullptr);
    auto runner = OnFirstStartProcessRunner {
        [&]() -> std::expected<std::unique_ptr<vtpty::IProcessRunner>, vtpty::ProcessStartError> {
            ++made;
            auto fresh = std::make_unique<CountingRunner>();
            counting = fresh.get();
            return fresh;
        }
    };

    // A cancel before any start has no runner to reach, and makes none.
    runner.cancel(vtpty::ProcessToken { 7 });
    CHECK(made == 0);

    REQUIRE(runner.start(countedSpec(), {}).has_value());
    REQUIRE(runner.start(countedSpec(), {}).has_value());
    CHECK(made == 1);
    REQUIRE(counting != nullptr);
    CHECK(counting->starts == 2);

    runner.cancel(vtpty::ProcessToken { 9 });
    CHECK(counting->cancelled == std::vector<vtpty::ProcessToken> { vtpty::ProcessToken { 9 } });
}

TEST_CASE("OnFirstStartProcessRunner: a runner that cannot be made refuses the command, and is tried again",
          "[cli][daemon][extensions]")
{
    auto attempts = 0;
    auto runner = OnFirstStartProcessRunner {
        [&]() -> std::expected<std::unique_ptr<vtpty::IProcessRunner>, vtpty::ProcessStartError> {
            if (++attempts == 1)
                return std::unexpected(vtpty::ProcessStartError::SpawnFailed);
            return std::make_unique<CountingRunner>();
        }
    };

    auto const refused = runner.start(countedSpec(), {});
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == vtpty::ProcessStartError::SpawnFailed);
    CHECK(runner.start(countedSpec(), {}).has_value());
    CHECK(attempts == 2);
}
