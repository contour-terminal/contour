// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <contour/config/Config.hpp>
#include <contour/session/PastePolicy.hpp>
#include <contour/session/PastePreview.hpp>
#include <contour/session/Permission.hpp>
#include <contour/session/SwitchPermission.hpp>

#include <vtbackend/core/Primitives.hpp>

#include <QtCore/QVariant>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <vtcontrol/Catalog.hpp>

namespace contour::session
{

/// One line of what a permission prompt says beneath its title.
struct PromptLine
{
    std::string text {}; ///< Plain text, already made safe to show.
    PromptLineWeight weight = PromptLineWeight::Regular;
    PromptLineStyle style = PromptLineStyle::Prose;

    bool operator==(PromptLine const&) const = default;
};

/// Everything a permission dialog shows, as data: its title names the action, its lines give the detail.
struct PermissionPrompt
{
    std::string title {};                                          ///< The question, naming the action.
    std::vector<PromptLine> lines {};                              ///< The detail beneath it.
    std::string denyText {};                                       ///< The Deny button's label.
    std::string allowText {};                                      ///< The Allow button's label.
    std::string rememberText {};                                   ///< The checkbox's label.
    PermissionMemory rememberScope = PermissionMemory::Session;    ///< How long a ticked box remembers.
    PermissionMemory initialMemory = PermissionMemory::Once;       ///< Whether the box starts ticked.
    PermissionDecision defaultDecision = PermissionDecision::Deny; ///< The button Return takes.
    AllowOnce allowOnce = AllowOnce::Offered;                      ///< Whether Allow needs the box ticked.

