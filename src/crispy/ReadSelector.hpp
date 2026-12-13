// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <core/log/LogStore.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <system_error>
#include <vector>

#ifndef _WIN32
    #include <crispy/FileDescriptor.hpp>

    #include <fcntl.h>
    #include <poll.h>
    #include <unistd.h>
#endif

#ifdef __linux__
    #include <sys/epoll.h>
    #include <sys/eventfd.h>
#endif

namespace crispy
{

/// Implements waiting for a set of file descriptors to become readable.
///
/// One thread waits (waitOne()) at a time: a PTY's reader. Any thread may want, cancel or wake. cancelRead()
/// relies on it -- one wakeup returns the one wait, where a second waiter could miss it and keep the cancel
/// waiting for good -- and a debug build asserts it.
class PosixReadSelector
{
  public:
    /// @return A selector; or why its descriptors could not be made (the process is out of them), never a
    ///         throw.
    [[nodiscard]] static std::expected<std::unique_ptr<PosixReadSelector>, std::error_code> create()
    {
        // Close-on-exec: a daemon's live upgrade execs itself, and a break pipe that crossed would leak into
        // the new image, two descriptors per session per upgrade.
        auto pfd = std::array<int, 2> { -1, -1 };
#ifdef __APPLE__
        // No pipe2() on macOS: the flags follow the pipe, which leaves a window for a concurrent fork.
        if (::pipe(pfd.data()) != 0)
            return std::unexpected { std::error_code { errno, std::generic_category() } };
        for (int const fd: pfd)
        {
            ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD) | FD_CLOEXEC);
            ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
        }
#else
        if (::pipe2(pfd.data(), O_CLOEXEC | O_NONBLOCK) != 0)
            return std::unexpected { std::error_code { errno, std::generic_category() } };
#endif
        return std::unique_ptr<PosixReadSelector> { new PosixReadSelector {
            FileDescriptor::fromNative(pfd[0]), FileDescriptor::fromNative(pfd[1]) } };
    }

    void wantRead(int fd) noexcept
    {
        auto const _ = std::scoped_lock { _fdsMutex };
        assert(fd >= 0);
        assert(std::count(_fds.begin(), _fds.end(), fd) == 0);
        _fds.push_back(fd);
        std::ranges::sort(_fds);
    }

    [[nodiscard]] size_t size() const noexcept
    {
        auto const _ = std::scoped_lock { _fdsMutex };
        return _fds.size();
    }

    /// Stops waiting for @p fd, and returns only once no waitOne() still polls it: woken, a wait in progress
    /// lets go of it, so that @p fd may be closed at once. Closing a descriptor that another thread polls is
    /// unspecified, and on macOS the close() of a PTY's master can then wait for that poll() for good.
    void cancelRead(int fd) noexcept
    {
        auto lock = std::unique_lock { _fdsMutex };
        assert(std::count(_fds.begin(), _fds.end(), fd) == 1);
        auto gc = std::ranges::remove(_fds, fd);
        _fds.erase(gc.begin(), gc.end());
        if (std::ranges::find(_polled, fd) == _polled.end())
            return;
        // The wait polls it, or is about to: the break pipe returns its poll() either way.
        wakeup();
        // That poll, not the next one the woken wait starts, which no longer has @p fd.
        auto const polling = _pollGeneration;
        _pollEnded.wait(lock, [&] { return _pollGeneration != polling; });
    }

    void wakeup() noexcept
    {
        if (_breakPipeWriter.isOpen())
        {
            auto written = write(_breakPipeWriter, "x", 1);
            if (written == -1)
                errorLog()("Writing to break-pipe failed. {}", std::generic_category().message(errno));
        }
    }

    /// Reports whether @p fd is still a registered read-interest.
    ///
    /// Used by the caller to re-validate, after waitOne() returned, that a concurrent cancelRead()
    /// (e.g. from close() on another thread) has not removed the fd in the meantime — reading from a
    /// cancelled/closed fd must be avoided.
    /// @param fd The file descriptor to test.
    /// @return true iff @p fd is currently registered for read interest.
    [[nodiscard]] bool isWanted(int fd) const noexcept
    {
        auto const _ = std::scoped_lock { _fdsMutex };
        return std::ranges::find(_fds, fd) != _fds.end();
    }

    /// @return How many times waitOne() took a snapshot and ended its poll(), added up: odd while a wait
    ///         polls its snapshot (or is about to), which is what cancelRead() waits out, even in between.
    ///         For tests, to know a wait holds a descriptor, and that it let go.
    [[nodiscard]] uint64_t pollGeneration() const noexcept
    {
        auto const _ = std::scoped_lock { _fdsMutex };
        return _pollGeneration;
    }

    /// Waits until a registered descriptor is readable, or @p timeout passed, or wakeup() was called. One
    /// thread at a time (see the class).
    std::optional<int> waitOne(std::optional<std::chrono::milliseconds> timeout = std::nullopt) noexcept
    {
        if (auto const fd = tryPopPending(); fd.has_value())
            return fd;

        // Snapshot the registered fds under the lock, then run the blocking poll() WITHOUT holding it:
        // a concurrent cancelRead()/wantRead() mutates the shared _fds vector, so iterating it here
        // unsynchronized is a data race (garbage/dangling fd handed to poll, or a crash). The lock must
        // not span poll() itself, or close()'s cancelRead() would block for the whole wait, defeating
        // the independent break-pipe wakeup. A cancelRead() that lands after this snapshot is still
        // handled: the break-pipe wakeup returns poll(), and the caller re-checks isWanted().
        //
        // poll() rather than select(): an fd_set holds only descriptors below FD_SETSIZE (1024), and
        // FD_SET() on a larger one writes past the set into the heap. A daemon hosting a few hundred
        // sessions has far more descriptors open than that.
        auto polled = std::vector<pollfd> {};
        {
            auto const _ = std::scoped_lock { _fdsMutex };
            polled.reserve(_fds.size() + 1);
            polled.push_back(pollfd { .fd = _breakPipeReader.get(), .events = POLLIN, .revents = 0 });
            for (auto const fd: _fds)
                polled.push_back(pollfd { .fd = fd, .events = POLLIN, .revents = 0 });
            // Polled from here until the poll() returned: what a cancelRead() of one of them waits out.
            assert(!isPolling() && "one thread waits on a PosixReadSelector at a time");
            ++_pollGeneration;
            _polled = _fds;
        }

        auto const timeoutMs =
            timeout.has_value()
                ? static_cast<int>(std::clamp<std::chrono::milliseconds::rep>(timeout->count(), 0, INT_MAX))
                : -1;

        auto const result = ::poll(polled.data(), static_cast<nfds_t>(polled.size()), timeoutMs);
        {
            auto const _ = std::scoped_lock { _fdsMutex };
            ++_pollGeneration;
            _polled.clear();
        }
        _pollEnded.notify_all();

        if (result <= 0)
            return std::nullopt;

        // A hung-up or errored descriptor counts as readable, as it did under select(): the reader's
        // read() is what reports the EOF or the error.
        auto constexpr ReadableEvents = static_cast<short>(POLLIN | POLLHUP | POLLERR);

        if ((polled.front().revents & ReadableEvents) != 0)
        {
            // Drain the pipe.
            char buf[256];
            while (read(_breakPipeReader, buf, sizeof(buf)) > 0)
                ;
        }

        {
            auto const _ = std::scoped_lock { _fdsMutex };
            for (auto const& entry: polled | std::views::drop(1))
                if ((entry.revents & ReadableEvents) != 0 && std::ranges::find(_fds, entry.fd) != _fds.end())
                    _pending.push_back(entry.fd);
        }

        return tryPopPending();
    }

  private:
    /// @return Whether a waitOne() holds a snapshot. Called with _fdsMutex held.
    [[nodiscard]] bool isPolling() const noexcept { return _pollGeneration % 2 == 1; }

    std::optional<int> tryPopPending() noexcept
    {
        if (_pending.empty())
        {
            errno = EAGAIN;
            return std::nullopt;
        }

        auto const fd = _pending.front();
        _pending.pop_front();
        return fd;
    }

  private:
    mutable std::mutex _fdsMutex; //!< Guards @c _fds against concurrent cancelRead()/wantRead() while
                                  //!< waitOne() snapshots it; the epoll backend delegates this to the
                                  //!< kernel, the posix backend must synchronize the vector itself.
    std::vector<int> _fds;
    std::vector<int> _polled;           //!< The snapshot the one waitOne() in progress polls; empty between.
    uint64_t _pollGeneration = 0;       //!< Odd while a waitOne() polls its snapshot, see pollGeneration().
    std::condition_variable _pollEnded; //!< Told when a waitOne()'s poll() returned.
    std::deque<int> _pending;
    PosixReadSelector(FileDescriptor reader, FileDescriptor writer) noexcept:
        _breakPipeReader { std::move(reader) }, _breakPipeWriter { std::move(writer) }
    {
    }

    FileDescriptor _breakPipeReader;
    FileDescriptor _breakPipeWriter;
};

