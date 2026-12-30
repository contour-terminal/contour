// SPDX-License-Identifier: Apache-2.0
#include <vtpty/FileLocker.hpp>

#ifdef _WIN32

    #include <vtpty/UniqueHandle.hpp>

    #include <memory>
    #include <utility>

    #include <windows.h>

namespace vtpty
{

namespace
{
    /// A lock file held open; the handle's LockFileEx() range is the lock, and closing releases it.
    class HandleLock final: public FileLock
    {
      public:
        explicit HandleLock(UniqueHandle handle) noexcept: _handle { std::move(handle) } {}

      private:
        UniqueHandle _handle;
    };
} // namespace

std::expected<std::unique_ptr<FileLock>, LockError> NativeFileLocker::tryLockExclusive(
    std::filesystem::path const& lockFile) const
{
    // Not inheritable (no SECURITY_ATTRIBUTES), so no child carries it; a reparse point is opened as itself
    // and then refused, never followed.
    auto handle = UniqueHandle { ::CreateFileW(lockFile.c_str(),
                                               GENERIC_READ | GENERIC_WRITE,
                                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                                               nullptr,
                                               OPEN_ALWAYS,
                                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                                               nullptr) };
    if (!handle.valid())
        return std::unexpected(LockError::Io);
    auto attributes = FILE_ATTRIBUTE_TAG_INFO {};
    if (::GetFileInformationByHandleEx(handle.get(), FileAttributeTagInfo, &attributes, sizeof(attributes))
            == FALSE
        || (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return std::unexpected(LockError::Io);
    auto overlapped = OVERLAPPED {};
    if (::LockFileEx(handle.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &overlapped)
        == FALSE)
        return std::unexpected(::GetLastError() == ERROR_LOCK_VIOLATION ? LockError::Held : LockError::Io);
    return std::make_unique<HandleLock>(std::move(handle));
}

} // namespace vtpty

#endif
