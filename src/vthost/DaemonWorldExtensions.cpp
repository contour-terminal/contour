// SPDX-License-Identifier: Apache-2.0
#include <vthost/DaemonWorldExtensions.hpp>

#include <crispy/EnumIndexed.hpp>

#include <core/log/LogStore.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <utility>

#include <vtextension/ExtensionConsent.hpp>
#include <vtextension/ExtensionError.hpp>
#include <vtextension/PaneService.hpp>
#include <vthost/DaemonExtensions.hpp>
#include <vthost/ServedSessions.hpp>

namespace vthost
{

namespace
{
    /// One reason the host refused a served-tab call, as the guest is told it.
    struct ServedTabErrorRow
    {
        ServedTabError error;
        vtextension::HostError hostError;
    };

    /// One row per ServedTabError, indexed by value.
    inline constexpr auto ServedTabErrorRows = std::array {
        ServedTabErrorRow { .error = ServedTabError::NotOwned,
                            .hostError = vtextension::HostError::NotOwned },
        ServedTabErrorRow { .error = ServedTabError::Gone, .hostError = vtextension::HostError::Gone },
        ServedTabErrorRow { .error = ServedTabError::Limit, .hostError = vtextension::HostError::Limit },
        ServedTabErrorRow { .error = ServedTabError::BadArgument,
                            .hostError = vtextension::HostError::BadArgument },
        ServedTabErrorRow { .error = ServedTabError::NotSupported,
                            .hostError = vtextension::HostError::NotSupportedYet },
    };

    static_assert(ServedTabErrorRows.size() == std::to_underlying(ServedTabError::NotSupported) + 1U,
                  "every ServedTabError has a row");
    static_assert(std::ranges::all_of(std::views::iota(std::size_t { 0 }, ServedTabErrorRows.size()),
                                      [](std::size_t index) {
                                          return std::to_underlying(ServedTabErrorRows.at(index).error)
                                                 == index;
                                      }),
                  "ServedTabErrorRows is indexed by the enumerator's value");

    /// @return @p error as the guest is told it.
    [[nodiscard]] constexpr vtextension::HostError hostErrorOf(ServedTabError error) noexcept
    {
        return ServedTabErrorRows.at(std::to_underlying(error)).hostError;
    }

    /// One extension's tab and action imports, on the host's served tabs and invoked actions.
    class ServedTabAdapter final: public vtextension::IServedTabService
    {
      public:
        ServedTabAdapter(vtextension::ServedTabOwner const& owner, DaemonWorldWiring wiring):
            _extension { owner.extension },
            _title { owner.title },
            _scheme { owner.scheme.transform([](std::string_view scheme) { return std::string(scheme); }) },
            _moduleDigest { owner.moduleDigest },
            _urlOpening { owner.urlOpening },
            _wiring { wiring }
        {
        }

        [[nodiscard]] std::expected<std::string, vtextension::HostError> tabOpen(
            std::string_view scheme, vtextension::Origin origin) override
        {
            // Only the scheme the manifest declares, which the user granted it to serve.
            if (!_scheme || *_scheme != scheme)
                return std::unexpected(vtextension::HostError::BadArgument);
            return _wiring.tabs.open(_extension, _title, _moduleDigest, scheme, origin)
                .transform_error(hostErrorOf);
        }

        [[nodiscard]] std::expected<void, vtextension::HostError> tabClose(std::string_view tab) override
        {
            return _wiring.tabs.close(_extension, tab).transform_error(hostErrorOf);
        }

        [[nodiscard]] std::expected<void, vtextension::HostError> tabReveal(
            std::string_view tab, vtextension::Origin origin) override
        {
            return _wiring.tabs.reveal(_extension, tab, origin).transform_error(hostErrorOf);
        }

        [[nodiscard]] std::expected<void, vtextension::HostError> urlOpen(std::string_view url,
                                                                          vtextension::Origin origin) override
        {
            // Only with the manifest's `url-open`, which the user granted.
            if (_urlOpening != vtextension::UrlOpening::Allowed)
                return std::unexpected(vtextension::HostError::NotGranted);
            return _wiring.tabs.openUrl(_extension, url, origin).transform_error(hostErrorOf);
        }

