// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Making a file or directory the current user's alone. The snapshot holds the scrollback of every pane,
/// which can hold anything a user ever typed or printed, so it is never readable by anyone else.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
    #include <vtpty/UniqueHandle.hpp>

    #include <core/platform/Types.hpp>
#endif

namespace vthost
{

/// What kind of entry is being restricted; a directory also governs what is created beneath it.
enum class PrivateEntry : std::uint8_t
{
    File = 0,
    Directory = 1,
};

/// Who owns a file and its POSIX permission bits, as `fstat` reports them.
struct FileOwnership
{
    std::uint32_t ownerId = 0; ///< The owner's user id.
    std::uint32_t mode = 0;    ///< The permission bits (`st_mode & 07777`).
};

/// Decides whether a file whose identity is a secret may be used: it must be the user's own, and nobody
/// else's to read or write. Anyone who can plant or read it could pass for the one it identifies.
/// @param file Who owns it and its mode.
/// @param userId The effective user id of this process.
/// @param path The file, for the message.
/// @return Nothing, or why it is refused.
[[nodiscard]] inline std::expected<void, std::string> checkPrivateFile(FileOwnership file,
                                                                       std::uint32_t userId,
                                                                       std::filesystem::path const& path)
{
    constexpr auto GroupAndOthers = std::uint32_t { 0b000'111'111 };
    if (file.ownerId != userId)
        return std::unexpected(std::format("'{}' belongs to user {}, not to this one ({}); it is not used",
                                           path.string(),
                                           file.ownerId,
                                           userId));
    if ((file.mode & GroupAndOthers) != 0)
        return std::unexpected(
            std::format("'{}' can be read or written by others (mode {:04o}); run `chmod 600 "
                        "'{}'` if it is yours, else remove it",
                        path.string(),
                        file.mode,
                        path.string()));
    return {};
}

/// The most of a private file that is read: a key file is 64 bytes, a daemon's TLS identity (a certificate
/// chain and its key) a few KiB. A larger file is refused rather than read whole into memory.
inline constexpr std::size_t PrivateFileSizeLimit = std::size_t { 64 } * 1024;

/// @param path A private file that holds more than PrivateFileSizeLimit.
/// @return Why it is not read.
[[nodiscard]] std::string privateFileTooLarge(std::filesystem::path const& path);

/// What one entry of a Windows DACL does, as checkPrivateSecurity() tells them apart.
enum class AccessEntryKind : std::uint8_t
{
    Other = 0, ///< Any other ACE type (object, callback, ...): not one restrictToOwner() writes, so refused.
    Allow,     ///< ACCESS_ALLOWED_ACE_TYPE: grants its trustee access.
    Deny,      ///< ACCESS_DENIED_ACE_TYPE: only ever takes access away.
};

/// One entry of a Windows DACL.
struct AccessEntry
{
    AccessEntryKind kind = AccessEntryKind::Other; ///< What it does.
    std::string trustee; ///< Whom it is for: a SID in its string form (`S-1-5-...`).
};

/// Whether a Windows DACL inherits entries from the entry's parent.
enum class AclInheritance : std::uint8_t
{
    Inherited = 0, ///< It does: whoever may change the parent's DACL may let others in.
    Protected,     ///< It does not (SE_DACL_PROTECTED), as restrictToOwner() writes it.
};

/// Who owns a Windows file or directory, and who its DACL lets in, as GetSecurityInfo() reports them.
struct SecurityDescription
{
    std::string owner;                                      ///< The owner's SID, in its string form.
    AclInheritance inheritance = AclInheritance::Inherited; ///< Whether the DACL is protected.
    std::optional<std::vector<AccessEntry>> dacl; ///< The DACL's entries; nullopt for a NULL DACL (anyone).
};

/// Whom a Windows process acts as, as its token says.
struct SecurityPrincipal
{
    std::string user;         ///< TokenUser's SID, in its string form.
    std::string defaultOwner; ///< TokenOwner's SID: the owner of what this process creates (Administrators,
                              ///< for some elevated tokens).
};

/// What checkPrivateSecurity() checks of an entry.
enum class SecurityCheck : std::uint8_t
{
    OwnerOnly = 0, ///< That the entry is the user's: before restrictToOwner() closes it to everyone else.
    OwnerAndDacl,  ///< That, and that nobody else is let in: what every read or use checks.
};

/// Decides, on Windows, whether an entry whose content is a secret may be used: it must be the user's own
/// (an owner keeps WRITE_DAC whatever the DACL says), and its DACL must be the one restrictToOwner() writes
/// -- protected, and allowing nobody but the user. Deny entries only take access away and are let be.
/// The Windows counterpart of checkPrivateFile(), free of the Windows API so it is testable anywhere.
///
/// Why this is not core::fs::classifyAccess() over core::fs::detail::accessFactsOf()
/// (core/fs/AccessScope.hpp), which reads the same owner and DACL off a handle: core's facts and core's
/// policy both differ from what a secret needs, and neither can be changed here (vendor/core-cpp is
/// verbatim).
///  - **The owner.** core's facts reduce it to TokenUser or not, so an elevated process's own entries, which
///    Windows gives to its TokenOwner (BUILTIN\Administrators), would be ForeignOwner; this accepts either.
///  - **Whom an allow entry may name.** core lets LocalSystem and BUILTIN\Administrators in, as able to reach
///    the object anyway; this lets nobody but the user in, as restrictToOwner() writes it: any other entry
///    means the DACL is not the one this process wrote.
///  - **Inheritance.** core counts inherited entries as they stand; this refuses a DACL that is not protected
///    (SE_DACL_PROTECTED), which core's facts do not carry, since whoever may change the parent's DACL could
///    let others in later.
///  - **The message.** core's facts drop the SIDs, so a refusal could not name whom it let in.
/// Should core's facts grow the TokenOwner and the protection bit, this becomes a stricter row over them.
/// @param entry Who owns it and who its DACL lets in.
/// @param principal Whom this process acts as.
/// @param check What to check.
/// @param path The entry, for the message.
/// @return Nothing, or why it is refused.
[[nodiscard]] std::expected<void, std::string> checkPrivateSecurity(SecurityDescription const& entry,
                                                                    SecurityPrincipal const& principal,
                                                                    SecurityCheck check,
                                                                    std::filesystem::path const& path);

/// The seam to the OS's permission model, so the store's call order is testable without one.
class IFilePrivacy
{
  public:
    IFilePrivacy() = default;
    IFilePrivacy(IFilePrivacy const&) = delete;
    IFilePrivacy(IFilePrivacy&&) = delete;
    IFilePrivacy& operator=(IFilePrivacy const&) = delete;
    IFilePrivacy& operator=(IFilePrivacy&&) = delete;
    virtual ~IFilePrivacy() = default;

