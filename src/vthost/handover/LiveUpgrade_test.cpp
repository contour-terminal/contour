// SPDX-License-Identifier: Apache-2.0
#include <catch2/catch_test_macros.hpp>

#ifndef _WIN32
    #include <vtpty/DirectoryHandle.hpp>
    #include <vtpty/Process.hpp>
    #include <vtpty/ProcessPlacement.hpp>
    #include <vtpty/test/ProcessTesting.hpp>

    #include <core/log/LogSink.hpp>
    #include <core/net/Sockets.hpp>
    #include <core/testing/ScopedTempDir.hpp>

    #include <sys/socket.h>
    #include <sys/un.h>

    #include <algorithm>
    #include <chrono>
    #include <csignal>
    #include <cstddef>
    #include <cstring>
    #include <exception>
    #include <expected>
    #include <filesystem>
    #include <format>
    #include <functional>
    #include <map>
    #include <memory>
    #include <new>
    #include <optional>
    #include <ranges>
    #include <set>
    #include <stdexcept>
    #include <string>
    #include <string_view>
    #include <thread>
    #include <tuple>
    #include <utility>
    #include <variant>
    #include <vector>

    #include <unistd.h>

    #include <vthost/ConnectionAcceptor.hpp>
    #include <vthost/DaemonBinary.hpp>
    #include <vthost/DaemonImage.hpp>
    #include <vthost/LoopDrain.hpp>
    #include <vthost/OwnedPaneStore.hpp>
    #include <vthost/OwnedPanes.hpp>
    #include <vthost/SessionHost.hpp>
    #include <vthost/handover/HandoverCodec.hpp>
    #include <vthost/handover/HandoverRestore.hpp>
    #include <vthost/handover/HandoverToken.hpp>
    #include <vthost/handover/LiveUpgrade.hpp>
    #include <vthost/handover/Readiness.hpp>
    #include <vthost/keeper/Messages.hpp>
    #include <vthost/keeperlink/KeeperChannel.hpp>
    #include <vthost/keeperlink/KeeperChild.hpp>
    #include <vthost/keeperlink/KeeperLink.hpp>
    #include <vthost/keeperlink/KeeperPtyFactory.hpp>
    #include <vthost/keeperlink/UpgradeKeeperLink.hpp>
    #include <vthost/testing/FakeHandoverMemory.hpp>
    #include <vthost/testing/FakeImageLeases.hpp>
    #include <vthost/testing/FakeProcessImageReplacer.hpp>
    #include <vthost/testing/FakeReadinessProbe.hpp>
    #include <vthost/testing/HandoverTesting.hpp>
    #include <vthost/testing/KeeperFixture.hpp>
    #include <vthost/testing/LiveUpgradeTesting.hpp>
    #include <vthost/testing/ServedTesting.hpp>
    #include <vthost/testing/StagingFileSystem.hpp>
    #include <vthost/testing/TestHelpers.hpp>

using namespace vthost;
using namespace vthost::handover;
using namespace std::chrono_literals;
using vthost::testing::LiveHost;
using vthost::testing::readyTarget;
using vthost::testing::refusedWith;
using vthost::testing::releaseForAdoption;
using vtworkspace::SessionId;

namespace
{

/// Thrown from the fake replacer where the exec succeeds: it ends run() as the exec ends the old image.
struct ImageReplaced: std::exception
{
};

/// Counts the output bytes the sessions of a host read.
class ByteCounter final: public SessionStreamEvents
{
  public:
    [[nodiscard]] bool mirrorsScreens() const noexcept override { return false; }
    void sessionOutput(SessionId /*session*/, std::string const& bytes) override { count += bytes.size(); }

    std::size_t count = 0;
};

/// @return The echoing shell on a PTY of its own.
[[nodiscard]] std::unique_ptr<vtpty::Pty> catDevice(vtpty::PageSize size)
{
    return vthost::testing::shellProcess(size);
}

/// @return The descriptor the last argument names, `--handover=fd=N`.
[[nodiscard]] vtpty::CrossingHandle handoverFdOf(std::vector<std::string> const& argv)
{
    REQUIRE_FALSE(argv.empty());
    auto const fd = handoverTokenOf(argv.back()).and_then(parseHandoverDescriptor);
    REQUIRE(fd.has_value());
    return *fd;
}

/// @return A descriptor connected to the unix socket at @p path; the kernel completes the connect into the
///         listener's backlog whether or not anything accepts.
[[nodiscard]] int connectRaw(std::string const& path)
{
    auto const fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    auto address = sockaddr_un {};
    address.sun_family = AF_UNIX;
    REQUIRE(path.size() < sizeof(address.sun_path));
    std::memcpy(address.sun_path, path.data(), path.size());
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 0);
    return fd;
}

/// @return The pid of @p session's child.
[[nodiscard]] int64_t childOf(SessionHost& host, SessionId session)
{
    auto const* const process = host.hostedSession(session)->process();
    REQUIRE(process != nullptr);
    auto const child = process->crossing().child;
    REQUIRE(child.has_value());
    return child->pid;
}

/// A daemon about to be upgraded on POSIX: the shared bench, its handoff an exec that a fake stands in for.
struct Upgrade: vthost::testing::UpgradeBench
{
    /// @param devices The device of each session the host spawns.
    /// @param settings The sessions' terminal settings.
    /// @param config How the host is set up.
    explicit Upgrade(LiveHost::Devices devices = catDevice,
                     vtbackend::Settings settings = {},
                     SessionHostConfig config = LiveHost::sequentialIds()):
        UpgradeBench { std::move(devices), std::move(settings), std::move(config) }
    {
    }

    /// @return The orchestrator, over this daemon, with the default configuration.
    [[nodiscard]] LiveUpgrade orchestrator() { return UpgradeBench::orchestrator(handoff); }

    /// @return The orchestrator, over this daemon.
    [[nodiscard]] LiveUpgrade orchestrator(LiveUpgradeConfig config)
    {
        return UpgradeBench::orchestrator(std::move(config), handoff);
    }

    vthost::testing::FakeProcessImageReplacer replacer;
    vthost::testing::FakeHandoverMemory memory;
    ExecHandoff handoff { replacer, memory };
};

