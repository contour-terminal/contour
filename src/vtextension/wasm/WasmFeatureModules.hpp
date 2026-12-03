// SPDX-License-Identifier: Apache-2.0
//
// One tiny hand-assembled core module per WebAssembly feature extensions are compiled with
// (cmake/ContourWasmFeatures.cmake, CONTOUR_WASM_REQUIRED_FEATURES). Each exports `run`, which takes
// nothing and returns one i32 that is known, and that a runtime lacking the feature cannot produce: it
// refuses to load the module, or traps.
//
// Two programs read this file, and it must stay free of anything but the standard library: the configure
// time probe (cmake/WasmFeatureProbe.cpp) that decides whether an installed WAMR is acceptable, and the
// test that runs them on the runtime the build selected (WasmFeatures_test.cpp). The order below is the
// order of the CMake row, and the probe reports a failure as the bit of its index.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace vtextension::wasm::features
{

/// bulk-memory: memory.fill and memory.copy.
///
///     (module
///       (memory 1)
///       (func (export "run") (result i32)
///         (memory.fill (i32.const 0) (i32.const 7) (i32.const 4))
///         (memory.copy (i32.const 8) (i32.const 0) (i32.const 4))
///         (i32.load8_u (i32.const 10))))
inline constexpr auto BulkMemoryModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,             // magic, version
    0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7f,                   // type 0: () -> i32
    0x03, 0x02, 0x01, 0x00,                                     // func 0: type 0
    0x05, 0x03, 0x01, 0x00, 0x01,                               // memory 0: 1 page
    0x07, 0x07, 0x01, 0x03, 'r',  'u',  'n',  0x00, 0x00,       // export "run" = func 0
    0x0a, 0x1c, 0x01, 0x1a, 0x00,                               // code: 1 body, 26 bytes, no locals
    0x41, 0x00, 0x41, 0x07, 0x41, 0x04, 0xfc, 0x0b, 0x00,       // memory.fill 0 7 4
    0x41, 0x08, 0x41, 0x00, 0x41, 0x04, 0xfc, 0x0a, 0x00, 0x00, // memory.copy 8 0 4
    0x41, 0x0a, 0x2d, 0x00, 0x00,                               // i32.load8_u (10)
    0x0b,                                                       // end
});

/// What BulkMemoryModule's `run` returns: the 7 that memory.fill stored and memory.copy moved.
inline constexpr auto BulkMemoryExpected = std::uint32_t { 7 };

/// sign-extension: i32.extend8_s.
///
///     (module
///       (func (export "run") (result i32)
///         (i32.extend8_s (i32.const 128))))
inline constexpr auto SignExtensionModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,       // magic, version
    0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7f,             // type 0: () -> i32
    0x03, 0x02, 0x01, 0x00,                               // func 0: type 0
    0x07, 0x07, 0x01, 0x03, 'r',  'u',  'n',  0x00, 0x00, // export "run" = func 0
    0x0a, 0x08, 0x01, 0x06, 0x00,                         // code: 1 body, 6 bytes, no locals
    0x41, 0x80, 0x01,                                     // i32.const 128
    0xc0,                                                 // i32.extend8_s
    0x0b,                                                 // end
});

/// What SignExtensionModule's `run` returns: the byte 0x80 as a signed value, -128.
inline constexpr auto SignExtensionExpected = std::uint32_t { 0xffffff80 };

/// nontrapping-float-to-int: i32.trunc_sat_f32_s, which saturates where i32.trunc_f32_s traps.
///
///     (module
///       (func (export "run") (result i32)
///         (i32.trunc_sat_f32_s (f32.const 1e10))))
inline constexpr auto NontrappingFloatToIntModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,       // magic, version
    0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7f,             // type 0: () -> i32
    0x03, 0x02, 0x01, 0x00,                               // func 0: type 0
    0x07, 0x07, 0x01, 0x03, 'r',  'u',  'n',  0x00, 0x00, // export "run" = func 0
    0x0a, 0x0b, 0x01, 0x09, 0x00,                         // code: 1 body, 9 bytes, no locals
    0x43, 0xf9, 0x02, 0x15, 0x50,                         // f32.const 1e10
    0xfc, 0x00,                                           // i32.trunc_sat_f32_s
    0x0b,                                                 // end
});

/// What NontrappingFloatToIntModule's `run` returns: INT32_MAX, to which 1e10 saturates.
inline constexpr auto NontrappingFloatToIntExpected = std::uint32_t { 0x7fffffff };

/// reference-types: a funcref table filled by an element segment, called through call_indirect whose table
/// index is spelled as a padded LEB128. Before reference types that immediate was a single reserved zero
/// byte; rustc and wasi-sdk spell it as five bytes, so a runtime without the feature refuses every module
/// they build with an indirect call, which is nearly every one.
///
///     (module
///       (type $t (func (result i32)))
///       (table 1 funcref)
///       (elem (i32.const 0) func $seven)
///       (func $seven (type $t) (i32.const 7))
///       (func (export "run") (type $t)
///         (call_indirect (type $t) (i32.const 0))))   ;; table index 0 as 80 80 80 80 00
inline constexpr auto ReferenceTypesModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,       // magic, version
    0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7f,             // type 0: () -> i32
    0x03, 0x03, 0x02, 0x00, 0x00,                         // func 0, func 1: type 0
    0x04, 0x04, 0x01, 0x70, 0x00, 0x01,                   // table 0: funcref, 1 element
    0x07, 0x07, 0x01, 0x03, 'r',  'u',  'n',  0x00, 0x01, // export "run" = func 1
    0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, // elem: table 0 at 0 = [func 0]
    0x0a, 0x12, 0x02,                                     // code: 2 bodies
    0x04, 0x00, 0x41, 0x07, 0x0b,                         // func 0: 4 bytes, i32.const 7
    0x0b, 0x00, 0x41, 0x00,                               // func 1: 11 bytes, i32.const 0
    0x11, 0x00, 0x80, 0x80, 0x80, 0x80, 0x00,             // call_indirect type 0, table 0 padded
    0x0b,                                                 // end
});

/// What ReferenceTypesModule's `run` returns: the 7 of the function the table holds.
inline constexpr auto ReferenceTypesExpected = std::uint32_t { 7 };

/// One required feature and the module that exercises it.
struct FeatureModule
{
    std::string_view feature;            ///< The feature's name, as CONTOUR_WASM_REQUIRED_FEATURES spells it.
    std::span<std::uint8_t const> bytes; ///< The module.
    std::uint32_t expected = 0;          ///< What its `run` export returns.
};

/// Every required feature with its module, in the order of CONTOUR_WASM_REQUIRED_FEATURES.
inline constexpr auto RequiredFeatures = std::to_array<FeatureModule>({
    { .feature = "bulk-memory", .bytes = BulkMemoryModule, .expected = BulkMemoryExpected },
    { .feature = "sign-extension", .bytes = SignExtensionModule, .expected = SignExtensionExpected },
    { .feature = "nontrapping-float-to-int",
      .bytes = NontrappingFloatToIntModule,
      .expected = NontrappingFloatToIntExpected },
    { .feature = "reference-types", .bytes = ReferenceTypesModule, .expected = ReferenceTypesExpected },
});

} // namespace vtextension::wasm::features
