# 74. Skipping a villager's conversation

Villagers (the Ratcicles of Ratcicle Kingdom, Coco, ...) speak when a player
uses them. A first, story talk holds the player in place until the voice line
is over (24 seconds for the gate keeper in front of the Ice Prison). Movies and
cutscenes have a "Skip"; conversations never did. Now they do: the same prompt,
the same button (A, or Jump on the keyboard).

Code: `src/gameplay/talk_skip.{h,cpp}`. Setting: `skip_conversations` (Options,
Gameplay, on by default). Trace: `--debug_talk_trace=true`.

## 1. How the game runs a conversation

A conversation is an OBJECTIVE of the level: a chain of steps (first at +0x10,
current at +0x14, each step's next at +4), run by `sub_82281CC8`. Every step
has "may I go on?" (slot 1) and "do it" (slot 2). Read out of a running level,
a villager's script looks like this:

| Step | Class |
|---|---|
| wait until the player uses the villager | `CRequirementInteraction` |
| lock the controllers | `CActionLockController` (+8 = 1) |
| if / else on story flags (branches at +0x10 / +0x14) | `CObjectiveIfThenElseEnd` |
| speak | `CActionPlayVillagerDialog`, `sub_82297260` |
| wait for the end of the line | `CRequirementIsVillagerDialogComplete`, `sub_822A2688` |
| unlock the controllers | `CActionLockController` (+8 = 0) |
| story flags, mission messages, other scripts restarted | several |

The end of a line is noticed by the villager: `CSoundDialogueBehaviour`
(Update `sub_8222CD80`) keeps a list of its playing sounds at +0x8C and tells
its own character "over" when the list is empty.

## 2. The skip

The line's sounds are faded out with the game's own call (`sub_822DD8F0`,
200 ms). Everything after that is the original: the villager notices its line
is over (about half a second later) and the script goes on through every later
step. Mission messages, flags and gates come exactly as after a line heard to
its end. No step is jumped over, so there is nothing to repair afterwards.

* **One press, one line.** The architect of Ratcicle Kingdom and his assistant
  answer each other. A press ends the part of whoever is speaking; the next one
  has their say, and the same button skips that too. (The first versions ended
  the whole talk with one press.) Between two lines the prompt stays on screen: a
  line's script tells whether another speaking step follows before the unlock.
* **Pressing it again and again** is safe. A press counts from 0.3 s after a line
  began, and none counts while the skipped voice fades (about 0.55 s), so every
  line really starts and ends the way the script expects. Hammered every 0.1 s,
  a line takes about 0.9 s. Checked: the two-line talk twice in a row; the gate
  keeper's, whose hint from Aku Aku still played in full (15 s) under the
  presses; the player could walk afterwards each time.
* The prompt is the cutscenes' own screen (`InGame_MovieSkip`).
* **Only while the player is held.** The short remark a villager repeats later
  doesn't lock the controls: the player walks on, and the button is still their
  jump. The first version showed "Skip" there too, and the button did nothing.
  The test is the game's own lock (`sub_82272D68`: root controller +0x204 > 0).

## 3. One conversation at a time

With two or more players, no other villager can be used while one speaks: its
button disappears. `sub_8214A030` ("usable right now?", asked by every usable
thing about itself) answers no for them, and the game sends the players near
them away by itself. Alone, the original's way stays: using another villager
cuts the first one's short remark off.

A story talk can keep the others quiet for longer by itself: the Ice Prison's
gate keeper sets a flag every villager's script there checks (hash `728DA54B`),
and clears it after Aku Aku's hint and the mission messages. So their buttons
return about 10 seconds after his line, and at once (0.03 s measured) after an
ordinary villager's. That is the original's script, also with one player.

## 4. Nobody talks over Aku Aku

A villager who starts to speak silences everybody else, so using one while Aku
Aku gave a hint cut the hint off. The gate keeper's flag (section 3) guards
only his own. Two script steps speak hints, `CActionTutorialMessage`
(`sub_8229E838`) and `CActionMissionMessage` (`sub_8229EA10`), both through the
front end's sound player `sub_82261698`. The sound one of them starts is
remembered (`src/game_bugs/speech_waits.cpp`, `HintSpeaking`), and until it is
over no villager can be used, with one player too. Part of
`fix_speech_cut_off`.

Checked with the gate keeper's flag cleared by hand during his hint: without
the wait the next villager was usable after 0.4 s and cut the hint off; with it
he became usable 0.1 s after the hint ended.

Scripts in three levels (read from memory): Ratcicle Kingdom has 4 villager
talks and 36 scripts with a hint (3 of the talks end in one), Wumpa Island 1
and 62, the desert 2 and 32.

## 5. Split screen

The lock step (`sub_822962E0` -> `sub_822746A0`, +1 on every controller's lock
counter +0x204) holds everybody. On one shared picture that is right and stays.
With a view of one's own only the talker is held: a story talk's lock adds to
their controller alone, and its unlock takes back exactly what was added, also
when split screen is switched off in the middle.

* "Skip" stands in the talker's own view. In a view of the top half it moves
  aside: the game's "New Mission" text crosses the lower edge of those views.
* Nothing pulls the talker away. Level exits, movies, cutscenes, minigames and
  the save totem wait until the talk is over: a script that begins with a
  trigger volume or a usable thing and holds one of those steps
  (`CActionChangeLevel`, `CActionPlayMovie`, `CRequirementPlayCinematic`,
  `CRequirementLaunchMiniGame`, `CActionDisplaySavePrompt`, ...) hears "nobody
  inside" / "not usable now". A card says who is waited for ("Exit on Hold",
  "Story on Hold"); the totem's button disappears. The same online.
* The Split Screen option is greyed out during a talk, from the lock to the
  unlock. Pausing works.
* A talker who drops out ends their conversation, all its remaining lines
  included: those are never begun (`sub_82297260`, "speak", isn't run for them and
  `sub_822A2688`, "finished?", answers yes), or each villager would mime half a
  second in silence. With nobody near, the
  villager's area sleeps and he never reports his line over, so a skipped line
  counts as over after 1.5 s; otherwise that player could not join again.
* Restarts of the talk by a partner's arrival are refused, as online (below).

Checked with two players (each talking in turn while the other walked), four
players, and split screen off (both held). A partner standing in a level exit
stayed in the level during the talk, and the exit opened after it.

## 6. Online (multiplayer branch, `src/net/talk_sync.{h,cpp}`)

The lock step locks EVERY controller, and online the "use" is replayed on every
PC, so one player talking froze all the others. Now only the talker is held.

* The talker's COPY on the other PCs is held too: it follows its owner's stick
  and walked 9 units away in the first version.
* The conversation still runs on every PC: everybody hears it, and flags,
  missions and gates change everywhere.
* The talker's skip ends the same line on every PC: message 41 names who began the
  talk and the line's number (protocol 17). A PC that is behind doesn't begin that
  line; one that is ahead ignores the message.
* A partner walking into the villagers' area, or stepping off a titan there,
  runs the area's "somebody came in" script. It restarts the villagers' scripts
  (`CActionRestartObjective`) and broke the conversation off after 1.5 s. Such
  a restart now leaves a running story talk alone. On one shared picture nobody
  can cause it: everyone is held.
* A level exit waits until the talk is over, like it does for an open menu.
* When the talker's PC leaves the session, the line plays to its end on the
  others and the story goes on.