/// A daemon about to be upgraded behind a real PTY keeper, which the test plays the daemon of: every session
/// it spawns is the keeper's child, and the orchestrator tells the keeper through the daemon's link.
struct KeeperUpgrade
{
    KeeperUpgrade()
    {
        link.emplace(u.live->loop,
                     keeperlink::KeeperChannel { keeper.takeChannel() },
                     vthost::keeper::ChannelVersion,
                     [] {});
        link->post(keeper::Serving { .hungRestart = keeper::HungRestart::Off, .heartbeatTimeoutMs = 30'000 });
        factory.emplace(*link, std::make_shared<vtpty::NoPlacement>());
        upgradeKeeper.emplace(*link);
        u.keeper = &*upgradeKeeper;
    }
    KeeperUpgrade(KeeperUpgrade const&) = delete;
    KeeperUpgrade& operator=(KeeperUpgrade const&) = delete;
    KeeperUpgrade(KeeperUpgrade&&) = delete;
    KeeperUpgrade& operator=(KeeperUpgrade&&) = delete;

    ~KeeperUpgrade()
    {
        // The sessions first, while the factory they run on is still there; then a clean end, so that the
        // keeper restarts nothing; the link goes before the loop it runs on.
        if (u.live)
        {
            for (auto const id: u.live->host.sessionIds())
                u.live->host.closeSession(id);
            std::ignore = u.live->eventually([this] { return u.live->host.sessionCount() == 0; });
        }
        link->post(keeper::Shutdown {});
        upgradeKeeper.reset();
        factory.reset();
        link.reset();
    }

    /// @return The orchestrator, its configuration naming the keeper's channel to cross the exec, as the
    ///         daemon's does (DaemonKeeper::crossing()).
    [[nodiscard]] LiveUpgrade orchestrator()
    {
        auto config = Upgrade::config();
        config.alsoCrossing = { vtpty::CrossingHandle::of(link->channelHandle()) };
        return u.orchestrator(std::move(config));
    }

    /// Waits for the keeper to log @p text.
    /// @return Whether it did within ten seconds.
    [[nodiscard]] bool keeperLogs(std::string_view text) const
    {
        auto const deadline = std::chrono::steady_clock::now() + 10s;
        while (!keeper.log().contains(text))
        {
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            std::this_thread::sleep_for(10ms);
        }
        return true;
    }

    vthost::testing::KeeperFixture keeper { vthost::testing::HarnessStart::Relays };
    std::optional<keeperlink::KeeperLink> link;
    std::optional<keeperlink::KeeperPtyFactory> factory;
    std::optional<keeperlink::UpgradeKeeperLink> upgradeKeeper;
    Upgrade u { [this](vtpty::PageSize size) -> std::unique_ptr<vtpty::Pty> {
        return factory->make(size,
                             vtpty::testing::execInfo("/bin/sh", { "-c", vthost::testing::CatScript }),
                             vtpty::SandboxEscape::Contained);
    } };
};

/// The host a new image builds from a handover image, on the old one's loop: each keeper child bound to its
/// child again, as DaemonKeeper::adoptChild() binds it.
struct AdoptingHost
{
    AdoptingHost(core::net::EventLoop& loop,
                 keeperlink::KeeperPtyFactory const& factory,
                 HandoverImage image):
        host { loop,
               [](vtpty::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                   return catDevice(size);
               },
               vtbackend::Settings {},
               core::defaultEnvironment(),
               SessionHostConfig {
                   .pumping = SessionPumping::Threaded,
                   .handover = std::move(image),
                   .adoptChild =
                       [&factory](HandoverSession const& session, std::unique_ptr<vtpty::Pty> pty) {
                           return factory.adopt(
                               keeperlink::KeptChild { .session =
                                                           keeper::KeeperSessionId { session.keeperSession },
                                                       .pid = session.child.pid,
                                                       .exited = std::nullopt,
                                                       .settle = {} },
                               std::move(pty));
                       } } },
        drain { loop }
    {
    }

    SessionHost host;
    LoopDrain drain;
};

/// A registry whose every save takes a while, as a slow disk's does: a save still on its way when the process
/// image is replaced never lands.
class SlowOwnedPaneStore final: public IOwnedPaneStore
{
  public:
    static constexpr auto SaveTime = std::chrono::milliseconds { 1500 };

    [[nodiscard]] std::vector<std::pair<std::string, std::vector<OwnedPaneRecord>>> loadAll() const override
    {
        return _records.loadAll();
    }

    [[nodiscard]] std::expected<void, OwnedPaneStoreError> save(
        std::string_view extension, std::span<OwnedPaneRecord const> records) override
    {
        std::this_thread::sleep_for(SaveTime);
        return _records.save(extension, records);
    }

    /// @return The records saved of @p extension so far.
    [[nodiscard]] std::vector<OwnedPaneRecord> savedOf(std::string_view extension) const
    {
        for (auto const& [name, records]: _records.loadAll())
            if (name == extension)
                return records;
        return {};
    }

  private:
    InMemoryOwnedPaneStore _records;
};

/// The keeper a daemon runs behind, as a test sets its answers.
class ScriptedKeeper final: public UpgradeKeeper
{
  public:
    [[nodiscard]] std::expected<void, UpgradeRefusal> admits(ReadinessReport const& /*target*/) const override
    {
        return {};
    }
    [[nodiscard]] std::expected<void, UpgradeRefusal> announceExec(
        std::filesystem::path const& executable) override
    {
        announced.push_back(executable);
        return announceAnswer;
    }
    void abortExec() override { ++aborted; }

    std::expected<void, UpgradeRefusal> announceAnswer {};
    std::vector<std::filesystem::path> announced;
    int aborted = 0; ///< How many times an exec was called off after it was announced.
};

} // namespace

TEST_CASE("a live upgrade under a keeper keeps every keeper child", "[vthost][handover][upgrade][keeper]")
{
    auto k = KeeperUpgrade {};
    auto& u = k.u;
    INFO(k.keeper.log());
    u.live->spawnTwo();
    auto const ids = u.live->host.sessionIds();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    auto children = std::map<uint64_t, int64_t> {};
    for (auto const id: ids)
        children.emplace(id.value, childOf(u.live->host, id));

    auto next = std::optional<AdoptingHost> {};
    u.replacer.onReplace = [&] {
        auto decoded = readHandover(u.memory, handoverFdOf(u.replacer.replacements.back().second));
        REQUIRE(decoded.has_value());
        // Each session crosses as the keeper's child, by the keeper's name for it.
        REQUIRE(decoded->sessions.size() == 2);
        for (auto const& session: decoded->sessions)
        {
            CHECK(session.device == SessionDevice::KeeperChild);
            CHECK(session.keeperSession != 0);
            CHECK(session.child.pid == children.at(session.id.value));
        }
        // The keeper's channel crosses the exec, and the keeper heard of it before.
        CHECK(u.memory.kept.contains(vtpty::CrossingHandle::of(k.link->channelHandle())));
        // The keeper heard of the exec before it happened. The fixture's keeper has no image store, so what
        // it logs is that it will not restart the target; the line says the Exec reached it all the same.
        CHECK(k.keeperLogs(
            std::format("is about to run {}, which a crash will not restart", u.target.string())));
        // The exec: the new image says Hello on the same channel, and binds every keeper child again.
        releaseForAdoption(u.live->host);
        k.link->post(keeper::Hello {});
        next.emplace(u.live->loop, *k.factory, *std::move(decoded));
        throw ImageReplaced {};
    };
    auto upgrade = k.orchestrator();
    REQUIRE_THROWS_AS(std::ignore = u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), ImageReplaced);

    // The keeper launched the new image as handed over, in the same process: nothing was restarted.
    CHECK(k.keeperLogs("runs a new image; it carries on from its handover"));
    CHECK(k.keeper.launches().size() == 1);
    REQUIRE(next.has_value());
    REQUIRE(next->host.sessionIds() == ids);
    for (auto const id: ids)
    {
        CHECK(childOf(next->host, id) == children.at(id.value));
        CHECK(::kill(static_cast<pid_t>(children.at(id.value)), 0) == 0);
        next->host.writeInput(id, "after-upgrade");
    }
    auto const pageOf = [&](SessionId id) {
        auto& terminal = next->host.hostedSession(id)->terminal();
        auto const _ = std::lock_guard { terminal };
        return terminal.primaryScreen().renderMainPageText();
    };
    REQUIRE(u.live->eventually([&] {
        return std::ranges::all_of(ids, [&](SessionId id) { return pageOf(id).contains("after-upgrade"); });
    }));

