// SPDX-License-Identifier: Apache-2.0
#ifdef _WIN32

    #include <vtpty/UniqueHandle.hpp>

    #include <core/WideString.hpp>
    #include <core/platform/NativeFileSystem.hpp>

    #include <algorithm>
    #include <cstddef>
    #include <cstring>
    #include <format>
    #include <memory>
    #include <ranges>
    #include <string_view>
    #include <system_error>
    #include <utility>
    #include <vector>

    #include <windows.h>

    #include <vthost/DaemonConsentKey.hpp>
    #include <vthost/FilePrivacy.hpp>

namespace vthost
{

namespace
{
    /// What an entry of the consent directory is expected to be.
    enum class EntryKind : uint8_t
    {
        File = 0,
        Directory,
    };

    /// @return Nothing when @p path is a @p kind of its own: not a link, a junction or any other reparse
    ///         point, which every use of it -- restrictToOwner() above all -- would follow to another.
    [[nodiscard]] std::expected<void, std::string> checkEntry(std::filesystem::path const& path,
                                                              EntryKind kind)
    {
        auto error = std::error_code {};
        auto const type = std::filesystem::symlink_status(path, error).type();
        auto const attributes = ::GetFileAttributesW(path.c_str());
        if (type == std::filesystem::file_type::symlink || type == std::filesystem::file_type::junction
            || (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0))
            return std::unexpected(std::format(
                "'{}' is not an entry of its own (a link or junction?); it is not used", path.string()));
        auto const isDirectory =
            attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (attributes == INVALID_FILE_ATTRIBUTES || isDirectory != (kind == EntryKind::Directory))
            return std::unexpected(std::format(
                "'{}' is not a {}", path.string(), kind == EntryKind::Directory ? "directory" : "file"));
        return {};
    }

    /// A key file held open, sharing reading but no deletion: while it is open, no other run removes the file
    /// or replaces it. Not inheritable (no SECURITY_ATTRIBUTES), so no child carries it.
    class HandleHold final: public ConsentKeyHold
    {
      public:
        explicit HandleHold(vtpty::UniqueHandle handle) noexcept: _handle { std::move(handle) } {}

        [[nodiscard]] HANDLE handle() const noexcept { return _handle.get(); }

      private:
        vtpty::UniqueHandle _handle;
    };

