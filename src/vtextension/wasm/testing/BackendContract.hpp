// SPDX-License-Identifier: Apache-2.0
//
// Test-only: the contract every WebAssembly backend must meet, written against the interface alone.
// A backend's test file defines a traits type with `static std::unique_ptr<wasm::IWasmBackend> make();`
// and instantiates the suite with CONTOUR_WASM_BACKEND_CONTRACT(Traits); every case is tagged
// `[wasm-contract]`. The modules are embedded with the WebAssembly text they were assembled from
// (`wat2wasm`), as in TestModules.hpp.
#pragma once

#include <catch2/catch_message.hpp>
#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <future>
#include <latch>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
    #include <csignal>

    #include <unistd.h>
#endif

#include <core/Utils.hpp>

#include <vtextension/ExtensionError.hpp>
#include <vtextension/testing/StandardStreamsCapture.hpp>
#include <vtextension/testing/TestModules.hpp>
#include <vtextension/wasm/EngineFeatures.hpp>
#include <vtextension/wasm/WasiAllowList.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>
#include <vtextension/wasm/testing/FeatureModules.hpp>
#include <vtextension/wasm/testing/ProcessModules.hpp>
#include <vtextension/wasm/wasi/Preview1Shim.hpp>

namespace vtextension::wasm::testing::contract
{

/// The import module the contract's host functions are provided under.
inline constexpr auto HostModule = std::string_view { "contract:test/host@0" };

/// The host functions every contract runtime is created with: `ping`, taking one i32, and `pair`,
/// taking two.
inline constexpr auto HostFunctions = std::array {
    HostFunction { .module = HostModule, .name = "ping", .parameterCount = 1 },
    HostFunction { .module = HostModule, .name = "pair", .parameterCount = 2 },
};

/// The limits every contract runtime is created with. The table cap is below MaxTableElements, so that a
/// backend is seen to honour the cap it is given rather than one of its own.
inline constexpr auto Limits = RuntimeLimits { .memoryBytes = std::size_t { 4 } * 1024 * 1024,
                                               .stackBytes = std::size_t { 64 } * 1024,
                                               .tableElements = 64 };

// Every backend must provide each WASI function the extension host allows: wasm::AllowedWasiFunctions,
// under wasm::WasiModule (WasiAllowList.hpp), the very list the world check applies.

/// Imports the host function and a WASI function, exports a memory and a function.
///
///     (module
///       (import "contract:test/host@0" "ping" (func (param i32)))
///       (import "wasi_snapshot_preview1" "fd_write" (func (param i32 i32 i32 i32) (result i32)))
///       (memory (export "memory") 1)
///       (func (export "add") (param i32 i32) (result i32) (i32.add (local.get 0) (local.get 1))))
inline constexpr auto DescribedModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x13, 0x03, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x04,
    0x7f, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x02, 0x3f, 0x02, 0x14, 0x63,
    0x6f, 0x6e, 0x74, 0x72, 0x61, 0x63, 0x74, 0x3a, 0x74, 0x65, 0x73, 0x74, 0x2f, 0x68, 0x6f, 0x73, 0x74,
    0x40, 0x30, 0x04, 0x70, 0x69, 0x6e, 0x67, 0x00, 0x00, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e,
    0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x08, 0x66,
    0x64, 0x5f, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x01, 0x03, 0x02, 0x01, 0x02, 0x05, 0x03, 0x01, 0x00,
    0x01, 0x07, 0x10, 0x02, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x03, 0x61, 0x64, 0x64,
    0x00, 0x02, 0x0a, 0x09, 0x01, 0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b,
});

/// Imports what no runtime provides.
///
///     (module (import "nowhere" "f" (func)))
inline constexpr auto UnknownImportModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00, 0x02,
    0x0d, 0x01, 0x07, 0x6e, 0x6f, 0x77, 0x68, 0x65, 0x72, 0x65, 0x01, 0x66, 0x00, 0x00,
});

/// Imports the host function with one parameter too many.
///
///     (module (import "contract:test/host@0" "ping" (func (param i32 i32))))
inline constexpr auto WrongSignatureModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60, 0x02, 0x7f, 0x7f, 0x00,
    0x02, 0x1d, 0x01, 0x14, 0x63, 0x6f, 0x6e, 0x74, 0x72, 0x61, 0x63, 0x74, 0x3a, 0x74, 0x65, 0x73,
    0x74, 0x2f, 0x68, 0x6f, 0x73, 0x74, 0x40, 0x30, 0x04, 0x70, 0x69, 0x6e, 0x67, 0x00, 0x00,
});

/// Imports an allowed WASI function with another signature than preview 1 gives it: `fd_seek` with an i32
/// offset where preview 1 has an i64. It exports a memory, as WAMR requires of any module importing WASI.
///
///     (module
///       (import "wasi_snapshot_preview1" "fd_seek" (func (param i32 i32 i32 i32) (result i32)))
///       (memory (export "memory") 1))
inline constexpr auto WrongSignatureWasiModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x01, 0x60, 0x04, 0x7f, 0x7f,
    0x7f, 0x7f, 0x01, 0x7f, 0x02, 0x22, 0x01, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e,
    0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31,
    0x07, 0x66, 0x64, 0x5f, 0x73, 0x65, 0x65, 0x6b, 0x00, 0x00, 0x05, 0x03, 0x01, 0x00, 0x01,
    0x07, 0x0a, 0x01, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00,
});

/// Imports every allowed WASI preview 1 function, with its preview 1 signature.
///
///     (module
///       (import "wasi_snapshot_preview1" "args_get" (func (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "args_sizes_get" (func (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "environ_get" (func (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "environ_sizes_get" (func (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "clock_time_get" (func (param i32 i64 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "clock_res_get" (func (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_write" (func (param i32 i32 i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_close" (func (param i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_fdstat_get" (func (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_prestat_get" (func (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_prestat_dir_name" (func (param i32 i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_seek" (func (param i32 i64 i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "random_get" (func (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "proc_exit" (func (param i32)))
///       (import "wasi_snapshot_preview1" "sched_yield" (func (result i32)))
///       (import "wasi_snapshot_preview1" "fd_read" (func (param i32 i32 i32 i32) (result i32)))
///       (memory (export "memory") 1))
inline constexpr auto AllowedWasiModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x32, 0x08, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f,
    0x60, 0x03, 0x7f, 0x7e, 0x7f, 0x01, 0x7f, 0x60, 0x04, 0x7f, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x01,
    0x7f, 0x01, 0x7f, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x04, 0x7f, 0x7e, 0x7f, 0x7f, 0x01,
    0x7f, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0xd8, 0x04, 0x10, 0x16, 0x77, 0x61, 0x73,
    0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65,
    0x77, 0x31, 0x08, 0x61, 0x72, 0x67, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x16, 0x77, 0x61, 0x73,
    0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65,
    0x77, 0x31, 0x0e, 0x61, 0x72, 0x67, 0x73, 0x5f, 0x73, 0x69, 0x7a, 0x65, 0x73, 0x5f, 0x67, 0x65, 0x74,
    0x00, 0x00, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f,
    0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0b, 0x65, 0x6e, 0x76, 0x69, 0x72, 0x6f, 0x6e, 0x5f,
    0x67, 0x65, 0x74, 0x00, 0x00, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68,
    0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x11, 0x65, 0x6e, 0x76, 0x69, 0x72,
    0x6f, 0x6e, 0x5f, 0x73, 0x69, 0x7a, 0x65, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x16, 0x77, 0x61,
    0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69,
    0x65, 0x77, 0x31, 0x0e, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x5f, 0x74, 0x69, 0x6d, 0x65, 0x5f, 0x67, 0x65,
    0x74, 0x00, 0x01, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74,
    0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0d, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x5f, 0x72,
    0x65, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61,
    0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x08, 0x66, 0x64,
    0x5f, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x02, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61,
    0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x08, 0x66, 0x64,
    0x5f, 0x63, 0x6c, 0x6f, 0x73, 0x65, 0x00, 0x03, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61,
    0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0d, 0x66, 0x64,
    0x5f, 0x66, 0x64, 0x73, 0x74, 0x61, 0x74, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x16, 0x77, 0x61, 0x73,
    0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65,
    0x77, 0x31, 0x0e, 0x66, 0x64, 0x5f, 0x70, 0x72, 0x65, 0x73, 0x74, 0x61, 0x74, 0x5f, 0x67, 0x65, 0x74,
    0x00, 0x00, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f,
    0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x13, 0x66, 0x64, 0x5f, 0x70, 0x72, 0x65, 0x73, 0x74,
    0x61, 0x74, 0x5f, 0x64, 0x69, 0x72, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x04, 0x16, 0x77, 0x61, 0x73,
    0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65,
    0x77, 0x31, 0x07, 0x66, 0x64, 0x5f, 0x73, 0x65, 0x65, 0x6b, 0x00, 0x05, 0x16, 0x77, 0x61, 0x73, 0x69,
    0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77,
    0x31, 0x0a, 0x72, 0x61, 0x6e, 0x64, 0x6f, 0x6d, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x16, 0x77, 0x61,
    0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69,
    0x65, 0x77, 0x31, 0x09, 0x70, 0x72, 0x6f, 0x63, 0x5f, 0x65, 0x78, 0x69, 0x74, 0x00, 0x06, 0x16, 0x77,
    0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76,
    0x69, 0x65, 0x77, 0x31, 0x0b, 0x73, 0x63, 0x68, 0x65, 0x64, 0x5f, 0x79, 0x69, 0x65, 0x6c, 0x64, 0x00,
    0x07, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70,
    0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x07, 0x66, 0x64, 0x5f, 0x72, 0x65, 0x61, 0x64, 0x00, 0x02,
    0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x0a, 0x01, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00,
});

