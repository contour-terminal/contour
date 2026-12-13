// SPDX-License-Identifier: Apache-2.0
#ifndef _WIN32

    #include <vtpty/OwnedFd.hpp>
    #include <vtpty/UnixUtils.hpp>

    #include <sys/file.h>
    #include <sys/stat.h>

    #include <cerrno>
    #include <format>
    #include <memory>
    #include <ranges>
    #include <system_error>
    #include <utility>

    #include <fcntl.h>
    #include <unistd.h>

    #include <vthost/DaemonConsentKey.hpp>
    #include <vthost/FilePrivacy.hpp>

namespace vthost
{

namespace
{
    /// Whether a missing consent directory is made.
    enum class DirectoryCreation : uint8_t
    {
        OpenExisting = 0, ///< A window reads: a missing directory is an error.
        CreateIfMissing,  ///< The daemon writes: it makes one, 0700.
    };

    /// @return Why @p what failed on @p path, with errno's text.
    [[nodiscard]] std::string failureOf(std::string_view what, std::filesystem::path const& path)
    {
        return std::format("cannot {} '{}': {}",
                           what,
                           path.string(),
                           std::error_code { errno, std::generic_category() }.message());
    }

    /// Opens @p directory without following a link, and refuses it unless it is a directory of this user's,
    /// closed to everyone else. The daemon, which makes it, closes it to everyone else itself.
    [[nodiscard]] std::expected<vtpty::OwnedFd, std::string> openConsentDirectory(
        std::filesystem::path const& directory, DirectoryCreation creation)
    {
        if (creation == DirectoryCreation::CreateIfMissing)
        {
            auto error = std::error_code {};
            std::filesystem::create_directories(directory.parent_path(), error);
            if (::mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST)
                return std::unexpected(failureOf("make", directory));
        }
        auto held =
            vtpty::OwnedFd { ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) };
        auto const fd = held.get();
        if (!held.isOpen())
        {
            if (errno == ELOOP || errno == ENOTDIR)
                return std::unexpected(std::format(
                    "'{}' is not a directory of its own (a link?); it is not used", directory.string()));
            return std::unexpected(failureOf("open", directory));
        }
        struct stat status {};
        if (::fstat(fd, &status) != 0)
            return std::unexpected(failureOf("inspect", directory));
        if (!S_ISDIR(status.st_mode))
            return std::unexpected(std::format("'{}' is not a directory", directory.string()));
        if (creation == DirectoryCreation::CreateIfMissing && status.st_uid == ::geteuid()
            && (status.st_mode & 077) != 0 && ::fchmod(fd, 0700) == 0)
            status.st_mode &= ~static_cast<mode_t>(077);
        if (auto checked =
                checkPrivateFile(FileOwnership { .ownerId = status.st_uid,
                                                 .mode = static_cast<std::uint32_t>(status.st_mode & 07777) },
                                 ::geteuid(),
                                 directory);
            !checked)
            return std::unexpected(std::move(checked.error()));
        return held;
    }

    /// How often keep() makes its temporary file again when a clean-up removed it before it was held.
    constexpr auto KeepAttempts = 3;

    /// A key file held open; the descriptor's exclusive flock() is the hold. Opened O_CLOEXEC, so no child
    /// -- nor the image a live upgrade execs, which keeps its key again -- carries it.
    class DescriptorHold final: public ConsentKeyHold
    {
      public:
        explicit DescriptorHold(vtpty::OwnedFd fd) noexcept: _fd { std::move(fd) } {}

      private:
        vtpty::OwnedFd _fd;
    };

    /// Removes the entry @p name of @p dir unless a live run holds it: what it leads to is locked first, and
    /// removed only while held here and still at that name. A link, or what cannot be opened, holds no run's
    /// key and is removed as a name.
    /// @param dir The consent directory.
    /// @param name The entry's name in it.
    /// @param path Its path, for messages.
    /// @return Whether it was removed (or was already gone) or kept as held, or why neither could be told.
    [[nodiscard]] std::expected<KeyFileRemoval, std::string> removeUnlessLocked(
        int dir, std::string const& name, std::filesystem::path const& path)
    {
        // O_NONBLOCK: whatever was planted there, opening it never waits.
        auto const found =
            vtpty::OwnedFd { ::openat(dir, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) };
        if (!found.isOpen())
        {
            if (errno == ENOENT)
                return KeyFileRemoval::Removed;
            if (::unlinkat(dir, name.c_str(), 0) != 0 && errno != ENOENT)
                return std::unexpected(failureOf("remove", path));
            return KeyFileRemoval::Removed;
        }
        // A live run holds its file for as long as it runs: one this cannot lock is that run's.
        if (vtpty::util::lockRetryingInterrupts(found.get(), LOCK_EX | LOCK_NB) != 0)
        {
            if (errno == EWOULDBLOCK)
                return KeyFileRemoval::Held;
            return std::unexpected(failureOf("lock", path));
        }
        // Held now, so no other run can take it; replaced meanwhile, it is not the one held.
        if (vtpty::util::isFileAt(found.get(), dir, name) && ::unlinkat(dir, name.c_str(), 0) != 0
            && errno != ENOENT)
            return std::unexpected(failureOf("remove", path));
        return KeyFileRemoval::Removed;
    }

