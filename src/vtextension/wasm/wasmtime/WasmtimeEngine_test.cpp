// SPDX-License-Identifier: Apache-2.0
//
// The Wasmtime backend: the backend contract every runtime must meet, and what is Wasmtime's alone,
// the features it enables unless told otherwise, checked with its C API directly.
#include <core/Utils.hpp>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <future>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <wasmtime.h>

#ifdef _WIN32
    #define WIN32_LEAN_AND_MEAN
    #include <Windows.h>
#else
    #include <csignal>
#endif

#include <vtextension/ExtensionError.hpp>
#include <vtextension/testing/TestModules.hpp>
#include <vtextension/wasm/BuildInstrumentation.hpp>
#include <vtextension/wasm/EngineFeatures.hpp>
#include <vtextension/wasm/host/IHostedEngine.hpp>
#include <vtextension/wasm/host/MemoryProvision.hpp>
#include <vtextension/wasm/remote/proto/Pdu.hpp>
#include <vtextension/wasm/remote/transport/GuestMemoryMapping.hpp>
#include <vtextension/wasm/remote/transport/OwnedHandle.hpp>
#include <vtextension/wasm/remote/transport/SharedObject.hpp>
#include <vtextension/wasm/testing/BackendContract.hpp>
#include <vtextension/wasm/testing/DecoratedEngine.hpp>
#include <vtextension/wasm/testing/FeatureModules.hpp>
#include <vtextension/wasm/testing/ProcessModules.hpp>
#include <vtextension/wasm/testing/RenderMeasurement.hpp>
#include <vtextension/wasm/testing/Wine.hpp>
#include <vtextension/wasm/wasmtime/WasmtimeEngine.hpp>
#include <vtextension/wasm/wasmtime/WasmtimeHandles.hpp>
#include <vtextension/wasm/wasmtime/WasmtimeMemoryCreator.hpp>
#include <vtextension/wasm/wasmtime/WasmtimeRuntime.hpp>

using vtextension::ExtensionError;
using vtextension::wasm::FeatureState;
using vtextension::wasm::IWasmBackend;
using vtextension::wasm::MemoryGrowthReporting;
using vtextension::wasm::ModuleIdentity;
using vtextension::wasm::RuntimeLimits;
using vtextension::wasm::wasmtime::KindState;
using vtextension::wasm::wasmtime::makeKindState;
using vtextension::wasm::wasmtime::makeWasmtimeEngine;
using vtextension::wasm::wasmtime::MemorySharing;
using vtextension::wasm::wasmtime::SignalsGuardBytes;
using vtextension::wasm::wasmtime::TrapMode;
using vtextension::wasm::wasmtime::WasmtimeConfig;

namespace
{

/// Makes the backend under test, for the contract suite.
struct WasmtimeTraits
{
    /// @return A Wasmtime backend of the one kind state this test binary shares, as a process would.
    [[nodiscard]] static std::unique_ptr<IWasmBackend> make()
    {
        return makeWasmtimeEngine(kind(), WasmtimeConfig { .trapMode = TrapMode::Software });
    }

    /// @return The one kind state this test binary shares.
    [[nodiscard]] static std::shared_ptr<KindState> const& kind()
    {
        static auto const state = makeKindState();
        return state;
    }
};

/// @return Whether an engine left at Wasmtime's feature defaults compiles @p bytes. Its traps are checked
///         in software all the same: an engine with signal-based traps would install Wasmtime's handlers
///         for the rest of this process, over the sanitizer's, and blind the signal-handler case.
[[nodiscard]] bool defaultEngineAccepts(std::span<std::uint8_t const> bytes)
{
    namespace detail = vtextension::wasm::wasmtime::detail;
    auto* const config = wasm_config_new();
    wasmtime_config_signals_based_traps_set(config, false);
    wasmtime_config_macos_use_mach_ports_set(config, false);
    // Compiled on this thread, as the backend's engines compile: Wasmtime's compilation threads
    // synchronize in Rust no sanitizer sees. What the engine accepts does not depend on it.
    wasmtime_config_parallel_compilation_set(config, false);
    auto const engine = detail::EngineHandle { wasm_engine_new_with_config(config) };
    REQUIRE(engine);
    auto* module = static_cast<wasmtime_module_t*>(nullptr);
    auto const error =
        detail::ErrorHandle { wasmtime_module_new(engine.get(), bytes.data(), bytes.size(), &module) };
    auto const owned = detail::ModuleHandle { module };
    return !error;
}

/// @return The module the WebAssembly text @p wat assembles to.
[[nodiscard]] std::vector<std::byte> assemble(std::string_view wat)
{
    namespace detail = vtextension::wasm::wasmtime::detail;
    auto bytes = wasm_byte_vec_t {};
    auto const error = detail::ErrorHandle { wasmtime_wat2wasm(wat.data(), wat.size(), &bytes) };
    REQUIRE_FALSE(error);
    auto const view = std::as_bytes(std::span { bytes.data, bytes.size });
    auto module = std::vector<std::byte> { view.begin(), view.end() };
    wasm_byte_vec_delete(&bytes);
    return module;
}

/// @return A module importing `arity` `f`, taking @p arity i32s, and exporting `call`, which calls it with
///         1, 2, ... @p arity.
[[nodiscard]] std::vector<std::byte> arityModule(uint32_t arity)
{
    auto parameters = std::string {};
    auto arguments = std::string {};
    for (auto const value: std::views::iota(uint32_t { 1 }, arity + 1))
    {
        parameters += " i32";
        arguments += std::format(" (i32.const {})", value);
    }
    return assemble(std::format(R"((module
  (import "arity" "f" (func $f (param{})))
  (func (export "call") (call $f{})))
)",
                                parameters,
                                arguments));
}

/// A host context whose every host function call calls back into its instance first, as the extension
/// host does to allocate in guest memory, and then fails.
class ReenteringHostContext final: public vtextension::wasm::IHostContext
{
  public:
    /// The instance to call back into; set once it exists.
    vtextension::wasm::IWasmInstance* instance = nullptr;
    /// What the call back into the instance returned.
    std::optional<std::expected<uint32_t, vtextension::wasm::CallFailure>> reentered;

    [[nodiscard]] std::expected<void, ExtensionError> callHost(
        std::size_t /*functionIndex*/, std::span<uint32_t const> /*arguments*/) noexcept override
    {
        auto argv = std::array<uint32_t, 2> { 2, 3 };
        auto const add = instance->function("add");
        reentered = instance->call(*add, argv).transform([&] { return argv[0]; });
        return std::unexpected(ExtensionError::PermissionDenied);
    }
};

/// `count` counts to a million and returns the count; `ping-then-count` calls `ping(0)` first.
constexpr auto CountingModule = std::string_view { R"((module
  (import "contract:test/host@0" "ping" (func $ping (param i32)))
  (func $count (export "count") (result i32) (local $n i32)
    (loop $again
      (local.set $n (i32.add (local.get $n) (i32.const 1)))
      (br_if $again (i32.lt_u (local.get $n) (i32.const 1000000))))
    (local.get $n))
  (func (export "ping-then-count") (result i32) (call $ping (i32.const 0)) (call $count)))
)" };

/// What `count` of CountingModule returns.
constexpr auto CountedTo = uint32_t { 1'000'000 };

/// A host context whose every host function call interrupts its own instance, calls back into it, and
/// absorbs the failure, as a host function may when it can do without what it asked for.
class SelfInterruptingHostContext final: public vtextension::wasm::IHostContext
{
  public:
    /// Names the instance: it is created with this context, so the two are wired after both exist.
    /// @param instance The instance; outlives every call made through this context.
    void attach(vtextension::wasm::IWasmInstance& instance) noexcept { _instance = &instance; }

    [[nodiscard]] std::expected<void, ExtensionError> callHost(
        std::size_t /*functionIndex*/, std::span<uint32_t const> /*arguments*/) noexcept override
    {
        _instance->interrupt();
        if (auto const add = _instance->function("add"))
        {
            auto argv = std::array<uint32_t, 2> { 2, 3 };
            _nested = _instance->call(*add, argv);
        }
        return {};
    }

    /// @return What the call back into the instance returned; nothing before it was made.
    [[nodiscard]] std::optional<std::expected<void, vtextension::wasm::CallFailure>> const& nested()
        const noexcept
    {
        return _nested;
    }

