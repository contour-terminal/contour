// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/AgentRecord.hpp>
#include <contour/cli/ExitStatus.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
    #include <sys/file.h>
    #include <sys/stat.h>

    #include <cerrno>

    #include <fcntl.h>
    #include <unistd.h>
#endif

using namespace std::string_view_literals;
using namespace contour::cli;

namespace
{

/// Keeps what was appended, per file; can be told to fail.
class MemoryAppender final: public IRecordAppender
{
  public:
    [[nodiscard]] std::expected<void, std::string> append(std::filesystem::path const& file,
                                                          std::string_view bytes) override
    {
        if (failure)
            return std::unexpected(*failure);
        files[file] += bytes;
        return {};
    }

    std::map<std::filesystem::path, std::string> files;
    std::optional<std::string> failure;
};

struct Outcome
{
    int status = 0;
    std::string err;
};

/// @return Where the ledger is written.
[[nodiscard]] std::filesystem::path ledger()
{
    return std::filesystem::path { "state" } / AgentRunsFileName;
}

[[nodiscard]] Outcome record(MemoryAppender& appender, std::string_view line, uint32_t format = RecordFormat)
{
    auto err = std::ostringstream {};
    auto const status = runAgentRecord(
        RecordRequest { .line = std::string { line }, .format = format }, ledger(), appender, err);
    return Outcome { .status = status, .err = err.str() };
}

} // namespace

TEST_CASE("a run record is appended as one compact line", "[cli][agent][record]")
{
    auto appender = MemoryAppender {};
    REQUIRE(record(appender, R"({"format":1,"run":"pr-1","stats":null})").status == 0);
    // Pretty-printed, with a line break inside a string: still one line.
    REQUIRE(record(appender, "{\n  \"format\": 1,\n  \"run\": \"pr-2\",\n  \"note\": \"a\\nb\"\n}").status
            == 0);
    CHECK(appender.files[ledger()]
          == "{\"format\":1,\"run\":\"pr-1\",\"stats\":null}\n"
             "{\"format\":1,\"run\":\"pr-2\",\"note\":\"a\\nb\"}\n");
}

TEST_CASE("what is no run record of the format is refused", "[cli][agent][record]")
{
    auto appender = MemoryAppender {};
    for (auto const line: { "not json"sv, "[1,2]"sv, R"({"run":"pr-1"})"sv, R"({"format":2})"sv, ""sv })
    {
        CAPTURE(line);
        auto const outcome = record(appender, line);
        CHECK(outcome.status == exitCode(ExitStatus::BadUsage));
        CHECK(outcome.err.starts_with("not a run record"));
    }
    auto const otherFormat = record(appender, R"({"format":2})", 2);
    CHECK(otherFormat.err == "unsupported record format 2; this contour writes 1\n");
    CHECK(appender.files.empty());
}

TEST_CASE("a record is appended as written, only compacted", "[cli][agent][record]")
{
    // What a document would round or collapse stays as the extension wrote it.
    for (auto const& [line, expected]: {
             std::pair { R"({"format":1,"id":9007199254740993})"sv,
                         R"({"format":1,"id":9007199254740993})"sv },
             std::pair { R"({"format":1,"big":12345678901234567890})"sv,
                         R"({"format":1,"big":12345678901234567890})"sv },
             std::pair { "  {\"format\" : 1,\n \"run\" : \"x y\"}  \r\n"sv, R"({"format":1,"run":"x y"})"sv },
         })
    {
        CAPTURE(line);
        auto appender = MemoryAppender {};
        REQUIRE(record(appender, line).status == 0);
        CHECK(appender.files[ledger()] == std::string { expected } + "\n");
    }
}

TEST_CASE("an object followed by anything, or naming a key twice, is refused", "[cli][agent][record]")
{
    auto appender = MemoryAppender {};
    for (auto const line: { R"({"format":1,"run":"x"} trailing-garbage)"sv,
                            R"({"format":1} {"format":1})"sv,
                            R"({"format":1},)"sv,
                            // A key twice: a reader of the first and one of the last read two records.
                            R"({"format":2,"format":1})"sv,
                            R"({"format":1,"run":"a","run":"b"})"sv,
                            R"({"format":1,"run":"a","\u0072un":"b"})"sv,
                            R"({"format":1,"stats":{"n":1,"n":2}})"sv })
    {
        CAPTURE(line);
        auto const outcome = record(appender, line);
        CHECK(outcome.status == exitCode(ExitStatus::BadUsage));
    }
    CHECK(appender.files.empty());
    // The same key in two objects is no duplicate.
    CHECK(record(appender, R"({"format":1,"a":{"k":1},"b":{"k":2},"c":[{"k":1},{"k":1}]})").status == 0);
}

