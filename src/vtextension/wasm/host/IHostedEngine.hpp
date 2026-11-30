// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// What the extension host process runs modules on: a WebAssembly backend, and how it shares an instance's
/// memory with Contour.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <vtextension/ExtensionError.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>
#include <vtextension/wasm/host/GuestCode.hpp>
#include <vtextension/wasm/remote/proto/Pdu.hpp>
#include <vtextension/wasm/remote/transport/Channel.hpp>

namespace vtextension::wasm::host
{

/// What an engine does with code it compiled: hands it out to be kept, and takes it back. One per runtime,
/// as what an artifact is valid for depends on the runtime's limits.
class IModuleArtifacts
{
  public:
    virtual ~IModuleArtifacts() = default;

    /// @return What a kept artifact is valid for: engine version, settings, target, in lower-case hex. Empty:
    ///         none is kept.
    [[nodiscard]] virtual std::string fingerprint() const = 0;

    /// @param module A module this runtime loaded.
    /// @return Its compiled code, to be kept; `InvalidComponent` if @p module is not one of this runtime's,
    ///         `RuntimeUnavailable` if the engine could not serialize it.
    [[nodiscard]] virtual std::expected<std::vector<std::byte>, ExtensionError> serialize(
        IWasmModule const& module) const = 0;

    /// Takes back code serialize() handed out, on this runtime, without compiling it.
    /// @param artifact What serialize() returned.
    /// @param bytes The module's own bytes, which describe its memory as the artifact does not.
    /// @return The module, as loading @p bytes would have made it; `InvalidComponent` if @p artifact fails
    ///         the engine's integrity check (corrupt, truncated, of another fingerprint or of other bytes) or
    ///         @p bytes are not a module. The check is no proof of origin: a tampered artifact is contained
    ///         by the host's sandbox and the parent's dropping of an entry the host died loading (D116).
    [[nodiscard]] virtual std::expected<std::shared_ptr<IWasmModule>, ExtensionError> deserialize(
        std::span<std::byte const> artifact, std::span<std::byte const> bytes) = 0;
};

/// A backend a host process drives. The helper's own interface: the parent never sees one.
class IHostedEngine: public IWasmBackend
{
  public:
    /// @return How the engine's instances share their linear memory with the parent: what the host states in
    ///         its Hello, and so how the parent reaches that memory.
    [[nodiscard]] virtual remote::proto::MemoryMode memoryMode() const noexcept = 0;

    /// @return Under MemoryMode::Shared, how many inaccessible bytes must follow each instance's memory
    ///         object where the host maps it: the guard the engine's compiled code relies on
    ///         (MemoryProvision). 0 for an engine that copies memory.
    [[nodiscard]] virtual uint64_t memoryGuardBytes() const noexcept = 0;

    /// @return How the engine runs a module's code: what the host's sandbox lets it do with executable
    ///         memory once it is locked down.
    [[nodiscard]] virtual GuestCode guestCode() const noexcept = 0;

    /// @return The devices the engine opened before the host locked itself down and keeps using after it:
    ///         what the host's sandbox leaves an engine's device (DescriptorRole::EngineDevice). Empty for an
    ///         engine that keeps none.
    [[nodiscard]] virtual std::vector<remote::transport::NativeHandle> heldDevices() const = 0;

    /// Prepares the calling thread to run guests, before the host locks itself down: does once what running
    /// a guest on it would do the first time -- installing the engine's signal handlers, the thread's
    /// alternate signal stack, its thread environment -- so that nothing a guest does later needs what the
    /// locked-down host may no longer do. Called on every thread that runs guests, each once; idempotent per
    /// thread.
    /// @return Nothing once the thread is prepared; why not otherwise, which ends the host.
    [[nodiscard]] virtual std::expected<void, ExtensionError> prepareThread() = 0;

    /// @param runtime A runtime this engine created.
    /// @return The runtime's artifacts, valid as long as @p runtime; null where the engine keeps none (WAMR).
    [[nodiscard]] virtual IModuleArtifacts* artifactsOf(IWasmRuntime& runtime) noexcept = 0;
};

/// Creates the engine one host runs on; null if none can be.
using EngineFactory = std::function<std::unique_ptr<IHostedEngine>()>;

} // namespace vtextension::wasm::host
