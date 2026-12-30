// SPDX-License-Identifier: Apache-2.0
#include <vtpty/DirectoryHandle.hpp>
#include <vtpty/OwnedFd.hpp>
#include <vtpty/ProcessRunner.hpp>
#ifdef _WIN32
    #include <vtpty/Win32OpenBeneath.hpp>
    #include <vtpty/testing/Junction.hpp>
    #include <vtpty/testing/LegacyRemove.hpp>
#endif

#include <core/Utf8Path.hpp>
#include <core/platform/Clock.hpp>
#include <core/testing/ScopedTempDir.hpp>

#include <catch2/catch_test_macros.hpp>

#ifndef _WIN32
    #include <sys/stat.h>

    #include <fcntl.h>
#else
    #include <Windows.h>
#endif

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

TEST_CASE("DirectoryHandle: a missing directory", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const opened = vtpty::nativeDirectoryOpener().open(core::pathToUtf8(directory.path() / "missing"));
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == vtpty::DirectoryError::Missing);
}

TEST_CASE("DirectoryHandle: a file", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const file = directory.path() / "file";
    std::ofstream { file } << "x";
    auto const opened = vtpty::nativeDirectoryOpener().open(core::pathToUtf8(file));
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == vtpty::DirectoryError::NotADirectory);
}

TEST_CASE("DirectoryHandle: the native opener speaks the platform's path grammar", "[vtpty][directory]")
{
#ifdef _WIN32
    STATIC_CHECK(vtpty::NativePathStyle == vtpty::PathStyle::Windows);
#else
    STATIC_CHECK(vtpty::NativePathStyle == vtpty::PathStyle::Posix);
#endif
    CHECK(vtpty::nativeDirectoryOpener().pathStyle() == vtpty::NativePathStyle);
}

#ifndef _WIN32

TEST_CASE("DirectoryHandle: a handle keeps its directory when the name is replaced", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const named = directory.path() / "a";
    std::filesystem::create_directory(named);
    auto opened = vtpty::nativeDirectoryOpener().open(named.string());
    REQUIRE(opened.has_value());

    std::filesystem::rename(named, directory.path() / "a.old");
    std::filesystem::create_directory_symlink("/", named);

    auto clock = core::platform::ManualClock {};
    auto created = vtpty::PipedProcessRunner::create(clock, {});
    REQUIRE(created.has_value());
    auto& runner = **created;
    auto printed = std::optional<std::string> {};
    auto const started = runner.start(vtpty::ProcessSpec { .argv = { "sh", "-c", "pwd -P" },
                                                           .workingDirectory = std::move(*opened),
                                                           .environment = { { "PATH", "/usr/bin:/bin" } },
                                                           .timeout = vtpty::ProcessTimeout { 30s },
                                                           .outputCap = std::size_t { 4096 } },
                                      [&printed](vtpty::ProcessToken, vtpty::ProcessExit exit) {
                                          printed = std::move(exit.standardOutput.bytes);
                                      });
    REQUIRE(started.has_value());
    for ([[maybe_unused]] auto const round: std::views::iota(0, 200))
    {
        if (printed)
            break;
        runner.pump(100ms);
    }
    REQUIRE(printed.has_value());
    CHECK(*printed == std::filesystem::canonical(directory.path() / "a.old").string() + "\n");
}

TEST_CASE("DirectoryHandle: resolvedPath follows symlinks", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const real = directory.path() / "real";
    std::filesystem::create_directory(real);
    std::filesystem::create_directory_symlink(real, directory.path() / "link");

    auto const opened = vtpty::nativeDirectoryOpener().open((directory.path() / "link").string());
    REQUIRE(opened.has_value());
    CHECK(opened->descriptor() >= 0);
    CHECK(opened->resolvedPath() == std::filesystem::canonical(real).string());

    auto const canonical = vtpty::nativeDirectoryOpener().canonical((directory.path() / "link").string());
    REQUIRE(canonical.has_value());
    CHECK(*canonical == std::filesystem::canonical(real).string());
}