    /// Opens @p file to hold it (HandleHold): as itself, never through a reparse point, which is refused.
    [[nodiscard]] std::expected<std::unique_ptr<HandleHold>, std::string> holdFile(
        std::filesystem::path const& file)
    {
        auto* const handle = ::CreateFileW(file.c_str(),
                                           GENERIC_READ,
                                           FILE_SHARE_READ,
                                           nullptr,
                                           OPEN_EXISTING,
                                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                                           nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            return std::unexpected(std::format(
                "cannot hold '{}': {}", file.string(), core::systemErrorMessage(::GetLastError())));
        auto hold = std::make_unique<HandleHold>(vtpty::UniqueHandle { handle });
        auto attributes = FILE_ATTRIBUTE_TAG_INFO {};
        if (::GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes, sizeof(attributes))
                == FALSE
            || (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            return std::unexpected(
                std::format("'{}' is not a file of its own; it is not used", file.string()));
        return hold;
    }

    /// How often keep() makes its key file again when a clean-up removed it before it was held.
    constexpr auto KeepAttempts = 3;

    /// Writes all of @p content through @p handle, and flushes it to the disk.
    /// @param path The file's path, for the message.
    [[nodiscard]] std::expected<void, std::string> writeAll(HANDLE handle,
                                                            std::string_view content,
                                                            std::filesystem::path const& path)
    {
        constexpr auto MaxChunk = std::size_t { 1 } << 20U;
        while (!content.empty())
        {
            auto const chunk = static_cast<DWORD>(std::min(content.size(), MaxChunk));
            auto written = DWORD { 0 };
            if (::WriteFile(handle, content.data(), chunk, &written, nullptr) == FALSE || written == 0)
                return std::unexpected(std::format(
                    "cannot write '{}': {}", path.string(), core::systemErrorMessage(::GetLastError())));
            content.remove_prefix(written);
        }
        if (::FlushFileBuffers(handle) == FALSE)
            return std::unexpected(std::format(
                "cannot sync '{}': {}", path.string(), core::systemErrorMessage(::GetLastError())));
        return {};
    }

    /// Renames the file @p handle holds (opened with DELETE access) to @p target, replacing what is there:
    /// the handle goes with the file to its name.
    /// @param from The file's path, for the message.
    [[nodiscard]] std::expected<void, std::string> renameHeld(HANDLE handle,
                                                              std::filesystem::path const& from,
                                                              std::filesystem::path const& target)
    {
        auto const name = target.wstring();
        auto const nameBytes = name.size() * sizeof(wchar_t);
        // FILE_RENAME_INFO ends in the name, which it holds one character of.
        auto buffer = std::vector<std::byte>(sizeof(FILE_RENAME_INFO) + nameBytes);
        auto* const info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
        info->ReplaceIfExists = TRUE;
        info->RootDirectory = nullptr;
        info->FileNameLength = static_cast<DWORD>(nameBytes);
        std::memcpy(info->FileName, name.data(), nameBytes);
        if (::SetFileInformationByHandle(handle, FileRenameInfo, info, static_cast<DWORD>(buffer.size()))
            == FALSE)
            return std::unexpected(std::format("cannot rename '{}' to '{}': {}",
                                               from.string(),
                                               target.string(),
                                               core::systemErrorMessage(::GetLastError())));
        return {};
    }

    /// @return Nothing when the file @p hold holds says @p content, and nothing more: what keep() wrote,
    /// rather
    ///         than what another run put at its name in the moment before it was held.
    /// @param path The file's path, for the message.
    [[nodiscard]] std::expected<void, std::string> checkHeld(HandleHold const& hold,
                                                             std::string_view content,
                                                             std::filesystem::path const& path)
    {
        auto const start = LARGE_INTEGER {};
        if (::SetFilePointerEx(hold.handle(), start, nullptr, FILE_BEGIN) == FALSE)
            return std::unexpected(std::format(
                "cannot read '{}': {}", path.string(), core::systemErrorMessage(::GetLastError())));
        // One byte more than the key: a longer file is not the key either.
        auto buffer = std::string(content.size() + 1, '\0');
        auto filled = std::size_t { 0 };
        while (filled < buffer.size())
        {
            auto read = DWORD { 0 };
            if (::ReadFile(hold.handle(),
                           buffer.data() + filled,
                           static_cast<DWORD>(buffer.size() - filled),
                           &read,
                           nullptr)
                == FALSE)
                return std::unexpected(std::format(
                    "cannot read '{}': {}", path.string(), core::systemErrorMessage(::GetLastError())));
            if (read == 0)
                break;
            filled += read;
        }
        if (std::string_view { buffer.data(), filled } != content)
            return std::unexpected(std::format("'{}' was replaced before it was held", path.string()));
        return {};
    }

    /// The OS's consent directory on Windows, where the DACL NativeFilePrivacy sets is what keeps others out.
    class WindowsConsentKeyFiles final: public IConsentKeyFiles
    {
      public:
        [[nodiscard]] std::expected<std::unique_ptr<ConsentKeyHold>, std::string> keep(
            std::filesystem::path const& directory,
            std::string_view name,
            std::string_view content) const override
        {
            auto const& fileSystem = core::platform::NativeFileSystem::instance();
            auto const& privacy = NativeFilePrivacy::instance();
            auto const file = directory / name;
            auto temporary = file;
            temporary += ".tmp";
            // Every entry is checked right before restrictToOwner() sets its DACL by name, so none is set
            // through a link or junction planted there.
            if (auto prepared = fileSystem.createDirectories(directory)
                                    .and_then([&] { return checkEntry(directory, EntryKind::Directory); })
                                    .and_then([&] {
                                        return privacy.restrictToOwner(directory, PrivateEntry::Directory);
                                    });
                !prepared)
                return std::unexpected(std::move(prepared.error()));
            auto lastFailure = std::string {};
            for ([[maybe_unused]] auto const attempt: std::views::iota(0, KeepAttempts))
            {
                // A crash of this run may have left one.
                std::ignore = fileSystem.remove(temporary);
                // Made and held in one call, sharing neither writing nor deletion: no other run's clean-up
                // removes it, and nothing else writes it, while it is written and renamed to its name.
                auto* const handle = ::CreateFileW(temporary.c_str(),
                                                   GENERIC_WRITE | DELETE,
                                                   FILE_SHARE_READ,
                                                   nullptr,
                                                   CREATE_NEW,
                                                   FILE_ATTRIBUTE_NORMAL,
                                                   nullptr);
                if (handle == INVALID_HANDLE_VALUE)
                {
                    auto const error = ::GetLastError();
                    lastFailure = std::format(
                        "cannot create '{}': {}", temporary.string(), core::systemErrorMessage(error));
                    if (error == ERROR_FILE_EXISTS)
                        continue; // made again at its name meanwhile
                    return std::unexpected(std::move(lastFailure));
                }
                auto writer = std::make_unique<HandleHold>(vtpty::UniqueHandle { handle });
                // Private while still empty, so the key never exists within anyone else's reach.
                auto const written =
                    checkEntry(temporary, EntryKind::File)
                        .and_then([&] { return privacy.restrictToOwner(temporary, PrivateEntry::File); })
                        .and_then([&] { return writeAll(handle, content, temporary); })
                        .and_then([&] { return renameHeld(handle, temporary, file); });
                if (!written)
                {
                    writer.reset();
                    std::ignore = fileSystem.remove(temporary);
                    return std::unexpected(written.error());
                }
                // The writer's write and delete access is more than a reader of the key shares: it is let
                // go of, and the file held as every run holds its key. In the moment between, another run's
                // clean-up may have removed it, or something else been put at its name: what is held is read
                // back, and the key made again unless it is the one written. Held, it can change no more.
                writer.reset();
                auto hold =
                    holdFile(file).and_then([&](std::unique_ptr<HandleHold> held)
                                                -> std::expected<std::unique_ptr<HandleHold>, std::string> {
                        if (auto checked = checkHeld(*held, content, file); !checked)
                            return std::unexpected(std::move(checked.error()));
                        return held;
                    });
                if (hold)
                    return std::unique_ptr<ConsentKeyHold> { *std::move(hold) };
                lastFailure = std::move(hold.error());
            }
            return std::unexpected(
                std::format("'{}' kept being removed as it was made: {}", file.string(), lastFailure));
        }

        [[nodiscard]] std::expected<std::string, std::string> read(std::filesystem::path const& directory,
                                                                   std::string_view name) const override
        {
            auto const file = directory / name;
            return checkEntry(directory, EntryKind::Directory)
                .and_then([&] { return checkEntry(file, EntryKind::File); })
                .and_then([&] { return NativeFilePrivacy::instance().readPrivateFile(file); });
        }

        [[nodiscard]] std::expected<std::vector<std::string>, std::string> list(
            std::filesystem::path const& directory) const override
        {
            if (auto checked = checkEntry(directory, EntryKind::Directory); !checked)
                return std::unexpected(std::move(checked.error()));
            auto names = std::vector<std::string> {};
            auto error = std::error_code {};
            for (auto const& entry: std::filesystem::directory_iterator(directory, error))
                names.push_back(entry.path().filename().string());
            return names;
        }

        [[nodiscard]] std::expected<KeyFileRemoval, std::string> removeUnlessHeld(
            std::filesystem::path const& directory, std::string_view name) const override
        {
            if (auto checked = checkEntry(directory, EntryKind::Directory); !checked)
                return std::unexpected(std::move(checked.error()));
            // DeleteFileW removes a link itself, never its target. A live run's hold shares no deletion.
            auto const file = directory / name;
            if (::DeleteFileW(file.c_str()) != FALSE)
                return KeyFileRemoval::Removed;
            switch (auto const error = ::GetLastError(); error)
            {
                case ERROR_FILE_NOT_FOUND:
                case ERROR_PATH_NOT_FOUND: return KeyFileRemoval::Removed;
                case ERROR_SHARING_VIOLATION:
                case ERROR_ACCESS_DENIED: return KeyFileRemoval::Held;
                default:
                    return std::unexpected(std::format(
                        "cannot remove '{}': {}", file.string(), core::systemErrorMessage(error)));
            }
        }
    };
} // namespace

IConsentKeyFiles const& nativeConsentKeyFiles()
{
    static auto const files = WindowsConsentKeyFiles {};
    return files;
}

} // namespace vthost

#endif