  private:
    vtextension::wasm::IWasmInstance* _instance = nullptr;
    std::optional<std::expected<void, vtextension::wasm::CallFailure>> _nested;
};

/// A host context whose every host function call interrupts another instance: from inside a running
/// call, at a known point of it.
class InterruptingHostContext final: public vtextension::wasm::IHostContext
{
  public:
    /// @param target The instance every host function call interrupts; outlives the context's use.
    explicit InterruptingHostContext(vtextension::wasm::IWasmInstance& target) noexcept: _target { &target }
    {
    }

    [[nodiscard]] std::expected<void, ExtensionError> callHost(
        std::size_t /*functionIndex*/, std::span<uint32_t const> /*arguments*/) noexcept override
    {
        _target->interrupt();
        return {};
    }

  private:
    vtextension::wasm::IWasmInstance* _target;
};

namespace host = vtextension::wasm::host;
namespace proto = vtextension::wasm::remote::proto;
namespace transport = vtextension::wasm::remote::transport;

/// A guest page.
constexpr auto GuestPage = proto::WasmPageBytes;

#ifndef _WIN32
/// Keeps Wasmtime's fatal-signal handlers in front of Catch2's for one case that traps through signals.
///
/// Wasmtime installs its handlers once per process, for the first engine trapping through signals.
/// Catch2 lays its own over whatever is installed when each case starts and puts that back when it ends, so
/// after the first such case Wasmtime's handlers are gone, and a later case's traps would reach Catch2 and
/// end the binary. Catch2 is a compiled library here, so CATCH_CONFIG_NO_POSIX_SIGNALS on a test target
/// cannot turn that off. Made once the case's instance exists (Wasmtime installs its handlers by then, not
/// when the engine is made), the first one records Wasmtime's handlers, installed over Catch2's; every later
/// one installs them for its scope and puts Catch2's back after it.
class EngineSignalHandlers
{
  public:
    EngineSignalHandlers(): _cases { current() }
    {
        static auto const engines = current();
        install(engines);
    }
    ~EngineSignalHandlers() { install(_cases); }
    EngineSignalHandlers(EngineSignalHandlers const&) = delete;
    EngineSignalHandlers(EngineSignalHandlers&&) = delete;
    EngineSignalHandlers& operator=(EngineSignalHandlers const&) = delete;
    EngineSignalHandlers& operator=(EngineSignalHandlers&&) = delete;

  private:
    /// The signals Wasmtime traps through on POSIX.
    static constexpr auto TrapSignals = std::array { SIGSEGV, SIGBUS, SIGILL, SIGFPE };
    using Handlers = std::array<struct sigaction, TrapSignals.size()>;

    /// @return The handlers installed now for each of the trap signals.
    [[nodiscard]] static Handlers current()
    {
        auto handlers = Handlers {};
        for (auto const index: std::views::iota(std::size_t { 0 }, TrapSignals.size()))
            sigaction(TrapSignals[index], nullptr, &handlers[index]);
        return handlers;
    }

    /// Installs @p handlers for the trap signals.
    static void install(Handlers const& handlers)
    {
        for (auto const index: std::views::iota(std::size_t { 0 }, TrapSignals.size()))
            sigaction(TrapSignals[index], &handlers[index], nullptr);
    }

    Handlers _cases; ///< What was installed when the scope began: Catch2's, put back at its end.
};
#endif

/// The object the parent grants each instance of a runtime of the contract's limits.
constexpr auto ContractObjectBytes =
    proto::memoryObjectBytes(vtextension::wasm::testing::contract::Limits.memoryBytes);

/// @return An engine whose instances run in memory they are provided, of the one kind state of this binary.
[[nodiscard]] std::unique_ptr<host::IHostedEngine> makeProvidedEngine(TrapMode trapMode = TrapMode::Software)
{
    return makeWasmtimeEngine(WasmtimeTraits::kind(),
                              WasmtimeConfig { .trapMode = trapMode, .memory = MemorySharing::Provided });
}

/// One instance's memory object as the parent holds it: made, and mapped whole, with only what it granted
/// committed -- its initial bytes, then each growth it grants -- as Contour commits (SharedGuestMemory). On
/// Windows a reserved section's pages are committed for the section, not for a view: a page the parent
/// commits is open in the helper's view too, so committing more than is granted would open the guest's closed
/// bytes. Pinned in place: its growth requests hold it.
class GrantedObject
{
  public:
    /// @param bytes The object's size.
    explicit GrantedObject(uint64_t bytes): _handle { created(bytes) }, _parent { mapped(_handle, bytes) } {}

    GrantedObject(GrantedObject&&) = delete;
    GrantedObject& operator=(GrantedObject&&) = delete;
    GrantedObject(GrantedObject const&) = delete;
    GrantedObject& operator=(GrantedObject const&) = delete;
    ~GrantedObject() = default;

    /// @return The object's handle, still the parent's.
    [[nodiscard]] transport::NativeHandle handle() const noexcept { return _handle.get(); }

    /// @return The 32-bit little-endian word at @p address, as the parent's mapping reads it: committed
    /// bytes.
    [[nodiscard]] uint32_t wordAt(std::size_t address) const
    {
        auto word = uint32_t { 0 };
        for (auto const index: std::views::iota(std::size_t { 0 }, std::size_t { 4 }))
            word |= std::to_integer<uint32_t>(_parent.bytes()[address + index]) << (index * 8);
        return word;
    }

    /// Commits the object's first @p initialBytes, as Contour does before it grants them.
    /// @return A provision of the object, mapped as the host maps it.
    [[nodiscard]] host::MemoryProvision provision(uint64_t objectBytes,
                                                  uint64_t initialBytes,
                                                  uint64_t guardBytes,
                                                  host::GrowRequest grow)
    {
        REQUIRE(_parent.commit(0, initialBytes).has_value());
        auto mapping =
            transport::GuestMemoryMapping::map(_handle.get(), objectBytes, initialBytes, guardBytes);
        REQUIRE(mapping.has_value());
        return host::MemoryProvision { .memory = std::move(*mapping), .grow = std::move(grow) };
    }

    /// @return A growth request answering every growth with @p status, recording the size each asked for;
    ///         one it grants is committed by the parent first, then opened, as Contour and the helper do.
    [[nodiscard]] host::GrowRequest answering(proto::GrowStatus status, std::vector<uint64_t>& asked)
    {
        return [this, status, &asked](transport::GuestMemoryMapping& memory, uint64_t bytes) {
            asked.push_back(bytes);
            if (status == proto::GrowStatus::Granted && (!_parent.commit(0, bytes) || !memory.open(bytes)))
                return proto::GrowStatus::Refused;
            return status;
        };
    }

  private:
    [[nodiscard]] static transport::OwnedHandle created(uint64_t bytes)
    {
        auto object = transport::createSharedObject(bytes, transport::SharedObjectUse::GuestMemory);
        REQUIRE(object.has_value());
        return std::move(*object);
    }

    [[nodiscard]] static transport::SharedMapping mapped(transport::OwnedHandle const& handle, uint64_t bytes)
    {
        auto mapping = transport::SharedMapping::map(handle.get(), bytes, transport::MapAccess::ReadWrite);
        REQUIRE(mapping.has_value());
        return std::move(*mapping);
    }

    transport::OwnedHandle _handle;
    transport::SharedMapping _parent;
};

/// @return What instantiating @p module with @p provision offered is answered with.
[[nodiscard]] std::expected<std::unique_ptr<vtextension::wasm::IWasmInstance>, ExtensionError>
instantiateWith(vtextension::wasm::IWasmModule& module,
                vtextension::wasm::IHostContext& context,
                host::MemoryProvision provision)
{
    auto const scope = host::ProvisionScope { std::move(provision) };
    return module.instantiate(context);
}

} // namespace

CONTOUR_WASM_BACKEND_CONTRACT(WasmtimeTraits)

