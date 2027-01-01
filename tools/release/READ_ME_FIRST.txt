Mind over Recomp -- version @VERSION@ (alpha)
=============================================

An unofficial, fan-made native PC port of the Xbox 360 game Crash: Mind
over Mutant, not affiliated with or endorsed by Activision or the game's
other owners. It does NOT contain the game: it is built on your computer
from YOUR OWN copy of the disc.
THIS IS AN ALPHA: an early test version. The game is playable, but expect
bugs, crashes and rough edges, and keep a copy of your saves
(user/saves). Many features are experimental and have been tested on only
a few computers.

How to start (Linux)
--------------------

1. Have your disc image ready: an .iso dumped from your own Xbox 360 disc
   of Crash: Mind over Mutant. Putting it in this folder saves a click.
   USA VERSION ONLY: the European (PAL) release is not supported.
   Keep this folder on a drive with ~15 GB free.

2. Double-click "Mind over Recomp" in this folder (or the .AppImage again).
   (If nothing happens: right-click it, Properties, allow it to run as a
   program. Or start it from a terminal.)

3. The launcher opens on "Setup". Press "Set up everything", pick your
   .iso and let it work. The first time takes a while (often 20-60
   minutes): it builds the game on your computer. Everything it needs for
   that is included, there is nothing to install.
   Needs a system from 2022 or newer (for example SteamOS 3, Ubuntu 22.04,
   Debian 12, Fedora 36) with a graphics driver that has Vulkan.

4. Press Play. The launcher also puts itself in your applications menu.

What's in this folder
---------------------

  Mind over Recomp         the launcher: play, settings, setup, updates
  user/                    YOUR files: saves, settings, controls, photos,
                           and mods (user/mods; make your own with the Mod
                           Kit button in the launcher)
  game/                    the game's files from your disc (made by Setup)
  program/                 the built game (made by Setup)
  source/                  the port's code and build files (you can ignore it)

Updates: the launcher tells you when a new version is out; updating keeps
your saves and settings (user/) and only rebuilds what changed.

Something went wrong? See Troubleshooting:
  https://github.com/Maxilure/MindOver-Recomp/blob/main/docs/06-troubleshooting.md
Found a bug? Report it here (pick "Bug report", attach your log from user/logs):
  https://github.com/Maxilure/MindOver-Recomp/issues/new/choose

Project page: https://github.com/Maxilure/MindOver-Recomp
