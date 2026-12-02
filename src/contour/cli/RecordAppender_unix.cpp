// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/AgentRecord.hpp>

#include <vtpty/OwnedFd.hpp>

#include <sys/file.h>
#include <sys/stat.h>

#include <cerrno>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

namespace contour::cli
{

namespace
{
    [[nodiscard]] std::string errnoMessage()
    {
        return std::generic_category().message(errno);
    }

    class UnixAppendFile final: public IAppendFile
    {
      public:
        explicit UnixAppendFile(vtpty::OwnedFd fd) noexcept: _fd { std::move(fd) } {}

        [[nodiscard]] std::expected<void, std::string> lock() override
        {
            while (::flock(_fd.get(), LOCK_EX) != 0)
                if (errno != EINTR)
                    return std::unexpected(errnoMessage());
            return {};
        }

        [[nodiscard]] std::expected<std::size_t, std::string> write(std::string_view bytes) override
        {
            while (true)
            {
                auto const written = ::write(_fd.get(), bytes.data(), bytes.size());
                if (written >= 0)
                    return static_cast<std::size_t>(written);
                if (errno != EINTR)
                    return std::unexpected(errnoMessage());
            }
        }

        [[nodiscard]] std::optional<std::uint64_t> size() override
        {
            struct stat status {};
            if (::fstat(_fd.get(), &status) != 0)
                return std::nullopt;
            return static_cast<std::uint64_t>(status.st_size);
        }

        void truncate(std::uint64_t newSize) override
        {
            // glibc marks ftruncate warn_unused_result and a cast to void does not satisfy it; the failure is
            // documented as unreported (@see IAppendFile::truncate), so the status is bound and dropped.
            [[maybe_unused]] auto const cut = ::ftruncate(_fd.get(), static_cast<off_t>(newSize));
        }

      private:
        vtpty::OwnedFd _fd; // Closing it releases the lock.
    };

    class UnixAppendFileOpener final: public IAppendFileOpener
    {
      public:
        [[nodiscard]] std::expected<std::unique_ptr<IAppendFile>, std::string> open(
            std::filesystem::path const& file) override
        {
            // O_NONBLOCK: a FIFO planted as the file fails at once (ENXIO, no reader) or is refused below,
            // instead of waiting for a reader for ever.
            auto fd = vtpty::OwnedFd { ::open(
                file.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600) };
            if (!fd.isOpen())
                return std::unexpected(errnoMessage());
            struct stat status {};
            if (::fstat(fd.get(), &status) != 0 || !S_ISREG(status.st_mode))
                return std::unexpected("not a regular file");
            return std::make_unique<UnixAppendFile>(std::move(fd));
        }
    };
} // namespace

std::unique_ptr<IAppendFileOpener> makeNativeAppendFileOpener(vthost::IFilePrivacy const& /*privacy*/)
{
    // open(2) creates the ledger with mode 0600 whatever the umask: nothing is left to restrict.
    return std::make_unique<UnixAppendFileOpener>();
}

} // namespace contour::cli
