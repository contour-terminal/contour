# Closing and pasting safely

Contour asks before work is lost. Each question has a setting of its own, in `contour.yml` and in
**Settings → General → Windows**. A new configuration (`defaults_edition: native2026`) has them on; the Classic
edition, which every configuration written before 0.9.0 is, keeps asking when Contour did before.

## Closing: `confirm_close`

| Value     | Meaning |
|-----------|---------|
| `running` | Ask while a program other than an idle shell runs in what would end, and only then. The default of `native2026`. |
| `sidebar` | The sidebar's menus always ask; Backspace on a tab, and closing a workspace, ask while a program runs; any other way of closing never asks. The default of the Classic edition. |
| `never`   | Never ask. |

With `running`, every way of closing asks the same single question, which names what still runs: shortcuts, a
tab's close button or a middle click on it, menus, the window's close button, and Quit. Closing through
`contour` on the command line or the [control API](control-api.md) does not ask, and neither does quitting with
only the [quick terminal](quick-terminal.md) left.

- A shell waiting at its prompt is idle; its background jobs (`make &`) are not asked about. Anything in front of
  the shell runs, a shell inside the shell too (on Windows, that one is idle), and so does a program a pane was
  started with, and, with [shell integration](vt-extensions/osc-133-shell-integration.md), a function or a builtin.
  A shell started to carry out a command (`bash -c 'make; ./deploy'`) counts as idle.
- On Windows, a graphical program started from the shell is asked about too, until it ends.
- A window whose shells a [daemon](persistent-sessions.md) or tmux keeps running closes without a question: nothing
  ends. Closing one of their tabs or panes does end it, and asks. What a daemon tells can be half a second old.
- Where Contour cannot tell (a daemon's workspace the window does not show, an older daemon, tmux,
  `flatpak-spawn`, `wsl`, a profile with `ssh:`) and there is no shell integration, it asks:
  "A program may still be running."

Logging out and shutting down never wait for a question where the system announces them: macOS, Windows, and X11
with a session manager. After such an announcement, windows close without a question for one minute, even if the
logout is cancelled. **Wayland has no announcement**: a desktop that closes the windows as it logs out, as KDE
Plasma 6 does, cannot be told apart from you closing them, so a window in which a program runs asks.

## Pasting: `confirm_paste`

| Value   | Meaning |
|---------|---------|
| `risky` | Ask for a text with a line break or a control character while the program has no bracketed paste on, and for any text above 5 KiB; for the middle mouse button's paste too. The default of `native2026`. |
| `large` | Ask for a clipboard text above 512 KiB. The default of the Classic edition. |
| `never` | Never ask. |

A program that turns on **bracketed paste**, as current versions of bash, zsh, fish and most editors do, receives a
paste as one piece and runs nothing until you press Return. For any other, each line break is a press of Return,
the last one too, and a control character other than a tab is a key press.

The question shows how the text begins, with control characters drawn as symbols (`␛` for Escape, `␉` for a tab).
**Don't ask again** answers the later pastes of that session that ask for the same reason: size, control
characters, or lines that would run. After a Cancel with it, such a paste is dropped, and a short notice says so.

A single line pasted with `PasteSelection` and `evaluate_in_shell: true` runs without a question, as that is what the
binding is for. A clipboard text above 1 MiB is refused, whatever the setting.
