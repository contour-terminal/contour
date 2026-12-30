// SPDX-License-Identifier: Apache-2.0
//! Contour's own test guest for the `terminal-extensions:daemon` world.
//!
//! It serves the tab `probe://`, polls three declared commands, opens declared panes and processes on
//! request, adopts the panes it finds, and can exercise every import of the world once (`selftest`).
//! Nothing in it reads a clock of its own or draws a random number: it is deterministic given what the host
//! answers. `README.md` documents every command, its arguments and what it stores or shows.
//! Built for `wasm32-wasip1` as a plain core module, never componentized.

use std::cell::RefCell;
use std::collections::HashMap;

use crate::terminal_extensions::daemon::host::{
    self, HostError, LogLevel, PaneKeyName, ProcState, ProcStream,
};

wit_bindgen::generate!({
    path: "../../../wit/daemon",
    world: "daemon",
});

/// The commands the poll starts, in order; each runs under the tag `poll-<name>`.
const POLL_COMMANDS: [&str; 3] = ["gh-auth", "gh-prs", "git-worktree-list"];
/// The scheme of the served tab, as the manifest's `serve` line names it.
const SCHEME: &str = "probe";
/// The link `o` asks the frontend to open.
const URL: &str = "https://example.com/probe";
/// The key under which a run is stored: `run/<tag>`.
const RUN_PREFIX: &str = "run/";
/// How many imports the world has: the `selftest`'s denominator.
const IMPORT_COUNT: usize = 27;
/// A session id of the right shape for the `session` argument.
const SESSION: &str = "00000000-0000-4000-8000-000000000000";
/// What the tab asks of the terminal that shows it: mouse reporting (`CSI ? 1000 h`) in the SGR encoding
/// (`CSI ? 1006 h`).
const MOUSE_ON: &str = "\x1b[?1000h\x1b[?1006h";

/// What the poll knows of one command.
#[derive(Default)]
struct PollSlot {
    /// How the command ended, once it did: `exit <code>`, `signal`, `timeout`, or `error <why>`.
    answer: Option<String>,
}

/// A served tab, as the host lists it.
struct Tab {
    id: String,
    cols: usize,
    rows: usize,
}

/// What one served tab holds: what was typed into it and what was drawn in it last.
#[derive(Default)]
struct View {
    /// The command line being typed after `:`, if any.
    line: Option<String>,
    /// The printable keys typed outside a command line, the last few.
    keys: String,
    inputs: u32,
    help: bool,
    clicked_row: Option<usize>,
    last_frame: Vec<u8>,
}

/// The one thing the guest remembers between calls. A guest instance is single-threaded, and the host
/// serializes calls, so it needs no lock; a new instance (after an upgrade) starts empty and re-adopts.
#[derive(Default)]
struct Probe {
    repos: String,
    worktrees: String,
    home: String,
    poll: [PollSlot; 3],
    tab: Option<Tab>,
    last_pane: Option<String>,
    /// What the tab being served right now holds; the others' are kept in `views`, by tab id.
    view: View,
    views: HashMap<String, View>,
    last_summary: (String, String),
    /// The `selftest`'s report, shown as the summary until the next `refresh`.
    selftest: Option<(String, String)>,
    /// What the last `proc`, `pane`, `key` or `send` line did: `<cmd> <tag>: <outcome>`.
    last: Option<String>,
}

thread_local! {
    static PROBE: RefCell<Probe> = RefCell::new(Probe::default());
}

/// @return The key a command line names: `1` to `9` (or `digit-1` ...) and `escape`.
fn pane_key_named(name: &str) -> Option<PaneKeyName> {
    Some(match name.strip_prefix("digit-").unwrap_or(name) {
        "1" => PaneKeyName::Digit1,
        "2" => PaneKeyName::Digit2,
        "3" => PaneKeyName::Digit3,
        "4" => PaneKeyName::Digit4,
        "5" => PaneKeyName::Digit5,
        "6" => PaneKeyName::Digit6,
        "7" => PaneKeyName::Digit7,
        "8" => PaneKeyName::Digit8,
        "9" => PaneKeyName::Digit9,
        "escape" => PaneKeyName::Escape,
        _ => return None,
    })
}

/// @return `Ok` as "ok", an error as its name.
fn outcome<T>(result: &Result<T, HostError>) -> String {
    match result {
        Ok(_) => "ok".to_string(),
        Err(error) => error.name().to_string(),
    }
}

