# =============================================================================
# Crash: Mind over Mutant -- native PC port
# =============================================================================
#
# What gets built into the `crash_mom` executable:
#
#   generated/default/*.cpp  the game's PowerPC code, translated to C++ by
#                            `rexglue codegen` (see crash_mom_manifest.toml)
#   ReXGlue runtime          Xbox 360 kernel, memory, file system, GPU,
#                            audio and input (found via find_package, see
#                            docs/01-building.md for how the SDK is installed)
#   src/*                    OUR code: app setup, hooks, fixes, enhancements
#
# All the SDK plumbing (finding the SDK, the codegen step, compile flags
# for the generated code) lives in generated/rexglue.cmake. That file is
# owned by ReXGlue: regenerate it with `rexglue migrate`, don't edit it.
# =============================================================================

cmake_minimum_required(VERSION 3.25)
project(crash_mom LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(generated/rexglue.cmake)

# Our own source files. Add new hook / fix / feature files here.
set(CRASHMOM_SOURCES
    src/main.cpp          # entry point: hands control to ReXGlue's app framework
    src/debug_frame_capture.cpp  # --debug_capture_dir: periodic screenshots for debugging
    src/debug_input_script.cpp   # --debug_input_script: scripted button presses for test runs
    src/input_record.cpp         # every controller state the game reads -> <log>-inputs.txt; replay
    src/debug_console.cpp        # --debug_console: a socket that answers questions about the running game
    src/game_folder.cpp          # saves / settings / controls inside the game folder (user/)
    src/settings_list.cpp        # --list_settings: every setting written out for the launcher
    src/app_restart.cpp          # Options -> "Restart Now": the game closes and starts again
    src/language/language.cpp    # text and voice language from the settings (findings/49)
    src/language/arabic.cpp      # Arabic: joined letter shapes, reading order inside a line
    src/language/arabic_rules.cpp  # its pure rules (shared with the Mod Kit)
    src/ui/mirror.cpp            # menus laid out right to left (Arabic)
    src/language/texts.cpp       # the port's own texts in the player's language (languages/*.po)
    src/language/game_text_banks.cpp  # the game's own text banks (achievements, save messages)
    src/crash_report.cpp         # a crash writes its named call stack into the log + crash-*.txt
    src/ui/crash_window.cpp      # after a crash: "The game has crashed" window, packs a report .zip
    src/debug/host_symbols.cpp   # host code address -> function name / original PowerPC instruction
    src/debug/guest_stack.cpp    # the game's call stack (PowerPC back chain), read fault-safely
    src/debug/slow_load_sampler.cpp  # a crawling title load: sample the main thread, log where it is
    src/debug/write_watchpoints.cpp  # debug console `who`: which code writes a memory range
    src/debug/xbox_calls.cpp     # the Xbox calls meter: which Xbox services the game calls (Linux)
    src/debug/tree_probe.cpp     # research: force a fight tree state (console `tree`)
    src/debug/objective_list.cpp # console `objectives`: the level scripts and the step each stands at
    src/debug/use_trace.cpp      # log line: why a press of B near a usable thing did nothing
    src/debug/memory_survey.cpp  # console `memory` + "Memory:" log: the game's heaps, guest physical memory
    src/system/game_memory.cpp   # the game's main heap in virtual memory (native) + refused allocations named
    src/system/guest_pool.cpp    # the port's own memory pool in guest virtual memory (full heaps grow into it)
    src/build_version.cpp        # which build this is: version, commit (cmake/build_version.cmake)
    src/version_overlay.cpp      # the version and the PC in the bottom right corner
    src/session_log.cpp          # every log: version/system header, event logs on, old logs cleaned
    src/frame_rate.cpp           # --fps_cap=60: lifts the game's 30 fps pacing; --debug_log_fps lows
    src/fixed_step.cpp           # --fixed_step=N / console `clock`: every frame exactly 1/N s (exact replays)
    src/audio_trace.cpp          # --debug_audio_trace: logs every sound the game asks for, by name
    src/debug/sound_stop_trace.cpp  # --debug_sound_stop_trace: who starts / stops each sound
    src/debug/performance_report.cpp  # how fast, what held it back, where: the log + <log name>-performance.txt
    src/world/far_objects.cpp    # objects too small to see aren't drawn (picture + the water's mirror image)
    src/world/wall_climb.cpp     # climbing walls at every frame rate
    src/world/door_arrivals.cpp  # a door doesn't send you back the moment you arrive
    src/players/fight_walls.cpp  # nobody leaves a fight by turning into a mask
    src/world/load_slices.cpp    # the next area loads in slices that fit the frame rate
    src/precise_sleep.cpp        # sleeping until a moment, exactly (Windows' own sleep is coarse)
    src/debug/pc_load.cpp        # how busy this PC is; whose code the main thread is in (both systems)
    src/debug/name_keys.cpp      # the game's 64-bit name keys back to names, objects by place
    src/debug/hang_watch.cpp   # the main loop stands still: the game's call stack in the log (both systems)
    src/debug/ghost_watch.cpp  # who shows a not-joined player's hidden Crash (players 3-4 on shoulders)
    src/debug/damage_trace.cpp  # --debug_damage_trace: why a hit broke (or did not break) an object
    src/subtitles/voice_trace.cpp  # --debug_subtitle_trace: when each voice line really plays (findings/63)
    src/subtitles/layout.cpp     # a spoken line laid out in rows (and pages)
    src/subtitles/subtitles.cpp  # --subtitles: the spoken lines as text over the picture (findings/63)
    src/audio/sound_out.cpp      # the game's mixed 5.1 sound played by our own SDL output (findings/54)
    src/audio/xma_native.cpp     # the game's XMA sounds unpacked by our own decoder, no emulated chip (findings/54)
    src/audio/xma_stream.cpp     # the decoder core: XMA2 blocks -> 16-bit PCM per stream (FFmpeg frame decoder)
    src/system/console_settings.cpp  # the console's TV mode / video flags / dashboard version answered by the port
    src/system/graphics_driver.cpp   # the graphics driver's simple questions (TV mode, gamma, scaler, EDRAM) answered by the port
    src/system/vblank.cpp            # the virtual TV's 60 Hz vertical blank, ticked by the port (graphics driver step 2)
    src/system/display_swap.cpp      # the graphics driver's swap + D3D's gamma ramp read by the port (graphics driver step 3)
    src/system/command_ring.cpp      # the GPU command ring read by the port (graphics driver step 4, launch setting)
    src/system/system_messages.cpp   # XMsg*: dashboard music player + rich presence answered by the port
    src/system/system_popups.cpp     # last pop-ups (notification position, disc error box) + WSAStartup answered by the port
    src/world/zone_lists.cpp     # every character in an area drawn: the zones' 32-character lists grow
    src/world/test_course.cpp    # dev: an invisible test course (ramps, stairs) for frame-rate probes (findings/69)
    src/world/tilting_platforms.cpp  # tilting / rolling platforms react alike above 60 fps (findings/69 s.10)
    src/world/breakable_hooks.cpp  # the only overrides of Breakable sub_82195AE0 / sub_821959F0; features listen
    src/world/trigger_volume_hooks.cpp  # the only override of CRequirementTriggerVolume sub_822A6188; features listen
    src/ground_physics.cpp       # above 30 fps: keeps characters on bumpy ground; --debug_ground_trace
    src/png_writer.cpp           # tiny dependency-free PNG writer (F10 photos)
    src/guest_memory.cpp         # guest_memory::Readable: committed pages only (issue #25)
    src/overlay_banner.cpp       # the short on-screen message when F9 / F8 switch pictures
    src/achievements/achievements_screen.cpp  # the Achievements screen: main / pause menu items, the pause decision
    src/ui/menu_pictures.cpp     # pictures of our own as the menu pages' sprites (palette TGA)
    src/ui/level_up_screen.cpp   # the level-up screen reworked: upgrade + progress cards
    src/achievements/achievements.cpp  # the Xbox 360 achievements: our own record + the notification (findings/51)
    src/ui/quit_game.cpp         # main menu "Quit Game": the game's own question, then the game closes
    src/native/quit_launch.cpp   # PC implementations of Xbox title-lifecycle imports (findings/58)
    src/ui/main_menu_extras.cpp  # main menu "Extras": Players and Credits as a second set of items
    src/ui/window_mode.cpp       # Window Mode (windowed / borderless / fullscreen) + Monitor rows (Options -> Display)
    src/fps_overlay.cpp          # our own frame-rate counter over the picture, game font (Options -> Display)
    src/input/bindings.cpp       # keyboard + mouse: the actions, their keys, controls.toml
    src/input/keyboard_mouse.cpp # keyboard + mouse -> a virtual 360 controller (Spin = stick circles)
    src/input/players.cpp        # which device plays as which player (local co-op)
    src/input/key_events.cpp     # input map events worked out again on our own values (findings/62)
    src/input/native_controllers.cpp  # SDL gamepad polling and vibration
    src/input/controls_menu.cpp  # F6: the Controls menu (rebind keys, players)
    src/input/prompt_icons.cpp   # key / mouse pictures in the game's button prompts (Xelu's CC0 prompts)
    src/input/name_typing.cpp       # typing a name on the keyboard, the mouse on the on-screen keys
    src/input/title_any_button.cpp  # the title screen starts on any button ("Press Any Button")
    src/input/movie_skip.cpp  # any button brings up a movie's "Skip" prompt in a level
    src/input/background_input.cpp  # controllers while the window is not focused; else pause on focus loss
    src/input/mouse_menus.cpp    # the mouse in the game's menus: hover selects, click chooses, right click = back
    src/input/mouse_screens.cpp  # the mouse on Crash's house's picture screens (TV, comic, tiki face, chest)
    src/input/mouse_minigame.cpp  # the mouse on the minigame level picker (CMiniGameScreenAction)
    src/ui/credits_scroll.cpp    # the credits scroll back and forth (wheel, up / down)
    src/input/mouse_reticle.cpp  # a masked keyboard player aims the reticle with the mouse
    src/saves/pc_save_drive.cpp  # the saves as plain PC files: Radical's save drive, natively
    src/saves/save_files.cpp     # the save files on disk: find, rename, set aside ("delete")
    src/saves/save_library.cpp   # any number of saves in one scrolling list, rename / delete
    src/saves/rename_screen.cpp  # X on a save: a rename screen of its own in the front end (menus + in game)
    src/saves/save_screen_waits.cpp  # no Xbox minimum times on the save screens, PC wording
    src/saves/quick_load.cpp     # --load_save: start straight into a save (no intros, title, menus)
    src/players/more_players.cpp  # room for 4 players in the co-op tables, --local_players (findings/26)
    src/players/more_players_hud.cpp  # players 3-4's HUD in the bottom corners (findings/26)
    src/players/more_players_frontend.cpp  # players 3-4's combo meters, lock-on arrows, counter prompts, reticles
    src/players/reticle_idle.cpp  # a mask's aiming reticle shows only while its player aims
    src/players/more_players_loading.cpp  # players 3-4's paw prints on the loading screen (findings/26)
    src/players/marker_names.cpp  # online: names over the players' heads (findings/72)
    src/players/more_players_markers.cpp  # players 3-4's own marker pictures (findings/26)
    src/gameplay/game_mods.cpp   # Options -> Gameplay: friendly fire, combos on a partner's hit, simple spinning
    src/gameplay/talk_skip.cpp   # "Skip" for conversations with villagers (findings/74)
    src/gameplay/camera_shake.cpp  # Options -> Accessibility: how much the camera shakes (findings/66)
    src/gameplay/reduce_motion.cpp  # Options -> Accessibility: Reduce Motion (findings/67)
    src/game_bugs/speech_waits.cpp  # bugs of the original game: a hint line cut off by the next (findings/61 s.2)
    src/game_bugs/held_props.cpp  # bugs of the original game: a held prop swings out of the hand (findings/61 s.3)
    src/game_bugs/spike_jack_sound.cpp  # bugs of the original game: Spike's double jacking sound (findings/61)
    src/game_bugs/breakable_protection.cpp  # bugs of the original game: "super Crash" (titan-only objects open after their area wakes up)
    src/game_bugs/state_prop_bounds.cpp  # bugs of the original game: a frozen pool left invisible (stale bounds, findings/70 s.16)
    src/game_bugs/glass_depth_pass.cpp  # bugs of the original game: glass helmets drawn clean on every character (findings/61 s.5)
    src/game_bugs/buried_pickups.cpp  # bugs of the original game: buried mojo picked up through the floor
    src/game_bugs/mojo_glow.cpp  # bugs of the original game: buried mojo orbs blinked pale (shared material set-up skipped, findings/61 s.4)
    src/cheats/cheats.cpp        # F5 cheats for testing: level ups, mojo, god mode, speed, freeze, HUD
    src/cheats/spawn.cpp         # the cheat menu's Spawn section: titans (knocked out or not), enemies, pickups
    src/cheats/free_camera.cpp   # the cheat menu's free camera (fly the view with keys + mouse)
    src/cheats/cheat_menu.cpp    # F5: the Cheats menu
    src/players/free_look.cpp    # the free camera: a player turns their own view (right stick / mouse)
    src/players/coop_camera.cpp  # the co-op camera: frames every player (camera rework)
    src/players/split_screen.cpp  # split screen (prototype): the world drawn once per player
    src/players/menu_input.cpp  # which player's controller a menu listens to (findings/26)
    src/net/udp_transport.cpp   # online co-op: pluggable IPv4 UDP transport with reliable ACKs
    src/net/steam_api.cpp       # online co-op: Steam loaded at run time (friends, messages; no SDK in the repo)
    src/net/steam_transport.cpp # online co-op: Steam transport + the host's UDP-and-Steam transport
    src/net/state_sync.cpp      # online co-op: host-authoritative state synchronization (Phase 1)
    src/net/lobby.cpp           # online S2: the lobby's facts (names, Ready, ping, kicks)
    src/net/online_menu.cpp     # online S2: main menu Play Online (Host / Join / Start), status line
    src/net/session_start.cpp   # online S2: the host starts the game, its save goes to every guest
    src/net/leave_session.cpp   # online: a guest whose host is gone goes back to the main menu (S1)
    src/net/copy_facing.cpp   # a copy turned as its owner faces it, mirrored bodies kept mirrored
    src/net/action_sync.cpp   # online players by actions (fight-tree states), not buttons
    src/net/aim_sync.cpp      # online mask aiming: the owner's world aim segment
    src/net/mask_sync.cpp     # online masks: the owner announces mask / on foot, copies follow
    src/net/talk_sync.cpp # online: a villager talk holds only the talker (talk_sync.h)
    src/net/cutscene_sync.cpp # online: a cutscene / movie skips once every player voted (cutscene_sync.h)
    src/net/achievement_sync.cpp # online: an earned achievement is shared, each record stays local (achievement_sync.h)
    src/net/titan_sync.cpp    # online titans: the owner announces ridden + pocketed, copies follow
    src/net/world_sync.cpp      # online co-op: host-authoritative enemies, titans & combat (Phase 2)
    src/net/loading_sync.cpp   # one loading screen for everyone online
    src/net/progress_sync.cpp    # online: collected items, story flags, missions = everybody's
    src/net/objective_sync.cpp   # level scripts: the host's decide, the guests' follow
    src/net/wave_sync.cpp        # native objective enemy spawn outcomes
    src/net/platform_sync.cpp    # balancing platforms: one tilt, the host's
    src/net/villager_marks.cpp   # the "!" over a villager: sent until it is there
    src/net/pause_quiet.cpp      # online: this PC's pause is silent while its world goes on
    src/net/hit_sync.cpp         # one player's punch on another: on every screen, once
    src/net/trigger_sync.cpp     # which story spots a guest's player stands in
    src/net/orb_sync.cpp         # mojo and health: one roll per drop, a pickup names its orb
    src/net/enemy_input.cpp     # online co-op: guests' enemies driven by the host's AI inputs (puppets)
    src/net/session_sync.cpp    # online co-op: non-pausing menus, pickups, saves, areas & pocketed titans
    src/players/outfits.cpp     # every player picks an outfit at the chest (findings/46)
    src/players/players_setup.cpp  # the Players screen's rules: who plays with which device
    src/players/outfit_rows.cpp  # the outfit chest: character, look and fur colour in three rows
    src/players/spin_colours.cpp  # coloured Crashes spin in their colour (findings/46 s.4)
    src/players/victory_scenes.cpp  # players 3-4 in the victory scenes, all in view (findings/26 s.39)
    src/players/dummy_players.cpp  # dummy controllers for co-op tests: follow / copy a player, buttons
    src/players/dummy_menu.cpp     # the Dummy Players window (F1 Tools): how many, modes, buttons, stick pad
    src/players/who_plays.cpp    # no profiles: who plays = which controllers play (the game's sign-in, PC version)
    src/players/more_players_tutorials.cpp  # Pause -> Tutorials shows players 3-4's own titan (findings/26 s.72)
    src/players/pause_drop_out.cpp  # Back in the pause menu drops that player out (no Drop Out item)
    src/players/lost_controller.cpp  # a player's controller is gone: pause + message anyone answers (findings/26)
    src/data/rcf_archive.cpp     # reads the disc's .rcf archives (the Mod Kit too)
    src/data/data_patcher.cpp    # changed copies of game data files, built from the player's disc at run time
    src/mods/mods.cpp            # the player's mods (user/mods): the list, their files, folder or .zip
    src/mods/zip_reader.cpp      # reads files out of a .zip, into memory
    src/mods/game_pictures.cpp   # the game's textures: reading one, putting another in (the Mod Kit too)
    src/mods/game_models.cpp     # the game's 3D models: reading one, putting a .glb in (the Mod Kit too)
    src/mods/model_bones.cpp     # a mod's character keeps its own proportions in the game's animations
    src/mods/model_mods.cpp      # a mod's models in place of the game's, by name
    src/mods/texture_mods.cpp    # a mod's pictures in place of the game's textures, by name
    src/ui/scrooby.cpp           # helpers to drive the game's own menu library (find / set texts, menus)
    src/ui/game_font.cpp         # the game's own font read from the disc data, for text we draw ourselves
    src/ui/wii_cursor.cpp        # the Wii-style gameplay cursor (a bubble on the mouse pointer, crosshair mode)
    src/ui/tools_menu.cpp        # the Tools menu (F1): every tool that had its own F key, as buttons
    src/ui/font_letters.cpp      # Ã ã composed into the game font (its glyphs for them are empty)
    src/ui/imgui_fonts.cpp       # Cyrillic / Latin Extended letters merged into the ImGui font (translated tools)
    src/ui/marquee.cpp           # scrolling text: a menu text too long for its box scrolls through it
    src/ui/hud_scale.cpp         # HUD size: each HUD part drawn smaller toward its own screen corner (findings/53)
    src/ui/slide_fade.cpp        # widescreen: sliding menus fade with the distance (no pop at the side)
    src/ui/menu_frame_wide.cpp   # widescreen: the main menu frame + cyan backdrop reach the wide edges
    src/ui/hud_hide.cpp          # hide the whole HUD (F2, not a cheat; or the Cheats menu): skipped at each piece's draw
    src/ui/voodoo_card.cpp       # the voodoo doll turning on the message card (game messages on the achievement card)
    src/options/options_page.cpp      # the Options screen's page, rebuilt in the in-game menus package
    src/options/options_settings.cpp  # what the Options screen offers: tabs, rows, live changes, saving
    src/options/global_options.cpp    # volumes + Invert Axis from settings.toml, not from each save file
    src/options/options_menu.cpp      # Pause -> Options: tabs, rows, values (hooks on the game's menu driver)
    src/effects/post_effects.cpp # depth of field strength + motion blur settings
    src/data/fight_tree.cpp      # fight trees (.bfig): new nodes, C++ decisions for new front end states
    src/pddi/intercept.cpp       # wraps every call into the game's renderer (PDDI) + D3D
    src/pddi/trace.cpp           # --debug_pddi_trace_dir: log every renderer call of chosen frames
    src/native/native_renderer.cpp  # our Vulkan renderer (F9: emulated <-> native picture)
    src/native/line_picture.cpp     # a line of Arabic drawn as one picture (no splits between letters)
    src/native/guest_picture.cpp    # the port's own pictures as game textures (own draws)
    src/native/recorder.cpp         # shadow mode: turns the game's renderer calls into a frame list
    src/native/d3d_draw_skip.cpp  # Native Only: the game's D3D draws build no GPU commands (findings/59 s.4)
    src/native/camera_motion.cpp    # the camera's movement between frames, for the motion blur option
    src/native/texture_cache.cpp    # the game's textures -> Vulkan images (untile, byte swap)
    src/native/gpu_profiler.cpp     # GPU time per kind of draw (Vulkan timestamps; log line + console `gpu`)
    src/native/pipelines_ahead.cpp  # the driver's programs made before a draw needs them (findings/57 s.21)
    src/native/frame_plan.cpp       # the whole frame looked at first: only the copies and draws that show (findings/73)
    src/native/gpu_frame_listing.cpp # console `gpu frame`: one frame command by command (time, cover, readers)
    src/native/write_watch.cpp      # page write tracking: textures re-hashed only when written
    src/native/seen_scenery.cpp     # rays against the meshes that are drawn (the free camera: scenery without collision)
    src/native/buffer_cache.cpp     # the game's vertex/index buffers -> Vulkan buffers (uploaded once)
    src/native/widescreen.cpp       # widescreen: a picture as wide as the window (more to see at the sides)
    src/native/render_targets.cpp   # the game's render targets (surfaces) + resolves -> Vulkan images
    src/native/ab_capture.cpp       # F10 photos + debug: the same frame from both renderers
    src/native/translucent_sort.cpp # see-through objects: a draw order that does not flicker
    src/decomp/memory_copy.cpp # the game's memcpy (sub_8245C1A0) as a host copy when the buffers don't overlap (findings/60)
    src/decomp/simple_setup.cpp # the simple material's draw set-up (sub_82441EA8) as C++ (findings/60 s.10), bit-identical
    src/decomp/light_constants.cpp # the renderer's tint and light writer (sub_8242FF88) as C++ (findings/60 s.12), bit-identical
    src/decomp/vertex_streams.cpp # the prim stream's pos/normal/binormal/tangent/uv writer (sub_82439A48) as C++ (findings/60 s.13), bit-identical
    src/decomp/frustum_test.cpp # the visibility code's box-against-planes test (sub_822ED0C8 + sub_82426498) as C++ (findings/60 s.14), bit-identical
    src/decomp/zone_fade.cpp # the per-frame fade of a zone's objects by distance (sub_822F4268) as C++ (findings/60 s.15), bit-identical
    src/decomp/shadow_volume.cpp # a stencil shadow volume's caps (sub_82393120) and sides (sub_823936B0) as C++ (findings/60 s.16-17), bit-identical
    src/decomp/matrices.cpp # Radical's matrix helpers + the renderer's UpdateTransforms as C++ (findings/60), bit-identical
    src/decomp/skinning.cpp # characters' CPU skinning (sub_823ED688) as C++: same results, no maths-library calls
    src/native/native_window.cpp    # F8 / --native_window: a 2nd window with the native picture
    src/native/spotter.cpp          # loud log banners when a hunted material (bump) shows up
    src/native/scan.cpp             # with --trace: the first time a gap shows up, record the frame
)

if(WIN32)
    add_executable(crash_mom WIN32 ${CRASHMOM_SOURCES})
else()
    add_executable(crash_mom ${CRASHMOM_SOURCES})
endif()

# Links the generated code + runtime, adds the codegen dependency.
rexglue_setup_target(crash_mom)

# -----------------------------------------------------------------------------
# The Xbox calls meter (src/debug/xbox_calls.h), Linux only
# -----------------------------------------------------------------------------
# Every Xbox service the game imports is a C function __imp__<Name> in the
# SDK's runtime library, called directly by the generated code. The linker's
# --wrap=<symbol> sends those calls to __wrap_<symbol> instead (the original
# stays reachable as __real_<symbol>). Here we read the import names from the
# generated function table (lines "{ 0x824BB9BC, __imp__XamShowSigninUI },"),
# write one counting wrapper per name into <build>/xbox_calls_wraps.cpp and
# add one --wrap per name. Configure re-runs when the table changes (a new
# codegen). Windows' linker has no --wrap: no meter there.
set(_xbox_table ${CMAKE_CURRENT_SOURCE_DIR}/generated/default/crash_mom_init.cpp)
# (Not for the compile check, below: "configure depends on a generated file"
# would make its build run the recompiler, and touch the real build's files.)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND EXISTS ${_xbox_table} AND NOT CRASHMOM_COMPILE_CHECK)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_xbox_table})
    file(STRINGS ${_xbox_table} _xbox_lines REGEX "__imp__[A-Za-z0-9_]+ }")
    set(_xbox_names)
    foreach(_line ${_xbox_lines})
        string(REGEX MATCH "__imp__[A-Za-z0-9_]+" _name "${_line}")
        list(APPEND _xbox_names ${_name})
    endforeach()
    list(REMOVE_DUPLICATES _xbox_names)
    list(SORT _xbox_names)
    set(_wraps "// GENERATED by CMakeLists.txt (the Xbox calls meter, src/debug/xbox_calls.h). Do not edit.\n")
    string(APPEND _wraps "#include <cstdint>\n#include <rex/ppc/context.h>\n#include \"debug/xbox_calls.h\"\n")
    set(_table "static const char* const kNames[] = {\n")
    set(_index 0)
    foreach(_name ${_xbox_names})
        string(REPLACE "__imp__" "" _short ${_name})
        string(APPEND _wraps
            "extern \"C\" void __real_${_name}(PPCContext&, uint8_t*);\n"
            "extern \"C\" void __wrap_${_name}(PPCContext& ctx, uint8_t* base) {\n"
            "  xbox_calls::Hit(${_index}, uint32_t(ctx.lr));\n"
            "  __real_${_name}(ctx, base);\n}\n")
        string(APPEND _table "  \"${_short}\",\n")
        target_link_options(crash_mom PRIVATE "LINKER:--wrap=${_name}")
        math(EXPR _index "${_index} + 1")
    endforeach()
    string(APPEND _table "};\n")
    string(APPEND _wraps "${_table}"
        "static const bool kRegistered = (xbox_calls::SetNames(kNames, ${_index}), true);\n")
    # file(CONFIGURE)-style "only when changed": keeps the build from relinking for nothing.
    set(_wraps_file ${CMAKE_CURRENT_BINARY_DIR}/xbox_calls_wraps.cpp)
    set(_old "")
    if(EXISTS ${_wraps_file})
        file(READ ${_wraps_file} _old)
    endif()
    if(NOT _old STREQUAL _wraps)
        file(WRITE ${_wraps_file} "${_wraps}")
    endif()
    target_sources(crash_mom PRIVATE ${_wraps_file})
    message(STATUS "Xbox calls meter: ${_index} imports wrapped")
endif()

# The source tree's path, for game_folder.cpp: a build run from inside the
# source tree keeps the player's files in <repo>/user/ (gitignored), so wiping
# out/ never deletes saves. Installed builds use <folder>/program -> <folder>.
target_compile_definitions(crash_mom PRIVATE CRASHMOM_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")

# NO SDK PERF COUNTERS IN THE GAME'S CODE (2026-11-09, findings/57). The SDK
# turns them on for every build that isn't "Release" (REXGLUE_ENABLE_PERF_
# COUNTERS from the rexglue target), and players build RelWithDebInfo. Then
# EVERY indirect call in the recompiled game (each virtual function call:
# REX_CALL_INDIRECT_FUNC in generated/default/crash_mom_pch.h) did an atomic
# add through a call into the SDK library: ~1.4% of the main thread in a
# profile, for a counter nothing reads. Undefined here for our target only
# (-U comes after the interface's -D on the command line). The only SDK
# header whose LAYOUT depends on it is ui/overlay/debug_overlay.h
# (DebugOverlayDialog), which our code never includes; keep it that way.
# The recompiled code is its own target (crash_mom_recomp, an OBJECT library
# made by rexglue_setup_target): it needs the switch too, it's where the
# indirect calls are.
if(MSVC OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    set(_no_perf_counters /UREXGLUE_ENABLE_PERF_COUNTERS)
else()
    set(_no_perf_counters -UREXGLUE_ENABLE_PERF_COUNTERS)
endif()
foreach(_target crash_mom crash_mom_recomp)
    if(TARGET ${_target})
        target_compile_options(${_target} PRIVATE ${_no_perf_counters})
    endif()
endforeach()

# THE SMALL CODE MODEL (2026-12-09, docs/findings/57 s.17). On Linux x86-64
# the SDK compiles everything with -mcmodel=large "for very large recompiled
# executables (35MB+)": then EVERY call and every global access is a 64-bit
# absolute address loaded into a register (movabs) and an indirect call /
# load through it. The small model's limit is 2 GB of code + static data;
# this game's whole exe has ~23 MB of code and ~2 MB of static data, and the
# Windows build (MSVC ABI) has always used the small model. If a future
# image ever outgrew it, the LINKER would refuse (relocation overflow), it
# couldn't break silently. Ours + the recompiled code only (the SDK's own
# libraries are shared objects, built by its own settings); the flag comes
# after the SDK's -mcmodel=large on the command line, so it wins.
# CRASHMOM_SMALL_CODE_MODEL=OFF = the SDK's large model, as before.
option(CRASHMOM_SMALL_CODE_MODEL "Build the game and the recompiled code with -mcmodel=small" ON)
if(CRASHMOM_SMALL_CODE_MODEL AND UNIX AND NOT APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    foreach(_target crash_mom crash_mom_recomp)
        if(TARGET ${_target})
            target_compile_options(${_target} PRIVATE -mcmodel=small)
        endif()
    endforeach()
endif()
# EXCEPT rex_app.cpp: the SDK ships ReXApp's source (share/rexglue/rex_app.cpp)
# and rexglue_setup_target compiles it INTO OUR EXE, and it does
# make_unique<DebugOverlayDialog>. With the switch undefined there, the object
# was allocated in the SMALL layout while the SDK library's OnDraw (built with
# the counters) wrote the big one: frame_time_history_ past the end = a heap
# overflow. Found 2026-11-12 from a player's crash report: Tools -> "Debug
# overlay" crashed at once in DebugOverlayDialog::OnDraw (debug_overlay.cpp:48,
# a WRITE). Same rule as the SDK's own (on for every config but Release).
# Source-level options come after the target's on the command line, so this
# -D undoes the -U for that one file.
if(TARGET crash_mom AND DEFINED REXGLUE_SHARE_DIR)
    set_source_files_properties("${REXGLUE_SHARE_DIR}/rex_app.cpp"
        TARGET_DIRECTORY crash_mom
        PROPERTIES COMPILE_OPTIONS "$<$<NOT:$<CONFIG:Release>>:-DREXGLUE_ENABLE_PERF_COUNTERS>")
endif()

# The port's version and commit (src/build_version.h): looked up at every
# build, written to a header that ONE source file includes, so a new version
# number doesn't recompile the game (cmake/build_version.cmake has the why).
set(CRASHMOM_VERSION_DIR ${CMAKE_CURRENT_BINARY_DIR}/version)
add_custom_target(crash_mom_build_version
    COMMAND ${CMAKE_COMMAND} -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}
            -DOUT=${CRASHMOM_VERSION_DIR}/build_version_values.h
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_version.cmake
    BYPRODUCTS ${CRASHMOM_VERSION_DIR}/build_version_values.h
    COMMENT "Checking the build version" VERBATIM)
add_dependencies(crash_mom crash_mom_build_version)
set_source_files_properties(src/build_version.cpp PROPERTIES
    INCLUDE_DIRECTORIES ${CRASHMOM_VERSION_DIR} SKIP_PRECOMPILE_HEADERS ON)

# -----------------------------------------------------------------------------
# Shaders of the native renderer (src/native/shaders/*.vert / *.frag)
# -----------------------------------------------------------------------------
# GLSL is compiled to SPIR-V at build time by glslc (from shaderc; on Linux
# the "shaderc" package, on Windows it ships with the Vulkan SDK). Each
# shader becomes <build>/shaders/<name>.h holding "{0x07230203,...}", which
# native_renderer.cpp #includes into a uint32_t array.
find_program(GLSLC_EXECUTABLE glslc REQUIRED)
set(CRASHMOM_SHADERS
    src/native/shaders/simple.vert       # the game's "simple" material (2D screens, most of the world)
    src/native/shaders/simple.frag
    src/native/shaders/bink.vert         # the game's movie material (Bink video frames)
    src/native/shaders/bink.frag
    src/native/shaders/lit.vert          # the "simple" material's lit variant (lights, no vertex colours)
    src/native/shaders/lit.frag
    src/native/shaders/character.vert    # the character material (Crash and co.: normal map, rim light)
    src/native/shaders/character.frag
    src/native/shaders/shadow.vert       # the soft shadow under characters (a blurred stencil copy)
    src/native/shaders/shadow.frag
    src/native/shaders/reflect.vert      # reflective surfaces: lit + a sphere-mapped reflection
    src/native/shaders/reflect.frag
    src/native/shaders/particle.vert     # sprites that fade out where they meet the scene
    src/native/shaders/particle.frag
    src/native/shaders/particle_layer.frag  # low-res particles: the layer put on the scene (particle_resolution)
    src/native/shaders/water.vert        # water: see-through, wobbly, reflecting
    src/native/shaders/water.frag
    src/native/shaders/dof.vert          # depth of field: the distance blurred, one full-screen pass
    src/native/shaders/dof.frag
    src/native/shaders/fxgrid.frag      # screen-wide glows / tints (double mojo flash); simple.vert
    src/native/shaders/bumpmega.vert    # normal-mapped, see-through surfaces (TK blocks, ice)
    src/native/shaders/bumpmega.frag
    src/native/shaders/depth_copy.vert   # one sample of a multisampled depth/stencil surface -> copies
    src/native/shaders/depth_copy.frag
    src/native/shaders/depth_copy_single.frag  # the same for a 1x surface (anti-aliasing off)
    src/native/shaders/split_sides.frag  # split screen, 3 players: blurred sides beside the lone view
    src/native/shaders/present.vert      # our frame -> the window's picture
    src/native/shaders/present.frag
)
# Included by the shaders above (#include): a change must recompile them.
set(CRASHMOM_SHADER_INCLUDES
    src/native/shaders/simple_params.glsl
    src/native/shaders/lit_params.glsl
    src/native/shaders/particle_params.glsl
    src/native/shaders/water_params.glsl
    src/native/shaders/dof_params.glsl
    src/native/shaders/lighting.glsl
    src/native/shaders/palette.glsl
    src/native/shaders/see_through.glsl
    src/native/shaders/movie_sides.glsl
)
set(_shader_headers)
foreach(_shader ${CRASHMOM_SHADERS})
    get_filename_component(_name ${_shader} NAME)
    set(_out ${CMAKE_CURRENT_BINARY_DIR}/shaders/${_name}.h)
    add_custom_command(
        OUTPUT ${_out}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/shaders
        COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.0 -O -mfmt=c
                -o ${_out} ${CMAKE_CURRENT_SOURCE_DIR}/${_shader}
        DEPENDS ${_shader} ${CRASHMOM_SHADER_INCLUDES}
        COMMENT "glslc ${_name}"
        VERBATIM)
    list(APPEND _shader_headers ${_out})
endforeach()
# Listing the headers as sources makes the build generate them first.
target_sources(crash_mom PRIVATE ${_shader_headers})
target_include_directories(crash_mom PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/shaders)

# Three header folders the SDK doesn't install come from the SDK's SOURCE
# tree (thirdparty/rexglue-sdk/thirdparty/...). A Windows RELEASE has no SDK
# source: it ships the SDK ready-built by GitHub Actions (the release
# workflow's windows-sdk job), and these headers are packed INTO that install
# under share/mindoverrecomp/sdk-headers. Same folders, same files.
set(CRASHMOM_SDK_HEADERS ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/rexglue-sdk/thirdparty)
if(NOT EXISTS ${CRASHMOM_SDK_HEADERS}/renderdoc AND DEFINED rexglue_DIR)
    get_filename_component(_sdk_install "${rexglue_DIR}/../../.." ABSOLUTE)
    set(CRASHMOM_SDK_HEADERS ${_sdk_install}/share/mindoverrecomp/sdk-headers)
endif()
# The SDK's <rex/ui/vulkan/presenter.h> (used by the native renderer) includes
# RenderDoc's API header, which the SDK doesn't install.
target_include_directories(crash_mom PRIVATE ${CRASHMOM_SDK_HEADERS}/renderdoc)
# stb_image (PNG reader) for players 3-4's marker pictures (src/players/more_players_markers.cpp).
target_include_directories(crash_mom PRIVATE ${CRASHMOM_SDK_HEADERS}/stb)
# FFmpeg's XMA frame decoder (src/audio/xma_native.cpp): the SDK's own static
# FFmpeg build (installed as rex::libavcodec / rex::libavutil; its copy inside
# librexruntime is not exported), headers from the SDK's FFmpeg source tree.
target_include_directories(crash_mom PRIVATE ${CRASHMOM_SDK_HEADERS}/FFmpeg)
target_link_libraries(crash_mom PRIVATE rex::libavcodec rex::libavutil)
if(WIN32)
  # Online co-op's UDP transport (src/net/udp_transport.cpp): Winsock.
  target_link_libraries(crash_mom PRIVATE ws2_32)
else()
  # Online co-op's Steam (src/net/steam_api.cpp) opens libsteam_api.so with dlopen.
  target_link_libraries(crash_mom PRIVATE ${CMAKE_DL_LIBS})
endif()

# THE CRASH WINDOW (src/ui/crash_window.h): ImGui's SDL3 window and SDL GPU
# backends, compiled from the SDK's ImGui source (the SDK's own ImGui lives in
# librexruntime, without these two; its SDL has no 2D renderer, SDL_RENDER
# OFF, but the GPU API is on). Not there (an SDK install without its source
# and without the copy the release workflow packs) = the crash window is a
# plain system message box instead.
set(CRASHMOM_IMGUI_BACKENDS ${CRASHMOM_SDK_HEADERS}/imgui/backends)
if(EXISTS ${CRASHMOM_IMGUI_BACKENDS}/imgui_impl_sdlgpu3.cpp)
    target_sources(crash_mom PRIVATE
        ${CRASHMOM_IMGUI_BACKENDS}/imgui_impl_sdl3.cpp
        ${CRASHMOM_IMGUI_BACKENDS}/imgui_impl_sdlgpu3.cpp)
    target_include_directories(crash_mom PRIVATE ${CRASHMOM_IMGUI_BACKENDS})
    target_compile_definitions(crash_mom PRIVATE CRASHMOM_CRASH_WINDOW_UI=1)
else()
    message(STATUS "Crash window: no ImGui SDL3 backends in ${CRASHMOM_IMGUI_BACKENDS} (message box only)")
endif()

# Copy ReXGlue's shared libraries next to the executable (Linux and Windows).
# The SDK already sets the executable's library search path to its own
# folder ($ORIGIN), and it copies the LINKED ones on Windows and macOS, but
# nothing on Linux. Without it, launching fails with:
#   error while loading shared libraries: librexruntimerd.so: cannot open ...
# On Windows the SDK's own copy misses the GPU plugin (loaded at run time,
# not linked): without rexgpu-xenos*.dll next to the exe the game can't draw.
#   rex::runtime      the fake Xbox 360: kernel, memory, VFS, audio, input
#   rex::gpu-xenos    Xenos GPU emulation (command processor + shader translation)
#   rex::TracyClient  Tracy profiler client
#
# This is a separate always-run target, NOT a POST_BUILD step of crash_mom:
# a POST_BUILD step only runs when crash_mom relinks, and nothing relinks it
# when only the GPU plugin changes (it's loaded at runtime via dlopen, not
# linked). We found this out when an SDK GPU change silently didn't reach
# the game: the staged librexgpu-xenosrd.so was hours older than the
# installed one. copy_if_different makes the every-build copy cheap.
if(NOT APPLE)
    set(_stage_cmds)
    foreach(_lib rex::runtime rex::gpu-xenos rex::TracyClient)
        if(TARGET ${_lib})
            list(APPEND _stage_cmds
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:${_lib}> $<TARGET_FILE_DIR:crash_mom>)
        endif()
    endforeach()
    add_custom_target(crash_mom_stage_libs ALL ${_stage_cmds} VERBATIM)
    add_dependencies(crash_mom_stage_libs crash_mom)  # the exe's folder exists by then
endif()

# The port's own assets (assets/: players 3-4's marker pictures, the keyboard / mouse prompt pictures), copied next
# to the exe on every build (assets/ is read from there at run time).
add_custom_target(crash_mom_stage_assets ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_CURRENT_SOURCE_DIR}/assets $<TARGET_FILE_DIR:crash_mom>/assets
    # The translations of the port's own texts (src/language/texts.h).
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_CURRENT_SOURCE_DIR}/languages $<TARGET_FILE_DIR:crash_mom>/languages
    # The subtitles' text (subtitles/en.tsv: the spoken lines, transcribed; src/subtitles/subtitles.cpp).
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_CURRENT_SOURCE_DIR}/subtitles $<TARGET_FILE_DIR:crash_mom>/subtitles
    VERBATIM)
