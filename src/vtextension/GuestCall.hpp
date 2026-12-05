// SPDX-License-Identifier: Apache-2.0
//
// Internal to vtextension: the rules every world's instance class keeps around calls into its guest.
#pragma once

#include <core/Assert.hpp>
#include <core/Utils.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include <vtextension/CanonicalAbi.hpp>
#include <vtextension/DeadlineGuard.hpp>
#include <vtextension/ExtensionError.hpp>
#include <vtextension/ExtensionLimits.hpp>
#include <vtextension/HostBreaker.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>

namespace vtextension
{
class CompiledExtension;
}

namespace vtextension::detail
{

/// One guest instance and the rules around calling into it, whatever world it speaks: the deadline of
/// every call, the fault that ends the instance, the bounded lifting of a host call's arguments, the
/// guest memory the codec reaches, the dispatch of host calls (which do not nest and let no exception
/// out), and the report of a host death to the module's breaker. Instance and DaemonInstance each hold one
/// and keep only their world's exports and handlers.
///
/// Non-movable: the watchdog's WatchToken and a control verb's ControlCallBudget point at its deadline
/// state.
class GuestCall
{
  public:
    /// @param backend The backend the instance's runtime came from; calls must be made on a thread it
    ///        prepared.
    /// @param watchdog What enforces the deadlines, and measures how much of one is spent.
    /// @param limits The instance's limits. Every reference must outlive the GuestCall.
    GuestCall(wasm::IWasmBackend& backend, IDeadlineWatchdog& watchdog, ExtensionLimits const& limits);
    ~GuestCall();

    GuestCall(GuestCall const&) = delete;
    GuestCall(GuestCall&&) = delete;
    GuestCall& operator=(GuestCall const&) = delete;
    GuestCall& operator=(GuestCall&&) = delete;

    /// Instantiates @p compiled's module, if its breaker admits a host (CompiledExtension::admitHost()),
    /// checking its memory against the cap, and looks its `cabi_realloc` up. The one call after
    /// construction: the instance needs @p context, which is the GuestCall's owner.
    /// @param compiled The module; it must outlive the GuestCall, which reports its host's death to it.
    /// @return Nothing; `HostUnavailable` if the module's host cannot be reached, or keeps dying (its breaker
    ///         is open, and nothing is instantiated); `OutOfMemory` if a memory's initial size exceeds the
    ///         cap; `InvalidComponent` if the runtime cannot instantiate it or it has no `cabi_realloc`; or
    ///         the runtime's error.
    [[nodiscard]] std::expected<void, ExtensionError> instantiate(CompiledExtension const& compiled,
                                                                  wasm::IHostContext& context);

    /// @return The instance's function export @p name; nothing if it has none.
    [[nodiscard]] std::optional<wasm::ExportFunction> function(std::string_view name) const;

    /// Runs a WASI reactor's `_initialize`, if the instance exports one, under the load deadline: the
    /// backend does not run it while instantiating, where no deadline could stop it.
    [[nodiscard]] std::expected<void, ExtensionError> initialize();

    /// Runs @p body under a deadline of @p timeout, and records any failure as the instance's fault, an
    /// exception escaping @p body included (as `Trapped`). The deadline is disarmed however the body ends. A
    /// body that returns with its deadline spent fails `DeadlineExceeded`, whether or not the watchdog caught
    /// it running: in process, it may have returned before the watchdog's next look; out of process, what
    /// the guest spent in its host is reported as the call returns.
    /// @return What @p body returned; the fault if the instance is (or now becomes) unusable.
    template <typename Body>
    [[nodiscard]] auto guarded(std::chrono::milliseconds timeout, Body const& body) -> decltype(body())
    {
        if (auto const ready = beginCall(); !ready)
            return std::unexpected(ready.error());
        auto const token = watchToken();
        auto result = runGuarded(_watchdog, token, timeout, [&] -> decltype(body()) {
            auto returned = body();
            // A call the watchdog did not catch running can have spent its deadline all the same: in process,
            // it returned before the watchdog's next look; out of process, what a guest spent in its host is
            // reported only as the call returns.
            if (returned && _watchdog.unspent(token) <= std::chrono::nanoseconds::zero())
                return std::unexpected(ExtensionError::DeadlineExceeded);
            return returned;
        });
        if (auto const failed = endCall(result ? std::nullopt : std::optional { result.error() }))
            return std::unexpected(*failed);
        return result;
    }

    /// Calls an export with @p argv as its parameters and, on return, its results.
    [[nodiscard]] std::expected<void, ExtensionError> callExport(wasm::ExportFunction function,
                                                                 std::span<uint32_t> argv);

    /// What invoke() does with an export that returns nothing: nothing.
    static constexpr auto ReturnsNothing =
        [](abi::FlatValues const& /*argv*/) noexcept -> std::expected<void, ExtensionError> {
        return {};
    };

