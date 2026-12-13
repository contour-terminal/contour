// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// A daemon extension's palette rows, from the presence its daemon reported. The wire's vocabulary stops
/// here: command/ is Qt-free and knows no PDU, and takes the rows as ExtensionRow.

#include <contour/command/CommandCatalog.hpp>

#include <vector>

#include <vthost/proto/Pdu.hpp>

namespace contour::window
{

/// The palette rows of one daemon extension, by where it stands, from one table: running or stopped, each
/// declared action under its own title (a stopped one is started when invoked); waiting for its grant, one
/// row "{title}: grant access…"; disabled, one row "{title}: restart extension" -- those two naming no
/// action; unavailable (denied, or failed), none.
/// @param presence The extension as its daemon reported it.
/// @return Its rows.
[[nodiscard]] std::vector<command::ExtensionRow> extensionRowsOf(
    vthost::proto::WireExtensionPresence const& presence);

} // namespace contour::window
