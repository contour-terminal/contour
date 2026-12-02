// SPDX-License-Identifier: Apache-2.0
#include <vtpty/FileLocker.hpp>

#include <memory>
#include <system_error>
#include <utility>

#include <vthost/Daemon.hpp>
#include <vthost/DaemonSpawn.hpp>

namespace vthost
{

namespace
{
    /// A spawn lock that is a file lock of vtpty's.
    class FileSpawnLock final: public DaemonSpawnLock
    {
      public:
        explicit FileSpawnLock(std::unique_ptr<vtpty::FileLock> lock) noexcept: _lock { std::move(lock) } {}

      private:
        std::unique_ptr<vtpty::FileLock> _lock;
    };
} // namespace

std::expected<std::unique_ptr<DaemonSpawnLock>, SpawnLockError> tryLockDaemonSpawn(
    std::filesystem::path const& lockFile)
{
    // Its directory is the socket's, made owner-only as the daemon's listener wants it (POSIX; Windows has
    // no such rule, and is made one by the next line).
    if (!prepareSocketDirectory(lockFile))
        return std::unexpected(SpawnLockError::Io);
    auto error = std::error_code {};
    std::filesystem::create_directories(lockFile.parent_path(), error);
    // vtpty's lock is opened without following a link and inherited by no child: the daemon spawned under
    // this lock must not carry it, or it would hold every later client's start for its whole life.
    return vtpty::NativeFileLocker {}
        .tryLockExclusive(lockFile)
        .transform([](auto lock) -> std::unique_ptr<DaemonSpawnLock> {
            return std::make_unique<FileSpawnLock>(std::move(lock));
        })
        .transform_error([](vtpty::LockError reason) {
            return reason == vtpty::LockError::Held ? SpawnLockError::Held : SpawnLockError::Io;
        });
}

} // namespace vthost
