// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/ConfigReloadPoller.hpp>

#include <core/Utf8Path.hpp>
#include <core/log/LogStore.hpp>

#include <vthost/Logging.hpp>

namespace contour::cli
{

std::optional<ConfigReloadPoller::FileTimes> ConfigReloadPoller::fileTimes() const
{
    auto const mainTime = _fileSystem.lastWriteTime(_configFile);
    if (!mainTime)
        return std::nullopt;
    auto times = FileTimes { { _configFile, *mainTime } };
    auto const profiles = _configFile.parent_path() / "profiles";
    if (!_fileSystem.isDirectory(profiles))
        return times;
    auto const entries = _fileSystem.listDirectory(profiles);
    if (!entries)
        return std::nullopt;
    for (auto const& entry: *entries)
    {
        if (!entry.isRegularFile || entry.path.extension() != ".yml")
            continue;
        auto const time = _fileSystem.lastWriteTime(entry.path);
        if (!time)
            return std::nullopt;
        times.emplace(entry.path, *time);
    }
    return times;
}

ConfigReloadPoller::ConfigReloadPoller(core::platform::FileSystem const& fileSystem,
                                       std::filesystem::path configFile,
                                       Loader load):
    _fileSystem { fileSystem },
    _configFile { std::move(configFile) },
    _load { std::move(load) },
    _lastSeen { fileTimes() }
{
}

std::pair<ReloadOutcome, std::shared_ptr<vthost::ProfileCatalog const>> ConfigReloadPoller::poll()
{
    // A file that vanished mid-save is not a change to load; its reappearance is.
    auto seen = fileTimes();
    if (!seen || seen == _lastSeen)
        return { ReloadOutcome::Unchanged, nullptr };
    _lastSeen = std::move(seen);
    auto loaded = _load();
    if (!loaded)
    {
        errorLog()("{}: not reloaded, keeping the running configuration: {}",
                   core::pathToUtf8(_configFile),
                   loaded.error());
        return { ReloadOutcome::Failed, nullptr };
    }
    vthost::daemonLog()("{}: configuration reloaded", core::pathToUtf8(_configFile));
    return { ReloadOutcome::Reloaded, *std::move(loaded) };
}

} // namespace contour::cli
