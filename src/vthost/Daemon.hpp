// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The daemon entry points (`contour daemon` / `contour client`) — kept in
/// this Qt-free module so the whole serving path never touches the GUI stack.

#include <vtbackend/core/Image.hpp>
#include <vtbackend/graphics/KittyMediaDefaults.hpp>
#include <vtbackend/screen/Settings.hpp>

#include <vtpty/Process.hpp>
#include <vtpty/SandboxInfo.hpp>

#include <core/Environment.hpp>
#include <core/net/Tls.hpp>

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <vthost/AccessFile.hpp>
#include <vthost/AuthorizedKeys.hpp>
#include <vthost/CellPixelBounds.hpp>
#include <vthost/DaemonConsentKey.hpp>
#include <vtworkspace/LayoutTree.hpp>
// Supplies DaemonConfig::settings' default, plus DefaultSessionHistoryLineCount and
// defaultSessionSettings(), which used to be DECLARED here. They moved down because SessionHost.h
// needs them too and sits BELOW this header — a lower layer must not reach up for them.
#include <vthost/ClientSizePolicy.hpp>
#include <vthost/ConfigReload.hpp>
#include <vthost/DaemonLifecycle.hpp>
#include <vthost/ExtensionHosting.hpp>
#include <vthost/KeeperSettings.hpp>
#include <vthost/OwnedPaneStore.hpp>
#include <vthost/ProfileCatalog.hpp>
#include <vthost/RelocationRequest.hpp>
#include <vthost/SessionSettings.hpp>
#include <vthost/ShutdownSignals.hpp>
#include <vthost/StartContinuity.hpp>
#include <vthost/WorkspacePersistenceConfig.hpp>
#include <vthost/handover/HandoverImage.hpp>
#include <vthost/handover/Readiness.hpp>
#include <vthost/keeper/Messages.hpp>
#include <vthost/keeperlink/KeeperAttachment.hpp>