TEST_CASE("DirectoryHandle: without a path from the descriptor, the canonical path is walked to",
          "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const real = directory.path() / "real";
    std::filesystem::create_directory(real);
    std::filesystem::create_directory_symlink(real, directory.path() / "link");
    auto const opener = vtpty::makeDirectoryOpener(vtpty::DescriptorPaths::Unavailable);

    auto const opened = opener->open((directory.path() / "link").string());
    REQUIRE(opened.has_value());
    auto const canonical = std::filesystem::canonical(real);
    CHECK(opened->resolvedPath() == canonical.string());
    // The descriptor is the directory the path names: the walk opened it, not the name.
    struct stat held {};
    struct stat named {};
    REQUIRE(::fstat(opened->descriptor(), &held) == 0);
    REQUIRE(::stat(canonical.c_str(), &named) == 0);
    CHECK(held.st_ino == named.st_ino);
    CHECK(held.st_dev == named.st_dev);

    auto const created = opener->createBeneath(*opened, "child");
    REQUIRE(created.has_value());
    CHECK(created->resolvedPath() == (canonical / "child").string());
}

TEST_CASE("DirectoryHandle: createBeneath creates one directory and follows no link", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto& opener = vtpty::nativeDirectoryOpener();
    auto const parent = opener.open(directory.path().string());
    REQUIRE(parent.has_value());

    auto const created = opener.createBeneath(*parent, "x");
    REQUIRE(created.has_value());
    CHECK(std::filesystem::is_directory(directory.path() / "x"));
    CHECK(created->resolvedPath() == (std::filesystem::canonical(directory.path()) / "x").string());
    // Again: it exists, and is opened.
    CHECK(opener.createBeneath(*parent, "x").has_value());

    std::ofstream { directory.path() / "file" } << "x";
    CHECK(opener.createBeneath(*parent, "file").error() == vtpty::DirectoryError::NotADirectory);

    std::filesystem::create_directory(directory.path() / "elsewhere");
    std::filesystem::create_directory_symlink(directory.path() / "elsewhere", directory.path() / "link");
    CHECK(opener.createBeneath(*parent, "link").error() == vtpty::DirectoryError::NotADirectory);

    for (auto const* const name: { "", ".", "..", "a/b" })
        CHECK(opener.createBeneath(*parent, name).error() == vtpty::DirectoryError::AccessDenied);
    CHECK_FALSE(std::filesystem::exists(directory.path() / "a"));
}

TEST_CASE("DirectoryHandle: an unbacked handle holds no descriptor", "[processrunner]")
{
    auto const handle = vtpty::DirectoryHandle::unbacked("/somewhere");
    CHECK(handle.descriptor() == -1);
    CHECK(handle.resolvedPath() == "/somewhere");
}

#endif

TEST_CASE("DirectoryHandle: a held directory may be renamed and removed, and tells it was removed",
          "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const a = directory.path() / "a";
    auto const aOld = directory.path() / "a.old";
    std::filesystem::create_directory(a);
    auto const held = vtpty::nativeDirectoryOpener().open(core::pathToUtf8(a));
    REQUIRE(held.has_value());

    CHECK_NOTHROW(std::filesystem::rename(a, aOld));
    CHECK_FALSE(held->isRemoved());
    CHECK(std::filesystem::remove(aOld));
    CHECK(held->isRemoved());
}

#ifndef _WIN32
TEST_CASE("DirectoryHandle: a held directory replaced by a new one at its name is removed", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const a = directory.path() / "a";
    std::filesystem::create_directory(a);
    auto const held = vtpty::nativeDirectoryOpener().open(core::pathToUtf8(a));
    REQUIRE(held.has_value());

    REQUIRE(std::filesystem::remove(a));
    REQUIRE(std::filesystem::create_directory(a));
    CHECK(held->isRemoved());
}

