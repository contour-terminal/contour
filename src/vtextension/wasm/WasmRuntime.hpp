// SPDX-License-Identifier: Apache-2.0
//
// The seam between the extension host and the WebAssembly runtime that executes extensions: a
// core-module interface, below the Canonical ABI, small enough that any mature engine can implement it.
// Nothing here names a runtime; a backend (wasm/wamr/ for WAMR) implements it, and the composition root
// picks one and injects it.
//
// Every guarantee the extension host's security rests on is part of this contract, not left to a
// backend's good intentions: an interrupt that stops a call for good, a memory cap and a stack cap,
// truthful import descriptions, synchronous execution, and no process signal handler. How a fault is
// labelled may vary between backends (see MemoryGrowthReporting), never whether it is stopped.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <vtextension/ExtensionError.hpp>
#include <vtextension/ThreadCpuClock.hpp>

namespace vtextension::wasm
{

/// A core WebAssembly value type. Every flat value of the statusline world is an i32; the others are
/// named so that a module using them is described truthfully, and refused by the world check.
enum class ValueType : uint8_t
{
    Other, ///< Any type not named here: v128, a reference type.
    I32,
    I64,
    F32,
    F64,
};

/// What an import or export is.
enum class ExternKind : uint8_t
{
    Function,
    Memory,
    Table,
    Global,
};

/// Whether the runtime provides an import.
///
/// Satisfaction is decided against what the backend provides, which need not be per runtime: a backend
/// whose host-function registry is process-wide (WAMR's is) resolves an import against every runtime
/// of its kind alive at load time, and may link it to another runtime's registration of the same host
/// function. That is harmless only because runtimes alive at once provide each host function alike
/// (@see IWasmBackend::createRuntime); what is promised is that the import, once satisfied, stays
/// callable for as long as the module lives.
enum class Linkage : uint8_t
{
    Unsatisfied, ///< Nothing the runtime provides matches it, by name or by signature.
    Satisfied,   ///< The runtime provides it with this very signature; calling it reaches the provider.
};

/// Whether a backend tells a trap caused by refused memory growth apart from any other trap.
enum class MemoryGrowthReporting : uint8_t
{
    Unreported, ///< Such a trap fails a call as CallFailure::Trap.
    Reported,   ///< Such a trap fails a call as CallFailure::MemoryGrowthRefused.
};

/// Why an export call failed.
enum class CallFailure : uint8_t
{
    Trap,                ///< The guest trapped, for any reason not named below.
    Interrupted,         ///< IWasmInstance::interrupt() stopped the call, or had before it began.
    MemoryGrowthRefused, ///< The guest trapped after its memory refused to grow past the cap; only
                         ///< from a backend declaring MemoryGrowthReporting::Reported.
    HostFailure,         ///< A host function the guest called failed (IHostContext::callHost).
    HostCrashed,         ///< The host running the instance died; every later call fails so.
};

/// Why a view of an instance's memory could not be had.
enum class MemoryFailure : uint8_t
{
    OutOfBounds, ///< A byte of the range lies outside the memory, or the instance has none.
    HostCrashed, ///< The host running the instance died before it could serve the range.
};

/// Which host a module runs in. Modules with equal keys share one; an empty key gets a host of its own.
/// In-process backends ignore it.
struct ModuleIdentity
{
    std::string key; ///< What names the host; empty for a host of the module's own.

    /// @return Whether both name the same host.
    bool operator==(ModuleIdentity const&) const = default;
};

/// A function's core signature.
struct FunctionSignature
{
    std::vector<ValueType> parameters; ///< The parameter types, in order.
    std::vector<ValueType> results;    ///< The result types, in order.

    /// @return Whether every parameter and every result is an i32: the only exports an instance offers
    ///         (IWasmInstance::function).
    [[nodiscard]] bool isAllI32() const noexcept
    {
        auto const isI32 = [](ValueType type) {
            return type == ValueType::I32;
        };
        return std::ranges::all_of(parameters, isI32) && std::ranges::all_of(results, isI32);
    }

