// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Reaching a daemon and starting one on demand: the attach endpoints, the argv an auto-spawned daemon
/// gets, and the probe-and-spawn loop behind `ensureDaemon`. Split from Daemon.hpp, which holds what
/// *serving* needs, so a client that only attaches does not parse DaemonConfig and the settings it carries.

#include <vtpty/DetachedProcess.hpp>
#include <vtpty/ProcessPlacement.hpp>

#include <core/Environment.hpp>
#include <core/platform/Clock.hpp>
#include <core/platform/FileSystem.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <vthost/ClientSizePolicy.hpp>
#include <vthost/DaemonLifecycle.hpp>

namespace vtpty
{
// Declared, not included: this header reaches every translation unit that starts or talks to a daemon, and
// only the overload of tryLockDaemonSpawn() that takes its effects injected names it.
class IFileLocker;
} // namespace vtpty

namespace vthost
{

/// Reaching the daemon over its local AF_UNIX control socket (the default).
struct UnixEndpoint
{
    /// The daemon's control-socket file; the native socket lives beside it.
    std::filesystem::path socketPath;
};

/// Reaching the daemon over TCP — ALWAYS TLS-encrypted. The daemon is authenticated by @c caPem, else by its
/// certificate's fingerprint (@c expectedFingerprint, or the pin on record); the client by @c token or by an
/// SSH key (the TCP transport has no filesystem gate).
struct TcpEndpoint
{
    std::string host;       ///< Remote host ("127.0.0.1", a hostname).
    std::uint16_t port = 0; ///< Remote port.
    std::string token;      ///< Preshared token sent in the ClientHello.
    /// Trust-anchor certificate (PEM) the daemon's TLS certificate is verified against, for the host it was
    /// issued for. Empty: the daemon is verified by its fingerprint instead -- @c expectedFingerprint, else
    /// the pin in `known_daemons`, else the user's answer on first contact.
    std::string caPem {};
    /// The fingerprint (`SHA256:<base64>`) the daemon's certificate must have, as told out of band
    /// (`--daemon-fingerprint`); empty to rely on the pin on record or to ask. Used only without a CA.
    std::string expectedFingerprint {};
    /// How long the TCP connect and the TLS handshake may take together. It bounds the dialling only: a
    /// question to the user about a daemon met for the first time comes after it, takes what it takes and is
    /// followed by a second dial, which has the same bound.
    std::chrono::milliseconds dialTimeout = std::chrono::seconds { 5 };
};

/// Where `contour client` reaches the daemon: the local unix socket or TCP+TLS.
using AttachEndpoint = std::variant<UnixEndpoint, TcpEndpoint>;

/// Draws which run of the daemon a new daemon process is (DaemonConfig::instance): at random, never 0. For
/// the composition root that starts a daemon, once per process.
/// @return The instance.
[[nodiscard]] uint64_t drawDaemonInstance();

/// Splits a `HOST:PORT` (or `[v6]:PORT`) string into its parts.
/// @param spec The endpoint string; the port must be a decimal in [1, 65535].
/// @return The host and port, or nullopt if @p spec is malformed.
[[nodiscard]] std::optional<std::pair<std::string, std::uint16_t>> parseHostPort(std::string_view spec);

/// Splits where a daemon is to listen, `HOST:PORT` (or `[v6]:PORT`), as parseHostPort() does, but accepts
/// port 0, for the system to pick a free one: where a daemon listens, not where a client dials.
/// @param spec The listen address.
/// @return The host and port, or nullopt if @p spec is malformed.
[[nodiscard]] std::optional<std::pair<std::string, std::uint16_t>> parseListenSpec(std::string_view spec);

/// What an auto-spawned daemon inherits from the client that spawned it.
///
/// Without these the auto-spawned daemon — which is the COMMON case, since the GUI starts one
/// on demand — is the one instance nobody can configure and whose stderr is the client's
/// inherited terminal. Passing them through is what makes it observable, and what keeps its
/// hosted terminals emulating the way the client's own configuration says they should.
/// Every field default-initialized so a caller naming a subset stays clean under
/// -Wmissing-designated-field-initializers.
struct DaemonSpawnOptions
{
    std::string filter {};  ///< The --log tag filter; empty passes no --log.
    std::string logFile {}; ///< The --log-file path; empty passes no --log-file.
    /// The --config file the daemon reads its sessions' terminal settings from; empty passes
    /// no --config, leaving the daemon on the default location.
    std::string configPath {};
    /// The --profile those settings come from; empty passes no --profile.
    std::string profileName {};
    /// How the daemon resolves one client area when several clients attach.
    ///
    /// Forwarded for the reason this whole struct exists: a client that auto-spawns its daemon
    /// would otherwise get `latest` no matter what it was asked for, and the auto-spawned daemon
    /// is the common case. Unlike the strings above there is no "unset" to test — absence IS a
    /// value — so this one is always passed, which also makes the daemon's `ps` line say which
    /// policy it is running.
    ClientSizePolicy sizePolicy = ClientSizePolicy::Latest;
};

/// The option daemonSpawnArgs spells the daemon's socket with, its value following directly. Shared with
/// registeredSocketPath(), which reads it back.
inline constexpr std::string_view SocketOption = "--socket=";

/// The argv an auto-spawned daemon is started with.
///
/// ONE spelling of the flag list: POSIX `execv` wants an argv array and Win32 `CreateProcess` a
/// command line, and while the list was spelled twice, a flag added to one platform was silently
/// missing on the other.
/// @param daemonBinary argv[0] — the contour binary to exec.
/// @param socketPath The control socket the spawned daemon binds.
/// @param spawnOptions What to forward to the spawned daemon; empty entries are omitted.
/// @param lifecycle When the spawned daemon ends on its own; spelled `--lifecycle=<name>`.
/// @return The argv, argv[0] first. It always carries `--log-file`: the given one, else
///         daemonLogPath(@p socketPath), so a spawned daemon's diagnostics are never lost.
[[nodiscard]] std::vector<std::string> daemonSpawnArgs(std::string_view daemonBinary,
                                                       std::filesystem::path const& socketPath,
                                                       DaemonSpawnOptions const& spawnOptions,
                                                       DaemonLifecycle lifecycle);

/// Reads the socket a registered daemon serves on back out of the command line its service backend
/// reports for the registration (ServiceStatus::commandLine), which daemonSpawnArgs spelled.
///
/// That text is one string, joined by the backend: each argument double-quoted (systemd, and the Task
/// Scheduler for an argument with a blank in it) or bare (launchd). A bare value ends at the next blank
/// and is taken as it stands. A quoted value ends at the first unescaped quote, with the escapes
/// systemdQuote() writes undone: `\\` and `\"`, and `%%` and `$$`; any other backslash is itself. That
/// also reads the Task Scheduler's quoting, which doubles a backslash only before the closing quote,
/// for every path but one holding a doubled backslash, `%` or `$` (a UNC `\\server` prefix, say).
/// @param commandLine The registration's command line.
/// @return The path after SocketOption; nullopt when the registration names none, and the daemon then
///         serves on its label's default socket.
[[nodiscard]] std::optional<std::filesystem::path> registeredSocketPath(std::string_view commandLine);

/// Joins @p args into the Win32 command line that runs them, args[0] the program: by
/// vtpty::buildWindowsCommandLine(), as a spawned shell's command line is spelled.
/// @param args The argv to join.
/// @return The command line; empty for no @p args.
[[nodiscard]] std::string joinCommandLine(std::span<std::string const> args);

class DaemonBinarySource;

/// Whether a daemon accepts connections.
enum class DaemonPresence : uint8_t
{
    Absent = 0,
    Serving,
};

class DaemonSpawner;

/// The sleep before the next readiness probe: a spawned daemon usually binds within a few
/// milliseconds, so the poll starts short and backs off by doubling.
/// @param previous The sleep just taken, or nullopt before the first one.
/// @return 5 ms for nullopt, otherwise twice @p previous, capped at one second.
[[nodiscard]] constexpr core::platform::SteadyDuration nextProbeDelay(
    std::optional<core::platform::SteadyDuration> previous) noexcept
{
    constexpr auto First = std::chrono::milliseconds { 5 };
    constexpr auto Cap = std::chrono::seconds { 1 };
    if (!previous)
        return First;
    return std::min<core::platform::SteadyDuration>(*previous * 2, Cap);
}

/// The wait of a poll that gives up at a deadline: pause() sleeps what nextProbeDelay() says, never past the
/// deadline, over a clock the caller may inject.
class DeadlinePoll
{
  public:
    /// @param clock What the deadline is read against; it must outlive this.
    /// @param timeout How long the poll may go on.
    DeadlinePoll(core::platform::IClock const& clock, core::platform::SteadyDuration timeout):
        _clock { clock }, _deadline { clock.now() + timeout }
    {
    }

