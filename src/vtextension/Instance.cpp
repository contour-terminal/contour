// SPDX-License-Identifier: Apache-2.0
#include <vtextension/Instance.hpp>

#include <core/Assert.hpp>
#include <core/Utils.hpp>
#include <core/platform/Clock.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <vtextension/CanonicalAbi.hpp>
#include <vtextension/ControlImports.hpp>
#include <vtextension/GuestMemoryReads.hpp>
#include <vtextension/HostBindings.hpp>
#include <vtextension/PreparedLowering.hpp>
#include <vtextension/StatuslineWorld.hpp>

namespace vtextension
{

namespace
{
    /// The bytes of one WebAssembly page.
    constexpr auto WasmPageBytes = uint64_t { 64 } * 1024;

    static_assert(abi::Codec<Event>::FlatCount <= MaxFlatParameters, "update takes its event flat");
    static_assert(abi::Codec<ConfigMap>::FlatCount <= MaxFlatParameters, "load takes its config flat");

    /// @return @p extent as a cell count of the world's `u32`; negative extents count as zero.
    [[nodiscard]] uint32_t cellCount(int extent) noexcept
    {
        return static_cast<uint32_t>(std::max(extent, 0));
    }

    /// The statusline world's host functions: the first rows of the table every runtime is created with. Each
    /// row says when a backend may run it: `request-frame` only records a wish, so it may run once the call
    /// returned; `state` stores a snapshot the call cannot change, so it may be answered from one taken as
    /// the call begins (Instance::prepareResult()); `log` reads its message from guest memory the guest may
    /// reuse at once, and `run-command` answers what only the host can, so both run when called.
    constexpr auto StatuslineHostFunctions = std::array {
        wasm::HostFunction { .module = detail::HostImportModule,
                             .name = "request-frame",
                             .parameterCount = 1,
                             .delivery = wasm::HostDelivery::Deferred },
        wasm::HostFunction { .module = detail::HostImportModule, .name = "log", .parameterCount = 3 },
        wasm::HostFunction { .module = detail::HostImportModule,
                             .name = "state",
                             .parameterCount = 1,
                             .delivery = wasm::HostDelivery::Prepared },
        wasm::HostFunction { .module = detail::HostImportModule, .name = "run-command", .parameterCount = 5 },
    };

    /// How many host functions there are: the statusline world's, then the control interface's.
    constexpr auto HostFunctionCount = StatuslineHostFunctions.size() + ControlImportCount;

    /// The table every runtime is created with: the index of each row is what the runtime calls it by, and
    /// the row of Instance's handler table that runs it.
    [[nodiscard]] std::array<wasm::HostFunction, HostFunctionCount> const& hostFunctionTable() noexcept
    {
        static auto const table = [] {
            auto rows = std::array<wasm::HostFunction, HostFunctionCount> {};
            auto const next = std::ranges::copy(StatuslineHostFunctions, rows.begin()).out;
            std::ranges::copy(controlHostFunctions(), next);
            return rows;
        }();
        return table;
    }

    /// @return The control permissions @p compiled's manifest declares; none without a manifest.
    [[nodiscard]] vtcontrol::ControlGrants declaredControlOf(CompiledExtension const& compiled) noexcept
    {
        return compiled.manifest() ? controlGrantsOf(compiled.manifest()->control)
                                   : vtcontrol::ControlGrants::none();
    }
} // namespace

namespace detail
{
    std::span<wasm::HostFunction const> hostFunctions() noexcept
    {
        return hostFunctionTable();
    }
} // namespace detail

/// The guest's linear memory as the codec reaches it: every access is bounds-checked by the runtime, what
/// lifting reads is copied out once, allocations go through the guest's `cabi_realloc` and are checked as
/// well, and what lifting may spend on the host is bounded per host call.
class Instance::GuestMemory final: public abi::IGuestMemory
{
  public:
    explicit GuestMemory(Instance& instance) noexcept: _instance { instance } {}

    /// Gives the next lift the full budget of one host call.
    void resetLiftBudget() noexcept { _liftBudget = _instance._limits.maxHostCallBytes; }

    [[nodiscard]] abi::Result<void> read(abi::Address address, std::span<std::byte> into) override
    {
        return detail::readOnce(*this, address, into);
    }

    [[nodiscard]] abi::Result<std::span<std::byte>> writable(abi::Address address, uint32_t size) override
    {
        return detail::guestRange(_instance._instance->memory(address, size));
    }

