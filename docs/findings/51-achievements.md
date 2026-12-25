# 51. Achievements: one record for the whole game, a notification in the game's look

![An achievement notification, and its Options rows](../images/achievement-notification.jpg)

The Xbox 360 kept achievements for the player's profile and showed its own
pop-up (the console's "Achievement unlocked" toast). Neither exists on a PC.
The port keeps them itself (`src/achievements/achievements.*`):

* the game's own 48 achievements, earned exactly when the
  original earns them;
* **one record for the whole game**, whatever save is played, as on the
  Xbox: `<saves folder>/achievements.toml`;
* a **notification** in the game's own look at the **bottom centre** of the
  picture, with one of the game's own jingles (stinger_reward).

## 1. Where the achievements come from

`default.xex` carries the title's data: an XDBF block (the "SPA") with every
achievement's id, name, description, locked description, picture id and
gamerscore, in every language the game shipped, plus the pictures as PNGs.
The SDK reads it at start-up (`KernelState::LoadAchievementsData`, in the
language of `--user_language`). The port takes the list from there
(`rex::system::AchievementInfo`) and the pictures through the SDK's
`AchievementIconCache`. All of it is read from the player's own disc at run
time; none of it is in the port.

The ids are not 0-47: they run from 17 to 78 with gaps (17 "Stone Cold
Crash", 70 "Neo Is Getting Angry", ...). The console command
`achievement list` prints the whole list with each one's state.

Their texts follow the player's text language since 2026-10-31: the title
data's own words in English, German, French, Spanish and Italian, the game's
in-game list (the one the other consoles show in their pause menus) in the
disc's other languages. Details: findings/49 s.7.2.

## 2. How the game earns one

Radical's achievement manager queues 28-byte entries (end pointer at
manager `+168`). Its writer `sub_82292938` takes the LAST entry, copies it to
`+180` and calls the XAPI wrapper `0x82300670`:

```
XUserWriteAchievements(count = [manager +204], entries = manager +180,
                       overlapped = manager +136)
```

which sends the Xbox system message `0xB0008` to app `0xFB` (`lis r4,11` /
`ori r4,r4,8`, `li r3,251`, through the import thunk `0x824BB98C`). Each entry starts with an `XUSER_ACHIEVEMENT`:
`+0` user index, `+4` **achievement id**. The manager polls the overlapped
(`sub_82291BB8`) before writing the next one; when nothing was started it
simply moves on (the cheat menu's "blocked" path already relied on that,
findings/27 s.7).

The writer is replaced: the entry leaves the queue, the id goes into the
port's record, and nothing reaches the emulated Xbox. Checked with the cheat
menu: "Max level" on the Ratcicle made the game queue id 18 ("Ice On The
Cake"), which the cheat rule then blocked as before.

The game has no achievement pop-up of its own. Its in-game messages about
unlocks ("Wumpa dolls complete - concept art unlocked", "Minigame victory -
Crash skin unlocked!") are its own rewards, not Xbox achievements; the text
banks have no other "achievement" string. The main menu's stats page counts
them (`frontendCrashStats_Achievements`).

## 3. The record

```toml
# Mind over Recomp: the achievements earned in Crash: Mind over Mutant.
# ...
[unlocked]
29 = 2026-09-26T06:36:42Z  # Can U Dig It?
```

One line per achievement: its id and the date it was earned (UTC), with its
name as a comment. Written whole (temporary file + rename); a file that
can't be read is never overwritten (that session's unlocks stay in memory).
It sits beside the saves because it is progress like them, and because test
runs on a copy of the saves (`--user_data_root`) then keep their own.

Before this the SDK kept unlocks in
`<saves folder>/achievements/565507FA.toml` (`[unlocked.<id>] filetime =`,
Windows FILETIME). When the port's record doesn't exist yet, those are
copied in (FILETIME -> Unix time); the old file is left as it is.

Progress cheats (cheat menu) still stop unlocks for the rest of the session.

## 4. The notification: a card on the game's own message bar

The game has a pop-up of its own at the bottom of the screen:
**`InGame_MessageBar`**, a glass bar 600 x 180 game units at (20, -45) (at
720p: x 190-1090, from y 517 to the bottom edge) with a title, a message
and a counter ("2/5"). The level scripts fill it: voodoo doll pick-ups,
objectives, "concept art unlocked". Its pieces:

| | |
|---|---|
| Object | inside the front end at `+1428`, vtable `0x8203B128` |
| Set-up | `sub_8226C108`: `+128` page, `+132` title, `+136` message, `+140` counter, all hidden; `+4` bit 0x80 = set up (in play) |
| Queue | `+8`: up to 5 entries of 20 bytes, end pointer `+108`: `+0` f32 seconds, `+4` title key, `+8` message key, `+12` counter value, `+16` counter max |
| Add | `sub_8226C5E8` (r5 flag, r6 message key, r7 title key (0 = none), r8 / r9 counter, f1 seconds): queues, shows the page, starts the slide (interpolator `+144`) and plays FE_SFX `back`, at once. Only caller: the script action `sub_82294F30` |
| Update | `sub_8226C2F8`: every frame while a message is up, its title and message from their KEYS (`sub_82371C58`, a text's string from the bank by key) and the counter (shown when value >= 0 and max > 0); counts the time down; then the next message, or slides away and hides the page; waits while `sub_8223D340` / `sub_820C9F48` say so |
| On screen | page `+110` bit 0x80, from the add until it has slid away |

An earned achievement **joins that queue** as one more message, so the game
itself slides it in and out, it waits its turn behind the game's own
messages (and theirs behind it), and it waits through cutscenes like them.
It looks like the port's achievement card, not like the bar:

* the bar's page gets five more elements (data patch, `options_page.cpp`):
  `AchPopGlass` (the save list's glass, `FE_Common_GlassPanel_Rectangle_Small`,
  white at 78 %, 346 x 67 units at (147, 20): at 720p 520 x 100 pixels, 30
  above the bottom, centred), `AchBarIcon` (one FRAME per achievement:
  `scrooby::SetFrame`), `AchBarRing`, `AchPopTitle` (cyan) and `AchPopName`
  (yellow);
* our entry: title key 1, message key 0, counter value -1 (hidden) and max =
  `0xAC4E0000 | id`, which is how an entry is known to be ours;
* while ours is up (or sliding away) the bar's own glass, title, message and
  counter are hidden every frame (its Update shows them again each frame)
  and the card shows; its by-key text calls on the bar's title and message
  are skipped (`sub_82371C58` wrapped); the add's own `back` sound is muted
  (`scrooby::SetSoundsMuted`, honoured by the front end's sound player
  wrapper) and the jingle plays when the card comes up;
* the card's texts are placed at run time: "Achievement Unlocked" at 0.6 x,
  the name at 0.9 x (smaller when it doesn't fit), each box moved so its
  left edge stays where it should after the scale around its centre.

The bar is only set up in play, and achievements are only earned in play:
an earned one waits until the bar can take it (set up, room in its queue).

| Piece | From |
|---|---|
| Glass | `FE_Common_GlassPanel_Rectangle_Small.tga`, the save list's panels |
| Picture | the achievement's own, from the XDBF, as a menu sprite (s.6) |
| "Achievement Unlocked" | `Titans_Small`, the titles' cyan |
| Name | same font, the selected item's yellow |
| Sound | FE_SFX cue `objective1` = `fe_and_pickups\stinger_reward.wav` (picked by ear from `objective1`, `objective3` free_life, `objective4` upgrade reveal, `multiplier` and the first choice `objective5` stinger_unlock; console `achievement cue <name>` tries any cue) |

The FE_SFX bank's cues are listed in `default.rcf` next to their clips
(`SeqEventClip`): `objective1` / `objective2` = `stinger_reward`, `objective3`
= `free_life`, `objective4` = `upgrade_reveal` + `voodoo_doll_reveal_02`,
`objective5` = `stinger_unlock`, `select`, `back`, `confirm_YES`,
`confirm_NO`, `countdown`, `timeout`, `multiplier` (mojo_collect_timer_01),
`starter_pistol` (go_03), `arm_wipe` (glass_slide_09)... The game's `ta-da`
lives only in level sound banks. `scrooby::PlayCue` plays any of them.

How it got here: the first version drew the same card over the finished
picture (ImGui), and had to take turns with the bar by holding and
replaying the bar's add calls. Drawn that way it wasn't in photos and sat
over the port's own ImGui windows. Riding the bar's queue gives turn-taking
for free and makes the card part of the game's picture.

A spawned voodoo doll (`Collectables:c_voodooWhumpa`) doesn't trigger the
bar: the level script that counts the dolls only knows its own. The test
command `achievement bar <seconds>` adds a message of the game's kind
(empty text, counter 2/5) through the same add.

**No gamerscore.** The title data gives each achievement points (1000 in
all), but gamerscore was the Xbox profile's number, summed across a
player's games: on a PC it means nothing, so it isn't shown anywhere (the
log lines still print it).

## 5. Options

Display tab, heading **Achievements**: **Notifications** On / Off
(`achievement_popups`; off = still earned and recorded, no card) and
**Jingle** On / Off (`achievement_sound`; greyed while notifications are off).

## 6. The Achievements screen

![The Achievements screen, and the card of a new one](../images/achievements-screen.jpg)

**Achievements** is in the pause menu (after Options). (It was in the main
menu too for a few days; the achievements are earned in play, so it was
taken out there. The screen's main menu code paths below still work but
aren't reached.) It opens a LIST OF CARDS in the game's usual
glass panel at its full size (the pause menu's: the Options screen draws
its page and panel at 0.85 x, the list doesn't), three at a time, one
achievement each: its picture on the left in a dark frame, its name, its
text in small print under it (the game's own "how to earn it" text while
locked), and "Locked" on the right of a locked one (an earned card shows
no date: it said nothing useful, and the name gets the whole line). The selected
card is solid glass with a yellow name, the others see-through; locked ones
are darkened. Up / down move one achievement (the list scrolls), left /
right four, the mouse selects by hovering and its wheel scrolls, the arrows
beside the cards show there is more (and scroll when clicked). Back closes
it. The heading "Achievements" sits under "P1 Paused".

**It is the Options screen in a second mode** (`options/options_menu.cpp`):
the same front-end states (main menu 96 via exit 77; in game 956 via the
pause menu's Options exit), so the slide-in, the glass panel, the prompts
and Back are the Options screen's. A request
(`achievements_screen::OpenNext`) made by the menu's pick is taken by the
screen's Enter. In that mode the rows, tabs and side card are hidden, and
the lower right "Select" prompt is cleared every frame (A does nothing
here). The Options screen moves its glass panel left by 110 units for its
side card; the list keeps it centred: in game the shared glass page isn't
moved (the in-game screen's Enter may run before the menu's, so it looks at
the request without taking it), and the elements the Options page itself
moves (the in-game title, the main menu page's panel, cogs, hinge and
title) are moved back to the middle and put back at Exit.

**The cards are the page's own elements**, drawn by the game:

* the pictures come from the player's XEX (the title data's PNGs), made
  into the menus' own sprite format by `ui/menu_pictures.*`: a 0x19005
  sprite (name, 640, 480, 0, 0, an empty name = one byte, 1 image, 0) > a
  0x19001 image (0x36B0, width, height, 8, 1, 1, 2) > a 0x19002 data
  (size + a palette TGA: 256 colours by median cut, 32-bit entries). 48
  pictures of 64 x 64 = 251 KB per package, added to the main menu's
  package and every in-game menus package. A first version wrote a u32
  where the game has the one-byte empty name: everything after it slid 3
  bytes and the loader read the image count as 64 MB (the allocator
  `sub_82280200` crashed on a null arena: the crash report named it);
* (until 2026-12-25: 64 x 64 squares in a black frame, `AchRing.tga`. Now see
  section 6.1);
* per card (`options_page.cpp`, `options_page.h` THE ACHIEVEMENTS LIST):
  `AchCard<k>` (the save list's glass, 438 x 70 units from x 85, the first
  card's top at y 304, 78 apart: the last ends at y 78, above the prompts'
  line), `AchCardIcon<k>` (one FRAME per
  achievement), `AchCardName<k>`, `AchCardState<k>`,
  `AchCardDesc<k>`; `AchHeading` in the tabs' line; `AchUp` / `AchDown`
  (the map's arrow, as the Options list's markers) beside the first and
  last card. The small texts are scaled around their box's centre, so their
  boxes are moved to keep the edge they're read from; long names and texts
  shrink to fit.

The menu's own up / down still runs (CMenuAction asks MovePrevious /
MoveNext and plays `up_right` / `down_left` only when they say "moved",
0x820D2B08 / 0x820D2B4C): for this screen they say "no move"
(`options_menu::TurnPage` returns -1), and the screen plays one sound
itself when the selection really moves.

Earlier versions: a grid of the pictures drawn over the glass by ImGui (not
in photos, over the port's ImGui windows, couldn't put the selected picture
over its neighbours); then a grid of real page pictures; then cards without
the glass panel. The cards inside the panel match the game's other menus.

**The menu items** are copies made by the data patches
(`options_page.cpp`): the pause pages' `OptionsItem` copied
right after itself as `AchievementsItem`, the items spread over the same
span (`InGame_Pause`: 7 items 35 apart; `InGame_Pause2Player`: 8 items 30
apart). The words are written at run time (no text bank has
"Achievements"). Only `InGame_Pause` and `InGame_Pause2Player` are shown by
the pause state; the `_NoSave` pages are left alone.

**The pause decision** (`sub_82121B48`, node 868) maps the selected item to
an exit by index, twice:

| Item | 1 player (`InGame_Pause`) | 2 players (`InGame_Pause2Player`) |
|---|---|---|
| Resume / Missions / Tutorials | 891 / 892 / 893 | 879 / 880 / 881 |
| Drop Out | | 882 |
| Options | 894 | 883 |
| Save Game | 897 | 886 |
| Quit Game | 898 | 887 |

It is wrapped; while it runs, the game's GetMenuIndex answers for these
two pages go through a filter (`mouse_menus::SetMenuIndexFilter`): the
Achievements item answers Options' index (and, once the Options exit comes
back, the screen is told to open as Achievements); the items after it
answer one less. Checked: Achievements -> 894 + the grid, Options -> 894 +
the Options tabs, Save Game -> 897 (the save list), Quit Game -> 898 (its
question). The Options screen opened after an Achievements visit has its
title, tabs and rows back and no grid.

### 6.1 Framed pictures and a count (2026-12-25)

The pictures looked pasted on: sharp black squares as tall as the card on glass with
round corners, blurry (64 pixels stretched to about 120), and nearly black while locked.
`menu_pictures::Framed` makes each one ready once: enlarged to 128 x 128 with a Lanczos
filter, corners rounded, a thin light rim like the glass's. Every achievement has a second
picture in grey for "not earned yet". They stand 8 to 9 units inside the card on every
side, on the message card's rebuilt glass laid out for the list's shape (section 8). The
faces of level-up cards share an element with them, and an element sizes every frame by
its first, so those are enlarged the same way.

The list says how many are earned in its lower corner ("26 of 48 earned"), and the card of
a new one shows the same count at its end ("27/48").

## 7. The game's own messages on the card, and the turning voodoo doll

![The original message bar, the same message on the card with its voodoo doll, and the other doll kinds](../images/voodoo-doll-message-card.jpg)

Setting `message_bar_card` (Options -> Display -> HUD -> **Messages**: Card /
Original; default Card) shows the bar's OWN messages (voodoo dolls picked
up, missions done, concept art unlocked) on the achievement card instead of
the wide bar. Original = the bar exactly as the game draws it.

**Waiting for an idle bar.** The bar goes from one queued message to the
next WITHOUT an animation (the old one vanishes, the next pops in) and only
slides away after the last. An achievement added while a game message was
up therefore cut that message off and appeared statically. An earned
achievement (or a notice) now joins the queue only when the queue is empty
and the page has finished sliding away (`bar_idle` in `FrontEndFrame`), so
each card slides in and out on its own.

**The words.** While a game message heads the queue, the card's texts come
from the game's text bank by the queue entry's own keys
(`game_text_banks::InGame`: the running language, the Brazilian Portuguese
translation included): title on the first line, message on the second
(scrolling when long, and the entry's time raised so it scrolls to its end
once), no title = the message alone in the card's middle. The counter
("1/13", shown when value >= 0 and max > 0, as the bar does) goes on the
card's right in a new element `AchPopCount`; the message makes room for it.

**Which messages are dolls.** A doll picked up = title key = its optional
mission's name and message key 17129 "Optional mission partially complete"
(text bank `ingame`). The seven doll missions are keys 8796-8802, "01. No
Place Like Wumpa" .. "07. Crash Grab", and match the seven doll templates in
`default.rcf`, `Collectables:c_voodoo<Kind>` (Whumpa, Ice, Nina, Desert,
Junk, Phantom, Crash), in that order.

**The doll** (`src/ui/voodoo_card.*`) is drawn BY THE GAME, so both
renderers show it and photos have it:

| Step | How |
|---|---|
| Model | the template's inventory section (name hash `sub_82357020`, exists `sub_822E3FC8`, ready `sub_822E4D88`, the section `sub_822E4680`); in it a Pure3D Geometry `voodoo<Kind>Shape`, found like the game finds a texture by name (`sub_820D8908`): section vtable slot 3 = find(r4 = a dynamic caster, r5 = the name's 64-bit key from `sub_8236ACB8`); Geometry's caster vtable = `0x8200D5BC` |
| Held | picking up the LAST doll of a kind in an area unloads its section (the doll actor held the reference) a frame before the card asks for the model: the first playtest pick-up came with no doll. So while a level is played, every doll kind whose section is loaded gets a reference of ours (looked at twice a second, `sub_822E44B8`), given back when play stops (`sub_822E4650`; a level change and the main menu leave game state 5) |
| Pieces | Geometry (vtable `0x8200E60C`) keeps groups at `+0x50..+0x54`, 20 bytes each, `+4` = the piece (`PrimGroupOptimized`, vtable `0x8200CADC`). Geometry's own slot 6 draws each group's list at `+8`, EMPTY for the dolls (the levels draw them through their sorting passes): calling it drew nothing. Each piece's slot 6 (`sub_82392708`) = material `+0x40`, vertex buffer `+0x80`, fog per the material, then `xnContext::DrawPrimBuffer` |
| Where | the card's icon element (`AchBarIcon`, a Scrooby picture: `Sprite@frontend` slot 6 `sub_82374098`, wrapped) draws the doll instead of its picture, inside the bar page's own matrices (its slide, the HUD size): push, top' = L x top, the pieces, pop (context slots 15 / 18 / 14 / 16) |
| Units | the icon draws in its element's position units (`+92` / `+96` = canvas x the float at `0x8204701C`, 1/640); the doll is placed from that position, so the page's offset needs no knowing |
| Size | the seven models' bounding boxes (geometry chunks on the disc) are alike: y -0.44..0.84; drawn 74 canvas units tall, feet just under the icon's box, head over the card's top edge; one turn every 4 s, starting face on (the models look down -z) |
| Depth | the HUD draws with depth compare "always" and no depth writes: the model's parts drew in file order (the back of the head over the face, the snout through the back of the head). Culling back faces fixed the head but cut off the snout facing the camera (it is drawn two-sided). The bar's page draws into the post surface, whose depth buffer the game clears at that pass's start (to "far": reversed depth), so around the doll's draw: test on (`0x82430A40`), PDDI compare 3 = greater-or-equal (`0x82430A58`; table `0x824EDCE4` -> D3D 6, the world's own), writes on (`0x82430A78`); the context's state block (`+140`: `+8` test, `+12` compare, `+16` write) put back after. Compare 5 = nothing drawn |

A kind whose section isn't loaded in the level (none of its dolls there) =
no doll: the card's words take the picture's room. Seen: the Crash dolls'
section is loaded in every level tried; the other kinds only where the level
loads them (or after the spawn cheat loads them).

Tested with the debug console: every kind (spawned, then its message), the
Crash doll in two areas, a kind not loaded (no doll, words moved left), a
long message (scrolls), a message without a title, Original (the wide bar
untouched), the native and the emulated picture of the same frame (same
doll), an achievement asked for while a game message was up (waits, then
slides in); a real pick-up (a Crash doll in the Wumpa Island save, found
through the PDDI trace: its world matrix before the doll's draw, then
`goto` onto it): the card with the doll; Quit Game lets the kept section
go; 0 errors.
Console: `achievement game <title key> <message key> <value> <max> [s]`
adds a message of the game's own kind with real keys (a Crash doll =
`achievement game 8802 17129 1 13`).

## 8. Level-ups on the card, and the sharper glass

**Level-ups as a card** (`ui/level_up_screen.*`, setting `level_up_card`,
Options > Display > HUD "Level Ups": Card / Screen). The original pauses the
game on its "Level Up!" screen until a player closes it. How it gets there:

* a level-up is posted by Crash's level script action (`sub_8229F368`) or a
  titan's upgrade (`sub_82178088`): both set a "level-up waiting" byte
  (setter `sub_822635F8`, getter `sub_822635E8`; byte 126 of the co-op
  block that more_players moved, so the original address `0x8259B126`
  never changes) and fill an UPGRADE RECORD at `*(*(0x8259B190) +0x74)`;
* the front end's in-play decision (GameRunning, node 489, `sub_8211E850`)
  sees the byte and takes exit 495 ExitUpgrade to state 839 UpgradeScreen
  (`CUpgradeScreenAction`, vtable `0x82025AA4`);
* the screen's Enter (`sub_820E5350`) reads the record: `sub_82248EA8` =
  the titan's upgrade info (0 = Crash; `+4` 0 Strength, 1 Special Attack;
  out of 5), `sub_820C04B0` = which of Crash's upgrades (1-7 Spin Attack,
  8-18 Strength, 19-32 Health; the game's script mixes them: Max Level
  goes Spin, Strength, Spin...), `sub_820F9938` = the count ("%d/%d" out of
  32), and at 32 sets stat 20 (`sub_822E0FE0(stats, 0x14, 1)`). Names =
  "ingame" bank keys 26401 / 52760 / 24418 / 27646, title 37349; its
  opening step plays three FE_SFX cues at once: `back` (lr `0x820E61E0`),
  `arm_wipe` (`0x820E6204`) and `objective2` (the reward sting,
  `0x820E6228`), found by logging the front end's sound player
  `sub_82261800` with the screen up (an earlier guess, `objective4` =
  upgrade_reveal, sounded nothing like it);
