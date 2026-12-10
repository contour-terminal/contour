// SPDX-License-Identifier: Apache-2.0
#include <vthost/FilePrivacy.hpp>

#include <vtpty/BeneathRead.hpp>

#include <core/Utf8Path.hpp>

#include <algorithm>
#include <format>
#include <utility>

#ifndef _WIN32
    #include <core/Utils.hpp>

    #include <sys/stat.h>

    #include <cerrno>
    #include <span>
    #include <system_error>

    #include <fcntl.h>
    #include <unistd.h>
#endif

namespace vthost
{

std::string privateFileTooLarge(std::filesystem::path const& path)
{
    return std::format(
        "'{}' is larger than {} bytes; it is not read", core::pathToUtf8(path), PrivateFileSizeLimit);
}

std::expected<void, std::string> checkPrivateSecurity(SecurityDescription const& entry,
                                                      SecurityPrincipal const& principal,
                                                      SecurityCheck check,
                                                      std::filesystem::path const& path)
{
    auto const shown = core::pathToUtf8(path);
    // The owner may always change the DACL, whatever it says: one that is not this user can let anyone in.
    if (entry.owner != principal.user && entry.owner != principal.defaultOwner)
        return std::unexpected(std::format(
            "'{}' belongs to {}, not to this user ({}); it is not used", shown, entry.owner, principal.user));
    if (check == SecurityCheck::OwnerOnly)
        return {};
    if (!entry.dacl)
        return std::unexpected(
            std::format("'{}' has no DACL and is open to everyone; it is not used", shown));
    if (entry.inheritance != AclInheritance::Protected)
        return std::unexpected(std::format(
            "'{}' inherits its DACL from its parent, so others may be let in; it is not used", shown));
    auto const lettingOthersIn = std::ranges::find_if(*entry.dacl, [&](AccessEntry const& ace) {
        switch (ace.kind)
        {
            case AccessEntryKind::Deny: return false;
            case AccessEntryKind::Allow: return ace.trustee != principal.user;
            case AccessEntryKind::Other: return true;
        }
        return true;
    });
    if (lettingOthersIn != entry.dacl->end())
        return std::unexpected(std::format(
            "'{}' lets {} in besides this user; it is not used", shown, lettingOthersIn->trustee));
    return {};
}

#ifndef _WIN32

std::expected<void, std::string> NativeFilePrivacy::restrictToOwner(std::filesystem::path const& path,
                                                                    PrivateEntry kind) const
{
    namespace fs = std::filesystem;
    auto const permissions = kind == PrivateEntry::Directory ? fs::perms::owner_all
                                                             : fs::perms::owner_read | fs::perms::owner_write;
    auto error = std::error_code {};
    fs::permissions(path, permissions, fs::perm_options::replace, error);
    if (error)
        return std::unexpected(std::format("cannot restrict {}: {}", path.string(), error.message()));
    return {};
}

std::expected<std::string, std::string> readPrivateFileAt(int directory,
                                                          std::string const& name,
                                                          std::filesystem::path const& shownAs)
{
    auto const& path = shownAs;
    auto const failure = [&](std::string_view what, int error) {
        return std::unexpected(std::format("cannot {} '{}': {}",
                                           what,
                                           path.string(),
                                           std::error_code { error, std::generic_category() }.message()));
    };
    // Not through a link: a link planted in its place would have the check made on its target. Without
    // blocking: a FIFO planted there would otherwise stall the open until a writer came.
    auto const fd = ::openat(directory, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return failure("open", errno);
    auto const closed = core::Finally { [fd] { ::close(fd); } };
    struct stat status {};
    if (::fstat(fd, &status) != 0)
        return failure("inspect", errno);
    if (!S_ISREG(status.st_mode))
        return std::unexpected(std::format("'{}' is not a regular file", path.string()));
    if (auto checked =
            checkPrivateFile(FileOwnership { .ownerId = status.st_uid,
                                             .mode = static_cast<std::uint32_t>(status.st_mode & 07777) },
                             ::geteuid(),
                             path);
        !checked)
        return std::unexpected(std::move(checked.error()));
    // Bounded by what is read, not by the size inspected: it may have grown since.
    auto readError = 0;
    return vtpty::readBounded(
               static_cast<std::uint64_t>(status.st_size),
               PrivateFileSizeLimit,
               [&](std::span<char> chunk) -> std::expected<std::size_t, vtpty::BeneathReadError> {
                   while (true)
                   {
                       auto const count = ::read(fd, chunk.data(), chunk.size());
                       if (count >= 0)
                           return static_cast<std::size_t>(count);
                       if (errno != EINTR)
                       {
                           readError = errno;
                           return std::unexpected(vtpty::BeneathReadError::Unreadable);
                       }
                   }
               })
        .or_else([&](vtpty::BeneathReadError error) -> std::expected<std::string, std::string> {
            if (error == vtpty::BeneathReadError::TooLarge)
                return std::unexpected(privateFileTooLarge(path));
            return failure("read", readError);
        });
}

std::expected<std::string, std::string> NativeFilePrivacy::readPrivateFile(
    std::filesystem::path const& path) const
{
    return readPrivateFileAt(AT_FDCWD, path.string(), path);
}

#endif

} // namespace vthost