    // The new image's host ends its sessions on the loop it shares with the old one before it goes.
    for (auto const id: ids)
        next->host.closeSession(id);
    REQUIRE(u.live->eventually([&] { return next->host.sessionCount() == 0; }));
    for ([[maybe_unused]] auto const turn: std::views::iota(0, 10))
        std::ignore = u.live->loop.runOnce(10ms);
    next.reset();
}

TEST_CASE("a failed exec under a keeper resumes the old daemon and the keeper notices nothing",
          "[vthost][handover][upgrade][keeper]")
{
    auto k = KeeperUpgrade {};
    auto& u = k.u;
    INFO(k.keeper.log());
    u.live->spawnTwo();
    auto const ids = u.live->host.sessionIds();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));

    auto upgrade = k.orchestrator();
    auto const result = u.run(upgrade, UpgradeTarget { .imageId = u.imageId });
    REQUIRE_FALSE(result.has_value());
    CHECK(std::holds_alternative<ExecFailure>(result.error()));

    // The daemon serves on, through the very same keeper: no new image said Hello, nothing was restarted.
    u.checkResumed(ids);
    CHECK_FALSE(k.link->lost());
    REQUIRE(u.live->host.createTab() != nullptr);
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    CHECK(u.live->host.sessionCount() == 3);
    CHECK(k.keeper.launches().size() == 1);
    CHECK_FALSE(k.keeper.log().contains("runs a new image"));
}

TEST_CASE("an exception after the keeper was told of the exec leaves the keeper sending again",
          "[vthost][handover][upgrade][keeper]")
{
    auto k = KeeperUpgrade {};
    auto& u = k.u;
    INFO(k.keeper.log());
    u.live->spawnTwo();
    auto const ids = u.live->host.sessionIds();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));

    // The handoff throws once the keeper took note of the exec.
    u.replacer.onReplace = [] {
        throw std::runtime_error { "the handoff broke" };
    };
    auto upgrade = k.orchestrator();
    REQUIRE_THROWS_AS(std::ignore = u.run(upgrade, UpgradeTarget { .imageId = u.imageId }),
                      std::runtime_error);

    // The keeper was told the exec is off: it answers again, so a spawn through it is accepted, and the
    // sessions are back.
    u.checkResumed(ids);
    CHECK_FALSE(k.link->lost());
    REQUIRE(u.live->host.createTab() != nullptr);
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    CHECK(u.live->host.sessionCount() == 3);
    CHECK(k.keeper.launches().size() == 1);
}

TEST_CASE("a live upgrade writes the owned-pane registry before the exec",
          "[vthost][handover][upgrade][panes]")
{
    constexpr auto Owner = std::string_view { "orchestrator" };
    auto const store = std::make_shared<SlowOwnedPaneStore>();
    auto config = LiveHost::sequentialIds();
    config.ownedPaneStore = store;
    auto u = Upgrade { catDevice, {}, std::move(config) };
    u.live->spawnTwo();
    auto& panes = u.live->host.ownedPanes();
    REQUIRE(u.live->eventually([&] { return panes.list(Owner).has_value(); }));
    auto const directory = std::make_shared<vtpty::DirectoryHandle const>(
        vtpty::DirectoryHandle::unbacked(std::filesystem::temp_directory_path().string()));
    auto const opened = panes.open(OwnedPaneSpawn { .extension = std::string(Owner),
                                                    .argv = { "claude" },
                                                    .directory = directory,
                                                    .cwd = directory->resolvedPath(),
                                                    .title = "run-1",
                                                    .tag = "run-1" });
    REQUIRE(opened.has_value());
    REQUIRE(u.live->eventually([&] {
        auto const listed = panes.list(Owner);
        return listed && listed->size() == 1 && listed->front().state == OwnedPaneState::Open;
    }));
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));

    // What the store holds at the exec is all the next image finds: nothing runs after it, no destructor.
    auto atExec = std::optional<std::vector<OwnedPaneRecord>> {};
    u.replacer.onReplace = [&] {
        atExec = store->savedOf(Owner);
        throw ImageReplaced {};
    };
    auto upgrade = u.orchestrator();
    REQUIRE_THROWS_AS(std::ignore = u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), ImageReplaced);
    REQUIRE(atExec.has_value());
    CHECK(*atExec
          == std::vector { OwnedPaneRecord { .pane = *vtcontrol::parseUuid(*opened), .tag = "run-1" } });
}

TEST_CASE("an exception after the exec was announced calls it off with the keeper",
          "[vthost][handover][upgrade]")
{
    auto u = Upgrade {};
    u.live->spawnTwo();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    auto keeper = ScriptedKeeper {};
    u.keeper = &keeper;
    u.replacer.onReplace = [] {
        throw std::runtime_error { "the handoff broke" };
    };
    auto upgrade = u.orchestrator();
    REQUIRE_THROWS_AS(std::ignore = u.run(upgrade, UpgradeTarget { .imageId = u.imageId }),
                      std::runtime_error);
    CHECK(keeper.announced == std::vector { u.target });
    CHECK(keeper.aborted == 1);
}

TEST_CASE("a target that predates the keeper is refused before anything stops, behind a keeper alone",
          "[vthost][handover][upgrade][keeper]")
{
    SECTION("behind a keeper")
    {
        auto k = KeeperUpgrade {};
        auto& u = k.u;
        u.live->spawnTwo();
        REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
        u.probe.answer->keeperChannelVersion.reset();
        auto upgrade = k.orchestrator();
        CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }),
                          UpgradeRefusal::TargetCannotServeKeeper));
        CHECK(u.hooks.events.empty());
        CHECK(u.replacer.replacements.empty());
        CHECK_FALSE(k.keeper.log().contains("is about to run"));
    }

    SECTION("behind none")
    {
        auto u = Upgrade {};
        u.probe.answer->keeperChannelVersion.reset();
        auto upgrade = u.orchestrator();
        auto const result = u.run(upgrade, UpgradeTarget { .imageId = u.imageId });
        CHECK_FALSE(refusedWith(result, UpgradeRefusal::TargetCannotServeKeeper));
        CHECK(u.replacer.replacements.size() == 1);
    }
}

TEST_CASE("an exec the keeper could not be told of is refused, and everything resumed",
          "[vthost][handover][upgrade]")
{
    auto u = Upgrade {};
    u.live->spawnTwo();
    auto const ids = u.live->host.sessionIds();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    auto keeper = ScriptedKeeper {};
    keeper.announceAnswer = std::unexpected(UpgradeRefusal::KeeperUnreachable);
    u.keeper = &keeper;

    auto upgrade = u.orchestrator();
    CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }),
                      UpgradeRefusal::KeeperUnreachable));
    // Told last, once everything was captured, and nothing exec'd after it said no.
    CHECK(keeper.announced == std::vector { u.target });
    CHECK(u.hooks.events == std::vector<std::string> { "announce 0.9.1", "snapshot", "close" });
    CHECK(u.replacer.replacements.empty());
    CHECK(u.leases.heldCount() == 0);
    CHECK(u.acceptor->admission() == Admission::Accepting);
    u.checkResumed(ids);
}

