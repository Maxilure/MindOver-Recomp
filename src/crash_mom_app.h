// =============================================================================
// crash_mom_app.h -- our application class
// =============================================================================
//
// CrashMomApp is a rex::ReXApp: ReXGlue's ready-made "recompiled game"
// application (window, ImGui overlays, runtime lifecycle). We customize the
// port by overriding the virtual hooks it calls during startup.
//
// Lifecycle, in order (full details: ReXGlue wiki page "ReXApp"):
//
//   OnConfigurePaths    choose where game data / saves live (game_folder.h)
//   OnConfigureLogging  where per-run log files go (user/logs)
//   OnPostInitLogging   logging is ready
//   OnPreSetup          tweak runtime config before the fake 360 is built
//   OnCreateDialogs     add our own ImGui overlay windows
//   OnLoadXexImage      swap which .xex gets loaded
//   OnPostLoadXexImage  XEX is in guest memory: patch data here
//   OnPostSetup         everything is initialized
//   OnPreLaunchModule   last chance to patch before the game's main thread runs
//   OnShutdown          cleanup
//
// KEYS (2026-10-29): F1 = the Tools menu (ui/tools_menu.h), F2 = hide / show
// the HUD (ui/hud_hide.h), F11 = fullscreen,
// Delete = delete a save on the Load / Save Game screen. Every other tool
// (the SDK's debug overlay, log console, settings, achievements list; ours:
// save rename, Cheats, Controls, second window, renderer switch, photo,
// highlight, particle experiments) is a button in the Tools menu: its key
// bind is registered with NO key (a key can be given back in settings.toml,
// e.g. bind_photo = "F10"; SDK patch 0017 unbinds the SDK's own).
// =============================================================================

#pragma once

#include <atomic>
#include <map>
#include <string>

#include <rex/graphics/graphics_system.h>
#include <rex/input/input_system.h>
#include <rex/logging.h>
#include <rex/rex_app.h>
#include <rex/runtime.h>
#include <rex/system/gpu_plugin.h>
#include <rex/system/interfaces/graphics.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/keybinds.h>

#include "audio_trace.h"
#include "subtitles/subtitles.h"
#include "subtitles/voice_trace.h"
#include "players/marker_names.h"
#include "players/dummy_menu.h"
#include "cheats/cheat_menu.h"
#include "cheats/free_camera.h"
#include "debug_frame_capture.h"
#include "debug_console.h"
#include "debug_input_script.h"
#include "frame_rate.h"
#include "input/native_controllers.h"
#include "ui/hud_hide.h"
#include "ui/tools_menu.h"
#include "ui/font_letters.h"
#include "ui/imgui_fonts.h"
#include "ui/window_mode.h"
#include "system/system_popups.h"
#include "game_folder.h"
#include "saves/save_files.h"
#include "settings_list.h"
#include "session_log.h"
#include "debug/performance_report.h"
#include "crash_report.h"
#include "ui/crash_window.h"
#include "debug/slow_load_sampler.h"
#include "debug/memory_survey.h"
#include "world/load_slices.h"
#include "debug/use_trace.h"
#include "debug/write_watchpoints.h"
#include "input/name_typing.h"
#include "input/controls_menu.h"
#include "input/keyboard_mouse.h"
#include "input/background_input.h"
#include "input/players.h"
#include "native/native_renderer.h"
#include "overlay_banner.h"
#include "input_record.h"
#include "achievements/achievements.h"
#include "achievements/achievements_screen.h"
#include "fps_overlay.h"
#include "version_overlay.h"
#include "ui/wii_cursor.h"
#include "players/dummy_players.h"
#include "input/prompt_icons.h"
#include "effects/post_effects.h"
#include "language/game_text_banks.h"
#include "language/language.h"
#include "options/global_options.h"
#include "data/data_patcher.h"
#include "mods/texture_mods.h"
#include "options/options_menu.h"
#include "options/options_settings.h"
#include "saves/rename_screen.h"
#include "game_bugs/game_bugs.h"
#include "world/test_course.h"
#include "saves/save_library.h"
#include "saves/save_screen_waits.h"
#include "native/native_window.h"
#include "native/widescreen.h"
#include "net/state_sync.h"
#include "decomp/matrices.h"
#include "players/lost_controller.h"
#include "players/more_players.h"
#include "players/outfits.h"
#include "players/outfit_rows.h"
#include "players/spin_colours.h"
#include "players/more_players_hud.h"
#include "system/command_ring.h"

