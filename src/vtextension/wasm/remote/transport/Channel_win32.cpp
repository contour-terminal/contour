// SPDX-License-Identifier: Apache-2.0
//
// The channel on Windows: the two ends of a byte-mode named pipe, opened for overlapped I/O and waited on, so
// that shutdown() can cancel a read or write blocked on another thread. The pipe's name is random, the first
// instance is demanded (so that a pipe someone else created first fails the pair rather than joins it),
// remote clients are refused, only the current user may open it, and neither handle is inheritable. In an
// AppContainer the pipe lives in the container's own namespace, the only one it may create one in, and only
// that container may open it.
//
// A pipe has no half-close: its peer's stream ends only when this end's handle is closed. So shutdown()
// cancels what is in flight and closes the handle as soon as the last transfer on it has returned. Every
// transfer, and shutdown()'s own cancel, is counted while it may touch the handle, each counting itself
// before it reads or changes the state; whichever finds the end shut down with nothing in flight closes the
// handle, exactly once (a compare-exchange from ShutDown to Closed). All of it is sequentially consistent.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <vtextension/wasm/remote/transport/Channel.hpp>

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

namespace vtextension::wasm::remote::transport
{

namespace
{
    /// How large the pipe's buffers are, each way.
    constexpr auto PipeBufferBytes = DWORD { 64 * 1024 };

    /// The most bytes one ReadFile or WriteFile moves.
    constexpr auto MaxTransferBytes = std::size_t { 1024 } * 1024 * 1024;

    /// How long a transfer may take.
    enum class Completion : uint8_t
    {
        Poll, ///< Only what completes at once: a transfer still pending is cancelled.
        Wait, ///< Until it completed, or the end was shut down.
    };

    /// Where an end is in its life.
    enum class EndState : uint8_t
    {
        Open,     ///< Transfers run.
        ShutDown, ///< Transfers fail `Closed`; the handle is closed once none is in flight.
        Closed,   ///< The handle is closed.
    };

    /// Which way a transfer moves bytes: each end has an event per direction, since one send and one receive
    /// may run at once, and never two of either (Channel.hpp).
    enum class TransferDirection : uint8_t
    {
        Send,    ///< WriteFile().
        Receive, ///< ReadFile().
    };

    /// An event overlapped operations signal: a manual-reset one, closed when this is destroyed.
    class OverlappedEvent
    {
      public:
        OverlappedEvent() noexcept: _event { ::CreateEventW(nullptr, TRUE, FALSE, nullptr) } {}
        ~OverlappedEvent()
        {
            if (_event)
                ::CloseHandle(_event);
        }
        OverlappedEvent(OverlappedEvent const&) = delete;
        OverlappedEvent& operator=(OverlappedEvent const&) = delete;
        OverlappedEvent(OverlappedEvent&& other) noexcept: _event { std::exchange(other._event, nullptr) } {}
        OverlappedEvent& operator=(OverlappedEvent&&) = delete;

        /// @return The event; null if it could not be created.
        [[nodiscard]] HANDLE handle() const noexcept { return _event; }

      private:
        HANDLE _event;
    };

    /// The events one end's transfers wait on, one per direction, made with the end and closed with it.
    struct EndEvents
    {
        OverlappedEvent send;    ///< What its sends wait on.
        OverlappedEvent receive; ///< What its receives wait on.
    };

    /// @return Both events of an end; `Io` if the system made either not, so that the end is refused as it is
    ///         made rather than failing every transfer later without a reason.
    [[nodiscard]] std::expected<EndEvents, ChannelError> makeEndEvents()
    {
        auto events = EndEvents {};
        if (events.send.handle() == nullptr || events.receive.handle() == nullptr)
            return std::unexpected(ChannelError::Io);
        return events;
    }

    /// @return Why a call that set @p error failed, for the channel.
    [[nodiscard]] ChannelError channelErrorOf(DWORD error) noexcept
    {
        switch (error)
        {
            case ERROR_BROKEN_PIPE:
            case ERROR_NO_DATA:
            case ERROR_PIPE_NOT_CONNECTED:
            case ERROR_OPERATION_ABORTED: return ChannelError::Closed;
            default: return ChannelError::Io;
        }
    }

    /// Closes a handle that is not owned by a channel yet.
    struct HandleCloser
    {
        void operator()(HANDLE handle) const noexcept { ::CloseHandle(handle); }
    };
    using OwnedHandle = std::unique_ptr<void, HandleCloser>;

