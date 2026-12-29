// SPDX-License-Identifier: Apache-2.0
#include <vtextension/wasm/remote/RemoteBackend.hpp>

#include <core/Utils.hpp>
#include <core/log/LogStore.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <vtextension/ExtensionError.hpp>
#include <vtextension/ExtensionWorkerPool.hpp>
#include <vtextension/wasm/WasmBinary.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>
#include <vtextension/wasm/remote/CompileCache.hpp>
#include <vtextension/wasm/remote/CopyPathMemory.hpp>
#include <vtextension/wasm/remote/HelperIncarnation.hpp>
#include <vtextension/wasm/remote/HostConnector.hpp>
#include <vtextension/wasm/remote/HostRefusals.hpp>
#include <vtextension/wasm/remote/LaneWatch.hpp>
#include <vtextension/wasm/remote/RemoteKindState.hpp>
#include <vtextension/wasm/remote/SharedGuestMemory.hpp>
#include <vtextension/wasm/remote/proto/Pdu.hpp>
#include <vtextension/wasm/remote/transport/HandleGrant.hpp>
#include <vtextension/wasm/remote/transport/PduStream.hpp>

namespace vtextension::wasm::remote
{

using transport::PduStream;
using transport::StreamError;

// Every worker calls on a lane of its own: a host serving fewer would leave a worker without one.
static_assert(MaxLaneChannels == MaxExtensionWorkers, "one lane per extension worker");

namespace
{
    /// The largest instance memory the protocol carries (one MemoryData or MemoryWrite holds at most this
    /// much), and so the limit of the memory the parent's copy reaches, whatever its runtime's cap: no view
    /// reaches past it.
    constexpr auto MaxCopiedBytes = static_cast<std::size_t>(proto::PduLimits {}.maxMemoryBytes);

    /// What a host may refuse a module or an instance with; any other refusal breaks the protocol. What the
    /// others say (a trap, a deadline, a host gone) cannot be the outcome of loading or instantiating in a
    /// host that serves, and believing it would let a host blame the extension for its own failure.
    constexpr auto HostRefusals = std::array { ExtensionError::InvalidComponent,
                                               ExtensionError::OutOfMemory,
                                               ExtensionError::RuntimeUnavailable,
                                               ExtensionError::ModuleTooLarge };

    /// @return Whether a host may refuse a module or an instance with @p error.
    [[nodiscard]] constexpr bool isHostRefusal(ExtensionError error) noexcept
    {
        return std::ranges::contains(HostRefusals, error);
    }

    /// Whether an instance was interrupted (IWasmInstance::interrupt()).
    enum class InterruptState : uint8_t
    {
        Running,     ///< Not interrupted: its calls run.
        Interrupted, ///< Interrupted, for good: no call of it runs again.
    };

    /// A frame of the parent's on a lane, as the backstop sees it (LaneWatch): from a call's or a memory
    /// read's first byte sent until its last byte received.
    class LaneFrame
    {
      public:
        LaneFrame(LaneWatch& watch, uint32_t instanceId) noexcept: _watch { watch }
        {
            _watch.enter(instanceId);
        }
        LaneFrame(LaneFrame const&) = delete;
        LaneFrame(LaneFrame&&) = delete;
        LaneFrame& operator=(LaneFrame const&) = delete;
        LaneFrame& operator=(LaneFrame&&) = delete;
        ~LaneFrame() { _watch.leave(); }

      private:
        LaneWatch& _watch;
    };

    /// The innermost frame of a lane running a host call in the parent: time the backstop's grace does not
    /// count, since the parent is the slow one then.
    class HostCallFrame
    {
      public:
        explicit HostCallFrame(LaneWatch& watch) noexcept: _watch { watch } { _watch.beginHostCall(); }
        HostCallFrame(HostCallFrame const&) = delete;
        HostCallFrame(HostCallFrame&&) = delete;
        HostCallFrame& operator=(HostCallFrame const&) = delete;
        HostCallFrame& operator=(HostCallFrame&&) = delete;
        ~HostCallFrame() { _watch.endHostCall(); }

      private:
        LaneWatch& _watch;
    };

    /// Whether a module exports a memory: what its instances' memory() reaches.
    enum class MemoryExport : uint8_t
    {
        None,     ///< It exports none: memory() reaches nothing, whatever the instance's memory holds.
        Exported, ///< It exports one.
    };

    /// What the parent reads of a module's memory from its own bytes, never from a host's description of it.
    struct ModuleMemory
    {
        uint64_t initialBytes = 0;                  ///< The largest initial size of the memories it defines.
        MemoryExport exported = MemoryExport::None; ///< Whether it exports one.
    };

    /// A module as one incarnation describes it, under the id it was loaded with there.
    struct LoadedModule
    {
        uint32_t moduleId = 0;                  ///< Its id in the incarnation.
        std::vector<ImportDescription> imports; ///< What it imports, as described.
        std::vector<ExportDescription> exports; ///< What it exports, as described.
    };

    /// The parent's compile cache as one runtime's loads consult it: what keys its entries besides a module.
    struct CacheUse
    {
        std::shared_ptr<ICompileCache> cache;          ///< The cache; null for none.
        proto::CreateRuntime const* runtime = nullptr; ///< What the runtime was created with in each host.
        /// The host the module runs in (ModuleIdentity::key): code one extension's host compiled is never
        /// another's to load.
        std::string_view hostId;
    };

