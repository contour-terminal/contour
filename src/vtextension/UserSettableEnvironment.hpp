// SPDX-License-Identifier: Apache-2.0
//
// The variables a user may set in an extension's configuration (`daemon.extensions.<name>.env_sets`): the
// manifest declares which names a set may hold and the shape each value must have (`env-set-var`), and the
// host keeps a list of names no manifest may declare, which it checks before the manifest is granted.
#pragma once

#include <vtpty/PathStyle.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <vtextension/ChildEnvironment.hpp>
#include <vtextension/Manifest.hpp>
#include <vtextension/UserValueShape.hpp>

namespace vtextension
{

/// One reason a user's set may never supply a variable, and the names it covers, whatever a manifest
/// declares.
struct ForbiddenSetRow
{
    std::string_view why; ///< What the variables steer, as the contract's list says it.
    NameMatch match;      ///< Whether a name must equal one of @c names or only begin with it.
    std::span<std::string_view const>
        names; ///< The names, or the prefixes of the families, compared ignoring ASCII case.
};

// What steers which program runs, what it loads first, what a shell runs, where a program reads its
// configuration -- which could name a program -- or which certificates it trusts: a manifest naming one in an
// `env-set-var` line is refused when it is read. Whole families are refused by prefix, as an interpreter or a
// tool keeps adding to its own (PYTHON*, NODE_*, CARGO_*, XDG_*); the Go toolchain's are named one by one, as
// a bare GO prefix would refuse GOOGLE_* and the like; a declared variable is to be one specific
// to the extension's purpose. OpenSSL's and the .NET profiler's load a library into the process (OPENSSL_CONF
// names engines and providers, COR_PROFILER_PATH a DLL); a toolchain's home or channel picks the compiler a
// build runs (JAVA_HOME, RUSTUP_TOOLCHAIN) and its package manager's options where it installs from (PIP_*,
// UV_*, GEM_*). There is deliberately no suffix rule (*_HOME, *_CONFIG*, *_PATH): the extensions' own
// purpose-specific variables are spelled that way (CLAUDE_CONFIG_DIR, COPILOT_HOME). The exact names come
// first, then the families; the contract's list (src/vtextension/contract/README.md) is generated from this
// table, a line per row.

inline constexpr auto RunsProgramNames = std::to_array<std::string_view>({ "PATH",
                                                                           "PATHEXT",
                                                                           "COMSPEC",
                                                                           "SHELL",
                                                                           "EDITOR",
                                                                           "VISUAL",
                                                                           "PAGER",
                                                                           "MANPAGER",
                                                                           "BROWSER",
                                                                           "SUDO_ASKPASS" });
inline constexpr auto LoadedFirstNames = std::to_array<std::string_view>({ "CLASSPATH",
                                                                           "JAVA_TOOL_OPTIONS",
                                                                           "_JAVA_OPTIONS",
                                                                           "JDK_JAVA_OPTIONS",
                                                                           "RUSTFLAGS",
                                                                           "GCONV_PATH",
                                                                           "LESSOPEN",
                                                                           "LESSCLOSE",
                                                                           "PSModulePath",
                                                                           "COR_ENABLE_PROFILING",
                                                                           "CORECLR_ENABLE_PROFILING" });
inline constexpr auto GoToolchainNames = std::to_array<std::string_view>(
    { "GOFLAGS",     "GOPROXY",      "GONOPROXY", "GOPRIVATE", "GONOSUMDB",  "GONOSUMCHECK",
      "GOINSECURE",  "GOSUMDB",      "GOPATH",    "GOROOT",    "GOBIN",      "GOENV",
      "GOTOOLCHAIN", "GOEXPERIMENT", "GODEBUG",   "GOCACHE",   "GOMODCACHE", "GOWORK",
      "GOTOOLDIR",   "GOOS",         "GOARCH",    "GOAMD64",   "GOARM",      "GOARM64",
      "GOWASM",      "GO111MODULE",  "GOVCS",     "GOAUTH",    "GCCGO",      "GOGCCFLAGS" });
inline constexpr auto ShellStartNames = std::to_array<std::string_view>({ "ENV",
                                                                          "SHELLOPTS",
                                                                          "BASHOPTS",
                                                                          "PS0",
                                                                          "PS1",
                                                                          "PS2",
                                                                          "PS4",
                                                                          "PROMPT_COMMAND",
                                                                          "IFS",
                                                                          "ZDOTDIR",
                                                                          "CDPATH" });
inline constexpr auto ConfigurationNames = std::to_array<std::string_view>({ "HOME",
                                                                             "USERPROFILE",
                                                                             "CURL_HOME",
                                                                             "WGETRC",
                                                                             "KUBECONFIG",
                                                                             "AWS_CONFIG_FILE",
                                                                             "AWS_SHARED_CREDENTIALS_FILE",
                                                                             "GNUPGHOME",
                                                                             "GEMRC" });
inline constexpr auto ToolchainNames = std::to_array<std::string_view>({ "JAVA_HOME" });
inline constexpr auto CertificateNames = std::to_array<std::string_view>(
    { "SSL_CERT_FILE", "SSL_CERT_DIR", "SSLKEYLOGFILE", "CURL_CA_BUNDLE", "REQUESTS_CA_BUNDLE" });
inline constexpr auto IdentityNames = std::to_array<std::string_view>({ "USER", "LOGNAME" });
inline constexpr auto LoadedFirstFamilies = std::to_array<std::string_view>({ "LD_",
                                                                              "DYLD_",
                                                                              "PYTHON",
                                                                              "PERL",
                                                                              "RUBY",
                                                                              "NODE_",
                                                                              "LUA_",
                                                                              "RUSTC_",
                                                                              "CARGO_",
                                                                              "NPM_CONFIG_",
                                                                              "DOTNET_",
                                                                              "OPENSSL_",
                                                                              "COR_PROFILER",
                                                                              "CORECLR_PROFILER" });
inline constexpr auto ToolchainFamilies =
    std::to_array<std::string_view>({ "RUSTUP_", "GRADLE_", "GEM_", "PIP_", "UV_" });
inline constexpr auto GoToolchainFamilies = std::to_array<std::string_view>({ "CGO_" });
inline constexpr auto ShellStartFamilies = std::to_array<std::string_view>({ "BASH_" });
inline constexpr auto ConfigurationFamilies = std::to_array<std::string_view>({ "XDG_" });
inline constexpr auto CertificateFamilies = std::to_array<std::string_view>({ "SSL_" });
inline constexpr auto GitFamilies = std::to_array<std::string_view>({ "GIT_", "GH_", "GLAB_", "GITLAB_" });
inline constexpr auto IdentityFamilies = std::to_array<std::string_view>({ "SSH_" });
inline constexpr auto ContourFamilies = std::to_array<std::string_view>({ "CONTOUR_" });

/// The names and families a user's set may never supply.
inline constexpr auto ForbiddenSetRows = std::array {
    ForbiddenSetRow {
        .why = "which program a name runs", .match = NameMatch::Exact, .names = RunsProgramNames },
    ForbiddenSetRow {
        .why = "what a program loads first", .match = NameMatch::Exact, .names = LoadedFirstNames },
    ForbiddenSetRow { .why = "how the Go toolchain builds and fetches",
                      .match = NameMatch::Exact,
                      .names = GoToolchainNames },
    ForbiddenSetRow {
        .why = "what a shell runs as it starts", .match = NameMatch::Exact, .names = ShellStartNames },
    ForbiddenSetRow { .why = "where a program reads its configuration",
                      .match = NameMatch::Exact,
                      .names = ConfigurationNames },
    ForbiddenSetRow { .why = "which certificates a connection trusts",
                      .match = NameMatch::Exact,
                      .names = CertificateNames },
    ForbiddenSetRow { .why = "the user's identity", .match = NameMatch::Exact, .names = IdentityNames },
    ForbiddenSetRow { .why = "which toolchain a build runs and where it installs",
                      .match = NameMatch::Exact,
                      .names = ToolchainNames },
    ForbiddenSetRow {
        .why = "what a program loads first", .match = NameMatch::Prefix, .names = LoadedFirstFamilies },
    ForbiddenSetRow { .why = "how the Go toolchain builds and fetches",
                      .match = NameMatch::Prefix,
                      .names = GoToolchainFamilies },
    ForbiddenSetRow {
        .why = "what a shell runs as it starts", .match = NameMatch::Prefix, .names = ShellStartFamilies },
    ForbiddenSetRow { .why = "where a program reads its configuration",
                      .match = NameMatch::Prefix,
                      .names = ConfigurationFamilies },
    ForbiddenSetRow { .why = "which certificates a connection trusts",
                      .match = NameMatch::Prefix,
                      .names = CertificateFamilies },
    ForbiddenSetRow { .why = "which toolchain a build runs and where it installs",
                      .match = NameMatch::Prefix,
                      .names = ToolchainFamilies },
    ForbiddenSetRow { .why = "git's, gh's and glab's own", .match = NameMatch::Prefix, .names = GitFamilies },
    ForbiddenSetRow {
        .why = "the user's identity and its agent", .match = NameMatch::Prefix, .names = IdentityFamilies },
    ForbiddenSetRow { .why = "Contour's own", .match = NameMatch::Prefix, .names = ContourFamilies },
};

/// Tells whether a manifest may not declare @p name for a user's set (`env-set-var`): a name of a
/// ForbiddenSetRows row, or one beginning with the prefix of such a row, or a row of InheritanceRules
/// (whatever the row keeps or withholds: a command's inheritance is the host's to decide), or of
/// SettableVariables (a manifest's own literal environment, which a set must not shadow), its name or prefix
/// compared ignoring ASCII case, as Windows compares names.
/// @param name A variable's name.
/// @return Whether it is one the host keeps for itself.
[[nodiscard]] bool isForbiddenSetVariable(std::string_view name) noexcept;

/// The longest URL or host list a user may set, in bytes.
inline constexpr std::size_t MaxUserValueBytes = 2048;

/// Why a user-set value is refused.
enum class UserValueFault : uint8_t
{
    NotSettable,     ///< The extension's manifest declares no `env-set-var` of that name.
    NotAbsolutePath, ///< An AbsolutePath value is not an absolute path, or starts with `~` without a home.
    NotAllowedUrl,   ///< A LocalOrSecureUrl value is neither https://, nor http:// to a loopback host.
    NotUrl,          ///< A ProxyUrl value is not an http, https, socks5 or socks5h URL without credentials.
    NotHostList,     ///< A HostList value is not a comma-separated list of host names.
};

/// The text of one UserValueFault.
struct UserValueFaultText
{
    UserValueFault fault;  ///< The fault the row describes.
    std::string_view text; ///< What the fault says, after the variable's name.
};

/// One row per UserValueFault, indexed by its value.
inline constexpr auto UserValueFaultTexts = std::array {
    UserValueFaultText { .fault = UserValueFault::NotSettable,
                         .text = "is not a variable the extension declares a set may hold" },
    UserValueFaultText { .fault = UserValueFault::NotAbsolutePath,
                         .text = "is not an absolute path, or one starting with ~" },
    UserValueFaultText { .fault = UserValueFault::NotAllowedUrl,
                         .text =
                             "is not an https:// URL, or an http:// one to localhost, 127.0.0.1 or [::1], "
                             "without credentials" },
    UserValueFaultText { .fault = UserValueFault::NotUrl,
                         .text = "is not an http, https or socks5 URL without credentials" },
    UserValueFaultText { .fault = UserValueFault::NotHostList,
                         .text = "is not a comma-separated list of host names, domains or addresses" },
};

static_assert(UserValueFaultTexts.size() == std::to_underlying(UserValueFault::NotHostList) + 1U,
              "UserValueFaultTexts needs one row per UserValueFault");
static_assert(std::ranges::all_of(std::views::iota(std::size_t { 0 }, UserValueFaultTexts.size()),
                                  [](std::size_t index) {
                                      return std::to_underlying(UserValueFaultTexts[index].fault) == index;
                                  }),
              "UserValueFaultTexts is indexed by the fault's value: the rows are in enumerator order");

/// A named set of variables from the user's configuration (`daemon.extensions.<name>.env_sets.<set>`).
struct EnvironmentSet
{
    std::string name;                        ///< The set's name: an ArgumentKind::Name.
    std::vector<EnvironmentEntry> variables; ///< In the configuration's order.