TEST_CASE("WasmtimeEngine.kindStampsOutliveNoKind", "[wasmtime]")
{
    // A kind that comes after another, here at the very same address, is not prepared on a thread for having
    // the generation its predecessor prepared it for: a thread's stamp names its kind by serial, not address.
    auto kind = std::optional<KindState> {};
    kind.emplace();
    kind->acquireRuntime();
    auto guard = kind->enterThread();
    REQUIRE(guard.has_value());
    REQUIRE(kind->isCurrentThreadPrepared());
    auto const* const address = &*kind;
    kind->releaseRuntime();
    kind.reset();

    kind.emplace();
    REQUIRE(&*kind == address);
    kind->acquireRuntime();
    CHECK(kind->generation() == (*guard)->generation());
    CHECK_FALSE(kind->isCurrentThreadPrepared());
    auto const renewed = kind->enterThread();
    REQUIRE(renewed.has_value());
    CHECK(kind->isCurrentThreadPrepared());
    guard->reset(); // the predecessor's guard leaves alone the stamp its successor holds
    CHECK(kind->isCurrentThreadPrepared());
    kind->releaseRuntime();
}

TEST_CASE("WasmtimeEngine.hostFunctionArities", "[wasmtime]")
{
    // A host function takes from none up to MaxHostParameters i32s, each reaching the host in order. One
    // taking more cannot be provided, and the runtime is refused.
    namespace contract = vtextension::wasm::testing::contract;
    using vtextension::wasm::HostFunction;
    using vtextension::wasm::MaxHostParameters;
    auto const backend = WasmtimeTraits::make();

    for (auto const arity: { uint32_t { 0 }, uint32_t { 1 }, MaxHostParameters })
    {
        INFO("arity " << arity);
        auto const hostFunctions =
            std::array { HostFunction { .module = "arity", .name = "f", .parameterCount = arity } };
        auto const runtime = backend->createRuntime(contract::Limits, hostFunctions);
        REQUIRE(runtime.has_value());
        auto const guard = contract::enterThread(*backend);
        auto const module = (*runtime)->load(ModuleIdentity {}, arityModule(arity));
        REQUIRE(module.has_value());
        auto context = contract::RecordingHostContext {};
        auto const instance = contract::instantiate(**module, context);

        CHECK(instance->call(contract::functionOf(*instance, "call"), {}).has_value());
        auto const expected = std::ranges::to<std::vector>(std::views::iota(uint32_t { 1 }, arity + 1));
        CHECK(context.calls()
              == std::vector { contract::HostCall {
                  .functionIndex = 0, .arguments = expected, .thread = std::this_thread::get_id() } });
    }

    auto const tooMany = std::array { HostFunction {
        .module = "arity", .name = "f", .parameterCount = MaxHostParameters + 1 } };
    auto const refused = backend->createRuntime(contract::Limits, tooMany);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == ExtensionError::RuntimeUnavailable);
}

TEST_CASE("WasmtimeEngine.hostFunctionCallsBackIn", "[wasmtime]")
{
    // A host function calling back into its instance, as the extension host does to allocate in guest
    // memory, gets its answer from the same store; its own failure after that still fails the outer call
    // as a host failure.
    namespace contract = vtextension::wasm::testing::contract;
    auto const backend = WasmtimeTraits::make();
    auto const runtime = contract::createRuntime(*backend);
    auto const guard = contract::enterThread(*backend);
    auto const module = contract::load(*runtime, contract::InstanceModule);
    auto context = ReenteringHostContext {};
    auto const instance = contract::instantiate(*module, context);
    context.instance = instance.get();

    auto const called = instance->call(contract::functionOf(*instance, "ping-then-store"), {});
    REQUIRE_FALSE(called.has_value());
    CHECK(called.error() == vtextension::wasm::CallFailure::HostFailure);
    CHECK(context.reentered == std::expected<uint32_t, vtextension::wasm::CallFailure> { 5 });
    CHECK(contract::wordAt(*instance, 0) == 0);
}

TEST_CASE("WasmtimeEngine.callsWideExports", "[wasmtime]")
{
    // An export taking more values than a call passes without allocating still receives every one, in
    // order: `sum` returns the first of 20 parameters plus twice the second, and so on.
    namespace contract = vtextension::wasm::testing::contract;
    constexpr auto Width = uint32_t { 20 };
    auto parameters = std::string {};
    auto body = std::string { "(i32.const 0)" };
    for (auto const index: std::views::iota(uint32_t { 0 }, Width))
    {
        parameters += " i32";
        body = std::format("(i32.add {} (i32.mul (local.get {}) (i32.const {})))", body, index, index + 1);
    }
    auto const backend = WasmtimeTraits::make();
    auto const runtime = contract::createRuntime(*backend);
    auto const guard = contract::enterThread(*backend);
    auto const module =
        runtime->load(ModuleIdentity {},
                      assemble(std::format(
                          R"((module (func (export "sum") (param{}) (result i32) {})))", parameters, body)));
    REQUIRE(module.has_value());
    auto context = contract::RecordingHostContext {};
    auto const instance = contract::instantiate(**module, context);

    // Passed 1, 2, ... 20: 1² + 2² + ... + 20², which no other order of them gives.
    auto argv = std::ranges::to<std::vector>(std::views::iota(uint32_t { 1 }, Width + 1));
    REQUIRE(instance->call(contract::functionOf(*instance, "sum"), argv).has_value());
    CHECK(argv[0] == 2870);
}

TEST_CASE("WasmtimeEngine.refusesWhatWasmtimeEnablesByDefault", "[wasmtime]")
{
    // A feature Wasmtime enables unless told otherwise is refused only because the backend switched it
    // off. Each such module is checked against both: a default engine accepts it, the backend refuses it.
#ifndef _WIN32
    struct sigaction before {};
    sigaction(SIGSEGV, nullptr, &before);
#endif
    auto const backend = WasmtimeTraits::make();
    auto const runtime = vtextension::wasm::testing::contract::createRuntime(*backend);
    auto enabledByDefault = std::size_t { 0 };
    for (auto const& [feature, bytes]: vtextension::wasm::testing::FeatureModules)
    {
        auto const& row = vtextension::wasm::featureRow(feature);
        if (row.state != FeatureState::Off || !defaultEngineAccepts(bytes))
            continue;
        ++enabledByDefault;
        INFO("feature: " << row.name);
        auto const module = std::as_bytes(bytes);
        auto const loaded = runtime->load(ModuleIdentity {}, { module.begin(), module.end() });
        REQUIRE_FALSE(loaded.has_value());
        CHECK(loaded.error() == ExtensionError::InvalidComponent);
    }
    // Wasmtime 48 enables GC, exceptions, 64-bit memories, typed function references, threads, tail
    // calls, multiple memories, SIMD and relaxed SIMD by default; were none of them, this case checked
    // nothing.
    CHECK(enabledByDefault >= 9);
#ifndef _WIN32
    // Neither the backend's engines nor the default ones compared against took the process's SIGSEGV.
    struct sigaction after {};
    sigaction(SIGSEGV, nullptr, &after);
    CHECK(after.sa_sigaction == before.sa_sigaction);
#endif
}

TEST_CASE("WasmtimeEngine.refusesAZeroStack", "[wasmtime]")
{
    // Wasmtime aborts the process on an engine whose stack cap is zero; the backend refuses it first.
    auto const runtime = WasmtimeTraits::make()->createRuntime(
        RuntimeLimits { .memoryBytes = vtextension::wasm::testing::contract::Limits.memoryBytes,
                        .stackBytes = 0,
                        .tableElements = vtextension::wasm::testing::contract::Limits.tableElements },
        vtextension::wasm::testing::contract::HostFunctions);
    REQUIRE_FALSE(runtime.has_value());
    CHECK(runtime.error() == ExtensionError::RuntimeUnavailable);
}

TEST_CASE("WasmtimeEngine.leavesMemoryGrowthUnreported", "[wasmtime]")
{
    CHECK(WasmtimeTraits::make()->capabilities().memoryGrowth == MemoryGrowthReporting::Unreported);
}

TEST_CASE("WasmtimeEngine.copiesMemoryToTheParent", "[wasmtime]")
{
    // Until a host process can map memory its parent created, the parent reads and writes it by copy.
    auto const engine = makeWasmtimeEngine(WasmtimeTraits::kind(), WasmtimeConfig {});
    CHECK(engine->memoryMode() == vtextension::wasm::remote::proto::MemoryMode::Copy);
}

