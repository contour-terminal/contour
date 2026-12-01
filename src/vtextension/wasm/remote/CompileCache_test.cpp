// SPDX-License-Identifier: Apache-2.0
//
// The parent's cache of compiled extension code: its key, its LRU policy over a fake store, the native store
// over an in-memory file system, and the directory it lives in.
#include <core/Clock.hpp>
#include <core/Utf8Path.hpp>
#include <core/Utils.hpp>
#include <core/platform/FileSystem.hpp>
#include <core/platform/testing/InMemoryFileSystem.hpp>
#include <core/testing/Environment.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <future>
#include <istream>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <vtextension/testing/ForwardingFileSystem.hpp>
#include <vtextension/wasm/remote/CacheDirectory.hpp>
#include <vtextension/wasm/remote/CompileCache.hpp>
#include <vtextension/wasm/remote/proto/Pdu.hpp>

using vtextension::wasm::remote::AbandonedWriteAge;
using vtextension::wasm::remote::ArtifactKey;
using vtextension::wasm::remote::artifactKey;
using vtextension::wasm::remote::CacheDirectoryInputs;
using vtextension::wasm::remote::CacheError;
using vtextension::wasm::remote::CachePlatform;
using vtextension::wasm::remote::compileCacheDirectory;
using vtextension::wasm::remote::IArtifactStore;
using vtextension::wasm::remote::IEntryOwnership;
using vtextension::wasm::remote::IEntryTimes;
using vtextension::wasm::remote::isWellFormedArtifactKey;
using vtextension::wasm::remote::makeCompileCache;
using vtextension::wasm::remote::makeNativeArtifactStore;
using vtextension::wasm::remote::makeReportingArtifactStore;
using vtextension::wasm::remote::NativeCachePlatform;
using vtextension::wasm::remote::StoredArtifact;

namespace proto = vtextension::wasm::remote::proto;

namespace
{

constexpr auto MiB = uint64_t { 1024 } * 1024;

/// @return @p count bytes, each @p fill.
[[nodiscard]] std::vector<std::byte> bytesOf(std::size_t count, std::byte fill = std::byte { 0x5A })
{
    return std::vector<std::byte>(count, fill);
}

/// @return A well-formed key, distinct for each @p seed.
[[nodiscard]] ArtifactKey keyOf(uint8_t seed)
{
    auto const module = std::vector<std::byte> { std::byte { seed } };
    return artifactKey(module, "fingerprint", proto::CreateRuntime {}, {});
}

/// An artifact store in memory, whose recency comes from an injected clock.
class FakeArtifactStore final: public IArtifactStore
{
  public:
    explicit FakeArtifactStore(core::ManualClock const& clock): _clock { clock } {}

    [[nodiscard]] std::expected<std::vector<std::byte>, CacheError> read(
        ArtifactKey const& key) const override
    {
        auto const entry = _entries.find(key.hex);
        if (entry == _entries.end())
            return std::unexpected { CacheError::NotFound };
        return entry->second.bytes;
    }

    [[nodiscard]] std::expected<void, CacheError> write(ArtifactKey const& key,
                                                        std::span<std::byte const> bytes) override
    {
        _entries.insert_or_assign(key.hex,
                                  Entry { .bytes = { bytes.begin(), bytes.end() }, .lastUsed = now() });
        return {};
    }

    [[nodiscard]] std::expected<void, CacheError> touch(ArtifactKey const& key) override
    {
        auto const entry = _entries.find(key.hex);
        if (entry == _entries.end())
            return std::unexpected { CacheError::NotFound };
        entry->second.lastUsed = now();
        return {};
    }

    [[nodiscard]] std::expected<void, CacheError> remove(ArtifactKey const& key) override
    {
        // Held open elsewhere, as Windows refuses to remove a file another process reads.
        if (_unremovable.contains(key.hex))
            return std::unexpected { CacheError::Io };
        if (_entries.erase(key.hex) == 0)
            return std::unexpected { CacheError::NotFound };
        // Another process removed it between this one's listing and its removal.
        if (_vanishing.erase(key.hex) != 0)
            return std::unexpected { CacheError::NotFound };
        return {};
    }

    void sweepAbandonedWrites() override {}

    [[nodiscard]] std::expected<std::vector<StoredArtifact>, CacheError> list() const override
    {
        auto entries = std::vector<StoredArtifact> {};
        for (auto const& [hex, entry]: _entries)
            entries.push_back(StoredArtifact { .key = ArtifactKey { .hex = hex },
                                               .bytes = entry.listedBytes.value_or(entry.bytes.size()),
                                               .lastUsed = entry.lastUsed });
        return entries;
    }

    /// @return Whether an entry is held under @p key.
    [[nodiscard]] bool holds(ArtifactKey const& key) const { return _entries.contains(key.hex); }

    /// Holds an entry under @p key that lists as @p listedBytes large, holding none of them: as another
    /// version of Contour, or a hostile tool of the same user, may leave one.
    void plant(ArtifactKey const& key, uint64_t listedBytes)
    {
        _entries.insert_or_assign(key.hex,
                                  Entry { .bytes = {}, .lastUsed = now(), .listedBytes = listedBytes });
    }