TEST_CASE("every record of the contract appends as the line it is", "[cli][agent][record][contract]")
{
    // The records an extension builds (src/vtextension/contract/agent-runs/format-1): each is accepted, and
    // appended as its one compact line.
    auto files = std::vector<std::filesystem::path> {};
    for (auto const& entry: std::filesystem::directory_iterator {
             std::filesystem::path { CONTOUR_AGENT_RUNS_CONTRACT } / "format-1" })
        if (entry.path().extension() == ".json")
            files.push_back(entry.path());
    REQUIRE_FALSE(files.empty());
    for (auto const& file: files)
    {
        CAPTURE(file.string());
        auto stream = std::ifstream { file, std::ios::binary };
        REQUIRE(stream.good());
        auto line = std::string { std::istreambuf_iterator<char> { stream }, {} };
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
            line.pop_back();
        auto appender = MemoryAppender {};
        REQUIRE(record(appender, line).status == 0);
        CHECK(appender.files[ledger()] == line + "\n");
    }
}

TEST_CASE("a file that cannot be written is a failure", "[cli][agent][record]")
{
    auto appender = MemoryAppender {};
    appender.failure = "state/agent-runs.jsonl: Permission denied";
    auto const outcome = record(appender, R"({"format":1})");
    CHECK(outcome.status == exitCode(ExitStatus::Failed));
    CHECK(outcome.err == "state/agent-runs.jsonl: Permission denied\n");
}

namespace
{

/// A file in memory the appender writes through its seam: a disk that takes at most `chunk` bytes per write
/// and holds `capacity` bytes in all. Another writer's bytes are in it already, as `content`.
struct MemoryDisk
{
    std::string content;
    std::size_t chunk = std::numeric_limits<std::size_t>::max();
    std::size_t capacity = std::numeric_limits<std::size_t>::max();
    bool locked = false;
    std::vector<std::string> events; ///< "lock", "write" and "truncate", in order.
};

class MemoryAppendFile final: public IAppendFile
{
  public:
    explicit MemoryAppendFile(MemoryDisk& disk): _disk { disk } {}

    [[nodiscard]] std::expected<void, std::string> lock() override
    {
        _disk.locked = true;
        _disk.events.emplace_back("lock");
        return {};
    }

    [[nodiscard]] std::expected<std::size_t, std::string> write(std::string_view bytes) override
    {
        REQUIRE(_disk.locked);
        _disk.events.emplace_back("write");
        auto const room = _disk.capacity - std::min(_disk.capacity, _disk.content.size());
        if (room == 0)
            return std::unexpected("No space left on device");
        auto const count = std::min({ bytes.size(), _disk.chunk, room });
        _disk.content += bytes.substr(0, count);
        return count;
    }

    [[nodiscard]] std::optional<std::uint64_t> size() override { return _disk.content.size(); }

    void truncate(std::uint64_t newSize) override
    {
        _disk.events.emplace_back("truncate");
        _disk.content.resize(static_cast<std::size_t>(newSize));
    }

  private:
    MemoryDisk& _disk;
};

class MemoryAppendFileOpener final: public IAppendFileOpener
{
  public:
    explicit MemoryAppendFileOpener(MemoryDisk& disk): _disk { disk } {}

    [[nodiscard]] std::expected<std::unique_ptr<IAppendFile>, std::string> open(
        std::filesystem::path const& /*file*/) override
    {
        if (refuse)
            return std::unexpected("not a regular file");
        return std::make_unique<MemoryAppendFile>(_disk);
    }

    bool refuse = false;