fn first_path(info: &HostInfo, label: &str) -> String {
    info.roots
        .iter()
        .find(|root| root.label == label)
        .and_then(|root| root.paths.first().cloned())
        .unwrap_or_default()
}

fn truncated(text: &str, width: usize) -> String {
    text.chars().take(width).collect()
}

/// Collects the arguments of a command line: every token that has an `=` is `name=value`, split at its first
/// `=`; every token without one is dropped, wherever it stands.
fn arguments(tokens: &[&str]) -> Vec<(String, String)> {
    tokens
        .iter()
        .filter_map(|token| token.split_once('='))
        .map(|(name, value)| (name.to_string(), value.to_string()))
        .collect()
}

impl Probe {
    fn load(&mut self, info: &HostInfo) {
        self.repos = first_path(info, "repos");
        self.worktrees = first_path(info, "worktrees");
        self.home = info.home.clone();
        host::log(LogLevel::Info, "daemon-probe loaded");
        self.collect();
        self.adopt();
        self.start_poll();
        self.tick();
    }

    fn update(&mut self, hint: Hint) {
        match hint {
            Hint::Wake | Hint::Tabs => {}
            Hint::Procs => self.collect(),
            Hint::Panes => self.adopt(),
            Hint::Actions => self.take_actions(),
        }
        self.tick();
    }

    /// Picks up the processes that finished: a poll command's answer is kept, any other's result is stored
    /// under `run/<tag>`. Each is released once it is kept.
    fn collect(&mut self) {
        let Ok(processes) = host::procs() else { return };
        for process in processes {
            let ProcState::Finished(result) = &process.state else {
                continue;
            };
            let answer = match result.completion {
                host::Completion::Exited => format!("exit {}", result.exit_code.unwrap_or(-1)),
                host::Completion::Signalled => "signal".to_string(),
                host::Completion::TimedOut => "timeout".to_string(),
            };
            let slot = POLL_COMMANDS
                .iter()
                .position(|name| process.tag == format!("poll-{name}"));
            let kept = match slot {
                Some(index) => {
                    self.poll[index].answer = Some(answer);
                    true
                }
                None => host::store_set(
                    &format!("{RUN_PREFIX}{}", process.tag),
                    format!("proc:{}:{answer}", process.command).as_bytes(),
                )
                .is_ok(),
            };
            // A result that could not be kept stays listed, and is picked up by a later callback.
            if kept {
                let _ = host::proc_release(process.handle);
            }
        }
    }

    /// Starts the poll commands that have neither an answer nor a process.
    fn start_poll(&mut self) {
        let listed = host::procs().unwrap_or_default();
        for (index, name) in POLL_COMMANDS.iter().enumerate() {
            let tag = format!("poll-{name}");
            if self.poll[index].answer.is_some() || listed.iter().any(|process| process.tag == tag)
            {
                continue;
            }
            if let Err(error) = host::proc_start(name, &[], &self.repos, &tag) {
                self.poll[index].answer = Some(format!("error {}", error.name()));
            }
        }
    }

    /// Records every tagged pane that has no stored run, under `run/<tag>`.
    fn adopt(&mut self) {
        let Ok(panes) = host::panes() else { return };
        for pane in panes {
            self.last_pane = Some(pane.pane.clone());
            if pane.tag.is_empty() {
                continue;
            }
            let key = format!("{RUN_PREFIX}{}", pane.tag);
            if matches!(host::store_get(&key), Ok(None)) {
                let _ = host::store_set(&key, format!("pane:{}", pane.pane).as_bytes());
            }
        }
    }

    fn take_actions(&mut self) {
        let Ok(actions) = host::actions_take() else {
            return;
        };
        for action in actions {
            match action.id.as_str() {
                "open" => {
                    let _ = host::tab_open(SCHEME, action.origin);
                }
                "refresh" => {
                    self.selftest = None;
                    for slot in &mut self.poll {
                        slot.answer = None;
                    }
                    self.collect();
                    self.start_poll();
                }
                "selftest" => self.run_selftest(action.origin),
                other => host::log(LogLevel::Warn, &format!("unknown action {other}")),
            }
        }
    }

