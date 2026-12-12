#pragma once

namespace hw::platform {

// Takes the Windows desktop surface away from Explorer so the Hyprwin shell
// can own the screen: the taskbar (and any secondary taskbars) plus the
// desktop icon layer. Both flags are independent and the call is idempotent,
// which is what the core's once-a-second watchdog relies on to keep a surface
// that Explorer decided to show again back down.
//
// Everything is put back by restoreShellSurface() on a clean exit. A hard
// kill cannot run that, so both flags default to off in hyprwin.conf and the
// escape hatch is restarting Explorer.
void setShellSurfaceHidden(bool hideTaskbar, bool hideDesktop);

// Puts the taskbar and the desktop icons back. Safe to call more than once
// and safe to call when nothing was hidden.
void restoreShellSurface();

}