// clang-format off
/// Imports every allowed WASI preview 1 function, and exports one function per import, named after it,
/// that calls it with arguments in bounds and returns its errno (`proc_exit` returns nothing). The
/// pointers point at address 64; `fd_write` writes one empty buffer to standard output, `fd_read` reads
/// one empty buffer from standard input, `fd_close` closes a descriptor that is not open (closing a
/// standard stream could reach the host's), and the prestat functions ask about descriptor 3, the first a
/// preopened directory would have.
///
///     (module
///       (import "wasi_snapshot_preview1" "args_get" (func $args_get (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "args_sizes_get" (func $args_sizes_get (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "environ_get" (func $environ_get (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "environ_sizes_get" (func $environ_sizes_get (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "clock_time_get" (func $clock_time_get (param i32 i64 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "clock_res_get" (func $clock_res_get (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_write" (func $fd_write (param i32 i32 i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_read" (func $fd_read (param i32 i32 i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_close" (func $fd_close (param i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_fdstat_get" (func $fd_fdstat_get (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_prestat_get" (func $fd_prestat_get (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_prestat_dir_name" (func $fd_prestat_dir_name (param i32 i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "fd_seek" (func $fd_seek (param i32 i64 i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "random_get" (func $random_get (param i32 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "proc_exit" (func $proc_exit (param i32)))
///       (import "wasi_snapshot_preview1" "sched_yield" (func $sched_yield (result i32)))
///       (memory (export "memory") 1)
///       (func (export "args_get") (result i32) (call $args_get (i32.const 64) (i32.const 128)))
///       (func (export "args_sizes_get") (result i32) (call $args_sizes_get (i32.const 64) (i32.const 68)))
///       (func (export "environ_get") (result i32) (call $environ_get (i32.const 64) (i32.const 128)))
///       (func (export "environ_sizes_get") (result i32) (call $environ_sizes_get (i32.const 64) (i32.const 68)))
///       (func (export "clock_time_get") (result i32) (call $clock_time_get (i32.const 0) (i64.const 1) (i32.const 64)))
///       (func (export "clock_res_get") (result i32) (call $clock_res_get (i32.const 0) (i32.const 64)))
///       (func (export "fd_write") (result i32)
///         (i32.store (i32.const 64) (i32.const 96))
///         (i32.store (i32.const 68) (i32.const 0))
///         (call $fd_write (i32.const 1) (i32.const 64) (i32.const 1) (i32.const 80)))
///       (func (export "fd_read") (result i32)
///         (i32.store (i32.const 64) (i32.const 96))
///         (i32.store (i32.const 68) (i32.const 0))
///         (call $fd_read (i32.const 0) (i32.const 64) (i32.const 1) (i32.const 80)))
///       (func (export "fd_close") (result i32) (call $fd_close (i32.const 9)))
///       (func (export "fd_fdstat_get") (result i32) (call $fd_fdstat_get (i32.const 1) (i32.const 64)))
///       (func (export "fd_prestat_get") (result i32) (call $fd_prestat_get (i32.const 3) (i32.const 64)))
///       (func (export "fd_prestat_dir_name") (result i32) (call $fd_prestat_dir_name (i32.const 3) (i32.const 64) (i32.const 8)))
///       (func (export "fd_seek") (result i32) (call $fd_seek (i32.const 1) (i64.const 0) (i32.const 0) (i32.const 64)))
///       (func (export "random_get") (result i32) (call $random_get (i32.const 64) (i32.const 16)))
///       (func (export "proc_exit") (call $proc_exit (i32.const 0)))
///       (func (export "sched_yield") (result i32) (call $sched_yield)))
inline constexpr auto EveryWasiFunctionModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x35, 0x09, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f,
    0x60, 0x03, 0x7f, 0x7e, 0x7f, 0x01, 0x7f, 0x60, 0x04, 0x7f, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x01,
    0x7f, 0x01, 0x7f, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x04, 0x7f, 0x7e, 0x7f, 0x7f, 0x01,
    0x7f, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x02, 0xd8, 0x04, 0x10, 0x16,
    0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65,
    0x76, 0x69, 0x65, 0x77, 0x31, 0x08, 0x61, 0x72, 0x67, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x16,
    0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65,
    0x76, 0x69, 0x65, 0x77, 0x31, 0x0e, 0x61, 0x72, 0x67, 0x73, 0x5f, 0x73, 0x69, 0x7a, 0x65, 0x73, 0x5f,
    0x67, 0x65, 0x74, 0x00, 0x00, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68,
    0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0b, 0x65, 0x6e, 0x76, 0x69, 0x72,
    0x6f, 0x6e, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61,
    0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x11, 0x65, 0x6e,
    0x76, 0x69, 0x72, 0x6f, 0x6e, 0x5f, 0x73, 0x69, 0x7a, 0x65, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00,
    0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72,
    0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0e, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x5f, 0x74, 0x69, 0x6d, 0x65,
    0x5f, 0x67, 0x65, 0x74, 0x00, 0x01, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73,
    0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0d, 0x63, 0x6c, 0x6f, 0x63,
    0x6b, 0x5f, 0x72, 0x65, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f,
    0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31,
    0x08, 0x66, 0x64, 0x5f, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x02, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f,
    0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31,
    0x07, 0x66, 0x64, 0x5f, 0x72, 0x65, 0x61, 0x64, 0x00, 0x02, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73,
    0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x08,
    0x66, 0x64, 0x5f, 0x63, 0x6c, 0x6f, 0x73, 0x65, 0x00, 0x03, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73,
    0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0d,
    0x66, 0x64, 0x5f, 0x66, 0x64, 0x73, 0x74, 0x61, 0x74, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x16, 0x77,
    0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76,
    0x69, 0x65, 0x77, 0x31, 0x0e, 0x66, 0x64, 0x5f, 0x70, 0x72, 0x65, 0x73, 0x74, 0x61, 0x74, 0x5f, 0x67,
    0x65, 0x74, 0x00, 0x00, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f,
    0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x13, 0x66, 0x64, 0x5f, 0x70, 0x72, 0x65,
    0x73, 0x74, 0x61, 0x74, 0x5f, 0x64, 0x69, 0x72, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x04, 0x16, 0x77,
    0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76,
    0x69, 0x65, 0x77, 0x31, 0x07, 0x66, 0x64, 0x5f, 0x73, 0x65, 0x65, 0x6b, 0x00, 0x05, 0x16, 0x77, 0x61,
    0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69,
    0x65, 0x77, 0x31, 0x0a, 0x72, 0x61, 0x6e, 0x64, 0x6f, 0x6d, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x16,
    0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65,
    0x76, 0x69, 0x65, 0x77, 0x31, 0x09, 0x70, 0x72, 0x6f, 0x63, 0x5f, 0x65, 0x78, 0x69, 0x74, 0x00, 0x06,
    0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72,
    0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0b, 0x73, 0x63, 0x68, 0x65, 0x64, 0x5f, 0x79, 0x69, 0x65, 0x6c,
    0x64, 0x00, 0x07, 0x03, 0x11, 0x10, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07,
    0x07, 0x07, 0x07, 0x08, 0x07, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0xf1, 0x01, 0x11, 0x06, 0x6d, 0x65,
    0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x08, 0x61, 0x72, 0x67, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x10,
    0x0e, 0x61, 0x72, 0x67, 0x73, 0x5f, 0x73, 0x69, 0x7a, 0x65, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x11,
    0x0b, 0x65, 0x6e, 0x76, 0x69, 0x72, 0x6f, 0x6e, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x12, 0x11, 0x65, 0x6e,
    0x76, 0x69, 0x72, 0x6f, 0x6e, 0x5f, 0x73, 0x69, 0x7a, 0x65, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x13,
    0x0e, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x5f, 0x74, 0x69, 0x6d, 0x65, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x14,
    0x0d, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x5f, 0x72, 0x65, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x15, 0x08,
    0x66, 0x64, 0x5f, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x16, 0x07, 0x66, 0x64, 0x5f, 0x72, 0x65, 0x61,
    0x64, 0x00, 0x17, 0x08, 0x66, 0x64, 0x5f, 0x63, 0x6c, 0x6f, 0x73, 0x65, 0x00, 0x18, 0x0d, 0x66, 0x64,
    0x5f, 0x66, 0x64, 0x73, 0x74, 0x61, 0x74, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x19, 0x0e, 0x66, 0x64, 0x5f,
    0x70, 0x72, 0x65, 0x73, 0x74, 0x61, 0x74, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x1a, 0x13, 0x66, 0x64, 0x5f,
    0x70, 0x72, 0x65, 0x73, 0x74, 0x61, 0x74, 0x5f, 0x64, 0x69, 0x72, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x00,
    0x1b, 0x07, 0x66, 0x64, 0x5f, 0x73, 0x65, 0x65, 0x6b, 0x00, 0x1c, 0x0a, 0x72, 0x61, 0x6e, 0x64, 0x6f,
    0x6d, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x1d, 0x09, 0x70, 0x72, 0x6f, 0x63, 0x5f, 0x65, 0x78, 0x69, 0x74,
    0x00, 0x1e, 0x0b, 0x73, 0x63, 0x68, 0x65, 0x64, 0x5f, 0x79, 0x69, 0x65, 0x6c, 0x64, 0x00, 0x1f, 0x0a,
    0xce, 0x01, 0x10, 0x0a, 0x00, 0x41, 0xc0, 0x00, 0x41, 0x80, 0x01, 0x10, 0x00, 0x0b, 0x0a, 0x00, 0x41,
    0xc0, 0x00, 0x41, 0xc4, 0x00, 0x10, 0x01, 0x0b, 0x0a, 0x00, 0x41, 0xc0, 0x00, 0x41, 0x80, 0x01, 0x10,
    0x02, 0x0b, 0x0a, 0x00, 0x41, 0xc0, 0x00, 0x41, 0xc4, 0x00, 0x10, 0x03, 0x0b, 0x0b, 0x00, 0x41, 0x00,
    0x42, 0x01, 0x41, 0xc0, 0x00, 0x10, 0x04, 0x0b, 0x09, 0x00, 0x41, 0x00, 0x41, 0xc0, 0x00, 0x10, 0x05,
    0x0b, 0x1f, 0x00, 0x41, 0xc0, 0x00, 0x41, 0xe0, 0x00, 0x36, 0x02, 0x00, 0x41, 0xc4, 0x00, 0x41, 0x00,
    0x36, 0x02, 0x00, 0x41, 0x01, 0x41, 0xc0, 0x00, 0x41, 0x01, 0x41, 0xd0, 0x00, 0x10, 0x06, 0x0b, 0x1f,
    0x00, 0x41, 0xc0, 0x00, 0x41, 0xe0, 0x00, 0x36, 0x02, 0x00, 0x41, 0xc4, 0x00, 0x41, 0x00, 0x36, 0x02,
    0x00, 0x41, 0x00, 0x41, 0xc0, 0x00, 0x41, 0x01, 0x41, 0xd0, 0x00, 0x10, 0x07, 0x0b, 0x06, 0x00, 0x41,
    0x09, 0x10, 0x08, 0x0b, 0x09, 0x00, 0x41, 0x01, 0x41, 0xc0, 0x00, 0x10, 0x09, 0x0b, 0x09, 0x00, 0x41,
    0x03, 0x41, 0xc0, 0x00, 0x10, 0x0a, 0x0b, 0x0b, 0x00, 0x41, 0x03, 0x41, 0xc0, 0x00, 0x41, 0x08, 0x10,
    0x0b, 0x0b, 0x0d, 0x00, 0x41, 0x01, 0x42, 0x00, 0x41, 0x00, 0x41, 0xc0, 0x00, 0x10, 0x0c, 0x0b, 0x09,
    0x00, 0x41, 0xc0, 0x00, 0x41, 0x10, 0x10, 0x0d, 0x0b, 0x06, 0x00, 0x41, 0x00, 0x10, 0x0e, 0x0b, 0x04,
    0x00, 0x10, 0x0f, 0x0b, 0x00, 0xe0, 0x01, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0xd8, 0x01, 0x10, 0x00,
    0x08, 0x61, 0x72, 0x67, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x01, 0x0e, 0x61, 0x72, 0x67, 0x73, 0x5f, 0x73,
    0x69, 0x7a, 0x65, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x02, 0x0b, 0x65, 0x6e, 0x76, 0x69, 0x72, 0x6f, 0x6e,
    0x5f, 0x67, 0x65, 0x74, 0x03, 0x11, 0x65, 0x6e, 0x76, 0x69, 0x72, 0x6f, 0x6e, 0x5f, 0x73, 0x69, 0x7a,
    0x65, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x04, 0x0e, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x5f, 0x74, 0x69, 0x6d,
    0x65, 0x5f, 0x67, 0x65, 0x74, 0x05, 0x0d, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x5f, 0x72, 0x65, 0x73, 0x5f,
    0x67, 0x65, 0x74, 0x06, 0x08, 0x66, 0x64, 0x5f, 0x77, 0x72, 0x69, 0x74, 0x65, 0x07, 0x07, 0x66, 0x64,
    0x5f, 0x72, 0x65, 0x61, 0x64, 0x08, 0x08, 0x66, 0x64, 0x5f, 0x63, 0x6c, 0x6f, 0x73, 0x65, 0x09, 0x0d,
    0x66, 0x64, 0x5f, 0x66, 0x64, 0x73, 0x74, 0x61, 0x74, 0x5f, 0x67, 0x65, 0x74, 0x0a, 0x0e, 0x66, 0x64,
    0x5f, 0x70, 0x72, 0x65, 0x73, 0x74, 0x61, 0x74, 0x5f, 0x67, 0x65, 0x74, 0x0b, 0x13, 0x66, 0x64, 0x5f,
    0x70, 0x72, 0x65, 0x73, 0x74, 0x61, 0x74, 0x5f, 0x64, 0x69, 0x72, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x0c,
    0x07, 0x66, 0x64, 0x5f, 0x73, 0x65, 0x65, 0x6b, 0x0d, 0x0a, 0x72, 0x61, 0x6e, 0x64, 0x6f, 0x6d, 0x5f,
    0x67, 0x65, 0x74, 0x0e, 0x09, 0x70, 0x72, 0x6f, 0x63, 0x5f, 0x65, 0x78, 0x69, 0x74, 0x0f, 0x0b, 0x73,
    0x63, 0x68, 0x65, 0x64, 0x5f, 0x79, 0x69, 0x65, 0x6c, 0x64,
});
// clang-format on

