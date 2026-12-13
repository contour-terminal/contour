// SPDX-License-Identifier: Apache-2.0
#include <vtextension/wasm/remote/RemoteKindState.hpp>

#include <core/Utils.hpp>
#include <core/log/LogStore.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <utility>
#include <vector>

#include <vtextension/wasm/remote/RemoteBackend.hpp>

namespace vtextension::wasm::remote
{

namespace
{
    /// @return @p a plus @p b, both not negative, saturating at the most a duration holds.
    [[nodiscard]] std::chrono::nanoseconds saturatingSum(std::chrono::nanoseconds a,
                                                         std::chrono::nanoseconds b) noexcept
    {
        return b > std::chrono::nanoseconds::max() - a ? std::chrono::nanoseconds::max() : a + b;
    }

    /// The serial the next kind takes; 0 names none.
    auto nextSerial = std::atomic<uint64_t> { 1 };

    /// What the calling thread is prepared for, by one kind.
    struct ThreadStamp
    {
        uint64_t kind = 0;               ///< The serial of the kind whose guard prepared the thread.
        uint64_t generation = 0;         ///< The generation it was prepared for.
        std::optional<std::size_t> lane; ///< The lane of that kind the thread holds, if it took one.
    };

    /// The calling thread's stamps, one per kind it is prepared by, in the order it was first prepared.
    thread_local auto threadStamps = std::vector<ThreadStamp> {};

    /// @return The calling thread's stamp for the kind of @p serial; null if it has none.
    [[nodiscard]] ThreadStamp* stampOf(uint64_t serial) noexcept
    {
        auto const found = std::ranges::find(threadStamps, serial, &ThreadStamp::kind);
        return found != threadStamps.end() ? &*found : nullptr;
    }

    /// Whether a guard is the one that prepared its thread, or nests inside that one.
    enum class GuardRole : uint8_t
    {
        Nested,    ///< The thread was prepared already; ending the guard leaves it so.
        Outermost, ///< The guard prepared the thread; ending it ends the preparation, and frees its lane.
    };

    /// A thread's preparation: a stamp of the generation it was entered for.
    class RemoteThreadGuard final: public IThreadGuard
    {
      public:
        RemoteThreadGuard(std::shared_ptr<RemoteKindState> kind, uint64_t generation, GuardRole role) noexcept
            :
            _kind { std::move(kind) }, _generation { generation }, _role { role }
        {
        }

        RemoteThreadGuard(RemoteThreadGuard const&) = delete;
        RemoteThreadGuard(RemoteThreadGuard&&) = delete;
        RemoteThreadGuard& operator=(RemoteThreadGuard const&) = delete;
        RemoteThreadGuard& operator=(RemoteThreadGuard&&) = delete;

        ~RemoteThreadGuard() override
        {
            if (_role != GuardRole::Outermost)
                return;
            // A guard entered for an earlier generation leaves alone the stamp a later guard renewed.
            auto* const stamp = stampOf(_kind->serial());
            if (!stamp || stamp->generation != _generation)
                return;
            if (stamp->lane)
                _kind->releaseLane(*stamp->lane);
            std::erase_if(threadStamps,
                          [this](ThreadStamp const& entry) { return entry.kind == _kind->serial(); });
        }

        [[nodiscard]] uint64_t generation() const noexcept override { return _generation; }

