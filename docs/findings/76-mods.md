# 76. Mods: how the game's textures and 3D models are stored, and replacing them

*2026-12-27. Code: `src/mods/`, `src/data/data_patcher.*`. The guide for players and modders: [07-modding](../07-modding.md).*

## 1. What the packages hold

All 1,102 `.p3d` files of `default.rcf` were measured. They hold 13,035 picture files, about 4,980 of them different:

| kind | count |
|---|---|
| PNG | 10,470 |
| TGA, 256 colours | 1,408 |
| TGA, 32 bits | 931 |
| DDS (DXT1 / 3 / 5) | 226 |

A **texture** (`0x19000`) has one picture file per size, from full size down to 8 pixels. A **sprite** (`0x19005`, menus
and HUD) has one per *piece*: the console wants power-of-two sizes, so a 404 x 52 picture is a row of 256, 128 and 32
pixel pieces, rows from the top. The fields of both are in the head of `src/mods/texture_mods.h`.

Of 1,076 texture names, 75 stand for more than one picture. The most visible case: all of Crash's outfits have a
`Crash_Player1.bmp`. A replacement by name alone therefore changes all of them, and a name can carry the original's
picture id to mean one.

## 2. How a replacement gets in

Every package path goes through one function of the game, which the port already wraps to serve changed copies
(findings/24). Mods add one last step for **every** `.p3d` file, after the port's own patches, so a mod can't undo what
the port's menus need. The picture is resized to the original's size and its smaller sizes are made again. Textures are
written as plain PNG, also where the original was palettized or DXT: the game reads each texture by its own format
field, and its materials draw them the same.

Cost: 3-16 ms for a file with one picture, 67 ms for one with three 512 x 512 ones, only for files a mod changes.

The levels' `Skybox.p3d` files share one file name, so files under `levels/` keep their folder in the changed copy's name.

## 3. Checked

* Without mods, and with `--mods=false`, the changed files the game gets are byte-identical to the build before.
* A colour texture, one with see-through parts, a DXT1 one, a HUD icon and a menu frame in pieces, all seen in the game,
  and gone with the mod off.
* Two mods in one package both show; for the same texture the later one wins. One of them was a `.zip`.
* Subtitles changed while the game ran; menu and prompt texts.
* A cut-off `.zip`, one with damaged data, one with a false file list, pictures that aren't PNGs and a broken `mod.toml`:
  each is left out with a line in the log, and the game starts.

Not checked: Windows, online play with different mods, other languages than English.

## 4. The Mod Kit

`tools/mod_kit/` is the subtitle editor grown into one program for a whole mod. Its Subtitles tab still is
`tools/subtitle_editor/`; `mod_kit --port_subtitles` opens it on the port's own lines, as before.

* It compiles the game's own files for reading and replacing pictures, reading `.zip` files and laying out subtitles, so
  what it shows and checks is what the game does.
* All packages are read once (about a second from a fast drive) and listed in `cache/mod_kit/disc.txt`. Of the texture
  pictures, about 1,200 are different.
* A mod is edited in `user/mods/`, where the game reads it. **Try in Game** starts the game with `--mods_only=<id>`.
* A subtitle line made equal to the port's again leaves the mod's file, and a file with nothing left in it goes.
* Export compares each picture with the original pixel by pixel; an unchanged copy stays out.
* The downloads carry it in `source/modkit/`, which every update replaces as a whole. It's built by its own jobs: if one
  fails, the download goes out without the kit.

Checked: a mod made from nothing in the kit (two textures, two texts, two cartoons' lines), started from the kit, then
exported and installed as a `.zip` in a clean copy, with the same result in the game. The Linux build runs on systems
from 2022 on (glibc 2.35).

Not checked: the Windows build of the kit.

## 5. 3D models

`models/<name>.glb` replaces a mesh. The fields of the game's meshes are in the head of `src/mods/game_models.h`.

* **DXT pictures are stored bottom row first**, PNG and TGA aren't. The first version of texture mods didn't know this
  and put DXT textures in upside down; found by replacing one with an exact copy of itself.
* **The space is left-handed.** Models look towards -Z with their left hand at +X; glTF's look towards +Z. One axis
  changes sign and every triangle turns round.
* **Bones**: four a point, the most important in the *last* byte; three weights, the fourth is what's left.
* **Own proportions.** The game's joints carry places as well as turns, so another body is pulled into the original's.
  Where the port moves the points itself (findings/57), each joint gets the model's bone length, turned the way the
  animation turns it. In cutscenes the upper joints also carry where the character stands in the scene; only the part
  within a step's length is scaled.
* **Faces by bones.** Crash and Coco have a jaw and two brow joints. For a model with drawn faces, the original's chin and
  brow ends are followed through the animation, seen from the head: how far the mouth is open, how high the brows are, how
  they tilt. The drawn face nearest to these three numbers is shown (`src/mods/model_bones.h`).
* **Faces by shapes.** Of all characters only Aku Aku has stored shapes (chunk `0x121305`): twenty lists of points and how
  far each moves: a frown, a smile, talking mouths, lids, brows, squash and stretch. On another model the point numbers
  mean nothing, and it came out covered in spikes. They're replaced by the model's own shape keys of the same names.

Checked in play and in a cutscene with three replaced characters. Without mods, the patched files are the same as before
and 9.5 million moved points were compared with the original code: no difference.

Not checked: a replaced second player, Windows.

## 6. Open

* Scripts: the game's program contains Lua's compiler (its error messages are there), so mods in plain text look
  possible. Not tried.
* Larger textures than the original's: the console's 512 MB are shared with everything else (findings/71).