    /// Loads @p bytes in @p incarnation, and checks the description against what the module declares: a host
    /// describing more imports or exports than the module has is not believed.
    ///
    /// Through @p use, where the incarnation's engine keeps compiled code (a fingerprint): the Load carries
    /// what the cache kept for the module, and wants the code back; code a host compiled is kept under the
    /// parent's own key of what it sent -- the bytes, the fingerprint, the runtime -- never under anything
    /// the host says, and replaces what was kept, which the host did not take. Kept code too large to send
    /// is dropped, and the module sent without it. A host that dies over a Load that carried kept code, or
    /// at any time after it took that code back, has it dropped before its death is counted against the
    /// extension, so that one bad entry cannot fail the extension until it is reloaded (D116); a host that
    /// compiled the module drops nothing.
    /// @return The module's description; the host's own error if it refused the module (one of HostRefusals),
    ///         `InvalidComponent` if the module is too large to send, `HostUnavailable` if the host died or
    ///         broke the protocol, a refusal of any other kind included.
    [[nodiscard]] std::expected<LoadedModule, ExtensionError> loadInto(HelperIncarnation& incarnation,
                                                                       std::span<std::byte const> bytes,
                                                                       CacheUse const& use)
    {
        auto const fingerprint = incarnation.artifactFingerprint();
        auto const key = use.cache && !fingerprint.empty()
                             ? std::optional { artifactKey(bytes, fingerprint, *use.runtime, use.hostId) }
                             : std::nullopt;
        auto kept =
            key ? use.cache->find(*key).value_or(std::vector<std::byte> {}) : std::vector<std::byte> {};
        auto carried = !kept.empty();
        auto const hostFailed = [&] {
            if (carried)
                use.cache->drop(*key);
            return std::unexpected(ExtensionError::HostUnavailable);
        };

        auto const moduleId = incarnation.nextModuleId();
        auto const send = [&](std::vector<std::byte> artifact) {
            return incarnation.request(proto::Load { .runtimeId = HelperIncarnation::RuntimeId,
                                                     .moduleId = moduleId,
                                                     .bytes = { bytes.begin(), bytes.end() },
                                                     .artifact = std::move(artifact),
                                                     .wantArtifact = key ? proto::ArtifactRequest::Wanted
                                                                         : proto::ArtifactRequest::None },
                                       HostStep::Load);
        };
        auto reply = send(std::move(kept));
        // A Load the stream would not send reached no host, which then still serves: kept code that made it
        // too large is not the extension's fault, and goes.
        if (!reply && reply.error() == StreamError::OverCap && incarnation.isAlive() && carried)
        {
            use.cache->drop(*key);
            carried = false;
            reply = send({});
        }
        // A module too large to send is the extension's fault; anything else, an over-cap reply included, the
        // host's, which then is dead.
        if (!reply)
        {
            if (reply.error() == StreamError::OverCap && incarnation.isAlive())
                return std::unexpected(ExtensionError::InvalidComponent);
            return hostFailed();
        }
        auto* const loaded = std::get_if<proto::Loaded>(&*reply);
        if (!loaded || loaded->moduleId != moduleId || (loaded->error && !isHostRefusal(*loaded->error)))
        {
            incarnation.markDead();
            return hostFailed();
        }
        if (loaded->error)
            return std::unexpected(*loaded->error);
        auto const declared = binary::declaredCounts(bytes);
        if (!declared || loaded->imports.size() > declared->imports
            || loaded->exports.size() > declared->exports)
        {
            incarnation.markDead();
            return hostFailed();
        }
        if (key && loaded->source == proto::ModuleSource::Compiled)
        {
            // What was kept was not taken: stale, or of another build. It goes whether or not new code
            // replaces it.
            if (carried)
                use.cache->drop(*key);
            if (!loaded->artifact.empty())
                use.cache->store(*key, loaded->artifact);
        }
        else if (carried)
        {
            // The host runs the kept code: should it die, whenever and however, the code may be why.
            // Held weakly: the hook runs on the supervisor's thread, which must never be the one to destroy
            // the cache (that removes files).
            incarnation.whenDead([cache = std::weak_ptr { use.cache }, dropped = *key] {
                if (auto const held = cache.lock())
                    held->drop(dropped);
            });
        }
        return LoadedModule { .moduleId = moduleId,
                              .imports = std::move(loaded->imports),
                              .exports = std::move(loaded->exports) };
    }

    /// Whether a backend still starts hosts.
    enum class RosterState : uint8_t
    {
        Closed, ///< Its backend went: its hosts were let go, and no more start.
        Open,   ///< Hosts start, and are listed.
    };

    /// The incarnations one backend started, so that they go with it: a backend let go while a thread still
    /// uses one of its runtimes -- one blocked on a host that stopped reading, say -- lets its hosts go
    /// rather than wait for that thread. Thread-safe; nothing it does blocks.
    class IncarnationRoster
    {
      public:
        /// @return Whether hosts still start.
        [[nodiscard]] bool isOpen() const
        {
            auto const lock = std::scoped_lock { _mutex };
            return _state == RosterState::Open;
        }

        /// Lists @p incarnation, or lets it go at once if the backend went meanwhile.
        /// @return Whether it was listed.
        [[nodiscard]] bool enlist(std::shared_ptr<HelperIncarnation> const& incarnation)
        {
            {
                auto const lock = std::scoped_lock { _mutex };
                if (_state == RosterState::Open)
                {
                    std::erase_if(_listed, [](auto const& listed) { return listed.expired(); });
                    _listed.push_back(incarnation);
                    return true;
                }
            }
            incarnation->letGo();
            return false;
        }

        /// Lets every listed incarnation go, and starts none from now on.
        void close() noexcept
        {
            auto listed = std::vector<std::weak_ptr<HelperIncarnation>> {};
            {
                auto const lock = std::scoped_lock { _mutex };
                _state = RosterState::Closed;
                // The whole list, expired entries with the rest: none stays behind, and nothing is listed
                // again once closed (enlist()).
                listed = std::exchange(_listed, {});
            }
            for (auto const& entry: listed)
                if (auto const incarnation = entry.lock())
                    incarnation->letGo();
        }

      private:
        mutable std::mutex _mutex; ///< Guards what follows.
        RosterState _state = RosterState::Open;
        std::vector<std::weak_ptr<HelperIncarnation>> _listed;
    };

    /// The host a runtime runs the modules of one identity in: its current incarnation, started anew when the
    /// last one died.
    class HelperSlot
    {
      public:
        /// @param connector What starts each incarnation.
        /// @param runtime The runtime each incarnation is created with.
        /// @param policy What each incarnation's host is held to.
        /// @param roster Where each incarnation is listed, to go with the backend.
        /// @param refusals Where why a host was refused is logged: the backend's.
        HelperSlot(std::shared_ptr<IncarnationRoster> roster,
                   std::shared_ptr<IHostConnector> connector,
                   std::shared_ptr<HostRefusalLog> refusals,
                   proto::CreateRuntime runtime,
                   HelperPolicy policy) noexcept:
            _roster { std::move(roster) },
            _connector { std::move(connector) },
            _refusals { std::move(refusals) },
            _runtime { std::move(runtime) },
            _policy { policy }
        {
        }

        /// @return The incarnation serving; a new one if none is; `HostUnavailable` once the backend went.
        [[nodiscard]] std::expected<std::shared_ptr<HelperIncarnation>, ExtensionError> live()
        {
            auto const lock = std::scoped_lock { _mutex };
            if (_current && _current->isAlive())
                return _current;
            if (!_connector || !_roster->isOpen())
                return std::unexpected(ExtensionError::HostUnavailable);
            return HelperIncarnation::connect(*_connector, _runtime, _policy, *_refusals)
                .and_then([this](std::shared_ptr<HelperIncarnation> started)
                              -> std::expected<std::shared_ptr<HelperIncarnation>, ExtensionError> {
                    if (!_roster->enlist(started))
                        return std::unexpected(ExtensionError::HostUnavailable);
                    if (_current)
                        errorLog()("An extension host stopped; it was started anew ({} times so far).",
                                   ++_respawns);
                    _current = std::move(started);
                    return _current;
                });
        }

      private:
        std::shared_ptr<IncarnationRoster> _roster;
        std::shared_ptr<IHostConnector> _connector;
        std::shared_ptr<HostRefusalLog> _refusals;
        proto::CreateRuntime _runtime;
        HelperPolicy _policy;
        std::mutex _mutex; ///< Guards what follows.
        std::shared_ptr<HelperIncarnation> _current;
        std::size_t _respawns = 0; ///< How often a dead incarnation was replaced.
    };