        [[nodiscard]] std::expected<std::vector<vtextension::TabInfo>, vtextension::HostError> tabs() override
        {
            return std::ranges::to<std::vector<vtextension::TabInfo>>(
                _wiring.tabs.list(_extension) | std::views::transform([](ServedTabInfo const& info) {
                    return vtextension::TabInfo {
                        .tab = info.tab, .scheme = info.scheme, .cols = info.cols, .rows = info.rows
                    };
                }));
        }

        [[nodiscard]] std::expected<vtextension::ByteList, vtextension::HostError> tabRead(
            std::string_view tab) override
        {
            return _wiring.tabs.read(_extension, tab)
                .transform([](std::string const& bytes) {
                    return vtextension::ByteList(bytes.begin(), bytes.end());
                })
                .transform_error(hostErrorOf);
        }

        [[nodiscard]] std::expected<void, vtextension::HostError> tabWrite(
            std::string_view tab, std::span<uint8_t const> bytes) override
        {
            return _wiring.tabs.write(_extension, tab, vtextension::textViewOf(bytes))
                .transform_error(hostErrorOf);
        }

        [[nodiscard]] std::expected<std::vector<vtextension::ActionInfo>, vtextension::HostError>
        actionsTake() override
        {
            return std::ranges::to<std::vector<vtextension::ActionInfo>>(
                _wiring.actions.take(_extension) | std::views::transform([](auto const& action) {
                    return vtextension::ActionInfo { .id = action.first, .origin = action.second };
                }));
        }

      private:
        std::string _extension;
        std::string _title;
        std::optional<std::string> _scheme;
        std::string _moduleDigest;
        vtextension::UrlOpening _urlOpening;
        DaemonWorldWiring _wiring;
    };

    /// One OwnedPaneError and the policy's word for it.
    struct OwnedPaneErrorRow
    {
        OwnedPaneError error;
        vtextension::PaneError paneError;
    };

    /// One row per OwnedPaneError, indexed by value.
    inline constexpr auto OwnedPaneErrorRows = std::array {
        OwnedPaneErrorRow { .error = OwnedPaneError::NotOwned,
                            .paneError = vtextension::PaneError::NotOwned },
        OwnedPaneErrorRow { .error = OwnedPaneError::TooMany, .paneError = vtextension::PaneError::TooMany },
        OwnedPaneErrorRow { .error = OwnedPaneError::Upgrading,
                            .paneError = vtextension::PaneError::HostRefused },
        OwnedPaneErrorRow { .error = OwnedPaneError::NotReconciled,
                            .paneError = vtextension::PaneError::NotReconciled },
        // Held directories, here.
        OwnedPaneErrorRow { .error = OwnedPaneError::NotSupported,
                            .paneError = vtextension::PaneError::NotSupportedYet },
        OwnedPaneErrorRow { .error = OwnedPaneError::DirectoryGone,
                            .paneError = vtextension::PaneError::CwdMissing },
        OwnedPaneErrorRow { .error = OwnedPaneError::ProgramMissing,
                            .paneError = vtextension::PaneError::ProgramMissing },
        OwnedPaneErrorRow { .error = OwnedPaneError::Gone, .paneError = vtextension::PaneError::Gone },
        OwnedPaneErrorRow { .error = OwnedPaneError::BadTag, .paneError = vtextension::PaneError::BadTag },
    };
    static_assert(OwnedPaneErrorRows.size() == std::to_underlying(OwnedPaneError::BadTag) + 1U,
                  "every OwnedPaneError has a row");
    static_assert(crispy::isIndexedByEnumerator(OwnedPaneErrorRows, &OwnedPaneErrorRow::error),
                  "OwnedPaneErrorRows is indexed by the enumerator's value");

    [[nodiscard]] constexpr vtextension::PaneError paneErrorOf(OwnedPaneError error) noexcept
    {
        return OwnedPaneErrorRows.at(std::to_underlying(error)).paneError;
    }

