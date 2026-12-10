// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// What every remote backend of one kind shares: how often a runtime was brought up, how many are alive,
/// which threads are prepared for them, and which thread holds which lane.

#include <core/Clock.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

#include <vtextension/ExtensionError.hpp>
#include <vtextension/ThreadCpuClock.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>
#include <vtextension/wasm/remote/HostConnector.hpp>

namespace vtextension::wasm::remote
{

/// Why the calling thread got no lane.
enum class LaneRefusal : uint8_t
{
    Unprepared, ///< No guard of the kind's current generation prepares the thread.
    Exhausted,  ///< Every lane is held by another thread.
};

class HostWait;

/// The state every remote backend of one kind shares.
///
/// The generation counts the bring-ups: each time the first runtime comes alive while none is. A guard only
/// remembers the generation it was entered for, as nothing in this process needs preparing; the hosts prepare
/// their own threads. A thread prepared by a guard takes a lane the first time it calls into an instance or
/// reads its memory, and gives it back with its outermost guard: a lane is a thread's own as long as it holds
/// it, so that its calls, the host calls they make and the calls made back from those all travel on it, and
/// no other thread's do. A thread's stamps are keyed by the kind's serial, never by its address.
class RemoteKindState: public std::enable_shared_from_this<RemoteKindState>
{
  public:
    /// Takes the next serial of the process.
    /// @param clock Reads the real time between two readings of a waited-for host (awaitHost()); must outlive
    ///        the kind.
    explicit RemoteKindState(core::IClock const& clock) noexcept;

    /// Counts one more runtime alive, bringing the kind up anew if it is the first.
    void acquireRuntime() noexcept;

    /// Counts one runtime fewer alive.
    void releaseRuntime() noexcept;

    /// Prepares the calling thread for the current generation, unless it already is.
    /// @return The guard; `RuntimeUnavailable` while no runtime is alive.
    [[nodiscard]] std::expected<std::unique_ptr<IThreadGuard>, ExtensionError> enterThread();

    /// @return Whether the calling thread is prepared for the current generation.
    [[nodiscard]] bool isCurrentThreadPrepared() const noexcept;

    /// @return The current generation; 0 before the first bring-up.
    [[nodiscard]] uint64_t generation() const noexcept { return _generation.load(); }

    /// The calling thread's lane: the one it holds, or else a free one it takes until its outermost guard
    /// ends.
    /// @return The lane's index, below MaxLaneChannels; why the thread has none.
    [[nodiscard]] std::expected<std::size_t, LaneRefusal> laneOfCurrentThread();

    /// Gives a lane back. Called by the outermost guard holding it.
    /// @param lane The lane's index.
    void releaseLane(std::size_t lane) noexcept;

    /// Test hook.
    /// @return How many lanes a thread holds.
    [[nodiscard]] std::size_t lanesInUse() const noexcept;

    /// @return The kind's serial, unique in the process.
    [[nodiscard]] uint64_t serial() const noexcept { return _serial; }

    /// Charges the calling thread with CPU time a guest call of it spent in a host, as the host reported it
    /// (proto::CallHost and proto::CallResult): the kind's clock (cpuClock()) reads it as the thread's own.
    /// The charge lasts until the thread gives its lane back, once its outermost guard ended and no deadline
    /// of its calls is armed any more.
    /// @param spent What the host reported; added saturating.
    void creditCpu(std::chrono::nanoseconds spent);

    /// While a call of the calling thread waits on lane @p lane for its host (a guest running there), lets a
    /// deadline's watchdog charge the thread with what the host spends serving the lane meanwhile
    /// (IHostHandle::readCpu()), but never more than the real time between the readings: a thread spends CPU
    /// time no faster than that, so the guest of another lane of the same host process, which tells only
    /// what all of it spent, cannot charge this one for more than a guest spinning on it would. Without it a
    /// guest that never calls its host would be held by the real-time bound alone, not by its CPU budget.
    ///
    /// The charge is measured from the first sample younger than the watchdog's first look, read when the
    /// watchdog looks (CpuReadings::Sampled), never here: what a wait costs the lane's round trip is a brief
    /// uncontended mutex, and no system call. It is dropped when the wait ends, and the host's report of what
    /// the call really spent (creditCpu()) takes its place.
    /// @param lane The lane the call waits on, which the calling thread holds; below MaxLaneChannels.
    /// @param host The host the call waits for; must outlive the returned wait.
    /// @return What ends the wait when destroyed, on the same thread; inert where the thread's clock cannot
    ///         be named.
    [[nodiscard]] HostWait awaitHost(std::size_t lane, IHostHandle& host);

