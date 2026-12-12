// SPDX-License-Identifier: Apache-2.0
#include <contour/platform/ColorConversion.hpp>
#include <contour/window/AttentionJump.hpp>
#include <contour/window/ChromeKeys.hpp>
#include <contour/window/DisclosureWords.hpp>
#include <contour/window/NodeDrag.hpp>
#include <contour/window/QtString.hpp>
#include <contour/window/SidebarDropPolicy.hpp>
#include <contour/window/SidebarModel.hpp>
#include <contour/window/TabIconVariant.hpp>

#include <core/Overloaded.hpp>
#include <core/Utils.hpp>

#include <QtCore/QByteArray>
#include <QtCore/QCoreApplication>
#include <QtCore/QHash>
#include <QtCore/QStringList>
#include <QtCore/QVariant>
#include <QtCore/QVariantList>
#include <QtGui/QColor>
#include <QtQml/QQmlEngine>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <format>
#include <initializer_list>
#include <ranges>
#include <span>
#include <tuple>
#include <utility>
#include <variant>

namespace contour::window
{

namespace
{
    using namespace std::chrono_literals;

    /// How often the running times are re-formatted: the most the sidebar ever repaints by itself.
    constexpr auto TickInterval = 1000ms;

    struct RoleName
    {
        SidebarModel::Roles role;
        char const* name;
    };

    constexpr auto RoleNames = std::array {
        RoleName { SidebarModel::KindRole, "kind" },
        RoleName { SidebarModel::DepthRole, "depth" },
        RoleName { SidebarModel::TitleRole, "title" },
        RoleName { SidebarModel::ReasonRole, "reason" },
        RoleName { SidebarModel::GitTextRole, "gitText" },
        RoleName { SidebarModel::TimeTextRole, "timeText" },
        RoleName { SidebarModel::TimeKindRole, "timeKind" },
        RoleName { SidebarModel::ProgressRole, "progress" },
        RoleName { SidebarModel::UrgencyRole, "urgency" },
        RoleName { SidebarModel::GlyphRole, "glyph" },
        RoleName { SidebarModel::ExpansionRole, "expansion" },
        RoleName { SidebarModel::SelectedRole, "selected" },
        RoleName { SidebarModel::TreeLinesRole, "treeLines" },
        RoleName { SidebarModel::AccessibleNameRole, "accessibleName" },
        RoleName { SidebarModel::ProgramRole, "program" },
        RoleName { SidebarModel::FolderRole, "folder" },
        RoleName { SidebarModel::ReasonLabelRole, "reasonLabel" },
        RoleName { SidebarModel::ReasonCommandRole, "reasonCommand" },
        RoleName { SidebarModel::TreeTextRole, "treeText" },
        RoleName { SidebarModel::MeterTextRole, "meterText" },
        RoleName { SidebarModel::HoverDetailRole, "hoverDetail" },
        RoleName { SidebarModel::ProgressFractionRole, "progressFraction" },
        RoleName { SidebarModel::FullReasonRole, "fullReason" },
        RoleName { SidebarModel::FullReasonLabelRole, "fullReasonLabel" },
        RoleName { SidebarModel::FullReasonCommandRole, "fullReasonCommand" },
        RoleName { SidebarModel::AccessibleDescriptionRole, "accessibleDescription" },
        RoleName { SidebarModel::SelectionRole, "selection" },
        RoleName { SidebarModel::TreeTextContinuedRole, "treeTextContinued" },
        RoleName { SidebarModel::SecondLineRole, "secondLine" },
        RoleName { SidebarModel::IdleLineRole, "idleLine" },
        RoleName { SidebarModel::TabColorRole, "tabColor" },
        RoleName { SidebarModel::WorkspaceColorRole, "workspaceColor" },
        RoleName { SidebarModel::RailTextRole, "railText" },
        RoleName { SidebarModel::RailTextContinuedRole, "railTextContinued" },
        RoleName { SidebarModel::IconRole, "icon" },
    };

    [[nodiscard]] QString qs(std::string const& text)
    {
        return QString::fromStdString(text);
    }

    /// @return What a row of @p kind is, as a screen reader says it.
    [[nodiscard]] QString kindWord(SidebarRowKind kind)
    {
        switch (kind)
        {
            case SidebarRowKind::Workspace: return SidebarModel::tr("Workspace");
            case SidebarRowKind::Tab: return SidebarModel::tr("Tab");
            case SidebarRowKind::Pane: return SidebarModel::tr("Pane");
        }
        return {};
    }