    /// A runtime whose modules run in hosts: one per identity, and one per module of no identity.
    class RemoteRuntime final: public IWasmRuntime, public std::enable_shared_from_this<RemoteRuntime>
    {
      public:
        /// Counts the runtime alive in @p kind for as long as it lives.
        RemoteRuntime(std::shared_ptr<RemoteKindState> kind,
                      std::shared_ptr<IncarnationRoster> roster,
                      std::shared_ptr<IHostConnector> connector,
                      std::shared_ptr<HostRefusalLog> refusals,
                      std::shared_ptr<ICompileCache> cache,
                      HelperPolicy policy,
                      RuntimeLimits limits,
                      proto::CreateRuntime create) noexcept:
            _kind { std::move(kind) },
            _roster { std::move(roster) },
            _connector { std::move(connector) },
            _refusals { std::move(refusals) },
            _cache { std::move(cache) },
            _policy { policy },
            _limits { limits },
            _create { std::move(create) }
        {
            _kind->acquireRuntime();
        }

        RemoteRuntime(RemoteRuntime const&) = delete;
        RemoteRuntime(RemoteRuntime&&) = delete;
        RemoteRuntime& operator=(RemoteRuntime const&) = delete;
        RemoteRuntime& operator=(RemoteRuntime&&) = delete;
        ~RemoteRuntime() override { _kind->releaseRuntime(); }

        [[nodiscard]] std::expected<std::shared_ptr<IWasmModule>, ExtensionError> load(
            ModuleIdentity identity, std::vector<std::byte> bytes) override;

        /// @return The kind it is counted alive in.
        [[nodiscard]] RemoteKindState& kind() const noexcept { return *_kind; }

        /// @return What every instance is held to.
        [[nodiscard]] RuntimeLimits limits() const noexcept { return _limits; }

        /// Loads @p bytes in @p incarnation, a host of this runtime's for @p hostId, through the backend's
        /// compile cache.
        /// @return As loadInto().
        [[nodiscard]] std::expected<LoadedModule, ExtensionError> loadIn(HelperIncarnation& incarnation,
                                                                         std::span<std::byte const> bytes,
                                                                         std::string_view hostId) const
        {
            return loadInto(
                incarnation, bytes, CacheUse { .cache = _cache, .runtime = &_create, .hostId = hostId });
        }

        /// @return Its host functions, as CallHost indexes them.
        [[nodiscard]] std::span<proto::WireHostFunction const> functions() const noexcept
        {
            return _create.functions;
        }

      private:
        /// @return The slot of the host modules of @p key run in; a slot of its own for an empty key.
        [[nodiscard]] std::shared_ptr<HelperSlot> slotFor(std::string const& key)
        {
            if (key.empty())
                return std::make_shared<HelperSlot>(_roster, _connector, _refusals, _create, _policy);
            auto const lock = std::scoped_lock { _mutex };
            // The hosts of identities whose last module went are forgotten.
            std::erase_if(_slots, [](auto const& entry) { return entry.second.expired(); });
            auto& entry = _slots[key];
            auto slot = entry.lock();
            if (!slot)
            {
                slot = std::make_shared<HelperSlot>(_roster, _connector, _refusals, _create, _policy);
                entry = slot;
            }
            return slot;
        }

        std::shared_ptr<RemoteKindState> _kind;
        std::shared_ptr<IncarnationRoster> _roster;
        std::shared_ptr<IHostConnector> _connector;
        std::shared_ptr<HostRefusalLog> _refusals;
        std::shared_ptr<ICompileCache> _cache; ///< Where compiled code is kept; null for nowhere.
        HelperPolicy _policy;
        RuntimeLimits _limits;
        proto::CreateRuntime _create; ///< What creates the runtime in each of its hosts.
        std::mutex _mutex;            ///< Guards _slots.
        /// The host of each identity, while a module of it lives.
        std::map<std::string, std::weak_ptr<HelperSlot>, std::less<>> _slots;
    };

    class RemoteInstance;

    /// A module loaded in a host, which it keeps the bytes of: a host that died gets them again, from the
    /// next instantiate().
    class RemoteModule final: public IWasmModule, public std::enable_shared_from_this<RemoteModule>
    {
      public:
        RemoteModule(std::shared_ptr<RemoteRuntime> runtime,
                     std::shared_ptr<HelperSlot> slot,
                     std::string hostId,
                     std::vector<std::byte> bytes,
                     ModuleMemory memory,
                     std::shared_ptr<HelperIncarnation> loadedIn,
                     LoadedModule loaded) noexcept:
            _runtime { std::move(runtime) },
            _slot { std::move(slot) },
            _hostId { std::move(hostId) },
            _bytes { std::move(bytes) },
            _memory { memory },
            _imports { std::move(loaded.imports) },
            _exports { std::move(loaded.exports) },
            _loadedIn { std::move(loadedIn) },
            _moduleId { loaded.moduleId }
        {
        }

        RemoteModule(RemoteModule const&) = delete;
        RemoteModule(RemoteModule&&) = delete;
        RemoteModule& operator=(RemoteModule const&) = delete;
        RemoteModule& operator=(RemoteModule&&) = delete;

        ~RemoteModule() override
        {
            _loadedIn->release(proto::Release { .target = proto::ReleaseTarget::Module, .id = _moduleId });
        }

        [[nodiscard]] std::span<ImportDescription const> imports() const noexcept override
        {
            return _imports;
        }
        [[nodiscard]] std::span<ExportDescription const> exports() const noexcept override
        {
            return _exports;
        }

        /// Instantiates the module in its host, loading it again first if the host it was loaded in died.
        ///
        /// A respawned host that describes the module's bytes otherwise than its predecessor did fails
        /// `InvalidComponent`, not `HostUnavailable`, although the host is the one at fault and is
        /// terminated: `HostUnavailable` says the host could not be reached, which a caller may meet by
        /// trying again in a new one, whereas this module's imports and exports were checked against its
        /// world as first described, and what a host would run now is not that module. Refusing the module is
        /// what keeps it from running unchecked; the next instantiation respawns a host and checks again.
        /// Where the host shares memory, the parent makes the instance's memory object, of the runtime's cap
        /// and opened to the module's initial size as the parent reads it, and grants it with the request.
        /// @return The instance; `InvalidComponent` if a respawned host describes the module differently,
        ///         `OutOfMemory` if the module's initial memory is past the runtime's cap or the memory
        ///         objects of the host's live instances would take more than it allows, nothing sent then,
        ///         `HostUnavailable` if the host died or broke the protocol, else the host's own error.
        [[nodiscard]] std::expected<std::unique_ptr<IWasmInstance>, ExtensionError> instantiate(
            IHostContext& context) override;

        /// @return The runtime it was loaded on.
        [[nodiscard]] RemoteRuntime const& runtime() const noexcept { return *_runtime; }

        /// @return Whether it exports a memory.
        [[nodiscard]] MemoryExport memoryExport() const noexcept { return _memory.exported; }

      private:
        std::shared_ptr<RemoteRuntime> _runtime; // First, so that it goes last.
        std::shared_ptr<HelperSlot> _slot;
        std::string _hostId; ///< The host it runs in (ModuleIdentity::key), which its kept code is keyed by.
        std::vector<std::byte> _bytes;
        ModuleMemory _memory;
        std::vector<ImportDescription> _imports;
        std::vector<ExportDescription> _exports;
        std::mutex _mutex; ///< Guards what follows.
        std::shared_ptr<HelperIncarnation> _loadedIn;
        uint32_t _moduleId;
    };

