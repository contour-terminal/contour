// SPDX-License-Identifier: Apache-2.0
#include <core/testing/ScopedTempDir.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <vthost/FilePrivacy.hpp>

#ifndef _WIN32
    #include <sys/stat.h>

    #include <fcntl.h>
#endif

#ifdef _WIN32
// clang-format off
    #include <winsock2.h>
    #include <windows.h>
    #include <aclapi.h>
// clang-format on
#endif

using namespace vthost;
namespace fs = std::filesystem;

TEST_CASE("NativeFilePrivacy leaves a file to its owner alone", "[vthost][snapshot][privacy]")
{
    auto const dir = core::testing::ScopedTempDir { "contour-privacy" };
    auto const file = dir.path() / "snapshot";
    auto const folder = dir.path() / "folder";
    std::ofstream { file } << "x";
    fs::create_directory(folder);

    REQUIRE(NativeFilePrivacy::instance().restrictToOwner(file, PrivateEntry::File));
    REQUIRE(NativeFilePrivacy::instance().restrictToOwner(folder, PrivateEntry::Directory));

#ifndef _WIN32
    CHECK(fs::status(file).permissions() == (fs::perms::owner_read | fs::perms::owner_write));
    CHECK(fs::status(folder).permissions() == fs::perms::owner_all);
#else
    auto dacl = PACL { nullptr };
    auto descriptor = PSECURITY_DESCRIPTOR { nullptr };
    REQUIRE(GetNamedSecurityInfoW(file.c_str(),
                                  SE_FILE_OBJECT,
                                  DACL_SECURITY_INFORMATION,
                                  nullptr,
                                  nullptr,
                                  &dacl,
                                  nullptr,
                                  &descriptor)
            == ERROR_SUCCESS);
    auto control = SECURITY_DESCRIPTOR_CONTROL {};
    auto revision = DWORD {};
    REQUIRE(GetSecurityDescriptorControl(descriptor, &control, &revision));
    CHECK((control & SE_DACL_PROTECTED) != 0);
    CHECK(dacl->AceCount == 1);
    LocalFree(descriptor);
#endif
}

TEST_CASE("NativeFilePrivacy reports a path it cannot restrict", "[vthost][snapshot][privacy]")
{
    auto const dir = core::testing::ScopedTempDir { "contour-privacy" };
    auto const result =
        NativeFilePrivacy::instance().restrictToOwner(dir.path() / "missing", PrivateEntry::File);
    REQUIRE_FALSE(result);
    CHECK_FALSE(result.error().empty());
}

TEST_CASE("a private file must be the user's own and closed to everyone else", "[vthost][privacy]")
{
    auto const path = fs::path { "/state/tls/default.pem" };
    CHECK(checkPrivateFile(FileOwnership { .ownerId = 1000, .mode = 0600 }, 1000, path));
    CHECK(checkPrivateFile(FileOwnership { .ownerId = 1000, .mode = 0400 }, 1000, path));

    // Another user's file: planted by them, whatever its mode.
    auto const foreign = checkPrivateFile(FileOwnership { .ownerId = 1001, .mode = 0600 }, 1000, path);
    REQUIRE_FALSE(foreign);
    CHECK(foreign.error().contains("belongs to user 1001"));
    CHECK(foreign.error().contains(path.string()));

    // Ours, but open to the group or to others, for reading or for writing.
    for (auto const mode: { 0640U, 0604U, 0620U, 0602U, 0644U, 0660U, 0666U })
    {
        auto const lax = checkPrivateFile(FileOwnership { .ownerId = 1000, .mode = mode }, 1000, path);
        REQUIRE_FALSE(lax);
        CHECK(lax.error().contains("chmod 600"));
    }
}

TEST_CASE("a private Windows entry is the user's, with a protected DACL letting nobody else in",
          "[vthost][privacy]")
{
    auto const path = fs::path { "C:/state/consent" };
    auto const principal =
        SecurityPrincipal { .user = "S-1-5-21-1-2-3-1001", .defaultOwner = "S-1-5-32-544" };
    auto const ownDacl =
        std::vector<AccessEntry> { { .kind = AccessEntryKind::Allow, .trustee = principal.user } };
    auto const describe =
        [&](std::string owner, AclInheritance inheritance, std::optional<std::vector<AccessEntry>> dacl) {
            return SecurityDescription { .owner = std::move(owner),
                                         .inheritance = inheritance,
                                         .dacl = std::move(dacl) };
        };

    struct Row
    {
        std::string_view name;
        SecurityDescription entry;
        SecurityCheck check;
        std::string_view refusal; ///< Empty: accepted.
    };
    auto const rows = std::vector<Row> {
        { "what restrictToOwner() writes",
          describe(principal.user, AclInheritance::Protected, ownDacl),
          SecurityCheck::OwnerAndDacl,
          "" },
        { "owned by the token's default owner",
          describe(principal.defaultOwner, AclInheritance::Protected, ownDacl),
          SecurityCheck::OwnerAndDacl,
          "" },
        { "a deny entry only takes away",
          describe(principal.user,
                   AclInheritance::Protected,
                   std::vector<AccessEntry> { ownDacl[0],
                                              { .kind = AccessEntryKind::Deny, .trustee = "S-1-1-0" } }),
          SecurityCheck::OwnerAndDacl,
          "" },
        { "another user's, before it is restricted",
          describe("S-1-5-21-1-2-3-1002", AclInheritance::Inherited, std::nullopt),
          SecurityCheck::OwnerOnly,
          "belongs to S-1-5-21-1-2-3-1002" },
        { "another user's, whatever its DACL",
          describe("S-1-5-21-1-2-3-1002", AclInheritance::Protected, ownDacl),
          SecurityCheck::OwnerAndDacl,
          "belongs to" },
        { "ours, not yet restricted, for the owner check",
          describe(principal.user, AclInheritance::Inherited, std::nullopt),
          SecurityCheck::OwnerOnly,
          "" },
        { "a NULL DACL lets everyone in",
          describe(principal.user, AclInheritance::Protected, std::nullopt),
          SecurityCheck::OwnerAndDacl,
          "open to everyone" },
        { "an inherited DACL",
          describe(principal.user, AclInheritance::Inherited, ownDacl),
          SecurityCheck::OwnerAndDacl,
          "inherits" },
        { "another trustee let in",
          describe(principal.user,
                   AclInheritance::Protected,
                   std::vector<AccessEntry> {
                       ownDacl[0], { .kind = AccessEntryKind::Allow, .trustee = "S-1-5-21-1-2-3-1002" } }),
          SecurityCheck::OwnerAndDacl,
          "lets S-1-5-21-1-2-3-1002 in" },
        { "an entry of a kind restrictToOwner() never writes",
          describe(principal.user,
                   AclInheritance::Protected,
                   std::vector<AccessEntry> { ownDacl[0], AccessEntry {} }),
          SecurityCheck::OwnerAndDacl,
          "lets" },
    };
    for (auto const& row: rows)
    {
        INFO(row.name);
        auto const verdict = checkPrivateSecurity(row.entry, principal, row.check, path);
        if (row.refusal.empty())
            CHECK(verdict.has_value());
        else
        {
            REQUIRE_FALSE(verdict.has_value());
            CHECK(verdict.error().contains(row.refusal));
        }
    }
}