TEST_CASE("an exec that fails after the keeper was told of it is called off with the keeper",
          "[vthost][handover][upgrade]")
{
    auto u = Upgrade {};
    u.live->spawnTwo();
    auto const ids = u.live->host.sessionIds();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    auto keeper = ScriptedKeeper {};
    u.keeper = &keeper;

    auto upgrade = u.orchestrator();
    auto const result = u.run(upgrade, UpgradeTarget { .imageId = u.imageId });
    REQUIRE_FALSE(result.has_value());
    CHECK(std::holds_alternative<ExecFailure>(result.error()));
    CHECK(keeper.announced == std::vector { u.target });
    CHECK(keeper.aborted == 1);
    u.checkResumed(ids);
}

TEST_CASE("live upgrade keeps every child alive and the same pid", "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    u.live->spawnTwo();
    auto const ids = u.live->host.sessionIds();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    auto children = std::map<uint64_t, int64_t> {};
    for (auto const id: ids)
        children.emplace(id.value, childOf(u.live->host, id));
    auto const listenerHandle = u.acceptor->listeningHandle();
    REQUIRE_FALSE(listenerHandle.isNone());

    auto next = std::unique_ptr<LiveHost> {};
    auto image = std::optional<HandoverImage> {};
    u.replacer.onReplace = [&] {
        // The exec: everything the image names, and the image itself, survive it; the target stays leased.
        auto const& [program, argv] = u.replacer.replacements.back();
        auto const fd = handoverFdOf(argv);
        auto decoded = readHandover(u.memory, fd);
        REQUIRE(decoded.has_value());
        auto expected = handlesNamedBy(*decoded);
        expected.push_back(fd);
        CHECK(std::ranges::includes(u.memory.kept,
                                    std::set<vtpty::CrossingHandle>(expected.begin(), expected.end())));
        CHECK(u.leases.holds(u.store.leaseFileOf(u.store.imageDirectoryOf(u.target))) == 1);
        CHECK(u.acceptor->admission() == Admission::Holding);
        image = *decoded;
        // The new image takes the PTYs and children over from the image; the old one is gone.
        releaseForAdoption(u.live->host);
        auto config = LiveHost::sequentialIds();
        config.handover = *std::move(decoded);
        next = std::make_unique<LiveHost>(catDevice, std::move(config));
        throw ImageReplaced {};
    };

    auto upgrade = u.orchestrator();
    REQUIRE_THROWS_AS(std::ignore = u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), ImageReplaced);

    // Probed, announced, snapshotted and closed, in that order, then exec'd as the target.
    CHECK(u.probe.asked == std::vector { u.target });
    CHECK(u.hooks.events == std::vector<std::string> { "announce 0.9.1", "snapshot", "close" });
    REQUIRE(u.replacer.replacements.size() == 1);
    auto const& [program, argv] = u.replacer.replacements.front();
    CHECK(program == u.target);
    CHECK(argv.front() == u.target.string());
    // One handover argument, the last: the one this daemon was started with (`--handover=fd=7`) is dropped.
    CHECK(std::ranges::count_if(argv, [](std::string const& arg) { return arg.starts_with(HandoverPrefix); })
          == 1);
    CHECK(handoverTokenOf(argv.back()).and_then(parseHandoverDescriptor).has_value());
    // The rest of the daemon's command line, as main() handed it on, which the next image repeats. That an
    // old `--label x` reaches it as `--name x` is LegacyArguments_test's live-upgrade compat case.
    CHECK(std::ranges::find(argv, "--name") != argv.end());
    CHECK(std::ranges::find(argv, "--label") == argv.end());

    REQUIRE(image.has_value());
    CHECK(image->daemonInstance == 0xC0FFEE);
    CHECK(image->fromRelease == "0.9.0");
    // The generation this run had reached: the new image serves as one more.
    CHECK(image->upgradeGeneration == 2);
    REQUIRE(image->listeners.size() == 1);
    CHECK(image->listeners.front().name == "control");
    CHECK(image->listeners.front().handle == listenerHandle);
    CHECK(image->lease.value >= vthost::testing::FakeImageLeases::FirstDescriptor);

    // The old image's host lets go of nothing more as it goes.
    u.acceptor.reset();
    u.live.reset();

    // The same programs, the same pids, still running and answering.
    REQUIRE(next != nullptr);
    CHECK(next->host.handoverOutcome().has_value());
    REQUIRE(next->host.sessionIds() == ids);
    for (auto const id: ids)
    {
        CHECK(childOf(next->host, id) == children.at(id.value));
        CHECK(::kill(static_cast<pid_t>(children.at(id.value)), 0) == 0);
        next->host.writeInput(id, "after-upgrade");
    }
    REQUIRE(next->eventually([&] {
        return std::ranges::all_of(
            ids, [&](SessionId id) { return next->pageText(id).contains("after-upgrade"); });
    }));
}

TEST_CASE("live upgrade loses no output from a flooding program", "[vthost][handover][upgrade][threading]")
{
    // A flood in two halves, held apart by a gate byte that only the new image sends: the switch falls inside
    // the flood whatever the machine's speed, and the first half is large enough that the switch finds it
    // still pouring out at the PTY's backpressure. The gate is read raw and unechoed, so it adds nothing to
    // the output. The old image reads some 12 KB before the switch (measured on Linux), and a PTY buffers a
    // few times that: a first half of 1 MB is still flowing when the switch comes, and the second keeps the
    // test short under valgrind, which reads some 100 KB a second here.
    static constexpr auto BeforeGate = std::size_t { 1 } << 20;
    static constexpr auto AfterGate = std::size_t { 256 } << 10;
    static constexpr auto FloodBytes = BeforeGate + AfterGate;
    // How long the output may stand still before a byte counts as lost. A bound on a pause rather than on the
    // whole flood, which is slow under valgrind but never stops advancing.
    static constexpr auto StallLimit = 30s;
    auto oldCount = ByteCounter {};
    auto newCount = ByteCounter {};
    auto u = Upgrade { [](vtpty::PageSize size) {
        return vthost::testing::shellProcess(
            size,
            std::format(
                "stty raw -echo; head -c {} /dev/zero | tr '\\0' x; dd bs=1 count=1 of=/dev/null 2>/dev/null;"
                " head -c {} /dev/zero | tr '\\0' x; exec cat",
                BeforeGate,
                AfterGate));
    } };
    u.live->host.subscribeStream(&oldCount);
    REQUIRE(u.live->host.createTab() != nullptr);
    auto const id = u.live->host.sessionIds().front();
    REQUIRE(u.live->eventually([&] { return oldCount.count > 0; }));
    auto const child = childOf(u.live->host, id);

    auto next = std::unique_ptr<LiveHost> {};
    auto countAtExec = std::size_t { 0 };
    u.replacer.onReplace = [&] {
        countAtExec = oldCount.count;
        auto image = readHandover(u.memory, handoverFdOf(u.replacer.replacements.back().second));
        REQUIRE(image.has_value());
        releaseForAdoption(u.live->host);
        auto config = LiveHost::sequentialIds();
        config.handover = *std::move(image);
        next = std::make_unique<LiveHost>(catDevice, std::move(config));
        // Before its loop first turns: the new host's first output is posted, not yet fanned out.
        next->host.subscribeStream(&newCount);
        throw ImageReplaced {};
    };
    auto upgrade = u.orchestrator();
    REQUIRE_THROWS_AS(std::ignore = u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), ImageReplaced);
    u.live->host.unsubscribeStream(&oldCount);
    u.acceptor.reset();
    u.live.reset();

    // The switch fell inside the first half, while it was still pouring out; the second waits for the new
    // image to open the gate.
    INFO("bytes read before the exec: " << countAtExec);
    CHECK(countAtExec < BeforeGate);
    REQUIRE(next != nullptr);
    next->host.writeInput(id, "g");
    auto lastProgress = std::chrono::steady_clock::now();
    auto lastTotal = oldCount.count + newCount.count;
    while (lastTotal < FloodBytes && std::chrono::steady_clock::now() - lastProgress < StallLimit)
    {
        std::ignore = next->loop.runOnce(10ms);
        if (auto const total = oldCount.count + newCount.count; total != lastTotal)
        {
            lastTotal = total;
            lastProgress = std::chrono::steady_clock::now();
        }
    }
    // A moment longer, for a byte that would arrive twice.
    for ([[maybe_unused]] auto const turn: std::views::iota(0, 30))
        std::ignore = next->loop.runOnce(10ms);
    // Every byte arrived exactly once, through one host or the other.
    CHECK(oldCount.count == countAtExec);
    CHECK(newCount.count >= AfterGate);
    CHECK(oldCount.count + newCount.count == FloodBytes);
    CHECK(childOf(next->host, id) == child);
    next->host.unsubscribeStream(&newCount);
}

