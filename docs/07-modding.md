# Making and using mods

> Early version. Mods can change **textures**, **3D models**, **subtitles** and **text**. A Mods screen in the game, sounds
> and scripts come later.

## Using a mod

Put the mod's `.zip` (or its folder) into `user/mods/` in the game's folder and start the game. There's nothing to
unpack over the game, and updates never touch that folder.

The game writes `user/mods/mods.toml`, the list of your mods:

```toml
[[mod]]
id = 'red-crates'
on = true
```

* `on = false` switches a mod off.
* The order matters: where two mods change the same thing, the **later** one wins.
* `--mods=false` starts the game once without any mods.

Changes to the list count from the next start. If a mod doesn't work, the session's log (`user/logs/`) says why in the
lines starting with `Mods:`.

## Making a mod with the Mod Kit

The Mod Kit is a program that comes with the port. Open it with **Mod Kit** in the launcher (Windows: in *Mind over
Recomp*, on the page of your installed game). The game has to be set up first: the kit shows what's on your own disc.

1. Type a name and press **Make it**.
2. Change things:
   * **Textures**: pick one, then **Use a picture...** (any PNG), or **Edit a copy** to change the original in your
     picture program. You can also drop PNG files on the window; a file named like a texture replaces that one.
   * **Text**: every text of the game and the port, with search. Type yours next to the original.
   * **Subtitles**: every spoken line, with its sound. Cut, move and rewrite the lines, then **Save**.
3. **Try in Game** starts the game at your last save, with only this mod.
4. **Export** makes one `.zip` to share, in `user/mod-kit/exports`. It holds only what you changed and tells you what
   it left out, and why.

Pictures you replace or take out are kept in `user/mod-kit/replaced`.

## Making a mod by hand

A mod is a folder in `user/mods/`:

```
red-crates/
  mod.toml
  textures/
  models/
  subtitles/
  text/
```

Use only the folders you need. To share it, zip the folder. If a folder and a `.zip` have the same name, the folder is
used, so you can keep working next to your last export.

**mod.toml** (optional, every line too):

```toml
name = "Red Crates"
author = "You"
version = "1.0"
description = "All crates are red."
needs = "0.3.0"          # the oldest version of the port it works with
```

### Textures

`textures/<name>.png` replaces the texture of that name everywhere in the game: `sp_crateBounce.png` replaces
`sp_crateBounce.tga`. Capitals don't matter, and you can sort the files into sub-folders.

* Any size works. The picture is resized to the original's size, so keep its proportions.
* See-through parts only work where the original has them.
* Letters and button pictures (the game's fonts) can't be replaced this way.
* **The same name can stand for different pictures.** Every outfit of Crash has a `Crash_Player1.bmp`, for example. To
  replace one of them, add its picture id: `Crash_Player1@5246a578230db795.png` is only his normal look. The log prints
  the id of each texture a mod replaces; `--debug_mod_textures=true` prints them for every file.

### 3D models

`models/<name>.glb` replaces the 3D model of that name everywhere: `CrashShape.glb` is Crash. A `.glb` is one file with
the shape, its colours and its pictures; Blender writes it with *File > Export > glTF 2.0*.

* **Things without bones** (crates, signs): nothing else to do. Another size is brought to the original's.
* **Characters**: give the model a skeleton whose bones have the names of the game's (`Head`, `Shoulder_L`, `Elbow_L`,
  `Hip_L`...), in the pose of the original. It keeps its own arm and leg lengths, and the game's movements are fitted to
  them. Keep it about as tall as the original: cutscene cameras look where the original's head is.
* Without a skeleton, each point follows the nearest part of the original: fine for a changed copy of it.
* Several materials are fine. See-through parts only work where the original has them.

**Drawn faces.** If the model's face is a picture and not a shape, make one object per expression and name it
`<part> <expression>`: `face angry`, or eyes and mouth apart, `eyes worried`, `mouth open`. The game shows the one that
fits what the original character's face is doing. Expressions: `neutral`, `talk`, `open`, `shout`, `annoyed`, `angry`,
`worried`, `sad`, `surprised`, `shocked`, and `blink`. Use as many as you have; `neutral` should be one of them.

**Aku Aku** (`akuaku_geoShape`) is moved by shape keys: `smile`, `frown`, `wide`, `narrow`, `talk 1`, `talk 2`,
`angry brow left`, `angry brow right`, `worried brow left`, `worried brow right`, `squash`, `stretch`. Shape keys with
these names in your model are used; leave out what you don't need.

### Subtitles

`subtitles/<language>.tsv`, for example `en.tsv` or `pt-br.tsv`, in the same format as the files in
[`subtitles/`](../subtitles). Put in only the sounds you change, each with all of its lines. `speakers.tsv` (name
colours; a third column shows another name: `Coco`, tab, `#FF9BD0`, tab, `Noelle`) and `timing/<voice>.tsv` work too. While the game runs, a saved change in a mod *folder* shows within about a
second.

### Text

`text/<language>.po` (`en.po` for English, `pt_BR.po`, `fr.po`...), with only the texts you change:

```po
# The game's own text: the text bank and the string's number.
msgctxt "frontend"
msgid "32389"
msgstr "Start a New Adventure"

# The port's own text: the English words.
msgid "Extras"
msgstr "More"
```

`python3 tools/game_texts.py edit <language>` writes a list of the game's strings with their numbers, from your own disc.

## Sharing

Share only what you made or changed. Never put the game's original files into a mod.
