// SPDX-License-Identifier: Apache-2.0
//
// The contract every backend meets, through real extension host processes: what a call, a host call, an
// interrupt and a memory access do across a process boundary. And the code a host compiled, kept on disk and
// taken back by another host inside its sandbox.
#include <core/Clock.hpp>
#include <core/testing/ScopedTempDir.hpp>

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include <vtextension/CompiledExtension.hpp>
#include <vtextension/Engine.hpp>
#include <vtextension/ExtensionLimits.hpp>
#include <vtextension/Instance.hpp>
#include <vtextension/testing/Harness.hpp>
#include <vtextension/testing/TestModules.hpp>
#include <vtextension/wasm/BackendConfig.hpp>
#include <vtextension/wasm/DefaultBackend.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>
#include <vtextension/wasm/remote/process/ExtensionHostSupervisor.hpp>
#include <vtextension/wasm/remote/process/testing/HelperComposition.hpp>
#include <vtextension/wasm/remote/testing/ObservedCompileCache.hpp>
#include <vtextension/wasm/testing/BackendContract.hpp>

#ifdef __linux__
    #include <sys/syscall.h>

    #include <unistd.h>
#endif

namespace
{

struct ProcessTraits
{
    [[nodiscard]] static std::unique_ptr<vtextension::wasm::IWasmBackend> make()
    {
        return vtextension::wasm::makeDefaultBackend(vtextension::wasm::BackendConfig {});
    }

#if defined(_WIN32) && defined(VTEXTENSION_HELPER_ENGINE_WAMR)
    /// What fd_read answers for an empty buffer when the extension host runs WAMR on Windows
    /// (@see everyAllowedWasiFunctionWorks).
    static constexpr auto EmptyReadErrno = vtextension::wasm::wasi::Errno::Inval;
#endif
};

#if defined(VTEXTENSION_TEST_MODULE_DIR) && defined(VTEXTENSION_HELPER_KEEPS_COMPILED_CODE)
namespace process = vtextension::wasm::remote::process;
using vtextension::wasm::LockdownRequirement;
using vtextension::wasm::remote::testing::ObservedCompileCache;

/// @return How many kills the binary's supervisor sent so far, for each reason.
[[nodiscard]] std::array<std::size_t, process::KillReasonCount> killsSoFar()
{
    auto kills = std::array<std::size_t, process::KillReasonCount> {};
    for (auto const reason: std::views::iota(std::size_t { 0 }, process::KillReasonCount))
        kills.at(reason) =
            process::testing::binaryComposition().killsFor(static_cast<process::KillReason>(reason));
    return kills;
}

    #ifdef __linux__
/// @return The Landlock ABI this kernel has; 0 if none.
[[nodiscard]] long landlockAbi()
{
    constexpr auto Version = 1U;
    auto const version = ::syscall(SYS_landlock_create_ruleset, nullptr, 0, Version);
    return version < 0 ? 0 : version;
}

/// @return The lines of /proc/<@p processId>/status.
[[nodiscard]] std::vector<std::string> statusOf(process::ProcessId processId)
{
    auto status = std::ifstream { std::format("/proc/{}/status", processId) };
    auto lines = std::vector<std::string> {};
    for (auto line = std::string {}; std::getline(status, line);)
        lines.push_back(line);
    return lines;
}
    #endif

/// Loads plasma on a real helper, locked down, whose backend keeps compiled code in @p cache, and renders a
/// frame of a fresh instance of it; on Linux, checks meanwhile that the helper runs under its filter.
/// @return The process id of the helper that did.
[[nodiscard]] process::ProcessId renderPlasmaLockedDown(std::shared_ptr<ObservedCompileCache> cache)
{
    auto const& composition = process::testing::binaryComposition();
    auto const backend = composition.backend(
        process::testing::HelperBackendConfig { .helper = VTEXTENSION_HELPER_PATH,
                                                .extraArguments = {},
                                                .lockdown = LockdownRequirement::RequireLockedDown,
                                                .timeouts = {},
                                                .compileCache = std::move(cache) });
    auto const limits = vtextension::ExtensionLimits {};
    auto engine = vtextension::Engine::create(*backend, vtextension::World::StatusLine, limits);
    REQUIRE(engine.has_value());
    auto const guard = backend->enterThread();
    REQUIRE(guard.has_value());
    auto const compiled = vtextension::CompiledExtension::load(
        **engine, {}, vtextension::testing::readTestModule("plasma.wasm"), nullptr);
    REQUIRE(compiled.has_value());

    auto services = vtextension::testing::FakeHostServices {};
    services.snapshot.focus = vtextension::FocusState::Focused;
    auto const instance = vtextension::Instance::create(**engine, **compiled, services, limits);
    REQUIRE(instance.has_value());
    REQUIRE((*instance)->load({}).has_value());
    auto const rendered = (*instance)->render(vtextension::testing::surface(120, 1));
    REQUIRE(rendered.has_value());
    CHECK_FALSE(rendered->empty());

    auto const processIds = composition.recording().processIds();
    REQUIRE_FALSE(processIds.empty());
    auto const helper = processIds.back();
    #ifdef __linux__
    // Its filter applied, and no privilege to gain: as Sandbox.landlockCoversEveryThread checks of the probe.
    auto const status = statusOf(helper);
    CHECK(std::ranges::contains(status, std::string { "Seccomp:\t2" }));
    CHECK(std::ranges::contains(status, std::string { "NoNewPrivs:\t1" }));
    #endif
    return helper;
}
#endif

} // namespace

