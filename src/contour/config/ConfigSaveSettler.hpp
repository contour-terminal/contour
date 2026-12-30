// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Decides when a changed configuration is ready to be loaded: not while an editor is still saving it.

#include <core/platform/FileSystem.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace contour::config
{

/// What the files of a configuration hold, by path: contour.yml and the side files Settings owns. A side
/// file that is there and cannot be read holds nothing.
///
/// layouts.yml is not among them: SaveLayout writes it, and saving a layout is no reason to reload.
using ConfigFileContents = std::map<std::filesystem::path, std::optional<std::string>>;

/// Reads the files of a configuration.
/// @param fileSystem Where they are.
/// @param configFile The path of contour.yml.
/// @return What they hold; nothing while contour.yml is not there or cannot be read, as in the moment an
///         editor replaces it.
[[nodiscard]] std::optional<ConfigFileContents> readConfigFiles(core::platform::FileSystem const& fileSystem,
                                                                std::filesystem::path const& configFile);

/// The paths to watch for a change of a configuration: its files, and the directories they are in, which
/// tell of a file that is new or was replaced.
/// @param fileSystem Where they are.
/// @param configFile The path of contour.yml.
/// @return Those that exist.
[[nodiscard]] std::vector<std::filesystem::path> configPathsToWatch(
    core::platform::FileSystem const& fileSystem, std::filesystem::path const& configFile);

/// What to do after a look at the configuration's files.
enum class ConfigSaveStep : uint8_t
{
    Rest = 0,  ///< Nothing to load: wait for the next change.
    LookAgain, ///< A save may be under way: look again shortly.
    TryLoad,   ///< Load it. A failure may be a save still under way: say nothing, and look again.
    Load,      ///< Load it. The files have been left like this, so a failure is worth telling.
};

/// Tells a finished save from one under way, from looks at the files at a steady interval.
///
/// Editors save in several writes, or move the old file away and write a new one, so a look may find half a
/// file, an empty one or none. Files count as saved once two looks in a row find the same; an empty
/// contour.yml, and one that did not load, only once they stay so for PatientLooks. A missing contour.yml is
/// never loaded, because loading would create the default one in its place.
class ConfigSaveSettler
{
  public:
    /// How many further looks must find a doubtful file unchanged before it is taken for what was meant.
    static constexpr auto PatientLooks = 10;

    /// @param configFile The path of contour.yml.
    /// @param loaded What the files held when the configuration in use was loaded.
    ConfigSaveSettler(std::filesystem::path configFile, std::optional<ConfigFileContents> loaded);

    /// Notes that the files were loaded, or refused for good: only a change from here on is news.
    /// @param contents What they held.
    void noteLoaded(std::optional<ConfigFileContents> contents);

    /// Takes one look into account.
    /// @param seen What the files hold now.
    /// @return What to do.
    [[nodiscard]] ConfigSaveStep look(std::optional<ConfigFileContents> seen);

  private:
    /// A change that is not loaded yet.
    struct Pending
    {
        std::optional<ConfigFileContents> contents; ///< What the last look found.
        int unchangedLooks = 0;                     ///< How many looks since found the same.
    };

    /// @param contents What the files hold.
    /// @return Whether contour.yml is there and holds something.
    [[nodiscard]] bool hasMainText(std::optional<ConfigFileContents> const& contents) const;

    std::filesystem::path _configFile;
    std::optional<ConfigFileContents> _loaded;
    std::optional<Pending> _pending;
};

} // namespace contour::config
