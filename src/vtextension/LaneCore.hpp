// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// What a runner shares whatever world its extension speaks: the lane it runs on, the gate its callbacks
/// pass, the restart timer, and the faults it counts to decide whether to back off or give up. Runner and
/// DaemonExtensionRunner keep only their world's instance, state and delivery.

#include <core/async/StopToken.hpp>
#include <core/platform/Clock.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

#include <vtextension/ExtensionError.hpp>
#include <vtextension/ExtensionLimits.hpp>
#include <vtextension/ExtensionScheduler.hpp>

namespace vtextension
{

/// The faults an extension made within a window, and what to do after the latest one: back off, doubling per
/// recent fault, or give up.
class FaultLedger
{
  public:
    /// What to do after a fault.
    enum class Verdict : uint8_t
    {
        BackOff, ///< Start again once the back-off has passed.
        Disable, ///< Too many faults within the window: stop for good, until restarted by hand.
    };

    /// What recording one fault decided.
    struct Outcome
    {
        Verdict verdict = Verdict::BackOff;      ///< What to do.
        std::size_t faultsInWindow = 0;          ///< How many faults the window holds, this one included.
        std::chrono::milliseconds backoff { 0 }; ///< How long to wait before starting again; for BackOff.
    };

    /// The most times a back-off doubles, however many faults faultsBeforeDisable allows.
    static constexpr auto MaxBackoffDoublings = std::size_t { 16 };

    /// @param limits Where faultWindow, faultsBeforeDisable and initialBackoff are read from.
    explicit FaultLedger(ExtensionLimits const& limits) noexcept:
        _window { limits.faultWindow },
        _faultsBeforeDisable { limits.faultsBeforeDisable },
        _initialBackoff { limits.initialBackoff }
    {
    }

    /// Records a fault.
    /// @param now When it happened, by the clock the extension's timers are measured by.
    /// @return What to do now.
    [[nodiscard]] Outcome record(core::platform::SteadyTimePoint now)
    {
        _faults.push_back(now);
        while (_faults.front() + _window < now)
            _faults.pop_front();
        if (_faults.size() >= _faultsBeforeDisable)
            return Outcome { .verdict = Verdict::Disable, .faultsInWindow = _faults.size(), .backoff = {} };
        // Doubling per recent fault; the shift is capped so that no configured limit can overflow it.
        auto const doublings = std::min(_faults.size() - 1, MaxBackoffDoublings);
        return Outcome { .verdict = Verdict::BackOff,
                         .faultsInWindow = _faults.size(),
                         .backoff = _initialBackoff * (uint64_t { 1 } << doublings) };
    }

    /// Forgets every fault: a fresh window.
    void clear() noexcept { _faults.clear(); }

  private:
    std::chrono::seconds _window;
    std::size_t _faultsBeforeDisable;
    std::chrono::milliseconds _initialBackoff;
    std::deque<core::platform::SteadyTimePoint> _faults; ///< Within the window, oldest first.
};

/// The shared core of a runner's state, which is shared with the jobs and timers on its lane so that it
/// outlives the runner until its last job has run. Everything but the gate is touched on the lane only.
///
/// @tparam Derived The runner's core, which provides `start()` (creates and loads an instance, on the lane),
///         `fault(ExtensionError)` (drops the instance and decides, through recordFault(), what next) and
///         `disableWithoutRecording()` (the last resort when not even a fault could be recorded).
template <typename Derived>
class LaneCore: public std::enable_shared_from_this<Derived>
{
  public:
    /// @param scheduler Where the runner runs and waits; must outlive the core.
    /// @param limits The fault policy.
    LaneCore(IExtensionScheduler& scheduler, ExtensionLimits const& limits):
        _scheduler { scheduler }, _lane { scheduler.assignLane() }, _faults { limits }
    {
    }

    LaneCore(LaneCore const&) = delete;
    LaneCore(LaneCore&&) = delete;
    LaneCore& operator=(LaneCore const&) = delete;
    LaneCore& operator=(LaneCore&&) = delete;
    ~LaneCore() = default;