    /// @return Whether both signatures name the same types in the same order.
    bool operator==(FunctionSignature const&) const = default;
};

/// One import a module declares.
struct ImportDescription
{
    std::string module;                     ///< The import's module name.
    std::string name;                       ///< The import's field name.
    ExternKind kind = ExternKind::Function; ///< What is imported.
    FunctionSignature signature;            ///< The function's signature; empty unless kind is Function.
    /// Whether the runtime provides it; decided at load time and final.
    Linkage linkage = Linkage::Unsatisfied;

    /// @return Whether both describe the same import, alike in every field.
    bool operator==(ImportDescription const&) const = default;
};

/// One export a module declares.
struct ExportDescription
{
    std::string name;                       ///< The export's name.
    ExternKind kind = ExternKind::Function; ///< What is exported.
    FunctionSignature signature;            ///< The function's signature; empty unless kind is Function.
    uint32_t initialPages = 0; ///< The memory's initial size in 64 KiB pages; 0 unless kind is Memory.

    /// @return Whether both describe the same export, alike in every field.
    bool operator==(ExportDescription const&) const = default;
};

/// The most elements RuntimeLimits::tableElements may allow one table, and its default. It is WAMR's own
/// cap on a table declared without a maximum, which that backend cannot raise; createRuntime() refuses a
/// higher cap with `RuntimeUnavailable` on every backend, so that all of them accept the same limits.
inline constexpr auto MaxTableElements = uint32_t { 1024 };

/// The most tables one module may define. Every toolchain the host targets emits one, the indirect
/// function table; a module defining more is not loaded (`InvalidComponent`), by every backend before its
/// engine reads the module, so that all refuse it at the same step. Narrower than reference-types allows
/// (EngineFeatures.hpp), deliberately. Without this cap the
/// per-table one would bound nothing: each further table costs a guest three bytes of module.
inline constexpr auto MaxTables = uint32_t { 1 };

/// The limits a runtime holds every instance it creates to.
struct RuntimeLimits
{
    std::size_t memoryBytes = 0; ///< The cap on an instance's linear memory; growth past it is refused.
    std::size_t stackBytes = 0;  ///< The cap on an instance's stack; recursion past it traps.
    /// The cap on the elements of each table of an instance, which lives outside linear memory and so
    /// outside memoryBytes. A table whose initial size exceeds it is not instantiated (`OutOfMemory`), and
    /// `table.grow` past it returns -1, as `memory.grow` does past memoryBytes. At most MaxTableElements.
    uint32_t tableElements = MaxTableElements;
};

/// The most i32 parameters a host function can take, on every backend. The Canonical ABI passes at most 16
/// flat parameters (more go through memory), and a func with a result that does not flatten to one value
/// takes the result's address after them: 17.
inline constexpr auto MaxHostParameters = uint32_t { 17 };

/// When a backend may run a host function, against when the guest calls it. Every row allows running it
/// synchronously, which is what a backend in the calling process does with all of them; the others let a
/// backend in another process answer a guest without asking its parent mid-call.
enum class HostDelivery : uint8_t
{
    /// Runs when the guest calls it, before the guest goes on.
    Synchronous,
    /// Returns nothing the guest reads, reads nothing of its memory, and fails only for a call that broke
    /// the function's own contract: a backend may record the call and run it once the export call returned,
    /// in the order the guest made it, before call() returns. Its failure then fails that call, as
    /// `HostFailure`, as it would have when made.
    Deferred,
    /// Stores a result the export call it is made in cannot change, at the address its last argument names
    /// (as the Canonical ABI has an import return what does not flatten): a backend may answer it from what
    /// IHostContext::prepareResult() lowered before the call, until it next calls callHost() for another
    /// function. Takes at least one parameter.
    Prepared,
};

/// One host import. Every world host function takes only i32s and returns nothing.
///
/// A host function may take no parameter at all, and at most MaxHostParameters; createRuntime() refuses a
/// table holding one above that with `RuntimeUnavailable`, as it does a Prepared one taking none.
struct HostFunction
{
    std::string_view module;                           ///< The import module name it is provided under.
    std::string_view name;                             ///< The import field name it is provided under.
    uint32_t parameterCount = 0;                       ///< How many i32 parameters it takes; zero is allowed.
    HostDelivery delivery = HostDelivery::Synchronous; ///< When a backend may run it.
};

/// A function export looked up on an instance, to be called through it.
struct ExportFunction
{
    uint32_t index = 0; ///< A backend-defined handle, valid only for the instance that handed it out.
};

/// One block of bytes a prepared result places in guest memory.
struct PreparedBlock
{
    uint32_t alignment = 1; ///< What the guest allocates it aligned to: a power of two.
    std::vector<std::byte>
        bytes; ///< Its contents, with every address (PreparedAddress) still to be patched in.

