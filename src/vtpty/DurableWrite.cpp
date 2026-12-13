// SPDX-License-Identifier: Apache-2.0
#include <vtpty/DurableWrite.hpp>

#include <tuple>

namespace vtpty
{

std::expected<void, std::string> writeFileDurably(core::platform::FileSystem const& fileSystem,
                                                  std::filesystem::path const& path,
                                                  std::string_view content)
{
    auto temporaryName = std::filesystem::path { "." };
    temporaryName += path.filename();
    temporaryName += ".tmp";
    return writeFileDurably(fileSystem, path, path.parent_path() / temporaryName, content);
}

std::expected<void, std::string> writeFileDurably(core::platform::FileSystem const& fileSystem,
                                                  std::filesystem::path const& path,
                                                  std::filesystem::path const& temporary,
                                                  std::string_view content)
{
    auto const directory = path.parent_path();

    if (auto const created = fileSystem.createDirectories(directory); !created)
        return created;

    // What a crash left there would make the exclusive create below fail on every later save.
    std::ignore = fileSystem.remove(temporary);
    auto const written = fileSystem.createNewFile(temporary)
                             .and_then([&] { return fileSystem.writeFile(temporary, content); })
                             .and_then([&] { return fileSystem.syncFile(temporary); })
                             .and_then([&] { return fileSystem.replaceFile(temporary, path); })
                             .and_then([&] { return fileSystem.syncDirectory(directory); });
    if (!written)
        std::ignore = fileSystem.remove(temporary);
    return written;
}

} // namespace vtpty
