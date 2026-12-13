// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Where the workspace snapshot lives and how it is written and read: atomically, durably, privately, and
/// without ever losing the last good workspace.
///
/// A write goes to a private temporary sibling, which is synced to the disk before it is renamed over the
/// file, and the rename is synced too (core::platform::FileSystem::syncFile()): a daemon crash, a power loss
/// or a kernel crash at any point leaves either the previous snapshot or the new one, whole. The temporary
/// file is created exclusively, so a link planted in its place is not followed; the content is then written
/// by name, which would follow a link swapped in between, but only the user can do that inside the `0700`
/// directory.
///
/// A restore never destroys the file it reads. beginRestore() moves `<file>` to `<file>.restored`; the first
/// successful periodic write after a restore that realized something deletes it (confirmRestored()). A
/// restore that realized nothing leaves it for one more attempt at the next start, then sets it aside as
/// `<file>.failed`.

#include <core/platform/FileSystem.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <vthost/FilePrivacy.hpp>
#include <vthost/SessionSnapshot.hpp>

namespace vthost
{

/// What load() found.
enum class LoadVerdict : std::uint8_t
{
    Absent = 0,  ///< No snapshot file.
    Empty,       ///< A readable snapshot of nothing: the daemon was stopped, or held no session.
    Restorable,  ///< A workspace to bring back.
    SetAside,    ///< The file was damaged and has been renamed to `<file>.corrupt`.
    Unsupported, ///< Written by a newer format; left in place.
    Unreadable,  ///< The file could not be read at all.
};

/// Which file a load read.
enum class RestoreSource : std::uint8_t
{
    Snapshot = 0,   ///< `<file>`.
    PendingRestore, ///< `<file>.restored`, left by a restore that realized nothing.
};

/// What a restore came to.
enum class RestoreOutcome : std::uint8_t
{
    NothingRealized = 0,
    Realized,
};

/// The result of load().
struct LoadResult
{
    LoadVerdict verdict = LoadVerdict::Absent;
    RestoreSource source = RestoreSource::Snapshot;
    std::optional<WorkspaceSnapshot> snapshot {}; ///< Set for Restorable only.
    std::size_t droppedHistories = 0;
    std::string detail {}; ///< For a log line: what was wrong, when anything was.
};

/// What a load does with a damaged file.
enum class DamagedSnapshot : std::uint8_t
{
    SetAside = 0, ///< Renames it `<file>.corrupt` (LoadVerdict::SetAside).
    LeftInPlace,  ///< Leaves it, reporting it unreadable: a load that must change nothing.
};

/// The step of a store operation that failed.
enum class StoreStep : std::uint8_t
{
    CreateDirectory = 0,
    Restrict,
    WriteTemporary,
    SyncTemporary, ///< The temporary file could not be flushed to the disk; the previous snapshot stays.
    Replace,
    SyncDirectory, ///< The rename landed but was not flushed to the disk; a power loss may undo it.
};

/// Why a store operation failed.
struct StoreFailure
{
    StoreStep step;
    std::string detail;
};

/// One snapshot file.
class SessionSnapshotStore
{
  public:
    /// @param fileSystem The file system the snapshot lives on, and the durability calls reach the disk
    ///        through.
    /// @param privacy Makes what the store creates the user's alone.
    /// @param path The snapshot file.
    SessionSnapshotStore(core::platform::FileSystem const& fileSystem,
                         IFilePrivacy const& privacy,
                         std::filesystem::path path);

    /// Replaces the snapshot with @p snapshot: a private temporary sibling, synced, then renamed over the
    /// file, and the rename synced. On a failure before the rename the previous snapshot stays and no
    /// temporary file is left.
    /// @param snapshot The workspace.
    [[nodiscard]] std::expected<void, StoreFailure> write(WorkspaceSnapshot const& snapshot) const;

    /// Writes an empty snapshot.
    [[nodiscard]] std::expected<void, StoreFailure> clear() const;

    /// Writes an empty snapshot and drops `<file>.restored`, which load() would otherwise prefer: what a
    /// stop that discards the workspace leaves, also when no daemon runs to write it.
    [[nodiscard]] std::expected<void, StoreFailure> discard() const;

    /// Reads `<file>.restored` when present, else `<file>`. A damaged file is renamed `.corrupt`.
    [[nodiscard]] LoadResult load() const;

    /// Reads the newer of `<file>` and `<file>.restored`, and changes nothing: a damaged file is left where
    /// it is (LoadVerdict::Unreadable). What a daemon restarted after a crash reads, so that a crash loop can
    /// never turn the snapshot into a `.restored`, `.failed` or `.corrupt` file. Unlike load(), which prefers
    /// the
    /// `.restored` copy for its retry, it wants the workspace last written.
    [[nodiscard]] LoadResult peek() const;

    /// Moves `<file>` to `<file>.restored` before a restore realizes it; a no-op for a load that came
    /// from `.restored`.
    /// @param source What load() read.
    [[nodiscard]] std::expected<void, StoreFailure> beginRestore(RestoreSource source) const;