    [[nodiscard]] abi::Result<abi::Address> allocate(uint32_t size, uint32_t alignment) override
    {
        auto argv = std::array<uint32_t, 4> { 0, 0, alignment, size }; // old pointer, old size, align, size
        if (auto called = _instance.callExport(_instance._exports.realloc, argv); !called)
            return std::unexpected(called.error());
        // The guest's allocator is the guest's: what it answers is checked like any other address.
        auto const address = argv[0];
        if (alignment == 0 || address % alignment != 0)
            return std::unexpected(ExtensionError::Trapped);
        return writable(address, size).transform([&](std::span<std::byte>) { return address; });
    }

    [[nodiscard]] abi::Result<void> chargeLift(uint64_t bytes) override
    {
        if (bytes > _liftBudget)
            return std::unexpected(ExtensionError::Trapped);
        _liftBudget -= bytes;
        return {};
    }

  private:
    Instance& _instance;
    uint64_t _liftBudget = 0; ///< What lifting may still spend in the current host call.
};

/// The world's host functions: each receives the core-wasm parameters the Canonical ABI flattens its
/// WIT signature to, lifts them, calls the IHostServices, and lowers the answer. A guest that breaks
/// the ABI (an address outside its memory, a string that is not UTF-8, an unknown enum case) traps.
struct Instance::HostCalls
{
    /// What runs one host function, given its flat arguments (as many as its row in HostFunctions says).
    using Handler = abi::Result<void> (*)(Instance& instance, std::span<uint32_t const> arguments);

    /// `request-frame: func(after-ms: u32)`.
    static abi::Result<void> requestFrame(Instance& instance, std::span<uint32_t const> arguments)
    {
        instance._services.requestFrame(std::chrono::milliseconds { arguments[0] });
        return {};
    }

    /// `log: func(level: log-level, message: string)`.
    static abi::Result<void> log(Instance& instance, std::span<uint32_t const> arguments)
    {
        auto reader = abi::FlatReader(arguments);
        auto const lifted = abi::Codec<LogLevel>::liftFlat(*instance._memory, reader);
        if (!lifted)
            return std::unexpected(lifted.error());
        return abi::Codec<std::string>::liftFlat(*instance._memory, reader)
            .transform([&](std::string const& message) { instance._services.log(*lifted, message); });
    }

    /// `state: func() -> state-snapshot`, whose result the guest receives at the address it passes.
    static abi::Result<void> state(Instance& instance, std::span<uint32_t const> arguments)
    {
        return abi::Codec<StateSnapshot>::store(*instance._memory, arguments[0], instance._services.state());
    }

    /// What prepares the result of a host function its row marks HostDelivery::Prepared.
    using Preparer = abi::Result<wasm::PreparedResult> (*)(Instance& instance);

    /// `state`'s snapshot, lowered as state() would store it.
    static abi::Result<wasm::PreparedResult> prepareState(Instance& instance)
    {
        return abi::prepareStore(instance._exports.realloc, instance._services.state());
    }

    /// `run-command: func(name: string, args: list<tuple<string, string>>) ->
    /// result<command-output, command-error>`, whose result the guest receives at the address it passes
    /// last.
    static abi::Result<void> runCommand(Instance& instance, std::span<uint32_t const> arguments)
    {
        auto& memory = *instance._memory;
        auto reader = abi::FlatReader(arguments.first(4));
        auto const resultAddress = arguments[4];
        auto const name = abi::Codec<std::string>::liftFlat(memory, reader);
        if (!name)
            return std::unexpected(name.error());
        auto const args = abi::Codec<ConfigMap>::liftFlat(memory, reader);
        if (!args)
            return std::unexpected(args.error());
        auto const result = run(instance, *name, *args);
        if (!result)
            return std::unexpected(result.error());
        return abi::Codec<abi::CommandResult>::store(memory, resultAddress, *result);
    }

    /// Runs the command a `run-command` call names, with the guest's deadline standing still: the
    /// command's run time is the host's to bound, and its limit is far longer than a call's
    /// deadline.
    /// @return The answer for the guest; `DeadlineExceeded` if the call's deadline was spent before
    ///         the command could start, in which case it is not run.
    [[nodiscard]] static abi::Result<abi::CommandResult> run(Instance& instance,
                                                             std::string const& name,
                                                             ConfigMap const& args)
    {
        auto const token = instance.watchToken();
        auto const remaining = instance._deadline - instance._clock.now();
        instance._engine->disarm(token);
        // Once disarmed, the watchdog cannot fire any more; it may have already, or the deadline may
        // be spent all the same.
        if (instance.isDeadlineExpired() || remaining <= core::platform::SteadyDuration::zero())
            return std::unexpected(ExtensionError::DeadlineExceeded);

        auto output = instance._services.runCommand(name, args);

        instance._deadline = instance._clock.now() + remaining;
        instance._engine->armDeadline(token, std::chrono::ceil<std::chrono::milliseconds>(remaining));

        return std::move(output)
            .transform([](std::string const& stdoutText) {
                // The host reports a finished command by its output; a command that did not exit
                // normally is an error, so one that finished counts as exit code 0.
                return abi::CommandOutput { .exitCode = 0,
                                            .standardOutput = ByteList(stdoutText.begin(), stdoutText.end()),
                                            .standardError = {} };
            })
            .transform_error([](ExtensionError error) { return abi::commandErrorFor(error); });
    }