    /// Calls an entry point's export under a deadline: lowers @p arguments flat, in order, runs @p function
    /// during which the host functions of the world may be prepared for (entryCall()), and lets @p after read
    /// what it returned. All of it is guarded() by @p timeout, so that what @p after does is under the
    /// deadline as well.
    /// @param timeout The deadline.
    /// @param function The export.
    /// @param after Given the flat values the call left in its argument array, returns the call's answer
    ///        (ReturnsNothing for an export that returns none).
    /// @param arguments The export's arguments, each lowered as its Codec does.
    /// @return What @p after returned; the lowering's or the call's error before that; the instance's fault.
    template <typename After, typename... Args>
    [[nodiscard]] auto invoke(std::chrono::milliseconds timeout,
                              wasm::ExportFunction function,
                              After const& after,
                              Args const&... arguments) -> decltype(after(std::declval<abi::FlatValues&>()))
    {
        using Answer = decltype(after(std::declval<abi::FlatValues&>()));
        return guarded(timeout, [&]() -> Answer {
            auto argv = abi::FlatValues {};
            auto lowered = abi::Result<void> {};
            (void) ((lowered = abi::Codec<Args>::lowerFlat(memory(), arguments, argv), lowered.has_value())
                    && ...);
            if (!lowered)
                return std::unexpected(lowered.error());
            if (auto const called = entryCall([&] { return callExport(function, argv); }); !called)
                return std::unexpected(called.error());
            return after(argv);
        });
    }

    /// Calls an export that returns bytes through memory, copies them out, and runs its post-return, in one
    /// step of the backend's (IWasmInstance::callReturningBytes()): out of process, one round trip.
    /// @return The bytes, or why they could not be copied out; the call's error if the guest failed.
    [[nodiscard]] std::expected<wasm::ReturnedBytes, ExtensionError> callReturningBytes(
        wasm::ExportFunction function,
        std::span<uint32_t> argv,
        std::optional<wasm::ExportFunction> postReturn,
        std::size_t maxBytes);

    /// Calls an entry point's export through @p call, during which the host functions of the world may be
    /// prepared for (mayPrepare()).
    template <typename Call>
    [[nodiscard]] auto entryCall(Call const& call) -> decltype(call())
    {
        _entryCall = EntryCallState::Running;
        auto const idle = core::Finally { [this] { _entryCall = EntryCallState::Idle; } };
        return call();
    }

    /// @return Whether a host function's result may be prepared now (IHostContext::prepareResult()): only
    ///         during an entry point's export call (entryCall()), not the calls lowering its arguments or
    ///         the guest's `_initialize`, and never inside a host call, which no other may enter.
    [[nodiscard]] bool mayPrepare() const noexcept
    {
        return _entryCall == EntryCallState::Running && _hostCall == HostCallState::Idle;
    }

    /// @return The guest's `cabi_realloc`, which a prepared result is placed through.
    [[nodiscard]] wasm::ExportFunction realloc() const noexcept { return _realloc; }

    /// Runs the host function at @p index of @p table: checks the arity the runtime called it with, refuses
    /// a host call nested in another (from the guest's `cabi_realloc` while the host stores a result),
    /// gives it a fresh lift budget, and turns an exception into `Trapped`. Called from inside the runtime.
    /// @param invoke Runs the handler, given @p index.
    /// @return Nothing; otherwise the error that faults the call.
    template <typename Invoke>
    [[nodiscard]] std::expected<void, ExtensionError> dispatch(std::size_t index,
                                                               std::span<uint32_t const> arguments,
                                                               std::span<wasm::HostFunction const> table,
                                                               Invoke const& invoke) noexcept
    {
        if (index >= table.size() || arguments.size() != table[index].parameterCount
            || _hostCall == HostCallState::InProgress)
            return failHostCall(ExtensionError::Trapped);
        _hostCall = HostCallState::InProgress;
        auto result = abi::Result<void> {};
        try
        {
            resetLiftBudget();
            result = invoke(index);
        }
        catch (...)
        {
            result = std::unexpected(ExtensionError::Trapped);
        }
        _hostCall = HostCallState::Idle;
        if (!result)
            return failHostCall(result.error());
        return {};
    }

    /// Runs @p call with the call's deadline standing still, and resumes it with what was left: for host
    /// work whose time is not the guest's (a command, a durable write). The deadline resumes on every path
    /// out of @p call, an exception included.
    /// @return What @p call answered; `DeadlineExceeded` if the deadline was spent before @p call could
    ///         start, in which case it is not made.
    template <typename Call>
    [[nodiscard]] abi::Result<std::invoke_result_t<Call const&>> pauseDeadline(Call const& call)
    {
        auto const token = watchToken();
        auto const left = _watchdog.left(token);
        _watchdog.disarm(token);
        // Once disarmed, the watchdog cannot fire any more; it may have already, or the deadline may be
        // spent all the same.
        if (isDeadlineExpired() || left.cpu <= std::chrono::nanoseconds::zero()
            || left.realTime <= std::chrono::nanoseconds::zero())
            return std::unexpected(ExtensionError::DeadlineExceeded);

        // Both halves resume as they were: a pause grants no real time, as it spends no CPU time.
        auto const resume = ResumeDeadlineOnExit { *this, left };
        return abi::Result<std::invoke_result_t<Call const&>> { std::in_place, call() };
    }

