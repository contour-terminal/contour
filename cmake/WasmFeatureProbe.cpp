// SPDX-License-Identifier: Apache-2.0
//
// The wasm_feature_probe test (src/vtextension/wasm/wamr/CMakeLists.txt): loads, instantiates and runs each
// module of vtextension::wasm::testing::FeatureRuns on the WAMR this build links. Exits 0 if every one
// returns what it should; otherwise with the bit of each failed row's index set (bit 0 is the first row), or
// 0x80 if the runtime does not come up at all. The configure no longer runs it: cmake/WamrTerminateProbe.cpp
// makes the same check of a system WAMR, and this test is to give way to that probe built in-tree.
#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include <wasm_export.h>

#include <vtextension/wasm/testing/FeatureModules.hpp>

namespace
{

/// @return Whether @p bytes loads, instantiates and has its `run` export return @p expected.
bool runs(std::span<std::uint8_t const> bytes, std::uint32_t expected)
{
    constexpr auto StackBytes = std::uint32_t { 16 * 1024 };
    auto error = std::array<char, 128> {};
    // A copy: wasm_runtime_load() may modify the buffer it is given.
    auto buffer = std::vector<std::uint8_t>(bytes.begin(), bytes.end());
    auto* const module = wasm_runtime_load(buffer.data(),
                                           static_cast<std::uint32_t>(bytes.size()),
                                           error.data(),
                                           static_cast<std::uint32_t>(error.size()));
    if (!module)
        return false;
    auto result = false;
    if (auto* const instance = wasm_runtime_instantiate(
            module, StackBytes, 0, error.data(), static_cast<std::uint32_t>(error.size())))
    {
        auto* const execEnv = wasm_runtime_create_exec_env(instance, StackBytes);
        auto* const run = wasm_runtime_lookup_function(instance, "run");
        auto argv = std::array<std::uint32_t, 1> {};
        if (execEnv && run && wasm_runtime_call_wasm(execEnv, run, 0, argv.data()))
            result = argv[0] == expected;
        if (execEnv)
            wasm_runtime_destroy_exec_env(execEnv);
        wasm_runtime_deinstantiate(instance);
    }
    wasm_runtime_unload(module);
    return result;
}

/// @return The bytes of the module FeatureModules holds for @p feature (FeatureModules.hpp asserts there is
/// one).
std::span<std::uint8_t const> moduleOf(vtextension::wasm::EngineFeature feature)
{
    for (auto const& [rowFeature, bytes]: vtextension::wasm::testing::FeatureModules)
        if (rowFeature == feature)
            return bytes;
    return {};
}

} // namespace

int main()
{
    if (!wasm_runtime_init())
        return 0x80;
    auto failed = 0;
    auto index = 0;
    for (auto const& [feature, returns]: vtextension::wasm::testing::FeatureRuns)
    {
        if (!runs(moduleOf(feature), returns))
            failed |= 1 << index;
        ++index;
    }
    wasm_runtime_destroy();
    return failed;
}
