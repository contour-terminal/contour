// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// `contour agent record`: appends one finished agent run, as the calling extension
/// describes it, to the file of finished runs a user analyses afterwards (`agent-runs.jsonl` in the daemon's
/// state directory). The extension cannot write a file itself; the line is its own (format 1,
/// `src/vtextension/contract/agent-runs/`), and the verb only checks that it is one JSON object of
/// that format and writes it compactly, so that it is one line whatever it held.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>

namespace vthost
{
class IFilePrivacy;
} // namespace vthost

namespace contour::cli
{

/// The format of the line this contour writes; another one is refused.
inline constexpr uint32_t RecordFormat = 1;

/// The file, in the daemon's state directory, finished runs are appended to.
inline constexpr std::string_view AgentRunsFileName = "agent-runs.jsonl";

/// Why a line could not be appended.
enum class RecordError : uint8_t
{
    NotARecord,        ///< The line is no JSON object.
    UnsupportedFormat, ///< Its `format` is not RecordFormat.
    Unwritable,        ///< The file could not be created or written.
};

/// Appends bytes to a file, creating it (and its directory) private to the user, never through a link.
class IRecordAppender
{
  public:
    IRecordAppender() = default;
    virtual ~IRecordAppender() = default;
    IRecordAppender(IRecordAppender const&) = delete;
    IRecordAppender& operator=(IRecordAppender const&) = delete;
    IRecordAppender(IRecordAppender&&) = delete;
    IRecordAppender& operator=(IRecordAppender&&) = delete;

    /// Appends @p bytes to @p file in one write.
    /// @return Nothing; else why, in words.
    [[nodiscard]] virtual std::expected<void, std::string> append(std::filesystem::path const& file,
                                                                  std::string_view bytes) = 0;
};

/// One ledger file, open for one append. Destroying it releases its lock and closes it.
class IAppendFile
{
  public:
    IAppendFile() = default;
    virtual ~IAppendFile() = default;
    IAppendFile(IAppendFile const&) = delete;
    IAppendFile& operator=(IAppendFile const&) = delete;
    IAppendFile(IAppendFile&&) = delete;
    IAppendFile& operator=(IAppendFile&&) = delete;

    /// Takes the exclusive lock on the file, waiting for another writer's to end.
    /// @return Nothing; else why not.
    [[nodiscard]] virtual std::expected<void, std::string> lock() = 0;

    /// Writes at the end of the file, as write(2) does: possibly fewer bytes than asked.
    /// @param bytes What to write.
    /// @return How many bytes went in (0 when none can); else why the write failed.
    [[nodiscard]] virtual std::expected<std::size_t, std::string> write(std::string_view bytes) = 0;

    /// @return The file's size now, or none when it cannot be told.
    [[nodiscard]] virtual std::optional<std::uint64_t> size() = 0;

    /// Cuts the file back to @p newSize bytes; a failure is not reported, the bytes stay.
    virtual void truncate(std::uint64_t newSize) = 0;
};

/// Opens a ledger file the way the platform keeps it private and safe: created for the user alone, appended
/// to, never through a link, and only a regular file. The seam through which the appending is testable.
class IAppendFileOpener
{
  public:
    IAppendFileOpener() = default;
    virtual ~IAppendFileOpener() = default;
    IAppendFileOpener(IAppendFileOpener const&) = delete;
    IAppendFileOpener& operator=(IAppendFileOpener const&) = delete;
    IAppendFileOpener(IAppendFileOpener&&) = delete;
    IAppendFileOpener& operator=(IAppendFileOpener&&) = delete;

    /// @param file The ledger; its directory exists.
    /// @return It open for appending, created when missing; else why it cannot be.
    [[nodiscard]] virtual std::expected<std::unique_ptr<IAppendFile>, std::string> open(
        std::filesystem::path const& file) = 0;
};

/// @param privacy What makes a ledger it creates private to the user where creating it does not (Windows,
///        whose new file inherits its directory's DACL); it must outlive the opener.
/// @return The opener of the real file system (POSIX `O_APPEND|O_NOFOLLOW`, mode 0600, `flock`; Windows
///         an append at the end of the file itself, never a reparse point's target, only a disk file, a
///         DACL granting the user alone on creation, `LockFileEx`).
[[nodiscard]] std::unique_ptr<IAppendFileOpener> makeNativeAppendFileOpener(
    vthost::IFilePrivacy const& privacy);

/// @param opener What opens the file; the appender owns it.
/// @param privacy What makes each directory the appender creates private to the user; it must outlive the
///        appender.
/// @return An appender that makes the directory private to the user, then, under the file's exclusive lock,
///         writes every byte of the line, or cuts what a short write left of it away without touching
///         another writer's: two writers' lines never interleave, and a failed write leaves no torn line
///         for the next record to glue onto. The same on every platform, over @p opener.
[[nodiscard]] std::unique_ptr<IRecordAppender> makeRecordAppender(std::unique_ptr<IAppendFileOpener> opener,
                                                                  vthost::IFilePrivacy const& privacy);

/// @return The appender of the real file system: makeRecordAppender() over makeNativeAppendFileOpener(), both
///         with the OS's own file privacy.
[[nodiscard]] std::unique_ptr<IRecordAppender> makeNativeRecordAppender();

/// What `contour agent record` was asked.
struct RecordRequest
{
    std::string line;               ///< The run, as one JSON object.
    uint32_t format = RecordFormat; ///< The format the caller wrote.
};

/// Runs `contour agent record`: checks @p request's line and appends it to @p file.
/// @param request What was asked.
/// @param file Where finished runs are kept: AgentRunsFileName in the daemon's state directory.
/// @param appender What appends to it.
/// @param err Where the one line of a refusal is printed.
/// @return The ExitStatus as an exit code.
[[nodiscard]] int runAgentRecord(RecordRequest const& request,
                                 std::filesystem::path const& file,
                                 IRecordAppender& appender,
                                 std::ostream& err);

} // namespace contour::cli