class CrashMomApp : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  // Factory called by REX_DEFINE_APP in main.cpp. PPCImageConfig comes from
  // the generated code: it describes the image (base 0x82000000, code range
  // 0x820B0000-0x824D0000) and lists every recompiled function.
  static std::unique_ptr<rex::ui::WindowedApp> Create(
      rex::ui::WindowedAppContext& ctx) {
    // Started AS the crash window (--crash_window=<report>, by a crashed
    // game: src/ui/crash_window.h)? Then show it and end here, before any of
    // the game is set up.
    crash_window::RunIfAsked();
    return std::unique_ptr<CrashMomApp>(
        new CrashMomApp(ctx, "crash_mom", PPCImageConfig));
  }

  // Runs after CVars/command line are read, before the GPU/audio/input
  // backends are created.
  void OnPreSetup(rex::RuntimeConfig& config) override {
    if (native_controllers::Enabled()) config.input_factory = {};
    // GPU emulation lives in a separate plugin library, and ReXGlue loads
    // NONE by default. Without one, every Vd* graphics kernel call is
    // ignored and the game can never draw.
    // "xenos" = emulate the Xbox 360's Xenos GPU at the command level
    // (librexgpu-xenos*.so next to the exe, copied by CMakeLists.txt).
    // Can still be overridden with --gpu_plugin=<name>.
    if (config.gpu_plugin.empty()) {
      config.gpu_plugin = "xenos";
    }

    // Emulate the 360's EDRAM with the "FSI" render-target path instead of
    // the default "FBO" one. Fixes the black Bink movies, the black Sierra
    // copyright screen, and the title logo vanishing once its drop-in ends.
    //
    // Background: the 360 GPU draws into 10 MB of on-chip memory (EDRAM),
    // then "resolves" (copies) the result to RAM. ReXGlue has two ways to
    // emulate that. FBO maps EDRAM onto ordinary host render targets (fast,
    // but it has to guess how the game's surfaces overlap); FSI keeps a real
    // EDRAM image in a GPU buffer and has pixel shaders read-modify-write it
    // under "fragment shader interlock" (exact, needs a recent GPU).
    //
    // How we found it (docs/findings/06): screenshots from
    // --debug_capture_dir were pure black; per-draw logs showed the idle title
    // frame draws the logo fine, then two depth-only clears on a 640-wide 4x
    // MSAA surface, then the final copy. In FBO mode, skipping just those
    // clears brought the logo back, and --render_target_path_vulkan=fsi fixed
    // everything at the same 30 fps. The movies break FBO in some other way.
    //
    // Only when the user didn't choose (so --render_target_path_vulkan=fbo
    // still works for comparison). The SDK itself falls back to FBO on GPUs
    // without interlock support.
    //
    // Gotcha: that flag is defined INSIDE the GPU plugin library, so it
    // doesn't exist until the plugin is loaded, and the SDK loads it right
    // AFTER this hook (SetFlagByName on a missing flag silently fails; our
    // first attempt did exactly that). So we load the plugin here ourselves;
    // the SDK skips its own load when config.graphics is already set. Loading
    // registers the plugin's flags and replays anything the user gave on the
    // command line / REX_* env / config file, so GetFlagSource then tells us
    // whether the user picked a path. The render-target cache that reads the
    // flag is only created later (SetupGuestGpu), so setting it now is in time.
    if (!config.graphics && !config.gpu_plugin.empty()) {
      // On failure this stays null and the SDK retries + reports the error.
      config.graphics = rex::system::LoadGpuPlugin(config.gpu_plugin);
    }
    if (rex::cvar::GetFlagSource("render_target_path_vulkan") == rex::cvar::Source::kDefault) {
      rex::cvar::SetFlagByName("render_target_path_vulkan", "fsi");
    }
    // Requested path, not necessarily the one used (see the fallback above).
    REXLOG_INFO("CrashMoM: render_target_path_vulkan = \"{}\"",
                rex::cvar::GetFlagByName("render_target_path_vulkan"));

    // --list_settings=<file> (the launcher's Settings tab): every flag now
    // exists, the GPU plugin's included; write them out and quit before any
    // window opens (src/settings_list.h).
    settings_list::WriteAndQuitIfAsked();
    // Every flag exists now: the log lists the changed ones (session_log.h).
    session_log::LogSettings();
    // V-sync (frame_rate.h): the window's present mode, before its swapchain is made.
    frame_rate::ApplyVsyncPresentMode();
  }

  // Everything is initialized, including the window and the presenter
  // (SetupPresentation runs before the runtime is built).
  void OnPostSetup() override {
    // Linux crash report: the last handler in the SDK's list (crash_report.h).
    crash_report::AfterRuntimeSetup();
    // Debug console `who`: our write-watch fault handler, in front of the
    // SDK's (src/debug/write_watchpoints.h). Costs nothing until armed.
    write_watchpoints::Install();
    // A crawling title load names itself in the log (src/debug/slow_load_sampler.h).
    slow_load_sampler::Install();
    // The game's heaps + guest memory: console `memory`, "Memory:" log lines,
    // refused allocations named (src/debug/memory_survey.h).
    use_trace::Install();  // log line: why a press of B did nothing (debug/use_trace.h)
    memory_survey::Install();
    // The next area loads in slices that fit the frame rate (no dip at area borders).
    load_slices::Install();
    // Debug screenshots, only with --debug_capture_dir (see
    // debug_frame_capture.h). The presenter is the SDK object that holds
    // the final picture the emulated GPU sends to the "TV".
    if (auto* gfx = runtime() ? runtime()->graphics_system() : nullptr) {
      frame_capture_.Start(gfx->presenter());
      // Our own Vulkan renderer (roadmap phase 4, native/native_renderer.h).
      // Draws next to the emulated GPU; Tools -> Switch renderer picks which picture is shown.
      // Null if the presenter isn't Vulkan: then the game just stays on the
      // emulated picture.
      // The emulated GPU is also asked for the game's display gamma ramp.
      // static_cast: GraphicsSystem is the SDK's only implementation of the
      // interface (a dynamic_cast won't link: its type info lives in the GPU
      // plugin library, which is loaded at runtime).
      if (gfx->presenter()) {
        auto* gpu = static_cast<rex::graphics::GraphicsSystem*>(gfx);
        native_renderer_ = NativeRenderer::Create(gfx->presenter(), gpu->command_processor());
      }
      // Dual mode (native/native_window.h): F8 opens / closes a second window
      // with our picture, the main one keeps the emulated picture.
      // --native_window opens it right away.
      if (native_renderer_) {
        rex::ui::RegisterBind("bind_native_window", "" /* Tools menu (was F8) */,
                              "Open / close a second window with the native renderer's picture "
                              "(the main window then shows the emulated one)",
                              [this] { ToggleNativeWindow(); });
        if (REXCVAR_GET(native_window)) {
          ToggleNativeWindow();
        }
      }
    }
    // F1: the Tools menu (ui/tools_menu.h): every tool below, as buttons.
    rex::ui::RegisterBind("bind_tools_menu", "F1",
                          "Open / close the Tools menu (cheats, controls, renderer, photo, "
                          "debug windows)",
                          [] { tools_menu::Toggle(); });
    // F2: hide / show the whole HUD, with a card on the message bar; NOT a
    // cheat (ui/hud_hide.h).
    rex::ui::RegisterBind("bind_hide_hud", "F2", "Hide / show the HUD (not a cheat)",
                          [] { hud_hide::Toggle(); });
    // MARK THIS SPOT (2026-11-19): a "# mark" line in the session's input
    // recording (input_record.h), to find a moment (a rope, a climb) in a
    // recording made for test replays. No key (Tools menu; quick key F7).
    rex::ui::RegisterBind("bind_mark_spot", "", "Mark this spot in the input recording (for test replays)",
                          [] {
                            const std::string reply = input_record::MarkSpot();
                            overlay_banner::Show("SPOT MARKED", reply.substr(0, reply.find('\n')));
                          });
    // F11: fullscreen on / off (borderless, ui/window_mode.h), remembered in
    // settings.toml like the Options row.
    rex::ui::RegisterBind("bind_fullscreen", "F11", "Fullscreen on / off", [] {
      const bool to_full = window_mode::Current() == window_mode::Mode::kWindowed;
      window_mode::Set(to_full ? window_mode::Mode::kFullscreen : window_mode::Mode::kWindowed,
                       [](const char* name, const std::string& value) {
                         options_settings::SetFlagToSave(name, value);
                       });
      options_settings::SaveChanged();
      REXLOG_INFO("Fullscreen (F11): {}", to_full ? "on" : "off");
    });
    // The Cheats menu (cheats/cheat_menu.h), for testing: Tools menu.
    rex::ui::RegisterBind("bind_cheat_menu", "" /* Tools menu (was F5) */,
                          "Open / close the Cheats menu (level ups, mojo, god mode, game speed, "
                          "free camera; for testing)",
                          [] { cheat_menu::Toggle(); });
    // The Dummy Players window (players/dummy_menu.h): Tools menu, no key.
    rex::ui::RegisterBind("bind_dummy_players", "" /* Tools menu */,
                          "Open / close the Dummy Players window (fake controllers for co-op tests)",
                          [] { dummy_menu::Toggle(); });
    // The Controls menu (input/controls_menu.h), keyboard + mouse keys: Tools menu.
    rex::ui::RegisterBind("bind_controls_menu", "" /* Tools menu (was F6) */,
                          "Open / close the Controls menu (keyboard and mouse keys)",
                          [] { controls_menu::Toggle(); });
    // Tools menu (was F2) / Delete on the Load / Save Game screen: rename /
    // delete the save under the cursor (saves/save_library.h; X / Y do the same).
    rex::ui::RegisterBind("bind_save_rename", "" /* Tools menu (was F2) */,
                          "On the Load / Save Game screen: rename the save under the cursor",
                          [] { save_library::RequestDialog(false); });
    rex::ui::RegisterBind("bind_save_delete", "Delete",
                          "On the Load / Save Game screen: delete the save under the cursor",
                          [] { save_library::RequestDialog(true); });
    // Changed copies of game data files (data/data_patcher.h), mounted before
    // the game starts loading anything: the rename screen's route in the
    // front end's tree and its keyboard page in the in-game menus
    // (saves/rename_screen.h).
    if (REXCVAR_GET(save_library)) {
      rename_screen::Register();
    }
    // The name screen's space key picture (input/name_typing.h): after the
    // rename route, whose patch copies the keyboard's pictures in game.
    name_typing::Register();
    // No Xbox minimum times on the save screens (saves/save_screen_waits.h).
    save_screen_waits::Install();
    // The game's own text in a language the disc lacks (Brazilian Portuguese; language/game_text_banks.h).
    game_text_banks::Install();
    // Pause -> Options: the port's Options screen with tabs (options/options_menu.h):
    // its page replaces the game's in the in-game menus package.
    options_menu::Register();
    // The pause menu's "Achievements" item (achievements/achievements_screen.h).
    achievements_screen::Register();
    {
      options_settings::Hooks hooks;
      if (native_renderer_) {
        NativeRenderer* renderer = native_renderer_.get();
        hooks.native_shown = [renderer] { return renderer->show_native(); };
        hooks.show_native = [renderer](bool show) { renderer->SetShowNative(show); };
        hooks.emulated_drawing = [renderer] { renderer->UpdateEmulatedDrawing(); };
        hooks.emulated_only = [renderer] { return renderer->emulated_only(); };
      }
      // V-sync: the windows' swapchains made again (their present mode is
      // picked then), as a resize does; on the UI thread.
      hooks.refresh_present = [this] {
        app_context().CallInUIThread([this] {
          auto* gfx = runtime() ? runtime()->graphics_system() : nullptr;
          frame_rate::UpdateDisplayRefresh();  // V-sync paces to it
          if (gfx && gfx->presenter()) gfx->presenter()->OnSurfaceResizeFromUIThread();
          if (native_window_ && native_window_->presenter()) {
            native_window_->presenter()->OnSurfaceResizeFromUIThread();
          }
          REXLOG_INFO("Options: the window's present mode made again (V-sync)");
        });
      };
      // Renderer's X: dual mode, as F8 (needs the native renderer).
      if (native_renderer_) {
        hooks.toggle_dual = [this] { app_context().CallInUIThread([this] { ToggleNativeWindow(); }); };
      }
      options_settings::SetHooks(std::move(hooks));
    }
    // Players 3-4's HUD (players/more_players_hud.h), with --local_players 3 or 4.
    more_players_hud::Register();
    // Players 3-4's own marker pictures, from <user data>/markers (players/more_players_markers.cpp).
    more_players_markers::Register();
    marker_names::Register();  // online: names over the heads (players/marker_names.h)
    outfits::Register();  // coloured Crashes + every outfit's hair (players/outfits.h)
    outfit_rows::Register();  // the outfit chest's three rows (players/outfit_rows.h)
    spin_colours::Register();  // their spin effects in their colour (players/spin_colours.h)
    // Two more prompt glyphs in the fonts: the menus' own A and B (input/prompt_icons.h).
    prompt_icons::Register();
    // The letters the font lacks (Ã ã Ё ё « » " * ...; ui/font_letters.h): after the button glyphs.
    font_letters::Register();
    // Bugs of the original game fixed in its data (game_bugs/game_bugs.h).
    game_bugs::Register();
    // The invisible test course for frame-rate probes, when --test_course is on (world/test_course.h).
    test_course::Register();
    // The player's mods (user/mods, mods/mods.h): their textures, after all of the above.
    texture_mods::Register();
    data_patcher::Install();
    // The frame-rate counter (fps_overlay.h): its frame listener.
    fps_overlay::Install();
    // The Wii-style gameplay cursor for the mouse (ui/wii_cursor.h): when to show it.
    wii_cursor::Install();
    // Dummy controllers steered from F5 (follow / copy a player): players/dummy_players.h.
    dummy_players::Install();
    // Keyboard / mouse pictures in the game's button prompts (input/prompt_icons.h).
    prompt_icons::Install();
    // Depth of field strength (both pictures) + the motion blur flag (effects/post_effects.h).
    post_effects::Install();
    widescreen::Install();  // the world's projection as wide as the picture (native/widescreen.h)
    decomp_matrices::Install();  // UpdateTransforms as C++, bit-identical (decomp/matrices.h, findings/60)
    language::Install();
    global_options::Install();  // movie volume (options/global_options.h)
    // The monitor's refresh rate (V-sync paces to it; SDL, on the UI thread).
    app_context().CallInUIThread([] { frame_rate::UpdateDisplayRefresh(); });
    // Window Mode + Monitor rows (ui/window_mode.h): the monitor list, read on
    // the UI thread; after a change the refresh rate is read again.
    window_mode::Install([this](std::function<void()> job) { app_context().CallInUIThread(std::move(job)); },
                         [] { frame_rate::UpdateDisplayRefresh(); },
                         window() ? std::string(window()->GetTitle()) : std::string());
    // The disc error box opens on the UI thread (system/system_popups.h).
    system_popups::Install([this](std::function<void()> job) { app_context().CallInUIThread(std::move(job)); });
    // Frame statistics, only with --debug_log_fps / --debug_fps_csv (frame_rate.h).
    frame_rate::StartFrameStats();
    // What held the frame rate back, and where (debug/performance_report.h).
    performance_report::Install();
    // Sound requests by name, only with --debug_audio_trace (audio_trace.h).
    // Subtitles (findings/63): their text file first, then the sound index
    // (also built for them when the audio trace is off), then the voice
    // follower that feeds them (and logs, with --debug_subtitle_trace).
    subtitles::Start();
    audio_trace::Start(game_data_root(), subtitles::On());
    voice_trace::Start();
  }

  // Last hook before the game's main thread starts running.
  void OnPreLaunchModule() override {
    // Room for four players in the game's co-op tables (players/more_players.h):
    // the tables move before any game code runs.
    more_players::Install();
    // Online state-sync co-op (net/state_sync.h): starts hosting or joining
    // if --online_host or --online_join was passed; off by default.
    net::Install();
    if (window() && net::Active()) {
      const std::string base_title(window()->GetTitle());
      const std::string suffix = net::IsHost() ? " [P1 - HOST]" : " [P2 - CLIENT]";
      app_context().CallInUIThread([w = window(), title = base_title + suffix] { w->SetTitle(title); });
    }
    // Debug fake controller, only with --debug_input_script and/or
    // --debug_input_fifo (see debug_input_script.h). Created here so its
    // timeline starts at launch. ReXApp's own code casts input_system() the
    // same way.
    auto* input = static_cast<rex::input::InputSystem*>(runtime()->input_system());
    auto scripted = ScriptedInputDriver::CreateFromCvars();
    if (input && scripted) input->AddDriver(std::move(scripted));
    // The debug console, only with --debug_console (debug_console.h): a
    // socket that answers questions (memory, players, front end) mid-run.
    debug_console::Start(
        [this](std::function<void()> f) { app_context().CallInUIThread(std::move(f)); }, window());
    // Widescreen (native/widescreen.h): the main window's shape = the picture's.
    widescreen::AttachWindow(window());
    // Keyboard + mouse as a virtual controller (input/keyboard_mouse.h), on
    // unless --keyboard_mouse=false. Merged with a real pad into player 1.
    auto kbm_driver = kbm::KeyboardMouseDriver::Create();
    std::map<std::string, int> choices;
    if (kbm_driver) {
      kbm_driver->SetPausedCheck([this] { return KeyboardInputPaused(); });
      // Menus or play: which job each key does (input/bindings.h "PLAY AND MENUS").
      kbm_driver->SetMenuCheck([] { return menu_input::MenuOnScreen(); });
      kbm_driver->Attach(window());
      // The cheat menu's free camera looks around with the mouse (it reads
      // the keys from the driver).
      free_camera::AttachWindow(window());
      // Which device plays as which player (input/players.h; the Controls
      // menu's Players tab), replacing the SDK's fixed rule (keyboard + first
      // pad = player 1). Before the game's first poll, as the SDK asks.
      for (const auto& [key, choice] : kbm_driver->bindings().players) {
        choices[key] = choice.player;
      }
    }
    if (native_controllers::Enabled() || (input && kbm_driver)) {
      auto assignment =
          std::make_unique<kbm::PlayerAssignment>(kbm::KeyboardMouseDriver::kDeviceId, choices);
      // Outside play every device also answers as player 1 (title, menus).
      assignment->SetInPlayCheck([] { return more_players::InPlay(); });
      if (native_controllers::Enabled()) {
        native_controllers::Start(std::move(assignment), std::move(kbm_driver), std::move(scripted));
      } else {
        input->SetDeviceAssignment(std::move(assignment));
        input->AddDriver(std::move(kbm_driver));
      }
    }
    // Controllers while the window isn't focused (input/background_input.h):
    // the setting's SDL hint, the focus check its pause-on-focus-loss reads,
    // and our "active" check in place of the SDK's (for every driver, the
    // ones added above included).
    background_input::Apply();
    background_input::SetFocusCheck([this] { return AnyWindowFocused(); });
    UseEitherWindowForInput();
  }

  // First thing on shutdown, while the presenter still exists (the game's
  // main thread may still be running: the renderer unhooks itself safely).
  // (Closing the main window ends the process right away instead: ReXApp's
  // OnClosing hard-exits, so this runs only on other ways out.)
  void OnShutdown() override {
    if (native_controllers::Enabled()) native_controllers::Stop();
    frame_rate::StopFrameStats();
    rex::ui::UnregisterBind("bind_native_window");
    // Renderer first: until it's gone it may be drawing into the native
    // window's presenter (native_window.h).
    native_renderer_.reset();
    native_window_.reset();
    frame_capture_.Stop();
  }

  // The window is about to close (the X, Alt+F4, SIGTERM via SDL's quit
  // event). ReXApp's OnClosing then hard-exits (_Exit: no OnShutdown), so an
  // online session says GOODBYE here: the other PCs hear "the host ended the
  // session" / "Player 2 left the game" at once instead of 15 s of silence
  // (net/state_sync.h HOST LINK, notes/online-coop.md s.16.6).
  bool OnWindowCloseRequested() override {
    if (net::Active()) net::Shutdown();
    return true;
  }

  // Letters beyond Latin-1 for the translated tool windows + the frame-rate
  // counter's plain font (ui/imgui_fonts.h).
  void OnConfigureFonts(ImFontAtlas* atlas) override {
    imgui_fonts::AddExtraLetters(atlas);
    imgui_fonts::AddCounterFont(atlas);
  }

  // Our ImGui overlay windows, drawn over the main window's picture.
  void OnCreateDialogs(rex::ui::ImGuiDrawer* drawer) override {
    // The window's title: the port's name and version instead of the SDK's
    // "crash_mom" + build stamp. Here = right after the SDK opened the window
    // and before OnPostSetup hands the title to window_mode, which finds the
    // main window by it.
    if (window()) window()->SetTitle(version_overlay::WindowTitle());
    // The short message shown when the renderer / second window switch (overlay_banner.h).
    overlay_banner::Create(drawer);
    // The frame-rate counter over the picture, in a plain system font (fps_overlay.h).
    fps_overlay::Create(drawer, immediate_drawer());
    // The version (and the PC) in the bottom right corner (version_overlay.h).
    version_overlay::Create(drawer);
    subtitles::Create(drawer, immediate_drawer());  // subtitles over the picture (findings/63)
    // The Wii-style gameplay cursor on the mouse pointer (ui/wii_cursor.h).
    wii_cursor::Create(drawer, immediate_drawer());
    // F6: keyboard + mouse keys (input/controls_menu.h), closed at first.
    controls_menu::Create(drawer);
    // F5: the Cheats menu (cheats/cheat_menu.h), closed at first.
    cheat_menu::Create(drawer);
    // The Dummy Players window (players/dummy_menu.h), closed at first.
    dummy_menu::Create(drawer);
    // F1: the Tools menu (ui/tools_menu.h), closed at first.
    tools_menu::Create(drawer);
    // The save library's rename / delete box (saves/save_library.h).
    save_library::Create(drawer);
  }

  // Saves, settings, controls, photos and logs live in the game's own
  // folder (user/), not in a system folder: game_folder.h has the layout,
  // the first-start copy of the old saves and the "folder not writable" box.
  void OnConfigurePaths(rex::PathConfig& paths) override { game_folder::Configure(paths); }
  void OnConfigureLogging(rex::LogConfig& config) override {
    game_folder::ConfigureLogging(config);
  }
  void OnPostInitLogging() override {
    // The log's header (version, system, how it was started), the event logs'
    // on/off switch and the old-log clean-up (src/session_log.h).
    session_log::Start(game_folder::UserFolder().empty() ? std::filesystem::path()
                                                         : game_folder::UserFolder() / "logs");
    game_folder::LogWhatHappened();
    // Saves from the old Xbox-style folders are copied ONCE into the flat
    // user/saves/*.sav layout the PC save drive uses (saves/save_files.h);
    // the old folders stay untouched.
    for (const std::string& line : save_files::CopyFromXboxLayout()) {
      REXLOG_INFO("Saves: {}", line);
    }
    // A crash writes WHERE (named call stack) into the log and
    // user/logs/crash-<time>.txt (src/crash_report.h; Linux: its handler is
    // added in OnPostSetup, after the SDK's own).
    crash_report::Install(game_folder::UserFolder() / "logs");
  }

  // Other hooks we can override (uncomment + implement as needed):
  // void OnLoadXexImage(std::string& xex_image) override {}
  // void OnPostLoadXexImage() override {}

 private:
  // Tools -> Second window / --native_window (UI thread): the second window is made the first
  // time, then only opened and closed (native/native_window.h).
  void ToggleNativeWindow() {
    // --emulated_only: our renderer never draws, so no window for it.
    if (native_renderer_->emulated_only()) {
      overlay_banner::Show("EMULATED ONLY", "No second window with --emulated_only");
      return;
    }
    // --command_ring_native (graphics driver step 4): no emulated picture to
    // put in the main window (system/command_ring.h).
    if (command_ring::Wanted()) {
      overlay_banner::Show("NATIVE ONLY", "No emulated GPU this session (launch with renderer = emulated)");
      return;
    }
    if (!native_window_) {
      auto* gfx = runtime() ? runtime()->graphics_system() : nullptr;
      auto* provider = gfx ? gfx->provider() : nullptr;
      if (!provider) {
        REXLOG_WARN("NativeWindow: no graphics provider, no second window");
        return;
      }
      native_window_ = NativeWindow::Create(app_context(), *provider, *native_renderer_, window(),
                                            native_window_focused_);
      if (!native_window_) {
        return;
      }
      UseEitherWindowForInput();
    }
    native_window_->Toggle();
    // Keys typed into the second window play too. Closing it detaches the
    // keyboard driver by itself (KeyboardMouseDriver::OnClosing), so attach
    // again on every opening (twice = once).
    if (auto* kbm_driver = kbm::KeyboardMouseDriver::Get(); kbm_driver && native_window_->is_open()) {
      kbm_driver->Attach(native_window_->window());
    }
  }

  // Keyboard + mouse give the game a neutral pad while no game window has the
  // focus, or while an ImGui overlay (F4 settings, the console) is using the
  // keyboard. While ImGui only wants the mouse (pointer over an overlay or a
  // pop-up), just the mouse buttons stop counting: an achievement pop-up
  // under the pointer mustn't freeze a keyboard player mid-fight. Asked from
  // the game's threads at every poll (reading ImGui's flags there is what the
  // SDK's own check does too).
  uint32_t KeyboardInputPaused() {
    using Driver = kbm::KeyboardMouseDriver;
    const bool focused = (window() && window()->HasFocus()) ||
                         native_window_focused_.load(std::memory_order_relaxed);
    if (!focused) {
      return Driver::kPauseAll | Driver::kPauseWhyFocus;
    }
    // The cheat menu's free camera flies with the keys and mouse: the game
    // gets none of them meanwhile (cheats/free_camera.h).
    if (free_camera::Flying()) {
      return Driver::kPauseAll | Driver::kPauseWhyFreeCamera;
    }
    rex::ui::ImGuiDrawer* drawer = imgui_drawer();
    if (!drawer) {
      return 0;
    }
    return (drawer->GetIO().WantCaptureKeyboard ? Driver::kPauseAll | Driver::kPauseWhyImGui : 0) |
           (drawer->GetIO().WantCaptureMouse ? Driver::kPauseMouse : 0);
  }

  // The SDK feeds the game NO controller input while its window isn't
  // focused (ReXApp::ConstructRuntime's "active" check). With two windows,
  // clicking (or just moving) the native one would freeze Crash. So once the
  // native window exists, the check accepts either window.
  // The SDK's check also paused input while an overlay was open and ImGui
  // wanted the mouse; ours doesn't (see below: controllers don't use it).
  // Keyboard-as-controller (--mnk_mode) keeps its own focus check on the
  // main window.
  //
  // Since 2026-10-30 installed at start-up (not only with the second window),
  // for the setting background_input (input/background_input.h): on, the
  // controllers keep playing while no game window is focused.
  void UseEitherWindowForInput() {
    auto active = [this]() {
      if (!AnyWindowFocused()) {
        // Unfocused: the ImGui overlays can't be in use, so only the setting decides.
        return background_input::Allowed();
      }
      // Focused: controllers always play. (Until 2026-11-12 they paused
      // while ImGui wanted the mouse, the SDK's rule, meant for its own
      // keyboard-as-controller mode: hovering the pointer over the Cheats or
      // Tools window stopped every controller until it left the window, a
      // player's report. A controller doesn't use the mouse; our keyboard +
      // mouse driver has its own pause for ImGui wanting the keys / mouse,
      // KeyboardMouseDriver paused_check_, and never reads this callback.)
      return true;
    };
    // The port's SDL controllers (input/native_controllers.h, the default)
    // ask this check themselves; on the SDK path every SDK driver gets it.
    if (native_controllers::Enabled()) {
      native_controllers::SetActiveCheck(active);
    } else if (auto* input = static_cast<rex::input::InputSystem*>(runtime()->input_system())) {
      input->SetActiveCallback(active);
    }
  }

  // Has the main window or the second (native) window the keyboard focus?
  bool AnyWindowFocused() {
    return (window() && window()->HasFocus()) || native_window_focused_.load(std::memory_order_relaxed);
  }

  DebugFrameCapture frame_capture_;
  // Whether the native window has the keyboard focus (NativeWindow keeps it
  // up to date; the input check above reads it from input threads). Declared
  // before the window, so it outlives it.
  std::atomic<bool> native_window_focused_{false};
  std::unique_ptr<NativeRenderer> native_renderer_;
  std::unique_ptr<NativeWindow> native_window_;
};
