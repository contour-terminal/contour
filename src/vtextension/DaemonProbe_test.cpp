// SPDX-License-Identifier: Apache-2.0
//
// Contour's own daemon-world guest (extensions/testing/daemon-probe), loaded and run on the daemon engine of
// this build's runtime. Built only where guests are (CONTOUR_WASM_GUESTS); elsewhere these cases are compiled
// out.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include <vtextension/CompiledExtension.hpp>
#include <vtextension/DaemonImports.hpp>
#include <vtextension/DaemonInstance.hpp>
#include <vtextension/DaemonLimits.hpp>
#include <vtextension/DaemonWorld.hpp>
#include <vtextension/Engine.hpp>
#include <vtextension/ExtensionLimits.hpp>
#include <vtextension/World.hpp>
#include <vtextension/testing/FakeDaemonHostServices.hpp>
#include <vtextension/testing/GuestModuleCheck.hpp>
#include <vtextension/testing/Harness.hpp>
#include <vtextension/testing/TestModules.hpp>
#include <vtextension/wasm/DefaultBackend.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>

#ifdef CONTOUR_DAEMON_PROBE_WASM

using namespace vtextension;

TEST_CASE("DaemonProbe: the guest loads, and its self-test crosses every import", "[daemon][guest][probe]")
{
    auto const module = vtextension::testing::readModuleFile(CONTOUR_DAEMON_PROBE_WASM);
    CHECK(vtextension::testing::daemonGuestModuleProblems(module).empty());

    // The toolchain's `target_features` custom section, the last of the module's, names what the module
    // needs of the runtime: a toolchain change that drops one of these would otherwise go unseen.
    auto const bytes = std::string_view { reinterpret_cast<char const*>(module.data()), module.size() };
    auto const section = bytes.find("target_features");
    REQUIRE(section != std::string_view::npos);
    for (auto const feature: { "bulk-memory", "sign-ext", "nontrapping-fptoint" })
    {
        CAPTURE(feature);
        CHECK(bytes.substr(section).contains(feature));
    }

    auto const backend = wasm::makeDefaultBackend(wasm::BackendConfig {});
    auto const limits = daemonWorldLimits();
    auto const engine = Engine::create(*backend, World::Daemon, limits);
    REQUIRE(engine.has_value());
    auto const thread = vtextension::testing::preparedThread(*backend);
    auto const compiled = CompiledExtension::load(**engine, {}, module, nullptr);
    REQUIRE(compiled.has_value());
    REQUIRE((*compiled)->manifest().has_value());
    CHECK((*compiled)->manifest()->name == "daemon-probe");

    auto services = vtextension::testing::FakeDaemonHostServices {};
    auto const instance = DaemonInstance::create(*compiled, services, **engine, limits);
    REQUIRE(instance.has_value());
    REQUIRE((*instance)
                ->load("{}",
                       DaemonHostInfo {
                           .roots = {}, .home = "/home/u", .utcOffsetMinutes = 0, .selfPrograms = {} })
                .has_value());
    CHECK(services.logged.front().message == "daemon-probe loaded");

    // The `selftest` action: the guest calls every import once and reports how many it reached.
    services.actions = { ActionInfo { .id = "selftest", .origin = 7 } };
    REQUIRE((*instance)->update(DaemonHint::Actions).has_value());

    for (auto const& row: DaemonImportRows)
    {
        CAPTURE(row.name);
        CHECK(std::ranges::contains(services.calls, row.import));
    }
    auto const total = std::to_string(DaemonImportRows.size());
    CHECK(services.summary.first == "selftest " + total + "/" + total);
}

TEST_CASE("DaemonProbe: command lines typed into the tab open a pane, key it and send to it, and report",
          "[daemon][guest][probe]")
{
    auto const module = vtextension::testing::readModuleFile(CONTOUR_DAEMON_PROBE_WASM);
    auto const backend = wasm::makeDefaultBackend(wasm::BackendConfig {});
    auto const limits = daemonWorldLimits();
    auto const engine = Engine::create(*backend, World::Daemon, limits);
    REQUIRE(engine.has_value());
    auto const thread = vtextension::testing::preparedThread(*backend);
    auto const compiled = CompiledExtension::load(**engine, {}, module, nullptr);
    REQUIRE(compiled.has_value());

    auto services = vtextension::testing::FakeDaemonHostServices {};
    services.servedTabs = { TabInfo { .tab = "tab-1", .scheme = "probe", .cols = 60, .rows = 12 } };
    auto const instance = DaemonInstance::create(*compiled, services, **engine, limits);
    REQUIRE(instance.has_value());
    REQUIRE(
        (*instance)
            ->load("{}",
                   DaemonHostInfo { .roots = {}, .home = "/h", .utcOffsetMinutes = 0, .selfPrograms = {} })
            .has_value());

    auto const typed =
        std::string_view { ":pane agent /w t1 model=m\r:key last 2\r:send last hello there\r" };
    services.tabInput = ByteList(typed.begin(), typed.end());
    REQUIRE((*instance)->update(DaemonHint::Tabs).has_value());

    REQUIRE(services.paneOpens.size() == 1);
    CHECK(services.paneOpens.front().paneTemplate == "agent");
    CHECK(services.paneOpens.front().tag == "t1");
    CHECK(services.paneKeys == std::vector { std::pair { std::string { "pane-1" }, PaneKeyName::Digit2 } });
    CHECK(services.paneSends
          == std::vector { std::pair { std::string { "pane-1" }, std::string { "hello there" } } });
    CHECK(services.summary.second.contains("last: send last: ok"));

    // A refusal is the outcome, not a silent log line.
    services.paneId = std::unexpected(HostError::NotSupportedYet);
    auto const refused = std::string_view { ":pane agent /w t2\r" };
    services.tabInput = ByteList(refused.begin(), refused.end());
    REQUIRE((*instance)->update(DaemonHint::Tabs).has_value());
    CAPTURE(services.summary.second);
    CHECK(services.summary.second.contains("last: pane t2: not-supported-yet"));
}

#endif
