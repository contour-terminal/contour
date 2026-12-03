// SPDX-License-Identifier: Apache-2.0
#include <vthost/ConnectionWorkspaces.hpp>

#include <algorithm>
#include <utility>

namespace vthost
{

void ConnectionWorkspaces::publish(ConnectionId const& connection,
                                   std::optional<vtworkspace::WorkspaceId> selected,
                                   LinkOpening links)
{
    auto const lock = std::lock_guard { _mutex };
    std::erase_if(_selections, [&](Selection const& entry) { return entry.connection == connection; });
    // A window that selects none for now keeps its focus stamp: it was still focused when it did.
    if (selected)
        _selections.push_back(Selection { .connection = connection, .workspace = *selected, .links = links });
}

void ConnectionWorkspaces::forget(ConnectionId const& connection)
{
    auto const lock = std::lock_guard { _mutex };
    std::erase_if(_selections, [&](Selection const& entry) { return entry.connection == connection; });
    std::erase_if(_focus, [&](auto const& stamp) { return stamp.first == connection; });
}

void ConnectionWorkspaces::noteFocused(ConnectionId const& connection)
{
    auto const lock = std::lock_guard { _mutex };
    std::erase_if(_focus, [&](auto const& stamp) { return stamp.first == connection; });
    _focus.emplace_back(connection, ++_focusClock);
}

std::optional<vtworkspace::WorkspaceId> ConnectionWorkspaces::selectedBy(ConnectionId const& connection) const
{
    auto const lock = std::lock_guard { _mutex };
    auto const found = std::ranges::find(_selections, connection, &Selection::connection);
    return found != _selections.end() ? std::optional { found->workspace } : std::nullopt;
}

LinkOpening ConnectionWorkspaces::linkOpeningOf(ConnectionId const& connection) const
{
    auto const lock = std::lock_guard { _mutex };
    auto const found = std::ranges::find(_selections, connection, &Selection::connection);
    return found != _selections.end() ? found->links : LinkOpening::Unable;
}

std::optional<ConnectionId> ConnectionWorkspaces::mostRecentlyFocused() const
{
    auto const lock = std::lock_guard { _mutex };
    auto best = std::optional<ConnectionId> {};
    auto bestStamp = uint64_t { 0 };
    for (auto const& selection: _selections)
    {
        auto const stamp =
            std::ranges::find(_focus, selection.connection, &std::pair<ConnectionId, uint64_t>::first);
        auto const focused = stamp != _focus.end() ? stamp->second : uint64_t { 0 };
        // A window never focused still counts, after every one that was: the first attached of those.
        if (!best || focused > bestStamp)
        {
            best = selection.connection;
            bestStamp = focused;
        }
    }
    return best;
}

} // namespace vthost