namespace vthost
{

class DaemonImageStore;
class ImageLeases;

namespace handover
{
    class ImageHandoff;
} // namespace handover

/// What a daemon upgrades itself live with (handover::LiveUpgrade): the collaborators that reach out of the
/// process -- the image store, the handoff that execs the target or starts it as a successor, the probe that
/// runs the target -- made and owned by the composition root, and what of the process the target repeats.
///
/// Every reference is borrowed, and must outlive runDaemon().
struct LiveUpgradeServices
{
    DaemonImageStore& store;         ///< The daemon's image store, where an upgrade's target lies.
    ImageLeases& leases;             ///< The leases that guard the store's images.
    handover::ImageHandoff& handoff; ///< What hands the image over to the target, which takes over.
    handover::ReadinessProbe& probe; ///< What asks the target whether it can take over.
    /// This process's command line, which the target runs again with its own program and the handover
    /// argument (handover::HandoverPrefix) in place of any it carried.
    std::vector<std::string> argv;
    /// What an upgrade naming no image runs: the daemon's own installed executable, which a package upgrade
    /// replaced; empty for none.
    std::filesystem::path installedExecutable {};
    vtpty::SandboxState sandbox = vtpty::SandboxState::Host; ///< The sandbox the daemon runs in.
    /// The configuration file the daemon runs on, which a target must load before an upgrade stops anything;
    /// empty for none.
    std::filesystem::path configFile {};
    /// The profile the daemon's sessions run, which a target must resolve; empty for the default one.
    std::string profile {};
    /// Whether the daemon loaded its configuration file; a target that cannot is refused only then.
    handover::RunningConfig runningConfig = handover::RunningConfig::LoadedFromFile;
};

/// Opt-in TCP listener for the native cells+deltas protocol. Absent unless the
/// user configures it; when present it binds @c host (loopback by default) and
/// requires @c token of every client — the TCP transport has no filesystem gate,
/// so a non-empty token is the authentication. (TLS cert/key land with the TLS
/// decorator; until then a non-loopback bind must be tunnelled, e.g. over SSH.)
struct NativeTcpListenerConfig
{
    std::string host = "127.0.0.1"; ///< Bind address; loopback by default.
    std::uint16_t port = 0;         ///< TCP port (0 = OS-assigned ephemeral).
    std::string token;              ///< Preshared token required of every client; empty for none.
    /// Further preshared tokens, from `--access-file`, each with the control API grants it carries; a
    /// client presents @ref token or one of these. @see acceptedTokensOf
    std::vector<AcceptedToken> accessTokens {};
    /// PEM certificate + private key files for TLS. When both are empty the
    /// daemon generates an ephemeral self-signed certificate (the TOFU default);
    /// the TCP transport is ALWAYS encrypted.
    std::string tlsCertPath;
    std::string tlsKeyPath;
    /// SSH public keys that may authenticate by signing a challenge, each with its grants (see
    /// AuthorizedKeys.hpp). A hello is refused until key proof is checked, so a listener with keys and no
    /// token serves nobody yet; @ref auth states whether tokens may stand beside them.
    std::vector<AuthorizedKey> authorizedKeys {};
    DaemonAuth auth = DaemonAuth::Any; ///< Whether a token also authenticates, or keys alone.
    /// Where the daemon keeps its self-signed identity so its fingerprint survives a restart
    /// (daemonIdentityPath()). Used when no @ref tlsCertPath is configured and no handover carried one;
    /// empty makes an ephemeral certificate instead.
    std::filesystem::path identityFile {};
};

/// The TLS floor of every native TCP listener: 1.3 only, as the channel binding of key authentication needs.
/// A function, not a constexpr constant: TlsOptions holds a std::vector, which MSVC's debug STL allocates a
/// container proxy for even when empty, and an allocation cannot outlive a constant expression.
/// @return The options every native TCP listener's TLS context is made with.
[[nodiscard]] inline core::net::TlsOptions nativeTcpTlsOptions()
{
    return core::net::TlsOptions { .minimumVersion = core::net::TlsVersion::Tls13 };
}

/// @param image What a live upgrade handed over; nullopt for none.
/// @param launch How the PTY keeper launched this daemon process; Fresh for one behind none.
/// @return How the daemon starts: carrying on from a handover, from what its keeper kept after a crash, or
///         afresh.
[[nodiscard]] StartContinuity startContinuityOf(std::optional<handover::HandoverImage> const& image,
                                                keeper::LaunchContinuity launch) noexcept;

/// @param listener The TCP listener's configuration.
/// @return None for a keys-only listener; otherwise the tokens it accepts: its single token first, granting
///         everything, when there is one, then the access file's in file order. A token in both would grant
///         everything, as the first match wins, which is why parseAccessFile() refuses a line repeating the
///         single token.
[[nodiscard]] std::vector<AcceptedToken> acceptedTokensOf(NativeTcpListenerConfig const& listener);

/// Everything `contour daemon` needs to serve.
/// Where and how a daemon keeps its consent key (DaemonConsentKey.hpp). Borrowed references: they outlive the
/// daemon.
struct DaemonConsentKeys
{
    std::filesystem::path directory; ///< daemonConsentKeyDirectory() of the daemon's state directory.
    std::filesystem::path socket;    ///< The daemon's socket, canonical.
    std::reference_wrapper<IConsentKeyFiles const> files; ///< The consent directory's files.
    std::reference_wrapper<core::IRandom> random;         ///< Where the key and every nonce come from.
};

struct DaemonConfig
{
    /// Which run of the daemon this is, as every ServerHello states it (proto::ServerHello::daemonInstance).
    /// Supplied by the composition root -- drawDaemonInstance() once per daemon process -- rather than drawn
    /// here, so a test states a fixed one; 0 states none. A configuration reload keeps it: the run goes on.
    uint64_t instance = 0;
    /// Where this run keeps the consent key a window proves before it is asked a daemon extension's question;
    /// nullopt for none, and the daemon then offers proto::Capability::DaemonExtensionConsent to nobody. The
    /// key is made only once the daemon holds its socket, in a file of this run's own: a start that never
    /// serves never replaces the serving daemon's.
    std::optional<DaemonConsentKeys> consentKeys = std::nullopt;
    /// When set, ALSO serves the native protocol over TCP (opt-in; see the struct).
    std::optional<NativeTcpListenerConfig> nativeTcp;
    /// The control-socket file (see muxSocketPath for derivation).
    std::filesystem::path socketPath;
    /// Factory settings for every hosted session's terminal. Defaulted rather than left
    /// bare so a daemon is correct standalone; `contour daemon` overwrites it from the
    /// resolved profile, which `src/vthost` cannot reach on its own.
    vtbackend::Settings settings = defaultSessionSettings();
    /// The shell each new session runs, unless it runs under one of @ref profiles.
    vtpty::Process::ExecInfo shell;
    /// The host's profiles, by name: what a session a client names a profile for runs (settings and
    /// shell). Null for none — the bare `DaemonConfig{}` of a test — which keeps @ref settings and
    /// @ref shell for every session and offers no Capability::ProfileByName.
    std::shared_ptr<ProfileCatalog const> profiles {};
    /// Reloads @ref profiles while the daemon runs: polled on its loop, every catalog it yields replaces the
    /// host's (@see SessionHost::replaceProfiles). Unset for none, as a test's bare `DaemonConfig{}` has.
    std::optional<ConfigReloadHook> configReload {};
    /// Whether a spawned shell escapes its sandbox (Flatpak). `true` by default, matching a local
    /// session's profile default (`escape_sandbox: true`); `contour daemon` overwrites it from the
    /// resolved profile, same as `settings` and `shell` above.
    bool escapeSandbox = true;
    /// Moves each hosted shell into its own resource domain, so an out-of-memory kill inside one
    /// cannot stop the daemon's unit. NoPlacement by default, so a bare `DaemonConfig{}` -- a test --
    /// creates no systemd units; `contour daemon` sets the platform's default.
    std::shared_ptr<vtpty::ProcessPlacement> placement = std::make_shared<vtpty::NoPlacement>();
    /// The profile's configured startup layout (`default_layout` + `layouts:`), realized by
    /// `SessionHost` before any client attaches. Empty `tabs` (the default) means no layout is
    /// configured — `contour daemon` overwrites it from the resolved profile, same as `settings`,
    /// `shell` and `escapeSandbox` above; a bare `DaemonConfig{}` keeps today's single-default-tab
    /// behavior.
    vtworkspace::Layout startupLayout {};
    /// When set, ALSO binds tmux's own discovery path
    /// `/tmp/tmux-<uid>/<label>` for the imsg endpoint, so a plain
    /// `tmux -L <label> -C attach-session` finds this daemon. Opt-in only.
    std::optional<std::string> tmuxCompatLabel;
    /// Whether, and when, this daemon ends on its own. `Persistent` by default, so a user-started
    /// `contour daemon` keeps serving with no session — that persistence is the whole point of starting
    /// one by hand. `ensureDaemon` starts the daemons IT spawns with `ExitWhenIdle`; `--lifecycle`
    /// selects any of them, and `--exit-with-last-session` is the alias for `ExitWhenEmpty`.
    DaemonLifecycle lifecycle = DaemonLifecycle::Persistent;
    /// How the authoritative client area is resolved when several attached clients report
    /// different ones. `Latest` by default, matching tmux's `window-size` — the window you just
    /// resized is the one you are looking at.
    ClientSizePolicy sizePolicy = ClientSizePolicy::Latest;
    /// The cell size in pixels images are laid out on before any client has reported one; never
    /// remembered or persisted, since only a size a client reported is. See
    /// SessionHostConfig::defaultCellPixelSize.
    vtpty::ImageSize defaultCellPixelSize = DefaultCellPixelSize;
    /// What the daemon's own configuration says of kitty file media (`images.kitty_file_*`); its environment,
    /// home and user complete the policy every hosted local session reads files under. Read once, at start:
    /// a configuration reload leaves it. Never part of a session's settings on the wire, so no client widens
    /// what the daemon reads. Disabled by default.
    vtbackend::kitty_graphics::MediaSettings kittyMedia {};
    /// The daemon user's home: the directory `~` in kittyMedia's allow-list was resolved against, and so the
    /// one an allow-list entry may not open whole. Empty when it is unknown, which drops only `/`.
    std::filesystem::path homeDirectory {};
    /// What every hosted session decodes PNG images (kitty `f=100`, GIP) with: vthost is Qt-free and decodes
    /// no file format itself, so `contour daemon` supplies the GUI build's decoder. None refuses PNG images.
    vtbackend::ImageDecoder imageDecoder {};
    /// Makes the status-line extensions every hosted session runs; unset for none, which constructs, polls
    /// and wakes nothing of them. A factory rather than the extensions themselves, because they post to the
    /// daemon's event loop: runDaemon() makes them once that exists, and its session host destroys them
    /// before it goes. `contour daemon` sets it from the profile, which `src/vthost` cannot reach.
    std::function<std::shared_ptr<IExtensionHosting>()> extensions {};
    /// Makes the daemon-scoped extensions that run beside the sessions; empty for none, which constructs
    /// nothing of them. Called once, by the session host, once the daemon's loop exists. `contour daemon`
    /// sets it from `daemon.extensions`, which `src/vthost` cannot reach.
    DaemonWorldFactory daemonWorld {};
    /// The registry of the agent panes the daemon-scoped extensions open, one file per extension beside its
    /// store; null for one in memory, which no restart keeps. `contour daemon` sets it with @ref daemonWorld.
    std::shared_ptr<IOwnedPaneStore> ownedPanes {};
    /// The release this daemon states in every ServerHello and status reply; empty when unknown.
    std::string releaseVersion {};
    /// The image this daemon runs from, as its status reply states it.
    std::filesystem::path executablePath {};
    /// What the user asked of its moving onto its staged copy, as its status reply states it: a successor
    /// states what its own user asked, not what the daemon it replaced was told.
    RelocationRequest relocationRequest = RelocationRequest::Allowed;
    /// The file this daemon logs to, as its status reply states it; empty for stderr.
    std::filesystem::path logFile {};
    /// How long an ExitWhenIdle daemon waits with no session and no client before it ends.
    std::chrono::seconds idleExitGrace = DefaultIdleExitGrace;
    /// Called once, on the loop thread, with what asked for the shutdown, before any listener closes and
    /// while every session is still alive. Unset for nothing; the seam a later phase hands sessions over
    /// through.
    std::function<void(ShutdownCause)> beforeShutdown {};
    /// Where the daemon hears that its process is asked to end. The process's own signals by default, so
    /// a daemon is correct standalone; a test running the daemon in-process sets NoShutdownSignals, whose
    /// watch neither takes the test process's signals nor sends one into it.
    /// Never null.
    std::shared_ptr<ShutdownSignals> shutdownSignals = processShutdownSignals();
    /// How the daemon keeps its workspace across a restart: restored at start from the snapshot file,
    /// written while it serves and as it ends (workspaceFor). An empty `snapshotPath` (the default, a test's
    /// bare `DaemonConfig{}`) keeps nothing and offers no Capability::WorkspaceRestore; `contour daemon`
    /// sets it from `daemon.restore`.
    WorkspacePersistenceConfig persistence {};
    /// What the composition root could not start as configured once it had taken a handover over -- a
    /// configuration file that no longer loads, a profile it no longer names, a credential gone -- and serves
    /// on without rather than ending, which would hang up every program the handover carried. Each is logged
    /// and told to the first client that attaches. Empty for none, and always for a daemon that starts
    /// afresh, which refuses to start instead.
    std::vector<std::string> degradations {};
    /// What the daemon upgrades itself live with when a client asks (UpgradeDaemon); nullopt for a daemon
    /// that cannot, which refuses every upgrade NotSupported and offers no Capability::LiveUpgrade. The
    /// upgrade states this daemon's own release and instance.
    std::optional<LiveUpgradeServices> liveUpgrade {};
    /// What the daemon tells its PTY keeper about keeping it; read only by a daemon that runs behind one.
    KeeperSettings keeper {};
};

/// Creates the directory @p socketPath lives in owner-only, or checks that it is safe, as the
/// daemon's listener does when it binds there.
///
/// What runs before anything else could create that directory with looser permissions: the default
/// log file (daemonLogPath()) lies in it, and a log sink creates its parent with the umask's mode,
/// 0755 under the usual 022, which the listener then refuses as world-accessible. POSIX only; a no-op
/// on Windows, and for a socket named in the current directory, whose directory is not ours to change.
/// @param socketPath The daemon's control socket.
/// @return Nothing, or why the directory is unusable.
[[nodiscard]] std::expected<void, std::string> prepareSocketDirectory(
    std::filesystem::path const& socketPath);

/// The policy every hosted session's kitty file media are read under: @p config's settings, completed by
/// the daemon's own `$TMPDIR` (from @p env), its home (DaemonConfig::homeDirectory, the one `~` was resolved
/// against) and its user, since files are read where the application wrote them.
/// @param env The daemon's environment.
/// @param config The daemon's configuration.
/// @return The media policy of the daemon's hosted sessions.
[[nodiscard]] vtbackend::kitty_graphics::MediaPolicy kittyMediaPolicyOf(core::Environment const& env,
                                                                        DaemonConfig const& config);

/// Runs the daemon: binds the hardened control socket, serves connections until a shutdown is asked
/// for (see ShutdownCause), then shuts down cleanly. Blocks the calling thread.
///
/// A daemon that takes over from a handover (@p image) never ends for what it cannot start as configured:
/// an endpoint it can neither inherit nor bind, a TCP listener whose TLS cannot be built, are skipped, logged
/// and told to the first client, and the adopted programs are served on whatever remains.
/// @param config The daemon configuration.
/// @param image What the daemon this one took over from handed over in a live upgrade (an exec in place, or a
///        successor process); nullopt for a daemon that starts afresh. When set, the daemon is the same run
///        going on: it states the image's instance in place of DaemonConfig::instance, serves on the
///        listening sockets the image names instead of binding new ones (binding only those it names none
///        for), takes every session over (SessionHostConfig::handover) in place of restoring
///        DaemonConfig::persistence's snapshot or realizing DaemonConfig::startupLayout, applying
///        DaemonConfig::profiles to them as a configuration reload would. Consumed: each part goes to what
///        takes it over -- the listeners, the host, a listener's TLS -- and none is kept beside it, the TLS
///        private keys it carries included.
/// @param keeper The link to the PTY keeper this daemon runs behind, past its handshake; nullopt for a daemon
///        that runs without one. With one, the daemon deposits every listener it serves with the keeper,
///        tells it once it serves (keeper::Serving, with DaemonConfig::keeper), says it is alive every
///        KeeperHeartbeatInterval, and announces its shutdown (keeper::Shutdown) before any listener
///        closes; when the keeper is gone, it shuts down (ShutdownCause::KeeperLost). A Recovered start
///        serves on the listeners the keeper kept, and carries on as a handed-over one does
///        (StartContinuity). POSIX only.
/// @return The process exit code (EXIT_SUCCESS on clean shutdown).
[[nodiscard]] int runDaemon(DaemonConfig const& config,
                            std::optional<handover::HandoverImage> image = std::nullopt,
                            std::optional<keeperlink::KeeperAttachment> keeper = std::nullopt);

/// Starts @p commandLine as a detached daemon and blocks until it is serving.
///
/// What `contour daemon --background` runs. The caller supplies the whole argv rather than
/// options to rebuild one from: the CLI surface lives in `src/contour`, and the backgrounding
/// daemon relaunches ITSELF, so replaying its own tokens is both exact and immune to a new
/// option being forgotten here (see core::cli::App::commandLine).
///
/// Returning means the daemon ACCEPTS — not merely that the process started. A `--background`
/// that returned earlier would hand the shell back before a bind failure could surface, which
/// is indistinguishable to the user from a daemon that started and immediately died.
/// @param commandLine The full argv for the daemon process (argv[0] first); must NOT itself
///        carry `--background`, or the child would background in turn and never bind.
/// @param socketPath The control socket the spawned daemon binds; readiness is probed on the
///        native endpoint beside it.
/// @param placement Places the daemon before it runs, as a session's shell is placed, so that it
///        lives in no tab's resource domain. POSIX only.
/// @param timeout How long to wait for it to accept connections.
/// @return EXIT_SUCCESS once it is serving, EXIT_FAILURE on spawn failure or timeout.
[[nodiscard]] int runDaemonDetached(std::vector<std::string> commandLine,
                                    std::filesystem::path const& socketPath,
                                    vtpty::ProcessPlacement& placement,
                                    std::chrono::seconds timeout = std::chrono::seconds(5));

} // namespace vthost
