// SPDX-License-Identifier: Apache-2.0
//
// Test-only: the extensions Contour ships, by the name a configuration selects each by and the module the
// build makes of it: one table for the suites that run them and the measurements that load them.
#pragma once

#include <string_view>
#include <vector>

namespace vtextension::testing
{

/// One bundled extension: the name a configuration selects it by, which is the name it is installed under.
struct BundledExtension
{
    std::string_view name;                  ///< `<name>.wasm` in the bundled directory.
    std::string_view artifact;              ///< What cargo calls the module it builds.
    std::vector<std::string_view> commands; ///< The commands its manifest declares.
};

/// @return Every extension Contour ships.
[[nodiscard]] inline std::vector<BundledExtension> bundledExtensions()
{
    return {
        { .name = "clock", .artifact = "clock.wasm", .commands = {} },
        { .name = "git", .artifact = "git.wasm", .commands = { "status" } },
        { .name = "sysload", .artifact = "sysload.wasm", .commands = { "uptime", "cpu-windows" } },
        { .name = "agent-status", .artifact = "agent_status.wasm", .commands = {} },
        { .name = "plasma", .artifact = "plasma.wasm", .commands = {} },
    };
}

} // namespace vtextension::testing
