// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <core/platform/FileSystem.hpp>

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace vtpty
{

/// Replaces @p path with @p content durably, through @p fileSystem: the content survives a crash or a
/// power loss, and a reader sees either the old file or the new one, never a mix.
///
/// The sequence core::platform::FileSystem documents under "Durability": create the parent directory,
/// drop a temporary `.<name>.tmp` a crash left behind, create the temporary exclusively (so a link
/// planted there is not followed), write it, sync it, replace @p path with it, and sync the directory.
/// The temporary is removed on every failure, so a refused write leaves the old file and nothing else.
///
/// @param fileSystem The file system @p path lives on.
/// @param path       The file to replace. Its parent directory is created if missing.
/// @param content    The bytes to write.
/// @return Nothing on success, or the file system's reason the write failed.
[[nodiscard]] std::expected<void, std::string> writeFileDurably(core::platform::FileSystem const& fileSystem,
                                                                std::filesystem::path const& path,
                                                                std::string_view content);

/// As above, through the temporary @p temporary, for a file whose temporary has a name of its own.
/// @param fileSystem The file system @p path lives on.
/// @param path       The file to replace. Its parent directory is created if missing.
/// @param temporary  The temporary: a sibling of @p path that nothing else uses.
/// @param content    The bytes to write.
/// @return Nothing on success, or the file system's reason the write failed.
[[nodiscard]] std::expected<void, std::string> writeFileDurably(core::platform::FileSystem const& fileSystem,
                                                                std::filesystem::path const& path,
                                                                std::filesystem::path const& temporary,
                                                                std::string_view content);

} // namespace vtpty
