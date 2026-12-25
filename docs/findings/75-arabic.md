# 75. Arabic: joined letters, right to left

![Arabic menus](../images/arabic-menus.jpg)

The disc has no Arabic, and the game was never made for it: its fonts have no
Arabic letters, it knows nothing of letters that join, and every screen is laid
out from left to right. All three could be added without changing the game's
own layout code. Text language `ar` in Options -> Language.

## 1. Letters that join

An Arabic letter has up to four shapes (alone, start, middle, end of a joined
group). Unicode has a code for each (the presentation forms, U+FE80-FEFC), and
to the game those are ordinary letters side by side.
`language/arabic.cpp Shape()` picks them when a translation is read (lam + alef
become one letter, vowel marks are dropped).

**The pictures.** The game draws text from font pages: letter pictures with a
soft outline baked in (alpha 0x68 outline, 0xFE letter). Drawn that way one by
one, joined letters would show a dark line at every join. So
`tools/make_arabic_font.py` draws each shape WITH the stroke that runs on into
its neighbour, outlines that, and cuts it exactly at the letter's edge: two
cells meet in the middle of one stroke. Details that mattered:

- a letter's width must come from the shaping library (the letter with a zero
  width joiner on each joined side), not from "everything minus the
  connecting lines": fonts fit those lines to their neighbours;
- widths are whole pixels, so the cuts fall between two pixels, and the free
  pixel beside a cut repeats the stroke (else smoothing finds nothing there);
- a dot that reaches past the cut keeps its round outline.

`ui/font_letters.cpp` puts the result into the player's font at run time. 139
letters need more room than one page: text pages are doubled in height one after
another (5 in Titans_Small, 10 in Titans_Large). In other languages only the
seven letters of the language's own name go in.

**The fonts.** Twelve open fonts (all SIL Open Font License 1.1, no reserved
names) were tried in the game. Noto Sans Arabic draws Titans_Small (menus, long
texts), Baloo Bhaijaan 2 draws Titans_Large (headlines). Letters are cut at their
joins, so the joining stroke must be level: Rakkas, whose joins slope, can't be
used this way. The licence allows shipping them with a program, changed or not,
with their copyright line and the licence text; what is made from them stays
under it.

## 2. How the game lays out a line

Every text ends in `TextureFont` slot 12 (`sub_823C5C50`) ->
`sub_823C5788`, a loop over the lines:

| Step | Function | What it does |
|---|---|---|
| 1 | `sub_823C4B38` | fits as many characters as the box takes, breaks at a space, leaves the line as a list of glyph record pointers (`0x8257F1E0`, shadow twins `0x8257E7E0`), returns the count and the width |
| 2 | | places the line by its width (left, right, centred) |
| 3 | `sub_823C4FA0`, `sub_823C5430`, `sub_823C5230` | write one quad per glyph from that list (letters, shadow, a third style) |

Lines are broken BEFORE they're drawn, so the reading order can be fixed between 1
and 3, line by line: the right place, since a number must not change lines when
it is turned round.

## 3. Right to left: the menus' flat draws flipped

Moving every element would mean knowing hundreds of places. Instead the native
renderer flips each flat draw of a menu PAGE around the middle of the screen as
it is recorded (`ui/mirror.cpp MirrorDraw`: clip x negated). Flat = a matrix
without perspective; in a page = inside `sub_82371270`, the draw every page and
layer goes through. Then:

- each letter is flipped back in its place (its texture's u swapped), which
  turns a left-to-right row of letters into a proper right-to-left row; button
  pictures are letters too;
- numbers and Latin words are put in reverse order first
  (`arabic::VisualOrder`, a small version of Unicode's bidirectional rules), so
  they read left to right again;
- left and right on the stick, D-pad and arrow keys are swapped, and so is the
  mouse pointer for the menus' hit tests. In play nothing is.

**What stays as it was.** The first version flipped the finished picture, world
included; the next ones still flipped the logo, the frame, then the HUD. The
rule that remained: what is READ in a menu goes right to left, nothing else.

| Not flipped | How it is told apart |
|---|---|
| the world, movies, the players' portraits and bars, markers, the reticle | not drawn by a page |
| the HUD's pages, the announcement | by page name (`kPagesInPlace`) |
| the title's logo, the main menu's N. V. frame and door, concept art, movie and enemy screens, the name keyboard | by page name |
| the tab row of Options and the online Players screen: Q / LB is the left key in every language, so "previous" stays on the left | by element name (`kTextsInPlace`) |
| the Players screen: its four cards stand as the players do on a shared screen, player 1 on the left | told by its screen (`KeepPageInPlace`: it borrows the Options' page) |
| gears and hinges of the glass panels, the marks on the 3D world map | by element name (`kInPlace`) |

The gears stay put but must follow their panel while a menu slides in (the
flipped panel comes from the other side): they're moved by twice the panel's
distance from the middle, measured from its own draw.

An Arabic text in a place that isn't flipped gets its letters in right-to-left
order directly, so it reads the same. The port's own overlays (subtitles, the
Options descriptions) do that too.

## 4. Numbers

Numbers are always 0123456789. A choice of the Arabic-Indic digits existed for a
day and was removed again, with their pictures in the font sheets.

## 5. State

- The game's text: 848 of 1,158 strings (`languages/game/ar.po`). Left in
  English: the credits' job titles and lines only the Wii and PS2 versions show.
- The port's text: everything a player sees but key names and the frame-rate
  counter (`languages/ar.po`).
- Both are machine drafts nobody has checked. Titan and enemy names are written
  in Arabic letters; no official Arabic release exists to follow.
- The voices and the subtitles are English. The launcher and installer stay
  English: their text library can't join or order Arabic letters.
- Needs the native renderer (the default). With the emulated picture the texts
  still read right, but nothing is flipped.
- Not tested: Windows, split screen (co-op on one shared picture is), an online session, the outfit chest, the name
  keyboard, the enemy / movie / concept art screens, 4:3 and wide pictures.

## 6. Letters that stood wrong: gaps, overlaps, crowded digits

Seen in play: gaps between some joined letters, letters covering parts of each
other, digits run together. Four separate causes.

**Gaps and overlaps in the HUD and the announcements.** A glyph record says how
far its picture reaches out of the letter's own space on the side drawn first,
and on the other. The Arabic records were made for flipped pages, where the
first side is the right one. On pages that aren't flipped it is the left one, so
every letter stood off by the difference of the two, up to 8 pixels: a gap on
one side, an overlap on the other. `ui/mirror.cpp SidesExchanged` hands the game
a copy of the record with the two exchanged; the game's own letters and digits
get the same in a flipped menu.

**A neighbour's outline over a letter.** The outline is baked around each letter
and the game draws glyph after glyph, so an outline covers what it reaches of
the letters before it: a dot under the arm of a kaf, for example. Section 7.

**Crowded digits and separate letters.** A font spaces its letters without an
outline. Digits now stand so that their outlines just meet, and on a side that
doesn't join, an outline may reach a third of its width into the next one
(`make_arabic_font.py roomy`; only the tables changed, not the pictures).

**Clicks.** Pointing was flipped with the menus, clicking wasn't: a click on
"Select" in the corner was taken for "Back" (`mouse_menus.cpp ClickAt`).

Test: console `cheat hudtest announce` shows such a line in Arabic.

## 7. A line drawn as one picture

With the letters in the right places, two things still showed where joined ones
meet: a hairline where neither picture quite covers a pixel, and a darker patch
where two outlines, each a little see-through, lie over each other. Neither can
be moved away: they come from drawing a stroke in two pieces.

So the native renderer puts a line with Arabic in it together first
(`native/line_picture.cpp`): the letters' pixels, copied from the font's pages
into one picture, the stronger one winning wherever two fall on each other
(letter over outline over nothing), then drawn as one rectangle. The widths and
bearings are whole pixels (section 1), so everything lands exactly. Strength can
be compared because a text's palette is a ramp (measured): entries 0-64 the
outline's colour, more and more opaque, 64-127 from there to the letter's colour.

- Finished lines are kept (up to 6 MB) and put together once.
- The game draws a cell of 59 or 89 rows one row higher than it is, and a space
  as an empty cell stretched to its width: both had to be allowed for.
- A key's or button's picture in the line has a palette of its own, not a ramp:
  it's drawn as ever. (Taken for letters once, it lost its writing: a blank key.)
- A scrolling line, or one in several colours, can't be joined: it is drawn in two
  passes, all outlines, then all letters (`recorder.cpp ReleaseLetters`).
- It takes about 2 % of the main thread on a screen full of text (Options), less
  than the two passes did. Other languages are drawn as before.

## 8. A flipped question over a page that isn't

The outfit chest's page keeps its left and right (it is laid out like a stage),
but the question on top of it is flipped: Yes on the right. The page is still
drawn underneath, so the input kept *its* directions: right, D and the pointer
over Yes all chose No. While the game's question box is up, left and right are now
always swapped (`ui/mirror.cpp FlipsMenuInput`), for keys, sticks and the mouse.

## 9. The message card, and prompts for several players

![Arabic cards and co-op prompts](../images/arabic-cards-and-prompts.jpg)

**The card** of achievements, level-ups, voodoo dolls and other messages
(`InGame_MessageBar`) first counted as HUD and stayed left to right. It is read like
a menu, so it is flipped now: picture at the right, words from the right, counter at
the left. It stands in the middle of the screen, so it keeps its place. Its
pictures are flipped back like the other ones in a row (`kUpright`). A voodoo doll
or a character on it is a 3D model: flipped, it would be its own mirror image, so
it is drawn unflipped at the mirrored spot (`mirror::ModelScope`).

**The prompt with a line per player** ("P1: ...") coloured the three leftmost
letters of each line, the label's place and length in English. In Arabic those were
the line's end, and button pictures got tinted. The label's length now comes
from the translation, its end from the reading direction, button pictures are
told apart by their font page, and right-to-left lines end at one edge
(`marquee::TintLabels`). A drawn line also holds slivers up to 1.5 units wide where
glyphs overlap, and spaces as cells 6.5 wide: only the slivers aren't characters.

**The same check in all 13 text languages** showed two more things:

- "Or press ..." in a hint was only recognised as a sentence by a-z, so Russian and
  Arabic sentences would have been repeated behind an "OR".
- Player 3's "Join Game" ran into the card in German, Spanish, Dutch, Norwegian,
  Swedish and Portuguese. While such a text is up, the card stands 64 pixels higher
  (of 720), as it does in the 4:3 mode (`hud_scale::NoteBottomCornerText`).
