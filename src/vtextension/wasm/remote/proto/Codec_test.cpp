// SPDX-License-Identifier: Apache-2.0
//
// The extension host protocol's codec: every kind round-trips, and every frame a peer could make up is
// refused for the right reason, from as few bytes as the reason needs.
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <limits>
#include <optional>
#include <random>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <vtextension/ExtensionLimits.hpp>
#include <vtextension/wasm/remote/proto/Codec.hpp>
#include <vtextension/wasm/remote/proto/LockdownSteps.hpp>
#include <vtextension/wasm/remote/proto/PduTable.hpp>

using namespace vtextension::wasm::remote::proto;
using vtextension::ExtensionError;
using vtextension::wasm::CallFailure;
using vtextension::wasm::ExportDescription;
using vtextension::wasm::ExternKind;
using vtextension::wasm::HostDelivery;
using vtextension::wasm::ImportDescription;
using vtextension::wasm::Linkage;
using vtextension::wasm::PreparedAddress;
using vtextension::wasm::PreparedBlock;
using vtextension::wasm::ValueType;

TEST_CASE("Wire.varint64 bounds the last byte", "[vtextension]")
{
    auto const largest =
        std::array<uint8_t, 10> { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01 };
    CHECK(Reader { largest }.varint64() == std::numeric_limits<uint64_t>::max());

    auto tooLarge = largest;
    tooLarge.back() = 0x02;
    auto const overflow = Reader { tooLarge }.varint64();
    REQUIRE_FALSE(overflow.has_value());
    CHECK(overflow.error() == DecodeError::MalformedVarint);

    auto continued = largest;
    continued.back() = 0x81;
    auto const overlong = Reader { continued }.varint64();
    REQUIRE_FALSE(overlong.has_value());
    CHECK(overlong.error() == DecodeError::MalformedVarint);

    auto const truncated = Reader { std::span { largest }.first<9>() }.varint64();
    REQUIRE_FALSE(truncated.has_value());
    CHECK(truncated.error() == DecodeError::Truncated);
}