    /// @return Whether both are alike in every field.
    bool operator==(PreparedBlock const&) const = default;
};

/// Where a prepared result stores the guest address of one of its blocks.
struct PreparedAddress
{
    uint32_t block = 0;  ///< The block holding the address.
    uint32_t offset = 0; ///< Where in that block: four bytes, little-endian.
    uint32_t target = 0; ///< The block whose address it is: never 0, which is not allocated.

    /// @return Whether both are alike in every field.
    bool operator==(PreparedAddress const&) const = default;
};

/// A host function's result lowered before the export call that may ask for it (HostDelivery::Prepared), to
/// be placed by whoever answers the function: block 0 is stored at the address the function's last argument
/// names; every other block is allocated, in order, by calling `allocator` as the Canonical ABI calls
/// `cabi_realloc` (`(0, 0, alignment, size)`), and must come back aligned and inside the memory; then every
/// address is patched in, and every block written. What fails there traps the guest's call, as lowering the
/// result in the host function itself would have.
struct PreparedResult
{
    ExportFunction allocator;               ///< The guest's allocator, on the instance called.
    std::vector<PreparedBlock> blocks;      ///< The blocks, the stored one first.
    std::vector<PreparedAddress> addresses; ///< The addresses to patch in.
};

/// Why the bytes an export returned could not be copied out (IWasmInstance::callReturningBytes()).
enum class ReturnedBytesFailure : uint8_t
{
    OutOfBounds, ///< The (pointer, length) pair, or the bytes it spans, lie outside the memory.
    TooLarge,    ///< They are more than were allowed.
};

/// The bytes an export returned, or why they could not be copied out.
using ReturnedBytes = std::expected<std::string, ReturnedBytesFailure>;

/// What a backend can do beyond what the contract requires of every backend.
struct BackendCapabilities
{
    /// Whether refused memory growth is told apart from other traps.
    MemoryGrowthReporting memoryGrowth = MemoryGrowthReporting::Unreported;
};

/// The host side of one instance: what a host function call made from inside it reaches.
/// Implemented by the extension host; handed to IWasmModule::instantiate().
class IHostContext
{
  public:
    IHostContext() = default;
    IHostContext(IHostContext const&) = delete;
    IHostContext(IHostContext&&) = delete;
    IHostContext& operator=(IHostContext const&) = delete;
    IHostContext& operator=(IHostContext&&) = delete;
    virtual ~IHostContext() = default;

    /// Runs one host function on behalf of the guest.
    ///
    /// Called synchronously, on the calling thread, from inside a guest call: never from a thread of
    /// the backend's own, never after the export call that made it has returned. Must not throw.
    /// @param functionIndex The host function's index in the table the runtime was created with.
    /// @param arguments Its flat i32 arguments.
    /// @return Nothing on success; an error makes the backend stop the guest call, which then fails
    ///         as CallFailure::HostFailure.
    [[nodiscard]] virtual std::expected<void, ExtensionError> callHost(
        std::size_t functionIndex, std::span<uint32_t const> arguments) noexcept = 0;

