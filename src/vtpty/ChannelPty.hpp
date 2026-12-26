// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// `ChannelPty` — a process-less Pty fed and drained by application code.
///
/// Where MockPty reports EOF the moment its buffer drains (right for
/// synchronous parse-what-you-seeded tests), ChannelPty mirrors UnixPty's
/// blocking contract so a live session survives between feeds: an empty
/// buffer BLOCKS the reader (honoring the read timeout) until data arrives,
/// a wakeupReader(), or close(); EOF (an empty read) is reported only once
/// closed. This is the seam a remotely-populated terminal session runs on:
/// network code feed()s received bytes to the parser pump, and optional
/// sinks observe what the terminal writes (input) and requests (resize).

#include <vtpty/Pty.hpp>

#include <crispy/BufferObject.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace vtpty
{

/// A thread-safe, blocking-read Pty without a child process.
///
/// Deliberately NOT final, for two independent reasons: a consumer subclasses it to observe
/// destruction (unbinding a registry entry), and a test varies start() alone (contour's
/// ConfigurableStartPty) to drive the shell-start failure paths against a device that stays UP --
/// which is the whole reason to build on this rather than MockPty, whose empty-buffer read is
/// read as EOF.
class ChannelPty: public Pty
{
  public:
    /// Receives every chunk the terminal writes to its "stdin" (keyboard and
    /// mouse encodings, replies), with what the terminal says it carries (@see Pty::writeInput). Invoked on
    /// the writing thread, outside the pty's lock. When unset, writes accumulate in a buffer instead.
    using WriteSink = std::function<void(std::string_view, InputKind)>;

    /// Receives every resize request the terminal issues. Invoked on the
    /// resizing thread, outside the pty's lock.
    using ResizeSink = std::function<void(PageSize, std::optional<ImageSize>)>;

    /// @param windowSize The initial page size reported by pageSize().
    explicit ChannelPty(PageSize windowSize): _pageSize { windowSize } {}

    /// Installs @p sink as the input receiver; buffered writes are unaffected.
    void setWriteSink(WriteSink sink);

    /// Installs @p sink as the resize-request receiver.
    void setResizeSink(ResizeSink sink);

    /// Feeds output to the (possibly blocked) reader, as a peer's bytes. Dropped once closed: nothing reads
    /// them any more, and a peer that feeds on must not grow the buffer without bound.
    void feed(std::string_view data);

    /// Feeds a refill of what the peer's program wrote before (a tmux pane's capture-pane), which the reader
    /// learns of through lastReadOrigin(): a read that lies within it is a Replay. Dropped once closed, as
    /// feed().
    void feedReplay(std::string_view data);

    /// @return Everything the terminal wrote while no write sink was set.
    [[nodiscard]] std::string stdinSnapshot() const;

    /// @return Whether fed output is still waiting to be consumed.
    [[nodiscard]] bool isStdoutPending() const;

    /// @return How many bytes the output buffer holds right now, the already-read prefix included —
    ///         the device's resident output cost. Exposed so the bound feed() puts on it
    ///         (@ref CompactionThreshold) is a tested property rather than an assumed one.
    [[nodiscard]] std::size_t bufferedOutputBytes() const;

    /// How many resizes arrived after close(). A real PTY has no device left to resize by then --
    /// ConPty crashed outright on one (it handed the invalidated HPCON to ResizePseudoConsole) --
    /// so this must stay zero.
    [[nodiscard]] int resizesAfterClose() const noexcept;

    /// Stores what the peer's terminal does with typed text, as the peer last reported it (a daemon's
    /// SessionInputEcho), and runs the observer when that differs from what it held. Any thread: the reactor
    /// stores, the GUI thread reads.
    /// @param echo The peer's echo state.
    void setInputEcho(InputEcho echo);

    /// @return The echo the peer last reported; Unknown before it reported any, or for a peer that does
    ///         not report it (a tmux pane, an older daemon).
    [[nodiscard]] InputEcho inputEcho() const noexcept override
    {
        return _inputEcho.load(std::memory_order_relaxed);
    }

    /// Stores what the peer said is in front of its terminal (a daemon's SessionForeground). Any thread: the
    /// reactor stores, the GUI thread reads.
    /// @param activity The peer's answer.
    void setForegroundActivity(ForegroundActivity activity);

    /// @return What the peer last said; Unknown before it said anything, or for a peer that does not (a tmux
    ///         pane, an older daemon).
    [[nodiscard]] ForegroundActivity foregroundActivity() const override;

    // vtpty::Pty overrides
    void setInputEchoObserver(InputEchoObserver const& observer) override;
    [[nodiscard]] PtySlave& slave() noexcept override { return _slave; }
    [[nodiscard]] std::optional<ReadResult> read(crispy::BufferObject<char>& storage,
                                                 std::optional<std::chrono::milliseconds> timeout,
                                                 size_t size) override;
    void wakeupReader() override;
    [[nodiscard]] int write(std::string_view data) override;
    [[nodiscard]] int writeInput(std::string_view data, InputKind kind) override;
    [[nodiscard]] PageSize pageSize() const noexcept override;
    void resizeScreen(PageSize cells, std::optional<ImageSize> pixels = std::nullopt) override;
    /// Nothing to start: there is no child process. Reported as a plain success so the device
    /// satisfies the same contract a spawning pty does.
    [[nodiscard]] StartResult start() override { return StartOutcome {}; }
    void close() override;
    void waitForClosed() override;
    [[nodiscard]] bool isClosed() const noexcept override;
    /// Replay when every byte of the last read lies within a replay fed (feedReplay), else Live.
    [[nodiscard]] ReadOrigin lastReadOrigin() const override;

  private:
    /// Appends @p data to the output the reader takes, under the lock, as feed() and feedReplay() do.
    /// @param data   The bytes.
    /// @param origin Whether they are a replay, whose end is then remembered.
    void append(std::string_view data, ReadOrigin origin);

    /// How much consumed output prefix may accumulate before feed() reclaims it.
    ///
    /// A threshold rather than "compact every feed" so a burst of small chunks does not pay an
    /// O(n) shift each time, and rather than "compact only when fully drained" so a pane whose
    /// reader is never momentarily idle cannot grow the buffer without bound. Same value, and the
    /// same reasoning, as vthost::imsg::ImsgDecoder::feed and core::net::AsyncBufferedReader.
    static constexpr std::size_t CompactionThreshold = std::size_t { 64 } * 1024;

    mutable std::mutex _mutex;
    std::condition_variable _wakeup;
    PageSize _pageSize;
    /// @see setInputEcho
    std::atomic<InputEcho> _inputEcho { InputEcho::Unknown };
    /// Guards _inputEchoObserver, and is held while it runs, so that removing it waits out a running call.
    /// Not _mutex, which the reader's wait holds. @see setInputEchoObserver
    std::mutex _observerMutex;
    InputEchoObserver _inputEchoObserver;
    mutable std::mutex _foregroundMutex;    ///< Guards _foregroundActivity alone.
    ForegroundActivity _foregroundActivity; ///< @see setForegroundActivity
    std::optional<ImageSize> _pixelSize;
    WriteSink _writeSink;
    ResizeSink _resizeSink;
    std::string _inputBuffer;
    std::string _outputBuffer;
    std::size_t _outputReadOffset = 0;
    std::uint64_t _outputFed = 0;                  ///< Every output byte ever fed, replayed or not.
    std::uint64_t _outputRead = 0;                 ///< Every output byte ever read.
    std::uint64_t _replayEnd = 0;                  ///< Where the last replay fed ends, in fed bytes.
    ReadOrigin _lastReadOrigin = ReadOrigin::Live; ///< @see lastReadOrigin
    int _resizesAfterClose = 0; ///< Resizes that arrived once _closed; see resizesAfterClose().
    bool _closed = false;
    bool _woken = false; ///< One-shot wakeupReader() flag (teardown wake), cleared on read.
    PtySlaveDummy _slave;
};

} // namespace vtpty