namespace
{

/// @return @p values as bytes.
[[nodiscard]] std::vector<std::byte> raw(std::initializer_list<uint8_t> values)
{
    return std::ranges::to<std::vector<std::byte>>(
        values | std::views::transform([](uint8_t value) { return static_cast<std::byte>(value); }));
}

/// @return One populated PDU of every kind, in kind order.
[[nodiscard]] std::vector<Pdu> samples()
{
    return {
        Hello { .version = ProtocolVersion,
                .memoryMode = MemoryMode::Shared,
                .lockdown = LockdownState::LockedDown,
                .failedStep = LockdownStep::None,
                .failureCode = 0,
                .unavailableStep = LockdownStep::FileSystem },
        Hello { .version = ProtocolVersion,
                .memoryMode = MemoryMode::Copy,
                .lockdown = LockdownState::Failed,
                .failedStep = LockdownStep::SystemCalls,
                .failureCode = UINT32_MAX },
        CreateRuntime {
            .runtimeId = 7,
            .memoryBytes = uint64_t { 32 } * 1024 * 1024,
            .stackBytes = uint64_t { 128 } * 1024,
            .tableElements = 64,
            .functions = { WireHostFunction {
                               .module = "contour:ext/host@0", .name = "log", .parameterCount = 3 },
                           WireHostFunction { .module = "wasi", .name = "x", .parameterCount = 0 },
                           WireHostFunction { .module = "m",
                                              .name = "frame",
                                              .parameterCount = 1,
                                              .delivery = HostDelivery::Deferred },
                           WireHostFunction { .module = "m",
                                              .name = "state",
                                              .parameterCount = 1,
                                              .delivery = HostDelivery::Prepared } },
        },
        RuntimeCreated { .runtimeId = 7, .error = ExtensionError::RuntimeUnavailable },
        RuntimeCreated { .runtimeId = 7,
                         .error = std::nullopt,
                         .artifactFingerprint = std::string(MaxFingerprintBytes, 'f') },
        Load { .runtimeId = 7, .moduleId = 9, .bytes = raw({ 0x00, 0x61, 0x73, 0x6d, 0xff }) },
        Load { .runtimeId = 7,
               .moduleId = 10,
               .bytes = raw({ 0x00, 0x61, 0x73, 0x6d }),
               .artifact = raw({ 0xC0, 0xDE, 0x00 }),
               .wantArtifact = ArtifactRequest::Wanted },
        Loaded {
            .moduleId = 9,
            .error = std::nullopt,
            .imports = { ImportDescription { .module = "m",
                                             .name = "f",
                                             .kind = ExternKind::Function,
                                             .signature = { .parameters = { ValueType::I32, ValueType::I64 },
                                                            .results = { ValueType::F32 } },
                                             .linkage = Linkage::Satisfied },
                         ImportDescription { .module = "m",
                                             .name = "mem",
                                             .kind = ExternKind::Memory,
                                             .signature = {},
                                             .linkage = Linkage::Unsatisfied } },
            .exports = { ExportDescription { .name = "add",
                                             .kind = ExternKind::Function,
                                             .signature = { .parameters = { ValueType::I32, ValueType::I32 },
                                                            .results = { ValueType::I32 } },
                                             .initialPages = 0 },
                         ExportDescription { .name = "memory",
                                             .kind = ExternKind::Memory,
                                             .signature = {},
                                             .initialPages = 17 } },
        },
        Loaded { .moduleId = 10,
                 .error = std::nullopt,
                 .imports = {},
                 .exports = {},
                 .source = ModuleSource::Compiled,
                 .artifact = raw({ 0xC0, 0xDE, 0x01, 0x02 }) },
        Loaded { .moduleId = 11,
                 .error = std::nullopt,
                 .imports = {},
                 .exports = {},
                 .source = ModuleSource::Artifact,
                 .artifact = {} },
        Instantiate { .moduleId = 9, .instanceId = 11, .interruptSlot = 1023, .memory = {} },
        Instantiate { .moduleId = 9,
                      .instanceId = 12,
                      .interruptSlot = 0,
                      .memory = MemoryGrant { .handle = 0x1F4,
                                              .objectBytes = memoryObjectBytes(uint64_t { 32 } * 1024 * 1024),
                                              .initialBytes = uint64_t { 17 } * WasmPageBytes } },
        Instantiated { .instanceId = 11, .error = std::nullopt, .callableExports = { 0, 3, 70000 } },
        Release { .target = ReleaseTarget::Runtime, .id = 7 },
        Call { .instanceId = 11, .exportOrdinal = 2, .argv = { 1, 0xFFFFFFFF, 300 } },
        Call { .instanceId = 11,
               .exportOrdinal = 3,
               .argv = { 80, 1 },
               .copy = ResultCopy::Bytes,
               .maxBytes = uint64_t { 1 } * 1024 * 1024,
               .postReturn = PostReturn::Called,
               .postReturnOrdinal = 4,
               .prepared = { PreparedHostResult {
                   .functionIndex = 2,
                   .allocatorOrdinal = 5,
                   .blocks = { PreparedBlock { .alignment = 8, .bytes = raw({ 0, 0, 0, 0, 3, 0, 0, 0 }) },
                               PreparedBlock { .alignment = 1, .bytes = raw({ 'a', 'b', 'c' }) } },
                   .addresses = { PreparedAddress { .block = 0, .offset = 0, .target = 1 } } } } },
        CallHost { .functionIndex = 4, .arguments = { 1, 2, 3 } },
        CallHost { .functionIndex = 4, .arguments = { 1 }, .guestCpuNanoseconds = 1'234'567 },
        HostResult { .error = ExtensionError::PermissionDenied },
        CallResult { .failure = CallFailure::HostFailure, .argv = { 42 } },
        CallResult { .failure = CallFailure::HostCrashed, .argv = {} },
        CallResult { .failure = std::nullopt,
                     .argv = { 16 },
                     .deferred = { CallHost { .functionIndex = 0, .arguments = { 59991 } } },
                     .copied = CopyStatus::Copied,
                     .bytes = raw({ '1', '2', ':', '0', '0' }) },
        CallResult { .failure = std::nullopt, .argv = { 16 }, .copied = CopyStatus::TooLarge },
        CallResult { .failure = std::nullopt, .argv = { 1 }, .guestCpuNanoseconds = UINT64_MAX },
        HostResult { .error = ExtensionError::HostUnavailable },
        MemoryRead { .instanceId = 11, .address = 0x10000, .size = 256 },
        MemoryData { .status = MemoryStatus::Ok, .bytes = raw({ 1, 2, 3 }) },
        MemoryWrite { .instanceId = 11, .address = 0xFFFFFFF0, .bytes = raw({ 9, 8 }) },
        Grow { .instanceId = 11, .bytes = uint64_t { 18 } * WasmPageBytes },
        Grown { .status = GrowStatus::Granted },
        Grown { .status = GrowStatus::Refused },
    };
}

/// @return @p pdu's frame, which the test expects to encode.
[[nodiscard]] std::vector<uint8_t> encoded(Pdu const& pdu)
{
    auto frame = encodeFrame(pdu);
    REQUIRE(frame.has_value());
    return std::move(*frame);
}

/// @return The table row of @p pdu's kind.
[[nodiscard]] PduRow const& rowOf(Pdu const& pdu)
{
    return PduTable.at(std::to_underlying(kindOf(pdu)) - 1);
}

/// @return How many bytes the body of @p frame spans: its length less its kind's one byte.
[[nodiscard]] uint64_t bodyBytesOf(std::span<uint8_t const> frame)
{
    auto header = Reader { frame };
    auto const length = header.varint64();
    REQUIRE(length.has_value());
    return *length - 1;
}

/// @return The channels a PDU of @p row's kind travels on.
[[nodiscard]] std::vector<ChannelKind> channelsOf(PduRow const& row)
{
    auto channels = std::vector<ChannelKind> {};
    for (auto const channel: { ChannelKind::Control, ChannelKind::Lane })
        if (travelsOn(row, channel))
            channels.push_back(channel);
    return channels;
}

/// @return The first channel a PDU of @p row's kind travels on.
[[nodiscard]] ChannelKind homeChannelOf(PduRow const& row)
{
    auto const channels = channelsOf(row);
    REQUIRE_FALSE(channels.empty());
    return channels.front();
}

/// @return @p value as a varint.
[[nodiscard]] std::vector<uint8_t> varint(uint64_t value)
{
    auto writer = Writer {};
    writer.varint(value);
    return writer.take();
}

/// @return A frame of kind @p kind around @p body, framed as the codec frames.
[[nodiscard]] std::vector<uint8_t> frameOf(uint64_t kind, std::span<uint8_t const> body)
{
    auto const tag = varint(kind);
    auto frame = varint(tag.size() + body.size());
    frame.insert(frame.end(), tag.begin(), tag.end());
    frame.insert(frame.end(), body.begin(), body.end());
    return frame;
}

/// @return Why @p frame decodes to nothing as a @p row PDU under @p limits; nothing if it decodes.
[[nodiscard]] std::optional<DecodeError> errorOf(std::span<uint8_t const> frame,
                                                 PduRow const& row,
                                                 PduLimits const& limits = {})
{
    auto const decoded = decodeFrame(frame, row.direction, homeChannelOf(row), limits);
    if (decoded)
        return std::nullopt;
    return decoded.error();
}

} // namespace

TEST_CASE("PduCodec.tableHasOneRowPerKind", "[vtextension]")
{
    CHECK(PduTable.size() == 17);
    for (auto const index: std::views::iota(std::size_t { 0 }, PduTable.size()))
    {
        INFO("row " << index);
        CHECK(PduTable[index].kind == static_cast<PduKind>(index + 1));
    }
}

TEST_CASE("PduCodec.roundTrip", "[vtextension]")
{
    auto const all = samples();
    for (auto const index: std::views::iota(std::size_t { 0 }, all.size()))
    {
        // Indexed, as a kind may be sampled more than once and a section runs once per name.
        auto const& sample = all[index];
        DYNAMIC_SECTION("sample " << index << ", kind " << static_cast<int>(kindOf(sample)))
        {
            auto const& row = rowOf(sample);
            auto const frame = encoded(sample);
            for (auto const channel: channelsOf(row))
            {
                INFO("channel " << static_cast<int>(channel));
                auto const decoded = decodeFrame(frame, row.direction, channel, PduLimits {});
                REQUIRE(decoded.has_value());
                CHECK(decoded->pdu == sample);
                CHECK(decoded->consumed == frame.size());
            }
        }
    }
}

