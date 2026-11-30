// SPDX-License-Identifier: Apache-2.0
#include <vtextension/wasm/remote/CompileCache.hpp>

#ifndef _WIN32
    #include <sys/stat.h>

    #include <unistd.h>
#endif

#include <core/Sha256.hpp>
#include <core/Utf8Path.hpp>
#include <core/Utils.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <functional>
#include <ios>
#include <istream>
#include <limits>
#include <mutex>
#include <ostream>
#include <ranges>
#include <set>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>

namespace vtextension::wasm::remote
{

namespace
{
    /// What an entry's file name ends in, after its key.
    constexpr auto EntrySuffix = std::string_view { ".artifact" };

    /// How many digits a key spells.
    constexpr auto KeyDigits = std::size_t { 64 };

    /// How many temporary names a write tries before it gives up: each one taken is another process's
    /// write in flight, or one a crash left behind.
    constexpr auto TemporaryNameAttempts = 64U;

    /// What a temporary file's name ends in, after its key and its number.
    constexpr auto TemporarySuffix = std::string_view { ".partial" };

    /// @return The name of @p key's temporary file numbered @p sequence: `.<key>.<sequence>.partial`. It ends
    /// in
    ///         neither the entry suffix nor a key, so no listing takes it for an entry.
    [[nodiscard]] std::string temporaryName(ArtifactKey const& key, uint32_t sequence)
    {
        return std::format(".{}.{}{}", key.hex, sequence, TemporarySuffix);
    }

    /// @return Whether @p name is one temporaryName() spells, and so a file only a store writes.
    [[nodiscard]] bool isTemporaryName(std::string_view name) noexcept
    {
        if (!name.starts_with('.') || !name.ends_with(TemporarySuffix))
            return false;
        auto const middle = name.substr(1, name.size() - 1 - TemporarySuffix.size()); // <key>.<sequence>
        if (middle.size() < KeyDigits + 2 || middle[KeyDigits] != '.')
            return false;
        auto const isDigit = [](char ch) {
            return ch >= '0' && ch <= '9';
        };
        return isWellFormedArtifactKey(middle.substr(0, KeyDigits))
               && std::ranges::all_of(middle.substr(KeyDigits + 1), isDigit);
    }

    /// @return @p total + @p bytes, or the largest total there is where that sum has none.
    [[nodiscard]] constexpr uint64_t saturatingAdd(uint64_t total, uint64_t bytes) noexcept
    {
        return bytes > std::numeric_limits<uint64_t>::max() - total ? std::numeric_limits<uint64_t>::max()
                                                                    : total + bytes;
    }

    /// The real file system's times.
    class NativeEntryTimes final: public IEntryTimes
    {
      public:
        [[nodiscard]] std::filesystem::file_time_type now() const override
        {
            return std::filesystem::file_time_type::clock::now();
        }

        [[nodiscard]] std::expected<void, std::string> touch(std::filesystem::path const& path) const override
        {
            auto ec = std::error_code {};
            std::filesystem::last_write_time(path, now(), ec);
            if (ec)
                return std::unexpected { std::format(
                    "Cannot touch '{}': {}", core::pathToUtf8(path), ec.message()) };
            return {};
        }
    };

    /// The real system's owners (nativeEntryOwnership()).
    class NativeEntryOwnership final: public IEntryOwnership
    {
      public:
        [[nodiscard]] bool isOwnedByCurrentUser(
            [[maybe_unused]] std::filesystem::path const& path) const override
        {
#ifdef _WIN32
            return true;
#else
            struct ::stat status {};
            return ::stat(path.c_str(), &status) == 0 && status.st_uid == ::geteuid();
#endif
        }
    };

    /// @return @p value as eight little-endian bytes.
    [[nodiscard]] std::array<std::byte, 8> littleEndian(uint64_t value) noexcept
    {
        auto bytes = std::array<std::byte, 8> {};
        for (auto& byte: bytes)
        {
            byte = static_cast<std::byte>(value & 0xFFU);
            value >>= 8U;
        }
        return bytes;
    }

    /// The cache over a store: the LRU policy and the cap, nothing of where the entries live.
    class CompileCache final: public ICompileCache
    {
      public:
        CompileCache(std::unique_ptr<IArtifactStore> store, uint64_t capBytes):
            _store { std::move(store) }, _capBytes { capBytes }
        {
        }