/// Reads its standard input, or another descriptor: `read(fd)` reads into one 64-byte buffer and answers
/// fd_read's errno, with the count read stored at address 40 (-1 until fd_read writes it).
///
///     (module
///       (import "wasi_snapshot_preview1" "fd_read" (func $fdRead (param i32 i32 i32 i32) (result i32)))
///       (memory (export "memory") 1)
///       (func (export "read") (param i32) (result i32)
///         (i32.store (i32.const 32) (i32.const 64))
///         (i32.store (i32.const 36) (i32.const 64))
///         (i32.store (i32.const 40) (i32.const -1))
///         (call $fdRead (local.get 0) (i32.const 32) (i32.const 1) (i32.const 40))))
inline constexpr auto StdinModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x02, 0x60, 0x04, 0x7f, 0x7f, 0x7f,
    0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x02, 0x22, 0x01, 0x16, 0x77, 0x61, 0x73, 0x69,
    0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65,
    0x77, 0x31, 0x07, 0x66, 0x64, 0x5f, 0x72, 0x65, 0x61, 0x64, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01,
    0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x11, 0x02, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02,
    0x00, 0x04, 0x72, 0x65, 0x61, 0x64, 0x00, 0x01, 0x0a, 0x25, 0x01, 0x23, 0x00, 0x41, 0x20, 0x41,
    0xc0, 0x00, 0x36, 0x02, 0x00, 0x41, 0x24, 0x41, 0xc0, 0x00, 0x36, 0x02, 0x00, 0x41, 0x28, 0x41,
    0x7f, 0x36, 0x02, 0x00, 0x20, 0x00, 0x41, 0x20, 0x41, 0x01, 0x41, 0x28, 0x10, 0x00, 0x0b,
});

/// WASI preview 1's errno for a descriptor the guest does not have.
inline constexpr auto WasiErrnoBadf = uint32_t { 8 };

/// What the instance cases run: calls `ping`, adds, stores, grows its memory, recurses, spins and
/// prints. `ping-then-store` calls `ping(42)`, then stores 1 at address 0; `grow` traps if its memory
/// refuses to grow by 4 pages; `print` writes "hello" (at address 16) to standard output.
///
///     (module
///       (import "contract:test/host@0" "ping" (func $ping (param i32)))
///       (import "wasi_snapshot_preview1" "fd_write" (func $fdWrite (param i32 i32 i32 i32) (result i32)))
///       (memory (export "memory") 1)
///       (data (i32.const 16) "hello")
///       (func (export "add") (param i32 i32) (result i32) (i32.add (local.get 0) (local.get 1)))
///       (func (export "ping-then-store") (call $ping (i32.const 42)) (i32.store (i32.const 0) (i32.const
///       1))) (func (export "ping-then-add") (param i32 i32) (result i32)
///         (call $ping (i32.const 42)) (i32.add (local.get 0) (local.get 1)))
///       (func (export "grow") (if (i32.eq (memory.grow (i32.const 4)) (i32.const -1)) (then unreachable)))
///       (func $recurse (export "recurse") (call $recurse))
///       (func (export "spin") (loop (br 0)))
///       (func (export "print") (result i32)
///         (i32.store (i32.const 32) (i32.const 16))
///         (i32.store (i32.const 36) (i32.const 5))
///         (call $fdWrite (i32.const 1) (i32.const 32) (i32.const 1) (i32.const 40))))
inline constexpr auto InstanceModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1a, 0x05, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x04,
    0x7f, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x60, 0x00,
    0x01, 0x7f, 0x02, 0x3f, 0x02, 0x14, 0x63, 0x6f, 0x6e, 0x74, 0x72, 0x61, 0x63, 0x74, 0x3a, 0x74, 0x65,
    0x73, 0x74, 0x2f, 0x68, 0x6f, 0x73, 0x74, 0x40, 0x30, 0x04, 0x70, 0x69, 0x6e, 0x67, 0x00, 0x00, 0x16,
    0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65,
    0x76, 0x69, 0x65, 0x77, 0x31, 0x08, 0x66, 0x64, 0x5f, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x01, 0x03,
    0x08, 0x07, 0x02, 0x03, 0x02, 0x03, 0x03, 0x03, 0x04, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x52, 0x08,
    0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x03, 0x61, 0x64, 0x64, 0x00, 0x02, 0x0f, 0x70,
    0x69, 0x6e, 0x67, 0x2d, 0x74, 0x68, 0x65, 0x6e, 0x2d, 0x73, 0x74, 0x6f, 0x72, 0x65, 0x00, 0x03, 0x0d,
    0x70, 0x69, 0x6e, 0x67, 0x2d, 0x74, 0x68, 0x65, 0x6e, 0x2d, 0x61, 0x64, 0x64, 0x00, 0x04, 0x04, 0x67,
    0x72, 0x6f, 0x77, 0x00, 0x05, 0x07, 0x72, 0x65, 0x63, 0x75, 0x72, 0x73, 0x65, 0x00, 0x06, 0x04, 0x73,
    0x70, 0x69, 0x6e, 0x00, 0x07, 0x05, 0x70, 0x72, 0x69, 0x6e, 0x74, 0x00, 0x08, 0x0a, 0x59, 0x07, 0x07,
    0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b, 0x0d, 0x00, 0x41, 0x2a, 0x10, 0x00, 0x41, 0x00, 0x41, 0x01,
    0x36, 0x02, 0x00, 0x0b, 0x0b, 0x00, 0x41, 0x2a, 0x10, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b, 0x0d,
    0x00, 0x41, 0x04, 0x40, 0x00, 0x41, 0x7f, 0x46, 0x04, 0x40, 0x00, 0x0b, 0x0b, 0x04, 0x00, 0x10, 0x06,
    0x0b, 0x07, 0x00, 0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x1a, 0x00, 0x41, 0x20, 0x41, 0x10, 0x36, 0x02,
    0x00, 0x41, 0x24, 0x41, 0x05, 0x36, 0x02, 0x00, 0x41, 0x01, 0x41, 0x20, 0x41, 0x01, 0x41, 0x28, 0x10,
    0x01, 0x0b, 0x0b, 0x0b, 0x01, 0x00, 0x41, 0x10, 0x0b, 0x05, 0x68, 0x65, 0x6c, 0x6c, 0x6f,
});

/// Defines a memory of one page and exports nothing: no export shows its size.
///
///     (module (memory 1))
inline constexpr auto UnexportedMemoryModule = std::to_array<uint8_t>({
    0x00,
    0x61,
    0x73,
    0x6d,
    0x01,
    0x00,
    0x00,
    0x00,
    0x05,
    0x03,
    0x01,
    0x00,
    0x01,
});

/// What the nested-call case runs: `fail` calls `ping(1)`; `absorb` calls `ping(0)`, then returns 7;
/// `absorb-then-trap` calls `ping(0)`, then traps on its own.
///
///     (module
///       (import "contract:test/host@0" "ping" (func $ping (param i32)))
///       (func (export "fail") (call $ping (i32.const 1)))
///       (func (export "absorb") (result i32) (call $ping (i32.const 0)) (i32.const 7))
///       (func (export "absorb-then-trap") (call $ping (i32.const 0)) unreachable))
inline constexpr auto NestedCallModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x03, 0x60, 0x01, 0x7f, 0x00, 0x60,
    0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x1d, 0x01, 0x14, 0x63, 0x6f, 0x6e, 0x74, 0x72, 0x61,
    0x63, 0x74, 0x3a, 0x74, 0x65, 0x73, 0x74, 0x2f, 0x68, 0x6f, 0x73, 0x74, 0x40, 0x30, 0x04, 0x70,
    0x69, 0x6e, 0x67, 0x00, 0x00, 0x03, 0x04, 0x03, 0x01, 0x02, 0x01, 0x07, 0x24, 0x03, 0x04, 0x66,
    0x61, 0x69, 0x6c, 0x00, 0x01, 0x06, 0x61, 0x62, 0x73, 0x6f, 0x72, 0x62, 0x00, 0x02, 0x10, 0x61,
    0x62, 0x73, 0x6f, 0x72, 0x62, 0x2d, 0x74, 0x68, 0x65, 0x6e, 0x2d, 0x74, 0x72, 0x61, 0x70, 0x00,
    0x03, 0x0a, 0x19, 0x03, 0x06, 0x00, 0x41, 0x01, 0x10, 0x00, 0x0b, 0x08, 0x00, 0x41, 0x00, 0x10,
    0x00, 0x41, 0x07, 0x0b, 0x07, 0x00, 0x41, 0x00, 0x10, 0x00, 0x00, 0x0b, 0x00, 0x0e, 0x04, 0x6e,
    0x61, 0x6d, 0x65, 0x01, 0x07, 0x01, 0x00, 0x04, 0x70, 0x69, 0x6e, 0x67,
});

