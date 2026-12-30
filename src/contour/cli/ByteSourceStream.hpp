// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// An input stream over anything that reads bytes into a buffer -- a file descriptor, a Windows handle, a
/// test double -- so that each platform's session-log opener supplies the read call alone, and the buffering,
/// the end and the read error are told apart in one place.

#include <array>
#include <concepts>
#include <cstddef>
#include <expected>
#include <istream>
#include <span>
#include <streambuf>
#include <system_error>
#include <utility>

namespace contour::cli
{

/// What a ByteSourceStream reads from: `read()` fills a prefix of the span it is given.
template <typename Source>
concept ByteSource = requires(Source& source, std::span<char> into) {
    { source.read(into) } -> std::same_as<std::expected<std::size_t, std::error_code>>;
};

/// Reads a ByteSource through a buffer; a read error marks the stream it serves bad, so that a reader tells
/// it apart from the end.
template <ByteSource Source>
class ByteSourceBuffer final: public std::streambuf
{
  public:
    /// @param source What is read; the buffer owns it.
    /// @param owner The stream this buffer serves; it must outlive the buffer.
    ByteSourceBuffer(Source source, std::istream& owner) noexcept:
        _source { std::move(source) }, _owner { &owner }
    {
    }

  protected:
    int_type underflow() override
    {
        if (gptr() < egptr())
            return traits_type::to_int_type(*gptr());
        auto const count = _source.read(std::span { _buffer });
        if (!count)
        {
            // A read error, not an end: the reader must tell them apart.
            _owner->setstate(std::ios_base::badbit);
            return traits_type::eof();
        }
        if (*count == 0)
            return traits_type::eof();
        setg(_buffer.data(), _buffer.data(), _buffer.data() + *count);
        return traits_type::to_int_type(*gptr());
    }

  private:
    Source _source;
    std::istream* _owner;
    std::array<char, std::size_t { 64 } * 1024> _buffer {};
};

/// An input stream that owns its ByteSourceBuffer.
template <ByteSource Source>
class ByteSourceStream final: public std::istream
{
  public:
    /// @param source What is read; the stream owns it.
    explicit ByteSourceStream(Source source): std::istream { nullptr }, _buffer { std::move(source), *this }
    {
        rdbuf(&_buffer);
    }

  private:
    ByteSourceBuffer<Source> _buffer;
};

} // namespace contour::cli
