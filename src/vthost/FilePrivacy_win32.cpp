// SPDX-License-Identifier: Apache-2.0
#ifdef _WIN32

// clang-format off
    #include <winsock2.h>
    #include <windows.h>
    #include <aclapi.h>
// clang-format on

    #include <vtpty/BeneathRead.hpp>
    #include <vtpty/Win32OpenBeneath.hpp>
    #include <vtpty/Win32Token.hpp>

    #include <core/Utf8Path.hpp>
    #include <core/WideString.hpp>

    #include <algorithm>
    #include <array>
    #include <cstddef>
    #include <cstdint>
    #include <format>
    #include <memory>
    #include <ranges>
    #include <span>
    #include <system_error>
    #include <vector>

    #include <vthost/FilePrivacy.hpp>

namespace vthost
{

namespace
{
    /// What checkPrivateSecurity() is told each DACL entry type is; every other type is
    /// AccessEntryKind::Other.
    struct AceTypeRow
    {
        BYTE type;
        AccessEntryKind kind;
    };

    constexpr auto AceTypes = std::to_array<AceTypeRow>({
        { .type = ACCESS_ALLOWED_ACE_TYPE, .kind = AccessEntryKind::Allow },
        { .type = ACCESS_DENIED_ACE_TYPE, .kind = AccessEntryKind::Deny },
    });

    /// @return What checkPrivateSecurity() is told of the entry @p header heads: its kind, and its trustee
    ///         for the two kinds AceTypes names, which share ACCESS_ALLOWED_ACE's layout.
    [[nodiscard]] AccessEntry accessEntryOf(ACE_HEADER const& header)
    {
        auto const row = std::ranges::find(AceTypes, header.AceType, &AceTypeRow::type);
        if (row == AceTypes.end())
            return AccessEntry {};
        auto const& ace = reinterpret_cast<ACCESS_ALLOWED_ACE const&>(header);
        return AccessEntry { .kind = row->kind,
                             .trustee = vtpty::sidText(const_cast<DWORD*>(&ace.SidStart)) };
    }

    /// @return What checkPrivateSecurity() is told of @p dacl: each entry, by kind and trustee.
    [[nodiscard]] std::vector<AccessEntry> accessEntriesOf(ACL& dacl)
    {
        return std::views::iota(DWORD { 0 }, DWORD { dacl.AceCount })
               | std::views::transform([&](DWORD index) {
                     auto* header = static_cast<void*>(nullptr);
                     if (GetAce(&dacl, index, &header) == FALSE)
                         return AccessEntry {};
                     return accessEntryOf(*static_cast<ACE_HEADER const*>(header));
                 })
               | std::ranges::to<std::vector<AccessEntry>>();
    }

    /// @return Who owns what @p handle is open on, and who its DACL lets in.
    [[nodiscard]] std::expected<SecurityDescription, std::string> securityOf(
        HANDLE handle, std::filesystem::path const& path)
    {
        auto* owner = PSID { nullptr };
        auto* dacl = PACL { nullptr };
        auto* rawDescriptor = PSECURITY_DESCRIPTOR { nullptr };
        if (auto const status = GetSecurityInfo(handle,
                                                SE_FILE_OBJECT,
                                                OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                                &owner,
                                                nullptr,
                                                &dacl,
                                                nullptr,
                                                &rawDescriptor);
            status != ERROR_SUCCESS)
            return std::unexpected(fileFailure("read the security of", path, status));
        auto const descriptor = std::unique_ptr<void, vtpty::LocalFreeDeleter> { rawDescriptor };
        auto control = SECURITY_DESCRIPTOR_CONTROL {};
        auto revision = DWORD {};
        if (GetSecurityDescriptorControl(descriptor.get(), &control, &revision) == FALSE)
            return std::unexpected(fileFailure("read the security of", path, GetLastError()));
        auto description = SecurityDescription {
            .owner = vtpty::sidText(owner),
            .inheritance =
                (control & SE_DACL_PROTECTED) != 0 ? AclInheritance::Protected : AclInheritance::Inherited,
            .dacl = std::nullopt,
        };
        // A DACL that is absent, or present but NULL, lets everyone in: dacl stays nullopt.
        if ((control & SE_DACL_PRESENT) != 0 && dacl != nullptr)
            description.dacl = accessEntriesOf(*dacl);
        return description;
    }

