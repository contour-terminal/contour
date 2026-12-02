// SPDX-License-Identifier: Apache-2.0
#include <vtpty/OwnedFd.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <vthost/DaemonConsentKey.hpp>
#include <vthost/testing/CountingRandom.hpp>
#include <vthost/testing/MemoryConsentKeyFiles.hpp>

#ifdef _WIN32
    #include <core/testing/ScopedTempDir.hpp>
#else
    #include <sys/file.h>

    #include <fcntl.h>
    #include <unistd.h>
#endif

using vthost::ConsentContext;
using vthost::ConsentNonce;
using vthost::ConsentProofCheck;
using vthost::testing::MemoryConsentKeyFiles;

namespace
{

constexpr auto Socket = std::string_view { "/run/user/1000/contour/default" };

} // namespace

TEST_CASE("DaemonConsentKey: each run of a daemon has a key file of its own", "[vthost][consent]")
{
    auto const one = vthost::daemonConsentKeyName(Socket, 1);
    CHECK(one.ends_with("-0000000000000001.key"));
    CHECK(one != vthost::daemonConsentKeyName(Socket, 2));
    CHECK(one != vthost::daemonConsentKeyName("/run/user/1000/contour/work", 1));
    CHECK(one == vthost::daemonConsentKeyName("/run/user/1000/contour/./default", 1));
    CHECK(vthost::daemonConsentKeyDirectory("/state") == std::filesystem::path { "/state/consent" });
}

TEST_CASE("DaemonConsentKey: the key of the run a hello names is read back", "[vthost][consent]")
{
    auto files = MemoryConsentKeyFiles {};
    auto random = vthost::testing::CountingRandom {};
    auto const made = vthost::createDaemonConsentKey(files, random, "/state/consent", Socket, 7);
    REQUIRE(made.has_value());
    CHECK(vthost::readDaemonConsentKey(files, "/state/consent", Socket, 7) == made->key);
    // Another run's key is not this one's.
    CHECK_FALSE(vthost::readDaemonConsentKey(files, "/state/consent", Socket, 8).has_value());
}

TEST_CASE("DaemonConsentKey: the run that holds the socket clears what earlier runs there left",
          "[vthost][consent]")
{
    auto files = MemoryConsentKeyFiles {};
    auto random = vthost::testing::CountingRandom {};
    // The earlier run at this socket is over: its hold went with it. The other socket's daemon still runs.
    REQUIRE(vthost::createDaemonConsentKey(files, random, "/state/consent", Socket, 1).has_value());
    auto const other = vthost::createDaemonConsentKey(files, random, "/state/consent", "/other/socket", 5);
    REQUIRE(other.has_value());
    files.files["/state/consent"][vthost::daemonConsentKeyName(Socket, 2) + ".tmp"] = "half";

    auto const third = vthost::createDaemonConsentKey(files, random, "/state/consent", Socket, 3);
    REQUIRE(third.has_value());
    // The in-memory store lists files by name, and a name's hash prefix depends on how the platform spells
    // the socket path, so the two names are compared as a set rather than in list order.
    auto const names = *files.list("/state/consent");
    CHECK(std::set<std::string>(names.begin(), names.end())
          == std::set<std::string> { vthost::daemonConsentKeyName("/other/socket", 5),
                                     vthost::daemonConsentKeyName(Socket, 3) });
    // Another daemon's key stays its own.
    CHECK(vthost::readDaemonConsentKey(files, "/state/consent", "/other/socket", 5).has_value());
}

TEST_CASE("DaemonConsentKey: a run's clean-up never removes the key of a run that still lives",
          "[vthost][consent]")
{
    // Two daemons that both came to hold the same socket (core-cpp's bind is check, unlink, bind): the
    // second's clean-up must not take the first one's key, nor the first's later restart the second's.
    auto files = MemoryConsentKeyFiles {};
    auto random = vthost::testing::CountingRandom {};
    auto first = vthost::createDaemonConsentKey(files, random, "/state/consent", Socket, 1);
    REQUIRE(first.has_value());
    auto const second = vthost::createDaemonConsentKey(files, random, "/state/consent", Socket, 2);
    REQUIRE(second.has_value());
    CHECK(vthost::readDaemonConsentKey(files, "/state/consent", Socket, 1) == first->key);
    CHECK(vthost::readDaemonConsentKey(files, "/state/consent", Socket, 2) == second->key);

    // Once the first run ended, the next one clears its file, and still leaves the second's.
    first->hold.reset();
    REQUIRE(vthost::createDaemonConsentKey(files, random, "/state/consent", Socket, 3).has_value());
    CHECK_FALSE(vthost::readDaemonConsentKey(files, "/state/consent", Socket, 1).has_value());
    CHECK(vthost::readDaemonConsentKey(files, "/state/consent", Socket, 2) == second->key);
}

