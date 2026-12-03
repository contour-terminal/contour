// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The shape a session log's lines are bound to the run by; only AgentSessionLog.cpp includes this header.
/// Glaze reflects only types with linkage, so it cannot sit in that file's anonymous namespace.

#include <optional>
#include <string>

namespace contour::cli::detail
{

/// The binding read: the directory an entry was written in.
struct CwdField
{
    std::optional<std::string> cwd;
};

} // namespace contour::cli::detail
