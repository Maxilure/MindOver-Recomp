# 26. More than two local players (research + a first experiment)

2026-10-04. The original has drop-in co-op for two players. The aim of this
port is up to four players on one PC ([enhancements](../05-enhancements.md#up-to-four-players)).
This page is the first milestone on the way: how the game handles its two
players, every place that is built for exactly two, and an experiment that
put a **third player character** into a level.

![A third player character next to player 1](../images/third-player-spawn-experiment.jpg)

Short version:

* Player 2's Crash is spawned with player 1's when a level loads, and waits
  "not joined". START on a second controller joins it **as the mask**
  (internally the "backpack"), floating next to player 1.
* What each player is doing lives in small global tables with **two
  entries** each (state, starting state, starting sub-state, which
  controller, a 1,028-byte block). They can't simply grow: other variables
  sit right after them.
* The game can hold a third player character: running player 2's spawn
  event a second time, as player 3, puts a third Crash in the level (in
  player 2's look), drawn, standing on the ground, with the game stable.
  He doesn't respond to a controller yet: his lookups read past the end of
  the two-entry tables.
* New test tool: `--debug_fake_pads=N`, up to three more fake controllers
  (players 2-4) driven by script or FIFO commands.

## 1. The original's co-op, as seen in a test run

A test copy of a Wumpa Island save, player 1 on a fake controller, player 2
on a second input device:

* "Join Game (B)" is shown at the top right while player 2 is free.
* Player 2's START joins at once (drop-in); a second START opens a "P2
  Paused" menu (Resume Game, Missions, Tutorials, **Drop Out**, Options,
  Save Game, Quit Game).
* Player 2 joins as the **mask**: the HUD gains player 2's portrait and
  health at the top right, and player 2's stick moves the mask.

The enum names in the executable spell out the states (`ECoOpPlayerState`,
in this order, so numbered 0-4): `NOT_JOINED_GAME`, `MASK`, `IN_GAME`,
`ENTERING_MASK`, `INVALID`. Sub-states (`ECoOpSubState`): `JOINING_GAME`,
`DEAD`, `DISPLAYING_NO_EXIT_ERROR`, `LEAVING_MASK`, `BEING_FORCED_INTO_MASK`,
`DYING`. The mask's "attach" behaviours (`CMaskAttachableBehaviour`,
`CMaskAttacherBehaviour`) and the action `CActionForceEnterBackpack` show
the internal name of the mask: the backpack.

## 2. The per-player tables

| Address | Entries | What | Users |
|---|---|---|---|
| `0x8259B11C` | 2 × u32 | current state (`ECoOpPlayerState`); player 1 = 2 after the level loads, player 2 = 0, then 1 (mask) when it joins | 37 code sites |
| `0x824F3C30` | 2 × u32 | starting state: `[2, 0]`; 0 = "CoOpNotJoinedGame", 3 = "EnterLevelInMask" (names from `sub_82235C30`) | 25 functions (with the next row) |
| `0x824F3C38` | 2 × u32 | starting sub-state: `[9, 9]` | (see above) |
| front end `+8524` | 2 × s32 | **controller of each player**, `(2131 + player) * 4` into the front end manager; -1 = none. Read by `sub_82266130` (36 callers), written by `sub_82266150`; START on a free controller takes the first free entry of the two | |
| `0x825A6280`, `0x825A6A88` | 2 × 1,028 bytes | per-player blocks read while spawning | 5 functions (spawn + front end) |

Facts from the code:

* "How many players" (`GetCurrentNumPlayers`, `sub_82270590`) counts the
  entries of `0x8259B11C` that equal 2, entry 0 and entry 1, written out:
  a player in the mask doesn't count.
* `HaveBothPlayersJoinedGame` (`sub_82265FB8`): in game state 5, both state
  entries non-zero; otherwise both players have a controller.
* What follows `0x8259B11C`: a second
  per-player table, one BYTE per player at `0x8259B124` (digging, the
  turret, co-op), two single bytes (`0x8259B126`; `0x8259B127`, set when
  the game object of section 9 is first created), and two pointers
  (`0x8259B128`, `0x8259B12C`, used by the co-op behaviours' script
  helpers). `0x8259B110/114/118` before it belong to the rope, tube route
  and stream-interest behaviours. So the state table can't grow without
  moving what follows it.

## 3. Who reads the state table

Every `lis`/`addi` style reference to `0x8259B11C` in the code, matched to
the class that owns the function (through the RTTI vtables of
`tools/rtti_vtables.py`, or the nearest caller that is a virtual method,
`tools/callgraph.py`):

| System | Classes (vtable slot) |
|---|---|
| Co-op core | `CCoOpBehaviour` (vtable `0x82037D54`: [4] update `sub_82234FB0`, which writes the state through `sub_82234DC8`; [5], [10], [14], [17]), `CCoOpCountdownBehaviour`, `CMaskAttachableBehaviour`, `CActionForceEnterBackpack` |
| Spawning and level logic | `CActionSpawnPlayer` (section 4), `CActionSpawnLauncher`, `CActionResetPlayer`, `CActionTeleportActor`, `CRequirementNumPlayers`, `CRequirementPlayerInGame`, `CRequirementTriggerVolume`, cinematics (`CMasterCinematicAction`), ambient actors |
| HUD and menus | `CHealthDisplay` (4 sites), `CPlayerIdentifierArrow` (the P1 / P2 arrows), `CMapScreenAction`, `CTutorialScreenAction`, `CFrontendManager` (pause menus, joining) |
| Gameplay | `Crash` (slots 5 and 10), `CCharacterFightTreeBehaviour`, `CFloorEffectAction` (+ projectile / radial), `CProximityVibrationEmitterBehaviour`, `CReticleAimingBehaviour`, `TurretProp`, `CControllerDigBehaviour` |
| Owner not found yet | `sub_8221E510`, `sub_822FF8A8`, `sub_821B9D48`, and co-op helpers `sub_82235160`-`sub_82235CB8` |

The camera is not in the list: it finds the players another way (the level
scripts know a player called `EPlayer_CAMERA_FOCUSING_ON`). The two-player
camera is planned to be reworked rather than patched for four.

How the write was found: a gdb hardware watchpoint on `0x8259B110-0x8259B12F`
(guest address + `0x100000000` on the host), set once the game's main loop
`sub_8227AEE0` runs, logging each write with the game functions on the
stack. Level load: `sub_8229C6F8` (the spawn, section 4) writes player 1's
2. Player 2's START: `sub_82234DC8` writes player 2's 1, called from the
game's script engine.

## 4. Spawning the players

Every level has one `CActionSpawnPlayer` event per player (vtable
`0x8203C2E4`, a `CActionSpawnActor` / `CObjectiveEvent`), executed by slot 2
= `sub_8229C6F8` when the level loads: player 1's first, then player 2's.
So player 2's Crash exists from the start, hidden, "not joined".

| Event offset | What |
|---|---|
| `+0` | vtable |
| `+4` | next event (player 1 -> player 2 -> 0) |
| `+16` | the actor it spawned; the base spawn (`sub_8229AC08`) only creates one while this is 0 |
| `+20`, `+24`, `+28` | position (floats) |
| `+44`, `+48` | 64-bit name hash of the new actor (differs per player) |
| `+88` | player index (0 = player 1, 1 = player 2) |

After the base spawn, `sub_8229C6F8` copies the starting state into the
current state (`0x8259B11C[i] = 0x824F3C30[i]`) and reads the per-player
blocks at `0x825A6280` / `0x825A6A88`. Player 2's different look
(`Crash_Player2.bmp` instead of player 1's texture) is a texture swap made
for the player's index.

## 5. Co-op in the game's scripts

The scripts in `default.rcf` (plain Lua bytecode, findings/19 section 1)
use co-op in about 15 files: `script/classes/crash` (the co-op behaviours
on Crash), `script/util` (`KillPlayer1` / `KillPlayer2`),
`script/mixins/npc_methods` (`GetCurrentNumPlayers`, kills in co-op),
`script/objectives/objectives` (players named `EPlayer_ONE`, `EPlayer_TWO`,
`EPlayer_EITHER`, `EPlayer_CAMERA_FOCUSING_ON`; `DO_ForcePlayerIntoMask`;
"one / two players out of pack" deaths; co-op tutorials and counters), the
levels' `objectives` files, the fight trees of Crash and several titans,
and `createtemplateactor` (the tilting co-op platforms: two-player
puzzles). `SetPlayerCoOpState` / `GetPlayerCoOpState` are never called by
a script: state changes happen in compiled code. Script rules that name
player one and two will need rules for three and four (who gets forced into
the mask, what a two-person platform does with three on it), which the
data patcher (findings/24 section 7) can deliver as changed script files.

## 6. The experiment: a third player character

A temporary hook on `sub_8229C6F8` (switched on by an environment variable,
not part of the port; replaced by section 8's spawn): right after player 2's event ran, it runs a copy of
it with player index 2, `+16` cleared (else the copy "already spawned"
player 2's Crash and does nothing: the first try), the name hash changed by
one bit (an actor name of its own) and the position moved 2 units. For the
call, the starting-state word read for index 2 (one past the table: really
player 1's starting sub-state) says "in game", and both words past the
tables are put back afterwards.

Result (picture at the top): a third Crash appears in player 2's look,
drawn, standing on the ground, idle; the game runs on, and player 2 still
joins as the mask. A controller playing as player 3 doesn't move him,
also with "controller 2" written into a third entry of the front end's
controller table: his state and controller lookups still read whatever
follows the two-entry tables.

## 7. Test tool: more fake controllers

`--debug_fake_pads=N` (1-3, with the debug input FIFO or script; see
`src/debug_input_script.h`) adds fake controllers 2 to N+1, which play as
players 2 to N+1 unless the Players tab says otherwise. A `p<N>.` prefix
sends a command to one of them:

```
--debug_fake_pads=3 --debug_input_fifo=<fifo>
echo "p2.start" > <fifo>          # player 2 joins (as the mask)
echo "p2.lsright 2000" > <fifo>   # ... and moves it
echo "p3.lsup+a 1000" > <fifo>    # player 3: stick up + jump
```

The keyboard driver must be on (it installs the player assignment); with
no keyboard player wanted, `player.keyboard = off` in the controls file.
Checked: fake controller 2's START joins player 2, its stick moves the
mask.

## 8. Four entries: the tables moved (built)

`src/players/more_players.*` gives the co-op tables four entries, always
on (a table can't change address during a run; nothing changes for players
1 and 2):

| Table | How it gets four entries |
|---|---|
| state `0x8259B11C` (37 sites) | grows in place to `0x8259B12B`; the flag bytes, the two single bytes and the pointer `0x8259B128` move to a block of ours (20 references) |
| starting state `0x824F3C30` (5 sites) | moves to our block |
| starting sub-state `0x824F3C38` (24 sites) | grows in place to `0x824F3C47`; `0x824F3C40` has no references, the float at `0x824F3C44` (read and written by `sub_821AD970`, read by `sub_821AE1A0`) moves |
| controllers (front end `+8524`) | getter `sub_82266130` / setter `sub_82266150` / reset `sub_82266178`: players 3-4 kept on our side |
| characters `0x8259B1C0` | getter / setter: players 3-4 play player 2's character |
| per-player lists `0x825A6280`, `0x825A6A88` | 2 hooks in the spawn: players 3-4 read empty lists of ours |
| reset `sub_82234B58` | rewritten for four players |

Tiny getters and setters are rewritten in C++. Every other reference gets a
**midasm hook** (`crash_mom_manifest.toml`), right before the instruction
that uses the old address, that points the register holding it at the new
place: after an `addi` that computed a table's address, the result register;
before a `lwz`/`stb` with a `lis` base, the base register (checked dead
afterwards, or used only for that variable). `GetCurrentNumPlayers` counts
four entries. `--local_players=3|4` adds players 3-4's spawn events to
every level: the game's own creator `sub_82283670` allocates and constructs
player 2's, then ours are built the same way **as player 2** (character,
spawn point, name) and renumbered, with a name hash of their own.

A lesson from the first version: the address scan stopped at a `lis`
base's first use, so it missed the second variable reached through the
same base. The float at `0x824F3C44` looked read-only and was served as a
constant; in a test Crash lay on the ground, respawning, and player 2 could
not join. The scan now follows a base register until it is overwritten;
with the float moved properly, two-player co-op behaves as before (player
2 joins as the mask, player 1 walks). With `--local_players=3` the third
spawn event is created; player 3's START still joins **as player 2**: the
join logic, below.

## 9. The join and the game object

The front end's per-frame input (`sub_82264988`) loops over the four
controllers. For one pressing START (or two other inputs) during play
(game state 5, not paused): nothing if `HaveBothPlayersJoinedGame`, or if
the controller already belongs to player 1 or 2; else the player to join
is player 2 when player 2's state is "not joined" (`r31` at `0x822650E0`),
the controller is given to that player (`sub_82266150`) and join messages
(ids 36, 1, 42) go to that player's actor.

The actor comes from the GAME OBJECT, a singleton at `0x825B0008` returned
by `sub_82270608` (311 call sites), which holds more per-player data:

| Offset | What | Code |
|---|---|---|
| `+16`, `+20` | the players' actors | 27 direct reads; ~29 indexed reads `(p + 4) * 4`, each behind a "player < 2" check |
| `+24`, `+28` | a second per-player list (cleared with the actors) | 10 direct reads; ~14 indexed reads `(p + 6) * 4` |
| `+36`, `+37` | per-player bytes | 4 + 4 reads |
| `+40` | an int, -1 at start | |

The "player < 2" checks made players 3-4 harmless at first: they got "no
actor". Next, in that order (section 10): the actor list with four entries (the `+24`
list moves; the checks let players 3-4 through), the join choosing the
first player not joined, then the mask, the off-screen rules and the camera
for more than two, and the HUD (portraits, health, arrows) with a look for
players 3 and 4.

## 10. Players 3-4 join; the one mask slot

Built on section 9 (all in `src/players/more_players.*`, hooks generated
by a scratch script that checks every site's instruction pattern):

* **The character list**: the 30 indexed readers and the writer
  (`sub_821AD9E0`, found with a gdb watch on the object's `+16..+31` during
  a level load) get two hooks each: the "player < 2" guard lets players 3-4
  through, and the read takes theirs from our block. Most guards let a
  player 3-4 through only once joined: with every guard open, the
  original's "which player is the other one" questions could find a hidden
  player 3. The join's own two lookups and the writer pass always.
* **Which player is this character?** (`sub_8226FD20`, the first step of
  `sub_8226FCD8`, 26 callers): rewritten to search four players. Before
  that, player 3's join never got past "not joined": the co-op behaviour
  asks it for its own number.
* **Wiring a character to a controller** (`sub_822747F8`): for a player
  without a controller the original takes "the one the other player
  doesn't use", a two-player rule. Players 3-4 take their own number's
  controller if free, else the first free one. Without any wiring the
  level never finished loading (tested).
* **The join** picks the first player not joined (hook at `0x822650F8`),
  `HaveBothPlayersJoinedGame` means "every local player", and the
  characters of players 3-4 are released when the next level's players are
  created (the store `sub_820B1D10` is reference-counted).

Result (`--debug_coop_trace` logs every state change, join decision and
controller assignment):

```
Co-op: controller 1 pressed START: joins as player 2
Co-op: player 2 controller = 1
Co-op: states 2 1 0 0
Co-op: controller 2 pressed START: joins as player 3
Co-op: player 3 controller = 2
Co-op: states 2 1 1 0          (player 1 in game, players 2 and 3 masks)
```

**The one mask slot.** With a third player, player 2's mask stays where it
appears and doesn't follow the stick. Bisected: without player 3's spawn it
works; moving player 3's spawn point 20 units away or not wiring player 3
does not matter (without wiring the level doesn't load). Counting every
co-op / mask function call (gdb) for 4 s after player 2's START: with three
players the mask's per-frame movement functions (`0x82237D60`,
`0x82238020`, `0x822380E0`, `0x822382C8`, `0x82238380`, 76 calls each with
two players) never run. The mask's update (`CMaskAttachableBehaviour`,
`sub_82237778`) only does its work while its mask is attached (`+144` bit
`0x80`); with two players player 2's mask is attached from the spawn (to
player 1, hidden), with three only player 3's ever is. So player 1 carries
ONE mask and the player-2-style Crash spawned last takes it: how masks
work with more than two players is the next design question (one mask per
Crash on foot, or players 3-4 joining on foot).

## 11. Three players on foot

A joined player can leave the mask with **B** and play as a Crash on foot
(state 2, "in game"). Test: players 2 and 3 join (START), press B, then
walk in opposite directions:

```
Co-op: states 2 1 1 0
Co-op: states 2 2 1 0          (player 2: B)
Co-op: states 2 2 2 0          (player 3: B)
```

![Three players on foot](../images/three-players-on-foot.jpg)

Each Crash answers to its own controller, and the camera zooms out to keep
everyone in view. Players 3-4 have no HUD of their own and no marker over
their head yet, and player 2's mask stayed put while a player 3 existed
(section 10, fixed in section 12).

**Characters.** Each player has a character number (`0x8259B1C0`, getter
`sub_8229F8B8`): 0 = Crash, which with a player number other than 1 gets
player 2's texture (Carbon Crash, the white variant); 9 = Coco, who takes
player 2's place later in the story (an Ice Prison save). The first
version gave players 3-4 player 2's number: two Cocos. Now players 3-4
keep their own (Carbon Crash, 0, until something sets it), and their
spawn event, built as player 2's, asks for their character instead of
player 2's while it is constructed. Outfits are chosen per player in
Crash's house (players 1-2); players 3-4 can't choose yet.

The plan for masks with more players: a player who turns into a mask
rides the **nearest** Crash on foot, and one Crash can carry up to three
masks. That replaces the original's single mask slot on player 1 (built:
section 12).

## 12. Masks for more players: three riders, the nearest host

![Three masks riding player 1](../images/four-players-three-masks.jpg)

**How the original carries a mask.** Every Crash has a holder
(`CMaskAttacherBehaviour`, vtable `0x8203801C`, at Crash `+260`) with ONE
rider: the rider's Crash at holder `+52` (a reference-counted pointer; the
mask is that Crash's own mask form). Crash's message handler
(`sub_821ACAD8`) acts on mask messages (`+16` = 4 attach / 5 detach, `+20`
= the host, `+24` = the rider): attach calls the holder's `sub_822392A0`,
which FIRST lets go of whatever rider it has; detach calls `sub_82239418`,
which lets go of the rider without asking which. Every frame the holder's
message handler (`sub_82238F18`, message types 39 and 25) sends its rider
the attach point's matrix (a joint of the host's skeleton times the host's
world matrix), which the mask's own handler (`sub_82237960`, message 56,
subtypes 2/3) copies. At every level start each player-2-style Crash
attaches itself to player 1 (hidden until it joins). Found by logging both
holder functions and both message branches: with three players, player 3's
spawn pushed player 2 off player 1, and player 2's B (leave the mask)
detached player 3.

**Three riders per Crash** (`src/players/more_players.cpp`):

* attach: with a rider already on, the newcomer becomes an EXTRA rider (two
  more at most): the original attaches it with the main slot briefly empty,
  then the main rider goes back (the original's own "let go of the current
  rider" call inside the attach is passed through untouched; a first version
  promoted an extra rider there and scrambled the riders);
* detach: a hook on the detach branch (`0x821AD890`) remembers the leaving
  rider (message `+24`); an extra one leaves through the main slot for the
  call, the main one as before, and then the first extra one moves up;
* every frame: after the main rider got its matrix, each extra rider gets
  the same message; the mask's handler then moves an extra mask 0.45 units
  to one side or the other along the matrix's first row.

**The nearest host** (the design for more players: a player turning into a
mask rides the nearest Crash on foot): "the other player"
(`sub_82235B10`, 5 callers: turning into a mask, leaving it, the co-op
update) answers, with more than two players: a mask that rides someone ->
its host (the holder bookkeeping keeps a rider -> holder map; a first
version answered "nearest" here too and player 3's leave message went to
player 2, who wasn't carrying it); anyone else -> the nearest Crash in
state 2 (on foot) by world position (Crash `+44` points to its world
matrix, translation at `+48`; checked against the spawn positions).

Tested (fake controllers, `--debug_coop_trace`):

```
holder (player 1) attach player 2 as main / player 3 as extra / player 4 as extra
states 2 1 1 1                       (four players, three masks on player 1)
detach player 2: main -> player 3    (player 2's B: only player 2 leaves)
other player of player 2: player 3, the nearest Crash on foot (1.3 away)
holder (player 3) attach player 2 as main
```

**Crash's own player number** comes from its constructor (`sub_821AC378`):
the FIRST player number without a character yet (a loop over the game
object's list behind a "player < 2" guard). That guard must let every
local player through: with the joined-only one, player 4's Crash took
player 3's number, player 4's slot stayed empty and player 4's START sent
the join message to a null character (a fault loop at guest `0x34`, found
with a gdb breakpoint on the SDK's access-violation callback).

## 13. Leaving a level with players 3-4 (a crash, fixed)

With more than two players, a level change, or Quit Game and loading
another save, ended in "Call to invalid or unregistered function at guest
address 0x00000040" (or another small address). Reproduced with Quit Game
from player 1's pause menu (fake controllers: START, up = Quit Game, A,
left = Yes, A).

* When a Crash leaves the level, `sub_821AC768` clears its own slot in the
  game object's character list (`stwx r28(=0),r10,r3` at `0x821AC814`, r10
  = (p + 4) * 4) and releases the character. Found with a gdb watch on the
  list during Quit Game, then a scan for indexed WRITES into the list (the
  earlier scan only looked for reads). For players 3-4 the read before it
  was redirected to our block but the write was not: it zeroed the object's
  `+24` list and released player 3's character while our block still held
  it; the next level's spawn then released the freed character again
  (caught with a gdb breakpoint on the SDK's invalid-function report: the
  call came from our own release in `sub_82283670`). Now a hook sets the
  store's BASE so it clears our slot (a first version set the full slot
  address, the store added the index on top and missed by 24 bytes), and
  the function's two guards let every local player through.