TEST_CASE("exec failure resumes the old daemon with no lost input", "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    u.live->spawnTwo();
    auto const ids = u.live->host.sessionIds();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));

    auto fd = vtpty::CrossingHandle {};
    u.replacer.onReplace = [&] {
        fd = handoverFdOf(u.replacer.replacements.back().second);
        // Typed while the daemon was stopped: carried, and delivered once it resumes.
        u.live->host.writeInput(ids[0], "carried");
    };
    auto upgrade = u.orchestrator();
    auto const result = u.run(upgrade, UpgradeTarget { .imageId = u.imageId });

    REQUIRE_FALSE(result.has_value());
    CHECK(result.error()
          == UpgradeError { ExecFailure { std::make_error_code(std::errc::no_such_file_or_directory) } });
    CHECK(upgrade.state() == UpgradeState::Idle);
    // Every descriptor made to survive the exec is close-on-exec again; the memory object is gone.
    CHECK(u.memory.kept.empty());
    CHECK(u.memory.closedOnExecAgain.size() == u.memory.keepCalls);
    CHECK(u.memory.closedOnExecAgain.contains(fd));
    CHECK(u.memory.discarded.contains(fd));
    CHECK(u.memory.objects.empty());
    CHECK(u.leases.heldCount() == 0);

    // Accepting again, and every session answering, the carried input first.
    CHECK(u.acceptor->admission() == Admission::Accepting);
    auto const client = connectRaw(u.socketPath);
    REQUIRE(u.live->eventually([&] { return u.acceptor->acceptedCount() == 1; }));
    ::close(client);
    u.checkResumed(ids, "carried");
}

TEST_CASE("the handles the daemon names beside the image cross the exec too",
          "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    u.live->spawnTwo();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));

    // The keeper's channel, as DaemonKeeper::crossing() names it.
    auto const channel = vtpty::CrossingHandle { 99 };
    auto keptAtExec = std::set<vtpty::CrossingHandle> {};
    u.replacer.onReplace = [&] {
        keptAtExec = u.memory.kept;
    };
    auto config = vthost::testing::UpgradeBench::config();
    config.alsoCrossing = { channel };
    auto upgrade = u.orchestrator(std::move(config));
    auto const result = u.run(upgrade, UpgradeTarget { .imageId = u.imageId });

    REQUIRE_FALSE(result.has_value());
    CHECK(keptAtExec.contains(channel));
    // The exec failed: it is close-on-exec again, as everything else made to cross is.
    CHECK(u.memory.closedOnExecAgain.contains(channel));
}

TEST_CASE("unreadable format refuses before quiescing", "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    REQUIRE(u.live->host.createTab() != nullptr);
    auto const id = u.live->host.sessionIds().front();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));

    auto newer = readyTarget();
    newer.handoverFormats = { HandoverFormatVersion + 1, HandoverFormatVersion + 1 };
    u.probe.answer = newer;
    auto upgrade = u.orchestrator();
    CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }),
                      UpgradeRefusal::FormatUnreadable));

    // Nothing announced, stopped or written; the target's lease let go.
    CHECK(u.hooks.events.empty());
    CHECK(u.replacer.replacements.empty());
    CHECK(u.memory.objects.empty());
    CHECK(u.leases.heldCount() == 0);
    CHECK(u.acceptor->admission() == Admission::Accepting);
    u.live->host.writeInput(id, "still-here");
    REQUIRE(u.live->eventually([&] { return u.live->pageText(id).contains("still-here"); }));
}

TEST_CASE("an unresponsive target refuses before quiescing", "[vthost][handover][upgrade]")
{
    auto u = Upgrade {};
    u.probe.answer = std::unexpected(UpgradeRefusal::TargetUnresponsive);
    auto upgrade = u.orchestrator();
    CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }),
                      UpgradeRefusal::TargetUnresponsive));
    CHECK(u.hooks.events.empty());
    CHECK(u.leases.heldCount() == 0);
}

TEST_CASE("a target that cannot load the daemon's configuration refuses before quiescing",
          "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    REQUIRE(u.live->host.createTab() != nullptr);
    auto const id = u.live->host.sessionIds().front();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    auto broken = readyTarget();
    broken.configProblem = "cannot load config: yaml-cpp: error at line 3";
    u.probe.answer = broken;

    auto config = Upgrade::config();
    config.configFile = "/home/u/.config/contour/contour.yml";
    config.profile = "work";
    auto upgrade = u.orchestrator(std::move(config));
    CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }),
                      UpgradeRefusal::ConfigUnreadable));

    // The target was asked about the very file and profile the daemon runs on.
    REQUIRE(u.probe.queries.size() == 1);
    CHECK(u.probe.queries.front().executable == u.target);
    CHECK(u.probe.queries.front().configFile == "/home/u/.config/contour/contour.yml");
    CHECK(u.probe.queries.front().profile == "work");
    // Refused while the daemon still serves: nothing announced, stopped or written.
    CHECK(u.hooks.events.empty());
    CHECK(u.replacer.replacements.empty());
    CHECK(u.leases.heldCount() == 0);
    CHECK(u.acceptor->admission() == Admission::Accepting);
    u.live->host.writeInput(id, "still-here");
    REQUIRE(u.live->eventually([&] { return u.live->pageText(id).contains("still-here"); }));
}

TEST_CASE("a daemon already on built-in defaults upgrades to a target that cannot load the configuration",
          "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    REQUIRE(u.live->host.createTab() != nullptr);
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    auto broken = readyTarget();
    broken.configProblem = "cannot load config: yaml-cpp: error at line 3";
    u.probe.answer = broken;

    auto config = Upgrade::config();
    config.configFile = "/home/u/.config/contour/contour.yml";
    config.runningConfig = RunningConfig::BuiltInDefaults;
    auto upgrade = u.orchestrator(std::move(config));
    auto const result = u.run(upgrade, UpgradeTarget { .imageId = u.imageId });

    // Not refused for the configuration: it went on as far as the exec, which the fake fails.
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error()
          == UpgradeError { ExecFailure { std::make_error_code(std::errc::no_such_file_or_directory) } });
    CHECK(u.replacer.replacements.size() == 1);
}