    /// @return Whether the deadline has passed.
    [[nodiscard]] bool hasExpired() const noexcept { return _clock.now() >= _deadline; }

    /// Sleeps the next delay, or what is left to the deadline if that is less.
    void pause()
    {
        _delay = nextProbeDelay(_delay);
        std::this_thread::sleep_for(
            std::min<core::platform::SteadyDuration>(*_delay, _deadline - _clock.now()));
    }

  private:
    core::platform::IClock const& _clock;
    core::platform::SteadyTimePoint _deadline;
    std::optional<core::platform::SteadyDuration> _delay;
};

/// Waits for a daemon to accept connections.
/// @param spawner Asks whether a daemon serves.
/// @param socketPath The control socket the daemon binds.
/// @param timeout How long to wait before giving up.
/// @return Serving once it accepts; Absent when @p timeout elapsed first.
[[nodiscard]] DaemonPresence awaitDaemon(DaemonSpawner& spawner,
                                         std::filesystem::path const& socketPath,
                                         std::chrono::milliseconds timeout);

/// Held while one client looks for, starts and waits for the daemon at a socket (ensureDaemon()), so that
/// clients starting at once start one daemon between them. Released as it is destroyed; no child inherits it.
class DaemonSpawnLock
{
  public:
    DaemonSpawnLock() = default;
    DaemonSpawnLock(DaemonSpawnLock const&) = delete;
    DaemonSpawnLock(DaemonSpawnLock&&) = delete;
    DaemonSpawnLock& operator=(DaemonSpawnLock const&) = delete;
    DaemonSpawnLock& operator=(DaemonSpawnLock&&) = delete;
    virtual ~DaemonSpawnLock() = default;
};

/// Why a spawn lock was not taken.
enum class SpawnLockError : uint8_t
{
    Held = 0, ///< Another client holds it: it is starting the daemon.
    Io,       ///< The lock file could not be made, opened or locked.
};

/// @param socketPath A daemon's control socket.
/// @return The file its spawn lock is on: `<socketPath>.spawn.lock`, beside the socket. Never removed, so
///         that no two clients ever lock two files of that name.
[[nodiscard]] std::filesystem::path daemonSpawnLockPath(std::filesystem::path const& socketPath);

/// Takes the operating system's spawn lock on @p lockFile without waiting, the file made owner-only (and its
/// directory, as prepareSocketDirectory() makes it) if missing: an exclusive `flock` on a descriptor opened
/// `O_NOFOLLOW|O_CLOEXEC` on POSIX; `LockFileEx` on a handle no child inherits, a reparse point refused, on
/// Windows.
/// @param lockFile daemonSpawnLockPath().
/// @return The lock, or Held when anyone holds it (this process too, through another call), else Io.
[[nodiscard]] std::expected<std::unique_ptr<DaemonSpawnLock>, SpawnLockError> tryLockDaemonSpawn(
    std::filesystem::path const& lockFile);

/// tryLockDaemonSpawn(), with the lock's directory made through @p files and the lock taken by @p locker.
/// Why a directory could not be made is logged, as SpawnLockError::Io carries no cause.
/// @param lockFile daemonSpawnLockPath().
/// @param files Creates the directory @p lockFile lies in, if missing.
/// @param locker Takes the lock.
/// @return The lock, or Held when anyone holds it, else Io: the directory or the lock could not be made.
[[nodiscard]] std::expected<std::unique_ptr<DaemonSpawnLock>, SpawnLockError> tryLockDaemonSpawn(
    std::filesystem::path const& lockFile,
    core::platform::FileSystem const& files,
    vtpty::IFileLocker const& locker);

/// Starts a daemon process, asks whether one serves, and locks out other clients' starts: the
/// operating-system effects of ensureDaemon(), behind an interface so the window between them is testable.
class DaemonSpawner
{
  public:
    virtual ~DaemonSpawner() = default;

