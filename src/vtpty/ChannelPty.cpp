// SPDX-License-Identifier: Apache-2.0
#include <vtpty/ChannelPty.hpp>

#include <algorithm>
#include <cerrno>
#include <utility>

namespace vtpty
{

void ChannelPty::setWriteSink(WriteSink sink)
{
    auto const lock = std::lock_guard { _mutex };
    _writeSink = std::move(sink);
}

void ChannelPty::setResizeSink(ResizeSink sink)
{
    auto const lock = std::lock_guard { _mutex };
    _resizeSink = std::move(sink);
}

void ChannelPty::setInputEcho(InputEcho echo)
{
    if (_inputEcho.exchange(echo, std::memory_order_relaxed) == echo)
        return;
    auto const lock = std::lock_guard { _observerMutex };
    if (_inputEchoObserver)
        _inputEchoObserver();
}

void ChannelPty::setInputEchoObserver(InputEchoObserver const& observer)
{
    auto const lock = std::lock_guard { _observerMutex };
    _inputEchoObserver = observer;
}

void ChannelPty::setForegroundActivity(ForegroundActivity activity)
{
    auto const lock = std::lock_guard { _foregroundMutex };
    _foregroundActivity = std::move(activity);
}

ForegroundActivity ChannelPty::foregroundActivity() const
{
    auto const lock = std::lock_guard { _foregroundMutex };
    return _foregroundActivity;
}

void ChannelPty::feed(std::string_view data)
{
    append(data, ReadOrigin::Live);
}

void ChannelPty::feedReplay(std::string_view data)
{
    append(data, ReadOrigin::Replay);
}

void ChannelPty::append(std::string_view data, ReadOrigin origin)
{
    {
        auto const lock = std::lock_guard { _mutex };
        // What is left before the close still drains; what comes after it has no reader.
        if (_closed)
            return;
        // Reclaim the already-read prefix before appending. Reclaiming ONLY on a full drain
        // bounded nothing: a pane streaming continuously is fed from one thread while the parser
        // pump reads on another, so at feed time the buffer is essentially never exactly drained
        // -- and every byte the pane had ever produced stayed resident. The threshold is what
        // AsyncBufferedReader and ImsgDecoder use for the same reason: it bounds worst-case
        // memory without paying an O(n) shift on every feed of the common small-chunk case.
        if (_outputReadOffset == _outputBuffer.size())
        {
            _outputReadOffset = 0;
            _outputBuffer.clear();
        }
        else if (_outputReadOffset >= CompactionThreshold)
        {
            _outputBuffer.erase(0, _outputReadOffset);
            _outputReadOffset = 0;
        }
        _outputBuffer.append(data);
        _outputFed += data.size();
        // Where a replay ends, not where it starts: one is fed ahead of the live output it refills for, so a
        // read reaching past this end took live output too. A second replay moves the end past live bytes not
        // yet read, which then read as replayed: that can cost a tab its output dot, never give it a false
        // one.
        if (origin == ReadOrigin::Replay)
            _replayEnd = _outputFed;
    }
    _wakeup.notify_all();
}

std::string ChannelPty::stdinSnapshot() const
{
    auto const lock = std::lock_guard { _mutex };
    return _inputBuffer;
}

bool ChannelPty::isStdoutPending() const
{
    auto const lock = std::lock_guard { _mutex };
    return _outputReadOffset < _outputBuffer.size();
}

std::size_t ChannelPty::bufferedOutputBytes() const
{
    auto const lock = std::lock_guard { _mutex };
    return _outputBuffer.size();
}

std::optional<Pty::ReadResult> ChannelPty::read(crispy::BufferObject<char>& storage,
                                                std::optional<std::chrono::milliseconds> timeout,
                                                size_t size)
{
    auto lock = std::unique_lock { _mutex };
    auto const wake = [this]() {
        return _closed || _woken || _outputReadOffset < _outputBuffer.size();
    };
    if (timeout.has_value())
        _wakeup.wait_for(lock, *timeout, wake);
    else
        _wakeup.wait(lock, wake);

    if (_outputReadOffset == _outputBuffer.size())
    {
        if (_closed)
            // Drained and closed: report EOF (empty read), as a real PTY does.
            return ReadResult { .data = std::string_view {}, .fromStdoutFastPipe = false };
        // A bare wakeupReader() (teardown wake, no data) or a genuine timeout:
        // return EAGAIN so the caller re-checks its terminating flag, exactly
        // as UnixPty's break-pipe wake does.
        _woken = false;
        errno = EAGAIN;
        return std::nullopt;
    }

    auto const n = std::min({ size, _outputBuffer.size() - _outputReadOffset, storage.bytesAvailable() });
    auto const chunk = std::string_view { _outputBuffer.data() + _outputReadOffset, n };
    _outputReadOffset += n;
    _outputRead += n;
    _lastReadOrigin = _outputRead <= _replayEnd ? ReadOrigin::Replay : ReadOrigin::Live;
    auto const pooled = storage.writeAtEnd(chunk);
    return ReadResult { .data = std::string_view(pooled.data(), pooled.size()), .fromStdoutFastPipe = false };
}

ReadOrigin ChannelPty::lastReadOrigin() const
{
    auto const lock = std::lock_guard { _mutex };
    return _lastReadOrigin;
}

void ChannelPty::wakeupReader()
{
    {
        auto const lock = std::lock_guard { _mutex };
        _woken = true;
    }
    _wakeup.notify_all();
}

int ChannelPty::write(std::string_view data)
{
    return writeInput(data, InputKind::Other);
}

int ChannelPty::writeInput(std::string_view data, InputKind kind)
{
    auto sink = WriteSink {};
    {
        auto const lock = std::lock_guard { _mutex };
        if (_writeSink)
            sink = _writeSink;
        else
            _inputBuffer.append(data);
    }
    // Invoked outside the lock: the sink typically marshals onto an event
    // loop, and holding the pty lock across foreign code invites deadlocks.
    if (sink)
        sink(data, kind);
    return static_cast<int>(data.size());
}

PageSize ChannelPty::pageSize() const noexcept
{
    auto const lock = std::lock_guard { _mutex };
    return _pageSize;
}

void ChannelPty::resizeScreen(PageSize cells, std::optional<ImageSize> pixels)
{
    auto sink = ResizeSink {};
    {
        auto const lock = std::lock_guard { _mutex };
        if (_closed)
            ++_resizesAfterClose;
        _pageSize = cells;
        _pixelSize = pixels;
        sink = _resizeSink;
    }
    if (sink)
        sink(cells, pixels);
}

int ChannelPty::resizesAfterClose() const noexcept
{
    auto const lock = std::lock_guard { _mutex };
    return _resizesAfterClose;
}

void ChannelPty::close()
{
    {
        auto const lock = std::lock_guard { _mutex };
        _closed = true;
    }
    _wakeup.notify_all();
}

void ChannelPty::waitForClosed()
{
    auto lock = std::unique_lock { _mutex };
    _wakeup.wait(lock, [this]() { return _closed; });
}

bool ChannelPty::isClosed() const noexcept
{
    auto const lock = std::lock_guard { _mutex };
    return _closed;
}

} // namespace vtpty