TEST_CASE("PduCodec.decodesOneFrameOffAStream", "[vtextension]")
{
    auto const first = Pdu { Call { .instanceId = 1, .exportOrdinal = 2, .argv = { 3 } } };
    auto const second = Pdu { MemoryRead { .instanceId = 4, .address = 5, .size = 6 } };
    auto stream = encoded(first);
    auto const firstSize = stream.size();
    auto const tail = encoded(second);
    stream.insert(stream.end(), tail.begin(), tail.end());

    auto const decoded = decodeFrame(stream, Direction::ToHelper, ChannelKind::Lane, PduLimits {});
    REQUIRE(decoded.has_value());
    CHECK(decoded->pdu == first);
    CHECK(decoded->consumed == firstSize);
}

TEST_CASE("PduCodec.everyPrefixNeedsMoreData", "[vtextension]")
{
    for (auto const& sample: samples())
    {
        auto const& row = rowOf(sample);
        auto const frame = encoded(sample);
        for (auto const size: std::views::iota(std::size_t { 0 }, frame.size()))
        {
            INFO("kind " << static_cast<int>(row.kind) << ", " << size << " of " << frame.size() << " bytes");
            CHECK(errorOf(std::span { frame }.first(size), row) == DecodeError::NeedMoreData);
        }
    }
}

TEST_CASE("PduCodec.overCapIsRejectedFromTheHeader", "[vtextension]")
{
    for (auto const& row: PduTable)
    {
        INFO("kind " << static_cast<int>(row.kind));
        // The length counts the kind's byte, then one body byte more than the cap allows; no body follows.
        auto header = varint(1 + row.sizeCap(PduLimits {}) + 1);
        header.push_back(std::to_underlying(row.kind));
        CHECK(errorOf(header, row) == DecodeError::OverCap);

        auto const atCap = [&] {
            auto frame = varint(1 + row.sizeCap(PduLimits {}));
            frame.push_back(std::to_underlying(row.kind));
            return frame;
        }();
        CHECK(errorOf(atCap, row) == DecodeError::NeedMoreData);
    }

    // A length beyond every kind's cap is refused before the kind arrives.
    auto const largest = std::ranges::max(
        PduTable | std::views::transform([](PduRow const& row) { return row.sizeCap(PduLimits {}); }));
    auto const lengthOnly = varint(largest + MaxVarint32Bytes + 1);
    CHECK(errorOf(lengthOnly, PduTable.front()) == DecodeError::OverCap);

    // The stream's limits move the caps that follow them.
    auto const narrow = PduLimits { .maxModuleBytes = 100, .maxMemoryBytes = 200, .maxArtifactBytes = 0 };
    auto const load = encoded(Load { .runtimeId = 1, .moduleId = 2, .bytes = std::vector<std::byte>(100) });
    auto const& loadRow = PduTable.at(std::to_underlying(PduKind::Load) - 1);
    CHECK(decodeFrame(load, loadRow.direction, homeChannelOf(loadRow), narrow).has_value());
    auto const tooLarge =
        encoded(Load { .runtimeId = 1, .moduleId = 2, .bytes = std::vector<std::byte>(200) });
    CHECK(decodeFrame(tooLarge, loadRow.direction, homeChannelOf(loadRow), narrow).error()
          == DecodeError::OverCap);

    // The PDUs carrying artifacts leave room for one, beside what they carried before.
    auto const capOf = [](PduKind kind, PduLimits const& limits) {
        return PduTable.at(std::to_underlying(kind) - 1).sizeCap(limits);
    };
    for (auto const& limits: { narrow, PduLimits {} })
    {
        INFO("artifacts of up to " << limits.maxArtifactBytes << " bytes");
        CHECK(capOf(PduKind::RuntimeCreated, limits) == 96);
        CHECK(capOf(PduKind::Load, limits) == limits.maxModuleBytes + limits.maxArtifactBytes + 64);
        CHECK(capOf(PduKind::Loaded, limits) == (4 * limits.maxModuleBytes) + 64 + limits.maxArtifactBytes);
    }
    STATIC_CHECK(MaxArtifactBytes == 4 * vtextension::ExtensionLimits {}.maxModuleBytes);
    STATIC_CHECK(PduLimits {}.maxArtifactBytes == MaxArtifactBytes);

    // A limit above what the field holds raises nothing, and one near the top does not wrap the caps.
    auto unbounded = PduLimits {};
    unbounded.maxArtifactBytes = UINT64_MAX;
    STATIC_CHECK(artifactBytesCap(
                     PduLimits { .maxModuleBytes = 1, .maxMemoryBytes = 1, .maxArtifactBytes = UINT64_MAX })
                 == MaxArtifactBytes);
    CHECK(capOf(PduKind::Load, unbounded) == capOf(PduKind::Load, PduLimits {}));
    CHECK(capOf(PduKind::Loaded, unbounded) == capOf(PduKind::Loaded, PduLimits {}));
}

