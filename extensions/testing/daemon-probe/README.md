# daemon-probe

Contour's own test guest for the `terminal-extensions:daemon` world (`wit/daemon/world.wit`). The host's
tests (`vtextension_test`, `vthost_test`) run it wherever a real daemon-world module is needed, so that they
need no extension of anybody else's.

It is built for `wasm32-wasip1` by `contour_add_wasm_module` (target `daemon-probe_wasm`, module
`daemon_probe.wasm`) only where `CONTOUR_WASM_GUESTS` is on; elsewhere the cases that use it are compiled
out. Tests find it through the defines `CONTOUR_DAEMON_PROBE_WASM` (the module) and
`CONTOUR_DAEMON_PROBE_TESTDATA` (this directory's `testdata/`).

It is deterministic: no clock of its own (only `now` in the self-test's report), no randomness.

## The manifest

One copy: `src/vtextension/contract/manifest-v2/valid/daemon-probe.manifest`, which the crate embeds with
`include_str!` into the module's `terminal-extension-manifest` section, and which the manifest corpus test
parses. `daemon-probe.consent.txt` beside it is the consent text it renders to, by hand; `ExtensionConsent_test`
compares the two. The manifest keeps the shapes of a real orchestrator's (command and pane names, argument
kinds, `command-env`, `command-env-for`, `command-env-set`, `pane-env`, `command-drop-lines`), because the
declared-process, declared-pane and cleanup tests name them.

Declared: placement `daemon`; roots `worktrees` (created, `config:worktree_root`) and `repos`
(`config:repos/*/path`); `read worktrees`; `pane-input`; `url-open`; `serve probe`; actions `open`
("Open Probe"), `refresh` and `selftest`; the argument kinds, the commands (`gh-auth`, `gh-prs`, `gh-issues`,
`git-fetch`, `git-worktree-add`, `git-worktree-add-branch`, `git-worktree-list`, `gh-pr-checkout`,
`agent-transcript`, and the eight cleanup commands) and the panes `agent`, `agent-plain` and `copilot`, whose programs are `probe-agent` and `probe-copilot`:
names no machine has on its PATH, so that a pane opened by a test that did not bind them fails closed
(`program-missing`). A test that wants a pane to run binds `probe-agent` to a test script on the PATH it
gives the daemon.

## What it does

### On load, and on every hint

- `load` logs `daemon-probe loaded`, picks up finished processes, adopts panes, starts the poll, and
  looks for its tab.
- Every `update` ends with one pass: it looks every tab it serves up (`tabs`; the host keeps one per workspace),
  reads what was typed into each, repaints each whose picture changed, and sets the summary when it changed.

### The poll (`poll`)

At load, and on the action `refresh`, it starts `gh-auth`, `gh-prs` and `git-worktree-list` (no arguments,
in the first path of root `repos`) under the tags `poll-gh-auth`, `poll-gh-prs` and `poll-git-worktree-list`.
A command that already has a process under its tag (running, or finished and not yet released) is not
started again, so a restarted runner picks its finished command up by tag. On a `procs` hint a finished poll
process is answered (`exit <code>`, `signal`, `timeout`, or `error <why>` when `proc-start` refused) and
released.

The summary is set once all three are answered, or as soon as a run or pane is known:

- short: `probe <runs>/<panes>`: `runs` is the number of store keys under `run/`, `panes` the number of
  panes the extension owns;
- detail: the short line, then one line `<command>: <answer|pending>` per poll command.

### The served tab `probe://`

The action `open` calls `tab-open("probe", origin)`; the host keeps one tab per extension and workspace and
reveals it on a second open. Every tab of the scheme is served alike, and has its own state: the `count`, the
`keys`, the command line being typed, the help line, the click marker and the last frame drawn are per tab, while the
runs, the panes and `last:` are the extension's. A command line's `pane` opens its pane beside the tab it was typed in. The tab is a rounded box (`╭╮╰╯`) titled ` probe <runs>/<panes> `; inside it
the lines `count <n>` (keys and mouse reports handled), `runs <r> panes <p>`, `keys <last printable keys typed>`,
the command line being typed (`:...`), and a help line when `?` toggled it. On every frame it asks for mouse
reporting (`CSI ? 1000 h`, `CSI ? 1006 h`: SGR), and a left-button press on row *y* puts the marker `▍` in
the first cell inside the border of that row. A frame equal to the last drawn is not written. A new
instance (after an upgrade or keeper recovery) has drawn nothing yet, so it draws at load.

Keys typed into the tab:

| Key | Does |
| --- | --- |
| `r` | `pane-reveal` of the last pane opened or adopted, with origin 0: the window that typed it |
| `o` | `url-open("https://example.com/probe", 0)`: the window that typed it |
| `?` | toggles the help line (repaints) |
| `:` | starts a command line; `Enter` runs it, `Esc` cancels, `Backspace` edits |
| other printable | appended to `keys` |

### Command lines

Typed after `:`; tokens are separated by blanks; `name=value` tokens are the arguments:

- `proc <command> <tag> <cwd> [name=value ...]` starts the declared command in `cwd` with the tag. When it
  finishes (`procs` hint) its result is stored under `run/<tag>` as `proc:<command>:<exit N|signal|timeout>`
  and the process released. Several lines in sequence make a sequence of commands (fetch, add, checkout).
- `pane <template> <cwd> <tag> [name=value ...]` opens the declared pane next to the served tab, with the
  tag as title and tag. Only after the call returned does it store the run under `run/<tag>` as
  `pane:<pane id>`; a guest fault inside the call therefore leaves the pane for `adopt`.

- `key <tag|last> <1..9|escape>` presses that key in the pane (`pane-key`); `last` is the pane last opened
  or adopted, any other word the tag of a pane the extension owns.
- `send <tag|last> <text>` types the rest of the line into the pane (`pane-send`).

Every one of these four lines leaves `last: <cmd> <tag>: <outcome>` as its outcome, `ok` or the host's
error (`not-supported-yet`, `program-missing`, `bad-argument` for a tag outside the key grammar,
`not-granted` for a `key` or `send` the user did not type into the tab just now, ...). A `key` or `send`
the probe cannot make leaves its own outcome instead: `no such pane` when the tag names no pane it opened or
adopted (or `last` names none yet), `no such key` when the key is neither `1` to `9` nor `escape`. It is
shown in the tab and, as a last line, in the summary's detail, so a test that has no window sees it too.
A line that matches no command only logs.

A tag is a store key's tail, so it matches `[a-z0-9/._-]`; anything else is refused by the host.

### Adopt

At load and on every `panes` hint: `panes` lists the panes it owns; every pane with a tag and no stored
`run/<tag>` gets one, `pane:<pane id>`. This is how the owned-pane registry across a live upgrade, a keeper
recovery and a guest fault shows in the tab and the summary.

### Self-test (`selftest`)

The action `selftest` calls each of the 27 imports once, whatever the answer (success and every error both
cross the Canonical ABI), then two calls that must fail: `store-get` of a key outside the grammar
(`bad-argument`) and `store-set` of 64 KiB + 1 (`limit`). It uses the declared command `git-worktree-list`
(in `repos`), the pane template `agent-plain` (in `worktrees`; it runs `probe-agent`, a test script or nothing), `file-read("worktrees", "STATUS.md")`, and opens, then closes, the served tab. The summary becomes

- short: `selftest <n>/27`, `n` the imports called;
- detail: that line, then `<import>: <ok|error>` per call;

and stays so until the next `refresh`. `testdata/STATUS.md` is a file for `file-read` to find.

`testdata/github/prs-open.json` and `testdata/git/worktree-list.porcelain-z` are recorded outputs of `gh pr list` (in the
manifest's `--jq` projection) and `git worktree list --porcelain -z`, which the host tests' `FixtureProcessRunner` answers
the poll's commands with.

## Store keys

`run/<tag>`: one per run, either `pane:<pane id>` or `proc:<command>:<result>`. The self-test writes and
removes `selftest/value`.