    /// The memory a shared-memory instance holds: its object, and its share of the host's cap on them.
    struct SharedInstanceMemory
    {
        SharedGuestMemory memory; ///< The object, mapped.
        ObjectBytesLease lease;   ///< Its bytes of HostConnection::objectBytesCap.
    };

    /// An instance in a host. Its calls and host calls travel on the calling thread's lane, and so do its
    /// memory accesses where its host copies memory; where the host shares it, the parent maps the memory.
    class RemoteInstance final: public IWasmInstance
    {
      public:
        /// @param shared The instance's memory where its host shares memory; nothing where the host copies
        /// it.
        RemoteInstance(std::shared_ptr<RemoteModule> module,
                       std::shared_ptr<HelperIncarnation> incarnation,
                       uint32_t instanceId,
                       uint32_t interruptSlot,
                       std::vector<uint32_t> callableExports,
                       IHostContext& context,
                       std::optional<SharedInstanceMemory> shared):
            _module { std::move(module) },
            _incarnation { std::move(incarnation) },
            _instanceId { instanceId },
            _interruptSlot { interruptSlot },
            _callableExports { std::move(callableExports) },
            _context { context },
            _preparedFunctions { preparedImportsOf(*_module) },
            _memory { memoryOf(std::move(shared)) }
        {
        }

        RemoteInstance(RemoteInstance const&) = delete;
        RemoteInstance(RemoteInstance&&) = delete;
        RemoteInstance& operator=(RemoteInstance const&) = delete;
        RemoteInstance& operator=(RemoteInstance&&) = delete;

        ~RemoteInstance() override
        {
            // Lowered before it is released, and given back only once the release is queued: the next
            // instance its slot is handed to is instantiated by a request, which sends every queued release
            // before it, so after the host let this one go. Nothing here waits for the host.
            _incarnation->clearInterrupt(_interruptSlot);
            _incarnation->release(
                proto::Release { .target = proto::ReleaseTarget::Instance, .id = _instanceId });
            _incarnation->interruptSlots().release(_interruptSlot);
        }

        [[nodiscard]] std::optional<ExportFunction> function(std::string_view name) const override
        {
            auto const exports = _module->exports();
            for (auto const ordinal: _callableExports)
            {
                auto const& description = exports[ordinal];
                if (description.name == name && description.signature.isAllI32())
                    return ExportFunction { .index = ordinal };
            }
            return std::nullopt;
        }

        [[nodiscard]] std::expected<void, CallFailure> call(ExportFunction function,
                                                            std::span<uint32_t> argv) override;

        /// One Call for the three steps: the host copies the bytes out and runs the post-return itself. Past
        /// what the lane carries, the three steps of the default.
        [[nodiscard]] std::expected<ReturnedBytes, CallFailure> callReturningBytes(
            ExportFunction function,
            std::span<uint32_t> argv,
            std::optional<ExportFunction> postReturn,
            std::size_t maxBytes) override;

        [[nodiscard]] std::expected<std::span<std::byte>, MemoryFailure> memory(uint32_t address,
                                                                                uint32_t size) override
        {
            if (size == 0)
                return std::span<std::byte> {};
            if (!_incarnation->isAlive())
                return std::unexpected(MemoryFailure::HostCrashed);
            if (auto* const shared = std::get_if<SharedInstanceMemory>(&_memory))
            {
                // Bounded by what the parent acknowledged; a memory the module does not export is not
                // reached.
                if (_module->memoryExport() == MemoryExport::None)
                    return std::unexpected(MemoryFailure::OutOfBounds);
                return shared->memory.view(address, size);
            }
            return std::get<CopyPathMemory>(_memory).view(address, size);
        }

        /// Wait-free: stores the sticky flag, then arms the backstop and raises the slot
        /// (HelperIncarnation::interrupt()). A call that enters its frame after the flag is stored sees it
        /// (call()), and one that entered it before is armed.
        void interrupt() noexcept override
        {
            _interrupt.store(InterruptState::Interrupted);
            _incarnation->interrupt(_instanceId, _interruptSlot);
        }

      private:
        /// The instance's memory, as its host reaches it.
        using InstanceMemory = std::variant<CopyPathMemory, SharedInstanceMemory>;

        /// @return The memory of an instance whose shared memory is @p shared; a copy of the host's where it
        ///         has none.
        [[nodiscard]] InstanceMemory memoryOf(std::optional<SharedInstanceMemory> shared)
        {
            if (shared)
                return InstanceMemory { std::in_place_type<SharedInstanceMemory>, *std::move(shared) };
            return InstanceMemory { std::in_place_type<CopyPathMemory>,
                                    _instanceId,
                                    std::min(_module->runtime().limits().memoryBytes, MaxCopiedBytes),
                                    [this](uint32_t address, uint32_t size) {
                                        return fetch(address, size);
                                    } };
        }

        /// @return The index of the calling thread's lane of the host; nothing if the thread has none.
        [[nodiscard]] std::optional<std::size_t> laneOfCurrentThread()
        {
            auto const lane = _module->runtime().kind().laneOfCurrentThread();
            return lane ? std::optional { *lane } : std::nullopt;
        }

        /// Kills the host: anything out of place on a channel means it can no longer be trusted.
        /// @return The failure every call into one of its instances fails with from now on.
        [[nodiscard]] std::unexpected<CallFailure> crashed() noexcept
        {
            _incarnation->markDead();
            return std::unexpected(CallFailure::HostCrashed);
        }

        /// Reads a range of the instance's memory on the calling thread's lane.
        /// @return The range's bytes; `OutOfBounds` if the host refused the range or the thread has no lane,
        ///         `HostCrashed` if the host died or broke the protocol, which kills it.
        [[nodiscard]] std::expected<std::vector<std::byte>, MemoryFailure> fetch(uint32_t address,
                                                                                 uint32_t size);

        /// Sends what was written to the instance's memory on @p lane, then drops every copy: the instance
        /// is about to run.
        [[nodiscard]] std::expected<void, CallFailure> flushTo(PduStream& lane);

        /// Answers the host's @p request to grow the instance's memory, on @p lane: a violation, which kills
        /// the host, unless the instance shares its memory and the request names it, and passes the memory's
        /// checks (SharedGuestMemory::grow()); refused once the instance was interrupted.
        [[nodiscard]] std::expected<void, CallFailure> answerGrow(PduStream& lane,
                                                                  proto::Grow const& request);

        /// Whether a Call carries the results the context prepares.
        enum class PreparedOffer : uint8_t
        {
            Withheld, ///< It does not: a post-return's call, which no host function of the guest's reads.
            Offered,  ///< It does.
        };

        /// What a Call asks of the export's result beside its values (proto::Call's `copy` and after).
        struct ResultRequest
        {
            proto::ResultCopy copy = proto::ResultCopy::None;
            uint64_t maxBytes = 0;
            std::optional<ExportFunction> postReturn {};
            PreparedOffer prepared = PreparedOffer::Offered;
        };

