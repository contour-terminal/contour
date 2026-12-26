// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <vtpty/Pty.hpp>

#include <crispy/BufferObject.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>

namespace vtpty
{

/// How MockPty::write() responds, so a test can drive the failure paths a real PTY only reaches when
/// the far end breaks.
enum class PtyWriteBehavior : uint8_t
{
    Accept = 0,  ///< Stores the bytes and reports all of them written.
    FailAgain,   ///< Reports -1/EAGAIN: transient backpressure, the caller should retry.
    FailFatally, ///< Reports -1/EIO: the device is gone, the bytes can never be delivered.
};

/// Mock-PTY, to be used in unit tests.
class MockPty: public Pty
{
  public:
    explicit MockPty(PageSize windowSize);
    ~MockPty() override = default;

    PtySlave& slave() noexcept override;
    [[nodiscard]] std::optional<ReadResult> read(crispy::BufferObject<char>& storage,
                                                 std::optional<std::chrono::milliseconds> timeout,
                                                 size_t size) override;
    void wakeupReader() override;
    int write(std::string_view data) override;
    [[nodiscard]] PageSize pageSize() const noexcept override;
    void resizeScreen(PageSize cells, std::optional<ImageSize> pixels = std::nullopt) override;

    [[nodiscard]] StartResult start() override;
    void close() override;
    void waitForClosed() override;
    [[nodiscard]] bool isClosed() const noexcept override;

    /// Selects how the next write() responds. Runtime state rather than construction-time
    /// configuration: a test flips it mid-run to make a write start failing, which is precisely the
    /// transition under test.
    void setWriteBehavior(PtyWriteBehavior behavior) noexcept { _writeBehavior = behavior; }

    /// Names the program in front, as a shell starting one changes it. Runtime state, as for a real pty.
    /// @param name The name foregroundProcessName() reports; none for no process.
    void setForegroundProcessName(std::optional<std::string> name)
    {
        _foregroundProcessName = std::move(name);
    }

    [[nodiscard]] std::optional<std::string> foregroundProcessName() const override
    {
        return _foregroundProcessName;
    }

    /// @return The program setForegroundProcessName() named, read as the one the device was started with: a
    ///         shell is idle, any other runs; Unknown while none is named.
    [[nodiscard]] ForegroundActivity foregroundActivity() const override
    {
        if (!_foregroundProcessName)
            return {};
        return foregroundActivityOf(ForegroundLeader::Spawned, _foregroundProcessName, {});
    }

    /// Sets what the terminal does with typed text, as the program in a real one changes it. Runtime state
    /// rather than construction-time configuration: a test flips it mid-run, as sudo turning echo off does.
    /// @param echo The state inputEcho() reports.
    void setInputEcho(InputEcho echo) noexcept { _inputEcho = echo; }

    [[nodiscard]] InputEcho inputEcho() const noexcept override { return _inputEcho; }

    /// Runs @p observer at the start of every write(), before the bytes are stored, so a test can read what
    /// the writer had done by the time its bytes left. Runtime state, as for the other test hooks.
    /// @param observer What to run; empty for nothing.
    void setWriteObserver(std::function<void()> observer) { _writeObserver = std::move(observer); }

    [[nodiscard]] std::string& stdinBuffer() noexcept { return _inputBuffer; }
    [[nodiscard]] std::string const& stdinBuffer() const noexcept { return _inputBuffer; }

    [[nodiscard]] bool isStdoutDataAvailable() const noexcept
    {
        return _outputReadOffset < _outputBuffer.size();
    }

    void appendStdOutBuffer(std::string_view that)
    {
        if (_outputReadOffset == _outputBuffer.size())
        {
            _outputReadOffset = 0;
            _outputBuffer = that;
        }
        else
        {
            _outputBuffer += that;
        }
    }

    /// @return The pixel size the last resizeScreen() was given, if any.
    [[nodiscard]] std::optional<ImageSize> pixelSize() const noexcept { return _pixelSize; }

  private:
    PageSize _pageSize;
    std::optional<ImageSize> _pixelSize;
    std::string _inputBuffer;
    std::string _outputBuffer;
    std::size_t _outputReadOffset = 0;
    /// Atomic because the terminal loop closes the device as a read ends it, while the owner's thread
    /// asks isClosed() on teardown (TerminalSession's destructor) -- the settings preview's real case.
    std::atomic<bool> _isClosed = false;
    PtyWriteBehavior _writeBehavior = PtyWriteBehavior::Accept;
    PtySlaveDummy _slave;
    std::optional<std::string> _foregroundProcessName; ///< @see setForegroundProcessName
    InputEcho _inputEcho = InputEcho::Unknown;         ///< @see setInputEcho
    std::function<void()> _writeObserver;              ///< @see setWriteObserver
};

} // namespace vtpty
