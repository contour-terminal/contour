// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// What is in front of a session's terminal (vtpty::ForegroundActivity) as it travels on the native protocol,
/// in SessionForeground -- single-sourced so the daemon's capture and the client's apply cannot disagree.
///
/// Decoding is TOTAL: the byte arrives as a peer chose it, and one this build does not name reads as Unknown,
/// which never lets a pane close as idle.

#include <vtpty/ForegroundProcess.hpp>

#include <cstdint>
#include <string>
#include <utility>

#include <vthost/proto/Pdu.hpp>

namespace vthost
{

/// @param session The session's id.
/// @param activity What is in front of its terminal.
/// @return The PDU that states it.
[[nodiscard]] inline proto::SessionForeground foregroundToWire(uint64_t session,
                                                               vtpty::ForegroundActivity activity)
{
    return { .session = session,
             .state = std::to_underlying(activity.state),
             .program = std::move(activity.program) };
}

/// @param wire A SessionForeground as it arrived.
/// @return What it states; Unknown for a state this build does not know, and a name only beside Running.
[[nodiscard]] inline vtpty::ForegroundActivity foregroundFromWire(proto::SessionForeground const& wire)
{
    switch (static_cast<vtpty::ForegroundState>(wire.state))
    {
        case vtpty::ForegroundState::Unknown: break;
        case vtpty::ForegroundState::Idle: return { .state = vtpty::ForegroundState::Idle, .program = {} };
        case vtpty::ForegroundState::Running:
            return { .state = vtpty::ForegroundState::Running, .program = wire.program };
    }
    return {};
}

} // namespace vthost