    /// Makes the removal of @p key's entry answer NotFound, as when another process evicted it first.
    void vanishOnRemove(ArtifactKey const& key) { _vanishing.insert(key.hex); }

    /// Makes the removal of @p key's entry fail `Io`, as a file held open elsewhere does, until release().
    void holdOpen(ArtifactKey const& key) { _unremovable.insert(key.hex); }

    /// Lets @p key's entry be removed again.
    void release(ArtifactKey const& key) { _unremovable.erase(key.hex); }

  private:
    struct Entry
    {
        std::vector<std::byte> bytes;
        std::filesystem::file_time_type lastUsed;
        std::optional<uint64_t> listedBytes {}; ///< The size it lists as, if not that of its bytes.
    };

    [[nodiscard]] std::filesystem::file_time_type now() const
    {
        return std::filesystem::file_time_type {
            std::chrono::duration_cast<std::filesystem::file_time_type::duration>(
                _clock.now().time_since_epoch())
        };
    }

    core::ManualClock const& _clock;
    std::map<std::string, Entry> _entries;
    std::set<std::string> _vanishing;
    std::set<std::string> _unremovable;
};

/// A store that is another, which outlives it: what a case looks at once the cache that held it went.
class BorrowedArtifactStore final: public IArtifactStore
{
  public:
    explicit BorrowedArtifactStore(IArtifactStore& inner) noexcept: _inner { inner } {}

    [[nodiscard]] std::expected<std::vector<std::byte>, CacheError> read(
        ArtifactKey const& key) const override
    {
        return _inner.read(key);
    }

    [[nodiscard]] std::expected<void, CacheError> write(ArtifactKey const& key,
                                                        std::span<std::byte const> bytes) override
    {
        return _inner.write(key, bytes);
    }

    [[nodiscard]] std::expected<void, CacheError> touch(ArtifactKey const& key) override
    {
        return _inner.touch(key);
    }

    [[nodiscard]] std::expected<void, CacheError> remove(ArtifactKey const& key) override
    {
        return _inner.remove(key);
    }

    void sweepAbandonedWrites() override { _inner.sweepAbandonedWrites(); }

    [[nodiscard]] std::expected<std::vector<StoredArtifact>, CacheError> list() const override
    {
        return _inner.list();
    }

  private:
    IArtifactStore& _inner;
};

/// What a replaceFile() of an ObservedFileSystem does.
enum class ReplaceOutcome : uint8_t
{
    Succeeds = 0,
    Fails, ///< As on a full or read-only disk.
};

/// The in-memory file system, recording each file opened for reading, and failing replaceFile() on request.
class ObservedFileSystem final: public vtextension::testing::ForwardingFileSystem
{
  public:
    explicit ObservedFileSystem(ReplaceOutcome replace = ReplaceOutcome::Succeeds): _replace { replace } {}

    [[nodiscard]] std::expected<std::unique_ptr<std::istream>, std::string> openRead(
        std::filesystem::path const& path) const override
    {
        opened.push_back(path);
        return ForwardingFileSystem::openRead(path);
    }

    [[nodiscard]] std::expected<std::string, std::string> readFile(
        std::filesystem::path const& path) const override
    {
        opened.push_back(path);
        return ForwardingFileSystem::readFile(path);
    }

    [[nodiscard]] std::expected<std::filesystem::file_time_type, std::string> lastWriteTime(
        std::filesystem::path const& path) const override
    {
        if (auto const written = _writeTimes.find(timeKeyOf(path)); written != _writeTimes.end())
            return written->second;
        return ForwardingFileSystem::lastWriteTime(path);
    }

    [[nodiscard]] std::expected<void, std::string> replaceFile(std::filesystem::path const& from,
                                                               std::filesystem::path const& to) const override
    {
        if (_replace == ReplaceOutcome::Fails)
            return std::unexpected { "No space left on device: " + core::pathToUtf8(to) };
        return ForwardingFileSystem::replaceFile(from, to);
    }

    mutable std::vector<std::filesystem::path> opened; ///< Every file opened for reading, in order.

    /// Sets the last-write time lastWriteTime() answers for @p path, rather than the in-memory now().
    void setWriteTime(std::filesystem::path const& path, std::filesystem::file_time_type when)
    {
        _writeTimes.insert_or_assign(timeKeyOf(path), when);
    }

  private:
    /// @return @p path spelled one way whichever separators it was built with.
    [[nodiscard]] static std::string timeKeyOf(std::filesystem::path const& path)
    {
        return core::pathToUtf8(path.lexically_normal());
    }

    ReplaceOutcome _replace;
    std::map<std::string, std::filesystem::file_time_type> _writeTimes;
};

/// The directory the native-store tests keep their entries in.
[[nodiscard]] std::filesystem::path cacheDirectory()
{
    return std::filesystem::path { "/home/user/.cache/contour/extension-host" };
}

/// @return Where the native store keeps @p key's entry.
[[nodiscard]] std::filesystem::path entryPathOf(ArtifactKey const& key)
{
    return cacheDirectory() / (key.hex + ".artifact");
}

/// The native store's times at a fixed instant, touching nothing on the real disk and recording what it was
/// asked to touch.
/// A store that is @p inner, but whose writes, once armed, wait until released: a store() held in its write,
/// as a large artifact or a hung file system holds it.
class GatedArtifactStore final: public IArtifactStore
{
  public:
    explicit GatedArtifactStore(std::unique_ptr<IArtifactStore> inner): _inner { std::move(inner) } {}

