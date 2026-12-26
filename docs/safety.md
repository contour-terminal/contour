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
however many tabs it closes, and it names what still runs. Cancel is the default button. When only the
[quick terminal](quick-terminal.md) is left, it comes onto the screen to ask whether to quit.

### What counts as running

- A shell waiting at its prompt is idle, a login shell too. Jobs it runs **in the background** (`make &`) are not
  asked about.
- Anything else in front of the shell is running: an editor, a build, `ssh`, `tmux`, a shell you started inside
  your shell. So is a program a pane was started with instead of a shell, and a shell a pane was started with to
  carry out a command or a script (`bash -c 'make; ./deploy'`, `bash ./build.sh`).
- With [shell integration](vt-extensions/osc-133-shell-integration.md) a command the shell carries out itself, a
  function or a builtin, is running too.
- A pane whose program has ended has nothing to lose.
- On Windows there is no such thing as a program in front, so Contour goes by what the shell started. A shell
  waiting inside a shell is idle there, and a graphical program started from the shell is not asked about.

A window whose shells a [daemon](persistent-sessions.md) or tmux keeps running closes without a question, and so
does Contour when it quits: nothing ends. Closing one of their tabs or panes does end it, and asks. The daemon
tells Contour what runs in each pane; a daemon too old to say so is asked through
[shell integration](vt-extensions/osc-133-shell-integration.md), and where neither knows, Contour asks: "A
program may still be running." The same holds for a shell Contour can only see through `flatpak-spawn` or `wsl`,
and for a profile that connects with Contour's own SSH client (`ssh:`): without shell integration on the other
side, closing it asks even at an idle prompt.

What the daemon tells can be up to half a second old. A program started just before the close may be missed, and
one that just ended may still be asked about.

Closing through `contour` on the command line or the [control API](control-api.md) does not ask.

### Logging out and shutting down

On macOS, on Windows, and on Linux under X11 with a session manager, logging out, restarting and shutting down
never wait for a question: the system announces them, and Contour lets its windows close. If you then cancel the
logout, for example in another application, windows and tabs close without a question for up to one minute more.

**On Wayland there is no such announcement.** A desktop that closes the windows one by one as it logs out, as KDE
Plasma 6 does, cannot be told apart from you closing them, so a window in which a program runs asks, and the
logout waits for the answer or gives up. End the program first, answer the question, or set
`confirm_close: never`. Shells a daemon keeps running are not affected.

### What changed for the Classic edition

`sidebar` keeps when Contour asks, but what counts as running is decided better than before, which shows for
Backspace on a tab and for closing a workspace:

- a shell of the same name inside your shell (`bash` in `bash`) now counts as running, and so do a program a tab
  was started with (`contour vim`) and a shell carrying out a script, which passed for idle before;
- a pane of a daemon in which only an idle shell waits is no longer asked about.

## Pasting

```yaml
confirm_paste: risky
```

| Value   | Meaning |
|---------|---------|
| `risky` | Ask for a text with a line break or a control character while the program has no bracketed paste on, and for any text above 5 KiB. The default of `native2026`. |
| `large` | Ask for a clipboard text above 512 KiB. The default of the Classic edition. |
| `never` | Never ask. `off`, `false` and `no` read as `never`; `on`, `true` and `yes` as `risky`. |

A program that turns on **bracketed paste**, as current versions of bash, zsh, fish and most editors do, receives a
paste as one piece and runs nothing until you press Return. For any other, each line break is a press of Return: the
lines run as they arrive. One trailing line break is enough to run a line, so it asks too. So does a control
character other than a tab, which such a program takes for a key press: Ctrl+O, for one, runs a line in bash.

The question shows how the text begins, with control characters drawn as symbols (`␛` for Escape, `␉` for a tab).
What you approve is what is pasted, even if the clipboard changes meanwhile. If the program turned bracketed paste
off while a question about the size was open, so that lines would now run, Contour asks about that before it pastes.
Where lines would run, or control characters would act as keys, Cancel is the default button.

**Don't ask again** answers the later paste questions of that session that are asked for the same reason: size,
control characters, or lines that would run. Allowing large texts does not allow lines to run. After a Cancel with
**Don't ask again** such a paste is dropped, and a short notice says so; a new tab asks again.

With `risky` the middle mouse button (`PasteSelection`) asks as well, also with `evaluate_in_shell`. With `large` it
never does. A single line pasted with `evaluate_in_shell: true` runs at once without a question, as running it is
what that binding is for.

For the Classic edition, `large` asks when Contour did before, with two differences: the question draws control
characters as symbols, and a paste dropped by an earlier **Don't ask again** is announced.

A text above 1 MiB is refused, whatever the setting (for the middle mouse button, with `risky`).