    bool operator==(PermissionPrompt const&) const = default;
};

/// Where a guarded role's "don't ask again" is kept.
enum class RememberedIn : uint8_t
{
    Session = 0, ///< The session's own memory (TerminalSession::rememberedDecision()).
    /// The session's own as well, but one answer for each PasteConcern: a large text approved for good says
    /// nothing about one that runs lines.
    SessionPerConcern,
    /// Whoever asked, who is handed the answer's memory with it: the answer must outlive the session, as a
    /// switch tears the session down.
    Asker,
    /// Nowhere: asked every time, and the prompt offers no such answer.
    Nowhere,
};

/// What each guarded role's prompt offers, and which setting of the configuration answers it.
struct GuardedRoleRow
{
    GuardedRole role;
    /// The profile's setting for the role; nullptr for a role the configuration has no setting for.
    config::Permission config::PermissionsConfig::* setting;
    std::string_view denyText;
    std::string_view allowText;
    /// The button Return takes: Deny for what a program asks and for a rerun, whose command line any
    /// program can forge; Allow for a paste, which the user just asked for.
    PermissionDecision defaultDecision;
    RememberedIn remembered; ///< Where a "don't ask again" is kept.
};

/// One row per guarded role, in enumerator order.
inline constexpr auto GuardedRoleRows = std::array {
    GuardedRoleRow { .role = GuardedRole::ChangeFont,
                     .setting = &config::PermissionsConfig::changeFont,
                     .denyText = "Deny",
                     .allowText = "Change Font",
                     .defaultDecision = PermissionDecision::Deny,
                     .remembered = RememberedIn::Session },
    GuardedRoleRow { .role = GuardedRole::CaptureBuffer,
                     .setting = &config::PermissionsConfig::captureBuffer,
                     .denyText = "Deny",
                     .allowText = "Allow",
                     .defaultDecision = PermissionDecision::Deny,
                     .remembered = RememberedIn::Session },
    GuardedRoleRow { .role = GuardedRole::ShowHostWritableStatusLine,
                     .setting = &config::PermissionsConfig::displayHostWritableStatusLine,
                     .denyText = "Deny",
                     .allowText = "Show",
                     .defaultDecision = PermissionDecision::Deny,
                     .remembered = RememberedIn::Session },
    // Gated on the paste itself (PastePolicy.hpp), not on the permissions of the configuration.
    GuardedRoleRow { .role = GuardedRole::BigPaste,
                     .setting = nullptr,
                     .denyText = "Cancel",
                     .allowText = "Paste",
                     .defaultDecision = PermissionDecision::Allow,
                     .remembered = RememberedIn::SessionPerConcern },
    // Asked every time unless the user said otherwise for the session: the line is the shell's report,
    // which any program writing to the terminal can forge, so it runs only once it has been read.
    GuardedRoleRow { .role = GuardedRole::RerunCommand,
                     .setting = nullptr,
                     .denyText = "Cancel",
                     .allowText = "Run",
                     .defaultDecision = PermissionDecision::Deny,
                     .remembered = RememberedIn::Session },
    // Asked of a program's control call: Deny by default. Remembered per pair of daemons for the process
    // (the asker's SwitchGrants), never for an ad-hoc host, and configured nowhere.
    GuardedRoleRow { .role = GuardedRole::SwitchWindow,
                     .setting = nullptr,
                     .denyText = "Deny",
                     .allowText = "Switch",
                     .defaultDecision = PermissionDecision::Deny,
                     .remembered = RememberedIn::Asker },
    // Asked every time: any program's output can link to any program, under a text of its choosing.
    GuardedRoleRow { .role = GuardedRole::RunLinkedProgram,
                     .setting = nullptr,
                     .denyText = "Cancel",
                     .allowText = "Run",
                     .defaultDecision = PermissionDecision::Deny,
                     .remembered = RememberedIn::Nowhere },
};

static_assert(
    [] {
        for (auto const index: std::views::iota(std::size_t { 0 }, GuardedRoleRows.size()))
            if (std::to_underlying(GuardedRoleRows[index].role) != index)
                return false;
        return true;
    }(),
    "GuardedRoleRows must list every guarded role in enumerator order");
static_assert(GuardedRoleRows.size() == std::to_underlying(GuardedRole::RunLinkedProgram) + 1U,
              "GuardedRoleRows must have a row for every guarded role");

/// The row of @p role.
[[nodiscard]] constexpr GuardedRoleRow const& guardedRoleRow(GuardedRole role) noexcept
{
    return GuardedRoleRows[std::to_underlying(role)];
}

/// The permission @p permissions configure for @p role.
/// @param permissions The profile's permission settings.
/// @param role The guarded role.
/// @return Its setting; Ask for a role the configuration has no setting for.
[[nodiscard]] config::Permission configuredPermission(config::PermissionsConfig const& permissions,
                                                      GuardedRole role) noexcept;

/// The checkbox a guarded role's prompt offers.
inline constexpr std::string_view SessionRememberText = "Don't ask again in this session";

/// The prompt asking whether a program may change the font.
/// @param subject The session's title, as the program set it (made safe here).
/// @param font What the program asks for.
[[nodiscard]] PermissionPrompt fontChangePrompt(std::string_view subject, vtbackend::FontDef const& font);

/// The prompt asking whether a program may read the screen back.
/// @param subject The session's title, as the program set it (made safe here).
/// @param lines The most lines one of its captures asks for.
[[nodiscard]] PermissionPrompt bufferCapturePrompt(std::string_view subject, vtbackend::LineCount lines);

/// The prompt asking whether a program may show its own status line.
/// @param subject The session's title, as the program set it (made safe here).
[[nodiscard]] PermissionPrompt hostStatusLinePrompt(std::string_view subject);

/// The prompt asking whether a large paste goes ahead.
/// @param subject The session's title, as the program set it (made safe here).
/// @param bytes How large the paste is.
/// @param preview What it begins with.
[[nodiscard]] PermissionPrompt bigPastePrompt(std::string_view subject,
                                              std::size_t bytes,
                                              PastePreview const& preview);

/// The prompt asking about a paste for the reason it asks: bigPastePrompt()'s, or one that warns of what the
/// text would do. In those Return takes Cancel, as pressing it right after a paste is a habit.
/// @param concern Why it asks.
/// @param subject The session's title, as the program set it (made safe here).
/// @param bytes How large the paste is.
/// @param preview What it begins with.
[[nodiscard]] PermissionPrompt pastePrompt(PasteConcern concern,
                                           std::string_view subject,
                                           std::size_t bytes,
                                           PastePreview const& preview);

/// The prompt asking whether a command runs again.
/// @param displayedCommandLine The command line, already made safe to show.
[[nodiscard]] PermissionPrompt rerunPrompt(std::string_view displayedCommandLine);

/// The prompt asking whether the program a link names runs. It offers no box to remember the answer by: it
/// would let the next link run another program unasked.
/// @param path The program's path, as the link names it (made safe here).
[[nodiscard]] PermissionPrompt runLinkedProgramPrompt(std::string_view path);

/// How a daemon is named to the user, in a switch's prompt or in a notice about one: "the daemon “admin”",
/// "the host “home”". The name is program-supplied as often as not, so it is made safe and cut first.
/// @param kind How @p name is read.
/// @param name The label or host name.
/// @param unnamed What is said for a daemon with no name to show.
/// @return The phrase.
[[nodiscard]] std::string daemonPhrase(vthost::proto::SwitchDaemonKind kind,
                                       std::string_view name,
                                       std::string_view unnamed);

/// The prompt asking whether a program may switch this window to @p target. It names the target in full --
/// the daemon by kind and name, and the workspace -- and, for an ad-hoc host, that ssh runs with the user's
/// credentials. Its box remembers for the process, for switches from @p sourceDaemon to the target's daemon.
/// @param target Where to, as the program named it (made safe here).
/// @param sourceDaemon The daemon the window is on, as the user knows it; empty for one unnamed.
/// @param remembering Whether the box is offered: Withheld leaves its text empty, which hides it.
[[nodiscard]] PermissionPrompt switchWindowPrompt(SwitchTarget const& target,
                                                  std::string_view sourceDaemon,
                                                  SwitchRemembering remembering);

/// The checkbox an extension's consent prompt offers: an extension's grant can only be recorded.
inline constexpr std::string_view ExtensionRememberText = "Remember for this extension";

/// A line of an extension's consent prompt: Strong where what it allows can run commands.
/// @param text The line, guest text already neutralized.
/// @param weight Whether it can run commands.
[[nodiscard]] PromptLine consentLine(std::string text, vtcontrol::ConsentWeight weight);

/// The prompt asking whether an extension may run its commands and use what it declares: Deny · Allow, Deny
/// by default, the box "Remember for this extension" ticked from the start, and Allow only with it ticked --
/// an extension's answer lives only where its grants are recorded.
/// @param title Who asks, for what.
/// @param lines The detail (consentLine()).
[[nodiscard]] PermissionPrompt consentPrompt(std::string title, std::vector<PromptLine> lines);

/// What an answer to an extension's consent prompt does.
enum class ConsentVerdict : uint8_t
{
    Dismiss = 0, ///< Nothing is recorded; a new pane asks again.
    Deny,        ///< Refused, and recorded.
    Allow,       ///< Allowed, and recorded.
};

/// Why an answer cannot be an extension's consent.
enum class ConsentAnswerError : uint8_t
{
    AllowMustBeRemembered =
        0,           ///< Allow just this once: an extension's grant has nowhere to live but the record.
    ScopeNotOffered, ///< For the session: the consent prompt does not offer it.
};

/// The consent an answer gives: (Allow, Persistent) allows, (Deny, Persistent) denies, (Deny, Once)
/// dismisses.
/// @param decision The answer.
/// @param memory How long it stands.
/// @return The verdict, or why the pair is not one.
[[nodiscard]] std::expected<ConsentVerdict, ConsentAnswerError> consentVerdictFor(
    PermissionDecision decision, PermissionMemory memory) noexcept;

/// How long Allow is withheld after a question is re-presented -- asked again with more to it while shown --
/// so a click aimed at what was shown cannot land on Allow for what replaced it. Deny and Escape stay live;
/// a first presentation is not held.
inline constexpr auto RepresentedAllowHold = std::chrono::milliseconds { 500 };

/// The key TerminalSession::pendingPermission() sets, to true, while Allow is withheld
/// (RepresentedAllowHold).
inline constexpr auto AllowHeldKey = std::string_view { "allowHeld" };

/// @p line as QML reads it, every enum as its underlying int: what each entry of a prompt's `lines` is.
/// @param line One line of a prompt's detail.
/// @return `{text, weight, style}`.
[[nodiscard]] QVariantMap promptLineMap(PromptLine const& line);

/// @p prompt as QML reads it (TerminalSession::pendingPermission()): `id`, `title`, `lines`
/// (promptLineMap()), `denyText`, `allowText`, `rememberText`, `rememberScope`, `initialMemory`,
/// `defaultDecision` and `allowOnce`, every enum as its underlying int.
/// @param prompt The question.
/// @param questionId The id an answer to it names.
/// @return The map.
[[nodiscard]] QVariantMap permissionPromptMap(PermissionPrompt const& prompt, int questionId);

} // namespace contour::session