  private:
    MemoryDisk& _disk;
};

/// @return A directory of this process that is gone, for the appender to make the ledger's directory in.
[[nodiscard]] std::filesystem::path scratchDirectory(std::string_view name)
{
    auto const directory = std::filesystem::temp_directory_path()
                           / std::format("contour-record-{}-{}",
                                         name,
                                         std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::remove_all(directory);
    return directory;
}

} // namespace

TEST_CASE("the appender locks, then writes the whole line, however short each write is",
          "[cli][agent][record]")
{
    auto const directory = scratchDirectory("mem-chunks");
    auto disk = MemoryDisk { .content = "one\n",
                             .chunk = 2,
                             .capacity = std::numeric_limits<std::size_t>::max(),
                             .locked = false,
                             .events = {} };
    auto const appender = makeRecordAppender(std::make_unique<MemoryAppendFileOpener>(disk));
    REQUIRE(appender->append(directory / AgentRunsFileName, "two-line\n").has_value());
    CHECK(disk.content == "one\ntwo-line\n");
    CHECK(disk.events.front() == "lock");
    CHECK(std::ranges::count(disk.events, "truncate") == 0);
    std::filesystem::remove_all(directory);
}

TEST_CASE("a write that falls short leaves none of its line behind, and nothing of another's is cut",
          "[cli][agent][record]")
{
    auto const directory = scratchDirectory("mem-short");
    // A disk that takes three bytes of the next line, and no more.
    auto disk = MemoryDisk { .content = "one\n", .chunk = 3, .capacity = 7, .locked = false, .events = {} };
    auto const appender = makeRecordAppender(std::make_unique<MemoryAppendFileOpener>(disk));
    auto const appended = appender->append(directory / AgentRunsFileName, "two-line\n");
    REQUIRE_FALSE(appended.has_value());
    CHECK(appended.error().contains("No space left"));
    CHECK(disk.content == "one\n");
    CHECK(std::ranges::count(disk.events, "truncate") == 1);
    // The next record starts a line of its own.
    disk.capacity = std::numeric_limits<std::size_t>::max();
    disk.chunk = std::numeric_limits<std::size_t>::max();
    REQUIRE(appender->append(directory / AgentRunsFileName, "three\n").has_value());
    CHECK(disk.content == "one\nthree\n");
    std::filesystem::remove_all(directory);
}

TEST_CASE("a write that takes nothing at all cuts nothing", "[cli][agent][record]")
{
    auto const directory = scratchDirectory("mem-full");
    auto disk = MemoryDisk { .content = "one\n", .chunk = 4, .capacity = 4, .locked = false, .events = {} };
    auto const appender = makeRecordAppender(std::make_unique<MemoryAppendFileOpener>(disk));
    CHECK_FALSE(appender->append(directory / AgentRunsFileName, "two\n").has_value());
    CHECK(disk.content == "one\n");
    CHECK(std::ranges::count(disk.events, "truncate") == 0);
    std::filesystem::remove_all(directory);
}

TEST_CASE("a file the opener refuses is reported with its name", "[cli][agent][record]")
{
    auto const directory = scratchDirectory("mem-refused");
    auto disk = MemoryDisk {};
    auto opener = std::make_unique<MemoryAppendFileOpener>(disk);
    opener->refuse = true;
    auto const appended = makeRecordAppender(std::move(opener))->append(directory / AgentRunsFileName, "x\n");
    REQUIRE_FALSE(appended.has_value());
    CHECK(appended.error().contains(AgentRunsFileName));
    CHECK(appended.error().contains("not a regular file"));
    CHECK(disk.events.empty());
    std::filesystem::remove_all(directory);
}

TEST_CASE("the directory of the ledger is made private to the user", "[cli][agent][record]")
{
    auto const directory = scratchDirectory("mem-private");
    auto disk = MemoryDisk {};
    auto const appender = makeRecordAppender(std::make_unique<MemoryAppendFileOpener>(disk));
    REQUIRE(appender->append(directory / "state" / AgentRunsFileName, "x\n").has_value());
    CHECK(std::filesystem::is_directory(directory / "state"));
    std::filesystem::remove_all(directory);
}

namespace
{

/// A native file on a disk that takes three bytes of the one write it is given, and is full after that.
class FullAfterThreeBytes final: public IAppendFile
{
  public:
    explicit FullAfterThreeBytes(std::unique_ptr<IAppendFile> inner): _inner { std::move(inner) } {}

    [[nodiscard]] std::expected<void, std::string> lock() override { return _inner->lock(); }

    [[nodiscard]] std::expected<std::size_t, std::string> write(std::string_view bytes) override
    {
        if (_taken)
            return std::unexpected("No space left on device");
        _taken = true;
        return _inner->write(bytes.substr(0, 3));
    }

    [[nodiscard]] std::optional<std::uint64_t> size() override { return _inner->size(); }

    void truncate(std::uint64_t newSize) override { _inner->truncate(newSize); }

  private:
    std::unique_ptr<IAppendFile> _inner;
    bool _taken = false;
};

class FullDiskOpener final: public IAppendFileOpener
{
  public:
    [[nodiscard]] std::expected<std::unique_ptr<IAppendFile>, std::string> open(
        std::filesystem::path const& file) override
    {
        return _native->open(file).transform([](auto inner) -> std::unique_ptr<IAppendFile> {
            return std::make_unique<FullAfterThreeBytes>(std::move(inner));
        });
    }