* closing: the Exit (`sub_820E5F20`) resets the record (`sub_822FFEF8`)
  and exit 840 ExitDone's action clears the waiting byte (traced by
  wrapping the setter: `lr 0x82266FD0`, a fight-tree action thunk).

The port's wrapper of the decision now does the screen's part itself when
the game picks exit 495: the record reset, the byte cleared, stat 20 at
32, and a card queued (`achievements::ShowLevelUp`: "Level Up!", the
upgrade's name, the count on the card's right, the sound); the decision
becomes "stay".

**The character on the card, with the screen's animation.** The screen
showed a COPY of the character playing a level-up animation (Spin Attack: a
spin with arms out; Strength: laughing and flexing; a titan: its roar), built
by `sub_820E57A0(screen, character)`: a fresh actor from the character's
template at screen `+0x34`, its animation player at `+0x3C`, the animation
picked from the upgrade record, placed in front of the camera
(`sub_820E5B18`), added to the world (`sub_822E6B60`). The screen's Update
advanced it (`sub_82350F88(player, f1 = seconds)` + `sub_82351710`); its Exit
let it go (`sub_823516D0`, then `sub_820B0C58` = DESTROY the actor).

The card does the same with a stand-in screen (0x80 zeroed bytes) at the
level-up, while the record still names the animation; the copy stays in the
world but is parked 500 units under the level every frame (out of every
camera's sight), its animation advanced every front-end frame, and it is let
go the Exit's way when no card wants it. On the card it is DRAWN BY THE
GAME, like the voodoo doll: a CCharacterObject (render behaviour `+0x98`)
draws itself at once with its slot 6 (`sub_822AFE80` -> `sub_822B6FB8`:
skinned with its current pose, lit, its outfit), multiplying its actor's
world matrix into the context's stack; inside the card picture's draw, the
inverse of that matrix x the angle it had from the camera on the screen
(the builder `sub_820E5B18` adds a per-character turn, `f1 = *(r5 +4)`:
0 degrees for Crash, 35-56 for the titans = the screen's three-quarter
view; on the small card that looked off to the side, so the card stands
every character face on, as Crash) x a scale x the icon's spot puts it standing on
the card, its head above the top edge. Its own draw tests are passed for that
one draw: `+0x10` bit 0 (shown), `+0x194` bit 0x40 (culled by the level's
camera: skipped unless r4 is non-zero) and the product of three fades
`+0x170 x +0x180 x +0x188` (0 = skipped). No turning of the port's: the
animation's own turns stay (the Spin Attack's IS a spin, as on the screen).