    /// @return The clock the kind's deadlines are spent in (IWasmBackend::threadCpuClock()): a thread's own
    ///         CPU time, plus what its guest calls spent in hosts (creditCpu()), plus what the host it waits
    ///         for spent meanwhile (awaitHost()). Its readings are sampled (CpuReadings::Sampled).
    [[nodiscard]] IThreadCpuClock const& cpuClock() const noexcept { return _cpuClock; }

  private:
    /// The kind's clock: a thread's own, and its credit.
    class CreditedCpuClock final: public IThreadCpuClock
    {
      public:
        explicit CreditedCpuClock(RemoteKindState const& kind) noexcept: _kind { kind } {}
        [[nodiscard]] std::optional<ThreadCpuId> currentThread() const noexcept override;
        [[nodiscard]] std::optional<std::chrono::nanoseconds> consumed(
            ThreadCpuId thread) const noexcept override;
        [[nodiscard]] CpuReadings readings() const noexcept override { return CpuReadings::Sampled; }

      private:
        RemoteKindState const& _kind;
    };

    friend class HostWait;

    /// Where a wait's charge is measured from: the first sample younger than the first look at it.
    struct WaitBaseline
    {
        std::chrono::nanoseconds spent {}; ///< What the host had spent by that sample.
        core::SteadyTimePoint readAt;      ///< When the watchdog read it.
    };

    /// The wait of the call on one lane for its host (awaitHost()).
    struct LaneWait
    {
        /// Guards what follows: taken by the lane's thread as its wait begins and ends, and by a watchdog as
        /// it reads the charge, which keeps the host alive while it is read.
        std::mutex mutex;
        IHostHandle* host = nullptr;          ///< What the call waits for; null while none waits.
        uint64_t thread = 0;                  ///< The waiting thread's clock (ThreadCpuId::value).
        std::optional<uint64_t> firstSample;  ///< The sample the first look saw, maybe older than the wait.
        std::optional<WaitBaseline> baseline; ///< What the charge is measured from, once there is a sample.
    };

    /// Drops the calling thread's credit (creditCpu()).
    void forgetCpuCredit() noexcept;

    /// Ends the wait on lane @p lane (awaitHost()).
    void endWait(std::size_t lane) noexcept;

    /// @return What the thread whose clock is @p thread is charged for its wait on a host, now; zero while
    ///         it waits for none, and until the wait has a baseline. Moves the wait's baseline along.
    [[nodiscard]] std::chrono::nanoseconds waitChargeOf(uint64_t thread) const noexcept;

    /// @return What @p wait, on lane @p lane, is charged now, as waitChargeOf() says. Expects its mutex
    ///         held.
    [[nodiscard]] std::chrono::nanoseconds chargeOf(LaneWait& wait, std::size_t lane) const noexcept;

    /// Whether a lane is held.
    enum class LaneState : uint8_t
    {
        Free,
        Held,
    };

    core::IClock const& _clock;
    uint64_t _serial;
    mutable std::mutex _mutex;                        ///< Guards _liveRuntimes, _lanes and bring-ups.
    std::size_t _liveRuntimes = 0;                    ///< How many runtimes are alive.
    std::atomic<uint64_t> _generation {};             ///< The current bring-up generation.
    std::array<LaneState, MaxLaneChannels> _lanes {}; ///< Which lanes a thread holds.
    mutable std::mutex _creditMutex;                  ///< Guards _credited, read by a watchdog thread.
    /// What each thread's guest calls spent in hosts, by the thread's CPU clock (ThreadCpuId::value).
    std::unordered_map<uint64_t, std::chrono::nanoseconds> _credited;
    /// The wait of each lane's call on its host; a watchdog's reading moves its baseline along.
    mutable std::array<LaneWait, MaxLaneChannels> _laneWaits {};
    CreditedCpuClock _cpuClock { *this }; ///< Reads a thread's clock and its credit.
};

/// A call's wait on its host (RemoteKindState::awaitHost()): ends it when destroyed. Neither copied nor
/// moved: it lives in the scope of the one receive it covers. Inert when default-constructed.
class HostWait
{
  public:
    HostWait() noexcept = default;

    /// @param kind The kind whose clock charges the wait.
    /// @param lane The lane the call waits on.
    HostWait(RemoteKindState& kind, std::size_t lane) noexcept: _kind { &kind }, _lane { lane } {}

    HostWait(HostWait const&) = delete;
    HostWait& operator=(HostWait const&) = delete;
    HostWait(HostWait&&) = delete;
    HostWait& operator=(HostWait&&) = delete;

    ~HostWait()
    {
        if (_kind != nullptr)
            _kind->endWait(_lane);
    }

  private:
    RemoteKindState* _kind = nullptr;
    std::size_t _lane = 0;
};

} // namespace vtextension::wasm::remote
