# The native chrome

This page is for maintainers who change the application's own chrome: the title band, the tab well,
pane cards, menus, dialogs, the Settings window and the small overlays around the grid. It records the
design rules the chrome is built to and where each one lives in the tree, so a change can respect them
without rediscovering them. The code wins over this page; where they disagree, fix the page.

## Purpose and principles

The chrome looks native on each platform and is still one component tree. macOS came first, then
Windows 11, then **one** Linux design that serves every desktop; there is no GNOME-specific or
KDE-specific variant. A fourth look, the Terminal (TUI) style, is a first-class row of the same
components, not an afterthought.

1. **The chrome is data-driven.** Every extent, radius, colour role, type size, duration and glyph comes
   from a token row (`src/contour/config/UiStyle.hpp`, `src/contour/config/ChromeTokenGroups.hpp`) or
   from the terminal's colour scheme. QML interprets tokens and holds no literals. Three lint gates
   enforce this: `scripts/check-qml-colors.py` (no hex colours, no all-literal `Qt.rgba`),
   `scripts/check-qml-sizes.py` (no numeric size literals, with a shrinking baseline in
   `scripts/qml-size-literal-baseline.txt`) and `scripts/check-qml-fonts.py` (no font family names: a
   fixed-pitch face is `chromeStyle.type.monospace`, the platform's fixed font). All run under
   `ctest -L lint`.
2. **There is one component tree.** Platforms differ through token rows plus a handful of layout
   switches (`LayoutTokens`: caption buttons, tab shape, header-bar arrangement, profile dropdown,
   Settings layout, and a few more). There are no per-platform QML forks. A visual change lands in the
   Terminal row in the same change, not later.
   Workspace controls share behaviour, order and placement on every row: sidebar toggle, New tab,
   New workspace and Filter form one group in the title band, after the OS window controls. When the
   band is hidden, the same group moves into the sidebar header. Hiding the sidebar leaves its toggle
   in place. Icons, spacing and surfaces follow the native row; native styling does not split the group
   between the title band, sidebar and footer. Other tab buttons yield while this group is shown.
3. **Pure decisions are headless.** Which badge wins, whether a pane shows a header, which menu rows
   exist, where the find bar goes, how a status segment collapses: each is a dependency-free header
   under `src/contour/window/`, `src/contour/command/`, `src/contour/session/` or `src/vtbackend/`,
   with Catch2 tables. QML renders the answer and decides nothing.
4. **The OS is reached through interfaces.** Everything that asks the OS lives behind an interface in
   `src/contour/platform/` with a null implementation and a test double, injected at construction.
5. **Nothing is drawn over non-blank cells.** Badges, chips, toasts, banners, link pills and block
   chips go into chrome bands, pane headers, gutters or blank cells only. The one exception is the
   hint labels, which by definition sit over the first cells of the match they label.
6. **Glass and material are chrome only**, never behind terminal text. The chrome's light or dark
   appearance follows the terminal background (`theme: terminal`, the default; the luminance
   threshold is in `colorSchemeOfBackground`), unless the configuration carries a dual light/dark
   colour scheme, in which case it follows the OS.
7. **Existing users keep their look.** New defaults sit behind `DefaultsEdition`
   (`src/contour/config/DefaultsEdition.hpp`), see below.
8. **Contrast is a rule, not a taste.** Chrome text must reach 4.5:1 against what it sits on
   (`MinimumTextContrast`), marks such as dots and status glyphs 3:1 (`MinimumMarkContrast`). The
   built-in `contour-dark` and `contour-light` schemes keep every colour except black and white at
   4.5:1 against their background, bright black on dark at 5.0. The OS selected-row colour pair is
   exempt only while it already reads: `legibleHighlight` in `src/contour/config/HighlightPair.hpp`
   keeps the OS hue and swaps the text to white or black when the pair falls under 4.5:1. This is the
   Breeze fallback: KDE's default `#3DAEE9` under white reads about 2.5:1, under black 8.6:1, so the
   text flips and the fill stays.

Other fixed rules of the look:

- Status colours are semantic. "Running" and "working" use the accent, never yellow or green; yellow
  means search. In the Terminal row, yellow appears as a glyph only, never as a fill.
- Tabs live in the title band. Settings is a separate window (`Cmd+,` / `Ctrl+,`), never a tab.
- A single pane runs edge to edge with no focus frame. Pane cards with headers appear only once a tab is
  split, and focus is shown by dimming the others, not by an outline (except under increased contrast).
- Shortcuts render per platform: modifier glyphs on macOS, `Ctrl+Shift+P` elsewhere
  (`src/contour/command/Shortcut.hpp`).
- Command blocks never draw UI over non-blank cells.

## Architecture: rows, token groups and styles

### UiStyle, ChromeStyle and the token table

`UiStyle` is what the user asks for (`ui_style: native | terminal`). `resolveChromeStyle(UiStyle,
HostPlatform)` turns it into a `ChromeStyle`, the row the chrome is actually painted with:

| Row | Where it applies |
|---|---|
| `MacOS` | native on macOS |
| `Fluent` | native on Windows |
| `ContourLinux` | native on KDE Plasma and every other host |
| `Terminal` | `ui_style: terminal`, on every OS |

Enumerator order is the row order of the table. Two tables are indexed by it:

- `UiStyleTokenTable` in `UiStyle.hpp`, the older `UiStyleTokens` (units, corner radius, border width,
  popup shadow and scrim, tab metrics, glyph vocabulary, `quickControlsStyle`).
- `ChromeTokenRows` in `ChromeTokenGroups.hpp`, one `ChromeTokenRow` per style, composed of groups:
  `size`, `space`, `radii`, `type`, `motion`, `elevation`, `material`, `contrast`, `tui`, `layout`,
  `tint`, `colors` (a `ChromeColorSource` per `ChromeColorRole`), `statusInk`, `dim`, `minimal`,
  `blockChips` and `settings`.

Both carry a `static_assert` that every `ChromeStyle` has exactly one row, so a sixth row is one table
edit: add the enumerator, add a row to each table, and the compiler names whatever else is missing. The
exception is the Qt Quick Controls half, below.

Rules for token groups:

- A group is added by the first change that consumes it, never ahead of need. Component extents quoted
  in a design are named tokens (`size.toast`, `size.palette`, `space.blockGutter`, ...), so the
  size-literal gate never has to flag them.
- Enums used by tokens have an explicit underlying type and put the default at zero.
- A colour is a *source*, not a value: an OS palette slot, a scheme slot, a derivation. The chrome
  resolves it against the active scheme at provider-build time (`chromeSchemeColorsOf`), so a scheme
  change recolours the chrome without touching QML.
- Counted-in-cells extents (`LengthUnit::Cell`) are how the Terminal row snaps to the grid. Never
  mix a pixel literal into a cell row.

### Resolution and the provider

`resolveChromeTokens(style, accessibilityPreferences, density, materialSupport)` applies, in order:
the Minimal density sub-row, Reduce Motion (durations collapse to a short cross-fade, travel to zero),
Reduce Transparency or an OS that cannot draw the material (materials become `Solid`; Windows' Mica and
Acrylic are granted only where the OS said it draws them, `isMaterialGranted`, so a macOS or Linux host
gets the Fluent band solid), and Increased
Contrast (separators double, the active pane card gets a ring, the pane dim drops). It is a pure
`constexpr` function with a test row per rule (`ChromeTokenGroups_test.cpp`).

`UiStyleProvider` (`src/contour/window/UiStyleProvider.hpp`) exposes the resolved row to QML as grouped
`Q_PROPERTY` objects (`chromeStyle.size.tab`, ...). Its properties are constant. When any input changes
(an OS accessibility or appearance change, a reload, a light/dark flip, the density) `ChromeStyleHost`
builds a **new** provider and republishes it; the old one is `deleteLater()`ed because the change often
arrives from a signal the old provider is still on the stack for. Never add change notification to
provider properties.

### The Qt Quick Controls styles

Qt resolves a Quick Controls style by name, once per process, before the first control exists. So a
row also names its style (`quickControlsStyle`) and each style needs real control files:

| Row | Controls style |
|---|---|
| `MacOS` | `Fusion`, with the chrome drawn by the shared QML |
| `Fluent` | `FluentWinUI3` |
| `ContourLinux` | `src/contour/styles/ContourLinux/` |
| `Terminal` | `src/contour/styles/ContourTui/` |

The two first-party modules are built the same way (`src/contour/CMakeLists.txt`) and must implement
the same set of controls; their `*_test.cpp` (`ContourTuiStyle_test.cpp`, `ContourLinuxStyle_test.cpp`)
load every control. A change of `ui_style` takes effect on the next start for this reason.

The hand-drawn chrome in `src/contour/qml/` never learns which style is active.

### Config and defaults

Config keys you will touch: `ui_style`, `chrome_density` (`comfortable | minimal`), `theme`
(`terminal` follows the background), `show_title_bar`, `defaults_edition`, `scrollbar.mode` and the
window-control style (`src/contour/config/WindowControlStyle.hpp`).

`tab_style` is the one place a user's configuration reaches into a row's look rather than choosing
between rows. It is laid over the row by `config::resolveTabStyle` (`src/contour/config/TabStyle.hpp`)
and published as `chromeStyle.tabStyle`, so `TabItem.qml` reads the result and never the section: a
key left at `auto` is the row's own value.

- `shape` is a *look*, not a layout: the row still owns the strip (`layout.tabShape`, the band rules,
  the heights), and a look only changes how each tab is drawn inside it. A look is one row of
  `TabLookTraitRows` (corners, seat, what marks the active tab); the tab reads those traits and never
  the look's name, so a new look is a new row. The Terminal row counts in cells and takes no look.
- `spacing` is the gap between tabs of a strip that is not a well of pills, whose gap is the well's.
  With a gap, the line between two tabs is not drawn.
- `material` is the one key that changes the row rather than the tabs: `config::bandMaterialFor` lays
  it over `material.titleBand` inside `resolveChromeTokens`, before the accessibility steps, so Reduced
  transparency and an OS without the material still end in Solid. Its values (`solid`, `frosted`,
  `glass`) name what the user sees, not a platform's material: `BandMaterialGrants` says which
  `Material` each row grants a wish with, and a row with no grant keeps its own. Windows grants Mica
  and Acrylic (a `TitleBandSurfaceRows` row that asks DWM for `BackdropKind::TabbedGlass`). macOS
  and KDE Plasma grant `Frost` and `Glass`: `BandBackdrop::Blurred`, under the band alone, painted
  over with a translucent tint (`BandFill::FrostTint`, `GlassTint`). On macOS the blur is a view of
  ours behind the Qt content view (`CocoaTitleBandMaterial.mm`), Liquid Glass on macOS 26 -- never
  AppKit's title-bar material, which takes the band's clicks (F13). On Linux it is
  `KWinTitleBandMaterial`, a material that needs a compositor rather than an OS title bar
  (`BandMaterialHost::Compositor`); it reports itself unsupported where nothing blurs (a Wayland
  compositor without `org_kde_kwin_blur`, an X11 window manager other than KWin), and the window
  then paints the solid band. Its blur shares the window's one blur object with `background.blur`
  (`BlurBehind.cpp` keeps both wishes per window).
- `tab_color_mode` decides whether a tab's own colour is its fill (the default, which then wins over
  `active_fill` and `inactive_fill`), a tint over the styled fill, or only its indicator line.