/// What the growth case of the nested-call case runs: `fail` calls `ping(1)`; `grow-absorb-then-trap`
/// grows its memory by 4 pages, ignoring a refusal, then calls `ping(0)`, then traps on its own.
///
///     (module
///       (import "contract:test/host@0" "ping" (func (param i32)))
///       (memory (export "memory") 1)
///       (func (export "fail") (call 0 (i32.const 1)))
///       (func (export "grow-absorb-then-trap")
///         (drop (memory.grow (i32.const 4))) (call 0 (i32.const 0)) unreachable))
inline constexpr auto GrowThenNestedCallModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60, 0x01, 0x7f, 0x00, 0x60,
    0x00, 0x00, 0x02, 0x1d, 0x01, 0x14, 0x63, 0x6f, 0x6e, 0x74, 0x72, 0x61, 0x63, 0x74, 0x3a, 0x74,
    0x65, 0x73, 0x74, 0x2f, 0x68, 0x6f, 0x73, 0x74, 0x40, 0x30, 0x04, 0x70, 0x69, 0x6e, 0x67, 0x00,
    0x00, 0x03, 0x03, 0x02, 0x01, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x29, 0x03, 0x06, 0x6d,
    0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x04, 0x66, 0x61, 0x69, 0x6c, 0x00, 0x01, 0x15, 0x67,
    0x72, 0x6f, 0x77, 0x2d, 0x61, 0x62, 0x73, 0x6f, 0x72, 0x62, 0x2d, 0x74, 0x68, 0x65, 0x6e, 0x2d,
    0x74, 0x72, 0x61, 0x70, 0x00, 0x02, 0x0a, 0x15, 0x02, 0x06, 0x00, 0x41, 0x01, 0x10, 0x00, 0x0b,
    0x0c, 0x00, 0x41, 0x04, 0x40, 0x00, 0x1a, 0x41, 0x00, 0x10, 0x00, 0x00, 0x0b,
});

/// Passes its two parameters on to the two-parameter host function, in order.
///
///     (module
///       (import "contract:test/host@0" "pair" (func $pair (param i32 i32)))
///       (memory (export "memory") 1)
///       (func (export "pair") (param i32 i32) (call $pair (local.get 0) (local.get 1))))
inline constexpr auto PairModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60, 0x02, 0x7f, 0x7f,
    0x00, 0x02, 0x1d, 0x01, 0x14, 0x63, 0x6f, 0x6e, 0x74, 0x72, 0x61, 0x63, 0x74, 0x3a, 0x74,
    0x65, 0x73, 0x74, 0x2f, 0x68, 0x6f, 0x73, 0x74, 0x40, 0x30, 0x04, 0x70, 0x61, 0x69, 0x72,
    0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x11, 0x02, 0x06,
    0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x04, 0x70, 0x61, 0x69, 0x72, 0x00, 0x01,
    0x0a, 0x0a, 0x01, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x00, 0x0b,
});

/// Defines a table of 40 elements without a maximum, more than half of Limits' table cap: an engine that
/// caps such a table at twice its initial size would let it grow past the cap. `grow` returns what
/// `table.grow` does: the old size, or -1.
///
///     (module
///       (table 40 funcref)
///       (func (export "grow") (param i32) (result i32) (table.grow 0 (ref.null func) (local.get 0)))
///       (func (export "size") (result i32) (table.size 0)))
inline constexpr auto TableModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60,
    0x00, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00, 0x01, 0x04, 0x04, 0x01, 0x70, 0x00, 0x28, 0x07, 0x0f, 0x02,
    0x04, 0x67, 0x72, 0x6f, 0x77, 0x00, 0x00, 0x04, 0x73, 0x69, 0x7a, 0x65, 0x00, 0x01, 0x0a, 0x11, 0x02,
    0x09, 0x00, 0xd0, 0x70, 0x20, 0x00, 0xfc, 0x0f, 0x00, 0x0b, 0x05, 0x00, 0xfc, 0x10, 0x00, 0x0b,
});

/// Defines a table one element larger than Limits' table cap.
///
///     (module (table 65 funcref))
inline constexpr auto OversizedTableModule = std::to_array<uint8_t>({
    0x00,
    0x61,
    0x73,
    0x6d,
    0x01,
    0x00,
    0x00,
    0x00,
    0x04,
    0x04,
    0x01,
    0x70,
    0x00,
    0x41,
});

/// Defines one table, of two elements and without a maximum, and then a byte the table section's size
/// covers but no table does.
///
///     table section: 04 05 | 01 (one table) | 70 00 02 (funcref, no maximum, 2) | ff
inline constexpr auto TrailingBytesTableModule = std::to_array<uint8_t>(
    { 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x04, 0x05, 0x01, 0x70, 0x00, 0x02, 0xff });

/// Defines one table more than MaxTables.
///
///     (module (table 1 funcref) (table 1 funcref))
inline constexpr auto TwoTablesModule = std::to_array<uint8_t>({
    0x00,
    0x61,
    0x73,
    0x6d,
    0x01,
    0x00,
    0x00,
    0x00,
    0x04,
    0x07,
    0x02,
    0x70,
    0x00,
    0x01,
    0x70,
    0x00,
    0x01,
});

/// Exports a function over i64s beside one over i32s.
///
///     (module
///       (func (export "wide") (param i64) (result i64) (local.get 0))
///       (func (export "narrow") (param i32) (result i32) (local.get 0)))
inline constexpr auto WideExportModule = std::to_array<uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x02, 0x60, 0x01, 0x7e, 0x01,
    0x7e, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00, 0x01, 0x07, 0x11, 0x02, 0x04,
    0x77, 0x69, 0x64, 0x65, 0x00, 0x00, 0x06, 0x6e, 0x61, 0x72, 0x72, 0x6f, 0x77, 0x00, 0x01,
    0x0a, 0x0b, 0x02, 0x04, 0x00, 0x20, 0x00, 0x0b, 0x04, 0x00, 0x20, 0x00, 0x0b,
});

/// The WebAssembly page size, in bytes.
inline constexpr auto PageBytes = uint32_t { 64 } * 1024;

/// One host function call, as a RecordingHostContext saw it.
struct HostCall
{
    std::size_t functionIndex = 0;   ///< The host function's index in the runtime's table.
    std::vector<uint32_t> arguments; ///< Its flat arguments.
    std::thread::id thread;          ///< The thread it ran on.

    /// @return Whether both calls are the same.
    bool operator==(HostCall const&) const = default;
};

/// A host context recording every host function call made through it, each answered as constructed.
class RecordingHostContext final: public IHostContext
{
  public:
    /// @param answer What every host function call returns.
    explicit RecordingHostContext(std::expected<void, ExtensionError> const& answer = {}) noexcept:
        _answer { answer }
    {
    }

    [[nodiscard]] std::expected<void, ExtensionError> callHost(
        std::size_t functionIndex, std::span<uint32_t const> arguments) noexcept override
    {
        _calls.push_back(HostCall { .functionIndex = functionIndex,
                                    .arguments = { arguments.begin(), arguments.end() },
                                    .thread = std::this_thread::get_id() });
        return _answer;
    }

    /// @return The calls made so far, in order.
    [[nodiscard]] std::vector<HostCall> const& calls() const noexcept { return _calls; }

  private:
    std::expected<void, ExtensionError> _answer;
    std::vector<HostCall> _calls;
};

/// A host context for NestedCallModule: `ping(0)` calls the instance's `fail` back and absorbs its
/// failure, as a host function may when it can do without what it asked the guest for; `ping` with any
/// other argument fails.
class AbsorbingHostContext final: public IHostContext
{
  public:
    /// Names the instance `ping(0)` calls back into: the instance is created with this context, so the
    /// two are wired after both exist.
    /// @param instance The instance; outlives every call made through this context.
    void attach(IWasmInstance& instance) noexcept { _instance = &instance; }

    [[nodiscard]] std::expected<void, ExtensionError> callHost(
        std::size_t /*functionIndex*/, std::span<uint32_t const> arguments) noexcept override
    {
        if (arguments.front() != 0)
            return std::unexpected(ExtensionError::PermissionDenied);
        if (auto const fail = _instance->function("fail"))
            _nested = _instance->call(*fail, {});
        return {};
    }

    /// @return What the latest call back into the instance returned; nothing before the first.
    [[nodiscard]] std::optional<std::expected<void, CallFailure>> const& nested() const noexcept
    {
        return _nested;
    }

  private:
    IWasmInstance* _instance = nullptr;
    std::optional<std::expected<void, CallFailure>> _nested;
};

/// Runs @p body on a thread of its own and hands back what it returned. Catch2's assertions are not
/// thread-safe: the thread records, the test thread checks.
template <typename Body>
[[nodiscard]] auto onFreshThread(Body const& body)
{
    auto result = std::optional<decltype(body())> {};
    auto worker = std::jthread([&] { result.emplace(body()); });
    worker.join();
    return std::move(*result);
}

/// Runs @p body on a thread of its own, prepared by @p backend, and hands back what it returned.
/// @return What @p body returned; nothing if the thread could not be prepared.
template <typename Body>
[[nodiscard]] auto onPreparedThread(IWasmBackend& backend, Body const& body)
{
    return onFreshThread([&]() -> std::optional<decltype(body())> {
        auto const guard = backend.enterThread();
        if (!guard)
            return std::nullopt;
        return body();
    });
}

/// @return A runtime of @p backend, created with the contract's host functions and @p limits.
[[nodiscard]] inline std::shared_ptr<IWasmRuntime> createRuntime(IWasmBackend& backend,
                                                                 RuntimeLimits limits = Limits)
{
    auto runtime = backend.createRuntime(limits, HostFunctions);
    REQUIRE(runtime.has_value());
    return std::move(*runtime);
}

/// @return A guard preparing the calling thread, which @p backend must grant.
[[nodiscard]] inline std::unique_ptr<IThreadGuard> enterThread(IWasmBackend& backend)
{
    auto guard = backend.enterThread();
    REQUIRE(guard.has_value());
    return std::move(*guard);
}

/// @return @p module instantiated with @p context, which must succeed.
[[nodiscard]] inline std::unique_ptr<IWasmInstance> instantiate(IWasmModule& module, IHostContext& context)
{
    auto instance = module.instantiate(context);
    REQUIRE(instance.has_value());
    return std::move(*instance);
}

/// @return The function export of @p instance named @p name, which must be there.
[[nodiscard]] inline ExportFunction functionOf(IWasmInstance const& instance, std::string_view name)
{
    auto const function = instance.function(name);
    REQUIRE(function.has_value());
    return *function;
}

