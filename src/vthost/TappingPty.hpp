// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// `TappingPty` — a Pty decorator copying every read byte to a tap callback.
///
/// This is the daemon's BYTE tap: tmux control mode forwards the raw PTY output
/// stream (%output is byte-exact, the client emulates), so the bytes must be
/// captured BEFORE the terminal's parser consumes them. Decorating the Pty is
/// the injection seam that needs no vtbackend change: Terminal reads through
/// this wrapper on its pump thread, and the tap fires right there (the consumer
/// marshals onto its loop via EventLoop::post).

#include <vtpty/Pty.hpp>

#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace vthost
{

/// Forwards every Pty operation to the wrapped instance, copying read data to
/// the tap. The stdout-fast-pipe stream is NOT tapped: it is Contour's internal
/// side channel, not part of the application's output stream.
class TappingPty final: public vtpty::Pty
{
  public:
    /// Invoked on the READING thread with each consumed chunk.
    using Tap = std::function<void(std::string_view)>;

    /// @param inner The real PTY (owned).
    /// @param tap Receives every read chunk.
    TappingPty(std::unique_ptr<vtpty::Pty> inner, Tap tap): _inner(std::move(inner)), _tap(std::move(tap)) {}

    [[nodiscard]] vtpty::StartResult start() override { return _inner->start(); }
    [[nodiscard]] vtpty::PtySlave& slave() noexcept override { return _inner->slave(); }
    void close() override { _inner->close(); }
    void waitForClosed() override { _inner->waitForClosed(); }
    [[nodiscard]] bool isClosed() const noexcept override { return _inner->isClosed(); }

    [[nodiscard]] std::optional<ReadResult> read(crispy::BufferObject<char>& storage,
                                                 std::optional<std::chrono::milliseconds> timeout,
                                                 size_t size) override
    {
        auto result = _inner->read(storage, timeout, size);
        if (result && !result->fromStdoutFastPipe && !result->data.empty() && _tap)
            _tap(result->data);
        return result;
    }

    void wakeupReader() override { _inner->wakeupReader(); }
    [[nodiscard]] int write(std::string_view buf) override { return _inner->write(buf); }
    void interruptWrites() override { _inner->interruptWrites(); }
    void allowWrites() override { _inner->allowWrites(); }
    [[nodiscard]] std::expected<vtpty::InheritedPty, vtpty::AdoptError> handover() const override
    {
        return _inner->handover();
    }
    [[nodiscard]] std::expected<vtpty::InheritedPty, vtpty::AdoptError> releaseHandover() override
    {
        return _inner->releaseHandover();
    }
    [[nodiscard]] std::optional<SpawnDescriptors> spawnDescriptors() const noexcept override
    {
        return _inner->spawnDescriptors();
    }
    void closeSpawnDescriptors() override { _inner->closeSpawnDescriptors(); }
    [[nodiscard]] vtpty::PageSize pageSize() const noexcept override { return _inner->pageSize(); }

    void resizeScreen(vtpty::PageSize cells, std::optional<vtpty::ImageSize> pixels = std::nullopt) override
    {
        _inner->resizeScreen(cells, pixels);
    }

    /// @return What the wrapped PTY's terminal does with typed text: the hosted program's echo, which
    ///         NativeSession reports to its viewers (Capability::InputEcho).
    [[nodiscard]] vtpty::InputEcho inputEcho() const noexcept override { return _inner->inputEcho(); }

    /// @return The wrapped PTY's foreground process, which the terminal asks before it reads a kitty file
    ///         medium (vtbackend::kitty_graphics::isRemoteShellClient()).
    [[nodiscard]] std::optional<std::string> foregroundProcessName() const override
    {
        return _inner->foregroundProcessName();
    }

    /// @return What is in front of the wrapped PTY's terminal, which NativeSession reports to its viewers
    ///         (Capability::ForegroundActivity).
    [[nodiscard]] vtpty::ForegroundActivity foregroundActivity() const override
    {
        return _inner->foregroundActivity();
    }

    /// @return The wrapped PTY (for diagnostics/tests reaching the concrete type).
    [[nodiscard]] vtpty::Pty& inner() noexcept { return *_inner; }
    [[nodiscard]] vtpty::Pty const& inner() const noexcept { return *_inner; }

  private:
    std::unique_ptr<vtpty::Pty> _inner;
    Tap _tap;
};

} // namespace vthost
