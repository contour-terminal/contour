// SPDX-License-Identifier: Apache-2.0
//
// Test-only: one hand-assembled module per WebAssembly feature an engine is checked against, the table
// naming the feature each one uses, and the table of what the runnable ones return. Dependency-free (the
// standard library and EngineFeatures.hpp alone), so that the backend contract (BackendContract.hpp), the
// runtime test (WasmFeatures_test.cpp) and the configure-time WAMR probe (cmake/WamrTerminateProbe.cpp)
// check the very same bytes. Each module is embedded with the WebAssembly text it was assembled from.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include <vtextension/wasm/EngineFeatures.hpp>

namespace vtextension::wasm::testing
{

/// Uses SIMD, which extensions may not.
///
///     (module (func (drop (v128.const i64x2 0 0))))
inline constexpr auto SimdModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00, 0x03,
    0x02, 0x01, 0x00, 0x0a, 0x17, 0x01, 0x15, 0x00, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1a, 0x0b,
});

/// Declares a shared memory, which needs threads, which extensions may not use.
///
///     (module (memory 1 1 shared))
inline constexpr auto ThreadsModule = std::to_array<std::uint8_t>({
    0x00,
    0x61,
    0x73,
    0x6d,
    0x01,
    0x00,
    0x00,
    0x00,
    0x05,
    0x04,
    0x01,
    0x03,
    0x01,
    0x01,
});

/// Makes a tail call, which extensions may not.
///
///     (module (func (return_call 0)))
inline constexpr auto TailCallModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00,
    0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x12, 0x00, 0x0b,
});

/// Declares two memories, which extensions may not.
///
///     (module (memory 1) (memory 1))
inline constexpr auto MultiMemoryModule = std::to_array<std::uint8_t>({
    0x00,
    0x61,
    0x73,
    0x6d,
    0x01,
    0x00,
    0x00,
    0x00,
    0x05,
    0x05,
    0x02,
    0x00,
    0x01,
    0x00,
    0x01,
});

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

/// saturating-float-to-int (formerly nontrapping-float-to-int): i32.trunc_sat_f32_s, which saturates where
/// i32.trunc_f32_s traps.
///
///     (module
///       (func (export "run") (result i32)
///         (i32.trunc_sat_f32_s (f32.const 1e10))))
inline constexpr auto SaturatingFloatToIntModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,       // magic, version
    0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7f,             // type 0: () -> i32
    0x03, 0x02, 0x01, 0x00,                               // func 0: type 0
    0x07, 0x07, 0x01, 0x03, 'r',  'u',  'n',  0x00, 0x00, // export "run" = func 0
    0x0a, 0x0b, 0x01, 0x09, 0x00,                         // code: 1 body, 9 bytes, no locals
    0x43, 0xf9, 0x02, 0x15, 0x50,                         // f32.const 1e10
    0xfc, 0x00,                                           // i32.trunc_sat_f32_s
    0x0b,                                                 // end
});

/// What SaturatingFloatToIntModule's `run` returns: INT32_MAX, to which 1e10 saturates.
inline constexpr auto SaturatingFloatToIntExpected = std::uint32_t { 0x7fffffff };

/// Exports a mutable global.
///
///     (module (global (export "g") (mut i32) (i32.const 0)))
inline constexpr auto MutableGlobalsModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x06, 0x06, 0x01, 0x7f,
    0x01, 0x41, 0x00, 0x0b, 0x07, 0x05, 0x01, 0x01, 0x67, 0x03, 0x00,
});

/// Returns two values.
///
///     (module (func (result i32 i32) (i32.const 1) (i32.const 2)))
inline constexpr auto MultiValueModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60, 0x00, 0x02, 0x7f,
    0x7f, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x08, 0x01, 0x06, 0x00, 0x41, 0x01, 0x41, 0x02, 0x0b,
});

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