        CompileCache(CompileCache const&) = delete;
        CompileCache(CompileCache&&) = delete;
        CompileCache& operator=(CompileCache const&) = delete;
        CompileCache& operator=(CompileCache&&) = delete;

        /// Removes what was dropped and not removed yet: a cache that goes leaves no dropped entry behind for
        /// the next process. What cannot be removed now stays; at exit there is no one left to retry.
        ~CompileCache() override
        {
            auto const lock = std::scoped_lock { _mutex };
            removeDropped();
        }

        [[nodiscard]] std::optional<std::vector<std::byte>> find(ArtifactKey const& key) override
        {
            auto const lock = std::scoped_lock { _mutex };
            removeDropped();
            // Dropped, and its file not removable yet: not served all the same.
            if (isDropped(key))
                return std::nullopt;
            auto bytes = _store->read(key);
            if (!bytes)
            {
                // An entry too large to read is one no store of ours wrote; it only takes up room.
                if (bytes.error() == CacheError::TooLarge)
                    std::ignore = _store->remove(key);
                return std::nullopt;
            }
            // A hit whose recency could not be refreshed is a hit all the same: it may be evicted sooner.
            std::ignore = _store->touch(key);
            return std::move(*bytes);
        }

        void store(ArtifactKey const& key, std::span<std::byte const> artifact) override
        {
            auto const lock = std::scoped_lock { _mutex };
            removeDropped();
            if (artifact.size() > _capBytes)
                return;
            // What was dropped under this key goes with the new code replacing it -- before the write, so
            // that a drop() made while it writes stands -- and stays dropped if the write fails.
            auto const wasDropped = [&] {
                auto const lock = std::scoped_lock { _droppedMutex };
                return _dropped.erase(key.hex) != 0;
            }();
            if (!_store->write(key, artifact))
            {
                if (wasDropped)
                {
                    auto const lock = std::scoped_lock { _droppedMutex };
                    _dropped.insert(key.hex);
                }
                return;
            }
            _store->sweepAbandonedWrites();
            evictToCap(key);
        }

        void drop(ArtifactKey const& key) override
        {
            // Never under _mutex, which a store holds across its write and its sweep: a host's death is
            // dropped from the supervisor's thread, which must not wait on a file system.
            auto const lock = std::scoped_lock { _droppedMutex };
            _dropped.insert(key.hex);
        }

      private:
        /// Removes every entry drop() was asked to forget since the last time; under _mutex, first thing in
        /// every find() and store(), so that no find() after a drop() returned finds the entry. A key whose
        /// entry could not be removed (anything but removed, or gone already) stays dropped, for the next
        /// try, and is not served meanwhile.
        void removeDropped()
        {
            auto dropped = [this] {
                auto const lock = std::scoped_lock { _droppedMutex };
                return std::exchange(_dropped, {});
            }();
            std::erase_if(dropped, [this](std::string const& hex) {
                auto const removed = _store->remove(ArtifactKey { .hex = hex });
                return removed || removed.error() == CacheError::NotFound;
            });
            if (dropped.empty())
                return;
            auto const lock = std::scoped_lock { _droppedMutex };
            _dropped.merge(dropped);
        }

        /// @return Whether @p key was dropped, and its entry not removed yet.
        [[nodiscard]] bool isDropped(ArtifactKey const& key)
        {
            auto const lock = std::scoped_lock { _droppedMutex };
            return _dropped.contains(key.hex);
        }

        /// Removes the least recently used entries but @p kept until the rest fit the cap.
        void evictToCap(ArtifactKey const& kept)
        {
            auto entries = _store->list();
            if (!entries)
                return;
            // An entry larger than the cap is not one any cache kept (store() refuses it), so it is removed
            // rather than counted: two of a size near 2^63 would otherwise wrap the total round to nothing.
            auto const oversized = std::ranges::partition(
                *entries, [&](StoredArtifact const& entry) { return entry.bytes <= _capBytes; });
            for (auto const& entry: oversized)
                std::ignore = _store->remove(entry.key);
            entries->erase(oversized.begin(), oversized.end());

            auto total = uint64_t { 0 };
            for (auto const& entry: *entries)
                total = saturatingAdd(total, entry.bytes);
            if (total <= _capBytes)
                return;

            // Oldest first; the key breaks a tie, so that two processes evicting at once agree on the order.
            std::ranges::sort(*entries, {}, [](StoredArtifact const& entry) {
                return std::tie(entry.lastUsed, entry.key.hex);
            });
            for (auto const& entry: *entries)
            {
                if (total <= _capBytes)
                    break;
                if (entry.key == kept)
                    continue;
                // Gone already is as good as removed: another process evicted it first.
                if (auto const removed = _store->remove(entry.key);
                    removed || removed.error() == CacheError::NotFound)
                    total -= entry.bytes;
            }
        }