**Its size: measured, then fitted.** Crash is drawn at a set height (1.35
units = 72 card units). A titan used to be scaled as if every titan stood
like the Ratcicle (3.2 units), so a Yuktopus spilled far over the card. Now a
titan is measured once, at its first pose on the card: one draw at a speck's
size with the skinning's own boxes (`sub_823ED688` writes each skinned
piece's box, `r6`, in the character's space) joined into one, then it is
fitted into 58 x 62 card units (the space the Ratcicle filled). Measured:
Ratcicle 2.56 tall x 2.64 wide, Spike 2.86 x 2.60, Scorporilla 4.63 x 7.55,
Yuktopus 5.94 x 5.35. The CRenderObject3D's cached box (`+0xA8`) is no
measure: a loose draw bound (Crash 1.71 tall, the Ratcicle 2.64).

**Its look: jacked, not enemy.** A character object's float `+5648` blends
its look: 1 on a titan a player rides, 0 on enemies and cutscene actors
(findings/61 s.5: the render behaviour's per-frame Update `sub_821858C0`
writes it through the setter `sub_822AFC30`, which also marks the object to
refresh on a change). The copy's Update never runs, so it kept 0: a ridden
Ratcicle showed on the card in the darker enemy (dark mojo) look; the game's
own screen showed its copy that way too. The copied character's value is
read at the build and set on the copy every frame with the same setter.