    /// One program state and the status the world names it by.
    struct AgentStatusRow
    {
        vtbackend::ProgramState state;
        vtextension::AgentStatus status;
    };

    /// The status a pane reports, as the world names it: one row per vtbackend::ProgramState, indexed by
    /// value.
    inline constexpr auto AgentStatusRows = std::array {
        AgentStatusRow { .state = vtbackend::ProgramState::Idle, .status = vtextension::AgentStatus::Idle },
        AgentStatusRow { .state = vtbackend::ProgramState::Working,
                         .status = vtextension::AgentStatus::Working },
        AgentStatusRow { .state = vtbackend::ProgramState::Done, .status = vtextension::AgentStatus::Done },
        AgentStatusRow { .state = vtbackend::ProgramState::Blocked,
                         .status = vtextension::AgentStatus::Blocked },
        AgentStatusRow { .state = vtbackend::ProgramState::Error, .status = vtextension::AgentStatus::Error },
    };
    static_assert(AgentStatusRows.size() == std::to_underlying(vtbackend::ProgramState::Error) + 1U,
                  "every ProgramState has a row");
    static_assert(crispy::isIndexedByEnumerator(AgentStatusRows, &AgentStatusRow::state),
                  "AgentStatusRows is indexed by the enumerator's value");

    /// @return What the world calls @p status: a block for a permission is `asking`, a menu that takes a key;
    ///         a block for any other reason, or none named, stays `blocked`.
    [[nodiscard]] constexpr vtextension::AgentStatus agentStatusOf(PaneStatus const& status) noexcept
    {
        if (status.state == vtbackend::ProgramState::Blocked
            && status.kind == vtbackend::BlockedKind::Permission)
            return vtextension::AgentStatus::Asking;
        return AgentStatusRows.at(std::to_underlying(status.state)).status;
    }

    /// One extension's agent panes, on the host's owned panes; the user's input into its served tabs, on the
    /// host's record of it.
    class PaneHostAdapter final: public vtextension::IPaneHost
    {
      public:
        PaneHostAdapter(std::string_view extension, IOwnedPanes& panes, IServedTabLookup& input):
            _extension { extension }, _panes { panes }, _input { input }
        {
        }

        [[nodiscard]] std::expected<std::string, vtextension::PaneError> open(
            vtextension::PaneSpawn spawn) override
        {
            return _panes
                .open(OwnedPaneSpawn { .extension = _extension,
                                       .argv = std::move(spawn.argv),
                                       .environment = std::move(spawn.environment),
                                       .removedEnvironment = std::move(spawn.removedEnvironment),
                                       .directory = std::move(spawn.directory),
                                       .cwd = std::move(spawn.cwd),
                                       .title = std::move(spawn.title),
                                       .tag = std::move(spawn.tag),
                                       .nearTab = std::move(spawn.nearTab) })
                .transform_error(paneErrorOf);
        }

        [[nodiscard]] std::expected<void, vtextension::PaneError> close(std::string_view pane) override
        {
            return _panes.close(_extension, pane).transform_error(paneErrorOf);
        }

        [[nodiscard]] std::expected<std::vector<vtextension::PaneInfo>, vtextension::PaneError> list()
            override
        {
            return _panes.list(_extension)
                .transform([](std::vector<OwnedPaneInfo> const& panes) {
                    return std::ranges::to<std::vector<vtextension::PaneInfo>>(
                        panes | std::views::transform([](OwnedPaneInfo const& info) {
                            return vtextension::PaneInfo {
                                .pane = info.pane,
                                .tag = info.tag,
                                .status = info.status.transform(agentStatusOf),
                                .message = info.status ? info.status->message : std::string {},
                                .program = info.program == PaneLiveness::Alive
                                               ? vtextension::PaneProgram::Alive
                                               : vtextension::PaneProgram::Gone,
                            };
                        }));
                })
                .transform_error(paneErrorOf);
        }

        [[nodiscard]] std::expected<void, vtextension::PaneError> reveal(std::string_view pane,
                                                                         vtextension::Origin origin) override
        {
            return _panes.reveal(_extension, pane, origin).transform_error(paneErrorOf);
        }