        std::mutex _mutex;                      ///< Serializes this process's use of the store.
        std::unique_ptr<IArtifactStore> _store; ///< Where the entries live.
        uint64_t _capBytes;                     ///< How many bytes of entries are kept, at most.
        std::mutex _droppedMutex;       ///< Guards _dropped alone, and is never held across the store's I/O.
        std::set<std::string> _dropped; ///< The keys drop() was asked to forget, not removed yet.
    };

    /// Entries as files `<key>.artifact` in one directory of a core::platform::FileSystem.
    class NativeArtifactStore final: public IArtifactStore
    {
      public:
        NativeArtifactStore(core::platform::FileSystem const& fileSystem,
                            std::filesystem::path directory,
                            IEntryTimes const& times,
                            IEntryOwnership const& ownership,
                            CachePlatform platform):
            _fileSystem { fileSystem },
            _directory { std::move(directory) },
            _times { times },
            _ownership { ownership },
            _platform { platform }
        {
        }

        [[nodiscard]] std::expected<std::vector<std::byte>, CacheError> read(
            ArtifactKey const& key) const override
        {
            if (!isWellFormedArtifactKey(key.hex))
                return std::unexpected { CacheError::NotFound };
            if (auto const usable = privateDirectory(); !usable)
                return std::unexpected { usable.error() };
            auto const path = entryPath(key);
            if (!isPrivateEntry(path))
                return std::unexpected { CacheError::NotFound };
            auto const size = _fileSystem.fileSize(path);
            if (!size)
                return std::unexpected { missOrIo(path) };
            // Refused before a byte is read: the size is the file's word, and the cap bounds what is
            // believed.
            if (*size > proto::MaxArtifactBytes)
                return std::unexpected { CacheError::TooLarge };
            auto stream = _fileSystem.openRead(path);
            if (!stream)
                return std::unexpected { missOrIo(path) };

            auto bytes = std::vector<std::byte>(static_cast<std::size_t>(*size));
            (*stream)->read(reinterpret_cast<char*>(bytes.data()),
                            static_cast<std::streamsize>(bytes.size()));
            // Shorter or longer than it said: rewritten in place under the read, which no store of ours does.
            if (std::cmp_not_equal((*stream)->gcount(), bytes.size())
                || (*stream)->peek() != std::istream::traits_type::eof())
                return std::unexpected { CacheError::Io };
            return bytes;
        }

        [[nodiscard]] std::expected<void, CacheError> write(ArtifactKey const& key,
                                                            std::span<std::byte const> bytes) override
        {
            if (!isWellFormedArtifactKey(key.hex))
                return std::unexpected { CacheError::Io };
            if (bytes.size() > proto::MaxArtifactBytes)
                return std::unexpected { CacheError::TooLarge };
            if (!ensureDirectory())
                return std::unexpected { CacheError::Io };
            if (auto const usable = privateDirectory(); !usable)
                return std::unexpected { usable.error() };
            auto const temporary = createTemporary(key);
            if (!temporary)
                return std::unexpected { CacheError::Io };

            auto const target = entryPath(key);
            auto const placed = writeContent(*temporary, bytes)
                                    .and_then([&] { return _fileSystem.syncFile(*temporary); })
                                    .and_then([&] { return _fileSystem.replaceFile(*temporary, target); });
            if (!placed)
            {
                std::ignore = _fileSystem.remove(*temporary);
                return std::unexpected { CacheError::Io };
            }
            // The entry is in place either way; a directory that could not be synced only risks losing it to
            // a power cut, and a lost entry is a miss.
            std::ignore = _fileSystem.syncDirectory(_directory);
            return {};
        }

