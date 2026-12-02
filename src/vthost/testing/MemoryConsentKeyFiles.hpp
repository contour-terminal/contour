// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// A daemon's consent key directory in memory, for the tests that make a key and read it back without a file
/// system.

#include <algorithm>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <vthost/DaemonConsentKey.hpp>

namespace vthost::testing
{

/// A consent directory in memory: what was written, by directory and name, and which files a run holds.
class MemoryConsentKeyFiles final: public IConsentKeyFiles
{
  public:
    using Files = std::map<std::filesystem::path, std::map<std::string, std::string>>;
    using Held = std::set<std::pair<std::filesystem::path, std::string>>;

    [[nodiscard]] std::expected<std::unique_ptr<vthost::ConsentKeyHold>, std::string> keep(
        std::filesystem::path const& directory,
        std::string_view name,
        std::string_view content) const override
    {
        files[directory][std::string { name }] = std::string { content };
        return std::make_unique<MemoryHold>(held, std::pair { directory, std::string { name } });
    }

    [[nodiscard]] std::expected<std::string, std::string> read(std::filesystem::path const& directory,
                                                               std::string_view name) const override
    {
        auto const in = files.find(directory);
        if (in == files.end() || !in->second.contains(std::string { name }))
            return std::unexpected(std::string { "no such file" });
        return in->second.at(std::string { name });
    }

    [[nodiscard]] std::expected<std::vector<std::string>, std::string> list(
        std::filesystem::path const& directory) const override
    {
        auto names = std::vector<std::string> {};
        if (auto const in = files.find(directory); in != files.end())
            for (auto const& [name, content]: in->second)
                names.push_back(name);
        return names;
    }

    [[nodiscard]] std::expected<vthost::KeyFileRemoval, std::string> removeUnlessHeld(
        std::filesystem::path const& directory, std::string_view name) const override
    {
        if (held.contains(std::pair { directory, std::string { name } }))
            return vthost::KeyFileRemoval::Held;
        if (auto const in = files.find(directory); in != files.end())
            in->second.erase(std::string { name });
        return vthost::KeyFileRemoval::Removed;
    }

    mutable Files files;
    mutable Held held;

  private:
    /// Marks its file held until it goes.
    class MemoryHold final: public vthost::ConsentKeyHold
    {
      public:
        MemoryHold(Held& held, Held::value_type entry): _held { held }, _entry { std::move(entry) }
        {
            _held.insert(_entry);
        }
        MemoryHold(MemoryHold const&) = delete;
        MemoryHold(MemoryHold&&) = delete;
        MemoryHold& operator=(MemoryHold const&) = delete;
        MemoryHold& operator=(MemoryHold&&) = delete;
        ~MemoryHold() override { _held.erase(_entry); }

      private:
        Held& _held;
        Held::value_type _entry;
    };
};

} // namespace vthost::testing
