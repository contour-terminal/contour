// SPDX-License-Identifier: Apache-2.0
#include <vtbackend/testing/ProcessFootprint.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <vector>

#ifdef __linux__
    #include <sys/types.h>
    #include <sys/wait.h>

    #include <unistd.h>
#endif

using namespace std::string_view_literals;
using vtbackend::testing::formatExtensionHostFootprints;
using vtbackend::testing::pagesFromStatm;
using vtbackend::testing::parentPidFromStat;
using vtbackend::testing::ProcessFootprint;
using vtbackend::testing::processIdFromEntry;
using vtbackend::testing::pssBytesFromSmapsRollup;
using vtbackend::testing::StatmPages;

namespace
{
template <typename T>
struct ParseCase
{
    std::string_view text;
    std::optional<T> expected;
};
} // namespace

TEST_CASE("ProcessFootprint.statm_reports_the_resident_and_shared_fields", "[bench]")
{
    struct StatmCase
    {
        std::string_view text;
        std::optional<StatmPages> expected;
    };
    constexpr auto Cases = std::array {
        StatmCase { .text = "12345 678 90 1 0 2 0\n",
                    .expected = StatmPages { .resident = 678, .shared = 90 } },
        StatmCase { .text = "  1 2 3", .expected = StatmPages { .resident = 2, .shared = 3 } },
        StatmCase { .text = "12345 678", .expected = std::nullopt },
        StatmCase { .text = "12345", .expected = std::nullopt },
        StatmCase { .text = "12345 x 1", .expected = std::nullopt },
        StatmCase { .text = "", .expected = std::nullopt },
    };
    for (auto const& testCase: Cases)
    {
        INFO(testCase.text);
        auto const pages = pagesFromStatm(testCase.text);
        REQUIRE(pages.has_value() == testCase.expected.has_value());
        if (pages)
        {
            CHECK(pages->resident == testCase.expected->resident);
            CHECK(pages->shared == testCase.expected->shared);
        }
    }
}

TEST_CASE("ProcessFootprint.smaps_rollup_reports_its_pss_line", "[bench]")
{
    constexpr auto Rollup =
        "55a0c0000000-7ffd00000000 ---p 00000000 00:00 0                          [rollup]\n"
        "Rss:               12000 kB\n"
        "Pss:                4321 kB\n"
        "Pss_Dirty:          1000 kB\n"
        "Pss_Anon:           2000 kB\n"sv;
    // A Pss_ line before the Pss line is not it.
    constexpr auto Reordered = "Pss_Anon:  7 kB\nPss:  3 kB\n"sv;
    constexpr auto Cases = std::array {
        ParseCase<std::size_t> { .text = Rollup, .expected = std::size_t { 4321 } * 1024 },
        ParseCase<std::size_t> { .text = Reordered, .expected = std::size_t { 3 } * 1024 },
        ParseCase<std::size_t> { .text = "Pss:\t0 kB", .expected = 0 },
        ParseCase<std::size_t> { .text = "Rss:  12 kB\nPss_Anon: 2 kB\n", .expected = std::nullopt },
        ParseCase<std::size_t> { .text = "Pss:  12 MB\n", .expected = std::nullopt },
        ParseCase<std::size_t> { .text = "Pss:  kB\n", .expected = std::nullopt },
        ParseCase<std::size_t> { .text = "", .expected = std::nullopt },
    };
    for (auto const& testCase: Cases)
    {
        INFO(testCase.text);
        CHECK(pssBytesFromSmapsRollup(testCase.text) == testCase.expected);
    }
}

TEST_CASE("ProcessFootprint.stat_reports_the_parent_after_the_command", "[bench]")
{
    constexpr auto Cases = std::array {
        ParseCase<std::int64_t> { .text = "4242 (contour-extensi) S 4200 4242 4200 0 -1 4194560\n",
                                  .expected = 4200 },
        // The command may hold blanks and parentheses of its own: it ends at the last ')'.
        ParseCase<std::int64_t> { .text = "17 (a) b (c)) R 1 17 17", .expected = 1 },
        ParseCase<std::int64_t> { .text = "17 (x) Z 0", .expected = 0 },
        ParseCase<std::int64_t> { .text = "17 (x) S", .expected = std::nullopt },
        ParseCase<std::int64_t> { .text = "17 (x) S y", .expected = std::nullopt },
        ParseCase<std::int64_t> { .text = "17 x S 1", .expected = std::nullopt },
        ParseCase<std::int64_t> { .text = "", .expected = std::nullopt },
    };
    for (auto const& testCase: Cases)
    {
        INFO(testCase.text);
        CHECK(parentPidFromStat(testCase.text) == testCase.expected);
    }
}

