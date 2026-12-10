// SPDX-License-Identifier: Apache-2.0
#include <contour/Logging.hpp>
#include <contour/remote/LocalConsentProver.hpp>

#include <core/ConstantTime.hpp>
#include <core/Utf8Path.hpp>

#include <cstdint>
#include <optional>
#include <utility>

namespace contour::remote
{

vthost::ConsentProver makeLocalConsentProver(vthost::IConsentKeyFiles const& files,
                                             std::filesystem::path directory,
                                             std::filesystem::path socket)
{
    return [&files, directory = std::move(directory), socket = std::move(socket)](
               uint64_t daemonInstance,
               vthost::ConsentNonce const& nonce) -> std::optional<vthost::ConsentProofMac> {
        auto key = vthost::readDaemonConsentKey(files, directory, socket, daemonInstance);
        if (!key)
        {
            errorLog()("attach: {}; this window is asked no daemon extension's question", key.error());
            return std::nullopt;
        }
        auto const proof = vthost::consentProofOf(
            *key,
            vthost::ConsentContext { .daemonInstance = daemonInstance, .socket = core::pathToUtf8(socket) },
            nonce);
        // Read again for every hello: the key is not kept past the proof it makes.
        core::secureZero(*key);
        return proof;
    };
}

} // namespace contour::remote
