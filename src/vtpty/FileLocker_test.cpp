// SPDX-License-Identifier: Apache-2.0
#include <vtpty/FileLocker.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <format>

using vtpty::LockError;
using vtpty::NativeFileLocker;

TEST_CASE("the native locker refuses a second lock until the first is released", "[vtpty][filelocker]")
{
    auto const directory =
        std::filesystem::temp_directory_path()
        / std::format("vtpty_test-lock-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    REQUIRE(std::filesystem::create_directories(directory));
    auto const lockFile = directory / "#lock";
    auto const locker = NativeFileLocker {};
    {
        auto const first = locker.tryLockExclusive(lockFile);
        REQUIRE(first.has_value());
        CHECK(locker.tryLockExclusive(lockFile).error() == LockError::Held);
    }
    CHECK(locker.tryLockExclusive(lockFile).has_value());
#ifndef _WIN32
    // A link planted as the lock file is refused, never followed.
    auto const link = directory / "link";
    std::filesystem::create_symlink(lockFile, link);
    CHECK(locker.tryLockExclusive(link).error() == LockError::Io);
#endif
    std::filesystem::remove_all(directory);
}