TEST_CASE("a target that cannot adopt pseudoconsoles is upgraded to where no session runs on one",
          "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    REQUIRE(u.live->host.createTab() != nullptr);
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    auto unable = readyTarget();
    unable.pseudoconsoleAdoption = PseudoconsoleAdoption::Unable;
    u.probe.answer = unable;

    auto upgrade = u.orchestrator();
    auto const result = u.run(upgrade, UpgradeTarget { .imageId = u.imageId });

    // Not refused for the pseudoconsoles, which no session runs on: it went on as far as the exec, which the
    // fake fails.
    CHECK_FALSE(refusedWith(result, UpgradeRefusal::TargetCannotAdoptTerminals));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error()
          == UpgradeError { ExecFailure { std::make_error_code(std::errc::no_such_file_or_directory) } });
    CHECK(u.replacer.replacements.size() == 1);
}

TEST_CASE("oversize in-flight tail refuses before quiescing", "[vthost][handover][upgrade][threading]")
{
    auto settings = vtbackend::Settings {};
    settings.inFlightTailLimit = 16;
    auto u = Upgrade {
        [](vtpty::PageSize size) {
            return vthost::testing::shellProcess(
                size, "stty raw -echo; printf '\\033]2;0123456789012345678901234567890123456789'; exec cat");
        },
        settings,
    };
    REQUIRE(u.live->host.createTab() != nullptr);
    auto const id = u.live->host.sessionIds().front();
    REQUIRE(u.live->eventually([&] {
        auto& terminal = u.live->host.hostedSession(id)->terminal();
        auto const _ = std::lock_guard { terminal };
        return terminal.inFlightTailCompleteness() == vtbackend::TailCompleteness::Overflowed;
    }));

    auto upgrade = u.orchestrator();
    CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }),
                      UpgradeRefusal::InFlightTailTooLarge));
    CHECK(u.hooks.events.empty());
    CHECK(u.replacer.replacements.empty());

    // The session runs on: the sequence ends, and output shows.
    u.live->host.writeInput(id, "\033\\ok");
    REQUIRE(u.live->eventually([&] { return u.live->pageText(id).contains("ok"); }));
}

TEST_CASE("a session no new image could adopt refuses before quiescing",
          "[vthost][handover][upgrade][threading]")
{
    // A device that is no PTY of this process, as an SSH or channel session's is.
    auto u = Upgrade { [](vtpty::PageSize size) -> std::unique_ptr<vtpty::Pty> {
        return std::make_unique<vthost::testing::StallingPty>(size);
    } };
    REQUIRE(u.live->host.createTab() != nullptr);
    auto upgrade = u.orchestrator();
    CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }),
                      UpgradeRefusal::UnsupportedSession));
    CHECK(u.hooks.events.empty());
    CHECK(u.live->host.sessionCount() == 1);
}

TEST_CASE("a target outside the store is refused", "[vthost][handover][upgrade]")
{
    auto u = Upgrade {};
    auto upgrade = u.orchestrator();
    for (auto const* const imageId: { "../../usr/bin", "/usr/bin/contour", "0.9.1-00000000", "" })
    {
        INFO(imageId);
        CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = imageId }), UpgradeRefusal::NotStaged));
    }
    CHECK(u.probe.asked.empty());
    CHECK(u.hooks.events.empty());
    CHECK(u.replacer.replacements.empty());
}

TEST_CASE("Flatpak refuses with Sandboxed", "[vthost][handover][upgrade]")
{
    auto u = Upgrade {};
    auto config = Upgrade::config();
    config.sandbox = vtpty::SandboxState::Flatpak;
    auto upgrade = u.orchestrator(std::move(config));
    CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), UpgradeRefusal::Sandboxed));
    CHECK(u.probe.asked.empty());
    CHECK(u.leases.heldCount() == 0);
    CHECK(u.hooks.events.empty());
}

namespace
{
/// @return Devices whose first session runs at once, and whose every later one is parked by @p placement
///         before its terminal is set up.
[[nodiscard]] LiveHost::Devices firstRunsThenParked(
    std::shared_ptr<vtpty::testing::HoldingPlacement> placement)
{
    return [placement = std::move(placement), spawned = 0](vtpty::PageSize size) mutable {
        return vthost::testing::shellProcess(
            size,
            vthost::testing::CatScript,
            spawned++ == 0
                ? std::shared_ptr<vtpty::ProcessPlacement> { std::make_shared<vtpty::NoPlacement>() }
                : std::shared_ptr<vtpty::ProcessPlacement> { placement });
    };
}
} // namespace

TEST_CASE("a session still starting is refused before anything is announced",
          "[vthost][handover][upgrade][threading]")
{
    auto placement = std::make_shared<vtpty::testing::HoldingPlacement>();
    auto u = Upgrade { firstRunsThenParked(placement) };
    u.live->spawnTwo();
    auto const ids = u.live->host.sessionIds();
    REQUIRE(u.live->eventually([&] { return u.live->pageText(ids[0]).contains("ready"); }));

    auto upgrade = u.orchestrator();
    CHECK(
        refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), UpgradeRefusal::SessionStarting));
    // No client was told, snapshotted for or closed for nothing.
    CHECK(u.hooks.events.empty());
    CHECK(u.replacer.replacements.empty());
    placement->releaseAll();
    REQUIRE(u.live->eventually([&] { return u.live->pageText(ids[1]).contains("ready"); }));
}

TEST_CASE("a session that keeps starting is waited for, then refused, and every session runs on",
          "[vthost][handover][upgrade][threading]")
{
    // The second session starts as the clients go, after the checks: its child is parked before its terminal
    // is set up.
    auto placement = std::make_shared<vtpty::testing::HoldingPlacement>();
    auto u = Upgrade { firstRunsThenParked(placement) };
    REQUIRE(u.live->host.createTab() != nullptr);
    auto const first = u.live->host.sessionIds().front();
    REQUIRE(u.live->eventually([&] { return u.live->pageText(first).contains("ready"); }));
    u.hooks.onClose = [&] {
        REQUIRE(u.live->host.createTab() != nullptr);
    };

    auto upgrade = u.orchestrator();
    CHECK(
        refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), UpgradeRefusal::SessionStarting));
    CHECK(u.replacer.replacements.empty());
    CHECK(u.acceptor->admission() == Admission::Accepting);
    u.live->host.writeInput(first, "resumed");
    REQUIRE(u.live->eventually([&] { return u.live->pageText(first).contains("resumed"); }));
    placement->releaseAll();
    auto const ids = u.live->host.sessionIds();
    REQUIRE(ids.size() == 2);
    REQUIRE(u.live->eventually([&] { return u.live->pageText(ids[1]).contains("ready"); }));
}