        /// @return The indexes of the runtime's HostDelivery::Prepared functions that @p module imports: the
        ///         only ones a call into its instances can make, and so the only ones worth preparing.
        [[nodiscard]] static std::vector<uint32_t> preparedImportsOf(RemoteModule const& module);

        /// @return Whether @p result is what the host may answer the Call @p request asked of
        ///         @p signature's export with: bytes only where asked for and never beside a failure, as many
        ///         results as the export has, and each deferred host call naming a HostDelivery::Deferred
        ///         function with its arity. Checked whole, before anything of it is acted on.
        [[nodiscard]] bool isValidAnswer(proto::CallResult const& result,
                                         ResultRequest const& request,
                                         FunctionSignature const& signature) const;

        /// Calls @p function on the calling thread's lane with what @p request asks of its result, carrying
        /// the results the context prepared, serving the host's host calls and growth meanwhile, and running
        /// the host calls the host deferred once it answered.
        /// @return The CallResult, its values copied into @p argv; why the call failed.
        [[nodiscard]] std::expected<proto::CallResult, CallFailure> exchange(ExportFunction function,
                                                                             std::span<uint32_t> argv,
                                                                             ResultRequest const& request);

        /// @return The results the context prepares for the runtime's HostDelivery::Prepared functions, as
        /// far
        ///         as a Call carries them: one past a cap is left out, and its function asked for.
        [[nodiscard]] std::vector<proto::PreparedHostResult> preparedResults();

        /// Runs the host calls a CallResult hands back as deferred, in order, which isValidAnswer() checked;
        /// none once the instance was interrupted, as no host call of it is served then.
        /// @return Nothing once run; `HostFailure` if one failed, after the rest ran.
        [[nodiscard]] std::expected<void, CallFailure> runDeferred(std::span<proto::CallHost const> deferred);

        /// Charges the calling thread with what the host reported the call spent
        /// (RemoteKindState::creditCpu()): the call's deadline is CPU time, as in process, wherever the guest
        /// ran.
        void creditCpu(uint64_t nanoseconds) const
        {
            constexpr auto Most = static_cast<uint64_t>(std::chrono::nanoseconds::max().count());
            _module->runtime().kind().creditCpu(
                std::chrono::nanoseconds { static_cast<std::int64_t>(std::min(nanoseconds, Most)) });
        }

        /// Runs the host call @p request asks for, and answers it on @p lane, whose watch is @p watch.
        [[nodiscard]] std::expected<void, CallFailure> serveHostCall(PduStream& lane,
                                                                     LaneWatch& watch,
                                                                     proto::CallHost const& request);

        std::shared_ptr<RemoteModule> _module;
        std::shared_ptr<HelperIncarnation> _incarnation;
        uint32_t _instanceId;
        uint32_t _interruptSlot; ///< The slot of the host's interrupt page it is interrupted by.
        std::vector<uint32_t> _callableExports; ///< The export ordinals the host offers to call.
        IHostContext& _context;
        std::vector<uint32_t> _preparedFunctions; ///< preparedImportsOf() the module.
        std::atomic<InterruptState> _interrupt { InterruptState::Running };
        // After the incarnation, so that its share of the host's cap goes back before it does.
        InstanceMemory _memory;
    };

    /// @return The failure a call reports for what the host said it failed with: refused growth is not told
    ///         apart (MemoryGrowthReporting::Unreported), nor is a host's claim that it crashed believed.
    [[nodiscard]] CallFailure reportedFailure(CallFailure failure) noexcept
    {
        switch (failure)
        {
            case CallFailure::Trap:
            case CallFailure::Interrupted:
            case CallFailure::HostFailure: return failure;
            case CallFailure::MemoryGrowthRefused:
            case CallFailure::HostCrashed: return CallFailure::Trap;
        }
        return CallFailure::Trap;
    }

    std::expected<std::shared_ptr<IWasmModule>, ExtensionError> RemoteRuntime::load(
        ModuleIdentity identity, std::vector<std::byte> bytes)
    {
        // The parent's own reading of the module's memory, before any host is asked: a module the parent
        // cannot read is refused without being loaded anywhere, so no host holds a module nobody releases.
        auto const initialPages = binary::largestInitialMemoryPages(bytes);
        if (!initialPages)
            return std::unexpected(ExtensionError::InvalidComponent);
        auto slot = slotFor(identity.key);
        auto incarnation = slot->live();
        if (!incarnation)
            return std::unexpected(incarnation.error());
        auto loaded = loadIn(**incarnation, bytes, identity.key);
        if (!loaded)
            return std::unexpected(loaded.error());
        auto const memory = ModuleMemory {
            .initialBytes = uint64_t { *initialPages } * proto::WasmPageBytes,
            .exported = std::ranges::contains(loaded->exports, ExternKind::Memory, &ExportDescription::kind)
                            ? MemoryExport::Exported
                            : MemoryExport::None,
        };
        return std::make_shared<RemoteModule>(shared_from_this(),
                                              std::move(slot),
                                              identity.key,
                                              std::move(bytes),
                                              memory,
                                              std::move(*incarnation),
                                              std::move(*loaded));
    }