Dead ends on the way: `sub_820B0C58` right after the build (it destroys the
actor: the next animation step read a freed driver); skipping the world add
(the actor sets up its skeleton only when it joins the world: the builder's
own puppet set-up read 0); taking it off the world's list (`sub_822E6D68`: its
draw then called through an empty pointer); the game's hide message (hides
its own draw too); undoing the hips' turn each frame (the Strength animation's
hips start turned: Crash showed his back).

If no copy can be built, the card shows a portrait instead: Crash's HUD
portrait `MugshotCrash.tga` (a texture, wrapped as a sprite of the port's) or
a titan's enemy-info portrait `EI_<name>.tga` (main menus' package, own
element `AchBarPortrait`: a picture element sizes every frame by its first),
else an upgrade achievement's picture. A level-up arriving while another
still waits replaces it, so Max Level (one a frame) ends in one card.

![Level-up cards: Crash and a ridden Ratcicle](../images/level-up-card.jpg)

**The cards' glass.** The card on the bar and the list's cards stretched
the game's small glass (`FE_Common_GlassPanel_Rectangle_Small.tga`, 256 x
64, made for the save list's 4:1 panels) to ~520 x 100 pixels at 720p and
a 5:1 / 6:1 shape: a thick blurry rim, stepped corners. They now use the
game's large glass (`FE_Common_GlassPanel_Rectangle_Large.tga`, 256 x 128,
in every in-game menus package): twice the rows for the same height, so
the rim stays thin and sharp; its 2:1 shape is squeezed, which shows far
less than the blur did.