// {{{ EpollReadSelector, implements waiting for a set of file descriptors to become readable.
#ifdef __linux__

/// Implements waiting for a set of file descriptors to become readable.
///
class EpollReadSelector
{
  public:
    /// @return A selector; or why its descriptors could not be made (the process is out of them), never a
    ///         throw.
    [[nodiscard]] static std::expected<std::unique_ptr<EpollReadSelector>, std::error_code> create();

    ~EpollReadSelector() = default;

    void wantRead(int fd) noexcept;
    void cancelRead(int fd) noexcept;
    [[nodiscard]] size_t size() const noexcept;
    [[nodiscard]] bool isWanted(int fd) const noexcept;

    void wakeup() const noexcept;
    std::optional<int> waitOne(std::optional<std::chrono::milliseconds> timeout = std::nullopt) noexcept;

  private:
    std::optional<int> tryPopPending() noexcept;
    EpollReadSelector(FileDescriptor epollFd, FileDescriptor eventFd) noexcept;

  private:
    FileDescriptor _epollFd;
    FileDescriptor _eventFd;
    mutable std::mutex _fdsMutex; //!< Guards @c _fds against concurrent cancelRead()/wantRead().
    std::vector<int> _fds;
    std::deque<int> _pending;
};

inline EpollReadSelector::EpollReadSelector(FileDescriptor epollFd, FileDescriptor eventFd) noexcept:
    _epollFd { std::move(epollFd) }, _eventFd { std::move(eventFd) }
{
    auto event = epoll_event {};
    event.events = EPOLLIN;
    event.data.fd = _eventFd;
    epoll_ctl(_epollFd, EPOLL_CTL_ADD, _eventFd, &event);
}

