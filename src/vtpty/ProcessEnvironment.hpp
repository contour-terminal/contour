// SPDX-License-Identifier: Apache-2.0
//
// This process's environment, as the commands and panes it starts inherit it.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vtpty
{

/// What becomes of the entries of an environment whose names begin with `=`: on Windows, the hidden
/// per-drive directories (`=C:=C:\…`). POSIX has none.
enum class HiddenEntries : uint8_t
{
    Dropped = 0, ///< Left out: they are no variables a child could be meant to inherit by name.
    Kept,        ///< Kept: what a child's environment block carries, so that it finds each drive's directory.
};

/// @param hidden What becomes of the hidden entries.
/// @return This process's environment, each variable as `NAME=value` in UTF-8, in the order the platform
///         keeps it.
[[nodiscard]] std::vector<std::string> processEnvironmentEntries(
    HiddenEntries hidden = HiddenEntries::Dropped);

} // namespace vtpty
