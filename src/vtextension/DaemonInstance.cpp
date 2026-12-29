// SPDX-License-Identifier: Apache-2.0
#include <vtextension/DaemonInstance.hpp>

#include <core/Assert.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <vtextension/CanonicalAbi.hpp>
#include <vtextension/ControlImports.hpp>
#include <vtextension/DaemonImports.hpp>
#include <vtextension/DaemonServing.hpp>
#include <vtextension/World.hpp>

namespace vtextension
{

namespace
{
    static_assert(abi::Codec<std::string>::FlatCount + abi::Codec<DaemonHostInfo>::FlatCount
                      <= MaxFlatParameters,
                  "load takes its configuration and the host's information flat");
} // namespace

/// The daemon world's imports: each receives the core-wasm parameters the Canonical ABI flattens its WIT
/// signature to (DaemonImportRow::parameterCount), lifts them, calls the IDaemonHostServices method that
/// serves it, and stores the answer at the result address the guest passes last. A guest that breaks the
/// ABI (an address outside its memory, a string that is not UTF-8, an unknown enum case) traps.
struct DaemonInstance::HostCalls
{
    /// What runs one import, given its flat arguments (as many as its row says).
    using Handler = abi::Result<void> (*)(DaemonInstance& instance, std::span<uint32_t const> arguments);

    /// Whether the guest's deadline runs while an import is served.
    enum class DeadlineUse : uint8_t
    {
        Running, ///< The time is the guest's: the deadline keeps running.
        Paused,  ///< The time is the disk's (a durable write): the deadline stands still.
    };

    /// One import's handler, and the parameters it was built to take.
    struct Served
    {
        Handler run;             ///< What runs the import.
        uint32_t parameterCount; ///< How many core-wasm parameters its signature gives it.
    };

    /// Serves the import whose IDaemonHostServices method is @p Method: lifts its parameters, calls it, and
    /// stores what it returns where the guest said, if it returns anything.
    template <auto Method, DeadlineUse Use>
    static abi::Result<void> serve(DaemonInstance& instance, std::span<uint32_t const> arguments)
    {
        using Signature = serving::SignatureOf<Method>;
        return Signature::lift(instance._guest.memory(), arguments)
            .and_then([&](Signature::Lifted lifted) -> abi::Result<void> {
                auto const call = [&]() -> decltype(auto) {
                    return Signature::call(instance._services, Method, lifted);
                };
                using Returned = std::invoke_result_t<decltype(call)>;
                // A result is stored at the address the guest passes last: an import whose result would
                // flatten to one value takes no such address, and its result would land on a parameter.
                static_assert(std::is_void_v<Returned> || Signature::HasResultAddress,
                              "a served import's result goes through memory, at its result address");
                if constexpr (std::is_void_v<Returned>)
                {
                    call();
                    return {};
                }
                else
                {
                    auto answer = Use == DeadlineUse::Paused
                                      ? instance._guest.pauseDeadline(call)
                                      : abi::Result<Returned> { std::in_place, call() };
                    return std::move(answer).and_then([&](Returned const& value) {
                        return abi::Codec<Returned>::store(instance._guest.memory(), arguments.back(), value);
                    });
                }
            });
    }

    /// The handler of the import served by @p Method.
    template <auto Method, DeadlineUse Use = DeadlineUse::Running>
    static constexpr Served ServedBy = { .run = &serve<Method, Use>,
                                         .parameterCount = serving::parameterCountOf<Method>() };