    /// Closes a restore. A realized one leaves `.restored` for confirmRestored(); one that realized
    /// nothing, on its second attempt (@p source PendingRestore), renames it `<file>.failed`.
    /// @param source What load() read.
    /// @param outcome Whether any pane came back.
    [[nodiscard]] std::expected<void, StoreFailure> endRestore(RestoreSource source,
                                                               RestoreOutcome outcome) const;

    /// Deletes `<file>.restored`; the first successful periodic write after a realized restore calls it.
    [[nodiscard]] std::expected<void, StoreFailure> confirmRestored() const;

    /// @return The snapshot file's path.
    [[nodiscard]] std::filesystem::path const& path() const noexcept { return _path; }

  private:
    [[nodiscard]] LoadResult loadFile(std::filesystem::path const& file,
                                      RestoreSource source,
                                      DamagedSnapshot damaged) const;
    [[nodiscard]] std::filesystem::path sibling(std::string_view suffix) const;

    core::platform::FileSystem const& _fileSystem;
    IFilePrivacy const& _privacy;
    std::filesystem::path _path;
};

/// @param name A daemon's name.
/// @return Whether it can name a file beneath a directory: not empty, and holding none of `/`, `\`, `:`,
///         NUL or `..`, which would leave the directory (`:` on Windows, where `C:x` replaces the whole
///         path it is appended to) or end the name.
/// @see validateDaemonName(), the full rules a name the user gives a new daemon is held to.
[[nodiscard]] bool isFileSafeDaemonName(std::string_view name);

/// `<stateDirectory>/sessions/<name>.snapshot`.
/// @param stateDirectory The daemon's state directory (`daemonStateDirectory(...)`, StatePath.hpp).
/// @param name The daemon's name.
/// @return The path; nullopt for a name that is empty or holds `/`, `\`, `:`, NUL or `..`.
[[nodiscard]] std::optional<std::filesystem::path> sessionSnapshotPath(
    std::filesystem::path const& stateDirectory, std::string_view name);

/// @param socket A daemon's socket.
/// @return The 16 hex digits of the FNV-1a 64 of @p socket's lexically normal path, UTF-8: what tells the
///         state files of the daemons at two sockets apart.
[[nodiscard]] std::string socketPathHash(std::filesystem::path const& socket);

/// The snapshot file of the daemon named @p name that listens on @p socket: its name's own
/// (sessionSnapshotPath) when @p socket is the one its name would run on, else
/// `<stateDirectory>/sessions/<name>@<hash>.snapshot`, the hash being the 16 hex digits of the FNV-1a 64 of
/// the socket's path. A daemon at a socket of its own, beside the one its name runs, so never restores or
/// overwrites that one's workspace.
/// @param stateDirectory The daemon's state directory.
/// @param name The daemon's name.
/// @param socket The socket the daemon listens on; canonical, as @p namedSocket.
/// @param namedSocket The socket its name would run on (namedSocketPath, SocketPath.hpp).
/// @return The path; nullopt where sessionSnapshotPath gives none.
[[nodiscard]] std::optional<std::filesystem::path> daemonSnapshotPath(
    std::filesystem::path const& stateDirectory,
    std::string_view name,
    std::filesystem::path const& socket,
    std::filesystem::path const& namedSocket);

/// The durable store's directory of the daemon-world extension @p extension of the daemon named @p name
/// that listens on @p socket: `<stateDirectory>/extensions/<name>/<extension>/store`, the name spelled
/// `<name>@<hash>` exactly where daemonSnapshotPath() adds the hash (a socket other than the name's own),
/// so that two daemons sharing a state directory never share a store.
/// @param stateDirectory The daemon's state directory.
/// @param name The daemon's name.
/// @param socket The socket the daemon listens on; canonical, as @p namedSocket.
/// @param namedSocket The socket its name would run on.
/// @param extension What the configuration calls the extension.
/// @return The directory; nullopt for a name or an extension name that cannot name a file
///         (isFileSafeDaemonName).
[[nodiscard]] std::optional<std::filesystem::path> daemonExtensionStoreDirectory(
    std::filesystem::path const& stateDirectory,
    std::string_view name,
    std::filesystem::path const& socket,
    std::filesystem::path const& namedSocket,
    std::string_view extension);

/// The registry of the agent panes the daemon-world extension @p extension opened (@see OwnedPaneStore):
/// `owned-panes` beside its store, in the directory daemonExtensionStoreDirectory() names the store's parent.
/// @param stateDirectory The daemon's state directory.
/// @param name The daemon's name.
/// @param socket The socket the daemon listens on; canonical, as @p namedSocket.
/// @param namedSocket The socket its name would run on.
/// @param extension What the configuration calls the extension.
/// @return The file; nullopt where daemonExtensionStoreDirectory() names no directory.
[[nodiscard]] std::optional<std::filesystem::path> daemonExtensionPanesFile(
    std::filesystem::path const& stateDirectory,
    std::string_view name,
    std::filesystem::path const& socket,
    std::filesystem::path const& namedSocket,
    std::string_view extension);

} // namespace vthost