/// @return The 32-bit little-endian word at @p address of @p instance's memory, which must be there.
[[nodiscard]] inline uint32_t wordAt(IWasmInstance& instance, uint32_t address)
{
    auto const view = instance.memory(address, 4);
    REQUIRE(view.has_value());
    auto word = uint32_t { 0 };
    for (auto const [index, byte]: core::views::enumerate(*view))
        word |= std::to_integer<uint32_t>(byte) << (static_cast<uint32_t>(index) * 8);
    return word;
}

/// @return @p bytes loaded on @p runtime, which must accept them.
template <std::size_t N>
[[nodiscard]] std::shared_ptr<IWasmModule> load(IWasmRuntime& runtime, std::array<uint8_t, N> const& bytes)
{
    auto module = runtime.load(ModuleIdentity {}, vtextension::testing::toModule(bytes));
    REQUIRE(module.has_value());
    return std::move(*module);
}

/// @return The import of @p module named @p moduleName : @p name, which must be there.
[[nodiscard]] inline ImportDescription const& importOf(IWasmModule const& module,
                                                       std::string_view moduleName,
                                                       std::string_view name)
{
    auto const imports = module.imports();
    auto const entry = std::ranges::find_if(imports, [&](ImportDescription const& import) {
        return import.module == moduleName && import.name == name;
    });
    REQUIRE(entry != imports.end());
    return *entry;
}

/// @return The export of @p module named @p name, which must be there.
[[nodiscard]] inline ExportDescription const& exportOf(IWasmModule const& module, std::string_view name)
{
    auto const exports = module.exports();
    auto const entry = std::ranges::find(exports, name, &ExportDescription::name);
    REQUIRE(entry != exports.end());
    return *entry;
}

/// Enters a thread guard on the calling thread and checks that it prepares the thread.
/// @return Nothing if the thread is prepared while the guard is held; otherwise why not.
[[nodiscard]] inline std::expected<void, ExtensionError> enterAndCheck(IWasmBackend& backend)
{
    auto const guard = backend.enterThread();
    if (!guard)
        return std::unexpected(guard.error());
    if (!backend.isCurrentThreadPrepared())
        return std::unexpected(ExtensionError::RuntimeUnavailable);
    return {};
}

/// Bytes that are no module are refused.
template <typename T>
void loadRejectsNonModule()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const loaded = runtime->load(ModuleIdentity {}, { std::byte { 1 }, std::byte { 2 } });
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error() == ExtensionError::InvalidComponent);
}

/// Loads each of FeatureModules whose feature is @p state in EngineFeatures, each in a section of its own
/// named after the feature, and checks that it is accepted if the feature is On, refused if Off.
template <typename T>
void checkFeatureModules(FeatureState state)
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    for (auto const& [feature, bytes]: FeatureModules)
    {
        auto const& row = featureRow(feature);
        if (row.state != state)
            continue;
        DYNAMIC_SECTION(row.name)
        {
            INFO("feature: " << row.name);
            auto const module = std::as_bytes(bytes);
            auto const loaded = runtime->load(ModuleIdentity {}, { module.begin(), module.end() });
            if (state == FeatureState::On)
                CHECK(loaded.has_value());
            else
            {
                REQUIRE_FALSE(loaded.has_value());
                CHECK(loaded.error() == ExtensionError::InvalidComponent);
            }
        }
    }
}

/// A module using a feature extensions may not use is refused.
template <typename T>
void refusesDisabledFeatures()
{
    checkFeatureModules<T>(FeatureState::Off);
}

/// A module using a feature extensions may use is accepted.
template <typename T>
void acceptsEnabledFeatures()
{
    checkFeatureModules<T>(FeatureState::On);
}

/// A module's imports and exports are described as declared, with what the runtime provides.
template <typename T>
void describesImportsAndExports()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const module = load(*runtime, DescribedModule);

    CHECK(module->imports().size() == 2);
    auto const& ping = importOf(*module, HostModule, "ping");
    CHECK(ping.kind == ExternKind::Function);
    CHECK(ping.signature == FunctionSignature { .parameters = { ValueType::I32 }, .results = {} });
    CHECK(ping.linkage == Linkage::Satisfied);
    auto const& fdWrite = importOf(*module, WasiModule, "fd_write");
    CHECK(fdWrite.kind == ExternKind::Function);
    CHECK(fdWrite.signature
          == FunctionSignature {
              .parameters = { ValueType::I32, ValueType::I32, ValueType::I32, ValueType::I32 },
              .results = { ValueType::I32 } });
    CHECK(fdWrite.linkage == Linkage::Satisfied);

    CHECK(module->exports().size() == 2);
    auto const& memory = exportOf(*module, "memory");
    CHECK(memory.kind == ExternKind::Memory);
    CHECK(memory.initialPages == 1);
    auto const& add = exportOf(*module, "add");
    CHECK(add.kind == ExternKind::Function);
    CHECK(add.signature
          == FunctionSignature { .parameters = { ValueType::I32, ValueType::I32 },
                                 .results = { ValueType::I32 } });
}

/// An import nothing provides is described as unsatisfied at load time; the load itself succeeds.
template <typename T>
void unknownImportIsUnsatisfied()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const module = load(*runtime, UnknownImportModule);
    CHECK(importOf(*module, "nowhere", "f").linkage == Linkage::Unsatisfied);
}

/// A host function imported with another signature than it is provided with is unsatisfied, rather
/// than linked and then trapping when called.
template <typename T>
void wrongSignatureImportIsUnsatisfied()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const module = load(*runtime, WrongSignatureModule);
    auto const& ping = importOf(*module, HostModule, "ping");
    CHECK(ping.signature
          == FunctionSignature { .parameters = { ValueType::I32, ValueType::I32 }, .results = {} });
    CHECK(ping.linkage == Linkage::Unsatisfied);
}

/// An allowed WASI function imported with another signature than preview 1 gives it is unsatisfied,
/// rather than linked and then reading its arguments wrongly.
template <typename T>
void wrongSignatureWasiIsUnsatisfied()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const module = load(*runtime, WrongSignatureWasiModule);
    CHECK(importOf(*module, WasiModule, "fd_seek").linkage == Linkage::Unsatisfied);
}

/// Every WASI preview 1 function the extension host allows is provided.
template <typename T>
void allowListedWasiIsSatisfied()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const module = load(*runtime, AllowedWasiModule);
    CHECK(module->imports().size() == AllowedWasiFunctions.size());
    for (auto const name: AllowedWasiFunctions)
    {
        INFO("WASI function " << name);
        CHECK(importOf(*module, WasiModule, name).linkage == Linkage::Satisfied);
    }
}

/// With no runtime alive there is nothing to prepare a thread for; with one, a guard prepares it.
template <typename T>
void threadGuardNeedsARuntime()
{
    auto const backend = T::make();
    auto const refused = onFreshThread([&] { return enterAndCheck(*backend); });
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == ExtensionError::RuntimeUnavailable);

    auto const runtime = createRuntime(*backend);
    CHECK(onFreshThread([&] { return enterAndCheck(*backend); }).has_value());
}

/// Guards nest: ending an inner one leaves the thread prepared.
template <typename T>
void threadGuardNests()
{
    struct Report
    {
        bool outerEntered = false;
        bool innerEntered = false;
        bool preparedAfterInner = false;
    };

    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const report = onFreshThread([&] {
        auto result = Report {};
        auto const outer = backend->enterThread();
        result.outerEntered = outer.has_value();
        {
            auto const inner = backend->enterThread();
            result.innerEntered = inner.has_value();
        }
        result.preparedAfterInner = backend->isCurrentThreadPrepared();
        return result;
    });
    CHECK(report.outerEntered);
    CHECK(report.innerEntered);
    CHECK(report.preparedAfterInner);
}

/// A guard entered for one bring-up of the engine does not prepare its thread for the next.
template <typename T>
void generationFollowsBringUp()
{
    struct Report
    {
        std::optional<uint64_t> enteredGeneration;
        bool preparedAfterBringUp = true;
    };

    auto const backend = T::make();
    auto runtime = createRuntime(*backend);
    auto const firstGeneration = backend->runtimeGeneration();

    // The promise that resumes the worker is declared after the jthread, so that on any way out (a
    // throw included) it is destroyed first: that wakes the worker, as a broken promise, before the
    // jthread joins it, rather than leaving the join waiting for a bring-up that never comes.
    auto entered = std::promise<void> {};
    auto enteredFuture = entered.get_future();
    auto resumeLater = std::promise<void> {};
    auto report = Report {};
    auto worker = std::jthread([&, resume = resumeLater.get_future()] {
        auto const guard = backend->enterThread();
        if (guard)
            report.enteredGeneration = (*guard)->generation();
        entered.set_value();
        resume.wait();
        report.preparedAfterBringUp = backend->isCurrentThreadPrepared();
    });
    auto broughtUpAgain = std::move(resumeLater);
    enteredFuture.wait();
    runtime.reset();
    auto broughtUp = backend->createRuntime(Limits, HostFunctions);
    auto const secondGeneration = backend->runtimeGeneration();
    broughtUpAgain.set_value();
    worker.join();

    REQUIRE(broughtUp.has_value());
    CHECK(report.enteredGeneration == firstGeneration);
    CHECK(secondGeneration > firstGeneration);
    CHECK_FALSE(report.preparedAfterBringUp);
}

/// All backends of one kind behave as one.
template <typename T>
void twoBackendsAgree()
{
    struct Report
    {
        bool preparedViaOther = false;
        uint64_t generation = 0;
        uint64_t otherGeneration = 0;
    };

    auto const backend = T::make();
    auto const other = T::make();
    auto const runtime = createRuntime(*backend);
    auto const report = onFreshThread([&] {
        auto const guard = backend->enterThread();
        return Report { .preparedViaOther = guard.has_value() && other->isCurrentThreadPrepared(),
                        .generation = backend->runtimeGeneration(),
                        .otherGeneration = other->runtimeGeneration() };
    });
    CHECK(report.preparedViaOther);
    CHECK(report.generation == report.otherGeneration);
}

/// A module loaded on one prepared thread is used on another.
template <typename T>
void moduleCrossesThreads()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const loaded = onFreshThread([&]() -> std::expected<std::shared_ptr<IWasmModule>, ExtensionError> {
        auto const guard = backend->enterThread();
        if (!guard)
            return std::unexpected(guard.error());
        return runtime->load(ModuleIdentity {}, vtextension::testing::toModule(DescribedModule));
    });
    REQUIRE(loaded.has_value());
    auto const& module = *loaded;
    CHECK(module->imports().size() == 2);
    CHECK(exportOf(*module, "add").kind == ExternKind::Function);
}

/// An instance's function export is called with its parameters and hands back its results.
template <typename T>
void callsExport()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, InstanceModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);

    CHECK_FALSE(instance->function("nothing").has_value());
    CHECK_FALSE(instance->function("memory").has_value());
    auto argv = std::array<uint32_t, 2> { 2, 3 };
    REQUIRE(instance->call(functionOf(*instance, "add"), argv).has_value());
    CHECK(argv[0] == 5);
    CHECK(context.calls().empty());
}