    /// One count of panes, as words in the plural form @p count takes. The English source text carries both
    /// forms, so it reads right where no translation is loaded; a translation picks its own forms by %n.
    struct CountWords
    {
        char const* one;   ///< The source text for one pane.
        char const* other; ///< The source text for any other count.
    };

    /// @return @p words for @p count, translated.
    [[nodiscard]] QString counted(CountWords const& words, uint32_t count)
    {
        auto const n = static_cast<int>(count);
        return SidebarModel::tr(count == 1 ? words.one : words.other, nullptr, n);
    }

    constexpr auto PanesNeedYou =
        CountWords { .one = QT_TR_NOOP("%n pane needs you"), .other = QT_TR_NOOP("%n panes need you") };
    constexpr auto PanesWorking =
        CountWords { .one = QT_TR_NOOP("%n pane working"), .other = QT_TR_NOOP("%n panes working") };
    constexpr auto FooterNeedYou =
        CountWords { .one = QT_TR_NOOP("%n needs you"), .other = QT_TR_NOOP("%n need you") };
    constexpr auto FooterWorking =
        CountWords { .one = QT_TR_NOOP("%n working"), .other = QT_TR_NOOP("%n working") };
    constexpr auto FooterNeedYouCompact =
        CountWords { .one = QT_TR_NOOP("%n waiting"), .other = QT_TR_NOOP("%n waiting") };
    constexpr auto FooterWorkingCompact =
        CountWords { .one = QT_TR_NOOP("%n busy"), .other = QT_TR_NOOP("%n busy") };

    /// @return What @p urgency says of a row, translated; empty for Idle.
    [[nodiscard]] QString urgencyWords(Urgency urgency)
    {
        switch (urgency)
        {
            case Urgency::Idle: return {};
            case Urgency::UnseenOutput: return SidebarModel::tr("new output");
            case Urgency::Working: return SidebarModel::tr("working");
            case Urgency::DoneUnseen: return SidebarModel::tr("done");
            case Urgency::Failed: return SidebarModel::tr("failed");
            case Urgency::NeedsYou: return SidebarModel::tr("needs you");
        }
        return {};
    }

    /// The roles in which @p before and @p after differ: every one data() serves from what changed.
    [[nodiscard]] QList<int> changedRoles(SidebarRow const& before, SidebarRow const& after)
    {
        auto roles = QList<int> {};
        auto const note = [&](bool same, std::initializer_list<int> served) {
            if (!same)
                for (auto const role: served)
                    roles.push_back(role);
        };
        note(before.depth == after.depth, { SidebarModel::DepthRole });
        note(before.title == after.title,
             { SidebarModel::TitleRole, Qt::DisplayRole, Qt::AccessibleTextRole });
        note(before.reason == after.reason && before.reasonLabel == after.reasonLabel
                 && before.reasonSeparator == after.reasonSeparator
                 && before.reasonCommand == after.reasonCommand,
             { SidebarModel::ReasonRole, SidebarModel::ReasonLabelRole, SidebarModel::ReasonCommandRole });
        note(before.fullReason == after.fullReason && before.fullReasonLabel == after.fullReasonLabel
                 && before.fullReasonCommand == after.fullReasonCommand,
             { SidebarModel::FullReasonRole,
               SidebarModel::FullReasonLabelRole,
               SidebarModel::FullReasonCommandRole });
        note(before.program == after.program, { SidebarModel::ProgramRole });
        note(before.folder == after.folder, { SidebarModel::FolderRole });
        note(hoverDetailOf(before) == hoverDetailOf(after), { SidebarModel::HoverDetailRole });
        note(before.gitText == after.gitText, { SidebarModel::GitTextRole });
        note(before.time.text == after.time.text, { SidebarModel::TimeTextRole });
        note(before.time.kind == after.time.kind, { SidebarModel::TimeKindRole });
        note(before.time.percent == after.time.percent,
             { SidebarModel::ProgressRole, SidebarModel::MeterTextRole, SidebarModel::ProgressFractionRole });
        note(before.urgency == after.urgency, { SidebarModel::UrgencyRole });
        note(before.glyph == after.glyph, { SidebarModel::GlyphRole });
        note(before.icon == after.icon, { SidebarModel::IconRole });
        note(before.expansion == after.expansion, { SidebarModel::ExpansionRole });
        note(before.selection == after.selection, { SidebarModel::SelectedRole });
        note(before.lines == after.lines && before.depth == after.depth,
             { SidebarModel::TreeLinesRole, SidebarModel::TreeTextRole });
        note(before.selection == after.selection, { SidebarModel::SelectionRole });
        note(before.continued == after.continued && before.depth == after.depth,
             { SidebarModel::TreeTextContinuedRole });
        note(secondLineOf(before) == secondLineOf(after), { SidebarModel::SecondLineRole });
        note(idleLineOf(before) == idleLineOf(after), { SidebarModel::IdleLineRole });
        note(before.tabColor == after.tabColor, { SidebarModel::TabColorRole });
        note(before.workspaceColor == after.workspaceColor, { SidebarModel::WorkspaceColorRole });
        note(workspaceRailCellsOf(before) == workspaceRailCellsOf(after),
             { SidebarModel::RailTextRole, SidebarModel::RailTextContinuedRole });
        // The spoken name is the title; the description folds in the kind and the status, not a running time.
        if (accessibleNameOf(before) != accessibleNameOf(after))
            for (auto const role: { static_cast<int>(SidebarModel::AccessibleNameRole),
                                    static_cast<int>(Qt::AccessibleTextRole) })
                if (!roles.contains(role))
                    roles.push_back(role);
        if (accessibleDescriptionOf(before) != accessibleDescriptionOf(after))
            roles.push_back(SidebarModel::AccessibleDescriptionRole);
        return roles;
    }