    std::expected<std::unique_ptr<IWasmInstance>, ExtensionError> RemoteModule::instantiate(
        IHostContext& context)
    {
        // A memory past the cap is refused here, before anything is made or sent, and before a dead host is
        // replaced: by the parent's own reading of the module, whatever a host would make of it.
        auto const capBytes = uint64_t { _runtime->limits().memoryBytes };
        if (_memory.initialBytes > capBytes)
            return std::unexpected(ExtensionError::OutOfMemory);

        auto const lock = std::scoped_lock { _mutex };
        auto incarnation = _slot->live();
        if (!incarnation)
            return std::unexpected(incarnation.error());
        auto& host = **incarnation;
        if (*incarnation != _loadedIn)
        {
            // The host it was loaded in died: loaded again in the new one, it must be the module it was. An
            // honest host describes the same bytes alike every time, so one that does not is not trusted, and
            // the module is adopted there only once it matched.
            auto reloaded = _runtime->loadIn(host, _bytes, _hostId);
            if (!reloaded)
                return std::unexpected(reloaded.error());
            if (reloaded->imports != _imports || reloaded->exports != _exports)
            {
                host.markDead();
                return std::unexpected(ExtensionError::InvalidComponent);
            }
            _loadedIn->release(proto::Release { .target = proto::ReleaseTarget::Module, .id = _moduleId });
            _loadedIn = *incarnation;
            _moduleId = reloaded->moduleId;
        }

        // Every live instance holds a slot of the host's interrupt page; with none left, the host takes no
        // more instances, which is no fault of the host's.
        auto const interruptSlot = host.interruptSlots().acquire();
        if (!interruptSlot)
            return std::unexpected(ExtensionError::RuntimeUnavailable);
        auto const refused = [&](ExtensionError error) {
            host.interruptSlots().release(*interruptSlot);
            return std::unexpected(error);
        };

        auto const instanceId = host.nextInstanceId();
        // Where the host shares memory, the instance's object is made, and granted with the request; one that
        // copies it is granted nothing.
        auto shared = std::optional<SharedInstanceMemory> {};
        auto grant = transport::HandleGrant {};
        auto wire = proto::MemoryGrant {};
        if (host.memoryMode() == proto::MemoryMode::Shared)
        {
            auto lease = host.leaseObjectBytes(proto::memoryObjectBytes(capBytes));
            if (!lease)
                return refused(ExtensionError::OutOfMemory);
            auto made = SharedGuestMemory::create(capBytes, _memory.initialBytes);
            if (!made)
                return refused(made.error());
            // Production hosts are children: a grant is a duplicate in the child, and dies with it. A host in
            // this process (the in-process host, Windows) is granted a duplicate in this process, which leaks
            // when the request fails before that host claims it -- one handle per such failure; a request
            // that fails so means the host is gone.
            auto granted = transport::grantHandle(host.handleTarget(), made->object());
            if (!granted)
                return refused(ExtensionError::RuntimeUnavailable);
            grant = *granted;
            wire = made->grant(granted->wireValue);
            shared.emplace(SharedInstanceMemory { .memory = *std::move(made), .lease = *std::move(lease) });
        }
        // A start function growing the memory asks on the control channel, before the reply.
        auto const answer = GrowAnswer { [&](proto::Grow const& grow) {
            if (!shared || grow.instanceId != instanceId)
                return GrowVerdict::Violation;
            return shared->memory.grow(grow.bytes);
        } };
        auto reply = host.request(proto::Instantiate { .moduleId = _moduleId,
                                                       .instanceId = instanceId,
                                                       .interruptSlot = *interruptSlot,
                                                       .memory = wire },
                                  HostStep::Instantiate,
                                  grant,
                                  answer);
        // Sent, or never to be: the object is the host's to keep alive now, and the parent's mapping.
        if (shared)
            shared->memory.closeObject();
        if (!reply)
            return refused(ExtensionError::HostUnavailable);
        auto* const instantiated = std::get_if<proto::Instantiated>(&*reply);
        auto const callable = [&](uint32_t ordinal) {
            return ordinal < _exports.size() && _exports[ordinal].kind == ExternKind::Function
                   && _exports[ordinal].signature.parameters.size() <= proto::MaxCallValues
                   && _exports[ordinal].signature.results.size() <= proto::MaxCallValues;
        };
        if (!instantiated || instantiated->instanceId != instanceId
            || (instantiated->error && !isHostRefusal(*instantiated->error))
            || !std::ranges::all_of(instantiated->callableExports, callable))
        {
            host.markDead();
            return refused(ExtensionError::HostUnavailable);
        }
        if (instantiated->error)
            return refused(*instantiated->error);
        return std::make_unique<RemoteInstance>(shared_from_this(),
                                                std::move(*incarnation),
                                                instanceId,
                                                *interruptSlot,
                                                std::move(instantiated->callableExports),
                                                context,
                                                std::move(shared));
    }

    std::expected<void, CallFailure> RemoteInstance::call(ExportFunction function, std::span<uint32_t> argv)
    {
        return exchange(function, argv, ResultRequest {}).transform([](proto::CallResult const&) {});
    }

    std::expected<ReturnedBytes, CallFailure> RemoteInstance::callReturningBytes(
        ExportFunction function,
        std::span<uint32_t> argv,
        std::optional<ExportFunction> postReturn,
        std::size_t maxBytes)
    {
        // What the lane cannot carry, or a call that will not get as far as the host, takes the three steps.
        auto const laneIndex = laneOfCurrentThread();
        auto const exports = _module->exports();
        if (!laneIndex || function.index >= exports.size()
            || exports[function.index].signature.results.empty()
            || maxBytes > _incarnation->lane(*laneIndex).limits().maxMemoryBytes)
        {
            // The three steps of the default, but for the post-return's call, which carries nothing prepared:
            // no host function of the guest's reads it.
            auto const called = call(function, argv);
            if (!called)
                return std::unexpected(called.error());
            auto copied = copyReturnedBytes(argv[0], maxBytes);
            if (!copied || !*copied || !postReturn)
                return copied;
            auto postArgv = std::array { argv[0] };
            auto const released =
                exchange(*postReturn, postArgv, ResultRequest { .prepared = PreparedOffer::Withheld });
            if (!released)
                return std::unexpected(released.error());
            return copied;
        }
        auto result =
            exchange(function,
                     argv,
                     ResultRequest {
                         .copy = proto::ResultCopy::Bytes, .maxBytes = maxBytes, .postReturn = postReturn });
        if (!result)
            return std::unexpected(result.error());
        switch (result->copied)
        {
            case proto::CopyStatus::Copied: {
                auto text = std::string(result->bytes.size(), '\0');
                std::ranges::transform(
                    result->bytes, text.begin(), [](std::byte value) { return static_cast<char>(value); });
                return ReturnedBytes { std::move(text) };
            }
            case proto::CopyStatus::OutOfBounds:
                return ReturnedBytes { std::unexpected(ReturnedBytesFailure::OutOfBounds) };
            case proto::CopyStatus::TooLarge:
                return ReturnedBytes { std::unexpected(ReturnedBytesFailure::TooLarge) };
            case proto::CopyStatus::None: break;
        }
        // isValidAnswer() refused a returned call without them.
        return crashed();
    }

    std::vector<proto::PreparedHostResult> RemoteInstance::preparedResults()
    {
        auto prepared = std::vector<proto::PreparedHostResult> {};
        auto bytes = uint64_t { 0 };
        for (auto const index: _preparedFunctions)
        {
            if (prepared.size() == proto::MaxPreparedResults)
                break;
            auto result = _context.prepareResult(index);
            if (!result)
                continue;
            auto resultBytes = uint64_t { 0 };
            for (auto const& block: result->blocks)
                resultBytes += block.bytes.size();
            if (result->blocks.empty() || result->blocks.size() > proto::MaxPreparedBlocks
                || result->addresses.size() > proto::MaxPreparedBlocks
                || bytes + resultBytes > proto::MaxPreparedBytes)
                continue;
            bytes += resultBytes;
            prepared.push_back(proto::PreparedHostResult { .functionIndex = index,
                                                           .allocatorOrdinal = result->allocator.index,
                                                           .blocks = std::move(result->blocks),
                                                           .addresses = std::move(result->addresses) });
        }
        return prepared;
    }

    std::vector<uint32_t> RemoteInstance::preparedImportsOf(RemoteModule const& module)
    {
        auto const imports = module.imports();
        auto indexes = std::vector<uint32_t> {};
        for (auto const [index, function]: core::views::enumerate(module.runtime().functions()))
        {
            auto const isImport = [&](ImportDescription const& import) {
                return import.kind == ExternKind::Function && import.linkage == Linkage::Satisfied
                       && import.module == function.module && import.name == function.name;
            };
            if (function.delivery == HostDelivery::Prepared && std::ranges::any_of(imports, isImport))
                indexes.push_back(static_cast<uint32_t>(index));
        }
        return indexes;
    }

