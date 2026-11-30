// SPDX-License-Identifier: Apache-2.0
#pragma once

// What `bench-headless memory` reads from Linux's /proc: pure functions over the files' text, table-tested,
// and beneath them the few that read the files, on Linux only.

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef __linux__
    #include <sys/types.h>

    #include <unistd.h>
#endif

namespace vtbackend::testing
{

/// What a process costs in memory, in bytes.
struct ProcessFootprint
{
    std::size_t rss = 0;    ///< Its resident set: every page it maps and has in memory, shared ones whole.
    std::size_t shared = 0; ///< The part of its resident set that is file-backed or shared memory.
    /// Its proportional set: each page divided by the number of processes mapping it. None where it is not
    /// readable: an extension host makes itself undumpable, which closes its smaps_rollup to its parent.
    std::optional<std::size_t> pss;

    /// @return The footprints of two processes together; their proportional set only where both state one.
    [[nodiscard]] constexpr ProcessFootprint operator+(ProcessFootprint const& other) const noexcept
    {
        return ProcessFootprint { .rss = rss + other.rss,
                                  .shared = shared + other.shared,
                                  .pss =
                                      pss && other.pss ? std::optional { *pss + *other.pss } : std::nullopt };
    }
};

/// What /proc/<pid>/statm states, in pages.
struct StatmPages
{
    std::size_t resident = 0; ///< The resident set.
    std::size_t shared = 0;   ///< Its file-backed and shared-memory part.
};

namespace detail
{
    /// @return @p text without its leading blanks (spaces and tabs).
    [[nodiscard]] constexpr std::string_view skipBlanks(std::string_view text) noexcept
    {
        auto const start = text.find_first_not_of(" \t");
        return start == std::string_view::npos ? std::string_view {} : text.substr(start);
    }

    /// Reads the decimal number @p text starts with.
    /// @return The number and the text after it; none where @p text does not start with one.
    template <typename T>
    [[nodiscard]] constexpr std::optional<std::pair<T, std::string_view>> leadingNumber(
        std::string_view text) noexcept
    {
        auto value = T {};
        auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc {})
            return std::nullopt;
        return std::pair { value, text.substr(static_cast<std::size_t>(end - text.data())) };
    }
} // namespace detail

/// @param statm The text of /proc/<pid>/statm: "size resident shared text lib data dt", in pages.
/// @return The resident and shared pages it states; none where it is not statm's.
[[nodiscard]] constexpr std::optional<StatmPages> pagesFromStatm(std::string_view statm) noexcept
{
    auto const size = detail::leadingNumber<std::size_t>(detail::skipBlanks(statm));
    if (!size)
        return std::nullopt;
    auto const resident = detail::leadingNumber<std::size_t>(detail::skipBlanks(size->second));
    if (!resident)
        return std::nullopt;
    auto const shared = detail::leadingNumber<std::size_t>(detail::skipBlanks(resident->second));
    if (!shared)
        return std::nullopt;
    return StatmPages { .resident = resident->first, .shared = shared->first };
}

/// @param smapsRollup The text of /proc/<pid>/smaps_rollup, whose "Pss:" line reads "Pss:  1234 kB".
/// @return The proportional set it reports, in bytes; none where it has no such line.
[[nodiscard]] constexpr std::optional<std::size_t> pssBytesFromSmapsRollup(
    std::string_view smapsRollup) noexcept
{
    constexpr auto Key = std::string_view { "Pss:" };
    for (auto const range: smapsRollup | std::views::split('\n'))
    {
        auto const line = std::string_view { range.begin(), range.end() };
        if (!line.starts_with(Key)) // Pss_Anon:, Pss_File: and the rest share the prefix but not the colon.
            continue;
        auto const kibibytes =
            detail::leadingNumber<std::size_t>(detail::skipBlanks(line.substr(Key.size())));
        if (!kibibytes || detail::skipBlanks(kibibytes->second) != "kB")
            return std::nullopt;
        return kibibytes->first * 1024;
    }
    return std::nullopt;
}

/// @param stat The text of /proc/<pid>/stat: "pid (comm) state ppid ...", where comm may itself hold
///             blanks and parentheses, and so ends at the last ')'.
/// @return The parent's process ID it reports; none where it is not stat's.
[[nodiscard]] constexpr std::optional<std::int64_t> parentPidFromStat(std::string_view stat) noexcept
{
    auto const commEnd = stat.rfind(')');
    if (commEnd == std::string_view::npos)
        return std::nullopt;
    auto const afterComm = detail::skipBlanks(stat.substr(commEnd + 1));
    auto const stateEnd = afterComm.find_first_of(" \t");
    if (stateEnd == 0 || stateEnd == std::string_view::npos)
        return std::nullopt;
    auto const parent = detail::leadingNumber<std::int64_t>(detail::skipBlanks(afterComm.substr(stateEnd)));
    if (!parent)
        return std::nullopt;
    return parent->first;
}