    /// Lowers the result of a host function the runtime's table marks HostDelivery::Prepared, ahead of an
    /// export call that may make it: asked on the calling thread, right before the call, by a backend that
    /// answers such functions without calling back (one in another process, which saves a round trip per
    /// answer). A backend that calls callHost() for every host function never asks. Must not throw.
    /// @param functionIndex The host function's index in the table the runtime was created with.
    /// @return The result; nothing where none is prepared for this call, and callHost() runs the function
    ///         when the guest makes it. The default prepares none.
    [[nodiscard]] virtual std::optional<PreparedResult> prepareResult(
        [[maybe_unused]] std::size_t functionIndex) noexcept
    {
        return std::nullopt;
    }
};

/// One instantiated module.
///
/// Calls into one instance never overlap, but may come from any prepared thread (@see IWasmBackend);
/// different instances of one runtime may run on different threads at once. An export call runs on the
/// calling thread, and every host function it calls runs synchronously on that same thread.
class IWasmInstance
{
  public:
    IWasmInstance() = default;
    IWasmInstance(IWasmInstance const&) = delete;
    IWasmInstance(IWasmInstance&&) = delete;
    IWasmInstance& operator=(IWasmInstance const&) = delete;
    IWasmInstance& operator=(IWasmInstance&&) = delete;
    /// Releases the instance; the module (and with it the runtime) may go with it.
    virtual ~IWasmInstance() = default;

    /// Looks a function export up, once, for later calls. Only an export whose parameters and results are
    /// all i32 (FunctionSignature::isAllI32) is offered, as call() passes nothing but u32 cells: every
    /// export the host calls is one, and any other is not offered by any backend.
    /// @param name The export's name.
    /// @return Its handle; nothing if the instance exports no function of that name with an all-i32
    ///         signature.
    [[nodiscard]] virtual std::optional<ExportFunction> function(std::string_view name) const = 0;

    /// Calls a function export on the calling thread, which must be prepared.
    /// @param function A handle function() returned on this instance.
    /// @param argv The parameters on entry, the results on return; as large as the larger of the two.
    /// @return Nothing on success; otherwise why the call failed.
    [[nodiscard]] virtual std::expected<void, CallFailure> call(ExportFunction function,
                                                                std::span<uint32_t> argv) = 0;

    /// Calls a function export returning a `list<u8>` or `string`, which the Canonical ABI returns as the
    /// address of its (pointer, length) pair; copies the bytes out; then calls the export's post-return,
    /// which may free them. One step for what are otherwise three, and for an instance in another process one
    /// round trip. The default does the three in turn; a backend may do them in one.
    /// @param function As call(); an export with at least one result.
    /// @param argv As call(); on return, argv[0] is the pair's address.
    /// @param postReturn The export's post-return function, called with argv[0] once the bytes were copied,
    /// and
    ///                   not called when they could not be; nothing for an export that has none.
    /// @param maxBytes The most bytes copied out.
    /// @return The bytes, or why they could not be copied out; why the call failed, its post-return's
    ///         included.
    [[nodiscard]] virtual std::expected<ReturnedBytes, CallFailure> callReturningBytes(
        ExportFunction function,
        std::span<uint32_t> argv,
        std::optional<ExportFunction> postReturn,
        std::size_t maxBytes)
    {
        if (auto const called = call(function, argv); !called)
            return std::unexpected(called.error());
        auto const copied = copyReturnedBytes(argv[0], maxBytes);
        if (!copied)
            return std::unexpected(copied.error());
        if (*copied && postReturn)
        {
            auto postArgv = std::array { argv[0] };
            if (auto const released = call(*postReturn, postArgv); !released)
                return std::unexpected(released.error());
        }
        return *copied;
    }