Tested with the debug console on a copy of the saves: Crash level-ups
(card, counter, his model with the Spin Attack and Strength animations, compared with the game's screen, play goes on: the player walked while it showed),
a titan's (save 10, the Ratcicle roaring at three-quarter view as on the screen, 2/5), Max Level (18 models built and let go), Max Level for player 2 after
player 1 dropped out (18/32, one card, no crash), the setting off (the
game's screen again), the Achievements list's cards. Not checked: other
titans in play, a level-up earned by real mojo, Crash's 32nd, a real controller, Windows.

### 8.1 Titans show their HUD face

On the card, the titans' 3D models came out small: they had to fit the
card's height, and a wide titan shrinks a lot. A titan's card now shows the
round face of its HUD instead, the very picture the HUD draws while riding
it. Crash's and Coco's cards show their HUD faces too (`MugshotCrash.tga` /
`MugshotCoco.tga`, chosen as the HUD chooses: `sub_8229F908(skin)` = Coco
for skins 9 and 10), for the player whose character is on the card; the
model stays as the fallback when a face is missing.

* **Where the faces are:** textures `Mugshot<Name>.bmp` (64 x 64, a 32-bit
  TGA inside, see-through outside the face), one in each titan's own package,
  spread over `default.rcf` (21 of them: Ratcicle, Spike, Scorporilla,
  Stinky, Yuktopus, TK, the "Hero" versions, bosses...). They are gathered
  once a run by name from every `.p3d` (about 0.6 s), wrapped as sprites and
  added as more frames of the card picture `AchBarIcon`. Nothing is shipped:
  they are read from the player's own disc.
* **Which face:** each titan template sets `jackable_icon_texture` (for
  example "MugshotRatcicle.bmp"); its setter (`sub_8214E578`) keeps the
  name's KEY in the titan's `CJackingBehaviour` at +0x460. The key is
  `sub_82356F08`'s name hash (start 0, h = h x 0x1003F xor each signed char).
  The card hashes each face's texture name the same way and picks the match.
  A titan without one falls back to the model, then the enemy-info portrait.
* The achievements' square frame round the picture is left off for
  level-ups (the faces are round). Behind the face instead: the disc the
  HUD draws behind a pocketed titan's face (`CStoredActorDisplay` set-up
  `sub_8226E530` looks up `HUD_MIP_Icon.tga`, a 64 x 64 glass disc with a
  light rim, a texture in the in-game menus packages), wrapped as a sprite,
  element `AchBarDisc`, 1.38 times the face's box (the face fills about
  70 % of it, as on the pocket display).