TEST_CASE("DaemonConsentKey: a proof holds for its key, its run, its socket and its nonce only",
          "[vthost][consent]")
{
    auto random = vthost::testing::CountingRandom {};
    auto key = vthost::ConsentKey {};
    random.fill(key);
    auto nonce = ConsentNonce {};
    random.fill(nonce);
    auto otherNonce = ConsentNonce {};
    random.fill(otherNonce);
    auto otherKey = vthost::ConsentKey {};
    random.fill(otherKey);
    auto const context = ConsentContext { .daemonInstance = 7, .socket = std::string { Socket } };

    auto const proof = vthost::consentProofOf(key, context, nonce);
    CHECK(vthost::checkConsentProof(key, context, nonce, proof) == ConsentProofCheck::Proven);
    // Replayed against another connection's nonce, made with another key, for another run or another socket.
    CHECK(vthost::checkConsentProof(key, context, otherNonce, proof) == ConsentProofCheck::Refused);
    CHECK(vthost::checkConsentProof(otherKey, context, nonce, proof) == ConsentProofCheck::Refused);
    CHECK(vthost::checkConsentProof(
              key, ConsentContext { .daemonInstance = 8, .socket = context.socket }, nonce, proof)
          == ConsentProofCheck::Refused);
    CHECK(vthost::checkConsentProof(
              key, ConsentContext { .daemonInstance = 7, .socket = "/elsewhere" }, nonce, proof)
          == ConsentProofCheck::Refused);
    auto forged = proof;
    forged.back() ^= std::byte { 1 };
    CHECK(vthost::checkConsentProof(key, context, nonce, forged) == ConsentProofCheck::Refused);
}

#ifndef _WIN32
namespace
{
/// A scratch directory, removed as it goes.
struct ScratchDirectory
{
    ScratchDirectory():
        path { std::filesystem::temp_directory_path()
               / std::format("contour-consent-key-test-{}", ::getpid()) }
    {
        auto error = std::error_code {};
        std::filesystem::remove_all(path, error);
        std::filesystem::create_directories(path);
    }
    ScratchDirectory(ScratchDirectory const&) = delete;
    ScratchDirectory& operator=(ScratchDirectory const&) = delete;
    ScratchDirectory(ScratchDirectory&&) = delete;
    ScratchDirectory& operator=(ScratchDirectory&&) = delete;
    ~ScratchDirectory()
    {
        auto error = std::error_code {};
        std::filesystem::remove_all(path, error);
    }
    std::filesystem::path path;
};
} // namespace

TEST_CASE("DaemonConsentKey: on disk, the file is 0600 in a 0700 directory, and nothing else is read",
          "[vthost][consent]")
{
    namespace fs = std::filesystem;
    auto const scratch = ScratchDirectory {};
    auto const directory = vthost::daemonConsentKeyDirectory(scratch.path);
    auto const& files = vthost::nativeConsentKeyFiles();
    auto random = vthost::testing::CountingRandom {};

    auto const made = vthost::createDaemonConsentKey(files, random, directory, Socket, 1);
    REQUIRE(made.has_value());
    auto const file = directory / vthost::daemonConsentKeyName(Socket, 1);
    CHECK((fs::status(file).permissions() & fs::perms::all)
          == (fs::perms::owner_read | fs::perms::owner_write));
    CHECK((fs::status(directory).permissions() & fs::perms::all) == fs::perms::owner_all);
    CHECK(vthost::readDaemonConsentKey(files, directory, Socket, 1) == made->key);

    SECTION("a key file others can read is refused")
    {
        fs::permissions(file, fs::perms::group_read | fs::perms::others_read, fs::perm_options::add);
        CHECK_FALSE(vthost::readDaemonConsentKey(files, directory, Socket, 1).has_value());
    }
    SECTION("a link in a key file's place is not followed")
    {
        fs::rename(file, directory / "real.key");
        fs::create_symlink(directory / "real.key", file);
        CHECK_FALSE(vthost::readDaemonConsentKey(files, directory, Socket, 1).has_value());
    }
    SECTION("a directory others can enter is refused for reading")
    {
        fs::permissions(directory, fs::perms::group_exec, fs::perm_options::add);
        CHECK_FALSE(vthost::readDaemonConsentKey(files, directory, Socket, 1).has_value());
    }
}

