// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Whether a profile of contour.yml is still the one Contour generated there, or the user's own.

#include <contour/config/ConfigFwd.hpp>
#include <contour/config/DefaultsEdition.hpp>

#include <yaml-cpp/yaml.h>

#include <string_view>

namespace contour::config
{

/// The profile a generated contour.yml defines, the only one.
inline constexpr std::string_view GeneratedProfileName = "main";

/// Tells a profile Contour generated from one the user wrote or changed.
///
/// Generated is one that is named GeneratedProfileName, has the sections every generated profile has, and
/// states nothing but values one release of Contour generated together: this one, or an earlier one whose
/// defaults have changed since. Values are compared as parsed, so comments, layout and letter case do not
/// count. A key that is missing is one a later release added. Anything uncertain is hand-maintained.
/// @param name       The profile's name.
/// @param stated     Its body, as contour.yml states it.
/// @param loaded     The profile the loader read from that body.
/// @param writtenFor The edition contour.yml itself states; Classic when it states none.
/// @return SettingsOrigin::Generated or SettingsOrigin::MainConfig.
[[nodiscard]] SettingsOrigin statedProfileOrigin(std::string_view name,
                                                 YAML::Node const& stated,
                                                 TerminalProfile const& loaded,
                                                 DefaultsEdition writtenFor);

} // namespace contour::config