    /// @return @p handle owned; nothing if it is INVALID_HANDLE_VALUE, as a failed create returns.
    [[nodiscard]] OwnedHandle own(HANDLE handle) noexcept
    {
        return OwnedHandle { handle == INVALID_HANDLE_VALUE ? nullptr : handle };
    }

    /// Whether this process runs in an AppContainer, as the extension host does on Windows.
    enum class Containment : uint8_t
    {
        Uncontained, ///< Its token is no AppContainer's.
        Contained,   ///< Its token is an AppContainer's.
    };

    /// Where a pipe's name lives, by Containment: an AppContainer may create a pipe only in its own
    /// namespace, which it names `\\.\pipe\LOCAL\` (CreateNamedPipeW's remarks); anywhere else it is refused.
    constexpr auto PipeNamespaces = std::to_array<std::wstring_view>({
        L"\\\\.\\pipe\\",        // Containment::Uncontained
        L"\\\\.\\pipe\\LOCAL\\", // Containment::Contained
    });
    static_assert(PipeNamespaces.size() == std::size_t { std::to_underlying(Containment::Contained) } + 1,
                  "PipeNamespaces names every Containment");

    /// @return A pipe name no other pair uses, in @p containment's namespace: this process, a serial and 64
    ///         random bits.
    [[nodiscard]] std::wstring uniquePipeName(Containment containment)
    {
        static auto serial = std::atomic<uint64_t> { 0 };
        auto source = std::random_device {};
        auto const high = static_cast<uint64_t>(source());
        auto const random = (high << 32) | source();
        return std::format(L"{}contour-extension-host-{}-{}-{:016x}",
                           PipeNamespaces[std::to_underlying(containment)],
                           ::GetCurrentProcessId(),
                           serial.fetch_add(1),
                           random);
    }

    /// One piece of the token's information, in storage aligned for its header (uint64_t words).
    using TokenInformation = std::vector<uint64_t>;

    /// @return What @p token says of @p kind; nothing if it said nothing.
    [[nodiscard]] std::optional<TokenInformation> readToken(HANDLE token, TOKEN_INFORMATION_CLASS kind)
    {
        auto size = DWORD { 0 };
        ::GetTokenInformation(token, kind, nullptr, 0, &size);
        if (size == 0)
            return std::nullopt;
        auto information = TokenInformation((size + sizeof(uint64_t) - 1) / sizeof(uint64_t));
        if (!::GetTokenInformation(token, kind, information.data(), size, &size))
            return std::nullopt;
        return information;
    }

    /// @return Whether @p token is an AppContainer's. A system that cannot say has no AppContainers.
    [[nodiscard]] Containment containmentOf(HANDLE token) noexcept
    {
        auto isAppContainer = DWORD { 0 };
        auto length = DWORD { 0 };
        if (!::GetTokenInformation(
                token, TokenIsAppContainer, &isAppContainer, sizeof(isAppContainer), &length))
            return Containment::Uncontained;
        return isAppContainer != 0 ? Containment::Contained : Containment::Uncontained;
    }

    /// Security attributes that let only the current user open the pipe -- and, in an AppContainer, only
    /// from that container -- and no child inherit it. Not movable: the attributes point into the
    /// descriptor, and the descriptor into the ACL.
    class OwnerOnlySecurity
    {
        struct Key
        {
        };

