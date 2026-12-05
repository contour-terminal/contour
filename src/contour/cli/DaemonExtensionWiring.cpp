// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/DaemonExtensionWiring.hpp>
#include <contour/config/ExtensionDeclarations.hpp>

#include <core/Utf8Path.hpp>
#include <core/platform/UserPaths.hpp>

#include <utility>

#include <vtextension/BundledExtensions.hpp>
#include <vthost/SessionSnapshotStore.hpp>
#include <vthost/StatePath.hpp>

namespace contour::cli
{

vtextension::DaemonExtensionRuntimeConfig daemonWorldConfigOf(
    std::span<config::DaemonExtensionConfig const> extensions,
    DaemonWorldSurroundings const& surroundings,
    core::Environment const& env)
{
    auto const& daemon = surroundings.daemon;
    auto const stateDirectory = vthost::daemonStateDirectory(env);
    auto config = vtextension::DaemonExtensionRuntimeConfig {
        .declarations = {},
        // The daemon's own side file, apart from its status-line extensions' file.
        .grantsFile =
            surroundings.configFile.parent_path()
            / vtextension::daemonExtensionGrantsFileName(daemon, vtextension::DaemonScopedGrantsFileName),
        .home = core::platform::homeDirectory(env)
                    .transform([](std::filesystem::path const& home) { return core::pathToUtf8(home); })
                    .value_or(std::string {}),
        .inheritedEnvironment = surroundings.inheritedEnvironment,
        // `contour` in a declared command is this executable, whatever the daemon's PATH holds: a .dmg,
        // an AppImage or a launchd agent puts none on it.
        .selfPrograms = surroundings.selfPrograms,
        .bundledDirectories = vtextension::bundledExtensionDirectories(
            vtextension::nativeBundledExtensionPlatform(), env, surroundings.executableDirectory),
    };
    for (auto const& extension: extensions)
    {
        // Named exactly as the daemon's snapshot is, so that two daemons sharing a state directory never
        // share a store; a daemon or extension name no file can be named for leaves it without one.
        auto store = vthost::daemonExtensionStoreDirectory(
            stateDirectory, daemon.name, daemon.socketPath, daemon.nameSocketPath, extension.name);
        config.declarations.push_back(
            config::daemonExtensionDeclarationOf(extension, store.value_or(std::filesystem::path {})));
    }
    return config;
}

std::map<std::string, std::filesystem::path, std::less<>> ownedPaneFilesOf(
    std::span<config::DaemonExtensionConfig const> extensions,
    vtextension::DaemonIdentity const& daemon,
    core::Environment const& env)
{
    auto const stateDirectory = vthost::daemonStateDirectory(env);
    auto files = std::map<std::string, std::filesystem::path, std::less<>> {};
    for (auto const& extension: extensions)
        if (auto file = vthost::daemonExtensionPanesFile(
                stateDirectory, daemon.name, daemon.socketPath, daemon.nameSocketPath, extension.name))
            files.emplace(extension.name, std::move(*file));
    return files;
}

OnFirstStartProcessRunner::OnFirstStartProcessRunner(MakeProcessRunner make): _make { std::move(make) }
{
}

std::expected<vtpty::ProcessToken, vtpty::ProcessStartError> OnFirstStartProcessRunner::start(
    vtpty::ProcessSpec spec, vtpty::CompletionHandler done)
{
    auto const lock = std::scoped_lock { _mutex };
    if (!_runner)
    {
        auto made = _make();
        if (!made)
            return std::unexpected(made.error());
        _runner = std::move(*made);
    }
    return _runner->start(std::move(spec), std::move(done));
}

void OnFirstStartProcessRunner::cancel(vtpty::ProcessToken token)
{
    auto const lock = std::scoped_lock { _mutex };
    if (_runner)
        _runner->cancel(token);
}

} // namespace contour::cli