/// Initializes a global with an extended constant expression.
///
///     (module (global i32 (i32.add (i32.const 1) (i32.const 2))))
inline constexpr auto ExtendedConstModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x06, 0x09,
    0x01, 0x7f, 0x00, 0x41, 0x01, 0x41, 0x02, 0x6a, 0x0b,
});

/// Declares a struct type, which needs garbage collection, which extensions may not use.
///
///     (module (type (struct)))
inline constexpr auto GcModule = std::to_array<std::uint8_t>({
    0x00,
    0x61,
    0x73,
    0x6d,
    0x01,
    0x00,
    0x00,
    0x00,
    0x01,
    0x03,
    0x01,
    0x5f,
    0x00,
});

/// Declares an exception tag, which extensions may not.
///
///     (module (tag))
inline constexpr auto ExceptionsModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
    0x01, 0x60, 0x00, 0x00, 0x0d, 0x03, 0x01, 0x00, 0x00,
});

/// Declares a 64-bit memory, which extensions may not.
///
///     (module (memory i64 1))
inline constexpr auto Memory64Module = std::to_array<std::uint8_t>({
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
    0x04,
    0x01,
});

/// Takes a typed function reference, which extensions may not.
///
///     (module (type $t (func)) (func (param (ref null $t))))
inline constexpr auto FunctionReferencesModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02, 0x60, 0x00, 0x00, 0x60,
    0x01, 0x63, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b,
});

/// Adds two 128-bit integers, which extensions may not.
///
///     (module (func (param i64 i64 i64 i64) (result i64 i64)
///       (i64.add128 (local.get 0) (local.get 1) (local.get 2) (local.get 3))))
inline constexpr auto WideArithmeticModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x01, 0x60, 0x04, 0x7e,
    0x7e, 0x7e, 0x7e, 0x02, 0x7e, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x0e, 0x01, 0x0c,
    0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x20, 0x03, 0xfc, 0x13, 0x0b,
});

/// Declares a memory with one-byte pages, which extensions may not.
///
///     (module (memory 1 (pagesize 1)))
inline constexpr auto CustomPageSizesModule = std::to_array<std::uint8_t>({
    0x00,
    0x61,
    0x73,
    0x6d,
    0x01,
    0x00,
    0x00,
    0x00,
    0x05,
    0x04,
    0x01,
    0x08,
    0x01,
    0x00,
});

/// Declares a continuation type, which needs stack switching, which extensions may not use.
///
///     (module (type $f (func)) (type (cont $f)))
inline constexpr auto StackSwitchingModule = std::to_array<std::uint8_t>({
    0x00,
    0x61,
    0x73,
    0x6d,
    0x01,
    0x00,
    0x00,
    0x00,
    0x01,
    0x06,
    0x02,
    0x60,
    0x00,
    0x00,
    0x5d,
    0x00,
});

/// Uses a relaxed SIMD instruction, which extensions may not. An engine refusing SIMD refuses it as well;
/// the module is here so that one accepting SIMD would still have to refuse it.
///
///     (module (func (param v128) (result v128) (i32x4.relaxed_trunc_f32x4_s (local.get 0))))
inline constexpr auto RelaxedSimdModule = std::to_array<std::uint8_t>({
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60, 0x01, 0x7b, 0x01, 0x7b,
    0x03, 0x02, 0x01, 0x00, 0x0a, 0x09, 0x01, 0x07, 0x00, 0x20, 0x00, 0xfd, 0x81, 0x02, 0x0b,
});

/// A module using one feature beyond the MVP, and no other.
struct FeatureModule
{
    EngineFeature feature {};            ///< The feature it uses.
    std::span<std::uint8_t const> bytes; ///< The module.
};

