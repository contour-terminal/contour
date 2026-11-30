// SPDX-License-Identifier: Apache-2.0
//
// The WebAssembly runtime a build was configured with (CONTOUR_WASM_RUNTIME), named without naming it.
#pragma once

#include <core/Environment.hpp>

#include <memory>

#include <vtextension/wasm/BackendConfig.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>

namespace vtextension::wasm
{

/// Creates a backend of the WebAssembly runtime this build selected.
///
/// Declared here and defined by the selected backend's target (vtextension_wamr for wamr), which a program
/// links through vtextension_runtime. A composition root calls this rather than naming a backend, so that
/// it compiles against whichever runtime the build was configured with.
/// @param config How the backend is set up: where an extension host process comes from, and how long it may
///        take. A backend running extensions in this process ignores it.
/// @return The backend.
[[nodiscard]] std::unique_ptr<IWasmBackend> makeDefaultBackend(BackendConfig config);

/// Creates the cache the code of this build's extension hosts is kept in, for BackendConfig::compileCache.
///
/// Defined beside makeDefaultBackend(): where extensions run out of process, a cache in the per-user cache
/// directory (remote/CacheDirectory.hpp) that the GUI and the daemon share; elsewhere, and in the test
/// binaries, none.
/// @param env The environment the cache directory is derived from.
/// @return The cache; null where there is none, or no private directory to keep it in.
[[nodiscard]] std::shared_ptr<remote::ICompileCache> makeCompileCache(core::Environment const& env);

} // namespace vtextension::wasm
