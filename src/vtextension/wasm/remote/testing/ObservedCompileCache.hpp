// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Test-only: a compile cache that forwards to another -- one over a real store, say -- and observes what the
/// parent asked of it, and how long each store took: so that a test through a real host sees which code a
/// load took without seeing the host's reply, and a measurement sees what keeping the code costs the load.
///
/// The parent asks a cache nothing that tells a host's reply apart from its calls (RemoteBackend.cpp): a
/// Load the host answered by compiling stores what it compiled, and drops the kept code it carried; one the
/// host answered from the kept code does neither. So a lookup that hit, followed by no store and no drop,
/// is a Load whose Loaded said `Artifact`.

#include <core/Clock.hpp>
#include <core/platform/NativeFileSystem.hpp>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <vtextension/wasm/remote/CompileCache.hpp>

namespace vtextension::wasm::remote::testing
{

/// What an observed compile cache was asked so far.
struct CacheObservations
{
    std::size_t finds = 0;                            ///< Lookups.
    std::size_t hits = 0;                             ///< Lookups that found an entry.
    std::vector<ArtifactKey> stores;                  ///< The key of each store, in order.
    std::vector<ArtifactKey> drops;                   ///< The key of each drop, in order.
    std::vector<std::chrono::nanoseconds> storeTimes; ///< How long each store took, in order.
};

/// A compile cache that is another, observed. Thread-safe, as ICompileCache is.
class ObservedCompileCache final: public ICompileCache
{
  public:
    /// @param inner The cache every call is forwarded to.
    /// @param clock What a store's duration is read from.
    ObservedCompileCache(std::shared_ptr<ICompileCache> inner, core::IClock const& clock):
        _inner { std::move(inner) }, _clock { clock }
    {
    }

    [[nodiscard]] std::optional<std::vector<std::byte>> find(ArtifactKey const& key) override
    {
        auto found = _inner->find(key);
        auto const lock = std::scoped_lock { _mutex };
        ++_observed.finds;
        if (found)
            ++_observed.hits;
        return found;
    }

    void store(ArtifactKey const& key, std::span<std::byte const> artifact) override
    {
        auto const start = _clock.now();
        _inner->store(key, artifact);
        auto const took = _clock.now() - start;
        auto const lock = std::scoped_lock { _mutex };
        _observed.stores.push_back(key);
        _observed.storeTimes.emplace_back(took);
    }

    void drop(ArtifactKey const& key) override
    {
        _inner->drop(key);
        auto const lock = std::scoped_lock { _mutex };
        _observed.drops.push_back(key);
    }

    /// @return What it was asked so far.
    [[nodiscard]] CacheObservations observations() const
    {
        auto const lock = std::scoped_lock { _mutex };
        return _observed;
    }

  private:
    std::shared_ptr<ICompileCache> _inner;
    core::IClock const& _clock;
    mutable std::mutex _mutex; ///< Guards what follows.
    CacheObservations _observed;
};

/// @param directory Where the cache keeps its entries, on the real file system; an existing directory.
/// @param clock What a store's duration is read from.
/// @return A compile cache over a native store in @p directory, as a program has one, observed.
[[nodiscard]] inline std::shared_ptr<ObservedCompileCache> observedNativeCompileCache(
    std::filesystem::path directory, core::IClock const& clock)
{
    return std::make_shared<ObservedCompileCache>(
        makeCompileCache(
            makeNativeArtifactStore(core::platform::NativeFileSystem::instance(), std::move(directory))),
        clock);
}

} // namespace vtextension::wasm::remote::testing