/// @param name An entry of /proc.
/// @return The ID of the process it names; none where it names none, not being a decimal number.
[[nodiscard]] constexpr std::optional<std::int64_t> processIdFromEntry(std::string_view name) noexcept
{
    if (name.empty() || name.front() < '0' || name.front() > '9') // from_chars() would take a sign.
        return std::nullopt;
    auto const id = detail::leadingNumber<std::int64_t>(name);
    if (!id || !id->second.empty())
        return std::nullopt;
    return id->first;
}

/// What `bench-headless memory` reports of the extension hosts it started.
/// @param measured   The footprint of each host that was measured.
/// @param unreadable How many more were found whose footprint could not be read, having exited.
/// @return The report's tail, "; with N extension host(s): RSS x MiB (y MiB shared), private z MiB, PSS w
/// MiB",
///         the sums of @p measured, where private is RSS less shared -- what the hosts cost on their own --
///         and PSS reads "not readable" unless every host states one; without sums where none was measured;
///         empty for no hosts.
[[nodiscard]] inline std::string formatExtensionHostFootprints(std::span<ProcessFootprint const> measured,
                                                               std::size_t unreadable)
{
    if (measured.empty())
        return unreadable == 0
                   ? std::string {}
                   : std::format("; with {} extension host(s), all exited before being read", unreadable);
    auto const mebibytes = [](std::size_t bytes) {
        return static_cast<double>(bytes) / (1024.0 * 1024.0);
    };
    auto const total =
        std::ranges::fold_left(measured, ProcessFootprint { .rss = 0, .shared = 0, .pss = 0 }, std::plus {});
    auto text = std::format(
        "; with {} extension host(s): RSS {:.1f} MiB ({:.1f} MiB shared), private {:.1f} MiB, PSS {}",
        measured.size(),
        mebibytes(total.rss),
        mebibytes(total.shared),
        mebibytes(total.rss - total.shared),
        total.pss ? std::format("{:.1f} MiB", mebibytes(*total.pss)) : std::string { "not readable" });
    if (unreadable != 0)
        text += std::format(" ({} more exited before being read)", unreadable);
    return text;
}

#ifdef __linux__
namespace detail
{
    /// @return The text of @p path, a file under /proc; none where it cannot be read.
    [[nodiscard]] inline std::optional<std::string> readProcFile(std::filesystem::path const& path)
    {
        auto file = std::ifstream { path, std::ios::binary };
        if (!file)
            return std::nullopt;
        return std::string { std::istreambuf_iterator<char> { file }, std::istreambuf_iterator<char> {} };
    }

    /// @return The size of a page of memory, in bytes.
    [[nodiscard]] inline std::size_t pageBytes()
    {
        return static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    }
} // namespace detail

/// @return The resident pages of process @p process, as /proc/<process>/statm states them now; none where it
///         cannot be read.
/// @param process What names the process under /proc: its ID, or "self".
[[nodiscard]] inline std::optional<StatmPages> statmPagesOf(std::string_view process)
{
    return detail::readProcFile(std::filesystem::path { "/proc" } / process / "statm")
        .and_then([](std::string const& statm) { return pagesFromStatm(statm); });
}

/// @return The process's own resident set in bytes, as the kernel counts it now; none where it does not say.
[[nodiscard]] inline std::optional<std::size_t> ownResidentBytes()
{
    return statmPagesOf("self").transform(
        [](StatmPages pages) { return pages.resident * detail::pageBytes(); });
}

/// @return Process @p pid's footprint, as /proc/<pid>/statm and smaps_rollup state it now, the latter where
///         it is readable; none where statm cannot be read, as when the process has exited.
[[nodiscard]] inline std::optional<ProcessFootprint> footprintOf(pid_t pid)
{
    auto const process = std::to_string(pid);
    auto const pages = statmPagesOf(process);
    if (!pages)
        return std::nullopt;
    return ProcessFootprint {
        .rss = pages->resident * detail::pageBytes(),
        .shared = pages->shared * detail::pageBytes(),
        .pss = detail::readProcFile(std::filesystem::path { "/proc" } / process / "smaps_rollup")
                   .and_then([](std::string const& rollup) { return pssBytesFromSmapsRollup(rollup); }),
    };
}

/// @return The processes whose parent is @p parent now, as each /proc/<pid>/stat states it. A process that
///         exits during the scan is left out, and an error reading /proc ends the scan, never throwing.
[[nodiscard]] inline std::vector<pid_t> childProcesses(pid_t parent)
{
    auto children = std::vector<pid_t> {};
    auto error = std::error_code {};
    auto entry = std::filesystem::directory_iterator { "/proc", error };
    while (!error && entry != std::filesystem::directory_iterator {})
    {
        auto const id = processIdFromEntry(entry->path().filename().string());
        auto const parentOfEntry =
            id ? detail::readProcFile(entry->path() / "stat").and_then([](std::string const& stat) {
                return parentPidFromStat(stat);
            })
               : std::nullopt;
        if (parentOfEntry == static_cast<std::int64_t>(parent))
            children.push_back(static_cast<pid_t>(*id));
        entry.increment(error);
    }
    return children;
}
#endif

} // namespace vtbackend::testing