* A holder that is disabled (its Crash leaves the level; the behaviour's
  slot 16, `sub_82239250`) lets go of ALL its riders; a first version moved
  an extra rider up into the main slot of a holder that was going away.

Quit Game + loading a save tested with three and four players: players
3-4's characters are cleared on the way out, created again in the next
level, and their masks attach again; no errors.

## 14. The loading screen's footprints (research)

The loading screen (`GameLoad_Loading.pag`, persistent package) draws
walking footprint trails from one white picture, `FE_Footprint.tga`,
tinted per trail (red for player 1, blue for player 2). Its update
(around `0x8226B2C8`) loops over the players behind a "player < 2" check
and asks each one's controller (`sub_82266130`): one trail per player with
a controller, two at most, with each trail's colour and walking state kept
in the loading screen object. Players 3-4 would need two more trails there
(state, colours) and the loop opened to four.

## 15. Level changes, masks on more Crashes, one model for every player

Tested with four players (fake controllers), each case with a real level
change: in the first level after Crash's house (name TBD), walking left
leads into the next level within a few seconds.

**A level change with player 3 or 4 on foot faulted** (an endless "read of
guest 0x11"). A gdb backtrace at the SDK's access-violation callback ended
in the Lua interpreter, called by the spawn (`sub_8229C6F8`). For a player
who starts a level on foot the spawn asks the game object for that
player's **carried-actor name** (`sub_822705F0`: object `+108 + 64 * p`,
written before a level change by `sub_8229CB78` through `sub_822705D0`); a
non-empty name is spawned by script next to the player (a titan brought
along). The object has two names: for player 3 the address is `+236`,
which holds other fields (`+240`, and `+244` / `+248` = the level and entry
point of the last level change), so the "name" was garbage. Both tiny
functions are rewritten; players 3-4's names live in our block (empty).

**The game object, field by field** (constructor `sub_8226FA18`):

| Offset | Per player | What |
|---|---|---|
| `+16`, `+20` | yes | characters (section 10) |
| `+24`, `+28` | yes | the **titan** each player rides (`CJackingBehaviour`), 0 = on foot |
| `+32` | no | one more actor (set when player 1's Crash spawns) |
| `+36`, `+37` | yes | a byte each (`+38`, `+39` are padding before `+40`) |
| `+40` | no | an int, -1 at start |
| `+108`, `+172` | yes | carried-actor names, 64 bytes each |
| `+236` .. | no | other fields: `+244` / `+248` level and entry of a level change |

The titan list had the same "player < 2" guard + `(p + 6) * 4` read as the
character list, at 13 sites plus three writers; one function
(`sub_822420D8`) had its guard opened by the character-list hooks and then
read player 4's titan from `+36` = the bytes `01010101`. Players 3-4's titans
now live in our block (guards open for every local player, reads and
writes redirected; manifest), and the helpers `sub_8226FC88` (a player's
titan, else character) and `sub_8226FD60` (whose titan is this) cover four
players. Players 3-4 carry their titan into the next level since
section 22.

**"May I turn into a mask?"** (`sub_82235CB8`): the original says yes only
when nobody is entering a mask and **players 1 and 2 are both on foot**. With
player 2 a mask, players 3-4 could never turn into one. Rewritten for every
local player: nobody entering a mask, I am on foot, my host (the nearest
Crash on foot) is on foot, on screen (the original's check) and carries
fewer than three masks.

**Riders follow their host.**

![Player 3 turns into a mask and the three masks move to player 1](../images/masks-follow-their-host.jpg)

When a Crash that carries masks turns into a
mask itself, its holder is disabled and lets go of every rider; they froze
in place. They now wait and attach to the same Crash their old host
attaches to:

```
may player 3 turn into a mask (host F9D72150)? yes
holder F9F9E4A0 (owner F9F9B690) detach 00000000          (player 3's holder, disabled)
holder F9CB1F80 (owner F9D72150) attach F9F9B690 as main  (player 3 rides player 1)
rider F9F8E960 follows its host F9F9B690 to holder F9CB1F80   (player 2)
rider F9FA72A0 follows its host F9F9B690 to holder F9CB1F80   (player 4)
states 2 1 1 1
```

**A mask's host by player number.** At every level start each
player-2-style Crash attaches to player 1. Who rides whom is now kept by
player number (set at each attach of a joined player, cleared when the
player leaves the mask) and survives a level change: a mask goes back to the
same player if that player is on foot. A detach message to a Crash that
doesn't carry the leaving rider is ignored (before, the original let go of
that Crash's own rider: player 2's mask fell off player 1 when player 4,
riding nobody, pressed B).

Left as it is: `sub_82235D70` (how many players have a character, used by
two script helpers) counts players 1-2. Counting four stopped the hidden
masks' setup at the level start in a test.

**The aiming reticle** (research). `CReticleAimingBehaviour` registers its
reticle in a global table `0x8259AFAC`: one entry per player for players
1-2 and one shared entry for anyone else; the per-frame pass draws the
shared entry with player 1's number. The reticle's own code reads no
controller: what moves it comes from the mask's input. Players 3-4 not
moving it is not reproduced yet.

## 16. An audit: every "for each player" loop

To stop finding two-player code one bug at a time, every "compare with 2 +
branch" in a function that touches players (calls the game object getter,
a player-number function or a controller lookup, or references one of the
per-player tables) was listed: 67 functions, 107 sites (scratch scripts
`audit.py`, `loops.py`). Most are already hooked or unrelated (message
types, sub-states). One new class stood out: **20 loops over the players**
that walk the game object's characters and titans with a counter
(`rO = 16 + 4p` or `24 + 4p`), a "player < 2" guard inside, and
`cmpwi rO,24|32 ; blt top` at the end.

17 of them now run for every local player: the guards open, each list
read gives players 3-4 the entry in our block, and a hook on the end
compare goes back to the top while players remain. They belong to:
cutscenes (`CMasterCinematicAction`, `CAmbientActorAction`,
`CMovieScreenAction`: a message to every player and titan),
`CRequirementTriggerVolume` ("any / every player inside" a trigger
volume), `CRequirementJack`, rumble (`CProximityVibrationEmitterBehaviour`),
`CUpgradeableBehaviour`, `CCinematicKillActorAction`,
`CActionKillJackedActor`, `CActionSetMIPUnStoreActive`,
`CActionSpawnLauncher` (the nearest player), `CActionUnlockMove` (3 loops),
the front end, the aiming reticle's ray (players it ignores) and one
function whose owner is TBD (`sub_822F3978`).

Three stayed two-player at first: the reticle registry (`sub_82161B40`,
writes a three-entry table), the save before a level change
(`sub_8229CB78`, extended in section 22) and the character count
(`sub_82235D70`, section 15).

Tested: four players, three level changes, masks moving between hosts:
no errors; two-player co-op behaves as in the original.

## 17. Mojos collected by players 3-4 (two crashes)

**A freeze**: a mojo collected by player 3 or 4 looped on "write of guest
0x00000110". The HUD controller (constructor `sub_8226A690`) keeps one
display per player at `+12` / `+16`, and `+20` is a 0/1 setting. Three of its
methods take a player number and use the display at `+12 + 4p`
(`sub_8226AB18` / `AB78` / `ABD8`, each setting a "flash" timer at display
`+268` / `+272` / `+276`). For player 3 that is `+20`, read as display 0 or 1,
and `0 + 272` is the address in the error. Found with the new
`tools/play.sh --catch` (below).

**50 or 100 million mojos and endless "Level Up!" screens**: Crash's
collect code (`sub_821ACAD8`) multiplies each mojo by the collector's
**mojo multiplier**, front end `+8572 + 4p` (two entries; `+8580` onwards
are other front-end fields). For player 3 the multiplier was whatever word
followed. Players 3-4's multipliers now live in our block (starting at 1),
and the four users are redirected: raise (`sub_82263690`), reset to 1
(`sub_822636B8`), the collect and the HUD display (hooks).

Mojos themselves are one shared total (the count beside each portrait is
that total), so players 3-4 add to the same count as players 1-2.

`tools/play.sh --catch` runs the game under gdb with
`tools/gdb/catch_fault.py`: at the first read or write through a null
pointer (guest address below `0x10000`; the SDK's access-violation callback
also serves page-protection watches, which are skipped) it writes the game
functions on the stack to `logs/fault-<date_time>.txt` and ends the game.

## 18. A HUD for players 3 and 4