    /// Makes @p path readable and writable by the current user alone.
    /// @param path The existing file or directory.
    /// @param kind Which of the two it is.
    /// @return Nothing, or why the OS refused.
    [[nodiscard]] virtual std::expected<void, std::string> restrictToOwner(std::filesystem::path const& path,
                                                                           PrivateEntry kind) const = 0;

    /// Reads a file that must be the current user's alone (checkPrivateFile(), checkPrivateSecurity()), and
    /// no larger than PrivateFileSizeLimit. The check is made on the open descriptor or handle, through no
    /// link or reparse point, so that what was checked is what is read.
    /// @param path The file.
    /// @return Its content, or why it cannot be read or is refused.
    [[nodiscard]] virtual std::expected<std::string, std::string> readPrivateFile(
        std::filesystem::path const& path) const = 0;
};

#ifndef _WIN32
/// Reads a file that must be the current user's alone (checkPrivateFile()), through no link: the check is
/// made on the open descriptor, so that what was checked is what is read. Opened without blocking, so a FIFO
/// planted in its place never stalls the reader, and refused beyond PrivateFileSizeLimit.
/// @param directory A descriptor of the directory @p name is in; AT_FDCWD for @p name as a path.
/// @param name The file's name in @p directory.
/// @param shownAs The file as a message names it.
/// @return Its content, or why it cannot be read or is refused.
[[nodiscard]] std::expected<std::string, std::string> readPrivateFileAt(int directory,
                                                                        std::string const& name,
                                                                        std::filesystem::path const& shownAs);
#else
/// @param what What failed (`open`, `read`, ...).
/// @param path What it failed on.
/// @param error The Win32 error it failed with (GetLastError()).
/// @return `cannot <what> '<path>': <the system's text for @p error>`.
[[nodiscard]] std::string fileFailure(std::string_view what,
                                      std::filesystem::path const& path,
                                      unsigned long error);

/// @return Whom this process acts as, its token opened once; or why the token cannot be read.
[[nodiscard]] std::expected<SecurityPrincipal, std::string> currentPrincipal();

/// Opens @p path as an entry of its own -- never through a link, junction or other reparse point, which is
/// refused -- and refuses it unless it is a @p kind that checkPrivateSecurity() lets be used. A directory is
/// opened sharing no deletion, so that while the handle lives its name leads to what was checked.
/// @param path The entry.
/// @param kind Whether it must be a file or a directory.
/// @param access The access wanted besides reading its attributes and security (`GENERIC_READ`, ...).
/// @param check What checkPrivateSecurity() checks.
/// @param principal Whom this process acts as (currentPrincipal()).
/// @return The handle, or why the entry cannot be opened or is refused.
[[nodiscard]] std::expected<vtpty::UniqueHandle, std::string> openPrivateEntry(
    std::filesystem::path const& path,
    PrivateEntry kind,
    std::uint32_t access,
    SecurityCheck check,
    SecurityPrincipal const& principal);

/// Checks the entry @p handle is open on as openPrivateEntry() does: no reparse point of any kind
/// (vtpty::heldEntryKindOf()), a @p kind, and passing checkPrivateSecurity().
/// @param handle An open handle with `READ_CONTROL` and `FILE_READ_ATTRIBUTES` access.
/// @param kind Whether it must be a file or a directory.
/// @param check What checkPrivateSecurity() checks.
/// @param principal Whom this process acts as (currentPrincipal()).
/// @param shownAs The entry as a message names it.
/// @return Nothing, or why it is refused.
[[nodiscard]] std::expected<void, std::string> checkPrivateHandle(core::platform::NativeHandle handle,
                                                                  PrivateEntry kind,
                                                                  SecurityCheck check,
                                                                  SecurityPrincipal const& principal,
                                                                  std::filesystem::path const& shownAs);

/// Reads the file @p handle is open on from its start, refusing one beyond PrivateFileSizeLimit.
/// @param handle An open handle with `GENERIC_READ` access.
/// @param shownAs The file as a message names it.
/// @return Its content, or why it cannot be read or is refused.
[[nodiscard]] std::expected<std::string, std::string> readOpenFile(core::platform::NativeHandle handle,
                                                                   std::filesystem::path const& shownAs);
#endif

/// The OS's own: mode 0600/0700 on POSIX, a protected DACL granting only the current user on Windows.
class NativeFilePrivacy final: public IFilePrivacy
{
  public:
    /// @return The one stateless instance.
    [[nodiscard]] static NativeFilePrivacy const& instance()
    {
        static auto const value = NativeFilePrivacy {};
        return value;
    }

    [[nodiscard]] std::expected<void, std::string> restrictToOwner(std::filesystem::path const& path,
                                                                   PrivateEntry kind) const override;

    [[nodiscard]] std::expected<std::string, std::string> readPrivateFile(
        std::filesystem::path const& path) const override;
};

} // namespace vthost