      public:
        /// Builds a DACL granting the process's user full access, and its AppContainer too if it runs in one:
        /// a contained caller's access is checked against both, so a DACL naming the user alone would refuse
        /// it the pipe it just made.
        /// @return The attributes; `Io` if the token could not be read or the ACL not made.
        [[nodiscard]] static std::expected<std::unique_ptr<OwnerOnlySecurity>, ChannelError> create()
        {
            auto security = std::make_unique<OwnerOnlySecurity>(Key {});
            auto token = HANDLE { nullptr };
            if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
                return std::unexpected(ChannelError::Io);
            auto const tokenOwner = OwnedHandle { token };
            security->_containment = containmentOf(token);

            auto const tokenUser = readToken(token, TokenUser);
            if (!tokenUser)
                return std::unexpected(ChannelError::Io);
            auto sids =
                std::vector<PSID> { reinterpret_cast<TOKEN_USER const*>(tokenUser->data())->User.Sid };
            // Read only in a container, and kept until the ACL is made: the ACE copies the SID from it.
            auto tokenContainer = std::optional<TokenInformation> {};
            if (security->_containment == Containment::Contained)
            {
                tokenContainer = readToken(token, TokenAppContainerSid);
                if (!tokenContainer)
                    return std::unexpected(ChannelError::Io);
                auto* const container =
                    reinterpret_cast<TOKEN_APPCONTAINER_INFORMATION const*>(tokenContainer->data())
                        ->TokenAppContainer;
                if (container == nullptr)
                    return std::unexpected(ChannelError::Io);
                sids.push_back(container);
            }

            auto aclBytes = sizeof(ACL);
            for (auto* const sid: sids)
                aclBytes += sizeof(ACCESS_ALLOWED_ACE) + ::GetLengthSid(sid);
            security->_acl.resize((aclBytes + sizeof(uint64_t) - 1) / sizeof(uint64_t));
            auto* const acl = reinterpret_cast<ACL*>(security->_acl.data());
            if (!::InitializeAcl(
                    acl, static_cast<DWORD>(security->_acl.size() * sizeof(uint64_t)), ACL_REVISION))
                return std::unexpected(ChannelError::Io);
            // Each ACE copies its SID, so the token's buffers may go once they are added.
            if (!std::ranges::all_of(sids,
                                     [acl](PSID sid) {
                                         return ::AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, sid)
                                                != FALSE;
                                     })
                || !::InitializeSecurityDescriptor(&security->_descriptor, SECURITY_DESCRIPTOR_REVISION)
                || !::SetSecurityDescriptorDacl(&security->_descriptor, TRUE, acl, FALSE))
                return std::unexpected(ChannelError::Io);
            security->_attributes = SECURITY_ATTRIBUTES { .nLength = sizeof(SECURITY_ATTRIBUTES),
                                                          .lpSecurityDescriptor = &security->_descriptor,
                                                          .bInheritHandle = FALSE };
            return security;
        }

        /// Constructs empty attributes; only create() can, and it fills them before handing them out.
        explicit OwnerOnlySecurity(Key /*key*/) noexcept {}
        OwnerOnlySecurity(OwnerOnlySecurity const&) = delete;
        OwnerOnlySecurity& operator=(OwnerOnlySecurity const&) = delete;
        OwnerOnlySecurity(OwnerOnlySecurity&&) = delete;
        OwnerOnlySecurity& operator=(OwnerOnlySecurity&&) = delete;
        ~OwnerOnlySecurity() = default;

        /// @return The attributes to create both ends with.
        [[nodiscard]] SECURITY_ATTRIBUTES* attributes() noexcept { return &_attributes; }

        /// @return Whether the process the attributes were made for runs in an AppContainer: where its pipe's
        ///         name must live.
        [[nodiscard]] Containment containment() const noexcept { return _containment; }

      private:
        std::vector<uint64_t> _acl;
        SECURITY_DESCRIPTOR _descriptor {};
        SECURITY_ATTRIBUTES _attributes {};
        Containment _containment = Containment::Uncontained;
    };
} // namespace

/// One end of the pipe: closed by shutdown() once it drained, or else when it is destroyed.
struct Channel::Native
{
    HANDLE pipe;
    /// The events this end's sends and receives wait on, one per direction, made once with the end: no
    /// transfer makes or closes a handle, so an end holds the same handles whether a transfer is in flight
    /// or not. ReadFile() and WriteFile() reset an event as they start.
    EndEvents events;
    std::atomic<EndState> state { EndState::Open };
    /// Who may touch the handle: every transfer in flight, and every shutdown() from before its state change
    /// until after its cancel, so that no close slips in ahead of that cancel.
    std::atomic<uint32_t> inFlight { 0 };

    /// @param pipe The end's handle, owned from here on.
    /// @param events Its transfers' events (makeEndEvents()).
    Native(HANDLE pipe, EndEvents events) noexcept: pipe { pipe }, events { std::move(events) } {}
    ~Native()
    {
        if (state.load() != EndState::Closed)
            ::CloseHandle(pipe);
    }
    Native(Native const&) = delete;
    Native& operator=(Native const&) = delete;
    Native(Native&&) = delete;
    Native& operator=(Native&&) = delete;

    /// Closes the handle if the end is shut down and nothing is in flight; whoever gets here first does.
    void closeIfDrained() noexcept
    {
        if (inFlight.load() != 0)
            return;
        auto expected = EndState::ShutDown;
        if (state.compare_exchange_strong(expected, EndState::Closed))
            ::CloseHandle(pipe);
    }

