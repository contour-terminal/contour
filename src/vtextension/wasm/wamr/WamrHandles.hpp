// SPDX-License-Identifier: Apache-2.0
//
// Owning handles on WAMR's opaque objects, so that headers need not pull wasm_export.h in, and the null
// device the guests' WASI standard streams are bound to.
#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <system_error>

struct WASMModuleCommon;
struct WASMModuleInstanceCommon;
struct WASMExecEnv;

namespace vtextension::wasm::wamr::detail
{

/// Unloads a module.
struct ModuleUnloader
{
    /// Unloads @p module.
    void operator()(WASMModuleCommon* module) const noexcept;
};

/// Deinstantiates a module instance.
struct InstanceDeinstantiator
{
    /// Deinstantiates @p instance.
    void operator()(WASMModuleInstanceCommon* instance) const noexcept;
};

/// Destroys an execution environment.
struct ExecEnvDestroyer
{
    /// Destroys @p execEnv.
    void operator()(WASMExecEnv* execEnv) const noexcept;
};

/// A loaded module.
using ModuleHandle = std::unique_ptr<WASMModuleCommon, ModuleUnloader>;

/// A module instance.
using InstanceHandle = std::unique_ptr<WASMModuleInstanceCommon, InstanceDeinstantiator>;

/// An execution environment.
using ExecEnvHandle = std::unique_ptr<WASMExecEnv, ExecEnvDestroyer>;

/// Opens the null device, which guests' WASI standard streams are bound to: their writes reach nobody.
/// @return Its raw handle (a file descriptor, or a HANDLE on Windows); the system's error if it cannot be
///         opened.
[[nodiscard]] std::expected<int64_t, std::error_code> openNullDevice() noexcept;

#ifdef _WIN32
/// Asks the system which kind of device a handle is on (Windows).
/// @return Its device type, a FILE_DEVICE_* value (FILE_DEVICE_NULL for `NUL`); the system's error if it
///         cannot say.
using DeviceTypeQuery = std::function<std::expected<uint32_t, std::error_code>(void* handle)>;

/// @return The system's DeviceTypeQuery: NtQueryVolumeInformationFile's FileFsDeviceInformation.
[[nodiscard]] DeviceTypeQuery systemDeviceTypeQuery();

/// Copies @p handle if it is the null device, for reading and writing (Windows).
/// @param handle The handle to copy; null or INVALID_HANDLE_VALUE when there is none.
/// @param deviceTypeOf Asks which device @p handle is on.
/// @return The copy's raw handle; ERROR_INVALID_HANDLE if there is no handle, @p deviceTypeOf's error if it
///         cannot say, ERROR_BAD_DEVICE if @p handle is on another device than the null device, and the
///         system's error if it cannot be copied for reading and writing - access denied where it lacks
///         either.
[[nodiscard]] std::expected<int64_t, std::error_code> copyNullDeviceOf(void* handle,
                                                                       DeviceTypeQuery const& deviceTypeOf);

/// Copies the null device this process's parent gave it as its standard input (Windows): copyNullDeviceOf()
/// its standard input, asking systemDeviceTypeQuery().
/// @return The copy's raw handle; the system's error, as copyNullDeviceOf() says it.
[[nodiscard]] std::expected<int64_t, std::error_code> copyInheritedNullDevice();
#endif

/// Closes a handle openNullDevice() returned.
/// @param handle The handle to close.
void closeNullDevice(int64_t handle) noexcept;

} // namespace vtextension::wasm::wamr::detail