    /// @return The guest's memory, as the codec reaches it.
    [[nodiscard]] abi::IGuestMemory& memory() noexcept;

    /// @return How much of the current call's deadline is left, as the watchdog measures it.
    [[nodiscard]] std::chrono::nanoseconds remaining() { return _watchdog.unspent(watchToken()); }

    /// @return The deadline's state, which the watchdog sets from its own thread.
    [[nodiscard]] std::atomic<DeadlineState> const& deadlineState() const noexcept { return _deadlineState; }

    /// @return The error that made the instance unusable; `std::nullopt` while it is usable.
    [[nodiscard]] std::optional<ExtensionError> fault() const noexcept { return _fault; }

  private:
    class GuestMemory;

    /// Whether a host call is running in this instance, which no other host call may enter.
    enum class HostCallState : uint8_t
    {
        Idle,
        InProgress,
    };

    /// Whether an entry point's export call is in flight (entryCall()).
    enum class EntryCallState : uint8_t
    {
        Idle,
        Running,
    };

    /// Arms the call's deadline again with what was left of it, its CPU budget and its real-time bound, when
    /// it goes out of scope, however the scope is left: the end of pauseDeadline, an exception from the
    /// paused call included.
    class ResumeDeadlineOnExit
    {
      public:
        ResumeDeadlineOnExit(GuestCall& call, DeadlineLeft left) noexcept: _call { call }, _left { left } {}

        ResumeDeadlineOnExit(ResumeDeadlineOnExit const&) = delete;
        ResumeDeadlineOnExit(ResumeDeadlineOnExit&&) = delete;
        ResumeDeadlineOnExit& operator=(ResumeDeadlineOnExit const&) = delete;
        ResumeDeadlineOnExit& operator=(ResumeDeadlineOnExit&&) = delete;

        /// Takes the watchdog's mutex, as DisarmOnExit's destructor does, for the same bounded time.
        ~ResumeDeadlineOnExit();

      private:
        GuestCall& _call;
        DeadlineLeft _left;
    };

    /// Prepares a guarded call: the instance must be usable and the thread prepared.
    [[nodiscard]] std::expected<void, ExtensionError> beginCall();

    /// Records how a guarded call ended.
    /// @param error Why it failed; `std::nullopt` if it returned.
    /// @return The instance's fault, if it has one now.
    [[nodiscard]] std::optional<ExtensionError> endCall(std::optional<ExtensionError> error) noexcept;

    /// Gives the next lift the full budget of one host call.
    void resetLiftBudget() noexcept;

    /// @return What names this instance, and its deadline's state, to the watchdog.
    [[nodiscard]] WatchToken watchToken() noexcept;

    /// @return Whether the watchdog found a deadline of this instance passed.
    [[nodiscard]] bool isDeadlineExpired() const noexcept;

    /// @return Why the call that just failed in the guest failed, given what the runtime reported.
    [[nodiscard]] ExtensionError guestFailure(wasm::CallFailure failure) const noexcept;

    /// Records an error a host function hit: the call it faults fails with it.
    /// @return The error, for the runtime.
    [[nodiscard]] std::unexpected<ExtensionError> failHostCall(ExtensionError error) noexcept;

    /// Reports @p error to the module's breaker if it is a death of the instance's host, the first time only.
    void reportHostFault(ExtensionError error) noexcept;

    wasm::IWasmBackend& _backend;
    IDeadlineWatchdog& _watchdog;
    ExtensionLimits const& _limits;
    /// Written by the watchdog, from its own thread, before it interrupts the instance. Once Expired it
    /// stays so: the instance is faulted for good by then.
    std::atomic<DeadlineState> _deadlineState = DeadlineState::Running;
    std::unique_ptr<wasm::IWasmInstance> _instance; ///< Null only until instantiate() succeeded.
    wasm::ExportFunction _realloc;                  ///< The guest's `cabi_realloc`.
    std::unique_ptr<GuestMemory> _memory;
    std::optional<ExtensionError> _fault;
    std::optional<ExtensionError> _hostCallError; ///< What a host function failed with, this call.
    HostCallState _hostCall = HostCallState::Idle;
    EntryCallState _entryCall = EntryCallState::Idle;
    /// Whose breaker hears of a host death; set by instantiate().
    CompiledExtension const* _compiled = nullptr;
    /// What the instance was admitted under; taken by the one report of its host's death.
    std::optional<HostAdmission> _admission;
};

} // namespace vtextension::detail