    /// Starts @p argv detached from this process, so this process may exit without taking the daemon
    /// with it.
    /// @param argv The full argv; argv[0] is the binary to execute, looked up on PATH if bare.
    /// @param placement Places the daemon before it runs, as a session's shell is placed. POSIX only.
    /// @return Nothing once started, or why it could not be.
    [[nodiscard]] virtual std::expected<void, std::string> spawn(std::span<std::string const> argv,
                                                                 vtpty::ProcessPlacement& placement) = 0;

    /// Takes the spawn lock of the daemon at @p socketPath without waiting (tryLockDaemonSpawn() on
    /// daemonSpawnLockPath(), for the operating system's spawner).
    /// @return The lock, held until it is destroyed, or why it was not taken.
    [[nodiscard]] virtual std::expected<std::unique_ptr<DaemonSpawnLock>, SpawnLockError> tryLockSpawn(
        std::filesystem::path const& socketPath) = 0;

    /// Safe to call from several threads at once: discoveries run it off the GUI thread, more than one at a
    /// time.
    /// @param socketPath A daemon's control socket; the native endpoint beside it is what is asked.
    /// @return Whether a daemon accepts connections there.
    [[nodiscard]] virtual DaemonPresence probe(std::filesystem::path const& socketPath) = 0;
};

/// @return The operating system's spawner: a detached process, and a connect to its native socket. A daemon
///         it spawns inherits this process's environment as it stands at the spawn.
[[nodiscard]] std::unique_ptr<DaemonSpawner> makeNativeDaemonSpawner();

/// The operating system's spawner, for a caller whose other threads may change the environment while it
/// spawns: the daemon runs under @p environment, and the spawn reads nothing of this process's.
/// @param environment What every daemon it spawns runs under ("NAME=VALUE"), as daemonEnvironment() makes
///        it from a snapshot.
/// @return The spawner.
[[nodiscard]] std::unique_ptr<DaemonSpawner> makeNativeDaemonSpawner(std::vector<std::string> environment);

/// The variables a daemon a client spawns never inherits from it: the startup-notification tokens -- X11
/// startup notification's and xdg-activation's -- the desktop handed the client for its own first window.
/// Each is good for one activation, which is the client's; the daemon outlives that window, and a shell it
/// hosts would hand the spent token on to whatever it starts.
inline constexpr auto ClientActivationVariables = std::array<std::string_view, 2> {
    "DESKTOP_STARTUP_ID",
    "XDG_ACTIVATION_TOKEN",
};

/// The environment a daemon spawned by a client runs under.
/// @param inherited The client's environment ("NAME=VALUE"), snapshotted where nothing changes it.
/// @param clientOnly Names the client keeps to its own process -- what it sets or removes there for its GPU,
///        say -- which the shells the daemon hosts must not inherit, as the client's own shells do not.
/// @return @p inherited without @p clientOnly and without #ClientActivationVariables.
[[nodiscard]] std::vector<std::string> daemonEnvironment(std::span<std::string_view const> inherited,
                                                         std::span<std::string const> clientOnly);

#ifndef _WIN32
/// What a daemon is started as: @p argv, detached from the caller's session, its standard streams on
/// /dev/null, placed as the daemon it is.
/// @param argv The full argv (daemonSpawnArgs()); not empty. argv[0] is looked up on the PATH the daemon
///        runs under, where it is a bare name.
/// @param environment What the daemon runs under ("NAME=VALUE"); std::nullopt for this process's own.
/// @param processEnvironment This process's environment, whose PATH is searched where @p environment is
///        std::nullopt.
/// @param fileSystem Where argv[0] is looked up.
/// @return The command.
[[nodiscard]] vtpty::DetachedCommand daemonDetachedCommand(
    std::span<std::string const> argv,
    std::optional<std::vector<std::string>> environment,
    core::Environment const& processEnvironment,
    core::platform::FileSystem const& fileSystem);
#endif

/// Ensures a daemon is running at @p endpoint. For Unix sockets, spawns
/// `contour daemon` in the background if the socket isn't already accepting
/// connections, then blocks until the daemon is ready or @p timeout elapses.
/// For TCP endpoints this is a no-op (remote daemons can't be auto-spawned).
///
/// The look, the start and the wait run under the socket's spawn lock (DaemonSpawner::tryLockSpawn()), so
/// that clients starting together start one daemon: one that finds the lock held waits for the daemon the
/// holder starts, and starts one itself only once the lock is free and still no daemon serves. A lock that
/// cannot be taken at all (Io) is logged and the start goes ahead without it.
///
/// The binary is asked for only once the probe found no daemon, since staging it can mean a copy of the
/// whole install. The image it hands out stays leased until the spawned daemon serves, or the spawn has
/// failed: by then the daemon holds its own lease, taken before it binds, so no prune of another
/// launcher can remove the image in between.
///
/// A daemon spawned here is started `--lifecycle=exit-when-idle` by default and therefore ends
/// DefaultIdleExitGrace after it has no session and no client: it belongs to the clients that needed it, and
/// "make sure one exists" does not mean "leave one behind". A caller the user asked by name for a daemon
/// (the GUI's "New daemon…") passes DaemonLifecycle::Persistent instead, so it lives like one `contour
/// daemon` started. Note this is a property of the DAEMON, not of the spawning client — a second client
/// attaching inherits it. An already-running daemon keeps whatever policy it was started with.
/// @param endpoint Where to reach the daemon.
/// @param binary What to start the daemon from: the `contour` binary, or a staged copy of it.
/// @param spawner What starts the daemon and asks whether it serves.
/// @param placement Places a spawned daemon before it runs, as a session's shell is placed: the
///        daemon holds every hosted session's scrollback, and must live in neither the client's own
///        resource domain nor the tab's it was started from. POSIX only.
/// @param spawnOptions Options forwarded to a spawned daemon's command line.
/// @param timeout How long to wait for a spawned daemon to accept connections.
/// @param lifecycle When a daemon spawned here ends on its own.
/// @return EXIT_SUCCESS if a daemon is confirmed running, EXIT_FAILURE otherwise.
[[nodiscard]] int ensureDaemon(AttachEndpoint const& endpoint,
                               DaemonBinarySource& binary,
                               DaemonSpawner& spawner,
                               vtpty::ProcessPlacement& placement,
                               DaemonSpawnOptions const& spawnOptions,
                               std::chrono::seconds timeout,
                               DaemonLifecycle lifecycle = DaemonLifecycle::ExitWhenIdle);

/// ensureDaemon() through the operating system's spawner (makeNativeDaemonSpawner()).
/// @param endpoint Where to reach the daemon.
/// @param binary What to start the daemon from.
/// @param placement Places a spawned daemon before it runs. POSIX only.
/// @param spawnOptions Options forwarded to a spawned daemon's command line.
/// @param timeout How long to wait for a spawned daemon to accept connections.
/// @param lifecycle When a daemon spawned here ends on its own.
/// @return EXIT_SUCCESS if a daemon is confirmed running, EXIT_FAILURE otherwise.
[[nodiscard]] int ensureDaemon(AttachEndpoint const& endpoint,
                               DaemonBinarySource& binary,
                               vtpty::ProcessPlacement& placement,
                               DaemonSpawnOptions const& spawnOptions = {},
                               std::chrono::seconds timeout = std::chrono::seconds(5),
                               DaemonLifecycle lifecycle = DaemonLifecycle::ExitWhenIdle);

} // namespace vthost
