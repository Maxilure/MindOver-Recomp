<!--
  RELEASE NOTES: this file is the text of the GitHub release page (the
  release workflow passes it to `gh release create --notes-file`).

  Layout, one release at a time:
  - "What's new in <version>": ONLY this version's changes. Older versions'
    changes are not repeated here: they stay on their own release pages,
    linked from "Changelog" at the bottom (add the previous version there).
    The Changelog lists only releases of the SAME line (0.2.x lists 0.2.0,
    0.2.1, ...): older lines aren't mentioned.
  - The heading must stay exactly "### What's new in <version>" with no
    other heading inside it: the launcher/installer shows that section as
    "What's new" and stops at the next line starting with "#"
    (launcher/update.cpp WhatsNew).
  - HTML comments like this one are hidden on GitHub and outside that section.
  - tools/release/notes/v<version>.md = the text of each PUBLISHED release
    page, as it is on GitHub (copy it there after publishing or editing one;
    `gh release edit v<version> --notes-file tools/release/notes/v<version>.md`).

  - Inside "What's new" the changes are grouped under BOLD LABELS
    (**New**, **Fixes**, **Changes**), not "####" headings: a heading line
    would end the section the installer shows.

  0.3.0-alpha comes after 0.2.2-alpha (branch release-0.2.2): every fix of
  0.2.2 is in 0.3.0 too, so they are NOT listed again here (one line points
  at 0.2.2's page). Changelog: the previous line's first release (0.2.0)
  plus 0.2.2 (what 0.3.0 builds on). VERSION.txt already says
  0.3.0-alpha (experimental builds count towards it).
-->

**Mind over Recomp** is an unofficial, fan-made native PC port of the Xbox 360
game *Crash: Mind over Mutant*. It is not affiliated with or endorsed by
Activision or the game's other owners.

> ⚠️ **Alpha:** playable, but expect bugs, crashes and rough edges. Keep a
> copy of your `user\saves` folder.
>
> **You need your own disc.** The game's files come from an `.iso` of your
> own Xbox 360 disc of *Crash: Mind over Mutant*: the installer
> extracts them. No game files are included. **USA version only**: the
> European (PAL) release is not supported.
>
> **Windows only** for now. Linux comes later; until then, Linux players
> stay on [0.1.0-alpha](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.1.0-alpha).

### What's new in 0.3.0-alpha

**New**

- **"The game has crashed" window.** If the game crashes, a small window
  now opens to say so, and offers to pack a crash report into one .zip
  file with the system's own Save dialog: the crash details, the session's
  log and button presses, your settings and, if you tick it, a save (you
  pick which). Attach the .zip to a bug report; nothing is sent by itself.
- **Widescreen at any shape.** With **Renderer: Native Only**, the picture
  can be wider than 16:9, up to 32:9: wider screens show more of the world
  at the sides, and nothing is stretched. **Options → Display → Aspect
  Ratio**: Match Window, 4:3, 16:9 (original), 21:9 or 32:9 (4:3 = the
  game's own mode for 4:3 TVs, menus and HUD included). **Widescreen HUD**
  keeps the HUD where the game has it, or moves its corners to the screen's
  edges.
- **Sliding menus fade on wide screens.** The pause menu and other panels
  that slide in and out now fade as they slide, gone by the edge of the
  16:9 area, instead of staying visible at the sides and vanishing at once.
- **The main menu's frame fills wide screens.** On a picture wider than
  16:9 the main menu's purple frame, its cyan backdrop and the door that
  opens onto it now reach the screen's edges, the way the game itself
  rearranges the frame for 4:3 and 16:9 TVs, instead of stopping at the 16:9
  area with black beyond.
- **Window Mode: Borderless Window.** **Options → Display → Window Mode**
  gets a third choice: an ordinary window without a border that covers the
  whole monitor, treated by the system like any other window.
- **Recording and screen sharing on Windows.** The game asks the graphics
  driver not to take the whole screen for itself, which could leave Medal,
  Discord or OBS with one frozen picture while the game went on.
- **Resolutions in pixels.** **Options → Graphics → Resolution** lists real
  sizes at the shape in use (for example 2560 x 1080 at 21:9), plus Match
  Window.
- **Level-ups on a card.** A level-up no longer pauses the game on the
  "Level Up!" screen: it shows on the same card as the achievements, with
  the upgrade's name, the count ("3/32", or "2/5" for a titan) and the
  game's own upgrade sound, while the character who levelled up stands on
  the card playing the screen's level-up animation, and play goes on. **Options → Display
  → HUD → Level Ups: Screen** brings back the original screen.
- **Voodoo dolls get their own card.** The game's messages at the bottom of
  the screen (voodoo dolls, missions, concept art unlocked) now use the
  same card as the achievements, and a voodoo doll you pick up turns on the
  card in 3D, standing out over its top edge. Each of the seven doll kinds
  shows its own doll. The counter ("1/13") sits on the card's right, and
  long messages scroll. **Options → Display → HUD → Messages: Original**
  brings back the game's wide bar.
- **Controllers read by the port itself.** Controller buttons, sticks and
  vibration now go straight through SDL instead of the emulated Xbox input
  service (contributed by zanettevini). `--native_controller_state=false`
  brings back the old path.
- **Vibration strength.** **Options → Controls → Vibration**: Off, Low (the
  original's, the default) or High (twice as strong).
- **Movie volume.** **Options → Audio → Movies** sets how loud the movies
  play (the intros and the story cartoons). The game never applied its
  volumes to them; they start at 3 stars like the other volumes.

**Also in this version:** every fix of
[0.2.2-alpha](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.2.2-alpha)
(the installer's CMake and minimize fixes, dig spots with 3-4 players,
keyboard and mouse always on player 1, volumes on the title, the mouse
cursor for controller players, achievements and messages, text colours,
shiny surfaces) and its faster CPU work (native skinning, renderer trims). Also the fixes of
[0.2.2-alpha.2](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.2.2-alpha.2)
(no Tracy DLL in the SDK build, an antivirus hint, the version in the
installer's title) and of
[0.2.2-alpha.3](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.2.2-alpha.3)
(the build uses exactly the Python, Ninja, Git and shader compiler the
installer's check found) and of
[0.2.2-alpha.4](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.2.2-alpha.4)
(the SDK's libraries download without Git's shell, with advice if another
Git step can't start its helpers) and the new installer of
[0.2.2-alpha.5](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.2.2-alpha.5)
(the game comes ready-built: installs in a minute or two, updates from
inside the installed copy with **Update now**, the previous version kept
and put back when an update fails).

**Fixes**

- **Split screen: a mask sees the dig.** A player riding as a mask now sees
  their host's digging circle.
- **Split screen: other players' mojo.** Mojo collected by another player no
  longer flies (or glows) across your view; only the collector sees it fly
  to their portrait.
- **Messages stay longer.** Every message on the message bar (voodoo dolls,
  achievements, level-ups...) stays on screen 2 seconds longer.
- **Co-op: the game closed when the level-up screen opened after player 1
  had dropped out** (GitHub issue #40). The screen asked the player who
  had left for an answer. Fixed; a dropped-out player 1 also no longer
  owns menus' button pictures, and the level-up screen shows the player
  who is still in.
- **Sharper card glass.** The achievement card and the Achievements list's
  cards use the game's larger glass picture: thin, clean edges instead of
  a thick, blurry rim.
- **Clean glass helmets on every Stinky.** Enemy Stinkies and the Stinkies
  in cutscenes had patchy helmets: the glass broke into lighter and darker
  triangles. A bug of the original game: only the Stinky a player rides got
  the extra drawing step that keeps the glass one smooth surface. Every
  character gets it now. `fix_glass_depth_pass = false` in `settings.toml`
  brings the old look back.
- **Co-op: Tutorials for players 3 and 4.** A third or fourth player riding a
  titan now sees that titan's moves under **Pause -> Tutorials** (it showed
  Crash's pages), and their jack no longer replaces player 2's entry.
- **No more "super Crash".** Crash on foot could crack or break objects
  that only a titan should break (stone slabs, ice formations, depleted
  Wumpa plants). Two bugs of the original game: after a respawn, objects in
  areas Crash had left lost their protection until their next hit, and
  Crash's counter attack (dodge + heavy attack against a titan) hits harder
  than these objects allow, so a counter that swept one broke it. Both are
  fixed; `fix_breakable_protection = false` and
  `fix_titan_only_strength = false` in `settings.toml` bring the originals
  back.
- **No more tripping on bumpy slopes above 30 fps.** Running down uneven
  ground at a high frame rate, Crash kept dropping into his fall animation for
  a split second. The game remembers which triangle of the ground it is
  standing on; at high frame rates Crash could step onto the next triangle
  without touching it, and the game let go of the ground. The ground contact
  now moves on to the next triangle the way it does at 30 fps. Real ledges
  still drop him. Measured on a slope in the Ratcicle Kingdom: 5 false falls
  at 180 fps before, none now, none at 30.
- **Fewer split-second falls on stairs above 30 fps.** Walking down steps,
  Crash's body rides over each step's edge, and at high frame rates the game
  kept dropping his ground contact between touches of the edge. The contact
  now stays while he has touched the ground within one of the original's
  frames. Measured on test stairs: at 60 fps as few as at 30, at 180 fps a
  third of before (the short ground grace covers the rest).
- **Tilting and rolling platforms behave the same above 60 fps.** The
  icebergs that tip under Crash's weight and the platforms that roll as he
  walks on them (the Ice Kingdom's stone wheel and "donut", Wumpa Island's
  tilting prop, the spinning sphere and gears...) reacted much more slowly
  at high frame rates: their physics counted the frame time twice. At 180
  fps an iceberg tipped half as fast and the stone wheel turned a third as
  fast as at 30 or 60. They now move the same at every frame rate; at 30
  and 60 nothing changes. `tilting_platform_fix = false` in
  `settings.toml` brings the old behaviour back.
- **Crash when switching to some titans (Windows).** Taking control of
  certain titans, such as the electric one in the ice cave on the way to the
  School of Evil, could crash the game on Windows
  ([#25](https://github.com/Maxilure/MindOver-Recomp/issues/25)). The cheat
  menu's background check of each player's titan read memory the game had
  only set aside, not filled. All of the port's own memory checks now skip
  such memory. The crash happened even with the cheat menu never opened.
- **No stray attack after the "controller disconnected" box.** Closing it
  with a key (player 1 carrying on with the keyboard and mouse) or with Y to
  drop a player out made Crash do a heavy attack, or whatever the held key
  does in play. A controller's button that closes the box now does nothing
  more until it's let go. The keyboard no longer pretends to be a
  controller at all: its keys reach the game as the game's own actions
  (jump, heavy attack, menu confirm...) and movement values, and a key
  pressed in a menu is only ever a menu key. `keyboard_events = false` in `settings.toml`
  brings the old way back.
- **Extras in the main menu with the mouse.** A click on **Extras** could
  also open **Players** right after, mostly at high frame rates. The list
  now waits until the Extras items have slid in.
- **Controllers keep playing under the pointer.** With the mouse pointer over
  a tool window (Tools, Cheats...), every controller stopped until the
  pointer left the window. Controllers now always play; the keyboard and
  mouse still pause while a tool window uses them.
- **Level-up screen with player 1 dropped out.** When player 1 had dropped
  out and another player levelled up (or used the cheat **Max level**), the
  game crashed as the level-up screen opened. The players still in now
  answer it.
- **Spawning many enemies.** The spawn cheat stops with "too many things in
  the level" before the game's object table is full, instead of crashing
  after a hundred or so enemies.
- **Debug overlay.** **Tools → Debug overlay** crashed the game as it opened.
- **Every enemy is drawn.** With more than about 16 characters in one area,
  the extra ones were invisible (only what they carried showed, like a
  coconut). The game's per-area lists now grow when full, and the graphics
  buffer they draw from is bigger. Normal fights never reached the limit.
- **Loading after quitting a busy level.** With many enemies defeated (their
  mojo left behind), loading a save after **Quit Game** could crash. Leftover
  pickups still pointed at the old level's areas; they now find their place
  in the new one.
- **Aku Aku finishes his sentence.** A new hint from Aku Aku no longer
  cuts off the line he is still speaking: it waits until that line has
  ended. The Xbox 360 game cuts it (**fix_speech_cut_off** in
  `settings.toml` brings that back).
- **Spike's jacking sound plays once.** Jacking Spike (or Spike in the Hero
  levels) played the jacking sound twice; every other titan plays it once.
  The Xbox 360 game does the same: Spike's move data lists the sound twice.
  The port now plays it once (**fix_spike_jack_sound** in `settings.toml`
  brings the original back).
- **Coco keeps hold of her wrench.** On Wumpa Island, walking up to Coco
  made the wrench in her hand swing out behind her shoulder until you talked
  to her or walked away. The Xbox 360 game does the same: the animation she
  plays when she notices Crash was made without the wrench. It now stays in
  her hand (**fix_held_props** in `settings.toml` brings the original back).
- **The level-up screen shows your outfit, in the area's light.** Carbon
  Crash, the coloured Crashes and the coloured looks appeared as plain orange
  Crash on the level-up screen, and the character there (titans too) looked
  dimmer than in play. It now wears the player's outfit and is lit like that
  character in the world. In co-op it shows the player who collected the
  mojo that brought the level-up, in their outfit (it was always player 1).

**Changes**

- **No emulated Xbox 360 GPU any more.** The port's own renderer is now the
  only one: the port reads the game's graphics commands itself, and the
  emulated GPU does no work at all. The **Renderer** row in Options shows
  **Native Only**. The emulated picture is still there for comparing, as a
  launch setting: `renderer = "emulated"` in `user\settings.toml` (then
  Options and the **F1** Tools menu switch pictures and open the second window
  as before).
- **Much more memory for the game's graphics.** On the Xbox 360 every one of
  the game's memory pools sat inside the console's 512 MB of graphics-capable
  memory. With the port's renderer the game's main memory now lives
  elsewhere, leaving 135 MB more for textures and models: all of Wumpa
  Island can now be loaded at once with room to spare (it used to run out
  of memory and crash). And none of the game's own memory pools can run out
  any more: one that fills up grows into spare memory instead of failing.
  With the emulated picture the console's limits stay.
- **Much less work for small graphics cards.** The renderer now looks at the
  whole frame before drawing it and leaves out everything that never reaches
  the screen. The picture is the same, for about 25-50% less GPU time in our
  tests on Wumpa Island at the default settings.
- **Controls answer sooner on slow graphics cards.** When the graphics card
  can't keep up, the game now waits for it before reading the controller, not
  after: about half the delay at the same frame rate.
- **Native Only is faster and uses less CPU.** While the port's own renderer
  shows the game, the game no longer builds Xbox GPU commands for its draws
  and the emulated GPU no longer works through them: about 10% more frames
  per second when uncapped, and most of a CPU core freed, which helps most on
  processors with few cores.
- **Half a CPU core freed on Linux.** A background sound thread kept a core
  half busy while it only waited for work; it now sleeps while it waits.
- **The port answers the game's questions about the console itself.** The
  TV mode, video settings and start-up checks the game asks an Xbox 360 for
  now come from the port, always the same: an old display setting in a
  settings file can no longer change what the game is told.
- **No more Xbox system messages.** The game's checks for the Xbox
  dashboard's own music player (asked every frame) and its friends-list
  status are answered by the port: nothing changes in play, hundreds of
  emulated Xbox calls a second fewer.
- **A clear message when a game file can't be read.** The Xbox 360's
  "disc is unreadable" box is now a PC message: one of the files in the
  `game` folder may be missing or damaged, and the installer can repair
  them. The game's last Xbox notification setting and its network start-up
  (the game has no online features) are answered by the port too.
- **Button styles named after their controllers.** In **Options → Controls
  → Controller Icons** and on the **Players** screen: **DualSense**
  (was PlayStation 5), **DualShock** (was PlayStation 4) and **Joy-Con**
  (was Switch). Xbox 360 and Xbox Series keep their names. Your choice is
  kept.
- **Brazilian Portuguese checked by a native speaker.** Every new 0.3.0
  text (widescreen, resolutions, Cursor Fades, the message card, the
  installer) is translated by a person, month names in the save dates start
  with a capital letter, and the Renderer choices read **Apenas Nativo** /
  **Apenas Emulado**. Older texts are corrected too: a missing verb in the
  Players screen's "moving" line, the **Sharpest** / **Softest** choices,
  the HUD and voodoo doll descriptions, and the same words everywhere
  (**anti-aliasing**, **port**, **Aumento de nitidez** for Sharpening).
  Thanks to [zanettevini](https://github.com/zanettevini)
  ([#9](https://github.com/Maxilure/MindOver-Recomp/issues/9),
  [#22](https://github.com/Maxilure/MindOver-Recomp/pull/22)).

### Install or update

- **New install:** unpack the `.zip` anywhere and start
  **Mind over Recomp.exe** (if Windows warns about an unknown program:
  **More info → Run anyway**). Choose **Install the game**, pick your
  `.iso` and a folder (**~8 GB free**, an NTFS drive, not OneDrive), then
  **Next: install**. It takes a minute or two. Then start
  **Crash Mind over Mutant** from the Start menu.
- **Already installed (0.2.2-alpha.5 or later):** open **Mind over Recomp**
  from the Start menu and press **Update now**. Older installs: the
  **Update to …** button there, or the new release's installer (**Update an
  installed game**). Close the game first.

**Download:** `MindOverRecomp-0.3.0-alpha-windows-x86_64.zip` (Windows 10 / 11,
64-bit). `release.toml` only tells older versions that an update exists;
you don't need it.

### Help and bug reports

- Already known: [Known issues](https://github.com/Maxilure/MindOver-Recomp/blob/main/docs/06-troubleshooting.md#known-issues).
- Common problems and fixes: [Troubleshooting](https://github.com/Maxilure/MindOver-Recomp/blob/main/docs/06-troubleshooting.md).
- Found a bug? Fill in the
  **[bug report form](https://github.com/Maxilure/MindOver-Recomp/issues/new/choose)**
  and attach the `user\logs` folder from the game's folder. If the
  installer fails, it opens the form and that folder for you.

### Changelog

- [0.2.2-alpha.5](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.2.2-alpha.5):
  the game comes ready-built (installs in a minute or two), updates from
  inside the installed copy, the previous version kept.
- [0.2.2-alpha.4](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.2.2-alpha.4):
  installer fix (the SDK's libraries download without Git's shell, which
  can't start programs on some PCs).
- [0.2.2-alpha.3](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.2.2-alpha.3):
  installer fix (the SDK build no longer picks Windows' Store shortcut for
  Python).
- [0.2.2-alpha.2](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.2.2-alpha.2):
  installer fix (the SDK no longer builds the Tracy DLL an antivirus removed),
  the installer's version in its window.
- [0.2.2-alpha](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.2.2-alpha):
  installer fixes (CMake from Visual Studio, minimized installs), co-op and
  menu fixes, a faster game on the CPU.
- [0.2.0-alpha](https://github.com/Maxilure/MindOver-Recomp/releases/tag/v0.2.0-alpha):
  Windows installer, Options screen, keyboard and mouse everywhere, Players
  screen and outfits for co-op, achievements, many co-op fixes.