    /// A bounds-checked view of the instance's linear memory. Valid until the next call into the
    /// instance, which may grow (and so move) the memory.
    /// @param address The guest address the view starts at.
    /// @param size The view's size in bytes; 0 yields an empty span.
    /// @return The view; `OutOfBounds` if any byte of it lies outside the memory, `HostCrashed` if the host
    ///         running the instance died (only from a backend whose instances run in another process).
    [[nodiscard]] virtual std::expected<std::span<std::byte>, MemoryFailure> memory(uint32_t address,
                                                                                    uint32_t size) = 0;

    /// Stops the call running in the instance, if any, for good: callable from any thread, and final.
    /// Every later call() fails as CallFailure::Interrupted without entering the guest, including when
    /// no call was running at the moment of the interrupt. A per-call check of a flag could not close
    /// the window between the check and the entry; a sticky interrupt does.
    virtual void interrupt() noexcept = 0;

  protected:
    /// Copies out the bytes of the (pointer, length) pair at @p address, if they number at most @p maxBytes:
    /// the step of callReturningBytes() between its two calls, for a backend that makes those its own way.
    /// @return The bytes, or why not; `HostCrashed` if the host running the instance died.
    [[nodiscard]] std::expected<ReturnedBytes, CallFailure> copyReturnedBytes(uint32_t address,
                                                                              std::size_t maxBytes)
    {
        auto const outOfBounds = [](MemoryFailure failure) -> std::expected<ReturnedBytes, CallFailure> {
            if (failure == MemoryFailure::HostCrashed)
                return std::unexpected(CallFailure::HostCrashed);
            return ReturnedBytes { std::unexpected(ReturnedBytesFailure::OutOfBounds) };
        };
        auto const pair = memory(address, 8);
        if (!pair)
            return outOfBounds(pair.error());
        auto const word = [&](std::size_t offset) {
            auto value = uint32_t { 0 };
            for (auto const index: { 3, 2, 1, 0 })
                value = (value << 8)
                        | std::to_integer<uint32_t>((*pair)[offset + static_cast<std::size_t>(index)]);
            return value;
        };
        auto const pointer = word(0);
        auto const length = word(4);
        if (length > maxBytes)
            return ReturnedBytes { std::unexpected(ReturnedBytesFailure::TooLarge) };
        auto const bytes = memory(pointer, length);
        if (!bytes)
            return outOfBounds(bytes.error());
        auto text = std::string(length, '\0');
        std::ranges::transform(
            *bytes, text.begin(), [](std::byte value) { return static_cast<char>(value); });
        return ReturnedBytes { std::move(text) };
    }
};

/// A loaded, uninstantiated module. Describing it runs none of its code.
class IWasmModule
{
  public:
    IWasmModule() = default;
    IWasmModule(IWasmModule const&) = delete;
    IWasmModule(IWasmModule&&) = delete;
    IWasmModule& operator=(IWasmModule const&) = delete;
    IWasmModule& operator=(IWasmModule&&) = delete;
    /// Releases the module; the runtime may go with it.
    virtual ~IWasmModule() = default;

    /// @return The module's imports, in declaration order, each with whether the runtime provides it.
    ///         A backend reports this truthfully at load time: an import described as satisfied never
    ///         traps as unlinked when called. Applying an allow-list is the caller's business.
    [[nodiscard]] virtual std::span<ImportDescription const> imports() const noexcept = 0;

    /// @return The module's exports, in declaration order.
    [[nodiscard]] virtual std::span<ExportDescription const> exports() const noexcept = 0;