        [[nodiscard]] std::expected<void, vtextension::PaneError> write(std::string_view pane,
                                                                        std::string_view bytes) override
        {
            return _panes.write(_extension, pane, bytes).transform_error(paneErrorOf);
        }

        [[nodiscard]] vtextension::UserInput recentUserInput() const override
        {
            // A key or button press into one of this extension's served tabs within ServedInputGrace, on the
            // host's clock, not taken by a typing yet: another extension's tab, a shell, a focus or motion
            // report, none of them counts.
            return _input.untakenInputFrom(_extension) ? vtextension::UserInput::Recent
                                                       : vtextension::UserInput::None;
        }

        void takeUserInput() override { _input.takeInputFrom(_extension); }

      private:
        std::string _extension;
        IOwnedPanes& _panes;
        IServedTabLookup& _input;
    };

    /// @return The daemon world @p config declares, its problems logged.
    [[nodiscard]] std::unique_ptr<vtextension::DaemonExtensionRuntime> compose(
        vtextension::DaemonExtensionRuntimeConfig config,
        DaemonWorldServices const& services,
        vtextension::IExtensionPresence& presence,
        DaemonWorldWiring wiring)
    {
        auto composed = vtextension::DaemonExtensionRuntime::create(
            std::move(config),
            vtextension::DaemonExtensionRuntimeServices {
                .backend = services.backend,
                .runner = services.runner,
                .directories = services.directories,
                .files = services.files,
                .fileSystem = services.fileSystem,
                .locker = services.locker,
                .wallClock = services.wallClock,
                .localTime = services.localTime,
                .presence = presence,
                .tabsFor =
                    [wiring](vtextension::ServedTabOwner const& owner) {
                        return servedTabServiceOf(owner, wiring);
                    },
                .panesFor =
                    [wiring](vtextension::ServedTabOwner const& owner) { return paneHostOf(owner, wiring); },
                .onLog = &logExtensionMessage });
        for (auto const& problem: composed.problems)
            errorLog()("{}", problem.message);
        return std::move(composed.runtime);
    }

    /// @return @p consent as vthost carries it.
    [[nodiscard]] DaemonExtensionRequest requestOf(vtextension::PendingConsent const& consent)
    {
        auto request = DaemonExtensionRequest { .name = consent.name,
                                                .grantDigest = consent.grantDigest,
                                                .title = consent.question.title,
                                                .lines = {} };
        for (auto const& line: consent.question.lines)
            request.lines.emplace_back(line.text, static_cast<uint8_t>(line.weight));
        return request;
    }

    /// Who draws an extension's served tabs, by where it stands.
    enum class TabsDrawn : uint8_t
    {
        Unchanged = 0, ///< Whoever did before.
        ByHost,        ///< The host's frame: it stopped after repeated faults (IServedTabs::drawStopped).
        ByGuest,       ///< The extension again: it runs (IServedTabs::resumeDrawing).
    };

    /// What the status line shows of an extension, by where it stands.
    enum class StatusShows : uint8_t
    {
        Nothing = 0, ///< Nothing: it does not run, and says nothing of itself.
        Summary,     ///< The summary it last published.
        Notice,      ///< A notice naming it, PhaseRow::notice.
    };

    /// One phase of vtextension's, as vthost names it, who draws its tabs once it is there, and what the
    /// status line shows of it.
    struct PhaseRow
    {
        vtextension::DaemonExtensionPhase phase;
        vtcontrol::ExtensionState state;
        TabsDrawn tabs = TabsDrawn::Unchanged;
        StatusShows shows = StatusShows::Nothing;
        std::string_view notice = {}; ///< A format of the extension's name, for StatusShows::Notice.
    };

