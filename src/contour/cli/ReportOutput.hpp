// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// How a verb that reports prints its report: the one choice every `--json` flag makes.

#include <cstdint>

namespace contour::cli
{

/// How a verb prints what it reports.
enum class ReportOutput : uint8_t
{
    Text = 0, ///< For a person.
    Json,     ///< For an extension or a script: the verb's versioned JSON.
};

} // namespace contour::cli
