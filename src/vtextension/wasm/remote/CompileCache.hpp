// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The parent's cache of the code its extension hosts compiled: a size-capped, least-recently-used set of
/// artifacts on disk, keyed by what the code was compiled from and for.
///
/// Two Contour processes (the GUI and the daemon) share one directory (CacheDirectory.hpp), so nothing here
/// assumes it is alone: an entry is written under a temporary name and replaced into place atomically, an
/// entry that vanishes under a concurrent eviction is a miss, and an eviction tolerates an entry another
/// process removed first.
///
/// Nothing here vouches for an entry's content. The engine checks an artifact's digest (6.1.1) before it
/// deserializes it, which catches a corrupt, truncated or stale entry but not a deliberately forged one: the
/// same user can write both. What contains a tampered entry is that it runs only inside the host's
/// sandbox, for the same module, and that a host dying in a Load drops the entry it carried (D116).

#include <core/platform/FileSystem.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <vtextension/wasm/remote/CacheDirectory.hpp>
#include <vtextension/wasm/remote/proto/Pdu.hpp>

namespace vtextension::wasm::remote
{

/// What an artifact is cached under: 64 lower-case hexadecimal digits of a SHA-256.
struct ArtifactKey
{
    std::string hex; ///< The digest, spelled in lower-case hexadecimal.

    [[nodiscard]] bool operator==(ArtifactKey const&) const = default;
};

/// The key of the code a runtime of @p fingerprint compiles from @p module under @p runtime's limits, in the
/// host of @p hostId.
///
/// SHA-256(SHA-256(module) ‖ fingerprint ‖ memoryBytes ‖ stackBytes ‖ tableElements ‖ SHA-256(hostId)), each
/// limit as eight little-endian bytes. Everything but the fingerprint is of fixed size, so the fingerprint
/// cannot be read as its neighbours. The host's id keeps the cache within the boundary hosts draw between
/// extensions: code one extension's host compiled is never loaded into another's, whatever their bytes.
/// @param module The module's bytes.
/// @param fingerprint The engine's artifact fingerprint (RuntimeCreated::artifactFingerprint).
/// @param runtime The limits the runtime was created with; only those three fields enter the key.
/// @param hostId The host the module runs in (ModuleIdentity::key); empty for a host of its own.
/// @return The key.
[[nodiscard]] ArtifactKey artifactKey(std::span<std::byte const> module,
                                      std::string_view fingerprint,
                                      proto::CreateRuntime const& runtime,
                                      std::string_view hostId);

/// Whether @p hex spells a key artifactKey() could have made: exactly 64 lower-case hexadecimal digits.
/// @param hex The candidate.
/// @return Whether it is a well-formed key.
[[nodiscard]] bool isWellFormedArtifactKey(std::string_view hex) noexcept;

/// Why an artifact store could not do what it was asked.
enum class CacheError : uint8_t
{
    NotFound, ///< There is no such entry, or it vanished under a concurrent process.
    Io,       ///< The entry is there, or should be, but could not be read, written or removed.
    TooLarge, ///< The entry is larger than proto::MaxArtifactBytes, and was not read or written.
};

/// One entry of an artifact store, as its listing describes it.
struct StoredArtifact
{
    ArtifactKey key;                          ///< What it is stored under.
    uint64_t bytes = 0;                       ///< Its size.
    std::filesystem::file_time_type lastUsed; ///< When it was written or last found: its LRU recency (D114).
};

/// Where entries live: a store the cache is handed (DI), native or in memory.
class IArtifactStore
{
  public:
    virtual ~IArtifactStore() = default;

    /// Reads the entry stored under @p key.
    /// @param key The entry.
    /// @return Its bytes; NotFound when there is none; TooLarge when it exceeds proto::MaxArtifactBytes; Io
    ///         when it is there but cannot be read, or holds other than the size it was listed with.
    [[nodiscard]] virtual std::expected<std::vector<std::byte>, CacheError> read(
        ArtifactKey const& key) const = 0;