TEST_CASE("WasmtimeEngine.wasiReadsTheConfiguredEnvironment", "[wasmtime]")
{
    namespace contract = vtextension::wasm::testing::contract;
    // A clock reading 7 seconds past its id, and random bytes that are all 0x5A.
    auto config = WasmtimeConfig {
        .trapMode = TrapMode::Software,
        .wasiEnvironment = vtextension::wasm::wasi::ShimEnvironment {
            [](vtextension::wasm::wasi::ClockId clockId) {
                return 7'000'000'000 + uint64_t { static_cast<uint8_t>(clockId) };
            },
            [](std::span<std::byte> bytes) -> std::expected<void, vtextension::wasm::wasi::Errno> {
                std::ranges::fill(bytes, std::byte { 0x5A });
                return {};
            } },
    };
    auto const backend = makeWasmtimeEngine(WasmtimeTraits::kind(), std::move(config));
    auto const runtime = contract::createRuntime(*backend);
    auto const guard = contract::enterThread(*backend);
    auto const module = contract::load(*runtime, contract::EveryWasiFunctionModule);
    auto context = contract::RecordingHostContext {};
    auto const instance = contract::instantiate(*module, context);

    // Both write at address 64: clock_time_get reads the realtime clock (id 0), random_get fills 16 bytes.
    auto error = std::array<uint32_t, 1> {};
    REQUIRE(instance->call(contract::functionOf(*instance, "clock_time_get"), error).has_value());
    CHECK(error[0] == 0);
    auto const time = instance->memory(64, 8);
    REQUIRE(time.has_value());
    auto nanoseconds = uint64_t { 0 };
    for (auto const byte: *time | std::views::reverse)
        nanoseconds = (nanoseconds << 8U) | std::to_integer<uint64_t>(byte);
    CHECK(nanoseconds == 7'000'000'000);

    REQUIRE(instance->call(contract::functionOf(*instance, "random_get"), error).has_value());
    CHECK(error[0] == 0);
    auto const random = instance->memory(64, 16);
    REQUIRE(random.has_value());
    CHECK(std::ranges::all_of(*random, [](std::byte byte) { return byte == std::byte { 0x5A }; }));
}

TEST_CASE("Wasmtime.idleInstanceNeverWakes", "[wasmtime]")
{
    // Nothing but an interrupt moves the epoch: a guest running a million loop iterations never reaches
    // its deadline, and nothing wakes to poll it.
    namespace contract = vtextension::wasm::testing::contract;
    auto const& kind = *WasmtimeTraits::kind();
    auto const backend = WasmtimeTraits::make();
    auto const runtime = contract::createRuntime(*backend);
    auto const guard = contract::enterThread(*backend);
    auto const module = runtime->load(ModuleIdentity {}, assemble(CountingModule));
    REQUIRE(module.has_value());
    auto context = contract::RecordingHostContext {};
    auto const instance = contract::instantiate(**module, context);

    // Long enough for a ticker, were one moving the epoch, to fire many times over.
    using namespace std::chrono_literals;
    constexpr auto RunFor = 100ms;
    auto const count = contract::functionOf(*instance, "count");
    auto const before = kind.epochCallbacks();
    auto const started = std::chrono::steady_clock::now();
    auto calls = 0;
    auto counted = true;
    while (std::chrono::steady_clock::now() - started < RunFor)
    {
        auto result = std::array<uint32_t, 1> {};
        counted = counted && instance->call(count, result).has_value() && result[0] == CountedTo;
        ++calls;
    }
    INFO("calls of a million iterations each: " << calls);
    CHECK(counted);
    CHECK(kind.epochCallbacks() == before);
}

TEST_CASE("Wasmtime.nestedInterruptStopsTheOuterCall", "[wasmtime]")
{
    // An interrupt landing during a host function call stops the guest that made it, even when the host
    // function calls back in, finds that call interrupted, absorbs the failure and returns into a guest
    // that would spin forever. A regression would hang: the call runs on a thread of its own, and is
    // released by a second interrupt if it does not end in time.
    using namespace std::chrono_literals;
    namespace contract = vtextension::wasm::testing::contract;
    using vtextension::wasm::CallFailure;
    auto const backend = WasmtimeTraits::make();
    auto const runtime = contract::createRuntime(*backend);
    auto const guard = contract::enterThread(*backend);
    auto const module = runtime->load(ModuleIdentity {}, assemble(R"((module
  (import "contract:test/host@0" "ping" (func $ping (param i32)))
  (func (export "add") (param i32 i32) (result i32) (i32.add (local.get 0) (local.get 1)))
  (func (export "ping-then-spin") (call $ping (i32.const 0)) (loop (br 0))))
)"));
    REQUIRE(module.has_value());
    auto context = SelfInterruptingHostContext {};
    auto const instance = contract::instantiate(**module, context);
    context.attach(*instance);
    auto const pingThenSpin = contract::functionOf(*instance, "ping-then-spin");

    auto called = std::async(std::launch::async, [&] {
        auto const callGuard = backend->enterThread();
        return instance->call(pingThenSpin, {});
    });
    auto const ended = called.wait_for(5s) == std::future_status::ready;
    if (!ended)
        instance->interrupt();
    auto const result = called.get();
    CHECK(ended);
    CHECK(context.nested() == std::expected<void, CallFailure> { std::unexpected(CallFailure::Interrupted) });
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == CallFailure::Interrupted);
}

TEST_CASE("Wasmtime.interruptLeavesSiblingsRunning", "[wasmtime]")
{
    // An interrupt moves the epoch every instance of the runtime shares. One running when it moves wakes
    // once, finds its own instance not interrupted, and runs on; the interrupted one stays stopped.
    namespace contract = vtextension::wasm::testing::contract;
    using vtextension::wasm::CallFailure;
    auto const& kind = *WasmtimeTraits::kind();
    auto const backend = WasmtimeTraits::make();
    auto const runtime = contract::createRuntime(*backend);
    auto const guard = contract::enterThread(*backend);
    auto const module = runtime->load(ModuleIdentity {}, assemble(CountingModule));
    REQUIRE(module.has_value());
    auto targetContext = contract::RecordingHostContext {};
    auto const target = contract::instantiate(**module, targetContext);
    auto siblingContext = InterruptingHostContext { *target };
    auto const sibling = contract::instantiate(**module, siblingContext);

    auto const before = kind.epochCallbacks();
    auto result = std::array<uint32_t, 1> {};
    REQUIRE(sibling->call(contract::functionOf(*sibling, "ping-then-count"), result).has_value());
    CHECK(result[0] == CountedTo);
    CHECK(kind.epochCallbacks() - before == 1);

    auto const stopped = target->call(contract::functionOf(*target, "count"), result);
    REQUIRE_FALSE(stopped.has_value());
    CHECK(stopped.error() == CallFailure::Interrupted);

    // The epoch has not moved since: the sibling's next call runs through without waking.
    REQUIRE(sibling->call(contract::functionOf(*sibling, "count"), result).has_value());
    CHECK(kind.epochCallbacks() - before == 1);
}

TEST_CASE("Wasmtime.interruptRacingACallStopsIt", "[wasmtime]")
{
    // An interrupt landing at any point of a call's way into the guest stops it: before the call checks
    // the flag, between that check and the guest's first instruction, or while the guest runs. Each round
    // releases the interrupt a little later relative to the call than the one before.
    namespace contract = vtextension::wasm::testing::contract;
    using vtextension::wasm::CallFailure;
    auto const backend = WasmtimeTraits::make();
    auto const runtime = contract::createRuntime(*backend);
    auto const guard = contract::enterThread(*backend);
    auto const module = contract::load(*runtime, contract::InstanceModule);
    auto context = contract::RecordingHostContext {};

    constexpr auto Rounds = 200;
    auto stopped = 0;
    for (auto const round: std::views::iota(0, Rounds))
    {
        auto const instance = contract::instantiate(*module, context);
        auto const spin = contract::functionOf(*instance, "spin");
        auto go = std::atomic<bool> { false };
        auto interrupter = std::jthread([&] {
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            // A delay the optimizer cannot drop: an atomic counted up `round * 4` times.
            auto delay = std::atomic<int> { 0 };
            std::ranges::for_each(std::views::iota(0, round * 4),
                                  [&](int) { delay.fetch_add(1, std::memory_order_relaxed); });
            instance->interrupt();
        });
        go.store(true, std::memory_order_release);
        auto const called = instance->call(spin, {});
        interrupter.join();
        if (!called.has_value() && called.error() == CallFailure::Interrupted)
            ++stopped;
    }
    CHECK(stopped == Rounds);
}