The row's default for the line between two joined tabs is `contrast.tabSeparatorPercent`, apart from
`separatorPercent` because over the band that line is all that separates two tabs. Where it is drawn
is a defaults-edition choice (`EditionDefaults::tabSeparators`): `Classic` keeps the old line after
every tab at rest at `separatorPercent`; `Native2026` draws it only where two tabs at rest meet, at
`tabSeparatorPercent`.

`tab_style.preset` names a look that sets several keys at once. Each preset is one row of
`TabPresetRows`. `withTabPreset` lays it under the section before anything reads it (at
`resolvedChromeTokens` and in the chrome inputs): a key still at its default takes the preset's value,
and a key the user set wins. "At its default" rather than "absent", because a generated file writes every
key. `withTabPreset` lists the members a row may set; the preset test fails for a row that sets one the
list misses.

The tabs, beyond the section:

- **Icons.** A profile's `tab_icon` (`auto`, `none`, or an image path) becomes a `TabIcon` through the pure
  `window::tabIconOf` (`TabIcon.hpp`). `auto` takes the initial of the program in front of the shell
  (`runningProgramOf`). `WindowController` publishes it as `IconRole`, a `{ kind, text }` map
  (`tabIconVariant`), and `TabIconMark.qml` draws it in the strip and on the sidebar's tab rows. The
  square's paint is `window::tabMarkPaint` (`TabMarkPaint.hpp`, through `UiStyleProvider::tabMarkPaint`): a
  coloured tab's colour or the active tab's accent, shaded away from the tab it would vanish into
  (`config::legibleShadeOn` at mark contrast); every other tab's square is quiet, the dimmed label ink at a
  third of its own alpha, so it recedes behind the label instead of standing as a solid black or white
  block. `tab_icon` is the one profile key that is not inherited
  from the default profile: `loadProfileBody` resets it to `auto` before reading the profile's own value,
  because an icon copied into every profile identifies none of them.