        [[nodiscard]] std::expected<void, CacheError> touch(ArtifactKey const& key) override
        {
            if (!isWellFormedArtifactKey(key.hex))
                return std::unexpected { CacheError::NotFound };
            if (auto const usable = privateDirectory(); !usable)
                return std::unexpected { usable.error() };
            auto const path = entryPath(key);
            if (!isPrivateEntry(path))
                return std::unexpected { CacheError::NotFound };
            if (!_times.touch(path))
                return std::unexpected { missOrIo(path) };
            return {};
        }

        [[nodiscard]] std::expected<void, CacheError> remove(ArtifactKey const& key) override
        {
            if (!isWellFormedArtifactKey(key.hex))
                return std::unexpected { CacheError::NotFound };
            // Nothing is removed from a directory that is not the user's alone: what is there is not ours.
            if (auto const usable = privateDirectory(); !usable)
                return std::unexpected { usable.error() };
            auto const path = entryPath(key);
            // A link or a directory of an entry's name is no entry, and is left where it is.
            if (!isEntryFile(path))
                return std::unexpected { CacheError::NotFound };
            auto const removed = _fileSystem.remove(path);
            if (!removed)
                return std::unexpected { missOrIo(path) };
            if (!*removed)
                return std::unexpected { CacheError::NotFound };
            return {};
        }

        void sweepAbandonedWrites() override
        {
            if (!privateDirectory())
                return;
            auto const listed = _fileSystem.listDirectory(_directory);
            if (!listed)
                return;
            auto const now = _times.now();
            for (auto const& entry: *listed)
            {
                if (entry.isSymlink || !entry.isRegularFile
                    || !isTemporaryName(core::pathToUtf8(entry.path.filename())))
                    continue;
                // One that vanishes first was another process's write finishing, or its sweep.
                auto const written = _fileSystem.lastWriteTime(entry.path);
                if (written && now - *written >= AbandonedWriteAge)
                    std::ignore = _fileSystem.remove(entry.path);
            }
        }

        [[nodiscard]] std::expected<std::vector<StoredArtifact>, CacheError> list() const override
        {
            if (auto const usable = privateDirectory(); !usable)
            {
                // No directory yet is no entries yet: nothing was ever written.
                if (usable.error() == CacheError::NotFound)
                    return std::vector<StoredArtifact> {};
                return std::unexpected { usable.error() };
            }
            auto const listed = _fileSystem.listDirectory(_directory);
            if (!listed)
                return std::unexpected { CacheError::Io };
            auto entries = std::vector<StoredArtifact> {};
            for (auto const& entry: *listed)
            {
                if (entry.isSymlink || !entry.isRegularFile)
                    continue;
                auto key = keyOfEntryName(core::pathToUtf8(entry.path.filename()));
                if (!key)
                    continue;
                // An entry that vanishes between the listing and these is another process's eviction.
                auto const size = _fileSystem.fileSize(entry.path);
                auto const lastUsed = _fileSystem.lastWriteTime(entry.path);
                if (!size || !lastUsed)
                    continue;
                entries.push_back(StoredArtifact {
                    .key = std::move(*key), .bytes = uint64_t { *size }, .lastUsed = *lastUsed });
            }
            return entries;
        }

      private:
        /// @return The key @p name is the entry of, or none when it names anything else.
        [[nodiscard]] static std::optional<ArtifactKey> keyOfEntryName(std::string_view name)
        {
            if (name.size() != KeyDigits + EntrySuffix.size() || !name.ends_with(EntrySuffix))
                return std::nullopt;
            auto const hex = name.substr(0, KeyDigits);
            if (!isWellFormedArtifactKey(hex))
                return std::nullopt;
            return ArtifactKey { .hex = std::string { hex } };
        }

        [[nodiscard]] std::filesystem::path entryPath(ArtifactKey const& key) const
        {
            return _directory / core::pathFromTrustedUtf8(key.hex + std::string { EntrySuffix });
        }

        /// @return Whether @p path is a regular file itself, not a link to one: the only kind of entry read
        /// or
        ///         touched.
        [[nodiscard]] bool isEntryFile(std::filesystem::path const& path) const
        {
            return !_fileSystem.isSymlink(path) && _fileSystem.isRegularFile(path);
        }