/// A WASI reactor's `_initialize` has not run when instantiate() returns: it is the caller's to call, by
/// that name, and it then runs exactly once -- however the name's length is encoded.
template <typename T>
void instantiateLeavesReactorToCaller()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const check = [&](std::string_view description, auto const& bytes) {
        INFO(description);
        auto const module = load(*runtime, bytes);
        // The module shows it by its own name, whatever name the backend runs it by.
        CHECK(exportOf(*module, "_initialize").kind == ExternKind::Function);
        auto context = RecordingHostContext {};
        auto const instance = instantiate(*module, context);

        auto count = std::array<uint32_t, 1> {};
        REQUIRE(instance->call(functionOf(*instance, "initializations"), count).has_value());
        CHECK(count[0] == 0);
        auto none = std::array<uint32_t, 0> {};
        REQUIRE(instance->call(functionOf(*instance, "_initialize"), none).has_value());
        REQUIRE(instance->call(functionOf(*instance, "initializations"), count).has_value());
        CHECK(count[0] == 1);
        auto argv = std::array<uint32_t, 2> { 0, 0 };
        CHECK(instance->call(functionOf(*instance, "load"), argv).has_value());
    };
    check("a one-byte name length", vtextension::testing::WasiReactorModule);
    check("a five-byte name length", vtextension::testing::WasiReactorPaddedNameModule);
}

/// A memory view lies inside the memory, or there is none.
template <typename T>
void memoryViewIsBoundsChecked()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, InstanceModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);

    auto const whole = instance->memory(0, PageBytes);
    REQUIRE(whole.has_value());
    CHECK(whole->size() == PageBytes);
    auto const hello = instance->memory(16, 5);
    REQUIRE(hello.has_value());
    CHECK(std::ranges::equal(*hello, std::string_view { "hello" }, [](std::byte byte, char c) {
        return std::to_integer<char>(byte) == c;
    }));
    CHECK(instance->memory(PageBytes - 1, 2).error() == MemoryFailure::OutOfBounds);
    CHECK(instance->memory(0xFFFFFFF0, 32).error() == MemoryFailure::OutOfBounds);
    auto const empty = instance->memory(70000, 0);
    REQUIRE(empty.has_value());
    CHECK(empty->empty());
}

/// A host function call reaches the instance's context, with its index and arguments, synchronously
/// on the calling thread; the guest carries on after it.
template <typename T>
void hostCallbackReceivesArguments()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, InstanceModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);

    CHECK(instance->call(functionOf(*instance, "ping-then-store"), {}).has_value());
    CHECK(context.calls()
          == std::vector {
              HostCall { .functionIndex = 0, .arguments = { 42 }, .thread = std::this_thread::get_id() } });
    CHECK(wordAt(*instance, 0) == 1);
}

/// A host function taking several parameters receives them in the order the guest passed them, under
/// its own index in the runtime's table.
template <typename T>
void hostCallbackReceivesArgumentsInOrder()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, PairModule);
    CHECK(importOf(*module, HostModule, "pair").linkage == Linkage::Satisfied);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);

    auto argv = std::array<uint32_t, 2> { 7, 9 };
    CHECK(instance->call(functionOf(*instance, "pair"), argv).has_value());
    CHECK(context.calls()
          == std::vector {
              HostCall { .functionIndex = 1, .arguments = { 7, 9 }, .thread = std::this_thread::get_id() } });
}

/// A host function that fails stops the guest: the call fails as a host failure, and nothing the
/// guest would have done after the host call happens.
template <typename T>
void hostCallbackErrorFails()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, InstanceModule);
    auto context = RecordingHostContext { std::unexpected(ExtensionError::PermissionDenied) };
    auto const instance = instantiate(*module, context);

    auto const called = instance->call(functionOf(*instance, "ping-then-store"), {});
    REQUIRE_FALSE(called.has_value());
    CHECK(called.error() == CallFailure::HostFailure);
    CHECK(context.calls().size() == 1);
    CHECK(wordAt(*instance, 0) == 0);
}

/// A host function's failure fails the call it was made from, and no other: a host function that called
/// back into its instance and absorbed that call's failure leaves the outer call to end as the guest
/// makes it end, returning or trapping on its own.
template <typename T>
void nestedHostFailureStaysNested()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, NestedCallModule);
    auto context = AbsorbingHostContext {};
    auto const instance = instantiate(*module, context);
    context.attach(*instance);
    auto const nestedFailure = std::expected<void, CallFailure> { std::unexpected(CallFailure::HostFailure) };

    auto const trapped = instance->call(functionOf(*instance, "absorb-then-trap"), {});
    CHECK(context.nested() == nestedFailure);
    REQUIRE_FALSE(trapped.has_value());
    CHECK(trapped.error() == CallFailure::Trap);

    auto result = std::array<uint32_t, 1> {};
    auto const returned = instance->call(functionOf(*instance, "absorb"), result);
    CHECK(context.nested() == nestedFailure);
    REQUIRE(returned.has_value());
    CHECK(result[0] == 7);
}

/// What a call recorded before a host function called back into its instance is still its own once that
/// nested call returned: a refused growth, then an absorbed nested failure, then the guest's own trap
/// fails the call as the refused growth, where the backend reports one.
template <typename T>
void nestedCallKeepsTheOuterRecord()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend,
                                       RuntimeLimits { .memoryBytes = std::size_t { 2 } * PageBytes,
                                                       .stackBytes = Limits.stackBytes,
                                                       .tableElements = Limits.tableElements });
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, GrowThenNestedCallModule);
    auto context = AbsorbingHostContext {};
    auto const instance = instantiate(*module, context);
    context.attach(*instance);

    auto const called = instance->call(functionOf(*instance, "grow-absorb-then-trap"), {});
    CHECK(context.nested() == std::expected<void, CallFailure> { std::unexpected(CallFailure::HostFailure) });
    REQUIRE_FALSE(called.has_value());
    auto const expected = backend->capabilities().memoryGrowth == MemoryGrowthReporting::Reported
                              ? CallFailure::MemoryGrowthRefused
                              : CallFailure::Trap;
    CHECK(called.error() == expected);
}

/// Which of two runtimes alive at once goes first.
enum class FirstToGo : uint8_t
{
    Older, ///< The one created first.
    Newer, ///< The one created second.
};

/// Two runtimes with the same host functions are alive at once, and @p firstToGo goes: what was loaded
/// on the other keeps linking and calling.
template <typename T>
void survivorKeepsHostImports(FirstToGo firstToGo)
{
    auto const backend = T::make();
    auto older = createRuntime(*backend);
    auto newer = createRuntime(*backend);
    auto& gone = firstToGo == FirstToGo::Older ? older : newer;
    auto const& survivor = firstToGo == FirstToGo::Older ? newer : older;
    auto const guard = enterThread(*backend);
    auto const module = load(*survivor, InstanceModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);

    gone.reset();

    CHECK(instance->call(functionOf(*instance, "ping-then-store"), {}).has_value());
    REQUIRE(context.calls().size() == 1);
    CHECK(context.calls().front().functionIndex == 0);
    CHECK(context.calls().front().arguments == std::vector<uint32_t> { 42 });
    auto const later = load(*survivor, InstanceModule);
    CHECK(importOf(*later, HostModule, "ping").linkage == Linkage::Satisfied);
}

/// Two runtimes with the same host functions are alive at once, and the older one goes: the newer
/// one's host imports keep linking and calling.
template <typename T>
void twoRuntimesShareHostImports()
{
    survivorKeepsHostImports<T>(FirstToGo::Older);
}

/// Two runtimes with the same host functions are alive at once, and the newer one goes: what was
/// loaded on the older one keeps linking and calling.
template <typename T>
void olderRuntimeOutlivesNewer()
{
    survivorKeepsHostImports<T>(FirstToGo::Newer);
}

/// Memory refuses to grow past the runtime's cap, and the guest's trap fails the call.
template <typename T>
void memoryCapRefusesGrowth()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend,
                                       RuntimeLimits { .memoryBytes = std::size_t { 2 } * PageBytes,
                                                       .stackBytes = Limits.stackBytes,
                                                       .tableElements = Limits.tableElements });
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, InstanceModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);

    auto const called = instance->call(functionOf(*instance, "grow"), {});
    REQUIRE_FALSE(called.has_value());
    auto const expected = backend->capabilities().memoryGrowth == MemoryGrowthReporting::Reported
                              ? CallFailure::MemoryGrowthRefused
                              : CallFailure::Trap;
    CHECK(called.error() == expected);
    CHECK(instance->memory(0, 2 * PageBytes).error() == MemoryFailure::OutOfBounds);
}

/// A memory that grew is seen at its new size: what the guest stores in the page it grew, memory() reads.
template <typename T>
void grownMemoryIsVisible()
{
    constexpr auto Address = uint32_t { 65540 };
    constexpr auto Value = uint32_t { 0xC0DE };
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, GrowModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);
    CHECK(instance->memory(Address, 4).error() == MemoryFailure::OutOfBounds);

    auto grown = std::array<uint32_t, 1> { 1 };
    REQUIRE(instance->call(functionOf(*instance, "grow"), grown).has_value());
    CHECK(grown[0] == 1);
    auto stored = std::array<uint32_t, 2> { Address, Value };
    REQUIRE(instance->call(functionOf(*instance, "store"), stored).has_value());
    CHECK(wordAt(*instance, Address) == Value);
}

/// A call that trapped leaves its instance callable: the next call runs as if none had failed.
template <typename T>
void callAfterTrapRuns()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend,
                                       RuntimeLimits { .memoryBytes = std::size_t { 2 } * PageBytes,
                                                       .stackBytes = Limits.stackBytes,
                                                       .tableElements = Limits.tableElements });
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, InstanceModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);
    REQUIRE_FALSE(instance->call(functionOf(*instance, "grow"), {}).has_value());

    auto argv = std::array<uint32_t, 2> { 2, 3 };
    REQUIRE(instance->call(functionOf(*instance, "add"), argv).has_value());
    CHECK(argv[0] == 5);
}

/// A memory whose initial size exceeds the runtime's cap is not instantiated.
template <typename T>
void memoryCapRefusesInitialSize()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend,
                                       RuntimeLimits { .memoryBytes = PageBytes / 2,
                                                       .stackBytes = Limits.stackBytes,
                                                       .tableElements = Limits.tableElements });
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, InstanceModule);
    auto context = RecordingHostContext {};
    auto const instance = module->instantiate(context);
    REQUIRE_FALSE(instance.has_value());
    CHECK(instance.error() == ExtensionError::OutOfMemory);
}

/// A memory whose initial size exceeds the runtime's cap is not instantiated, though no export shows it.
template <typename T>
void memoryCapRefusesUnexportedInitialSize()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend,
                                       RuntimeLimits { .memoryBytes = PageBytes / 2,
                                                       .stackBytes = Limits.stackBytes,
                                                       .tableElements = Limits.tableElements });
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, UnexportedMemoryModule);
    auto context = RecordingHostContext {};
    auto const instance = module->instantiate(context);
    REQUIRE_FALSE(instance.has_value());
    CHECK(instance.error() == ExtensionError::OutOfMemory);
}