    /// Looks every served tab up, handles what was typed into each, and repaints each whose picture changed.
    /// While a tab is handled it is `self.tab`; afterwards `self.tab` is the first one listed.
    fn tick(&mut self) {
        let listed: Vec<Tab> = host::tabs()
            .map(|tabs| {
                tabs.into_iter()
                    .filter(|tab| tab.scheme == SCHEME)
                    .map(|tab| Tab {
                        id: tab.tab,
                        cols: tab.cols as usize,
                        rows: tab.rows as usize,
                    })
                    .collect()
            })
            .unwrap_or_default();
        // A tab that closed takes its picture with it; a new one starts blank.
        self.views
            .retain(|id, _| listed.iter().any(|tab| &tab.id == id));
        let first = listed.first().map(|tab| Tab {
            id: tab.id.clone(),
            cols: tab.cols,
            rows: tab.rows,
        });
        for tab in listed {
            let id = tab.id.clone();
            self.view = self.views.remove(&id).unwrap_or_default();
            self.tab = Some(tab);
            if let Ok(bytes) = host::tab_read(&id) {
                self.handle_input(&bytes);
            }
            self.draw(&id);
            self.views.insert(id, std::mem::take(&mut self.view));
        }
        self.tab = first;
        self.publish();
    }

    fn handle_input(&mut self, bytes: &[u8]) {
        let mut index = 0;
        while index < bytes.len() {
            let byte = bytes[index];
            index += 1;
            self.view.inputs += 1;
            if byte == 0x1b && bytes[index..].starts_with(b"[<") {
                let end = bytes[index..]
                    .iter()
                    .position(|&b| b == b'M' || b == b'm')
                    .map_or(bytes.len(), |at| index + at);
                let report =
                    String::from_utf8_lossy(&bytes[index + 2..end.min(bytes.len())]).to_string();
                let pressed = bytes.get(end) == Some(&b'M');
                let fields: Vec<&str> = report.split(';').collect();
                if let (true, [button, _, row]) = (pressed, fields.as_slice()) {
                    if button
                        .parse::<u32>()
                        .is_ok_and(|value| value & 0b11 == 0 && value < 32)
                    {
                        self.view.clicked_row = row.parse().ok();
                    }
                }
                index = end + 1;
                continue;
            }
            if self.view.line.is_some() {
                self.type_into_line(byte);
                continue;
            }
            match byte {
                b':' => self.view.line = Some(String::new()),
                b'r' => self.reveal(),
                b'o' => {
                    let _ = host::url_open(URL, 0);
                }
                b'?' => self.view.help = !self.view.help,
                0x20..=0x7e => {
                    self.view.keys.push(char::from(byte));
                    let excess = self.view.keys.chars().count().saturating_sub(32);
                    self.view.keys = self.view.keys.chars().skip(excess).collect();
                }
                _ => {}
            }
        }
    }

    fn type_into_line(&mut self, byte: u8) {
        match byte {
            b'\r' | b'\n' => {
                let line = self.view.line.take().unwrap_or_default();
                self.run_line(&line);
            }
            0x1b => self.view.line = None,
            0x7f | 0x08 => {
                if let Some(line) = &mut self.view.line {
                    line.pop();
                }
            }
            0x20..=0x7e => {
                if let Some(line) = &mut self.view.line {
                    line.push(char::from(byte));
                }
            }
            _ => {}
        }
    }

    /// Runs `proc <command> <tag> <cwd> [name=value ...]`, `pane <template> <cwd> <tag> [name=value ...]`,
    /// `key <tag|last> <digit-1..digit-9|1..9|escape>` or `send <tag|last> <text>`. What it did is kept as
    /// `last`, with the outcome `ok` or the host's error.
    fn run_line(&mut self, line: &str) {
        let tokens: Vec<&str> = line.split_whitespace().collect();
        let (label, outcome) = match tokens.as_slice() {
            ["proc", command, tag, cwd, rest @ ..] => (
                format!("proc {tag}"),
                outcome(&host::proc_start(command, &arguments(rest), cwd, tag)),
            ),
            ["pane", template, cwd, tag, rest @ ..] => {
                let near = self.tab.as_ref().map(|tab| tab.id.clone());
                // The run is stored only once the call has returned: a fault mid-call leaves the pane for
                // `adopt` to find by its tag.
                let result = match host::pane_open(
                    template,
                    &arguments(rest),
                    cwd,
                    tag,
                    tag,
                    near.as_deref(),
                ) {
                    Ok(pane) => {
                        let stored = host::store_set(
                            &format!("{RUN_PREFIX}{tag}"),
                            format!("pane:{pane}").as_bytes(),
                        );
                        self.last_pane = Some(pane);
                        outcome(&stored)
                    }
                    Err(error) => error.name().to_string(),
                };
                (format!("pane {tag}"), result)
            }
            ["key", target, name] => {
                let result = match (self.pane_of(target), pane_key_named(name)) {
                    (Some(pane), Some(key)) => outcome(&host::pane_key(&pane, key)),
                    (None, _) => "no such pane".to_string(),
                    (_, None) => "no such key".to_string(),
                };
                (format!("key {target}"), result)
            }
            ["send", target, text @ ..] if !text.is_empty() => {
                let result = match self.pane_of(target) {
                    Some(pane) => outcome(&host::pane_send(&pane, &text.join(" "))),
                    None => "no such pane".to_string(),
                };
                (format!("send {target}"), result)
            }
            _ => {
                host::log(LogLevel::Warn, &format!("unknown command line: {line}"));
                return;
            }
        };
        let last = format!("{label}: {outcome}");
        host::log(LogLevel::Info, &last);
        self.last = Some(last);
    }

