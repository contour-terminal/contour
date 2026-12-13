// SPDX-License-Identifier: Apache-2.0
#include <vtpty/FileLocker.hpp>

#ifndef _WIN32

    #include <vtpty/OwnedFd.hpp>
    #include <vtpty/UnixUtils.hpp>

    #include <sys/file.h>

    #include <cerrno>
    #include <memory>
    #include <utility>

    #include <fcntl.h>

namespace vtpty
{

namespace
{
    /// A lock file held open; the descriptor's flock() is the lock.
    class DescriptorLock final: public FileLock
    {
      public:
        explicit DescriptorLock(OwnedFd fd) noexcept: _fd { std::move(fd) } {}

      private:
        OwnedFd _fd;
    };
} // namespace

std::expected<std::unique_ptr<FileLock>, LockError> NativeFileLocker::tryLockExclusive(
    std::filesystem::path const& lockFile) const
{
    // O_NOFOLLOW: a symbolic link planted as the lock file fails (ELOOP) rather than being followed.
    // O_CLOEXEC: nothing spawned under the lock may carry it.
    auto fd = OwnedFd { ::open(lockFile.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600) };
    if (!fd.isOpen())
        return std::unexpected(LockError::Io);
    // flock() locks the open file description, so a second open() in this very process is refused as well.
    if (util::lockRetryingInterrupts(fd.get(), LOCK_EX | LOCK_NB) == -1)
        return std::unexpected(errno == EWOULDBLOCK ? LockError::Held : LockError::Io);
    return std::make_unique<DescriptorLock>(std::move(fd));
}

} // namespace vtpty

#endif
