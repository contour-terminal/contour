// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The shapes `contour agent transcript` reads from a session log and writes as format 1; only
/// AgentTranscript.cpp includes this header. Glaze reflects only types with linkage, so these cannot sit in
/// that file's anonymous namespace.

#include <contour/cli/AgentTranscript.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <glaze/glaze.hpp>

namespace contour::cli::detail
{

/// The first read of every line: its type, from what was kept of it.
struct TypeField
{
    std::string type;
};

struct MessageFields
{
    std::optional<glz::generic> content;
};

/// What a line that may be shown is read into; every other key is skipped.
struct LineFields
{
    std::string type;
    std::optional<std::string> subtype;
    std::optional<std::string> timestamp;
    std::optional<std::string> version;
    std::optional<bool> isMeta;
    std::optional<bool> isSidechain;
    std::optional<bool> isCompactSummary;
    std::optional<MessageFields> message;
};

/// One block of a message's content, as far as counting entries needs it: the rest is skipped unread.
struct BlockShape
{
    std::string type;
    std::optional<bool> isError;
};

/// A line's `message`, to the shape of its content.
struct MessageShape
{
    std::optional<std::variant<std::string, std::vector<BlockShape>>> content;
};

/// What every line is read into first, in one pass: enough to count its entries, to skip the ones before and
/// after the requested page, and to tell which directory it was written in. Only an entry that is shown is
/// read again, into LineFields, for its text. A line this shape cannot hold is read as LineFields alone.
struct LineShape
{
    std::string type;
    std::optional<std::string> subtype;
    std::optional<std::string> timestamp;
    std::optional<std::string> version;
    std::optional<std::string> cwd;
    std::optional<bool> isMeta;
    std::optional<bool> isSidechain;
    std::optional<bool> isCompactSummary;
    std::optional<MessageShape> message;
};

struct WireEntry
{
    std::string_view kind;
    std::string_view time;
    std::optional<int32_t> offset; ///< Minutes east of UTC the local time had then; absent: no UTC time.
    std::string_view text;
};

/// Format 1, its keys in their contract order.
struct WirePage
{
    uint32_t format = TranscriptFormat;
    std::string_view session;
    std::string_view writtenBy;
    uint32_t page = 1;
    uint32_t pages = 1;
    std::size_t notUnderstood = 0;
    std::vector<WireEntry> entries;
};

} // namespace contour::cli::detail

// Glaze finds each table by this spelling, as the standard library finds `value_type`.
template <>
struct glz::meta<contour::cli::detail::BlockShape>
{
    using T = contour::cli::detail::BlockShape;
    // NOLINTNEXTLINE(readability-identifier-naming)
    static constexpr auto value = glz::object("type", &T::type, "is_error", &T::isError);
};