    inline constexpr auto PhaseRows = std::array {
        PhaseRow { .phase = vtextension::DaemonExtensionPhase::Stopped,
                   .state = vtcontrol::ExtensionState::Stopped },
        PhaseRow { .phase = vtextension::DaemonExtensionPhase::Pending,
                   .state = vtcontrol::ExtensionState::Pending },
        PhaseRow { .phase = vtextension::DaemonExtensionPhase::Denied,
                   .state = vtcontrol::ExtensionState::Denied },
        PhaseRow { .phase = vtextension::DaemonExtensionPhase::Running,
                   .state = vtcontrol::ExtensionState::Running,
                   .tabs = TabsDrawn::ByGuest,
                   .shows = StatusShows::Summary },
        PhaseRow { .phase = vtextension::DaemonExtensionPhase::Disabled,
                   .state = vtcontrol::ExtensionState::Disabled,
                   .tabs = TabsDrawn::ByHost,
                   .shows = StatusShows::Notice,
                   .notice = "{} disabled" },
        PhaseRow { .phase = vtextension::DaemonExtensionPhase::Failed,
                   .state = vtcontrol::ExtensionState::Failed,
                   .shows = StatusShows::Notice,
                   .notice = "{} failed" },
    };

    /// @return @p phase as vthost names it; null for a phase it has no row for.
    [[nodiscard]] PhaseRow const* rowOf(vtextension::DaemonExtensionPhase phase) noexcept
    {
        auto const row = std::ranges::find(PhaseRows, phase, &PhaseRow::phase);
        return row != PhaseRows.end() ? &*row : nullptr;
    }

    /// @return @p phase as vthost names it.
    [[nodiscard]] vtcontrol::ExtensionState stateOf(vtextension::DaemonExtensionPhase phase) noexcept
    {
        auto const* const row = rowOf(phase);
        return row != nullptr ? row->state : vtcontrol::ExtensionState::Stopped;
    }

    /// @return Who draws the served tabs of an extension that reached @p phase.
    [[nodiscard]] TabsDrawn tabsDrawnIn(vtextension::DaemonExtensionPhase phase) noexcept
    {
        auto const* const row = rowOf(phase);
        return row != nullptr ? row->tabs : TabsDrawn::Unchanged;
    }

    /// One hint vthost raises, as vtextension names it.
    struct HintRow
    {
        ServedHint served;
        vtextension::DaemonHint hint;
    };

    inline constexpr auto HintRows = std::array {
        HintRow { .served = ServedHint::Tabs, .hint = vtextension::DaemonHint::Tabs },
        HintRow { .served = ServedHint::Actions, .hint = vtextension::DaemonHint::Actions },
        HintRow { .served = ServedHint::Panes, .hint = vtextension::DaemonHint::Panes },
    };

