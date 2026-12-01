// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Where the parent keeps the code its extension hosts compiled (@see CompileCache.hpp): a per-user cache
/// directory by the platform's conventions, which the GUI and the daemon share. Modelled on
/// `src/vthost/StatePath.hpp`, which vtextension does not link.

#include <core/Environment.hpp>
#include <core/Utf8Path.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace vtextension::wasm::remote
{

/// Whose conventions the cache directory is derived by.
///
/// A value rather than an `#if`, so every platform's rule is decided by portable code and tested on every
/// host. NativeCachePlatform is the one place the build's own platform enters.
enum class CachePlatform : uint8_t
{
    Posix = 0, ///< Linux, macOS, the BSDs: the XDG Base Directory rule, then the home directory.
    Windows,   ///< The local application data folder.
};

/// The platform this build runs on.
#ifdef _WIN32
inline constexpr CachePlatform NativeCachePlatform = CachePlatform::Windows;
#else
inline constexpr CachePlatform NativeCachePlatform = CachePlatform::Posix;
#endif

/// The environment values the cache directory is derived from.
///
/// Every field defaults, so a call site names only what it varies. The values are views: the caller owns
/// the strings for as long as the call lasts.
struct CacheDirectoryInputs
{
    /// Whose conventions apply.
    CachePlatform platform = NativeCachePlatform;

    /// The value of `$XDG_CACHE_HOME`, if set. Honoured on every POSIX system, macOS included. Under
    /// Flatpak it names the application's own `~/.var/app/<id>/cache`, so a sandboxed Contour keeps
    /// its own cache.
    std::optional<std::string_view> xdgCacheHome {};

    /// The value of `%LOCALAPPDATA%`, if set. Windows only.
    std::optional<std::string_view> localAppData {};

    /// The user's home directory (`$HOME`), or empty when unknown. POSIX only.
    std::string_view home {};
};

/// Whether @p path is absolute by @p platform's rule, whatever the host's is.
///
/// Judged from the text rather than by std::filesystem::path::is_absolute(), which applies the host's rule.
/// @param platform The platform whose rule applies.
/// @param path The path, as an environment variable spells it.
/// @return For POSIX, whether it starts with `/`; for Windows, whether it starts with a drive and a
///         separator (`X:\` or `X:/`) or with `\\` (a UNC or device path).
[[nodiscard]] constexpr bool isAbsoluteCachePath(CachePlatform platform, std::string_view path) noexcept
{
    if (platform == CachePlatform::Posix)
        return path.starts_with('/');
    auto const isSeparator = [](char ch) {
        return ch == '\\' || ch == '/';
    };
    auto const isLetter = [](char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
    };
    if (path.starts_with(R"(\\)"))
        return true;
    return path.size() >= 3 && isLetter(path[0]) && path[1] == ':' && isSeparator(path[2]);
}

/// The directory the compile cache lives in (D113).
///
/// In order:
///  1. POSIX: `<$XDG_CACHE_HOME>/contour/extension-host`, if it is set and absolute (the XDG Base
///     Directory specification tells a relative value to be ignored);
///  2. POSIX: `<$HOME>/.cache/contour/extension-host`, if the home directory is absolute;
///  3. Windows: `<%LOCALAPPDATA%>\contour\cache\extension-host`, if it is absolute.
///
/// There is no temporary-directory fallback: the temp directory is shared by every local user, any of
/// whom could plant entries there. No private directory means no cache.
///
/// Pure: the directory is neither created nor checked here.
/// @param inputs What the directory is derived from.
/// @return The cache directory, or none when no input names a private one.
[[nodiscard]] inline std::optional<std::filesystem::path> compileCacheDirectory(
    CacheDirectoryInputs const& inputs)
{
    auto const usable = [&](std::optional<std::string_view> value) {
        return value && isAbsoluteCachePath(inputs.platform, *value);
    };
    // A value that is not UTF-8 (Windows) names no directory this process could spell back.
    auto const under = [](std::string_view base,
                          std::filesystem::path const& relative) -> std::optional<std::filesystem::path> {
        auto path = core::pathFromUtf8(base);
        if (!path)
            return std::nullopt;
        return *path / relative;
    };

    if (inputs.platform == CachePlatform::Windows)
    {
        if (usable(inputs.localAppData))
            return under(*inputs.localAppData,
                         std::filesystem::path { "contour" } / "cache" / "extension-host");
        return std::nullopt;
    }
    if (usable(inputs.xdgCacheHome))
        return under(*inputs.xdgCacheHome, std::filesystem::path { "contour" } / "extension-host");
    if (usable(inputs.home))
        return under(inputs.home, std::filesystem::path { ".cache" } / "contour" / "extension-host");
    return std::nullopt;
}

/// The directory the compile cache lives in, by this build's platform's conventions: compileCacheDirectory()
/// of what @p env holds.
/// @param env The environment to read `$XDG_CACHE_HOME`, `$HOME` and `%LOCALAPPDATA%` from.
/// @return The cache directory, or none when no variable names a private one.
[[nodiscard]] inline std::optional<std::filesystem::path> compileCacheDirectory(core::Environment const& env)
{
    auto const xdgCacheHome = env.get("XDG_CACHE_HOME");
    auto const localAppData = env.get("LOCALAPPDATA");
    auto const home = env.get("HOME").value_or(std::string {});
    auto const asView = [](std::string const& value) {
        return std::string_view { value };
    };
    return compileCacheDirectory(CacheDirectoryInputs { .platform = NativeCachePlatform,
                                                        .xdgCacheHome = xdgCacheHome.transform(asView),
                                                        .localAppData = localAppData.transform(asView),
                                                        .home = home });
}

} // namespace vtextension::wasm::remote