    /// What runs each import, indexed by DaemonImport.
    static constexpr auto Handlers = std::array<Served, DaemonImportRows.size()> {
        ServedBy<&IDaemonHostServices::log>,
        ServedBy<&IDaemonHostServices::wake>,
        ServedBy<&IDaemonHostServices::now>,
        ServedBy<&IDaemonHostServices::procStart>,
        ServedBy<&IDaemonHostServices::procs>,
        ServedBy<&IDaemonHostServices::procTake>,
        ServedBy<&IDaemonHostServices::procRelease>,
        ServedBy<&IDaemonHostServices::storeGet>,
        ServedBy<&IDaemonHostServices::storeSet, DeadlineUse::Paused>,
        ServedBy<&IDaemonHostServices::storeRemove, DeadlineUse::Paused>,
        ServedBy<&IDaemonHostServices::storeKeys>,
        ServedBy<&IDaemonHostServices::paneOpen>,
        ServedBy<&IDaemonHostServices::paneClose>,
        ServedBy<&IDaemonHostServices::panes>,
        ServedBy<&IDaemonHostServices::tabOpen>,
        ServedBy<&IDaemonHostServices::tabClose>,
        ServedBy<&IDaemonHostServices::tabReveal>,
        ServedBy<&IDaemonHostServices::tabs>,
        ServedBy<&IDaemonHostServices::tabRead>,
        ServedBy<&IDaemonHostServices::tabWrite>,
        ServedBy<&IDaemonHostServices::actionsTake>,
        ServedBy<&IDaemonHostServices::summarySet>,
        ServedBy<&IDaemonHostServices::paneReveal>,
        ServedBy<&IDaemonHostServices::fileRead>,
        ServedBy<&IDaemonHostServices::paneSend>,
        ServedBy<&IDaemonHostServices::paneKey>,
        ServedBy<&IDaemonHostServices::urlOpen>,
    };

    /// @return Whether the handler of @p row was built for as many parameters as the row declares: the
    ///         table and the rows list the imports in one order.
    [[nodiscard]] static constexpr bool matchesRow(DaemonImportRow const& row)
    {
        return Handlers.at(std::to_underlying(row.import)).parameterCount == row.parameterCount;
    }
};

DaemonInstance::DaemonInstance(PrivateTag /*unused*/,
                               std::shared_ptr<CompiledExtension const> compiled,
                               IDaemonHostServices& services,
                               IDeadlineWatchdog& watchdog,
                               ExtensionLimits limits):
    _compiled { std::move(compiled) },
    _services { services },
    _limits { limits },
    _guest { _compiled->engine().backend(), watchdog, _limits }
{
}

DaemonInstance::~DaemonInstance() = default;

std::expected<std::unique_ptr<DaemonInstance>, ExtensionError> DaemonInstance::create(
    std::shared_ptr<CompiledExtension const> compiled,
    IDaemonHostServices& services,
    IDeadlineWatchdog& watchdog,
    ExtensionLimits limits)
{
    Require(compiled != nullptr && compiled->engine().world() == World::Daemon);
    // The memory and stack caps are the engine's runtime's: an instance cannot be held to others.
    auto const& engineLimits = compiled->engine().limits();
    Require(limits.memoryBytes == engineLimits.memoryBytes && limits.stackBytes == engineLimits.stackBytes);
    auto instance =
        std::make_unique<DaemonInstance>(PrivateTag {}, std::move(compiled), services, watchdog, limits);
    return instance->instantiate().transform([&] { return std::move(instance); });
}

std::expected<void, ExtensionError> DaemonInstance::instantiate()
{
    if (auto instantiated = _guest.instantiate(*_compiled, *this); !instantiated)
        return instantiated;
    auto const load = _guest.function("load");
    auto const update = _guest.function("update");
    // The world check found them; a runtime that cannot is one that cannot instantiate the module.
    if (!load || !update)
        return std::unexpected(ExtensionError::InvalidComponent);
    _exports = Exports { .load = *load, .update = *update };
    return _guest.initialize();
}

std::expected<void, ExtensionError> DaemonInstance::callHost(std::size_t functionIndex,
                                                             std::span<uint32_t const> arguments) noexcept
{
    // A handler out of step with its row does not compile.
    static_assert(std::ranges::all_of(DaemonImportRows, &HostCalls::matchesRow),
                  "every daemon import's handler takes the parameters its row declares");

    return _guest.dispatch(functionIndex, arguments, daemonHostFunctions(), [&](std::size_t index) {
        return HostCalls::Handlers.at(index).run(*this, arguments);
    });
}

std::expected<void, ExtensionError> DaemonInstance::load(std::string_view configJson,
                                                         DaemonHostInfo const& info)
{
    return _guest.invoke(_limits.loadDeadline,
                         _exports.load,
                         detail::GuestCall::ReturnsNothing,
                         std::string(configJson),
                         info);
}

std::expected<void, ExtensionError> DaemonInstance::update(DaemonHint hint)
{
    return _guest.invoke(_limits.callDeadline, _exports.update, detail::GuestCall::ReturnsNothing, hint);
}

} // namespace vtextension