  private:
    std::unique_ptr<IAppendFileOpener> _native = makeNativeAppendFileOpener();
};

} // namespace

TEST_CASE("the native file cuts back a line a full disk left torn, and nothing of another's",
          "[cli][agent][record]")
{
    auto const directory = scratchDirectory("native-short");
    auto const file = directory / AgentRunsFileName;
    REQUIRE(makeNativeRecordAppender()->append(file, "one\n").has_value());

    auto const appended = makeRecordAppender(std::make_unique<FullDiskOpener>())->append(file, "two-line\n");
    REQUIRE_FALSE(appended.has_value());
    CHECK(appended.error().contains("No space left"));
    // Each read closes its file before the next step: Windows neither appends to nor removes an open file.
    auto const contents = [&file] {
        auto in = std::ifstream { file, std::ios::binary };
        return std::string { std::istreambuf_iterator<char> { in }, {} };
    };
    CHECK(contents() == "one\n");
    // The next record starts a line of its own.
    REQUIRE(makeNativeRecordAppender()->append(file, "three\n").has_value());
    CHECK(contents() == "one\nthree\n");
    std::filesystem::remove_all(directory);
}

#ifndef _WIN32
TEST_CASE("the native appender creates the file private and never follows a link", "[cli][agent][record]")
{
    auto const directory = std::filesystem::temp_directory_path()
                           / std::format("contour-record-test-{}", static_cast<unsigned>(::getpid()));
    std::filesystem::remove_all(directory);
    auto const file = directory / "state" / AgentRunsFileName;
    auto const appender = makeNativeRecordAppender();
    auto const previousMask = ::umask(0);
    auto const first = appender->append(file, "one\n");
    ::umask(previousMask);
    REQUIRE(first.has_value());
    REQUIRE(appender->append(file, "two\n").has_value());
    auto in = std::ifstream { file };
    CHECK(std::string { std::istreambuf_iterator<char> { in }, {} } == "one\ntwo\n");
    struct stat info {};
    REQUIRE(::stat(file.c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0600);
    // The directory made for it is private too, whatever the umask says; so is each one made on the way.
    REQUIRE(::stat(file.parent_path().c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0700);
    REQUIRE(::stat(directory.c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0700);

    auto const link = directory / "state" / "linked.jsonl";
    std::filesystem::create_symlink(file, link);
    CHECK_FALSE(appender->append(link, "three\n").has_value());
    std::filesystem::remove_all(directory);
}

TEST_CASE("the native appender refuses a FIFO without blocking", "[cli][agent][record]")
{
    auto const directory = std::filesystem::temp_directory_path()
                           / std::format("contour-record-fifo-{}", static_cast<unsigned>(::getpid()));
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    auto const file = directory / AgentRunsFileName;
    REQUIRE(::mkfifo(file.c_str(), 0600) == 0);
    // Without O_NONBLOCK this open would wait for a reader that never comes.
    CHECK_FALSE(makeNativeRecordAppender()->append(file, "{}\n").has_value());
    std::filesystem::remove_all(directory);
}

TEST_CASE("the native appender refuses a FIFO a reader holds open, as no regular file",
          "[cli][agent][record]")
{
    auto const directory = std::filesystem::temp_directory_path()
                           / std::format("contour-record-fifo2-{}", static_cast<unsigned>(::getpid()));
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    auto const file = directory / AgentRunsFileName;
    REQUIRE(::mkfifo(file.c_str(), 0600) == 0);
    auto const reader = ::open(file.c_str(), O_RDONLY | O_NONBLOCK);
    REQUIRE(reader >= 0);
    auto const appended = makeNativeRecordAppender()->append(file, "{}\n");
    ::close(reader);
    REQUIRE_FALSE(appended.has_value());
    CHECK(appended.error().contains("not a regular file"));
    std::filesystem::remove_all(directory);
}

TEST_CASE("the native appender waits for another writer's lock, so a cut never reaches that writer's line",
          "[cli][agent][record]")
{
    auto const directory = std::filesystem::temp_directory_path()
                           / std::format("contour-record-lock-{}", static_cast<unsigned>(::getpid()));
    std::filesystem::remove_all(directory);
    auto const file = directory / AgentRunsFileName;
    REQUIRE(makeNativeRecordAppender()->append(file, "one\n").has_value());

    auto const held = ::open(file.c_str(), O_WRONLY | O_APPEND);
    REQUIRE(held >= 0);
    REQUIRE(::flock(held, LOCK_EX) == 0);
    auto finished = std::atomic<bool> { false };
    auto appended = std::atomic<bool> { false };
    auto writer = std::thread { [&] {
        appended = makeNativeRecordAppender()->append(file, "two\n").has_value();
        finished = true;
    } };
    std::this_thread::sleep_for(std::chrono::milliseconds { 150 });
    CHECK_FALSE(finished.load());
    // The holder's own line goes in while it holds the lock; ours comes after it.
    REQUIRE(::write(held, "held\n", 5) == 5);
    ::close(held);
    writer.join();
    CHECK(finished.load());
    CHECK(appended.load());
    auto in = std::ifstream { file };
    CHECK(std::string { std::istreambuf_iterator<char> { in }, {} } == "one\nheld\ntwo\n");
    std::filesystem::remove_all(directory);
}
#endif
