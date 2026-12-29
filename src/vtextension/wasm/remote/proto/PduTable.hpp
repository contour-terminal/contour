// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The one table that says, for every PDU kind, which channels it travels on, which way, how large its body
/// may be, and how it is decoded. A new kind is a new row here and a new alternative in Pdu.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <ranges>
#include <span>
#include <utility>
#include <variant>

#include <vtextension/wasm/remote/proto/Pdu.hpp>
#include <vtextension/wasm/remote/proto/Wire.hpp>

namespace vtextension::wasm::remote::proto
{

/// Decodes one PDU body of type @p Body: every field, then nothing more (`TrailingBytes` otherwise).
/// Defined, and instantiated for every Pdu alternative, in Codec.cpp.
/// @tparam Body The Pdu alternative decoded.
/// @param body The frame's body, after its kind.
/// @return The PDU; why the body is malformed.
template <typename Body>
[[nodiscard]] std::expected<Pdu, DecodeError> decodeBody(std::span<uint8_t const> body);

/// The channels a PDU kind may travel on: one bit per ChannelKind.
enum class ChannelSet : uint8_t
{
    Control = 1U << std::to_underlying(ChannelKind::Control), ///< The control channel alone.
    Lane = 1U << std::to_underlying(ChannelKind::Lane),       ///< A lane alone.
    Either = Control | Lane,                                  ///< Either: a lane, or the control channel.
};

/// @return The largest artifact a Load or a Loaded carries under @p limits: the stream's limit, clamped to
///         MaxArtifactBytes, the most the field itself holds.
[[nodiscard]] constexpr uint64_t artifactBytesCap(PduLimits const& limits) noexcept
{
    return std::min(limits.maxArtifactBytes, MaxArtifactBytes);
}

/// @return The most bytes a Loaded's body may span beside its artifact under @p limits: its descriptions,
///         which repeat the module's names and signatures and so may outgrow the module somewhat.
[[nodiscard]] constexpr uint64_t descriptionBytesCap(PduLimits const& limits) noexcept
{
    return (4 * limits.maxModuleBytes) + 64;
}

/// @return The most bytes a Call's body may span beside its prepared results' block bytes: its arguments,
///         what it asks of the result, and every prepared result's lists at their largest.
[[nodiscard]] constexpr uint64_t callBytesCap() noexcept
{
    constexpr auto PerBlock = uint64_t { MaxVarint32Bytes + MaxVarint64Bytes };
    constexpr auto PerAddress = uint64_t { 3 * MaxVarint32Bytes };
    constexpr auto PerResult = uint64_t { (2 * MaxVarint32Bytes) + (2 * MaxVarint64Bytes) }
                               + (MaxPreparedBlocks * (PerBlock + PerAddress));
    return 64 + (MaxVarint32Bytes * MaxCallValues) + (MaxPreparedResults * PerResult);
}

/// @return The most bytes a CallResult's body may span beside the bytes it copied out: its results and its
///         deferred host calls at their largest.
[[nodiscard]] constexpr uint64_t callResultBytesCap() noexcept
{
    constexpr auto PerHostCall = uint64_t { (MaxVarint32Bytes * (2 + MaxHostParameters)) + MaxVarint64Bytes };
    return 64 + MaxVarint64Bytes + (MaxVarint32Bytes * MaxCallValues) + (MaxDeferredHostCalls * PerHostCall);
}

/// @return How many bytes the blocks of @p call's prepared results hold together.
[[nodiscard]] constexpr uint64_t preparedBytesOf(Call const& call) noexcept
{
    auto total = uint64_t { 0 };
    for (auto const& result: call.prepared)
        for (auto const& block: result.blocks)
            total += block.bytes.size();
    return total;
}

/// Whether a PDU's fields hold to their caps under a stream's limits, beside its body's: the caps a field
/// shares its frame with another under, which the frame's cap alone does not keep apart.
using FieldCaps = bool (*)(Pdu const& pdu, uint64_t bodyBytes, PduLimits const& limits);

/// What the protocol says about one PDU kind.
struct PduRow
{
    PduKind kind;                                                             ///< The kind described.
    ChannelSet channels;                                                      ///< The channels it travels on.
    Direction direction;                                                      ///< The way it travels.
    uint64_t (*sizeCap)(PduLimits const&);                                    ///< Its largest body, in bytes.
    std::expected<Pdu, DecodeError> (*decode)(std::span<uint8_t const> body); ///< Decodes its body.
    FieldCaps fieldCaps = nullptr; ///< Its fields' own caps; none (null) where the body's cap is all.
};

/// One row per PduKind, in kind order: row `i` describes kind `i + 1`, and decodes Pdu alternative `i`.
///
/// A cap bounds a body in bytes, so that a reader refuses a frame from its header alone (Codec.hpp). Fixed
/// caps leave room above the largest honest body: five bytes per u32 varint, ten per u64. The caps of the
/// PDUs carrying a module, its descriptions or memory follow the stream's PduLimits, as do those carrying an
/// artifact, which leave room for one beside what else they carry. Where fields share a frame, each holds
/// to a cap of its own too (fieldCaps), checked once the PDU is decoded, and before it is sent
/// (withinLimits): the room left by one is not another's.
inline constexpr auto PduTable = std::array {
    PduRow { .kind = PduKind::Hello,
             .channels = ChannelSet::Control,
             .direction = Direction::ToParent,
             .sizeCap = [](PduLimits const&) -> uint64_t { return 16; },
             .decode = &decodeBody<Hello> },
    PduRow { .kind = PduKind::CreateRuntime,
             .channels = ChannelSet::Control,
             .direction = Direction::ToHelper,
             .sizeCap = [](PduLimits const&) -> uint64_t { return uint64_t { 64 } * 1024; },
             .decode = &decodeBody<CreateRuntime> },
    PduRow { .kind = PduKind::RuntimeCreated,
             .channels = ChannelSet::Control,
             .direction = Direction::ToParent,
             .sizeCap = [](PduLimits const&) -> uint64_t { return 96; },
             .decode = &decodeBody<RuntimeCreated> },
    PduRow { .kind = PduKind::Load,
             .channels = ChannelSet::Control,
             .direction = Direction::ToHelper,
             .sizeCap = [](PduLimits const& limits) -> uint64_t {
                 return limits.maxModuleBytes + artifactBytesCap(limits) + 64;
             },
             .decode = &decodeBody<Load>,
             // The module, and the artifact beside it, each to its own cap.
             .fieldCaps =
                 [](Pdu const& pdu, uint64_t /*bodyBytes*/, PduLimits const& limits) {
                     auto const& load = std::get<Load>(pdu);
                     return load.bytes.size() <= limits.maxModuleBytes
                            && load.artifact.size() <= artifactBytesCap(limits);
                 } },
    // The module's descriptions, and its compiled code beside them, each to its own cap.
    PduRow { .kind = PduKind::Loaded,
             .channels = ChannelSet::Control,
             .direction = Direction::ToParent,
             .sizeCap = [](PduLimits const& limits) -> uint64_t {
                 return descriptionBytesCap(limits) + artifactBytesCap(limits);
             },
             .decode = &decodeBody<Loaded>,
             .fieldCaps =
                 [](Pdu const& pdu, uint64_t bodyBytes, PduLimits const& limits) {
                     auto const& loaded = std::get<Loaded>(pdu);
                     return loaded.artifact.size() <= artifactBytesCap(limits)
                            && bodyBytes - loaded.artifact.size() <= descriptionBytesCap(limits);
                 } },
    PduRow { .kind = PduKind::Instantiate,
             .channels = ChannelSet::Control,
             .direction = Direction::ToHelper,
             .sizeCap = [](PduLimits const&) -> uint64_t { return 64; },
             .decode = &decodeBody<Instantiate> },
    PduRow { .kind = PduKind::Instantiated,
             .channels = ChannelSet::Control,
             .direction = Direction::ToParent,
             .sizeCap = [](PduLimits const& limits) -> uint64_t { return limits.maxModuleBytes; },
             .decode = &decodeBody<Instantiated> },
    PduRow { .kind = PduKind::Release,
             .channels = ChannelSet::Control,
             .direction = Direction::ToHelper,
             .sizeCap = [](PduLimits const&) -> uint64_t { return 16; },
             .decode = &decodeBody<Release> },
    PduRow { .kind = PduKind::Call,
             .channels = ChannelSet::Lane,
             .direction = Direction::ToHelper,
             .sizeCap = [](PduLimits const&) -> uint64_t { return callBytesCap() + MaxPreparedBytes; },
             .decode = &decodeBody<Call>,
             // The prepared results' blocks, together, and the bytes it asks to be copied out, each to its
             // own cap.
             .fieldCaps =
                 [](Pdu const& pdu, uint64_t /*bodyBytes*/, PduLimits const& limits) {
                     auto const& call = std::get<Call>(pdu);
                     return preparedBytesOf(call) <= MaxPreparedBytes
                            && call.maxBytes <= limits.maxMemoryBytes;
                 } },
    PduRow { .kind = PduKind::CallHost,
             .channels = ChannelSet::Lane,
             .direction = Direction::ToParent,
             .sizeCap = [](PduLimits const&) -> uint64_t {
                 return 16 + (5 * MaxHostParameters) + MaxVarint64Bytes;
             },
             .decode = &decodeBody<CallHost> },
    PduRow { .kind = PduKind::HostResult,
             .channels = ChannelSet::Lane,
             .direction = Direction::ToHelper,
             .sizeCap = [](PduLimits const&) -> uint64_t { return 8; },
             .decode = &decodeBody<HostResult> },
    PduRow { .kind = PduKind::CallResult,
             .channels = ChannelSet::Lane,
             .direction = Direction::ToParent,
             .sizeCap = [](PduLimits const& limits) -> uint64_t {
                 return callResultBytesCap() + MaxVarint64Bytes + limits.maxMemoryBytes;
             },
             .decode = &decodeBody<CallResult>,
             // The bytes it copied out, and the rest beside them, each to its own cap.
             .fieldCaps =
                 [](Pdu const& pdu, uint64_t bodyBytes, PduLimits const& limits) {
                     auto const& result = std::get<CallResult>(pdu);
                     return result.bytes.size() <= limits.maxMemoryBytes
                            && bodyBytes - result.bytes.size() <= callResultBytesCap() + MaxVarint64Bytes;
                 } },
    PduRow { .kind = PduKind::MemoryRead,
             .channels = ChannelSet::Lane,
             .direction = Direction::ToHelper,
             .sizeCap = [](PduLimits const&) -> uint64_t { return 32; },
             .decode = &decodeBody<MemoryRead> },
    PduRow { .kind = PduKind::MemoryData,
             .channels = ChannelSet::Lane,
             .direction = Direction::ToParent,
             .sizeCap = [](PduLimits const& limits) -> uint64_t { return limits.maxMemoryBytes + 16; },
             .decode = &decodeBody<MemoryData> },
    PduRow { .kind = PduKind::MemoryWrite,
             .channels = ChannelSet::Lane,
             .direction = Direction::ToHelper,
             .sizeCap = [](PduLimits const& limits) -> uint64_t { return limits.maxMemoryBytes + 32; },
             .decode = &decodeBody<MemoryWrite> },
    // Memory grows during a lane's call, and during instantiation, in a start function, on the control
    // channel; it is answered on the channel the Grow arrived on.
    PduRow { .kind = PduKind::Grow,
             .channels = ChannelSet::Either,
             .direction = Direction::ToParent,
             .sizeCap = [](PduLimits const&) -> uint64_t { return 16; },
             .decode = &decodeBody<Grow> },
    PduRow { .kind = PduKind::Grown,
             .channels = ChannelSet::Either,
             .direction = Direction::ToHelper,
             .sizeCap = [](PduLimits const&) -> uint64_t { return 8; },
             .decode = &decodeBody<Grown> },
};

/// @return Whether a PDU of @p row's kind may travel on @p channel.
[[nodiscard]] constexpr bool travelsOn(PduRow const& row, ChannelKind channel) noexcept
{
    return (std::to_underlying(row.channels) & (1U << std::to_underlying(channel))) != 0;
}

/// Whether @p pdu may travel under @p limits, its body spanning @p bodyBytes: its body within its kind's cap,
/// and its fields within theirs. What a sender checks before it sends, and a reader once it decoded.
/// @param pdu The PDU.
/// @param bodyBytes How many bytes its body spans, encoded.
/// @param limits The stream's limits.
/// @return Whether a reader under @p limits takes it.
[[nodiscard]] constexpr bool withinLimits(Pdu const& pdu, uint64_t bodyBytes, PduLimits const& limits)
{
    auto const& row = PduTable[pdu.index()];
    return bodyBytes <= row.sizeCap(limits)
           && (row.fieldCaps == nullptr || row.fieldCaps(pdu, bodyBytes, limits));
}

static_assert(PduTable.size() == std::variant_size_v<Pdu>, "one PduTable row per Pdu alternative");

static_assert(
    []<std::size_t... Index>(std::index_sequence<Index...>) {
        return ((std::to_underlying(PduTable[Index].kind) == Index + 1
                 && PduTable[Index].decode == &decodeBody<std::variant_alternative_t<Index, Pdu>>)
                && ...);
    }(std::make_index_sequence<PduTable.size()> {}),
    "row i describes kind i + 1 and decodes Pdu alternative i");

} // namespace vtextension::wasm::remote::proto
