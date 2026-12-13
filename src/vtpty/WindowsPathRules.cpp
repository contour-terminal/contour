// SPDX-License-Identifier: Apache-2.0
#include <vtpty/WindowsPathRules.hpp>

#include <crispy/ASCII.hpp>

#include <core/fs/PathPolicy.hpp>

#include <algorithm>
#include <array>
#include <functional>
#include <string>
#include <string_view>

namespace vtpty
{

namespace
{
    /// The name rules Win32 applies: the device names it reserves (their stems), the characters a name may
    /// not hold, and the separators that split a path into names.
    [[nodiscard]] core::fs::PathPolicy const& win32Policy() noexcept
    {
        return core::fs::windowsPathPolicy();
    }

    /// The verbatim prefix of a DOS path, and of a UNC one.
    constexpr auto VerbatimPrefix = std::string_view { R"(\\?\)" };
    constexpr auto VerbatimUncPrefix = std::string_view { R"(\\?\UNC\)" };
    constexpr auto DevicePrefix = std::string_view { R"(\\.\)" };
    constexpr auto UncPrefix = std::string_view { R"(\\)" };

    /// Whether @p stem is one of the reserved device names, compared ASCII-case-insensitively.
    [[nodiscard]] bool isReservedStem(std::string_view stem) noexcept
    {
        return std::ranges::any_of(win32Policy().reservedNames, [stem](std::string_view row) {
            return crispy::ascii::equalsIgnoringCase(stem, row);
        });
    }
} // namespace

bool isPlainWindowsName(std::string_view name) noexcept
{
    if (name.empty() || name == "." || name == "..")
        return false;
    if (std::ranges::any_of(name, [](char c) {
            return c == '\0' || win32Policy().forbiddenCharacters.contains(c)
                   || win32Policy().separators.contains(c);
        }))
        return false;
    if (name.back() == '.' || name.back() == ' ')
        return false;

    // The stem Win32 matches against the device names: up to the first dot, without trailing spaces.
    auto stem = name.substr(0, name.find('.'));
    auto const lastNonSpace = stem.find_last_not_of(' ');
    stem = (lastNonSpace == std::string_view::npos) ? std::string_view {} : stem.substr(0, lastNonSpace + 1);
    return !isReservedStem(stem);
}

std::string dosPathOf(std::string_view finalPath)
{
    if (finalPath.starts_with(VerbatimUncPrefix))
        return std::string(UncPrefix) + std::string(finalPath.substr(VerbatimUncPrefix.size()));
    if (finalPath.starts_with(VerbatimPrefix))
        return std::string(finalPath.substr(VerbatimPrefix.size()));
    return std::string(finalPath);
}

std::string verbatimPathOf(std::string_view fullPath)
{
    if (fullPath.starts_with(VerbatimPrefix) || fullPath.starts_with(DevicePrefix))
        return std::string(fullPath);
    if (fullPath.starts_with(UncPrefix))
        return std::string(VerbatimUncPrefix) + std::string(fullPath.substr(UncPrefix.size()));
    return std::string(VerbatimPrefix) + std::string(fullPath);
}

bool isFileSystemPath(std::string_view fullPath) noexcept
{
    if (fullPath.starts_with(DevicePrefix))
        return false;
    if (fullPath.starts_with(VerbatimUncPrefix))
        return true;
    if (!fullPath.starts_with(VerbatimPrefix))
        return true;
    // `\\?\X:\`: a drive letter, a colon and the root. `\\?\X:` alone is the volume, not its root.
    auto const rest = fullPath.substr(VerbatimPrefix.size());
    return rest.size() >= 3 && crispy::ascii::isLetter(rest[0]) && rest[1] == ':' && rest[2] == '\\';
}

} // namespace vtpty
