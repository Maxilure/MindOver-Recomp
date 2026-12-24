# 50. Window mode and monitor

Options -> Display gets two rows in place of the old Fullscreen On / Off:
**Window Mode** (Windowed / Fullscreen, the fullscreen being the borderless
kind) and **Monitor** (Automatic or one of the connected monitors: the one
Fullscreen fills). Both change live and are saved
in `user/settings.toml` when the Options screen closes. The launcher's
Settings tab has the same two choices under "Window".

Code: `src/ui/window_mode.*` (modes, monitor list), rows in
`src/options/options_settings.cpp` (WindowModeRow, MonitorRow), launcher
`launcher/settings_page.cpp` (section "Window").

## 1. What was already there

The SDK (ReXGlue) already had three window flags, each with a change
callback that updates the window on the UI thread
(`ReXApp::SetupPresentation`, `window_sdl.cpp`):

| Flag | Default | What it does |
|---|---|---|
| `fullscreen` | true | the window covers the screen (SDL_SetWindowFullscreen) |
| `fullscreen_exclusive` | false | with fullscreen: switch the monitor to a real video mode (SDL_SetWindowFullscreenMode with a mode; the `resolution` flag picks it, else the desktop's); false = SDL's "desktop fullscreen", a borderless window at the desktop's mode |
| `monitor` | 0 | 0 = where the desktop puts the window; 1..N = `SDL_GetDisplays()` order: the window is centred on that display (SDL_WINDOWPOS_CENTERED_DISPLAY), and goes fullscreen there |

So no SDK change was needed: the port's rows set these flags.

## 2. Two modes, fullscreen = borderless

| Mode | fullscreen | fullscreen_exclusive |
|---|---|---|
| Windowed | false | false |
| Fullscreen | true | false |

A first version offered three modes (Windowed / Borderless / Fullscreen with a
real video-mode switch). The mode switch only behaves well on Windows; on
Linux desktops it looks the same as borderless and moving between monitors
gets unreliable, so the port keeps one fullscreen: the borderless kind (a
window covering the monitor at the desktop's own mode, quick to switch away
from). A settings file with `fullscreen_exclusive = true` still reads as
Fullscreen, and choosing a mode in Options or the launcher sets it back to
false. The exclusive flag goes first, so the window is switched once.

### 2.1 Borderless Window (a third mode)

| Mode | fullscreen | borderless_window |
|---|---|---|
| Borderless Window | false | true |

A report: on Windows, sharing the game's screen in Discord while in
Fullscreen showed one frozen frame that barely updated; Windowed shared fine.
Fullscreen here is already borderless, so the window's kind isn't the cause.
The likely one: when a window SDL marks as fullscreen covers the whole
monitor, Windows and the GPU driver can present its frames straight to the
screen, past the desktop compositor ("independent flip"), and capture that
reads the compositor's picture sees a stale frame.

Borderless Window is an ordinary window (`fullscreen` off) that the port
makes borderless and not resizable, then places and sizes over the monitor
(`SDL_SetWindowBordered`, `SDL_SetWindowPosition`, `SDL_SetWindowSize` on
the UI thread, `ui/window_mode.cpp` ApplyBorderless). The monitor is the
Monitor row's pick when it's connected, else the one the window is on. The
windowed size from before is put back when the mode ends. It runs again
after every mode or Monitor change (the SDK centres the window on a Monitor
change). Whether Windows treats such a window differently from SDL's
fullscreen depends on the system and the driver: this mode is the thing to
try. `debug_borderless_window_gap` (pixels left uncovered at the bottom)
makes a window that never covers the monitor, for a test when the exact
size still freezes. Not seen on Windows yet; on Wayland only the size
applies (the compositor places windows). F11 from Borderless Window goes
to Windowed.

A first report from Windows: the mode stayed an ordinary window there. Not
reproduced (no Windows machine at hand); ApplyBorderless now covers the
likely causes: a maximized window ignores a new place and size until it's
restored (restored first); the border and resizable frame are taken off on
every pass, not only the first (leaving Fullscreen puts the old window back
in steps); `SDL_SyncWindow` waits for the system to apply them; and at start
it runs again at 0.5, 1.5, 3 and 6 s (the window can come after the first
pass). When the window isn't what was asked, the log says so: "Window:
borderless window asked WxH at x,y, the window is ... (and still has its
border)". Linux: no such line.

### 2.2 Why screen sharing and recording froze on Windows

A second report ([issue 39](https://github.com/Maxilure/MindOver-Recomp/issues/39)):
a desktop recording (Medal) of the game in Fullscreen on an AMD card keeps one
picture while the sound goes on; the game itself runs at 60 fps, and a normal
window records fine. So the frames are drawn, but the recorder doesn't get
them.

**The cause is one level below the window mode.** The SDK's presenter made its
Vulkan swapchain without a word about exclusive fullscreen, which means
`VK_FULL_SCREEN_EXCLUSIVE_DEFAULT_EXT`: the driver decides. The Vulkan
specification says what may follow: "exclusive access to a particular display
for an application window that covers the whole screen". AMD's published driver
source (xgl, `icd/api/vk_swapchain.cpp`) shows it at work: the default mode is
called `Implicit`; at every present `TryEnterExclusive` checks the window and
the picture's size against the monitor, and takes the screen when they fit.
Frames then bypass the desktop compositor, which is what the capture reads.
Going in or out waits for the GPU to be idle: the stall when another program
comes to the front. It doesn't matter that the program calls its window
borderless, so the Borderless Window of section 2.1 (exactly the monitor's
size) was open to the same thing. Not everything is known: NVIDIA's driver is
closed, and its control panel setting that helps there ("Vulkan/OpenGL present
method: Prefer layered on DXGI swapchain") only suggests the same cause.

**Two locks:**

1. **The driver is told not to**, in every window mode. SDK patch 0025 enables
   `VK_EXT_full_screen_exclusive` on Windows and makes every swapchain with
   `VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT`, as libplacebo (mpv) does and
   DXVK does for windows. The log's "Created ... swapchain" line ends with
   "exclusive fullscreen off" when it's in force, or "up to the driver" when
   the driver lacks the extension. `vulkan_allow_fullscreen_exclusive = true`
   in `settings.toml` brings the old behaviour back for a comparison.
2. **The Borderless Window is one line bigger than the monitor** (Windows
   only), so a driver that ignores the wish can't take it for a fullscreen
   window. The line is below the monitor's edge, or right of it when another
   monitor starts below (with monitors on both sides: below, one black line on
   the neighbour). The picture keeps the monitor's size: the
   presenter centres it with the odd line left over, and
   `window_mode::VisibleSize` takes the line off wherever the picture's shape
   or height is worked out from the window (Match Window on a 21:9 monitor).

**Measured on Windows 11 23H2** (a test window with the port's styles and
sizes, in a virtual machine without a real graphics card):

| Window | Taskbar |
|---|---|
| the monitor's size | hidden |
| one row taller, or one column wider | hidden |
| one row shorter | on top of the window |

So a bigger window works like an exact one for the desktop, and
`debug_borderless_window_gap` brings the taskbar up.

SDL gives a borderless window the style bits of one with a title bar, and its
source warns that the taskbar may overlap it. Both that style and the plain
popup style hid the taskbar in the same test, so it does not explain the
Borderless Window that "stayed an ordinary window" (end of section 2.1). The
port uses the plain one now (`SDL_BORDERLESS_WINDOWED_STYLE` = 0), as SDL's
own fullscreen does; that report stays open.

Not confirmed with a recording program on Windows yet, on any graphics card.

## 3. The monitor list

SDL's display calls belong on the UI thread; the Options rows run on the
game's thread. `window_mode` reads `SDL_GetDisplays` / `SDL_GetDisplayName` /
`SDL_GetDesktopDisplayMode` on the UI thread and keeps a copy for the rows.
The row asks for a new read each time it is drawn, so a monitor plugged in
later appears the next time.

Names on Linux are long: maker, model, serial number and connector, e.g.
`Acme Display Corporation X27Q SER ABC123456789 (DP-2)`. The row shows a short
name = the first word with a digit (the model) and the word before it (the
brand), skipping company words (Corporation, Technology, Group, Inc., ...)
and serial numbers (words with 5+ digits): `Acme X27Q`. The side card
title shows the same; its text just says Fullscreen fills that monitor. A
monitor picked earlier that is no longer connected stays in the list as
"Not Connected"; the window then stays where it is.

After a change the monitor's refresh rate is read again (V-sync paces the
game to it, `frame_rate::UpdateDisplayRefresh`): right away and twice more
within 1.5 s, because a Wayland compositor moves the window when it gets to it.

## 4. Wayland (most Linux desktops)

A Wayland program cannot place its own window: in Windowed mode the Monitor
choice does nothing (the desktop decides). Fullscreen does go to the chosen
monitor, which is what the row is for.

## 5. Other window shapes

The picture is always the game's 16:9. In a window of any other shape the
presenter fits it inside with black bars (the SDK's `present_letterbox`, on
by default), and the port's own pointer maths (mouse in menus, the Wii-style
cursor) fit the same 16:9 rectangle. Menus and the HUD are therefore never
stretched or cut, whatever the window's shape.

A wider picture (21:9, 32:9) would mean more: the camera's aspect (VectorCamera
+28) and field of view, the HUD's corner pieces anchored to the wider edges,
full-screen passes (depth of field, the mojo flash, shadows' full-screen quad)
and the movies pillarboxed. Not done.

## 6. Tested

Console-driven runs on an installed-style test copy, several monitors connected
(a Wayland desktop): Fullscreen -> Windowed -> Fullscreen live, starting from an old
`fullscreen_exclusive = true` (set back to false at the first change);
Monitor = 1 live and saved; a fresh start with the saved monitor opens
fullscreen there; a start with `--fullscreen=false` opens a window. 0 errors.
Not tested: moving to another monitor (kept off screens in use), Windows.
Borderless Window: start in it, off, on again, F11 to Fullscreen and back,
by console (log lines "Window: borderless window W x H at x,y" / "off").