TEST_CASE("PduCodec.fieldsHoldToTheirOwnCaps", "[vtextension]")
{
    // Fields sharing a frame each hold to a cap of their own: the room one leaves is not another's, on
    // either end.
    auto const limits = PduLimits { .maxModuleBytes = 100, .maxMemoryBytes = 200, .maxArtifactBytes = 1000 };
    auto const loadOf = [](std::size_t moduleBytes, std::size_t artifactBytes) {
        return Pdu { Load { .runtimeId = 1,
                            .moduleId = 2,
                            .bytes = std::vector<std::byte>(moduleBytes),
                            .artifact = std::vector<std::byte>(artifactBytes),
                            .wantArtifact = ArtifactRequest::None } };
    };
    // One import of a module name the description alone repeats.
    auto const loadedOf = [](std::size_t nameBytes, std::size_t artifactBytes) {
        return Pdu { Loaded { .moduleId = 1,
                              .error = std::nullopt,
                              .imports = { ImportDescription { .module = std::string(nameBytes, 'm'),
                                                               .name = "f",
                                                               .kind = ExternKind::Function,
                                                               .signature = {},
                                                               .linkage = Linkage::Satisfied } },
                              .exports = {},
                              .source = ModuleSource::Compiled,
                              .artifact = std::vector<std::byte>(artifactBytes) } };
    };
    struct Case
    {
        std::string_view description;
        Pdu pdu;
        std::optional<DecodeError> refusal; ///< Why a reader refuses it; nothing if it takes it.
    };
    auto const cases = std::vector<Case> {
        { .description = "a module at its cap", .pdu = loadOf(100, 0), .refusal = std::nullopt },
        { .description = "a module past its cap", .pdu = loadOf(101, 0), .refusal = DecodeError::OverCap },
        { .description = "an artifact at the stream's cap", .pdu = loadOf(0, 1000), .refusal = std::nullopt },
        { .description = "an artifact past the stream's cap",
          .pdu = loadOf(0, 1001),
          .refusal = DecodeError::OverCap },
        { .description = "descriptions at their cap",
          .pdu = loadedOf((4 * 100) + 64 - 32, 1000),
          .refusal = std::nullopt },
        { .description = "descriptions past their cap, in the artifact's room",
          .pdu = loadedOf((4 * 100) + 64 + 1, 0),
          .refusal = DecodeError::OverCap },
        { .description = "a Loaded artifact past the stream's cap",
          .pdu = loadedOf(1, 1001),
          .refusal = DecodeError::OverCap },
    };
    for (auto const& [description, pdu, refusal]: cases)
    {
        INFO(description);
        auto const frame = encoded(pdu);
        auto const& row = rowOf(pdu);
        // Every frame here is within its kind's cap: only a field's own cap refuses it.
        REQUIRE(bodyBytesOf(frame) <= row.sizeCap(limits));
        CHECK(withinLimits(pdu, bodyBytesOf(frame), limits) == !refusal.has_value());
        CHECK(errorOf(frame, row, limits) == refusal);
    }
}

TEST_CASE("PduCodec.artifactPastItsCapIsMalformed", "[vtextension]")
{
    // An artifact has a cap of its own, below its frame's: one past it is refused from its count, before a
    // byte of it is taken, and is never encoded.
    auto const& loadedRow = PduTable.at(std::to_underlying(PduKind::Loaded) - 1);
    auto const loadedWith = [](uint64_t artifactBytes) {
        // Module 1, no error, no imports or exports, compiled, then the artifact's count.
        auto writer = Writer {};
        for (auto const value: { 1, 0, 0, 0, 0 })
            writer.varint(static_cast<uint64_t>(value));
        writer.varint(artifactBytes);
        return frameOf(std::to_underlying(PduKind::Loaded), writer.take());
    };
    CHECK(errorOf(loadedWith(MaxArtifactBytes + 1), loadedRow) == DecodeError::OverCap);
    CHECK(errorOf(loadedWith(MaxArtifactBytes), loadedRow) == DecodeError::Truncated);

    auto const overCap = std::vector<std::byte>(MaxArtifactBytes + 1);
    CHECK(encodeFrame(Loaded { .moduleId = 1,
                               .error = std::nullopt,
                               .imports = {},
                               .exports = {},
                               .source = ModuleSource::Compiled,
                               .artifact = overCap })
          == std::unexpected(EncodeError::OverCap));
    CHECK(encodeFrame(Load { .runtimeId = 1,
                             .moduleId = 1,
                             .bytes = {},
                             .artifact = overCap,
                             .wantArtifact = ArtifactRequest::None })
          == std::unexpected(EncodeError::OverCap));
}

TEST_CASE("PduCodec.lyingBodyIsMalformed", "[vtextension]")
{
    auto const& helloRow = PduTable.at(std::to_underlying(PduKind::Hello) - 1);
    constexpr auto ThisVersion = static_cast<uint8_t>(ProtocolVersion);

    SECTION("an inner count beyond the body is Truncated")
    {
        // Load: runtime 1, module 2, then a hundred bytes claimed and three present.
        auto const body = std::vector<uint8_t> { 1, 2, 100, 0xaa, 0xbb, 0xcc };
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Load), body),
                      PduTable.at(std::to_underlying(PduKind::Load) - 1))
              == DecodeError::Truncated);
        // Call: instance 1, export 2, then three values claimed and one present.
        auto const call = std::vector<uint8_t> { 1, 2, 3, 7 };
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Call), call),
                      PduTable.at(std::to_underlying(PduKind::Call) - 1))
              == DecodeError::Truncated);
    }

    SECTION("a byte after the last field is TrailingBytes")
    {
        // A Hello of this version: another version's is read no further than its version.
        auto const body = std::vector<uint8_t> { ThisVersion, 0, 2, 0, 0, 0, 0 };
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Hello), body), helloRow)
              == DecodeError::TrailingBytes);
    }

    SECTION("an enumeration byte out of range is BadEnum")
    {
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Hello), std::vector<uint8_t> { ThisVersion, 2, 2 }),
                      helloRow)
              == DecodeError::BadEnum);
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Hello), std::vector<uint8_t> { ThisVersion, 0, 3 }),
                      helloRow)
              == DecodeError::BadEnum);
        auto const& grownRow = PduTable.at(std::to_underlying(PduKind::Grown) - 1);
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Grown), std::vector<uint8_t> { 1 }), grownRow)
              == std::nullopt);
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Grown), std::vector<uint8_t> { 2 }), grownRow)
              == DecodeError::BadEnum);
        // A status names the error + 1; one past the last error is out of range.
        auto const lastError = std::to_underlying(ExtensionError::HostUnavailable);
        auto const& createdRow = PduTable.at(std::to_underlying(PduKind::RuntimeCreated) - 1);
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::RuntimeCreated),
                              std::vector<uint8_t> { 7, static_cast<uint8_t>(lastError + 1), 0 }),
                      createdRow)
              == std::nullopt);
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::RuntimeCreated),
                              std::vector<uint8_t> { 7, static_cast<uint8_t>(lastError + 2), 0 }),
                      createdRow)
              == DecodeError::BadEnum);
    }

    SECTION("a kind naming no PDU is UnknownKind")
    {
        CHECK(errorOf(frameOf(0, {}), helloRow) == DecodeError::UnknownKind);
        CHECK(errorOf(frameOf(PduTable.size() + 1, {}), helloRow) == DecodeError::UnknownKind);
    }

    SECTION("an over-long varint is MalformedVarint")
    {
        // A u32 field may take five bytes, and its fifth only four bits.
        auto const sixBytes = std::vector<uint8_t> { 0x80, 0x80, 0x80, 0x80, 0x80, 0x00, 0, 0 };
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Hello), sixBytes), helloRow)
              == DecodeError::MalformedVarint);
        auto const beyond32Bits = std::vector<uint8_t> { 0xff, 0xff, 0xff, 0xff, 0x1f, 0, 0 };
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Hello), beyond32Bits), helloRow)
              == DecodeError::MalformedVarint);
        auto const largest = std::vector<uint8_t> { 0xff, 0xff, 0xff, 0xff, 0x0f, 0, 0, 0, 0 };
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Hello), largest), helloRow) == std::nullopt);
    }

    SECTION("more values than a call carries is OverCap")
    {
        // instance 1, export 0, then the count and as many zero values; then no copy, no byte limit, no
        // post-return, its ordinal, and no prepared result.
        auto const callOf = [](std::size_t count) {
            auto body = std::vector<uint8_t> { 1, 0, static_cast<uint8_t>(count) };
            body.resize(body.size() + count + 5, 0);
            return frameOf(std::to_underlying(PduKind::Call), body);
        };
        auto const& callRow = PduTable.at(std::to_underlying(PduKind::Call) - 1);
        CHECK(errorOf(callOf(MaxCallValues + 1), callRow) == DecodeError::OverCap);
        CHECK(errorOf(callOf(MaxCallValues), callRow) == std::nullopt);
    }
}