    /// @return The id of the pane a command line names: `last` is the last one opened or adopted, any other
    ///         word is the tag of a pane the extension owns.
    fn pane_of(&self, target: &str) -> Option<String> {
        if target == "last" {
            return self.last_pane.clone();
        }
        host::panes()
            .ok()?
            .into_iter()
            .find(|pane| pane.tag == target)
            .map(|pane| pane.pane)
    }

    /// Reveals the last pane, as the window that typed the key.
    fn reveal(&self) {
        if let Some(pane) = &self.last_pane {
            let _ = host::pane_reveal(pane, 0);
        }
    }

    fn counts(&self) -> (usize, usize) {
        let runs = host::store_keys(RUN_PREFIX).map_or(0, |keys| keys.len());
        let panes = host::panes().map_or(0, |panes| panes.len());
        (runs, panes)
    }

    /// Draws the tab when the picture differs from the one drawn last.
    fn draw(&mut self, tab: &str) {
        let (cols, rows) = self
            .tab
            .as_ref()
            .map_or((40, 10), |tab| (tab.cols.max(24), tab.rows.max(6)));
        let (runs, panes) = self.counts();
        let inner = cols - 4;
        let mut body = vec![
            format!("count {}", self.view.inputs),
            format!("runs {runs} panes {panes}"),
            format!("keys {}", self.view.keys),
        ];
        if let Some(last) = &self.last {
            body.push(format!("last: {last}"));
        }
        if let Some(line) = &self.view.line {
            body.push(format!(":{line}"));
        }
        if self.view.help {
            body.push("r reveal  o open link  ? help  : command".to_string());
        }
        let title = format!(" probe {runs}/{panes} ");
        let mut frame = format!("{MOUSE_ON}\x1b[2J\x1b[H");
        let top = format!(
            "╭{}{}╮",
            title,
            "─".repeat(cols.saturating_sub(title.chars().count() + 2))
        );
        frame += &format!("\x1b[1;1H{top}");
        for row in 2..rows {
            let text = body.get(row - 2).cloned().unwrap_or_default();
            let marker = if self.view.clicked_row == Some(row) {
                '▍'
            } else {
                ' '
            };
            let cell = truncated(&text, inner);
            frame += &format!("\x1b[{row};1H│{marker}{cell:<inner$} │");
        }
        frame += &format!("\x1b[{rows};1H╰{}╯", "─".repeat(cols - 2));
        if frame.as_bytes() != self.view.last_frame.as_slice() {
            if host::tab_write(tab, frame.as_bytes()).is_ok() {
                self.view.last_frame = frame.into_bytes();
            }
        }
    }

    /// Sets the summary, when it differs from the one set last.
    fn publish(&mut self) {
        let summary = if let Some(report) = &self.selftest {
            report.clone()
        } else {
            let (runs, panes) = self.counts();
            let answered = self.poll.iter().all(|slot| slot.answer.is_some());
            if !answered && runs + panes == 0 && self.last.is_none() {
                return;
            }
            let short = format!("probe {runs}/{panes}");
            let mut detail = short.clone();
            for (name, slot) in POLL_COMMANDS.iter().zip(&self.poll) {
                detail += &format!("\n{name}: {}", slot.answer.as_deref().unwrap_or("pending"));
            }
            if let Some(last) = &self.last {
                detail += &format!("\nlast: {last}");
            }
            (short, detail)
        };
        if summary != self.last_summary && host::summary_set(&summary.0, &summary.1).is_ok() {
            self.last_summary = summary;
        }
    }

