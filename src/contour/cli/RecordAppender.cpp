// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/AgentRecord.hpp>

#include <cstddef>
#include <format>
#include <ranges>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <vthost/FilePrivacy.hpp>

namespace contour::cli
{

namespace
{
    /// Makes @p directory and each of its missing ancestors, each private to the user whatever the umask
    /// (0700; on Windows a DACL granting the user alone): the ledger names the user's runs.
    [[nodiscard]] std::expected<void, std::string> makePrivateDirectories(
        std::filesystem::path const& directory, vthost::IFilePrivacy const& privacy)
    {
        auto missing = std::vector<std::filesystem::path> {};
        for (auto at = directory; !at.empty() && !std::filesystem::exists(at); at = at.parent_path())
            missing.push_back(at);
        for (auto const& made: missing | std::views::reverse)
        {
            auto ec = std::error_code {};
            std::filesystem::create_directory(made, ec);
            if (ec)
                return std::unexpected(std::format("{}: {}", made.string(), ec.message()));
            if (auto const restricted = privacy.restrictToOwner(made, vthost::PrivateEntry::Directory);
                !restricted)
                return std::unexpected(std::format("{}: {}", made.string(), restricted.error()));
        }
        return {};
    }

    class RecordAppender final: public IRecordAppender
    {
      public:
        RecordAppender(std::unique_ptr<IAppendFileOpener> opener, vthost::IFilePrivacy const& privacy):
            _opener { std::move(opener) }, _privacy { privacy }
        {
        }

        [[nodiscard]] std::expected<void, std::string> append(std::filesystem::path const& file,
                                                              std::string_view bytes) override
        {
            auto const failure = [&](std::string const& reason) {
                return std::unexpected(std::format("{}: {}", file.string(), reason));
            };
            if (auto const made = makePrivateDirectories(file.parent_path(), _privacy); !made)
                return std::unexpected(made.error());
            auto opened = _opener->open(file);
            if (!opened)
                return failure(opened.error());
            auto& open = **opened;
            // Held for the write, so that nothing is appended between ours: another writer's line does not
            // interleave with this one, and what a failed write leaves of it is the end of the file.
            if (auto const locked = open.lock(); !locked)
                return failure(locked.error());
            // A short write is finished; one that cannot be leaves no torn line behind for the next record
            // to glue onto.
            auto remaining = bytes;
            while (!remaining.empty())
            {
                auto const written = open.write(remaining);
                if (written && *written > 0)
                {
                    remaining.remove_prefix(*written);
                    continue;
                }
                auto const reason = written ? std::string { "no space left" } : written.error();
                auto const torn = bytes.size() - remaining.size();
                if (auto const size = open.size(); torn > 0 && size && *size >= torn)
                    open.truncate(*size - torn);
                return failure(reason);
            }
            return {};
        }

      private:
        std::unique_ptr<IAppendFileOpener> _opener;
        vthost::IFilePrivacy const& _privacy;
    };
} // namespace

std::unique_ptr<IRecordAppender> makeRecordAppender(std::unique_ptr<IAppendFileOpener> opener,
                                                    vthost::IFilePrivacy const& privacy)
{
    return std::make_unique<RecordAppender>(std::move(opener), privacy);
}

std::unique_ptr<IRecordAppender> makeNativeRecordAppender()
{
    // The composition of the real file system: the OS's own privacy, stateless and alive for the process.
    auto const& privacy = vthost::NativeFilePrivacy::instance();
    return makeRecordAppender(makeNativeAppendFileOpener(privacy), privacy);
}

} // namespace contour::cli
