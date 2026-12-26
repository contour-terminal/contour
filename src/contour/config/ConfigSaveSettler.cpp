// SPDX-License-Identifier: Apache-2.0
#include <contour/config/ConfigSaveSettler.hpp>
#include <contour/config/GuiConfigStore.hpp>

#include <cstddef>
#include <ranges>
#include <string_view>
#include <utility>

namespace contour::config
{

namespace
{
    /// Every kind of side file, in enumerator order.
    constexpr auto SideFileKinds =
        std::views::iota(size_t { 0 }, SideFileKindCount)
        | std::views::transform([](size_t index) { return static_cast<SideFileKind>(index); });

    /// @param store The side files.
    /// @param kind The kind to list.
    /// @return Those that exist; none when they cannot be listed.
    [[nodiscard]] std::vector<SideFile> existingSideFiles(GuiConfigStore const& store, SideFileKind kind)
    {
        return store.list(kind).value_or(std::vector<SideFile> {});
    }
} // namespace

std::optional<ConfigFileContents> readConfigFiles(core::platform::FileSystem const& fileSystem,
                                                  std::filesystem::path const& configFile)
{
    if (!fileSystem.isRegularFile(configFile))
        return std::nullopt;
    auto mainText = fileSystem.readFile(configFile);
    if (!mainText)
        return std::nullopt;

    auto contents = ConfigFileContents {};
    contents.emplace(configFile, *std::move(mainText));
    auto const directory = configFile.parent_path();
    auto const store = FileGuiConfigStore { fileSystem, directory };
    for (auto const kind: SideFileKinds)
        for (auto const& file: existingSideFiles(store, kind))
            contents.emplace(directory / relativePathOf(file),
                             store.read(file).value_or(std::optional<std::string> {}));
    return contents;
}

std::vector<std::filesystem::path> configPathsToWatch(core::platform::FileSystem const& fileSystem,
                                                      std::filesystem::path const& configFile)
{
    auto paths = std::vector<std::filesystem::path> {};
    auto const directory = configFile.parent_path();
    if (fileSystem.isDirectory(directory))
        paths.push_back(directory);
    if (fileSystem.isRegularFile(configFile))
        paths.push_back(configFile);

    auto const store = FileGuiConfigStore { fileSystem, directory };
    for (auto const kind: SideFileKinds)
    {
        if (auto const kindDirectory = sideFileDirectoryOf(kind);
            !kindDirectory.empty() && fileSystem.isDirectory(directory / kindDirectory))
            paths.push_back(directory / kindDirectory);
        for (auto const& file: existingSideFiles(store, kind))
            paths.push_back(directory / relativePathOf(file));
    }
    return paths;
}

ConfigSaveSettler::ConfigSaveSettler(std::filesystem::path configFile,
                                     std::optional<ConfigFileContents> loaded):
    _configFile { std::move(configFile) }, _loaded { std::move(loaded) }, _pending {}
{
}

void ConfigSaveSettler::noteLoaded(std::optional<ConfigFileContents> contents)
{
    _loaded = std::move(contents);
    _pending.reset();
}

ConfigSaveStep ConfigSaveSettler::look(std::optional<ConfigFileContents> seen)
{
    if (seen == _loaded)
    {
        _pending.reset();
        return ConfigSaveStep::Rest;
    }
    if (!_pending || _pending->contents != seen)
    {
        _pending = Pending { .contents = std::move(seen), .unchangedLooks = 0 };
        return ConfigSaveStep::LookAgain;
    }

    ++_pending->unchangedLooks;
    if (_pending->unchangedLooks >= PatientLooks)
    {
        if (_pending->contents)
            return ConfigSaveStep::Load;
        // Gone for good, as far as one can tell. Its return is a change, which starts over.
        _pending.reset();
        return ConfigSaveStep::Rest;
    }
    return _pending->unchangedLooks == 1 && hasMainText(_pending->contents) ? ConfigSaveStep::TryLoad
                                                                            : ConfigSaveStep::LookAgain;
}

bool ConfigSaveSettler::hasMainText(std::optional<ConfigFileContents> const& contents) const
{
    if (!contents)
        return false;
    auto const found = contents->find(_configFile);
    return found != contents->end() && found->second
           && found->second->find_first_not_of(std::string_view { " \t\r\n" }) != std::string::npos;
}

} // namespace contour::config