    /// Runs one overlapped transfer to completion, or until the end is shut down; or, polled, only as far as
    /// it completes at once.
    /// @param direction Which way it moves bytes: whose event it waits on.
    /// @param start Starts it: ReadFile or WriteFile on the pipe with the given OVERLAPPED.
    /// @param completion Whether to wait for it.
    /// @return How many bytes it moved.
    template <typename Start>
    [[nodiscard]] std::expected<std::size_t, ChannelError> transfer(TransferDirection direction,
                                                                    Start start,
                                                                    Completion completion)
    {
        // Counted before the state is read, and shutdown() stores the state before it reads the count: either
        // this sees the end shut down, or shutdown() sees this in flight and leaves the handle to it.
        inFlight.fetch_add(1);
        auto const result = transferCounted(direction, start, completion);
        inFlight.fetch_sub(1);
        if (state.load() != EndState::Open)
            closeIfDrained();
        return result;
    }

  private:
    template <typename Start>
    [[nodiscard]] std::expected<std::size_t, ChannelError> transferCounted(TransferDirection direction,
                                                                           Start start,
                                                                           Completion completion)
    {
        if (state.load() != EndState::Open)
            return std::unexpected(ChannelError::Closed);
        auto* const event =
            direction == TransferDirection::Send ? events.send.handle() : events.receive.handle();
        auto overlapped = OVERLAPPED {};
        overlapped.hEvent = event;
        if (!start(overlapped))
        {
            auto const error = ::GetLastError();
            if (error != ERROR_IO_PENDING)
                return std::unexpected(channelErrorOf(error));
        }
        // shutdown() sets the state before it cancels: a transfer started before the cancel is cancelled by
        // it, and one started after sees the state here and cancels itself.
        if (state.load() != EndState::Open)
            ::CancelIoEx(pipe, &overlapped);
        auto moved = DWORD { 0 };
        if (!::GetOverlappedResult(pipe, &overlapped, &moved, completion == Completion::Wait ? TRUE : FALSE))
        {
            auto const error = ::GetLastError();
            if (error != ERROR_IO_INCOMPLETE)
                return std::unexpected(channelErrorOf(error));
            // Polled and still pending: what does not fit now is not sent. Cancelled, the transfer reports
            // how much of it the reader took meanwhile, from the front.
            ::CancelIoEx(pipe, &overlapped);
            if (!::GetOverlappedResult(pipe, &overlapped, &moved, TRUE))
            {
                auto const cancelled = ::GetLastError();
                if (cancelled != ERROR_OPERATION_ABORTED)
                    return std::unexpected(channelErrorOf(cancelled));
            }
        }
        if (state.load() != EndState::Open)
            return std::unexpected(ChannelError::Closed);
        return static_cast<std::size_t>(moved);
    }
};

Channel::Channel(std::unique_ptr<Native> native) noexcept: _native { std::move(native) }
{
}

std::expected<Channel, ChannelError> Channel::adopt(NativeHandle handle)
{
    // GetFileType() reports FILE_TYPE_UNKNOWN, with an error, for a handle that is not open.
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE || ::GetFileType(handle) != FILE_TYPE_PIPE)
        return std::unexpected(ChannelError::Io);
    // Made before the end is taken: refused, the handle stays the caller's.
    auto events = makeEndEvents();
    if (!events)
        return std::unexpected(events.error());
    if (!::SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0))
        return std::unexpected(ChannelError::Io);
    return Channel { std::make_unique<Native>(handle, *std::move(events)) };
}

Channel::~Channel() = default;
Channel::Channel(Channel&&) noexcept = default;
Channel& Channel::operator=(Channel&&) noexcept = default;

std::expected<void, ChannelError> Channel::send(std::span<uint8_t const> bytes)
{
    while (!bytes.empty())
    {
        auto const chunk = bytes.first(std::min(bytes.size(), MaxTransferBytes));
        auto const sent = _native->transfer(
            TransferDirection::Send,
            [&](OVERLAPPED& overlapped) {
                return ::WriteFile(
                    _native->pipe, chunk.data(), static_cast<DWORD>(chunk.size()), nullptr, &overlapped);
            },
            Completion::Wait);
        if (!sent)
            return std::unexpected(sent.error());
        bytes = bytes.subspan(*sent);
    }
    return {};
}

