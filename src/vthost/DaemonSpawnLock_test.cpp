// SPDX-License-Identifier: Apache-2.0
#include <vtpty/FileLocker.hpp>
#include <vtpty/testing/FakeFileLocker.hpp>

#include <core/testing/ScopedTempDir.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>

#include <vthost/DaemonSpawn.hpp>
#include <vthost/testing/FaultyFileSystem.hpp>
#include <vthost/testing/ForwardingFileSystem.hpp>

using vthost::testing::FaultOp;
using vthost::testing::FaultyFileSystem;
using vtpty::testing::FakeFileLocker;
using vtpty::testing::FakeLocking;

TEST_CASE("a spawn lock whose directory cannot be made is Io, and leaves no lock held",
          "[vthost][daemon][spawn-lock]")
{
    auto const temp = core::testing::ScopedTempDir { "contour-spawn-lock-dir" };
    auto const lockFile = vthost::daemonSpawnLockPath(temp.path() / "s" / "control");
    auto const files = FaultyFileSystem { [](FaultOp op, std::filesystem::path const& /*path*/) {
        return op == FaultOp::CreateDirectories;
    } };
    auto const locker = FakeFileLocker {};

    auto const refused = vthost::tryLockDaemonSpawn(lockFile, files, locker);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == vthost::SpawnLockError::Io);
    CHECK(locker.held().empty());
}

TEST_CASE("a spawn lock maps the locker's answer", "[vthost][daemon][spawn-lock]")
{
    auto const temp = core::testing::ScopedTempDir { "contour-spawn-lock-map" };
    auto const lockFile = vthost::daemonSpawnLockPath(temp.path() / "s" / "control");
    auto const files = vthost::testing::ForwardingFileSystem {};

    SECTION("granted")
    {
        auto const locker = FakeFileLocker {};
        auto const granted = vthost::tryLockDaemonSpawn(lockFile, files, locker);
        REQUIRE(granted.has_value());
        CHECK(locker.held().contains(lockFile));
    }
    SECTION("held elsewhere")
    {
        auto const locker = FakeFileLocker {};
        auto const elsewhere = locker.tryLockExclusive(lockFile);
        REQUIRE(elsewhere.has_value());
        auto const refused = vthost::tryLockDaemonSpawn(lockFile, files, locker);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error() == vthost::SpawnLockError::Held);
    }
    SECTION("not lockable")
    {
        auto const locker = FakeFileLocker { FakeLocking::FailsWithIo };
        auto const refused = vthost::tryLockDaemonSpawn(lockFile, files, locker);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error() == vthost::SpawnLockError::Io);
    }
}
