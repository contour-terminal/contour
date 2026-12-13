// SPDX-License-Identifier: Apache-2.0
//
// The contract, through the protocol, on the WAMR engine an extension host process drives: the remote backend
// over hosts serving in this process. The whole of vtextension_remote_wamr_test, which links no other engine:
// vtextension_remote_test runs the same composition on Wasmtime's.
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <memory>
#include <optional>
#include <variant>

#include <vtextension/wasm/BackendConfig.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>
#include <vtextension/wasm/host/HostServer.hpp>
#include <vtextension/wasm/host/InProcessHost.hpp>
#include <vtextension/wasm/remote/RemoteBackend.hpp>
#include <vtextension/wasm/remote/RemoteKindState.hpp>
#include <vtextension/wasm/remote/proto/Pdu.hpp>
#include <vtextension/wasm/remote/testing/RecordingCompileCache.hpp>
#include <vtextension/wasm/remote/transport/PduStream.hpp>
#include <vtextension/wasm/testing/BackendContract.hpp>
#include <vtextension/wasm/wamr/WamrEngine.hpp>

namespace
{

/// The kind every remote backend of this binary shares, as a program composes one.
[[nodiscard]] std::shared_ptr<vtextension::wasm::remote::RemoteKindState> const& sharedKind()
{
    static auto const kind = vtextension::wasm::remote::makeRemoteKindState();
    return kind;
}

/// Hosts in this process on the WAMR engine, whose memory is copied to the parent.
struct RemoteWamrTraits
{
    [[nodiscard]] static std::unique_ptr<vtextension::wasm::IWasmBackend> make()
    {
        using namespace vtextension::wasm;
        return remote::makeRemoteBackend(
            sharedKind(),
            BackendConfig {
                .timeouts = {},
                .connector = std::make_shared<host::InProcessHostConnector>(
                    [] { return wamr::makeWamrEngine().value_or(nullptr); }, host::HostServerConfig {}),
                .lockdown = LockdownRequirement::AcceptUnsandboxed,
                .compileCache = nullptr });
    }

#ifdef _WIN32
    /// What fd_read answers for an empty buffer (@see everyAllowedWasiFunctionWorks).
    static constexpr auto EmptyReadErrno = vtextension::wasm::wasi::Errno::Inval;
#endif
};

} // namespace

CONTOUR_WASM_BACKEND_CONTRACT(RemoteWamrTraits)

TEST_CASE("HostServer.anInterpretingEngineSaysNoFingerprint", "[vtextension][host]")
{
    // WAMR keeps no compiled code: its runtime states no fingerprint, and so the parent caches nothing for
    // it.
    using namespace vtextension::wasm;
    namespace contract = testing::contract;
    auto connector = host::InProcessHostConnector { [] { return wamr::makeWamrEngine().value_or(nullptr); },
                                                    host::HostServerConfig {} };
    auto connection = connector.connect();
    REQUIRE(connection.has_value());
    auto control = remote::transport::PduStream { std::move(connection->control),
                                                  remote::proto::ChannelKind::Control,
                                                  remote::proto::Direction::ToParent,
                                                  remote::proto::PduLimits {} };
    auto const hello = control.receive();
    REQUIRE(hello.has_value());
    REQUIRE(std::holds_alternative<remote::proto::Hello>(*hello));

    REQUIRE(control
                .send(remote::proto::CreateRuntime { .runtimeId = 1,
                                                     .memoryBytes = contract::Limits.memoryBytes,
                                                     .stackBytes = contract::Limits.stackBytes,
                                                     .functions = {} })
                .has_value());
    auto const reply = control.receive();
    REQUIRE(reply.has_value());
    auto const* const created = std::get_if<remote::proto::RuntimeCreated>(&*reply);
    REQUIRE(created != nullptr);
    CHECK(created->runtimeId == 1);
    CHECK_FALSE(created->error.has_value());
    CHECK(created->artifactFingerprint.empty());
}

TEST_CASE("RemoteBackend.noFingerprintNoCache", "[vtextension][remote][compile-cache]")
{
    // WAMR's runtime states no fingerprint: loads, a respawn's included, never consult the cache.
    using namespace vtextension::wasm;
    namespace contract = testing::contract;
    auto const cache = std::make_shared<remote::testing::RecordingCompileCache>();
    auto const connector = std::make_shared<host::InProcessHostConnector>(
        [] { return wamr::makeWamrEngine().value_or(nullptr); }, host::HostServerConfig {});
    auto const backend =
        remote::makeRemoteBackend(sharedKind(),
                                  BackendConfig { .timeouts = {},
                                                  .connector = connector,
                                                  .lockdown = LockdownRequirement::AcceptUnsandboxed,
                                                  .compileCache = cache });
    auto const runtime = contract::createRuntime(*backend);
    auto const guard = contract::enterThread(*backend);
    auto const module = contract::load(*runtime, contract::InstanceModule);
    auto context = contract::RecordingHostContext {};
    auto const dead = contract::instantiate(*module, context);
    REQUIRE(connector->terminateAll() == 1);
    auto argv = std::array<uint32_t, 2> { 2, 3 };
    REQUIRE(dead->call(contract::functionOf(*dead, "add"), argv).error() == CallFailure::HostCrashed);

    auto const respawned = contract::instantiate(*module, context);
    argv = { 2, 3 };
    REQUIRE(respawned->call(contract::functionOf(*respawned, "add"), argv).has_value());
    CHECK(argv[0] == 5);
    CHECK(connector->connects() == 2);
    CHECK(cache->calls().empty());
}
