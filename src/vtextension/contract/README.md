# Contour's extension contract

What an extension and Contour's host must agree on, kept as files both sides test against. These files are
the host's interface: Contour owns them, and its own tests hold the host to them.

An extension that wants to stay compatible keeps a copy. [norca](https://github.com/contour-terminal/norca)
keeps one in its `contract/`, with a `SOURCE` file naming the Contour commit it was copied from; it tests
against that copy, and updating it is a deliberate copy of a newer commit, never an edit in place.

The other half of the contract, the `terminal-extensions:daemon` WIT world an extension is built against,
is Contour's public interface too and lives at `wit/daemon/` in Contour's tree.

Two kinds of file live here. The `manifest-v2/`, `host-limits/` and `windows-paths/` corpora are the extension
host's: `vtextension_test` holds the host to them. The `agent-*` directories are the `contour agent` verbs'
(`src/contour/cli/`), which an extension runs as declared commands: `contour_test` holds the verbs to them.
They are kept beside the host's so that an extension copies one directory.

## `agent-transcript/`

The output of `contour agent transcript --json`, which an extension reads to show a run's transcript:
its README describes format 1, and `format-1/*.json` are pages, each naming the session log it was printed
from. An extension's tests parse every page; Contour's test runs the verb on those logs and compares its
output with the pages byte for byte. A change of format is a `format-2/`, never an edit of format 1.

## `agent-stats/`

The report of `contour agent stats --json`, which an extension reads when it records what a run cost and did:
its README describes format 1, and `format-1/*.json` are reports, each naming the session log it was printed
from. An extension's tests parse every report; Contour's test runs the verb on those logs and compares its
output byte for byte.

## `agent-runs/`

A line of `agent-runs.jsonl`, the file of finished runs `contour agent record --format 1` appends to: its
README describes format 1, and `format-1/*.json` are records an extension builds. Contour's test records each
and compares the line appended with the file, compacted.

## `manifest-v2/`

A conformance corpus for version 2 of the extension manifest's line grammar.

- `valid/` holds manifests every conforming parser accepts: one file per line kind, and
  `daemon-probe.manifest`, the manifest of Contour's own test guest (`extensions/testing/daemon-probe`), which
  the guest embeds from this very file, so any change to a declared command, pane, argument or environment
  of the probe updates this file in the same commit.
- `valid/daemon-probe.consent.txt` is what Contour's consent dialog shows for that manifest: Contour's
  consent test renders the question from `daemon-probe.manifest` and compares it with this file, so a
  manifest change and its consent text change together, in one commit.
- `invalid/` holds manifests every conforming parser refuses, one fault per file, each named after it
  and explained by the comment on its first line.

The extension's test suite runs every file through its own line-grammar checker. Contour's host-side
manifest parser runs the same files, so the two sides cannot drift apart: a file that one accepts and
the other refuses fails one of the two suites.

The grammar in brief: a carriage return right before a line feed belongs to the line end, so a manifest
written with CRLF line ends reads as one written with LF (`valid/crlf.manifest`); `#` lines and lines of
nothing but blanks are skipped; any other line neither begins nor ends with a blank, which is refused
rather than trimmed (`invalid/indented-line.manifest`, `invalid/trailing-blank.manifest`); a carriage
return anywhere else, like any other control character, is refused (`invalid/stray-cr.manifest`);
`version` comes before every line but `name`; a line is `keyword words… = value` or `keyword words…`;
words are separated by single spaces (a tab is refused) and are never unquoted, so a quote in an argv is
refused rather than read as a word with a space; a brace appears only as a whole-word `{name}` naming a
declared `arg`; every `command` and `pane` is bound to a declared `@root`; an environment name is
`[A-Za-z_][A-Za-z0-9_]*`; a name is declared before it is used and never twice.

The version line is read first, its blanks collapsing as version 1 reads every line, since the version decides
which grammar applies; a version-2 manifest then wants it spelled `version = <digits>`, single spaces and
nothing else (`invalid/version-spacing.manifest`). An `arg` name is letters, digits, `_` and `-`, what a
`{name}` placeholder can spell (`invalid/arg-name-malformed.manifest`). A `serve` scheme is a URI scheme in
lower case: a letter, then letters, digits, `+`, `-` or `.` (`invalid/serve-scheme-upper-case.manifest`,
`invalid/serve-scheme-malformed.manifest`). A text that is not UTF-8 -- an overlong form, a surrogate, a
sequence cut short -- is refused before a line is read; Contour's own tests hold those, as a file of them would
fail the tree's charset check.

A manifest is at most 64 KiB (`MaxManifestBytes`): a longer one is refused before a line is read, as it
is read before the user is asked anything. No corpus file is that long; Contour's own tests generate one.

A `root` line may carry one word between its label and its `=`: `create`
(`root worktrees create = config:worktree_root`), which lets the host create the directory if it is
missing. Any other word is refused, and so is `create` on a pointer that walks a list (`*`): only a
single directory can be created. A pointer is slash-separated keys, none empty, and a `*` is a
whole key (`config:repos/*/path`), never part of one.

The `inbox` line kind is reserved: both sides refuse it (`invalid/inbox-reserved.manifest`) until a
version of the manifest supports it.

A `title = <text>` line (version 2) names the extension where Contour shows it: its served tab, its
palette rows and its frames; without one, the `name` stands in. A title is given once, holds at most 40
characters and nothing that would disguise it -- no control character, bidirectional override or isolate,
zero-width character or line separator (`invalid/title-too-long.manifest`,
`invalid/title-control-character.manifest`, `invalid/title-bidi-override.manifest`,
`invalid/title-repeated.manifest`). An `action` line's title follows the same rules
(`invalid/action-title-too-long.manifest`).

A `pane-env-set <pane> {<arg>} = <VAR> <VAR> …` or `command-env-set <command> {<arg>} = <VAR> …` line
(version 2) lets a declared pane or command take variables from one of the user's own variable sets:
the call's `<arg>` names the set, and only the listed variables are taken from it. The argument must be a
declared `arg <arg> = name` (`invalid/env-set-argument-not-name.manifest`,
`invalid/env-set-undeclared-argument.manifest`), written as a whole-word `{<arg>}`
(`invalid/env-set-without-placeholder.manifest`); the pane or command must be declared earlier
(`invalid/env-set-undeclared-target.manifest`) and bound once (`invalid/env-set-repeated.manifest`); and
every variable, listed once, must be declared by an earlier `env-set-var` line
(`invalid/env-set-undeclared-variable.manifest`).

An `env-set-var <NAME> = <shape>` line (version 2) declares a variable a user's set may supply, and the shape
its value must have: `path` (an absolute path, or one starting with `~`), `secure-url` (an `https://` URL, or
an `http://` one to the loopback host), `proxy-url` (an `http`, `https`, `socks5` or `socks5h` URL) or
`host-list` (a comma-separated list of host names, domains or addresses), each without credentials
(`valid/env-set-var.manifest`, `invalid/env-set-var-unknown-shape.manifest`). A name is declared once, compared
ignoring ASCII case as Windows compares names (`invalid/env-set-var-repeated.manifest`,
`invalid/env-set-var-repeated-other-case.manifest`), is an environment name
(`invalid/env-set-var-malformed-name.manifest`), and is none the host keeps for itself, compared ignoring
ASCII case, a name ending in `*` below covering every name it begins (`invalid/env-set-forbidden-variable.manifest`,
`invalid/env-set-var-loader.manifest`, `invalid/env-set-var-inheritance-rule.manifest`,
`invalid/env-set-var-manifest-settable.manifest`):

<!-- forbidden-set-variables: generated, do not edit -->
- which program a name runs: `PATH`, `PATHEXT`, `COMSPEC`, `SHELL`, `EDITOR`, `VISUAL`, `PAGER`, `MANPAGER`, `BROWSER`, `SUDO_ASKPASS`
- what a program loads first: `CLASSPATH`, `JAVA_TOOL_OPTIONS`, `_JAVA_OPTIONS`, `JDK_JAVA_OPTIONS`, `RUSTFLAGS`, `GCONV_PATH`, `LESSOPEN`, `LESSCLOSE`, `PSModulePath`, `COR_ENABLE_PROFILING`, `CORECLR_ENABLE_PROFILING`
- how the Go toolchain builds and fetches: `GOFLAGS`, `GOPROXY`, `GONOPROXY`, `GOPRIVATE`, `GONOSUMDB`, `GONOSUMCHECK`, `GOINSECURE`, `GOSUMDB`, `GOPATH`, `GOROOT`, `GOBIN`, `GOENV`, `GOTOOLCHAIN`, `GOEXPERIMENT`, `GODEBUG`, `GOCACHE`, `GOMODCACHE`, `GOWORK`, `GOTOOLDIR`, `GOOS`, `GOARCH`, `GOAMD64`, `GOARM`, `GOARM64`, `GOWASM`, `GO111MODULE`, `GOVCS`, `GOAUTH`, `GCCGO`, `GOGCCFLAGS`
- what a shell runs as it starts: `ENV`, `SHELLOPTS`, `BASHOPTS`, `PS0`, `PS1`, `PS2`, `PS4`, `PROMPT_COMMAND`, `IFS`, `ZDOTDIR`, `CDPATH`
- where a program reads its configuration: `HOME`, `USERPROFILE`, `CURL_HOME`, `WGETRC`, `KUBECONFIG`, `AWS_CONFIG_FILE`, `AWS_SHARED_CREDENTIALS_FILE`, `GNUPGHOME`, `GEMRC`
- which certificates a connection trusts: `SSL_CERT_FILE`, `SSL_CERT_DIR`, `SSLKEYLOGFILE`, `CURL_CA_BUNDLE`, `REQUESTS_CA_BUNDLE`
- the user's identity: `USER`, `LOGNAME`
- which toolchain a build runs and where it installs: `JAVA_HOME`
- what a program loads first: `LD_*`, `DYLD_*`, `PYTHON*`, `PERL*`, `RUBY*`, `NODE_*`, `LUA_*`, `RUSTC_*`, `CARGO_*`, `NPM_CONFIG_*`, `DOTNET_*`, `OPENSSL_*`, `COR_PROFILER*`, `CORECLR_PROFILER*`
- how the Go toolchain builds and fetches: `CGO_*`
- what a shell runs as it starts: `BASH_*`
- where a program reads its configuration: `XDG_*`
- which certificates a connection trusts: `SSL_*`
- which toolchain a build runs and where it installs: `RUSTUP_*`, `GRADLE_*`, `GEM_*`, `PIP_*`, `UV_*`
- git's, gh's and glab's own: `GIT_*`, `GH_*`, `GLAB_*`, `GITLAB_*`
- the user's identity and its agent: `SSH_*`
- Contour's own: `CONTOUR_*`
- what a command's inheritance rules decide (`InheritanceRules`): `CONTOUR_*`, `GIT_*`, `GIT_SSH_COMMAND`, `GIT_SSH`, `GIT_ASKPASS`, `GH_REPO`, `GH_HOST`, `GH_ENTERPRISE_TOKEN`, `GITLAB_HOST`, `GL_HOST`, `GITLAB_URI`, `GITLAB_API_HOST`, `GITLAB_SSH_HOST`, `GITLAB_REPO`, `GITLAB_GROUP`, `GITLAB_HEAD_REPO`, `GLAB_REMOTE_ALIAS`, `REMOTE_ALIAS`, `REMOTE_NICKNAME`
- what a manifest sets itself (`SettableVariables`): `GIT_TERMINAL_PROMPT`, `GIT_ALLOW_PROTOCOL`, `GIT_CONFIG_COUNT`, `GIT_CONFIG_KEY_*`, `GIT_CONFIG_VALUE_*`, `GIT_ATTR_SOURCE`, `GIT_OPTIONAL_LOCKS`, `LC_ALL`
<!-- /forbidden-set-variables -->

The list is the host's `ForbiddenSetRows` table, `InheritanceRules` and
`SettableVariables`; Contour's
test generates it from them and compares it with the lines between the markers.

A `command-drop-lines <command> = <prefix>` line (version 2) has the host drop each line of a declared
command's standard output that begins with `<prefix>` -- the whole value, single spaces included -- as it
reads it, before the cap on what it keeps of a stream applies. The command must be declared earlier
(`invalid/drop-lines-undeclared-command.manifest`); a prefix is not empty (`invalid/drop-lines-empty.manifest`),
holds at most 64 bytes (`invalid/drop-lines-too-long.manifest`) and is given once per command
(`invalid/drop-lines-repeated.manifest`), and a command has at most 16 (`invalid/drop-lines-too-many.manifest`,
`valid/command-drop-lines-limits.manifest`).

## `host-limits/`

What the host keeps of a declared command's output, which the extension's tests simulate:
`stream-cap.txt` is the bytes kept of one stream, in decimal. Contour's test compares it with the host's
default; the extension's tests read it instead of spelling the number themselves.

## `windows-paths/`

The Windows grammar of what a guest hands the host as a path, which the host checks and the extension checks
before it calls: `names.txt` is one path component (`vtpty::isPlainWindowsName`), `paths.txt` a normalised
absolute path (`isNormalisedAbsolutePath(…, PathStyle::Windows)`). Each row is a value, a TAB, and `accept` or
`refuse`; both sides' tests read every row.
