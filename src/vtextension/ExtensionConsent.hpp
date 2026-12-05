// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include <vtcontrol/Catalog.hpp>
#include <vtextension/CommandPolicy.hpp>
#include <vtextension/DaemonWorld.hpp>
#include <vtextension/IHostServices.hpp>
#include <vtextension/Manifest.hpp>
#include <vtextension/UserSettableEnvironment.hpp>

namespace vtextension
{

/// Makes text safe to show the user where it must read as exactly what it is: a permission prompt, a log
/// line. Every character that renders as nothing, or as something else, or that reorders or breaks the text
/// around it -- controls, bidirectional embeddings, overrides and isolates, zero-width characters, the line
/// and paragraph separators U+2028/U+2029, tag characters -- is shown as its code point instead, `<U+202E>`;
/// a byte that is not UTF-8 as `<0xFF>`. Everything else is kept as it is.
/// @param text Text a guest chose.
/// @return What to show.
[[nodiscard]] std::string neutralizedForDisplay(std::string_view text);

/// What an extension logged, as one line of its host's log: its name, the level, and the message -- the
/// guest's own text, so neutralized: a log shown in a terminal must not carry the guest's escape sequences.
/// @param name What the configuration calls the extension.
/// @param level How loud the message is.
/// @param message What the extension logged.
/// @return The line.
[[nodiscard]] std::string extensionLogLine(std::string_view name, LogLevel level, std::string_view message);

/// One command of a manifest as the prompt shows it: its argv template, every element verbatim (and
/// neutralized), separated by spaces. An element that is empty or holds a space is shown in single quotes,
/// so that the elements can still be told apart.
/// @param command The declared command.
/// @return The command line.
[[nodiscard]] std::string displayedCommandLine(DeclaredCommand const& command);

/// An extension asking for permission to run the commands its manifest declares.
struct ExtensionConsentRequest
{
    std::string hostId; ///< Which installed extension asks: its config key and its module.
    Manifest manifest;  ///< What it declares, and the digest the answer is bound to.
};

/// One line of what a consent prompt says beneath its title.
struct ConsentLine
{
    std::string text {}; ///< Plain text, guest text neutralized.
    vtcontrol::ConsentWeight weight = vtcontrol::ConsentWeight::Observes; ///< Whether it can run commands.
};

/// What a consent prompt asks: a title naming who asks and for what, then its detail.
struct ConsentQuestion
{
    std::string title {};              ///< "“git-stats” wants to control Contour".
    std::vector<ConsentLine> lines {}; ///< The module, every command it may run, every permission it asks.
};

/// @param request A request.
/// @return What the prompt asking it says. The title is `“{name}” wants to control Contour` when the manifest
///         declares control permissions, else `“{name}” wants to run commands`. The lines are `Module:
///         {hostId}`, then (unless only control permissions are declared) "It may run only these, ..." and
///         one
///         `{name}: {command line}` per declared command, then one `May {phrase}.` per control permission
///         (vtcontrol's consentPhraseOf), a permission that can run commands as `May {phrase} (can run
///         commands).` with that weight. Every text the guest chose goes through neutralizedForDisplay().
[[nodiscard]] ConsentQuestion consentQuestion(ExtensionConsentRequest const& request);

/// A daemon-scoped extension asking to run in the background: for its manifest, the directories its roots
/// resolved to and the user's variable sets, the things its grant is bound to (grantDigestOf(), which the
/// asker computes from them: the question needs none of it).
struct DaemonConsentRequest
{
    std::string hostId;              ///< Which installed extension asks: its config key and its module.
    Manifest manifest;               ///< What it declares.
    std::vector<ResolvedRoot> roots; ///< Its roots, resolved from its configuration, in declaration order.
    /// The user's sets, checked: what the bound panes and commands may take.
    std::vector<EnvironmentSet> environmentSets = {};
};

/// @param request A daemon-scoped extension's request.
/// @return What the prompt asking it says. The title is `“{name}” wants to run in the background`. The lines,
///         in order: `Module: {hostId}`; `Shown as: {title}` when the manifest declares a title; one
///         `Directory ({label}): {path}` per resolved path, `Directory ({label}, created if missing): {path}`
///         for a root declared `create`; one `Placeholder {{name}}: {kind}` per `arg`, its kind spelled as
///         its line spells it (`number`, `path:<root>`, …); `It may run only these, which
///         can reach the network as you:`, then `Each of them with:` and one `  {NAME}={value}` per
///         `command-env` variable, then one `{command} ({short|long}, in {root}): {argv}` per command, each
///         followed by one `  {NAME}={value}` per variable of its own `command-env-for`; one `It may open
///         tabs running: {pane} (in {root}): {argv}` per pane, followed by its `pane-env` variables alike. A
///         command or pane bound to a user's set (`command-env-set`, `pane-env-set`) is followed, after its
///         own variables, by `  From the variable set the extension names: {NAME} ({shape}), {NAME}
///         ({shape})`, the binding's variables in order, each with the shape its `env-set-var` declares. When
///         the request carries sets, `Variable sets from your configuration:` follows the last pane, then per
///         set `  {set}:` and one `    {NAME}={value}` per variable, or `  {set}: (empty)` for a set holding
///         none; then the `pane-input` line, if declared; one `It may read files in: {root}` per readable
///         root; `It shows its own tab: {scheme}://` for a served scheme. Commands, panes, placeholders,
///         every environment line and every set line weigh CanRunCommands, every other line Observes: what is
///         granted is what is shown. Every text the guest or its configuration chose goes through
///         neutralizedForDisplay(), every argv through displayedCommandLine()'s quoting.
[[nodiscard]] ConsentQuestion daemonConsentQuestion(DaemonConsentRequest const& request);

/// What the user answered.
enum class ConsentAnswer : uint8_t
{
    Dismissed, ///< Closed the prompt: nothing is recorded, and the question is asked again in a new pane.
    Denied,    ///< Refused; remembered.
    Allowed,   ///< Approved; remembered.
};

/// Whether a prompt must be shown now.
enum class ConsentPrompt : uint8_t
{
    None, ///< Nothing to show, or the prompt already showing stays as it is.
    Due,  ///< current() changed: show it.
};

/// The permission questions one session has to ask, one at a time, in the order they came.
///
/// Each question is asked for the grant store its answer is recorded in: the application's, for an
/// extension the session runs itself, or a daemon's, for one a daemon-hosted session runs there. A question
/// already answered in its store, or already waiting, is not asked again, so two extensions of the same
/// installation or a repeated request show one prompt. GUI thread only.
class ExtensionConsentQueue
{
  public:
    /// Queues a question.
    /// @param request The question.
    /// @param answers Where its answer is recorded and looked up; it must outlive the queue.
    /// @return Due if it is the one to show now.
    [[nodiscard]] ConsentPrompt offer(ExtensionConsentRequest request, IGrantStore& answers);

    /// @return The question being shown; null if none is.
    [[nodiscard]] ExtensionConsentRequest const* current() const noexcept
    {
        return _waiting.empty() ? nullptr : &_waiting.front().request;
    }

    /// Records the answer to current(), and moves on to the next question. Does nothing without one.
    /// @param answer The answer.
    /// @return Due if another question is now to be shown.
    [[nodiscard]] ConsentPrompt answer(ConsentAnswer answer);

  private:
    /// Drops the front questions answered meanwhile (through another session's prompt).
    void dropAnswered();

    /// A question, and where its answer goes.
    struct Waiting
    {
        ExtensionConsentRequest request;
        IGrantStore* answers = nullptr;
    };

    std::deque<Waiting> _waiting;
};

} // namespace vtextension