TEST_CASE("PduCodec.encoderRefusesWhatAReaderWould", "[vtextension]")
{
    // A list one past its cap is not encoded at all; at its cap, it is, and decodes.
    struct Case
    {
        std::string_view description;
        Pdu overCap;
        Pdu atCap;
    };
    auto const signatureOf = [](std::size_t parameters) {
        return Loaded { .moduleId = 1,
                        .error = std::nullopt,
                        .imports = { ImportDescription {
                            .module = "m",
                            .name = "f",
                            .kind = ExternKind::Function,
                            .signature = { .parameters = std::vector<ValueType>(parameters, ValueType::I32),
                                           .results = {} },
                            .linkage = Linkage::Satisfied } },
                        .exports = {} };
    };
    auto const cases = std::vector<Case> {
        { .description = "call values",
          .overCap =
              Call { .instanceId = 1, .exportOrdinal = 0, .argv = std::vector<uint32_t>(MaxCallValues + 1) },
          .atCap =
              Call { .instanceId = 1, .exportOrdinal = 0, .argv = std::vector<uint32_t>(MaxCallValues) } },
        { .description = "host call arguments",
          .overCap =
              CallHost { .functionIndex = 0, .arguments = std::vector<uint32_t>(MaxHostParameters + 1) },
          .atCap = CallHost { .functionIndex = 0, .arguments = std::vector<uint32_t>(MaxHostParameters) } },
        { .description = "call results",
          .overCap = CallResult { .failure = std::nullopt, .argv = std::vector<uint32_t>(MaxCallValues + 1) },
          .atCap = CallResult { .failure = std::nullopt, .argv = std::vector<uint32_t>(MaxCallValues) } },
        { .description = "imports",
          .overCap = Loaded { .moduleId = 1,
                              .error = std::nullopt,
                              .imports = std::vector<ImportDescription>(MaxImports + 1),
                              .exports = {} },
          .atCap = Loaded { .moduleId = 1,
                            .error = std::nullopt,
                            .imports = std::vector<ImportDescription>(MaxImports),
                            .exports = {} } },
        { .description = "a signature, nested in an import",
          .overCap = signatureOf(MaxSignatureValues + 1),
          .atCap = signatureOf(MaxSignatureValues) },
        { .description = "callable exports",
          .overCap = Instantiated { .instanceId = 1,
                                    .error = std::nullopt,
                                    .callableExports = std::vector<uint32_t>(MaxExports + 1) },
          .atCap = Instantiated { .instanceId = 1,
                                  .error = std::nullopt,
                                  .callableExports = std::vector<uint32_t>(MaxExports) } },
        { .description = "host functions",
          .overCap = CreateRuntime { .runtimeId = 1,
                                     .memoryBytes = 0,
                                     .stackBytes = 0,
                                     .functions = std::vector<WireHostFunction>(MaxHostFunctions + 1) },
          .atCap = CreateRuntime { .runtimeId = 1,
                                   .memoryBytes = 0,
                                   .stackBytes = 0,
                                   .functions = std::vector<WireHostFunction>(MaxHostFunctions) } },
    };
    for (auto const& [description, overCap, atCap]: cases)
    {
        INFO(description);
        CHECK(encodeFrame(overCap) == std::unexpected(EncodeError::OverCap));
        auto const frame = encodeFrame(atCap);
        REQUIRE(frame.has_value());
        auto const& row = rowOf(atCap);
        auto const decoded = decodeFrame(*frame, row.direction, homeChannelOf(row), PduLimits {});
        REQUIRE(decoded.has_value());
        CHECK(decoded->pdu == atCap);
    }
}