      private:
        std::shared_ptr<RemoteKindState> _kind;
        uint64_t _generation;
        GuardRole _role;
    };
} // namespace

RemoteKindState::RemoteKindState(core::IClock const& clock) noexcept:
    _clock { clock }, _serial { nextSerial.fetch_add(1) }
{
}

void RemoteKindState::acquireRuntime() noexcept
{
    auto const lock = std::scoped_lock { _mutex };
    if (_liveRuntimes++ == 0)
        ++_generation;
}

void RemoteKindState::releaseRuntime() noexcept
{
    auto const lock = std::scoped_lock { _mutex };
    --_liveRuntimes;
}

std::expected<std::unique_ptr<IThreadGuard>, ExtensionError> RemoteKindState::enterThread()
{
    auto const lock = std::scoped_lock { _mutex };
    if (_liveRuntimes == 0)
        return std::unexpected(ExtensionError::RuntimeUnavailable);
    auto const current = _generation.load();
    auto* stamp = stampOf(_serial);
    if (stamp && stamp->generation == current)
        return std::make_unique<RemoteThreadGuard>(shared_from_this(), current, GuardRole::Nested);
    if (stamp)
    {
        // A stamp of an earlier generation is renewed; the lane it held goes back first.
        if (stamp->lane)
            _lanes.at(*stamp->lane) = LaneState::Free;
        *stamp = ThreadStamp { .kind = _serial, .generation = current, .lane = std::nullopt };
    }
    else
        threadStamps.push_back(ThreadStamp { .kind = _serial, .generation = current, .lane = std::nullopt });
    return std::make_unique<RemoteThreadGuard>(shared_from_this(), current, GuardRole::Outermost);
}

bool RemoteKindState::isCurrentThreadPrepared() const noexcept
{
    auto const* const stamp = stampOf(_serial);
    return stamp && stamp->generation != 0 && stamp->generation == _generation.load();
}

std::expected<std::size_t, LaneRefusal> RemoteKindState::laneOfCurrentThread()
{
    if (!isCurrentThreadPrepared())
        return std::unexpected(LaneRefusal::Unprepared);
    auto& stamp = *stampOf(_serial);
    if (stamp.lane)
        return *stamp.lane;
    auto const lock = std::scoped_lock { _mutex };
    auto const free = std::ranges::find(_lanes, LaneState::Free);
    if (free == _lanes.end())
    {
        errorLog()("Extensions run on more than {} threads at once; a call on one more fails.",
                   MaxLaneChannels);
        return std::unexpected(LaneRefusal::Exhausted);
    }
    *free = LaneState::Held;
    stamp.lane = static_cast<std::size_t>(free - _lanes.begin());
    return *stamp.lane;
}

void RemoteKindState::releaseLane(std::size_t lane) noexcept
{
    {
        auto const lock = std::scoped_lock { _mutex };
        _lanes.at(lane) = LaneState::Free;
    }
    // Called on the thread giving it back: no call of it runs, so no deadline reads its credit any more.
    forgetCpuCredit();
}

void RemoteKindState::creditCpu(std::chrono::nanoseconds spent)
{
    auto const thread = nativeThreadCpuClock().currentThread();
    if (!thread || spent <= std::chrono::nanoseconds::zero())
        return;
    auto const lock = std::scoped_lock { _creditMutex };
    auto& credited = _credited[thread->value];
    credited = saturatingSum(credited, spent);
}

void RemoteKindState::forgetCpuCredit() noexcept
{
    if (auto const thread = nativeThreadCpuClock().currentThread())
    {
        auto const lock = std::scoped_lock { _creditMutex };
        _credited.erase(thread->value);
    }
}

std::optional<ThreadCpuId> RemoteKindState::CreditedCpuClock::currentThread() const noexcept
{
    return nativeThreadCpuClock().currentThread();
}

HostWait RemoteKindState::awaitHost(std::size_t lane, IHostHandle& host)
{
    auto const thread = nativeThreadCpuClock().currentThread();
    if (!thread || lane >= _laneWaits.size())
        return HostWait {};
    auto& wait = _laneWaits[lane];
    {
        auto const lock = std::scoped_lock { wait.mutex };
        wait.host = &host;
        wait.thread = thread->value;
        wait.firstSample.reset();
        wait.baseline.reset();
    }
    return HostWait { *this, lane };
}

void RemoteKindState::endWait(std::size_t lane) noexcept
{
    auto& wait = _laneWaits[lane];
    auto const lock = std::scoped_lock { wait.mutex };
    wait.host = nullptr;
}

std::chrono::nanoseconds RemoteKindState::waitChargeOf(uint64_t thread) const noexcept
{
    // A thread waits on the one lane it holds, if on any.
    for (auto const [lane, wait]: core::views::enumerate(_laneWaits))
    {
        auto const lock = std::scoped_lock { wait.mutex };
        if (wait.host != nullptr && wait.thread == thread)
            return chargeOf(wait, lane);
    }
    return std::chrono::nanoseconds::zero();
}

std::chrono::nanoseconds RemoteKindState::chargeOf(LaneWait& wait, std::size_t lane) const noexcept
{
    // The first look asks for a sample (IHostHandle::readCpu()) and notes which one it saw, which may be
    // older than the wait; the first younger one is the baseline, and what was spent since is the charge.
    auto const reading = wait.host->readCpu(lane);
    if (!wait.firstSample)
    {
        wait.firstSample = reading ? reading->sample : 0;
        return std::chrono::nanoseconds::zero();
    }
    if (!reading)
        return std::chrono::nanoseconds::zero();
    auto const now = _clock.now();
    if (!wait.baseline)
    {
        if (reading->sample != *wait.firstSample)
            wait.baseline = WaitBaseline { .spent = reading->spent, .readAt = now };
        return std::chrono::nanoseconds::zero();
    }
    auto const spent = std::max(reading->spent - wait.baseline->spent, std::chrono::nanoseconds::zero());
    auto const elapsed =
        std::max(std::chrono::duration_cast<std::chrono::nanoseconds>(now - wait.baseline->readAt),
                 std::chrono::nanoseconds::zero());
    return std::min(spent, elapsed);
}

std::optional<std::chrono::nanoseconds> RemoteKindState::CreditedCpuClock::consumed(
    ThreadCpuId thread) const noexcept
{
    auto const own = nativeThreadCpuClock().consumed(thread);
    if (!own)
        return std::nullopt;
    auto const charged = [&] {
        auto const lock = std::scoped_lock { _kind._creditMutex };
        auto const credited = _kind._credited.find(thread.value);
        return credited != _kind._credited.end() ? saturatingSum(*own, credited->second) : *own;
    }();
    // Outside the credit's lock: a host's reading takes the wait's lock, and may wake its supervisor.
    return saturatingSum(charged, _kind.waitChargeOf(thread.value));
}

std::size_t RemoteKindState::lanesInUse() const noexcept
{
    auto const lock = std::scoped_lock { _mutex };
    return static_cast<std::size_t>(std::ranges::count(_lanes, LaneState::Held));
}

std::shared_ptr<RemoteKindState> makeRemoteKindState(core::IClock const& clock)
{
    return std::make_shared<RemoteKindState>(clock);
}

uint64_t preparedGeneration() noexcept
{
    return threadStamps.empty() ? 0 : threadStamps.back().generation;
}

} // namespace vtextension::wasm::remote