    [[nodiscard]] std::expected<std::vector<std::byte>, CacheError> read(
        ArtifactKey const& key) const override
    {
        return _inner->read(key);
    }

    [[nodiscard]] std::expected<void, CacheError> write(ArtifactKey const& key,
                                                        std::span<std::byte const> bytes) override
    {
        if (armed)
        {
            entered.set_value();
            released.wait();
        }
        return _inner->write(key, bytes);
    }

    [[nodiscard]] std::expected<void, CacheError> touch(ArtifactKey const& key) override
    {
        return _inner->touch(key);
    }

    [[nodiscard]] std::expected<void, CacheError> remove(ArtifactKey const& key) override
    {
        return _inner->remove(key);
    }

    void sweepAbandonedWrites() override { _inner->sweepAbandonedWrites(); }

    [[nodiscard]] std::expected<std::vector<StoredArtifact>, CacheError> list() const override
    {
        return _inner->list();
    }

    std::atomic<bool> armed = false;   ///< Whether the next write waits.
    std::promise<void> entered;        ///< Set once a write waits.
    std::shared_future<void> released; ///< What a waiting write waits for.

  private:
    std::unique_ptr<IArtifactStore> _inner;
};

/// The store's clock, and who owns its files: the user, but for the paths a case says another user owns.
class FakeEntryTimes final: public IEntryTimes, public IEntryOwnership
{
  public:
    [[nodiscard]] std::filesystem::file_time_type now() const override { return _now; }

    [[nodiscard]] bool isOwnedByCurrentUser(std::filesystem::path const& path) const override
    {
        return !foreign.contains(path);
    }

    std::set<std::filesystem::path> foreign; ///< What another user owns.

    [[nodiscard]] std::expected<void, std::string> touch(std::filesystem::path const& path) const override
    {
        touched.push_back(path);
        return {};
    }

    mutable std::vector<std::filesystem::path> touched; ///< Every file touched, in order.

  private:
    /// Not before the in-memory file system's own answer (now()), so its files are not taken for old.
    std::filesystem::file_time_type _now = std::filesystem::file_time_type::clock::now();
};

/// @return The names of the files in @p directory of @p fileSystem.
[[nodiscard]] std::vector<std::string> fileNamesIn(core::platform::FileSystem const& fileSystem,
                                                   std::filesystem::path const& directory)
{
    auto names = std::vector<std::string> {};
    auto const listed = fileSystem.listDirectory(directory);
    REQUIRE(listed);
    for (auto const& entry: *listed)
        if (!entry.isDirectory)
            names.push_back(core::pathToUtf8(entry.path.filename()));
    return names;
}

} // namespace

TEST_CASE("CompileCache.storedArtifactIsFound", "[vtextension][remote][compile-cache]")
{
    auto const clock = core::ManualClock {};
    auto cache = makeCompileCache(std::make_unique<FakeArtifactStore>(clock));
    auto const artifact = bytesOf(1000, std::byte { 0x42 });

    cache->store(keyOf(1), artifact);

    auto const found = cache->find(keyOf(1));
    REQUIRE(found.has_value());
    CHECK(*found == artifact);
}

TEST_CASE("CompileCache.anotherKeyMisses", "[vtextension][remote][compile-cache]")
{
    auto const clock = core::ManualClock {};
    auto cache = makeCompileCache(std::make_unique<FakeArtifactStore>(clock));
    cache->store(keyOf(1), bytesOf(1000));

    CHECK_FALSE(cache->find(keyOf(2)).has_value());

    SECTION("and so does a dropped one")
    {
        cache->drop(keyOf(1));
        CHECK_FALSE(cache->find(keyOf(1)).has_value());
    }
}

TEST_CASE("CompileCache.dropDoesNotWaitForAStoreInFlight", "[vtextension][remote][compile-cache]")
{
    // A host's death drops its entry from the thread that watches every host: held behind a store that
    // writes a large artifact, or a file system that hangs, it would stall every other host's timers.
    auto const clock = core::ManualClock {};
    auto gated = std::make_unique<GatedArtifactStore>(std::make_unique<FakeArtifactStore>(clock));
    auto& gate = *gated;
    auto release = std::promise<void> {};
    gate.released = release.get_future().share();
    auto cache = makeCompileCache(std::move(gated));
    cache->store(keyOf(1), bytesOf(1000));

    gate.armed = true;
    auto entered = gate.entered.get_future();
    auto storing = std::async(std::launch::async, [&] { cache->store(keyOf(2), bytesOf(1000)); });
    REQUIRE(entered.wait_for(std::chrono::seconds { 5 }) == std::future_status::ready);

    auto dropping = std::async(std::launch::async, [&] { cache->drop(keyOf(1)); });
    auto const returned = dropping.wait_for(std::chrono::seconds { 5 }) == std::future_status::ready;
    gate.armed = false;
    release.set_value();
    storing.get();
    dropping.get();
    CHECK(returned);

    // Dropped all the same: no find after it finds the entry, and what was stored meanwhile is kept.
    CHECK_FALSE(cache->find(keyOf(1)).has_value());
    CHECK(cache->find(keyOf(2)).has_value());
}