TEST_CASE("PduCodec.lyingCountsAreRefusedBeforeReading", "[vtextension]")
{
    // Each list's count is checked against its cap before an element is read: a count one past the cap is
    // OverCap from a body of a few bytes, where at the cap the same body runs short (Truncated).
    struct Case
    {
        std::string_view description;
        PduKind kind;
        std::vector<uint64_t> prefix; ///< The varints before the count: ids, statuses, enums.
        std::size_t cap;              ///< The count's cap.
    };
    auto const cases = std::vector<Case> {
        { .description = "imports", .kind = PduKind::Loaded, .prefix = { 1, 0 }, .cap = MaxImports },
        { .description = "exports", .kind = PduKind::Loaded, .prefix = { 1, 0, 0 }, .cap = MaxExports },
        // One import, of module "", name "", kind Function, then its parameters' count.
        { .description = "signature parameters",
          .kind = PduKind::Loaded,
          .prefix = { 1, 0, 1, 0, 0, 0 },
          .cap = MaxSignatureValues },
        { .description = "signature results",
          .kind = PduKind::Loaded,
          .prefix = { 1, 0, 1, 0, 0, 0, 0 },
          .cap = MaxSignatureValues },
        { .description = "callable exports",
          .kind = PduKind::Instantiated,
          .prefix = { 1, 0 },
          .cap = MaxExports },
        { .description = "host functions",
          .kind = PduKind::CreateRuntime,
          .prefix = { 1, 2, 3, 4 },
          .cap = MaxHostFunctions },
        { .description = "call values", .kind = PduKind::Call, .prefix = { 1, 2 }, .cap = MaxCallValues },
        { .description = "host call arguments",
          .kind = PduKind::CallHost,
          .prefix = { 1 },
          .cap = MaxHostParameters },
        { .description = "call results", .kind = PduKind::CallResult, .prefix = { 0 }, .cap = MaxCallValues },
        // A failure status, no results, then the deferred host calls' count.
        { .description = "deferred host calls",
          .kind = PduKind::CallResult,
          .prefix = { 0, 0 },
          .cap = MaxDeferredHostCalls },
        // Ids, no arguments, no copy, no bytes, no post-return, its ordinal, then the prepared results'
        // count.
        { .description = "prepared results",
          .kind = PduKind::Call,
          .prefix = { 1, 2, 0, 0, 0, 0, 0 },
          .cap = MaxPreparedResults },
        // One prepared result, of function 0 and allocator 0, then its blocks' count.
        { .description = "prepared blocks",
          .kind = PduKind::Call,
          .prefix = { 1, 2, 0, 0, 0, 0, 0, 1, 0, 0 },
          .cap = MaxPreparedBlocks },
    };
    for (auto const& [description, kind, prefix, cap]: cases)
    {
        INFO(description);
        auto const& row = PduTable.at(std::to_underlying(kind) - 1);
        auto const bodyWith = [&prefix](uint64_t count) {
            auto writer = Writer {};
            for (auto const value: prefix)
                writer.varint(value);
            writer.varint(count);
            return writer.take();
        };
        CHECK(errorOf(frameOf(std::to_underlying(kind), bodyWith(cap + 1)), row) == DecodeError::OverCap);
        CHECK(errorOf(frameOf(std::to_underlying(kind), bodyWith(cap)), row) == DecodeError::Truncated);
    }
}

TEST_CASE("PduCodec.directionAndChannelAreChecked", "[vtextension]")
{
    // Every kind decodes on each channel its row names, travelling its way, and on no other.
    for (auto const& sample: samples())
    {
        auto const& row = rowOf(sample);
        INFO("kind " << static_cast<int>(row.kind));
        auto const frame = encoded(sample);
        auto const otherWay =
            row.direction == Direction::ToHelper ? Direction::ToParent : Direction::ToHelper;
        for (auto const channel: { ChannelKind::Control, ChannelKind::Lane })
        {
            INFO("channel " << static_cast<int>(channel));
            auto const decoded = decodeFrame(frame, row.direction, channel, PduLimits {});
            if (travelsOn(row, channel))
                CHECK(decoded.has_value());
            else
                CHECK(decoded == std::unexpected(DecodeError::WrongChannel));
            CHECK(decodeFrame(frame, otherWay, channel, PduLimits {})
                  == std::unexpected(DecodeError::WrongDirection));
        }
    }

    // Memory grows during a lane's call and during instantiation, on the control channel: both ways, Grow up
    // and Grown down, travel either channel. Nothing else travels both.
    for (auto const kind: { PduKind::Grow, PduKind::Grown })
        CHECK(PduTable.at(std::to_underlying(kind) - 1).channels == ChannelSet::Either);
    CHECK(std::ranges::count(PduTable, ChannelSet::Either, &PduRow::channels) == 2);
    CHECK(PduTable.at(std::to_underlying(PduKind::Grow) - 1).direction == Direction::ToParent);
    CHECK(PduTable.at(std::to_underlying(PduKind::Grown) - 1).direction == Direction::ToHelper);
}

TEST_CASE("PduCodec.protocolVersionIsEight", "[vtextension]")
{
    // Version 8: CallHost and CallResult report the CPU time a guest call spent in the host.
    STATIC_CHECK(ProtocolVersion == 8);
}

TEST_CASE("PduCodec.guestCpuTimeFitsEveryCap", "[vtextension]")
{
    // The CPU time at its widest, beside every other field at its largest, still fits each row's cap: a
    // CallHost, and a CallResult whose deferred host calls each carry one too.
    auto const limits = PduLimits { .maxModuleBytes = 100, .maxMemoryBytes = 200, .maxArtifactBytes = 1000 };
    auto const widest = CallHost { .functionIndex = UINT32_MAX,
                                   .arguments = std::vector<uint32_t>(MaxHostParameters, UINT32_MAX),
                                   .guestCpuNanoseconds = UINT64_MAX };
    auto const result = CallResult { .failure = std::nullopt,
                                     .argv = std::vector<uint32_t>(MaxCallValues, UINT32_MAX),
                                     .deferred = std::vector<CallHost>(MaxDeferredHostCalls, widest),
                                     .copied = CopyStatus::Copied,
                                     .bytes = std::vector<std::byte>(200),
                                     .guestCpuNanoseconds = UINT64_MAX };
    for (auto const& pdu: { Pdu { widest }, Pdu { result } })
    {
        auto const frame = encoded(pdu);
        CHECK(withinLimits(pdu, bodyBytesOf(frame), limits));
        CHECK(errorOf(frame, rowOf(pdu), limits) == std::nullopt);
        auto const decoded = decodeFrame(frame, rowOf(pdu).direction, ChannelKind::Lane, limits);
        REQUIRE(decoded.has_value());
        CHECK(decoded->pdu == pdu);
    }
}

