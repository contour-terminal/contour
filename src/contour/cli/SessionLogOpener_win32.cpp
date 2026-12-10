// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/AgentTranscript.hpp>
#include <contour/cli/ByteSourceStream.hpp>
#include <contour/cli/RegularFile_win32.hpp>

#include <vtpty/UniqueHandle.hpp>

#include <cstddef>
#include <expected>
#include <span>
#include <system_error>
#include <utility>

#include <windows.h>

namespace contour::cli
{

namespace
{
    /// A disk file's handle, read as a ByteSource.
    struct FileHandleSource
    {
        vtpty::UniqueHandle handle;

        [[nodiscard]] std::expected<std::size_t, std::error_code> read(std::span<char> into) const
        {
            auto count = DWORD { 0 };
            if (!::ReadFile(handle.get(), into.data(), static_cast<DWORD>(into.size()), &count, nullptr))
                return std::unexpected(
                    std::error_code { static_cast<int>(::GetLastError()), std::system_category() });
            return static_cast<std::size_t>(count);
        }
    };

    class NativeSessionLogOpener final: public ISessionLogOpener
    {
      public:
        [[nodiscard]] std::expected<std::unique_ptr<std::istream>, TranscriptError> open(
            std::filesystem::path const& log) override
        {
            // FILE_FLAG_OPEN_REPARSE_POINT opens a symbolic link or junction as itself, which the attribute
            // check below then refuses; a pipe or a device is not a disk file. FILE_FLAG_BACKUP_SEMANTICS
            // lets a directory be opened at all, so the check refuses it as the regular file it is not,
            // instead of the open failing as if the log could not be read.
            auto handle = vtpty::UniqueHandle { ::CreateFileW(
                log.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                nullptr) };
            if (!handle.valid())
                return std::unexpected(TranscriptError::Unreadable);
            if (auto const regular = checkRegularFile(handle.get()); !regular)
                return std::unexpected(regular.error() == RegularFileRefusal::NotRegular
                                           ? TranscriptError::NotRegular
                                           : TranscriptError::Unreadable);
            return std::make_unique<ByteSourceStream<FileHandleSource>>(
                FileHandleSource { .handle = std::move(handle) });
        }

        [[nodiscard]] bool isLinkedDirectory(std::filesystem::path const& directory) override
        {
            // A junction is a reparse point, not a symbolic link: std::filesystem does not call it one.
            auto const attributes = ::GetFileAttributesW(directory.c_str());
            return attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        }
    };
} // namespace

std::unique_ptr<ISessionLogOpener> makeNativeSessionLogOpener()
{
    return std::make_unique<NativeSessionLogOpener>();
}

} // namespace contour::cli