    /// Instantiates the module under the runtime's limits, with WASI preview 1 as the backend provides
    /// it: no arguments, no environment, no preopened directory, and standard streams whose writes
    /// reach nobody. May run on another prepared thread than the one that loaded the module, and on several
    /// prepared threads at once: concurrent instantiations of one module neither fail nor disturb one another
    /// (the panes sharing one compiled extension instantiate it on their own workers).
    ///
    /// A WASI reactor (a module that imports WASI and exports `_initialize`, as every Rust guest built
    /// with Rust 1.100 or newer does) is not initialized here: the backend never runs its `_initialize`,
    /// which here would run before any IWasmInstance exists to interrupt it, under no deadline, and with
    /// host functions failing. The instance exports it under its own name, and the caller calls it,
    /// exactly once (wasi-libc's traps on a second call), before any other export.
    /// @param context What the instance's host function calls reach; must outlive the instance.
    /// @return The instance, which keeps the module alive; `OutOfMemory` if a memory's initial size
    ///         exceeds the runtime's memory cap, `InvalidComponent` if the runtime cannot instantiate the
    ///         module, `RuntimeUnavailable` on a resource failure.
    [[nodiscard]] virtual std::expected<std::unique_ptr<IWasmInstance>, ExtensionError> instantiate(
        IHostContext& context) = 0;
};

/// The handle on one running engine, created with its host functions and its limits.
///
/// The limits are per runtime: every instance it creates is held to them. Two instances needing
/// different limits need two runtimes.
class IWasmRuntime
{
  public:
    IWasmRuntime() = default;
    IWasmRuntime(IWasmRuntime const&) = delete;
    IWasmRuntime(IWasmRuntime&&) = delete;
    IWasmRuntime& operator=(IWasmRuntime const&) = delete;
    IWasmRuntime& operator=(IWasmRuntime&&) = delete;
    /// Releases the runtime; with the last one alive, the engine is torn down.
    virtual ~IWasmRuntime() = default;

    /// Loads a module. Runs none of its code.
    /// @param identity Which host the module runs in; a backend running every module in-process ignores it.
    /// @param bytes The module's bytes; the module keeps them.
    /// @return The module, which keeps the runtime alive; `InvalidComponent` if the bytes are not a
    ///         valid core module, `HostUnavailable` if the host it is to run in cannot be reached.
    [[nodiscard]] virtual std::expected<std::shared_ptr<IWasmModule>, ExtensionError> load(
        ModuleIdentity identity, std::vector<std::byte> bytes) = 0;
};

/// A thread's preparation to call into instances, held for as long as the guard lives.
class IThreadGuard
{
  public:
    IThreadGuard() = default;
    IThreadGuard(IThreadGuard const&) = delete;
    IThreadGuard(IThreadGuard&&) = delete;
    IThreadGuard& operator=(IThreadGuard const&) = delete;
    IThreadGuard& operator=(IThreadGuard&&) = delete;
    /// Ends the preparation; must run on the thread that entered the guard.
    virtual ~IThreadGuard() = default;

    /// @return The runtime generation the guard was entered for. @see IWasmBackend::runtimeGeneration
    [[nodiscard]] virtual uint64_t generation() const noexcept = 0;
};

/// One kind of WebAssembly runtime, as the composition root creates and injects it.
///
/// **One per kind.** A backend may be created more than once per process, and all backends of one kind
/// behave as one: a runtime's state may be process-wide, and two backend objects never disagree
/// about whether a thread is prepared or which generation is current.
///
/// **Threading.** Calls into one instance never overlap, but may come from any prepared thread; a module
/// may be loaded on one prepared thread and instantiated on another, or on several at once; different
/// instances of one runtime may run on different threads at once. A runtime with single-entry execution
/// contexts meets this internally.
///
/// **Synchronous execution.** An export call runs on the calling thread, and every host function it
/// calls runs synchronously on that same thread before the call returns.
///
/// **No signal handlers.** A backend installs no process signal handler, neither a trap handler for
/// out-of-bounds accesses nor a wake-up signal: signal state is process-wide, and belongs to the
/// process (and to a sanitizer, if any).
///
/// **Host functions.** A backend's registry of host functions may be process-wide, as WAMR's is: an
/// import is then resolved against the host functions of every runtime of the kind alive at load time,
/// not only the one loading the module, and a runtime cannot keep another from providing a name.
/// Runtimes alive at once must therefore provide each host function alike (same module, name, index
/// and parameter count), which they do when the extension host creates them all from one table. In
/// return, an import satisfied at load stays callable for as long as its module lives, whichever
/// runtime it was resolved against, and dropping one runtime never unlinks another's modules.
///
/// **WASI.** A backend provides at least every WASI preview 1 function the extension host allows,
/// with no arguments, no environment, no preopened directory, and standard streams whose writes reach
/// nobody. Providing more is harmless: the host refuses modules importing what it does not allow.
///
/// **Bring-ups and guards, for every backend.** The generation increases on each bring-up of the
/// engine, and enterThread() fails `RuntimeUnavailable` while no runtime is up. Neither is optional: a
/// backend with no per-thread state still counts its bring-ups and refuses a guard with no runtime up,
/// and while one is up returns a trivial guard that remembers the generation it was entered for.
class IWasmBackend
{
  public:
    IWasmBackend() = default;
    IWasmBackend(IWasmBackend const&) = delete;
    IWasmBackend(IWasmBackend&&) = delete;
    IWasmBackend& operator=(IWasmBackend const&) = delete;
    IWasmBackend& operator=(IWasmBackend&&) = delete;
    /// Must outlive every runtime created from it. The one exception is the remote backend
    /// (makeRemoteBackend()), which tolerates being dropped first: it lets its hosts go, and whatever still
    /// uses one of its runtimes fails `HostUnavailable`.
    virtual ~IWasmBackend() = default;

