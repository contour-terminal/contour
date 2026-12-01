# Status-line extensions

!!! note "Experimental"
    Status-line extensions are new, and the interface they are written against, the
    `terminal-extensions:statusline@0.1.0` world, may still change before it is declared stable.

A status-line extension is a small WebAssembly module that draws part of the indicator status line,
or all of it. It is told what happens in its pane (the working directory changed, a program set a user
variable, the pane gained the focus, ...), and it answers with the text, colours and, when it owns the
whole line, images to show.

Extensions run sandboxed. A module sees no files, no network and no environment; it gets the time and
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

[wit]: https://github.com/contour-terminal/contour/tree/master/wit/statusline
[bundled]: https://github.com/contour-terminal/contour/tree/master/extensions/bundled
[manifest]: https://github.com/contour-terminal/contour/tree/master/extensions/manifest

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
profile without extensions starts none, and a process that has nothing to do does not wake up.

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
