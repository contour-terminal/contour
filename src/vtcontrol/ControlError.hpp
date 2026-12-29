// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <vtcontrol/EnumTable.hpp>

namespace vtcontrol
{

/// Why a control call failed.
enum class ControlErrorCode : uint8_t
{
    BadRequest = 0, ///< The request is malformed: an unknown key, a wrong type, a bad value.
    MethodNotFound, ///< No such method.
    NotFound,       ///< The target names an object that does not exist.
    Ambiguous,      ///< The target matches more than one object; `candidates` lists them.
    Unsupported,    ///< The method exists but this daemon or object cannot do it.
    Forbidden,      ///< The connection's grants do not cover the method.
    Failed,         ///< Anything else.
    /// A limit is reached; the call may succeed later. The connection holds as many subscriptions or waits as
    /// it may (end one first), or the windows were asked about a daemon extension too recently and have not
    /// answered (ask again once the re-ask interval passed).
    LimitReached,
    NotPending, ///< The daemon extension waits for no answer: there is nothing to ask the windows.
};

template <>
struct EnumTable<ControlErrorCode>
{
    static constexpr std::array Rows {
        EnumName { ControlErrorCode::BadRequest, "badRequest" },
        EnumName { ControlErrorCode::MethodNotFound, "methodNotFound" },
        EnumName { ControlErrorCode::NotFound, "notFound" },
        EnumName { ControlErrorCode::Ambiguous, "ambiguous" },
        EnumName { ControlErrorCode::Unsupported, "unsupported" },
        EnumName { ControlErrorCode::Forbidden, "forbidden" },
        EnumName { ControlErrorCode::Failed, "failed" },
        EnumName { ControlErrorCode::LimitReached, "limitReached" },
        EnumName { ControlErrorCode::NotPending, "notPending" },
    };
};

/// A failed control call: a code, a message for people, and the candidates of an ambiguous target.
struct ControlError
{
    ControlErrorCode code = ControlErrorCode::Failed; ///< Why the call failed.
    std::string message;                              ///< What went wrong, for a person.
    std::vector<std::string> candidates;              ///< Object ids an `Ambiguous` target matched.

    /// Two errors are equal when code, message and candidates are. Also what makes
    /// `std::expected<T, ControlError>` comparable: MSVC's library declares that comparison without the
    /// constraint the standard gives it, so clang-cl instantiates its `noexcept` (for a Catch2 `REQUIRE`) and
    /// fails where `ControlError` has no `==`.
    [[nodiscard]] bool operator==(ControlError const&) const = default;
};

} // namespace vtcontrol
