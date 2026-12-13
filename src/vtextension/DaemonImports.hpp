// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The daemon world's imports: `terminal-extensions:daemon/host@0.1.0`, one row per func of the WIT's
/// `host` interface (wit/daemon/world.wit), in the WIT's order. The table is the exact list of imports a
/// daemon-world module may link against; adding an import is adding a row.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <span>
#include <string_view>
#include <utility>

#include <vtextension/DaemonServing.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>

namespace vtextension
{

/// The import module the daemon world's host functions live under: `<package>/<interface>@<version>`.
inline constexpr auto DaemonImportModule = std::string_view { "terminal-extensions:daemon/host@0.1.0" };

/// The daemon packages this host serves; a module importing another version's module is refused.
inline constexpr auto ServedDaemonPackageVersions = std::array { std::string_view { "0.1.0" } };

/// One import of the daemon world, named after its WIT func; the value indexes DaemonImportRows.
enum class DaemonImport : uint8_t
{
    Log,         ///< `log`
    Wake,        ///< `wake`
    Now,         ///< `now`
    ProcStart,   ///< `proc-start`
    Procs,       ///< `procs`
    ProcTake,    ///< `proc-take`
    ProcRelease, ///< `proc-release`
    StoreGet,    ///< `store-get`
    StoreSet,    ///< `store-set`
    StoreRemove, ///< `store-remove`
    StoreKeys,   ///< `store-keys`
    PaneOpen,    ///< `pane-open`
    PaneClose,   ///< `pane-close`
    Panes,       ///< `panes`
    TabOpen,     ///< `tab-open`
    TabClose,    ///< `tab-close`
    TabReveal,   ///< `tab-reveal`
    Tabs,        ///< `tabs`
    TabRead,     ///< `tab-read`
    TabWrite,    ///< `tab-write`
    ActionsTake, ///< `actions-take`
    SummarySet,  ///< `summary-set`
    PaneReveal,  ///< `pane-reveal`
    FileRead,    ///< `file-read`
    PaneSend,    ///< `pane-send`
    PaneKey,     ///< `pane-key`
    UrlOpen,     ///< `url-open`
};

/// One import of the daemon world: what the host registers it as, and the WIT it is generated from.
struct DaemonImportRow
{
    DaemonImport import = DaemonImport::Log; ///< The import this row describes; its value is the row's index.
    std::string_view name;                   ///< The WIT func's name, which is the import's field name.
    uint32_t parameterCount = 0;   ///< The Canonical ABI's flat parameters, the result's address included.
    std::string_view witSignature; ///< The func's line in the WIT, without the trailing `;`.
    wasm::HostDelivery delivery = wasm::HostDelivery::Synchronous; ///< When a backend may run it.
};

/// The daemon world's imports, indexed by DaemonImport.
///
/// `parameterCount` counts the flat parameters the Canonical ABI gives the import's core-wasm function:
/// what the parameters of the IDaemonHostServices method that serves it flatten to (serving::Signature), plus
/// one for the address of a result that flattens to more than one value. It is what `wit-bindgen c`
/// generates for the WIT, and a test pins it. `wake` only records a wish -- it returns nothing the guest
/// reads and reads nothing of its memory -- so a backend may run it once the call returned
/// (wasm::HostDelivery::Deferred); every other import runs when the guest calls it.
inline constexpr auto DaemonImportRows = std::array<DaemonImportRow, 27> {
    // clang-format off
    DaemonImportRow { DaemonImport::Log, "log", serving::parameterCountOf<&IDaemonHostServices::log>(),
        "log: func(level: log-level, message: string)" },
    DaemonImportRow { DaemonImport::Wake, "wake", serving::parameterCountOf<&IDaemonHostServices::wake>(),
        "wake: func(after-ms: u32)", wasm::HostDelivery::Deferred },
    DaemonImportRow { DaemonImport::Now, "now", serving::parameterCountOf<&IDaemonHostServices::now>(),
        "now: func() -> clock-reading" },
    DaemonImportRow { DaemonImport::ProcStart, "proc-start", serving::parameterCountOf<&IDaemonHostServices::procStart>(),
        "proc-start: func(command: string, args: list<tuple<string, string>>, cwd: string, tag: string) -> result<proc-handle, host-error>" },
    DaemonImportRow { DaemonImport::Procs, "procs", serving::parameterCountOf<&IDaemonHostServices::procs>(),
        "procs: func() -> result<list<proc-info>, host-error>" },
    DaemonImportRow { DaemonImport::ProcTake, "proc-take", serving::parameterCountOf<&IDaemonHostServices::procTake>(),
        "proc-take: func(handle: proc-handle, output: proc-stream, offset: u32) -> result<chunk, host-error>" },
    DaemonImportRow { DaemonImport::ProcRelease, "proc-release", serving::parameterCountOf<&IDaemonHostServices::procRelease>(),
        "proc-release: func(handle: proc-handle) -> result<_, host-error>" },
    DaemonImportRow { DaemonImport::StoreGet, "store-get", serving::parameterCountOf<&IDaemonHostServices::storeGet>(),
        "store-get: func(key: string) -> result<option<list<u8>>, host-error>" },
    DaemonImportRow { DaemonImport::StoreSet, "store-set", serving::parameterCountOf<&IDaemonHostServices::storeSet>(),
        "store-set: func(key: string, value: list<u8>) -> result<_, host-error>" },
    DaemonImportRow { DaemonImport::StoreRemove, "store-remove", serving::parameterCountOf<&IDaemonHostServices::storeRemove>(),
        "store-remove: func(key: string) -> result<_, host-error>" },
    DaemonImportRow { DaemonImport::StoreKeys, "store-keys", serving::parameterCountOf<&IDaemonHostServices::storeKeys>(),
        "store-keys: func(prefix: string) -> result<list<string>, host-error>" },
    DaemonImportRow { DaemonImport::PaneOpen, "pane-open", serving::parameterCountOf<&IDaemonHostServices::paneOpen>(),
        "pane-open: func(template: string, args: list<tuple<string, string>>, cwd: string, title: string, tag: string, near: option<string>) -> result<string, host-error>" },
    DaemonImportRow { DaemonImport::PaneClose, "pane-close", serving::parameterCountOf<&IDaemonHostServices::paneClose>(),
        "pane-close: func(pane: string) -> result<_, host-error>" },
    DaemonImportRow { DaemonImport::Panes, "panes", serving::parameterCountOf<&IDaemonHostServices::panes>(),
        "panes: func() -> result<list<pane-info>, host-error>" },
    DaemonImportRow { DaemonImport::TabOpen, "tab-open", serving::parameterCountOf<&IDaemonHostServices::tabOpen>(),
        "tab-open: func(scheme: string, origin: origin) -> result<string, host-error>" },
    DaemonImportRow { DaemonImport::TabClose, "tab-close", serving::parameterCountOf<&IDaemonHostServices::tabClose>(),
        "tab-close: func(tab: string) -> result<_, host-error>" },
    DaemonImportRow { DaemonImport::TabReveal, "tab-reveal", serving::parameterCountOf<&IDaemonHostServices::tabReveal>(),
        "tab-reveal: func(tab: string, origin: origin) -> result<_, host-error>" },
    DaemonImportRow { DaemonImport::Tabs, "tabs", serving::parameterCountOf<&IDaemonHostServices::tabs>(),
        "tabs: func() -> result<list<tab-info>, host-error>" },
    DaemonImportRow { DaemonImport::TabRead, "tab-read", serving::parameterCountOf<&IDaemonHostServices::tabRead>(),
        "tab-read: func(tab: string) -> result<list<u8>, host-error>" },
    DaemonImportRow { DaemonImport::TabWrite, "tab-write", serving::parameterCountOf<&IDaemonHostServices::tabWrite>(),
        "tab-write: func(tab: string, bytes: list<u8>) -> result<_, host-error>" },
    DaemonImportRow { DaemonImport::ActionsTake, "actions-take", serving::parameterCountOf<&IDaemonHostServices::actionsTake>(),
        "actions-take: func() -> result<list<action>, host-error>" },
    DaemonImportRow { DaemonImport::SummarySet, "summary-set", serving::parameterCountOf<&IDaemonHostServices::summarySet>(),
        "summary-set: func(short: string, detail: string) -> result<_, host-error>" },
    DaemonImportRow { DaemonImport::PaneReveal, "pane-reveal", serving::parameterCountOf<&IDaemonHostServices::paneReveal>(),
        "pane-reveal: func(pane: string, origin: origin) -> result<_, host-error>" },
    DaemonImportRow { DaemonImport::FileRead, "file-read", serving::parameterCountOf<&IDaemonHostServices::fileRead>(),
        "file-read: func(root: string, path: string) -> result<file-content, file-error>" },
    DaemonImportRow { DaemonImport::PaneSend, "pane-send", serving::parameterCountOf<&IDaemonHostServices::paneSend>(),
        "pane-send: func(pane: string, text: string) -> result<_, host-error>" },
    DaemonImportRow { DaemonImport::PaneKey, "pane-key", serving::parameterCountOf<&IDaemonHostServices::paneKey>(),
        "pane-key: func(pane: string, key: pane-key-name) -> result<_, host-error>" },
    DaemonImportRow { DaemonImport::UrlOpen, "url-open", serving::parameterCountOf<&IDaemonHostServices::urlOpen>(),
        "url-open: func(url: string, origin: origin) -> result<_, host-error>" },
    // clang-format on
};

static_assert(DaemonImportRows.size() == std::to_underlying(DaemonImport::UrlOpen) + 1U,
              "every DaemonImport has a row");
static_assert(std::ranges::all_of(std::views::iota(std::size_t { 0 }, DaemonImportRows.size()),
                                  [](std::size_t index) {
                                      return std::to_underlying(DaemonImportRows.at(index).import) == index;
                                  }),
              "DaemonImportRows is indexed by the enumerator's value");

/// The daemon world's host functions: one per row of DaemonImportRows, in its order, each under
/// DaemonImportModule, named and counted as its row says.
/// @return The table; it lives as long as the process.
[[nodiscard]] std::span<wasm::HostFunction const> daemonHostFunctions() noexcept;

} // namespace vtextension