std::expected<std::size_t, ChannelError> Channel::trySend(std::span<uint8_t const> bytes)
{
    if (bytes.empty())
        return 0;
    auto const chunk = bytes.first(std::min(bytes.size(), MaxTransferBytes));
    return _native->transfer(
        TransferDirection::Send,
        [&](OVERLAPPED& overlapped) {
            return ::WriteFile(
                _native->pipe, chunk.data(), static_cast<DWORD>(chunk.size()), nullptr, &overlapped);
        },
        Completion::Poll);
}

std::expected<std::size_t, ChannelError> Channel::receiveSome(std::span<uint8_t> buffer)
{
    auto const chunk = buffer.first(std::min(buffer.size(), MaxTransferBytes));
    auto const received = _native->transfer(
        TransferDirection::Receive,
        [&](OVERLAPPED& overlapped) {
            return ::ReadFile(
                _native->pipe, chunk.data(), static_cast<DWORD>(chunk.size()), nullptr, &overlapped);
        },
        Completion::Wait);
    if (received && *received == 0)
        return std::unexpected(ChannelError::Closed);
    return received;
}

void Channel::shutdown() noexcept
{
    if (!_native)
        return;
    // Counted, as a transfer is, before the state changes: a closer acts only once it sees the end shut down,
    // which is after this count is visible, so it finds the count non-zero until the cancel is done. Counting
    // after the state change would leave a window where a finishing transfer closes the handle, and the
    // cancel then reaches a closed handle whose value the system may already have handed out again.
    _native->inFlight.fetch_add(1);
    auto expected = EndState::Open;
    auto const shutsDown = _native->state.compare_exchange_strong(expected, EndState::ShutDown);
    if (shutsDown)
        ::CancelIoEx(_native->pipe, nullptr);
    _native->inFlight.fetch_sub(1);
    // Even a repeated shutdown() closes if it drained last: a transfer that finished while this one was
    // counted left the close to it.
    _native->closeIfDrained();
}

NativeHandle Channel::nativeHandle() const noexcept
{
    return _native && _native->state.load() != EndState::Closed ? _native->pipe : INVALID_HANDLE_VALUE;
}

std::expected<ChannelPair, ChannelError> makeChannelPair()
{
    auto const security = OwnerOnlySecurity::create();
    if (!security)
        return std::unexpected(security.error());

    auto const name = uniquePipeName((*security)->containment());
    auto server =
        own(::CreateNamedPipeW(name.c_str(),
                               PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                               PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                               1,
                               PipeBufferBytes,
                               PipeBufferBytes,
                               0,
                               (*security)->attributes()));
    if (!server)
        return std::unexpected(ChannelError::Io);
    auto client = own(::CreateFileW(name.c_str(),
                                    GENERIC_READ | GENERIC_WRITE,
                                    0,
                                    (*security)->attributes(),
                                    OPEN_EXISTING,
                                    FILE_FLAG_OVERLAPPED,
                                    nullptr));
    if (!client)
        return std::unexpected(ChannelError::Io);
    // The client connected when it opened the pipe; the server's connect only confirms it.
    auto const event = OverlappedEvent {};
    if (!event.handle())
        return std::unexpected(ChannelError::Io);
    auto overlapped = OVERLAPPED {};
    overlapped.hEvent = event.handle();
    if (!::ConnectNamedPipe(server.get(), &overlapped))
    {
        auto const error = ::GetLastError();
        auto connected = DWORD { 0 };
        if (error == ERROR_IO_PENDING)
        {
            if (!::GetOverlappedResult(server.get(), &overlapped, &connected, TRUE))
                return std::unexpected(ChannelError::Io);
        }
        else if (error != ERROR_PIPE_CONNECTED)
            return std::unexpected(ChannelError::Io);
    }
    auto parentEvents = makeEndEvents();
    auto helperEvents = makeEndEvents();
    if (!parentEvents || !helperEvents)
        return std::unexpected(ChannelError::Io);
    // No handle travels beside a pipe's bytes: the helper has nothing to send up.
    return ChannelPair {
        .parent = Channel { std::make_unique<Channel::Native>(server.release(), *std::move(parentEvents)) },
        .helper = Channel { std::make_unique<Channel::Native>(client.release(), *std::move(helperEvents)) },
        .upward = UpwardDescriptors::Refused
    };
}

void closeNativeHandle(NativeHandle handle) noexcept
{
    ::CloseHandle(handle);
}

} // namespace vtextension::wasm::remote::transport