    // {{{ any thread
    /// Runs @p job on the lane, keeping the core alive until it has run.
    /// @throws What the scheduler throws when it cannot take the job.
    template <typename Job>
    void onLane(Job job)
    {
        _scheduler.post(_lane, [self = this->shared_from_this(), job = std::move(job)] {
            self->guardedJob([&] { job(*self); });
        });
    }

    /// Leaks the core on purpose: what a runner does when it cannot have its instance destroyed on the
    /// lane. Allocates nothing.
    void keepAliveForever() noexcept { _selfHold = this->shared_from_this(); }

    /// Closes the callback gate and stops what waits on the stop token; the lane's later jobs do nothing.
    void close() noexcept
    {
        {
            auto const lock = std::scoped_lock { _gateMutex };
            _gate = Gate::Closed;
        }
        _stop.request_stop();
    }
    // }}}

  protected:
    /// @return The scheduler's clock, which the runner and its timers agree on.
    [[nodiscard]] core::platform::IClock& clock() const noexcept { return _scheduler.clock(); }

    /// @return The scheduler.
    [[nodiscard]] IExtensionScheduler& scheduler() const noexcept { return _scheduler; }

    /// @return The lane the runner is pinned to.
    [[nodiscard]] LaneId lane() const noexcept { return _lane; }

    /// @return Whether the runner was closed.
    [[nodiscard]] bool isClosed() const noexcept { return _stop.stop_requested(); }

    /// @return A token that is stopped when the runner is closed.
    [[nodiscard]] core::async::StopToken stopToken() const noexcept { return _stop.get_token(); }

    /// Calls @p callback unless the runner is closed; close() waits for it. @p callback must therefore never
    /// wait on the runner's owner, which may be in its destructor.
    template <typename Callback>
    void throughGate(Callback const& callback)
    {
        auto const lock = std::scoped_lock { _gateMutex };
        if (_gate == Gate::Open)
            callback();
    }

    /// Cancels @p timer, if it is armed, and leaves it empty.
    void cancelTimer(std::optional<TimerId>& timer) noexcept
    {
        if (timer)
            _scheduler.cancel(*std::exchange(timer, std::nullopt));
    }

    /// Runs one job body: no exception may leave a job, and one that would faults the instance.
    template <typename Body>
    void guardedJob(Body const& body) noexcept
    {
        try
        {
            body();
        }
        catch (...)
        {
            try
            {
                derived().fault(ExtensionError::Trapped);
            }
            catch (...)
            {
                // Not even the fault could be recorded (out of memory): stop the extension as it is.
                derived().disableWithoutRecording();
            }
        }
    }

    /// Counts a fault now.
    /// @return What to do after it.
    [[nodiscard]] FaultLedger::Outcome recordFault() { return _faults.record(clock().now()); }

    /// Forgets the faults counted: a fresh window.
    void clearFaults() noexcept { _faults.clear(); }

    /// Arms the restart timer to call `start()` on the lane once @p backoff has passed. A fault while backing
    /// off (a job that threw) re-arms it, and never doubles.
    void scheduleRestart(std::chrono::milliseconds backoff)
    {
        cancelTimer(_restartTimer);
        _restartTimer = _scheduler.schedule(_lane, backoff, [weak = this->weak_from_this()] {
            if (auto const self = weak.lock())
                self->guardedJob([&] { self->start(); });
        });
    }

    /// The restart timer ran: it is no more.
    void restartTimerFired() noexcept { _restartTimer.reset(); }

    /// Cancels the restart timer, if one is armed.
    void cancelRestart() noexcept { cancelTimer(_restartTimer); }

  private:
    /// Whether callbacks may still be called.
    enum class Gate : uint8_t
    {
        Open,
        Closed,
    };

    [[nodiscard]] Derived& derived() noexcept { return static_cast<Derived&>(*this); }

    IExtensionScheduler& _scheduler;
    LaneId _lane;
    std::mutex _gateMutex;
    Gate _gate = Gate::Open; ///< Guarded by _gateMutex.
    core::async::StopSource _stop;
    std::optional<TimerId> _restartTimer;
    FaultLedger _faults;
    std::shared_ptr<Derived> _selfHold; ///< Set only by keepAliveForever().
};

} // namespace vtextension
