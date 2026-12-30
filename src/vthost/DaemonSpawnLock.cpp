// SPDX-License-Identifier: Apache-2.0
#include <vtpty/FileLocker.hpp>

#include <core/Utf8Path.hpp>
#include <core/platform/NativeFileSystem.hpp>

#include <memory>
#include <string>
#include <utility>

#include <vthost/Daemon.hpp>
#include <vthost/DaemonSpawn.hpp>
#include <vthost/Logging.hpp>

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

    /// @param lockFile The spawn lock's file.
    /// @param files Creates its directory.
    /// @return Nothing once the directory @p lockFile lies in exists, owner-only where the daemon's listener
    ///         wants it so; else Io, its cause logged.
    std::expected<void, SpawnLockError> prepareLockDirectory(std::filesystem::path const& lockFile,
                                                             core::platform::FileSystem const& files)
    {
        auto const refuse = [&](std::string const& cause) {
            errorLog()("daemon spawn lock: cannot prepare the directory of {}: {}",
                       core::pathToUtf8(lockFile),
                       cause);
            return SpawnLockError::Io;
        };
        // Its directory is the socket's, made owner-only as the daemon's listener wants it (POSIX; Windows
        // has no such rule, and is made one by the file system below).
        return prepareSocketDirectory(lockFile)
            .and_then([&]() -> std::expected<void, std::string> {
                if (lockFile.parent_path().empty())
                    return {}; // the current directory, which is the caller's
                return files.createDirectories(lockFile.parent_path());
            })
            .transform_error(refuse);
    }
} // namespace

std::expected<std::unique_ptr<DaemonSpawnLock>, SpawnLockError> tryLockDaemonSpawn(
    std::filesystem::path const& lockFile,
    core::platform::FileSystem const& files,
    vtpty::IFileLocker const& locker)
{
    // vtpty's lock is opened without following a link and inherited by no child: the daemon spawned under
    // this lock must not carry it, or it would hold every later client's start for its whole life.
    return prepareLockDirectory(lockFile, files).and_then([&] {
        return locker.tryLockExclusive(lockFile)
            .transform([](auto lock) -> std::unique_ptr<DaemonSpawnLock> {
                return std::make_unique<FileSpawnLock>(std::move(lock));
            })
            .transform_error([](vtpty::LockError reason) {
                return reason == vtpty::LockError::Held ? SpawnLockError::Held : SpawnLockError::Io;
            });
    });
}

std::expected<std::unique_ptr<DaemonSpawnLock>, SpawnLockError> tryLockDaemonSpawn(
    std::filesystem::path const& lockFile)
{
    return tryLockDaemonSpawn(
        lockFile, core::platform::NativeFileSystem::instance(), vtpty::NativeFileLocker {});
}

} // namespace vthost
