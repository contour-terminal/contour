// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Test-only: a compile cache in memory that records what the parent asked of it, so that a test sees what
/// a load found, kept and dropped, under which key, without a disk.

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <vtextension/wasm/remote/CompileCache.hpp>

namespace vtextension::wasm::remote::testing
{

/// What the parent asked of a recording compile cache.
enum class CacheCall : uint8_t
{
    Find,  ///< ICompileCache::find().
    Store, ///< ICompileCache::store().
    Drop,  ///< ICompileCache::drop().
};

/// One call of the parent's on a recording compile cache.
struct RecordedCacheCall
{
    CacheCall call;  ///< Which.
    ArtifactKey key; ///< Under which key.

    [[nodiscard]] bool operator==(RecordedCacheCall const&) const = default;
};

/// A compile cache in memory, recording every call. Thread-safe, as ICompileCache is.
class RecordingCompileCache final: public ICompileCache
{
  public:
    [[nodiscard]] std::optional<std::vector<std::byte>> find(ArtifactKey const& key) override
    {
        auto const lock = std::scoped_lock { _mutex };
        _calls.push_back(RecordedCacheCall { .call = CacheCall::Find, .key = key });
        auto const entry = _entries.find(key.hex);
        if (entry == _entries.end())
            return std::nullopt;
        ++_hits;
        return entry->second;
    }

    void store(ArtifactKey const& key, std::span<std::byte const> artifact) override
    {
        auto const lock = std::scoped_lock { _mutex };
        _calls.push_back(RecordedCacheCall { .call = CacheCall::Store, .key = key });
        _entries.insert_or_assign(key.hex, std::vector<std::byte> { artifact.begin(), artifact.end() });
    }

    void drop(ArtifactKey const& key) override
    {
        auto const lock = std::scoped_lock { _mutex };
        _calls.push_back(RecordedCacheCall { .call = CacheCall::Drop, .key = key });
        _entries.erase(key.hex);
    }

    /// Keeps @p artifact under @p key, as an earlier run would have, without recording a store.
    /// @param key The entry.
    /// @param artifact Its content.
    void seed(ArtifactKey const& key, std::vector<std::byte> artifact)
    {
        auto const lock = std::scoped_lock { _mutex };
        _entries.insert_or_assign(key.hex, std::move(artifact));
    }

    /// @return What is kept under @p key; none if nothing is.
    [[nodiscard]] std::optional<std::vector<std::byte>> entry(ArtifactKey const& key) const
    {
        auto const lock = std::scoped_lock { _mutex };
        auto const found = _entries.find(key.hex);
        return found != _entries.end() ? std::optional { found->second } : std::nullopt;
    }

    /// @return Every call, in order.
    [[nodiscard]] std::vector<RecordedCacheCall> calls() const
    {
        auto const lock = std::scoped_lock { _mutex };
        return _calls;
    }

    /// @return The keys of every call of @p call, in order.
    [[nodiscard]] std::vector<ArtifactKey> keysOf(CacheCall call) const
    {
        auto const lock = std::scoped_lock { _mutex };
        auto keys = std::vector<ArtifactKey> {};
        for (auto const& recorded: _calls)
            if (recorded.call == call)
                keys.push_back(recorded.key);
        return keys;
    }

    /// @return How many lookups found an entry.
    [[nodiscard]] std::size_t hits() const
    {
        auto const lock = std::scoped_lock { _mutex };
        return _hits;
    }

  private:
    mutable std::mutex _mutex; ///< Guards what follows.
    std::map<std::string, std::vector<std::byte>> _entries;
    std::vector<RecordedCacheCall> _calls;
    std::size_t _hits = 0;
};

} // namespace vtextension::wasm::remote::testing
