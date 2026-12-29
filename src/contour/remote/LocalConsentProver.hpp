// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// How a window of this machine proves to its local daemon that it may answer a daemon extension's
/// question: by reading the key the daemon keeps for its run, in a directory no pane's environment names.

#include <filesystem>

#include <vthost/DaemonConsentKey.hpp>

namespace contour::remote
{

/// Makes the prover of a window attached to the local daemon at @p socket: as each hello arrives, it reads
/// the key of the run the hello names and proves it over the hello's nonce. A key that cannot be read (a
/// daemon of another user, one whose state directory is unreadable, a run that left none) is logged, and the
/// window then proves nothing, so the daemon asks it nothing.
/// @param files The consent directory's files; borrowed, it must outlive the prover.
/// @param directory The daemon's consent key directory (vthost::daemonConsentKeyDirectory()).
/// @param socket The daemon's socket, canonical: a proof is bound to it.
/// @return The prover.
[[nodiscard]] vthost::ConsentProver makeLocalConsentProver(vthost::IConsentKeyFiles const& files,
                                                           std::filesystem::path directory,
                                                           std::filesystem::path socket);

} // namespace contour::remote