    /// Creates a runtime. The engine is brought up with the first runtime alive and torn down with
    /// the last, so a process creating none starts nothing.
    /// @param limits The limits every instance of the runtime is held to.
    /// @param hostFunctions The host functions modules may import; IHostContext::callHost() receives an
    ///                      index into this table. The runtime copies what it needs. Runtimes alive at
    ///                      once must agree on every host function they share (see the class notes).
    /// @return The runtime; `RuntimeUnavailable` if the engine could not be brought up, the backend
    ///         cannot provide one of @p hostFunctions, or @p limits allow a table more than
    ///         MaxTableElements.
    [[nodiscard]] virtual std::expected<std::shared_ptr<IWasmRuntime>, ExtensionError> createRuntime(
        RuntimeLimits limits, std::span<HostFunction const> hostFunctions) = 0;

    /// Prepares the calling thread to call into instances, for as long as the guard lives. Guards
    /// nest: an inner one on a prepared thread does nothing. A guard must be destroyed on the thread
    /// that entered it. A guard entered for an earlier generation no longer prepares its thread.
    /// @return The guard; `RuntimeUnavailable` when no runtime is up (always, in every backend), or the
    ///         thread cannot be prepared.
    [[nodiscard]] virtual std::expected<std::unique_ptr<IThreadGuard>, ExtensionError> enterThread() = 0;

    /// @return Whether the calling thread may call into instances of the current generation's runtimes.
    [[nodiscard]] virtual bool isCurrentThreadPrepared() const = 0;

    /// @return Which bring-up of the engine is current: it counts up each time the engine is brought up
    ///         anew (no runtime being alive); 0 before the first. Every backend increases it on each
    ///         bring-up, one needing no thread preparation included.
    [[nodiscard]] virtual uint64_t runtimeGeneration() const noexcept = 0;

    /// @return What the backend can do beyond the contract.
    [[nodiscard]] virtual BackendCapabilities capabilities() const noexcept = 0;

    /// @return What reads the CPU time a guest call spends, by the thread that makes it: the deadline's clock
    ///         (Engine::create()). In process, the thread's own clock (nativeThreadCpuClock()); a backend
    ///         that runs guests elsewhere adds what it was told they spent there, and while a call runs
    ///         there, what that process spends meanwhile, so that a deadline is the same CPU time in and out
    ///         of process, and a guest that never returns is stopped by it all the same.
    [[nodiscard]] virtual IThreadCpuClock const& threadCpuClock() const noexcept
    {
        return nativeThreadCpuClock();
    }
};

} // namespace vtextension::wasm