        /// @return Whether this platform's files carry modes and owners that keep them private (POSIX),
        /// rather
        ///         than a profile (Windows).
        [[nodiscard]] bool checksModes() const noexcept { return _platform == CachePlatform::Posix; }

        /// @return Nothing when the directory is the user's own, and no one else's to read or write (exactly
        ///         0700); NotFound when there is none yet; Io when it is anything else, which no cache uses.
        [[nodiscard]] std::expected<void, CacheError> privateDirectory() const
        {
            if (!_fileSystem.isDirectory(_directory))
                return std::unexpected { _fileSystem.exists(_directory) ? CacheError::Io
                                                                        : CacheError::NotFound };
            if (!checksModes())
                return {};
            auto const mode = _fileSystem.permissions(_directory);
            if (!mode || (*mode & std::filesystem::perms::all) != std::filesystem::perms::owner_all
                || !_ownership.isOwnedByCurrentUser(_directory))
                return std::unexpected { CacheError::Io };
            return {};
        }

        /// @return Whether @p path is an entry this store may have written: a regular file itself, and on
        ///         POSIX the user's own, readable and writable by them alone (exactly 0600). Anything else is
        ///         a miss, never read.
        [[nodiscard]] bool isPrivateEntry(std::filesystem::path const& path) const
        {
            using std::filesystem::perms;
            if (!isEntryFile(path))
                return false;
            if (!checksModes())
                return true;
            auto const mode = _fileSystem.permissions(path);
            return mode && (*mode & perms::all) == (perms::owner_read | perms::owner_write)
                   && _ownership.isOwnedByCurrentUser(path);
        }

        /// @return NotFound when @p path is gone, so that a failure is the concurrent removal it was; Io
        /// else.
        [[nodiscard]] CacheError missOrIo(std::filesystem::path const& path) const
        {
            return _fileSystem.exists(path) ? CacheError::Io : CacheError::NotFound;
        }

        /// Creates the directory unless it is there, and makes it its owner's only whoever made it: one this
        /// process created but crashed before restricting, or one another tool made, is restricted all the
        /// same. On Windows the bits map to the read-only attribute alone, which owner_all clears.
        [[nodiscard]] std::expected<void, std::string> ensureDirectory() const
        {
            using std::filesystem::perms;
            if (!_fileSystem.isDirectory(_directory))
                if (auto created = _fileSystem.createDirectories(_directory); !created)
                    return created;
            auto const current = _fileSystem.permissions(_directory);
            if (!current)
                return std::unexpected { current.error() };
            if ((*current & perms::all) == perms::owner_all)
                return {};
            return _fileSystem.setPermissions(_directory, perms::owner_all);
        }

        /// Creates an empty temporary file beside @p key's entry, owner-only, under a name no other writer
        /// holds (temporaryName()).
        [[nodiscard]] std::expected<std::filesystem::path, std::string> createTemporary(
            ArtifactKey const& key)
        {
            auto failure = std::string {};
            for ([[maybe_unused]] auto const attempt: std::views::iota(0U, TemporaryNameAttempts))
            {
                auto const sequence = _temporarySequence.fetch_add(1, std::memory_order_relaxed);
                auto path = _directory / core::pathFromTrustedUtf8(temporaryName(key, sequence));
                auto created = _fileSystem.createNewFile(path);
                if (created)
                    return path;
                failure = std::move(created.error());
            }
            return std::unexpected { std::move(failure) };
        }

        /// Writes @p bytes into the file at @p path, and closes it.
        [[nodiscard]] std::expected<void, std::string> writeContent(std::filesystem::path const& path,
                                                                    std::span<std::byte const> bytes) const
        {
            auto stream = _fileSystem.openWrite(path, core::platform::WriteMode::Truncate);
            if (!stream)
                return std::unexpected { std::move(stream.error()) };
            (*stream)->write(reinterpret_cast<char const*>(bytes.data()),
                             static_cast<std::streamsize>(bytes.size()));
            (*stream)->flush();
            if (!(*stream)->good())
                return std::unexpected { std::format("Cannot write '{}'", core::pathToUtf8(path)) };
            stream->reset();
            return {};
        }