TEST_CASE("CompileCache.aDroppedEntryThatCannotBeRemovedIsNotServed", "[vtextension][remote][compile-cache]")
{
    // Its file held open elsewhere, the entry stays on disk; it stays dropped too, and is removed once it can
    // be.
    auto const clock = core::ManualClock {};
    auto store = FakeArtifactStore { clock };
    auto cache = makeCompileCache(std::make_unique<BorrowedArtifactStore>(store));
    cache->store(keyOf(1), bytesOf(1000));
    store.holdOpen(keyOf(1));

    cache->drop(keyOf(1));
    CHECK_FALSE(cache->find(keyOf(1)).has_value());
    CHECK_FALSE(cache->find(keyOf(1)).has_value()); // a second try fails as well, and still serves nothing
    CHECK(store.holds(keyOf(1)));

    SECTION("removed once it can be")
    {
        store.release(keyOf(1));
        CHECK_FALSE(cache->find(keyOf(1)).has_value());
        CHECK_FALSE(store.holds(keyOf(1)));
    }

    SECTION("new code stored under the key while it is still held is served")
    {
        // The write replaces what is held: what was dropped is gone, whatever the removal makes of it.
        auto const fresh = bytesOf(1000, std::byte { 0x33 });
        cache->store(keyOf(1), fresh);
        CHECK(cache->find(keyOf(1)) == std::optional { fresh });
    }
}

TEST_CASE("CompileCache.aCacheThatGoesRemovesWhatWasDropped", "[vtextension][remote][compile-cache]")
{
    auto const clock = core::ManualClock {};
    auto store = FakeArtifactStore { clock };
    {
        auto cache = makeCompileCache(std::make_unique<BorrowedArtifactStore>(store));
        cache->store(keyOf(1), bytesOf(1000));
        cache->store(keyOf(2), bytesOf(1000));
        cache->drop(keyOf(1));
    }
    CHECK_FALSE(store.holds(keyOf(1)));
    CHECK(store.holds(keyOf(2)));
}

TEST_CASE("CompileCache.keyCoversModuleFingerprintLimitsAndHost", "[vtextension][remote][compile-cache]")
{
    auto const module = std::vector<std::byte> { std::byte { 0x00 }, std::byte { 0x61 }, std::byte { 0x73 } };
    auto const otherModule =
        std::vector<std::byte> { std::byte { 0x00 }, std::byte { 0x61 }, std::byte { 0x74 } };
    auto const fingerprint = std::string(64, 'a');
    auto runtime = proto::CreateRuntime {};
    runtime.runtimeId = 1;
    runtime.memoryBytes = 16 * MiB;
    runtime.stackBytes = MiB;
    runtime.tableElements = 1000;
    auto const hostId = std::string_view { "clock@/usr/share/contour/extensions" };
    auto const base = artifactKey(module, fingerprint, runtime, hostId);
    CHECK(isWellFormedArtifactKey(base.hex));

    auto withMemory = runtime;
    withMemory.memoryBytes += 1;
    auto withStack = runtime;
    withStack.stackBytes += 1;
    auto withTable = runtime;
    withTable.tableElements += 1;
    auto const variants = std::vector<ArtifactKey> {
        artifactKey(otherModule, fingerprint, runtime, hostId),
        artifactKey(module, std::string(64, 'b'), runtime, hostId),
        artifactKey(module, fingerprint, withMemory, hostId),
        artifactKey(module, fingerprint, withStack, hostId),
        artifactKey(module, fingerprint, withTable, hostId),
        // The same bytes in another extension's host: the cache stays within the boundary hosts draw.
        artifactKey(module, fingerprint, runtime, "git@/usr/share/contour/extensions"),
        artifactKey(module, fingerprint, runtime, {}),
    };
    for (auto const [index, variant]: core::views::enumerate(variants))
    {
        INFO("variant " << index);
        CHECK(variant != base);
        for (auto const& other: variants | std::views::drop(index + 1))
            CHECK(variant != other);
    }

    SECTION("and nothing else of the runtime")
    {
        auto renumbered = runtime;
        renumbered.runtimeId = 2;
        CHECK(artifactKey(module, fingerprint, renumbered, hostId) == base);
    }
}

TEST_CASE("CompileCache.evictsLeastRecentlyUsedPastTheCap", "[vtextension][remote][compile-cache]")
{
    auto clock = core::ManualClock {};
    auto store = std::make_unique<FakeArtifactStore>(clock);
    auto const& fake = *store;
    auto cache = makeCompileCache(std::move(store), 256 * MiB);
    auto const artifact = bytesOf(100 * MiB);

    cache->store(keyOf(1), artifact); // the oldest
    clock.advance(std::chrono::seconds(1));
    cache->store(keyOf(2), artifact); // the middle one
    clock.advance(std::chrono::seconds(1));
    CHECK(cache->find(keyOf(1)).has_value()); // the oldest is now the most recently used
    clock.advance(std::chrono::seconds(1));
    cache->store(keyOf(3), artifact); // 300 MiB: past the cap

    CHECK(fake.holds(keyOf(1)));
    CHECK_FALSE(fake.holds(keyOf(2)));
    CHECK(fake.holds(keyOf(3)));
}