TEST_CASE("ProcessFootprint.only_numbers_name_processes", "[bench]")
{
    constexpr auto Cases = std::array {
        ParseCase<std::int64_t> { .text = "1", .expected = 1 },
        ParseCase<std::int64_t> { .text = "4242", .expected = 4242 },
        ParseCase<std::int64_t> { .text = "", .expected = std::nullopt },
        ParseCase<std::int64_t> { .text = "self", .expected = std::nullopt },
        ParseCase<std::int64_t> { .text = "12a", .expected = std::nullopt },
        ParseCase<std::int64_t> { .text = "-1", .expected = std::nullopt },
    };
    for (auto const& testCase: Cases)
    {
        INFO(testCase.text);
        CHECK(processIdFromEntry(testCase.text) == testCase.expected);
    }
}

TEST_CASE("ProcessFootprint.footprints_add_up", "[bench]")
{
    constexpr auto Both = ProcessFootprint { .rss = 10, .shared = 2, .pss = 4 }
                          + ProcessFootprint { .rss = 5, .shared = 1, .pss = 3 };
    CHECK(Both.rss == 15);
    CHECK(Both.shared == 3);
    CHECK(Both.pss == std::size_t { 7 });
    // A proportional set that one of them does not state leaves the sum's unstated too.
    constexpr auto OneUnstated = ProcessFootprint { .rss = 10, .shared = 2, .pss = 4 }
                                 + ProcessFootprint { .rss = 5, .shared = 1, .pss = std::nullopt };
    CHECK(OneUnstated.rss == 15);
    CHECK_FALSE(OneUnstated.pss.has_value());
}

TEST_CASE("ProcessFootprint.report_names_the_hosts_and_their_sums", "[bench]")
{
    constexpr auto MiB = std::size_t { 1024 } * 1024;
    constexpr auto Readable = std::array {
        ProcessFootprint { .rss = 20 * MiB, .shared = 4 * MiB, .pss = 8 * MiB },
        ProcessFootprint { .rss = 10 * MiB, .shared = 2 * MiB, .pss = (4 * MiB) + (MiB / 2) },
    };
    constexpr auto Undumpable = std::array {
        ProcessFootprint { .rss = 20 * MiB, .shared = 4 * MiB, .pss = std::nullopt },
        ProcessFootprint { .rss = MiB, .shared = MiB, .pss = MiB },
    };
    struct FormatCase
    {
        std::span<ProcessFootprint const> measured;
        std::size_t unreadable;
        std::string_view expected;
    };
    auto const cases = std::array {
        FormatCase { .measured = {}, .unreadable = 0, .expected = "" },
        FormatCase { .measured = {},
                     .unreadable = 2,
                     .expected = "; with 2 extension host(s), all exited before being read" },
        FormatCase { .measured = Readable,
                     .unreadable = 0,
                     .expected =
                         "; with 2 extension host(s): RSS 30.0 MiB (6.0 MiB shared), private 24.0 MiB, "
                         "PSS 12.5 MiB" },
        FormatCase { .measured = Undumpable,
                     .unreadable = 0,
                     .expected =
                         "; with 2 extension host(s): RSS 21.0 MiB (5.0 MiB shared), private 16.0 MiB, "
                         "PSS not readable" },
        FormatCase { .measured = std::span { Readable }.first(1),
                     .unreadable = 1,
                     .expected =
                         "; with 1 extension host(s): RSS 20.0 MiB (4.0 MiB shared), private 16.0 MiB, "
                         "PSS 8.0 MiB "
                         "(1 more exited before being read)" },
    };
    for (auto const& testCase: cases)
    {
        INFO(testCase.expected);
        CHECK(formatExtensionHostFootprints(testCase.measured, testCase.unreadable) == testCase.expected);
    }
}

#ifdef __linux__
TEST_CASE("ProcessFootprint.reads_this_process_and_finds_its_child", "[bench]")
{
    auto const own = vtbackend::testing::footprintOf(getpid());
    REQUIRE(own.has_value());
    CHECK(own->rss > 0);
    CHECK(own->shared <= own->rss);
    CHECK(own->pss.has_value()); // This process is dumpable: its own smaps_rollup is open to it.

    // A child that waits until its end of the pipe is closed, so that it is there while it is looked for.
    auto pipeEnds = std::array<int, 2> {};
    REQUIRE(::pipe(pipeEnds.data()) == 0);
    auto const [readEnd, writeEnd] = pipeEnds;
    auto const child = ::fork();
    REQUIRE(child != -1);
    if (child == 0)
    {
        ::close(writeEnd);
        auto byte = char {};
        while (::read(readEnd, &byte, 1) == -1 && errno == EINTR)
            continue; // Only async-signal-safe calls between fork() and _exit().
        ::_exit(0);
    }
    ::close(readEnd);

    auto const children = vtbackend::testing::childProcesses(getpid());
    auto const childFootprint = vtbackend::testing::footprintOf(child);

    ::close(writeEnd);
    auto status = 0;
    auto const reaped = ::waitpid(child, &status, 0);

    CHECK(std::ranges::contains(children, child));
    REQUIRE(childFootprint.has_value());
    CHECK(childFootprint->rss > 0);
    CHECK(reaped == child);
    CHECK(WIFEXITED(status));
    // Reaped, it is no child any more.
    CHECK_FALSE(std::ranges::contains(vtbackend::testing::childProcesses(getpid()), child));
}
#endif