CONTOUR_WASM_BACKEND_CONTRACT(ProcessTraits)

TEST_CASE("Process.keptArtifactRunsLockedDown", "[vtextension][compile-cache]")
{
#ifndef VTEXTENSION_TEST_MODULE_DIR
    SKIP("the bundled extensions are not built");
#else
    #ifndef VTEXTENSION_HELPER_KEEPS_COMPILED_CODE
    SKIP("this extension host keeps no compiled code");
    #else
    // The code one host compiled, kept on disk, is what a later host -- as a later Contour would start it --
    // takes back and runs, inside the sandbox it locked down in before it said Hello.
    if (process::testing::helperLockdown() != LockdownRequirement::RequireLockedDown)
        SKIP("this build or system provides no sandbox for the extension host");
        #ifdef __linux__
    // Without Landlock the host locks down by its filter alone, and would prove only that.
    if (landlockAbi() == 0)
        SKIP("this kernel has no Landlock");
        #endif
    auto const& composition = process::testing::binaryComposition();
    auto const killsBefore = killsSoFar();
    auto const uncleanBefore = composition.supervisor().counters().uncleanExits;
    auto const directory = core::testing::ScopedTempDir { "contour_kept_artifact" };
    auto const cacheOver = [&] {
        return vtextension::wasm::remote::testing::observedNativeCompileCache(directory.path(),
                                                                              core::defaultSteadyClock());
    };

    // Nothing kept yet: the host compiles, and the parent keeps the code on disk.
    auto const first = cacheOver();
    auto const compiler = renderPlasmaLockedDown(first);
    auto const compiled = first->observations();
    CHECK(compiled.finds == 1);
    CHECK(compiled.hits == 0);
    REQUIRE(compiled.stores.size() == 1);
    CHECK(compiled.drops.empty());
    auto const key = compiled.stores.front();
    auto const entry = directory / std::format("{}.artifact", key.hex);
    CHECK(std::filesystem::is_regular_file(entry));

    // Another host, through another cache over the same directory, is sent the kept code and takes it: a
    // Loaded that said `Compiled` would have dropped it and stored anew (ObservedCompileCache.hpp).
    auto const second = cacheOver();
    auto const taker = renderPlasmaLockedDown(second);
    CHECK(taker != compiler);
    auto const taken = second->observations();
    CHECK(taken.finds == 1);
    CHECK(taken.hits == 1);
    CHECK(taken.stores.empty());

    // Both hosts exit on their own, neither filter nor sandbox having stopped either; the code stays kept.
    CHECK(composition.awaitEveryHelperReaped());
    CHECK(second->observations().drops.empty());
    CHECK(std::filesystem::is_regular_file(entry));
    CHECK(killsSoFar() == killsBefore);
    CHECK(composition.supervisor().counters().uncleanExits == uncleanBefore);
    #endif
#endif
}