TEST_CASE("CompileCache.anArtifactLargerThanTheCapIsNotKept", "[vtextension][remote][compile-cache]")
{
    auto const clock = core::ManualClock {};
    auto store = std::make_unique<FakeArtifactStore>(clock);
    auto const& fake = *store;
    auto cache = makeCompileCache(std::move(store), 1024);
    cache->store(keyOf(1), bytesOf(1000));

    cache->store(keyOf(2), bytesOf(1025));

    CHECK_FALSE(fake.holds(keyOf(2)));
    CHECK_FALSE(cache->find(keyOf(2)).has_value());
    CHECK(fake.holds(keyOf(1))); // nothing was evicted to make room for what was not kept
}

TEST_CASE("CompileCache.storeFailureKeepsNoEntry", "[vtextension][remote][compile-cache]")
{
    auto const fileSystem = ObservedFileSystem { ReplaceOutcome::Fails };
    auto const times = FakeEntryTimes {};
    auto cache = makeCompileCache(
        makeNativeArtifactStore(fileSystem, cacheDirectory(), times, times, CachePlatform::Posix));

    cache->store(keyOf(1), bytesOf(1000));

    CHECK(fileNamesIn(fileSystem, cacheDirectory()).empty()); // neither the entry nor its temporary file
    CHECK_FALSE(cache->find(keyOf(1)).has_value());
}

TEST_CASE("CompileCache.aFailingStoreIsReportedOnce", "[vtextension][remote][compile-cache]")
{
    // Every load past a disk that refuses writes fails to store; the first failure alone is noted. A miss is
    // no failure at all.
    auto const fileSystem = ObservedFileSystem { ReplaceOutcome::Fails };
    auto const times = FakeEntryTimes {};
    auto reports = 0;
    auto cache = makeCompileCache(makeReportingArtifactStore(
        makeNativeArtifactStore(fileSystem, cacheDirectory(), times, times, CachePlatform::Posix),
        [&reports] { ++reports; }));

    CHECK_FALSE(cache->find(keyOf(1)).has_value());
    CHECK(reports == 0);
    cache->store(keyOf(1), bytesOf(1000));
    CHECK(reports == 1);
    cache->store(keyOf(2), bytesOf(1000));
    cache->store(keyOf(3), bytesOf(1000));
    CHECK(reports == 1);
}

TEST_CASE("CompileCache.nativeEntriesAreUserOnly", "[vtextension][remote][compile-cache]")
{
    // The in-memory file system keeps the permission bits it is given on every host, so this asserts what
    // the store asks for everywhere. On a real Windows file system the bits are a no-op, and the profile
    // directory the cache lives under is what keeps it private.
    auto const fileSystem = core::platform::testing::InMemoryFileSystem {};
    auto const times = FakeEntryTimes {};
    auto cache = makeCompileCache(
        makeNativeArtifactStore(fileSystem, cacheDirectory(), times, times, CachePlatform::Posix));
    auto const artifact = bytesOf(1000, std::byte { 0x17 });

    cache->store(keyOf(1), artifact);

    using std::filesystem::perms;
    CHECK(fileSystem.permissions(cacheDirectory()) == perms::owner_all);
    CHECK(fileSystem.permissions(entryPathOf(keyOf(1))) == (perms::owner_read | perms::owner_write));
    CHECK(fileNamesIn(fileSystem, cacheDirectory())
          == std::vector<std::string> { keyOf(1).hex + ".artifact" });

    SECTION("and a hit reads it back and refreshes it")
    {
        auto const found = cache->find(keyOf(1));
        REQUIRE(found.has_value());
        CHECK(*found == artifact);
        CHECK(times.touched == std::vector<std::filesystem::path> { entryPathOf(keyOf(1)) });
    }
}

TEST_CASE("CompileCache.onlyAPrivateDirectoryAndEntryAreRead", "[vtextension][remote][compile-cache]")
{
    // Whoever can write where the cache lives could plant code the user's hosts run: on POSIX nothing is read
    // from a directory that is not the user's own and exactly 0700, nor from an entry that is not the user's
    // own and exactly 0600.
    using std::filesystem::perms;
    auto fileSystem = core::platform::testing::InMemoryFileSystem {};
    auto times = FakeEntryTimes {};
    auto cache = makeCompileCache(
        makeNativeArtifactStore(fileSystem, cacheDirectory(), times, times, CachePlatform::Posix));
    cache->store(keyOf(1), bytesOf(1000));
    REQUIRE(fileSystem.permissions(cacheDirectory()) == perms::owner_all);

    SECTION("private: read")
    {
        CHECK(cache->find(keyOf(1)).has_value());
    }
    SECTION("a directory others may write")
    {
        REQUIRE(fileSystem.setPermissions(cacheDirectory(), perms::all));
        CHECK_FALSE(cache->find(keyOf(1)).has_value());
    }
    SECTION("a directory its group may read (0740)")
    {
        REQUIRE(fileSystem.setPermissions(cacheDirectory(), perms::owner_all | perms::group_read));
        CHECK_FALSE(cache->find(keyOf(1)).has_value());
    }
    SECTION("a directory another user owns")
    {
        times.foreign.insert(cacheDirectory());
        CHECK_FALSE(cache->find(keyOf(1)).has_value());
    }
    SECTION("an entry others may read")
    {
        REQUIRE(fileSystem.setPermissions(entryPathOf(keyOf(1)),
                                          perms::owner_read | perms::owner_write | perms::others_read));
        CHECK_FALSE(cache->find(keyOf(1)).has_value());
    }
    SECTION("an entry another user owns")
    {
        times.foreign.insert(entryPathOf(keyOf(1)));
        CHECK_FALSE(cache->find(keyOf(1)).has_value());
    }
}

