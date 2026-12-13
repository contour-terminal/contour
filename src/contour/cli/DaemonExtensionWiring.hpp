// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// What `contour daemon` decides when it wires its daemon-scoped extensions, apart from running them: the
/// runtime configuration their declarations and the daemon's surroundings make, the files their agent panes
/// are registered in, and the process runner that is made only once a command asks for it. Each is a value
/// or a small object over injected inputs, so that the wiring is tested without starting a daemon.

#include <contour/config/Config.hpp>

#include <vtpty/ProcessRunner.hpp>

#include <core/Environment.hpp>

#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include <vtextension/DaemonExtensionRuntime.hpp>
#include <vtextension/ExtensionGrantStore.hpp>
#include <vtextension/SelfPrograms.hpp>

namespace contour::cli
{

/// What the daemon-scoped extensions' runtime configuration is made from, besides their declarations.
struct DaemonWorldSurroundings
{
    std::filesystem::path configFile; ///< The configuration the daemon was started with.
    vtextension::DaemonIdentity
        daemon; ///< The socket the daemon serves, which names its grants file and stores.
    std::filesystem::path executableDirectory;     ///< Where the running executable is.
    std::vector<std::string> inheritedEnvironment; ///< The daemon's environment, `NAME=value` each.
    std::vector<vtextension::SelfProgram>
        selfPrograms; ///< The programs that run as the daemon's own executable.
};

/// @param extensions The daemon's `daemon.extensions`.
/// @param surroundings The daemon's own side of it.
/// @param env The environment the state and home directories, and the bundled extensions, are found from.
/// @return The runtime configuration of the daemon-scoped extensions: each declaration with the store
///         directory named for it, the grants file beside the configuration, and the home directory.
[[nodiscard]] vtextension::DaemonExtensionRuntimeConfig daemonWorldConfigOf(
    std::span<config::DaemonExtensionConfig const> extensions,
    DaemonWorldSurroundings const& surroundings,
    core::Environment const& env);

/// @param extensions The daemon-scoped extensions the profile declares.
/// @param daemon The socket the daemon serves, which names each extension's files.
/// @param env The environment the state directory is read from.
/// @return The file each extension's agent panes are registered in, by extension name; an extension no file
///         can be named for has none.
[[nodiscard]] std::map<std::string, std::filesystem::path, std::less<>> ownedPaneFilesOf(
    std::span<config::DaemonExtensionConfig const> extensions,
    vtextension::DaemonIdentity const& daemon,
    core::Environment const& env);

/// Makes a process runner, or says why it cannot.
using MakeProcessRunner =
    std::function<std::expected<std::unique_ptr<vtpty::IProcessRunner>, vtpty::ProcessStartError>()>;

/// A process runner made on the first start(): a daemon whose extensions never run a command starts no
/// thread for them. A runner that cannot be made refuses the command, and is tried again by the next.
class OnFirstStartProcessRunner final: public vtpty::IProcessRunner
{
  public:
    /// @param make What makes the runner, called at most once it succeeds.
    explicit OnFirstStartProcessRunner(MakeProcessRunner make);

    [[nodiscard]] std::expected<vtpty::ProcessToken, vtpty::ProcessStartError> start(
        vtpty::ProcessSpec spec, vtpty::CompletionHandler done) override;

    void cancel(vtpty::ProcessToken token) override;

  private:
    MakeProcessRunner _make;
    std::mutex _mutex;
    std::unique_ptr<vtpty::IProcessRunner> _runner; ///< Null until the first start; guarded by _mutex.
};

} // namespace contour::cli