/// One module per feature the contract checks: each engine accepts exactly those whose feature is On in
/// EngineFeatures, and refuses the others. The features without a module are none a core module can be
/// refused for: the component-model rows concern components, relaxed-simd-deterministic is a behaviour,
/// and branch hints are a custom section, which an engine ignores whether it reads them or not.
inline constexpr auto FeatureModules = std::array {
    FeatureModule { .feature = EngineFeature::BulkMemory, .bytes = BulkMemoryModule },
    FeatureModule { .feature = EngineFeature::SignExtension, .bytes = SignExtensionModule },
    FeatureModule { .feature = EngineFeature::SaturatingFloatToInt, .bytes = SaturatingFloatToIntModule },
    FeatureModule { .feature = EngineFeature::MutableGlobals, .bytes = MutableGlobalsModule },
    FeatureModule { .feature = EngineFeature::MultiValue, .bytes = MultiValueModule },
    FeatureModule { .feature = EngineFeature::ReferenceTypes, .bytes = ReferenceTypesModule },
    FeatureModule { .feature = EngineFeature::ExtendedConst, .bytes = ExtendedConstModule },
    FeatureModule { .feature = EngineFeature::Simd, .bytes = SimdModule },
    FeatureModule { .feature = EngineFeature::Threads, .bytes = ThreadsModule },
    FeatureModule { .feature = EngineFeature::TailCalls, .bytes = TailCallModule },
    FeatureModule { .feature = EngineFeature::MultiMemory, .bytes = MultiMemoryModule },
    FeatureModule { .feature = EngineFeature::Gc, .bytes = GcModule },
    FeatureModule { .feature = EngineFeature::Exceptions, .bytes = ExceptionsModule },
    FeatureModule { .feature = EngineFeature::Memory64, .bytes = Memory64Module },
    FeatureModule { .feature = EngineFeature::FunctionReferences, .bytes = FunctionReferencesModule },
    FeatureModule { .feature = EngineFeature::WideArithmetic, .bytes = WideArithmeticModule },
    FeatureModule { .feature = EngineFeature::CustomPageSizes, .bytes = CustomPageSizesModule },
    FeatureModule { .feature = EngineFeature::StackSwitching, .bytes = StackSwitchingModule },
    FeatureModule { .feature = EngineFeature::RelaxedSimd, .bytes = RelaxedSimdModule },
};

/// A feature module that exports `run`, taking nothing and returning one i32, and what it returns.
/// Loading such a module is not enough: a runtime that lacks the feature in part traps in it, or answers
/// wrongly.
struct FeatureRun
{
    EngineFeature feature {}; ///< The feature whose module (in FeatureModules) is run.
    std::uint32_t returns {}; ///< What its `run` export returns.
};

/// The features the rustc and wasi-sdk toolchains emit by default for wasm32-wasip1, each of whose modules
/// an engine must run, not only load: a runtime without one rejects nearly every guest, or traps in it.
inline constexpr auto FeatureRuns = std::array {
    FeatureRun { .feature = EngineFeature::BulkMemory, .returns = BulkMemoryExpected },
    FeatureRun { .feature = EngineFeature::SignExtension, .returns = SignExtensionExpected },
    FeatureRun { .feature = EngineFeature::SaturatingFloatToInt, .returns = SaturatingFloatToIntExpected },
    FeatureRun { .feature = EngineFeature::ReferenceTypes, .returns = ReferenceTypesExpected },
};

static_assert(std::ranges::all_of(FeatureRuns,
                                  [](FeatureRun const& run) {
                                      return featureRow(run.feature).state == FeatureState::On
                                             && std::ranges::find(
                                                    FeatureModules, run.feature, &FeatureModule::feature)
                                                    != FeatureModules.end();
                                  }),
              "a module that must run uses a feature extensions may use, and is one of FeatureModules");

/// @return What the module of @p feature returns from `run`, or nothing if it is only loaded, not run.
[[nodiscard]] constexpr std::optional<std::uint32_t> runResultOf(EngineFeature feature) noexcept
{
    for (auto const& run: FeatureRuns)
        if (run.feature == feature)
            return run.returns;
    return std::nullopt;
}

} // namespace vtextension::wasm::testing
