// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// How a session log's lines are read, by AgentSessionLog.cpp and by each verb that reads a log, and the
/// shape a line is bound to the run by. Glaze reflects only types with linkage, so that shape cannot sit in
/// an anonymous namespace.

#include <contour/cli/AgentSessionLog.hpp>

#include <optional>
#include <string>

#include <glaze/glaze.hpp>

namespace contour::cli::detail
{

/// Unknown keys skipped, nothing past the line read.
inline constexpr auto LineReadOptions =
    glz::opts { .null_terminated = false, .error_on_unknown_keys = false };

/// As LineReadOptions, and stopping once every key of the shape read into is read, so that a line cut at
/// MaxLogLineBytes still names what precedes the cut.
inline constexpr auto PartialLineReadOptions =
    glz::opts { .null_terminated = false, .error_on_unknown_keys = false, .partial_read = true };

/// The binding read: the directory an entry was written in.
struct CwdField
{
    std::optional<std::string> cwd;
};

} // namespace contour::cli::detail