- **Overflow.** Below the minimum width the pills keep their labels at the minimum and the well scrolls
  (`window::layoutTabWell`, `TabWellLayout.hpp`), as wide as the whole pills it shows; icon-only pills are
  left for a well too narrow for even one labelled pill. Every strip that scrolls -- the well, the Flat and
  Joined strips -- shows whole tabs only: `window::wholeTabWindow` (`TabStripWindow.hpp`) narrows the clip
  past a tab its edge would cut, and names the sides tabs lie beyond, where the strip shades its edge
  (`tabOverflowBefore`, `tabOverflowAfter`). The wheel over the strip and the keyboard reach the rest.
- **Motion.** The strip's `ListView` fades a new tab in and slides the tabs beside one opened or closed
  (`add`, `displaced`, `moveDisplaced`). The active tab's indicator is one line for the strip
  (`tabSlidingIndicator`), which slides to the tab made active; a tab draws its own line only where the
  strip's does not stand (`lineOnStrip`). Every displacement also animates opacity and scale back to 1.
  A tab displaced while its `add` transition runs (opened, then the tab before it closed) otherwise keeps
  the opacity and scale that transition had reached: transparent under Reduce Motion, 92% wide under full
  motion. This is Qt's "handling interrupted animations"; the sidebar's rows follow the same rule.
- **Hover details.** The tab's tooltip, and the sidebar's hover card for a tab or pane the window holds,
  add what runs in the pane and how its last command ended. `session::tabHoverFactsOf` reads them from
  the command-block records, falling back to the foreground process name without shell integration.
- **The sidebar's rows of tabs the window holds** find their session through the directory tab's pane
  keys (`WindowController::sessionForDirectoryTab`), since a daemon's tab ids are its own. Rows of other
  workspaces and daemons show neither icon nor hover lines: the directory carries no profile or
  program for them.

The activity badges (unseen output, a bell, a finished command) predate this section and are unchanged,
except for what counts as output. `vtbackend::Terminal::mainDisplayOutputCount()` counts the runs of text
and C0 controls the parser writes to the main display. The in-process session (`screenUpdated`) and the
daemon's summary mark (`NativeSession::noteActivity`) raise the unseen-output mark only when it moved,
so a program that only rewrites the host-writable status line marks nothing.

`DefaultsEdition { Classic = 0, Native2026 }` exists because a configuration that sets only
`profiles.main.font` would otherwise inherit every new default. A fresh install is `Native2026` by
virtue of the generated file carrying `defaults_edition: native2026`. A file that sets nothing is
`Classic`. The edition is read by a pre-scan (`settings.yml` wins over `contour.yml`) because `Config`
and the seed `TerminalProfile` are constructed before the YAML is parsed. Classic users get a one-time
offer (`NewDefaultsOffer.hpp`, `window/NewDefaultsNotice.hpp`): Use New writes `native2026` through the
Settings session, Keep Mine remembers the dismissal. Every default lives in one table per edition, not
in scattered `if`s.

Until 0.9.0 ships, `Native2026` is in no release and may be changed in place; afterwards a new default takes
a new edition. Three values were changed that way:

- **The sidebar starts hidden** (`sidebar.visible: false`), after the redesign first showed it. A first
  window with one shell needs no list of workspaces, and one key opens it (`ToggleSidebar`: `⌘\`,
  `Ctrl+Shift+B`). `GuiStateStore` remembers the choice, which wins over the default. `tab_placement` stays
  `sidebar`: the title band holds the tabs while the sidebar is hidden, and they move into it when it opens.
- **The first window has 120 × 30 cells**, not 100 × 30, as in Windows Terminal and macOS Terminal. That fits a
  1366 × 768 screen only without the sidebar's 240 px (`WindowGeometry.firstWindowFitsASmallLaptop`).
- **`live_config` is on**, see [Reloading a saved configuration](#reloading-a-saved-configuration).

## The window chrome model

### Title band and tab well

The top of every window is one band (`TitleBar.qml`, `TabStrip.qml`, `TabItem.qml`) whose arrangement
is decided by pure code: `window/TitleBandLayout.hpp` (which frame, window mode, tab-strip gate and bar
edge combine to which layout), `window/HeaderBarLayout.hpp` (items, menus and slots of the Linux header
bar), `window/TabWellLayout.hpp` and `window/TitleBandGeometry.hpp`. Keep the keying of those tables
`(shape-or-any, frame, gate-or-any, position)`: new cases are new rows.

- **Tabs** are pills in a well; the badge slot is resolved by `window/TabBadge.hpp` with the fixed
  priority Blocked > Error > Working > Done > Output. OSC 7501 program status, the unseen-output dot and
  the finished-command badge share that one slot.
- **Location chip** (`WorkspaceChip.qml`, `window/LocationChip.hpp`, `window/HostChipState.hpp`): the one band
  chip that names the daemon and the workspace, `daemon › workspace ▾`, with the daemon's state (Connected,
  Reconnecting, Disconnected) as a dot, a glyph on the Terminal row, and words while there is room. A remote
  daemon that is connected shows a dot, a local one none. `LocationChipModel` (`window/LocationChipModel.hpp`)
  is the chip's whole surface for QML, built from the window's domain state (`LocationChipInputs`); the window
  and the test doubles only supply inputs. Which band shows the chip (`chip.place`, from the window's band,
  `DaemonHostingPolicies` and the sidebar) and how it shortens are pure decisions in `LocationChip.hpp`: the state text goes first, then the daemon name is
  elided, then the daemon shrinks to its dot, and last the workspace is elided to
  `LocationChipWorkspaceFloor` (6) cells of whole grapheme clusters and `…` (`LocationChipFit`). The chip
  gives way before the tabs do: `allocateBand()` (`window/BandAllocation.hpp`) shares the band's room, and
  the chip's room is what is left after the labelled tab-well minimum (`BandYieldOrder`), so with many tabs it
  sits at its last step. `bandMinimumWidth()`
  (`window/TitleBandGeometry.hpp`) keeps the window from being narrower than that last step plus the band's
  other parts and one icon-only tab (`iconOnlyTabWellMinimum()`). Only a window with a daemon
  (`DaemonHosting::Daemon`) shows the daemon part; a tmux window (`OtherHost`) keeps its workspace-only
  chrome. With the sidebar shown the band has no chip; `WorkspaceChip.qml` in its `daemonOnly` mode heads
  the sidebar instead. A click, Space or Return opens the switcher below it (`SwitcherOrigin::Chip`); the tooltip
  is "Switch workspace or daemon" with the `ShowSwitcher` chord (⇧⌘R, Ctrl+Shift+R), and Escape closes the popup.
  The daemon drift chip lives in the band's trailing area, never over the cells.
- **Notices**: `window/NoticeModel.hpp` queues `Toast` (a transient pill) and `Banner` (a band below the
  title band that pushes the content down once). Config reload errors, "Copied N lines" and restore
  summaries all arrive here. A toast sits in the content below the band and any banner, never on the band
  (`window/ToastPlacement.hpp`), with the popovers' edge. Toasts persist while hovered and are announced
  politely through `platform/Announcer.hpp`.
- **Dialogs** are `KitDialog.qml`, an in-scene sheet-styled `Dialog` (a Quick Controls `Dialog` never
  becomes an NSWindow sheet, so it is styled as one), on the palette's surface with `radii.popover` and
  `elevation.e3`. Placement is a token (`layout.dialog`), and so is where the default button stands
  (`layout.dialogDefault`: trailing on macOS, GNOME and Terminal, leading on Windows). Every dialog, banner,
  card and flyout button is `KitButton.qml`: secondary on the control fill, primary filled in its status
  role under the one on-accent ink (`config::onAccentPairOf`: white on the accent, shaded just enough to
  read at 4.5:1; black only on a hue too light for white). A fill takes its role's light-appearance hue
  in either appearance, so a destructive default does not flip its ink with the appearance; the macOS row's
  emphasized selection (palette, Settings and sidebar) is the same pair over the platform accent.
- **Menus** are data: `command/MenuTree.hpp`, `command/ContextMenu.hpp`, `command/TabMenus.hpp`,
  `command/MenuBarTable.hpp`, `command/BlockMenu.hpp`. `layout.menu` picks the presenter:
  `Native` realises the tree as a `QMenu` (an NSMenu on macOS), `InScene` uses the QML menus. The
  `QMenu` realisation is only exercised by display tests; the tree builder is unit tested.
- **Command palette** (`CommandPalette.qml`, `command/CommandPaletteTree.hpp`): rows grouped by category,
  parameterised actions collapse to one drill-in row. A picker row under a pointer that moved (the
  switcher's) takes `paletteHoverFill`, the kit's faintest fill: lighter than the selection on every native
  row, as libadwaita's hover is, and none on the Terminal row, where the selection alone moves.
- **No title bar and full screen**: with `show_title_bar: true` the server frame is used and the tabs sit
  in a strip below it; in full screen the band reveals when the pointer reaches the top edge.

### Panes, densities and cards

There are two densities, Comfortable and Minimal. `chrome_density` selects the `minimal` sub-row, which
`resolveChromeTokens` copies over the pane extents, so a density change rebuilds the provider.

- `PaneNode.qml` draws splits; the visual gap is `space.paneGap` and the grab area `space.splitHit`
  is a transparent item that overlaps the cards and never changes layout. The window-size solver reads the
  same gap, so the two cannot drift (`vtworkspace::DefaultPaneGap`).
- `window/PaneHeaderPolicy.hpp` decides, from density, held modifier, pointer, focus, pane count and size,
  whether a header shows its name, name and working directory, or nothing, and whether its actions show.
  An inline header that would leave less than one cell row of content hides.
- Per-pane data (`displayWorkingDirectory`, `foregroundProcessName`, `programStatus`) is exposed by
  `session/PaneProxy.hpp`. Process-name polling runs only while a header is visible.
- A reconnecting pane dims by the dim token and shows a static toast pill. A disconnected or exited pane
  gets `ExitedFooter.qml` in its bottom chrome, never over the cells.
- The Terminal row draws everything in cells: one-row headers, `|` and `-` cell lines for splits, inactive
  panes at reduced opacity, a hard one-cell shadow, menus in-scene on every OS, the find bar in the pane
  header row, and `ui_font_family` / `ui_font_size` applying to the chrome font.

### Window controls and frame

Window controls are chosen by `WindowControlStyle` (Auto matches the host) and only drawn while the
window is frameless. On macOS AppKit's real traffic lights are kept; the Terminal row snaps them to the
first cells of the bar row. Windows draws 46-wide caption buttons with Segoe Fluent glyphs. Linux uses
client-side decorations by default with a 46 high header bar; the button order follows the desktop's
layout. With `show_title_bar: true` the server draws the frame and only the window buttons move out of
the tab row. The Terminal row on Linux and Windows draws coloured cell dots from the scheme.

## Platform integration seams

Every seam has the same shape: a **decision** that is pure and tested everywhere, and an **adapter** that
asks the OS, behind an interface with a null implementation. The adapters that cannot run on CI are
thin; the decision is never inside them. Look in `src/contour/platform/`:

| Concern | Interface | Notes |
|---|---|---|
| Reduce motion, transparency, contrast | `IAccessibilityPreferenceSource` | Cocoa, Windows and portal backends |
| Accent colour, corner radius, button layout | `IPlatformAppearance` | the Linux backend reads the XDG Settings portal; fallback accent `#3584E4` |
| Title band material | `ITitleBandMaterial` | null implementation and a Solid fallback |
| Global hotkey | `IGlobalHotkey` | Carbon hot key, `RegisterHotKey`, GlobalShortcuts portal |
| Secure input | `ISecureInput` | `EnableSecureEventInput` on macOS |
| Shell rc editing | `IShellRcEditor` | shows the line before it appends it |
| Notifications | `IUserNotificationCenter`, `Notifier` | decision vs adapter: `NotificationRouter` vs `FreeDesktopNotifier` |
| Dock, taskbar, launcher counts | `TaskbarProgressSink` and friends | the tally is pure (`window/TaskbarAttentionTally.hpp`) |

Platform notes that are easy to get wrong:

- **macOS.** The window keeps the full-size content view. As shipped the title band is the client's own
  tint over a compact toolbar (`Solid`): with AppKit's transparent title bar the `NSTitlebarView` took
  the band's clicks. `tab_style.material: frosted` puts the title bar's material in an
  `NSVisualEffectView` of ours behind the Qt content, and `glass` draws each tab as Liquid Glass
  (macOS 26) in one `NSGlassEffectContainerView` behind it; neither is ever AppKit's own title-bar
  material. `nativeControlsInset()` stays the horizontal inset for the traffic lights; the band's
  height comes from the safe area. Alpha-capable surfaces can clear `hasShadow`, so it is re-asserted
  after the frame is applied. On macOS `QWindow::setBaseSize` hard-resizes the `NSWindow`, and the
  OpenGL RHI backend maps a window that never composites; both are avoided in the code and must stay so.
  The application menu bar is built from `command/MenuBarTable.hpp` once per app and rebuilt on reload.
- **Windows 11.** Mica through `DWMWA_SYSTEMBACKDROP_TYPE = DWMSBT_TABBEDWINDOW` with the frame extended
  into the client area on an alpha-capable surface; the band is `Solid` when that fails or under
  Reduce Transparency. `background.blur` turns the whole window Acrylic and replaces Mica. Snap Layouts
  need the maximise button to answer `WM_NCHITTEST` with `HTMAXBUTTON`, plus the non-client mouse
  messages to drive the QML button's hover; all of it sits in the hit-test table
  (`platform/CaptionHitTest.hpp`) so it is testable off Windows. Menus stay **in-scene** on Windows: a
  native menu is an `HMENU`, which draws no swatch row, ignores the terminal scheme the chrome follows
  and has no supported dark mode. A Windows contrast theme overrides `theme: terminal`. The Settings
  window keeps the system title bar with Mica. The caption, Mica and Settings objects check the platform
  when called, not at construction, because construction runs before `QApplication` exists.
- **Linux.** One design for all desktops. Accent and light/dark come from the XDG Settings portal through
  `PortalCall`; the button layout comes from the first source that answers (GNOME's
  `button-layout`, KWin's `ButtonsOnLeft`/`ButtonsOnRight`, else close on the right). Window shadows are
  drawn client-side per windowing system (`X11WindowShadow`, `WaylandWindowShadow`) using Breeze's own
  parameters so a Contour window and a Breeze one cast the same shadow. Selected rows use the legible
  highlight rule from the principles above. `tab_style.material: frosted | glass` is not a KDE variant
  of the design but a capability: the same band over KWin's blur where the compositor offers it
  (`KWinTitleBandMaterial`), the solid band everywhere else.

## The Settings window and its one save model

Settings is a separate `QQuickWindow`, one per application (`window/SettingsWindowHost.hpp`), opened by
`OpenConfiguration` and by the application menu, and focused if already open. Its sections (General,
Appearance, Keyboard, Shell Integration, Profiles, then an "Edit contour.yml..." entry) come from the
table in `window/SettingsSections.hpp`; a test requires every field group to appear in exactly one
section, so a new group that is not mapped fails the build's tests. Field groups are data
(`window/SettingsFields.hpp`, `profileFieldGroups`, `globalFieldDescriptors`), and the controls are the
`Kit*` components, so a new setting is a row, not a layout.

There is **one** save model:

- Every commit (a control change, leaving a field) is staged and written by a debounced save, 300 ms,
  atomically, to the side file it belongs to: `profiles/<name>.yml` for profiles, `settings.yml` for
  globals. `contour.yml` is never written.
- The controller keeps a draft of `settings.yml`, so two global changes inside one debounce both land.
- "Revert Changes" restores every side file as it was when the session first touched it, and never
  writes anything itself. Closing Settings or quitting flushes what is staged.
- A profile Contour generated in `contour.yml`, or the built-in one where the file defines none, is
  `SettingsOrigin::Generated` and editable: its first edit writes `profiles/<name>.yml`, which wins over
  `contour.yml` in every reader. One changed by hand is `MainConfig` and read-only; it offers "Duplicate to
  Edit" and "Edit in Settings", which saves it as it is to its side file.
- `config/GeneratedProfile.cpp` tells the two apart: every value the file states must be one that a single
  release generated. **Changing a default that a generated profile states, or removing such a key, takes a row
  in its `SupersededDefaults`**: the key, the old value, the last release that generated it, and the
  `defaults_edition` it was the default of (one row for each, if both change). If that release is not in
  `Release`, add it there, before `Current`. Without the row nothing breaks, but the
  profiles generated so far count as changed by hand and turn read-only. Add the old values to
  `GeneratedProfile_test.cpp` as well.
- Fallible setters return `std::expected<void, SettingsError>`, not `bool`.
- Profile pages preview against an offscreen `TerminalDisplay` rendering a canned transcript
  (`window/SettingsPreview.hpp`).
- `option_as_alt` is an enum (`Off | Left | Right | Both`); the YAML boundary still accepts the old
  boolean and converts it, so the enum stays inside the boundary.

### Reloading a saved configuration

With `live_config`, `TerminalSessionManager` watches `contour.yml`, `settings.yml` and the files in `profiles/`,
`colorschemes/` and `hosts/`, and their directories. `layouts.yml` is left out, because `SaveLayout` writes it.
A notification loads nothing by itself; it starts looks at the files, 100 ms apart, and
`config/ConfigSaveSettler.hpp` decides from what they find:

- Files are loaded once two looks in a row find the same bytes, so a save in several writes is read once.
- A `contour.yml` that does not load, or is empty, may be half of a save. The notice comes only when it stays
  so for about a second.
- A missing `contour.yml` is never loaded: the loader would write the default file in its place, while the
  editor is about to put the new one there.
- Files that hold what was loaded last are no news, so what Settings saves and applies itself is not
  loaded a second time.

A reload that changes `live_config` starts or stops the watch.

## The moments

Each moment is a decision header plus, where the OS is involved, one interface from the table above.

- **Shell integration card.** After three prompts without OSC 133 a dismissible card offers to append the
  one-line source to the shell rc file, showing the line first. The edit goes through `IShellRcEditor`
  and is reversible.
- **Restore.** A restored session gets a "Restored" divider and one toast; a process that ended while the
  daemon was down shows the exited footer instead of silently restarting.
- **Drag and drop.** Dropped files insert shell-escaped paths. A tab dropped on a pane's outer 20 %
  splits it (`window/DropZonePolicy.hpp`).
- **Finished elsewhere.** A command that ran for 10 s or longer while the window was unfocused raises a
  notification and sets the Done or Error badge. On macOS this requires running from an app bundle with
  a bundle identifier, otherwise the tray notifier is used.
- **Secure input.** When the PTY echo is off a lock badge shows (`SecureInputPolicy`,
  `SecureLockPlacement`), and macOS secure event input is enabled for as long as it holds.
- **Quick terminal.** A global hotkey slides a window down from the top (full width, 40 % of the height,
  Minimal density). It is a tool window that does not accept focus on show, which Qt maps to a
  non-activating panel on macOS. The hotkey, its refusals and the window each have a policy header
  (`window/QuickTerminalPolicy.hpp`, `window/HotkeyRefusals.hpp`).
- **Keyboard to chrome.** `Ctrl+F6` cycles focus terminal, tabs, toolbar (`window/ChromeFocus.hpp`,
  `window/ChromeKeys.hpp`). A test requires every default chord to be unique.
- **Bell, dock, taskbar.** A visual bell is a tab badge plus a dock bounce or taskbar flash. The dock,
  taskbar and Linux launcher show how many tabs are Blocked (`TaskbarAttentionTally`).
- **IME.** The candidate window anchors at the cursor cell and preedit is drawn inline with a one-point
  underline (`display/ImeQueryRect.hpp`).

## Terminal-side pieces

These live below the chrome but are part of the same design:

- **Status line** is on by default, cell-drawn and scheme-coloured. Its placeholders (`Cwd`, `Git`,
  `LastCommand`, `Selection`, `Scroll`, ...) are each four edits (struct, variant, `ItemTraits`,
  serializer) in `vtbackend/screen/StatusLineBuilder.hpp`; role colours (`Color=accent|success|...`) and
  `Hide=Insert` are flags. `Git` reads `.git/HEAD` through a narrow filesystem seam off the terminal's
  lock; a collapse step drops low-priority segments when the line is too narrow.
- **Command blocks** draw a rail in the gutter (`RailSegment { None = 0, Head, Body, Tail }`), a status chip
  only over blank cells (`vtbackend/shell/BlockChipPlacement.hpp`), a block menu from
  `command/BlockMenu.hpp`, a fold chip and scrollbar ticks. The glyph column stays for the Terminal row.
  Running uses the accent, `ColorPalette::blockStatusColor`'s fallback is blue.
- **Find bar** has literal/regex and whole-word options; an invalid regex is an `std::expected` error
  shown in the count slot; the walk is chunked so the lock is released between chunks.
- **Permissions** are one two-button dialog with a remember checkbox, `(PermissionDecision,
  PermissionMemory)` instead of two bools (`session/Permission.hpp`).
- **Hint labels, link target pill, scrollbar** follow the "blank cells only" rule, hint labels aside.

## Sidebar

The workspace sidebar (user guide: [sidebar.md](../sidebar.md)) is one QML tree, `Sidebar.qml` with
`SidebarRow.qml`, `SidebarFooter.qml` and `SidebarHoverCard.qml`, for all four rows. There are no per-platform
forks: what differs is data.

- **Tokens.** `SidebarTokens` (in `ChromeTokenGroups.hpp`, one per row in `ChromeTokenRows.hpp`) holds the
  extents: default, minimum and maximum width, row heights, indent, glyph edge, footer height, selection
  radius and accent-pill width. Horizontal values are pixels, or cells on the Terminal row. Colours come from
  the `sidebar*` colour tokens. The default width is 220 px on macOS, 240 on Fluent and ContourLinux and 28
  cells on Terminal. New QML carries no size or colour literals.
- **`SidebarLook` per row.** `LayoutTokens::sidebar` names the look: `SourceList` (macOS, an inset rounded
  selection), `NavigationPane` (Fluent, a subtle fill and an accent pill), `HeaderPane` (ContourLinux, a solid
  accent fill) and `CellTree` (Terminal). Every row stands under the title band and names its heading
  "Workspaces". `SidebarLookTraits` retains native divider, disclosure and row-feedback differences
  (`SidebarRowFeedback`: Fluent and ContourLinux).
- **Grouped controls.** `WorkspaceControls.qml` keeps toggle, New tab, New workspace and Filter together
  after the window controls in the title band. The same component moves into a separate controls row
  above the sidebar heading when the band is hidden, reserving any native window-control inset. The
  footer contains status counts above a named attention action, with no creation buttons. Its eligibility
  comes from the same nextAttention rule as the controller jump, independent of filters. With no target
  it explains that no panes need attention; its tooltip still carries the configured shortcut.
  `window/SidebarControls.hpp` says how the toggle, the new-tab, new-workspace and filter
  buttons are drawn per look: themed symbolic icons with bundled fallbacks in the ContourLinux header bar, bundled
  icons on macOS and Fluent, glyphs in cells on Terminal. A Catch2 case keeps them apart from the header bar's
  own items, so no icon means two things in one bar. `SidebarControlButton.qml` draws one.
- **Selection.** The fill is the row's palette selection, inset and rounded as the command palette's on the same
  row. While the keyboard is elsewhere it is `sidebarSelectionFillInactive`: macOS's unemphasized grey, the
  active fill on the other rows. A folded workspace that holds the displayed tab carries the quiet selection
  (`RowSelection::ContainsSelected`).
- **Material.** The fill is solid on every row. Vibrancy and Mica behind it are a follow-up: they need
  platform code that applies a material to a region other than the title band.
- **The Terminal row's cell rules.** The width is a whole number of cells, a drag snaps to cells, the tree is
  `├ └ │` (`TreeGlyph`, with `SidebarRow::continued` carrying every line on through a row's second line), the
  divider is a one-cell `│` in one fixed column that stays the
  same across rows, the progress meter is block characters (`progressMeter()`), amber is a glyph only, and
  glyph fallback must not change an advance width.
- **Decisions live in Qt-free headers, QML only draws.**
  - `window/SidebarTree.hpp`: `sidebarRows()` flattens the directory, the seen ledger, the collapsed set, the
    filter and the clock into rows (title, reason, time, glyph, rolled-up urgency, tree lines, real positions);
    `sidebarFooter()` and `sidebarSummary()` give the footer counts and the chip.
  - `window/SidebarDropPolicy.hpp`: where a drag dropped on a row goes, by subject and spot.
  - `window/StatusUrgency.hpp`: the one urgency order, `NeedsYou > Failed > DoneUnseen > Working >
    UnseenOutput > Idle`. `TabBadgeRules`, `BadgeRows` and the taskbar tally derive from it.
  - `window/AttentionJump.hpp`: what a pane asks (`paneUrgency()`) and which pane a jump goes to.
  - `window/ChromeKeys.hpp` (the sidebar's key rows, Menu and Shift+F10 among them; `QtChromeKeys.hpp` maps
    Qt's keys onto them) and `command/SidebarMenus.hpp` (the row menus).
  - `window/SidebarToggle.hpp`: where the toggle stands, and `sidebarRecoveryOf()`: with no toggle on screen
    the pane's context menu offers **Show Sidebar**.
  - `window/PopupAnchor.hpp`: where a dropdown hangs below its control; the location chip and the
    sidebar's daemon control open the switcher there, with `SwitcherScope::Everything`: the same rows
    `ShowSwitcher` opens centred, and Escape closes it rather than narrowing it.
- **Accessibility.** The tree is `Accessible.Tree`, a row a `TreeItem` named by its title; its kind, its fold
  and its status are the translated description (`accessibleDescriptionOf()`): Qt 6.11's `Accessible` has no
  expanded state to bind.
- **The model.** `SidebarModel` is a thin `QAbstractListModel` over those rows. It rebuilds on directory and
  seen-state changes, never per terminal byte, and keeps one 1 Hz timer that runs only while a visible row
  shows a live time. Reduce Motion (`motion.animates == false`) turns off the expand animation and the spinner.
  An animation without an end asks `motion.animatesEndlessly` instead, which is also false on a software
  renderer: there each frame repaints the whole window on the CPU.
- **Tests.** Each header has a Catch2 table, and `ChromeSnapshot_test` renders the sidebar on every row.

## Testing strategy

- **Pure decisions** are Catch2 tables next to the header.
- **QML components** are loaded against mocks (`test/Qml*_test.cpp`, `test/QmlMocks.hpp`) and
  asserted through `objectName` and `findChild`; every element a test needs gets an `objectName`.
- **Acceptance is property tests, not images.** `test/MainWindowQml_test.cpp` asserts token-driven values
  (the tab well's height equals `chromeStyle.size.tabWell`, a radius equals its token). A change that moves
  geometry on purpose updates those assertions in the same commit.
- **Style variants in ctest.** The QML tests run once per controls style, because Qt picks it once per
  process: `contour_gui_test`, `_fluent`, `_contourlinux` and `_contourtui`, selected with
  `CONTOUR_TEST_CONTROLS_STYLE`. A control added to one style module must be added to both.
- **Widgets in tests.** `contour_gui_test` builds a `QGuiApplication`, not a `QApplication`, so code that
  needs `QMenu` splits into a pure tree builder (tested) and a thin realisation (display smoke tests).
- **Snapshots are review artefacts.** `test/ChromeSnapshot_test.cpp` and `test/ChromeSnapshotPlan.hpp`
  render named scripts (`single-tab`, `split-three`, `palette`, `settings`, ...) per chrome row,
  edition and appearance; `scripts/run-chrome-snapshots.sh <contour_gui_test> <out-dir>` runs one pass per
  controls style under a headless compositor and checks the PNG count against `manifest.tsv`. CI uploads
  them. Nothing compares them against a baseline.
- **Display passes.** Tests tagged `[display]` drive a real `TerminalDisplay` through RHI and are
  skipped offscreen. `scripts/run-display-tests.sh` runs them under headless weston (CI) or an existing
  X11 session. Run them once per body of work, not per edit.
- **Workflows on a real X server.** `CONTOUR_E2E_DISPLAY=1 ctest -L e2e-display` runs
  `src/contour/test/e2e/sidebar-workflows.py`,
  one test per case: each starts its own Xvfb (`-displayfd`), `minimal-wm.py` beside it (for window moves and
  focus), a private session bus, daemon and `contour client`, drives the window with xdotool, so the OS drag
  loop runs as it does for a user, and asserts through the control API. Where things are comes from
  `CONTOUR_TEST_GEOMETRY_FILE`, which makes the GUI write every named item's screen rectangle there
  (`window/GeometryDump.hpp`); no pixel position is written into a case. The cases are opt-in: without
  `CONTOUR_E2E_DISPLAY=1` (set only by CI's e2e-display step), or without Xvfb or xdotool, they skip, saying
  so, so a plain `ctest` never starts X servers and GUI clients on a developer's machine. `CONTOUR_E2E_KEEP=1` keeps a case's logs and dumps, `CONTOUR_E2E_DEBUG=TAGS` turns on the
  client's logging. Every process is killed by the PID it was started with.
- **Pixel tests for in-grid visuals.** Anything drawn in or over the grid (rails, chips, the cursor, hint
  labels) gets a `[display]` test that grabs a real frame and samples pixels
  (`test/DisplayPixels.hpp`, `display/CommandBlockRendering_test.cpp`,
  `display/InGridVisualsRendering_test.cpp`). Chrome snapshots cannot see the grid.
- **Offscreen verification of QML.** Use `QT_QPA_PLATFORM=offscreen` and `grabWindow()`; OS-level screen
  capture needs a permission nobody may be there to grant.
- **Accessibility.** Every control sets `Accessible.role` and `Accessible.name`; a table-driven test walks
  the chrome's accessible tree (`test/Accessibility_qml_test.cpp`).

## Decisions that are easy to undo by accident

- Putting a literal in QML "just this once". The gates exist because nobody notices the third one.
- Adding change notification to a provider property instead of rebuilding the provider.
- Adding a style row without the controls module (or only to one of the two token tables).
- Switching Windows to native menus. They cannot show the swatch row or follow the terminal scheme.
- Drawing a chip, toast or pill over cells that might hold text. Use the placement policy, which
  collapses to a glyph when the blank space is not there.
- Using green or yellow for "running". It is the accent.
- Moving the OS highlight pair into a surface without `legibleHighlight`.
- Making a new default unconditional rather than a `Native2026` row; existing configurations change look.
- Reading the OS from a constructor that runs before `QApplication`, or from a decision header.
- Letting the pane-gap token and the window-size solver disagree.
- Treating snapshot PNGs as acceptance, or skipping the Terminal row because "it is only the TUI".
- Re-enabling the OpenGL RHI backend or `setBaseSize` on macOS.
- Changing a config enum's spelling after release; the spelling is the file format.
