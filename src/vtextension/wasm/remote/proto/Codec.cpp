// SPDX-License-Identifier: Apache-2.0
//
// Every PDU is a struct whose fields are listed once, by members(); the writers and readers below walk that
// list by field type. A new PDU is a struct, its members(), its table row (PduTable.hpp) and an instantiation
// at the bottom of this file.
#include <vtextension/wasm/remote/proto/Codec.hpp>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <vtextension/wasm/remote/proto/PduTable.hpp>

namespace vtextension::wasm::remote::proto
{

namespace
{
    /// The outcome of reading one field.
    using Status = std::expected<void, DecodeError>;

    /// Whether @p T is @p U, or a const @p U.
    template <typename T, typename U>
    concept Of = std::same_as<std::remove_const_t<T>, U>;

    /// An enumeration the wire carries as one byte.
    template <typename T>
    concept WireEnum = std::is_enum_v<T> && sizeof(T) == 1;

    // Whether a byte names an enumerator, for every enumeration the wire carries; a byte that does not is
    // BadEnum. A switch without a default, so that the pedantic build's -Wswitch stops it compiling when an
    // enumerator is added and not named here; ExtensionError is checked against its description table, which
    // its own static_assert keeps complete.
    constexpr bool isEnumerator(ValueType value) noexcept
    {
        switch (value)
        {
            case ValueType::Other:
            case ValueType::I32:
            case ValueType::I64:
            case ValueType::F32:
            case ValueType::F64: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(ExternKind value) noexcept
    {
        switch (value)
        {
            case ExternKind::Function:
            case ExternKind::Memory:
            case ExternKind::Table:
            case ExternKind::Global: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(Linkage value) noexcept
    {
        switch (value)
        {
            case Linkage::Unsatisfied:
            case Linkage::Satisfied: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(CallFailure value) noexcept
    {
        switch (value)
        {
            case CallFailure::Trap:
            case CallFailure::Interrupted:
            case CallFailure::MemoryGrowthRefused:
            case CallFailure::HostFailure:
            case CallFailure::HostCrashed: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(ExtensionError value) noexcept
    {
        return std::to_underlying(value) < ExtensionErrorTexts.size();
    }
    constexpr bool isEnumerator(MemoryMode value) noexcept
    {
        switch (value)
        {
            case MemoryMode::Copy:
            case MemoryMode::Shared: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(LockdownState value) noexcept
    {
        switch (value)
        {
            case LockdownState::Failed:
            case LockdownState::Unsandboxed:
            case LockdownState::LockedDown: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(LockdownStep value) noexcept
    {
        switch (value)
        {
            case LockdownStep::None:
            case LockdownStep::CoreDumps:
            case LockdownStep::Dumpable:
            case LockdownStep::Tracing:
            case LockdownStep::FaultReports:
            case LockdownStep::NoNewPrivileges:
            case LockdownStep::FileSystem:
            case LockdownStep::SystemCalls:
            case LockdownStep::ThreadSync:
            case LockdownStep::ResourceCaps:
            case LockdownStep::Capabilities:
            case LockdownStep::DescriptorRights:
            case LockdownStep::Profile:
            case LockdownStep::Container:
            case LockdownStep::Mitigations:
            case LockdownStep::Job:
            case LockdownStep::Priming:
            case LockdownStep::WriteXorExecute: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(ReleaseTarget value) noexcept
    {
        switch (value)
        {
            case ReleaseTarget::Instance:
            case ReleaseTarget::Module:
            case ReleaseTarget::Runtime: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(MemoryStatus value) noexcept
    {
        switch (value)
        {
            case MemoryStatus::OutOfBounds:
            case MemoryStatus::Ok: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(GrowStatus value) noexcept
    {
        switch (value)
        {
            case GrowStatus::Refused:
            case GrowStatus::Granted: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(ArtifactRequest value) noexcept
    {
        switch (value)
        {
            case ArtifactRequest::None:
            case ArtifactRequest::Wanted: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(HostDelivery value) noexcept
    {
        switch (value)
        {
            case HostDelivery::Synchronous:
            case HostDelivery::Deferred:
            case HostDelivery::Prepared: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(ResultCopy value) noexcept
    {
        switch (value)
        {
            case ResultCopy::None:
            case ResultCopy::Bytes: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(PostReturn value) noexcept
    {
        switch (value)
        {
            case PostReturn::None:
            case PostReturn::Called: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(CopyStatus value) noexcept
    {
        switch (value)
        {
            case CopyStatus::None:
            case CopyStatus::Copied:
            case CopyStatus::OutOfBounds:
            case CopyStatus::TooLarge: return true;
        }
        return false;
    }
    constexpr bool isEnumerator(ModuleSource value) noexcept
    {
        switch (value)
        {
            case ModuleSource::Compiled:
            case ModuleSource::Artifact: return true;
        }
        return false;
    }

    /// A vector field, with the most elements the wire lets it hold. Its count is checked before a single
    /// element is read: the byte caps bound the body, not what its elements cost once decoded, and a
    /// description costs a hundred times its smallest encoding. A byte string is listed Capped where it has
    /// a cap of its own, below its frame's.
    /// @tparam Vector The field's type: a std::vector, const or not.
    template <typename Vector>
    struct Capped
    {
        Vector& values;       ///< The field.
        std::size_t maxCount; ///< The most elements it may hold.
    };

    /// @return @p values, capped at @p maxCount elements.
    template <typename Vector>
    constexpr Capped<Vector> capped(Vector& values, std::size_t maxCount) noexcept
    {
        return Capped<Vector> { .values = values, .maxCount = maxCount };
    }

    /// @return The fields a members() lists: references to scalar fields, and Capped vector fields by value.
    template <typename... Fields>
    constexpr std::tuple<Fields...> fields(Fields&&... list) noexcept
    {
        return std::tuple<Fields...> { std::forward<Fields>(list)... };
    }

    // The fields of every struct the wire carries, in wire order. Each takes the struct const or not, so that
    // the writers and the readers walk the one list. A vector is listed Capped, and only so: no reader or
    // writer takes a plain std::vector of elements, so an uncapped one does not compile.
    constexpr auto members(Of<FunctionSignature> auto& value) noexcept
    {
        return fields(capped(value.parameters, MaxSignatureValues),
                      capped(value.results, MaxSignatureValues));
    }
    constexpr auto members(Of<ImportDescription> auto& value) noexcept
    {
        return fields(value.module, value.name, value.kind, value.signature, value.linkage);
    }
    constexpr auto members(Of<ExportDescription> auto& value) noexcept
    {
        return fields(value.name, value.kind, value.signature, value.initialPages);
    }
    constexpr auto members(Of<WireHostFunction> auto& value) noexcept
    {
        return fields(value.module, value.name, value.parameterCount, value.delivery);
    }
    constexpr auto members(Of<PreparedBlock> auto& value) noexcept
    {
        return fields(value.alignment, capped(value.bytes, MaxPreparedBytes));
    }
    constexpr auto members(Of<PreparedAddress> auto& value) noexcept
    {
        return fields(value.block, value.offset, value.target);
    }
    constexpr auto members(Of<PreparedHostResult> auto& value) noexcept
    {
        return fields(value.functionIndex,
                      value.allocatorOrdinal,
                      capped(value.blocks, MaxPreparedBlocks),
                      capped(value.addresses, MaxPreparedBlocks));
    }
    constexpr auto members(Of<Hello> auto& value) noexcept
    {
        return fields(value.version,
                      value.memoryMode,
                      value.lockdown,
                      value.failedStep,
                      value.failureCode,
                      value.unavailableStep);
    }
    constexpr auto members(Of<CreateRuntime> auto& value) noexcept
    {
        return fields(value.runtimeId,
                      value.memoryBytes,
                      value.stackBytes,
                      value.tableElements,
                      capped(value.functions, MaxHostFunctions));
    }
    constexpr auto members(Of<RuntimeCreated> auto& value) noexcept
    {
        return fields(value.runtimeId, value.error, value.artifactFingerprint);
    }
    constexpr auto members(Of<Load> auto& value) noexcept
    {
        return fields(value.runtimeId,
                      value.moduleId,
                      value.bytes,
                      capped(value.artifact, MaxArtifactBytes),
                      value.wantArtifact);
    }
    constexpr auto members(Of<Loaded> auto& value) noexcept
    {
        return fields(value.moduleId,
                      value.error,
                      capped(value.imports, MaxImports),
                      capped(value.exports, MaxExports),
                      value.source,
                      capped(value.artifact, MaxArtifactBytes));
    }
    constexpr auto members(Of<Instantiate> auto& value) noexcept
    {
        return fields(value.moduleId, value.instanceId, value.interruptSlot, value.memory);
    }
    constexpr auto members(Of<MemoryGrant> auto& value) noexcept
    {
        return fields(value.handle, value.objectBytes, value.initialBytes);
    }
    constexpr auto members(Of<Instantiated> auto& value) noexcept
    {
        return fields(value.instanceId, value.error, capped(value.callableExports, MaxExports));
    }
    constexpr auto members(Of<Release> auto& value) noexcept
    {
        return fields(value.target, value.id);
    }
    constexpr auto members(Of<Call> auto& value) noexcept
    {
        return fields(value.instanceId,
                      value.exportOrdinal,
                      capped(value.argv, MaxCallValues),
                      value.copy,
                      value.maxBytes,
                      value.postReturn,
                      value.postReturnOrdinal,
                      capped(value.prepared, MaxPreparedResults));
    }
    constexpr auto members(Of<CallHost> auto& value) noexcept
    {
        return fields(
            value.functionIndex, capped(value.arguments, MaxHostParameters), value.guestCpuNanoseconds);
    }
    constexpr auto members(Of<HostResult> auto& value) noexcept
    {
        return fields(value.error);
    }
    constexpr auto members(Of<CallResult> auto& value) noexcept
    {
        return fields(value.failure,
                      capped(value.argv, MaxCallValues),
                      capped(value.deferred, MaxDeferredHostCalls),
                      value.copied,
                      value.bytes,
                      value.guestCpuNanoseconds);
    }
    constexpr auto members(Of<MemoryRead> auto& value) noexcept
    {
        return fields(value.instanceId, value.address, value.size);
    }
    constexpr auto members(Of<MemoryData> auto& value) noexcept
    {
        return fields(value.status, value.bytes);
    }
    constexpr auto members(Of<MemoryWrite> auto& value) noexcept
    {
        return fields(value.instanceId, value.address, value.bytes);
    }
    constexpr auto members(Of<Grow> auto& value) noexcept
    {
        return fields(value.instanceId, value.bytes);
    }
    constexpr auto members(Of<Grown> auto& value) noexcept
    {
        return fields(value.status);
    }

    /// A struct whose fields members() lists.
    template <typename T>
    concept Described = requires(T& value) { members(value); };

    // Whether every list in a value, however deep, holds at most its cap: what a reader would refuse, an
    // encoder refuses first. Declared before any is defined, as the writers below are.
    template <typename T>
    [[nodiscard]] constexpr bool withinCaps(T const& value) noexcept;
    [[nodiscard]] constexpr bool withinCaps(Capped<std::vector<std::byte> const> const& field) noexcept;
    template <typename T>
    [[nodiscard]] constexpr bool withinCaps(Capped<std::vector<T> const> const& field) noexcept;
    template <Described T>
    [[nodiscard]] constexpr bool withinCaps(T const& value) noexcept;

    /// Scalars, strings and byte strings hold no capped list.
    template <typename T>
    constexpr bool withinCaps(T const& /*value*/) noexcept
    {
        return true;
    }

    /// A capped byte string holds no list, only its bytes.
    constexpr bool withinCaps(Capped<std::vector<std::byte> const> const& field) noexcept
    {
        return field.values.size() <= field.maxCount;
    }

    template <typename T>
    constexpr bool withinCaps(Capped<std::vector<T> const> const& field) noexcept
    {
        return field.values.size() <= field.maxCount
               && std::ranges::all_of(field.values, [](T const& element) { return withinCaps(element); });
    }

    template <Described T>
    constexpr bool withinCaps(T const& value) noexcept
    {
        return std::apply([](auto const&... list) { return (withinCaps(list) && ...); }, members(value));
    }

    // Writers, declared before any is defined, so that each finds the others whatever it nests.
    void write(Writer& writer, uint32_t value);
    void write(Writer& writer, uint64_t value);
    template <WireEnum E>
    void write(Writer& writer, E value);
    template <WireEnum E>
    void write(Writer& writer, std::optional<E> const& value);
    void write(Writer& writer, std::string const& value);
    void write(Writer& writer, std::vector<std::byte> const& value);
    void write(Writer& writer, Capped<std::vector<std::byte> const> const& field);
    template <typename T>
    void write(Writer& writer, Capped<std::vector<T> const> const& field);
    template <Described T>
    void write(Writer& writer, T const& value);

    void write(Writer& writer, uint32_t value)
    {
        writer.varint(value);
    }

    void write(Writer& writer, uint64_t value)
    {
        writer.varint(value);
    }

    template <WireEnum E>
    void write(Writer& writer, E value)
    {
        writer.u8(std::to_underlying(value));
    }

    /// A status: 0 for none, else the enumerator's value + 1.
    template <WireEnum E>
    void write(Writer& writer, std::optional<E> const& value)
    {
        writer.u8(value ? static_cast<uint8_t>(std::to_underlying(*value) + 1) : uint8_t { 0 });
    }

    void write(Writer& writer, std::string const& value)
    {
        writer.varint(value.size());
        writer.bytes(std::as_bytes(std::span { value }));
    }

    void write(Writer& writer, std::vector<std::byte> const& value)
    {
        writer.varint(value.size());
        writer.bytes(value);
    }

    /// A capped byte string is written as any other: its cap is checked by withinCaps(), before.
    void write(Writer& writer, Capped<std::vector<std::byte> const> const& field)
    {
        write(writer, field.values);
    }

    template <typename T>
    void write(Writer& writer, Capped<std::vector<T> const> const& field)
    {
        writer.varint(field.values.size());
        for (auto const& value: field.values)
            write(writer, value);
    }

    template <Described T>
    void write(Writer& writer, T const& value)
    {
        std::apply([&writer](auto const&... list) { (write(writer, list), ...); }, members(value));
    }

    // Readers, likewise declared first.
    Status read(Reader& reader, uint32_t& value);
    Status read(Reader& reader, uint64_t& value);
    template <WireEnum E>
    Status read(Reader& reader, E& value);
    template <WireEnum E>
    Status read(Reader& reader, std::optional<E>& value);
    Status read(Reader& reader, std::string& value);
    Status read(Reader& reader, std::vector<std::byte>& value);
    Status read(Reader& reader, Capped<std::vector<std::byte>> const& field);
    template <typename T>
    Status read(Reader& reader, Capped<std::vector<T>> const& field);
    template <Described T>
    Status read(Reader& reader, T& value);

    Status read(Reader& reader, uint32_t& value)
    {
        return reader.varint32().transform([&value](uint32_t read) { value = read; });
    }

    Status read(Reader& reader, uint64_t& value)
    {
        return reader.varint64().transform([&value](uint64_t read) { value = read; });
    }

    template <WireEnum E>
    Status read(Reader& reader, E& value)
    {
        return reader.u8().and_then([&value](uint8_t byte) -> Status {
            auto const candidate = static_cast<E>(byte);
            if (!isEnumerator(candidate))
                return std::unexpected(DecodeError::BadEnum);
            value = candidate;
            return {};
        });
    }

    template <WireEnum E>
    Status read(Reader& reader, std::optional<E>& value)
    {
        return reader.u8().and_then([&value](uint8_t byte) -> Status {
            if (byte == 0)
            {
                value.reset();
                return {};
            }
            auto const candidate = static_cast<E>(byte - 1);
            if (!isEnumerator(candidate))
                return std::unexpected(DecodeError::BadEnum);
            value = candidate;
            return {};
        });
    }

    Status read(Reader& reader, std::string& value)
    {
        return reader.varint64()
            .and_then([&](uint64_t count) { return reader.bytes(count); })
            .transform(
                [&value](std::span<uint8_t const> bytes) { value.assign(bytes.begin(), bytes.end()); });
    }

    Status read(Reader& reader, std::vector<std::byte>& value)
    {
        return reader.varint64()
            .and_then([&](uint64_t count) { return reader.bytes(count); })
            .transform([&value](std::span<uint8_t const> bytes) {
                auto const view = std::as_bytes(bytes);
                value.assign(view.begin(), view.end());
            });
    }

    /// A capped byte string's count is checked before its bytes are taken.
    Status read(Reader& reader, Capped<std::vector<std::byte>> const& field)
    {
        return reader.varint64()
            .and_then([&](uint64_t count) -> std::expected<std::span<uint8_t const>, DecodeError> {
                if (count > field.maxCount)
                    return std::unexpected(DecodeError::OverCap);
                return reader.bytes(count);
            })
            .transform([&field](std::span<uint8_t const> bytes) {
                auto const view = std::as_bytes(bytes);
                field.values.assign(view.begin(), view.end());
            });
    }

    template <typename T>
    Status read(Reader& reader, Capped<std::vector<T>> const& field)
    {
        auto const count = reader.varint64();
        if (!count)
            return std::unexpected(count.error());
        if (*count > field.maxCount)
            return std::unexpected(DecodeError::OverCap);
        auto& values = field.values;
        values.clear();
        values.reserve(boundedReserveCount<T>(*count, reader.remaining()));
        for ([[maybe_unused]] auto const index: std::views::iota(uint64_t { 0 }, *count))
        {
            auto& element = values.emplace_back();
            if (auto const status = read(reader, element); !status)
                return status;
        }
        return {};
    }

    template <Described T>
    Status read(Reader& reader, T& value)
    {
        auto status = Status {};
        std::apply([&](auto&&... list) { static_cast<void>(((status = read(reader, list)) && ...)); },
                   members(value));
        return status;
    }

    /// @return The largest frame length any kind may declare under @p limits: its body and its kind.
    [[nodiscard]] uint64_t largestFrameLength(PduLimits const& limits) noexcept
    {
        return std::ranges::max(PduTable | std::views::transform([&limits](PduRow const& row) {
                                    return row.sizeCap(limits);
                                }))
               + MaxVarint32Bytes;
    }

} // namespace

template <typename Body>
std::expected<Pdu, DecodeError> decodeBody(std::span<uint8_t const> body)
{
    auto reader = Reader { body };
    auto value = Body {};
    if constexpr (std::same_as<Body, Hello>)
    {
        // A Hello's version comes first, and is all that is read of another version's Hello: what follows is
        // that version's to lay out, and a peer speaking it is refused for its version, not as malformed.
        auto const version = Reader { body }.varint32();
        if (!version)
            return std::unexpected(version.error());
        if (*version != ProtocolVersion)
            return Pdu { Hello { .version = *version } };
    }
    return read(reader, value).and_then([&]() -> std::expected<Pdu, DecodeError> {
        if (!reader.atEnd())
            return std::unexpected(DecodeError::TrailingBytes);
        return Pdu { std::move(value) };
    });
}

PduKind kindOf(Pdu const& pdu) noexcept
{
    return static_cast<PduKind>(pdu.index() + 1);
}

std::expected<std::vector<uint8_t>, EncodeError> encodeFrame(Pdu const& pdu)
{
    if (!std::visit([](auto const& value) { return withinCaps(value); }, pdu))
        return std::unexpected(EncodeError::OverCap);

    // Every kind fits a one-byte varint, so the kind is its value's byte.
    static_assert(std::to_underlying(PduKind::Grown) < 0x80);
    auto body = Writer {};
    std::visit([&body](auto const& value) { write(body, value); }, pdu);
    auto const bodyBytes = body.take();

    auto frame = Writer {};
    frame.varint(1 + bodyBytes.size());
    frame.u8(std::to_underlying(kindOf(pdu)));
    frame.bytes(std::as_bytes(std::span { bodyBytes }));
    return frame.take();
}

namespace
{
    /// A frame's header, read and checked.
    struct FrameHeader
    {
        std::size_t frameStart; ///< Where the frame's length ends and its kind begins.
        std::size_t length;     ///< How many bytes the kind and body span.
        std::size_t kindBytes;  ///< How many bytes of them the kind spans.
        PduRow const* row;      ///< The kind's row.
    };

    /// Reads and checks the header of the frame at the front of @p buffer. @see frameSizeOf
    [[nodiscard]] std::expected<FrameHeader, DecodeError> readHeader(std::span<uint8_t const> buffer,
                                                                     Direction arriving,
                                                                     ChannelKind channel,
                                                                     PduLimits const& limits)
    {
        auto header = Reader { buffer };
        auto const length = header.varint64();
        if (!length)
            return std::unexpected(length.error() == DecodeError::Truncated ? DecodeError::NeedMoreData
                                                                            : length.error());
        // Refused before the kind is known, so that no header makes the reader wait for more than any kind
        // holds.
        if (*length > largestFrameLength(limits))
            return std::unexpected(DecodeError::OverCap);
        auto const frameStart = header.consumed();
        auto const available = buffer.size() - frameStart;
        auto const complete = available >= *length;

        // The kind lies inside the frame: running past what arrived waits, running past the frame is a lie.
        auto frame =
            Reader { buffer.subspan(frameStart, complete ? static_cast<std::size_t>(*length) : available) };
        auto const kind = frame.varint32();
        if (!kind)
            return std::unexpected(kind.error() == DecodeError::Truncated && !complete
                                       ? DecodeError::NeedMoreData
                                       : kind.error());
        if (*kind == 0 || *kind > PduTable.size())
            return std::unexpected(DecodeError::UnknownKind);
        auto const& row = PduTable[*kind - 1];
        if (row.direction != arriving)
            return std::unexpected(DecodeError::WrongDirection);
        if (!travelsOn(row, channel))
            return std::unexpected(DecodeError::WrongChannel);
        if (*length - frame.consumed() > row.sizeCap(limits))
            return std::unexpected(DecodeError::OverCap);
        return FrameHeader { .frameStart = frameStart,
                             .length = static_cast<std::size_t>(*length),
                             .kindBytes = frame.consumed(),
                             .row = &row };
    }
} // namespace

std::expected<std::size_t, DecodeError> frameSizeOf(std::span<uint8_t const> buffer,
                                                    Direction arriving,
                                                    ChannelKind channel,
                                                    PduLimits const& limits)
{
    return readHeader(buffer, arriving, channel, limits).transform([](FrameHeader const& header) {
        return header.frameStart + header.length;
    });
}

std::expected<DecodedFrame, DecodeError> decodeFrame(std::span<uint8_t const> buffer,
                                                     Direction arriving,
                                                     ChannelKind channel,
                                                     PduLimits const& limits)
{
    auto const header = readHeader(buffer, arriving, channel, limits);
    if (!header)
        return std::unexpected(header.error());
    auto const consumed = header->frameStart + header->length;
    if (buffer.size() < consumed)
        return std::unexpected(DecodeError::NeedMoreData);
    auto const bodyBytes = header->length - header->kindBytes;
    return header->row->decode(buffer.subspan(header->frameStart + header->kindBytes, bodyBytes))
        .and_then([&](Pdu&& pdu) -> std::expected<DecodedFrame, DecodeError> {
            // A field past its own cap, in a frame within its kind's.
            if (!withinLimits(pdu, bodyBytes, limits))
                return std::unexpected(DecodeError::OverCap);
            return DecodedFrame { .pdu = std::move(pdu), .consumed = consumed };
        });
}

// The bodies the PduTable decodes, one per Pdu alternative; the table's static_assert names each.
template std::expected<Pdu, DecodeError> decodeBody<Hello>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<CreateRuntime>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<RuntimeCreated>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<Load>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<Loaded>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<Instantiate>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<Instantiated>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<Release>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<Call>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<CallHost>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<HostResult>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<CallResult>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<MemoryRead>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<MemoryData>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<MemoryWrite>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<Grow>(std::span<uint8_t const>);
template std::expected<Pdu, DecodeError> decodeBody<Grown>(std::span<uint8_t const>);

} // namespace vtextension::wasm::remote::proto