TEST_CASE("WasmtimeEngine.providedMemoryBacksTheInstance", "[wasmtime]")
{
    namespace contract = vtextension::wasm::testing::contract;
    auto const engine = makeProvidedEngine();
    CHECK(engine->memoryMode() == proto::MemoryMode::Shared);
    auto const runtime = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    auto const module = contract::load(*runtime, vtextension::wasm::testing::GrowModule);
    auto object = GrantedObject { ContractObjectBytes };
    auto asked = std::vector<uint64_t> {};
    auto context = contract::RecordingHostContext {};
    auto instance = instantiateWith(
        *module,
        context,
        object.provision(
            ContractObjectBytes, GuestPage, 0, object.answering(proto::GrowStatus::Granted, asked)));
    REQUIRE(instance.has_value());

    auto argv = std::array<uint32_t, 2> { 16, 42 };
    REQUIRE((*instance)->call(contract::functionOf(**instance, "store"), argv).has_value());
    CHECK(object.wordAt(16) == 42);
    CHECK(contract::wordAt(**instance, 16) == 42);
    CHECK(asked.empty());
}

TEST_CASE("WasmtimeEngine.growthAsksAndOpens", "[wasmtime]")
{
    namespace contract = vtextension::wasm::testing::contract;
    auto const engine = makeProvidedEngine();
    auto const runtime = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    auto const module = contract::load(*runtime, vtextension::wasm::testing::GrowModule);
    auto object = GrantedObject { ContractObjectBytes };
    auto context = contract::RecordingHostContext {};
    auto asked = std::vector<uint64_t> {};
    constexpr auto Address = static_cast<uint32_t>(GuestPage + 8);

    SECTION("granted")
    {
        auto instance = instantiateWith(
            *module,
            context,
            object.provision(
                ContractObjectBytes, GuestPage, 0, object.answering(proto::GrowStatus::Granted, asked)));
        REQUIRE(instance.has_value());
        auto grown = std::array<uint32_t, 1> { 1 };
        REQUIRE((*instance)->call(contract::functionOf(**instance, "grow"), grown).has_value());
        CHECK(grown[0] == 1);
        CHECK(asked == std::vector<uint64_t> { 2 * GuestPage });

        auto argv = std::array<uint32_t, 2> { Address, 7 };
        REQUIRE((*instance)->call(contract::functionOf(**instance, "store"), argv).has_value());
        CHECK(object.wordAt(Address) == 7);
    }

    SECTION("granted without opening")
    {
        // A request that says Granted but opened nothing: the memory must not span the unopened bytes.
        auto grantsOnly = [&asked](transport::GuestMemoryMapping& /*memory*/, uint64_t bytes) {
            asked.push_back(bytes);
            return proto::GrowStatus::Granted;
        };
        auto instance = instantiateWith(
            *module, context, object.provision(ContractObjectBytes, GuestPage, 0, grantsOnly));
        REQUIRE(instance.has_value());
        auto grown = std::array<uint32_t, 1> { 1 };
        REQUIRE((*instance)->call(contract::functionOf(**instance, "grow"), grown).has_value());
        CHECK(grown[0] == 0xFFFF'FFFF);
        CHECK(asked == std::vector<uint64_t> { 2 * GuestPage });
        auto const beyond = (*instance)->memory(static_cast<uint32_t>(GuestPage), 1);
        REQUIRE_FALSE(beyond.has_value());
        CHECK(beyond.error() == vtextension::wasm::MemoryFailure::OutOfBounds);
    }

    SECTION("refused")
    {
        auto instance = instantiateWith(
            *module,
            context,
            object.provision(
                ContractObjectBytes, GuestPage, 0, object.answering(proto::GrowStatus::Refused, asked)));
        REQUIRE(instance.has_value());
        auto grown = std::array<uint32_t, 1> { 1 };
        REQUIRE((*instance)->call(contract::functionOf(**instance, "grow"), grown).has_value());
        CHECK(grown[0] == 0xFFFF'FFFF);
        CHECK(asked == std::vector<uint64_t> { 2 * GuestPage });
        auto const beyond = (*instance)->memory(static_cast<uint32_t>(GuestPage), 1);
        REQUIRE_FALSE(beyond.has_value());
        CHECK(beyond.error() == vtextension::wasm::MemoryFailure::OutOfBounds);

        // The store past the memory traps, rather than reach the closed page.
        auto argv = std::array<uint32_t, 2> { Address, 7 };
        CHECK_FALSE((*instance)->call(contract::functionOf(**instance, "store"), argv).has_value());
    }
}

TEST_CASE("WasmtimeEngine.instantiateWithoutProvisionFails", "[wasmtime]")
{
    namespace contract = vtextension::wasm::testing::contract;
    auto const engine = makeProvidedEngine();
    auto const runtime = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    auto const module = contract::load(*runtime, vtextension::wasm::testing::GrowModule);
    auto context = contract::RecordingHostContext {};

    auto const instance = module->instantiate(context);
    REQUIRE_FALSE(instance.has_value());
    CHECK(instance.error() == ExtensionError::InvalidComponent);
}

TEST_CASE("WasmtimeEngine.provisionMismatchFails", "[wasmtime]")
{
    namespace contract = vtextension::wasm::testing::contract;
    auto const engine = makeProvidedEngine();
    auto const runtime = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    auto const module = contract::load(*runtime, vtextension::wasm::testing::GrowModule);
    auto context = contract::RecordingHostContext {};
    auto asked = std::vector<uint64_t> {};

    struct Mismatch
    {
        std::string_view what;
        uint64_t objectBytes;
        uint64_t initialBytes;
    };
    for (auto const& [what, objectBytes, initialBytes]: {
             Mismatch { .what = "more initial bytes than the module's minimum",
                        .objectBytes = ContractObjectBytes,
                        .initialBytes = 2 * GuestPage },
             Mismatch { .what = "an object other than the runtime's reservation",
                        .objectBytes = 2 * ContractObjectBytes,
                        .initialBytes = GuestPage },
         })
    {
        INFO(what);
        auto object = GrantedObject { objectBytes };
        auto const instance = instantiateWith(
            *module,
            context,
            object.provision(
                objectBytes, initialBytes, 0, object.answering(proto::GrowStatus::Granted, asked)));
        REQUIRE_FALSE(instance.has_value());
        CHECK(instance.error() == ExtensionError::InvalidComponent);
    }
}

TEST_CASE("WasmtimeEngine.reservationAndGuardAreExplicit", "[wasmtime]")
{
    // Under software traps; the signalTraps* cases check what signal traps ask for.
    namespace contract = vtextension::wasm::testing::contract;
    using vtextension::wasm::wasmtime::testing::lastMemoryRequest;
    using vtextension::wasm::wasmtime::testing::MemoryRequest;
    auto const engine = makeProvidedEngine();
    CHECK(engine->memoryGuardBytes() == 0);
    auto const runtime = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    auto const module = contract::load(*runtime, vtextension::wasm::testing::GrowModule);
    auto object = GrantedObject { ContractObjectBytes };
    auto context = contract::RecordingHostContext {};
    auto asked = std::vector<uint64_t> {};
    auto const instance = instantiateWith(
        *module,
        context,
        object.provision(
            ContractObjectBytes, GuestPage, 0, object.answering(proto::GrowStatus::Granted, asked)));
    CHECK(instance.has_value());
    CHECK(lastMemoryRequest()
          == MemoryRequest { .minimum = GuestPage, .reserved = ContractObjectBytes, .guard = 0 });
}

namespace
{

/// A store that faults on provided memory under signal traps.
struct SignalFault
{
    std::string_view what;
    uint64_t initialPages; ///< The memory's initial size, all of it open.
    uint32_t index;        ///< The store's dynamic address; its static offset is 8.
};

/// Checks that @p fault traps, on an engine trapping through signals, and that the instance and the process
/// survive it.
///
/// Under signal traps Wasmtime checks an access against the reservation (the object), not the memory's
/// current size: a store past the open bytes faults in the object's closed pages, which is all that stops it.
/// A store past the object fails the check and is sent to address 0 (Spectre hardening), which faults too.
/// Both must be traps the instance survives, not faults that end the process.
void checkSignalTrap(SignalFault const& fault)
{
    namespace contract = vtextension::wasm::testing::contract;
    INFO(fault.what);
    auto const engine = makeProvidedEngine(TrapMode::Signals);
    REQUIRE(engine->memoryGuardBytes() == SignalsGuardBytes);
    auto const runtime = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    constexpr auto ObjectPages = ContractObjectBytes / GuestPage;

    auto const module = runtime->load(ModuleIdentity {},
                                      assemble(std::format(R"((module
  (memory (export "memory") {} {})
  (func (export "store") (param i32 i32) (i32.store (local.get 0) (local.get 1)))
  (func (export "store-at") (param i32) (i32.store offset=8 (local.get 0) (i32.const 7))))
)",
                                                           fault.initialPages,
                                                           ObjectPages)));
    REQUIRE(module.has_value());
    auto object = GrantedObject { ContractObjectBytes };
    auto context = contract::RecordingHostContext {};
    auto asked = std::vector<uint64_t> {};
    auto instance = instantiateWith(**module,
                                    context,
                                    object.provision(ContractObjectBytes,
                                                     fault.initialPages * GuestPage,
                                                     SignalsGuardBytes,
                                                     object.answering(proto::GrowStatus::Refused, asked)));
    REQUIRE(instance.has_value());
    CHECK(vtextension::wasm::wasmtime::testing::lastMemoryRequest()
          == vtextension::wasm::wasmtime::testing::MemoryRequest { .minimum = fault.initialPages * GuestPage,
                                                                   .reserved = ContractObjectBytes,
                                                                   .guard = SignalsGuardBytes });
#ifndef _WIN32
    auto const handlers = EngineSignalHandlers {};
#endif

    auto argv = std::array<uint32_t, 1> { fault.index };
    auto const called = (*instance)->call(contract::functionOf(**instance, "store-at"), argv);
    REQUIRE_FALSE(called.has_value());
    CHECK(called.error() == vtextension::wasm::CallFailure::Trap);

    auto stored = std::array<uint32_t, 2> { 16, 42 };
    REQUIRE((*instance)->call(contract::functionOf(**instance, "store"), stored).has_value());
    CHECK(object.wordAt(16) == 42);
}

} // namespace