    bool RemoteInstance::isValidAnswer(proto::CallResult const& result,
                                       ResultRequest const& request,
                                       FunctionSignature const& signature) const
    {
        auto const functions = _module->runtime().functions();
        auto const isDeferrable = [&](proto::CallHost const& hostCall) {
            return hostCall.functionIndex < functions.size()
                   && functions[hostCall.functionIndex].delivery == HostDelivery::Deferred
                   && hostCall.arguments.size() == functions[hostCall.functionIndex].parameterCount;
        };
        // Bytes only where they were asked for, never from a call that failed, and never past the limit.
        auto const copiedFits = result.copied == proto::CopyStatus::None
                                || (request.copy == proto::ResultCopy::Bytes && !result.failure);
        auto const bytesFit = result.copied == proto::CopyStatus::Copied
                                  ? result.bytes.size() <= request.maxBytes
                                  : result.bytes.empty();
        // A call that returned owes its results, and the bytes asked for.
        auto const answered =
            result.failure
            || (result.argv.size() == signature.results.size()
                && (request.copy != proto::ResultCopy::Bytes || result.copied != proto::CopyStatus::None));
        return copiedFits && bytesFit && answered && std::ranges::all_of(result.deferred, isDeferrable);
    }

    std::expected<void, CallFailure> RemoteInstance::runDeferred(std::span<proto::CallHost const> deferred)
    {
        auto outcome = std::expected<void, CallFailure> {};
        for (auto const& hostCall: deferred)
        {
            if (_interrupt.load() == InterruptState::Interrupted)
                continue;
            if (!_context.callHost(hostCall.functionIndex, hostCall.arguments) && outcome)
                outcome = std::unexpected(CallFailure::HostFailure);
        }
        return outcome;
    }

    std::expected<proto::CallResult, CallFailure> RemoteInstance::exchange(ExportFunction function,
                                                                           std::span<uint32_t> argv,
                                                                           ResultRequest const& request)
    {
        if (_interrupt.load() == InterruptState::Interrupted)
            return std::unexpected(CallFailure::Interrupted);
        if (!_incarnation->isAlive())
            return std::unexpected(CallFailure::HostCrashed);
        if (std::ranges::find(_callableExports, function.index) == _callableExports.end())
            return std::unexpected(CallFailure::Trap);
        auto const& signature = _module->exports()[function.index].signature;
        if (argv.size() < std::max(signature.parameters.size(), signature.results.size()))
            return std::unexpected(CallFailure::Trap);
        if (request.postReturn
            && std::ranges::find(_callableExports, request.postReturn->index) == _callableExports.end())
            return std::unexpected(CallFailure::Trap);
        // A thread past the lanes the host serves cannot call (RemoteKindState logged it), nor can one that
        // was never prepared.
        auto const laneIndex = laneOfCurrentThread();
        if (!laneIndex)
            return std::unexpected(CallFailure::Trap);
        auto* const lane = &_incarnation->lane(*laneIndex);
        auto& watch = _incarnation->laneWatch(*laneIndex);

        // Prepared before the frame: what the context does here is the parent's own time, as a host call's
        // is.
        auto prepared = request.prepared == PreparedOffer::Offered
                            ? preparedResults()
                            : std::vector<proto::PreparedHostResult> {};

        // The frame is the backstop's to see before the flag is read again: an interrupt() racing this either
        // stored the flag before, and the call does not start, or finds the frame, and arms it.
        auto const frame = LaneFrame { watch, _instanceId };
        if (_interrupt.load() == InterruptState::Interrupted)
            return std::unexpected(CallFailure::Interrupted);
        if (auto const flushed = flushTo(*lane); !flushed)
            return std::unexpected(flushed.error());
        auto const arguments = argv.first(signature.parameters.size());
        if (!lane->send(proto::Call { .instanceId = _instanceId,
                                      .exportOrdinal = function.index,
                                      .argv = { arguments.begin(), arguments.end() },
                                      .copy = request.copy,
                                      .maxBytes = request.maxBytes,
                                      .postReturn = request.postReturn ? proto::PostReturn::Called
                                                                       : proto::PostReturn::None,
                                      .postReturnOrdinal = request.postReturn ? request.postReturn->index : 0,
                                      .prepared = std::move(prepared) }))
            return crashed();
        while (true)
        {
            // While the host runs the guest, a deadline's watchdog charges this thread with what the host
            // spends, so that a guest spinning without a host call spends its CPU budget rather than the
            // real-time bound; the host's report of what the call spent replaces that as its reply arrives.
            // One wait spans the Grow answers in between: a Grow carries no CPU report, so ending the wait
            // there would restart its baseline, and a guest that grows its memory now and then would spin
            // uncharged until the real-time bound.
            auto refused = std::optional<CallFailure> {};
            auto reply = [&] {
                auto const waiting = _module->runtime().kind().awaitHost(*laneIndex, _incarnation->host());
                while (true)
                {
                    auto received = lane->receive();
                    auto const* const grow = received ? std::get_if<proto::Grow>(&*received) : nullptr;
                    if (grow == nullptr)
                        return received;
                    if (auto const answered = answerGrow(*lane, *grow); !answered)
                    {
                        refused = answered.error();
                        return received;
                    }
                }
            }();
            if (refused)
                return std::unexpected(*refused);
            if (!reply)
                return crashed();
            if (auto const* const hostCall = std::get_if<proto::CallHost>(&*reply))
            {
                creditCpu(hostCall->guestCpuNanoseconds);
                if (auto const served = serveHostCall(*lane, watch, *hostCall); !served)
                    return std::unexpected(served.error());
                continue;
            }
            auto* const result = std::get_if<proto::CallResult>(&*reply);
            if (!result)
                return crashed();
            if (!isValidAnswer(*result, request, signature))
                return crashed();
            creditCpu(result->guestCpuNanoseconds);
            // What the guest asked for while it ran is done before anything else of the call: it was, in
            // the guest's eyes, done already.
            auto const deferred = [&] {
                // The parent's own time, as a host call it serves mid-call: not the host's for the backstop.
                auto const parked = HostCallFrame { watch };
                return runDeferred(result->deferred);
            }();
            // A call that failed once its instance was interrupted failed for the interrupt, whatever the
            // host makes of a host call refused for it.
            if (result->failure)
                return std::unexpected(_interrupt.load() == InterruptState::Interrupted
                                           ? CallFailure::Interrupted
                                           : reportedFailure(*result->failure));
            if (!deferred)
                return std::unexpected(deferred.error());
            std::ranges::copy(result->argv, argv.begin());
            return std::move(*result);
        }
    }

    std::expected<void, CallFailure> RemoteInstance::serveHostCall(PduStream& lane,
                                                                   LaneWatch& watch,
                                                                   proto::CallHost const& request)
    {
        auto const functions = _module->runtime().functions();
        if (request.functionIndex >= functions.size()
            || request.arguments.size() != functions[request.functionIndex].parameterCount)
            return crashed();
        // An interrupted instance's host calls are refused, not served: a host that runs on past an interrupt
        // cannot keep its grace paused on the parent's time.
        if (_interrupt.load() == InterruptState::Interrupted)
        {
            if (!lane.send(proto::HostResult { .error = ExtensionError::DeadlineExceeded }))
                return crashed();
            return {};
        }
        // The parent's own time: only the host function. Answering it is the host's again, as a host that
        // stops reading must not hold the lane past the grace.
        auto const result = [&] {
            auto const parked = HostCallFrame { watch };
            return _context.callHost(request.functionIndex, request.arguments);
        }();
        // What the host function wrote reaches the guest before it runs on.
        if (auto const flushed = flushTo(lane); !flushed)
            return flushed;
        auto const error = result ? std::nullopt : std::optional { result.error() };
        if (!lane.send(proto::HostResult { .error = error }))
            return crashed();
        return {};
    }