    /// A control verb, the control interface's import @p Import: served by callControlImport() with the
    /// rest of the call's deadline, which keeps running meanwhile -- unlike a command's, the host bounds the
    /// verb by the guest's own time.
    template <std::size_t Import>
    static abi::Result<void> control(Instance& instance, std::span<uint32_t const> arguments)
    {
        auto const remaining =
            std::chrono::floor<std::chrono::milliseconds>(instance._deadline - instance._clock.now());
        return callControlImport(
            Import,
            *instance._memory,
            arguments,
            instance._services,
            instance._declaredControl,
            ControlCallBudget { .remaining = remaining, .deadline = instance._deadlineState });
    }

    /// What runs each host function, by its index in the host function table.
    static constexpr auto Handlers = []<std::size_t... Import>(std::index_sequence<Import...>) {
        return std::array<Handler, HostFunctionCount> {
            &requestFrame, &log, &state, &runCommand, &control<Import>...
        };
    }(std::make_index_sequence<ControlImportCount> {});
    static_assert(StatuslineHostFunctions.size() == 4, "a handler for every statusline host function");

    /// What prepares each host function's result, by its index in the host function table; null where its
    /// row is not HostDelivery::Prepared. The control verbs are all synchronous.
    static constexpr auto Preparers = [] {
        auto preparers = std::array<Preparer, HostFunctionCount> {};
        preparers[2] = &prepareState;
        return preparers;
    }();
    static_assert(
        [] {
            for (auto const index: std::views::iota(std::size_t { 0 }, StatuslineHostFunctions.size()))
                if ((StatuslineHostFunctions[index].delivery == wasm::HostDelivery::Prepared)
                    != (Preparers[index] != nullptr))
                    return false;
            return true;
        }(),
        "a preparer for every prepared host function, and only for those");
};

Instance::Instance(PrivateTag /*unused*/,
                   std::shared_ptr<CompiledExtension const> compiled,
                   IHostServices& services,
                   core::platform::IClock& clock,
                   ExtensionLimits limits,
                   HostAdmission admission):
    _compiled { std::move(compiled) },
    _engine { _compiled->engine().shared_from_this() },
    _services { services },
    _clock { clock },
    _limits { limits },
    _declaredControl { declaredControlOf(*_compiled) },
    _memory { std::make_unique<GuestMemory>(*this) },
    _admission { admission }
{
}

Instance::~Instance() = default;

std::expected<std::unique_ptr<Instance>, ExtensionError> Instance::create(Engine& engine,
                                                                          CompiledExtension const& compiled,
                                                                          IHostServices& services,
                                                                          core::platform::IClock& clock,
                                                                          ExtensionLimits limits)
{
    Require(&engine == &compiled.engine());
    // The memory and stack caps are the engine's runtime's: an instance cannot be held to others.
    Require(limits.memoryBytes == engine.limits().memoryBytes
            && limits.stackBytes == engine.limits().stackBytes);
    // Refused before anything is instantiated: a host that keeps dying is not started again.
    auto const admission = compiled.admitHost();
    if (!admission)
        return std::unexpected(admission.error());
    auto instance = std::make_unique<Instance>(
        PrivateTag {}, compiled.shared_from_this(), services, clock, limits, *admission);
    if (auto instantiated = instance->instantiate(); !instantiated)
    {
        instance->reportHostFault(instantiated.error());
        return std::unexpected(instantiated.error());
    }
    return instance;
}

void Instance::reportHostFault(ExtensionError error) noexcept
{
    if (error != ExtensionError::HostUnavailable)
        return;
    if (auto const admission = std::exchange(_admission, std::nullopt))
        _compiled->recordHostFault(*admission);
}

std::expected<void, ExtensionError> Instance::instantiate()
{
    auto& module = _compiled->module();

    auto const exceedsCap = [&](wasm::ExportDescription const& entry) {
        return entry.kind == wasm::ExternKind::Memory
               && uint64_t { entry.initialPages } * WasmPageBytes > _limits.memoryBytes;
    };
    if (std::ranges::any_of(module.exports(), exceedsCap))
        return std::unexpected(ExtensionError::OutOfMemory);

    auto instance = module.instantiate(*this);
    if (!instance)
        return std::unexpected(instance.error());
    _instance = std::move(*instance);

    auto const lookup = [&](std::string_view name) {
        return _instance->function(name);
    };
    auto const load = lookup("load");
    auto const update = lookup("update");
    auto const render = lookup("render");
    auto const realloc = lookup("cabi_realloc");
    // The world check found them; a runtime that cannot is one that cannot instantiate the module.
    if (!load || !update || !render || !realloc)
        return std::unexpected(ExtensionError::InvalidComponent);
    _exports = Exports { .load = *load,
                         .update = *update,
                         .render = *render,
                         .realloc = *realloc,
                         .postLoad = lookup("cabi_post_load"),
                         .postUpdate = lookup("cabi_post_update"),
                         .postRender = lookup("cabi_post_render") };
    // A WASI reactor's `_initialize` runs here, once, under the load deadline: the backend does not run it
    // while instantiating, where no deadline could stop it (IWasmModule::instantiate).
    // Not kept with the other exports: nothing but this may call it.
    auto const initialize = lookup("_initialize");
    if (!initialize)
        return {};
    return guarded(_limits.loadDeadline, [&] { return callExport(*initialize, {}); });
}

WatchToken Instance::watchToken() noexcept
{
    return WatchToken { .instance = _instance.get(), .state = &_deadlineState };
}

bool Instance::isDeadlineExpired() const noexcept
{
    return _deadlineState.load(std::memory_order_acquire) == DeadlineState::Expired;
}

template <typename Body>
auto Instance::guarded(std::chrono::milliseconds timeout, Body const& body) -> decltype(body())
{
    Require(_engine->backend().isCurrentThreadPrepared());
    if (_fault)
        return std::unexpected(*_fault);

    _hostCallError.reset();
    _memory->resetLiftBudget();
    _deadline = _clock.now() + timeout;
    // Disarmed on every way out of the body, an exception included, which becomes a fault: no
    // deadline may outlive the call, or the watchdog could later interrupt a destroyed instance.
    auto result = runGuarded(*_engine, watchToken(), timeout, body);

    if (!result)
        _fault = result.error();
    else if (isDeadlineExpired())
        // The deadline expired after the guest returned, while the host was still lifting the result:
        // the call overran all the same, and the instance is interrupted.
        _fault = ExtensionError::DeadlineExceeded;

    if (_fault)
    {
        reportHostFault(*_fault);
        return std::unexpected(*_fault);
    }
    return result;
}

std::expected<void, ExtensionError> Instance::callExport(wasm::ExportFunction function,
                                                         std::span<uint32_t> argv)
{
    return _instance->call(function, argv).transform_error([this](wasm::CallFailure failure) {
        return guestFailure(failure);
    });
}

std::expected<void, ExtensionError> Instance::callPostReturn(OptionalFunction function, uint32_t result)
{
    if (!function)
        return {};
    auto argv = std::array { result };
    return callExport(*function, argv);
}

ExtensionError Instance::guestFailure(wasm::CallFailure failure) const noexcept
{
    // A host that died ranks first: a host call failing meanwhile is its consequence, not the cause.
    if (failure == wasm::CallFailure::HostCrashed)
        return ExtensionError::HostUnavailable;
    if (_hostCallError)
        return *_hostCallError;
    if (isDeadlineExpired())
        return ExtensionError::DeadlineExceeded;
    // Refused growth is seen only as the reason this very call failed. Growth refused in a call that
    // returned (a guest allocator that copes with `memory.grow` failing) is not reported by the runtime
    // interface, so a later failure in the same guarded body is `Trapped`, where WAMR driven directly
    // once said `OutOfMemory` -- a documented deviation, in the label only. Refusal inside a host call's
    // allocation does reach here as `OutOfMemory`: the host call records it as its error, which ranks first.
    switch (failure)
    {
        case wasm::CallFailure::MemoryGrowthRefused: return ExtensionError::OutOfMemory;
        case wasm::CallFailure::HostCrashed: return ExtensionError::HostUnavailable;
        case wasm::CallFailure::Trap:
        case wasm::CallFailure::Interrupted:
        case wasm::CallFailure::HostFailure: return ExtensionError::Trapped;
    }
    return ExtensionError::Trapped;
}

std::unexpected<ExtensionError> Instance::failHostCall(ExtensionError error) noexcept
{
    if (!_hostCallError)
        _hostCallError = error;
    return std::unexpected(error);
}

std::expected<void, ExtensionError> Instance::callHost(std::size_t functionIndex,
                                                       std::span<uint32_t const> arguments) noexcept
{
    // The runtime calls only what it was created with, each with its arity; anything else is a guest
    // the host cannot serve.
    if (functionIndex >= HostCalls::Handlers.size()
        || arguments.size() != hostFunctionTable().at(functionIndex).parameterCount)
        return failHostCall(ExtensionError::Trapped);
    // Host calls do not nest. The only way into one from inside another is the guest's `cabi_realloc`,
    // which the host calls while it stores a result; a guest that makes a host call from there would
    // run host code against a half-stored result.
    if (_hostCall == HostCallState::InProgress)
        return failHostCall(ExtensionError::Trapped);

    // Called from inside the runtime: no exception may leave. One that a host function throws (the host
    // could not allocate, a host service failed) faults the call instead.
    _hostCall = HostCallState::InProgress;
    auto result = abi::Result<void> {};
    try
    {
        _memory->resetLiftBudget();
        result = HostCalls::Handlers[functionIndex](*this, arguments);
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

std::optional<wasm::PreparedResult> Instance::prepareResult(std::size_t functionIndex) noexcept
{
    if (_entryCall != EntryCall::Running || _hostCall == HostCallState::InProgress
        || functionIndex >= HostCalls::Preparers.size() || HostCalls::Preparers[functionIndex] == nullptr)
        return std::nullopt;
    // Nothing prepared is no fault: the host function then runs when the guest calls it, and fails there if
    // it must.
    try
    {
        auto prepared = HostCalls::Preparers[functionIndex](*this);
        return prepared ? std::optional { *std::move(prepared) } : std::nullopt;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

template <typename Call>
auto Instance::entryCall(Call const& call) -> decltype(call())
{
    _entryCall = EntryCall::Running;
    auto const idle = core::Finally { [this] { _entryCall = EntryCall::Idle; } };
    return call();
}

std::expected<EventKinds, ExtensionError> Instance::load(ConfigMap const& config)
{
    return guarded(_limits.loadDeadline, [&]() -> std::expected<EventKinds, ExtensionError> {
        auto argv = abi::FlatValues {};
        if (auto lowered = abi::Codec<ConfigMap>::lowerFlat(*_memory, config, argv); !lowered)
            return std::unexpected(lowered.error());
        if (auto called = entryCall([&] { return callExport(_exports.load, argv); }); !called)
            return std::unexpected(called.error());
        auto reader = abi::FlatReader(std::span { argv }.first(1));
        auto const kinds = abi::Codec<EventKinds>::liftFlat(*_memory, reader);
        if (!kinds)
            return std::unexpected(kinds.error());
        return callPostReturn(_exports.postLoad, argv.front()).transform([&] {
            return (*kinds & SubscribableKinds) | AlwaysDelivered;
        });
    });
}

std::expected<RenderRequest, ExtensionError> Instance::update(Event const& event)
{
    return guarded(_limits.callDeadline, [&]() -> std::expected<RenderRequest, ExtensionError> {
        auto argv = abi::FlatValues {};
        if (auto lowered = abi::Codec<Event>::lowerFlat(*_memory, event, argv); !lowered)
            return std::unexpected(lowered.error());
        if (auto called = entryCall([&] { return callExport(_exports.update, argv); }); !called)
            return std::unexpected(called.error());
        auto reader = abi::FlatReader(std::span { argv }.first(1));
        auto const request = abi::Codec<RenderRequest>::liftFlat(*_memory, reader);
        if (!request)
            return std::unexpected(request.error());
        return callPostReturn(_exports.postUpdate, argv.front()).transform([&] { return *request; });
    });
}

std::expected<std::string, ExtensionError> Instance::render(vtpty::PageSize size)
{
    return guarded(_limits.callDeadline, [&]() -> std::expected<std::string, ExtensionError> {
        auto argv = std::array { cellCount(unbox(size.columns)), cellCount(unbox(size.lines)) };
        // The bytes are copied out, and the post-return frees them, in the one call: out of process, one
        // round trip for what were three steps.
        auto returned = entryCall([&] {
            return _instance->callReturningBytes(
                _exports.render, argv, _exports.postRender, _limits.maxRenderBytes);
        });
        if (!returned)
            return std::unexpected(guestFailure(returned.error()));
        if (!*returned)
            return std::unexpected(returned->error() == wasm::ReturnedBytesFailure::TooLarge
                                       ? ExtensionError::OutputTooLarge
                                       : ExtensionError::Trapped);
        return std::move(**returned);
    });
}

} // namespace vtextension
