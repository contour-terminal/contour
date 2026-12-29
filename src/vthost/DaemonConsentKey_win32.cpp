// SPDX-License-Identifier: Apache-2.0
#ifdef _WIN32

    #include <vtpty/UniqueHandle.hpp>
    #include <vtpty/Win32OpenBeneath.hpp>

    #include <core/Utf8Path.hpp>
    #include <core/WideString.hpp>
    #include <core/platform/NativeFileSystem.hpp>

    #include <algorithm>
    #include <cstddef>
    #include <cstring>
    #include <format>
    #include <memory>
    #include <ranges>
    #include <string_view>
    #include <tuple>
    #include <utility>
    #include <vector>

    #include <windows.h>

    #include <vthost/DaemonConsentKey.hpp>
    #include <vthost/FilePrivacy.hpp>

namespace vthost
{

namespace
{
    /// Opens the consent directory and refuses it unless it is a directory of its own, the user's alone; held
    /// for as long as its entries are touched, sharing no deletion, so that it cannot be replaced meanwhile.
    /// Opened to be walked, so that each key file is opened beneath it (openKeyFile()).
    [[nodiscard]] std::expected<vtpty::UniqueHandle, std::string> openConsentDirectory(
        std::filesystem::path const& directory, SecurityCheck check, SecurityPrincipal const& principal)
    {
        return openPrivateEntry(
            directory, PrivateEntry::Directory, vtpty::HeldDirectoryAccess, check, principal);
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

    /// Opens the key file @p name beneath the consent directory @p directory holds, for reading and sharing
    /// reading alone: by the held handle, so the directory it is opened in is the one checked whatever its
    /// name is now; as itself, never through a reparse point; and the user's alone (checkPrivateHandle()).
    /// While the handle lives, nobody removes, renames or writes the file.
    /// @param file The file's path, for the message.
    [[nodiscard]] std::expected<vtpty::UniqueHandle, std::string> openKeyFile(
        HANDLE directory,
        std::string_view name,
        SecurityPrincipal const& principal,
        std::filesystem::path const& file)
    {
        auto const wideName = core::toUtf16(name);
        if (!wideName)
            return std::unexpected(std::format("'{}' is no UTF-8 name", core::pathToUtf8(file)));
        auto handle = vtpty::openBeneath(directory,
                                         *wideName,
                                         vtpty::BeneathEntry::Entry,
                                         GENERIC_READ | READ_CONTROL | FILE_READ_ATTRIBUTES,
                                         vtpty::BeneathSharing::ReadOnly);
        if (!handle)
            return std::unexpected(fileFailure("open", file, handle.error()));
        if (auto checked = checkPrivateHandle(
                handle->get(), PrivateEntry::File, SecurityCheck::OwnerAndDacl, principal, file);
            !checked)
            return std::unexpected(std::move(checked.error()));
        return std::move(*handle);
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
                return std::unexpected(fileFailure("write", path, ::GetLastError()));
            content.remove_prefix(written);
        }
        if (::FlushFileBuffers(handle) == FALSE)
            return std::unexpected(fileFailure("sync", path, ::GetLastError()));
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
                                               core::pathToUtf8(from),
                                               core::pathToUtf8(target),
                                               core::systemErrorMessage(::GetLastError())));
        return {};
    }

    /// @return Nothing when the file @p hold holds says @p content, and nothing more: what keep() wrote,
    ///         rather than what another run put at its name in the moment before it was held.
    /// @param path The file's path, for the message.
    [[nodiscard]] std::expected<void, std::string> checkHeld(HandleHold const& hold,
                                                             std::string_view content,
                                                             std::filesystem::path const& path)
    {
        return readOpenFile(hold.handle(), path)
            .and_then([&](std::string const& read) -> std::expected<void, std::string> {
                if (read != content)
                    return std::unexpected(
                        std::format("'{}' was replaced before it was held", core::pathToUtf8(path)));
                return {};
            });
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
            auto const principal = currentPrincipal();
            if (!principal)
                return std::unexpected(principal.error());
            // The directory is held from before restrictToOwner() sets its DACL by name until the key is
            // held, so that DACL is never set through a link or junction planted there. Another user's
            // directory -- which they could open again at will, as its owner -- is refused before it is
            // touched; this user's is closed to everyone else, and checked to be.
            if (auto created = fileSystem.createDirectories(directory); !created)
                return std::unexpected(std::move(created.error()));
            auto held = openConsentDirectory(directory, SecurityCheck::OwnerOnly, *principal);
            if (!held)
                return std::unexpected(std::move(held.error()));
            if (auto prepared = privacy.restrictToOwner(directory, PrivateEntry::Directory).and_then([&] {
                    return checkPrivateHandle(held->get(),
                                              PrivateEntry::Directory,
                                              SecurityCheck::OwnerAndDacl,
                                              *principal,
                                              directory);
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
                auto* const handle =
                    ::CreateFileW(temporary.c_str(),
                                  GENERIC_WRITE | DELETE | READ_CONTROL | FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ,
                                  nullptr,
                                  CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL,
                                  nullptr);
                if (handle == INVALID_HANDLE_VALUE)
                {
                    auto const error = ::GetLastError();
                    lastFailure = fileFailure("create", temporary, error);
                    if (error == ERROR_FILE_EXISTS)
                        continue; // made again at its name meanwhile
                    return std::unexpected(std::move(lastFailure));
                }
                auto writer = std::make_unique<HandleHold>(vtpty::UniqueHandle { handle });
                // Private while still empty, so the key never exists within anyone else's reach.
                auto const written =
                    checkPrivateHandle(
                        handle, PrivateEntry::File, SecurityCheck::OwnerOnly, *principal, temporary)
                        .and_then([&] { return privacy.restrictToOwner(temporary, PrivateEntry::File); })
                        .and_then([&] {
                            return checkPrivateHandle(handle,
                                                      PrivateEntry::File,
                                                      SecurityCheck::OwnerAndDacl,
                                                      *principal,
                                                      temporary);
                        })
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
                auto hold = openKeyFile(held->get(), name, *principal, file)
                                .transform([](vtpty::UniqueHandle handle) {
                                    return std::make_unique<HandleHold>(std::move(handle));
                                })
                                .and_then([&](std::unique_ptr<HandleHold> kept)
                                              -> std::expected<std::unique_ptr<HandleHold>, std::string> {
                                    if (auto checked = checkHeld(*kept, content, file); !checked)
                                        return std::unexpected(std::move(checked.error()));
                                    return kept;
                                });
                if (hold)
                    return std::unique_ptr<ConsentKeyHold> { *std::move(hold) };
                lastFailure = std::move(hold.error());
            }
            return std::unexpected(std::format(
                "'{}' kept being removed as it was made: {}", core::pathToUtf8(file), lastFailure));
        }

        [[nodiscard]] std::expected<std::string, std::string> read(std::filesystem::path const& directory,
                                                                   std::string_view name) const override
        {
            auto const file = directory / name;
            return currentPrincipal().and_then([&](SecurityPrincipal const& principal) {
                return openConsentDirectory(directory, SecurityCheck::OwnerAndDacl, principal)
                    .and_then([&](vtpty::UniqueHandle const& held) {
                        // Opened by the held handle: the file is in the directory checked, whatever its name
                        // is.
                        return openKeyFile(held.get(), name, principal, file);
                    })
                    .and_then(
                        [&](vtpty::UniqueHandle const& handle) { return readOpenFile(handle.get(), file); });
            });
        }

        [[nodiscard]] std::expected<std::vector<std::string>, std::string> list(
            std::filesystem::path const& directory) const override
        {
            // Held while it is listed: what it lists is the directory checked.
            return currentPrincipal()
                .and_then([&](SecurityPrincipal const& principal) {
                    return openConsentDirectory(directory, SecurityCheck::OwnerAndDacl, principal);
                })
                .and_then([&](vtpty::UniqueHandle const&) { return listEntryNames(directory); });
        }

        [[nodiscard]] std::expected<KeyFileRemoval, std::string> removeUnlessHeld(
            std::filesystem::path const& directory, std::string_view name) const override
        {
            auto const held = currentPrincipal().and_then([&](SecurityPrincipal const& principal) {
                return openConsentDirectory(directory, SecurityCheck::OwnerAndDacl, principal);
            });
            if (!held)
                return std::unexpected(held.error());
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
                default: return std::unexpected(fileFailure("remove", file, error));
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