![Players 3 and 4's HUD in the bottom corners](../images/four-player-hud.jpg)

Player 3's HUD sits in the bottom-left corner and player 4's in the
bottom-right, with player 1 / 2's set: portrait, health and special bars,
mojo count, combo multiplier, and "Join Game" while the player isn't in.
With two players nothing changes.

How the original builds it: the HUD controller makes one `CHealthDisplay`
(vtable `0x8203AFC4`, 284 bytes, constructor `sub_822678F8(this, player)`,
player at `+144`) per player and loops over the two in every method. A
display's set-up (`sub_82267B18`) finds its parts by name from two-entry
tables indexed by its player: the "Join Game" page `InGame_CoOp_PlayerN`
(texts Message and Button) and the texts `MojoMultiplierPlayerN`,
`MojoMultiplierFXPlayerN` and `MojoCountPlayerN` of the page `InGame`. Then
it sets a **base position**: x at `+252` (player 1 left, player 2 right,
from the screen width), y at `+256` (456: y counts up from the bottom of a
640 x 480 screen) and a mirror factor at `+260` (+1 player 1, -1 player 2).
Every bar, picture and text it draws is placed from these three numbers.

What the port adds (`src/players/more_players_hud.cpp`):

* a data patch for every in-game menus package (each holds `InGame.prj`):
  copies of player 1's texts named `...Player3` and of player 2's named
  `...Player4`, the pages `InGame_CoOp_Player3` / `4` (copies of 1 / 2 with
  the texts moved down), both pages added to the screen `InGame.scr`. A copy
  changes one digit of a name, so every size stays the same;
* displays for players 3-4, run by every controller method;
* their names (four midasm hooks in the set-up) and their base position:
  player 3 takes player 1's x and mirror, player 4 player 2's;
* **the layout = players 1-2's mirrored top to bottom**, computed from
  player 1's live base y (+256) and the HUD's shape measured on 720p
  captures (1 unit = 1.5 px; distances below the base: portrait ring
  12-71.3, bars with their icons 9.3-46.7 with a special bar, 9.3-26.7
  without, count glyphs 86.7-100.7, the multiplier 25 units higher, by the
  set-up's constants 115 / 90). Each part is mirrored around the
  portrait's centre, keeping its own inside order (a part spanning
  [a, b] moves by (12 + 71.3) - (a + b)):
  - the base: 480 - player 1's base + 83.3 (= 107.3: the portrait as far
    from the bottom edge as player 1's is from the top, 54 px);
  - the bars mirrored one by one: the special bar (`sub_82269DA0`) above,
    health (`sub_82269940`) below, each moved with its icon (cross
    9.3-26.7, bolt 26.7-46.7). Health then stays at one height with or
    without a titan. The draw order is mirrored too (special first, health
    after: the lower icon lies over the upper one where they touch, as on
    player 1's HUD); both parts are called only from the display's draw
    `sub_82269480`, one after the other. Earlier attempts moved the bars as
    one block, health on top, sized by whether the player rode a titan:
    the bars jumped during a jack or pocket animation, which switches the
    titan and the HUD's bars at different moments;
  - the LEVEL-UP RING upside down: `sub_8226A118` passes the portrait's
    centre (f1, f2), half sizes (f3, f4), the progress (f5 = display +208)
    and a texture (+120) to `sub_8225F2B8`, which draws a pie, a fan
    through the 9 points centre +- size, clockwise from the top. Player
    1's multiplier covers the ring's bottom (the pie's half-way point);
    players 3-4's covers the top, where the pie starts, so their f4 is
    negated: the pie fills from the bottom, mirrored;
  - the count above the portrait (25 px gap, player 1: 23 below), the
    multiplier over the portrait's upper edge.

  The texts move through their POSITION (+92 / +96, what the set-up's
  `sub_82370E20` writes), not their transform matrix (+16): the display's
  update resets the matrix (`sub_82370A58`) whenever it pulses a text (the
  count after a mojo pickup: timer +272 started by `sub_82269460`; the
  multiplier: +264 / +268), so a matrix move was lost at the first pickup
  and the count dropped back under the portrait. The set-up also shrinks
  the count to 0.9 around its centre (`sub_82371198`, constant
  `0x8201F594`) before the move: that scale is rebuilt after it, or the
  count stays 0.9 x as far moved (14 px short) until its first pulse.
  A first version used fixed offsets and lifted the special bar above
  health: its bolt met the health cross, and the count sat on the portrait;
* the display's two character lookups now take every local player, joined
  or not, like player 2's hidden display (with the joined-only guard a
  display of a player not yet joined bound to nothing and read null).

Portraits: player 2's look (Carbon Crash) has no portrait of its own in the
game's files; players 3-4 show the same portraits as player 2 would.

## 19. The front end's per-player objects

The front end keeps five kinds of per-player HUD objects in arrays of two:

| Offset | Size | Class | What |
|---|---|---|---|
| `+1720` | 32 | `CPlayerIdentifierArrow` | the "1" / "2" marker over a player |
| `+1852` | 3,152 | `CComboCounter` | the combo meter (its player at `+3148`) |
| `+8156` | 92 | `CPlayerLockOnArrow` | the lock-on arrow |
| `+8340` | 40 | `CCounterOpportunityDisplay` | the "counter now" prompt (player at `+8`) |
| `+8420` | 52 | `CReticleController` | the aiming reticle (player at `+44`) |

Four of them now exist for players 3-4 too (`src/players/more_players_frontend.cpp`):
built with the front end, run by its loops (set-up, update, draw, the
reticles' update, the destructor), and found by every "object of player p"
lookup: the combo meter's script helpers and Crash's collect, the counter
prompt, the lock-on arrow, and the reticle, by controller (`sub_822661B8`,
rewritten for four) and by character (`sub_8213FF18` / `sub_8213FFA8` /
`sub_82140038`, which compared with players 1-2 only). Without a reticle
controller, masked players 3-4 could shoot but not move their reticle. The
counter prompt also places itself like the HUD (x `+24`, y `+28`, mirror
`+32`) and finds its text `CounterButtonPlayerN` by name; the front end
sets these objects up at boot, before any in-game package is loaded, so
players 3-4's prompts are set up with the in-game HUD instead.

The markers over the players' heads: players 3-4 get their own too, set
up, updated and drawn like the others (the original's group draw, which
sorts players 1-2's two by distance, stays as it is; ours are drawn after).
A marker takes its picture by name from a two-entry table (`0x825A5B20`,
`HUD_coop_player_one` / `two`) and its tint from a two-entry colour table
(`0x825B0120`: for player 3 the next word, an init flag, a black see-through
marker). Until players 3-4 have pictures of their own they show player 1 /
2's banner in a colour of their own (`--marker_colour_player3` green,
`--marker_colour_player4` purple). The marker's character lookup, like the
HUD's, takes every local player, joined or not.

The reticles' draw list: `CReticleAimingBehaviour` registers each masked
player's reticle in a global table `0x8259AFAC` of three (player 1's,
player 2's, one shared, drawn in player 1's colours), so with players 3 and
4 both masks only one of their reticles was drawn. The original's update
still registers; right after it the reticle moves to a table of ours (one
entry per player plus the shared one) and the draw (`sub_82162540`) is
rewritten over ours. The reticle's colours come from two-entry tables by
player (`0x825A72FC`, and `0x82507760` for its flashing variant: player 1
red, player 2 green): players 3-4 use their marker colours.

## 20. A NaN position (safety net)

At the save totem in the first level after Crash's house, player 3's
hidden Crash, riding as a mask, was given a NaN position: leaving the mask
it stayed invisible, picked up mission items and mojos it never touched
(the optional missions ticked, the shared mojo count jumped) and held the
co-op camera, so player 1 couldn't walk away. Found by adding positions to
`--debug_coop_trace`, then a gdb watch on that Crash's position: the NaN
came from the physics behaviour's "set position" (`sub_8217F528`, which
snaps the position from the mask's message to the world with
`sub_822E6AA0`). The exact cause is still unknown: the mask's matrices were
valid, and it only happens at that spot. A "set position" that ends at a
NaN now keeps the previous position (logged), which removes every symptom. (Cause found later: section 34.)

## 21. Who controls what: devices, players and menus

Three problems showed up once three and four players could play together:
a device moved to another player in the Controls menu (F6) often did nothing
or drove someone else, players 3-4 couldn't use menus at all, and a menu
opened by one player (the save totem, an upgrade, the name screen) was
worked by another.

**Sockets and players.** The 360 game asks for four controller *sockets*
(XInput users 0-3) and decides by itself which socket belongs to which of
its players: the title screen gives player 1 the socket that pressed START,
and a START on a free socket in play joins as "the first free player". The
Controls menu's choice picked a *socket*, so "Player 2" there and the game's
player 2 could be different people, and moving one device could leave a
player with an empty socket. Now one meaning everywhere: **socket N = the
game's player N**.

| Where | What |
|---|---|
| the join (`sub_82264988`, hook `MorePlayersJoinPick`) | the controller in socket N joins as player N (if N < `--local_players` and player N isn't playing), never as "the first free player" |
| the controller setter (`sub_82266150`) | player p is always given socket p (the title tried to give player 1 the keyboard's own socket when the keyboard was set to player 4) |
| `input/players.cpp` | outside play (game state != 5: title, main menus, loading) every device also answers on socket 1, so any device can start the game and work the main menu (which listens to player 1 only) |
| the Controls menu | moving a device onto a player **swaps**: the devices that were there take the moved device's old player; the list offers players 1 to `--local_players` |

**How the menus read buttons.** Every front-end screen asks "was button B
pressed?" through one script method, `IsButtonPressed` (`sub_822652B0`;
`r4` button, `r6` a player or -1). The front end's script methods were
listed from their registration function `sub_822636D8` (names next to
addresses: `StoreWhoPausedGame` 0x82265968, `ResetPlayerWhoPausedGame`
0x82266120, `GetPlayersControllerNum` 0x82266130, `SetInMainMenuFE`
0x8225F870, `ShowSavePrompt` 0x8225F718, `HasUpgradeToPresent` 0x822635E8
...). With `r6` = -1 the answer comes from:

* the menu owner, front end `+8536` ("PlayerWhoPausedGame"), while the game
  global's byte 168 bit 0x10 is set (on in the pause menu and the level-up
  screen); in that mode a question naming another player is refused too;
* player 1 only in the main menus (`+8594` bit 0x20, `SetInMainMenuFE`);
* otherwise a loop over the players (**0..1**) or over every controller
  (0..3), by button.

The owner is `+8540` (who last pressed START in play, recorded by
`sub_82265978` inside the 0..1 player loop) copied by `StoreWhoPausedGame`
when a pause menu opens. The level-up screen (`CUpgradeScreenAction`,
vtable `0x82025AA4`: slot 4 Enter, 5 Update, 6 Exit) goes through the same
step, so it belonged to whoever last pressed START, usually player 1: only
that player could close it. The totem's menus run with no owner. Front
end flags found on the way: `+8592` 0x20 map, 0x08 tutorial, 0x04 save
prompt (set the moment Crash uses the totem), 0x02 mini-game menu, 0x01
game complete; `+8594` bit 0x80 = a menu is on screen in play (the totem's
question, the pause menu, the whole save-list flow); the confirm box at
`+172` (its byte `+4`: 0x80 enabled, 0x40 showing; update `sub_8225DE68`
asks for left 27, right 40, A 1).

Traced with fake controllers at the save totem: player 2's A answered the
totem's question, player 3's never did; player 3's START never paused.

**The rule now** (`src/players/menu_input.cpp`), while a level is played:

* the three player loops of `IsButtonPressed` cover every local player
  (manifest hooks `MenuInputPlayerLoop`), so players 3-4 can pause and use
  menus;
* a question for "anyone" goes to the menu's owner only, when there is one:
  1. a pause menu: who paused (`+8536`);
  2. the player who last used an object (`CInteractorBehaviour`
     `sub_8214A9A8` sends the object nearby message 2 with its own
     character at `+28`): the totem's question if it appears within 8 s,
     then the whole flow behind it (save list, overwrite question, name
     screen) while `+8594` bit 0x80 stays set; also the save prompt and
     mini-game menu flags.
* the level-up screen answers to every player: upgrades are shared, like
  mojos. Between its Enter and Exit each playing player is asked in turn,
  each one as the stored owner for the length of its own question (the
  game's owner check refuses anyone else), and the owner is put back;
* anything else (tutorials, the map) and every question naming a player
  stay as they were.

Tested with fake controllers: player 3 uses the totem, players 1 and 2 press
A, Down and Right throughout: only player 3 answers the question, moves in
the save list, opens the overwrite question and types in the name screen.
Player 3 pauses: player 1's Down and START are ignored, player 3 scrolls and
unpauses (the title then reads "Paused": the game only has "Player 1/2
paused" texts). Two players: after the totem, player 2 pauses and owns the
pause menu. Keyboard set to player 4: Enter leaves the title, the arrows
move the main menu, and in a level its START joins as player 4. The
level-up rule was tested by applying it to a pause menu (a temporary
switch): player 2 paused, players 1 and 3 moved the cursor and player 3
closed it. A real level-up couldn't be set off by a script: calling the
upgrade check directly (`sub_82177D38` with "present" = 1, as the
behaviour's message handler `sub_82177AA8` does) opens the screen but its
reveal (`sub_820E57A0` -> `sub_820E5E08`) reads a null pointer, for player 1
as much as player 2: something a real mojo pickup prepares is missing.

`--debug_menu_input_trace` logs every press a menu hears (button, the player
asked, who it was answered for and why, the caller), START presses, owner
changes, interactions, game state and flag changes.

## 22. Titans carried into the next level by players 3 and 4

A player 3 or 4 riding a titan into a level change arrived on foot, the
titan gone. Carrying a titan takes three steps, and two of them stopped
at player 2:

1. **Before the level change**, `sub_8229CB78` walks the players
   (`r19 = p`, `r22 = 24 + 4p`, `r28 = 1028p`): the character's state goes
   into list A (`0x825A6280 + 1028p`), the ridden titan's template name
   into the game object's carried-actor name (`sub_822705D0`) and its state
   into list B (`0x825A6A88 + 1028p`). The loop had a "player < 2" guard
   and ended at `r22 = 32`. It now runs for every local player with the
   section 16 hooks (guard, character and titan reads, loop end) plus the
   list A/B base hooks of section 10. Players 3-4's lists and names live in
   our block.
2. **While the next level loads**, the level loader `sub_822E5E00` (mode
   3, `0x822E606C`-`0x822E60B8`) hashes each player's carried name and
   references its inventory section (`sub_822E44B8`), which loads the
   titan's package. Its counter stopped at 2. With step 1 fixed but not
   this one, player 3's titan was created without its assets: the physics
   set-up (`sub_8217F808`) looked up the titan's `EllipsoidShape`, got
   null, and `sub_822531E8` read `null + 0x1C` (fault loop, caught with
   `tools/play.sh --catch`'s gdb script). A new loop-end hook
   (`MorePlayersLoopEndPlayer`) runs it for every local player.
3. **At the spawn**, `sub_8229C6F8` reads the name and lists back (4-player
   since sections 10 and 15) and puts the player in the titan.

Tested with three players: player 3 takes a pocketed Roller out (RB),
player 1 walks into the next level, and player 3 starts that level on the
Roller with its level, mojo and health unchanged, without errors.


## 23. Deaths with three or four players

**The bug.** With `--local_players` 3 or 4 and three or more players in
game, a player other than player 1 who died (a fight, a pit, the cheat
menu's Kill) lay on the ground for good: health 0, co-op state still 2, no
drop-out, no respawn. Player 2 too. With two players, player 2's death drops
it out (state 0, back to the mask, "Please Wait", then "Join Game").

**Where deaths are handled.** Not in compiled code: in the scripts.
`script/objectives/objectives.lua` (Radical's Lua 5.0 layout,
`notes/scratch-tools/dis50.py` reads it) has four objectives, each
"`WAIT_NumPlayers(n)` AND `WAIT_PlayerIsDead(p)`, then `DO_ResetPlayer(p,
drop)`":

| Objective | n | p | Reset |
|---|---|---|---|
| `OnePlayerOutOfPack_P1_Dies` | 1 | player 1 | fade out, back at the checkpoint |
| `OnePlayerOutOfPack_P2_Dies` | 1 | player 2 | fade out, back at the checkpoint |
| `TwoPlayersOutOfPack_P1_Dies` | 2 | player 1 | drops out, the other plays on |
| `TwoPlayersOutOfPack_P2_Dies` | 2 | player 2 | drops out, the other plays on |

`n` is the number of players **in game** (state 2; `CRequirementNumPlayers`,
check `sub_822A3178` = `GetCurrentNumPlayers` `sub_82270590` == n). With three
or four in game nothing matched, and players 3-4 have no objectives at all.
`WAIT_PlayerIsDead` = `CRequirementActorIsDead` (vtable `0x82040B30`, check
`sub_822A01E8`, player at `+20`): the game object's alive byte `+36 + player`
is 0. Crash's code writes that byte by his own player number (`+320`; e.g.
`0x821AC96C`), so players 3-4's land in `+38` / `+39`, unused otherwise.
`DO_ResetPlayer` = `CActionResetPlayer` (vtable `0x8203FCEC`, player at `+8`,
"drop" in bit 0x80 of `+12`); its work, `sub_82297928`, reaches the dying
Crash's co-op behaviour (message kind 48, sub-kind 8 -> `sub_82235760`: state
0, sub-state 6). Its per-player reads were already opened to four players
(manifest hooks at `0x82297954` / `0x822979C8`). Found with a write watch on
the state table (two players: the drop-out came from `sub_82234DC8` <-
`sub_82235350` <- ... <- `sub_82297928`; four players: never called).

**The fix** (`more_players.cpp`): the scripts' own rules, widened.

1. `WAIT_NumPlayers(2)` = two **or more** in game (only these objectives and
   one more n = 1 rule in the same file use `WAIT_NumPlayers`).
2. `WAIT_PlayerIsDead(player 2)` = one of players 2-4 in game is dead (the
   first found is remembered).
3. `DO_ResetPlayer(player 2)` resets the one remembered.

Tested with four players on foot, with and without god mode: players 2, 3
and 4 killed one after another each drop out (states 2 0 2 2 -> 2 0 0 2 ->
2 0 0 0); player 2 gets its "Please Wait" countdown, players 3-4 "Join Game"
in their corners right away (cause and fix: section 24);
players 3-4 rejoin with START and leave the mask with B, with full health.
Player 1 dying while the others play drops out too, as with two players.
Two players: unchanged.

## 24. Players 3-4 on their own: countdown, drop out, "the other player"

**The countdown.** A player who drops out after a death sees "Please Wait
5.. 1" in its HUD corner, then "Join Game"; START is refused until then.
It is per player, kept by the dying Crash itself:

* `CCoOpCountdownBehaviour` (vtable `0x82037E6C`, field
  `m_CoOpCountdownBehaviour` of every Crash): seconds left at `+28`, counted
  down by its update (slot 4); script methods `StartCountDown` (`sub_82236EF0`,
  f1 = seconds), `StopCountDown`, `IsACountDownActive`; messages 48/14
  (running?) and 48/15 (whole seconds left + 1) answer the HUD.
* Started from data, not code: `fighttrees/Crash.bfig`'s death node runs
  `SetPlayerCoOpSubState(DEAD)`, `HideAndAttachToOtherPlayer`,
  `m_CoOpCountdownBehaviour:StartCountDown(5)`, then
  `SetPlayerCoOpState(NOT_JOINED_GAME)`. Caught with a temporary hook on
  `sub_82236EF0` (guest stack: the Lua VM `0x8240xxxx` called from Crash's
  message handler `0x821AD8BC`): it ran for players 2, 3 and 4 alike.
* Crash's compiled fight tree asks `IsACountDownActive` before a join, so a
  START during the countdown is refused for every player.
* The HUD display's corner (`sub_82269480`): while the player is out and its
  sub-state is DEAD (1), it asks **its player's Crash** (game object list,
  `0x822695EC`) whether a countdown runs and shows "Please Wait N", else
  "Join Game".

Players 3-4 showed "Join Game" at once because that lookup went through the
port's "joined players only" guard (section 10): a dropped-out player 3 is
"not joined", so its corner found no Crash and never asked. Player 2's
hidden Crash always answers. The site now lets every local player through,
like the display's other lookups (section 18). Tested with four players:
players 3, 4 and 2 killed (2 and 4 in the same frame): each corner counts
down from 5 on its own clock, then "Join Game"; player 3's START during its
countdown is refused, after it player 3 joins; two players unchanged.

**"The other player" by number.** `CCoOpBehaviour`'s helper `sub_82235B00`
answers "player 2 for player 1, player 1 for everyone else". Its users, by
the script names registered at `0x82235E70`..:

| Function | What "the other" was used for |
|---|---|
| `IsOtherPlayerDigging` `sub_82234AE0` | the other's digging flag |
| `DeatchFromOtherPlayerAndUnhide` `sub_82235258` | leaving a mask at the host's height while it digs |
| `IsOkayToLeaveMaskState` `sub_82235A80` | no while the other is DYING |
| Drop Out (`sub_822357B0`, front end message 48/7) | the rider forced out of its mask |
| `ForceOtherPlayerToBecomeMask` `sub_82235B70` | the one forced into a mask (Crash.bfig, before `InteractWithInteractable`) |

With more than two players "the other" is now the partner the mask code
already uses (`sub_82235B10`: the Crash carrying me if I am a mask, else the
nearest Crash on foot). Sub-state numbers (registration at `0x8223619C`):
0 joining, 1 dead, 2 no-exit message, 3 leaving the mask, 5 forced into a
mask, 7 dying; unnamed 4 (forced out of the mask), 6 (dropped out), 8 (a
mask dropping out), 9 (nothing going on).

* **Drop Out** chose its path by "players 1 and 2 both in game": player 3
  dropping out while player 2 was a mask set player 1's sub-state to 4. Now
  (two midasm hooks on its state reads + a wrapper): the "on foot, someone
  else plays" path when nobody rides the player, else the "free my riders"
  path, which frees every rider. Tested: player 3 drops out with players 2
  and 4 as masks on player 1; player 1 untouched.
* **ForceOtherPlayerToBecomeMask** worked only with players 1 and 2 both on
  foot and forced one of them; now every other player on foot is forced
  (three masks fit on one Crash). Not tested in play yet (it needs the
  interaction that calls it).


## 25. Combo meters for four players

The **combo meter** (`CComboCounter`, vtable `0x82039E38`; the green star
with the number of hits in a row) already existed for players 3-4 (section
19), counted their hits, and answered "yes" to "do you want to draw", yet
nothing showed on screen. Two reasons:

* **Drawn outside the 2D block.** The front end's draw `sub_82263328` draws
  the meters and the "counter now" prompts between a "begin 2D"
  `sub_82262FA8(fe, 1, 0, 1)` and an "end 2D" `sub_82263198(fe)`, only when
  `+8593` bit `0x10` is set. Players 3-4's were drawn after the original
  returned, i.e. after the end: invisible. They now get a begin / end pair
  of their own (the same pair the reticle draw uses). Players 3-4's counter
  prompts had the same problem.
* **One place for "everyone but player 1".** Both draw parts
  (`sub_8225D570` star, `sub_8225D300` number) ask `sub_8225D798` where the
  meter stands: player `+3148 == 0` at the left HUD's x + 50, any other
  player at the right HUD's x - 50 (`0x82506B74`), and y = 200
  (`0x82506B78`, mid-screen) for everyone. Player 3's and 4's meters would
  have covered player 2's.

With three or four players, `sub_8225D798` is wrapped: the side follows the
player's HUD corner (players 1 / 3 left, 2 / 4 right), and the height moves
next to the player's HUD: players 1-2 centred just under the mojo count
(the count's lower edge, an 8-unit gap, then the meter's resting half size
38.4 = scale x 1.2 x 32 from its draw), players 3-4 the same mirrored top to
bottom (y -> 480 - y, the HUD's own mirror). With two players the game's
own place is kept.

Test without a fight: the debug FIFO command `cheat combo <player> [hits]`
counts hits on a player's meter the way a landed hit does (`sub_8225D840`).
Four players, 5 / 7 / 9 / 11 hits: four meters, each by its own corner.
Real hits by players 3-4 (on foot or in a titan) still need a play test.

## 26. "P3 Paused" / "P4 Paused", and players 3-4's corner texts off screen

**The pause title.** The pause menu (`CPauseScreenAction`, vtable
`0x82024484`, Enter `sub_820D9770`) and the Options screen opened from it
(`CInGameOptionsScreenAction`, vtable `0x82023594`, Enter `sub_820CDAD0`)
pick their title by the menu owner (front end `+8536`): 0 ->
`InGame_Pause_Player1` ("P1 Paused"), 1 -> `InGame_Pause_Player2`, anything
else -> `InGame_Pause_Paused` ("Paused"). The game's text list has no player
3-4 entries. Both keep the title element at `+24` and set it with
`sub_82371CE0(element, key)`, which looks the key up in the text list and
keeps a pointer to the UTF-16 string at element `+156`. Both Enters are now
wrapped (`menu_input.cpp`): for owner 2-3, player 1's text is looked up the
same way, its digit 1 becomes 3 / 4, and the copy is set with
`sub_82373360`. The title follows the game's own text (and language).
Tested with fake controllers: "P3 Paused", "P4 Paused", also on Options.

**The countdown that ran unseen.** A dropped-out player 3 or 4 sometimes
saw nothing in its corner, neither "Please Wait N" nor "Join Game", while
START was still refused for 5 s (the countdown ran). A temporary log of the
corner (`sub_82269480`) showed every check passing (dead, a spare
controller, text elements marked visible). The cause was the texts' place
in the patched HUD package: the "Join Game" pages of players 3-4 had their
texts at y = 492, above the top of the 480-unit screen. Their y is
computed from players 1-2's base y (`+256` of a display), and the data
patch read it from player 1's display while a level loads, when that
display wasn't set up yet (0) or had been freed with the previous level's
HUD. The base y is a constant: `sub_82265BB0` returns the float at
`0x82047014` (456). The layout now reads that constant. Tested: player 3
(players 1 and 3 in game, player 2's controller connected) and player 4
each show "Please Wait 5 .. 1" in their corner.

**A stray "no B" icon with three local players.** With `--local_players=3`
a red crossed-out B stood in the bottom right corner all the time. A
temporary guest-stack log on the sprite draw (`sub_823A7218`) placed it in
the front end's page draw (`sub_82263584` -> Scrooby): an element of the
in-game page. The HUD patch added players 3 **and** 4's copies whenever
more than two players were set; with three, player 4's copy of player 2's
counter prompt (`CounterButtonPlayer4`: a text in the button-glyph font
`Titans_Small`, normally the Y of a titan's dodge-counter) was never set up
and kept its authored state: shown, with a crossed-out B glyph. Copies are now made only for the players there
are. Tested with three and four local players: no icon.

## 27. The "counter now" Y with four players

When a titan winds up a heavy attack, a Y in a red star invites a
dodge-counter (dodge + heavy attack). The prompt is `CCounterOpportunityDisplay`
(vtable `0x82039F00`): its set-up `sub_8225E3E8` places it at the BOTTOM
corners (x from `sub_82265AE8` left / `sub_82265B48` right, y 24 from
`sub_82265BC0`, mirror +1 / -1; its text then goes to x + 50 x mirror,
y + 55). The game shows it with `sub_8225E760(prompt, 1)`: a 0.1 s timer at
`+36`, renewed every frame while the titan winds up; the update counts it
down and the prompt shows while it is >= 0.

With three or four players the bottom corners belong to players 3-4's HUD:
players 1-2's stars covered players 3-4's portraits, and players 3-4's,
moved like their HUD (24 - 349), stood 325 units below the screen. Also,
players 3-4's prompts are set up BEFORE players 1-2's, so player 4's copy
of player 2's x read 0 (its star went bottom left).

Now, with 3-4 players, every prompt stands beside its own HUD toward the
screen's centre: past the end of the health bar, level with the portrait's
centre; players 3-4 mirrored top to bottom like the rest of their HUD.
Player 4's right-side x comes from the corner helpers' symmetry (left x +
right x = the float at `0x82046F34`, 640). HUD units are 1.5 px at 1280 x
720 in both directions, the 640-unit width centred (origin 160 px). Two
players: the game's own place.

With 3-4 players the prompt is also 0.75 x its size: two hooks scale the Y
text's scale (1.2 from `0x82020C28`, before `sub_82371198` at `0x8225E52C`)
and the star's half size (35 from `0x8201F5A0`, in the draw `sub_8225E658`
at `0x8225E6A4`; the star is one quad around x + 50 x mirror, y + 60).

**Layering.** Inside the front end's draw (`sub_82263328`) the meters and
prompts come first (loop `0x822634E0`-`0x82263560`), then the in-game page
(`0x82263580`), which holds every prompt's Y. Players 3-4's stars were drawn
after the whole function, over their own Y. They are now drawn before it,
in a 2D block of their own: the page's Y lands on top for all four.

Test without a titan: the debug FIFO command `cheat counter <player>` sets
the prompt's timer to 4 s. `--debug_coop_trace` logs "player N's counter
prompt shown" when a titan's wind-up starts one. Tested in play with four
players: players 3 and 4 get theirs.

![Four players' counter prompts beside their HUDs](../images/four-players-counter-prompts.jpg)

## 28. Paw prints for players 3 and 4 on the loading screen

(Online, the paws show whose PC is still loading: finding 72, section 24.5.)

The loading screen (`CLoadingScreen`, vtable `0x8203B0CC`, the front end's
element at `+304`) shows a trail of paw prints per player that has a
controller (the front end's `sub_82266130` >= 0), so player 2's trail
appears once player 2 has joined; each player steers their own with the left
stick (section 14). Both trails live inside the object, 548 bytes each from
`+20`: ten prints of 52 bytes (four corners, then the alpha at `+48`), the
newest print's index at `+520`, position and heading after it. `+1116` is
the step timer, `+1120` the time shown. Update = slot 3 `sub_8226B2C8`
(a step = the timer wrapped: every present trail puts down its next print),
draw = slot 4 `sub_8226BDA0` (the page, then every print through
`sub_8225F108(this, print, foot UVs, ARGB, picture)`), reset of the trails
= `sub_8226BF90`. Colours: one player = white (`0x825078E8`); two = player 1
orange (`0x82507920`), player 2 blue (`0x82507924`), alpha from the print.
The foot UV corners are 0 and 1 (constants `0x82046720`, `0x8201EE28`),
the second set mirrored for the other foot.

Players 3-4 get a SHADOW loading screen (guest heap) whose two trails are
theirs. After the real update the game's own update runs again on it, with
the same step timer and the controller lookup shifted by two
(`more_players::ShiftControllerLookup`): players 3 and 4 steer their own
trails and step in time with the others. After the real draw, the shadow's
prints are drawn with the real screen's picture, in the players' marker
colours (`--marker_colour_player3` green, `--marker_colour_player4`
purple). Player 1's trail also takes its two-player colour when only player
3 or 4 is in (the original counts players 1-2 and would draw it white). The
shadow is reset with the real one. Nothing of this runs while players 3-4
have no controller, so two-player games are unchanged.

Tested with fake controllers on a level change (Wumpa Island cliff, walking
left): all four trails, each in its own colour; with only player 3 joined,
player 1 orange plus player 3 green, no blue or purple.

![Paw prints of four players on the loading screen](../images/loading-paws-four-players.jpg)

## 29. Markers of their own for players 3 and 4

The marker over a player's head (`CPlayerIdentifierArrow`, vtable
`0x8203B21C`) is a banner with a stylized digit plus a small arrow, tinted in
the player's colour (section 19 gave players 3-4 markers of their own,
showing player 1 / 2's banner in green / purple). Its set-up (`sub_8226CF10`)
finds its pictures by NAME KEY: an 8-byte hashed name built at startup by
`sub_8236ACB8(key, "HUD_coop_player_one.tga")`; two keys at `0x825A5B20`
indexed by the player, the arrow's at `0x825A5B18`; `sub_820D88D0(4, &key)`
finds the loaded texture. The draw uses `+12` (the player's banner) and
`+20` (the arrow); `+16`, the other player's number, is looked up but never
drawn. The game ships only "one" and "two".

The pictures are Pure3D textures in the 16 in-game menu packages (the ones
holding `InGame.prj`): `0x19000` texture (name, 32 x 64, 8 bpp, ...) ->
`0x19001` image -> `0x19002` image data = a u32 size and a whole TGA file
(8-bit palettized, 256 x 32-bit palette, top-left origin). The white banner
is at alpha 254, the black symbol and frame at alpha 100 (about 39%: the
world shows through), anti-aliased greys between.

Pictures for players 3-4 were drawn for the port, in the style of the
game's "1" and "2" (after the save-slot numbers of *Crash of the Titans*):
`assets/markers/HUD_coop_player_three.png` and `..._four.png` (32 x 64,
white, black and greys), copied next to the exe at build time and read at
startup; a copy with the same name in `<user data>/markers/` replaces them
(custom markers). Their opacity
follows the game's banners: alpha from brightness (black 100, white 254,
nearly transparent pixels dropped). A data patch adds to every in-game
menus package two textures built like player 1's, `HUD_coop_player_three.tga`
and `..._four.tga`; the set-up builds their keys with the game's own
function, checks the texture is loaded, and a midasm hook at `0x8226CF3C`
gives players 3-4's lookup that key. Without a picture (or a package without
the copy), player 1 / 2's banner as before.

Tested with four players (fake controllers): players 3 and 4 show their own
banners, before and after a level change.

![Players 1, 4 and 3's markers](../images/markers-players-three-four.jpg)

## 30. "Drop Out" in the pause menu with three or four players

With more than two local players, no pause menu offered **Drop Out**,
players 1 and 2 included; two-player games had it.

The pause menu has two versions in `fighttrees/Frontend.bfig`: under
`PauseScreen` (node 868, decision `sub_82121B48`) the branches `TwoPlayer`
(870, with `ExitDropOut` 882) and `OnePlayer` (871, without). The same pair
exists under `NoSavePauseScreen` (901: 903/904) and `DemoPauseScreen` (936:
937/938). Every one of these choices asks `HaveBothPlayersJoinedGame`
(`sub_82265FB8`): the three decisions and the six branch checks
(`sub_82122E38`/`E80`, `F38`/`F80`, `sub_82123010`/`58`), 12 calls in all.

Its 13th caller is the join (`sub_82264988`, call at `0x82265064`): "no room
for another player". Section 9 widened the function for that caller ("have
**all** local players joined?"), so with `--local_players=4` and fewer than
four in game the pause menus heard "no" and took the `OnePlayer` branch.

The function now tells its callers apart by the return address: the join
still hears "all of them", every other caller hears "at least two players in
game" (the original's meaning, players 1 and 2 both joined, for any number
of players). Two players: unchanged (the original function).

Tested with four local players (fake controllers): players 1 and 2 only:
"P1 Paused" and "P2 Paused" both offer Drop Out; three in game: player 3
drops out through its menu (states 2 1 1 0 -> 2 1 0 0), then player 2
(-> 2 0 0 0); player 1 alone: the menu without Drop Out; players 4, 3 and 2
join again (-> 2 1 1 1).

## 31. Player 1 dropping out (and coming back)

The rules, the original's two-player ones kept for four: any player may drop
out, player 1 included, while at least one other player stays in game; the
last player in game can't (section 30's menu choice already follows that);
a player who dropped out can join again. Three things broke them.

**Player 1 never came back.** The original's join takes player 2 if player 2
is out, else player 1 (`r31` = 0 at `0x822650E4`): with player 2 in game,
player 1's START (or B, "Join Game") brings player 1 back. The port's "socket
N = player N" rule (section 21) only let sockets 1-3 join. Socket 0 now joins
as player 1, but only while another player is in game (with nobody in game,
for instance the moment a level starts, the original never picks player 1
either). Two players: player 1 drops out, then START or B joins as the mask,
B again puts player 1 on foot.

**A "ghost" player 1 with players 3-4.** Dropping out sets the player's
state to "not joined" and its sub-state to 5 (forced into a mask), then sends
its Crash message 10. Every frame, a fight tree whose player has sub-state 5
or 6 runs `sub_820C0EF0` (from `sub_820C10A0`, which stores the exit it
picks at tree `+144`). Once the state is "not joined" it takes the exit to
`CoOpNotJoinedGame` (Crash.bfig; exit 1044, state 1051), whose action runs
`HideAndAttachToOtherPlayer` (`sub_82235160`): the Crash hides as a mask on
a player in game. That exit is taken only if **the other player** is in game,
player 2 for player 1 and player 1 for everyone else. With players 1 and 3,
player 1's "other" was player 2: nothing happened, and player 1's Crash
stayed in the level, still steered by its pad, without a HUD, unhittable,
and its START could not rejoin a Crash that was never put away. Found by
logging the tree's transitions (`sub_820C1578`, node number at `+28` of the
node) and pending exits (`sub_820C0738`) after a two-player drop (exit 1044,
then `CoOpNotJoinedGame` and `HideAndAttach` within 20 ms) and a
three-player one (no transition at all). A midasm hook before the
comparison at `0x820C0FA0` now answers "in game" when any other player is
on foot. The same function also ejects a dropping player's Crash from a
jacked titan, for players 1-2's titans only (game object `+24` / `+28`); a
wrapper does the same for players 3-4's.

**Players 3-4 couldn't pause while player 1 was out.** The front end's
in-game decision (`sub_8211E850`) opens the pause menu on START only when
`sub_82265A60` says "no". That helper loops over players 1-2 and says "yes"
when every one of them with a controller passes a per-controller check
(`sub_82272D68`). With no controller in players 1-2 the answer was a vacuous
"yes". Its loop now runs for every local player (`MorePlayersLoopEndPlayer`
at `0x82265ACC`). Found with `--debug_menu_input_trace`: player 3's START
was seen, but no `StoreWhoPausedGame` followed.

Tested with fake controllers. Two players (both on foot, and with player 2
as the mask): player 1 drops out, is hidden on player 2's Crash, and comes
back with START or B. Three local players, players 1 and 3: player 1 drops
out and hides on player 3's Crash (states 2 0 2 0 -> 0 0 2 0); player 3
pauses (no Drop Out: the last player in game); player 1 comes back with
START (-> 2 0 2 0), and player 3's pause offers Drop Out again. Four local
players: section 30's sequence unchanged.

## 32. Markers without player 2

With players 1 and 3 (or 4) in game and no player 2, no marker showed over
anyone's head; they appeared the moment player 2 joined. Every marker was
being drawn, invisibly: the markers fade in and out together, and a count
of the call rates under gdb (group draw `sub_8226D958`, each marker's draw
`sub_8226D358` and update `sub_8226D0B8`) next to the fade globals (current
mode `0x8259B168`, target `0x8259B16C`: 0 hidden, 1 fading in, 2 shown)
showed the mode stuck at 0 until player 2's join, then 1, then 2.

The fade machine (`sub_8226D130`, every frame) and the "show them" call on
every co-op state change (`sub_8226D318`, from `SetPlayerCoOpState`
`sub_82234DC8`) both fade the markers in only when `sub_8226DBB0` returns 2
or more: the number of players with a co-op state other than "not joined",
counted over players 1-2. These two are its only callers; it now counts
every local player (same answer with two). Tested with players 1 and 3:
player 1's "1" and player 3's "3" over their heads.

## 33. A lost controller: a message anyone answers

**What happened.** A player in a level whose controller disconnected, or
was moved to another player in the Controls menu (F6), got the game's pause
menu ("P2 Paused") owned by that player, and nobody could close it until
that controller came back: menus answer to their owner (section 21).
Players 3-4 had no handling at all.

**The game's handling.** The controller list (game global `+56`) keeps
"controller missing" flags at byte `+80`, two kinds for each of players 1-2
(set by `sub_82275128`, read by `sub_822750E0`; four bits, no room for
players 3-4), updated by the device-change handler `sub_82274CF8`. Every
frame the front end's `sub_82262D78` (called by the frame function
`sub_8227C5D8`) shows a message element in the menus and, in a level, sets
the pause request (`+8594` bit 0x02) with the menu owner (`+8536`) = the
player whose flag is set. Reproduced with fake controllers: player 2's pad
unplugged opens "P2 Paused"; player 1's A, B and START do nothing; player 2's
A after plugging it back in closes it.

**The port's handling** (`src/players/lost_controller.*`, on by default,
`--lost_controller=false` = the game's): the game's own question box, the
one a save totem asks "Do you want to save the game?" with.

* in a level the game's check is replaced (the menus keep it);
* every frame, a player in game (co-op state other than "not joined") with
  no device playing as them (`input/players.h`) pauses the game with the
  game manager's own pause (`sub_8227C8E8(manager, on)`: `+168` bit 0x20,
  sound and rumble paused) and opens the question box through its script
  method `ShowConfirmMessage` (`sub_8225F758`: front end `+172`, its text
  element at front end `+192`, f1 = an automatic answer after that many
  seconds, -1 = none). The text is ours (set with `sub_82373360`, like
  "P3 Paused"; section 26), the button pictures are the prompt font's own
  characters (U+00B4 = the Y button):
  "Player 2's controller disconnected. Reconnect it, or press (Y) to drop out
  Player 2." The Yes / No row (the box's menu, `+16`) is hidden while the
  box is ours (`+110` bit 0x80 = visible). "drop out" is offered only while
  someone else is in game;
* any player's Y drops that player out: the pause menu's own Drop Out
  (`sub_82266040`, which drops the menu owner: the owner is set to that
  player for the call). The game's XInputGetState wrapper (`sub_824742F0`)
  hands every socket's new presses over and gives the game an untouched
  pad while the box is up, so the box never answers by itself;
* once a device plays as that player again: "Player 2's controller is back.
  Player 2: press any button to resume." That player's press closes the box
  (`sub_8225E1D8`) and unpauses;
* the only player in game gets no player number and no drop out:
  "Controller disconnected. Reconnect your controller to continue.", then
  "Controller reconnected. Press any button to resume.";
* several controllers gone at once: one player at a time, lowest number
  first; once one is dealt with the box goes straight on to the next (the
  game stays paused). A player dropped from the box counts as out at once
  (its Drop Out completes as the game runs on), and one whose controller
  came back meanwhile needs no box;
* the box waits while a menu is on screen in play (front end `+8594` bit
  0x80: a pause menu, the totem's question and save list). A menu whose
  owner has no controller answers to every player (`menu_input.cpp`, like
  the level-up screen), so a lost player's own pause menu can be closed
  (or used to drop them out) by the others.

Three traps on the way. The box's text change allocates from the game's
"current heap": called from where this runs (the frame function's
`sub_822B3D60`) that heap had no room, the copy failed and the game wrote an
AssertLog and stopped (gdb on the assert writer `sub_8227A7A0`: ...
`sub_8227E890` <- `sub_82373360`); the box's own update makes heap 7 current
around its text change (`sub_823574E8(7)`, `0x8225E160`), and so does this
code around everything it does with the box. In a level the box closes
itself unless the game is paused with bit 0x20 (`0x8225DEB4`): the
developers' screenshot freeze (bit 0x04, the cheat menu's) left it
invisible. And `+168` bit 0x10 isn't set behind the pause menu: the first
version opened the box over player 2's pause menu, and dropping player 2
out from there made the game read null + 0x14 in a loop. (A first version
drew its own ImGui box with "Continue"; the game's box matches the game.)

For tests the debug FIFO unplugs a fake controller (`p<N>.unplug` /
`p<N>.plug`); the first fake controller now counts as a device of player 1
(`debug-pad-1`).

Tested with fake controllers: two players: player 2 unplugged -> the box,
no "P2 Paused"; plugged back in -> "is back", player 2's A resumes; unplugged
again, player 1's Y drops player 2 out (states 2 2 -> 2 0); a save totem's
question afterwards has its text and Yes / No back. Player 2's pause menu
open when its pad goes: player 1 resumes it, then the box, Y drops player 2
(no fault). Three players: player 3 unplugged, player 2's Y drops player 3
out; player 3 alone in game (players 1-2 dropped out) unplugged: "Reconnect
it to carry on", Y ignored; plugged back in, player 3's A resumes. Players 2
and 3 unplugged together: player 2's box, Y drops player 2, straight on to
player 3's box, Y drops player 3, the game goes on; the same with player 3
plugged back in during player 2's box: after player 2, the game goes on.
Player 1 alone (`p1.unplug`): the solo texts, a press without a controller
does nothing, plugged back in, A resumes.

![The game's question box: a lost controller](../images/lost-controller-question-box.jpg)


**The drop-out key on the keyboard (2026-10-15).** The message first wrote
the PLAY prompt for Y ("´"), which on the keyboard shows Heavy attack's key
(the right mouse button). The box is a menu, though: there the keyboard's Y
is the menu Y key (Backspace by default) and a right click means Back, so
pressing what the box showed did nothing. The text now uses the menus' own
Y picture (`prompt_icons::MenuGlyph`): Backspace on the keyboard, Y on a
controller. Tested with a fake second controller pulled out and the keyboard
on player 1: the box showed the Backspace key, and Backspace dropped player
2 out.

## 34. The NaN position, found: players 3-4's aim point

Section 20's safety net logged about ten "set to a NaN position" warnings
every time player 3 or 4 joined as a mask, and players 3-4's aiming reticle
(section 19) never worked reliably. Both had one cause.

**The chain, traced backwards from the warning.** A temporary probe on the
physics "set position" (`sub_8217F528`) showed the message's whole matrix was
already NaN on arrival, so the snap to the world wasn't to blame. A walk up
the guest stack (saved return addresses along the back chain) led through two
message forwarders (`sub_82103C88`, `sub_8221D730`) to the message's author:
the mask's own update, `CMaskAttachableBehaviour` slot 4 (`sub_82237778`). It
builds the mask's spot on its host (`sub_82237650`: host joint matrix x host
world matrix + offset; valid), smooths it with a small spring (`sub_82238380`),
then sends a `CActionTeleport` (vtable `0x8202187C`) to the rider's hidden
Crash. The spring's facing step (`sub_822380E0`) asks the rider "what are you
aiming at?" (message type 38, sub-kind 7) and turns the mask toward the
answer. The answer comes from `CReticleAimingBehaviour` (`sub_82161D28`): its
aim point. Player 2's was a real point in the level; player 3's was NaN and
player 4's about -6e31. A NaN direction makes the mask's matrix NaN, and NaN
then sticks (the spring's "too far, snap back" test is false for NaN).

**Why the aim point was wrong.** The reticle's update (`sub_822AC668`) casts
a ray (`sub_8224C6C0`) through the player's reticle on screen, read by
`sub_822AD0A0` from "the front end's reticle of player p, + 4". For players
3-4 that address is redirected to their own reticle objects by a midasm hook
at `0x822AD124`, which took the player number from `r3`. But two instructions
earlier the game reuses `r3` for a stack address (`addi r11,r3,162 ; addi
r3,r1,80 ; mulli r11,r11,52`): the hook saw a huge "player", did nothing, and
players 3-4 read front-end bytes past player 2's reticle. Now the hook reads
`r11` = (player + 162) x 52. The other three reticle hooks were checked:
their registers still hold the player at the hook.

**Result** (fake controllers, four players joining as masks, masks on and off
again): 0 NaN warnings (before: 10 per join), players 3-4's aim points are
real points next to player 2's, 0 errors; two players unchanged. The safety
net stays in place and should stay silent. Moving the reticle needs the
"reticle on" state the scripts set while a masked player aims, which fake
controllers haven't reached yet: to confirm in play.


## 35. Turning into a mask from any distance

**The symptom.** With the co-op camera, a player far from their partner
could not turn into a mask: B did nothing, with two players and with four.

**Why.** Two rules let B make a mask, and both look at the screen:

- the ordinary one, "may I turn into a mask" (`sub_82235CB8`, section 12),
  needs the partner **on screen** (`sub_82235978`);
- the catch-up (findings/28 section 4) needs the player **themselves off
  screen**.

The original camera follows one player, so a far player was the one off
screen and the catch-up brought them back. The co-op camera keeps everyone
in view up to its maximum distance, so the far player stays on screen while
the partner can drop out of the picture: neither rule applies. Reproduced
with fake controllers (player 2 climbing the path from the Ratcicle
Kingdom courtyard, the camera aiming at the players' middle): two presses
of B, no mask.

**The change.** `--coop_mask_from_anywhere` (on by default) drops the
on-screen condition. With it, the rewritten check of section 12 answers for
two players as well (the same rules with one partner: nobody entering a
mask, no player in sub-state 7, me on foot, my partner on foot with room for
a mask). Off = the original's rule. The same walk then turns player 2 into
a mask on player 1's Crash from 87 units away; with four players, from
about 90 units onto the nearest Crash. The catch-up is unchanged.

## 36. Combat barriers light up for players 3-4

**The symptom.** The purple walls that close a fight arena (Wumpa Island,
the fight after the NV mail) stayed invisible when player 3 or 4 walked up
to them. They still blocked them; the glow appeared only once player 1 or 2
came near.

**Why.** The walls are `CWorldCombatBarrierBehaviour` (vtable
`0x8203767C`). Its update (`sub_8222FE00`) walks the list of live barriers
(global `0x8259B100`, empty outside a fight) and runs `sub_82230D18` for
each. That function first gathers **two** positions, players 1 and 2 (the
titan a player rides, game object +24 / +28, else their Crash at +16 / +20;
the loop stops at offset 24), then for every wall vertex takes the smaller
ground distance (x and z) to either of them. The glow follows that
distance, so a wall nobody of the two is near stays dark. The collision is
separate, which is why it still worked for everyone.

**The change.** A midasm hook at `0x82230F24` (`fcmpu cr6,f0,f8`, where both
"is this one nearer?" paths meet with the squared distance in `f0` and the
vertex in `r11`) lowers `f0` to the distance of player 3 or 4 when they are
nearer, measured the same way (their titan first, then their Crash; only
players who joined). With two players nothing changes.

## 37. Who may start a story trigger (no change)

Walking into the N. Gin's lab cutscene works for player 1 only, with two
players as well as four. That is the original's design. The level's
"actor in trigger volume" objectives (`CRequirementTriggerVolume`, check
`sub_822A6188`) carry a WHO setting at +20:

| value | who counts |
|---|---|
| 0 / 1 | player 1 / player 2 |
| -4 | the player the camera FOCUSES on (game object +40) |
| -2 | any player in game |
| -3 | every player in game |

A temporary log on Wumpa Island listed about 200 of them: almost all -4, a
few 0 / 1 pairs, two -2. The focus player is player 1 unless they're out of
play, so player 2 can't start story scenes on the Xbox either. The check's
player loop already runs for four players (section 16), so -2 and -3 work
for players 3-4. Letting anyone start a -4 scene would play it while the
camera follows someone else, so it stays as it is. When player 1 drops out
the focus moves to a player still in game, and that player starts the
scenes (section 38).

## 38. Players 3-4 as the camera's player

**The symptom.** Player 1 drops out while only player 3 is in game. The
camera stays where player 1 left, player 3 walks out of the picture, and
walking into the N. Gin's lab trigger does nothing. The story can't go on.

**Why.** The focus (game object +40) is set by `sub_821099C0` from the
owner of the actor the camera follows (`sub_8226FCD8`), so it does become 2
(player 3). Its readers were found by listing every `bl sub_82270608; lwz
rX,40(r3)` (13 functions). The ones that only knew 0 and 1:

| function | what it does | problem with a focus of 2-3 |
|---|---|---|
| `sub_82109770` | the volume camera's focus record | "0 <= focus < 2" first: no record, the camera's target stops |
| `sub_822E76D0`, `sub_822E7A70` | the focus player's zone (kept running) | same check |
| `sub_8222EA78` | clears a flag on the focus player's behaviour | same check |
| `sub_822A6188` | `CRequirementTriggerVolume`, who -4 | player = (focus != 0): player 2 |
| `sub_822A2460` | `CRequirementInteraction`, who at +16 >> 28 | focus player's actor behind "p < 2"; "both" = players 1-2 |
| `sub_82234F40` | a partner in a zone being unloaded (state 4) becomes a mask on the focus player | one partner: player 1 or 2 |

The other readers pass the focus to lookups that already handle four
players.

**The change.** A hook on the four "focus < 2" checks lets a player 3-4 in
game through (the reads after them were already widened). The trigger
volume's -4 player becomes the real focus. The interaction check's actor
reads are widened and its "both" range covers every local player.
`sub_82234F40` checks every partner. With two players nothing changes.
Tested with fake controllers on Wumpa Island: player 3 joins, player 1
drops out (focus 2), the camera follows player 3, player 3 walking into the
lab starts the cutscene, play goes on after it, and player 1 can join
again.

## 39. Players 3-4 in the victory scenes

**The scene.** After a titan fight the level script poses the players for a
short in-engine shot, e.g. the Ratcicle's (`levels/L1/objectives_era1`):
`DO_TeleportPlayer(L1_R8_VictoryLocator3, L1_R8_VictoryLocator4)` then
`WAIT_PlayCinematic(CAM_l1_r8_ratcicle_victory)`. Every victory scene is
built the same way, each with its own two spots and camera.

**Two players.** DO_TeleportPlayer's action (vtable 0x820405C0, update
`sub_8229DE30`) moves two bodies (the titan a player rides, else their
Crash) in `sub_8229E3C8`: the focus player's (game object +0x28) to the
first spot, the other to the second. Per spot: a 4 x 4 matrix from the
locator (`sub_822FE2A8`: rotation +0xC, position +0x1C), the body adjusts
the position row (`sub_8229E250`, message 0x11), a teleport message from
the matrix (`sub_820B7DF0`, flag byte +0x54 from the action's +0x18), sent
with `sub_820B0B70`. The update's first call also sends message 8 ("hold
still", vector (0, 1, 0)) to players 1-2's bodies when the action waits for
a fade (+0x18 bit 0x40): a "p < 2" loop. The camera shot is framed for two.

**The change** (`players/victory_scenes.cpp`). After the original, players
3-4 in game get the same teleport, on the line through the two spots:
player 3 beyond the first, player 4 beyond the second, at the spots' own
spacing (2.5-5 units), facing the same way; and the "hold still" message.
A teleport that moved one of them arms the next cinematic (within 15 s).
`WAIT_PlayCinematic` (`CRequirementPlayCinematic`, update `sub_822A36D0`)
hands the camera's name to the cinematic manager (game +0x6C), whose +0x2C
has bit 0x10, 0x40 or 0x80 set while it plays. During that shot, before
each rebuild of the camera (VectorCamera, `sub_82373D18`), the camera moves
straight back along its direction by the least distance that puts every
player's feet and head inside 85% of the half-width and 80-88% of the
half-height (per point at camera-space (x, y, z): k >= |x| / (m tan) - z).
The shot's direction and movement stay the game's. With 1-2 players nothing
changes.

The bodies come from the port's 4-player `sub_8226FC88`; the first build
called the original (`__imp__`, players 1-2 only), so players 3-4 were
skipped without a trace (now logged).

**Checked** on the Ratcicle's victory with four players: players 3-4 stand
beside players 1-2 and the shot pulls back so all four are in it.

## 40. Players 3-4's mojo flies to their own portrait

**The flight.** A collected mojo first flies to the player who took it, then
toward that player's portrait. Both legs are the collectable's own update
(`Collectable`, a script behaviour controller, vtable 0x82034DF4; update
slot 21 `sub_82198738`, a state machine at `+0xC8`). State 5 ("to the HUD")
moves the mojo each frame toward a point 4 units in front of the camera:

    target = camera + 4 x (forward + 0.25 x up + 0.5 x sign x (forward x up))

with the camera's position and axes read from the camera object
(`*(*(game + 0x4C) + 0x1BC)`, position +0xD8, forward +0xE4, up +0xF0).
`sign` is +1 for player 1 (top left) and -1 for every other player (top
right), the player coming from `sub_8226FCD8` (the collector's player, kept
in r25). On arrival the same state pulses that player's HUD count
(`sub_8226AB78`, already 4-player: section 18). So players 3-4's mojo flew to
player 2's portrait.

**The change** (`players/more_players_hud.cpp`, two midasm hooks): at
0x82198DF0, right after the sign is chosen (f13), players 3-4 get it by
`p & 1` (player 3 left, player 4 right, like their HUDs); at 0x82198E88,
after the up share is loaded (f0 = 0.25 from `[r26 + 1444]`), players 3-4
get -0.25: their portraits sit in the bottom corners, as far from the
bottom edge as players 1-2's are from the top. Players 1-2: unchanged.

**How it was found.** A mojo spawned for player 3 (F5 spawn
`Collectables:c_mojoXL`; the spawn result now names the actor) and the
console's `who` on its world matrix: the writes come from the physics
transform, sent as a message from the collectable's update, whose state 5
holds the formula.

**Checked** (Wumpa Island, four players, the camera still): the flight's end
point for player 1 (362.4, 8.9, -265.8); player 3 the same spot 2 units
lower (362.4, 7.0, -265.8): bottom left; player 4 on player 2's side and
low (358.9, 6.9, -268.4): bottom right. A slowed-down photo series shows
player 4's mojo dropping toward the bottom-right portrait.

## 41. Players 3-4 at objects scripted per player (the outfit chest)

**The bug.** Players 3-4 could not open the chest in Crash's house: their B
reached the chest (the interaction is sent and logged), but no screen opened.

**Why.** The chest's level script has one `CRequirementInteraction`
(`sub_822A2460`) per player: "player 1 interacted" (its *who*, the top four
bits of +16, = 0) and "player 2 interacted" (who = 1), each followed by an
action that opens the skin screen for its own player (`sub_82295E20` ->
`sub_82263620`: front end +0x222C = the screen, +0x2230 = the player kept at
the action's +12). Nothing exists for players 3-4. A requirement finds its
object's `CInteractableBehaviour` by name (`sub_8214A080`), which keeps the
last interactor at +8 until every requirement watching it has looked once
(slot bytes +12..+15: `sub_82149580` adds one, `sub_821495E0` removes it and
clears +8 with the last), then compares that actor with its player's body.
A trace of the answers: player 2's B made requirement "who 1" answer yes and
the front end took exit 496 to the skin screen; player 3's B got "no" from
both.

**The change** (`more_players.cpp`). A requirement for player 1 also accepts
player 3, one for player 2 also player 4 (the chest page's own pairing,
player & 1): while it answers, its who is set to -1 (the loop over every
player, opened to four players in section 38) when the interactor is that
player 3 / 4, and put back right after. The screen the following action opens
is then given to the real player (a wrapper of `sub_82263620` swaps the
player 1 / 2 number for the 3 / 4 that was accepted in the same moment).

**Tested** with fake controllers, four players in Crash's house: player 3 and
player 4 each open the chest (front end player 2 / 3), the outfit picker opens
for all four and closes cleanly, nobody ends up a mask; players 1 and 2 open it
as before (front end player 0 / 1, no borrowed interaction).

## 42. Players 3-4 left behind in a sleeping zone (GitHub issue #2)

**The report.** After a cutscene in the desert, two Crashes (players 3 and
4, in their green and purple outfits) stood on player 1's shoulders, with
one or two players in game: players 3-4 had never joined. They went away at
the next section of the level.

**Zones.** The level is cut into zones; a zone runs (its actors update) only
while the camera's player is in it (`sub_822EFFD8`; the co-op camera adds
every player in game, findings/28 s.6). Each actor's zone is at actor +40.
An actor changes zone only when its own movement code reports a move: the
physics "set position" `sub_8217F528` and position step `sub_8217E850` call
`sub_822E6C90` (r3 = the zone manager `*(0x8259B190)+100`, r4 = the actor),
which finds the zone under the actor's world-matrix position and moves the
actor there (at once, or queued while the manager walks its zones). A zone
that stops running sends its actors message 30 kind 3 (`sub_822F02E0`,
from `0x822F00E8`); Crash's message handler then runs the co-op CATCH-UP
`sub_82234E60`: teleport to the focus player, a co-op state message, sub-state
5.

**What went wrong.** A mask's Crash is moved by its mask behaviour's update,
which runs in the RIDER's zone. When a cutscene teleports player 1
(`DO_TeleportPlayer`, section 39), player 1 and the main rider (player 2,
the original's one mask slot) are re-zoned and the old zone stops in the same
frame, before the extra riders (players 3-4, section 12) are moved. They stay
in a zone that no longer runs, so their mask update never runs again: the
debug console showed them hanging where player 1's shoulders had been, at
the old spot, while player 1 stood far away. The sleeping zone's message 30
kind 3 then starts the catch-up on them, and for a player who hasn't joined
that leaves the hidden Crash VISIBLE on the focus player's shoulders (in one
traced run a level script hid them again 50 ms later; in the reported runs
nothing did). A log of a normal walk showed the same lag at EVERY zone border
player 1 crossed: the extra riders were one step behind each time.

**How it was found.** A temporary wrapper on the game's message send
(`sub_820B0B70`) logged every message the players' Crashes received with its
guest call stack: players 3-4 got message 30 kind 3 from the old zone where
player 2 got kind 2 from the new one, followed by the catch-up's state
message. Then the console (`players`, `read p3+40 u32`, `goto`) showed the
zone pointers before and after a teleport, and Ghidra the zone manager
(`sub_822E6EC0`, `sub_820B1B30` = set zone).

**The change** (`more_players.cpp`, `KeepRiderInHostZone`). Every frame, after
the host's mask holder sends its riders their spot (`sub_82238F18`), an extra
rider whose zone isn't its host's is put at the host's position (world matrix
and physics, like the console's `goto`) and handed to the game's own
`sub_822E6C90`, which re-zones it the normal way; its mask update then runs
again and puts it on the shoulder. As a safety net the catch-up
`sub_82234E60` is skipped for players 3-4 who haven't joined (they are only
ever hidden riders): they are put back on their host instead. The original's
main rider (player 2) is left to the original.

**Tested.** Four local players, nobody joined but player 1: walking across
zone borders logs the re-zoning once per border and nothing else; console
teleports and a titan jack don't trigger it; 0 errors. At the reported desert
cutscene players 3-4 now stay hidden on player 1's shoulders.

## 43. Players 3-4 alone after a level change: the camera's 2-entry focus list

**The symptom.** With only player 3 or 4 in game (player 1 dropped out),
walking into the next level worked once, but after the load the camera
stood still, the player was held at the edge of the picture, and level exits
and area doors no longer reacted: stuck.

**Why.** The console showed the camera's player (game object `+40`) as -1
(nobody) right after the load; before the load it was 2 (player 3, section
38). The volume camera (`CCameraVolumeBehaviour`) keeps the actors it may
focus on in a **fixed list of two**: `+492` / `+496`, end pointer at `+500`
(set up by its constructor at `0x82106954`; nothing else allocates it). The
focus player is the owner of the list's first entry (`sub_821099C0`).

| function | what it does |
|---|---|
| `sub_82109940` | add (camera, actor): only while the list holds fewer than 2, else the actor is dropped |
| `sub_82109AC8` | remove: the next entry becomes the focus, or nobody (-1) when the list is empty |
| `sub_82109BB0` | replace one actor by another |
| `sub_82109850` | a primary (group 0) interest registers with the camera: its record (`+196` list, 36 bytes, `+0` the actor) + add |

At a level start every Crash registers, also the ones whose players aren't
playing (they become hidden masks). Players 1 and 2 fill both slots, players
3 and 4 are dropped; then the hidden players 1-2 turn into masks and leave
the list. It ends up empty:

```
camera focus list full: actor F9F8C2A0 (player 3) waits for room
camera focus list full: actor F9FA3CB0 (player 4) waits for room
(player 1 and player 2 leave)  ->  focus -1
```

With focus -1 the camera has no target, and story triggers for "the
camera's player" (-4) answer nobody. In a running level the bug didn't show:
player 3 joins later, when the list has room.

**The change** (`more_players.cpp`). After a removal leaves room, the list
is refilled from the camera's own primary interest records (skipping the
actor that is leaving: its record goes right after), through the game's own
add, in record order (players 1-2 first). With two local players the list
never overflows and nothing changes.

```
camera focus list after F9D7A410 (player 1) left: 2 entries [F9D71E30 F9F8C2A0] = players 2 3
camera focus list after F9D71E30 (player 2) left: 2 entries [F9F8C2A0 F9FA3CB0] = players 3 4
```

**Tested** with fake controllers on a save that starts next to a level exit:
player 3 alone, player 4 alone, players 3 and 4 together (three level changes
back and forth), players 1 and 3 (list [1, 3], focus player 1), and two
players with `--local_players=2`. After every load the camera follows the
player, they walk on and through the next exit; hidden players always leave
the list; 0 errors.

## 44. Two masks at once: a mask on a player who isn't playing

**The symptom.** Two players (players 1 and 4, `--local_players=4`) turn
into masks and back over and over. Suddenly the camera stops following
anyone and stays at one spot high up; joining or respawning players are
teleported there; both reticles freeze; level exits stop working. The
mask / unmask trick itself is the original game's behaviour (used in
speedruns) and stays as it is.

**What the log showed.** The camera's focus list held player 2's Crash, but
player 2 had never joined: the game builds a hidden player-2 Crash at every
level start and parks it as a mask (its position was constant, up top).

```
states 2 0 0 3                    (player 4 starts turning into a mask)
other player of <P1> (asked from 82235198): <P2 hidden> (original rule)
holder (owner <P2 hidden>) attach <P1> as main       (player 1's mask rides it)
camera focus list after <P4> left: 1 entry [<P2 hidden>] = players 2 0
```

**Why.** The game has two ways into a mask. The ordinary B asks
"may I turn into a mask?" (section 35), which says no while another player
is turning into one. The off-screen CATCH-UP (findings/28 s.4) does not:
the co-op update `sub_82234FB0` calls "is my Crash off screen?"
(`sub_82235978`, call at `0x82234FF0`, r4 = my Crash) and, off screen with
B released, forces the mask at once. Player 1 (off screen) released B
0.45 s after player 4 had started its own mask; the partner lookup
(`sub_82235B10`) found nobody on foot and fell back to the original
two-player rule, "player 1's partner is player 2". With both real players
masks, the only Crash on foot left for the camera was the hidden one.

**The change** (`more_players.cpp`). At that one call (return address
`0x82234FF4`), a joined player is "on screen" while no partner could carry
the mask (no other player on foot with room on their holder): no catch-up
with nobody to catch up to, the same answer the ordinary B gives. The
original's handling of the hidden player-2 Crash (not joined) is untouched.
If the partner lookup ever answers a not-joined player again with three or
four local players, it logs a warning ("who isn't playing").

## 45. Rejoining into the water: hidden Crashes left where a player died

**The symptom.** Players 1 and 4 playing; player 1 falls into deadly water.
After the countdown, player 1 rejoins next to player 4 and, a moment later,
flies about 30 units in an arc back into that water and dies again, every
time. When the spot happened to be on dry land, player 1 survived there.

**How it was found** (debug console on the running game):

| Step | Result |
|---|---|
| per-frame watch of player 1 from death to rejoin | rejoin on foot next to player 4, then an arc (height 20.2 → 21.4 → water) at ~48 units/s; death 1.1 s later |
| write watch on player 1's velocity | zero the whole flight: an animated move, not physics |
| scan of 4 MB of game heap for the death spot | one copy: player 1's camera interest (+32), a camera height hold; overwriting it changed nothing |
| the flight's end vs the other Crashes | it ends above the hidden player-2 Crash, which sat in the water |
| `goto` the hidden player-2 Crash next to player 4, rejoin again | player 1 lands beside it, on dry land |

**Why.** At every level start the game parks each not-joined player's Crash
as a hidden mask on a player in game (section 15). When that player dies,
their holder lets go of every mask (`sub_82239250`), and the hidden Crashes
stay where the player died; nothing parks them again. The original never
needs to: with two players, player 1 dying alone ends at a checkpoint. On
rejoin, the jump uses the original pairing "player 1's partner is player 2"
and aims at player 2's Crash, here a hidden one in the water.

**The change** (`more_players.cpp`, `ReparkHiddenCrashes`, called every frame
from the HUD update). With three or four local players, a Crash of a player
not in game (co-op state 0) that has ridden nobody for 1 s is attached to
the nearest player on foot whose holder has room, through the same attach
the "riders follow their host" step uses. Log: "Crash (not in game) rode
nobody at (...): parked on player N again".

## 46. Mask spam leftovers: a hidden player in the camera's focus, a reticle on foot

**The symptom.** Players 1 and 4; after many mask / unmask turns, with
player 1 out of the game (dead), the camera framed player 4 badly and
wobbled, and a purple reticle (player 4's) stayed in mid-screen while player
4 walked on foot. Player 1 rejoining fixed the camera.

**The camera.** The console showed the game's focus player = 2 (game +40 = 1)
and the focus list (section 43) = players 2 and 4. Player 2 isn't playing:
it was the hidden player-2 Crash, riding player 4 as a mask. Section 43's
refill takes actors from the camera's player interest RECORDS, and a Crash
keeps its record after the game takes it out of the focus list as it turns
into a mask. When player 1 left, the refill put the hidden mask back in.
Now the refill only takes the body (titan, else Crash) of a player ON FOOT
(co-op state 2), like the game's own list.

**The reticle.** The Crash fight tree turns a player's reticle on
(`sub_8213FF18`, +48 bit `0x80`) when they become a mask and off
(`sub_8213FFA8`) when they leave it; the two have no direct callers (script
methods). Some way out of the mask during the spam skips the "off" call. Now,
in the reticles' per-frame update (`sub_82265248`), the reticle of a player
who is neither a mask (state 1) nor turning into one (3) is switched off
(log: "reticle was still on while not a mask"). Three or four local players
only. Exception: a player whose own game cursor is active (crosshair mode on
keyboard and mouse, findings/47 s.5): its activation turns the reticle on and
keeps it on; the first version switched player 1's off every frame (23,046
times in three minutes of play), fighting the crosshair.

## 47. Players 3-4 falling through the floor at a level start

**The symptom.** Players 3-4 (player 4 alone too) dropped through the
ground right after entering a new level: in some areas every time, in
others never.

**Why.** Their spawn events (section 9) are copies of player 2's, moved
1.5 units (player 3) or 3 units (player 4) along x at the SAME height. A
spawn point sits just above the ground at its own spot; where the ground
beside it rises (a slope, a step, a rock), the moved spot was inside the
floor. Seen in the logs: player 4 started at height 17.9 where player 1
stood at 19.4 on the same patch of ground.

**The change.** Players 3-4 start on player 2's own spot, player 4 0.3
units to the side so the two don't start inside each other, both 0.25 units
higher (they drop onto the ground).

## 48. Players 3-4 falling at area doors: placed beyond the teleport spots

**The symptom (continued).** With section 47 built, player 4 still fell
through the ground right after passing an area door. The log showed no new
spawn points there: the door ran DO_TeleportPlayer (section 39), the action
that moves the players to two designer-placed spots. Our part put player 4 at
(-363.7, 17.0, -244.9); one second later player 4 was dead at height -16.2,
next to player 1's new spot.

**Why.** Section 39 placed players 3-4 2.5-5 units BEYOND the two spots,
along the line through them, at the spots' height. Victory scenes have room
there; area doors often put the spots on a path or a ledge, and beyond them
is a drop.

**The change** (`victory_scenes.cpp`). Players 3-4 go BETWEEN the two
spots, which are both on solid ground: player 3 at a third, player 4 at two
thirds of the way; when player 2 isn't playing, player 4 takes player 2's
own spot. Heights follow the spots, 0.25 units higher.

## 49. Dummy players: fake controllers to steer from the F5 menu

Testing three or four players needs three or four controllers. The fake
controllers (`debug_fake_pads = 1-3`, players 2-4 by default, movable in F6)
can now be driven from the F5 Cheats menu's "Dummy players" section
(`src/players/dummy_players.*`), each in one of three modes:

| Mode | What the dummy does |
|---|---|
| Idle | only what is clicked: START / A / B / X / Y / LB / RB / LT / RT / BACK buttons and a hold-to-walk stick pad (3 x 3) |
| Follow player N | left stick toward that player, relative to the camera; stops ~3 units away, jumps when stuck below them |
| Copy player N | that player's controller as the game read it (`input_record::LastRead`), minus START and BACK |

The fake controller driver got a per-pad held state with analog sticks and
triggers (`ScriptedInputDriver::SetLiveState`), set once per game frame;
console / FIFO `dummy <2-4> follow|copy <1-4>` / `dummy <2-4> idle`.

Tested on Wumpa Island (players 3-4 as dummies, player 1 by console): follow
trailed two runs and stopped 3 units away; copy matched player 1's run (14.4
vs 14.6 units) and jump.

## 50. Loading paws: colours by who actually plays

**The symptom.** With only player 4 in the game, the loading screen's paw
prints showed player 1's orange colour (and player 4's purple trail), where
a single player gets white paws in the original.

**Why.** Section 28 coloured the real loading screen's trails by players 1-2
only: with player 3 or 4 present it gave trail 0 player 1's two-player
colour. With players 1-2 out (no controller), the game draws trail 0 anyway:
the "nobody" trail that wanders by itself.

**The change** (`more_players_loading.cpp`). Every player 1-4 with a
controller counts: exactly one = white paws, whoever it is; two or more =
each player's own colour (1 orange, 2 blue, 3 green, 4 purple). The game's
wandering "nobody" trail isn't drawn while players 3-4 have trails of their
own.

The dummy players (section 49) can also pretend to be a controller model
(Xbox 360, Xbox Series, DualShock 4, DualSense, Switch Pro, another maker):
the Automatic button pictures then detect them from a real-looking GUID of
that model (`dummy_players::DetectorKey`, `prompt_icons.cpp StyleOfPad`).

## 51. A hidden player 3 back on a shoulder (main rider left behind)

**The symptom.** Player 3 (not playing) suddenly stood visible on player
4's shoulder, near a level exit: the GitHub issue #2 look, by another way.

**What the log showed.**

| Step | Event |
|---|---|
| 1 | dummy player 3 turns into a mask on player 1 (MAIN rider; players 2 and 4 hidden as extras), then drops out |
| 2 (18 s later) | a teleport (DO_TeleportPlayer) moves player 1; player 3's hidden Crash stays at (-342.9, 75.6, -101.2), the issue #2 spot |
| 3 (3 min later) | player 1 drops out: their holder lets go of every rider |
| 4 (1 s later) | section 45's re-park attaches player 3's Crash to player 4: seen on player 4's shoulder |

**Why.** Two gaps. (1) Section 42 keeps EXTRA riders in their host's zone;
the original moves the main rider with player 1 at a teleport only when it is
player 2, so a player 3 as the main rider stayed in the old zone. (2) Section
45's re-park called the holder's attach directly; the game's own route
(`sub_82235160`) first sends the Crash a HIDE message (`sub_820B4450` kind 0;
kind 3 shows it again when leaving a mask), so a Crash that had been shown
stayed visible.

**The change** (`more_players.cpp`). The holder's per-frame handler keeps a
main rider other than player 2 in its host's zone too. The re-park sends the
game's messages: hide (kind 0) to the Crash, then the mask attach (kind 4,
host + rider) to the Crash and to the host.

## 52. Player 4's paws missing unless player 2 plays (a clobbered register)

**The symptom.** With players 3 and 4 (or 1, 3 and 4), player 4's loading
paws never appeared; with player 2 in the game they did.

**Found with a temporary trace** of the shadow loading screen (section 28):
player 3's trail started at (524, 480) and laid prints; player 4's stayed at
(-1, -1), the reset's "not placed", with 0 prints.

**Why.** The paw update fills its per-trail controller list in a loop
(0x8226B354..78) that keeps its counter in r4 across the call to "controller
of player r4" (`sub_82266130`); the original leaves r4 alone. Our 4-player
version wrote the SHIFTED player back into r4: in the players 3-4 pass (shift
2) the counter jumped to 2 after trail 0 and the loop ended. Trail 1's slot
kept what the game's own pass had just written at the same stack spot:
player 2's controller, so player 4's trail ran only while player 2 played.

**The change** (`more_players.cpp`). The wrapper restores r4 to the value it
was called with. Retested (players 3 and 4 only, through a level exit):
both trails start and lay prints step for step.

## 53. The Players screen: who plays with which device

A screen in the game's own look to set up the four players without the F6
tools window, reached from the main menu and the pause menu ("Players",
right after Options). Code: `src/players/players_setup.*` (the rules),
`src/options/options_menu.cpp` (the screen: the Options screen's third mode,
like the Achievements list) and `src/options/options_page.cpp` (its page
elements). Four cards, two by two, inside the game's glass panel: "Player N"
in that player's colour (red, blue, green, purple), the device picture, the
device's own name; an empty card shows a faint controller and "Press any
button to join".

![Players screen in the pause menu: four players with four kinds of device, and player 2's card selected on its Buttons line](../images/players-screen.jpg)

**The rules.**

| What | How |
|---|---|
| Player 1 | always has the keyboard and mouse, and may also have a controller (both work at once); the card shows the device used last. A controller moved onto player 1 never pushes the keyboard away (`PlayerAssignment::SetChoice` no longer displaces the keyboard). |
| Press any button to join | a controller that plays as nobody presses any button or trigger: it takes the first of players 2-4 without a device. |
| Choose (A on a card; replaced by Move, section 54) | the card becomes a chooser: left / right step through every controller connected (its picture in that player's colour, its name, whose it is now), A gives the one shown to that player, B cancels. Taken from another player = the two swap; one that played as nobody replaces the player's own. |
| Remove (X / Backspace) | the player's controllers are set to nobody (they can press to join again). In a level the player drops out at once (the pause menu's Drop Out, `lost_controller::DropOut`); the last player in the game keeps theirs. |
| B / Esc | cancels a choice, else leaves the screen. |
| Joining the game | not done by the screen: a player with a controller still joins the game's own way (START / B in play). |
| Down in a selected card | its Buttons line: the player's button pictures (below): left / right / A change it, Up back to the controller, B leaves the card. |
| Saved | globally, in `controls.toml` (`player.<device>` and `icons.player<N>` lines), not per save. |

**Reading a controller nobody plays.** A controller set to nobody answers on
no socket, so the game never polls it. The input system merges the devices
the assignment lists for a socket; asking for socket 4 (past the guest's
four, so the SDK's "used last" bookkeeping ignores it) with a one-shot list
of just that device reads its own state (`PlayerAssignment::ProbeState`).

**Joining stays the players' own.** A first version made a player who got a
controller here join by itself as soon as play resumed (it answered the
front end's "START pressed?" question `sub_82272338(controller, 1, 36, 0)` at
`0x82264FF4` for that socket). Removed: having a controller and being in the
game are separate, as in the original; the player joins with the game's own
button. A first "pick up and drop" Move was replaced by the chooser the same
day. Tested: two fake controllers joined their cards, a third was chosen for
player 4; after resuming nobody was in the game until player 2 pressed START.

**Pitfalls found while testing.**

* The B that cancels a choice must not reach the game: the Options state's
  screen action closes on B by itself, and holding back only its decision
  left the front end in state 956 with nothing on screen. While the chooser
  is open (and until that B is let go) B is filtered out of every pad
  the game reads (`options_menu::FilterPad`); the screen reads before the
  filter.
* A controller joining in the main menu lands on socket 1 (outside play every
  device answers as player 1) one poll after the press, so its held button
  reached the screen as a fresh B and closed it. Its buttons stay hidden for
  300 ms and then until let go.
* The text measure (`TextWidth`) is calibrated for the Options screen drawn
  at 0.85x; this screen is drawn at full size, so names are fitted with that
  factor.
* In the main menu the purple frame is drawn over the screen's bottom edge:
  the screen is drawn at 0.88x there so its prompt row stays visible.

**Players 1-2's "counter" Y on players 3-4's portraits (fixed
2026-10-29).** The counter prompt's set-up places its Y text ONCE (at
x + 50 x mirror, y + 55, `sub_82371058` then `sub_82370A58`), while the red
star is drawn from the prompt's +24 / +28 every frame. With players 3-4
joining after the level began, the switch to the four-player layout moved
players 1-2's stars beside their HUDs but left their Y at the game's own
place, the bottom corners: on players 3-4's portraits. The switch now
places the text as the set-up does, both ways. Checked: all four joined in
a level, every Y inside its star beside its own HUD; players 3-4 dropped
out, players 1-2's prompts back at the game's own place.

**The look (second round).** Each card shows the player's number, big, in
the card's outer corner of the screen (1 top left, 2 top right, 3 bottom
left, 4 bottom right) over a soft glow of their colour (`aura_p<N>.png`,
drawn by `tools/make_player_pictures.py`, over the card's glass). The glow
shows for every player with a device (player 1's keyboard always; a
controller pressed to join or chosen) and fades in or out over half a
second when that changes; opening the screen shows it at once. (A first
version lit only players already playing in the level: in the pause menu
most cards stayed bare.) With the "Player N" title gone, the
bottom row is the top row upside down (name and button lines first, the
picture below, the number in the bottom corner), so a number never meets
the text. The Switch picture is the pack's Joy-Cons drawn apart, its inner
lines in a light shade of the player's colour.

**Which controller is which.** Several controllers can share a name
("Xbox Controller"), so a card answers when its own device presses
anything: its picture pops to 1.15x and settles back over 0.4 s, and its
ring flashes in the player's colour (the selected card's yellow ring turns
that colour meanwhile). Every controller is read each update
(`PlayerAssignment::ProbeState`, as for joining; a trigger counts past 64),
player 1's keys by the keyboard driver's `last_key_down`, and in the
chooser the controller on offer flashes the choosing card: step through
two "Xbox Controller"s, press a button on the one in hand, and the card
answers when it is the one shown (`players_setup::PollPresses`). Only the
ring flashes: a first version also popped the controller picture.

**Each player's button pictures.** A card with a controller has a
"Buttons: ..." line. A card is used in two rows: A selects it (its
controller row: left / right offer each controller connected, A takes the
one shown), Down moves to its Buttons line (Up on the bottom row, which is
drawn upside down: its line sits above the picture), and left / right or A
there step that player's button pictures through Automatic (by the
controller's maker), Xbox 360 (the game's own), Xbox Series, PlayStation 5,
PlayStation 4 and Switch; the card says "Buttons: ..." under the device's
name. Player 1's choice is the Options row Controller Icons (the flag
`controller_icons`); players 2-4's are `icons.player2`-`4` lines in
`controls.toml`, which the prompt pictures read per player
(`prompt_icons::PadIconsSetting`, used by `LookOf`). Checked: player 2 set
to Xbox Series in the screen, back in play the "Join Game" corner of
player 2 showed the Xbox Series B while players 3-4 kept the game's 360 B.

A focused Buttons line shows the style's name alone ("Buttons:" dropped)
between two arrows (0.75 x their size) at fixed places, just outside the
widest name ("PlayStation 5"): at first they hugged each name, so a short
one ("Switch") pulled them in. Turned and scaled, the two arrows don't
shrink round their centres, so each is nudged back (measured on photos) to
sit level. A click on or just beside either arrow steps the style; a click
on the card's empty space keeps the line selected. The pointer only
highlights cards; a click selects one. Inside the selected card it picks
the row: over the Buttons line = the Buttons row, over the controller
picture = the controller row. (A first version also selected cards and rows
by hovering alone and counted the name line as the controller row: between
the name and the Buttons line the two areas fought and the row flipped. On
players 3-4's upside-down cards the Buttons line and the picture overlap:
a spot over both changes nothing.)

The debug tools' own input ("Debug input script", the device behind the
console, `--debug_input_script` and `--debug_input_fifo`) isn't listed: it
showed on player 1's card and in the chooser as if it were a controller.

**"Join Game" only with a controller.** In a level the game's co-op corner
offers "Join Game" to every player not in the game, so with players 3-4
it showed for them too, controllers or not. Now players 2-4 without a
controller get no corner: the corner update (`sub_82269480`, display +0x90
= its player) sets its Message (+16) and Button (+20) texts' shown bit
every frame, and they're hidden again right after it. A free controller
pressing any button in a level takes the first player without one, as on
the Players screen (`players_setup::PollJoinsInPlay`, from the HUD's
per-frame update): that player's corner appears, in their own button. The
press is hidden from the game until let go, so it doesn't also join them.
Checked: players 3-4 without controllers = only player 2's corner; A on a
free controller made it player 3, and player 3's corner showed with its
Switch button.

**The mouse in another player's menu.** In a level a menu belongs to a
player (who paused, who used the totem: `menu_input`'s owner rules), and
the keyboard only answers for its own player, so player 2's pause menu took
no keys, but the mouse still hovered and clicked in it. Now the mouse
follows the keyboard: while the menu's owner is a player the keyboard
doesn't play for, the pointer neither hovers nor clicks (a click made
meanwhile is dropped) and the Wii-style pointer hides
(`mouse_menus::MouseBlocked`, checked every front-end frame). Checked:
player 2 paused, the pointer over "Players" and a click left the selection
on Resume Game.

**The hinge.** The glass panel's hinge (top left) lives on the glass page,
drawn before the screen's own page, so player 1's card covered most of it.
A copy (`PlyHinge`) now stands on the screen's page after the cards (shown
at every redraw: the Options screen hides it when it opens first), and
the original is hidden while the screen is up (put back at Exit): in game
it comes from `InGame_NV_GlassPanel.pag` (its second layer,
`GlassPanelLayer`), in the main menu from the page's own
`OptionsMenu_PanelHinge`.

**Pictures.** Xelu's controller outlines (CC0, `assets/prompts/controllers/`)
filled in each player's colour with a navy edge by
`tools/make_player_pictures.py` into `assets/prompts/controllers/players/`:
at 4x size, the outside flood-filled from the edges, the rest is the body,
lines thickened a touch and kept soft, then averaged down (filling the
128-pixel outlines directly gave hard, uneven edges). The Switch's right
Joy-Con is drawn as a solid shape in the pack: solid parts are found by
erosion and filled too. The selection rings and the card backing are simple
rounded rectangles drawn by the script. Each in-game and main menus package
gets the 24 sprites (~540 KB).

**Four players by default.** `--local_players` now defaults to 4 (was 2), so
all four cards always take a player.

## 54. The Players screen, round 3: first come, Move, and a button preview

The controller chooser of section 53 (A on a card: step through every
controller connected, give one to that player) is gone. Controllers take
players **first come, first served**: a controller that plays as nobody
presses a button and becomes the first free player of 2-4 (as before), and
nobody assigns devices to anyone else. What the cards offer now:

| Button | On a card with a controller |
|---|---|
| A | **Buttons**: left / right step the player's button pictures (Automatic, Xbox 360, Xbox Series, PlayStation 5, PlayStation 4, Switch) while the card shows that style's four face buttons (A B X Y in the 360's places: cross, circle, square, triangle on PlayStation; B A Y X on Switch); A keeps the style shown, B goes back to the old one (nothing is saved while previewing). The card's line then names the style alone ("PlayStation 5", no "Buttons:"). |
| X | **Move**: the controller is picked up (its ring in the player's colour), the D-pad / stick / pointer point at another card, which shows the controller and the prompt "Move Here" (empty player) or "Swap" (a player with a controller); A drops it. B, or X again, puts it back. The two players' button pictures swap with their controllers. Player 1's keyboard never moves. |
| Y / Backspace | **Remove**: the player's controllers play as nobody; any controller's press then takes the free player. |
| B / Esc | ends Buttons / Move, else leaves the screen. |

![The Players screen's Buttons preview (left: PlayStation 5's four face buttons) and Move (right: player 2's controller about to become player 4's)](../images/players-screen-buttons-and-move.jpg)

The rules of section 53 stay: in a level, a player left without a device by
a Move or a Remove drops out at once (the pause menu's Drop Out), never the
last player in the game (a Move that would do it is refused); getting a
controller doesn't join the game (START / B in play does).

**The four pictures.** A text slot of the prompt font patch (input/
prompt_icons.h) is lent to `"S <style> <button>"` by
`prompt_icons::ButtonGlyphInStyle`: drawn in that style whatever the
Controller Icons setting says (style 1 = the game's own 360 picture), so the
preview shows a style before it is chosen. Automatic previews the style the
controller's maker calls for.

**Code.** `players_setup::MoveController` (was `AssignController`) moves a
player's first controller with `PlayerAssignment::SetChoice`, which swaps
whatever the target player had; `CanMoveTo` = the levels have room for that
player. The screen's state in `options_menu.cpp`: `ply_styling` + `ply_style`
(Buttons), `ply_moving` (Move); the B filter (`g_players_take_b`) holds B
back from the game in either mode.

Checked by the debug console with a fake PlayStation controller as player 2
(pause menu, in a level): A, right x3 = each style's four buttons, A kept
PlayStation 5; X, down, A moved it to player 4 (player 2 dropped out, player
4's line said PlayStation 5); Y removed it; a press on it joined it as
player 2 again. 0 errors.

## 55. A controller lost inside another player's menu

What happens when player 2-4's controller disconnects (or the Players screen
takes it) while a menu of theirs is up:

* **The game's own menus** (pause, the totem's save flow, the level-up
  screen): already answered by anyone once the owner has no device
  (`menu_input.cpp`, IsButtonPressed `sub_822652B0`); the "controller
  disconnected" box (section 33) waits until the menus close, then asks
  about that player.
* **The menus the port reads itself** (Options, Achievements, Players):
  they read the owner's buttons (front end +8536), so nobody could leave
  them. `options_menu::Owner` now falls back to the first player who still
  has a device (player 1: the keyboard is always theirs).
  `menu_input::CurrentMenuOwner` answers "anyone" (-1) for an owner without
  a device: the save list's X / Y, the name screen and the mouse
  (`mouse_menus`: player 1's pointer was off in another player's menu) work
  for everyone then.
* **The outfit chest** (findings/46): see section 3j there.

**A crash: the menu's owner moved out of the game.** Player 3 paused, opened
the Players screen and moved their own controller to an empty player 2:
player 3 dropped out (no device) with their menu still up, and the game
crashed at its next "button pressed?" (`sub_822652B0`, read of 0x14 at
`0x8226537C`). The owner (front end +8536) is a player number that the game
turns into a controller (`sub_82266130`: +8524 for players 1-2, the port's
table for 3-4), -1 once that player is out; entry -1 of the controller list
is no controller. In the original the pause menu's own Drop Out closes the
menu first. Now:

* **The pause goes with its controller.** A Move by the menu's owner onto a
  player who is in the game (a swap: the same person still holds the menu)
  makes that player the owner: "P2 Paused" when the pause menu shows again
  (its Enter picks the title by the owner), the prompts in their pictures.
* Onto a player NOT in the game the menu can't follow (they have no
  controller in the game's eyes until they join with START / B): before the
  drop out the menu goes to a player who stays in the game
  (`players_setup.cpp` Settle).
* Safety net for any route: `menu_input.cpp` KeepOwnerInGame, before each
  "button pressed?", gives a menu whose owner has no controller entry to
  the first player who has one.

Checked: player 2 (fake controller) paused and moved itself to empty player
4 = the menu went to player 1, no crash; player 3 paused and swapped with
player 2 (both in the game) = the menu went with it, "P2 Paused" in its
Switch buttons. 0 errors.

**The prompt row follows the screen's owner.** The Players screen's prompts
(Buttons / Move / Remove / Back) were drawn with the game's own prompt
characters, which show player 1's device: keys while player 1 had used the
keyboard, even in player 3's menu on a controller. They now go through
`prompt_icons::TextForPlayer(text, owner)` (the owner's own picture slots,
asked every update so they stay lent).

## 56. Drop Out moves to Back (Select)

The pause menu grew with the port's own items (Options, Players,
Achievements), and the two-player page held nine entries with Drop Out in
the middle. The item is gone; in the pause menu, **Back / Select drops that
player out**, for any player in the game:

![The two-player pause menu without Drop Out: Back drops a player out](../images/pause-menu-back-drops-out.jpg)

* **The data:** `options_page.cpp` RemoveDropOut takes `DropOutMenuItem` out
  of `InGame_Pause2Player.pag` (with Save) and
  `InGame_Pause2Player_NoSave.pag` (the pause screen without Save) in every
  in-game menus package. Both two-player pages now list the same items as
  the one-player page.
* **The decisions** (`sub_82121B48` PauseScreen 868, `sub_82121EA8`
  NoSavePauseScreen 901) still number the two-player items with Drop Out at
  index 3 (exits 882 / 914). While they run, the GetMenuIndex filter
  (`achievements_screen.cpp` ShiftPauseIndex) moves every shown index from 3
  on up by one.
* **Back** (`players/pause_drop_out.cpp`, called after each pause decision,
  i.e. every frame the pause state is current): every player's controller as
  the game last read it (`input_record::LastRead`), a new Back press counts.
  * The menu's owner: picked like an item. A pick has two steps: the menu
    screen action's "open" step (`sub_820D9E48`, state +0x30 = 3) hears A,
    sets state 5, plays select / back / arm_wipe and turns the menus' input
    off (front end +8592 bit 0x40); its closing step (`sub_820DA010`) fades
    the page out and only then sets front end +8593 bit 0x08, which the
    decision waits for before it reads the selected item. Back runs the same
    open step for the owner (`sub_820D9E48` wrapped), and once bit 0x08 is
    set the decision answers the Drop Out exit (882 / 914) instead of the
    item under the cursor. Answering the exit at once (first version) closed
    the menu with no fade.
  * Another player: `lost_controller::DropOut` (the same game call,
    `sub_82266040`, with the owner set to them); the menu stays up and the
    player leaves once play goes on.
  * The last player in the game can't drop out (`lost_controller::CanDropOut`; since section 60 also the last player on foot).
* **The prompt:** "Drop Out" with the Back picture in FE_Buttons' upper-left
  corner while someone may drop out (the owner's look, like the other
  prompts), cleared when the menu is left. The label says whether the corner
  is ours; the button text is written only with it (or when emptied):
  `prompt_icons` rewrites FE_Buttons' button texts into the owner's picture
  every frame, and writing the plain Back character back every frame made
  the two fight (the picture lent and taken back, shown blank at times).
* **Keyboard:** Back is the Map key (Tab / M), now answered in menus too.

Checked with fake controllers (3 players, Wumpa Island): player 3's Back =
dropped out with player 1's menu up; Options and Save Game (below the old
place) open their own screens; player 1's Back as the owner = the menu
slides out, player 1 drops out, player 2 plays on; player 2 alone = no
prompt, Back does nothing; player 1 on the keyboard (Tab): drop out, rejoin,
pause again three times = the Tab picture every time; player 2 (controller)
as the owner = same closing and drop out. 0 errors. Not reached: the pause
screen without Save.


## 57. A mask's reticle shows only while it aims

A player riding as a mask (Aku Aku on a Crash on foot) has an aiming
reticle on screen all the time in the original, even when they don't aim:
a large circle in the player's colour, in mid-screen or wherever it was
left. Now a **plain mask's reticle shows only while its player aims**: it
locks in (its own animation) the moment it moves (stick, WASD or the mouse) or its player shoots
(X, Y, a shoulder button or a trigger), and locks out again after
`reticle_hide_idle_ms` (default 2000 ms) without aiming. A player who has just
become a mask starts with it hidden. A mask on a host who rides a titan
keeps the original's reticle (it aims the mutant's abilities there), and
`reticle_hide_idle_ms = 0` brings back the original everywhere.

* **Moved or not:** the 2D spot is the player's `CReticleController`
  (s.19, findings/47). The wrapper of its Update (`sub_82255160`,
  `input/mouse_reticle.cpp`) reads the shown position (`+0x14` x, `+0x28` y)
  before the game's update and after the mouse has been applied: more than
  0.25 canvas units = moved. Turning on (`+48` bit `0x80`, off to on) =
  "not aimed yet".
* **Which player a drawn reticle belongs to:** the reticle that is drawn is a
  `CReticleAimingBehaviour` (Update `sub_82161B40`, r4 = the host actor), one
  per host, not per player. Its ray reads the 2D spot of a player found by
  controller (`sub_822AD0A0`: `*(*(r4 + 16))` -> `+36` controller object
  (`sub_8221D478` -> its number) or `+32` a number -> `sub_822661B8`). A
  wrapper of `sub_822AD0A0`, while a behaviour's Update runs, repeats that
  lookup and remembers the player per behaviour.
* **Hiding with the reticle's own animations:** the reticle's switch
  (`sub_822ACD78`, r3 = behaviour + 28, r4 on, r5 at once) works on the
  behaviour's flags `+264`: on = bit `0x80` + animation 0 (LOCK IN: the four
  pieces fly together), off = bit `0x40` "closing" + animation 2 (LOCK OUT:
  they fly apart and fade), at once = both bits off + animation 4. The
  animation player is behaviour `+60` (`sub_822AE1F8(it, animation)`),
  restarted by `sub_822AE910(behaviour + 92)`; the aim update `sub_822AC668`
  clears `0x40` when the lock out is done (state 3 at `+84`), and the draw
  shows a reticle while `0x80` or `0x40` is set. The switch also writes the
  player's 2D reticle's "on" bit; the port does only the behaviour part, so a
  hidden reticle's spot keeps moving and moving it counts. Idle = lock out;
  aiming again = lock in (also halfway through a lock out); a fresh mask that
  never aimed = off at once (no lock in + lock out on becoming a mask).
* **Keeping the game from undoing it:** the behaviour's Update compares the
  WANTED state (`+292` bit `0x80`, set by the scripts) with the shown one and
  calls the switch when they differ. While the port hides a reticle, the
  wanted bit reads "off" for the Update's call and is put back right after.
* **The draw** (`sub_82162540`): a fully hidden reticle is out of the draw
  tables by the game's own rule (neither bit set); for the frames before the
  first switch (its player not known yet) the draw still skips it: with 1-2
  players the original draw runs with it taken out of `0x8259AFAC` for the
  call, with 3-4 players the port's own draw (s.19) skips it. Hidden = its
  player is a mask (co-op state 1), the host is not any player's titan, and
  they haven't aimed within the time.

`players/reticle_idle.*`. Checked by the debug console with a fake second
controller on Wumpa Island (player 2 joins as a mask): no reticle after
joining; the stick held 1.2 s -> shown 1 s after the release, gone 3 s
after; player 2's X (a shot) -> shown again; with
`--reticle_hide_idle_ms=0` the reticle shows in every frame, as in the
original. Photos 120 ms apart: idle -> the lock out (pieces apart, faded) ->
gone; the stick again -> the lock in (pieces flying together) -> locked.
0 errors. Not reached: a mask on a titan, 3-4 masks at once.

## 58. Taking over from the lost-controller box

**The bug.** Player 1 drops out while player 2 plays on with a controller.
Then player 2's controller disconnects. The box (section 33) says
"Controller disconnected. Reconnect your controller to continue.": player 2
is the last player in game, so it can't be dropped out. Player 1 has a
device but can't join. The game's own join (the front end's per-frame update
`sub_82264988`: START or B from a free player's controller) refuses while
the game is paused (`+168` bit `0x20` at `0x82265050`), and the box keeps
the game paused. Nobody could go on until that controller came back.

**The fix** (`players/lost_controller.cpp`, "TAKING OVER"). When the box is
about the only player in game and another player with a device is out:

* the box says "Player 2's controller disconnected. Reconnect it, or
  Player 1: press START to take over.";
* that START closes the box and the game runs again. The lost player is left
  out of the box for up to 2 s;
* the START is still held. The box hid it until then, so the running game
  sees a fresh press, and its own join takes it (player 1 comes back as the
  mask, as in play);
* once the joiner is in game, the player without a controller drops out
  (the box's own Drop Out). Dropping out a host forces its riders out, so
  player 1 is on foot at once;
* no join within 2 s (a tap released too early): the box comes back.

**Tried first, and why it failed.** The first attempt lifted the pause bit
around the update while the box stayed up, and let that one START through.
A second gate turned up: with front end `+8594` bit `0x80` ("a menu is on
screen") set, the update takes its menu path at `0x82264B34` and never
reaches the join. With that bit lifted too, the join picked player 1
("joins as player 1") but never finished: no controller was stored and the
state stayed "not joined". The join completes through a message to the
player's character, which isn't answered while the game is paused.

Tested with a fake controller for player 2 and the scripted one for player
1: both join, player 1 drops out (pause, Back), player 2's controller is
unplugged (`p2.unplug`), the box offers the take-over, player 1's START
gives states `1 2` (player 1 the mask) and then `2 0` within 0.1 s; player
1 walks; no errors.

## 59. Player 1's card shows the keyboard AND the controller

Player 1 always has the keyboard and mouse, and may have a controller as
well. The card used to show one device: the one used last. Playing on keys,
a controller assigned to player 1 was nowhere on the screen, so there was no
way to tell it was there, or that X (Move) could hand it to someone else.

Now, while player 1 has a controller, the card shows both pictures side by
side: the keyboard on the left, the controller on the right (two smaller
picture elements, `PlyPairKeys` / `PlyPairPad`, built only on player 1's card
by `options_page.cpp`, centred a little right of the middle because the big
"1" sits in the top left corner). The device in use is drawn at full
strength, the other dimmed (alpha 0x70), and they swap as soon as the other
one is used. The name line names the controller (the keyboard picture
speaks for itself). Without a controller the card is as before: one centred
keyboard picture, "Keyboard and Mouse". During a move onto player 1, the
pair shows the incoming controller at full strength. Code:
`options_menu.cpp` `RefreshPlayers` (the pair block before the card's
picture frame is set).

Checked by the debug console with a fake PlayStation controller set to
player 1 in a copy of the controls file (pause menu, in a level): on keys
the keyboard was bright and the controller dim, with the controller's name;
a trigger press on the controller swapped them; X, right showed "Moving to
Player 2" with the controller on player 2's card; A moved it, and player 1's
card went back to the single keyboard picture. 0 errors.


## 60. Drop Out: the last Crash stays, titan riders get off first

Two problems with Drop Out (section 56, also the lost-controller box's Y and
the Players screen, which share `lost_controller::DropOut`):

* **Everyone else a mask:** player 1 (or whoever was the last player on
  foot) could still drop out. The masks had no Crash left to ride: the
  game's Drop Out (`sub_822357B0`, also the original's two-player path B)
  forces the riders out of their masks, and with no Crash in game they
  stood frozen where they were.
* **Riding a titan:** the titan went away with the player.

**The rule now** (`lost_controller.cpp` MayLeave): a player may leave when
someone else stays in game AND, for a player on foot (co-op state 2: a Crash
of their own, walking or riding a titan), someone else is on foot too. A
mask (state 1, or 3 = turning into one) may always leave while someone else
stays. It applies to every way out: `CanDropOut` (the pause menu's Back, the
box), and a wrapper on the game's Drop Out itself (`sub_82266040`, which the
pause menu's own exits 882 / 914 call) refuses it for the last player on
foot. The pause menu's "Drop Out" prompt now shows only when the menu's
OWNER may drop out (the other players' Back still works). The lost-controller
box, for the last player on foot with masks riding them, says "Player N's
controller disconnected. Reconnect it to continue." (no drop out, no take
over).

**Titan riders dismount first.** The game has its own way to throw a rider
off for a drop out: `sub_82235678(Crash, titan)` (messages 5 and 1; the drop
out's fight tree step `sub_820C0EF0` uses it for players 1-2's titans).
Tried first: the titan vanished about a second later even with the drop out
held back until then (photos). The player's own dismount (B on a titan)
leaves it standing, knocked down, jackable again. That dismount is a
decision of the titan's compiled fight tree: CheckInputEvent (`sub_8221F1E8`,
r3 = the titan's behaviour controller = titan actor + 0x40) with map 4 /
event 2 (decision at `0x821FC1D8`, beside its `FORCE_DISMOUNT` check) and map
6 / event 23 (`0x821FB998`, `0x821FBC38`), found by logging every "yes" of
`sub_8221F1E8` around one B press; a script then clears the titan slot
(CJackingBehaviour `sub_8214D778`, seen with the console's `who` on the game
object's +24). So Drop Out on a rider marks them "getting off" and those two
questions, for that titan's controller only, answer "yes": no button is
faked. Once the titan slot is empty, one second for the jump off, then the
game's Drop Out. Paused time doesn't count; after 3 s of play still on the
titan, the drop out is given up (logged).

Which questions count: they are asked through the titan's own AI behaviour
controller (an NPCBaseJackable; class Strong for the Ratcicle, vtable
`0x82035B1C`), which keeps its titan at +148 (and +156). Two earlier matches
each fit one Ratcicle only: "the asker is titan + 0x40" (the save's own
Ratcicle, whose controller sits there) and "the asker's input controller is
titan + 0x40" (one spawned Ratcicle). A second spawned Ratcicle had neither,
and its rider stayed on, played on, and vanished at their own dismount (the
drop out went ahead then). +148 holds for all of them. Found by logging every
question asked while a drop out waited, with the stick held.

**Stepping in from the disconnect box.** When the last player on foot loses
their controller while others ride them as masks, the box offers the usual "Player N's
controller disconnected. Reconnect it, or press Y to drop out Player N."
Any of those masks (with a device) may press Y:

1. That player gets the game's own "forced out of the mask" sub-state (4,
   what Drop Out does to a leaving player's riders); the box closes and the
   game runs.
2. Once they are on foot (co-op state 2), every OTHER mask riding the
   disconnected player moves onto them (`more_players::MoveMasks`): the mask
   message kind 5 (detach, `sub_820B44D0` with host + rider) to the old host
   only, so its holder lets go (`sub_82239418`, which also forgets the "rides
   player N" memory), then kind 4 (attach) to the mask and the new host, as
   the game's own "hide and attach to the other player" does. Sending the
   detach to the mask too changed nothing. A moved mask flies over and trails
   its new host while it walks, exactly like a mask the game attached itself
   (measured: about 4 units behind after 2.5 s of walking, both cases).
3. The disconnected player drops out with nobody riding them (the plain path,
   path A; a titan rider dismounts first, as above).

Without step 2 the game's Drop Out forced every mask off (all on foot). Not
on foot within 3 s = the box asks again. With no mask that has a device, the
box keeps "Reconnect it to continue."

Checked with fake controllers, Ratcicle Kingdom courtyard (player 1 starts
on a Ratcicle): player 1 on the titan with player 2 a mask = no prompt, Back
does nothing; player 2 (the mask) drops out with Back; player 1 on the titan
with player 2 on foot = player 1 jumps off, the Ratcicle stays (stars, then
up and free), player 1 drops out; players 2 and 3 masks on player 1 = no
prompt, Back does nothing, unplugging player 1 = "Reconnect it to continue",
Y ignored, reconnect + press resumes; player 1 dropping out with player 3 a
mask on them and player 2 on foot elsewhere = player 3 comes out on foot and
walks. Titans: players 1-4 each on spawned titans (Wumpa Island, F5 spawn,
knocked out, then jacked), Back pressed and the stick held through the drop
out: every jackable titan of the spawn list (Ratcicle twice, Spike,
Scorporilla, Sludge, Yuktopus, TK, Shurtle, Roller, Battler, Phantom,
Stinky, Parafox) = off the titan, then out; player 3 stays on their own
titan while player 2 drops out. Stepping in: players 2-4 masks on player 1,
player 1 unplugged, player 3's Y = player 3 on foot, players 2 and 4 now
masks on player 3 (they follow it), player 1 out; afterwards players 2 and 4
leave and re-enter masks normally. Player 1 on the Ratcicle with masks 2 and
3: player 2's Y = player 2 on foot, player 3's mask moves to player 2, player
1 off the titan (it stays) and out. Two local players: player 2 steps in,
player 1 out, rejoins later as a mask. 0 errors.
Not reached: the boss titans (Crunch, Cortex) and the Hero variants; a
real controller unplugged.



## 61. One controller per player, also across unplugging

A controller's player choice is remembered in `controls.toml` even while it
is unplugged, so it comes back as the same player. But when that player was
given another controller meanwhile (the Players screen's "press a button to
join" takes the first free player), the move only swapped with controllers
that were connected: the unplugged one kept its choice, and once plugged back
in the player had TWO controllers.

`input/players.cpp` now:

* **SetChoice:** giving a player a controller sets every controller
  remembered for that player but not connected to "nobody", and reports it
  with the other changes, so `controls.toml` is written too. Back, it plays as
  nobody until a button press joins it to the first free player, like any new
  controller.
* **Safety net (every device change):** two connected controllers on one
  player (a `controls.toml` written before this rule, or a choice meeting the
  automatic "Nth controller = player N") -> the one that was connected before
  keeps it (then: the lower connection order), the other plays as nobody (in
  memory; its button press then joins it and writes the file).

The keyboard doesn't count in either: player 1 is the keyboard plus one
controller. Checked with fake controllers (`p<N>.unplug` / `p<N>.plug` remove
them from the device list): controller 2 = player 2, unplugged, controller 3
pressed a button = player 2 (controller 2 cleared in the file), controller 2
plugged back = nobody, its press = player 3; a file with controllers 2 and 3
both on player 2 = controller 2 keeps it, controller 3 nobody, joins as
player 3, then an unplug / replug of controller 2 keeps everyone apart. 0
errors.


## 62. Player 1's controller unplugged: the box, with the keyboard as a way on

Player 1 is the keyboard and mouse plus, optionally, one controller
(section 53). The disconnect box (section 33) opens for a player with no
device left, so unplugging player 1's controller went unnoticed: the game ran
on while a couch player sat away from the keyboard.

Now (`lost_controller.cpp`, PLAYER 1'S CONTROLLER): every frame in a level
the controller player 1 plays with is remembered
(`PlayerAssignment::PadKeyFor(0)`). When player 1 has no controller any more
and that one is no longer CONNECTED (`IsConnected`; moved to another player
on the Players screen doesn't count), while player 1 is in the game and the
keyboard is theirs, the box pauses the game:

    Player 1's controller
    disconnected.
    Reconnect it, or press any
    key to use the keyboard.

(lines broken by hand: the box holds about 26 letters a line, and a longer
first wording wrapped into five ragged lines).

Any key or mouse button (the keyboard driver's `last_key_down` moves past its
value when the box opened) closes it and play goes on with the keyboard. The
controller back = the usual "Player 1's controller is back. Player 1: press
any button to resume." The box waits behind an open pause menu, like for any
player.

With someone else in the game, the other players may also drop player 1
out (or a mask steps in, as above), and a fifth line says so:

    Or (Y) to drop out Player 1.

That Y is drawn in the look of the first other player's controller
(`prompt_icons::TextForPlayer`): in player 1's look it was the keyboard's
menu Y, Backspace, which in this box means "any key". A Y from player 1's own
socket (the keyboard) never drops them. The step-in's last check ("still
without a device?") first missed this case: player 1 always has the keyboard,
so the mask came out but player 1 stayed; it now checks for the controller.

**Every disconnect box listens only after a second** (`kListenDelay`, 1 s from
the moment it opens or moves on to another player): presses before that are
ignored (keys included), so a button someone was mashing in a fight doesn't
drop a player out the instant the box appears.

Checked with fake controllers (Wumpa Island, keyboard on player 1): the debug
script's controller and a fake controller given to player 1 in the controls
file, each unplugged = the box; a key = resumed; plugged back + a button =
resumed; with player 2 a mask, player 2's Y in this box does nothing;
player 1 dropping out from the pause menu (player 2 on foot) unchanged;
player 2 on foot: the five lines with a PlayStation triangle (player 2's
fake controller style), player 2's Y 0.3 s after the box appeared = ignored,
the next one = player 1 out; player 2 a mask: Y = player 2 on foot, player 1
out; player 1 alone = the four lines, no Y; player 2's box: player 1's Y
0.3 s in = ignored, later = player 2 out;
unplugged while player 2's pause menu was open = the box after it closed;
player 1's controller moved to player 2 on the Players screen = no box. 0
errors.

## 63. Dig spots: the players left behind become masks

**What goes wrong.** Two players at a dig spot: player 1 digs in and player 2
on foot becomes his mask. If that mask lets go while its host is underground
(B; the mask state's `ExitDigging` exit), it digs too. When one of the two
digs out, the one left underground becomes a mask again. With players 3-4
that last step never happened: player 3, left underground, came up in the
digging pose and stayed in the `Digging` state, stuck.

**The game's rule.** It isn't in Crash's fight tree but in the dig spot's
level data: a `CActionForceEnterBackpack` event (a `CObjectiveEvent`, vtable
`0x8203F8E8`, built by `sub_82295A68`: `+8` the player to force, `+12` bit
`0x80` = the byte it then hands to `sub_82235CA8`). It fires twice, in the
same frame as the Crash that triggers it: when the dig works (his tree enters
node 827, `Success` under `EnterDig`) and when he digs out (node 832,
`DigExit`). Its run (`sub_82295B08`): if players 1 AND 2 are both in game
(state 2), the named player gets sub-state 5 (`BEING_FORCED_INTO_MASK`); a
fight tree whose player has sub-state 5 takes `CoOpBecomeMask` (`sub_820C0EF0`)
and rides the Crash that stayed. The data names player 2. Players 3-4 are
never named, and with player 2 out of the game the event does nothing at all.

**Ours** (`more_players.cpp`): the fight-tree step `sub_820C1578` is wrapped
and remembers the player whose Crash reached node 827 or 832; the event's run
is wrapped: that player stays, and every other player in game who isn't
already being forced in or dropped out (sub-states 5 / 6) gets sub-state 5.
The original's tail then runs with no player named. If no such player was
seen in the same moment (within 100 ms), the original runs unchanged.

Found by logging every node change of the players' trees during a
two-player dig (player 1 enters 149 after `DigExit`, and player 2's
sub-state reads 5 in that same frame), then the console's `who` on player
2's sub-state: the one writer is `sub_82295B08`, called from the objective
list (`sub_82281CC8` <- `sub_82291BB8`).

Tested with fake controllers at a Wumpa Island dig spot (`goto 1 373.7 3.1
-379.4`, Spin to dig in and out): players 1 and 3 both underground, player 1
digs out -> player 3 becomes his mask; player 4 on foot while player 1 digs
in -> player 4 becomes a mask (as player 2 always did); two players unchanged
(player 2 becomes the mask).

**Three or more Crashes underground** crashed the game: that is section 64.

## 64. Three or more Crashes underground: the underground renderer's two slots

**What went wrong.** Player 1 digging and two masks letting go of him (both
dig too): a moment after the third Crash went under, the game crashed (a
read of address 0 in the render manager's zone pass, `sub_822BCFD8` ->
`sub_822F3378` -> `sub_8237B238`).

**Why.** Every Crash has a `CUndergroundViewerBehaviour` (vtable
`0x82033C74`, its slot at `+52`, -1 = none). While he digs, the underground
renderer (`*(CRenderManager +76) + 492`, `sub_822B4EA0`) gets his position
every frame, for the see-through ground around him. That renderer has room
for two viewers, kept as fixed arrays with end pointers:

| Offset | What | End pointer |
|---|---|---|
| `+0` | 2 bytes: slot in use | `+4` |
| `+8` | 2 words: texture | `+16` |
| `+20` | 2 positions (x, y, z) | `+44` |
| `+48`.. | its draw passes (the 4th at `+48`) | |

Its slot finder (`sub_822BD5A8`) reuses a free slot or appends while there
are fewer than two, but with both taken it still returns 2. The third
viewer's texture (`sub_822BD598`: `+8 + 4 x slot`) then landed on the texture
list's end pointer, and its position (`sub_822BD738`: `+20 + 12 x slot`, every
frame) on the position list's end and the 4th pass pointer. The next frame's
pass read through that junk pointer.

**Ours** (`more_players.cpp`): no slot (-1) once both are taken; slot writes
outside 0-1 are dropped; a viewer without a slot asks again in its update
(`sub_8218E938`, through the original's own enable `sub_8218E978`), so a
third digger takes over the see-through ground when one of the first two
leaves. Only `CUndergroundViewerBehaviour` calls these four functions.

Found from the crash report (the pass object held junk, `vt 0`), a probe on
`sub_822F3378` (the 4th pass pointer changed the moment the third Crash went
under), then the console's `who` on that word: `sub_822BD738` with slot 2,
from `sub_8218E938`. Tested at the same dig spot: players 1-4 all
underground, no crash, the hole drawn; player 1 digs out, players 2-4
become his masks. Not seen: a waiting third digger taking over a freed slot
(it needs two diggers to leave while one stays).


## 65. The keyboard and mouse are always player 1

Every keyboard and mouse on the PC is ONE device to the port: the driver has
one fixed device id (`KeyboardMouseDriver::kDeviceId`) and SDL merges all
physical keyboards and mice into it. A second keyboard plugged in therefore
never makes a second "Keyboard and Mouse" card; all of them steer the same
player.

Which player that is used to be a choice like a controller's:
`player.keyboard = 1-4` in `controls.toml`, and the Controls window's Players
tab (once F6, now a Tools button) offered Player 1 to 4. The Players screen
never moves the keyboard, but a file or a pick from an earlier version stays.
Seen on Windows: player 1 = a PlayStation controller only, player 2 =
"Keyboard and Mouse". Player 1's card showed a (dimmed) keyboard picture as
well, because the keys + controller pair on that card was drawn without
asking whether the keyboard was player 1's.

Now:

* `input/players.cpp` PlayerOf: the keyboard is player 1, or off (kept for
  test runs that must not hear the keyboard). Any other choice reads as
  player 1. SetChoice turns a keyboard move to 2-4 into player 1.
* `input/bindings.cpp`: `player.keyboard = 2`-`4` is ignored with a log line
  ("the keyboard and mouse are always player 1"); the next save of the file
  drops it.
* The Controls window lists only Player 1 and Off for the keyboard.
* `options/options_menu.cpp`: player 1's card shows the keys + controller pair
  only while the keyboard is in player 1's devices.

Checked with a `controls.toml` saying `player.keyboard = 2`: log "Keyboard and
mouse = player 1 (automatic)", fake controller 2 = player 2.

## 66. The level-up screen after player 1 dropped out

The level-up screen is answered by every playing player (section 21: each one
asked as the menu's owner, `menu_input.cpp`). "Playing" counted player 1
always, also after player 1 dropped out. The game's IsButtonPressed
(`sub_822652B0`) then reads player 1's controller (`sub_82266130` = -1) and
that controller's entry in the input manager's list (`[[0x8259B190]+56]+8`,
4 bytes each) with no check: a read of `0x14` at `0x8226537C`, about a second
after the screen opened. Found from a player's crash reports (twice: player 1
dropped out, player 3 levelled up, once by the cheat "max level").

`menu_input::CanAskAs(p)` now checks both (controller >= 0, list entry not
null) before a player is asked, and the owner safety net (`KeepOwnerInGame`)
uses the same test. Reproduced with fake pads (player 3 joins, player 1 drops
out with Back in the pause menu, `cheat maxlevel 3`): the log says "player 1
has no controller entry, not asked" at the moment of the old crash, player 3
answers the screens and max level runs to the end.

## 67. The press that closes the "controller disconnected" box

The box (section 62) closes on any key when player 1 carries on with the
keyboard, or on Y when someone drops a player out. The key was still held as
play went on: with the keyboard, Backspace (the menus' Y) gave the game a Y =
a heavy attack, and every other key its own job. Measured with the input
recording: Y reached the game 0.4 s after the box closed. The box's own
fade-out still counts as a menu on screen, so the key kept its menu job.

Two rules (2026-11-13; the keyboard's half replaced on 2026-11-14 by the native
keyboard, [findings/62](62-input-events.md) s.7: its keys reach the game as input-map events,
a key pressed in the box is a menu key and can't be a play button):

- The box's close mutes every key and mouse button held at that moment until
  it's let go (`KeyboardMouseDriver::MuteHeldKeys`: the press number is
  remembered, a new press has a new number), and every controller's held
  buttons the same way (`lost_controller.cpp` FilterPad), except the take-over
  joiner's START (meant to reach the game, section 58).
- In general, a key pressed while a menu was on screen does nothing once no
  menu is on screen, until it's let go (`keyboard_mouse.cpp`
  ActionPressOrder): a key that closes the pause menu doesn't carry on into
  play either.

Tested with the debug console (player 1 = keyboard + fake pad 1, `p1.unplug`,
then `key Backspace 1200` / `key Space 1200`, `--debug_kbm_trace`): the held
key gives the game nothing after the box; a fresh Space right after jumps.

## 68. Hidden players 3-4 left at a cutscene teleport (how player 2 avoids it)

**The symptom.** Players 3 and 4, who had not joined, stood visible on the
ground at the Ice Kingdom gate next to player 1 (a report with a screenshot;
GitHub issue #2 again). Not reproduced on purpose.

**How the original keeps player 2.** The cutscene teleport `sub_8229E3C8`
(DO_TeleportPlayer, section 39) moves the focus player (game object +0x28) to
the first spot and "the other one" (focus == 0 ? 1 : 0) to the second, with
no check of the co-op state. A player 2 who has not joined is a hidden Crash
riding the host, and it is moved along every time, so it never stays in a
zone that goes to sleep once the camera leaves.

**The gap.** Section 39 added the same move for players 3-4, but only for
those IN the game. Hidden ones stayed where the cutscene began; section 42's
re-zoning only runs while the host's holder sends its per-frame messages.

**The change** (`victory_scenes.cpp`). After the original, every player 3-4
who is not in the game (and not the focus player) gets the same teleport
message, to the first spot: their host's. Their mask update then puts them
back on the shoulder, hidden. Seen in play: a teleport logged "player 3 / 4
(not in game, a hidden rider) moved along", and afterwards all three hidden
Crashes sat 1.5 units above player 1. Whether it covers the Ice Kingdom gate
itself is not confirmed.

**A watch for next time** (`more_players.cpp`, ReparkHiddenCrashes, every
frame): a player 3-4 not in the game whose Crash stays more than 6 units from
its host for 0.5 s logs a WARN "Co-op: player N (not in game) is X units from
its host ... left behind, maybe visible" with both positions, both zones and
the focus player, and an info line when it is back.

## 69. Any player starts the story

Section 37 left the level scripts' story checks as the original made them:
almost every "actor in trigger volume" objective (`CRequirementTriggerVolume`,
`sub_822A6188`) and "use this" objective (`CRequirementInteraction`,
`sub_822A2460`) waits for **the player the camera follows**
(`EPlayer_CAMERA_FOCUSING_ON`, who = -4), which is player 1 while they're
in game. On the Xbox the second player was usually a mask riding along, so
this rarely showed. With every player on foot it decides who can play the
story: a partner walking into the N. Gin's lab, a level exit or an arena
start gets nothing, and in the final fight against Cortex
([findings/28](28-coop-camera.md) section 12.4) the spinner steps check the
camera's player's position in two zones.

**The change** (`--coop_any_player_triggers`, on; false = the original):

| check | hook | what -4 becomes |
|---|---|---|
| trigger volume, `sub_822A6188` | `MorePlayersTriggerAnyone` at `0x822A61C8` (`cmpwi r25,-4`, r25 = who) | -2, the original's own "any player in game" loop (four players since section 16) |
| interaction, `sub_822A2460` | `MorePlayersInteractionAnyone` at `0x822A24D0` (`cmpwi r11,-4`) | the default range, players 1 to the last |

A "NOT in the zone" condition then reads "no player in the zone".

**Tested** with a fake second controller on Wumpa Island (the save by the
lab's totem): player 1 stays at the totem, player 2 walks into the lab. On:
the lab cutscene starts (front end 489 → 782, the scene's dialogue loads)
and play goes on after it with both players. Off: nothing happens, as
before.

**Side effects to keep in mind:** level exits now fire for whoever walks in
first, and the zones that switch camera groups (`DO_EnableCameraGroup`
after a "camera's player" trigger) switch for a partner too, while the
camera may still be following someone else: the camera rework
([findings/28](28-coop-camera.md) section 13) has to keep its target inside
the enabled volumes whoever switched them.

## 70. Players 3-4 exist only with a controller

**Why the original keeps an invisible player 2.** Every level runs one
`CActionSpawnPlayer` per player when it loads (slot 2, `sub_8229C6F8`,
section 4), so player 2's Crash exists from the start and rides player 1 as
an invisible mask. The whole drop-in co-op leans on that actor being there:

* the join (`sub_82264988`) sends "may I join?" (message 9, `0x82265120`)
  and the join messages straight to player 2's Crash, which then pops off
  player 1's shoulder (why a joining player appears on top of a partner);
* a death ends in the drop-out countdown and a return as a mask; a Drop Out
  turns the Crash back into the invisible mask; cutscene teleports move "the
  other player" with no join check (section 68).

Players 3-4 copied this, so a solo or two-player session with four slots
(the default) carried two invisible Crashes that nobody played, and most of
the hidden-player trouble came from them: sections 42 (left in a sleeping
zone, GitHub issue #2), 45 (left where a player died), 47-48 (falls at a
level start / door), 51, 63 (dig spots), 64 (the underground's two slots), 68
(cutscene teleports), and a crash with a host that had no pose yet.

**Could players 1-2 also exist only while playing?** Not without rewriting
the original's join, death and rejoin. A scan of the 93 places that read the
game object's player Crashes (`+16` / `+20`, or indexed, right after
`sub_82270608`): 68 test the pointer, 6 use it unchecked (`0x82230D84`,
`0x82234EC8`, `0x82294578`, `0x822B270C`, `0x822B2728`, `0x822E7AE4`), about
10 hand it on, 7 of them to the message sender `sub_820B0B70`, whose first
instruction reads the actor (`lbz r11,52(r3)`): the join itself among them.
The masks' holders, "the other player" (`sub_82235B10`), objectives and
scripts keep their own pointers on top of that. The game's own tools for the
other way round exist: `sub_820B0C58(actor, 0)` removes an actor
(`CActionKillJackedActor`), and `sub_8227C5A0` rebuilds every player mid-level
(the chest's Crash/Coco swap).

**The change** (`more_players.cpp`, block "PLAYERS 3-4 EXIST ONLY WITH A
CONTROLLER"): `sub_8229C6F8` is wrapped. For players 3-4 it runs only for a
player who starts the level in the game (start state, `sub_82235C18`) or has
a controller (`PlayerAssignment::HasDeviceFor`: the Players screen, automatic
pads, fake test pads). Otherwise the event is kept with the level's `r4` /
`f1`, and the HUD's per-frame update (`SpawnHeldPlayers`) runs it the moment a
controller is assigned to that player: the same spawn, so the Crash starts
"not joined" as an invisible mask on player 1 and the join is the original's.
A player who loses the controller keeps the Crash until the level ends
(nothing is removed mid-level). Players 1-2 are unchanged.
`--coop_spawn_players_without_controller` brings back the old behaviour.

**Tested** with fake controllers (`--debug_fake_pads`, `p4.unplug` /
`p4.plug`): solo with none, players 3-4 get no Crash on Wumpa Island and
after a level change (save by an exit), no errors; player 4 unplugged before
the load = held, plugged in mid-level = spawned at once on player 1's
shoulder; then join (mask), on foot, walk, mask, unmask, killed (countdown,
back to a hidden mask), rejoin, Drop Out with Back; a level change with player
4 unplugged = held again, plugged = spawned and joined; a level change with
player 4 in the game = spawned on the next level and still in the game.
Not covered here: online sessions (another PC's player has no controller on
this PC, so the online build must count a connected remote player as one).

**Player 4 without player 3 (a crash, fixed).** Crash's constructor
(`sub_821AC378`, loop at `0x821AC47C`) numbers a new Crash as the first
player whose slot is empty (section 12). With every player spawned in order
at the level load that was always the spawn's own player; with spawns held,
player 4 can spawn while player 3's slot is empty. Seen in play: a controller
moved straight to player 4 on the Players screen, player 4's Crash took
player 3's number ("player 3's character ... wired" in the log), player 4's
slot stayed empty, and player 4's START sent the join message to a null
character: a crash in the message sender `sub_820B0B70` reading guest `0x34`.
The read in that loop (`0x821AC4A0`) now has its own hook
(`MorePlayersCrashNumberRead`): while a player 3-4 spawn runs, the empty
slots of the players below it answer "taken" to this loop only, so the
Crash gets the spawn's own number. Tested with fake controllers: player 3
unplugged and player 4 plugged in mid-level (spawned as player 4, joined,
then player 3 plugged in = its own slot); player 3 unplugged at the level
load (player 4 spawned at once as player 4, joined, killed, rejoined).

## 71. The level-up screen crash in co-op (GitHub issue #40)

**Seen** (0.2.2-alpha.5, Windows, two players, five times): the game closes
about a second after the level-up screen opens; read of guest `0x14` in
`sub_822652B0` (IsButtonPressed), called from the port's level-up loop.

**Cause**, from the report's logs: in all three logged sessions player 1
(keyboard) had dropped out ("Lost controller: player 1 ... drops out",
states `0 2 0 0`) and player 2 played alone. The level-up loop asks every
playing player as the screen's owner, and "playing" counted player 1
ALWAYS: player 1's controller is -1 once out, the game reads entry -1 of
the input manager's list (`[[0x8259B190]+56]+8`) = 0, then its `+0x14`:
the same crash as section 66. Section 66's check (`CanAskAs`: controller
>= 0 and a list entry) was added to main the day 0.2.2-alpha.5 was cut from
the release branch, so no release had it.

**Reproduced on main** with fake pads (player 2 joins, player 1 drops out
with Tab in the pause menu = controller -1, `cheat levelup 2`): the log
says "player 1 has no controller entry, not asked" at the moment of the
old crash and player 2 closes the screen. Two more things in that state:

* `Plays()` (`menu_input.cpp`) now counts player 1 only while player 1 is
  in, or nobody else is: a dropped-out player 1 no longer owns menus
  (prompts in player 1's keys), jacks titans or shows coins;
* the level-up screen's model was player 1's parked Crash (unlit grey, no
  outfit): the game always picks player 1's; when that player is out, the
  first player in the game on foot is shown (`outfits.cpp` 3a).

Level-ups are now a card by default (findings/51 s.8): no screen, no owner,
nothing to answer.


## 72. Pause -> Tutorials shows players 3-4's own titan

With three or four players, a player 3 or 4 riding a titan who opened
**Pause -> Tutorials** saw Crash's general tutorials, not their titan's
moves, and their jack overwrote player 2's entry.

How the original picks the page:

* After a successful jack, `sub_8214D660` asks which player the rider is
  (`sub_8226FD20`) and calls `sub_8214ED08(r3, r4 = player)`. It matches
  the titan's name against a list and stores the titan's tutorial group
  (20, 21, ... 25 = Ratcicle) in the front end at `+0x2164` when `r4` is 0,
  otherwise at `+0x2168`: players 3-4 land in player 2's word.
* The Tutorials page is `CTutorialScreenAction` (vtable `0x820259AC`). Its
  Enter (slot 4, `sub_820E4200`) chooses the first group for the pause
  menu's owner (front end `+0x2158`): a hint's group when front end
  `+0x2190` bit 8 is set; the owner's titan group when player 1 (game
  object `+0x18`) or player 2 (`+0x1C`) rides; otherwise group 14 (the
  mask's) when player 1 or 2 is a mask (co-op state 1), else group 0. Then
  `sub_820E50A8(screen, group)` sets the page's texts.

Measured with fake pads on Wumpa Island: player 1 on a Ratcicle (`+0x2164` =
25), player 2 on foot (`+0x2168` = 0); player 3 jacks a Ratcicle ->
`+0x2168` = 25.

Fix (`src/players/more_players_tutorials.cpp`):

* `sub_8214ED08` wrapped: for players 3-4 the original runs as for player
  2, the group is kept per player and player 2's word is restored.
* `sub_820E4200` wrapped: the original runs; unless a hint chose the group,
  the same rule is applied for all four players (any player a mask counts)
  and, when the answer differs, the group, the titan icon flag (element
  `+0x40` byte `+0x6E` bit `0x80`) and the texts are redone. With one or
  two players the answer is the original's and nothing is redone.

Tested: player 3's jack logs "tutorial group is 25 (player 2's 0 kept)";
player 3's Tutorials page shows "Ratcicle" (Freeze Sneeze, Freeze Punks);
player 2 on foot gets the general pages ("Mojo", 1/13).

## 73. Hidden players 3-4 on someone's shoulders: what can and can't make them

Sections 42, 45, 51 and 68 each found one way a not-joined player's hidden
Crash became visible (GitHub issue #2's picture: two Crashes on player 1's
shoulders), and section 70 removed most hidden players 3-4 (no Crash
without a controller). This section takes the mechanism apart to know what
is still possible.

**How a Crash is hidden.** Crash's message handler (`sub_821ACAD8`, r3 =
its controller = actor `+0x1C`, r4 = the actor) takes message type 48
(`sub_820B4450(msg, kind)`): kind 0 HIDE (`sub_82103770`, physics off,
behaviours off, controller `+0x141` bit `0x40` set), kind 3 SHOW
(`sub_82103718`, everything back on, the bit cleared). So `+0x141` bit
`0x40` = hidden. The game hides a not-joined player at every level start
through "HideAndAttachToOtherPlayer" (`sub_82235160`); the script method
"DeatchFromOtherPlayerAndUnhide" (`sub_82235258`, sic) is the way back, run
by a Crash's own move tree when a mask leaves.

**"Zone stopped" alone does not show anyone** (this corrects section 42).
A zone that stops running sends its actors message 30 kind 3; Crash's
handler only sets controller `+0x141` bit `0x20`. The catch-up
(`sub_82234E60`: message 48 kind 1, a move, start sub-state 5 in
`0x824F3C38`) runs from the controller's Update (`sub_821AE138`, a vtable
slot), and a hidden Crash's controller doesn't update. Tested with every
repair off (below): hidden riders 2-4 got "zone stopped" 18 times in a run
of long teleports, start sub-states stayed 9, nothing was shown, also after
a player reset (player 1 killed). A ghost needs something to SHOW a
not-joined Crash first; only then does a pending catch-up fire.

**The zone gap, closed at its source.** The hidden riders are placed by
their host's mask holder every frame, but only the original's single rider
(player 2) changed zone together with its host; extra riders (players 3-4)
stayed in the old zone until the per-frame repair moved them (section 42:
one line per zone border, hundreds per session). Every zone change goes
through SET ZONE `sub_820B1B30` (r3 actor, r4 zone), called directly by
"actor moved" `sub_822E6C90` when the zone manager isn't walking its zones,
else queued (manager `+0x90`) and applied at the end of its update
`sub_822E6EC0`. Now (`more_players.cpp`, `coop_riders_zone_with_host`, on):
a host set to a new zone takes its hidden riders along in the same call; a
hidden rider about to be set to any other zone than its host's gets its
host's (its own mask update can still use the host's old bone position for
a frame after a teleport). Only zones, no position writes; players' visible
masks and the original's player 2 are left alone; only while the manager
isn't walking its zones. Courtyard teleports in the Ratcicle Kingdom: 0
per-frame repairs (was 2-5 per run), 10-14 same-moment moves, 0 errors.

**The watch** (`src/debug/ghost_watch.cpp`, `debug_ghost_watch`, on): a
SHOW message to a not-joined player's Crash, a direct call of the show work
`sub_82103718` for one, and a not-joined Crash whose hidden bit is clear for
0.3 s each log a WARN with position, host and the game's call stack of the
sender. Quiet in normal play (level-start switch-ons are filtered).

**Not reproduced.** With hidden players 3-4 forced back
(`--coop_spawn_players_without_controller=true`) and every protection off
(`--coop_riders_zone_with_host=false --debug_coop_hidden_safety_nets=false`),
none of these showed a ghost: long teleports, zone crossings, player 1
killed, the N. Gin lab cutscene, dummy players joining as masks, dropping
out (becoming a hidden main rider, section 51) and the host dying. The
remaining cause, if any, is a SHOW from a place not yet met in a test: the
watch names it the first time it happens.

## 74. "Any player" objective checks and the backup titan

Some areas need a titan to go on (here, a Ratcicle to freeze water). If nobody
has one, the level sends a fresh enemy titan to knock out and jack, and if the
players lose theirs it sends another after a while. With 3-4 players, a new
Ratcicle arrived even while player 3 rode one: the game didn't count player 3.

**Cause.** Three objective requirements can ask about one player (their
player field) or, with -2, about *any* player:

| Requirement | check (vtable slot 1) | per-player helper | player field |
|---|---|---|---|
| `CRequirementJackingEnemyType` (riding a titan of this kind) | `sub_822A2AD0` | `sub_822A2B48` | +0x10 |
| `CRequirementPowerUpState` | `sub_822A3910` | `sub_822A3988` | +0x08 |
| `CRequirementStoredActorType` (pocketed titan) | `sub_822A4D30` | `sub_822A4DA8` | +0x10 |

The "any player" loop is `p = 0; ... addi p,p,1; cmpwi p,1; ble`: players 1-2
only. Section 16's audit looked for loops that compare with **2**; these compare
with **1**, so it missed them. A scan of the whole code for that loop shape
(`addi rX,rX,1` + `cmpwi rX,1` + a backward `ble`) finds exactly these three.
The helpers already answer for players 3-4 (their character lookups are hooked,
section 10), so only the loops were short.

**Fix** (`more_players.cpp`, `AnyPlayerCheck`): with -2 the three checks ask the
helper for every local player. Setting `coop_any_player_checks` (default on;
off = the original). The log says `Co-op: objective check <addr> (vtable
82040EDC) asks about any player: yes, player 3` when players 3-4 change the
answer.

**Tested** (4 players, the first Ratcicle area of the jungle level, the save
where the level's "crazed" Ratcicle is introduced): player 3 knocks out and
jacks it, then everyone waits.
- off: about 7 s after the victory cutscene a new crazed Ratcicle arrives
  (red smoke, then a fight) while player 3 still rides the first;
- on: the check fires for the Ratcicle requirement (`82040EDC`) with player 3,
  and no new titan comes in 30-40 s.

Also seen in the same tests: the jack's **victory cutscene** leaves the other
players where they stood (a row of Crashes behind the titan with 4 players);
players who are **masks stay masks** through it (2 players: one mask; 4: three
masks side by side next to the rider), the same for players 3-4 as for player 2.
The level intro cutscene showed nothing wrong with the co-op camera, players
together or spread out.

A new console command lists enemies for such tests: `cheat enemies` (actor,
position, health, into the log).

## 75. "The game crashes when I earn a health upgrade" (GitHub issue #42)

Three crash reports from a Windows player on the 2026-12-07 test build. Players
have no symbol file, so the reports held bare addresses. `tools/
read_windows_crash.py` names them with the same program file: every return
address must follow a CALL, which only one load address satisfies (37 of 37
and 8 of 8 here), and the program contains the recompiler's own function
table.

**Two of the three are one bug of the port's:**

```
sub_820B0B70 +0x1F    "send message r4 to actor r3": read of guest 0x34 = actor 0
sub_821AE1A0          "tell this Crash about his new move"
sub_8229F160          CActionUnlockMove: a level hands out a move
```

`CActionUnlockMove` has three loops over the players, one per kind of move
(8-17, 18, 19-32). Section 16 widened them from two players to four. The first
two skip a player without a Crash; the third doesn't look, because the
original's players 1 and 2 always have one. Section 70 then stopped making
Crashes for players 3 and 4 who have no controller. Since that day every
upgrade 19-32 went to "nobody" and ended the game, for anyone with fewer than
four controllers.

Reproduced with a new console command, `cheat unlockmove <id>` (fires the
level's own event): 8, 17 and 18 fine, 19 ends the game with exactly the
player's call stack.

**Fix:** the loop skips a player without a Crash (hook at `0x8229F338`).
And since the mistake is a class, not a case:

- all 45 widened reads of "player p's Crash" were followed to their first use
  by a script: this was the only one that neither checks nor belongs to a
  player known to be in the game;
- a message to actor 0 is now dropped with one warning per kind of message in
  the log, instead of read from (hook at `0x820B0B70`).

Tested: moves 8, 17, 18, 19, 20, 26 and 32, one player, no crash, and the
warning never fired.

**The third report is a different one, not solved.** Outfit chest, one player,
browsing: the preview figure is taken down for the next one (`sub_820E1180`,
from the outfit picker). One piece of its body mesh (`PrimGroupSkinnedStreamed`,
the base class's destructor `sub_823F3388`) has a wrong pointer to its vertex
data: +0x80 reads `0x01662210`, no address of any game heap (it looks like a
physical one). The piece's function table and its neighbours at +0x84 and
+0x88 were fine a moment before, so one word was overwritten, not a deleted
piece used again.

## 76. A teleport can wedge two players into each other (2026-12-24)

Player 1 took one of Wumpa Island's teleports with a partner on foot, stood
still, and was dead exactly 5.0 s later. Alone at the same spot: nothing. The
build before did the same, and one of 121 teleports in older logs shows it.

The numbers while it happens: player 1 hangs 0.07 above the floor, falling
speed 39 (the limit), position fixed, the "no ground" timer counting. At 5 s
the game's own rule for a stuck character (`sub_8217D5A0`) removes him.

**Cause.** Two players need **1.034** units between them: put 1.0 apart on open
ground, the game slides them to exactly that. This teleport's two spots are 1.0
apart. A body that starts inside another one can't move at all: not down, not
by the stick.

**Fix** (`Unwedge`, `src/ground_physics.cpp`). A player who has been in the air
for 0.15 s, falls fast and starts each step at the same height, with another
player's body beside him, is pushed away from it at 2 units/s. He lands a few
frames later. (Start of step against start of step: within a step the body does
drop, 0.76 units, before the collision puts it back.) Online each PC does this
for its own player only.

## 77. Nobody leaves a fight as a mask; the crossed-out button (2027-01-01)

**The report (split screen).** One player can stay out of a fight, or leave
it: B turns them into a mask on a partner anywhere, walls or not.

**The walls.** `sub_8222FEF0(name, path, closed)` builds each one from a path
of the level (manager game +120, `sub_822FA4C0` by name; points at +44 .. +48,
24 bytes each). N. Gin's doorway raises two open ones, at x -217 and -184:
gates, not a ring. The fight is then on the side of its OTHER gates; with one
gate, where the player who set it off stands once play goes on (the walls
rise while that player is still on the way in, before the scene).

**The rule** (`players/fight_walls.*`). Inside -> a partner outside: refused.
Outside -> a partner inside: allowed, that is how to join. A partner in the
same fight is picked before a nearer one outside. The original has no
teleport into a fight, so none was added.

**The refusal is the game's own.** The co-op corner page holds a picture
"nopack360" (`HUD_360_nopack_icon.tga`), shown in the sub-state
`DISPLAYING_NO_EXIT_ERROR`, and FE_SFX has the cue `backpackNONONO`. The
picture is a 360 B only, so the corner's Button text shows it instead, as one
more player slot: the 360 B is the game's picture as it is, any other button
or key is drawn dark and red inside that picture's ring and slash (its pixels
of exactly D30000).

Checked in that fight: player 1 inside is refused with picture and sound;
player 2 outside joins as a mask, gets out inside, and then player 1 can ride
them. `fight_walls_hold_masks=false` = the old way.

## 78. A door that sends everybody straight back (2027-01-01)

Since any player can use a door (section 69), a partner who ARRIVES inside a
door's trigger sets it off at once. Reproduced on Wumpa Island: player 1
through the door at (-291, -15.5, 93), player 2 put into a trigger at the
moment of arrival: two moves with the rule off, one with it. The rule
(`world/door_arrivals.*`, two or more players): whoever is inside a door's
volume on arrival doesn't count until they have stepped out once; stepping
out and in again works. Not seen at the two places of the report.

## 79. Partners dying at an area's edge (2027-01-01, not reproduced)

A report: a partner's titan sometimes dies going from one area to the next.
The one known cause is the original's rule of findings/70 section 9 (a body
other than the camera's player steps into an area not loaded yet = death).
Split screen and online already held such a player back; now every player is,
with one picture and during a loading fade too. Six far walks on the old and
the new build: no death on either, so this is a safeguard, not a proven fix.

## 80. A celebration that ends a partner's dig (2027-01-01)

A scene plays its animation on every player's body and lets it go standing. A
digger whom it doesn't move is then standing UNDER the ground, where the dig
spot's way out only listens to a digger. Whoever leaves the digging states by
another way than the exit, a mask, a titan or a death, and is still on the
same spot once play goes on, goes back to "Digging" (829) after 0.25 s, and
digs out as usual. Checked with a forced "Ground" state
(`debug_take_out_of_dig`), not with a real victory.