TEST_CASE("PduCodec.callFieldsHoldToTheirOwnCaps", "[vtextension]")
{
    // A Call's prepared blocks hold MaxPreparedBytes together, however they are split; the bytes it asks to
    // be copied out, and those a CallResult carries, the stream's memory cap.
    auto const limits = PduLimits { .maxModuleBytes = 100, .maxMemoryBytes = 200, .maxArtifactBytes = 1000 };
    auto const blockOf = [](uint64_t bytes) {
        return PreparedBlock { .alignment = 1, .bytes = std::vector<std::byte>(bytes) };
    };
    auto const preparedOf = [&](uint64_t first, uint64_t second) {
        return Pdu { Call { .instanceId = 1,
                            .exportOrdinal = 0,
                            .argv = {},
                            .prepared = { PreparedHostResult { .functionIndex = 0,
                                                               .allocatorOrdinal = 0,
                                                               .blocks = { blockOf(first) },
                                                               .addresses = {} },
                                          PreparedHostResult { .functionIndex = 1,
                                                               .allocatorOrdinal = 0,
                                                               .blocks = { blockOf(second) },
                                                               .addresses = {} } } } };
    };
    auto const copyingOf = [](uint64_t maxBytes) {
        return Pdu { Call { .instanceId = 1,
                            .exportOrdinal = 0,
                            .argv = {},
                            .copy = ResultCopy::Bytes,
                            .maxBytes = maxBytes } };
    };
    auto const copiedOf = [](uint64_t bytes) {
        return Pdu { CallResult { .failure = std::nullopt,
                                  .argv = { 1 },
                                  .copied = CopyStatus::Copied,
                                  .bytes = std::vector<std::byte>(bytes) } };
    };
    struct Case
    {
        std::string_view description;
        Pdu pdu;
        bool taken; ///< Whether a reader takes it.
    };
    auto const half = MaxPreparedBytes / 2;
    auto const cases = std::vector<Case> {
        { .description = "prepared bytes at their cap", .pdu = preparedOf(half, half), .taken = true },
        { .description = "prepared bytes past their cap, split",
          .pdu = preparedOf(half, half + 1),
          .taken = false },
        { .description = "a copy at the memory cap", .pdu = copyingOf(200), .taken = true },
        { .description = "a copy past the memory cap", .pdu = copyingOf(201), .taken = false },
        { .description = "copied bytes at the memory cap", .pdu = copiedOf(200), .taken = true },
        { .description = "copied bytes past the memory cap", .pdu = copiedOf(201), .taken = false },
    };
    for (auto const& [description, pdu, taken]: cases)
    {
        INFO(description);
        auto const frame = encoded(pdu);
        auto const& row = rowOf(pdu);
        CHECK(withinLimits(pdu, bodyBytesOf(frame), limits) == taken);
        CHECK(errorOf(frame, row, limits) == (taken ? std::nullopt : std::optional { DecodeError::OverCap }));
    }
}

TEST_CASE("PduCodec.helloAtItsLargestFitsItsCap", "[vtextension]")
{
    // Every field at its largest, the failure code an HRESULT's bit pattern: still under the row's cap.
    auto const largest = Hello { .version = UINT32_MAX,
                                 .memoryMode = MemoryMode::Shared,
                                 .lockdown = LockdownState::Failed,
                                 .failedStep = lockdownSteps().back().step,
                                 .failureCode = UINT32_MAX,
                                 .unavailableStep = lockdownSteps().back().step };
    auto const& row = rowOf(Pdu { largest });
    CHECK(bodyBytesOf(encoded(Pdu { largest })) <= row.sizeCap(PduLimits {}));

    // This version's Hello decodes whole.
    auto ours = largest;
    ours.version = ProtocolVersion;
    auto const decoded =
        decodeFrame(encoded(Pdu { ours }), row.direction, ChannelKind::Control, PduLimits {});
    REQUIRE(decoded.has_value());
    CHECK(decoded->pdu == Pdu { ours });
}

TEST_CASE("PduCodec.helloOfAnotherVersionDecodesItsVersion", "[vtextension]")
{
    // An older helper's Hello, laid out as version 3 laid it: version, memory mode, lockdown. Its body is
    // read no further than its version, so the parent refuses it for that version rather than as malformed.
    auto const versionThree = std::vector<uint8_t> {
        4,
        static_cast<uint8_t>(PduKind::Hello),
        3,
        static_cast<uint8_t>(MemoryMode::Shared),
        static_cast<uint8_t>(LockdownState::LockedDown),
    };
    auto const decoded = decodeFrame(versionThree, Direction::ToParent, ChannelKind::Control, PduLimits {});
    REQUIRE(decoded.has_value());
    CHECK(decoded->pdu == Pdu { Hello { .version = 3 } });
    CHECK(decoded->consumed == versionThree.size());

    // A later one with more fields than this version knows likewise; one without a version is still
    // malformed.
    constexpr auto LaterVersion = ProtocolVersion + 1;
    auto const later = std::vector<uint8_t> {
        8, static_cast<uint8_t>(PduKind::Hello), static_cast<uint8_t>(LaterVersion), 1, 2, 3, 4, 5, 6
    };
    auto const laterDecoded = decodeFrame(later, Direction::ToParent, ChannelKind::Control, PduLimits {});
    REQUIRE(laterDecoded.has_value());
    CHECK(laterDecoded->pdu == Pdu { Hello { .version = LaterVersion } });
    auto const empty = std::vector<uint8_t> { 1, static_cast<uint8_t>(PduKind::Hello) };
    CHECK(decodeFrame(empty, Direction::ToParent, ChannelKind::Control, PduLimits {}).error()
          == DecodeError::Truncated);
}