TEST_CASE("CompileCache.foreignFilesAreLeftAlone", "[vtextension][remote][compile-cache]")
{
    auto fileSystem = ObservedFileSystem {};
    auto const upperCaseName = [] {
        auto name = keyOf(9).hex;
        for (auto& ch: name)
            if (ch >= 'a' && ch <= 'f')
                ch = static_cast<char>(ch - 'a' + 'A');
        return name + ".artifact";
    }();
    auto const foreignNames = std::vector<std::string> {
        "notes.txt",
        keyOf(9).hex + ".artifact.bak",
        upperCaseName,
        keyOf(9).hex.substr(1) + ".artifact",
        "." + keyOf(9).hex + ".0.partial", // a temporary file another process is still writing
    };
    for (auto const& name: foreignNames)
        fileSystem.files.addFile(cacheDirectory() / name, std::string(4000, 'x'));
    fileSystem.files.addDirectory(cacheDirectory() / (keyOf(8).hex + ".artifact"));
    fileSystem.files.addFile("/home/user/secret", "not an artifact");
    fileSystem.files.addSymlink(entryPathOf(keyOf(7)), "/home/user/secret");
    // The user's own private directory: what keeps the store from reading anything is the names alone.
    REQUIRE(fileSystem.setPermissions(cacheDirectory(), std::filesystem::perms::owner_all));

    auto const times = FakeEntryTimes {};
    auto store = makeNativeArtifactStore(fileSystem, cacheDirectory(), times, times, CachePlatform::Posix);
    auto const listed = store->list();
    REQUIRE(listed.has_value());
    CHECK(listed->empty());

    // Two of ours under a cap that holds one: the eviction sees only ours.
    auto cache = makeCompileCache(std::move(store), 1500);
    cache->store(keyOf(1), bytesOf(1000));
    cache->store(keyOf(2), bytesOf(1000));
    CHECK_FALSE(cache->find(keyOf(7)).has_value()); // a link of an entry's name is not followed
    CHECK_FALSE(cache->find(keyOf(8)).has_value()); // nor is a directory read
    cache->drop(keyOf(7));                          // and neither is removed
    cache->drop(keyOf(8));

    for (auto const& name: foreignNames)
    {
        INFO(name);
        CHECK(fileSystem.files.readFile(cacheDirectory() / name) == std::string(4000, 'x'));
    }
    CHECK(fileSystem.files.isDirectory(cacheDirectory() / (keyOf(8).hex + ".artifact")));
    CHECK(fileSystem.files.isSymlink(entryPathOf(keyOf(7))));
    CHECK(fileSystem.opened.empty()); // nothing was read: keyOf(1) was evicted, keyOf(2) never looked up
}

TEST_CASE("CompileCache.aVanishedEntryIsAMiss", "[vtextension][remote][compile-cache]")
{
    auto const fileSystem = core::platform::testing::InMemoryFileSystem {};
    auto const times = FakeEntryTimes {};
    auto cache = makeCompileCache(
        makeNativeArtifactStore(fileSystem, cacheDirectory(), times, times, CachePlatform::Posix));
    cache->store(keyOf(1), bytesOf(1000));

    // Another process sharing the directory evicted it.
    REQUIRE(fileSystem.remove(entryPathOf(keyOf(1))) == true);

    auto found = std::optional<std::vector<std::byte>> {};
    REQUIRE_NOTHROW(found = cache->find(keyOf(1)));
    CHECK_FALSE(found.has_value());
    REQUIRE_NOTHROW(cache->drop(keyOf(1)));
    CHECK(times.touched.empty());
}

TEST_CASE("CompileCache.anOversizedEntryIsNeverRead", "[vtextension][remote][compile-cache]")
{
    // Not one the store wrote: it refuses to. Another process, or another version of it, did.
    auto fileSystem = ObservedFileSystem {};
    fileSystem.files.addFile(entryPathOf(keyOf(1)), std::string(proto::MaxArtifactBytes + 1, 'x'));
    // Private as the store makes its own, so that only its size refuses it.
    using std::filesystem::perms;
    REQUIRE(fileSystem.setPermissions(cacheDirectory(), perms::owner_all));
    REQUIRE(fileSystem.setPermissions(entryPathOf(keyOf(1)), perms::owner_read | perms::owner_write));
    auto const times = FakeEntryTimes {};
    auto store = makeNativeArtifactStore(fileSystem, cacheDirectory(), times, times, CachePlatform::Posix);

    auto const read = store->read(keyOf(1));
    REQUIRE_FALSE(read.has_value());
    CHECK(read.error() == CacheError::TooLarge);
    CHECK(store->write(keyOf(2), bytesOf(proto::MaxArtifactBytes + 1)).error() == CacheError::TooLarge);

    auto cache = makeCompileCache(std::move(store));
    CHECK_FALSE(cache->find(keyOf(1)).has_value());
    CHECK(fileSystem.opened.empty());
    CHECK_FALSE(fileSystem.files.exists(entryPathOf(keyOf(1)))); // it only took up room
}