TEST_CASE("a session no image could adopt that starts during the settle is refused, every session resumed",
          "[vthost][handover][upgrade][threading]")
{
    // The first session is a program on a PTY; the second, started as the clients go, a device that is no PTY
    // of this process, as an SSH session's is: the capture refuses it after every session was stopped once.
    auto spawned = 0;
    auto u = Upgrade { [&](vtpty::PageSize size) -> std::unique_ptr<vtpty::Pty> {
        if (spawned++ == 0)
            return catDevice(size);
        return std::make_unique<vthost::testing::StallingPty>(size);
    } };
    REQUIRE(u.live->host.createTab() != nullptr);
    auto const first = u.live->host.sessionIds().front();
    REQUIRE(u.live->eventually([&] { return u.live->pageText(first).contains("ready"); }));
    u.hooks.onClose = [&] {
        REQUIRE(u.live->host.createTab() != nullptr);
    };

    auto upgrade = u.orchestrator();
    CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }),
                      UpgradeRefusal::UnsupportedSession));
    CHECK(u.acceptor->admission() == Admission::Accepting);
    u.live->host.writeInput(first, "resumed");
    REQUIRE(u.live->eventually([&] { return u.live->pageText(first).contains("resumed"); }));
}

TEST_CASE("a client that does not go is closed at once half way through the settle",
          "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    REQUIRE(u.live->host.createTab() != nullptr);
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    // An attached client whose orderly close never ends: its peer reads nothing. A native client is also a
    // connection the hooks are ending, as the daemon's are.
    auto stuck = ByteCounter {};
    u.live->host.noteClientAttached(&stuck);
    auto isAttached = true;
    u.hooks.ending = [&]() -> std::size_t {
        return isAttached ? 1 : 0;
    };
    u.hooks.onAbort = [&] {
        u.live->host.noteClientDetached(&stuck, vthost::DetachKind::Dropped);
        isAttached = false;
    };
    auto const log = core::log::ScopedCapture { "vthost.daemon" };
    auto config = Upgrade::config();
    config.settleTimeout = 400ms;
    auto upgrade = u.orchestrator(std::move(config));

    // Not QuiesceTimedOut: the upgrade went on to the exec, which the fake fails.
    auto const result = u.run(upgrade, UpgradeTarget { .imageId = u.imageId });
    REQUIRE_FALSE(result.has_value());
    CHECK(std::holds_alternative<ExecFailure>(result.error()));
    CHECK(u.hooks.events == std::vector<std::string> { "announce 0.9.1", "snapshot", "close", "abort" });
    CHECK(u.replacer.replacements.size() == 1);
    // The one client, counted once on each side rather than twice in a sum.
    CHECK(log.contains("1 attached client(s) and 1 ending connection(s) did not go in time"));
}

TEST_CASE("the exec waits for a connection that is no attached client to end in its orderly way",
          "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    REQUIRE(u.live->host.createTab() != nullptr);
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    // The requester's Control connection: no client, but its answer is still being flushed.
    auto polls = 0;
    auto replacedAtPoll = -1;
    u.hooks.ending = [&]() -> std::size_t {
        return ++polls <= 3 ? 1 : 0;
    };
    u.replacer.onReplace = [&] {
        replacedAtPoll = polls;
    };
    auto upgrade = u.orchestrator();

    auto const result = u.run(upgrade, UpgradeTarget { .imageId = u.imageId });
    REQUIRE_FALSE(result.has_value());
    CHECK(std::holds_alternative<ExecFailure>(result.error()));
    CHECK(replacedAtPoll > 3);
}

TEST_CASE("a daemon that shuts down while an upgrade settles resumes no listener it destroyed",
          "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    REQUIRE(u.live->host.createTab() != nullptr);
    auto const id = u.live->host.sessionIds().front();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    // A client that does not go holds the upgrade in its settle wait, its listener held.
    auto stuck = ByteCounter {};
    u.live->host.noteClientAttached(&stuck);
    auto config = Upgrade::config();
    config.settleTimeout = 60s;
    auto upgrade = u.orchestrator(std::move(config));
    auto result = std::optional<std::expected<void, UpgradeError>> {};
    u.live->loop.spawn([](LiveUpgrade* running,
                          std::string image,
                          std::optional<std::expected<void, UpgradeError>>* into) -> core::async::Task<void> {
        *into = co_await running->run(UpgradeTarget { .imageId = std::move(image) });
    }(&upgrade, u.imageId, &result));
    REQUIRE(u.live->eventually([&] { return std::ranges::contains(u.hooks.events, "close"); }));
    REQUIRE(u.acceptor->admission() == Admission::Holding);

    // As runDaemon() ends: the listeners go, and only then does the drain unwind the upgrade, which rolls
    // back. ASan names a listener it resumed after it went.
    upgrade.forgetListeners();
    u.acceptor->close();
    std::ignore = u.live->loop.runOnce(10ms);
    u.acceptor.reset();
    {
        auto const drain = LoopDrain { u.live->loop };
    }
    CHECK_FALSE(result.has_value());
    CHECK(upgrade.state() == UpgradeState::Idle);

    // Every session was resumed all the same.
    u.live->host.noteClientDetached(&stuck, vthost::DetachKind::Dropped);
    u.live->host.writeInput(id, "after-shutdown");
    REQUIRE(u.live->eventually([&] { return u.live->pageText(id).contains("after-shutdown"); }));
}

TEST_CASE("an exception after the clients went rolls everything back",
          "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    u.live->spawnTwo();
    auto const ids = u.live->host.sessionIds();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    // What a large image under a memory limit does as it is written.
    u.memory.onWrite = [] {
        throw std::bad_alloc {};
    };

    auto upgrade = u.orchestrator();
    REQUIRE_THROWS_AS(std::ignore = u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), std::bad_alloc);

    // Not wedged: accepting, idle, and every session answering.
    CHECK(upgrade.state() == UpgradeState::Idle);
    CHECK(u.acceptor->admission() == Admission::Accepting);
    CHECK(u.memory.kept.empty());
    CHECK(u.replacer.replacements.empty());
    for (auto const id: ids)
        u.live->host.writeInput(id, "after-throw");
    REQUIRE(u.live->eventually([&] { return u.allShow("after-throw"); }));
}

TEST_CASE("an image larger than a new image may read is refused, and rolled back",
          "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    REQUIRE(u.live->host.createTab() != nullptr);
    auto const id = u.live->host.sessionIds().front();
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));

    auto config = Upgrade::config();
    config.maxImageSize = 16;
    auto upgrade = u.orchestrator(std::move(config));
    CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), UpgradeRefusal::ImageTooLarge));
    CHECK(u.memory.objects.empty());
    CHECK(u.replacer.replacements.empty());
    CHECK(u.acceptor->admission() == Admission::Accepting);
    u.live->host.writeInput(id, "still-here");
    REQUIRE(u.live->eventually([&] { return u.live->pageText(id).contains("still-here"); }));
}

TEST_CASE("a second upgrade during an upgrade is refused with InProgress",
          "[vthost][handover][upgrade][threading]")
{
    // A session that starts as the clients go keeps the first upgrade waiting between its tries, on the loop.
    auto placement = std::make_shared<vtpty::testing::HoldingPlacement>();
    auto u = Upgrade { firstRunsThenParked(placement) };
    REQUIRE(u.live->host.createTab() != nullptr);
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    auto upgrade = u.orchestrator();
    auto second = std::optional<std::expected<void, UpgradeError>> {};
    auto asked = false;
    u.hooks.onClose = [&] {
        if (std::exchange(asked, true))
            return;
        REQUIRE(u.live->host.createTab() != nullptr);
        u.live->loop.spawn(
            [](LiveUpgrade* running,
               std::string id,
               std::optional<std::expected<void, UpgradeError>>* into) -> core::async::Task<void> {
                *into = co_await running->run(UpgradeTarget { .imageId = std::move(id) });
            }(&upgrade, u.imageId, &second));
    };
    CHECK(
        refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), UpgradeRefusal::SessionStarting));
    REQUIRE(second.has_value());
    CHECK(refusedWith(*second, UpgradeRefusal::InProgress));
    CHECK(u.probe.asked.size() == 1); // the second asked nothing
    CHECK(upgrade.state() == UpgradeState::Idle);
    placement->releaseAll();
}