TEST_CASE("LockdownSteps.oneRowPerStep", "[vtextension]")
{
    constexpr auto ThisVersion = static_cast<uint8_t>(ProtocolVersion);
    auto const& helloRow = PduTable.at(std::to_underlying(PduKind::Hello) - 1);
    auto const steps = lockdownSteps();
    for (auto const index: std::views::iota(std::size_t { 0 }, steps.size()))
    {
        auto const& row = steps[index];
        INFO("step " << index << ": " << row.text);
        CHECK(std::to_underlying(row.step) == index);
        CHECK(lockdownStepText(row.step) == row.text);
        CHECK_FALSE(row.text.empty());
        // Users read these: they name the role, never the engine.
        auto lowered = std::string { row.text };
        std::ranges::transform(lowered, lowered.begin(), [](char character) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        });
        for (auto const engine: { "wasm", "wamr", "wasmtime", "webassembly" })
            CHECK_FALSE(lowered.contains(engine));
        // Every step the table names is one the wire carries, as the step that failed and as the one lacked.
        auto const step = static_cast<uint8_t>(index);
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Hello),
                              std::vector<uint8_t> { ThisVersion, 0, 0, step, 0, 0 }),
                      helloRow)
              == std::nullopt);
        CHECK(errorOf(frameOf(std::to_underlying(PduKind::Hello),
                              std::vector<uint8_t> { ThisVersion, 0, 0, 0, 0, step }),
                      helloRow)
              == std::nullopt);
    }
    // And the wire carries no step past the table's last, in either place.
    auto const pastTheLast = static_cast<uint8_t>(lockdownSteps().size());
    CHECK(errorOf(frameOf(std::to_underlying(PduKind::Hello),
                          std::vector<uint8_t> { ThisVersion, 0, 0, pastTheLast, 0, 0 }),
                  helloRow)
          == DecodeError::BadEnum);
    CHECK(errorOf(frameOf(std::to_underlying(PduKind::Hello),
                          std::vector<uint8_t> { ThisVersion, 0, 0, 0, 0, pastTheLast }),
                  helloRow)
          == DecodeError::BadEnum);
    // A value naming no step reads as no step at all.
    CHECK(lockdownStepText(static_cast<LockdownStep>(pastTheLast)) == lockdownStepText(LockdownStep::None));
}

TEST_CASE("PduCodec.grantAtItsLargestFitsItsCap", "[vtextension]")
{
    // Every field at its largest: still under the Instantiate row's cap, and round-tripped.
    auto const largest = Pdu { Instantiate {
        .moduleId = UINT32_MAX,
        .instanceId = UINT32_MAX,
        .interruptSlot = UINT32_MAX,
        .memory =
            MemoryGrant { .handle = UINT64_MAX, .objectBytes = UINT64_MAX, .initialBytes = UINT64_MAX } } };
    auto const frame = encoded(largest);
    auto const& row = rowOf(largest);
    CHECK(bodyBytesOf(frame) <= row.sizeCap(PduLimits {}));
    auto const decoded = decodeFrame(frame, row.direction, ChannelKind::Control, PduLimits {});
    REQUIRE(decoded.has_value());
    CHECK(decoded->pdu == largest);

    // And so is a Grow.
    auto const grow = Pdu { Grow { .instanceId = UINT32_MAX, .bytes = UINT64_MAX } };
    CHECK(bodyBytesOf(encoded(grow)) <= rowOf(grow).sizeCap(PduLimits {}));
}

TEST_CASE("PduCodec.memoryObjectBytes", "[vtextension]")
{
    constexpr auto KiB = uint64_t { 1024 };
    constexpr auto MiB = 1024 * KiB;
    STATIC_CHECK(WasmPageBytes == 64 * KiB);
    STATIC_CHECK(memoryObjectBytes(0) == 64 * KiB);
    STATIC_CHECK(memoryObjectBytes(1) == 64 * KiB);
    STATIC_CHECK(memoryObjectBytes(64 * KiB) == 64 * KiB);
    STATIC_CHECK(memoryObjectBytes((64 * KiB) + 1) == 128 * KiB);
    STATIC_CHECK(memoryObjectBytes(32 * MiB) == 32 * MiB);
    STATIC_CHECK(memoryObjectBytes((32 * MiB) + 1) == (32 * MiB) + (64 * KiB));
    // No cap wraps around to 0, which names a copy-mode host.
    STATIC_CHECK(memoryObjectBytes(UINT64_MAX) == MaxMemoryObjectBytes);
    STATIC_CHECK(memoryObjectBytes(MaxMemoryObjectBytes + 1) == MaxMemoryObjectBytes);
    STATIC_CHECK(memoryObjectBytes(MaxMemoryObjectBytes) == MaxMemoryObjectBytes);
    STATIC_CHECK(MaxMemoryObjectBytes % WasmPageBytes == 0);
    STATIC_CHECK(MaxMemoryObjectBytes > UINT64_MAX - WasmPageBytes);
}

TEST_CASE("PduCodec.mutatedFramesNeverCrash", "[vtextension]")
{
    auto const all = samples();
    auto const frames =
        std::ranges::to<std::vector<std::vector<uint8_t>>>(all | std::views::transform(encoded));
    constexpr auto Seeds = std::array { uint32_t { 0x5eed } };
    for (auto const seed: Seeds)
    {
        INFO("seed " << seed);
        // std::mt19937's output is fully specified, unlike the distributions', so every standard library
        // mutates alike.
        auto random = std::mt19937 { seed };
        auto const pick = [&random](std::size_t bound) {
            return static_cast<std::size_t>(random() % bound);
        };
        auto decodes = std::size_t { 0 };
        for (auto const iteration: std::views::iota(0, 10'000))
        {
            auto const index = pick(frames.size());
            auto frame = frames[index];
            switch (pick(3))
            {
                case 0: // Flips up to four bytes to anything.
                    for ([[maybe_unused]] auto const flip: std::views::iota(std::size_t { 0 }, 1 + pick(4)))
                        frame[pick(frame.size())] = static_cast<uint8_t>(pick(256));
                    break;
                case 1: // Cuts the frame short.
                    frame.resize(pick(frame.size()));
                    break;
                default: // Splices the tail of another frame onto a prefix of this one.
                {
                    auto const& other = frames[pick(frames.size())];
                    frame.resize(pick(frame.size()) + 1);
                    frame.insert(frame.end(),
                                 other.begin() + static_cast<std::ptrdiff_t>(pick(other.size())),
                                 other.end());
                    break;
                }
            }
            auto const& row = rowOf(all[index]);
            auto const decoded = decodeFrame(frame, row.direction, homeChannelOf(row), PduLimits {});
            if (!decoded)
                continue;
            // What decodes is a frame of its own: it encodes again to what decodes alike.
            ++decodes;
            INFO("iteration " << iteration);
            CHECK(decoded->consumed <= frame.size());
            auto const redecoded =
                decodeFrame(encoded(decoded->pdu), row.direction, homeChannelOf(row), PduLimits {});
            REQUIRE(redecoded.has_value());
            CHECK(redecoded->pdu == decoded->pdu);
        }
        // Byte flips in a field's value leave many frames valid; a run that decoded none tested nothing.
        CHECK(decodes > 0);
    }
}
