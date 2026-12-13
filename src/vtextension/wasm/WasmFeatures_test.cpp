// SPDX-License-Identifier: Apache-2.0
//
// The runtime this build selected runs every WebAssembly feature extensions are compiled with
// (CONTOUR_WASM_REQUIRED_FEATURES, cmake/ContourWasmFeatures.cmake), through the backend the composition
// root creates. The configure-time probe (cmake/WasmFeatureProbe.cpp) runs the same modules on a system
// WAMR before it is accepted; this is what holds the bundled one, or any runtime added later, to the row.
// It runs once per backend a test binary composes: WAMR in this process (vtextension_test), and Wasmtime
// through the extension host (vtextension_remote_test, vtextension_helper_test). Every engine is also held
// to EngineFeatures by the backend contract, which must therefore allow every feature of the row.
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <ranges>
#include <string_view>

#include <vtextension/wasm/BackendConfig.hpp>
#include <vtextension/wasm/DefaultBackend.hpp>
#include <vtextension/wasm/EngineFeatures.hpp>
#include <vtextension/wasm/WasmFeatureModules.hpp>
#include <vtextension/wasm/testing/BackendContract.hpp>

using namespace vtextension::wasm;
using namespace vtextension::wasm::testing::contract;

namespace
{

/// Loads @p module on a fresh runtime of the default backend and calls its `run` export.
/// @return What `run` returned.
template <std::size_t N>
[[nodiscard]] uint32_t runModule(std::array<uint8_t, N> const& module)
{
    auto const backend = makeDefaultBackend(BackendConfig {});
    auto const runtime = createRuntime(*backend);
    auto const guard = enterThread(*backend);
    auto const loaded = load(*runtime, module);
    auto context = RecordingHostContext {};
    auto const instance = instantiate(*loaded, context);
    auto argv = std::array<uint32_t, 1> {};
    auto const called = instance->call(functionOf(*instance, "run"), argv);
    REQUIRE(called.has_value());
    return argv[0];
}

/// The row of EngineFeatures each required feature is, in the order of the required row: the names differ
/// where the proposal was renamed (nontrapping-float-to-int is saturating-float-to-int now).
struct RequiredEngineFeature
{
    std::string_view feature; ///< As CONTOUR_WASM_REQUIRED_FEATURES spells it.
    EngineFeature engineFeature;
};

constexpr auto RequiredEngineFeatures = std::to_array<RequiredEngineFeature>({
    { .feature = "bulk-memory", .engineFeature = EngineFeature::BulkMemory },
    { .feature = "sign-extension", .engineFeature = EngineFeature::SignExtension },
    { .feature = "nontrapping-float-to-int", .engineFeature = EngineFeature::SaturatingFloatToInt },
    { .feature = "reference-types", .engineFeature = EngineFeature::ReferenceTypes },
});

} // namespace

TEST_CASE("WasmFeatures.everyRequiredFeatureIsOnInEveryEngine")
{
    // The required row and the table every engine is configured from agree: a feature extensions are
    // compiled with is one no engine refuses.
    STATIC_CHECK(RequiredEngineFeatures.size() == features::RequiredFeatures.size());
    for (auto const& [required, row]: std::views::zip(features::RequiredFeatures, RequiredEngineFeatures))
    {
        INFO(required.feature);
        CHECK(required.feature == row.feature);
        CHECK(featureRow(row.engineFeature).state == FeatureState::On);
    }
}

TEST_CASE("WasmFeatures.runtime runs each required feature")
{
    SECTION("bulk-memory: memory.fill and memory.copy")
    {
        CHECK(runModule(features::BulkMemoryModule) == features::BulkMemoryExpected);
    }

    SECTION("sign-extension: i32.extend8_s")
    {
        CHECK(runModule(features::SignExtensionModule) == features::SignExtensionExpected);
    }

    SECTION("nontrapping-float-to-int: i32.trunc_sat_f32_s")
    {
        CHECK(runModule(features::NontrappingFloatToIntModule) == features::NontrappingFloatToIntExpected);
    }

    SECTION("reference-types: call_indirect with a padded table index")
    {
        CHECK(runModule(features::ReferenceTypesModule) == features::ReferenceTypesExpected);
    }
}