/// A table grows up to the runtime's cap and no further: `table.grow` past it returns -1, however far
/// past it asks, and the table keeps its size.
template <typename T>
void tableGrowthIsCapped()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, TableModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);
    auto const grow = functionOf(*instance, "grow");
    auto const refused = std::numeric_limits<uint32_t>::max();

    auto argv = std::array<uint32_t, 1> { Limits.tableElements - 40 };
    REQUIRE(instance->call(grow, argv).has_value());
    CHECK(argv[0] == 40);
    argv[0] = 1;
    REQUIRE(instance->call(grow, argv).has_value());
    CHECK(argv[0] == refused);
    argv[0] = refused;
    REQUIRE(instance->call(grow, argv).has_value());
    CHECK(argv[0] == refused);
    REQUIRE(instance->call(functionOf(*instance, "size"), argv).has_value());
    CHECK(argv[0] == Limits.tableElements);
}

/// A table whose initial size exceeds the runtime's cap is not instantiated.
template <typename T>
void tableInitialSizeIsCapped()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, OversizedTableModule);
    auto context = RecordingHostContext {};
    auto const instance = module->instantiate(context);
    REQUIRE_FALSE(instance.has_value());
    CHECK(instance.error() == ExtensionError::OutOfMemory);
}

/// A module defining more tables than MaxTables is not loaded.
template <typename T>
void tableCountIsCapped()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const module = runtime->load(ModuleIdentity {}, vtextension::testing::toModule(TwoTablesModule));
    REQUIRE_FALSE(module.has_value());
    CHECK(module.error() == ExtensionError::InvalidComponent);
}

/// A table section with bytes after its last table is not loaded, though the tables before them are
/// well-formed.
template <typename T>
void tableSectionWithTrailingBytesIsRefused()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const module =
        runtime->load(ModuleIdentity {}, vtextension::testing::toModule(TrailingBytesTableModule));
    REQUIRE_FALSE(module.has_value());
    CHECK(module.error() == ExtensionError::InvalidComponent);
}

/// A table cap above MaxTableElements creates no runtime.
template <typename T>
void tableCapAboveMaximumIsRefused()
{
    auto const backend = T::make();
    auto limits = Limits;
    limits.tableElements = MaxTableElements + 1;
    auto const runtime = backend->createRuntime(limits, HostFunctions);
    REQUIRE_FALSE(runtime.has_value());
    CHECK(runtime.error() == ExtensionError::RuntimeUnavailable);
}

/// Only a function export whose parameters and results are all i32 can be looked up; any other is not
/// offered (IWasmInstance::function).
template <typename T>
void onlyI32ExportsAreOffered()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, WideExportModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);

    CHECK_FALSE(instance->function("wide").has_value());
    auto argv = std::array<uint32_t, 1> { 42 };
    REQUIRE(instance->call(functionOf(*instance, "narrow"), argv).has_value());
    CHECK(argv[0] == 42);
}

/// Unbounded recursion runs into the stack cap and traps.
template <typename T>
void unboundedRecursionTraps()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, InstanceModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);

    auto const called = instance->call(functionOf(*instance, "recurse"), {});
    REQUIRE_FALSE(called.has_value());
    CHECK(called.error() == CallFailure::Trap);
}

/// An interrupt from another thread stops a call that would never return.
template <typename T>
void interruptStopsLoop()
{
    using namespace std::chrono_literals;

    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, InstanceModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);
    auto const spin = functionOf(*instance, "spin");

    auto const started = std::chrono::steady_clock::now();
    auto interrupter = std::jthread([&] {
        std::this_thread::sleep_for(50ms);
        instance->interrupt();
    });
    auto const called = instance->call(spin, {});
    auto const elapsed = std::chrono::steady_clock::now() - started;
    interrupter.join();

    REQUIRE_FALSE(called.has_value());
    CHECK(called.error() == CallFailure::Interrupted);
    CHECK(elapsed < 5s);
}

/// An interrupt with no call running is final: every later call fails without entering the guest.
template <typename T>
void interruptIsFinal()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, InstanceModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);
    auto const pingThenAdd = functionOf(*instance, "ping-then-add");

    instance->interrupt();

    for (auto const attempt: std::views::iota(0, 2))
    {
        INFO("attempt " << attempt);
        auto argv = std::array<uint32_t, 2> { 2, 3 };
        auto const called = instance->call(pingThenAdd, argv);
        REQUIRE_FALSE(called.has_value());
        CHECK(called.error() == CallFailure::Interrupted);
    }
    CHECK(context.calls().empty());
}

/// A module loaded on one prepared thread is instantiated on a second, and called on a third.
template <typename T>
void instanceCrossesThreads()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const loaded = onPreparedThread(*backend, [&] {
        return runtime->load(ModuleIdentity {}, vtextension::testing::toModule(DescribedModule));
    });
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->has_value());
    auto const& module = **loaded;

    auto context = RecordingHostContext {};
    auto created = onPreparedThread(*backend, [&] { return module->instantiate(context); });
    REQUIRE(created.has_value());
    REQUIRE(created->has_value());
    auto const instance = std::move(**created);

    auto const sum = onPreparedThread(*backend, [&]() -> std::expected<uint32_t, CallFailure> {
        auto const add = instance->function("add");
        if (!add)
            return std::unexpected(CallFailure::Trap);
        auto argv = std::array<uint32_t, 2> { 2, 3 };
        return instance->call(*add, argv).transform([&] { return argv[0]; });
    });
    REQUIRE(sum.has_value());
    CHECK(*sum == std::expected<uint32_t, CallFailure> { 5 });
}

/// One module is instantiated on two prepared threads at once, as the panes sharing a compiled extension do:
/// every instance is whole and runs, and neither instantiation disturbs the other. So too for a module whose
/// import is unsatisfied, which some runtimes try to link anew on each instantiation: each thread meets the
/// outcome one instantiation alone has.
template <typename T>
void instantiatesConcurrently()
{
    /// What one thread achieved: how many instantiations went as the reference did, and how many of the
    /// instances added right (none of a module without `add`).
    struct Tally
    {
        int asReference = 0;
        int added = 0;
    };
    constexpr auto Rounds = 25;

    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);

    // Each thread instantiates `module` Rounds times at once with the other, and adds with what it created.
    auto const onTwoThreads = [&](IWasmModule& module) {
        auto context = RecordingHostContext {};
        auto const reference = module.instantiate(context).transform([](auto const&) { return 0; });
        auto start = std::latch { 2 };
        auto const instantiateMany = [&] {
            auto tally = Tally {};
            auto const threadGuard = backend->enterThread();
            start.arrive_and_wait();
            if (!threadGuard)
                return tally;
            for (auto const round: std::views::iota(uint32_t { 0 }, uint32_t { Rounds }))
            {
                auto ownContext = RecordingHostContext {};
                auto const instance = module.instantiate(ownContext);
                if (instance.has_value() != reference.has_value()
                    || (!instance && instance.error() != reference.error()))
                    continue;
                ++tally.asReference;
                if (!instance)
                    continue;
                auto const add = (*instance)->function("add");
                auto argv = std::array<uint32_t, 2> { round, 3 };
                if (add && (*instance)->call(*add, argv) && argv[0] == round + 3)
                    ++tally.added;
            }
            return tally;
        };
        auto first = std::async(std::launch::async, instantiateMany);
        auto second = std::async(std::launch::async, instantiateMany);
        return std::array { first.get(), second.get() };
    };

    auto const module = load(*runtime, InstanceModule);
    for (auto const tally: onTwoThreads(*module))
    {
        CHECK(tally.asReference == Rounds);
        CHECK(tally.added == Rounds);
    }
    auto const unsatisfied = load(*runtime, UnknownImportModule);
    for (auto const tally: onTwoThreads(*unsatisfied))
        CHECK(tally.asReference == Rounds);
}