#ifndef _WIN32
TEST_CASE("NativeFilePrivacy reads a private file and refuses a lax one", "[vthost][privacy]")
{
    auto const dir = core::testing::ScopedTempDir { "contour-privacy" };
    auto const file = dir.path() / "identity.pem";
    std::ofstream { file } << "secret";

    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
    CHECK(NativeFilePrivacy::instance().readPrivateFile(file) == std::string { "secret" });

    fs::permissions(file,
                    fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read
                        | fs::perms::others_read,
                    fs::perm_options::replace);
    auto const lax = NativeFilePrivacy::instance().readPrivateFile(file);
    REQUIRE_FALSE(lax);
    CHECK(lax.error().contains("mode 0644"));

    // Neither a link to it, nor something that is not a file.
    auto const link = dir.path() / "link.pem";
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
    fs::create_symlink(file, link);
    CHECK_FALSE(NativeFilePrivacy::instance().readPrivateFile(link));
    CHECK_FALSE(NativeFilePrivacy::instance().readPrivateFile(dir.path()));
    CHECK_FALSE(NativeFilePrivacy::instance().readPrivateFile(dir.path() / "missing"));
}

TEST_CASE(
    "readPrivateFileAt refuses a FIFO without waiting, a non-regular file, a link and an oversized file",
    "[vthost][privacy]")
{
    auto const dir = core::testing::ScopedTempDir { "contour-privacy" };
    auto const read = [&](std::string const& name) {
        return readPrivateFileAt(AT_FDCWD, (dir.path() / name).string(), dir.path() / name);
    };

    // A FIFO with no writer: a blocking open would never return.
    auto const fifo = dir.path() / "fifo";
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    auto const fromFifo = read("fifo");
    REQUIRE_FALSE(fromFifo);
    CHECK(fromFifo.error().contains("not a regular file"));

    // A directory.
    fs::create_directory(dir.path() / "folder");
    fs::permissions(dir.path() / "folder", fs::perms::owner_all, fs::perm_options::replace);
    CHECK_FALSE(read("folder"));

    // A link to a private file is not followed.
    auto const file = dir.path() / "key";
    std::ofstream { file } << "secret";
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
    fs::create_symlink(file, dir.path() / "link");
    CHECK_FALSE(read("link"));
    CHECK(read("key") == std::string { "secret" });

    // At the limit it is read; one byte beyond, refused.
    auto const big = dir.path() / "big";
    std::ofstream { big } << std::string(PrivateFileSizeLimit, 'x');
    fs::permissions(big, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
    CHECK(read("big").value_or(std::string {}).size() == PrivateFileSizeLimit);
    std::ofstream { big, std::ios::app } << 'x';
    auto const tooBig = read("big");
    REQUIRE_FALSE(tooBig);
    CHECK(tooBig.error().contains("larger than"));
}
#endif

#ifdef _WIN32
TEST_CASE("NativeFilePrivacy reads a file only once it is the user's alone", "[vthost][privacy]")
{
    auto const dir = core::testing::ScopedTempDir { "contour-privacy" };
    auto const file = dir.path() / "identity.pem";
    std::ofstream { file } << "secret";

    // As made, it inherits its DACL from the directory: whoever may change that may let others in.
    auto const inherited = NativeFilePrivacy::instance().readPrivateFile(file);
    REQUIRE_FALSE(inherited);
    CHECK(inherited.error().contains("inherits"));

    REQUIRE(NativeFilePrivacy::instance().restrictToOwner(file, PrivateEntry::File));
    CHECK(NativeFilePrivacy::instance().readPrivateFile(file) == std::string { "secret" });
    CHECK_FALSE(NativeFilePrivacy::instance().readPrivateFile(dir.path()));
    CHECK_FALSE(NativeFilePrivacy::instance().readPrivateFile(dir.path() / "missing"));
}
#endif