TEST_CASE("CacheDirectory.followsThePlatform", "[vtextension][remote][compile-cache]")
{
    struct Row
    {
        std::string_view name;
        CacheDirectoryInputs inputs;
        std::filesystem::path expected;
    };
    auto const localAppData = std::string_view { R"(C:\Users\user\AppData\Local)" };
    auto const rows = std::vector<Row> {
        { .name = "XDG_CACHE_HOME",
          .inputs = { .platform = CachePlatform::Posix,
                      .xdgCacheHome = "/home/user/.xdg-cache",
                      .home = "/home/user" },
          .expected = "/home/user/.xdg-cache/contour/extension-host" },
        { .name = "HOME",
          .inputs = { .platform = CachePlatform::Posix, .home = "/home/user" },
          .expected = "/home/user/.cache/contour/extension-host" },
        { .name = "HOME, as XDG_CACHE_HOME is relative",
          .inputs = { .platform = CachePlatform::Posix, .xdgCacheHome = "cache", .home = "/home/user" },
          .expected = "/home/user/.cache/contour/extension-host" },
        { .name = "Flatpak's own XDG_CACHE_HOME",
          .inputs = { .platform = CachePlatform::Posix,
                      .xdgCacheHome = "/home/user/.var/app/org.contourterminal.Contour/cache",
                      .home = "/home/user" },
          .expected = "/home/user/.var/app/org.contourterminal.Contour/cache/contour/extension-host" },
        { .name = "LOCALAPPDATA",
          .inputs = { .platform = CachePlatform::Windows,
                      .xdgCacheHome = "/home/user/.xdg-cache",
                      .localAppData = localAppData,
                      .home = "/home/user" },
          .expected = core::pathFromTrustedUtf8(localAppData) / "contour" / "cache" / "extension-host" },
    };
    for (auto const& row: rows)
    {
        INFO(row.name);
        CHECK(compileCacheDirectory(row.inputs) == std::optional { row.expected });
    }
}

TEST_CASE("CacheDirectory.noCacheWithoutAPrivateDirectory", "[vtextension][remote][compile-cache]")
{
    struct Row
    {
        std::string_view name;
        CacheDirectoryInputs inputs;
    };
    auto const rows = std::vector<Row> {
        { .name = "relative XDG_CACHE_HOME and no HOME",
          .inputs = { .platform = CachePlatform::Posix, .xdgCacheHome = "cache" } },
        { .name = "nothing at all", .inputs = { .platform = CachePlatform::Posix } },
        { .name = "relative HOME", .inputs = { .platform = CachePlatform::Posix, .home = "home/user" } },
        { .name = "Windows without LOCALAPPDATA",
          .inputs = { .platform = CachePlatform::Windows,
                      .xdgCacheHome = "/home/user/.cache",
                      .home = "/home/user" } },
        { .name = "relative LOCALAPPDATA",
          .inputs = { .platform = CachePlatform::Windows, .localAppData = R"(AppData\Local)" } },
    };
    for (auto const& row: rows)
    {
        INFO(row.name);
        CHECK(compileCacheDirectory(row.inputs) == std::nullopt);
    }
}

TEST_CASE("CacheDirectory.readsTheEnvironment", "[vtextension][remote][compile-cache]")
{
    // The variables this platform's rule reads, as compileCacheDirectory() of the same inputs derives them.
    auto const localAppData = std::string { R"(C:\Users\user\AppData\Local)" };
    auto const env = core::testing::FakeEnvironment { { { "XDG_CACHE_HOME", "/home/user/.xdg-cache" },
                                                        { "HOME", "/home/user" },
                                                        { "LOCALAPPDATA", localAppData } } };
    CHECK(compileCacheDirectory(env)
          == compileCacheDirectory(CacheDirectoryInputs { .platform = NativeCachePlatform,
                                                          .xdgCacheHome = "/home/user/.xdg-cache",
                                                          .localAppData = localAppData,
                                                          .home = "/home/user" }));
    CHECK(compileCacheDirectory(env).has_value());
    CHECK(compileCacheDirectory(core::testing::FakeEnvironment {}) == std::nullopt);
}