    /// @return vthost's answer as vtextension's.
    [[nodiscard]] vtextension::GrantState grantOf(GrantState answer) noexcept
    {
        switch (answer)
        {
            case GrantState::Granted: return vtextension::GrantState::Granted;
            case GrantState::Denied: return vtextension::GrantState::Denied;
            case GrantState::Pending: break;
        }
        return vtextension::GrantState::Pending;
    }
} // namespace

std::unique_ptr<vtextension::IPaneHost> paneHostOf(vtextension::ServedTabOwner const& owner,
                                                   DaemonWorldWiring wiring)
{
    return std::make_unique<PaneHostAdapter>(owner.extension, wiring.panes, wiring.input);
}

std::unique_ptr<vtextension::IServedTabService> servedTabServiceOf(vtextension::ServedTabOwner const& owner,
                                                                   DaemonWorldWiring wiring)
{
    return std::make_unique<ServedTabAdapter>(owner, wiring);
}

DaemonWorldExtensions::DaemonWorldExtensions(vtextension::DaemonExtensionRuntimeConfig config,
                                             DaemonWorldServices const& services,
                                             DaemonWorldEvents events,
                                             OwnerPost post,
                                             DaemonWorldWiring wiring):
    _events { std::move(events) },
    _post { std::move(post) },
    _wiring { wiring },
    _runtime { compose(std::move(config), services, *this, wiring) }
{
}

template <typename Change>
void DaemonWorldExtensions::changingRequests(Change change)
{
    auto const before = pendingRequests();
    change();
    if (pendingRequests() == before)
        return;
    if (_events.requestsChanged)
        _events.requestsChanged();
    // Waiting for a grant, or no longer, is a state the palette shows.
    if (_events.presenceChanged)
        _events.presenceChanged();
}

void DaemonWorldExtensions::startOnDemand(std::string_view name)
{
    changingRequests([&] { _runtime->start(name); });
}

std::vector<DaemonExtensionRequest> DaemonWorldExtensions::pendingRequests() const
{
    auto requests = std::vector<DaemonExtensionRequest> {};
    for (auto const& consent: _runtime->pending())
        requests.push_back(requestOf(consent));
    return requests;
}

std::vector<DaemonExtensionListing> DaemonWorldExtensions::list() const
{
    auto const pending = pendingRequests();
    auto listings = std::vector<DaemonExtensionListing> {};
    for (auto const& entry: _runtime->entries())
    {
        auto listing = DaemonExtensionListing { .name = entry.name,
                                                .state = stateOf(entry.phase),
                                                .grantDigest = entry.grantDigest,
                                                .pending = {},
                                                .problem = entry.problem };
        if (auto const asked = std::ranges::find(pending, entry.name, &DaemonExtensionRequest::name);
            asked != pending.end())
            listing.pending = *asked;
        listings.push_back(std::move(listing));
    }
    return listings;
}

void DaemonWorldExtensions::answer(std::string_view name, std::string_view grantDigest, GrantState answer)
{
    // The host tells the windows the question is settled; where the extension then stands, it reports.
    _runtime->answer(name, grantDigest, grantOf(answer));
}

void DaemonWorldExtensions::revoke(std::string_view name)
{
    // The runtime starts a new run, which drops the old one's summary and whatever it still publishes; once
    // it returned, the summary is forgotten here too, whatever reached us meanwhile.
    changingRequests([&] { _runtime->revoke(name); });
    // Its dashboards would sit frozen: they close with its grant.
    _wiring.tabs.closeAll(name);
    auto const lock = std::scoped_lock { _mutex };
    if (auto const found = _shown.find(name); found != _shown.end())
        found->second.summary.reset();
}

std::optional<DaemonExtensionStatus> DaemonWorldExtensions::status(std::string_view name) const
{
    auto const entry = _runtime->entryOf(name);
    if (!entry)
        return std::nullopt;
    auto status =
        DaemonExtensionStatus { .state = stateOf(entry->phase), .summary = {}, .detail = {}, .problem = {} };
    if (status.state == vtcontrol::ExtensionState::Failed)
        status.problem = entry->problem;
    status.lastFault = lastFaultOf(name);
    if (auto published = summary(name))
    {
        status.summary = std::move(published->shortText);
        status.detail = std::move(published->detail);
    }
    return status;
}

vtbackend::IDaemonExtensionSummaries const& DaemonWorldExtensions::summaries() const noexcept
{
    return *this;
}

std::string DaemonWorldExtensions::summaryOf(std::string_view name) const
{
    auto const lock = std::scoped_lock { _mutex };
    auto const found = _shown.find(name);
    if (found == _shown.end())
        return {};
    auto const& shown = found->second;
    auto const* const row = rowOf(shown.phase);
    if (row == nullptr)
        return {};
    switch (row->shows)
    {
        case StatusShows::Nothing: return {};
        case StatusShows::Summary: return shown.summary ? shown.summary->shortText : std::string {};
        case StatusShows::Notice: return std::vformat(row->notice, std::make_format_args(name));
    }
    return {};
}

std::vector<ExtensionActionRows> DaemonWorldExtensions::actionRows() const
{
    auto all = std::vector<ExtensionActionRows> {};
    for (auto const& entry: _runtime->entries())
    {
        auto rows = ExtensionActionRows {
            .extension = entry.name, .title = entry.title, .state = stateOf(entry.phase), .rows = {}
        };
        for (auto const& action: entry.actions)
            rows.rows.emplace_back(action.id, action.title);
        all.push_back(std::move(rows));
    }
    return all;
}

void DaemonWorldExtensions::hint(std::string_view name, ServedHint hint)
{
    auto const row = std::ranges::find(HintRows, hint, &HintRow::served);
    if (row != HintRows.end())
        _runtime->hint(name, row->hint);
}

void DaemonWorldExtensions::restart(std::string_view name)
{
    _runtime->restart(name);
}

void DaemonWorldExtensions::stop() noexcept
{
    _runtime->stop();
}

std::string DaemonWorldExtensions::lastFaultOf(std::string_view name) const
{
    auto const status = _runtime->status(name);
    if (!status || !status->lastFault)
        return {};
    return vtextension::neutralizedForDisplay(vtextension::errorText(*status->lastFault));
}

void DaemonWorldExtensions::drawStoppedIfDisabled(std::string const& name)
{
    // Restarted since the run was disabled: the extension draws again.
    auto const status = _runtime->status(name);
    if (!status || status->state != vtextension::DaemonRunnerState::Disabled)
        return;
    auto const entry = _runtime->entryOf(name);
    if (!entry)
        return;
    _wiring.tabs.drawStopped(name, entry->title, lastFaultOf(name));
}

std::optional<DaemonExtensionSummary> DaemonWorldExtensions::summary(std::string_view name) const
{
    auto const lock = std::scoped_lock { _mutex };
    auto const found = _shown.find(name);
    if (found == _shown.end())
        return std::nullopt;
    return found->second.summary;
}

DaemonWorldExtensions::Shown* DaemonWorldExtensions::shownAs(std::string_view name,
                                                             vtextension::DaemonRunGeneration generation)
{
    auto found = _shown.find(name);
    if (found == _shown.end())
        found = _shown
                    .emplace(std::string(name),
                             Shown { .generation = generation,
                                     .phase = vtextension::DaemonExtensionPhase::Stopped,
                                     .summary = {} })
                    .first;
    auto& shown = found->second;
    if (generation < shown.generation)
        return nullptr;
    if (generation > shown.generation)
        shown = Shown { .generation = generation,
                        .phase = vtextension::DaemonExtensionPhase::Stopped,
                        .summary = {} };
    return &shown;
}

void DaemonWorldExtensions::publishSummary(std::string_view extension,
                                           vtextension::DaemonRunGeneration generation,
                                           std::string_view shortText,
                                           std::string_view detail)
{
    {
        auto const lock = std::scoped_lock { _mutex };
        auto* const shown = shownAs(extension, generation);
        if (shown == nullptr)
            return; // A run revoked since: what it says is no longer shown.
        auto published =
            DaemonExtensionSummary { .shortText = std::string(shortText), .detail = std::string(detail) };
        // Said again as it stands: nothing to repaint.
        if (shown->summary == published)
            return;
        shown->summary = std::move(published);
    }
    if (_events.summaryChanged)
        _events.summaryChanged();
}

void DaemonWorldExtensions::phaseChanged(std::string_view extension,
                                         vtextension::DaemonRunGeneration generation,
                                         vtextension::DaemonExtensionPhase phase)
{
    auto repaints = true;
    {
        auto const lock = std::scoped_lock { _mutex };
        // The same phase of the same run, said again, shows nothing new; a run's first word replaces
        // what the one before it showed (shownAs()).
        if (auto const known = _shown.find(extension); known != _shown.end())
            repaints = known->second.generation != generation || known->second.phase != phase;
        auto* const shown = shownAs(extension, generation);
        if (shown == nullptr)
            return;
        shown->phase = phase;
    }
    switch (tabsDrawnIn(phase))
    {
        case TabsDrawn::Unchanged: break;
        // The runtime, which knows its title and fault, is asked on its owner's thread.
        case TabsDrawn::ByHost:
            _post([this, name = std::string(extension)] { drawStoppedIfDisabled(name); });
            break;
        case TabsDrawn::ByGuest: _wiring.tabs.resumeDrawing(extension); break;
    }
    // Every phase change repaints: what the status line and the palette show follows from it.
    if (!repaints)
        return;
    if (_events.summaryChanged)
        _events.summaryChanged();
    if (_events.presenceChanged)
        _events.presenceChanged();
}

} // namespace vthost
