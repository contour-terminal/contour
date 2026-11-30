// SPDX-License-Identifier: Apache-2.0
//
// The default backend where extensions run out of process (CONTOUR_EXTENSION_HOST): the remote backend, over
// extension host processes of the helper installed beside this program. Compiled into
// vtextension_out_of_process only, which links no engine: the engine runs in the helper.
#include <vtextension/wasm/DefaultBackend.hpp>

#include <vtpty/ExecutablePath.hpp>

#include <core/Utf8Path.hpp>
#include <core/log/LogStore.hpp>
#include <core/platform/NativeFileSystem.hpp>

#include <expected>
#include <filesystem>
#include <memory>
#include <utility>

#include <vtextension/wasm/remote/CacheDirectory.hpp>
#include <vtextension/wasm/remote/CompileCache.hpp>
#include <vtextension/wasm/remote/HostRefusals.hpp>
#include <vtextension/wasm/remote/RemoteBackend.hpp>
#include <vtextension/wasm/remote/process/HelperLocation.hpp>
#include <vtextension/wasm/remote/process/HostComposition.hpp>

namespace vtextension::wasm
{

namespace
{
    /// Debug notes about the cache of compiled extensions; off unless asked for. A cache that cannot be used
    /// costs a compile per load, and nothing else: no error.
    auto const compileCacheLog = core::log::Category(
        "vtextension.compile-cache", "Logs why the cache of compiled extensions could not be used.");

    /// @return The extension host installed beside this program; or why there is none.
    [[nodiscard]] std::expected<std::filesystem::path, remote::process::HelperLocationError> installedHelper()
    {
        auto const self = vtpty::currentExecutablePath();
        if (!self)
            return std::unexpected(remote::process::HelperLocationError::NotFound);
        auto const fileSystem = core::platform::NativeFileSystem {};
        return remote::process::locateExtensionHost(
            *self, [&](std::filesystem::path const& path) { return fileSystem.isExecutableFile(path); });
    }
} // namespace

std::unique_ptr<IWasmBackend> makeDefaultBackend(BackendConfig config)
{
    // A connector of the caller's starts the hosts: no helper to look for, and no composition to share.
    if (config.connector)
        return remote::makeRemoteBackend(remote::makeRemoteKindState(), std::move(config));
    return remote::process::makeProcessBackend(std::move(config), installedHelper(), remote::logWriter());
}

std::shared_ptr<remote::ICompileCache> makeCompileCache(core::Environment const& env)
{
    auto directory = remote::compileCacheDirectory(env);
    if (!directory)
        return nullptr;
    auto const where = core::pathToUtf8(*directory);
    auto store =
        remote::makeNativeArtifactStore(core::platform::NativeFileSystem::instance(), *std::move(directory));
    return remote::makeCompileCache(remote::makeReportingArtifactStore(std::move(store), [where] {
        compileCacheLog()("The cache of compiled extensions in {} could not be read or written; extensions "
                          "are compiled as they load.",
                          where);
    }));
}

} // namespace vtextension::wasm
