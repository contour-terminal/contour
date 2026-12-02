// SPDX-License-Identifier: Apache-2.0
#include <vtpty/DirectoryHandle.hpp>
#include <vtpty/ProcessRunner.hpp>

#include <core/Utf8Path.hpp>
#include <core/platform/Clock.hpp>
#include <core/testing/ScopedTempDir.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <future>
#include <ranges>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using vtpty::ProcessCompletion;
using vtpty::ProcessExit;
using vtpty::ProcessSpec;
using vtpty::ProcessToken;

namespace
{
constexpr auto OneMebibyte = std::size_t { 1024 } * 1024;

/// A program that prints "x" and a newline, and ends, and the PATH it is found on.
struct PrintsX
{
    std::vector<std::string> argv;
    std::string path;
};

/// @param directory Where the program may be put.
/// @return `sh` on the system's PATH on POSIX; on Windows the runner probe -- a console program that runs its
///         arguments as verbs -- copied into @p directory, which is its PATH.
[[nodiscard]] PrintsX printsX([[maybe_unused]] std::filesystem::path const& directory)
{
#ifdef _WIN32
    std::filesystem::copy_file(std::filesystem::path { VTPTY_PROCESS_RUNNER_PROBE },
                               directory / "probe.exe",
                               std::filesystem::copy_options::overwrite_existing);
    return { .argv = { "probe", "out", "x" }, .path = core::pathToUtf8(directory) };
#else
    return { .argv = { "sh", "-c", "echo x" }, .path = "/usr/bin:/bin" };
#endif
}
} // namespace

TEST_CASE("ThreadedProcessRunner: runs to completion", "[processrunner][threading]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-processrunner" };
    auto program = printsX(directory.path());
    auto opened = vtpty::nativeDirectoryOpener().open(core::pathToUtf8(directory.path()));
    REQUIRE(opened.has_value());
    auto exited = std::promise<ProcessExit> {};
    auto future = exited.get_future();
    {
        auto runner = vtpty::ThreadedProcessRunner::create(core::platform::defaultSteadyClock(), {});
        REQUIRE(runner.has_value());
        auto const started = (*runner)->start(
            ProcessSpec { .argv = std::move(program.argv),
                          .workingDirectory = std::move(*opened),
                          .environment = { { "PATH", std::move(program.path) } },
                          .timeout = vtpty::ProcessTimeout { 30s },
                          .outputCap = OneMebibyte },
            [&exited](ProcessToken, ProcessExit exit) { exited.set_value(std::move(exit)); });
        REQUIRE(started.has_value());
        auto const exit = future.get();
        CHECK(exit.completion == ProcessCompletion::Exited);
        CHECK(exit.standardOutput.bytes == "x\n");
    } // Destruction joins the thread.
}

TEST_CASE("ThreadedProcessRunner: a process that ends as it is started is noticed at once",
          "[processrunner][threading]")
{
    // A leader that exits before the runner has it in its table must not have its exit missed: it would be
    // waited for until its timeout, which is far longer than the whole case.
    constexpr auto Processes = 200;
    auto const directory = core::testing::ScopedTempDir { "contour-processrunner" };
    auto const program = printsX(directory.path());
    auto runner = vtpty::ThreadedProcessRunner::create(core::platform::defaultSteadyClock(), {});
    REQUIRE(runner.has_value());
    auto ended = std::atomic<int> { 0 };
    auto timedOut = std::atomic<int> { 0 };
    for ([[maybe_unused]] auto const round: std::views::iota(0, Processes))
    {
        auto opened = vtpty::nativeDirectoryOpener().open(core::pathToUtf8(directory.path()));
        REQUIRE(opened.has_value());
        auto const started = (*runner)->start(ProcessSpec { .argv = program.argv,
                                                            .workingDirectory = std::move(*opened),
                                                            .environment = { { "PATH", program.path } },
                                                            .timeout = vtpty::ProcessTimeout { 120s },
                                                            .outputCap = OneMebibyte },
                                              [&](ProcessToken, ProcessExit const& exit) {
                                                  if (exit.completion != ProcessCompletion::Exited)
                                                      ++timedOut;
                                                  ++ended;
                                              });
        REQUIRE(started.has_value());
    }
    auto const deadline = std::chrono::steady_clock::now() + 60s;
    while (ended.load() < Processes && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    CHECK(ended.load() == Processes);
    CHECK(timedOut.load() == 0);
}
