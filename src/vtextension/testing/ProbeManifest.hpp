// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>

#include <vtextension/Manifest.hpp>

namespace vtextension::testing
{

/// @return The text of the daemon probe's manifest, from the conformance corpus
///         (`VTEXTENSION_MANIFEST_CORPUS_DIR`, defined for vtextension_test only); the case fails without it.
[[nodiscard]] inline std::string probeManifestText()
{
    auto file = std::ifstream(std::filesystem::path { VTEXTENSION_MANIFEST_CORPUS_DIR } / "valid"
                                  / "daemon-probe.manifest",
                              std::ios::binary);
    REQUIRE(file);
    auto text = std::ostringstream {};
    text << file.rdbuf();
    return std::move(text).str();
}

/// @return The daemon probe's manifest, parsed from the conformance corpus; the case fails if it does not
/// parse.
[[nodiscard]] inline Manifest probeManifest()
{
    auto manifest = parseManifestText(probeManifestText());
    REQUIRE(manifest.has_value());
    return std::move(*manifest);
}

} // namespace vtextension::testing