    /// Stores @p bytes under @p key, replacing what was there, so that a reader finds the old entry or the
    /// new one and never a part of either.
    /// @param key The entry.
    /// @param bytes Its content.
    /// @return Nothing, or why it could not be stored. A failed write leaves no entry and nothing else.
    [[nodiscard]] virtual std::expected<void, CacheError> write(ArtifactKey const& key,
                                                                std::span<std::byte const> bytes) = 0;

    /// Marks the entry under @p key as used now, for its LRU recency.
    /// @param key The entry.
    /// @return Nothing, or why it could not be marked.
    [[nodiscard]] virtual std::expected<void, CacheError> touch(ArtifactKey const& key) = 0;

    /// Removes the entry under @p key.
    /// @param key The entry.
    /// @return Nothing; NotFound when it was gone already, or when what has the entry's name is no entry.
    [[nodiscard]] virtual std::expected<void, CacheError> remove(ArtifactKey const& key) = 0;

    /// Removes what writes that never finished left behind: a process killed mid-write leaves its
    /// temporary file. Only the store's own temporary files are removed, and only those untouched for
    /// AbandonedWriteAge, so that a write still in flight in another process is never cut short.
    virtual void sweepAbandonedWrites() = 0;

    /// @return Every entry the store holds; nothing else it may find where it keeps them.
    [[nodiscard]] virtual std::expected<std::vector<StoredArtifact>, CacheError> list() const = 0;
};

/// The cache the parent consults before it asks a host to compile, and fills after a host did.
///
/// Best effort throughout: a store that fails makes a miss, never an error the caller must handle, since
/// the host can always compile the module again. Thread-safe.
class ICompileCache
{
  public:
    virtual ~ICompileCache() = default;

    /// Looks up the artifact under @p key, and on a hit marks it as used.
    /// @param key What to look up.
    /// @return The artifact, or none on a miss (also one an unreadable or vanished entry makes).
    [[nodiscard]] virtual std::optional<std::vector<std::byte>> find(ArtifactKey const& key) = 0;

    /// Keeps @p artifact under @p key, then sweeps abandoned writes and evicts the least recently used
    /// entries until the cache fits its cap. An artifact larger than the cap is not kept, and an entry
    /// larger than the cap that another process left is removed.
    /// @param key What to keep it under.
    /// @param artifact The compiled code.
    virtual void store(ArtifactKey const& key, std::span<std::byte const> artifact) = 0;

    /// Forgets the entry under @p key, as after a host died loading it (D116). Returns at once, whatever the
    /// cache is doing meanwhile -- it is called from the thread that watches every host, which must not wait
    /// on a file system. No find() made after this returned finds the entry. Its file is removed by the next
    /// find() or store(), before it does anything else, or as the cache goes; one that cannot be removed then
    /// stays dropped, and is tried again. Another process sharing the store may find it until the file is
    /// gone.
    /// @param key The entry.
    virtual void drop(ArtifactKey const& key) = 0;
};

/// The cap a compile cache holds its entries to unless told otherwise.
inline constexpr uint64_t DefaultCompileCacheBytes = uint64_t { 256 } * 1024 * 1024;

/// A compile cache over @p store.
/// @param store Where its entries live.
/// @param capBytes How many bytes of entries it keeps, at most, after each store.
/// @return The cache.
[[nodiscard]] std::shared_ptr<ICompileCache> makeCompileCache(std::unique_ptr<IArtifactStore> store,
                                                              uint64_t capBytes = DefaultCompileCacheBytes);

/// An artifact store that is @p inner, and calls @p report the first time @p inner fails `Io`: so that a
/// cache that cannot be used is noted once, rather than once for every module loaded past it. Every other
/// answer, and every later failure, passes through unnoted: a missing entry is a miss, and an oversized one
/// is removed.
/// @param inner The store decorated.
/// @param report What notes the failure; called at most once, from whichever thread met it.
/// @return The store.
[[nodiscard]] std::unique_ptr<IArtifactStore> makeReportingArtifactStore(
    std::unique_ptr<IArtifactStore> inner, std::function<void()> report);

/// How long a temporary file goes unwritten before sweepAbandonedWrites() takes its write for abandoned.
inline constexpr auto AbandonedWriteAge = std::chrono::hours { 1 };

/// The native store's clock: what "now" is on the file system's clock, and how an entry's last-write time
/// is set to it. Setting it is the one operation the store needs that core::platform::FileSystem does not
/// offer (D114), so a seam of its own; a test over an in-memory file system injects both.
class IEntryTimes
{
  public:
    virtual ~IEntryTimes() = default;

