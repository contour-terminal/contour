// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Reads what a test client is sent, PDU by PDU: the one decoding loop every native-protocol test reads with.

#include <core/async/Task.hpp>
#include <core/net/EventLoop.hpp>
#include <core/net/ISocket.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <utility>
#include <vector>

#include <vthost/proto/Pdu.hpp>

namespace vthost::testing
{

/// How a test client reads: as fast as the transport delivers, unless it is told to pause.
///
/// A client that pauses before every read keeps a frame larger than a bounded transport in flight
/// across that many pauses — the way to hold a server's send queue in a given state for longer
/// than a timer of its own takes to fire.
struct ReadPacing
{
    core::net::EventLoop* loop = nullptr; ///< What to pause on; null reads without pausing.
    std::chrono::milliseconds pause {};   ///< How long each pause lasts.
    std::size_t chunk = 4096;             ///< The most one read takes.
};

/// What a collector consults after each decoded frame: true once it has what it waits for.
using CollectDone = std::function<bool(std::vector<proto::DecodedFrame> const&)>;

/// @return A CollectDone that never says to stop: the reader reads until the stream ends.
[[nodiscard]] inline CollectDone untilTheEnd()
{
    return [](std::vector<proto::DecodedFrame> const&) {
        return false;
    };
}

/// @param matches What the frame waited for is.
/// @return A CollectDone that says to stop once any frame read so far @p matches.
[[nodiscard]] inline CollectDone untilAny(std::function<bool(proto::DecodedFrame const&)> matches)
{
    return [matches = std::move(matches)](std::vector<proto::DecodedFrame> const& frames) {
        return std::ranges::any_of(frames, matches);
    };
}

/// Decodes the PDUs @p client is sent into @p out until @p done says to stop, the stream ends, or what
/// arrived is no PDU.
/// @param client The reading end.
/// @param done Consulted before each read; the reader stops once it returns true.
/// @param out Where the decoded frames go, in order.
/// @param pacing How fast it reads.
inline core::async::Task<void> decodeUntil(core::net::ISocket* client,
                                           CollectDone done,
                                           std::vector<proto::DecodedFrame>* out,
                                           ReadPacing pacing = {})
{
    auto buffer = std::vector<std::byte> {};
    auto scratch = std::vector<std::byte>(pacing.chunk);
    while (!done(*out))
    {
        auto decoded = proto::decodePdu(buffer);
        if (decoded)
        {
            buffer.erase(buffer.begin(), buffer.begin() + static_cast<long>(decoded->consumed));
            out->push_back(std::move(*decoded));
            continue;
        }
        if (decoded.error() != proto::DecodeError::NeedMoreData)
            break;
        if (pacing.loop != nullptr)
            co_await pacing.loop->delay(pacing.pause);
        auto const n = co_await client->read(scratch);
        if (!n.has_value() || *n == 0)
            break;
        buffer.insert(buffer.end(), scratch.begin(), scratch.begin() + static_cast<long>(*n));
    }
}

} // namespace vthost::testing