/// What each export of EveryWasiFunctionModule, named after the WASI function it calls, ends with: the
/// errno it returns, or ShimOutcome::Exit for a call that ends as a trap.
inline constexpr auto EveryWasiFunctionOutcomes =
    std::to_array<std::pair<std::string_view, wasi::ShimResult>>({
        { "args_get", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
        { "args_sizes_get", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
        { "environ_get", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
        { "environ_sizes_get", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
        { "clock_time_get", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
        { "clock_res_get", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
        { "fd_write", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
        { "fd_read", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
        { "fd_close", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Badf } },
        { "fd_fdstat_get", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
        { "fd_prestat_get", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Badf } },
        { "fd_prestat_dir_name", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Badf } },
        { "fd_seek", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
        { "random_get", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
        { "proc_exit", { .outcome = wasi::ShimOutcome::Exit, .error = wasi::Errno::Success } },
        { "sched_yield", { .outcome = wasi::ShimOutcome::Returned, .error = wasi::Errno::Success } },
    });

static_assert(std::ranges::equal(EveryWasiFunctionOutcomes | std::views::keys, AllowedWasiFunctions),
              "EveryWasiFunctionOutcomes covers AllowedWasiFunctions, in its order");

/// Every allowed WASI function can be called, and answers as preview 1 says: each export of
/// EveryWasiFunctionModule, on an instance of its own, returns its errno or traps (proc_exit).
template <typename T>
void everyAllowedWasiFunctionWorks()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, EveryWasiFunctionModule);
    for (auto const& [function, expected]: EveryWasiFunctionOutcomes)
    {
        INFO(function);
        auto context = RecordingHostContext {};
        auto const instance = instantiate(*module, context);
        auto const entry = functionOf(*instance, function);
        if (expected.outcome == wasi::ShimOutcome::Exit)
        {
            auto const called = instance->call(entry, {});
            REQUIRE_FALSE(called.has_value());
            CHECK(called.error() == CallFailure::Trap);
            continue;
        }
        auto error = std::array<uint32_t, 1> { 0xFFFF'FFFF };
        REQUIRE(instance->call(entry, error).has_value());
        auto expectedError = expected.error;
        // A backend whose traits name `EmptyReadErrno` answers fd_read's empty buffer with it: WAMR's Windows
        // file layer reads through ReadFileEx, which refuses a buffer of no bytes as an invalid argument,
        // where a read of any size more ends the file, as wasiStdinReadsNothing checks.
        if constexpr (requires { T::EmptyReadErrno; })
        {
            if (function == "fd_read")
                expectedError = T::EmptyReadErrno;
        }
        CHECK(error[0] == static_cast<uint32_t>(expectedError));
    }
}

/// Asks WASI's clocks: `time(clock)` calls clock_time_get(clock, 1, 64), `resolution(clock)` calls
/// clock_res_get(clock, 64); each returns the errno.
///
///     (module
///       (import "wasi_snapshot_preview1" "clock_time_get" (func $time (param i32 i64 i32) (result i32)))
///       (import "wasi_snapshot_preview1" "clock_res_get" (func $res (param i32 i32) (result i32)))
///       (memory (export "memory") 1)
///       (func (export "time") (param i32) (result i32)
///         (call $time (local.get 0) (i64.const 1) (i32.const 64)))
///       (func (export "resolution") (param i32) (result i32)
///         (call $res (local.get 0) (i32.const 64))))
inline constexpr auto ClockModule = std::to_array<uint8_t>(
    { 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x13, 0x03, 0x60, 0x03, 0x7f, 0x7e, 0x7f, 0x01,
      0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x02, 0x50, 0x02, 0x16, 0x77,
      0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76,
      0x69, 0x65, 0x77, 0x31, 0x0e, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x5f, 0x74, 0x69, 0x6d, 0x65, 0x5f, 0x67,
      0x65, 0x74, 0x00, 0x00, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f,
      0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0d, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x5f,
      0x72, 0x65, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x01, 0x03, 0x03, 0x02, 0x02, 0x02, 0x05, 0x03, 0x01,
      0x00, 0x01, 0x07, 0x1e, 0x03, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x04, 0x74, 0x69,
      0x6d, 0x65, 0x00, 0x02, 0x0a, 0x72, 0x65, 0x73, 0x6f, 0x6c, 0x75, 0x74, 0x69, 0x6f, 0x6e, 0x00, 0x03,
      0x0a, 0x17, 0x02, 0x0b, 0x00, 0x20, 0x00, 0x42, 0x01, 0x41, 0xc0, 0x00, 0x10, 0x00, 0x0b, 0x09, 0x00,
      0x20, 0x00, 0x41, 0xc0, 0x00, 0x10, 0x01, 0x0b });

/// What clock_time_get and clock_res_get answer for each clock id of preview 1, and one past them: the
/// realtime and monotonic clocks are provided; the CPU-time clocks are withheld (`Nosys`), as the time an
/// instance's process or thread spent running tells of every other guest it runs beside; an unknown id is
/// `Inval`.
inline constexpr auto ClockOutcomes = std::to_array<std::pair<uint32_t, wasi::Errno>>({
    { 0, wasi::Errno::Success },
    { 1, wasi::Errno::Success },
    { 2, wasi::Errno::Nosys },
    { 3, wasi::Errno::Nosys },
    { 4, wasi::Errno::Inval },
});

/// Every engine answers the same for every clock id: the CPU-time clocks withheld, whatever its own WASI
/// would read.
template <typename T>
void clocksAnswerAlike()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, ClockModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);
    for (auto const& [clock, expected]: ClockOutcomes)
        for (auto const* function: { "time", "resolution" })
        {
            INFO(function << "(" << clock << ")");
            auto argv = std::array<uint32_t, 1> { clock };
            REQUIRE(instance->call(functionOf(*instance, function), argv).has_value());
            CHECK(argv[0] == static_cast<uint32_t>(expected));
        }
}

#ifndef _WIN32
/// The signals whose disposition a backend must leave alone.
inline constexpr auto GuardedSignals = std::array { SIGSEGV, SIGUSR1 };

/// @return The disposition of @p signal.
[[nodiscard]] inline struct sigaction dispositionOf(int signal)
{
    struct sigaction action {};
    REQUIRE(sigaction(signal, nullptr, &action) == 0);
    return action;
}

/// Checks that @p after is the disposition @p before was.
inline void checkSameDisposition(struct sigaction const& before, struct sigaction const& after)
{
    CHECK(after.sa_sigaction == before.sa_sigaction);
    CHECK(after.sa_flags == before.sa_flags);
}

/// No trap handler for out-of-bounds accesses, no wake-up signal: bringing the engine up, and preparing
/// a thread to run guests, leaves the process's (or a sanitizer's) handlers in charge.
template <typename T>
void installsNoSignalHandlers()
{
    for (auto const signal: GuardedSignals)
    {
        INFO("signal " << signal);
        auto const before = dispositionOf(signal);
        auto const backend = T::make();
        auto const generationBefore = backend->runtimeGeneration();
        auto const runtime = createRuntime(*backend);
        auto const afterCreate = dispositionOf(signal);
        // The engine was brought up here, rather than joined: what is checked is a bring-up.
        CHECK(backend->runtimeGeneration() > generationBefore);
        auto const prepared = onFreshThread([&] { return enterAndCheck(*backend); });
        auto const afterEnter = dispositionOf(signal);
        CHECK(prepared.has_value());
        checkSameDisposition(before, afterCreate);
        checkSameDisposition(before, afterEnter);
    }
}

/// What a guest writes to its standard output reaches nobody, and the write succeeds.
template <typename T>
void wasiStdioGoesNowhere()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const module = load(*runtime, InstanceModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);
    auto const print = functionOf(*instance, "print");

    auto capture = vtextension::testing::StandardStreamsCapture {};
    auto argv = std::array<uint32_t, 1> {};
    auto const called = instance->call(print, argv);
    auto const captured = capture.finish();

    CHECK(called.has_value());
    CHECK(argv[0] == 0); // fd_write's errno: the write succeeded.
    INFO("captured: " << captured);
    CHECK(captured.empty());
}

/// Puts bytes on the process's standard input for as long as it lives; restores it however the test ends.
class StandardInputFeed
{
  public:
    explicit StandardInputFeed(std::string_view bytes)
    {
        auto ends = std::array<int, 2> {};
        REQUIRE(::pipe(ends.data()) == 0);
        REQUIRE(::write(ends[1], bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
        ::close(ends[1]);
        _saved = ::dup(STDIN_FILENO);
        REQUIRE(::dup2(ends[0], STDIN_FILENO) >= 0);
        ::close(ends[0]);
    }

    StandardInputFeed(StandardInputFeed const&) = delete;
    StandardInputFeed(StandardInputFeed&&) = delete;
    StandardInputFeed& operator=(StandardInputFeed const&) = delete;
    StandardInputFeed& operator=(StandardInputFeed&&) = delete;

    ~StandardInputFeed()
    {
        ::dup2(_saved, STDIN_FILENO);
        ::close(_saved);
    }

    /// @return What is left on the standard input, up to 64 bytes.
    [[nodiscard]] static std::string left()
    {
        auto buffer = std::array<char, 64> {};
        auto const count = ::read(STDIN_FILENO, buffer.data(), buffer.size());
        return count > 0 ? std::string(buffer.data(), static_cast<std::size_t>(count)) : std::string {};
    }

  private:
    int _saved = -1;
};

/// A guest's standard input is the null device, never the host's: fd_read of it succeeds with nothing read
/// while the host's own standard input holds bytes, which stay there; any other descriptor is refused.
template <typename T>
void wasiStdinReadsNothing()
{
    auto const backend = T::make();
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const feed = StandardInputFeed { "the host's own input" };
    auto const module = load(*runtime, StdinModule);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*module, context);
    auto const read = functionOf(*instance, "read");

    auto argv = std::array<uint32_t, 1> { 0 };
    REQUIRE(instance->call(read, argv).has_value());
    CHECK(argv[0] == 0);
    CHECK(wordAt(*instance, 40) == 0);

    for (auto const descriptor: { uint32_t { 3 }, uint32_t { 1000 } })
    {
        INFO("descriptor " << descriptor);
        argv = { descriptor };
        REQUIRE(instance->call(read, argv).has_value());
        CHECK(argv[0] == WasiErrnoBadf);
    }
    CHECK(StandardInputFeed::left() == "the host's own input");
}

    // A macro cannot hold a preprocessor conditional, so the POSIX-only cases have a macro of their own.
    #define CONTOUR_WASM_BACKEND_CONTRACT_POSIX(Traits)                      \
        CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, installsNoSignalHandlers) \
        CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, wasiStdioGoesNowhere)     \
        CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, wasiStdinReadsNothing)
#else
    #define CONTOUR_WASM_BACKEND_CONTRACT_POSIX(Traits)
#endif

} // namespace vtextension::wasm::testing::contract

/// One contract case, run against the backend of @p Traits.
#define CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, Name)                 \
    TEMPLATE_TEST_CASE("WasmContract." #Name, "[wasm-contract]", Traits) \
    {                                                                    \
        ::vtextension::wasm::testing::contract::Name<TestType>();        \
    }

/// One contract case that runs threads of its own, run against the backend of @p Traits.
#define CONTOUR_WASM_BACKEND_CONTRACT_THREADING_CASE(Traits, Name)                  \
    TEMPLATE_TEST_CASE("WasmContract." #Name, "[wasm-contract][threading]", Traits) \
    {                                                                               \
        ::vtextension::wasm::testing::contract::Name<TestType>();                   \
    }

/// Instantiates the whole contract suite against the backend @p Traits::make() creates.
#define CONTOUR_WASM_BACKEND_CONTRACT(Traits)                                          \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, loadRejectsNonModule)                   \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, refusesDisabledFeatures)                \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, acceptsEnabledFeatures)                 \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, describesImportsAndExports)             \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, unknownImportIsUnsatisfied)             \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, wrongSignatureImportIsUnsatisfied)      \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, wrongSignatureWasiIsUnsatisfied)        \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, allowListedWasiIsSatisfied)             \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, everyAllowedWasiFunctionWorks)          \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, clocksAnswerAlike)                      \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, threadGuardNeedsARuntime)               \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, threadGuardNests)                       \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, generationFollowsBringUp)               \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, twoBackendsAgree)                       \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, moduleCrossesThreads)                   \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, callsExport)                            \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, instantiateLeavesReactorToCaller)       \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, memoryViewIsBoundsChecked)              \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, hostCallbackReceivesArguments)          \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, hostCallbackReceivesArgumentsInOrder)   \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, hostCallbackErrorFails)                 \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, nestedHostFailureStaysNested)           \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, nestedCallKeepsTheOuterRecord)          \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, twoRuntimesShareHostImports)            \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, olderRuntimeOutlivesNewer)              \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, memoryCapRefusesGrowth)                 \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, grownMemoryIsVisible)                   \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, callAfterTrapRuns)                      \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, memoryCapRefusesInitialSize)            \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, memoryCapRefusesUnexportedInitialSize)  \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, tableGrowthIsCapped)                    \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, tableInitialSizeIsCapped)               \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, tableCountIsCapped)                     \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, tableSectionWithTrailingBytesIsRefused) \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, tableCapAboveMaximumIsRefused)          \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, onlyI32ExportsAreOffered)               \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, unboundedRecursionTraps)                \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, interruptStopsLoop)                     \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, interruptIsFinal)                       \
    CONTOUR_WASM_BACKEND_CONTRACT_CASE(Traits, instanceCrossesThreads)                 \
    CONTOUR_WASM_BACKEND_CONTRACT_THREADING_CASE(Traits, instantiatesConcurrently)     \
    CONTOUR_WASM_BACKEND_CONTRACT_POSIX(Traits)