    [[nodiscard]] bool showsRunningTime(SidebarRow const& row) noexcept
    {
        return row.time.kind == TimeKind::Live || row.time.kind == TimeKind::Relative;
    }

    /// The panes under @p row, from @p directory.
    [[nodiscard]] std::vector<PaneKey> panesUnder(WorkspaceDirectory const& directory,
                                                  SidebarRowKey const& key)
    {
        auto keys = std::vector<PaneKey> {};
        for (auto const& workspace: directory.workspaces)
        {
            if (workspace.id != key.workspace)
                continue;
            for (auto const& tab: workspace.tabs)
            {
                if (key.kind != SidebarRowKind::Workspace && tab.id != key.tab)
                    continue;
                for (auto const& pane: tab.panes)
                    if (key.kind != SidebarRowKind::Pane || pane.key == key.pane)
                        keys.push_back(pane.key);
            }
        }
        return keys;
    }

    /// @param disclosure Whether a row's children show.
    /// @return The word a screen reader says for it, translated once for every control that says it.
    QString disclosureText(Disclosure disclosure)
    {
        return QCoreApplication::translate(std::string(DisclosureContext).c_str(),
                                           std::string(disclosureWord(disclosure)).c_str());
    }

} // namespace

void registerSidebarQmlTypes()
{
    // Function-local, so the first call registers and every later one returns: the application registers
    // once at start, the test runner once after its application object is built.
    static auto const registered = [] {
        qmlRegisterUncreatableMetaObject(sidebarrows::staticMetaObject,
                                         "Contour.Terminal",
                                         1,
                                         0,
                                         "SidebarRows",
                                         QStringLiteral("SidebarRows holds enums only."));
        return true;
    }();
    (void) registered;
}

QString accessibleNameOf(SidebarRow const& row)
{
    return qs(row.title);
}

QString accessibleDescriptionOf(SidebarRow const& row)
{
    auto parts = QStringList { kindWord(row.key.kind) };
    // The fold is a state a tree item would carry; Qt Quick's Accessible has none for it, so it is said here.
    switch (row.expansion)
    {
        case RowExpansion::None: break;
        case RowExpansion::Collapsed: parts.push_back(disclosureText(Disclosure::Collapsed)); break;
        case RowExpansion::Expanded: parts.push_back(disclosureText(Disclosure::Expanded)); break;
    }
    if (row.leaves.needYou > 0)
        parts.push_back(counted(PanesNeedYou, row.leaves.needYou));
    else if (row.leaves.working > 0)
        parts.push_back(counted(PanesWorking, row.leaves.working));
    // A row's own working or needing pane is counted above; what else it says, it says in words.
    else if (row.urgency != Urgency::Working && row.urgency != Urgency::NeedsYou)
        if (auto words = urgencyWords(row.urgency); !words.isEmpty())
            parts.push_back(std::move(words));
    if (row.selection == RowSelection::ContainsSelected)
        parts.push_back(SidebarModel::tr("holds the current tab"));
    return parts.join(QStringLiteral(", "));
}

QString footerTextOf(SidebarFooter const& footer)
{
    auto parts = QStringList {};
    if (footer.needYou > 0)
        parts.push_back(counted(FooterNeedYou, footer.needYou));
    if (footer.working > 0)
        parts.push_back(counted(FooterWorking, footer.working));
    return parts.join(QStringLiteral(" · "));
}

QString footerCompactTextOf(SidebarFooter const& footer)
{
    auto parts = QStringList {};
    if (footer.needYou > 0)
        parts.push_back(counted(FooterNeedYouCompact, footer.needYou));
    if (footer.working > 0)
        parts.push_back(counted(FooterWorkingCompact, footer.working));
    return parts.join(QStringLiteral(" · "));
}

SidebarModel::SidebarModel(ISidebarHost& host,
                           TabAttention const& attention,
                           core::platform::IWallClock const& clock,
                           platform::Announcer& announcer,
                           QObject* parent):
    QAbstractListModel(parent),
    _host { host },
    _attention { attention },
    _clock { clock },
    _announcer { announcer }
{
    _timer.setInterval(TickInterval);
    _timer.setTimerType(Qt::CoarseTimer);
    connect(&_timer, &QTimer::timeout, this, &SidebarModel::refreshNow);
    refreshNow();
}

int SidebarModel::rowCount(QModelIndex const& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(_rows.size());
}

QHash<int, QByteArray> SidebarModel::roleNames() const
{
    auto names = QHash<int, QByteArray> {};
    for (auto const& entry: RoleNames)
        names.insert(entry.role, entry.name);
    return names;
}

SidebarRow const* SidebarModel::rowAt(int row) const noexcept
{
    if (row < 0 || static_cast<std::size_t>(row) >= _rows.size())
        return nullptr;
    return &_rows[static_cast<std::size_t>(row)];
}

QVariantMap sidebarCommandMap()
{
    auto commands = QVariantMap {};
    for (auto const& [name, command]: SidebarCommandNames)
        commands.insert(QString::fromLatin1(name.data(), static_cast<qsizetype>(name.size())),
                        static_cast<int>(command));
    return commands;
}

int SidebarModel::collapseOrParent(int row)
{
    auto const* const shown = rowAt(row);
    if (shown == nullptr)
        return row;
    if (shown->expansion == RowExpansion::Expanded)
    {
        collapse(row);
        return row;
    }
    auto const parent = parentRowOf(_rows, row);
    return parent >= 0 ? parent : row;
}

int SidebarModel::expandOrChild(int row)
{
    auto const* const shown = rowAt(row);
    if (shown == nullptr)
        return row;
    switch (shown->expansion)
    {
        case RowExpansion::None: return row;
        case RowExpansion::Collapsed: expand(row); return row;
        case RowExpansion::Expanded: return parentRowOf(_rows, row + 1) == row ? row + 1 : row;
    }
    return row;
}

int SidebarModel::rowIndexOf(SidebarRowKey const& key) const noexcept
{
    auto const at = std::ranges::find(_rows, key, &SidebarRow::key);
    return at == _rows.end() ? -1 : static_cast<int>(std::distance(_rows.begin(), at));
}

QVariant SidebarModel::data(QModelIndex const& index, int role) const
{
    auto const* const row = index.isValid() ? rowAt(index.row()) : nullptr;
    if (row == nullptr)
        return {};
    switch (role)
    {
        case KindRole: return static_cast<int>(row->key.kind);
        case DepthRole: return static_cast<int>(row->depth);
        case TitleRole: return qs(row->title);
        case ReasonRole: return qs(row->reason);
        case FullReasonRole: return qs(row->fullReason);
        case GitTextRole: return qs(row->gitText);
        case TimeTextRole: return qs(row->time.text);
        case TimeKindRole: return static_cast<int>(row->time.kind);
        case ProgressRole: return row->time.percent ? static_cast<int>(*row->time.percent) : -1;
        case UrgencyRole: return static_cast<int>(row->urgency);
        case GlyphRole: return static_cast<int>(row->glyph);
        case ExpansionRole: return static_cast<int>(row->expansion);
        case SelectedRole: return row->selection == RowSelection::Selected;
        case TreeLinesRole: {
            auto glyphs = QVariantList {};
            for (auto const glyph: row->lines.columns)
                glyphs.push_back(static_cast<int>(glyph));
            return glyphs;
        }
        case AccessibleNameRole: return accessibleNameOf(*row);
        case ProgramRole: return qs(row->program);
        case FolderRole: return qs(row->folder);
        // The sidebar always draws the command (elided), so the separator is drawn with the words.
        case ReasonLabelRole: return qs(row->reasonLabel + row->reasonSeparator);
        case ReasonCommandRole: return qs(row->reasonCommand);
        case FullReasonLabelRole: return qs(row->fullReasonLabel);
        case FullReasonCommandRole: return qs(row->fullReasonCommand);
        case TreeTextRole: return qs(treeLinesText(row->lines, row->depth));
        case MeterTextRole: return row->time.percent ? qs(meterText(*row->time.percent)) : QString {};
        case HoverDetailRole: return qs(hoverDetailOf(*row));
        case ProgressFractionRole:
            return row->time.percent ? std::clamp(static_cast<double>(*row->time.percent), 0.0, 100.0) / 100.0
                                     : 0.0;
        case Qt::DisplayRole: return qs(row->title);
        case Qt::AccessibleTextRole: return accessibleNameOf(*row);
        case Qt::AccessibleDescriptionRole:
        case AccessibleDescriptionRole: return accessibleDescriptionOf(*row);
        case SelectionRole: return static_cast<int>(row->selection);
        case TreeTextContinuedRole: return qs(treeContinuationText(*row));
        case SecondLineRole: return static_cast<int>(secondLineOf(*row));
        case IdleLineRole: return qs(idleLineOf(*row));
        case TabColorRole:
            return row->tabColor ? platform::toQColor(*row->tabColor) : QColor { Qt::transparent };
        case WorkspaceColorRole:
            return row->workspaceColor ? platform::toQColor(*row->workspaceColor)
                                       : QColor { Qt::transparent };
        case RailTextRole: return qs(workspaceRailCellsOf(*row).first);
        case RailTextContinuedRole: return qs(workspaceRailCellsOf(*row).second);
        case IconRole: return row->icon ? tabIconVariant(*row->icon) : QVariantMap {};
        default: break;
    }
    return {};
}

void SidebarModel::setPresence(SidebarPresence presence)
{
    if (_presence == presence)
        return;
    _presence = presence;
    if (_presence == SidebarPresence::Shown)
        noteChanged(); // The times stood still while nobody looked.
    updateTimer();
}

void SidebarModel::updateTimer()
{
    auto const needed = _presence == SidebarPresence::Shown && std::ranges::any_of(_rows, showsRunningTime);
    if (needed && !_timer.isActive())
        _timer.start();
    else if (!needed && _timer.isActive())
        _timer.stop();
}

void SidebarModel::noteChanged()
{
    if (std::exchange(_rowsState, RowsState::Stale) == RowsState::Stale)
        return;
    QMetaObject::invokeMethod(this, &SidebarModel::refreshNow, Qt::QueuedConnection);
}

WorkspaceDirectory SidebarModel::directory() const
{
    auto const* const source = _host.directorySource();
    return source != nullptr ? source->directory() : WorkspaceDirectory {};
}

SidebarModel::Rebuilt SidebarModel::build(WorkspaceDirectory const& given) const
{
    // A tab the window holds is called what its strip and breadcrumb call it: the window's to say, from its
    // profile's template and what runs in it, which the directory knows neither of.
    auto directory = given;
    for (auto& workspace: directory.workspaces)
        for (auto& tab: workspace.tabs)
            if (auto title = _host.tabTitle(tab))
                tab.name = std::move(*title);
    auto const displayed = _host.displayedTab(directory);
    auto listing = sidebarListing(directory, _attention, _state, _clock.now(), displayed);
    // A tab's icon is the window's to say: the directory knows neither its profile nor what runs in it.
    for (auto& row: listing.rows)
        if (row.key.kind == SidebarRowKind::Tab)
            if (auto const listed = findTab(directory, row.key.workspace, row.key.tab))
                row.icon = _host.tabIcon(*listed->tab);
    // A window that follows no selection shows the workspace of the tab it displays.
    auto current = directory.selected;
    if (!current && displayed)
        current = displayed->workspace;
    // The footer and the summary count every pane and workspace, whatever the filter hides.
    auto footer = sidebarFooter(listing.workspaces);
    auto summary = sidebarSummary(listing.workspaces, current);
    return Rebuilt { .rows = std::move(listing.rows),
                     .workspaces = std::move(listing.workspaces),
                     .footer = footer,
                     .summary = std::move(summary),
                     .displayed = displayed,
                     .currentWorkspace = current };
}

void SidebarModel::refreshNow()
{
    auto const unbuilt = std::exchange(_rowsState, RowsState::Current) == RowsState::Unbuilt;
    auto const current = directory();
    auto built = build(current);
    announceNewNeeds(current);
    if (unbuilt)
        resetRows(std::move(built.rows));
    else
        apply(std::move(built.rows));

    auto const workspacesMoved = _workspaceRows != built.workspaces;
    _workspaceRows = std::move(built.workspaces);
    if (std::exchange(_footer, built.footer) != built.footer)
        emit footerChanged();
    auto const index = [&] {
        // The displayed tab's row, or the folded workspace that holds it.
        auto const at = std::ranges::find_if(
            _rows, [](SidebarRow const& row) { return row.selection != RowSelection::None; });
        return at == _rows.end() ? -1 : static_cast<int>(std::distance(_rows.begin(), at));
    }();
    if (std::exchange(_currentIndex, index) != index)
        emit currentIndexChanged();
    auto const workspaceIndex = built.currentWorkspace ? rowIndexOf({ .kind = SidebarRowKind::Workspace,
                                                                      .workspace = *built.currentWorkspace,
                                                                      .tab = 0,
                                                                      .pane = {} })
                                                       : -1;
    auto const summaryMoved = std::exchange(_summary, built.summary) != built.summary;
    if (std::exchange(_currentWorkspaceIndex, workspaceIndex) != workspaceIndex || summaryMoved)
        emit summaryChanged();
    if (workspacesMoved)
        emit workspaceRowsChanged();
    updateTimer();
}

void SidebarModel::resetRows(std::vector<SidebarRow> next)
{
    beginResetModel();
    _rows = std::move(next);
    endResetModel();
}

void SidebarModel::apply(std::vector<SidebarRow> next)
{

    auto const gone = [&](SidebarRow const& row) {
        return std::ranges::none_of(next, [&](SidebarRow const& other) { return other.key == row.key; });
    };
    // Removals, from the end, so each run's indices stay what they were when it was found.
    for (auto at = static_cast<int>(_rows.size()) - 1; at >= 0;)
    {
        if (!gone(_rows[static_cast<std::size_t>(at)]))
        {
            --at;
            continue;
        }
        auto first = at;
        while (first > 0 && gone(_rows[static_cast<std::size_t>(first - 1)]))
            --first;
        beginRemoveRows({}, first, at);
        _rows.erase(_rows.begin() + first, _rows.begin() + at + 1);
        endRemoveRows();
        at = first - 1;
    }

    // What is left is in the old order: bring it to the new one, a move or an insertion at a time.
    for (auto const [at, row]: core::views::enumerate(next))
    {
        auto const target = static_cast<int>(at);
        if (static_cast<std::size_t>(target) < _rows.size() && _rows[at].key == row.key)
            continue;
        auto const found = std::ranges::find(_rows, row.key, &SidebarRow::key);
        if (found != _rows.end())
        {
            auto const from = static_cast<int>(std::distance(_rows.begin(), found));
            beginMoveRows({}, from, from, {}, target);
            auto moved = std::move(*found);
            _rows.erase(found);
            _rows.insert(_rows.begin() + target, std::move(moved));
            endMoveRows();
        }
        else
        {
            // The run of new rows that follows goes in with it.
            auto last = at;
            while (last + 1 < next.size()
                   && std::ranges::find(_rows, next[last + 1].key, &SidebarRow::key) == _rows.end())
                ++last;
            beginInsertRows({}, target, static_cast<int>(last));
            _rows.insert(_rows.begin() + target,
                         next.begin() + static_cast<std::ptrdiff_t>(at),
                         next.begin() + static_cast<std::ptrdiff_t>(last + 1));
            endInsertRows();
        }
    }

    // Same rows in the same places: tell the view what changed in them, one signal per run of rows.
    auto first = std::optional<int> {};
    auto runRoles = QList<int> {};
    auto const flush = [&](int last) {
        if (!first)
            return;
        emit dataChanged(index(*first), index(last), runRoles);
        first.reset();
        runRoles.clear();
    };
    for (auto const [at, row]: core::views::enumerate(next))
    {
        auto const roles = changedRoles(_rows[at], row);
        if (roles.isEmpty())
        {
            flush(static_cast<int>(at) - 1);
            _rows[at] = row;
            continue;
        }
        if (!first)
            first = static_cast<int>(at);
        for (auto const role: roles)
            if (!runRoles.contains(role))
                runRoles.push_back(role);
        _rows[at] = row;
    }
    flush(static_cast<int>(next.size()) - 1);
}

void SidebarModel::announceNewNeeds(WorkspaceDirectory const& directory)
{
    // The first build, and the first after the window's source was swapped or attached, only learn what
    // already was: a window opening or switching daemons is not news. No source was read before the first
    // build, so it is one whose source differs; and one with no source lists nothing.
    auto const* const source = _host.directorySource();
    auto const baseline = source != _source;
    _source = source;
    auto urgencies = std::map<PaneKey, Urgency> {};
    for (auto const& workspace: directory.workspaces)
        for (auto const& tab: workspace.tabs)
            for (auto const& pane: tab.panes)
            {
                auto const urgency = paneUrgency(pane, _attention.of(pane.key));
                urgencies.insert_or_assign(pane.key, urgency);
                auto const before = _paneUrgency.find(pane.key);
                auto const rose = urgency == Urgency::NeedsYou
                                  && (before == _paneUrgency.end() || before->second != Urgency::NeedsYou);
                // The first build only learns what already was: a window opening is not news.
                if (baseline || !rose || _activity != WindowActivity::Active
                    || directory.selected == workspace.id)
                    continue;
                auto const& title = !pane.title.empty() ? pane.title : tab.name;
                _announcer.announce(
                    tr("%1 in %2 needs you")
                        .arg(qs(title), workspace.name.empty() ? tr("a workspace") : qs(workspace.name)),
                    QAccessible::AnnouncementPoliteness::Polite);
            }
    _paneUrgency = std::move(urgencies);
}

void SidebarModel::activate(int row)
{
    std::ignore = activateRow(row);
}

sidebarrows::RowActivation SidebarModel::activateRow(int row)
{
    auto const* const shown = rowAt(row);
    if (shown == nullptr)
        return sidebarrows::RowActivation::Nothing;
    switch (shown->key.kind)
    {
        case SidebarRowKind::Workspace: _host.showWorkspace(shown->key.workspace); break;
        case SidebarRowKind::Tab:
        case SidebarRowKind::Pane:
            // A tab shows its first pane; showing one selects its workspace, activates its tab and focuses
            // it, and counts it as seen.
            if (auto const panes = panesUnder(directory(), shown->key); !panes.empty())
                _host.showPane(panes.front());
            break;
    }
    noteChanged();
    return sidebarrows::RowActivation::Shown;
}

void SidebarModel::setExpansion(int row, RowExpansion wanted)
{
    auto const* const shown = rowAt(row);
    if (shown == nullptr || shown->expansion == RowExpansion::None || shown->expansion == wanted)
        return;
    auto const& key = shown->key;
    auto const collapsing = wanted == RowExpansion::Collapsed;
    switch (key.kind)
    {
        case SidebarRowKind::Workspace:
            if (collapsing)
                _state.collapsedWorkspaces.insert(key.workspace);
            else
                _state.collapsedWorkspaces.erase(key.workspace);
            break;
        case SidebarRowKind::Tab: {
            auto const tab = TabRef { .workspace = key.workspace, .tab = key.tab };
            if (collapsing)
                _state.collapsedTabs.insert(tab);
            else
                _state.collapsedTabs.erase(tab);
            break;
        }
        case SidebarRowKind::Pane: return;
    }
    refreshNow();
}

void SidebarModel::toggle(int row)
{
    if (auto const* const shown = rowAt(row))
        setExpansion(row,
                     shown->expansion == RowExpansion::Expanded ? RowExpansion::Collapsed
                                                                : RowExpansion::Expanded);
}

void SidebarModel::expand(int row)
{
    setExpansion(row, RowExpansion::Expanded);
}

void SidebarModel::collapse(int row)
{
    setExpansion(row, RowExpansion::Collapsed);
}

void SidebarModel::rename(int row, QString const& name)
{
    auto const* const shown = rowAt(row);
    if (shown == nullptr)
        return;
    switch (shown->key.kind)
    {
        case SidebarRowKind::Workspace:
            _host.renameWorkspace(shown->key.workspace, name.toStdString());
            break;
        case SidebarRowKind::Tab:
            _host.renameTab(TabRef { .workspace = shown->key.workspace, .tab = shown->key.tab },
                            name.toStdString());
            break;
        case SidebarRowKind::Pane: break;
    }
}

void SidebarModel::markSeen(int row)
{
    auto const* const shown = rowAt(row);
    if (shown == nullptr)
        return;
    for (auto const pane: panesUnder(directory(), shown->key))
        _host.markSeen(pane);
    noteChanged();
}

QStringList SidebarModel::hoverLines(int row) const
{
    auto const* const shown = rowAt(row);
    if (shown == nullptr || shown->key.kind == SidebarRowKind::Workspace)
        return {};
    return toQStringList(_host.hoverLines(shown->key));
}

void SidebarModel::openContextMenu(int row, QPointF windowPosition)
{
    if (auto const* const shown = rowAt(row))
        _host.openContextMenu(*shown, windowPosition);
}

void SidebarModel::setFilter(QString const& text)
{
    auto filter = text.toStdString();
    if (filter == _state.filter)
        return;
    _state.filter = std::move(filter);
    refreshNow();
}

std::optional<SidebarModel::Dragged> SidebarModel::draggedOf(QString const& payload) const
{
    auto const drag = parseNodeDrag(payload);
    // Ids are the host's own: another host's tab 3 or workspace 2 is not this one's.
    if (!drag || drag->host != _host.hostIdentity())
        return std::nullopt;
    auto const current = directory();
    auto const host = _host.hostMoves();
    auto const tabsOf = [&](uint64_t workspace) {
        auto const* const found = findWorkspace(current, workspace);
        return found != nullptr ? std::span<DirectoryTab const> { found->tabs }
                                : std::span<DirectoryTab const> {};
    };
    switch (drag->payload)
    {
        case DropPayload::Workspace: {
            auto const tabs = tabsOf(drag->workspace);
            if (tabs.size() != 1)
                return Dragged {
                    .dragged = { .subject = DragSubject::Workspace, .tab = {}, .share = {}, .host = host },
                    .node = TabRef {},
                    .workspace = drag->workspace
                };
            // A workspace of one tab joins a tab as that tab does.
            auto const only = TabRef { .workspace = drag->workspace, .tab = tabs.front().id };
            return Dragged { .dragged = { .subject = DragSubject::OneTabWorkspace,
                                          .tab = only,
                                          .share = WorkspaceShare::Whole,
                                          .host = host },
                             .node = only,
                             .workspace = drag->workspace };
        }
        case DropPayload::Tab:
        case DropPayload::Pane: {
            if (drag->sessions.empty())
                return std::nullopt;
            auto const pane = PaneKey { drag->sessions.front() };
            auto const held = tabHoldingPane(current, pane);
            if (!held)
                return std::nullopt;
            auto const tab = TabRef { .workspace = held->workspace->id, .tab = held->tab->id };
            auto const share =
                held->workspace->tabs.size() == 1 ? WorkspaceShare::Whole : WorkspaceShare::Part;
            // A pane that is its tab's only one is the tab, as the tab strip takes it.
            if (drag->payload == DropPayload::Tab || held->tab->panes.size() == 1)
                return Dragged {
                    .dragged = { .subject = DragSubject::Tab, .tab = tab, .share = share, .host = host },
                    .node = tab,
                    .workspace = 0
                };
            return Dragged { .dragged = { .subject = DragSubject::Pane,
                                          .tab = tab,
                                          .share = WorkspaceShare::Part,
                                          .host = host },
                             .node = pane,
                             .workspace = 0 };
        }
        case DropPayload::None:
        case DropPayload::Files:
        case DropPayload::Text: break;
    }
    return std::nullopt;
}

void SidebarModel::apply(Dragged const& dragged, SidebarDrop const& drop)
{
    std::visit(
        core::Overloaded {
            [&](ReorderWorkspace const& reorder) { _host.moveWorkspace(dragged.workspace, reorder.to); },
            [](Refuse const&) {},
            // Every other drop moves a node: into a workspace, into a tab, or into one of its own.
            [&](auto const& destination) { _host.moveNode(dragged.node, NodeDestination { destination }); },
        },
        drop);
}

void SidebarModel::drop(int row, double y, QString const& payload)
{
    if (auto const dragged = draggedOf(payload))
        apply(*dragged, resolveSidebarDrop(_rows, row, y, dragged->dragged));
}

int SidebarModel::dropIndicator(int row, double y, QString const& payload) const
{
    auto const dragged = draggedOf(payload);
    return std::to_underlying(dragged ? sidebarDropIndicator(_rows, row, y, dragged->dragged)
                                      : DropIndicator::Refused);
}

bool SidebarModel::takesNewWorkspaceDrop(QString const& payload) const
{
    auto const dragged = draggedOf(payload);
    return dragged && std::holds_alternative<IntoNewWorkspace>(resolveNewWorkspaceDrop(dragged->dragged));
}

void SidebarModel::dropOnNewWorkspace(QString const& payload)
{
    if (auto const dragged = draggedOf(payload))
        apply(*dragged, resolveNewWorkspaceDrop(dragged->dragged));
}

} // namespace contour::window