    /// @return The current time, on the clock file times are kept in.
    [[nodiscard]] virtual std::filesystem::file_time_type now() const = 0;

    /// Sets @p path's last-write time to now().
    /// @param path The file.
    /// @return Nothing, or why it could not be set.
    [[nodiscard]] virtual std::expected<void, std::string> touch(std::filesystem::path const& path) const = 0;
};

/// @return The real file system's times: std::filesystem::file_time_type::clock and last_write_time().
[[nodiscard]] IEntryTimes const& nativeEntryTimes() noexcept;

/// Who owns a file: the other thing the native store asks of the system that core::platform::FileSystem does
/// not offer, and so a seam of its own, which a test over an in-memory file system injects.
class IEntryOwnership
{
  public:
    virtual ~IEntryOwnership() = default;

    /// @param path The file or directory, its links followed.
    /// @return Whether it belongs to the user this process runs as; false where that cannot be told.
    [[nodiscard]] virtual bool isOwnedByCurrentUser(std::filesystem::path const& path) const = 0;
};

/// @return The real system's answer: the owner stat() reports against the effective user on POSIX. On
///         Windows every file counts as the user's own, as the per-user profile the cache lives in is what
///         keeps it private there.
[[nodiscard]] IEntryOwnership const& nativeEntryOwnership() noexcept;

/// An artifact store in @p directory, holding each entry as `<key>.artifact`.
///
/// Before each write the directory is created if need be and made its owner's only (0700), whoever made it;
/// each entry is created readable and writable by its owner only (0600). Nothing is read, listed, touched or
/// removed unless the directory is the user's own and exactly 0700 (`Io` otherwise, which a reporting store
/// notes), and an entry is a miss unless it is the user's own and exactly 0600: anyone who can write where
/// the cache lives could otherwise plant code the user's hosts run. On Windows, where neither bit set
/// applies, the per-user profile the directory lives in is what keeps it private, and only the names are
/// checked. A file of any other name is never read and never removed, nor is a symbolic link of an entry's
/// name followed.
/// @param fileSystem The file system it lives on; must outlive the store.
/// @param directory The directory, as compileCacheDirectory() names it.
/// @return The store, which keeps its times through nativeEntryTimes().
[[nodiscard]] std::unique_ptr<IArtifactStore> makeNativeArtifactStore(
    core::platform::FileSystem const& fileSystem, std::filesystem::path directory);

/// An artifact store in @p directory, keeping its times through @p times and asking @p ownership who owns
/// its files, held to @p platform's rules: what a test over an in-memory file system injects. Otherwise as
/// the two-argument overload.
/// @param fileSystem The file system it lives on; must outlive the store.
/// @param directory The directory.
/// @param times Its clock, and what touches its entries; must outlive the store.
/// @param ownership Who owns its directory and entries; must outlive the store.
/// @param platform Whose rules keep it private: modes and owners on POSIX, the profile on Windows.
/// @return The store.
[[nodiscard]] std::unique_ptr<IArtifactStore> makeNativeArtifactStore(
    core::platform::FileSystem const& fileSystem,
    std::filesystem::path directory,
    IEntryTimes const& times,
    IEntryOwnership const& ownership,
    CachePlatform platform = NativeCachePlatform);

} // namespace vtextension::wasm::remote
