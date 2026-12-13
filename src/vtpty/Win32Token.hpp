// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Whom this process acts as on Windows: its access token, what it says, and a SID in its string form. One
/// place for what every module above that compares a SID would otherwise spell out again.

#ifdef _WIN32

    #include <vtpty/UniqueHandle.hpp>

    #include <cstddef>
    #include <expected>
    #include <string>
    #include <system_error>
    #include <vector>

    #include <Windows.h>

namespace vtpty
{

/// Frees what the Windows API allocated with LocalAlloc() (ConvertSidToStringSidW(), GetSecurityInfo(), ...).
struct LocalFreeDeleter
{
    void operator()(void* memory) const noexcept { ::LocalFree(memory); }
};

/// @return This process's access token, opened for queries (TOKEN_QUERY); or why it cannot be.
[[nodiscard]] std::expected<UniqueHandle, std::error_code> openProcessToken();

/// @param token An access token opened with TOKEN_QUERY.
/// @param which What is asked of it (TokenUser, TokenOwner, ...).
/// @return Its answer, as the API lays it out (TOKEN_USER, TOKEN_OWNER, ...); or why it cannot be read.
[[nodiscard]] std::expected<std::vector<std::byte>, std::error_code> tokenInformation(
    HANDLE token, TOKEN_INFORMATION_CLASS which);

/// @param sid A SID; null for none.
/// @return @p sid in its string form (`S-1-5-...`); empty for a null one or one that cannot be told.
[[nodiscard]] std::string sidText(PSID sid);

} // namespace vtpty

#endif
