// SPDX-License-Identifier: Apache-2.0
//
// The WAMR backend of the WebAssembly runtime interface: the fast interpreter, with WASI preview 1.
#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

#include <vtextension/ExtensionError.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>

namespace vtextension::wasm::wamr
{

/// Why the null device could not be opened: what the system said to each way of opening it that was tried.
struct NullDeviceRefusal
{
    std::vector<std::error_code> causes; ///< In the order they were tried; never empty.

    bool operator==(NullDeviceRefusal const&) const = default;
};

/// Opens a null device.
/// @return Its raw handle (a file descriptor, or a HANDLE on Windows); what the system said if it cannot be
///         opened.
using NullDeviceOpener = std::function<std::expected<int64_t, NullDeviceRefusal>()>;

/// @return The opener of the system's null device: `/dev/null`, or `NUL` on Windows.
[[nodiscard]] NullDeviceOpener systemNullDeviceOpener();

/// @return An opener that tries each of @p openers in turn: the device the first that succeeds opened; every
///         one's refusal, in order, when each is refused (ENODEV alone when there is none to try).
[[nodiscard]] NullDeviceOpener firstNullDeviceOf(std::vector<NullDeviceOpener> openers);

/// @return The opener of the null device of an extension host process: the system's; and on Windows, where an
///         AppContainer may not open `NUL` (access denied), else a copy of the null device its parent gave it
///         as its standard input (process::LaunchSpec), checked to be the null device and copied for reading
///         and writing.
[[nodiscard]] NullDeviceOpener hostNullDeviceOpener();

/// An open null device, closed as it is destroyed.
class OpenNullDevice
{
  public:
    /// @param handle The raw handle an opener returned; owned from here on.
    explicit OpenNullDevice(int64_t handle) noexcept: _handle { handle } {}
    ~OpenNullDevice();

    OpenNullDevice(OpenNullDevice const&) = delete;
    OpenNullDevice(OpenNullDevice&&) = delete;
    OpenNullDevice& operator=(OpenNullDevice const&) = delete;
    OpenNullDevice& operator=(OpenNullDevice&&) = delete;

    /// @return The raw handle.
    [[nodiscard]] int64_t handle() const noexcept { return _handle; }

  private:
    int64_t _handle;
};

/// The null device a backend's runtimes bind their guests' WASI standard streams to, which WAMR needs for
/// every module that imports WASI: opened by each runtime as it is created, or opened once and shared.
class NullDevice
{
  public:
    /// Each runtime opens a device of its own as it is created: what a backend in Contour's own process does.
    /// @param open Opens each.
    /// @return The policy.
    [[nodiscard]] static NullDevice openPerRuntime(NullDeviceOpener open = systemNullDeviceOpener());

    /// One device, opened now, which every runtime shares: what a host that may open no file once it locked
    /// itself down needs.
    /// @param open Opens it, once.
    /// @return The device; the system's error if it could not be opened.
    [[nodiscard]] static std::expected<NullDevice, NullDeviceRefusal> openShared(
        NullDeviceOpener const& open = systemNullDeviceOpener());

    /// @return The device a runtime created now binds to: the shared one, or one opened for it;
    ///         `RuntimeUnavailable` if none could be opened.
    [[nodiscard]] std::expected<std::shared_ptr<OpenNullDevice const>, ExtensionError> forRuntime() const;

    /// @return The raw handle of the device every runtime shares; nothing where each runtime opens its own.
    [[nodiscard]] std::optional<int64_t> sharedHandle() const noexcept
    {
        if (!_shared)
            return std::nullopt;
        return _shared->handle();
    }

  private:
    NullDevice(NullDeviceOpener open, std::shared_ptr<OpenNullDevice const> shared) noexcept:
        _open { std::move(open) }, _shared { std::move(shared) }
    {
    }

    NullDeviceOpener _open;                        ///< Opens a runtime's own; empty when one is shared.
    std::shared_ptr<OpenNullDevice const> _shared; ///< The one every runtime shares; null when each opens.
};

/// How a WAMR backend is set up.
struct WamrConfig
{
    /// The null device its runtimes bind guests' standard streams to.
    NullDevice nullDevice = NullDevice::openPerRuntime();
};

/// Creates a WAMR backend.
///
/// WAMR's runtime, its reference-counted initialization and its per-thread environment are process-wide,
/// so the backend is a facade over that one state (@see ThreadEnv, acquireRuntime): any number of WAMR
/// backends may exist in a process, and all of them behave as one. Refused memory growth is reported
/// (MemoryGrowthReporting::Reported).
/// @param config How it is set up.
/// @return The backend.
[[nodiscard]] std::unique_ptr<IWasmBackend> makeWamrBackend(WamrConfig config = {});

} // namespace vtextension::wasm::wamr