TEST_CASE("a daemon running in place upgrades to its installed executable",
          "[vthost][handover][upgrade][threading]")
{
    auto u = Upgrade {};
    REQUIRE(u.live->host.createTab() != nullptr);
    REQUIRE(u.live->eventually([&] { return u.allShow("ready"); }));
    std::ignore = u.files.writeFile("/usr/bin/contour", "ELF");
    auto packaged = DaemonImageStore {
        vthost::testing::linuxPackageStoreConfig("/state/bin", "0.9.1"), u.files, u.leases, u.links
    };
    auto config = Upgrade::config();
    config.installedExecutable = "/usr/bin/contour";
    auto upgrade = LiveUpgrade { u.live->loop, u.live->host, packaged,  u.leases,      u.handoff,
                                 u.probe,      u.hooks,      *u.keeper, u.listeners(), std::move(config) };
    auto image = std::optional<HandoverImage> {};
    u.replacer.onReplace = [&] {
        auto decoded = readHandover(u.memory, handoverFdOf(u.replacer.replacements.back().second));
        REQUIRE(decoded.has_value());
        image = *std::move(decoded);
    };
    CHECK_FALSE(u.run(upgrade, UpgradeTarget {}).has_value());
    CHECK(u.probe.asked == std::vector<std::filesystem::path> { "/usr/bin/contour" });
    REQUIRE(u.replacer.replacements.size() == 1);
    CHECK(u.replacer.replacements.front().first == "/usr/bin/contour");
    REQUIRE(image.has_value());
    CHECK(image->lease.isNone()); // no image, no lease

    // An image name means nothing to a store that stages nothing.
    CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), UpgradeRefusal::NotStaged));
}

TEST_CASE("the served sessions are closed before anything is announced or captured",
          "[vthost][handover][upgrade][served]")
{
    auto u = Upgrade {};
    u.live->spawnTwo();
    auto const shells = u.live->host.sessionIds();
    auto const served = vthost::testing::openServedTab(u.live->host);
    REQUIRE(served.has_value());
    REQUIRE(u.live->eventually([&] {
        return std::ranges::all_of(shells,
                                   [&](SessionId id) { return u.live->pageText(id).contains("ready"); });
    }));

    // Asked before anything else: nothing announced, nothing captured, the served session still there.
    u.hooks.onCloseServed = [&] {
        CHECK(u.hooks.events.empty());
        CHECK(u.replacer.replacements.empty());
        CHECK(u.live->host.servedBy(*served) != nullptr);
    };
    auto image = std::optional<HandoverImage> {};
    u.replacer.onReplace = [&] {
        image = readHandover(u.memory, handoverFdOf(u.replacer.replacements.back().second)).value();
        throw ImageReplaced {};
    };
    auto upgrade = u.orchestrator();
    REQUIRE_THROWS_AS(std::ignore = u.run(upgrade, UpgradeTarget { .imageId = u.imageId }), ImageReplaced);

    REQUIRE(image.has_value());
    CHECK(
        std::ranges::to<std::vector<SessionId>>(image->sessions | std::views::transform(&HandoverSession::id))
        == shells);
    REQUIRE_FALSE(u.hooks.served.empty());
    CHECK(u.hooks.served.front() == "close");
    CHECK(u.live->host.servedBy(*served) == nullptr);
}

TEST_CASE("every refused upgrade admits served sessions again", "[vthost][handover][upgrade][served]")
{
    /// One way an upgrade ends without an exec, after the served sessions were closed.
    struct Refusal
    {
        std::string_view name;
        LiveHost::Devices shell; ///< The device of the session beside the served one.
        std::string_view ready;  ///< What its screen shows once it can be captured.
        uint64_t maxImageSize;   ///< LiveUpgradeConfig::maxImageSize.
        std::function<bool(std::expected<void, UpgradeError> const&)> expected;
    };
    auto const refusals = std::vector<Refusal> {
        // A refusal only the capture can tell: the served sessions were closed for it.
        { .name = "an oversized image",
          .shell = catDevice,
          .ready = "ready",
          .maxImageSize = 1,
          .expected = [](auto const& result) { return refusedWith(result, UpgradeRefusal::ImageTooLarge); } },
        { .name = "a failed exec",
          .shell = catDevice,
          .ready = "ready",
          .maxImageSize = MaxHandoverImageSize,
          .expected =
              [](auto const& result) {
                  return !result.has_value() && std::holds_alternative<ExecFailure>(result.error());
              } },
    };
    for (auto const& refusal: refusals)
    {
        DYNAMIC_SECTION(refusal.name)
        {
            auto u = Upgrade { refusal.shell };
            REQUIRE(u.live->host.createTab() != nullptr);
            auto const shell = u.live->host.sessionIds().front();
            REQUIRE(vthost::testing::openServedTab(u.live->host).has_value());
            REQUIRE(u.live->eventually([&] { return u.live->pageText(shell).contains(refusal.ready); }));

            auto config = Upgrade::config();
            config.maxImageSize = refusal.maxImageSize;
            auto upgrade = u.orchestrator(std::move(config));
            CHECK(refusal.expected(u.run(upgrade, UpgradeTarget { .imageId = u.imageId })));

            CHECK(u.hooks.served == std::vector<std::string> { "close", "admit" });
            CHECK(u.live->host.servedAdmission() == ServedAdmission::Open);
            CHECK(u.live->host.sessionIds() == std::vector { shell });
        }
    }
}

TEST_CASE("a refusal on another session's account leaves the served sessions open",
          "[vthost][handover][upgrade][served]")
{
    // A session no new image could adopt: refused by the check made before the served sessions are closed.
    auto u = Upgrade { [](vtpty::PageSize size) -> std::unique_ptr<vtpty::Pty> {
        return std::make_unique<vthost::testing::StallingPty>(size);
    } };
    REQUIRE(u.live->host.createTab() != nullptr);
    auto const shell = u.live->host.sessionIds().front();
    auto const served = vthost::testing::openServedTab(u.live->host);
    REQUIRE(served.has_value());

    auto upgrade = u.orchestrator();
    CHECK(refusedWith(u.run(upgrade, UpgradeTarget { .imageId = u.imageId }),
                      UpgradeRefusal::UnsupportedSession));

    // Never closed, so never admitted again: the extension's tab is where it was, and so is the shell.
    CHECK(u.hooks.served.empty());
    CHECK(u.hooks.events.empty());
    CHECK(u.live->host.servedBy(*served) != nullptr);
    CHECK(u.live->host.servedAdmission() == ServedAdmission::Open);
    CHECK(std::ranges::contains(u.live->host.sessionIds(), shell));
    CHECK(std::ranges::contains(u.live->host.sessionIds(), *served));
}
#endif
