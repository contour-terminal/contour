// SPDX-License-Identifier: Apache-2.0
//
// The WebAssembly features extensions are compiled with, by the names WasmFeatures_test.cpp spells them,
// over the modules of testing/FeatureModules.hpp: the bytes and the values their `run` exports return
// live there alone, and the configure-time WAMR probe (cmake/WamrTerminateProbe.cpp) runs the same ones.
// Nothing here but names; a test reaching testing::FeatureRuns directly needs none of it.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include <vtextension/wasm/testing/FeatureModules.hpp>

namespace vtextension::wasm::features
{

inline constexpr auto const& BulkMemoryModule = testing::BulkMemoryModule;
inline constexpr auto BulkMemoryExpected = testing::BulkMemoryExpected;
inline constexpr auto const& SignExtensionModule = testing::SignExtensionModule;
inline constexpr auto SignExtensionExpected = testing::SignExtensionExpected;
inline constexpr auto const& NontrappingFloatToIntModule = testing::SaturatingFloatToIntModule;
inline constexpr auto NontrappingFloatToIntExpected = testing::SaturatingFloatToIntExpected;
inline constexpr auto const& ReferenceTypesModule = testing::ReferenceTypesModule;
inline constexpr auto ReferenceTypesExpected = testing::ReferenceTypesExpected;

/// One required feature and the module that exercises it.
struct FeatureModule
{
    std::string_view feature;            ///< The feature's name, as guest toolchains spell it.
    std::span<std::uint8_t const> bytes; ///< The module.
    std::uint32_t expected = 0;          ///< What its `run` export returns.
};

/// Every feature guest toolchains emit by default, in the order of testing::FeatureRuns.
inline constexpr auto RequiredFeatures = std::to_array<FeatureModule>({
    { .feature = "bulk-memory", .bytes = BulkMemoryModule, .expected = BulkMemoryExpected },
    { .feature = "sign-extension", .bytes = SignExtensionModule, .expected = SignExtensionExpected },
    { .feature = "nontrapping-float-to-int",
      .bytes = NontrappingFloatToIntModule,
      .expected = NontrappingFloatToIntExpected },
    { .feature = "reference-types", .bytes = ReferenceTypesModule, .expected = ReferenceTypesExpected },
});

static_assert(RequiredFeatures.size() == testing::FeatureRuns.size());

} // namespace vtextension::wasm::features
