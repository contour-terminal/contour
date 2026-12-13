// SPDX-License-Identifier: Apache-2.0
//
// How a window of this machine proves it may answer a daemon extension's question: from the key file the
// daemon kept for its run, read as each hello arrives. The files are in memory.
#include <contour/remote/LocalConsentProver.hpp>

#include <core/Utf8Path.hpp>
#include <core/log/LogSink.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string_view>

#include <vthost/DaemonConsentKey.hpp>
#include <vthost/testing/CountingRandom.hpp>
#include <vthost/testing/MemoryConsentKeyFiles.hpp>

using contour::remote::makeLocalConsentProver;

namespace
{

/// @return The daemon's consent key directory.
[[nodiscard]] std::filesystem::path consentDirectory()
{
    return "/state/consent";
}

/// @return The daemon's socket.
[[nodiscard]] std::filesystem::path daemonSocket()
{
    return "/run/user/1000/contour/default";
}

/// @return A nonce a hello could carry.
[[nodiscard]] vthost::ConsentNonce nonceOf(std::byte fill)
{
    auto nonce = vthost::ConsentNonce {};
    nonce.fill(fill);
    return nonce;
}

} // namespace

TEST_CASE("LocalConsentProver: the key of the run a hello names proves the window", "[remote][consent]")
{
    auto files = vthost::testing::MemoryConsentKeyFiles {};
    auto random = vthost::testing::CountingRandom {};
    auto const made = vthost::createDaemonConsentKey(files, random, consentDirectory(), daemonSocket(), 7);
    REQUIRE(made.has_value());
    auto const prover = makeLocalConsentProver(files, consentDirectory(), daemonSocket());

    auto const nonce = nonceOf(std::byte { 0x5a });
    auto const proof = prover(7, nonce);
    REQUIRE(proof.has_value());
    auto const context =
        vthost::ConsentContext { .daemonInstance = 7, .socket = core::pathToUtf8(daemonSocket()) };
    CHECK(*proof == vthost::consentProofOf(made->key, context, nonce));

    // Over another hello's nonce it is another proof: a replayed one proves nothing.
    CHECK(*prover(7, nonceOf(std::byte { 0x5b })) != *proof);
}

TEST_CASE("LocalConsentProver: a key that cannot be read leaves the window asked nothing, and says why",
          "[remote][consent]")
{
    auto capture = core::log::ScopedCapture { "error" };
    auto files = vthost::testing::MemoryConsentKeyFiles {};
    auto random = vthost::testing::CountingRandom {};
    REQUIRE(vthost::createDaemonConsentKey(files, random, consentDirectory(), daemonSocket(), 7).has_value());

    SECTION("a run that kept none: a daemon restarted since")
    {
        CHECK_FALSE(
            makeLocalConsentProver(files, consentDirectory(), daemonSocket())(8, nonceOf(std::byte { 1 }))
                .has_value());
    }
    SECTION("another daemon's socket")
    {
        auto const other = std::filesystem::path { "/run/user/1000/contour/work" };
        CHECK_FALSE(makeLocalConsentProver(files, consentDirectory(), other)(7, nonceOf(std::byte { 1 }))
                        .has_value());
    }
    SECTION("a directory with no key at all")
    {
        auto const empty = vthost::testing::MemoryConsentKeyFiles {};
        CHECK_FALSE(
            makeLocalConsentProver(empty, consentDirectory(), daemonSocket())(7, nonceOf(std::byte { 1 }))
                .has_value());
    }
    CHECK(capture.text().contains("this window is asked no daemon extension's question"));
}
