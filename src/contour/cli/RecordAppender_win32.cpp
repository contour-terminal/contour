// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/AgentRecord.hpp>
#include <contour/cli/RegularFile_win32.hpp>

#include <vtpty/UniqueHandle.hpp>

#include <utility>

#include <windows.h>

#include <vthost/FilePrivacy.hpp>

namespace contour::cli
{

namespace
{
    /// Whether the file's whole-file lock is held, so that closing releases it.
    enum class FileLock : uint8_t
    {
        Unlocked = 0,
        Locked,
    };

    class WindowsAppendFile final: public IAppendFile
    {
      public:
        explicit WindowsAppendFile(vtpty::UniqueHandle handle) noexcept: _handle { std::move(handle) } {}

        ~WindowsAppendFile() override
        {
            if (_lock == FileLock::Locked)
            {
                auto whole = OVERLAPPED {};
                ::UnlockFileEx(_handle.get(), 0, MAXDWORD, MAXDWORD, &whole);
            }
        }

        WindowsAppendFile(WindowsAppendFile const&) = delete;
        WindowsAppendFile& operator=(WindowsAppendFile const&) = delete;
        WindowsAppendFile(WindowsAppendFile&&) = delete;
        WindowsAppendFile& operator=(WindowsAppendFile&&) = delete;

        [[nodiscard]] std::expected<void, std::string> lock() override
        {
            auto whole = OVERLAPPED {};
            if (!::LockFileEx(_handle.get(), LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &whole))
                return std::unexpected("cannot be locked");
            _lock = FileLock::Locked;
            return {};
        }

        [[nodiscard]] std::expected<std::size_t, std::string> write(std::string_view bytes) override
        {
            // Offset and OffsetHigh of -1 write at the end of the file, whatever the file pointer says.
            auto atEnd = OVERLAPPED {};
            atEnd.Offset = MAXDWORD;
            atEnd.OffsetHigh = MAXDWORD;
            auto written = DWORD {};
            if (!::WriteFile(_handle.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &written, &atEnd))
                return std::unexpected("cannot be written");
            return static_cast<std::size_t>(written);
        }

        [[nodiscard]] std::optional<std::uint64_t> size() override
        {
            auto size = LARGE_INTEGER {};
            if (!::GetFileSizeEx(_handle.get(), &size))
                return std::nullopt;
            return static_cast<std::uint64_t>(size.QuadPart);
        }

        void truncate(std::uint64_t newSize) override
        {
            auto end = FILE_END_OF_FILE_INFO {};
            end.EndOfFile.QuadPart = static_cast<LONGLONG>(newSize);
            static_cast<void>(
                ::SetFileInformationByHandle(_handle.get(), FileEndOfFileInfo, &end, sizeof(end)));
        }

      private:
        vtpty::UniqueHandle _handle; // Closing it releases the lock.
        FileLock _lock = FileLock::Unlocked;
    };

    class WindowsAppendFileOpener final: public IAppendFileOpener
    {
      public:
        explicit WindowsAppendFileOpener(vthost::IFilePrivacy const& privacy) noexcept: _privacy { privacy }
        {
        }

        [[nodiscard]] std::expected<std::unique_ptr<IAppendFile>, std::string> open(
            std::filesystem::path const& file) override
        {
            // FILE_GENERIC_WRITE: the write goes in at the end (WriteFile, see above) and a short one can be
            // cut back; LockFileEx wants the handle to carry FILE_READ_DATA or FILE_WRITE_DATA. Nothing is
            // read through the handle. FILE_FLAG_OPEN_REPARSE_POINT opens a link as itself, never its target.
            auto handle =
                vtpty::UniqueHandle { ::CreateFileW(file.c_str(),
                                                    FILE_GENERIC_WRITE,
                                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                                    nullptr,
                                                    OPEN_ALWAYS,
                                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                                                    nullptr) };
            if (!handle.valid())
                return std::unexpected("cannot be opened");
            // OPEN_ALWAYS reports a file that was there with ERROR_ALREADY_EXISTS; read before any other
            // call.
            auto const isCreated = ::GetLastError() != ERROR_ALREADY_EXISTS;
            // Refused as the POSIX opener refuses what is not S_ISREG.
            if (auto const regular = checkRegularFile(handle.get()); !regular)
                return std::unexpected(regular.error() == RegularFileRefusal::NotRegular
                                           ? "not a regular file"
                                           : "cannot be opened");
            // A new file inherits its directory's DACL: it is closed to everyone but the user, as POSIX's
            // mode 0600 is, before anything is written to it.
            if (isCreated)
            {
                if (auto const restricted = _privacy.restrictToOwner(file, vthost::PrivateEntry::File);
                    !restricted)
                    return std::unexpected(restricted.error());
            }
            return std::make_unique<WindowsAppendFile>(std::move(handle));
        }

      private:
        vthost::IFilePrivacy const& _privacy;
    };
} // namespace

std::unique_ptr<IAppendFileOpener> makeNativeAppendFileOpener(vthost::IFilePrivacy const& privacy)
{
    return std::make_unique<WindowsAppendFileOpener>(privacy);
}

} // namespace contour::cli