// Two cases, each bringing up its own engine trapping through signals: the second proves that a case after
// the first still traps through Wasmtime's handlers (EngineSignalHandlers).
TEST_CASE("WasmtimeEngine.signalTrapsPastTheOpenBytes", "[wasmtime]")
{
    if constexpr (vtextension::wasm::ThisBuildInstrumentation
                  != vtextension::wasm::BuildInstrumentation::None)
        SKIP("an instrumented build traps in software only");
#ifdef _WIN32
    if (vtextension::wasm::testing::runsOnWine())
        SKIP("wine lets a store into a reserved page of a section's view through, unlike Windows");
#endif
    checkSignalTrap(SignalFault {
        .what = "past the open bytes", .initialPages = 1, .index = static_cast<uint32_t>(GuestPage) });
}

TEST_CASE("WasmtimeEngine.signalTrapsPastTheObject", "[wasmtime]")
{
    if constexpr (vtextension::wasm::ThisBuildInstrumentation
                  != vtextension::wasm::BuildInstrumentation::None)
        SKIP("an instrumented build traps in software only");
    checkSignalTrap(SignalFault { .what = "past the object",
                                  .initialPages = ContractObjectBytes / GuestPage,
                                  .index = static_cast<uint32_t>(ContractObjectBytes - 4) });
}

namespace
{

#ifndef _WIN32
/// @return Whether the calling thread runs with an alternate signal stack.
[[nodiscard]] bool hasAlternateSignalStack() noexcept
{
    auto current = stack_t {};
    return sigaltstack(nullptr, &current) == 0 && (current.ss_flags & SS_DISABLE) == 0;
}
#endif

/// Checks that @p trapMode's engine prepares each thread, once per thread, compiling its built-in module
/// once for the engine, however many threads it prepares.
void checkPrepareThread(TrapMode trapMode)
{
    using vtextension::wasm::wasmtime::testing::primingCompilations;
    auto const engine = makeWasmtimeEngine(WasmtimeTraits::kind(), WasmtimeConfig { .trapMode = trapMode });
    auto const compiledBefore = primingCompilations();

    // On a thread of its own, which has run no guest yet.
    auto const prepareOnANewThread = [&engine] {
        return std::async(std::launch::async, [&engine] {
#ifndef _WIN32
            auto const stackBefore = hasAlternateSignalStack();
#endif
            auto const first = engine->prepareThread();
            auto const again = engine->prepareThread();
#ifndef _WIN32
            // Under signal traps the thread runs on an alternate signal stack from then on, as Wasmtime
            // installs one the first time a guest runs on a thread; a sanitizer's own may be there already.
            auto const stackAfter = hasAlternateSignalStack();
            return std::tuple { first.has_value(), again.has_value(), stackBefore, stackAfter };
#else
            return std::tuple { first.has_value(), again.has_value(), false, false };
#endif
        });
    };
    auto const [firstOk, againOk, stackBefore, stackAfter] = prepareOnANewThread().get();
    CHECK(firstOk);
    CHECK(againOk);
    CHECK(primingCompilations() == compiledBefore + 1);
#ifndef _WIN32
    if (trapMode == TrapMode::Signals)
    {
        CHECK_FALSE(stackBefore);
        CHECK(stackAfter);
    }
#endif

    // Another thread runs it again, compiled already.
    auto const [secondOk, secondAgainOk, ignoredBefore, ignoredAfter] = prepareOnANewThread().get();
    CHECK(secondOk);
    CHECK(secondAgainOk);
    CHECK(primingCompilations() == compiledBefore + 1);

    // And this thread, after which a guest runs here as before.
    REQUIRE(engine->prepareThread().has_value());
    CHECK(primingCompilations() == compiledBefore + 1);
#ifndef _WIN32
    auto const handlers =
        trapMode == TrapMode::Signals ? std::optional<EngineSignalHandlers> { std::in_place } : std::nullopt;
#endif
    namespace contract = vtextension::wasm::testing::contract;
    auto const runtime = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    auto const module = contract::load(*runtime, vtextension::wasm::testing::GrowModule);
    auto context = contract::RecordingHostContext {};
    auto const instance = contract::instantiate(*module, context);
    auto grown = std::array<uint32_t, 1> { 1 };
    CHECK(instance->call(contract::functionOf(*instance, "grow"), grown).has_value());

    // Another engine compiles its own.
    auto const other = makeWasmtimeEngine(WasmtimeTraits::kind(), WasmtimeConfig { .trapMode = trapMode });
    REQUIRE(other->prepareThread().has_value());
    CHECK(primingCompilations() == compiledBefore + 2);
}

} // namespace

TEST_CASE("WasmtimeEngine.prepareThreadRunsTheGuestPath", "[wasmtime]")
{
    SECTION("software traps")
    {
        checkPrepareThread(TrapMode::Software);
    }
    SECTION("signal traps")
    {
        if constexpr (vtextension::wasm::ThisBuildInstrumentation
                      != vtextension::wasm::BuildInstrumentation::None)
            SKIP("an instrumented build traps in software only");
        checkPrepareThread(TrapMode::Signals);
    }
}

