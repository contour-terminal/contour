// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/AgentTranscript.hpp>
#include <contour/cli/ByteSourceStream.hpp>

#include <vtpty/OwnedFd.hpp>

#include <sys/stat.h>

#include <cerrno>
#include <cstddef>
#include <expected>
#include <span>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

namespace contour::cli
{

namespace
{
    /// A regular file's descriptor, read as a ByteSource; a read interrupted by a signal is retried.
    struct FileDescriptorSource
    {
        vtpty::OwnedFd fd;

        [[nodiscard]] std::expected<std::size_t, std::error_code> read(std::span<char> into) const
        {
            auto count = ssize_t { -1 };
            do
                count = ::read(fd.get(), into.data(), into.size());
            while (count < 0 && errno == EINTR);
            if (count < 0)
                return std::unexpected(std::error_code { errno, std::system_category() });
            return static_cast<std::size_t>(count);
        }
    };

    class NativeSessionLogOpener final: public ISessionLogOpener
    {
      public:
        [[nodiscard]] std::expected<std::unique_ptr<std::istream>, TranscriptError> open(
            std::filesystem::path const& log) override
        {
            // O_NOFOLLOW: a link planted as the log fails (ELOOP) instead of being followed. O_NONBLOCK: a
            // FIFO planted there opens at once instead of waiting for a writer, and fstat then refuses it.
            auto fd = vtpty::OwnedFd { ::open(log.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) };
            if (!fd.isOpen())
                return std::unexpected(errno == ELOOP ? TranscriptError::NotRegular
                                                      : TranscriptError::Unreadable);
            struct stat status {};
            if (::fstat(fd.get(), &status) != 0)
                return std::unexpected(TranscriptError::Unreadable);
            if (!S_ISREG(status.st_mode))
                return std::unexpected(TranscriptError::NotRegular);
            return std::make_unique<ByteSourceStream<FileDescriptorSource>>(
                FileDescriptorSource { .fd = std::move(fd) });
        }

        [[nodiscard]] bool isLinkedDirectory(std::filesystem::path const& directory) override
        {
            struct stat status {};
            return ::lstat(directory.c_str(), &status) != 0 || S_ISLNK(status.st_mode);
        }
    };
} // namespace

std::unique_ptr<ISessionLogOpener> makeNativeSessionLogOpener()
{
    return std::make_unique<NativeSessionLogOpener>();
}

} // namespace contour::cli
