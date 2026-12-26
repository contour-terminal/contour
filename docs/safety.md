# Closing and pasting safely

Contour asks before work is lost. Each question has a setting of its own, in `contour.yml` and in
**Settings → General → Windows**. A new configuration (`defaults_edition: native2026`) has them on; the Classic
edition, which every configuration written before 0.9.0 is, keeps what Contour did before.

## Closing

```yaml
confirm_close: running
```

| Value     | Meaning |
|-----------|---------|
| `running` | Ask while a program other than an idle shell runs in what would end, and only then. The default of `native2026`. |
| `sidebar` | The sidebar's menus always ask; Backspace on a tab, and closing a workspace, ask while a program runs; any other way of closing never asks. The default of the Classic edition. |
| `never`   | Never ask. `off`, `false` and `no` read as `never`. |

With `running` it does not matter how you close: the shortcuts, a tab's close button or a middle click on it,
the menus, the window's close button, and Quit all ask the same. There is one question for the whole action,
however many tabs it closes, and it names what still runs. Cancel is the default button.

### What counts as running

- A shell waiting at its prompt is idle, a login shell too. Jobs it runs **in the background** (`make &`) are not
  asked about.
- Anything else in front of the shell is running: an editor, a build, `ssh`, `tmux`, a shell you started inside
  your shell. So is a program a pane was started with instead of a shell.
- A pane whose program has ended has nothing to lose.

A window whose shells a [daemon](persistent-sessions.md) or tmux keeps running closes without a question, and so
does Contour when it quits: nothing ends. Closing one of their tabs or panes does end it, and asks. The daemon
tells Contour what runs in each pane; a daemon too old to say so is asked through
[shell integration](vt-extensions/osc-133-shell-integration.md), and where neither knows, Contour asks: "A
program may still be running." The same holds for a shell Contour can only see through `flatpak-spawn` or `wsl`.

Logging out, restarting and shutting down never wait for a question. Closing through `contour` on the command line
or the [control API](control-api.md) does not ask either.

## Pasting

```yaml
confirm_paste: risky
```

| Value   | Meaning |
|---------|---------|
| `risky` | Ask for a text with a line break while the program has no bracketed paste on, and for any text above 5 KiB. The default of `native2026`. |
| `large` | Ask for a clipboard text above 512 KiB. The default of the Classic edition. |
| `never` | Never ask. `off`, `false` and `no` read as `never`; `on`, `true` and `yes` as `risky`. |

A program that turns on **bracketed paste**, as current versions of bash, zsh, fish and most editors do, receives a
paste as one piece and runs nothing until you press Return. For any other, each line break is a press of Return: the
lines run as they arrive. One trailing line break is enough to run a line, so it asks too.

The question shows how the text begins, with control characters drawn as symbols (`␛` for Escape, `␉` for a tab).
What you approve is what is pasted, even if the clipboard changes meanwhile. Where lines would run, Cancel is the
default button. **Don't ask again** answers every later paste question of that session, whichever way you answered.

With `risky` the middle mouse button (`PasteSelection`) asks as well, also with `evaluate_in_shell`. With `large` it
never does.

A text above 1 MiB is refused, whatever the setting (for the middle mouse button, with `risky`).
