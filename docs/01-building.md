# Building the port

Step-by-step, from a disc image to a native executable. **Players don't
need this page**: the Windows release comes ready-built (see the
[README](../README.md#-download-and-play)); on Linux, the launcher's Setup
tab can run these steps by itself ([The launcher](#the-launcher)). The steps below are written
for Linux (verified with Clang 22); Windows uses the same commands with a
few differences, listed in [Building on Windows](#building-on-windows).
Problems: [Troubleshooting](06-troubleshooting.md).

## 0. Prerequisites

| Tool | Version | Why |
|---|---|---|
| Clang | 20+ | ReXGlue requires it (C++23, and GCC is not supported) |
| CMake | 3.25+ | Build system |
| Ninja | any | Build backend used by the presets |
| Python | 3.8+ | Our tools in `tools/` |
| glslc (shaderc) | any | Compiles the native renderer's shaders at build time |
| GTK3 dev headers | 3.x | ReXGlue's Linux file dialogs |
| Vulkan driver | 1.3 | Rendering (any recent NVIDIA/AMD/Intel driver works) |
| Disk space | ~15 GB | ISO (7.3) + extracted game (6.0) + build (~2) |
| RAM | 16 GB recommended | Generated C++ files are huge; see step 4 |

Arch-based: `sudo pacman -S clang cmake ninja gtk3 vulkan-icd-loader shaderc`
Debian/Ubuntu: `sudo apt install clang-20 cmake ninja-build libgtk-3-dev libvulkan-dev glslc`
(Optional, for renderer work: the Vulkan validation layer, `vulkan-validation-layers`.)

You also need **your own dump** of the Xbox 360 disc as an `.iso` (a full
XGD2 dump is 7,835,492,352 bytes). Any name and folder works; the
command below takes its path.

> **USA version only** (title ID `565507FA`). The European (PAL) release and
> other regions are not supported: their game files differ.

## 1. Extract the disc

```bash
python3 tools/xiso_extract.py /path/to/your-game.iso game/
```

This writes 83 files (6.0 GB) to `game/`. It takes seconds on an SSD.
Optional sanity check: `python3 tools/xex_info.py game/default.xex`
should report Title ID `565507FA`.

## 2. Build and install the ReXGlue SDK (once)

```bash
git submodule update --init --recursive      # SDK + its ~20 dependencies
cd thirdparty/rexglue-sdk
git apply ../../patches/rexglue-sdk/*.patch  # our SDK fixes (see below)
cmake --preset linux-amd64 -DCMAKE_INSTALL_PREFIX=$PWD/../rexglue-install
cmake --build out/build/linux-amd64 --config Release        --target install
cmake --build out/build/linux-amd64 --config RelWithDebInfo --target install
cd ../..
```

A few minutes per configuration.

* **Why both configs?** The `rexglue` code generator is *only* installed
  from the **Release** build (`CONFIGURATIONS Release` in the SDK's install
  rules). Without it, configuring the port fails with
  `IMPORTED_LOCATION not set for imported target "rex::rexglue"`.
  RelWithDebInfo gives us optimized runtime libraries *with* debug symbols,
  which is what you want while bringing a game up.
* The install registers itself in `~/.cmake/packages/rexglue/`, so the
  port's CMake finds it automatically.
* **Our SDK patches** live in `patches/rexglue-sdk/`, one fix per file,
  each with a header explaining what broke and why. They're applied to the
  submodule's working tree, not committed into it, so the submodule stays
  pinned to the upstream tag. After changing or re-applying a patch,
  re-run both `--target install` lines (incremental, seconds) and rebuild
  the port; the build copies the new `.so` files next to the exe. (That
  copy is the always-run `crash_mom_stage_libs` target. It used to be a
  post-link step, which silently skipped GPU-plugin-only changes because
  nothing relinks the exe when only a dlopen'ed plugin changes.)
  `git -C thirdparty/rexglue-sdk status` shows whether they're applied.

  | Patch | Fixes |
  |---|---|
  | `0001-xma-release-held-back-frame` | XMA decoder output ended one frame short, so the first loading screen hung with no sound ([findings/04](findings/04-loading-hang-xma.md)) |
  | `0002-fiber-destroy-wrong-thread` | Closing a finished thread's handle wiped the *closing* thread's current fiber, so the game froze on "Loading" after the intro movies ([findings/05](findings/05-post-intro-freeze-fibers.md)) |
  | `0003-empty-resolve-is-noop` | Tiled rendering's clipped-away resolves were logged as errors, ~240 lines per second, burying real errors ([findings/06](findings/06-black-screens-render-target-path.md)) |
  | `0004-external-guest-output` | Not a fix, a feature: `Presenter::SetGuestOutputExternal()` lets our native renderer own the window's picture; the emulated GPU then skips refreshing it ([04-native-renderer.md](04-native-renderer.md), milestone 2) |
  | `0005-shm-unlink-at-create` | Every run that crashed or was killed left its guest memory (hundreds of MB) in RAM-backed `/dev/shm` until reboot; after a day of testing the machine ran out of memory and the game died with SIGBUS at launch ([findings/09](findings/09-native-first-screens.md), section 9) |
  | `0006-idle-overlay-no-continuous-repaint` | The window repainted non-stop (600+ times a second, same picture each time) because the always-open achievement toast counted as an active overlay: wasted GPU time, and MangoHud showed the repaint rate instead of the game's frame rate. Now only an overlay that needs it (F3/F4/console, a visible toast) repaints continuously |
  | `0007-xma-multistream-buffer-carry` | 5.1 XMA sounds (three stereo streams sharing each buffer) went on at the next buffer's first packet instead of their own, so from the second 64 KB block on the centre and rear channels played the front channels' data: a cutscene's dialogue (centre channel) went silent after ~3.4 s ([findings/19](findings/19-missing-dialogue-5-1-xma.md)) |
  | `0008-physical-release-order` | "BaseHeap::Release failed because address is not a region start" (1-7 per session, when a new part of a level streamed in or on quitting a level): freeing physical memory released the physical pages before the window's own bookkeeping, and another thread could be handed those pages in between (e.g. D3D creating a texture while the XMA audio library freed its old buffer). The second step then erased the new owner's entry, so its own free failed later. Now the window's entry goes first, the physical pages second. Found with a temporary alloc/free history keyed by physical address |
  | `0009-skip-draws-flag` | Not a fix, a feature: GPU flag `skip_draws` makes the emulated GPU skip every draw and resolve (packets still parsed, so fences/interrupts/swaps carry on). Our `--native_only` sets it while the native picture is shown: the host GPU then only runs our renderer (15-20% busy at a low clock instead of ~97% with both renderers) |
  | `0010-guest-refresh-rate` | Not a fix, a feature: GPU flag `guest_refresh_hz` sets the guest's vblank rate (default: the video mode's 60 Hz). A game that vsyncs waits for the next vblank every frame, so 60 Hz meant 60 fps at most. First used to raise it to the `--fps_cap`; since the clock pacer (findings/07) frame_rate.cpp holds it at 60, so the SDK's `video_mode_refresh_rate` setting can't speed up the original 30 fps pacing |
  | (`0011-local-players-share-profile`) | Removed 2026-10-10: players 2-4 shared player 1's profile. The game's profile and sign-in code is replaced by the port's (no profiles at all) ([findings/32](findings/32-native-saves-and-profiles.md)), so the SDK isn't asked |
  | `0012-vfs-longest-mount-wins` | Not a fix, a feature: the file system picks the device with the LONGEST matching mount path, so a host folder can be mounted inside the game drive's tree (changed copies of game data files at `D:\crashmom\`, `src/data/data_patcher.h`, findings/24 section 7.6). Without nested mounts nothing changes |
  | `0013-draw-every-nth-frame` | Not a fix, a feature (apply after 0009): GPU flag `draw_every_nth_frame` makes the emulated GPU draw and present only every Nth frame (skipped frames are parsed but neither drawn nor shown; read per draw, so it can change mid-frame). Our `--emulated_draw_every` (default 2) sets it while the native renderer draws too, e.g. dual mode: GPU 97% -> 60% busy at 60 fps (findings/20 section 5) |
  | `0014-quiet-empty-texture-slots` | "Texture fetch constant ... has "invalid" type!" was logged for every draw with an EMPTY texture slot (type "invalid", no address: what unbinding a texture leaves), thousands of lines per level load. Nothing is bound for such a slot either way, so it's now skipped quietly; an invalid slot that points at memory is still warned about, once per distinct constant |
  | `0015-gamma-ramp-power` | Brightness (the Options screen's Display tab): GPU flag `gamma_ramp_power`, a power on each channel of the game's display gamma ramp, applied when the swap uploads the ramp (re-uploaded when the flag changes); the native renderer applies the same curve (`CommandProcessor::GammaRampEntryWithPower`) |
  | `0016-renderdoc-only-when-attached` | RenderDoc is used only when it is already in the process (the game started from RenderDoc): the SDK loaded `librenderdoc.so` whenever RenderDoc was installed, which hid Vulkan's Wayland surface, so on a Wayland desktop the game window never appeared |
  | `0017-tools-menu-binds` | `InvokeBind(name)` runs a key bind by name (the port's Tools menu, F1, runs the SDK's own overlays through it), and the SDK's F3 / F4 / F7 / backtick binds start with no key: one stray function key press no longer opens a window mid-game |
  | `0019-codegen-tool-in-relwithdebinfo` | The codegen tool (`rexglue`) is installed from a RelWithDebInfo build too (`rexgluerd`), so the installer builds the SDK ONCE (RelWithDebInfo) instead of a whole second Release build just for the tool; consumers take the Release tool first when one is installed |
  | `0020-few-cores-warn-once` | "Too few processor cores" is logged once per run instead of at every guest affinity change (~300 lines/s on PCs with fewer than 6 logical processors: a 16 MB log in 8 minutes) |
  | `0021-light-command-stream` | While `skip_draws` is on (Native Only), register writes in the command stream are only stored (fences, the coherency flag and the gamma ramp keep the full path), the idle GPU thread sleeps instead of spinning, and the first real draw afterwards rebuilds everything derived from registers (GPU flag `skip_draws_light_stream`, default on; findings/59): the emulated GPU thread 31% -> 8% of a core at 60 fps |
  | `0022-timed-multi-wait-no-spin` | Timed waits on several objects (Linux) cut the remaining time down to whole milliseconds, so inside each 1 ms poll slice they slept 0 ms and spun: the SDK's Audio Worker thread used ~49% of a core while only waiting. Now they sleep the remaining microseconds (findings/59 s.6): 49% -> 0.2% |
  | `0023-app-vblank-interrupt` | GPU flag `guest_vblank_interrupt`: false = the SDK's vblank thread stops calling the game's interrupt callback (it still counts vblanks), because the port ticks the virtual TV's vertical blank itself (`src/system/vblank.cpp`, findings/32 s.10). Command-stream interrupts are unchanged |
  | `0024-cheap-range-commit-check-and-inline-fma` | (1) `BaseHeap::QueryRangeCommittedReadable`: "is every page of this range committed and readable?" in one locked pass. `QueryRegionInfo` also walks the whole region, which is ~33,000 pages for the game's one-piece main heap: the port's pointer checks cost 25% of the main thread. (2) The recompiler emits `rex::ppc::FusedMulAdd` instead of `std::fma` for every PowerPC multiply-add: an exact `a * b + c` when both factors hold float values (same bits as fma), `std::fma` otherwise. No maths-library call per multiply-add, which on CPUs without FMA ran in software (findings/57 s.13) |
  | `0025-no-implicit-exclusive-fullscreen` | Windows: the driver is told not to take the whole screen for itself (`VK_EXT_full_screen_exclusive`, DISALLOWED) when the window covers a monitor. Left to decide, it could send the frames past the desktop compositor, and screen sharing or recording kept one frozen picture (findings/50 s.2.2). `vulkan_allow_fullscreen_exclusive = true` = the old behaviour |
  | `0018-commit-without-proc-maps` | Committing memory inside an already reserved range no longer reads and parses all of `/proc/self/maps` first (`mprotect` already refuses unmapped pages): after a long session that file had grown so long that a load (the title's, after the attract movie) crawled for 20+ s |

  `patches/rexglue-sdk/debug/` holds **optional debugging patches** that
  the `*.patch` glob above deliberately skips. Apply one by hand when
  needed, and remove it with `git apply -R` when done:

  | Debug patch | Adds |
  |---|---|
  | `debug/0100-gpu-draw-resolve-diag` (apply after 0001–0003) | Logs every GPU draw and resolve of chosen frames (`CRASHMOM_DIAG_FRAMES=ms,ms`), plus env switches to skip suspect draws ([findings/06](findings/06-black-screens-render-target-path.md)) |

## 3. Configure the port

```bash
cmake --preset linux-amd64-relwithdebinfo
```

## 4. Recompile + build

```bash
# translate default.xex -> generated/default/*.cpp   (~11 s)
cmake --build --preset linux-amd64-relwithdebinfo --target crash_mom_codegen

# FIRST TIME ONLY: re-configure so CMake picks up the generated files
cmake --preset linux-amd64-relwithdebinfo

# compile everything
cmake --build --preset linux-amd64-relwithdebinfo -j 6
```

**Why re-configure?** `generated/rexglue.cmake` only adds the generated
sources if `generated/default/sources.cmake` exists *when CMake
configures*. On a fresh checkout it doesn't exist yet, so the build links
without any game code and fails with `undefined reference to
'PPCImageConfig'`. After the first codegen you never need to do this
again.

The first step isn't strictly required, since a normal build re-runs
codegen whenever `crash_mom_manifest.toml` changes. It's worth running on
its own, though, so you can **read its output**: every
`Unresolved ...` line is a crash waiting to happen (see
[findings/02-recompilation.md](findings/02-recompilation.md)).

**Why `-j 6`?** Codegen writes ~139 files totalling ~71 MB of C++, and
Clang can use 1–2 GB of RAM *per file*. With 16 GB of RAM, 6 parallel jobs
is safe. Raise it if you have more memory.

## 5. Run

```bash
out/build/linux-amd64-relwithdebinfo/crash_mom --game_data_root=$PWD/game --log_file=logs/run.log
```

`--game_data_root` is the extracted disc folder (it becomes `game:\` and
`D:\` inside the game). It's **required**, and a plain positional path
is rejected. Useful extras:

* `--log_level=trace --log_noisy=true` logs **every kernel call** (file
  opens and reads, thread creation, ...). Both flags are needed: the kernel
  call tracer uses "noisy trace" macros. `--log_level=debug` alone does
  *not* show them, which once misled us into thinking no files were opened.
  Expect ~15 MB of log per minute. Note that `--log_file` **appends**, so
  delete the old file first or you'll be reading two runs at once.
* `--gpu_plugin=<name>` (defaults to `xenos`, set in `src/crash_mom_app.h`).
* `--render_target_path_vulkan=fbo|fsi`: how the 360's EDRAM is emulated.
  We default to `fsi` (in `src/crash_mom_app.h`), because the SDK's own
  default (`fbo`) blacks out the movies and the title screen
  ([findings/06](findings/06-black-screens-render-target-path.md)). Pass
  `fbo` to compare.
* `--debug_capture_dir=<dir> --debug_capture_interval_ms=500`: saves what's
  on screen as `.ppm` screenshots (all-black frames are only logged). Keep
  the folder out of the repo, the pictures are game content.
* `--fps_cap=60`: lifts the game's 30 fps pacing
  ([findings/07](findings/07-frame-rate.md)). Default 60; 30 = the original's.
  Values above 60 (e.g. `144`, or `0` for no cap) are **work in progress**:
  they run, but aren't confirmed stable yet. The log gets the frame rate
  every 5 s (`--debug_log_fps`, on by default).
* `--native_only` (ON by default): the game starts on the native renderer's
  picture ([04-native-renderer.md](04-native-renderer.md)) and the emulated
  GPU skips its drawing while that picture is shown (much less GPU work).
  `--native_only=false --renderer=native` keeps both drawing, the emulated
  picture one switch away (**F1** Tools → switch the picture);
  `--renderer=emulated --native_only=false` starts on the emulated one.
  `--native_window`: both pictures, in two windows (Tools → second window).
* `--debug_input_script="8000:start,9500:start,30000:lsright:2000"`: a fake
  controller that presses inputs at those milliseconds after launch (held
  150 ms, or the optional third field). The first two taps skip intro movies.
  Inputs: `a b x y start back lb rb up down left right` (d-pad),
  `lsup lsdown lsleft lsright` / `rsup ...` (sticks), combine with `+`.
* `--debug_input_fifo=<path>`: the same fake controller, live. The game reads
  commands from that named pipe, e.g. `echo "down" > <path>` or
  `echo "lsright 2000" > <path>` (Linux).
* `--debug_console=<socket path>`: ask the running game questions and get
  answers (Linux): `tools/mom.py -s <path> state`, `players`, `read
  [0x8259B190]+52 u32`, `wait level`, `photo`, `watch`, `snap`/`diff`, `goto`,
  `replay`... The full list is in `src/debug_console.h` and
  [findings/29](findings/29-debug-console.md).
* `--debug_input_record` (on by default): every controller state the game reads
  goes to `<log name>-inputs.txt` next to the session log, for replaying a
  session's presses through the debug console.

Keys: **F1** opens the Tools menu, **F2** hides / shows the HUD, **F11** switches fullscreen; nothing else
sits on a function key (findings/52). The Tools menu has the SDK's overlays
(stats, log console, all settings, its achievements list) and the port's
tools: Cheats, Controls, second window (native picture), switch the
picture, photo of the same frame from both renderers, and the renderer
debugging cycles (findings/20). Each is still a key bind setting with no
key (`bind_photo`, `bind_renderer`, `bind_settings`...): give one a key in
`user/settings.toml` (e.g. `bind_photo = "F10"`) to have it back on a key.

For the current state, see the [README](../README.md)'s features and "Going native" progress.

### Your files: saves, settings, controls

Everything that belongs to the player stays **inside the game's folder**,
not in a system folder, so copying the folder moves the whole game, progress
included ([`src/game_folder.h`](../src/game_folder.h)):

```
user/saves/        saves: CrashMOM GameSlot N.sav (Backups/, Deleted saves/ beside them), achievements
user/settings.toml every changed setting (Options and the Tools menu save here)
user/controls.toml keyboard + mouse keys, which device is which player (Options → Controls, Players screen)
user/photos/       photos (Tools → photo)
user/logs/         a log per session (oldest deleted past 300 MB)
user/reports/      the launcher's "Report a problem" .zip files
user/markers/      your own player 3/4 marker pictures (optional)
cache/             shader cache + changed game data: safe to delete, rebuilt
```

Which folder counts as the game's folder depends on where the exe is: a
build run from this source tree uses the **repository folder** (`user/` and
`cache/` are gitignored, and deleting `out/` never touches them); an
installed copy with the exe in a `program/` folder uses that folder's
parent; anything else uses the exe's own folder.

The **first start** copies saves from the old place
(`~/.local/share/crash_mom`), and `crash_mom.toml` / `controls.toml` from
next to the exe, keeping the save files' dates (the save list is ordered by
them). The originals are left where they were. If the game's folder can't be
written to, the game says so and quits instead of saving somewhere else.
`--user_data_root`, `--cache_root`, `--controls_file`, `--photo_dir` and
`--log_file` still choose other places (test runs use copies this way).

### The launcher

A small program of its own that starts the game: **Play** (from the
start), **Continue** (straight into the most recently played save, no
movies or menus), and the list of every save with its progress, play time
and when it was last played, each with its own Play button. While the game
runs it shows for how long; when it closes, how the session ended: a normal
quit, a **crash** (with the signal), or ended from outside (e.g. the
out-of-memory killer), plus the log's error/warning counts and buttons to
open the log. The **Game log** tab shows the session's log live while the
game runs (and the last session's afterwards), with whatever the game
printed to the terminal mixed in: errors red, warnings yellow, a filter box
and an "errors and warnings only" switch. Each session gets its own log,
`user/logs/play-<date>_<time>.log` (the launcher names it, so an old
`log_file` left in `user/settings.toml` can't send every session into one
file), and the launcher appends a last line saying how it ended.

**Report a problem...** (launcher/report.h) packs chosen sessions' logs,
Windows crash reports, `settings.toml` + `controls.toml`, a `summary.txt`
(version, system, CPU/RAM, graphics card + driver, changed settings: read
from the log's `Session:` header), optionally that session's photos and
one save (its `.sav` file, the same path as under `user/saves/`, so it drops
into a test copy for `--load_save`) into
`user/reports/report-<date>_<time>.zip` (or a folder picked with Change...,
remembered as `report_folder` in `user/launcher.toml`; home folder path replaced by
`~`; logs over 8 MB keep their first 2 and last 6 MB), then opens the
GitHub bug form with those fields pre-filled (`?template=bug_report.yml&
version=...&system=...&gpu=...&settings=...`). `--make_report
[--report_save=<N>]` does the same for the newest session without a window; `--report` opens the window at
start.

**Session logs** (src/session_log.h): every log starts with `Session:` lines
(version from `VERSION.txt`, system, CPU/RAM, command line, then the
settings changed from the file / command line). Five event logs are on by
default (`debug_log_fps`, `debug_audio_trace`, `debug_coop_trace`,
`debug_menu_input_trace`, `debug_frontend_trace`: one line per event, never
per frame); `--event_logs=false` turns off the ones not set on their own.
At start the game deletes the oldest `.log`/`.txt` files in `user/logs`
until the folder fits `--logs_budget_mb` (300; 0 = never), never its own
log or anything written in the last 30 s.

```bash
cmake -S launcher -B out/build/launcher -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build out/build/launcher
out/build/launcher/crash_mom_launcher
```

It contains none of the game's code (only SDL3 and ImGui, compiled from the
SDK submodule's source folders; no SDK build needed), so it can be handed
out ready-built. It finds the game folder by itself: going up from its own
folder, the first one with `program/crash_mom` (an installed copy) or this
repository's `crash_mom_manifest.toml` (a build from source,
`out/build/linux-amd64-relwithdebinfo/crash_mom`); `--game_folder=<path>`
skips the search. It starts the game with only `--game_data_root` (and
`--load_save=<number>` for a save): every setting still comes from
`user/settings.toml`. The game runs in its own session, so closing the
launcher never closes the game. `--play=new|last|<save number>` starts the
game right away (a desktop shortcut); `--screenshot=<file.png>
[--screenshot_after=<seconds>]` saves a picture of the window and quits;
`--tab=settings` / `--tab=log` opens on that tab.

The **Settings** tab edits `user/settings.toml` (the same file the game's
Options and Tools → all settings write; saved at once, applied at the next start): the main settings
with plain names (frame rate cap, renderer, window mode, monitor, players, co-op
camera, keyboard and mouse, sound, log extras; the save list has no
switch there: it stays on), and under "All
settings" every one of the game's ~200 flags, searchable. A yellow
**warning triangle** marks risky values (hover it for why): above 60 fps,
the native renderer and native-only picture, 3-4 players, the co-op camera,
the ground grace off above 30 fps. Only values that
differ from the default are written, and "Default" removes one. The list of
settings comes from the game itself: `crash_mom --list_settings=<file>`
writes them all (name, type, default, allowed values, range, description)
and quits before any window opens ([`src/settings_list.h`](../src/settings_list.h));
the launcher keeps it in `cache/launcher/` and asks again after each build.
It also removes `load_save` and `log_file` from the file before each start:
they're per-session flags, but the SDK's settings save writes command-line flags too.

**Setup** tab (the launcher opens on it while the game can't be played
yet) walks through the steps above, each with a check:

1. **Build tools**: clang 20+, CMake 3.25+, Ninja, Python 3, Git, glslc,
   pkg-config, the GTK 3 headers, the Vulkan loader. Only checked and
   listed: each missing one shows the package that provides it on Arch,
   Debian/Ubuntu, Fedora or openSUSE. The launcher never installs system
   packages.
2. **Source parts**: the SDK submodule (`git submodule update --init --recursive`).
3. **Your disc**: an `.iso` in the game folder, or one picked; checked
   (an Xbox 360 disc with `default.xex`), extracted into `game/` with a
   progress bar, then the title id is checked (565507FA).
4. **ReXGlue SDK**: our patches applied (all or none; a hand-changed SDK
   folder is reported, not touched), configured and installed. The patch
   set it was built with is noted in `thirdparty/rexglue-install/`, so a
   changed patch later shows "rebuild".
5. **The game**: configure, recompile, compile (jobs from the RAM: 2.5 GB
   each); "out of date" when the sources or the SDK changed since the last
   build. Not while the game runs.

"Set up everything" runs what's left of 2-5. The output shows live in the
tab and goes to `user/logs/setup-<date>_<time>.log`;
`--setup_run=check|source|disc|sdk|game [--iso=<file>]` runs a step without
a window.

**Applications menu:** the launcher's first start adds it to the desktop's
applications menu by itself (once: noted in `user/launcher.toml`, so an
entry removed later stays removed). The button at the bottom right of the
Play tab adds or removes it any time. It's a standard menu entry,
`~/.local/share/applications/crash_mom_launcher.desktop`, pointing at the
launcher where it is now; right-clicking it in the menu offers "Continue
last save". The same button removes it again, or rewrites it after the game
folder moved ([`launcher/desktop_entry.h`](../launcher/desktop_entry.h);
`--desktop_entry=add|remove` does it without a window). Its icon is the
desktop's standard games icon until the port has its own picture
(`assets/icon/crash_mom.png`, original art only).
For now it only starts the game: setting up, settings and updates come later
([`launcher/main.cpp`](../launcher/main.cpp)).

## Releases and updates

What a player downloads is a **release**: the launcher (ready-built) plus
this repository's files, which the launcher's Setup builds on the player's
computer from their own disc. Nothing from the disc is in it, and neither is
a built game (that would be the game's code). `tools/make_release.sh`
makes one from a clean commit (`--allow-dirty` packs the working tree, for
tests), with the version from `VERSION.txt` (not `VERSION`: on Windows, which
ignores letter case in file names, that name would be found in place of the
C++ library's own `<version>` header):

```
out/release/<version>/
  MindOverRecomp-<version>-linux-x86_64.tar.gz   ~6.5 MB, unpacks to:
    Mind over Recomp/
      Mind over Recomp            the launcher (double-click)
      READ ME FIRST.txt           tools/release/READ_ME_FIRST.txt
      source/                     the repo's files, no .git, no SDK;
        RELEASE.toml              the version + the exact ReXGlue SDK (tag + commit)
  MindOverRecomp-<version>-windows-x86_64.zip    the same, with the INSTALLER:
    Mind over Recomp/
      Mind over Recomp.exe        the installer (launcher/ target mind_over_recomp)
      READ ME FIRST.txt           tools/release/READ_ME_FIRST_windows.txt
      source/                     as above, PLUS the build kit (~CI-built):
        buildtools/               pinned CMake, Ninja, glslc, Python (embeddable) + kit.txt
        thirdparty/rexglue-install/  the ReXGlue SDK built with our patches
                                  (share/mindoverrecomp/prebuilt.txt + sdk-headers/)
  release.toml                    the update feed: version, archive, SHA-256
```

### Experimental builds

Work happens on the `experimental` branch; `main` gets it once it has proven
stable, and stable releases are made from there. Every push to
`experimental` that changes something for players makes a new
**experimental build** on GitHub
([`experimental.yml`](../.github/workflows/experimental.yml)): its
own pre-release with the downloads and the commits since the build before it.
The page tagged `experimental` stays put: it links to the newest build and
holds the feed the launcher reads.

* **Version**: `0.3.0-alpha-exp-1`, `-exp-2`, ...: the next release's name and
  the how-manieth experimental build of it this is (published ones only: a
  failed run uses up no number). Once 0.3.0 is officially out as stable, the
  builds become `0.3.1-alpha-exp-1` and count from 1 again.
  `tools/experimental_build.py` works it out, together with who gets the update: a change to one system's launcher is an
  update for that system only, docs are an update for nobody. After a stable
  release, raise `NEXT` in that script (`0.3.1-alpha`); nothing else.
* **What's new**: the commits since the build before. For a build worth
  explaining, write `tools/release/notes/v<version>.md` (the version `plan`
  answers, e.g. `v0.3.0-alpha-exp-2.md`): the release page and the launchers
  show it above the commits. Bold labels instead of headings (the launcher
  stops at a `#` line; the script refuses one).
* **No disc files are involved.** GitHub can't build the game (that needs
  `default.xex`), so a download holds the source and the build kit below; the launcher builds the game on the player's PC and, on an
  update, compiles only what changed.
* **Checked before it goes out**: every file of `src/` compiles on Windows and
  Linux, with the kit a player gets, against stand-in headers (`tools/compile_check.py`,
  `-DCRASHMOM_COMPILE_CHECK=<folder>`). Not checked: linking,
  `crash_mom_manifest.toml`, playing. If a job fails, nothing is published.
* **Installs side by side** with a normal version: own folder, own saves
  (the installer offers to copy the others in), own Start menu entries. The
  two never update into each other (`launcher/install.h`,
  `launcher/update.h` "THE EXPERIMENTAL CHANNEL").
* **Updates itself** when Mind over Recomp opens. On Windows the replaced
  version is kept: a failed update puts it back and that build isn't tried
  again (the next one is).
* **In the game** the build number is in the bottom right corner
  (`src/version_overlay.*`), always, with the PC under it, and in the window's
  title. A build made from a clone shows the experimental build it is on the
  way to, marked "(local build)": one after the newest `-exp-` tag git knows
  there (`git fetch` after a build went out). Online co-op
  compares the last build that changed the *game*, so Windows and Linux
  players still match when only one of them got an update.

### Ready-built and kit releases

**Ready-built Windows releases** (since 0.2.2-alpha.5; `launcher/setup.cpp`
"READY-BUILT"; what Unleashed Recompiled and Zelda 64: Recompiled do). The
`.zip` holds `program/` with the game already built, next to the installer,
plus `source/buildtools/python/` (Python's embeddable package, for the disc
tools) and `source/buildtools/prebuilt.txt`. The installer copies
`program/` in, extracts the player's `.iso` into `game/`, checks
`default.xex`, makes the icon from the disc and adds the shortcuts: nothing
is compiled on the player's PC, and the tools page asks only for the Visual
C++ runtime and the Vulkan loader. An update swaps `source/` and `program/`
and deletes the old build. The game is built on a PC with the disc (the
build reads `default.xex`, which never goes online), then packed with
`tools/make_release.sh --system windows --launcher <installer.exe>
--program <build folder> --python <embeddable Python>`; the packer takes
only the build's own files (exe, `.pdb`, SDK DLLs, `assets/`, `languages/`)
and refuses icons, `.xex` or `.rcf` files. The release is then uploaded
with `gh release create`: the workflow can't make this `.zip` (no disc on
GitHub's machines).

**The Windows build kit** (since 0.3.0, for building from source; `launcher/setup.cpp` "THE BUILD
KIT"). The `windows-sdk` job (`windows-parts.yml`, shared by both workflows) builds the SDK and collects
the tools; `make_release.sh --kit <folder>` packs them into `source/`. With
`buildtools/kit.txt` there, the setup skips the source download and the SDK
build, checks only LLVM, Visual Studio's C++ tools + Windows SDK, the Visual
C++ runtime and the Vulkan loader, and runs every step in Visual Studio's
environment over a CLEAN PATH (the kit, LLVM, Windows' own folders; outside
build variables removed). Every configure starts from zero (`ForgetConfigure`; not `cmake --fresh`, which
deletes the compiled files too, so each update would build everything). The
`windows-verify` job tests the `.zip` on a fresh Windows machine with
broken look-alike tools first on PATH before a draft release is made. A
developer clone (no kit) builds the SDK itself, as before.

**The Linux build kit and the AppImage** (`tools/linux_kit.sh`,
`linux-parts.yml`). The same idea, all the way: the kit also brings clang and
lld (`source/buildtools/llvm`) and the C and C++ headers and libraries they
build against (`buildtools/sysroot`, from Ubuntu 22.04), so the player
installs nothing, also where they can't (Steam Deck). clang finds its own
folder's `clang.cfg`, which points it at that sysroot: what the PC has
installed plays no part. Made on glibc 2.35, it runs on systems from 2022 on.
The PC's own C++ library is used if it's new enough for the game; otherwise
the kit's goes into `program/` (`setup.cpp` `NewestCxxSymbols`).
To make a kit by hand, with podman (SDK source = a copy with our patches
applied, `.git` files of its libraries included):

    podman run --rm -v $PWD:/repo:ro -v <sdk source>:/sdk -v <folder>:/kit \
      --entrypoint /repo/tools/linux_kit.sh ubuntu:22.04 all
    tools/make_release.sh --allow-dirty --launcher <folder>/launcher --kit <folder>
    tools/make_appimage.sh out/release/<version>/MindOverRecomp-<version>-linux-x86_64.tar.gz

(`linux_kit.sh launcher`, in the same container, makes the launcher.) The
AppImage holds the same files as the `.tar.gz`. An AppImage is read-only, and
this game is built in its folder and updates itself, so the first time it asks
where to go (`launcher/folder_page.cpp`; it suggests `~/Games`, or start it with
`--folder=<path>`), unpacks itself there once and starts the launcher in that
folder (`tools/release/AppRun`). Later updates happen in that folder: the AppImage
itself is never needed again.

**Windows: the installer** ([`launcher/installer.cpp`](../launcher/installer.cpp),
[`launcher/install.h`](../launcher/install.h)). It installs, updates and
uninstalls, nothing else (the game's settings are in its own Options).
Install: the player picks the `.iso` and a parent folder; the installer
makes `<parent>\Crash Mind over Mutant\`, installs the missing build tools
through winget, copies `source/` and itself in, runs the same setup steps
as the Linux launcher (disc, SDK, game), names the built game
`program\Crash Mind over Mutant.exe`, and registers an *Installed apps*
entry (`HKCU\...\Uninstall\MindOverRecomp`) plus Start menu shortcuts.
A picked folder that already holds a set-up, built game (an earlier
install, a 0.1.0 launcher folder) is taken over as it is: no new files, no
build, the `.iso` only if `game/` is missing (`install::ExistingGameAt`; a
0.1.0 `program/crash_mom.exe` is renamed). Started from inside an installed
folder it manages it (update, build again, uninstall); `--uninstall` runs from a copy in `%TEMP%` and can keep `user\`.
Headless runs for tests: `--check_tools`, `--install_tools`,
`--install_to=<parent> --iso=<file>`, `--check_install_to=<parent>` (a dry
run: what an install there would do), `--update`, `--uninstall --quiet`.

**The icon** is made during the setup from the player's disc
([`tools/make_icon.py`](../tools/make_icon.py): the game's own HUD portrait
of Crash as a mask, `MugshotCrashMask.tga`) into `program/crash_mom.ico` +
`.png`; on Windows it's written into the exe as its icon resource. No game
art is in the repository or the release.

After Setup the folder (Linux) also has `game/` (the disc's files), `program/` (the
built game, copied there from `source/out/`) and `user/` (saves, settings).
In a release, Setup's step 2 downloads the SDK version named in
`RELEASE.toml` (a shallow clone with its libraries, ~550 MB) instead of the
git submodule.

**Publishing:** a GitHub release tagged `v<version>` with both files
attached. **Updates:** the launcher reads
`releases/latest/download/release.toml` (quietly at start, or "Check for
updates" on the Setup tab); when it names a newer version, "Update to ..."
downloads the archive, checks its SHA-256, and swaps in the new `source/`
and launcher. Unchanged files keep their old dates (so the next build only
redoes what changed) and the build state (`out/`, `generated/default/`, the
SDK and its install) moves over; `user/`, `game/` and `program/` stay. The
launcher then restarts and rebuilds: a new SDK version is downloaded, new
patches re-applied on a clean SDK, and the game rebuilt and copied into
`program/` ([`launcher/update.h`](../launcher/update.h)). After the restart
the launcher opens on Play: the version's "What's new" and "Building the
game for this version..." (Play stays greyed until the build is done; the
rebuild runs whichever tab is open). The update panel shows the new
version's "What's new" before updating: the `### What's new in <version>`
section of `tools/release/RELEASE_NOTES.md` at its tag (from
raw.githubusercontent.com, or the feed's `notes_url = "..."`).
`--update_feed=file:///.../release.toml` tests an update from a local
folder. A developer clone updates with `git pull` instead.

The launcher links its C++ libraries in, but needs a C library (glibc) at
least as new as the system that built it: releases for older distributions
have to be built on an older system.

## Building on Windows

The installer does this on Windows (and installs each missing tool with
winget). By hand, the differences from the Linux steps:

* **Tools**: LLVM (clang 20+), CMake, Ninja, Python 3, Git, the Vulkan SDK
  (for `glslc`), and Visual Studio 2022 (or its Build Tools) with the
  **Desktop development with C++** workload and a Windows 11 SDK. Run every
  command from an **x64 Native Tools Command Prompt** (or after
  `vcvars64.bat`): clang uses Visual Studio's libraries.
* **Clone** with `git -c core.autocrlf=false -c core.longpaths=true`: the
  SDK patches need LF line ends, and some SDK paths are long. Git checks
  symbolic links out as small text files on Windows; the SDK's
  `libmspack` sources contain a few, which must be replaced by copies of
  their targets before building (Setup does it).
* **SDK**: preset `win-amd64`, plus `-DREXGLUE_USE_VULKAN=ON
  -DREXGLUE_USE_D3D12=OFF` (the SDK picks Direct3D 12 by default on
  Windows; the port uses Vulkan).
* **Game**: preset `win-amd64-relwithdebinfo`. Pass
  `-Drexglue_DIR=<repo>/thirdparty/rexglue-install/lib/cmake/rexglue
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF`: the SDK's install registers
  itself in CMake's per-user package list, and without these a build can
  pick up another folder's SDK.
* `game/` must be on an NTFS drive. In releases the build needs the disc's
  `default.xex` inside `source/game`: Windows gets a COPY of that one file
  (a directory junction there made Ninja stop with "untrusted mount point",
  Windows' redirection guard), Linux a symbolic link.

## Developer tools

| Tool | What it does |
|---|---|
| `tools/xiso_extract.py` | Unpacks an Xbox (360) disc image (`--list` to only list) |
| `tools/xex_info.py` | Dumps a XEX header: memory layout, SDK libraries, imports |
| `xexdis` | Disassembles any address range of the game code. Build with `--target xexdis`, run as `out/build/linux-amd64-relwithdebinfo/xexdis game 0x82300BA0 0x82300C00` |
| `src/debug_frame_capture.*`, `src/debug_input_script.*` | The `--debug_capture_dir` and `--debug_input_script` options above |
| `tools/play.sh [game flags]` | Playtest launcher: a fresh `logs/play-<date_time>.log` per session, reports crashes and error counts at exit, and how many F10 photos were taken (they go in `photos/`). `--dual`: two windows, the emulated picture in the main one and the native renderer's in a second one (F8 opens/closes it while playing) |
| `tools/guest_stacks.sh [secs]` | Runs the game under gdb, pauses it after *secs*, and prints which game function (`sub_XXXXXXXX`) every thread is in and what kernel call it waits on. First stop for any hang |
| `tools/ghidra_import.sh`, `tools/ghidra_decompile.sh <addr>...` | Pseudo-C of game functions from [Ghidra](https://ghidra-sre.org) (optional, see below) |

### Ghidra: reading game functions as pseudo-C (optional)

Ghidra decompiles machine code into C-like pseudo-code: easier to read than
`xexdis`'s disassembly when working out what a game function does. It needs:

1. **Ghidra 12.1.2** (Arch: `sudo pacman -S ghidra`, installed at
   `/opt/ghidra`; elsewhere set `GHIDRA_INSTALL_DIR`) and Java 21.
2. The **XEXLoaderWV** extension (Xbox 360 XEX loader by Warranty Voider,
   [zeroKilo/XEXLoaderWV](https://github.com/zeroKilo/XEXLoaderWV)), the
   release zip matching the Ghidra version, unpacked into Ghidra's user
   folder `~/.config/ghidra/ghidra_<version>_<release>/Extensions/`. The
   release name is in `/opt/ghidra/Ghidra/application.properties`
   (`application.release.name`): Arch's package says `DEV`, so its folder is
   `ghidra_12.1.2_DEV`, not `_PUBLIC`. In the wrong folder the import fails
   with "No load spec found".
3. `tools/ghidra_import.sh` once: imports `game/default.xex` (the loader
   decrypts and decompresses it; language `PowerPC:BE:64:A2ALT-32addr`) and
   runs the full auto-analysis into `out/ghidra/` (gitignored: the project
   holds the game's code).

Then `tools/ghidra_decompile.sh 0x82433510` prints the function containing
that address, named `sub_XXXXXXXX` like the generated code. Each call opens
the project read-only (~10-20 s). The pseudo-C is a reading aid: types are
Ghidra's guesses, and the generated C++ plus `xexdis` stay the reference.

## ReXGlue gotchas we hit (SDK nightly 0.10.0.9, Sep 2026)

The SDK moves fast and its wiki lags behind. What's different from the wiki:

* `rexglue init` takes `--project-name`, `--xex-path`, `--game-root` and
  `--project-root` (the wiki still documents `--app_name` / `--app_root`).
* The config file is `<name>_manifest.toml`, with per-exe settings under
  `[entrypoint]`. Function overrides go in `[entrypoint.functions]`, CRT
  mappings in `[entrypoint.rexcrt]`, and so on.
* `rexglue init` **lowercased** the absolute path it wrote into the manifest
  (`/home/<name>/documents/...`). That breaks on case-sensitive Linux file
  systems, so we use relative paths instead.
* The generated `CMakePresets.json` hardcodes `clang-20` / `clang++-20`
  (Debian-style names). We changed it to plain `clang` / `clang++`.
  Debian/Ubuntu users with only `clang-20` installed can set
  `CC`/`CXX` or edit the preset.