TEST_CASE("CompileCache.aTakenTemporaryNameDoesNotBlockAStore", "[vtextension][remote][compile-cache]")
{
    // Another process is writing the same key, under the first temporary name this store would take.
    auto fileSystem = ObservedFileSystem {};
    auto const taken = cacheDirectory() / ("." + keyOf(1).hex + ".0.partial");
    fileSystem.files.addFile(taken, "another process's write");
    auto const times = FakeEntryTimes {};
    auto cache = makeCompileCache(
        makeNativeArtifactStore(fileSystem, cacheDirectory(), times, times, CachePlatform::Posix));

    cache->store(keyOf(1), bytesOf(1000));

    CHECK(fileSystem.files.isRegularFile(entryPathOf(keyOf(1))));
    CHECK(fileSystem.files.readFile(taken) == "another process's write");
}

TEST_CASE("CompileCache.anEntryAnotherProcessEvictedCountsAsRemoved", "[vtextension][remote][compile-cache]")
{
    auto clock = core::ManualClock {};
    auto store = std::make_unique<FakeArtifactStore>(clock);
    auto& fake = *store;
    auto cache = makeCompileCache(std::move(store), 250);
    cache->store(keyOf(1), bytesOf(100)); // the oldest
    clock.advance(std::chrono::seconds(1));
    cache->store(keyOf(2), bytesOf(100));
    clock.advance(std::chrono::seconds(1));
    fake.vanishOnRemove(keyOf(1));

    cache->store(keyOf(3), bytesOf(100)); // 300 bytes: the oldest's 100 bring it under the cap

    CHECK_FALSE(fake.holds(keyOf(1)));
    CHECK(fake.holds(keyOf(2))); // evicting it too would have been one more than the cap asks for
    CHECK(fake.holds(keyOf(3)));
}

TEST_CASE("CompileCache.anEntryLargerThanTheCapIsRemovedNotCounted", "[vtextension][remote][compile-cache]")
{
    auto clock = core::ManualClock {};
    auto store = std::make_unique<FakeArtifactStore>(clock);
    auto& fake = *store;
    auto cache = makeCompileCache(std::move(store), 1024);
    cache->store(keyOf(1), bytesOf(400));
    clock.advance(std::chrono::seconds(1));
    // Two that would wrap a 64-bit total round to the real entries' sum.
    fake.plant(keyOf(8), uint64_t { 1 } << 63U);
    fake.plant(keyOf(9), uint64_t { 1 } << 63U);
    clock.advance(std::chrono::seconds(1));

    cache->store(keyOf(2), bytesOf(400));

    CHECK_FALSE(fake.holds(keyOf(8)));
    CHECK_FALSE(fake.holds(keyOf(9)));
    CHECK(fake.holds(keyOf(1))); // the real entries fit the cap
    CHECK(fake.holds(keyOf(2)));
}

TEST_CASE("CompileCache.anExistingDirectoryIsMadePrivate", "[vtextension][remote][compile-cache]")
{
    // Made by another tool, or by a process that crashed between creating it and restricting it. On Windows
    // the in-memory file system keeps the bits all the same; see nativeEntriesAreUserOnly.
    using std::filesystem::perms;
    auto fileSystem = core::platform::testing::InMemoryFileSystem {};
    fileSystem.addDirectory(cacheDirectory());
    auto const open =
        perms::owner_all | perms::group_read | perms::group_exec | perms::others_read | perms::others_exec;
    REQUIRE(fileSystem.setPermissions(cacheDirectory(), open));
    auto const times = FakeEntryTimes {};
    auto cache = makeCompileCache(
        makeNativeArtifactStore(fileSystem, cacheDirectory(), times, times, CachePlatform::Posix));

    cache->store(keyOf(1), bytesOf(1000));

    CHECK(fileSystem.permissions(cacheDirectory()) == perms::owner_all);
}

TEST_CASE("CompileCache.abandonedWritesAreSwept", "[vtextension][remote][compile-cache]")
{
    auto fileSystem = ObservedFileSystem {};
    auto const times = FakeEntryTimes {};
    auto const old = times.now() - AbandonedWriteAge - std::chrono::minutes(1);
    auto const plant = [&](std::string const& name, std::filesystem::file_time_type written) {
        auto const path = cacheDirectory() / name;
        fileSystem.files.addFile(path, "partial");
        fileSystem.setWriteTime(path, written);
        return path;
    };
    auto const abandoned = plant("." + keyOf(1).hex + ".3.partial", old);
    auto const inFlight = plant("." + keyOf(2).hex + ".4.partial", times.now() - std::chrono::minutes(10));
    // Old, but not names this store writes.
    auto const foreign = std::vector<std::filesystem::path> {
        plant("notes.partial", old),
        plant("." + keyOf(3).hex + ".x.partial", old),
        plant("." + keyOf(3).hex.substr(1) + ".3.partial", old),
        plant(keyOf(3).hex + ".3.partial", old),
    };
    auto cache = makeCompileCache(
        makeNativeArtifactStore(fileSystem, cacheDirectory(), times, times, CachePlatform::Posix));

    cache->store(keyOf(5), bytesOf(1000));

    CHECK_FALSE(fileSystem.files.exists(abandoned));
    CHECK(fileSystem.files.exists(inFlight));
    for (auto const& path: foreign)
    {
        INFO(core::pathToUtf8(path));
        CHECK(fileSystem.files.exists(path));
    }
    CHECK(fileSystem.files.isRegularFile(entryPathOf(keyOf(5))));
}
