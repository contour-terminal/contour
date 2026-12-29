// SPDX-License-Identifier: Apache-2.0
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <vtcontrol/Uuid.hpp>
#include <vthost/OwnedPaneStore.hpp>

using vthost::AsyncOwnedPaneStore;
using vthost::OwnedPaneRecord;
using vthost::OwnedPaneStoreError;

namespace
{
/// A store whose writes wait at a gate until it is opened, and that journals every write it made.
class GatedOwnedPaneStore final: public vthost::IOwnedPaneStore
{
  public:
    /// One write: the extension and the tags of its records.
    struct Write
    {
        std::string extension;
        std::vector<std::string> tags;

        bool operator==(Write const&) const = default;
    };

    [[nodiscard]] std::vector<std::pair<std::string, std::vector<OwnedPaneRecord>>> loadAll() const override
    {
        return {};
    }

    [[nodiscard]] std::expected<void, OwnedPaneStoreError> save(
        std::string_view extension, std::span<OwnedPaneRecord const> records) override
    {
        auto lock = std::unique_lock { _mutex };
        ++_entered;
        _changed.notify_all();
        _changed.wait(lock, [&] { return _isOpen; });
        auto write = Write { .extension = std::string { extension }, .tags = {} };
        for (auto const& record: records)
            write.tags.push_back(record.tag);
        _writes.push_back(std::move(write));
        return {};
    }

    /// Lets every write through, now and from now on.
    void open()
    {
        {
            auto const lock = std::scoped_lock { _mutex };
            _isOpen = true;
        }
        _changed.notify_all();
    }

    /// Waits until @p count writes reached the gate.
    void awaitEntered(std::size_t count)
    {
        auto lock = std::unique_lock { _mutex };
        _changed.wait(lock, [&] { return _entered >= count; });
    }

    /// @return The writes made so far.
    [[nodiscard]] std::vector<Write> writes() const
    {
        auto const lock = std::scoped_lock { _mutex };
        return _writes;
    }

  private:
    mutable std::mutex _mutex;
    std::condition_variable _changed;
    bool _isOpen = false;
    std::size_t _entered = 0;
    std::vector<Write> _writes;
};

/// @return One record tagged @p tag.
[[nodiscard]] std::vector<OwnedPaneRecord> recordsTagged(std::string tag)
{
    return { OwnedPaneRecord { .pane = vtcontrol::Uuid {}, .tag = std::move(tag) } };
}

using Write = GatedOwnedPaneStore::Write;
} // namespace

TEST_CASE("AsyncOwnedPaneStore: flush waits for every save queued before it",
          "[vthost][owned-panes][threading]")
{
    auto store = GatedOwnedPaneStore {};
    auto writer = AsyncOwnedPaneStore { store };
    REQUIRE(writer.save("a", recordsTagged("a1")));
    store.awaitEntered(1); // the writer holds "a" at the gate
    REQUIRE(writer.save("b", recordsTagged("b1")));

    auto flushed = std::atomic<bool> { false };
    auto flusher = std::jthread { [&] {
        writer.flush();
        flushed = true;
    } };
    // Nothing is written yet, so flush() cannot have returned; a correct flush never makes this fail.
    std::this_thread::sleep_for(std::chrono::milliseconds { 20 });
    CHECK_FALSE(flushed.load());

    store.open();
    flusher.join();
    CHECK(flushed.load());
    CHECK(store.writes()
          == std::vector<Write> { { .extension = "a", .tags = { "a1" } },
                                  { .extension = "b", .tags = { "b1" } } });
}

TEST_CASE("AsyncOwnedPaneStore: a newer save of an extension replaces the one still queued",
          "[vthost][owned-panes][threading]")
{
    auto store = GatedOwnedPaneStore {};
    auto writer = AsyncOwnedPaneStore { store };
    REQUIRE(writer.save("a", recordsTagged("a1")));
    store.awaitEntered(1);
    REQUIRE(writer.save("b", recordsTagged("b1")));
    REQUIRE(writer.save("b", recordsTagged("b2")));
    store.open();
    writer.flush();
    CHECK(store.writes()
          == std::vector<Write> { { .extension = "a", .tags = { "a1" } },
                                  { .extension = "b", .tags = { "b2" } } });
}

TEST_CASE("AsyncOwnedPaneStore: destruction writes what is queued before the thread goes",
          "[vthost][owned-panes][threading]")
{
    auto store = GatedOwnedPaneStore {};
    {
        // Declared before the writer, so that it is joined after it: the gate opens while the destructor
        // waits.
        auto opener = std::jthread {};
        auto writer = AsyncOwnedPaneStore { store };
        REQUIRE(writer.save("a", recordsTagged("a1")));
        store.awaitEntered(1);
        REQUIRE(writer.save("b", recordsTagged("b1")));
        opener = std::jthread { [&] {
            std::this_thread::sleep_for(std::chrono::milliseconds { 20 });
            store.open();
        } };
    }
    CHECK(store.writes()
          == std::vector<Write> { { .extension = "a", .tags = { "a1" } },
                                  { .extension = "b", .tags = { "b1" } } });
}

TEST_CASE("AsyncOwnedPaneStore: flush before any save returns at once", "[vthost][owned-panes][threading]")
{
    auto store = GatedOwnedPaneStore {};
    auto writer = AsyncOwnedPaneStore { store };
    writer.flush();
    CHECK(store.writes().empty());
}