    /// Calls every import once; the outcome of each, success or error, is a line of the report.
    fn run_selftest(&mut self, origin: u32) {
        let mut lines: Vec<String> = Vec::new();
        let mut note = |name: &str, outcome: String| lines.push(format!("{name}: {outcome}"));
        let cwd = if self.worktrees.is_empty() {
            self.home.clone()
        } else {
            self.worktrees.clone()
        };

        host::log(LogLevel::Info, "selftest");
        note("log", "ok".to_string());
        host::wake(3_600_000);
        note("wake", "ok".to_string());
        let now = host::now();
        note(
            "now",
            format!("monotonic {} wall {}", now.monotonic_ms, now.wall_ms),
        );

        let started = host::proc_start("git-worktree-list", &[], &self.repos, "selftest-proc");
        note("proc-start", outcome(&started));
        let handle = started.as_ref().copied().unwrap_or(0);
        note("procs", outcome(&host::procs()));
        note(
            "proc-take",
            outcome(&host::proc_take(handle, ProcStream::Stdout, 0)),
        );
        note("proc-release", outcome(&host::proc_release(handle)));

        let key = "selftest/value";
        note("store-set", outcome(&host::store_set(key, b"1")));
        note("store-get", outcome(&host::store_get(key)));
        note("store-keys", outcome(&host::store_keys("selftest/")));
        note("store-remove", outcome(&host::store_remove(key)));

        let args = [
            ("model", "probe"),
            ("session", SESSION),
            ("settings", "{}"),
            ("prompt", "selftest"),
        ]
        .map(|(name, value)| (name.to_string(), value.to_string()));
        let opened = host::pane_open(
            "agent-plain",
            &args,
            &cwd,
            "selftest",
            "selftest-pane",
            None,
        );
        note("pane-open", outcome(&opened));
        let pane = opened.unwrap_or_default();
        note("panes", outcome(&host::panes()));
        note("pane-send", outcome(&host::pane_send(&pane, "hello")));
        note(
            "pane-key",
            outcome(&host::pane_key(&pane, PaneKeyName::Digit1)),
        );
        note("pane-reveal", outcome(&host::pane_reveal(&pane, origin)));
        note("pane-close", outcome(&host::pane_close(&pane)));

        let tab = host::tab_open(SCHEME, origin);
        note("tab-open", outcome(&tab));
        let tab = tab.unwrap_or_default();
        note("tabs", outcome(&host::tabs()));
        note("tab-write", outcome(&host::tab_write(&tab, b"")));
        note("tab-read", outcome(&host::tab_read(&tab)));
        note("tab-reveal", outcome(&host::tab_reveal(&tab, origin)));
        note("tab-close", outcome(&host::tab_close(&tab)));

        note("actions-take", outcome(&host::actions_take()));
        note("summary-set", outcome(&host::summary_set("selftest", "")));
        note(
            "file-read",
            match host::file_read("worktrees", "STATUS.md") {
                Ok(content) => format!("ok {} bytes", content.bytes.len()),
                Err(error) => error.name().to_string(),
            },
        );
        note("url-open", outcome(&host::url_open(URL, origin)));

        // The errors a guest decodes: a key outside the grammar, and a value past the size limit.
        note("store-get (bad key)", outcome(&host::store_get("Bad Key")));
        note(
            "store-set (too large)",
            outcome(&host::store_set(key, &vec![0u8; 65_537])),
        );

        let imports = lines.len() - 2;
        debug_assert_eq!(imports, IMPORT_COUNT);
        let short = format!("selftest {imports}/{IMPORT_COUNT}");
        host::log(LogLevel::Info, &short);
        self.selftest = Some((short.clone(), format!("{short}\n{}", lines.join("\n"))));
        // The self-test closed the served tab, if it opened one; the next tick looks again.
        for view in self.views.values_mut() {
            view.last_frame.clear();
        }
    }
}

struct DaemonProbe;

impl Guest for DaemonProbe {
    fn load(_config_json: String, info: HostInfo) {
        PROBE.with(|probe| probe.borrow_mut().load(&info));
    }

    fn update(ev: Hint) {
        PROBE.with(|probe| probe.borrow_mut().update(ev));
    }
}

export!(DaemonProbe);

// One copy of the manifest: the conformance corpus's own file, which the host's tests parse and render.
manifest::declare_manifest!(include_str!(
    "../../../../src/vtextension/contract/manifest-v2/valid/daemon-probe.manifest"
));