TEST_CASE("DaemonConsentKey: on disk, the directory is listed by name, and a missing one is an error",
          "[vthost][consent]")
{
    auto const scratch = ScratchDirectory {};
    auto const directory = vthost::daemonConsentKeyDirectory(scratch.path);
    auto const& files = vthost::nativeConsentKeyFiles();
    CHECK_FALSE(files.list(directory).has_value());

    auto random = vthost::testing::CountingRandom {};
    auto const made = vthost::createDaemonConsentKey(files, random, directory, Socket, 7);
    REQUIRE(made.has_value());
    auto const listed = files.list(directory);
    REQUIRE(listed.has_value());
    CHECK(*listed == std::vector { vthost::daemonConsentKeyName(Socket, 7) });
    CHECK(vthost::listEntryNames(directory) == listed);
}

TEST_CASE("DaemonConsentKey: on disk, a live run's key file is locked against every other run's clean-up",
          "[vthost][consent]")
{
    namespace fs = std::filesystem;
    auto const scratch = ScratchDirectory {};
    auto const directory = vthost::daemonConsentKeyDirectory(scratch.path);
    auto const& files = vthost::nativeConsentKeyFiles();
    auto random = vthost::testing::CountingRandom {};

    auto first = vthost::createDaemonConsentKey(files, random, directory, Socket, 1);
    REQUIRE(first.has_value());
    // A second daemon at the same socket -- the bind race -- cleans up as it starts: the first one's key
    // stays.
    auto second = vthost::createDaemonConsentKey(files, random, directory, Socket, 2);
    REQUIRE(second.has_value());
    CHECK(vthost::readDaemonConsentKey(files, directory, Socket, 1) == first->key);
    CHECK(vthost::readDaemonConsentKey(files, directory, Socket, 2) == second->key);
    auto const firstName = vthost::daemonConsentKeyName(Socket, 1);
    CHECK(files.removeUnlessHeld(directory, firstName) == vthost::KeyFileRemoval::Held);
    CHECK(fs::exists(directory / firstName));

    // The first run ends; the next one's clean-up takes its file, and still not the second's.
    first->hold.reset();
    auto const third = vthost::createDaemonConsentKey(files, random, directory, Socket, 3);
    REQUIRE(third.has_value());
    CHECK_FALSE(fs::exists(directory / firstName));
    CHECK(vthost::readDaemonConsentKey(files, directory, Socket, 2) == second->key);

    // What no run holds -- a crashed run's temporary file, a link -- goes.
    auto const leftover = vthost::daemonConsentKeyName(Socket, 4) + ".tmp";
    {
        auto out = std::ofstream(directory / leftover);
        out << "half";
    }
    fs::create_symlink(scratch.path / "nowhere", directory / vthost::daemonConsentKeyName(Socket, 5));
    CHECK(files.removeUnlessHeld(directory, leftover) == vthost::KeyFileRemoval::Removed);
    CHECK(files.removeUnlessHeld(directory, vthost::daemonConsentKeyName(Socket, 5))
          == vthost::KeyFileRemoval::Removed);
    CHECK(files.removeUnlessHeld(directory, "gone.key") == vthost::KeyFileRemoval::Removed);
    auto const names = files.list(directory);
    REQUIRE(names.has_value());
    CHECK(names->size() == 2U); // the second's and the third's keys
}

