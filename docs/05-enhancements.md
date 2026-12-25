# Enhancements: what only this port adds

Some of this project is what any good PC port is expected to do: run
natively, at higher frame rates, with keyboard and mouse, drawn by a
renderer of its own. That work is tracked in the
[README](../README.md#-features) and the
[roadmap](03-roadmap.md).

This page is for the rest: **big additions the Xbox 360 game never had**,
unique to this port. Each one is optional; the game still plays as the
original if you don't use it.

Status: ✅ done · 🧪 in testing · 🔧 in progress · 📋 planned

| Enhancement | Original game | This port | Status |
|---|---|---|---|
| [More saves, with names](#more-saves-with-names) | 3 save slots; a save's name is typed once, at New Game | as many saves as you like, in the game's own Load / Save Game screen; rename and delete | ✅ done |
| [Up to four players](#up-to-four-players) | two-player co-op | four players together on one PC: Players screen, outfits, HUD, a camera that frames everyone | 🧪 in testing |
| [Subtitles](#subtitles) | no subtitles | the spoken lines as text, in the game's font; Options -> Accessibility: on / off, size, box opacity, speaker names | 🔧 in progress |

## More saves, with names

✅ Done, in every release ([findings/24](findings/24-save-system.md) section 6).

The original Load Game / Save Game screen shows three slots, and a save's
name (shown at the top of its slot) is the name typed when starting a New
Game. In the port:

* **As many saves as you like, in one list.** The screen keeps its three
  panels, but they are a window onto a list of every save, the one played
  most recently on top: move down past the bottom panel and the list
  slides up. With one or two saves, they sit in the middle of the screen.
* **Saving**: "Create New Save" comes first and previews the new save
  (today's date, your play time, %, difficulty and the picture of where you
  are); the cursor starts on the save you're playing. Picking it opens the
  name screen first, with your game's name in it to keep or change (Back =
  don't save). Overwriting a save keeps that save's name. **New Game**
  creates its own save at once, named what you typed: no slot to pick,
  nothing to forget.
* **Rename**: on a save, press **X**: the game's own name screen opens
  (the on-screen keyboard of New Game) with the save's name in it, up to
  16 letters, so a controller can type too. It works in every level too:
  there the keyboard shows over the level, like the in-game save list (the
  game keeps that screen only in its menus and in Crash's house; the port
  adds a rename screen of its own to the game's menu logic and the keyboard
  to the in-game menus, built from your own game files at startup). On the
  name screen, **X** erases a letter. From the Tools menu (**F1**), a quick
  box to type a name instead.
* **Delete**: press **Y** (or the Delete key) and answer the game's own
  question ("Are you sure you wish to delete this save file?"). The save isn't
  destroyed: it moves to a "Deleted saves" folder next to the saves, out of
  the game's sight, and can be moved back by hand.
* The screen's button prompts say so: "Rename X" replaces the Xbox's
  "Storage Device", which means nothing on a PC, and "Delete Y" fills the
  empty spot above "Back".

![The save list: five saves, after sliding down, and "Create New Save" with its preview](images/save-library-list.jpg)

![The new prompts, and the game's own name screen opened by X](images/save-library-rename.jpg)

![In game: the same keyboard over the level](images/save-library-rename-in-game.jpg)

![Create New Save: name it first, X erases a letter](images/save-library-name-new-save.jpg)

Why it was possible without rebuilding the screen: the game only ever
thinks in slots 1-3, but a slot becomes a file in a single small function,
and the screen re-reads its three files every time it opens. Changing which
files sit behind the three slots is enough; the list slides by changing
them and redrawing the panels.

Off: `--save_library=false` (the game's own three slots).

## Up to four players

🧪 Playable, in testing: four players play together on one PC
([findings/26](findings/26-more-local-players.md)); the co-op camera is the
experimental part ([findings/28](findings/28-coop-camera.md)).

The original has drop-in co-op for two: a second player presses START to
join, as the mask floating next to Crash, and leaves again from their pause
menu. In the port, up to four players do the same: a press on a free
controller joins as the next player, and **Back** in the pause menu drops
that player out. The **Players** screen (pause menu, or **Extras** in the
main menu) shows who plays with what, moves a controller to another player
and picks each player's button pictures. There are no profiles or sign-in:
who plays is simply which controllers play
([findings/32](findings/32-native-saves-and-profiles.md) section 4).

How it works: the game keeps each player's state and controller in small
tables built for exactly two, read in a few dozen places (joining, the mask,
spawning, the HUD, gameplay). The port gives those tables room for four
players, and every level gets a third and fourth player (`--local_players`,
default 4; 2 = the original's two), who join like player 2. Players 3-4 run,
fight and jack titans like the first two
([findings/26](findings/26-more-local-players.md) section 11). Masks work for more than two: a player turning into a mask rides the
nearest Crash on foot, and one Crash carries up to three masks (section
12). Level changes work with four players; masks follow their host when it
turns into a mask, return to the same player in the next level, and any
player can turn into a mask while another one already is (section 15). An
audit opened 17 "for each player" loops (cutscenes, trigger volumes,
rumble, unlocks) to all four players (section 16). Players 3 and 4 have
their own HUD in the bottom corners (portrait, bars, mojo count, combo
multiplier, "Join Game"; nothing changes with two players), their own combo
meters, lock-on arrows, counter prompts and aiming reticles (sections
17-19). With three or four players, each player's "counter now" Y (a
titan's heavy attack) stands beside that player's own HUD, a little smaller;
the pause menu says "P3 Paused" / "P4 Paused"; players 3-4's "Please Wait"
countdown shows in their corner (sections 26-27). Players 3 and 4 wear
markers of their own over their heads, a "3" and a "4" drawn for the port
in the style of the game's "1" and "2" (after *Crash of the Titans*'
save-slot numbers; `assets/markers/`, section 29), and get their own paw
prints on the loading screen, green and purple, once they have joined
(section 28). The camera frames every player in game: it looks at the
centre of the group and backs off until everyone is in the picture, instead
of following one player; with three or four players it leans toward the
biggest group while still keeping the others in view (experimental, needs
extensive testing: [findings/28](findings/28-coop-camera.md)). Any player can drop out and join again, player 1 included,
as long as someone else stays in game (sections 30-31). A player whose
controller disconnects (or is moved to another player on the Players screen) no longer
leaves a pause menu only that controller could close: the game pauses and
its own question box says so; any player can drop that player out, and once
the controller is back that player presses a button to resume (section 33). Still being tested: the camera in fights, titans, bosses and
tight spaces.

Every player has their own outfit (findings/46): the chest in Crash's house
offers all of them to everyone (Crash's outfits, Carbon Crash, Coco and her
Old School look, player 1 included), Back turns to the next player's page,
Crash also comes in six colours for anyone (red, yellow, green, blue,
purple, pink, after the Crash of the Titans short "Have Another"); player 2
stays the original white Carbon Crash by default, players 3-4 start green
and purple, the hair follows every outfit, and each coloured Crash spins in his own
colour.

![Four players in their outfits, and player 3's page at the chest](images/outfits-four-players.jpg)

![Players 1, 4 and 3's markers](images/markers-players-three-four.jpg)

![Four players, each "counter now" Y beside its own HUD](images/four-players-counter-prompts.jpg)

## Subtitles

🔧 In progress ([findings/63](findings/63-subtitles-research.md)). The
original has no subtitles and its disc has no dialogue text, so every line
is transcribed. Shipped so far, in English: the story cartoons, the in-engine
cutscenes, Aku Aku (and his tutorial hints) and the characters you talk to.

Options -> **Accessibility**: Subtitles (off by default), Subtitle Size,
Subtitle Background (how opaque the box behind the text is) and Speaker
Names. Changes show at once, and the tab shows a sample line. The
subtitles are in the game's text language, English where a line has no
translation. They are part of the game's own picture, at most two short rows
at a time, always in the same place: clear of "Skip" and of the game's message
bar, and gone while the pause menu is up.

Translations: Brazilian Portuguese (a draft); other languages later.