TEST_CASE("WasmtimeEngine.privateMemoryIsUnchanged", "[wasmtime]")
{
    namespace contract = vtextension::wasm::testing::contract;
    using vtextension::wasm::wasmtime::testing::lastMemoryRequest;
    auto const engine =
        makeWasmtimeEngine(WasmtimeTraits::kind(), WasmtimeConfig { .trapMode = TrapMode::Software });
    CHECK(engine->memoryMode() == proto::MemoryMode::Copy);
    CHECK(engine->memoryGuardBytes() == 0);
    auto const runtime = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    auto const module = contract::load(*runtime, vtextension::wasm::testing::GrowModule);
    auto object = GrantedObject { ContractObjectBytes };
    auto context = contract::RecordingHostContext {};
    auto asked = std::vector<uint64_t> {};
    auto const requestBefore = lastMemoryRequest();

    // A provision offered to an engine that allocates its own memory is neither asked for nor taken.
    auto const scope = host::ProvisionScope { object.provision(
        ContractObjectBytes, GuestPage, 0, object.answering(proto::GrowStatus::Refused, asked)) };
    auto const instance = contract::instantiate(*module, context);
    auto grown = std::array<uint32_t, 1> { 1 };
    REQUIRE(instance->call(contract::functionOf(*instance, "grow"), grown).has_value());
    CHECK(grown[0] == 1);
    CHECK(asked.empty());
    CHECK(lastMemoryRequest() == requestBefore);
    CHECK(host::takeProvision().has_value());
}

namespace
{

/// @return The artifacts of @p runtime, which @p engine must keep.
[[nodiscard]] vtextension::wasm::host::IModuleArtifacts& artifactsOf(
    vtextension::wasm::host::IHostedEngine& engine, vtextension::wasm::IWasmRuntime& runtime)
{
    auto* const artifacts = engine.artifactsOf(runtime);
    REQUIRE(artifacts != nullptr);
    return *artifacts;
}

/// @return @p artifacts' fingerprint of a runtime created by @p engine with @p limits.
[[nodiscard]] std::string fingerprintOf(vtextension::wasm::host::IHostedEngine& engine, RuntimeLimits limits)
{
    auto const runtime = vtextension::wasm::testing::contract::createRuntime(engine, limits);
    return artifactsOf(engine, *runtime).fingerprint();
}

/// What `add` and `ping-then-add` of the contract's instance module return for 2 and 3, and which host
/// calls they made.
struct InstanceResults
{
    uint32_t added = 0;           ///< What `add(2, 3)` returned.
    uint32_t pingedThenAdded = 0; ///< What `ping-then-add(2, 3)` returned.
    std::vector<vtextension::wasm::testing::contract::HostCall> calls; ///< The host calls both made.

    bool operator==(InstanceResults const&) const = default;
};

/// @return What an instance of @p module returns, and the host calls it makes.
[[nodiscard]] InstanceResults resultsOf(vtextension::wasm::IWasmModule& module)
{
    namespace contract = vtextension::wasm::testing::contract;
    auto context = contract::RecordingHostContext {};
    auto const instance = contract::instantiate(module, context);
    auto added = std::array<uint32_t, 2> { 2, 3 };
    REQUIRE(instance->call(contract::functionOf(*instance, "add"), added).has_value());
    auto pingedThenAdded = std::array<uint32_t, 2> { 2, 3 };
    REQUIRE(instance->call(contract::functionOf(*instance, "ping-then-add"), pingedThenAdded).has_value());
    return InstanceResults { .added = added[0],
                             .pingedThenAdded = pingedThenAdded[0],
                             .calls = context.calls() };
}

} // namespace

TEST_CASE("WasmtimeEngine.aSerializedModuleRunsAsCompiled", "[wasmtime]")
{
    // A module taken back from its artifact is the module compiled: it describes the same imports and
    // exports, and its instances return what the compiled module's do.
    namespace contract = vtextension::wasm::testing::contract;
    auto const engine =
        makeWasmtimeEngine(WasmtimeTraits::kind(), WasmtimeConfig { .trapMode = TrapMode::Software });
    auto const runtime = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    auto const bytes = vtextension::testing::toModule(contract::InstanceModule);
    auto const compiled = contract::load(*runtime, contract::InstanceModule);
    auto& artifacts = artifactsOf(*engine, *runtime);

    auto const artifact = artifacts.serialize(*compiled);
    REQUIRE(artifact.has_value());
    CHECK_FALSE(artifact->empty());
    auto const restored = artifacts.deserialize(*artifact, bytes);
    REQUIRE(restored.has_value());

    CHECK(std::ranges::equal((*restored)->imports(), compiled->imports()));
    CHECK(std::ranges::equal((*restored)->exports(), compiled->exports()));
    auto const expected = resultsOf(*compiled);
    CHECK(expected.added == 5);
    CHECK(expected.pingedThenAdded == 5);
    CHECK(resultsOf(**restored) == expected);
}

TEST_CASE("WasmtimeEngine.aForeignModuleIsNotSerialized", "[wasmtime]")
{
    // Only a module of the runtime itself is serialized: not one of another runtime.
    namespace contract = vtextension::wasm::testing::contract;
    auto const engine =
        makeWasmtimeEngine(WasmtimeTraits::kind(), WasmtimeConfig { .trapMode = TrapMode::Software });
    auto const runtime = contract::createRuntime(*engine);
    auto const other = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    auto const serialized =
        artifactsOf(*engine, *runtime).serialize(*contract::load(*other, contract::InstanceModule));
    REQUIRE_FALSE(serialized.has_value());
    CHECK(serialized.error() == ExtensionError::InvalidComponent);
}

TEST_CASE("WasmtimeEngine.aSerializedModuleRunsInProvidedMemory", "[wasmtime]")
{
    // Under MemorySharing::Provided, as the helper runs in Shared mode, a module taken back lives in the
    // object Contour granted, as a compiled one does.
    namespace contract = vtextension::wasm::testing::contract;
    auto const engine = makeProvidedEngine();
    auto const runtime = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    auto const bytes = vtextension::testing::toModule(vtextension::wasm::testing::GrowModule);
    auto& artifacts = artifactsOf(*engine, *runtime);
    auto const artifact =
        artifacts.serialize(*contract::load(*runtime, vtextension::wasm::testing::GrowModule));
    REQUIRE(artifact.has_value());
    auto const restored = artifacts.deserialize(*artifact, bytes);
    REQUIRE(restored.has_value());

    auto object = GrantedObject { ContractObjectBytes };
    auto asked = std::vector<uint64_t> {};
    auto context = contract::RecordingHostContext {};
    auto instance = instantiateWith(
        **restored,
        context,
        object.provision(
            ContractObjectBytes, GuestPage, 0, object.answering(proto::GrowStatus::Granted, asked)));
    REQUIRE(instance.has_value());
    auto argv = std::array<uint32_t, 2> { 16, 42 };
    REQUIRE((*instance)->call(contract::functionOf(**instance, "store"), argv).has_value());
    CHECK(object.wordAt(16) == 42);
    CHECK(contract::wordAt(**instance, 16) == 42);
}

TEST_CASE("WasmtimeEngine.aDecoratedEngineKeepsItsEnginesArtifacts", "[wasmtime]")
{
    // A decorated engine's runtime hands out the code of a decorated module, and decorates the module it
    // takes back: its instances are decorated as a loaded module's are.
    namespace contract = vtextension::wasm::testing::contract;
    auto decorations = 0;
    auto decorated = vtextension::wasm::testing::DecoratedEngine {
        makeWasmtimeEngine(WasmtimeTraits::kind(), WasmtimeConfig { .trapMode = TrapMode::Software }),
        [&decorations](std::unique_ptr<vtextension::wasm::IWasmInstance> instance) {
            ++decorations;
            return std::make_unique<vtextension::wasm::testing::ForwardingInstance>(std::move(instance));
        }
    };
    auto const runtime = contract::createRuntime(decorated);
    auto const guard = contract::enterThread(decorated);
    auto const bytes = vtextension::testing::toModule(contract::InstanceModule);
    auto const compiled = contract::load(*runtime, contract::InstanceModule);
    auto& artifacts = artifactsOf(decorated, *runtime);
    auto const artifact = artifacts.serialize(*compiled);
    REQUIRE(artifact.has_value());
    auto const restored = artifacts.deserialize(*artifact, bytes);
    REQUIRE(restored.has_value());

    auto const expected = resultsOf(*compiled);
    CHECK(decorations == 1);
    CHECK(resultsOf(**restored) == expected);
    CHECK(decorations == 2);
}