TEST_CASE("DirectoryHandle: isRemoved(int) judges a raw descriptor by what its path leads to",
          "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const a = directory.path() / "a";
    std::filesystem::create_directory(a);
    auto const fd = vtpty::OwnedFd { ::open(a.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
    REQUIRE(fd.isOpen());

    CHECK_FALSE(vtpty::isRemoved(fd.get()));
    CHECK(vtpty::pathOfDescriptor(fd.get()).has_value());
    std::filesystem::rename(a, directory.path() / "b");
    CHECK_FALSE(vtpty::isRemoved(fd.get()));
    REQUIRE(std::filesystem::remove(directory.path() / "b"));
    CHECK(vtpty::isRemoved(fd.get()));
}

TEST_CASE("DirectoryHandle: a directory whose path is longer than PATH_MAX is not called removed",
          "[processrunner]")
{
    // Reached one component at a time, as no single path names it: the kernel may not tell where it is, and
    // a directory that cannot be examined is not one that was removed.
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const component = std::string(200, 'd');
    auto held = vtpty::OwnedFd { ::open(directory.path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
    REQUIRE(held.isOpen());
    auto depth = std::size_t { 0 };
    for ([[maybe_unused]] auto const level: std::views::iota(0, (PATH_MAX / 200) + 2))
    {
        REQUIRE(::mkdirat(held.get(), component.c_str(), 0700) == 0);
        held = vtpty::OwnedFd { ::openat(held.get(), component.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
        REQUIRE(held.isOpen());
        ++depth;
    }
    REQUIRE(directory.path().string().size() + (depth * (component.size() + 1)) > PATH_MAX);

    CHECK_FALSE(vtpty::isRemoved(held.get()));
}
#endif

#ifdef _WIN32

namespace
{

using core::pathToUtf8;

using vtpty::testing::createJunction;

/// @return @p p's canonical path, in UTF-8: what a directory handle's resolvedPath() is compared with.
[[nodiscard]] std::string canonicalOf(std::filesystem::path const& p)
{
    return pathToUtf8(std::filesystem::canonical(p));
}

/// @return @p text with its ASCII letters upper-cased.
[[nodiscard]] std::string upperCased(std::string text)
{
    std::ranges::transform(text, text.begin(), [](char c) {
        return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
    });
    return text;
}

} // namespace

TEST_CASE("DirectoryHandle: open reads the canonical path from the handle", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const real = directory.path() / "real";
    std::filesystem::create_directory(real);
    auto& opener = vtpty::nativeDirectoryOpener();

    // Spelled with forward slashes, and in another case: the handle tells the true spelling.
    auto spelled = upperCased(pathToUtf8(real));
    std::ranges::replace(spelled, '\\', '/');
    auto const opened = opener.open(spelled);
    REQUIRE(opened.has_value());
    CHECK(opened->nativeHandle() != nullptr);
    CHECK(opened->resolvedPath() == canonicalOf(real));
    CHECK_FALSE(opened->resolvedPath().starts_with(R"(\\?\)"));

    auto const junction = directory.path() / "j";
    REQUIRE(createJunction(junction, real).has_value());
    auto const viaJunction = opener.open(pathToUtf8(junction));
    REQUIRE(viaJunction.has_value());
    CHECK(viaJunction->resolvedPath() == canonicalOf(real));
    CHECK(opener.canonical(pathToUtf8(junction)) == canonicalOf(real));

    auto const unavailable =
        vtpty::makeDirectoryOpener(vtpty::DescriptorPaths::Unavailable)->open(pathToUtf8(real));
    REQUIRE(unavailable.has_value());
    CHECK(unavailable->resolvedPath() == canonicalOf(real));
}

TEST_CASE("DirectoryHandle: open follows a directory symlink", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const real = directory.path() / "real";
    std::filesystem::create_directory(real);
    auto const link = directory.path() / "link";
    auto error = std::error_code {};
    std::filesystem::create_directory_symlink(real, link, error);
    if (error)
        SKIP("no symlink privilege");

    auto const opened = vtpty::nativeDirectoryOpener().open(pathToUtf8(link));
    REQUIRE(opened.has_value());
    CHECK(opened->resolvedPath() == canonicalOf(real));
}

TEST_CASE("DirectoryHandle: canonical resolves a file, and a missing path is Missing", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const& dir = directory.path();
    auto const file = dir / "file";
    std::ofstream { file } << "x";
    auto& opener = vtpty::nativeDirectoryOpener();

    CHECK(opener.canonical(pathToUtf8(file)) == canonicalOf(file));
    CHECK(opener.canonical(pathToUtf8(dir / "missing")).error() == vtpty::DirectoryError::Missing);
}

TEST_CASE("DirectoryHandle: a path longer than MAX_PATH", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const component = std::wstring(60, L'c');
    // The canonical spelling, so that a short (8.3) name in the temporary directory does not differ.
    auto const base = std::filesystem::canonical(directory.path());
    auto longPath = base;
    for ([[maybe_unused]] auto const level: std::views::iota(0, 6))
    {
        longPath /= component;
        auto const verbatim = L"\\\\?\\" + longPath.native();
        REQUIRE(CreateDirectoryW(verbatim.c_str(), nullptr) != FALSE);
    }
    REQUIRE(longPath.native().size() > MAX_PATH);

    {
        auto const opened = vtpty::nativeDirectoryOpener().open(pathToUtf8(longPath));
        REQUIRE(opened.has_value());
        CHECK(opened->resolvedPath() == pathToUtf8(longPath));
    }

    // ScopedTempDir removes by the plain spelling, which cannot reach this deep.
    auto error = std::error_code {};
    std::filesystem::remove_all(std::filesystem::path { L"\\\\?\\" + (base / component).native() }, error);
}

namespace
{

/// @return Why @p result is an error; none when it is a directory.
[[nodiscard]] std::optional<vtpty::DirectoryError> refusalOf(
    std::expected<vtpty::DirectoryHandle, vtpty::DirectoryError> const& result)
{
    if (result.has_value())
        return std::nullopt;
    return result.error();
}

} // namespace

TEST_CASE("DirectoryHandle: createBeneath creates one directory, and opens one already there",
          "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const& dir = directory.path();
    auto& opener = vtpty::nativeDirectoryOpener();
    auto const parent = opener.open(pathToUtf8(dir));
    REQUIRE(parent.has_value());

    auto const created = opener.createBeneath(*parent, "x");
    REQUIRE(created.has_value());
    CHECK(created->nativeHandle() != nullptr);
    CHECK(std::filesystem::is_directory(dir / "x"));
    CHECK(created->resolvedPath() == canonicalOf(dir) + "\\x");
    CHECK(opener.createBeneath(*parent, "x").has_value());
    // Case-insensitive, as Win32 names are: "X" opens "x".
    auto const upper = opener.createBeneath(*parent, "X");
    REQUIRE(upper.has_value());
    CHECK(upper->resolvedPath() == canonicalOf(dir) + "\\x");
    CHECK(std::ranges::distance(std::filesystem::directory_iterator { dir }) == 1);
}

TEST_CASE("DirectoryHandle: createBeneath refuses what stands in the way", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const& dir = directory.path();
    std::ofstream { dir / "file" } << "x";
    std::filesystem::create_directory(dir / "elsewhere");
    REQUIRE(createJunction(dir / "junction", dir / "elsewhere").has_value());
    auto& opener = vtpty::nativeDirectoryOpener();
    auto const parent = opener.open(pathToUtf8(dir));
    REQUIRE(parent.has_value());

    CHECK(refusalOf(opener.createBeneath(*parent, "file")) == vtpty::DirectoryError::NotADirectory);
    CHECK(refusalOf(opener.createBeneath(*parent, "junction")) == vtpty::DirectoryError::NotADirectory);
    CHECK(std::filesystem::is_empty(dir / "elsewhere"));
}

TEST_CASE("DirectoryHandle: createBeneath refuses a directory symlink", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const& dir = directory.path();
    std::filesystem::create_directory(dir / "elsewhere");
    auto error = std::error_code {};
    std::filesystem::create_directory_symlink(dir / "elsewhere", dir / "link", error);
    if (error)
        SKIP("no symlink privilege");
    auto& opener = vtpty::nativeDirectoryOpener();
    auto const parent = opener.open(pathToUtf8(dir));
    REQUIRE(parent.has_value());

    CHECK(refusalOf(opener.createBeneath(*parent, "link")) == vtpty::DirectoryError::NotADirectory);
    CHECK(std::filesystem::is_empty(dir / "elsewhere"));
}

TEST_CASE("DirectoryHandle: createBeneath refuses names Win32 spells differently", "[processrunner]")
{
    using namespace std::string_view_literals;
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const& dir = directory.path();
    auto& opener = vtpty::nativeDirectoryOpener();
    auto const parent = opener.open(pathToUtf8(dir));
    REQUIRE(parent.has_value());

    for (auto const name: { ""sv,
                            "."sv,
                            ".."sv,
                            "a/b"sv,
                            "a\\b"sv,
                            "x:stream"sv,
                            "x::$INDEX_ALLOCATION"sv,
                            "trail."sv,
                            "trail "sv,
                            "CON"sv,
                            "nul.txt"sv,
                            "COM1"sv,
                            "a?b"sv,
                            "a\0b"sv,
                            "\xff"sv })
    {
        CAPTURE(name);
        CHECK(refusalOf(opener.createBeneath(*parent, name)) == vtpty::DirectoryError::AccessDenied);
    }
    CHECK(std::filesystem::is_empty(dir));
    CHECK(refusalOf(opener.createBeneath(vtpty::DirectoryHandle::unbacked(canonicalOf(dir)), "x"))
          == vtpty::DirectoryError::AccessDenied);
    CHECK(std::filesystem::is_empty(dir));
}

TEST_CASE("DirectoryHandle: createBeneath follows the held parent, not its name", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const& dir = directory.path();
    std::filesystem::create_directory(dir / "a");
    std::filesystem::create_directory(dir / "elsewhere");
    auto& opener = vtpty::nativeDirectoryOpener();
    auto const parent = opener.open(pathToUtf8(dir / "a"));
    REQUIRE(parent.has_value());

    std::filesystem::rename(dir / "a", dir / "a.old");
    REQUIRE(createJunction(dir / "a", dir / "elsewhere").has_value());
    auto const created = opener.createBeneath(*parent, "child");

    REQUIRE(created.has_value());
    CHECK(std::filesystem::is_directory(dir / "a.old" / "child"));
    CHECK(std::filesystem::is_empty(dir / "elsewhere"));
    CHECK(created->resolvedPath() == canonicalOf(dir / "a.old") + "\\child");
}

TEST_CASE("DirectoryHandle: openBeneath refuses what is not one component beneath a directory",
          "[processrunner]")
{
    using namespace std::string_view_literals;
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const& dir = directory.path();
    auto const parent = vtpty::nativeDirectoryOpener().open(pathToUtf8(dir));
    REQUIRE(parent.has_value());

    for (auto const name: { L""sv, L"a\\b"sv, L"a/b"sv })
    {
        auto const opened = vtpty::openBeneath(parent->nativeHandle(),
                                               name,
                                               vtpty::BeneathEntry::DirectoryCreatedIfMissing,
                                               vtpty::HeldDirectoryAccess);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error() == DWORD { ERROR_ACCESS_DENIED });
    }
    auto const parentless = vtpty::openBeneath(
        nullptr, L"x", vtpty::BeneathEntry::DirectoryCreatedIfMissing, vtpty::HeldDirectoryAccess);
    REQUIRE_FALSE(parentless.has_value());
    CHECK(parentless.error() == DWORD { ERROR_ACCESS_DENIED });
    CHECK(std::filesystem::is_empty(dir));
}

TEST_CASE(
    "DirectoryHandle: openBeneath sharing reading alone keeps the entry from removal, and tells its kind",
    "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const& dir = directory.path();
    std::ofstream { dir / "key" } << "secret";
    std::filesystem::create_directory(dir / "sub");
    REQUIRE(createJunction(dir / "link", dir / "sub").has_value());
    auto const parent = vtpty::nativeDirectoryOpener().open(pathToUtf8(dir));
    REQUIRE(parent.has_value());
    auto const open = [&](std::wstring_view name, vtpty::BeneathSharing sharing) {
        return vtpty::openBeneath(parent->nativeHandle(),
                                  name,
                                  vtpty::BeneathEntry::Entry,
                                  GENERIC_READ | FILE_READ_ATTRIBUTES,
                                  sharing);
    };

    auto const held = open(L"key", vtpty::BeneathSharing::ReadOnly);
    REQUIRE(held.has_value());
    CHECK(vtpty::heldEntryKindOf(held->get()) == vtpty::HeldEntryKind::File);
    CHECK(DeleteFileW((dir / "key").c_str()) == FALSE);
    CHECK(GetLastError() == ERROR_SHARING_VIOLATION);
    // Another reader is let in.
    CHECK(open(L"key", vtpty::BeneathSharing::ReadOnly).has_value());

    auto const sub = open(L"sub", vtpty::BeneathSharing::All);
    REQUIRE(sub.has_value());
    CHECK(vtpty::heldEntryKindOf(sub->get()) == vtpty::HeldEntryKind::Directory);
    auto const link = open(L"link", vtpty::BeneathSharing::All);
    REQUIRE(link.has_value());
    CHECK(vtpty::heldEntryKindOf(link->get()) == vtpty::HeldEntryKind::ReparsePoint);
    CHECK(vtpty::isNameSurrogate(link->get()));
}

TEST_CASE("DirectoryHandle: createBeneath in a removed directory is Missing", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const a = directory.path() / "a";
    std::filesystem::create_directory(a);
    auto& opener = vtpty::nativeDirectoryOpener();
    auto const parent = opener.open(pathToUtf8(a));
    REQUIRE(parent.has_value());
    REQUIRE(std::filesystem::remove(a));
    REQUIRE(parent->isRemoved());

    // As mkdirat() in a removed directory is ENOENT on POSIX.
    CHECK(refusalOf(opener.createBeneath(*parent, "child")) == vtpty::DirectoryError::Missing);
}

TEST_CASE("DirectoryHandle: a directory removed while another handle holds it is Missing to open",
          "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const a = directory.path() / "a";
    std::filesystem::create_directory(a);
    auto& opener = vtpty::nativeDirectoryOpener();
    auto const held = opener.open(pathToUtf8(a));
    REQUIRE(held.has_value());

    // Legacy semantics leave it delete-pending at its path while it is held: NTFS refuses the open with
    // STATUS_DELETE_PENDING, an access error, but nothing is there to be denied.
    REQUIRE(vtpty::testing::removeLegacy(a).has_value());
    REQUIRE(held->isRemoved());
    CHECK(refusalOf(opener.open(pathToUtf8(a))) == vtpty::DirectoryError::Missing);
    CHECK(opener.canonical(pathToUtf8(a)) == std::unexpected(vtpty::DirectoryError::Missing));
}

TEST_CASE("DirectoryHandle: open refuses the device namespace", "[processrunner]")
{
    auto& opener = vtpty::nativeDirectoryOpener();
    for (auto const* const path: { "NUL", "COM1", "CON", R"(\\.\COM1)", R"(\\?\GLOBALROOT\Device)" })
    {
        CAPTURE(path);
        CHECK(refusalOf(opener.open(path)) == vtpty::DirectoryError::NotADirectory);
    }
}

TEST_CASE("DirectoryHandle: a held directory's parent may be removed, but not renamed", "[processrunner]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-directoryhandle" };
    auto const& dir = directory.path();
    std::filesystem::create_directories(dir / "a" / "b");
    auto const held = vtpty::nativeDirectoryOpener().open(pathToUtf8(dir / "a" / "b"));
    REQUIRE(held.has_value());

    // NTFS refuses to rename a directory while anything beneath it is open, whatever that was shared for;
    // POSIX allows it. A known Windows difference (the roadmap's "Known Windows differences").
    auto renamed = std::error_code {};
    std::filesystem::rename(dir / "a", dir / "a2", renamed);
    CHECK(renamed.value() == ERROR_ACCESS_DENIED);
    CHECK(std::filesystem::is_directory(dir / "a" / "b"));

    // Removing the tree, as `git worktree remove` does, succeeds: the held directory goes with it.
    auto removed = std::error_code {};
    std::filesystem::remove_all(dir / "a", removed);
    CHECK_FALSE(removed);
    CHECK_FALSE(std::filesystem::exists(dir / "a"));
    CHECK_FALSE(std::filesystem::exists(dir / "a" / "b"));
    CHECK(held->isRemoved());
}

TEST_CASE("DirectoryHandle: an unbacked handle holds no HANDLE", "[processrunner]")
{
    auto const handle = vtpty::DirectoryHandle::unbacked(R"(C:\somewhere)");
    CHECK(handle.nativeHandle() == nullptr);
    CHECK_FALSE(handle.isRemoved());
}

#endif