add_dependencies(crash_mom_stage_assets crash_mom)  # the exe's folder exists by then

# THE COMPILE CHECK (tools/compile_check.py): our own source files compiled
# against stand-in headers, on a machine without the disc (GitHub's, for every
# experimental build). An object library with crash_mom's own files and
# settings, minus everything that needs the recompiled code.
set(CRASHMOM_COMPILE_CHECK "" CACHE PATH "Folder with compile_check.py's stand-in headers")
if(CRASHMOM_COMPILE_CHECK)
    get_target_property(_sources crash_mom SOURCES)
    list(FILTER _sources EXCLUDE REGEX "xbox_calls_wraps|TARGET_OBJECTS|generated/default")
    add_library(crash_mom_compile_check OBJECT EXCLUDE_FROM_ALL ${_sources})
    # The stand-ins first, so they win over a real generated/default/.
    target_include_directories(crash_mom_compile_check PRIVATE ${CRASHMOM_COMPILE_CHECK})
    foreach(_property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS COMPILE_FEATURES LINK_LIBRARIES)
        get_target_property(_values crash_mom ${_property})
        if(_values)
            list(REMOVE_ITEM _values crash_mom_recomp)
            set_property(TARGET crash_mom_compile_check APPEND PROPERTY ${_property} ${_values})
        endif()
    endforeach()
    get_target_property(_standard crash_mom CXX_STANDARD)
    if(_standard)
        set_target_properties(crash_mom_compile_check PROPERTIES CXX_STANDARD ${_standard})
    endif()
    add_dependencies(crash_mom_compile_check crash_mom_build_version)
endif()

# -----------------------------------------------------------------------------
# Developer tools (not part of the game)
# -----------------------------------------------------------------------------

# xexdis: disassemble any address range of default.xex (see the file header).
# Build:  cmake --build --preset linux-amd64-relwithdebinfo --target xexdis
# The binutils disassembler headers aren't installed by the SDK, so we take
# them from the SDK source tree (the compiled code is in rex::disasm).
add_executable(xexdis EXCLUDE_FROM_ALL tools/xexdis/xexdis.cpp)
target_include_directories(xexdis PRIVATE thirdparty/rexglue-sdk/thirdparty/disasm)
target_link_libraries(xexdis PRIVATE rex::runtime rex::disasm)

# xma_test: the port's XMA decoder core on one .rsd file, outside the game
# (tools/xma_test/xma_test.cpp, docs/findings/54 s.5).
add_executable(xma_test tools/xma_test/xma_test.cpp src/audio/xma_stream.cpp)
target_include_directories(xma_test PRIVATE src ${CRASHMOM_SDK_HEADERS}/FFmpeg)
target_link_libraries(xma_test PRIVATE rex::libavcodec rex::libavutil)