    /// @return The text of the process token's error @p error.
    [[nodiscard]] std::string tokenFailure(std::error_code const& error)
    {
        return std::format("cannot read the process token: {}",
                           core::systemErrorMessage(static_cast<unsigned long>(error.value())));
    }

    /// @return The process token's TokenUser, as the API lays it out (TOKEN_USER).
    [[nodiscard]] std::expected<std::vector<std::byte>, std::string> processTokenUser()
    {
        return vtpty::openProcessToken()
            .and_then([](vtpty::UniqueHandle const& token) {
                return vtpty::tokenInformation(token.get(), TokenUser);
            })
            .transform_error(tokenFailure);
    }
} // namespace

std::string fileFailure(std::string_view what, std::filesystem::path const& path, unsigned long error)
{
    return std::format("cannot {} '{}': {}", what, core::pathToUtf8(path), core::systemErrorMessage(error));
}

std::expected<SecurityPrincipal, std::string> currentPrincipal()
{
    return vtpty::openProcessToken()
        .and_then([](vtpty::UniqueHandle const& token) -> std::expected<SecurityPrincipal, std::error_code> {
            auto const user = vtpty::tokenInformation(token.get(), TokenUser);
            if (!user)
                return std::unexpected(user.error());
            auto const owner = vtpty::tokenInformation(token.get(), TokenOwner);
            if (!owner)
                return std::unexpected(owner.error());
            return SecurityPrincipal {
                .user = vtpty::sidText(reinterpret_cast<TOKEN_USER const*>(user->data())->User.Sid),
                .defaultOwner = vtpty::sidText(reinterpret_cast<TOKEN_OWNER const*>(owner->data())->Owner),
            };
        })
        .transform_error(tokenFailure);
}

std::expected<void, std::string> checkPrivateHandle(core::platform::NativeHandle handle,
                                                    PrivateEntry kind,
                                                    SecurityCheck check,
                                                    SecurityPrincipal const& principal,
                                                    std::filesystem::path const& shownAs)
{
    auto const held = vtpty::heldEntryKindOf(handle);
    if (!held)
        return std::unexpected(fileFailure("inspect", shownAs, held.error()));
    auto const wanted =
        kind == PrivateEntry::Directory ? vtpty::HeldEntryKind::Directory : vtpty::HeldEntryKind::File;
    if (*held == vtpty::HeldEntryKind::ReparsePoint)
        return std::unexpected(
            std::format("'{}' is not an entry of its own (a link or junction?); it is not used",
                        core::pathToUtf8(shownAs)));
    if (*held != wanted)
        return std::unexpected(std::format("'{}' is not a {}",
                                           core::pathToUtf8(shownAs),
                                           kind == PrivateEntry::Directory ? "directory" : "file"));
    return securityOf(handle, shownAs).and_then([&](SecurityDescription const& description) {
        return checkPrivateSecurity(description, principal, check, shownAs);
    });
}

std::expected<vtpty::UniqueHandle, std::string> openPrivateEntry(std::filesystem::path const& path,
                                                                 PrivateEntry kind,
                                                                 std::uint32_t access,
                                                                 SecurityCheck check,
                                                                 SecurityPrincipal const& principal)
{
    // A directory shares no deletion: while it is held, it cannot be renamed away and replaced, so every name
    // beneath it leads to what was checked here. A file shares reading alone.
    auto const isDirectory = kind == PrivateEntry::Directory;
    auto const sharing =
        isDirectory ? DWORD { FILE_SHARE_READ | FILE_SHARE_WRITE } : DWORD { FILE_SHARE_READ };
    auto const flags =
        DWORD { FILE_FLAG_OPEN_REPARSE_POINT }
        | (isDirectory ? DWORD { FILE_FLAG_BACKUP_SEMANTICS } : DWORD { FILE_ATTRIBUTE_NORMAL });
    auto handle = vtpty::UniqueHandle { CreateFileW(path.c_str(),
                                                    DWORD { access } | READ_CONTROL | FILE_READ_ATTRIBUTES,
                                                    sharing,
                                                    nullptr,
                                                    OPEN_EXISTING,
                                                    flags,
                                                    nullptr) };
    if (!handle.valid())
        return std::unexpected(fileFailure("open", path, GetLastError()));
    if (auto checked = checkPrivateHandle(handle.get(), kind, check, principal, path); !checked)
        return std::unexpected(std::move(checked.error()));
    return handle;
}

std::expected<std::string, std::string> readOpenFile(core::platform::NativeHandle handle,
                                                     std::filesystem::path const& shownAs)
{
    auto const start = LARGE_INTEGER {};
    if (SetFilePointerEx(handle, start, nullptr, FILE_BEGIN) == FALSE)
        return std::unexpected(fileFailure("read", shownAs, GetLastError()));
    // The size only reserves; what is read is the bound, so a file that grows meanwhile is still refused.
    auto size = LARGE_INTEGER {};
    auto const sizeHint = GetFileSizeEx(handle, &size) != FALSE
                              ? static_cast<std::uint64_t>(std::max<LONGLONG>(size.QuadPart, 0))
                              : 0;
    auto readError = DWORD { ERROR_SUCCESS };
    return vtpty::readBounded(
               sizeHint,
               PrivateFileSizeLimit,
               [&](std::span<char> chunk) -> std::expected<std::size_t, vtpty::BeneathReadError> {
                   auto read = DWORD { 0 };
                   if (ReadFile(handle, chunk.data(), static_cast<DWORD>(chunk.size()), &read, nullptr)
                       == FALSE)
                   {
                       readError = GetLastError();
                       return std::unexpected(vtpty::BeneathReadError::Unreadable);
                   }
                   return static_cast<std::size_t>(read);
               })
        .transform_error([&](vtpty::BeneathReadError error) {
            return error == vtpty::BeneathReadError::TooLarge ? privateFileTooLarge(shownAs)
                                                              : fileFailure("read", shownAs, readError);
        });
}

std::expected<void, std::string> NativeFilePrivacy::restrictToOwner(std::filesystem::path const& path,
                                                                    PrivateEntry kind) const
{
    auto const userBuffer = processTokenUser();
    if (!userBuffer)
        return std::unexpected(userBuffer.error());
    auto* const sid = reinterpret_cast<TOKEN_USER const*>(userBuffer->data())->User.Sid;
    // One ACE for the current user. The ACL is DWORD-aligned, hence the DWORD buffer.
    auto const aclBytes = sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD)
                          + static_cast<std::size_t>(GetLengthSid(sid));
    auto aclBuffer = std::vector<DWORD>((aclBytes + sizeof(DWORD) - 1) / sizeof(DWORD));
    auto* const acl = reinterpret_cast<PACL>(aclBuffer.data());
    if (!InitializeAcl(acl, static_cast<DWORD>(aclBuffer.size() * sizeof(DWORD)), ACL_REVISION))
        return std::unexpected(std::format("cannot build the ACL: error {}", GetLastError()));
    auto const inheritance =
        kind == PrivateEntry::Directory ? DWORD { OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE } : DWORD { 0 };
    if (!AddAccessAllowedAceEx(acl, ACL_REVISION, inheritance, GENERIC_ALL, sid))
        return std::unexpected(std::format("cannot build the ACE: error {}", GetLastError()));

    auto text = path.wstring();
    auto const status = SetNamedSecurityInfoW(text.data(),
                                              SE_FILE_OBJECT,
                                              DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                              nullptr,
                                              nullptr,
                                              acl,
                                              nullptr);
    if (status != ERROR_SUCCESS)
        return std::unexpected(
            std::format("cannot restrict {}: {}", core::pathToUtf8(path), core::systemErrorMessage(status)));
    return {};
}

std::expected<std::string, std::string> NativeFilePrivacy::readPrivateFile(
    std::filesystem::path const& path) const
{
    // Checked and read through one handle, so what was checked is what is read: under the temporary fallback
    // (no %LOCALAPPDATA%, see StateDirectoryOrigin) another local user could have planted it.
    return currentPrincipal()
        .and_then([&](SecurityPrincipal const& principal) {
            return openPrivateEntry(
                path, PrivateEntry::File, GENERIC_READ, SecurityCheck::OwnerAndDacl, principal);
        })
        .and_then([&](vtpty::UniqueHandle const& handle) { return readOpenFile(handle.get(), path); });
}

} // namespace vthost

#endif
