// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// How an import of the daemon world is served from its IDaemonHostServices method: what the method's
/// parameters lift to, how many flat values they and the result take, and how a lifted tuple is handed to the
/// method. The method's own signature is the single source: an import is a method pointer, and adding one
/// adds neither a lifting routine nor a parameter count to be kept in step with it.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <vtextension/CanonicalAbi.hpp>
#include <vtextension/Event.hpp>
#include <vtextension/IDaemonHostServices.hpp>

namespace vtextension::serving
{

/// What a method parameter of type @p P is lifted from the guest as: its owning counterpart.
template <typename P>
struct LiftedAs
{
    using Type = std::decay_t<P>; ///< Lifted as it is.
};

template <>
struct LiftedAs<std::string_view>
{
    using Type = std::string; ///< A string, read into the host.
};

template <>
struct LiftedAs<std::span<uint8_t const>>
{
    using Type = ByteList; ///< A list of bytes, read into the host.
};

template <>
struct LiftedAs<std::optional<std::string_view>>
{
    using Type = std::optional<std::string>; ///< An optional string, read into the host.
};

template <>
struct LiftedAs<std::chrono::milliseconds>
{
    using Type = uint32_t; ///< A `u32` of milliseconds.
};

/// Lifts every @p Ts from @p reader, in order, stopping at the first that fails.
/// @return The values; or why the first one that cannot be lifted could not.
template <typename... Ts>
[[nodiscard]] abi::Result<std::tuple<Ts...>> liftAll(abi::IGuestMemory& memory, abi::FlatReader& reader)
{
    auto values = std::tuple<Ts...> {};
    auto lifted = abi::Result<void> {};
    [&]<std::size_t... Index>(std::index_sequence<Index...> /*unused*/) {
        (void) ((lifted = abi::Codec<Ts>::liftFlat(memory, reader).transform([&](Ts value) {
                    std::get<Index>(values) = std::move(value);
                }),
                 lifted.has_value())
                && ...);
    }(std::index_sequence_for<Ts...> {});
    return lifted.transform([&] { return std::move(values); });
}

/// @return @p value, as the reference it is: what a `decltype(auto)` return needs to hand on, where a
///         parenthesised name would read as redundant.
template <typename T>
[[nodiscard]] T& byReference(T& value) noexcept
{
    return value;
}

/// @return What @p lifted is, as the method's parameter of type @p P takes it.
template <typename P, typename L>
[[nodiscard]] decltype(auto) argumentFor(L& lifted)
{
    if constexpr (std::is_same_v<P, std::chrono::milliseconds>)
        return std::chrono::milliseconds { lifted };
    else if constexpr (std::is_same_v<P, std::optional<std::string_view>>)
        return lifted.transform([](std::string const& text) { return std::string_view { text }; });
    else
        return byReference(lifted); // by reference: a string_view or a span of bytes borrows what was lifted
}

/// The signature of one IDaemonHostServices method: @p R is what it returns, @p Ps its parameters.
template <typename R, typename... Ps>
struct Signature
{
    /// What the parameters lift to, in order.
    using Lifted = std::tuple<typename LiftedAs<Ps>::Type...>;

    /// How many flat values the parameters take.
    static constexpr std::size_t FlatParameterCount =
        (std::size_t { 0 } + ... + abi::Codec<typename LiftedAs<Ps>::Type>::FlatCount);

    /// Whether the import takes the address its result is stored at as a last parameter: the Canonical ABI
    /// returns at most one flat value, so a result that flattens to more goes through memory.
    static constexpr bool HasResultAddress = [] {
        if constexpr (std::is_void_v<R>)
            return false;
        else
            return abi::Codec<R>::FlatCount > 1;
    }();

    /// How many parameters the import's core-wasm function takes.
    static constexpr auto ParameterCount =
        static_cast<uint32_t>(FlatParameterCount + (HasResultAddress ? 1 : 0));

    /// Lifts the parameters from @p arguments, which holds at least FlatParameterCount flat values.
    /// @return The lifted parameters; or why the guest broke the ABI.
    [[nodiscard]] static abi::Result<Lifted> lift(abi::IGuestMemory& memory,
                                                  std::span<uint32_t const> arguments)
    {
        auto reader = abi::FlatReader(arguments.first(FlatParameterCount));
        return liftAll<typename LiftedAs<Ps>::Type...>(memory, reader);
    }

    /// Calls @p method of @p services with the lifted parameters.
    template <typename Method>
    static decltype(auto) call(IDaemonHostServices& services, Method method, Lifted& lifted)
    {
        return [&]<std::size_t... Index>(std::index_sequence<Index...> /*unused*/) -> decltype(auto) {
            return (services.*method)(argumentFor<Ps>(std::get<Index>(lifted))...);
        }(std::index_sequence_for<Ps...> {});
    }
};

/// @return The signature of @p method.
template <typename R, typename... Ps>
[[nodiscard]] constexpr auto signatureOf(R (IDaemonHostServices::* /*method*/)(Ps...)) noexcept
    -> Signature<R, Ps...>
{
    return {};
}

/// The signature of the IDaemonHostServices method @p Method.
template <auto Method>
using SignatureOf = decltype(signatureOf(Method));

/// @return How many core-wasm parameters the import served by @p Method takes: its parameters' flat values,
///         and the address of its result if that does not flatten to one value.
template <auto Method>
[[nodiscard]] constexpr uint32_t parameterCountOf() noexcept
{
    return SignatureOf<Method>::ParameterCount;
}

} // namespace vtextension::serving