    std::expected<void, CallFailure> RemoteInstance::answerGrow(PduStream& lane, proto::Grow const& request)
    {
        // Only the instance whose call this lane runs, innermost, may grow; and only memory the parent maps.
        auto* const shared = std::get_if<SharedInstanceMemory>(&_memory);
        if (!shared || request.instanceId != _instanceId)
            return crashed();
        // An interrupted instance grows no further: it is not to run on, and its growth is not to be paid
        // for.
        auto const verdict = _interrupt.load() == InterruptState::Interrupted
                                 ? shared->memory.refuseGrowth(request.bytes)
                                 : shared->memory.grow(request.bytes);
        if (verdict == GrowVerdict::Violation)
            return crashed();
        if (!lane.send(proto::Grown { .status = growStatusOf(verdict) }))
            return crashed();
        return {};
    }

    std::expected<void, CallFailure> RemoteInstance::flushTo(PduStream& lane)
    {
        // A shared memory is written in place: nothing to send.
        auto* const copied = std::get_if<CopyPathMemory>(&_memory);
        if (!copied)
            return {};
        auto const writes = copied->flush();
        copied->clear();
        for (auto const& write: writes)
            if (!lane.send(write))
                return crashed();
        return {};
    }

    std::expected<std::vector<std::byte>, MemoryFailure> RemoteInstance::fetch(uint32_t address,
                                                                               uint32_t size)
    {
        // A thread that cannot call cannot read either: as a call from it traps, its read is refused.
        auto const laneIndex = laneOfCurrentThread();
        if (!laneIndex)
            return std::unexpected(MemoryFailure::OutOfBounds);
        auto* const lane = &_incarnation->lane(*laneIndex);
        // A read is a frame of its own: a host that stalls in its answer is the backstop's, once interrupted.
        // An instance interrupted before the read began -- a deadline that ran out while a call's results
        // were lifted -- has its read armed here, as interrupt() found no frame of it then.
        auto const frame = LaneFrame { _incarnation->laneWatch(*laneIndex), _instanceId };
        if (_interrupt.load() == InterruptState::Interrupted)
            _incarnation->interrupt(_instanceId, _interruptSlot);
        if (!lane->send(proto::MemoryRead { .instanceId = _instanceId, .address = address, .size = size }))
        {
            _incarnation->markDead();
            return std::unexpected(MemoryFailure::HostCrashed);
        }
        auto reply = lane->receive();
        auto* const data = reply ? std::get_if<proto::MemoryData>(&*reply) : nullptr;
        if (!data || (data->status == proto::MemoryStatus::Ok && data->bytes.size() != size))
        {
            _incarnation->markDead();
            return std::unexpected(MemoryFailure::HostCrashed);
        }
        if (data->status != proto::MemoryStatus::Ok)
            return std::unexpected(MemoryFailure::OutOfBounds);
        return std::move(data->bytes);
    }

    /// Runs every module in hosts the connector starts.
    class RemoteBackend final: public IWasmBackend
    {
      public:
        RemoteBackend(std::shared_ptr<RemoteKindState> kind, BackendConfig config):
            _kind { std::move(kind) }, _config { std::move(config) }
        {
        }

        RemoteBackend(RemoteBackend const&) = delete;
        RemoteBackend(RemoteBackend&&) = delete;
        RemoteBackend& operator=(RemoteBackend const&) = delete;
        RemoteBackend& operator=(RemoteBackend&&) = delete;

        /// Lets every host it started go, and returns: a thread still using one fails `HostUnavailable`
        /// rather than keep this waiting.
        ~RemoteBackend() override { _roster->close(); }

        [[nodiscard]] std::expected<std::shared_ptr<IWasmRuntime>, ExtensionError> createRuntime(
            RuntimeLimits limits, std::span<HostFunction const> hostFunctions) override
        {
            // What no host accepts is refused here, as an in-process backend refuses it, rather than when the
            // first module is loaded.
            if (limits.stackBytes > proto::MaxRuntimeStackBytes || limits.tableElements > MaxTableElements
                || hostFunctions.size() > proto::MaxHostFunctions
                || std::ranges::any_of(hostFunctions, [](HostFunction const& function) {
                       return function.parameterCount > MaxHostParameters
                              || (function.delivery == HostDelivery::Prepared
                                  && function.parameterCount == 0);
                   }))
                return std::unexpected(ExtensionError::RuntimeUnavailable);
            auto create = proto::CreateRuntime { .runtimeId = HelperIncarnation::RuntimeId,
                                                 .memoryBytes = limits.memoryBytes,
                                                 .stackBytes = limits.stackBytes,
                                                 .tableElements = limits.tableElements,
                                                 .functions = {} };
            create.functions.reserve(hostFunctions.size());
            for (auto const& function: hostFunctions)
                create.functions.push_back(
                    proto::WireHostFunction { .module = std::string { function.module },
                                              .name = std::string { function.name },
                                              .parameterCount = function.parameterCount,
                                              .delivery = function.delivery });
            return std::make_shared<RemoteRuntime>(
                _kind,
                _roster,
                _config.connector,
                _refusals,
                _config.compileCache,
                HelperPolicy { .timeouts = _config.timeouts, .lockdown = _config.lockdown },
                limits,
                std::move(create));
        }

        [[nodiscard]] std::expected<std::unique_ptr<IThreadGuard>, ExtensionError> enterThread() override
        {
            return _kind->enterThread();
        }

        [[nodiscard]] bool isCurrentThreadPrepared() const override
        {
            return _kind->isCurrentThreadPrepared();
        }

        [[nodiscard]] uint64_t runtimeGeneration() const noexcept override { return _kind->generation(); }

        [[nodiscard]] BackendCapabilities capabilities() const noexcept override
        {
            // Which engine a host runs is not known before one is started; refused growth is reported as a
            // trap, which every engine can do.
            return BackendCapabilities { .memoryGrowth = MemoryGrowthReporting::Unreported };
        }

        [[nodiscard]] IThreadCpuClock const& threadCpuClock() const noexcept override
        {
            return _kind->cpuClock();
        }

      private:
        std::shared_ptr<RemoteKindState> _kind;
        BackendConfig _config;
        std::shared_ptr<IncarnationRoster> _roster = std::make_shared<IncarnationRoster>();
        /// Why its hosts were refused, each reason logged once for the backend.
        std::shared_ptr<HostRefusalLog> _refusals = std::make_shared<HostRefusalLog>(logWriter());
    };
} // namespace

std::unique_ptr<IWasmBackend> makeRemoteBackend(std::shared_ptr<RemoteKindState> kind, BackendConfig config)
{
    return std::make_unique<RemoteBackend>(std::move(kind), std::move(config));
}

} // namespace vtextension::wasm::remote