TEST_CASE("WasmtimeEngine.aForeignArtifactIsRefused", "[wasmtime]")
{
    // What fails the artifact's integrity check is refused before Wasmtime, which trusts what it
    // deserializes, ever reads it: a corrupt or truncated artifact, one of other settings, one of another
    // module. Tampering is the sandbox's to contain (D116), not this check's.
    namespace contract = vtextension::wasm::testing::contract;
    auto const engine =
        makeWasmtimeEngine(WasmtimeTraits::kind(), WasmtimeConfig { .trapMode = TrapMode::Software });
    auto const runtime = contract::createRuntime(*engine);
    auto const guard = contract::enterThread(*engine);
    auto const bytes = vtextension::testing::toModule(contract::InstanceModule);
    auto& artifacts = artifactsOf(*engine, *runtime);
    auto const artifact = artifacts.serialize(*contract::load(*runtime, contract::InstanceModule));
    REQUIRE(artifact.has_value());
    REQUIRE(artifact->size() > 1);

    auto const refuses = [&](std::span<std::byte const> foreign) {
        auto const restored = artifacts.deserialize(foreign, bytes);
        return !restored.has_value() && restored.error() == ExtensionError::InvalidComponent;
    };

    SECTION("random bytes")
    {
        auto random = std::vector<std::byte>(artifact->size());
        for (auto const [index, byte]: core::views::enumerate(random))
            byte = static_cast<std::byte>(((static_cast<std::size_t>(index) * 167U) + 13U) & 0xFFU);
        CHECK(refuses(random));
        CHECK(refuses({}));
    }

    SECTION("a truncated artifact")
    {
        CHECK(refuses(std::span { *artifact }.first(artifact->size() - 1)));
        CHECK(refuses(std::span { *artifact }.first(artifact->size() / 2)));
    }

    SECTION("an artifact of another module")
    {
        auto const other = vtextension::testing::toModule(contract::PairModule);
        auto const foreign = artifacts.serialize(*contract::load(*runtime, contract::PairModule));
        REQUIRE(foreign.has_value());
        CHECK(refuses(*foreign));
        // And this module's artifact is no other module's.
        auto const restored = artifacts.deserialize(*artifact, other);
        REQUIRE_FALSE(restored.has_value());
        CHECK(restored.error() == ExtensionError::InvalidComponent);
    }

    // An artifact is bound to its module's bytes by its digest, so no valid artifact goes with bytes that are
    // no module: other bytes are refused by the digest, before anything parses them.
    SECTION("bytes other than the module's fail the digest")
    {
        auto const notAModule = std::vector<std::byte>(16, std::byte { 0xFF });
        auto const restored = artifacts.deserialize(*artifact, notAModule);
        REQUIRE_FALSE(restored.has_value());
        CHECK(restored.error() == ExtensionError::InvalidComponent);
    }

    SECTION("an artifact of a runtime with another stack")
    {
        auto limits = contract::Limits;
        limits.stackBytes *= 2;
        auto const other = contract::createRuntime(*engine, limits);
        auto const foreign =
            artifactsOf(*engine, *other).serialize(*contract::load(*other, contract::InstanceModule));
        REQUIRE(foreign.has_value());
        CHECK(refuses(*foreign));
    }
}

TEST_CASE("WasmtimeEngine.fingerprintFollowsSettings", "[wasmtime]")
{
    namespace contract = vtextension::wasm::testing::contract;
    auto const software =
        makeWasmtimeEngine(WasmtimeTraits::kind(), WasmtimeConfig { .trapMode = TrapMode::Software });
    auto const fingerprint = fingerprintOf(*software, contract::Limits);

    CHECK(fingerprint.size() == 64);
    CHECK(std::ranges::all_of(fingerprint, [](char digit) {
        return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
    }));

    // Equal settings give an equal fingerprint, of another runtime and another engine alike.
    CHECK(fingerprintOf(*software, contract::Limits) == fingerprint);
    CHECK(fingerprintOf(
              *makeWasmtimeEngine(WasmtimeTraits::kind(), WasmtimeConfig { .trapMode = TrapMode::Software }),
              contract::Limits)
          == fingerprint);

    auto otherStack = contract::Limits;
    otherStack.stackBytes *= 2;
    CHECK(fingerprintOf(*software, otherStack) != fingerprint);

    auto otherMemory = contract::Limits;
    otherMemory.memoryBytes *= 2;
    CHECK(fingerprintOf(*software, otherMemory) != fingerprint);

    // Computed without an engine: one under TrapMode::Signals would install Wasmtime's signal handlers over
    // the sanitizer's for the rest of the process.
    using vtextension::wasm::wasmtime::artifactFingerprint;
    CHECK(artifactFingerprint(WasmtimeConfig { .trapMode = TrapMode::Software }, contract::Limits)
          == fingerprint);
    CHECK(artifactFingerprint(WasmtimeConfig { .trapMode = TrapMode::Signals }, contract::Limits)
          != fingerprint);
    CHECK(artifactFingerprint(
              WasmtimeConfig { .trapMode = TrapMode::Software, .memory = MemorySharing::Provided },
              contract::Limits)
          != fingerprint);
}

TEST_CASE("Wasmtime.measureRender", "[.measure]")
{
    // Reported, not asserted; vtextension_test's twin measures WAMR the same way.
    auto const backend = WasmtimeTraits::make();
    vtextension::wasm::testing::measureBundledRender(*backend, "Wasmtime");
}

TEST_CASE("WasmtimeEngine.resourceErrorsAreOutOfMemory", "[wasmtime]")
{
    // What Wasmtime passes on from this operating system when a mapping or an allocation is refused reads as
    // the system being out of memory, which a host refuses for a reason that does not last; anything else --
    // the other system's numbers for it among them, which mean something else here -- stays the runtime being
    // unavailable.
    using vtextension::wasm::wasmtime::resourceErrorOf;
#ifdef _WIN32
    CHECK(resourceErrorOf(
              "failed to allocate memory: Not enough memory resources are available to process this "
              "command. (os error 8)")
          == ExtensionError::OutOfMemory);
    CHECK(resourceErrorOf("VirtualAlloc failed (os error 14)") == ExtensionError::OutOfMemory);
    CHECK(resourceErrorOf("mmap failed: The paging file is too small for this operation to complete. "
                          "(os error 1455)")
          == ExtensionError::OutOfMemory);
    // ENOMEM's number is ERROR_INVALID_ACCESS here.
    CHECK(resourceErrorOf("The access code is invalid. (os error 12)") == ExtensionError::RuntimeUnavailable);
#else
    CHECK(resourceErrorOf("failed to create stack pool mapping: Cannot allocate memory (os error 12)")
          == ExtensionError::OutOfMemory);
    CHECK(resourceErrorOf("mmap failed (os error 12)") == ExtensionError::OutOfMemory);
    // Windows' out-of-memory numbers are ENOEXEC and EFAULT here.
    CHECK(resourceErrorOf("Exec format error (os error 8)") == ExtensionError::RuntimeUnavailable);
    CHECK(resourceErrorOf("Bad address (os error 14)") == ExtensionError::RuntimeUnavailable);
#endif
    CHECK(resourceErrorOf("allocation failed: out of memory") == ExtensionError::OutOfMemory);
    CHECK(resourceErrorOf("failed to parse WebAssembly module") == ExtensionError::RuntimeUnavailable);
    CHECK(resourceErrorOf("") == ExtensionError::RuntimeUnavailable);
}

TEST_CASE("WasmtimeEngine.primingErrorsAreReadForMemory", "[wasmtime]")
{
    // What priming maps each Wasmtime failure through (compilePriming, runPriming): the error's own message,
    // read out of a real wasmtime_error_t.
    using vtextension::wasm::wasmtime::detail::extensionErrorOf;
#ifdef _WIN32
    auto* const exhausted = wasmtime_error_new("failed to allocate memory: Not enough memory resources are "
                                               "available to process this command. (os error 8)");
#else
    auto* const exhausted =
        wasmtime_error_new("failed to create stack pool mapping: Cannot allocate memory (os error 12)");
#endif
    auto* const other = wasmtime_error_new("failed to parse WebAssembly module");
    CHECK(extensionErrorOf(exhausted) == ExtensionError::OutOfMemory);
    CHECK(extensionErrorOf(other) == ExtensionError::RuntimeUnavailable);
    CHECK(extensionErrorOf(nullptr) == ExtensionError::RuntimeUnavailable);
    wasmtime_error_delete(other);
    wasmtime_error_delete(exhausted);
}
