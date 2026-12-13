# Extensions

!!! note "Experimental"
    Extensions are new, and the interfaces they are written against, the
    `terminal-extensions:statusline@0.1.0` and `terminal-extensions:daemon@0.1.0` worlds, may still change
    before they are declared stable.

An extension is a small WebAssembly module Contour runs sandboxed. There are two kinds, told apart by the
`placement` line of the module's [manifest](#the-manifest):

- A **status-line extension** draws part of the indicator status line, or all of it. It runs once per pane,
  in the GUI or in the daemon that hosts the pane's session. Most of this page up to
  [Writing an extension](#writing-an-extension) is about them.
- A **daemon extension** (`placement daemon`) runs once in `contour daemon`, with no window attached, and
  works with the daemon's sessions, tabs and programs. It is [configured](#configuring-daemon-extensions)
  under `daemon.extensions`, [granted](#daemon-extensions-granting) by the user, and written against
  [its own world](#the-daemon-world).

A status-line extension draws part of the indicator status line, or all of it. It is told what happens in its pane (the working directory changed, a program set a user
variable, the pane gained the focus, ...), and it answers with the text, colours and, when it owns the
whole line, images to show.

Both kinds run sandboxed. A module sees no files, no network and no environment; it gets the time and
the pane's state from Contour, and it can run only the commands it declared up front, and only once you
said it may. Every call into an extension has a time limit, and its memory a cap. Each extension runs in
a process of its own, which the operating system's sandbox locks down too (see
[The extension host process](#the-extension-host-process)).

Extensions run on a small pool of worker threads shared by every pane -- as many as the machine has
cores, four at most -- and never on the threads that read the terminal's output, parse it or draw it.
Each extension is handed one of the workers, in turn. A slow, frozen or crashing extension therefore never
slows the terminal down: it keeps reading, parsing and drawing at full speed (see
[Performance](#performance)). It can delay the other extensions on its worker, though, by up to its time
limit per call, until it fails often enough to be disabled.

## Configuring extensions

Extensions are configured per profile. Each entry under `extensions:` is one extension; its key is the
name the status line refers to it by.

```yaml
profiles:
    main:
        extensions:
            clock: {}
            git:    { run_command: ask }
            plasma: { config: { text: "{mode}  {title}", speed: "2" } }
            mine:   { path: ~/wasm/mine.wasm, run_command: deny }
```

Key           | Meaning
--------------|----------------------------------------------------------------------------------------------
`path`        | The module to load; a leading `~` is the home directory, and a relative path is taken relative to the directory of the configuration file that declares it. Without a `path` the key selects the [bundled extension](#bundled-extensions) of that name.
`config`      | Text values the extension reads by key; what each extension understands is listed with it.
`run_command` | Whether the extension may run the commands its manifest declares: `allow`, `deny` or `ask`. Default: `ask`. See [Permissions](#permissions).

An extension shows up where the status line names it. There are two ways:

- **As a segment.** `{Extension:<name>}` in one of the indicator status line's templates is replaced by
  the extension's text, with its colours and attributes. Every other placeholder keeps working beside
  it. The long form takes the usual formatting styles: `{Extension:Name=git,Left= ,Right= }`.

  ```yaml
  profiles:
      main:
          status_line:
              indicator:
                  left: " {InputMode:Bold}{Extension:git}"
                  right: "{Extension:clock}"
  ```

- **Taking the line over.** `status_line.extension` names one extension that draws the whole indicator
  status line instead of its templates. Only an extension that takes the line over may draw images
  (Sixel or the kitty graphics protocol); as a segment an extension draws text only.

  ```yaml
  profiles:
      main:
          status_line:
              display: indicator
              extension: plasma
  ```

  A name that is not one of the profile's `extensions` is reported in the log, and the templates are
  used.

Every pane runs its own instance of each of its profile's extensions. Changing `extensions:` and
reloading the configuration (or switching the profile) restarts them; an unchanged set keeps running.

When an extension fails (it traps, exceeds its time limit or its memory, or writes too much output), it
is restarted after a short back-off. Three failures within a minute disable it, and its place shows
`⚠ <name> disabled: <reason>` instead. A module that cannot be found or loaded shows the same notice
right away.

## Bundled extensions

Contour ships these extensions. Name one under `extensions:` without a `path` to use it.

Name           | Shows                                                                                                             | Settings
---------------|-------------------------------------------------------------------------------------------------------------------|---------------------------------------------
`clock`        | The local time of day, `HH:MM`, daylight saving included. Wakes once a minute.                                    | none
`git`          | The branch of the git repository the pane's working directory is in, with `*` when the working tree has changes. Runs `git`, so it asks first. Refreshes when the directory or the foreground process changes (the latter on Linux and macOS) and when the pane gains the focus. | `refresh-ms`: also refresh this often while focused (default `0`, never)
`sysload`      | The system's load: the 1, 5 and 15 minute load averages from `uptime`, or the processor load on Windows. Runs a command, so it asks first. | `refresh-ms`: how often, while focused (default `5000`)
`agent-status` | A badge for the state a coding agent reports in a user variable (`working`, `waiting`, `done`), and the progress it reports (OSC 9;4). | `variable`: the user variable to follow (default `agent_status`)
`plasma`       | An animated plasma drawn with Sixel across the whole line, with text on top. Meant to take the line over; animates only while the pane is focused. | `text`: drawn on top, where `{mode}`, `{title}` and `{tabs}` are filled in; `speed`: how fast the colours cycle (default `1`)

A coding agent, or a hook it runs, sets the variable `agent-status` follows like this:

```sh
printf '\e]1337;SetUserVar=agent_status=%s\a' "$(printf working | base64)"
```

## Permissions

An extension can run a program only if its module declares the command in its
[manifest](#the-manifest), and only as declared: the program and its arguments are fixed, and the
extension fills in only the placeholders the declaration names. No shell is involved.

What `run_command` says decides the rest:

- `deny`: no command runs.
- `allow`: every declared command runs, without asking.
- `ask` (the default): the first time the extension tries to run a command, Contour asks you. The
  question names the extension, the module it was loaded from, and every command it declares, exactly
  as it would run.

  - **Allow** lets it run its declared commands from now on.
  - **Deny** refuses them from now on.
  - Closing the question answers nothing: the extension's commands keep failing, and you are asked
    again once the extension starts anew, in a new pane or after a configuration reload restarts it.

  The call that triggered the question fails at once; nothing waits for your answer. Once you allowed
  it, the extension's next attempt succeeds.

Your answer is remembered for that installation of the extension and for that exact manifest: an extension
configured under another name or loaded from another path, or one whose manifest changed in any way (an
update that adds a command, say), is asked about again. Answers are kept beside the configuration file:

- `extension-grants.txt` for the GUI;
- `extension-grants.daemon.txt` for `contour daemon`, named after the socket it serves, so that daemons
  sharing a configuration directory, and the GUI, keep their answers apart:
  - `extension-grants.daemon.<name>.txt` for a daemon of another name than the default one
    (every character of the name but letters, digits, `.`, `-` and `_` spelled `_`);
  - `extension-grants.daemon[.<name>].<hash>.txt` for a daemon given a `socket` path other than its
    name's own, where `<hash>` is eight hex digits computed from that path.

  A daemon's answers govern commands that run on the daemon's machine.

To take an answer back, delete its line from the file, or the whole file.

## In daemon sessions

A session hosted by [`contour daemon`](persistent-sessions.md) runs its extensions in the daemon,
where the session's terminal lives, and its clients show what they draw. The profile the daemon loads
decides which extensions run; a client's own profile only decides whether the status line is shown.
Mirrored panes run no extensions of their own. A question about an extension's commands is asked in
the attached client, and remembered in the daemon's grants file.

This works with some limits for now:

- **No font events.** The daemon draws in no font, so extensions in daemon sessions are not told the
  font's size or the cell size, and an image an extension draws is sized for a default cell.
- **A dismissed question waits for a reattach.** If you close the question instead of answering it,
  it is asked again only when a client attaches to the session again.
- **No tab events.** The daemon does not tell its extensions about the client's tabs.

## Configuring daemon extensions

A [daemon extension](#the-daemon-world) is declared under `daemon.extensions` in the configuration file,
keyed by the name it is known by (`contour extension list`, `{DaemonExtension:<name>}`, a key binding's
`extension:`). The daemon reads the map as it starts: a change takes effect at its next start.

```yaml
daemon:
    extensions:
        example:
            path: ~/wasm/example.wasm
            autostart: true
            programs: { example-tool: /usr/local/bin/example-tool }
            env_sets:
                work: { EXAMPLE_HOME: ~/.example-work }
            config: { worktree_root: ~/worktrees }
```

Key         | Meaning
------------|----------------------------------------------------------------------------------------------
`path`      | The module to load; a leading `~` is the home directory, and a relative path is taken relative to the directory of the configuration file that declares it. Without a `path` the key selects the [bundled extension](#bundled-extensions) of that name.
`autostart` | `true` starts it with the daemon; `false`, the default, starts it when something asks for it (its action, its tab, `contour extension grant`).
`programs`  | A map from a program name as the manifest's argv spells it (no `/`) to the absolute executable to run for it, rather than the one the daemon's `PATH` finds. `~` and variables are expanded. An entry whose name holds a path separator or whose executable is not absolute is skipped, with the reason in the log.
`env_sets`  | Named sets of variables (`[A-Za-z0-9][A-Za-z0-9._-]*`, at most 64 characters) the extension's commands and panes may take, one set per call. Each variable must be one the manifest declares with `env-set-var` and its value must have the shape declared there; see [Variables a user's set may hold](#the-manifest). A set or variable that is not well formed is skipped, with the reason in the log.
`config`    | The extension's own settings, a map of any depth, handed to it as JSON when it loads. What it understands is the extension's to document.

A malformed entry costs that entry, not the map, and a name declared twice keeps the first. The values of
`env_sets`, the `programs` and the resolved directories its `root` lines name are what the user
[grants](#daemon-extensions-granting): changing one asks again.

## Writing an extension

An extension is a WebAssembly core module built for `wasm32-wasip1` that implements the
`terminal-extensions:statusline` world. The world, at [`wit/statusline/`][wit], is the contract, and its
README spells out what the WIT text cannot: when the host calls what, what it guarantees, and how the
contract is carried in the binary. Any language with a `wit-bindgen` generator works; the bundled
extensions are written in Rust, and so is this walkthrough.

### The world in short

The host calls three functions of the module:

- `load(config)`: once, first, with the extension's `config:` values. It returns the event kinds the
  extension wants to hear about, any of `title`, `cwd`, `foreground-process`, `input-mode`, `tabs`,
  `user-var`, `progress`, `focus` and `font`. `foreground-process` is reported on Linux and macOS only;
  on Windows no such event arrives. It is always told when its own surface is resized, when a
  frame it asked for is due, and the terminal's replies to queries in its output.
- `update(event)`: once per event, in order. It answers `render` when what the extension shows has
  changed, `none` otherwise.
- `render(cols, rows)`: after `load`, and after an `update` that answered `render`. It returns the bytes
  that draw the status line on a terminal of that many cells: text, SGR colours and attributes, cursor
  movement and, when the extension takes the line over, images.

And the module may call four functions of the host:

- `state()`: the pane's current state (working directory, title, focus, user variables, the time and
  the time zone's offset, the font, ...);
- `request-frame(ms)`: asks for a `timer` event; this is how an extension animates, or wakes at the next
  minute. It never sleeps;
- `run-command(name, args)`: runs a command its manifest declares, if allowed;
- `log(level, message)`: writes to Contour's log.

### A Rust crate

```toml
# Cargo.toml
[package]
name = "hello"
version = "0.1.0"
edition = "2021"

[lib]
crate-type = ["cdylib"]

[dependencies]
wit-bindgen = { version = "0.63.0", default-features = false, features = ["macros", "realloc"] }

[profile.release]
opt-level = "s"
lto = true
panic = "abort"
```

```rust
// src/lib.rs
wit_bindgen::generate!({
    path: "wit/statusline", // a copy of Contour's wit/statusline directory
    world: "statusline",
});

struct Hello;

impl Guest for Hello {
    fn load(_config: Vec<(String, String)>) -> EventKinds {
        EventKinds::CWD
    }

    fn update(_event: Event) -> RenderRequest {
        RenderRequest::Render
    }

    fn render(_cols: u32, _rows: u32) -> Vec<u8> {
        let cwd = terminal_extensions::statusline::host::state().cwd;
        format!("\x1b[1m{cwd}\x1b[m").into_bytes()
    }
}

export!(Hello);
```

Build it with the `wasm32-wasip1` target, and point a profile at the module:

```sh
rustup target add wasm32-wasip1
cargo build --release --target wasm32-wasip1
# target/wasm32-wasip1/release/hello.wasm
```

```yaml
profiles:
    main:
        extensions:
            hello: { path: ~/src/hello/target/wasm32-wasip1/release/hello.wasm }
        status_line:
            indicator:
                right: "{Extension:hello}"
```

The module stays a plain core module: do not componentize it. The bundled extensions under
[`extensions/bundled/`][bundled] are complete examples; `clock` is the smallest.

An empty string or list the host hands the module (an argument, or a field of `state()`) is not
allocated: Contour does not call the module's `cabi_realloc` for zero bytes, where the Component Model's
reference algorithm would. Its address is its alignment -- aligned, never null, and never read or written,
the dangling pointer `wit-bindgen`'s own `cabi_realloc` answers for zero bytes -- and the module must not
free it. Bindings `wit-bindgen` generates already free nothing of length zero; only a hand-written
`cabi_realloc` or free path needs to take care.

Keep the limits in mind: each call (`load` included) has a deadline (50 ms for `update` and `render`),
the module's memory is capped at 32 MiB, one `render` may return at most 1 MiB, and renders are at
least 16 ms apart. Events are coalesced under load, so an extension sees the latest working directory
rather than every one in between.

### Building a C++ guest

A guest can be C++23 too, compiled to a `wasm32-wasip1` core module with [wasi-sdk] 34 or later, with
`-fno-exceptions -fno-rtti -fvisibility=hidden`, linked with
`-mexec-model=reactor -Wl,--gc-sections -Wl,--strip-debug -Wl,-z,stack-size=65536`. Contour builds no C++ guest
itself. A guest built this way must end up with this shape:

- **A reactor**, not a command: no `main`; `_initialize` runs the static constructors, and the host calls
  it under the load deadline. The module has no start section and does not export `__wasm_call_ctors`.
- **Exports** carry their WIT names, `[[clang::export_name("load")]]`, with `cabi_realloc` beside them.
- **Imports** come from the world's module and nothing else but WASI's allow-list, each declared with
  `__attribute__((import_module("terminal-extensions:daemon/host@0.1.0"), import_name("summary-set")))`.
- **The manifest** is exactly one custom section, written by module-level assembly; the `section` attribute
  produces nothing for a custom section, and `--strip-debug` (not `--strip-all`) keeps it:

  ```cpp
  asm(R"(.section ".custom_section.terminal-extension-manifest","",@
  .ascii "name = hello\nversion = 2\nplacement daemon\n"
  .text
  )");
  ```

### The manifest

A module that runs commands declares them in a custom section named `terminal-extension-manifest`,
which Contour reads before it runs any of the module's code:

```
name = git
version = 1
command status = git --no-optional-locks -C {cwd} status --porcelain=v2 --branch
```

`run-command("status", [("cwd", "/home/me/src")])` then runs exactly that argv, the whole value of
`cwd` as one argument. In Rust, the `manifest` crate under [`extensions/manifest`][manifest] emits the
section:

```rust
manifest::declare_manifest!(
    "name = git\nversion = 1\ncommand status = git --no-optional-locks -C {cwd} status --porcelain=v2 --branch\n"
);
```

A module without a manifest loads and runs; every command it tries fails. The manifest's full grammar,
and the rules for the values filled into a command, are in the [world's README][wit].

#### Version 2

`version = 2` is the manifest of an extension that runs in the daemon. Every line is judged under the
manifest's version: a version-1 manifest that uses one of the lines below is refused. In version 2,
`version` comes before every line but `name`, and a name is declared before any line uses it: a root
before the commands, panes, `read` and `path:` arguments bound to it, an `arg` before its placeholder, a
command or pane before its environment; every name is declared once per kind. A line is read as written:
a carriage return right before the line feed belongs to the line end, a line of nothing but blanks is
skipped, and any other line that begins or ends with a blank is refused rather than trimmed. Words are
separated by single spaces (a tab is refused) and are never unquoted, so a quote in a command line is refused
rather than read as part of a word with a space; a brace appears only as a whole-word `{name}` naming a
declared `arg`, and a command's program is never a placeholder. An environment name is
`[A-Za-z_][A-Za-z0-9_]*`.

An extension sets only the environment Contour lists (`SettableEnvironment.hpp`), each variable to a value of
its listed shape; a manifest that sets anything else is refused when it is read. A variable reaches a program
the user granted, and one that makes it run something else -- `LD_PRELOAD`, `PATH`, `NODE_OPTIONS`, a git
configuration that names a program -- would grant everything. The list:

| Variable | Value |
| --- | --- |
| `GIT_TERMINAL_PROMPT`, `GIT_OPTIONAL_LOCKS` | `0` |
| `GIT_ALLOW_PROTOCOL` | a colon-separated list of `https`, `ssh`, `git`, `file` (never `ext`) |
| `GIT_CONFIG_COUNT` | a decimal number |
| `GIT_CONFIG_KEY_<n>`, `GIT_CONFIG_VALUE_<n>` | a key below, and a value it allows |
| `GIT_ATTR_SOURCE` | a full object name, 40 or 64 lower-case hex digits |
| `LC_ALL` | `C`, `C.UTF-8` or `POSIX` |

The git configuration keys: `push.default` (`nothing`, `current`, `upstream`, `simple`, `matching`),
`push.autoSetupRemote` (`true`, `false`), and three that only turn something off -- `core.fsmonitor` (`false`),
`core.hooksPath` and `core.attributesFile` (`/dev/null`). Any other key -- `core.sshCommand`, `core.pager`,
`credential.helper`, a `*.command`, `alias.*`, `include.*`, `filter.*`, `diff.external` -- is refused. So is a
`GIT_CONFIG_VALUE_n` without its `GIT_CONFIG_KEY_n`: a pane lays its pairs after the user's own, where a lone
value would be read as that of the user's key. A
command's environment is judged as the command gets it, `command-env-for` laid over `command-env`.

**Variables a user's set may hold.** A manifest declares them, each with the shape its value must have:
`env-set-var <NAME> = <shape>`. A `pane-env-set` or `command-env-set` line may take only a declared variable
from a variable set the user defines (`env_sets`, see [Configuring daemon extensions](#configuring-daemon-extensions)).
The values come only from the user's configuration, never from the extension, and each must have its
declared shape. A manifest may not declare a variable the host keeps for itself, and refuses one that does when it
is read; names compare ignoring ASCII case, and a name ending in `*` covers every name it begins. The deny-list
holds the variables that choose which program runs (`PATH`, `SHELL`, `EDITOR`), what a program loads first
(`LD_*`, `DYLD_*`, `PYTHON*`, `NODE_*`), how a shell starts, where a program reads its configuration (`HOME`,
`XDG_*`), which certificates a connection trusts, the user's identity (`USER`, `SSH_*`), and Contour's and git's
own (`CONTOUR_*`, `GIT_*`); the host's tables are the [contract's list][corpus-readme], generated from them.
The shapes:

| Shape | Value |
| --- | --- |
| `path` | an absolute path, or one starting with `~`, spelled as a root is (`~` expanded, normalised) |
| `secure-url` | an `https://` URL, or an `http://` one to `localhost`, `127.0.0.1` or `[::1]`, without credentials |
| `proxy-url` | an `http`, `https`, `socks5` or `socks5h` URL without credentials |
| `host-list` | a comma-separated list of host names, domains or addresses (or `*`) |

Contour keeps some variables for itself, and refuses a manifest that declares one, compared ignoring case.
A variable a set supplies is to be specific to the extension's purpose -- a directory or endpoint of the one
tool it runs -- so whole families are refused by prefix, not name by name: the dynamic loader's (`LD_*`,
`DYLD_*`), interpreters' and build tools' (`PYTHON*`, `PERL*`, `RUBY*`, `NODE_*`, `LUA_*`, `RUSTC_*`,
`CARGO_*`, `NPM_CONFIG_*`, `CGO_*`, `DOTNET_*`, `BASH_*`), `XDG_*`, `SSL_*`, git's, gh's and glab's (`GIT_*`,
`GH_*`, `GLAB_*`, `GITLAB_*`), `SSH_*` and Contour's (`CONTOUR_*`); beside them single names such as `PATH`,
`HOME`, the shell prompts (`PS0` to `PS4`), the Go toolchain's (`GOFLAGS`, `GOPROXY`, `GOPATH`, …, named one by
one so that `GOOGLE_*` stays free), the Java option variables and the certificate bundles
(`CURL_CA_BUNDLE`, `REQUESTS_CA_BUNDLE`); and every variable a command's environment already controls: the
inheritance rules, and the variables a manifest may set itself (above). The extension contract lists them all
(`src/vtextension/contract/README.md`, generated from `ForbiddenSetRows` in
`UserSettableEnvironment.hpp`). A declaration is part of the manifest, so the
consent dialog shows each variable a pane or command may take with its shape, and a changed declaration
asks again.

A value is at most 2048 bytes, with no control character. No API key is offered: a secret does not belong in
the configuration.

| Line | Example | Means |
| --- | --- | --- |
| `title = <text>` | `title = Agents` | What Contour names the extension's served tab, palette rows and frames; the `name` when absent. Given once, at most 40 characters, nothing that disguises text (controls, bidirectional overrides and isolates, zero-width characters, line separators). |
| `placement <status-line\|daemon>` | `placement daemon` | Where the extension runs; `status-line` without it. |
| `root <label> [create] = config:<pointer>` | `root worktrees create = config:worktree_root` | Directories from the extension's configuration: slash-separated keys, none empty, a whole-key `*` for every element of a list. `create` lets the host create the one directory if it is missing; it is refused on a pointer with `*`. |
| `read <root>` | `read worktrees` | The extension may read files under that root. |
| `arg <name> = <kind>` | `arg path = path:worktrees` | A typed placeholder: `number`, `uuid`, `name`, `ref`, `text`, or `path:<root>` (an absolute, normalised path inside that root). |
| `command <name> <short\|long> @<root> = argv…` | `command git-status short @worktrees = git status --porcelain` | A command, its timeout class (30 s or 10 min), and the root its working directory lies inside. It never runs through a shell. |
| `command-env <KEY> = value` | `command-env GIT_TERMINAL_PROMPT = 0` | Environment for every command. |
| `command-env-for <command> <KEY> = value` | `command-env-for git-status LC_ALL = C` | Environment for one command, applied after `command-env`. |
| `pane <name> @<root> = argv…` | `pane agent @worktrees = example-tool --model {model}` | A program the extension may open in a tab. |
| `pane-env <pane> <KEY> = value` | `pane-env agent GIT_CONFIG_COUNT = 1` | Environment for one pane. |
| `env-set-var <NAME> = <shape>` | `env-set-var EXAMPLE_HOME = path` | A variable a user's set may supply, and the shape its value must have: `path`, `secure-url`, `proxy-url` or `host-list`. Not one the host keeps for itself; declared before a `*-env-set` line lists it. |
| `pane-env-set <pane> {<arg>} = <VAR> …` | `pane-env-set agent {env-set} = EXAMPLE_HOME NO_PROXY` | Variables one pane may take from the user's set the call names. |
| `command-env-set <command> {<arg>} = <VAR> …` | `command-env-set agent-transcript {env-set} = EXAMPLE_HOME` | Variables one command may take from the user's set the call names. |
| `command-drop-lines <command> = <prefix>` | `command-drop-lines git-index-flags = H 10` | A line of the command's standard output that begins with `<prefix>` (the whole value, single spaces included) is dropped as the host reads it, before the cap on what it keeps of the stream applies. At most 64 bytes, not empty, each given once, at most 16 per command; the command is declared earlier. It narrows what the extension is handed and grants nothing, so the consent dialog does not list it. |
| `pane-input` | `pane-input` | `pane-send` may type text the user wrote into the extension's panes, and `pane-key` press a digit or Escape in them, each only within 2 s of the user's own key or click in the extension's served tab. The consent dialog says so. |
| `inbox <name> = text` | `inbox note = A reviewer left a comment.` | Reserved: refused until a version of the manifest supports it. |
| `serve <scheme>` | `serve example` | The extension serves `<scheme>://` tabs. |
| `url-open` | `url-open` | `url-open` may ask the frontend the user is at to open an http or https link. The consent dialog says so. |
| `action <id> = title` | `action open = Open Agents` | A row in the command palette; its title follows the `title` line's rules. |

In `pane-env-set` and `command-env-set` the argument is an `arg … = name`, which a call may leave out (then no
set applies), and every variable listed must be one a user's set may hold (above): the manifest names the
variables, the user's set gives their values.

A command whose output is a long listing of which only a few lines matter declares the lines it does not need
with `command-drop-lines`: the host drops them as they arrive, on standard output only, so its 1 MiB cap on a
stream bounds what the extension reads rather than what the program printed. An extension that checks a repository's index, for one,
drops plain files and symbolic links (`H 10`, `H 12`) from `git ls-files -v --stage`, so a clean index of any size
reads empty and only marked entries and gitlinks reach it. A line is judged on its first bytes alone, each
compared once with each prefix it still matches.

A conformance corpus of valid and invalid version-2 manifests, which Contour's parser is tested
against, lives in [`src/vtextension/contract/manifest-v2`][corpus].

Each `action` line is a row of the command palette of every window attached to the daemon. What choosing
it does follows where the extension stands: a running one is handed the action (`actions-take`), a stopped
one is started first, one waiting for its grant asks the window for it again (the palette shows that row as
"*title*: grant access…"), and a disabled one is restarted ("*title*: restart extension"). A key binding
invokes the same row, naming the extension as the daemon's configuration does and the action's id:

```yaml
input_mapping:
    - { mods: [Control, Shift], key: A, action: ExtensionAction, extension: example, id: open }
```

### The daemon world

An extension with `placement daemon` implements `terminal-extensions:daemon`, at
[`wit/daemon/`][daemon-wit], instead of the status-line world. It runs in `contour daemon` with no
window attached, and its README is the contract's other half.

- `load(config-json, info)`: once, first, with the extension's configuration as JSON, and the roots its
  manifest declares, resolved, with the home directory and the UTC offset.
- `update(hint)`: once per hint, `wake`, `procs`, `panes`, `tabs` or `actions`, each coalesced into one
  pending slot. A hint carries nothing; the extension asks for the current state.

Its 27 imports live under the module `terminal-extensions:daemon/host@0.1.0`. All of them return at once
but `store-set` and `store-remove`, which return once the store is synced; the call's deadline is paused
across them, and a callback may make at most 64 of them or spend 2 s in them. Past that budget, the next
`store-set` or `store-remove` of the callback answers `limit` and writes nothing: `limit` here means "try
again in a later callback", which starts with a fresh budget, not "the store is full".

- `log`, `wake(after-ms)`, `now()`: logging, one pending wake-up, and the clocks;
- `proc-start`, `procs`, `proc-take`, `proc-release`: declared commands, run directly, their results
  kept until released and read in 64 KiB pages;
- `store-get`, `store-set`, `store-remove`, `store-keys`: a durable store of at most 1024 values of up to
  64 KiB each (a larger value or a key past the last is `limit`), keyed by at most 128 bytes of
  `[a-z0-9/._-]`: no leading `/`, and no component that is empty, ends in `.`, contains `.tmp-`, or is a
  reserved device name (`con`, `prn`, `aux`, `nul`, `com1`–`com9`, `lpt1`–`lpt9`, alone or before a `.`).
  Every platform applies the same rules; any other key is `bad-argument` from `store-get`, `store-set` and
  `store-remove`, while `store-keys` takes any prefix. The store's directory is private (mode 0700) and held by one daemon
  at a time through an exclusive `flock` on its lock file; on NFS, `flock` maps to `fcntl` byte-range locks;
- `pane-open`, `pane-close`, `panes`: agent panes the extension owns, each running one of its declared
  `pane` templates (the checks a declared command gets: its arguments, a working directory inside the
  template's root, opened by handle and entered by that handle, or not at all). The title is at most 64
  code points, none a control or disguising one; the tag `[A-Za-z0-9][A-Za-z0-9._-]*` of at most 128
  bytes. The pane withholds what a declared command withholds of the daemon's environment (git's and gh's
  repository selection), but keeps the `GIT_CONFIG_COUNT`/`GIT_CONFIG_KEY_n`/`GIT_CONFIG_VALUE_n` pairs and
  appends its template's `pane-env` pairs after them. `pane-open` returns before the pane exists; the pane
  opens beside the served tab `near` names, else where the window focused last looks, without taking the
  focus, and is listed from then on until its session ends. `panes` answers `limit` until the daemon has
  restored its sessions; at most 32 panes per extension. `pane-open` answers `not-supported-yet` where
  Contour cannot start a program in a directory it holds open (a Flatpak whose shells run on the host), and
  `gone` for a worktree removed since it was opened;
- `tab-open`, `tab-close`, `tab-reveal`, `tabs`, `tab-read`, `tab-write`: tabs it serves;
- `actions-take`, `summary-set`: its command-palette actions and its summary;
- `pane-reveal`: brings one of its agent panes in front of the window an action came from (its `origin`):
  made the active tab where that window shows the pane's workspace; in another workspace the window asks the
  user first, and a refusal changes nothing. An origin authorises one reveal, within 2 s of the action the
  user invoked: the first reveal consumes it, and the user's next action allows the next one -- a reveal
  hours later would raise a window while the user types elsewhere, and their keys would follow it. A key
  typed or a mouse button pressed into one of its served tabs is a user action too: for at most 2 s after
  it, a reveal without such an origin (0 included) goes to the window that key or click came from -- which
  is how a dashboard reveals from its own key bindings, whose input carries no origin; `tab-reveal` and
  `tab-open` follow the same rule, and a tab `tab-open` creates without such an action behind it opens in the
  background -- created, but no window raised, nothing activated, no focus taken. Past that, an origin it was never handed (0, or
  another extension's), one stale or consumed, or one whose window has gone raises no window, activates no
  tab, and answers `gone`: a reveal needs a user action behind it, just now. A pane it closed answers `gone` until its session ended, `not-owned` after;
- `file-read`: regular files inside a root declared readable, of at most 64 KiB;
- `pane-send`: types text into one of its open panes, its manifest declaring `pane-input`, as one bracketed
  paste followed by Enter, so a multi-line text arrives as one message. The text must be non-empty UTF-8 of at
  most 16 KiB, with no control character other than a line feed or a tab, so it cannot end the paste it is
  put in. Anything else, or any text without `pane-input`, is `bad-argument`. A pane closed or not yet
  created is `gone`, and another's is `not-owned`. It sends only what its user wrote and sent, and Contour
  holds it to that: it types only within 2 s of a key the user typed, or a mouse button they pressed, in
  one of the extension's own served tabs, and answers `not-granted` otherwise -- not from a timer, a hint,
  or a key typed into another extension's tab. A message box in the extension's tab is the intended caller.
- `pane-key`: presses one key of a fixed set, `digit-1` to `digit-9` or `escape`, in one of its open panes,
  its manifest declaring `pane-input`: a menu's choice, such as an agent's permission prompt, written alone
  with no bracketed paste and no Enter (a select menu may ignore a pasted digit). Without
  `pane-input` it is `bad-argument`; a pane closed or not yet created is `gone`, and another's is
  `not-owned`. As `pane-send`, only within 2 s of the user's own key or click in one of its served tabs
  (`not-granted` otherwise). An extension presses one only on its user's digit or Escape, while the program asks.
- `url-open`: asks the frontend the user is at to open a web link, its manifest declaring `url-open`
  (`not-granted` otherwise). Only an `http://` or `https://` URL that names a host, at most 2 KiB, with no
  control character or blank (`bad-argument` otherwise). It goes to the window of the origin's action (once,
  within 2 s, as for `tab-reveal`), else to the window a key or click into one of the extension's served tabs
  came from within 2 s; with neither it is `gone`. A window whose client cannot open links (it did not
  offer the native protocol's `url-open` capability) is `not-supported-yet`. The daemon sends that window the
  `OpenUrl` PDU; Contour checks the link again and opens it with its external launcher, as a followed
  hyperlink. A served tab drops OSC 8 and OSC 52, so this is how an extension's links reach the user.
- `panes` reports each pane's `agent-status`: `asking` is a permission prompt (OSC 7501 `blocked` with kind
  `permission`, which `contour agent setup`'s hook reports), a menu `pane-key` answers; `blocked` is any other
  wait for the user, such as a question.

A declared command runs only where its manifest binds it, and sees only what its manifest declares:

- **Working directory.** It is opened by handle and judged by the path read back from that handle, so a
  symlink leads nowhere it could not lead by name. A directory belongs to its most specific root: a root
  nested inside another keeps the outer root's commands out. Two roots resolving to the same directory are
  refused when the extension starts.
- **`path:` arguments.** The value is resolved through its longest existing ancestor and must lie strictly
  below its root. Missing directories above its last component are created by Contour, one at a time beneath
  a handle, following no link; a `create` root is created the same way, and never when it would lie inside
  another root. The last component alone reaches the program as a name, because the program (git, say)
  takes a path: a process that can write inside the root can put a symlink there between Contour's check and
  the program's use of it. That is the residual, and it is confined to what is already writable inside the
  root.
- **Environment.** Contour's own variables (`CONTOUR_*`), git's (`GIT_*`, but `GIT_SSH_COMMAND`, `GIT_SSH`
  and `GIT_ASKPASS`), gh's repository and host selection (`GH_REPO`, `GH_HOST`, `GH_ENTERPRISE_TOKEN`) and
  glab's host, repository, group and remote selection (`GITLAB_HOST`, `GITLAB_URI`, `GL_HOST`,
  `GITLAB_API_HOST`, `GITLAB_SSH_HOST`, `GITLAB_REPO`, `GITLAB_GROUP`, `GITLAB_HEAD_REPO`, `GLAB_REMOTE_ALIAS`,
  `REMOTE_ALIAS`, `REMOTE_NICKNAME`) are withheld, so neither tool is steered to another instance or project
  than the repository's remote names; `GH_TOKEN` and `GITLAB_TOKEN`, which log the tools in, are kept.
  Everything the manifest declares is added, `command-env-for` replacing `command-env` by name. A command or
  pane bound by `command-env-set` or `pane-env-set` then takes, from the user's set its call names, the listed
  variables that set holds, applied after the manifest's own; each value is checked against its shape again. A
  set the extension's `env_sets` does not hold, or a value that no longer fits its shape, is `bad-argument`. A
  listed variable the set does not hold is inherited as any other.
- **A missing program** is a refused start, never a vanished working directory.
- **The program** is found before the spawn, on the PATH's absolute entries only, and that path is what
  runs -- for a command and an agent pane alike. An empty entry (the working directory, as `execvp()` reads
  it) or a relative one would find a program an agent dropped into its worktree, so both are skipped, as Go's
  `os/exec` skips them; a program found nowhere else is not found.

`file-read(root, path)` reads beneath the root's directory and nowhere else:

- **The path** is relative and names one entry per component: an empty or absolute path, an empty, `.` or
  `..` component, or a NUL is `bad-argument`. A path into another root nested inside the readable one is
  `not-granted`, as is a root not declared `read`: by its spelling, and in the walk by the nested root's
  directory itself (device and inode), so a case-insensitive filesystem's other spelling is refused too.
- **The root's directory** is opened by handle on the first read and judged by the path read back from it:
  one that resolves elsewhere (swapped for a symlink) is `escapes`. The handle is held from then on, so a
  mount placed over the path later never reaches a read; it is opened again only when it did not exist yet,
  or was removed while held. The nested roots beneath it are identified from that handle once found and kept,
  so renaming one away and back does not lift its fence. A root of several directories is read in
  declaration order; the first in which the path's directories exist answers.
- **The walk** opens each directory beneath the one above it, following no link, and the file without
  blocking: a symlink anywhere on the path is `escapes`, and so is a file with more than one name (a hard
  link may be a second name of a file outside the root) or on another device than the root's (a mount
  brings another tree in). On Linux each component is opened with `openat2(RESOLVE_BENEATH |
  RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV | RESOLVE_NO_MAGICLINKS)`, so a mount point is refused before the
  mounted filesystem is asked anything: a stalled FUSE mount inside a worktree cannot stall the daemon, and
  a bind mount of the same filesystem is refused like any other. Elsewhere, and on kernels without
  `openat2`, the device is compared once a directory is opened. The file is looked at before it is opened
  (an `O_PATH` descriptor on Linux), so a device node is not opened; a pipe, a socket, a device or a
  directory is `not-regular`, and a pipe never blocks the daemon.
- **`directory-gone`** means a directory on the path, the root's own or one below it, does not exist. A
  missing file in an existing directory is `not-regular`: an extension tells a removed worktree from a
  worktree whose `.git` file is gone. A root removed while the read holds it is `directory-gone` too.
- **Fail-closed corners.** A btrfs subvolume or a ZFS dataset inside a worktree has a device of its own, so
  a file in it is `escapes`, as a mount would be.
- **At most 64 KiB** is returned: a file is read up to one byte past that, and one that holds more is
  `too-large`, whatever size it claimed when it was opened.
- On Windows the same walk is made beneath the root's directory handle; see [Daemon extensions on
  Windows](#daemon-extensions-on-windows).

An import Contour does not serve yet answers `not-supported-yet`, which an extension treats as a
capability it lacks, not a fault. Today that is `pane-open` where Contour cannot start a program in a
directory it holds open: a Flatpak whose shells run on the host.

### Daemon extensions on Windows

A daemon extension runs on Windows as on Linux and macOS, with these differences.

- **Roots.** A root's directory is drive-absolute (`C:\Users\me\repos` or `C:/Users/me/repos`), a UNC path
  (`\\server\share\repos` or `//server/share/repos`), `~`, or `~\…`/`~/…`. It is normalised to backslashes, an
  upper-case drive letter and no trailing separator. A drive-relative path (`C:repos`), a path rooted without a
  drive (`\repos`), a UNC path without a share, `~user`, a device or verbatim path (`\\?\…`, `\\.\…`, `\??\…`), and
  a component that is empty, `.` or `..` (refused, not collapsed), holds a stream (`a:b`), is a reserved device name
  (`CON`, `NUL`, …) or ends in a dot or a space are refused. The directory is resolved once -- junctions, symbolic
  links, mapped and `subst` drives and 8.3 short names followed -- and that spelling (on-disk case, long names) is
  what the consent dialog shows, what the grant is recorded for, and what the extension is told; re-spelling the
  same directory in the configuration does not ask again. Paths compare ignoring the case of ASCII letters.
- **Environment.** Variable names compare ignoring case, so `Git_Dir`, `contour_pane` or `gh_repo` are withheld
  exactly as `GIT_DIR`, `CONTOUR_PANE` and `GH_REPO` are. An inherited variable whose name holds a non-ASCII
  character is not passed to a declared command. Where `command-env`/`command-env-for` set a name that differs from
  an inherited one only in case, the declared spelling and value replace it.
- **`path:` arguments and working directories** are spelled with backslashes only, as the host's roots are; a
  forward slash is refused.
- **Programs.** A command or an agent pane runs only a program whose file name ends in `.exe`, looked up on the
  absolute entries of its `PATH` (relative entries, the current directory and `PATHEXT` are ignored), so that no
  argument ever passes through `cmd.exe`. A batch file such as npm's `tool.cmd` is refused as not installed, and
  a `programs` entry naming one is warned about when the configuration is read.
- **Ending a command.** A command that times out or is cancelled is ended at once together with every process it
  started: Windows has no `SIGTERM` that lets a program clean up first. A `git` command cut off this way can leave
  `.git/index.lock` behind; remove it if a later `git` reports that another git process seems to be running.
- **Agent panes.** The agent starts in its worktree by path, checked against the granted directory by file
  identity before and after the process is created: a worktree renamed or replaced since the extension opened it
  is refused (`… is no longer the one that was opened.`), and so is a path longer than 258 characters, never cut
  short. While the agent runs, the worktree -- and every directory above it -- cannot be renamed, and it cannot be
  removed. The agent and everything it starts, detached helpers and a browser it launches fresh included, run in
  one kill-on-close job: the whole tree ends when the pane is closed or terminated, when the daemon dies, or 5 s
  after its console closes (sooner if the agent exits). A live upgrade carries each agent's job to the new daemon,
  so agents keep running. A user's own shell runs outside any job, so something like `code .` outlives its tab.
- **`file-read`** walks beneath the root's directory handle one component at a time. A junction, symbolic link or
  mount point anywhere on the path, a file with a second name (a hard link), a file on another volume, a
  cloud-files placeholder whose contents are not on this disk (it is never downloaded), or any other special entry
  is refused. Names compare as Windows compares them -- ignoring case, and an 8.3 short name reaches the same
  entry -- and fenced directories are matched by file identity, so no spelling reaches one; a stream (`a:b`), a
  reserved device name or a name ending in a dot or a space is a bad argument. A file another process holds open
  without read sharing is unreadable; one open for writing elsewhere is read, and a read never stops a file from
  being renamed or deleted. A share whose server reports no file identities (some SMB servers) cannot be read
  from, and a stalled share can hold a read: reads are bounded by size, not time.

### Daemon extensions: granting

A daemon extension runs only once its user granted it, and the grant is bound to its whole module -- its code
as well as its manifest -- **and** the directories its roots resolved to: a rebuilt module, a moved root or
one more repository asks again. (Status-line extensions' grants are bound to the whole module too.) When
an extension is to start (at the daemon's start, or on demand) and has no grant, the daemon asks every
attached Contour window, and again each window that attaches while the question is open:

```
“example” wants to run in the background
Module: example@/usr/share/contour/extensions/example.wasm
Directory (worktrees, created if missing): /home/u/worktrees
Directory (repos): /home/u/repo/contour
It may run only these, which can reach the network as you:
Each of them with:
  GIT_TERMINAL_PROMPT=0
  …
gh-auth (short, in repos): gh auth status
…
git-status (short, in worktrees): git status --porcelain --untracked-files=normal --ignore-submodules=none
  GIT_CONFIG_COUNT=3
  …
It may open tabs running: agent (in worktrees): example-tool --model {model} --session-id {session} {prompt}
  GIT_CONFIG_COUNT=2
  GIT_CONFIG_KEY_0=push.default
  …
It may type text you write into those tabs, or press a number key or Escape you choose, only when you send it from its own tab
It may read files in: worktrees
It shows its own tab: example://
```

Every variable a command or pane is given is shown beneath it, one `NAME=value` line each, and those every
command shares beneath `Each of them with:` -- what is granted is what is shown.

A command or pane bound to a user's set lists, after its own variables, those it may take from one, each with
the shape the manifest declares for it: `From the variable set the extension names: EXAMPLE_HOME (path),
EXAMPLE_BASE_URL (secure-url), …`. Below the panes, `Variable sets
from your configuration:` lists each set in the extension's `env_sets` with its values, as the host checked
them:

```
Variable sets from your configuration:
  work:
    EXAMPLE_HOME=/home/u/.example-work
  proxied:
    HTTPS_PROXY=http://proxy.example.com:3128
    NO_PROXY=localhost,.example.com
```

The grant is bound to the sets as well: adding, removing or changing a set asks again.

**Only a window grants.** The dialog's Return is Deny, and Allow stays disabled while its window is not
active, and for half a second each time a question is shown or the window becomes active; Escape and the close
control put it away unanswered. The first window to answer settles the question, and the others close theirs.

A window proves it is one: once a daemon holds its socket it makes a fresh secret key for that run, in a
private file of the run's own under its state directory (`consent/<socket hash>-<run>.key`, mode 0600 in a
0700 directory that may not be a link), and removes the files earlier runs at that socket left. A Contour
window on the same machine reads the file of the run the daemon's hello names, and answers the hello's nonce
with an HMAC bound to that run and the socket. A start that never serves -- a `--background` parent, a second
daemon that lost the bind -- never touches the serving daemon's key. Only a connection that
proved the key is asked, and only an answer from a connection that was asked is recorded. So no extension,
no control call or `contour` verb, and no process that merely inherits a pane's environment can grant: the
key's path is in no pane's environment, and the key never crosses the socket. A process of the same user that
reads the key file on purpose can still pass for a window -- as it could fake key presses -- so the user
account is the trust boundary. A window attached to a daemon on another machine holds no key and is not
asked.

```sh
contour extension list            # every daemon extension, its state, and a pending one's question
contour extension status NAME     # what it shows of itself (see below)
contour extension grant NAME      # asks the attached windows again; prints "confirm in a Contour window"
contour extension revoke NAME     # forgets the grant and stops the extension; it asks again
```

`extension grant` with nothing pending fails with `notPending`; with no window attached it says so, and
the question waits for the next window. Asked again within ten seconds of the windows last being shown the
question, while none answered, it fails with `limitReached` and pops nothing, so that a loop cannot flood the
screen with dialogs. Both `grant` and `revoke` fail with `forbidden` from a pane a daemon extension opened --
a guard against an agent reaching its own consent by accident, not a security boundary: the pane is what
`$CONTOUR_PANE` says. `extension revoke` stops a running extension and asks again; one that
does not run is asked when it is next started. A refusal is remembered for that module and those
directories, in the daemon's own grants file beside the configuration: `extension-grants.daemon-scoped.txt` for the
default daemon, and for another name or socket the same qualifier as [Permissions](#permissions) gives the status-line file
(`extension-grants.daemon-scoped.<name>.txt`, `….<hash>.txt`).
That file is the daemon's: it is read as the daemon starts and written by it alone, so an edit made while the
daemon runs counts for nothing and is overwritten by its next answer.

### Daemon extensions: what they show

A daemon extension shows itself with `summary-set(short, detail)`: a one-line summary of at most 120
characters and a detail of at most 16 KiB, both counted as the extension gives them; a longer one is refused
with `limit`, and the previous summary stays. Contour neutralizes both before showing them: control, bidi and
zero-width characters read as `<U+XXXX>`, and the detail keeps its line breaks. Neutralizing can make a text
up to eight times longer (a one-byte control character becomes eight bytes), so a detail as shown is at most
128 KiB.

The summary is a status-line segment, `{DaemonExtension:<name>}`, in any profile of a session the daemon
hosts. Every attached window shows it, and it is redrawn as the extension publishes or changes state, once per
daemon loop turn however often it does. It is at most 40 columns wide, cut at its end with `…` past that;
`{DaemonExtension:Name=<name>,MaxWidth=<columns>}` sets another width. A window's own sessions, which no daemon
hosts, show nothing there.

```yaml
profiles:
    main:
        status_line:
            indicator:
                right: "{DaemonExtension:example} {Clock}"
```

What the segment shows follows from where the extension stands: its summary while it runs; `<name> disabled`
once it faulted too often; `<name> failed` when it was granted and started but cannot run (its module does
not load, say), and `contour extension status` says why; nothing while it is stopped, waiting for its grant,
or denied. A revoked extension's summary goes with its grant.

```sh
contour extension status NAME     # its summary and detail; why it failed, if it did
```

`extension status` prints the summary and then the detail, and exits 0 while the extension runs. One that does
not run exits 1 and says so on standard error: `NAME is not running`, `NAME failed: <why>`, or what it waits
for.

[wit]: https://github.com/contour-terminal/contour/tree/master/wit/statusline
[daemon-wit]: https://github.com/contour-terminal/contour/tree/master/wit/daemon
[bundled]: https://github.com/contour-terminal/contour/tree/master/extensions/bundled
[manifest]: https://github.com/contour-terminal/contour/tree/master/extensions/manifest
[corpus]: https://github.com/contour-terminal/contour/tree/master/src/vtextension/contract/manifest-v2
[corpus-readme]: https://github.com/contour-terminal/contour/blob/master/src/vtextension/contract/README.md
[wasi-sdk]: https://github.com/WebAssembly/wasi-sdk

## The `contour agent` verbs

Three verbs of `contour agent` are for extensions that orchestrate coding agents. Each is a command such an
extension's manifest declares, so the grant dialog lists it; the daemon runs it as its own executable, so it
works where no `contour` is on the daemon's PATH, as for a .dmg, an AppImage or a launchd agent. Each runs on
its own too, its times in UTC. The orchestrator Contour is developed with is a separate extension, [norca]; the
verbs name no extension, and their output is the versioned [contract] an extension tests against.

### `contour agent transcript`

An extension can read an agent session's transcript through `contour agent transcript`:

```sh
contour agent transcript --session <uuid> --cwd ~/worktrees/<run>            # page 1, as text
contour agent transcript --session <uuid> --cwd ~/worktrees/<run> --page 2 --json
```

Option            | Meaning
------------------|------------------------------------------------------------------------------------------------
`--agent NAME`    | The agent whose log it is. Default `claude-code`, the only agent whose logs this Contour reads; another is refused: `unsupported agent <name>; this contour reads the session logs of: claude-code`.
`--session UUID`  | The session, a lower-case UUID.
`--cwd DIRECTORY` | The directory the session ran in: the run's worktree. A log is the session's only when at least one of its entries names the directory it was written in, and every one of them lies in `--cwd` or beneath it.
`--page N`        | The page, from 1. Default `1`.
`--json`          | Print the page as JSON, the format an extension reads, instead of text.
`--format N`      | The JSON format asked for. This Contour prints format `1` and refuses another: `unsupported transcript format <n>; this contour prints 1`.

The log is looked for as `projects/*/<session>.jsonl` under `$CLAUDE_CONFIG_DIR`, else `~/.claude`. A log
that is a link or not a regular file is refused, and so are two logs of one session in the same directory. A
line the format does not know is counted and skipped, never fatal; the page says how many there were.

### `contour agent stats`

`contour agent stats --session <uuid> --cwd <directory> [--json] [--format 1]` prints what a session cost and
did: its tokens, API calls, tool calls and failures, the turns the user typed, compactions, its subagents'
share, the pull requests it opened, and, once the agent has exited, the cost the agent recorded. The session's
log is found and bound to `--cwd` as `transcript` does, and so are its subagents' logs. The text is for a
person; `--json` prints format 1, which an extension reads. `--agent` takes the same agents as `transcript`, and a `--format` this Contour does not print is
refused.

### `contour agent record`

`contour agent record --line '<json>' [--format 1]` appends one finished run, as the calling extension
describes it, to `agent-runs.jsonl` in the daemon's state directory (`$XDG_STATE_HOME/contour`, else
`~/.local/state/contour`; `%LOCALAPPDATA%\contour` on Windows), for analysis afterwards with `jq`, DuckDB or
the like. The verb checks that the line is one JSON object of the format and at most 8 KiB, and appends it
compactly under an exclusive lock, so that writers do not interleave. The file and its directories are private
to the user, and are never written through a link. Format 1 is described in the [contract][agent-runs]; a
line is one run's id, task, timings, state history and `stats` as `contour agent stats` printed them.

[norca]: https://github.com/contour-terminal/norca
[contract]: https://github.com/contour-terminal/contour/tree/master/src/vtextension/contract
[agent-runs]: https://github.com/contour-terminal/contour/tree/master/src/vtextension/contract/agent-runs

## Performance

Extensions run on a small pool of worker threads, never on the threads that read the terminal's output,
parse it or draw it, and nothing on those threads ever waits for an extension: an event an extension's queue
cannot take is dropped, not waited for. A profile without extensions starts none of their machinery: no
extension host process, no worker thread, no timer.

### Throughput

Measured on a 32-thread Linux machine with `bench-headless throughput`, a release build, 16 MiB per
workload fed from memory, the indicator status line shown and the terminal focused, each extension in its
extension host. Each cell is the faster of two rounds, run interleaved (one configuration after the other,
twice), each round the fastest of 5 runs. The misbehaving guest spins until its time limit stops it, on
every call, for the whole run (the benchmark restarts it at once and never disables it):

Workload (primary screen) | No extensions configured | `plasma` animating + a guest spinning to its time limit | Four such guests, every worker busy
--------------------------|-------------------------:|-------------------------------------------------------:|-----------------------------------:
`ascii`                   | 613 MiB/s                | 604 MiB/s                                              | 605 MiB/s
`colored`                 | 384 MiB/s                | 399 MiB/s                                              | 400 MiB/s
`sgr`                     | 200 MiB/s                | 207 MiB/s                                              | 204 MiB/s
`utf8`                    | 72 MiB/s                 | 73 MiB/s                                               | 72 MiB/s
`tui`                     | 553 MiB/s                | 557 MiB/s                                              | 553 MiB/s

The alternate screen is the same within 2 %. A spinning guest burns its own process's time, not
Contour's: the thread that parses the output executes the same number of instructions with the guests as
without them.

### Memory

Each extension runs as its own instance in every pane: its WebAssembly memory, and a small private
terminal its output is drawn on. The instances live in the extension's host process, the private
terminal in Contour. Measured with `bench-headless memory` (a release build on Linux, each pane 120×40
with 1000 lines of scrollback, the indicator shown and focused, refreshed at 60 Hz for 3 s; Contour's
resident set before and after, and the memory of the extension hosts that is their own, not shared):

Panes | No extensions | All five bundled extensions (`plasma` taking the line over and animating): Contour | The five extension hosts | Cost of the extensions
-----:|--------------:|-----------------------------------------------------------------------------------:|-------------------------:|---------------------:
1     | 4.4 MiB       | 12.0 MiB                                                                            | 21.2 MiB                 | 28.8 MiB
10    | 21.0 MiB      | 91.5 MiB                                                                            | 31.8 MiB                 | 10.2 MiB per pane

Each extension host costs about 4.2 MiB of its own however many panes it serves: the runtime, the
compiled extension and the threads that run it. Each pane then adds about 0.2 MiB per extension there,
and about 7 MiB in Contour for all five private terminals together. The hosts' code is shared between
them and with every other copy of `contour-extension-host`, and is not counted.

### Without extensions

A build without extensions compiled in runs within the same few percent: its parser executes the same
number of instructions (Callgrind) as one with them. An idle Contour with no extensions configured wakes
up exactly as often as one built without them (measured on Qt's offscreen platform).

An extension host wakes only when its extension has work. Idle, with all five bundled extensions
configured, Contour and its extension hosts together wake up 71–73 times a minute, against 66–69 when
the same extensions run inside Contour (Qt's offscreen platform, the status line hidden): the
difference is `clock`'s once-a-minute update, which crosses into its host and back.

## The extension host process

Contour runs each extension in a process of its own, `contour-extension-host`. Every pane's instance of
that extension lives in the same process, and the GUI and `contour daemon` each start their own. A
daemon-scoped extension runs in one too, which the daemon starts once the extension is granted; asking
for consent, its roots and everything it asks of the daemon stay in the daemon. A profile without
extensions starts none, and a process that has nothing to do does not wake up.

The process is locked in the operating system's sandbox before it runs any of the extension's code. It
cannot open files, reach the network, start other processes, or see other extensions. It holds nothing
but its connection to Contour and the memory of the extension's instances, and Contour checks everything
it sends back. So even an extension that found a flaw in the code running it would gain nothing outside
that one process.

A crash or a hang there stops only that extension. Contour starts the process again the next time the
extension is needed, and counts each crash as one failure of the extension, however many panes it
showed in. Three failures within a minute disable it until you reload the configuration, as with any
other failure ([Configuring extensions](#configuring-extensions)).

The process is installed beside Contour, and you never start it yourself:

Platform | Where it is installed
---------|----------------------
Linux, FreeBSD | `libexec/contour/contour-extension-host` under the installation prefix, for example `/usr/libexec/contour/`
macOS | `Contour.app/Contents/Helpers/contour-extension-host`
Windows | `contour-extension-host.exe`, beside `contour.exe`

### Where it runs

Contour's packages for Linux (x86_64 and aarch64), macOS, Windows (x86_64) and FreeBSD (amd64) run every
extension in the extension host process. A build for another platform, or one configured with
`-DCONTOUR_EXTENSION_HOST=in-process`, runs extensions inside Contour, as earlier versions did, with the
same limits but without the process around them.

Most packages compile each extension to native code, which makes it several times faster than before.
The Fedora and FreeBSD packages run extensions in the same sandboxed process, but interpret them as
earlier versions did: they are isolated just the same, and no faster.

### Compiled extensions are kept

Where extensions are compiled, Contour keeps the compiled code, so an extension starts much faster after
its first start. The code is kept in:

Platform | Directory
---------|----------
Linux, macOS, FreeBSD | `$XDG_CACHE_HOME/contour/extension-host` if that is set and absolute, else `~/.cache/contour/extension-host`
Flatpak | `~/.var/app/org.contourterminal.Contour/cache/contour/extension-host`, once the Flatpak's build compiles extensions; until then it keeps no compiled code
Windows | `%LOCALAPPDATA%\contour\cache\extension-host`

The GUI and the daemon share it. It holds at most 256 MiB; the code used least recently goes first.
Deleting the directory is always safe: an extension is then compiled again the next time it starts.
Kept code that no longer matches the module, or this Contour, is not used, and the module is compiled
again.

### If an extension does not start

If the extension host process cannot run, the extension's place in the status line shows
`⚠ <name> disabled: its host process is unavailable`, and Contour's log says why, once. The lines it may
write:

- `The extension host cannot be started: <reason>. Extensions do not run.` The process is missing from
  where Contour looks for it, or the system refused to start it.
- `The extension host could not confine itself, and was refused: <step> (<error>). Extensions do not run.`
  The system refused part of the sandbox. `<step>` names which, for example "the system calls it may make
  cannot be restricted" or "its sandbox profile cannot be applied", followed by what the system said.
  Contour does not run extensions unconfined. Unless the step failed for lack of memory, it does not try
  again until it is restarted. What to do:
  - Fix the cause the line names, then restart Contour.
  - If Contour itself runs inside a container or another sandbox, check whether that blocks the
    restrictions the extension host puts on itself. On Linux these are the system call filter (seccomp)
    and the file system restriction (Landlock); a container's own system call filter may refuse them.
  - If it still fails, report it with the logged step and error.
  - As a last resort, use a build configured with `-DCONTOUR_EXTENSION_HOST=in-process`, which runs
    extensions inside Contour, without the process around them.
- `The extension host runs without a sandbox on this system, which Contour requires, and was refused.
  Extensions do not run.` The build has no sandbox for this system.
- `The extension host speaks another protocol version than Contour, and was refused: it is not the one
  installed with this Contour. Extensions do not run.` For example after a partial upgrade: reinstall
  Contour.
- `The extension host runs confined, but this system lacks part of its sandbox: <step>. Extensions run.`
  Not an error: on Linux, a kernel without Landlock keeps files out of reach through the system call
  filter alone.

On Windows, the extension host process runs in an app container, which needs read and execute access to
its directory. Contour grants that itself where it may. Where it may not, the log says that the installer
must grant `ALL APPLICATION PACKAGES` read and execute access to that directory.

How the extension host works inside is described in
[The extension host](https://github.com/contour-terminal/contour/blob/master/docs/internals/extension-host.md).