TEST_CASE("DaemonConsentKey: on disk, a run that finds another's key being written leaves it alone",
          "[vthost][consent]")
{
    namespace fs = std::filesystem;
    auto const scratch = ScratchDirectory {};
    auto const directory = vthost::daemonConsentKeyDirectory(scratch.path);
    auto const& files = vthost::nativeConsentKeyFiles();
    auto random = vthost::testing::CountingRandom {};
    // The directory is made by the first run's start; its second holder is another run's writer.
    REQUIRE(vthost::createDaemonConsentKey(files, random, directory, Socket, 1).has_value());
    auto const temporary = directory / (vthost::daemonConsentKeyName(Socket, 2) + ".tmp");
    auto writer = vtpty::OwnedFd { ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600) };
    REQUIRE(writer.isOpen());
    REQUIRE(::flock(writer.get(), LOCK_EX | LOCK_NB) == 0);

    SECTION("a second holder of the same name is told so, and the first one's file stays")
    {
        auto const second = vthost::createDaemonConsentKey(files, random, directory, Socket, 2);
        REQUIRE_FALSE(second.has_value());
        CHECK(second.error().contains("another daemon is writing"));
        CHECK_FALSE(second.error().contains("kept being removed"));
        CHECK(fs::exists(temporary));
        // Still the first writer's: nobody else can hold it.
        auto const probe = ::open(temporary.c_str(), O_RDONLY | O_CLOEXEC);
        REQUIRE(probe >= 0);
        CHECK(::flock(probe, LOCK_EX | LOCK_NB) != 0);
        ::close(probe);
    }

    SECTION("once the first writer is gone, its leftover is taken away")
    {
        writer.reset();
        auto const second = vthost::createDaemonConsentKey(files, random, directory, Socket, 2);
        CHECK(second.has_value());
        CHECK_FALSE(fs::exists(temporary));
    }
}

TEST_CASE("DaemonConsentKey: a consent directory planted as a link is refused, by the daemon and a window",
          "[vthost][consent]")
{
    namespace fs = std::filesystem;
    auto const scratch = ScratchDirectory {};
    // Someone points the consent directory at a place of their choosing.
    auto const elsewhere = scratch.path / "elsewhere";
    fs::create_directories(elsewhere);
    fs::permissions(elsewhere, fs::perms::owner_all, fs::perm_options::replace);
    auto const directory = vthost::daemonConsentKeyDirectory(scratch.path);
    fs::create_directory_symlink(elsewhere, directory);
    auto const& files = vthost::nativeConsentKeyFiles();
    auto random = vthost::testing::CountingRandom {};

    auto const made = vthost::createDaemonConsentKey(files, random, directory, Socket, 1);
    REQUIRE_FALSE(made.has_value());
    CHECK(fs::is_empty(elsewhere));

    // A key planted behind the link is not read either.
    auto const planted = elsewhere / vthost::daemonConsentKeyName(Socket, 1);
    {
        auto out = std::ofstream(planted);
        out << std::string(64, 'a');
    }
    fs::permissions(planted, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
    CHECK_FALSE(vthost::readDaemonConsentKey(files, directory, Socket, 1).has_value());
}
#endif

#ifdef _WIN32
TEST_CASE("DaemonConsentKey: on disk, a key is kept, read back, and held against every other run's clean-up",
          "[vthost][consent]")
{
    auto const scratch = core::testing::ScopedTempDir { "contour-consent-key" };
    auto const directory = vthost::daemonConsentKeyDirectory(scratch.path());
    auto const& files = vthost::nativeConsentKeyFiles();
    auto random = vthost::testing::CountingRandom {};

    auto made = vthost::createDaemonConsentKey(files, random, directory, Socket, 1);
    REQUIRE(made.has_value());
    CHECK(vthost::readDaemonConsentKey(files, directory, Socket, 1) == made->key);
    auto const name = vthost::daemonConsentKeyName(Socket, 1);
    CHECK(files.list(directory) == std::vector { name });
    CHECK(files.removeUnlessHeld(directory, name) == vthost::KeyFileRemoval::Held);

    made->hold.reset();
    CHECK(files.removeUnlessHeld(directory, name) == vthost::KeyFileRemoval::Removed);
    CHECK_FALSE(vthost::readDaemonConsentKey(files, directory, Socket, 1).has_value());
}
#endif
