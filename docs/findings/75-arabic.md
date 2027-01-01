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

Numbers are always 0123456789 (a choice of the Arabic-Indic digits existed for a
day and was removed). The game's own digits stood out beside Arabic: taller and lower
on the line. While the game runs in Arabic,
the digits and `% / : . ! ( ) + -` are scaled and raised to the Arabic line
(`ui/font_letters.cpp FitNumber`); the shapes stay the game's. The Arabic fonts'
own digit 1 is the measure for the height and the row it stands on (`NUMBERS` in
`tools/make_arabic_font.py`; using those digits themselves was tried and dropped:
they don't look like Crash). They replace the game's records, so counters made
during play match too.

**A number on its own keeps the game's size.** Fitted digits belong in an Arabic
line. In the HUD's counters ("2,567"), "4/9" or "4:3" there is no such line: they just
looked shrunk, and the comma, which wasn't fitted, stood too low beside the raised
digits. A text without any Arabic now takes all its digits and signs at full size
(`arabic::OwnSign`), the English subtitles too. The comma inside an Arabic line is
fitted like the full stop.

A word with Latin letters keeps the digits at their full size ("H25T7", a save called
"Island123"): they stay in the font under codes of the port's own, put in when a
line is laid out (`arabic::Numbers`, `ui/mirror.cpp WithNumberCodes`). The x of
"10x" and "1920 x 1080" counts as part of the number. A bracket must be drawn left
to right when it is baked: shaped as Arabic it comes out turned round.

## 5. State

- The game's text: 1,027 of 1,158 strings (`languages/game/ar.po`), the credits' job
  titles included. The rest are lines only the Wii and PS2 versions show, trademarks
  and the languages' own names.
- The port's text: everything a player sees but key names and the frame-rate
  counter (`languages/ar.po`). The counter's plain system font has no Arabic letters:
  a word it can't write is shown in English (one translated word came out as question marks). V-Sync, Anti-aliasing, Motion Blur and Depth of Field
  keep their English names on purpose; their descriptions are Arabic.
- Rewritten 2026-12-25 by meaning instead of word for word (section 10). Still marked
  as not checked by a speaker.
- The voices are English, the subtitles Arabic since 2027-01-01 (section 13). The launcher and installer stay
  English: their text library can't join or order Arabic letters.
- Needs the native renderer (the default). With the emulated picture the texts
  still read right, but nothing is flipped.
- Not tested: Windows, split screen, an online session, the enemy / movie /
  concept art screens, very wide pictures.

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

## 10. The wording

The first draft translated word for word. What the second one does instead:

- **What a player would say**: New Game is "a new beginning", Load / Save Game "load /
  save the progress", a combo is "kombo", to stun is "to make dizzy", to jack a titan is
  "to ride" it.
- **Mutants are "beasts"**: the literal word also means something else today.
- **Achievement titles are puns**, so each got an Arabic saying that fits what it asks:
  a proverb about digging a hole for "Can U Dig It?", "a thorn in the throat" for beating
  five Spikes. Their earned lines follow the tone of the Xbox list, which is livelier
  than the text bank's.

**Vowel marks (harakat)** (since 2027-01-01 used often, section 14; at first) only where a word would be read as another one: without its
mark, "loading" starts with the word for "neighbour". A letter with its mark is one more
picture, baked together, so the mark sits where the font puts it over that letter. Only
the pairs the translations use are baked: run `tools/make_arabic_font.py` again after
adding marks. A pair without a picture is drawn without its mark.

## 11. A fading line, and a space at the wrong end

**"Loading" showed dark lines between its letters** while it faded in and out. A line is
put together as one picture (section 7) only if its palette is the known ramp, and a
fading text's palette has every opacity scaled down, which failed the test: the line was
drawn letter by letter, and wherever two half see-through letters overlap it gets darker.
`WorkOutRamp` now takes the common opacity out first and gives it back to the finished
line.

**The outfit chest's description** wrapped to the left edge: that page isn't flipped, so
its text is now right-aligned there. The space a line is broken at counts as part of the
line; at a right edge it pushed the line in by its own width, so it moves to the left end.

## 12. Numerals, and button pictures level with the letters

**Options -> Language -> Numerals** (`arabic_digits`, Arabic only) offers 123 and the Eastern Arabic
digits. They are baked from the same two fonts in two sizes: beside Arabic letters, and as tall as the
game's digits for a number on its own. `arabic::OnScreen` puts them in as a line is laid out. Digits
that belong to something in Latin letters stay (X24Q5, Xbox 360, IP addresses), and so do names
that a player typed. A text that is English has English digits throughout: one Latin letter
anywhere in it decides (the copyright screen at the start read "© ٢٠٠٨ Sierra"). The font gets a long
text line by line, each time only the rest of it, so the part before is looked at too: a last
line may be nothing but a year.

Every option is in Arabic now, V-sync, anti-aliasing, motion blur and depth of field included.
The names printed on keys (Enter, Caps Lock) stay as the keyboard has them. The copyright
notice itself is not translated.

**Button pictures** are centred on the Latin capitals; Arabic letters stand 5.5 (small font) and 9.5
(large font) pixels higher in the same cell. In a line with Arabic the pictures go up by that much, in
the game's texts (`ui/mirror.cpp`) and in the subtitles and descriptions.

## 13. The subtitles

`subtitles/ar.tsv` (2027-01-01): all 1,340 pieces of `en.tsv`, the story cartoons, the
in-engine cutscenes, Aku Aku, the villagers and Cortex's loudspeaker. Each piece keeps
the English one's key and times; a sentence that runs over two pieces is split where
Arabic breathes, not word by word. Names and terms are those of the game's texts.

**The wording** follows section 10. What it adds:

- **Standard Arabic (fusha) throughout**, no dialect, in the menus too. A first version
  leaned on Egyptian words; every line was written again.
- **Jokes that only work in English got an Arabic one.** N. Brio's name "sounds like a
  fetus" (embryo): in Arabic it sounds like the word for "innocent". Crunch's made-up
  praise is two Arabic words melted into one. The old Ratcicle's "bottom... battle" is a
  slip between "broth" and "battle". Cortex's "laxatived" is a real point of Arabic
  grammar: the active and passive participle differ by one vowel mark.
- **Ways of talking**: the two-headed Sludge speaks in clipped sentences and calls itself
  "Sludge"; its broken grammar copied into Arabic only looked like mistakes. The
  loudspeaker signs off like a radio.
- **References few would know** became ones they do (a holiday, a cartoon villain).
- **Misheard English lines** were translated by what the voice most likely says.

**Speakers' names were blank.** Every language so far had Latin names, so names were
taken from the file as written, while the words had their letters joined. The font only
holds the joined shapes: an Arabic name was drawn as its colon alone. Names now go
through the same step (`subtitles.cpp NameText`).

Checked: same keys, times and button tags as `en.tsv`; every piece in two rows at each
size in 16:9 and 4:3 (the biggest letters in 4:3 shrink 17 pieces, English 156); the vowel marks' pictures baked; a
villager's conversation and 25 hard lines looked at in play. Not checked by ear line by
line. **When the English times change**, the Arabic file must get them too: it replaces the
English file key by key, times included.

## 14. Marks used often: a full font, and brackets the wrong way round

With marks on every doubled letter, every "-an" ending and wherever a word could be read
two ways, the letters needing a picture of their own went from 43 to 231. Two things broke:

**Letters missing from the menus.** A font page could be made twice as tall once (256 x 512).
That was full: 232 of 438 pictures of Titans_Small had no room, and such a letter is simply not
drawn. Pages now double again, up to 256 x 1024 (`font_letters.cpp kTallestPage`); the game loads
them, and making both fonts takes about a second. **After adding marks, look for "has no room
for" in the log.**

**Brackets facing the wrong way** ("100% )full("). In a right-to-left line "(" is drawn with
the picture of ")". This was only done when both pictures were on the same font page, since the
game has already counted the line's letters per page (`0x8257E6E0`, the shadows' at
`0x8257F0E0`). Letters added to the font had moved the two apart. The counts are now moved
along with the bracket (`mirror.cpp`).