    bool operator==(EnvironmentSet const&) const = default; ///< Compares name and variables, in order.
};

/// A variable dropped from a set, and why.
struct EnvironmentSetProblem
{
    std::string set;      ///< The set the variable was in.
    std::string variable; ///< The variable's name.
    UserValueFault fault; ///< Why its value is refused.
};

/// The sets as the host applies them, and what was dropped.
struct CheckedEnvironmentSets
{
    std::vector<EnvironmentSet> sets;            ///< Every set, in order, with its normalised variables.
    std::vector<EnvironmentSetProblem> problems; ///< One per variable dropped.
    std::vector<std::string> refusedSets; ///< The sets dropped whole: each name is no ArgumentKind::Name.
};

/// Checks a user-set value against a shape and spells it the way the host applies it.
/// @param shape The shape the manifest declares for the variable.
/// @param value The value as configured.
/// @param home The user's home directory, for `~` in an AbsolutePath value.
/// @param style The path grammar an AbsolutePath value is spelled in.
/// @return The value as the host applies it; or why it is refused.
[[nodiscard]] std::expected<std::string, UserValueFault> normalisedUserValue(UserValueShape shape,
                                                                             std::string_view value,
                                                                             std::string_view home,
                                                                             vtpty::PathStyle style);

/// Tells whether a value is already in the form normalisedUserValue() returns for it.
/// @param shape The shape the manifest declares for the variable.
/// @param value The value to judge.
/// @param style The path grammar an AbsolutePath value is spelled in.
/// @return True when normalisedUserValue() accepts @p value unchanged.
[[nodiscard]] bool isNormalisedUserValue(UserValueShape shape,
                                         std::string_view value,
                                         vtpty::PathStyle style);

/// The text describing a fault, to follow the variable's name in a message.
/// @param fault The fault.
/// @return The fault's row of UserValueFaultTexts.
[[nodiscard]] std::string_view userValueFaultText(UserValueFault fault) noexcept;

/// Checks every variable of every set against what the manifest declares, keeping the sets and their order.
/// @param sets The sets as the configuration states them.
/// @param declared The manifest's `env-set-var` declarations: which names a set may hold, and their shapes.
/// @param home The user's home directory.
/// @param style The path grammar AbsolutePath values are spelled in.
/// @return The sets with each variable normalised, and the variables refused, one problem each: NotSettable
///         for a name @p declared does not hold. A set left empty is kept; a set whose name is no
///         ArgumentKind::Name is dropped whole and named in CheckedEnvironmentSets::refusedSets, so that the
///         grant digest's `set\t<name>\n` framing never rests on the configuration reader's check alone.
[[nodiscard]] CheckedEnvironmentSets checkEnvironmentSets(std::span<EnvironmentSet const> sets,
                                                          std::span<SetVariableDecl const> declared,
                                                          std::string_view home,
                                                          vtpty::PathStyle style);

} // namespace vtextension
