// SPDX-License-Identifier: Apache-2.0
#include <vtpty/Win32Token.hpp>

#include <vtpty/Win32Handle.hpp>

#include <core/WideString.hpp>

#include <memory>
#include <string_view>

#include <sddl.h>

namespace vtpty
{

std::expected<UniqueHandle, std::error_code> openProcessToken()
{
    auto token = HANDLE { nullptr };
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE)
        return std::unexpected(lastError());
    return UniqueHandle { token };
}

std::expected<std::vector<std::byte>, std::error_code> tokenInformation(HANDLE token,
                                                                        TOKEN_INFORMATION_CLASS which)
{
    // Asked once with no buffer, which fails with the size it needs.
    auto size = DWORD { 0 };
    if (GetTokenInformation(token, which, nullptr, 0, &size) == FALSE
        && GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return std::unexpected(lastError());
    auto buffer = std::vector<std::byte>(size);
    if (GetTokenInformation(token, which, buffer.data(), size, &size) == FALSE)
        return std::unexpected(lastError());
    return buffer;
}

std::string sidText(PSID sid)
{
    auto* raw = LPWSTR { nullptr };
    if (sid == nullptr || ConvertSidToStringSidW(sid, &raw) == FALSE)
        return {};
    auto const owned = std::unique_ptr<wchar_t, LocalFreeDeleter> { raw };
    return core::toUtf8(std::wstring_view { owned.get() });
}

} // namespace vtpty
