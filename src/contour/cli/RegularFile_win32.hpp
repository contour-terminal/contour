// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The check both Windows openers of the agent verbs make of a handle they opened: that it is a regular
/// file, as the POSIX openers check S_ISREG.

#include <cstdint>
#include <expected>

#include <windows.h>

namespace contour::cli
{

/// Why an opened handle is refused as no regular file.
enum class RegularFileRefusal : uint8_t
{
    NotRegular = 0, ///< A pipe or a device, which is no disk file; or a reparse point or a directory.
    Unreadable,     ///< Its file information could not be read.
};

/// Checks that @p handle is a regular file: a disk file that is neither a reparse point (opened as itself,
/// with FILE_FLAG_OPEN_REPARSE_POINT) nor a directory.
/// @param handle The handle, open.
/// @return Nothing for a regular file; else why it is refused.
[[nodiscard]] inline std::expected<void, RegularFileRefusal> checkRegularFile(HANDLE handle)
{
    if (::GetFileType(handle) != FILE_TYPE_DISK)
        return std::unexpected(RegularFileRefusal::NotRegular);
    auto information = BY_HANDLE_FILE_INFORMATION {};
    if (!::GetFileInformationByHandle(handle, &information))
        return std::unexpected(RegularFileRefusal::Unreadable);
    if ((information.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0)
        return std::unexpected(RegularFileRefusal::NotRegular);
    return {};
}

} // namespace contour::cli
