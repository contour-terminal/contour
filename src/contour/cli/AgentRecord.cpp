// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/AgentRecord.hpp>
#include <contour/cli/ExitStatus.hpp>

#include <format>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <glaze/glaze.hpp>

namespace contour::cli
{

namespace
{
    [[nodiscard]] ExitStatus statusOf(RecordError error) noexcept
    {
        switch (error)
        {
            case RecordError::NotARecord:
            case RecordError::UnsupportedFormat: return ExitStatus::BadUsage;
            case RecordError::Unwritable: return ExitStatus::Failed;
        }
        return ExitStatus::Failed;
    }

    [[nodiscard]] int refuse(std::ostream& err, RecordError error, std::string_view message)
    {
        err << message << '\n';
        return exitCode(statusOf(error));
    }

    /// What is read of a line: the whole of it, nothing after the object but whitespace.
    struct StrictLineOptions: glz::opts
    {
        bool validate_trailing_whitespace = true; // NOLINT(readability-identifier-naming)
    };

    /// @param minified One valid JSON document with no whitespace between its tokens.
    /// @return Whether any object in it names a key twice. A reader that takes the first of two keys and one
    ///         that takes the last would read two different records, so neither is let through.
    [[nodiscard]] bool hasDuplicateKey(std::string_view minified)
    {
        struct Frame
        {
            bool isObject = false;
            bool expectsKey = false;
            std::set<std::string, std::less<>> keys;
        };
        auto frames = std::vector<Frame> {};
        auto at = std::size_t { 0 };
        while (at < minified.size())
        {
            auto const c = minified[at];
            if (c == '{' || c == '[')
                frames.push_back(Frame { .isObject = c == '{', .expectsKey = c == '{', .keys = {} });
            else if ((c == '}' || c == ']') && !frames.empty())
                frames.pop_back();
            else if (c == ',' && !frames.empty() && frames.back().isObject)
                frames.back().expectsKey = true;
            else if (c == '"')
            {
                auto end = at + 1;
                while (end < minified.size() && minified[end] != '"')
                    end += minified[end] == '\\' ? 2 : 1;
                if (!frames.empty() && frames.back().isObject && frames.back().expectsKey)
                {
                    frames.back().expectsKey = false;
                    auto const literal = minified.substr(at, end - at + 1);
                    // Spelled by its characters, so that "a" and "\u0061" are one key.
                    auto key = std::string {};
                    if (glz::read_json(key, literal))
                        key = std::string { literal };
                    if (!frames.back().keys.insert(std::move(key)).second)
                        return true;
                }
                at = end;
            }
            ++at;
        }
        return false;
    }

    /// @return @p line as one compact line of JSON, if it is a JSON object of RecordFormat.
    [[nodiscard]] std::expected<std::string, RecordError> compactRecord(std::string_view line,
                                                                        uint32_t format)
    {
        auto document = glz::generic {};
        // Trailing bytes after the one object are no record: they would be dropped, not kept.
        constexpr auto Options = StrictLineOptions { { .null_terminated = false }, true };
        if (glz::read<Options>(document, line) || !document.is_object())
            return std::unexpected(RecordError::NotARecord);
        auto const& object = document.get_object();
        auto const written = object.find("format");
        if (written == object.end() || !written->second.is_number()
            || written->second.get_number() != static_cast<double>(format))
            return std::unexpected(RecordError::NotARecord);
        // Minified rather than written again from the parsed document: whatever the line held, the bytes
        // appended are one line, and every number and key stays as written (a document would round a number
        // past 2^53).
        auto copy = std::string { line };
        auto compact = glz::minify_json(copy);
        if (compact.empty() || hasDuplicateKey(compact))
            return std::unexpected(RecordError::NotARecord);
        return compact;
    }
} // namespace

int runAgentRecord(RecordRequest const& request,
                   std::filesystem::path const& file,
                   IRecordAppender& appender,
                   std::ostream& err)
{
    if (request.format != RecordFormat)
        return refuse(err,
                      RecordError::UnsupportedFormat,
                      std::format("unsupported record format {}; this contour writes {}",
                                  request.format,
                                  RecordFormat));
    auto const compact = compactRecord(request.line, request.format);
    if (!compact)
        return refuse(err, compact.error(), "not a run record: one JSON object of the format asked for");
    if (auto const appended = appender.append(file, *compact + '\n'); !appended)
        return refuse(err, RecordError::Unwritable, appended.error());
    return exitCode(ExitStatus::Ok);
}

} // namespace contour::cli