inline std::expected<std::unique_ptr<EpollReadSelector>, std::error_code> EpollReadSelector::create()
{
    auto const failure = [] {
        return std::unexpected { std::error_code { errno, std::generic_category() } };
    };
    auto const epollFd = epoll_create1(EPOLL_CLOEXEC);
    if (epollFd < 0)
        return failure();
    auto epoll = FileDescriptor::fromNative(epollFd);
    auto const eventFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (eventFd < 0)
        return failure();
    return std::unique_ptr<EpollReadSelector> { new EpollReadSelector {
        std::move(epoll), FileDescriptor::fromNative(eventFd) } };
}

// NOLINTNEXTLINE(readability-make-member-function-const)
inline void EpollReadSelector::wantRead(int fd) noexcept
{
    auto event = epoll_event {};
    event.events = EPOLLIN;
    event.data.fd = fd;
    epoll_ctl(_epollFd, EPOLL_CTL_ADD, fd, &event);
    auto const _ = std::scoped_lock { _fdsMutex };
    _fds.push_back(fd);
}

// NOLINTNEXTLINE(readability-make-member-function-const)
inline void EpollReadSelector::cancelRead(int fd) noexcept
{
    auto event = epoll_event {};
    event.events = EPOLLIN;
    event.data.fd = fd;
    epoll_ctl(_epollFd, EPOLL_CTL_DEL, fd, &event);
    auto const _ = std::scoped_lock { _fdsMutex };
    auto gc = std::ranges::remove(_fds, fd);
    _fds.erase(gc.begin(), gc.end());
}

inline size_t EpollReadSelector::size() const noexcept
{
    auto const _ = std::scoped_lock { _fdsMutex };
    return _fds.size();
}

inline bool EpollReadSelector::isWanted(int fd) const noexcept
{
    auto const _ = std::scoped_lock { _fdsMutex };
    return std::ranges::find(_fds, fd) != _fds.end();
}

inline void EpollReadSelector::wakeup() const noexcept
{
    auto const value = eventfd_t { 1 };
    auto written = write(_eventFd, &value, sizeof(value));
    if (written == -1)
        errorLog()("Writing to eventFd failed. {}", std::generic_category().message(errno));
}

inline std::optional<int> EpollReadSelector::tryPopPending() noexcept
{
    if (_pending.empty())
        return std::nullopt;

    auto const fd = _pending.front();
    _pending.pop_front();
    return fd;
}

inline std::optional<int> EpollReadSelector::waitOne(
    std::optional<std::chrono::milliseconds> timeout) noexcept
{
    if (auto const fd = tryPopPending(); fd.has_value())
        return fd;

    auto events = std::array<epoll_event, 64> { {} };
    for (;;)
    {
        auto const result = epoll_wait(_epollFd,
                                       events.data(),
                                       events.size(),
                                       timeout.has_value() ? static_cast<int>(timeout.value().count()) : -1);
        if (result == 0)
        {
            errno = EAGAIN;
            return std::nullopt;
        }

        if (result < 0)
        {
            if (errno == EINTR)
                continue;
            return std::nullopt;
        }

        bool piped = false;
        for (auto const i: std::views::iota(0zu, static_cast<size_t>(result)))
        {
            if (events[i].data.fd == _eventFd)
            {
                eventfd_t dummy {};
                piped = ::read(_eventFd, &dummy, sizeof(dummy)) > 0;
            }
            else
                _pending.push_back(events[i].data.fd);
        }

        if (auto fd = tryPopPending(); fd.has_value())
            return fd;

        errno = piped ? EINTR : EAGAIN;
        return std::nullopt;
    }
}

#endif // }}}

/// Implements waiting for a set of file descriptors to become readable.
#ifdef __linux__
using ReadSelector = EpollReadSelector;
#else
using ReadSelector = PosixReadSelector;
#endif

} // namespace crispy
