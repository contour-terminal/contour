// vim:syntax=qml
// The row's popover: the command palette's surface, radius, edge and elevation, so the pickers, the dialogs,
// the sidebar's hover card and the tab colour flyout are one family, drawn from the chrome's one palette (the
// scheme's bar on the Terminal row) rather than the OS window colour. A PopupSurface underneath, for the
// reasons that file gives; a menu and the find bar keep PopupSurface's own shapes.
import QtQuick

PopupSurface {
    // Read again on every palette change: paletteRevision only grows, so the guard never picks "transparent".
    color: chromeStyle.paletteRevision < 0 ? "transparent" : chromeStyle.colors.paletteSurface
    radius: chromeStyle.radii.popover
    border.color: chromeStyle.colors.paletteSeparator
    elevation: chromeStyle.elevation.e3
}