    /// The OS's consent directory, reached through a descriptor of it.
    class PosixConsentKeyFiles final: public IConsentKeyFiles
    {
      public:
        [[nodiscard]] std::expected<std::unique_ptr<ConsentKeyHold>, std::string> keep(
            std::filesystem::path const& directory,
            std::string_view name,
            std::string_view content) const override
        {
            auto opened = openConsentDirectory(directory, DirectoryCreation::CreateIfMissing);
            if (!opened)
                return std::unexpected(std::move(opened.error()));
            auto const dir = opened->get();
            auto const target = std::string { name };
            auto const temporary = target + ".tmp";
            for ([[maybe_unused]] auto const attempt: std::views::iota(0, KeepAttempts))
            {
                auto opened = vtpty::OwnedFd { ::openat(
                    dir, temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600) };
                if (!opened.isOpen() && errno == EEXIST)
                {
                    // Left by a crash of an earlier run, or being written by a live one: only what no run
                    // holds is taken away, and it is made again.
                    auto const outcome = removeUnlessLocked(dir, temporary, directory / temporary);
                    if (!outcome)
                        return std::unexpected(outcome.error());
                    if (*outcome == KeyFileRemoval::Held)
                        return std::unexpected(
                            std::format("another daemon is writing its consent key ('{}' is held)",
                                        (directory / temporary).string()));
                    continue;
                }
                if (!opened.isOpen())
                    return std::unexpected(failureOf("create", directory / temporary));
                auto const fd = opened.get();
                auto hold = std::make_unique<DescriptorHold>(std::move(opened));
                // Held before it holds anything. Another run that found it as a leftover may hold it first
                // and remove it: then it is made again.
                auto const locked = vtpty::util::lockRetryingInterrupts(fd, LOCK_EX | LOCK_NB) == 0;
                if (!locked && errno != EWOULDBLOCK)
                    return std::unexpected(failureOf("lock", directory / temporary));
                if (!locked || !vtpty::util::isFileAt(fd, dir, temporary))
                    continue;
                // Private while still empty, so the key never exists within anyone else's reach.
                if (::fchmod(fd, 0600) != 0
                    || !vtpty::util::writeAll(fd, vtpty::util::DescriptorKind::Stream, content)
                    || ::fsync(fd) != 0)
                {
                    auto const failure = failureOf("write", directory / temporary);
                    ::unlinkat(dir, temporary.c_str(), 0);
                    return std::unexpected(failure);
                }
                // The hold goes with the file to its name: the lock is the open file's, not the name's.
                if (::renameat(dir, temporary.c_str(), dir, target.c_str()) != 0)
                {
                    auto const failure = failureOf("rename", directory / temporary);
                    ::unlinkat(dir, temporary.c_str(), 0);
                    return std::unexpected(failure);
                }
                ::fsync(dir);
                return hold;
            }
            return std::unexpected(
                std::format("'{}' kept being removed as it was made", (directory / temporary).string()));
        }

        [[nodiscard]] std::expected<std::string, std::string> read(std::filesystem::path const& directory,
                                                                   std::string_view name) const override
        {
            auto opened = openConsentDirectory(directory, DirectoryCreation::OpenExisting);
            if (!opened)
                return std::unexpected(std::move(opened.error()));
            return readPrivateFileAt(opened->get(), std::string { name }, directory / name);
        }

        [[nodiscard]] std::expected<std::vector<std::string>, std::string> list(
            std::filesystem::path const& directory) const override
        {
            auto opened = openConsentDirectory(directory, DirectoryCreation::OpenExisting);
            if (!opened)
                return std::unexpected(std::move(opened.error()));
            // What a name leads to is reached only through the descriptor checked above (openat, unlinkat).
            return listEntryNames(directory);
        }

        [[nodiscard]] std::expected<KeyFileRemoval, std::string> removeUnlessHeld(
            std::filesystem::path const& directory, std::string_view name) const override
        {
            auto opened = openConsentDirectory(directory, DirectoryCreation::OpenExisting);
            if (!opened)
                return std::unexpected(std::move(opened.error()));
            return removeUnlessLocked(opened->get(), std::string { name }, directory / name);
        }
    };
} // namespace

IConsentKeyFiles const& nativeConsentKeyFiles()
{
    static auto const files = PosixConsentKeyFiles {};
    return files;
}

} // namespace vthost

#endif