**The card's glass, rebuilt.** The game's large glass (256 x 128, 2:1)
stretched onto the 5:1 card made its left and right rims about 2.6 times
thicker than its top and bottom. The card's glass is now that same picture
laid out for the card at start (`GlassFromGame`), read from the package
being patched (the player's own disc; nothing shipped): its edge bands
(12 texels: the 6-texel rim and the corners' curve) are copied at their true
size and only the middle is widened, the whole drawn pre-squeezed for the
box's sideways stretch (512 x 128 for a 346 x 67 box). Measured on a 720p
photo: the rim is ~4 pixels on all four sides. Bilinear sampling weights
colour by alpha (no dark fringe at the see-through corners). It is the
element's only frame: a Scrooby picture sizes every frame by its first, so
a 512-wide frame next to the game's 256-wide glass was cut in half. If the
picture can't be read, a glass drawn by formulas (`DrawnGlassSprite`, the
same colours and widths measured off it) takes its place.

Tested on copies of the saves: a ridden Ratcicle (save 10) and a jacked
Spike (Wumpa Island), both cards with their HUD face; Crash's face, and
Coco's for a save whose player 1 picked Coco.

The upgrades take effect at once, as with the game's screen. Measured with
a held spin (Keep Spinning on), from the new `--debug_player_tree_trace`
(every fight-tree node a player's character enters, timed): every spin
upgrade adds one more 1-second stage (nodes 624, 622, 620, 618, 616) before
the spin ends (641 -> 646): 2 s at level 0, 3 s after the first upgrade, up
to 6 s at level 7, each at the next hold right after the card.

## 8.2 One message at a time, every kind (2026-12-15)

A playtest: a save-progress message was on the card, a voodoo doll was
picked up while it showed: the card changed to the doll at once (no slide),
and when the doll's time ended the first message came back, again without a
slide, then slid away. The rule of section 8 (the game's adds wait while an
entry of OURS is queued) didn't cover two of the GAME'S messages: the bar's
add `sub_8226C5E8` with a non-zero flag byte (r5) puts its message at the
FRONT of the queue, and the bar goes from one queued message to the next
without any animation.

Now the bar is one queue for everything (`achievements.cpp`
`HoldGameMessage`): while anything is queued, the bar's page is still on
screen (sliding away) or older messages are waiting, a new game message is
held. Each waiting message (an earned achievement, a notice or level-up of
the port's, a held game message) gets an arrival number; once the bar is
idle (queue empty, page gone) the OLDEST one is added, and only one: the
next waits for its slide-away. Every message slides in and out on its own,
in the order they came.

Tested with the console's `achievement game` (the game's route, asking for
the front like a real pick-up): a level-up card, then three doll messages
1-1.5 s apart: each showed on its own, 7.5 s apart, none swapped.

## 8.3 Level-ups are always the card with two or more players (2026-12-15)

The game's "Level Up!" screen pauses the game for everyone: with partners
that froze them mid-fight. With two or more players in the game a level-up is
now always the card (`level_up_screen::CardForced`), whatever `level_up_card`
says; the setting itself isn't changed, so with one player left it counts as
before. The Options row shows "Card", greyed, with the reason meanwhile.
Tested: `level_up_card` off, two players, `cheat levelup 1` = the card
("Level up: a card (two or more players...)").

## 9. Not done yet

* The SDK's own F7 achievements window still shows the SDK's old record.
* "Going native": achievements were one of several users of Xbox system
  messages (`XMsgStartIORequest` / `XMsgInProcessCall`, ~44,000 calls a
  session from the others), so that counter doesn't move yet.

Tested with the debug console on a copy of the saves: the list (48), the
copy of 22 earlier unlocks, `achievement show` (the card on the bar, a long
name, the bar's own look back for a game message after it), the game's own
unlock call (id 18 through the cheat rule), the Options rows (Jingle
greyed), settings saved; the Achievements list from the pause menu (scroll
to the end, Back, the Options screen opened afterwards intact; at full size
and, before the item was taken out there, from the main menu too), the pause menu's other items after the new one; 0 errors. Not
checked: the 2-player pause menu, a real controller, Windows, a doll picked
up in a level.

Console / FIFO: `achievement list`, `achievement show <id>` (card only),
`achievement unlock <id>` (recorded + card), `achievement bar <seconds>` (a
test message in the game's bar), `achievement cue <name>` (another jingle
for the session).
