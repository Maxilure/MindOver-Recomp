# Credits

Everyone and everything that went into **Mind over Recomp**, with what each
contributed. The short version is in the [README](README.md#credits).

New contributors are added here by name, with what they did: code, reverse
engineering, testing, bug reports, corrections, art. See
[Contributing](README.md#contributing).

## People

### Maxilure: project lead

- Started the project, sets its direction and suggested many of its
  features (dual mode, the save library, four-player co-op, the launcher).
- Playtests the port on Linux and Windows and reports bugs.
- Drew the "3" and "4" marker pictures for players 3 and 4
  (`assets/markers/`), traced after the save-slot numbers of
  *Crash of the Titans*.

### Claude (Anthropic): AI assistant

- Wrote most of the code and the documentation (via Claude Code). This
  includes the recompilation fixes, SDK patches, native renderer, input,
  co-op, save system, launcher and debugging tools.
- Made the jack symbol over stunned titans (`assets/icons/jack.png`): a
  silhouette of Aku Aku's mask with its eye sockets and eyes, traced from a
  *Crash of the Titans* render (see References); Maxilure picked this version.
  Redrawn 2026-10-30 at a higher resolution, solid yellow (the community's
  pick), from a render of the same model.
- Did the reverse engineering written up in [docs/findings](docs/findings/).
  See [Development approach](README.md#development-approach): this work has
  not been reviewed by domain experts.

### Codex (OpenAI)

- Profiled particle updates and rendering on Wumpa Island, specialized the
  soft glow shader and optimized vertex stream advancement ([finding 14](docs/findings/14-native-water-particles.md)).

### YWZsaXRv: Windows setup script

- Contributed a script that installs the Windows build tools with winget
  ([#4](https://github.com/Maxilure/MindOver-Recomp/pull/4)); the Windows
  installer's tool installation (0.2.0) is based on it.

### zanettevini: Brazilian Portuguese, native code

- Translated the port's new 0.3.0 texts into Brazilian Portuguese
  (widescreen, resolutions, Cursor Fades, the message card, the installer)
  and corrected the month names
  ([#9](https://github.com/Maxilure/MindOver-Recomp/issues/9));
  the first translation in `languages/pt_BR.po` checked by a native speaker.
- Replaced the game's Xbox title-lifecycle calls (back to the dashboard, end
  the game, reboot) with native PC code that closes the program cleanly, with
  the help of Codex (OpenAI)
  ([#21](https://github.com/Maxilure/MindOver-Recomp/pull/21),
  [finding 58](docs/findings/58-native-title-lifecycle.md)).
- Replaced the game's Xbox controller calls (state, capabilities,
  vibration) with the port's own SDL controller code, with the help of Codex
  (OpenAI)
  ([#15](https://github.com/Maxilure/MindOver-Recomp/pull/15),
  [finding 38, section 8](docs/findings/38-keyboard-mouse-real-keybinds.md#8-port-owned-sdl-controller-backend)).
- Faster skinning, matrix maths, frustum test and zone fade on CPUs without
  the FMA instruction (an exact float multiply-add instead of the library's
  software `fma`), with the help of Claude (Anthropic)
  ([#42](https://github.com/Maxilure/MindOver-Recomp/issues/42),
  [finding 57, sections 12 and 19](docs/findings/57-main-thread-performance.md)).
- Subtitles (in progress), with the help of Claude (Anthropic): the research
  into what the game says and how a subtitle can follow it, the voice
  inventory tool (`tools/subtitles.py`), the voice trace
  (`--debug_subtitle_trace`), the first on-screen subtitles (`--subtitles`,
  `src/subtitles/`), the English lines of the story cartoons
  (`subtitles/en.tsv`) and the test runs on the real game
  ([finding 63](docs/findings/63-subtitles-research.md)).

### Bug reports

- **hesyourgamer** reported players 3 and 4 appearing on player 1's
  shoulders after a cutscene
  ([#2](https://github.com/Maxilure/MindOver-Recomp/issues/2)) and the speed
  cheat not blocking achievements
  ([#3](https://github.com/Maxilure/MindOver-Recomp/issues/3)).

## Art by others

### Nicolae "Xelu" Berbece (Those Awesome Guys): button prompt pictures

- **[Xelu's Free Controller & Key Prompts](https://thoseawesomeguys.com/prompts/)**,
  released into the public domain (**CC0**). The port draws them into the
  game's own button prompts and its Options screen
  (`src/input/prompt_icons.h`, [findings/37](docs/findings/37-keyboard-mouse-prompts.md)):
  - the keyboard and mouse keys, Light and Dark sets, with the
    blank keys and the circling arrow beside the Spin key;
  - the controller buttons of the Xbox Series, PlayStation 5, PlayStation 4
    and Switch sets (Options -> Controls -> Controller Icons).
- In `assets/prompts/` (one folder per set, unchanged PNGs; see its
  [README](assets/prompts/README.md)).

### Noto Sans Arabic and Baloo Bhaijaan 2: the Arabic letters

- **[Noto Sans Arabic](https://github.com/notofonts/arabic)**, Copyright 2022
  The Noto Project Authors: menus and longer texts.
- **[Baloo Bhaijaan 2](https://github.com/EkType/Baloo2)**, Copyright 2019 The
  Baloo 2 Project Authors: headlines.
- Licence: **SIL Open Font License 1.1** (both). The port draws their letters
  in the game's style (`tools/make_arabic_font.py`) into the pictures in
  `assets/fonts/arabic/`; those pictures stay under the same licence, whose
  text is beside them ([Noto](assets/fonts/arabic/OFL-NotoSansArabic.txt),
  [Baloo](assets/fonts/arabic/OFL-BalooBhaijaan2.txt)).

### Icons8: the installer's icon

- The **Support** icon (a violet wrench) by **[Icons8](https://icons8.com)**,
  from [iconsdb.com](https://www.iconsdb.com/violet-icons/support-icon.html):
  the icon of the Windows installer, *Mind over Recomp.exe*
  (`launcher/icon/installer.ico`, unchanged).
- Licence: **Creative Commons Attribution-NoDerivs 3.0** (CC BY-ND 3.0):
  used as it is, with this link to [icons8.com](https://icons8.com). See its
  [README](launcher/icon/README.md).

## Projects this port is built on

- **[ReXGlue](https://github.com/rexglue/rexglue-sdk)**: the static
  recompiler and runtime (kernel, fibers, GPU emulation, audio, input) that
  make the port possible. The port's fixes to it are in
  `patches/rexglue-sdk/`.
- **[Xenia](https://github.com/xenia-project/xenia)**: the Xbox 360 emulator
  that ReXGlue's runtime and GPU emulation build on.

### Libraries used directly by the port's own code

- **[SDL3](https://github.com/libsdl-org/SDL)**: windows, input and dialogs
  (game and launcher).
- **[Dear ImGui](https://github.com/ocornut/imgui)**: the in-game menus
  (controls, cheats) and the launcher.
- **[{fmt}](https://github.com/fmtlib/fmt)**: text formatting.
- **[toml++](https://github.com/marzer/tomlplusplus)**: settings and controls
  files.
- **[stb_image](https://github.com/nothings/stb)**: loading the marker and
  button prompt pictures.
- **[Vulkan Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator)**:
  GPU memory for the native renderer.
- **Vulkan** and **glslc** (Vulkan SDK): the native renderer and its
  shaders.

The SDK brings more libraries of its own. They are listed in
`thirdparty/rexglue-sdk`.

### Build tools in the Windows release

The Windows `.zip` brings the ReXGlue SDK ready-built (built by GitHub
Actions with the port's patches) and these tools, unchanged, each under its
own licence (`source/buildtools/LICENSES.txt`):
**[CMake](https://cmake.org)** (BSD 3-Clause),
**[Ninja](https://ninja-build.org)** (Apache 2.0),
**glslc** from **[shaderc](https://github.com/google/shaderc)** via
**[LunarG's Vulkan SDK](https://vulkan.lunarg.com)** (Apache 2.0) and
**[Python](https://www.python.org)**'s embeddable package (PSF License).

## The game

*Crash: Mind over Mutant* was made by **Radical Entertainment** and
published by **Sierra Entertainment** / **Activision** (2008). This port
contains none of the game's code or data: it is built on each player's
computer from their own disc. See the [Disclaimer](README.md#disclaimer).

## References

- The **Crash Bandicoot fan wiki**: names of places, enemies and titans used
  in the documentation.
- ***Crash of the Titans*** (Radical Entertainment, 2007): its save-slot
  numbers were the model for the player 3 and 4 markers, and a render of its
  Aku Aku mask model ([The Spriters Resource](https://models.spriters-resource.com/xbox_360/crashofthetitans/asset/305580/))
  was traced for the outline of the jack symbol.
