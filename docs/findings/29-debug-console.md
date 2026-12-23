# 29. The debug console: asking the running game questions

Status: a developer tool (Linux), off unless `--debug_console=<socket>` is
given. The input recording it replays is on by default. Section 4 adds the
write watch (`who`: which code writes a value). Section 5 covers the Linux
crash reports built on the same pieces.

Test runs used to work one way only. A script could press buttons
(`--debug_input_script`, the live FIFO), but what happened next had to be read
from screenshots and log lines. Any question about memory ("what's at +80 of
the save manager?", "where is player 2?") needed a gdb run, which boots
slowly, can't attach to a running game, and pauses it. The debug console
answers instead: a command goes in, a reply comes back, and the game keeps
running.

![Teleport through the debug console](../images/debug-console-teleport.jpg)

*Crash on Wumpa Island, moved 10 units sideways and 6 up by `goto 1 ~10 ~6 ~`;
1.5 s later he has landed on the ground and the camera has followed. Both
pictures were taken by the console's `photo` command.*

## 1. How it works

`src/debug_console.cpp` listens on a Unix socket. `tools/mom.py` is the
client: each argument is one command, and the replies are printed. Every
reply ends with a line `@end ok` or `@end error <why>`, which the client
turns into its exit code, so shell scripts can chain commands safely:

```bash
tools/mom.py -s /tmp/mom.sock --wait-socket 20 "wait level 60000" players \
  "read [t1+44]+48 vec3" "lsright 1500" "wait ms 1600" photo
```

Each connection gets its own thread, so a long `wait` or `watch` on one
connection doesn't block commands sent on another.

| Command | What it does |
|---|---|
| `state`, `players`, `frontend` | level / front end / cheats; per player: character, titan, level, health, actor, position; the front end's current state and last exit |
| `eval`, `read`, `write` | address expressions; values (`u8 u16 u32 s32 f32 vec3 str wstr bytes`) |
| `wait ms / state N / exit / level / replay / <expr> <type> <op> <value>` | block until it's true (default timeout 30 s) |
| `snap <name> <expr> <bytes>`, `diff <name>` | save a memory range, then list every word that changed since (hex and float) |
| `watch <ms> <expr>:<type> ...` | values sampled once per game frame; one line per change |
| `pos [p]`, `goto <p> <x> <y> <z>` | where a player is; teleport (`~` keeps a coordinate, `~5` adds 5) |
| `photo` | F10; replies with the saved files once they're written |
| `fkey <Key>` | an app shortcut (F5 cheats, F6 controls, F9 renderer...) as if pressed |
| `flag <name> [value]` | a setting's value, or set it live like the Options screen (not saved; findings/41) |
| `replay <file> [from] [to]` | play back recorded presses (section 3) |
| anything else | a live input line, exactly like the FIFO's (`down`, `key Return`, `cheat god on`, `p2.start`) |

**Address expressions** are numbers, `+ - *`, `( )` and `[x]`, where `[x]` is
the 32-bit word at address x (a pointer chase). Names: `uber` =
`[0x8259B190]` (the game's central object), `game` = `0x825B0008`, `p1`-`p4`
= a player's Crash, `t1`-`t4` = the titan they ride. Every address is checked
readable first, because a read of an unmapped guest page would kill the game.
A bad address becomes an error reply.

Reads run on the console's own thread while the game runs, so a value can be
caught mid-update. `watch` avoids that: it samples at the end of each frame,
on the game's main thread (a PDDI frame-end listener, `src/pddi/intercept.h`).

## 2. What the console found while it was being built

* **When a level is playable.** "A level is played" (game state 5) turns true
  under the loading screen, and a photo taken then is the loading screen. The
  front end has a state for it: after a load it goes InGame (486) →
  ExitLoadingComplete → ExitGameRunning → **GameRunning (489)**, and pause
  menus leave 489 (pause = 868 in the test save). `frontend` reports the
  current state: the front end's decision dispatcher (`sub_8211AF40`) is
  asked about it every frame. Node numbers and names come from
  `fighttrees/Frontend.bfig` ([findings/24](24-save-system.md) s.6.4).
* **The level's fade-in.** At GameRunning the picture is still black. The
  front end (`uber +52`) **+144 counts from 1 down to 0** over about 1.2 s
  while the level fades in, and **+148** then counts the seconds since. Found
  with `snap`/`diff` of the front end during the fade, then confirmed by
  reading +144 next to photos: 0.98 = black, 0.49 = dim, 0 = full picture.
  `wait level` waits for GameRunning and +144 = 0.
* **The loading screen** is drawn by `CLoadingScreen`'s draw (`sub_8226BDA0`);
  `more_players::Loading()` is true while it was drawn in the last 250 ms.
* **Where a character's physics lives.** Writing a titan's world matrix
  position (actor +44 → +48) moves it, but Crash on foot snapped back on the
  next frame. Following every pointer in his actor found **actor +308 →
  `CPhysicsBehaviour`** (vtable `0x82032FC4`; its +88 points back at the actor,
  the same for player 2). It keeps its own position (+140) and velocity
  (+104), see [findings/22](22-ground-contact-high-fps.md). `goto` writes the matrix
  and the physics' position, and zeroes the velocity.

## 3. Input recording and replay

`src/input_record.*` wraps the game's controller read (`sub_824742F0`, the
XInputGetState wrapper; the save library already wrapped it). Each session
writes `<log name>-inputs.txt` next to its log, one line each time a
player's controller state changes, exactly as the game read it. This happens
after the port's own filters, so the device doesn't matter (pad, keyboard,
fake controller). Lines with `fe` mark the front end's exits, which helps to
find a moment in a long session:

```
20993 1 0000 0 0 32767 0 0 0      ms since launch, player, buttons, LT, RT, LX, LY, RX, RY
22593 1 1000 0 0 0 32767 0 0
19950 fe 486                      the front end took an exit to state 486
```

`replay <file> [from_ms] [to_ms]` feeds that part of a recording back in,
starting at once. Players the recording mentions get the recorded state, and
their real controllers are ignored meanwhile. A test that recorded a scripted
walk and replayed it into a fresh run of the same save showed every press
arriving within one frame (at most 20 ms) of its original time. The game runs
on real time, so where the character ends up is close but not identical
(about 5 units apart after 5 s of walking). A replay is good for "does this
sequence of moves trigger it", not for frame-exact reproduction. The
launcher's Report a problem adds each chosen session's recording to the zip.

## 4. Who writes there? (`who`)

The question that came up most while hunting bugs: some code changes a value
(a position, a camera distance, a flag), and which code is it? The console's
`snap`/`diff` show THAT a value changed, not WHO changed it. Before, the answer
meant gdb and a hardware watchpoint. Now:

```
who [p1+44]+48 12      watch player 1's position (x, y, z)
wait who 5000          until something writes there
who                    every writer so far
who stop               stop watching
```

`who` lists the writers, most frequent first. Walking right for 1.5 s:

```
watching: 0xF9FCCC80 (12 bytes); 291 write(s) so far
    97x  8217E9C8 (sub_8217E850+0x178)  stfs f0,48(r11)
         host __imp__sub_8217E850+0x772
         last: write #289 to 0xF9FCCC80 at 28545 ms, thread 69482: word 43B077BD -> 43B06F5C
         game stack: lr 8217E9A4 (sub_8217E850+0x154)
                     82103D38 (sub_82103C88+0xB0)
                     8221DD00 (sub_8221D730+0x5D0)
                     ...
                     8227C72C (sub_8227C5D8+0x154)     the frame function
                     8227B0D8 (sub_8227AEE0+0x1F8)     the main loop
    97x  8217E9D0 (sub_8217E850+0x180)  stfs f13,52(r11)
    97x  8217E9D8 (sub_8217E850+0x188)  stfs f12,56(r11)
```

One writer per coordinate, once per game frame, and the instructions are
exactly what the disassembler shows at those addresses. A second check: the
vblank counter `0x8258E460` (findings/07) named its writer as
`stw r11,-7072(r10)` in `sub_82433380` (the game's vblank callback), called
from D3D's vblank interrupt `sub_82310628`, 60 times a second. Both match what
was known.

### How it works (`src/debug/write_watchpoints.*`)

1. The 4 KB host page(s) holding the range are made read-only (`mprotect`).
   Reads go on as normal.
2. A write to such a page faults (SIGSEGV). Our signal handler checks the
   address. A write inside a watched range is recorded: old value, the host
   instruction, the guest's LR and its call stack. Either way, the page is
   made writable again and the CPU's trap flag (x86 EFLAGS.TF) is set in the
   faulting thread.
3. The write runs again, succeeds, and the trap flag stops the thread right
   after that one instruction (SIGTRAP). That handler protects the page again
   and records the new value.

Every write is caught, not only the first, and the game never pauses for
more than two signals. Graphics memory (the physical heaps, where the
characters' objects live) is also watched by the emulated GPU and the
texture cache. There the handler first runs the SDK's watchers
(`Memory::TriggerPhysicalMemoryCallbacks`, as the SDK's own handler does),
so their bookkeeping stays right.

The handler sits in front of the SDK's at the signal level. Joining the SDK's
handler list (`rex::arch::ExceptionHandler`) seemed the obvious way, but ours
had to come first in that list, so it had to be added before guest memory
exists. The first `Install()` into that list is what takes over SIGSEGV, and
`Runtime::Setup` installs its SEH emulation's SIGSEGV handler ("not inside a
`__try`: back to the default action and raise") right before it creates
memory. With the early install that handler stayed on top, and the game's
first ordinary GPU write-watch fault killed it.

### Naming the writer (`src/debug/host_symbols.*`, `guest_stack.*`)

- **The function**: the executable keeps its symbol table (about 62,000
  functions, each recompiled one as `__imp__sub_X` with its size).
- **The exact PowerPC instruction**: `llvm-symbolizer` maps the host address
  to a line of `generated/default/*.cpp`. In those files, every guest
  instruction is a `// <asm>` comment line followed by its C++. Counting the
  comments from the nearest anchor (`DEFINE_REX_FUNC(sub_X)` or a `loc_X:`
  label) gives the instruction's address: anchor + 4 x index. Checked against
  the `ctx.lr = 0x...` line the generator writes after every call: 7,881 of
  7,881 agreed. This needs a build with debug info and the generated sources
  on disk, which every build has, since the game is always built on the
  player's own computer.
- **The game's call stack**: the PowerPC back chain in guest memory (each
  frame stores the caller's stack pointer, and the return address sits 8
  bytes below it). It is read with `process_vm_readv`, which returns an error
  for unmapped memory instead of faulting. A frameless leaf function doesn't
  show up; its caller is the `lr` line.

### Limits

- Linux x86-64 only, and not under gdb (the debugger takes the SIGTRAPs).
- The kernel writing into a watched page (a file read straight into a buffer)
  doesn't fault: the read fails instead. Don't watch a buffer that is being
  loaded.
- Another thread writing to the same page during the single step isn't seen.
- At most 8 ranges and 64 pages. A page that also holds busy data costs a
  fault and a trap per write to it.

## 5. Crash reports on Linux

On Windows, a crash already wrote a named call stack to
`user/logs/crash-<date>_<time>.txt` (`src/crash_report.cpp`, DbgHelp). On
Linux a crash didn't even end the game. The SDK's SIGSEGV handler declined a
fault it couldn't place and returned, so the instruction ran again and
faulted again, forever. The picture froze and one CPU core sat at 100%
(`tools/play.sh --catch` was the way to find out where).

Now a last handler joins the SDK's list once the runtime is set up, so it
runs only when every other handler (MMIO, the GPU's write watches, the write
watch above) declined the fault. It retries the same fault 20 times, 1 ms
apart, in case another thread is just changing that page's state. Then it
writes the report to the same file, the terminal and the log, and lets the
game die by the same signal, **without a core dump**: `PR_SET_DUMPABLE 0`.
A core dump of the game's gigabytes of mappings can fill RAM and swap
while the system's dump service processes it. Under a debugger, the old repeat stays
so gdb can catch it.

A test crash, made by pointing the game's central object pointer
(`0x8259B190`) at `0x10` through the console:

```
CRASH: access violation (read of host 0x10000005c = guest 0x0000005C)
  thread 69482 "Main XThread (F"
  at sub_8227AEE0+0x6eb  [crash_mom+0xd0df2b]
  = inside the game's function sub_8227AEE0
Guest registers: r1 7018FB50  lr 8227B054  ctr 823687C8
  r3 825A56C0  r4 9DF3CA80  r5 00000035  r6 82369C20  r30 03327710  r31 825B0308
Game call stack (return addresses, innermost first; lr = the last call made):
  #0  8227A420  (sub_8227A3C0+0x60)
  #1  82300D3C  (sub_82300BA0+0x19C)
Host call stack (innermost first; the first frames are the fault handlers):
  ...
Original PowerPC instructions (generated sources + debug info):
  fault  0x8227B058  lwz r3,76(r8)
  called 0x8227A41C  bl 0x8227aee0
```

`lwz r3,76(r8)` with r8 = 0x10 reads guest 0x5C: the broken pointer plus 76.
Everything up to the file write runs inside the signal handler, without
allocating: the symbol table is loaded at startup, and text is built with
`snprintf` into a static buffer. The PowerPC instructions need
`llvm-symbolizer` and file reads, so a forked child appends them to the
already-written file. It is killed after 10 s if it gets stuck. The
launcher's Report a problem already packs `crash-*.txt` files.

**More in every report, on both systems (2026-12-23).** The first reports
from a Windows player (issue #42) had only host addresses, different in every
session. Now a Windows report also gives, per frame, the offset in the program
and the game's function (`[exe+0xB119DF = the game's sub_820B0B70]`), found
through the unwind table Windows keeps and the recompiler's function table: no
symbol file needed. Both systems add the game's side (`guest_stack::Report`):
all 32 registers, the game's own call stack, and 64 bytes of what each
register points at, which tells a deleted object from a wrong pointer. Older
Windows reports: `tools/read_windows_crash.py`. The Windows half is written
but not yet built or tried on Windows.

**`--debug_heap_junk_fill`** fills every memory block the game frees with
`0xDD` (`src/system/game_memory.cpp`). A deleted object normally keeps its old
contents until something else gets its memory, so code that still uses it
works by luck and fails much later, somewhere else. With the switch it fails
at once, and the report names it.

## 6. Exact runs: the fixed step, `track` and `compare_runs.py`

Section 3's replay was close but not exact, because the game moves the world
by the real time since the last frame (findings/07), and no two runs get
the same frame times. Comparing a 30 fps run with a 180 fps run, to find
what in the physics depends on the frame rate, was guesswork.

**One place hands out time.** The main loop (`sub_8227AEE0`) reads its
microsecond clock, subtracts the last pass's reading and turns that into
seconds:

```
0x8227B020  bl     0x8235aae0       ; clock (QueryPerformanceCounter, us)
0x8227B030  subf   r29,r11,r30      ; - the last pass's reading (+164)
0x8227B048  fmuls  f31,f12,f30      ; x 1e-6 = this pass's delta, s
0x8227B04C  fmr    f1,f31
```

That `f31` feeds the subsystem update (`sub_8227CE08`), the time manager and
the frame function's accumulated step (`sub_8227C5D8` +160 = the frame's
dt). The midasm hook `CrashMomPassDelta` at `0x8227B04C`
(`src/fixed_step.*`) answers exactly 1/N s there, and the frame-rate hooks
let every pass run its frame. Game time is then frame number / N.
`--fixed_step=N`, or the console's `clock fixed N [fast]` / `clock real`
(`fast` = no waiting between frames). With the fixed step on, `replay`
counts GAME FRAMES: each recorded change lands on a 30 Hz grid of game time
(tick = ceil(ms x 30 / 1000)), which 30, 60, 90 and 180 fps frames all hit,
so every run gets each press at the same game moment.

**`track <file> [frames]`** writes one CSV row per player per game frame
(at frame end): the physics position (+140), velocity (+104) and ground /
steep contact objects (variables at physics +39 / +40, findings/22), plus
the replay's own frame count and game time. **`tools/compare_runs.py a.csv
b.csv`** lines two tracks up on game time and prints where the paths part,
the biggest gap, ground contact losses per run and the end positions.

**First results** (Wumpa Island, a scripted 9.5 s walk with two jumps,
`--ground_grace_ms=0` so only the original's physics is measured):

| Runs | Result |
|---|---|
| 30 fps vs 30 fps (two launches) | identical to the last digit, all 286 frames |
| 30 fps vs 180 fps | part at 0.6 s, biggest gap 0.99 units (during a jump) |

The 30-vs-180 gap is mostly **reaction time**: a 180 fps run starts moving
and leaves the ground about two 30 fps frames earlier after the same press
(the game reads the controller one frame before it acts on it, and a frame
is 5.6 ms instead of 33 ms). The jumps themselves match: peak height
5.833 vs 5.823 and 6.118 vs 6.122 units above the same ground, the same
fall. One real difference: standing on the ground, the 180 fps body rests
0.03 units higher and keeps a small downward velocity (-0.25 to -0.47
units/s), where the 30 fps one has exactly 0. Same ground contact count
(2 losses, 2 gains each).

**Starting on the same world frame.** A replay of a real 48 s session in the
Ratcicle Kingdom courtyard first gave two DIFFERENT 180 fps runs: Crash's
body pops into place one frame after the first button press, and the
console's `replay` command landed on a slightly different game frame each
run, so the world was at another phase. What it took for two 180 fps runs
of a 44 s recording to come out IDENTICAL, frame for frame:

1. `--fixed_step` from launch, and the game's three clocks (`sub_8235AAE0`
   us, `sub_8235AB58` us 64-bit, `sub_8235ABC8` ms: dozens of gameplay
   callers) answering fixed-step time on the main thread, from a FIXED
   start value (the PC's clock differs every run) and without creeping per
   read (how often loading code reads the clock varies).
2. `replay ... onspawn`: start 1.5 s of game time after player 1's Crash is
   created, checked every frame. "Playable" (`onlevel`) is a fixed 166
   frames after the loading screen goes, but the loading screen goes when
   the loading THREAD is done: 10 or 11 frames after Crash appeared, so
   his animations were a frame apart between runs.
3. The pads' poll rhythm restarted on the replay's first frame.
   `sub_822744F0` polls when the millisecond clock is more than 16 ms past
   the last poll (object `[uber+56]`, last poll at +76): every frame at 30
   fps, every 3-4 frames at 180, a rhythm running since boot through
   loading screens of varying length. Two runs read the same stick change a
   frame apart until the replay reset it ("last poll" = 17 ms ago).

**The stair trip, measured.** Ground contact losses of the same replay,
grace off:

| | 30 fps | 180 fps |
|---|---|---|
| walking down the stepped slope (12.5-13.6 s, y 30.6 -> 26.8) | none | 111 ms, 133 ms, 133 ms (drops of 0.5-0.6 units) + short blips |
| flicker on flat ground (21.7 s) | none | five 5.6 ms losses in a row |

110-133 ms is about the time gravity (-60 units/s^2 for Crash) needs to
drop him 0.5 units: at 180 fps he walks off each step and falls down it,
where at 30 fps he stays on the ground all the way down. That long in the
air starts the fall animation: the "trip". Why 30 fps stays glued is the
next question (the reach check and the sweep, findings/22).

Two things to keep in mind:
- The ground grace (`--ground_grace_ms`, findings/22) counts WALL-CLOCK
  milliseconds and is on at every cap but 30: turn it off for exact runs.
- Work on other threads (streaming, sound) doesn't follow the fixed step.
  The walk above didn't need any; a long run through a level may.

## 7. The slow-load sampler, and the load that crawled (2026-10-30)

After a long session (a level played, the outfit chest used a dozen times,
Quit Game to the title), the title's own loading after the attract movie
took 23 s instead of 3-6 s. The game wasn't stuck: the front end sat in its
loading states (51 -> 52 -> 53) while the game's time per frame CLIMBED,
13 -> 30 -> 48 -> 88 -> 153 ms, every frame costing more than the last. Tests
didn't get anywhere near 23 s (3.3-6.9 s), so the log alone couldn't say why.

**The sampler** (`src/debug/slow_load_sampler.*`, on by default,
`--debug_slow_load_sampler`): while the front end is in one of those
states and three frames in a row take the game over 60 ms, a timer thread
signals the game's main thread every 2 ms for 4 s; the signal handler keeps
the host call stack (`backtrace`), and the log gets three lists: the
innermost game function of each sample (`sub_XXXXXXXX`), the innermost host
function, and the innermost host function outside libc (who made the
system call the thread was in). Once a minute at most; Linux only.

Run once on purpose (threshold lowered for the test) during that load:

| | |
|---|---|
| game functions | `sub_82300E98` 90% (the game's physical-memory allocation: MmAllocatePhysicalMemoryEx) |
| host | a libc system call 73% |
| outside libc | `std::basic_file::xsgetn` 67% (an `ifstream` read), `basic_file::open` 3%, `rex::memory::AllocFixed` 10% |

**The cause** (SDK): `rex::memory::AllocFixed` commits a range that is
already reserved with `mprotect`, but first made sure the range had no holes
by opening, reading and parsing all of `/proc/self/maps`, on every commit.
That file has a line per memory mapping; a long session (and the load itself)
splits the guest's reservations into ever more of them, so each of the
load's many commits read a longer file. `mprotect` already refuses (ENOMEM,
changing nothing) a range with unmapped pages, so the check went: SDK patch
`0018-commit-without-proc-maps`. The same load now takes 0.37 s.

## 8. Test recordings: marks, spawn lines, game-time stamps (2026-11-19)

Some places can't be reached from a save (a rope, a climbing wall, a moving
platform: the totems are far from them). For those a PLAYED session is the
test: recorded, then replayed, offline or online on two copies.

* `tools/play.sh --record-test` runs the game on a fixed 60 Hz clock from
  launch (`--fixed_step=60 --fps_cap=60`, ground grace off, the co-op camera
  following only player 1: `debug_camera_player1_only`, online branch).
* With the fixed step on, the recording's times are GAME time
  (frame x 1000 / 60), not wall-clock ms: every change lands on the frame
  it was read in.
* After each load the recording gets `# spawn <ms>`: where an `onspawn`
  replay of it starts (player 1's Crash + 1.5 s).
* F1 Tools -> **Mark this spot** (quick key F7) or console `mark [note]`
  writes `# mark <ms> <n> <note> | p1 x y z | ...`. A game-frame replay
  passing a mark logs `Input replay: at mark ...: player 1 at ..., recorded
  ... (N units apart)`: whether the replay still follows the session.

| Replay of a 15 s two-player recording (save 5) | Player 1 off at the last mark |
| --- | --- |
| offline, same build | 0.00-0.01 units |
| online, shared camera | 0.04 |
| online, own cameras, recorded with the usual co-op camera | 0.69-0.96 |
| online, own cameras, recorded with the camera on player 1 only | 0.07 |

The third row: online, player 1's stick turns by the host's own camera,
which frames only player 1; the recording's camera framed both players.
Recording with that same camera removes the difference.


## 9. The crash window: "The game has crashed" (2026-12-22)

A crash report helps only if it reaches a bug report. Players never open
`user/logs/`, so a crash looked like the window vanishing, and the files that
explain it (the report, the session's log, the button presses that led there,
the save, the settings) stayed behind. Now a crash opens a small window:

* **The game has crashed.** An apology, then what can go in a `.zip`, each a
  checkbox: crash details (always), this session's log, its button-press
  recording (`<log>-inputs.txt` and the other files named after the log),
  the settings (`settings.toml`, `controls.toml`), one save (off by default;
  a list, most recently played first), photos taken during the session (when
  there are any), and a box for what the player was doing.
* **Save as .zip...** opens the system's own save dialog
  (`SDL_ShowSaveFileDialog`: Explorer's Save As on Windows; on Linux the
  desktop's dialog through xdg-desktop-portal, else zenity), suggesting
  `crash-report-<date>_<time>.zip` in Downloads. After writing it the window
  offers **Show in folder** and **Report on GitHub** (the bug form).
* Text files have the home folder's path replaced by `~`; a log over 8 MB
  keeps its first 2 and last 6 MB. Nothing is sent anywhere.

![The crash window after a test crash (the game's central pointer broken through the debug console)](../images/crash-window.png)

Only crashes open it. Quitting, closing the window and Quit Game never reach
the crash handlers. `crash_window_on_crash = false` turns it off (the
`crash-*.txt` file is still written); under a debugger it never opens.

**A second process.** A crashed process can't safely draw: the fault may
have hit inside the heap, the graphics driver or a lock the UI holds, and on
Linux the report is written from inside a signal handler. So the handlers
only start a **new copy of the same exe** with
`--crash_window=<crash-*.txt>` and the paths of the session's files
(`src/ui/crash_window.h`). That copy sees the flag in `CrashMomApp::Create`,
before any of the game is set up, shows the window and ends. No extra file
ships.

* Linux: the command line is built at startup (`crash_window::Prepare`), so
  the handler only formats one argument and calls `fork` + `execv`. The
  child clears its signal mask first (the handler runs with the crash signal
  blocked, and `exec` keeps the mask), calls `setsid` so it outlives the
  dying game, and closes every inherited file but 0-2.
* Windows: `CreateProcessW` from the unhandled-exception filter (out of the
  game's job when allowed), then `TerminateProcess`, so Windows' own
  "stopped working" box doesn't open on top.

**Drawing it.** The SDK builds SDL with its 2D renderer off
(`SDL_RENDER OFF`), so the window uses SDL's GPU API over Vulkan with ImGui's
`imgui_impl_sdl3` + `imgui_impl_sdlgpu3` backends, compiled from the SDK's
ImGui source (the release workflow packs those four files into the
prebuilt SDK's `sdk-headers`). Without them the window falls back to a
system message box naming the report file. Two Wayland details: a window
that isn't on screen never gets its frame callback, so a vsync'ed present
waits forever. The window presents with mailbox or immediate mode and takes
frames with the non-waiting `SDL_AcquireGPUSwapchainTexture`.

**Other fatal signals (Linux).** The report used to cover only what reaches
the SDK's SIGSEGV / SIGILL handler. A C library heap check (`abort()`,
SIGABRT), a bus error (SIGBUS) and an integer division by zero (SIGFPE) ended
the game with no report at all. They now get a shorter report of the same
kind (signal, thread, the game's registers and call stack on a game thread,
the host stack), the crash window, then the same signal without a core dump.

Testing without a crash: `--crash_window=<any crash-*.txt>` opens the window
on that file; `--crash_window_screenshot=<png>` (also passed on by a game
started with it) saves its picture after a few frames and closes it.