        core::platform::FileSystem const& _fileSystem; ///< Where the directory is.
        std::filesystem::path _directory;              ///< Where the entries are.
        IEntryTimes const& _times;         ///< Its clock, and what refreshes an entry's last write.
        IEntryOwnership const& _ownership; ///< Who owns its directory and entries.
        CachePlatform _platform;           ///< Whose rules keep it private.
        std::atomic<uint32_t> _temporarySequence = 0; ///< The next temporary name's number.
    };
    /// A store that notes its inner store's first `Io` failure (makeReportingArtifactStore()).
    class ReportingArtifactStore final: public IArtifactStore
    {
      public:
        ReportingArtifactStore(std::unique_ptr<IArtifactStore> inner, std::function<void()> report) noexcept:
            _inner { std::move(inner) }, _report { std::move(report) }
        {
        }

        [[nodiscard]] std::expected<std::vector<std::byte>, CacheError> read(
            ArtifactKey const& key) const override
        {
            return noted(_inner->read(key));
        }

        [[nodiscard]] std::expected<void, CacheError> write(ArtifactKey const& key,
                                                            std::span<std::byte const> bytes) override
        {
            return noted(_inner->write(key, bytes));
        }

        [[nodiscard]] std::expected<void, CacheError> touch(ArtifactKey const& key) override
        {
            return noted(_inner->touch(key));
        }

        [[nodiscard]] std::expected<void, CacheError> remove(ArtifactKey const& key) override
        {
            return noted(_inner->remove(key));
        }

        void sweepAbandonedWrites() override { _inner->sweepAbandonedWrites(); }

        [[nodiscard]] std::expected<std::vector<StoredArtifact>, CacheError> list() const override
        {
            return noted(_inner->list());
        }

      private:
        /// @return @p answer, its failure noted first if it is the first `Io` one.
        template <typename T>
        [[nodiscard]] std::expected<T, CacheError> noted(std::expected<T, CacheError> answer) const
        {
            if (!answer && answer.error() == CacheError::Io)
                std::call_once(_reported, _report);
            return answer;
        }

        std::unique_ptr<IArtifactStore> _inner;
        std::function<void()> _report;
        mutable std::once_flag _reported; ///< Whether _report was called.
    };
} // namespace

ArtifactKey artifactKey(std::span<std::byte const> module,
                        std::string_view fingerprint,
                        proto::CreateRuntime const& runtime,
                        std::string_view hostId)
{
    auto hasher = core::Sha256 {};
    hasher.update(core::Sha256::hash(module));
    hasher.update(fingerprint);
    for (auto const limit: { runtime.memoryBytes, runtime.stackBytes, runtime.tableElements })
        hasher.update(littleEndian(limit));
    hasher.update(core::Sha256::hash(hostId));
    return ArtifactKey { .hex = core::toLowerHexString(hasher.finish()) };
}

bool isWellFormedArtifactKey(std::string_view hex) noexcept
{
    return hex.size() == KeyDigits && std::ranges::all_of(hex, [](char ch) {
               return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
           });
}

std::shared_ptr<ICompileCache> makeCompileCache(std::unique_ptr<IArtifactStore> store, uint64_t capBytes)
{
    return std::make_shared<CompileCache>(std::move(store), capBytes);
}

std::unique_ptr<IArtifactStore> makeReportingArtifactStore(std::unique_ptr<IArtifactStore> inner,
                                                           std::function<void()> report)
{
    return std::make_unique<ReportingArtifactStore>(std::move(inner), std::move(report));
}

IEntryTimes const& nativeEntryTimes() noexcept
{
    static auto const times = NativeEntryTimes {};
    return times;
}

IEntryOwnership const& nativeEntryOwnership() noexcept
{
    static auto const ownership = NativeEntryOwnership {};
    return ownership;
}

std::unique_ptr<IArtifactStore> makeNativeArtifactStore(core::platform::FileSystem const& fileSystem,
                                                        std::filesystem::path directory)
{
    return makeNativeArtifactStore(
        fileSystem, std::move(directory), nativeEntryTimes(), nativeEntryOwnership());
}

std::unique_ptr<IArtifactStore> makeNativeArtifactStore(core::platform::FileSystem const& fileSystem,
                                                        std::filesystem::path directory,
                                                        IEntryTimes const& times,
                                                        IEntryOwnership const& ownership,
                                                        CachePlatform platform)
{
    return std::make_unique<NativeArtifactStore>(
        fileSystem, std::move(directory), times, ownership, platform);
}

} // namespace vtextension::wasm::remote
