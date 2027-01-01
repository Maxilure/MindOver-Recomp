// =============================================================================
// options/options_settings.cpp -- see options_settings.h
// =============================================================================
#include "options_settings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>

#include <fmt/format.h>
#include <string>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>

#include "../app_restart.h"
#include "../audio/sound_out.h"
#include "../frame_rate.h"
#include "../game_folder.h"
#include "../gameplay/talk_skip.h"
#include "../guest_memory.h"
#include "../input/bindings.h"
#include "../input/keyboard_mouse.h"
#include "../input/background_input.h"
#include "../input/native_controllers.h"
#include "../input/prompt_icons.h"
#include "../input/players.h"
#include "../ui/scrooby.h"
#include "../ui/level_up_screen.h"
#include "../ui/window_mode.h"
#include "../native/render_targets.h"
#include "../native/widescreen.h"
#include "../language/arabic.h"
#include "../language/language.h"
#include "../language/texts.h"
#include "global_options.h"
#include "../players/free_look.h"
#include "../players/split_screen.h"
#include "options_menu.h"
#include "../system/command_ring.h"
#include "../net/lobby.h"  // Session Settings: who can join, how many
#include "../net/state_sync.h"

REXCVAR_DECLARE(int32_t, fps_cap);
REXCVAR_DECLARE(bool, arabic_digits);  // language/arabic.cpp
REXCVAR_DECLARE(bool, native_only);
REXCVAR_DECLARE(bool, coop_camera);

// The game's own options (the original Options screen's code, CMenuAction
// sub_820D2A00 / sub_820D2F80, traced 2026-10-10). The volumes and Invert
// Axis are now kept in user/settings.toml (global_options.cpp sets them).
extern "C" REX_FUNC(__imp__sub_822615D0);  // front end: Music row selected (its preview plays)
extern "C" REX_FUNC(__imp__sub_822615E8);  // front end: Music row left (preview stops)
extern "C" REX_FUNC(__imp__sub_82266130);  // front end: a player's slot (Invert Axis byte index)
extern "C" REX_FUNC(__imp__sub_82261800);  // front end: play a sound (bank, name, f1-f3)

namespace native {
int MaxSurfaceSamples();  // native/render_targets.h (kept out of here: Vulkan headers)
}

namespace options_settings {
namespace {

using scrooby::Call;

constexpr uint32_t kGameGlobal = 0x8259B190;  // the game (front end at +52)
// The volume rows' own sounds (the original screen plays them on a change):
// bank, name.
constexpr uint32_t kSoundDialogueBank = 0x82023AFC;  // "FE_SFX_Volume_D"
constexpr uint32_t kSoundDialogue = 0x82023AF0;      // "Dialogue"
constexpr uint32_t kSoundSfxBank = 0x82023B10;       // "FE_SFX_Volume_S"
constexpr uint32_t kSoundSfx = 0x82023B0C;           // "SFX"

Hooks g_hooks;
std::mutex g_changed_mutex;
std::set<std::string> g_changed;  // port flags changed since the last save

uint32_t Read32(const uint8_t* base, uint32_t address) {
  const uint8_t* p = GuestPtr(base, address);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
uint32_t FrontEnd(const uint8_t* base) {
  const uint32_t game = Read32(base, kGameGlobal);
  return game ? Read32(base, game + 52) : 0;
}

// Sets a port flag by name (like the F4 settings: the same parsing and
// checks), remembered for SaveChanged.
void SetFlag(const char* name, const std::string& value) {
  if (!rex::cvar::SetFlagByName(name, value)) {
    REXLOG_WARN("Options: couldn't set {} = {}", name, value);
    return;
  }
  REXLOG_INFO("Options: {} = {}", name, value);
  std::lock_guard lock(g_changed_mutex);
  g_changed.insert(name);
}

// A row for an on / off port flag: values[0] = on, unless `off_first`
// (plain Off / On rows read better that way round).
// A HEADING inside a tab (2026-10-24, the Options sort): a row that can't be
// selected, drawn in the titles' cyan by options_menu.cpp. It groups the rows
// under it ("Quality", "Effects", "Co-op"...).
Row Heading(std::u16string label) {
  Row heading;
  heading.label = std::move(label);
  heading.kind = Kind::kHeader;
  return heading;
}

Row OnOffRow(std::u16string label, const char* flag, std::u16string on, std::u16string off,
             std::u16string on_text, std::u16string off_text, bool off_first = false) {
  Row r;
  r.label = std::move(label);
  const int on_index = off_first ? 1 : 0;
  r.values = [on, off, off_first](Env&) {
    return off_first ? std::vector<std::u16string>{off, on} : std::vector<std::u16string>{on, off};
  };
  r.get = [flag, on_index](Env&) { return rex::cvar::Query<bool>(flag) ? on_index : 1 - on_index; };
  r.set = [flag, on_index](Env&, int i) { SetFlag(flag, i == on_index ? "true" : "false"); };
  r.describe = [on_text, off_text, on_index](Env&, int i) { return i == on_index ? on_text : off_text; };
  return r;
}

// ---------------------------------------------------------------------------
// Display
// ---------------------------------------------------------------------------

// The caps offered (0 = no limit); a cap set by hand elsewhere joins the list.
constexpr int kCaps[] = {30, 60, 120, 144, 165, 180, 240, 0};

std::vector<int> CapList() {
  std::vector<int> caps(std::begin(kCaps), std::end(kCaps));
  const int now = REXCVAR_GET(fps_cap);
  if (std::find(caps.begin(), caps.end(), now) == caps.end()) {
    caps.insert(std::find_if(caps.begin(), caps.end(), [&](int c) { return c == 0 || c > now; }),
                now);
  }
  return caps;
}

std::u16string Utf16(const std::string& s) { return std::u16string(s.begin(), s.end()); }

// PICTURES IN THE CARDS (2026-10-15, playtest: "every description with
// button icons"). A card's text can show keys and controller buttons as
// pictures: characters of the font's CARD slots (prompt_icons.h SlotSize::
// kCard: drawn as large as a prompt picture although the card's text is
// small print). Without the slots (font patch missing) the names are written.
//   Key(action): the action's first key in the Keyboard Icons style ("" when
//                the keyboard is off or the action has no key);
//   KeyOf(input): one given key (F9, Esc...);
//   Pad(name):   a controller button / stick by its 360 name ("LB", "X",
//                "Left stick"), in the Controller Icons style.
std::u16string KeyName(kbm::Input key);  // below, with the key names
std::u16string KeyOf(kbm::Input key) {
  if (key == kbm::kNoInput) return u"";
  if (const char16_t g = prompt_icons::KeyGlyph(key, prompt_icons::SlotSize::kCard)) return std::u16string(1, g);
  return KeyName(key);
}
std::u16string Key(kbm::Action action) {
  const kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
  if (!driver) return u"";
  for (const kbm::Input key : driver->bindings().keys[size_t(action)]) {
    if (key != kbm::kNoInput) return KeyOf(key);
  }
  return u"";
}
std::u16string Pad(std::string_view name) {
  if (const char16_t g = prompt_icons::ButtonGlyph(name, prompt_icons::SlotSize::kCard)) {
    return std::u16string(1, g);
  }
  return Utf16(std::string(name));
}
// THE DEVICE IN USE (2026-12-15, playtest: "Simple Spinning tells you the
// controller's button AND the key: show only what the player is using").
// True = the menu's player plays on the keyboard and used it last (the
// prompts show keys, prompt_icons::KeysShown); else their controller.
bool OnKeys(const Env& e) {
  const kbm::PlayerAssignment* players = kbm::PlayerAssignment::Get();
  const int p = e.player >= 0 && e.player < 4 ? e.player : 0;
  if (players && !players->KeyboardAnswersFor(uint32_t(p))) return false;
  return prompt_icons::KeysLookFor(p);
}
// The key for a move on keys (the controller's button when it has none),
// the controller's button on a controller.
std::u16string PadOrKey(const Env& e, std::string_view pad, kbm::Action action) {
  const std::u16string key = Key(action);
  return OnKeys(e) && !key.empty() ? key : Pad(pad);
}

Row FrameRateRow() {
  Row r;
  r.label = tr(u"Frame-rate Cap");
  r.values = [](Env&) {
    std::vector<std::u16string> out;
    for (int c : CapList()) {
      out.push_back(c == 30 ? tr(u"30 (original)") : c == 0 ? tr(u"Unlimited") : Utf16(std::to_string(c)));
    }
    return out;
  };
  r.get = [](Env&) {
    const auto caps = CapList();
    return int(std::find(caps.begin(), caps.end(), REXCVAR_GET(fps_cap)) - caps.begin());
  };
  r.set = [](Env&, int i) {
    const auto caps = CapList();
    if (i >= 0 && i < int(caps.size())) SetFlag("fps_cap", std::to_string(caps[size_t(i)]));
  };
  r.describe = [](Env&, int) {
    return std::u16string(tr(u"The original runs at 30."));
  };
  r.warn = [](Env&, int i) {
    const auto caps = CapList();
    const int c = i >= 0 && i < int(caps.size()) ? caps[size_t(i)] : 30;
    return c == 0 || c > 60 ? std::u16string(tr(u"Above 60, jumps and timings may feel different."))
                            : std::u16string();
  };
  return r;
}

// Four steps from "only the Xbox imitation" to "only ours". Emulated Only
// (the --emulated_only flag) keeps the native renderer idle and F9 / F8
// locked; it's read whenever it's asked, so it switches live too.
enum Renderer { kEmulatedOnly, kEmulated, kNative, kNativeOnly };

Row RendererRow() {
  Row r;
  r.label = tr(u"Renderer");
  // Without a native renderer (not Vulkan) there is one value.
  auto none = [] { return !g_hooks.native_shown; };
  // The default session (renderer = "native", system/command_ring.h): the
  // emulated GPU gets no commands: one value, Native Only. The four choices
  // only with the launch option renderer = "emulated".
  // (Index 0 then; Dual Mode's X is only offered on Emulated / Native.)
  auto ring = [] { return command_ring::Wanted(); };
  r.values = [none, ring](Env&) {
    if (ring()) return std::vector<std::u16string>{tr(u"Native Only")};
    if (none()) return std::vector<std::u16string>{tr(u"Emulated")};
    return std::vector<std::u16string>{tr(u"Emulated Only"), tr(u"Emulated"), tr(u"Native"), tr(u"Native Only")};
  };
  r.get = [none, ring](Env&) {
    if (none() || ring()) return 0;
    if (g_hooks.emulated_only && g_hooks.emulated_only()) return int(kEmulatedOnly);
    if (!g_hooks.native_shown()) return int(kEmulated);
    return int(REXCVAR_GET(native_only) ? kNativeOnly : kNative);
  };
  r.set = [none, ring](Env&, int i) {
    if (none() || ring()) return;
    // The flags first: showing a picture also turns the emulated GPU's
    // drawing on / off by them (NativeRenderer::UpdateEmulatedDrawing).
    SetFlag("emulated_only", i == kEmulatedOnly ? "true" : "false");
    SetFlag("native_only", i == kNativeOnly ? "true" : "false");
    g_hooks.show_native(i == kNative || i == kNativeOnly);
    if (g_hooks.emulated_drawing) g_hooks.emulated_drawing();
  };
  r.describe = [none, ring](Env&, int i) -> std::u16string {
    if (ring()) {
      // (No flag name here: the game font has no underscore glyph.)
      return tr(u"The port reads the game's graphics commands itself this session (a launch "
                u"setting): only its own renderer can show the picture.");
    }
    // The Tools menu (F1 -> Switch renderer) switches the picture between the
    // two renderers (not with Emulated Only: the port's renderer is off then).
    // Was F9 until 2026-10-29 (ui/tools_menu.h).
    const std::u16string tools = KeyOf(kbm::ParseInput("F1"));
    if (none()) return tr(u"Imitates the Xbox 360's graphics chip. The heaviest.");
    switch (i) {
      // TR: {0} = the picture of the key that opens the Tools menu (F1).
      case kEmulatedOnly:
        return trf(tr(u"Only the imitated Xbox 360 graphics chip: the port's own renderer stays off, and the {0} "
                      u"Tools menu doesn't switch."), {tools});
      // TR: {0} = the picture of the key that opens the Tools menu (F1).
      case kEmulated:
        return trf(tr(u"The Xbox 360's graphics chip, imitated step by step: looks like the original. The {0} "
                      u"Tools menu switches to the port's renderer."), {tools});
      // TR: {0} = the picture of the key that opens the Tools menu (F1).
      case kNative:
        return trf(tr(u"The port's own renderer, made for PC. The imitation keeps drawing behind it: the {0} "
                      u"Tools menu switches back at once."), {tools});
      default: return tr(u"The port's own renderer. The lightest.");
    }
  };
  r.warn = [none, ring](Env&, int i) {
    if (ring()) return std::u16string();  // the default: no warning
    return !none() && (i == kNative || i == kNativeOnly)
               ? std::u16string(tr(u"Still being finished: an effect may look wrong."))
               : std::u16string();
  };
  return r;
}

// Renderer's X: DUAL MODE (= F8): a second window with the native picture
// next to the emulated one in the main window. Offered on Emulated and
// Native (both renderers draw there; Native Only turns the emulated one off,
// Emulated Only the native one).
void AddDualMode(Row& r) {
  r.x_label = tr(u"Dual Mode");
  r.x_shown = [](Env&, int i) {
    return g_hooks.toggle_dual && g_hooks.native_shown && (i == kEmulated || i == kNative);
  };
  r.x_action = [](Env&) { g_hooks.toggle_dual(); };
}

// BRIGHTNESS (SDK patch 0015): 11 steps, a power of 2^(-step / 10) on the
// game's display gamma ramp (+5 = 0.71: shadows brighter; -5 = 1.41). The
// guide is the original's calibration grey scale (its screen said to turn the
// TV's brightness until the darkest squares can just be told apart).
constexpr int kBrightnessSteps = 5;

int BrightnessStep() {
  const std::string value = rex::cvar::GetFlagByName("gamma_ramp_power");
  const double power = value.empty() ? 1.0 : std::strtod(value.c_str(), nullptr);
  if (!(power > 0.0)) return 0;
  return std::clamp(int(std::lround(-10.0 * std::log2(power))), -kBrightnessSteps, kBrightnessSteps);
}

Row BrightnessRow() {
  Row r;
  r.label = tr(u"Brightness");
  r.guide = true;
  r.values = [](Env&) {
    std::vector<std::u16string> out;
    for (int step = -kBrightnessSteps; step <= kBrightnessSteps; ++step) {
      out.push_back(step == 0   ? std::u16string(tr(u"0 (original)"))
                    : step > 0  ? u"+" + Utf16(std::to_string(step))
                                : Utf16(std::to_string(step)));
    }
    return out;
  };
  r.get = [](Env&) { return BrightnessStep() + kBrightnessSteps; };
  r.set = [](Env&, int i) {
    const int step = i - kBrightnessSteps;
    SetFlag("gamma_ramp_power", step == 0 ? "1.0" : fmt::format("{:.4f}", std::exp2(-step / 10.0)));
  };
  r.describe = [](Env&, int) {
    return std::u16string(tr(u"Raise it until the darkest squares can just be told apart."));
  };
  return r;
}

// V-SYNC (frame_rate.h): pictures wait for the monitor's refresh (present
// mode FIFO) and the game runs at most at its refresh rate. The swapchain
// picks its mode when it's made: made again right away (Hooks::refresh_present).
Row VsyncRow() {
  Row r = OnOffRow(tr(u"V-sync"), "present_vsync", tr(u"On"), tr(u"Off"),
                   tr(u"Matches your monitor: whole pictures only, no tearing, and the game runs at "
                   u"most at its refresh rate."),
                   tr(u"Pictures show the moment they're ready: the least delay, but the picture can "
                   u"tear."),
                   /*off_first=*/true);
  const auto set = r.set;
  r.set = [set](Env& e, int i) {
    set(e, i);
    frame_rate::ApplyVsyncPresentMode();
    if (g_hooks.refresh_present) g_hooks.refresh_present();
  };
  return r;
}

// FPS COUNTER (fps_overlay.h): the port's own, in three styles.
Row FpsCounterRow() {
  Row r;
  r.label = tr(u"FPS Counter");
  r.values = [](Env&) {
    return std::vector<std::u16string>{tr(u"Off"), tr(u"Simple"), tr(u"Average"), tr(u"Detailed")};
  };
  r.get = [](Env&) { return std::clamp(int(rex::cvar::Query<int32_t>("fps_overlay")), 0, 3); };
  r.set = [](Env&, int i) { SetFlag("fps_overlay", std::to_string(i)); };
  r.describe = [](Env&, int i) -> std::u16string {
    switch (i) {
      case 0: return std::u16string();
      case 1: return tr(u"Frames per second.");
      case 2: return tr(u"Also the average and the slowest 1 %.");
      default: return tr(u"Also how long a frame takes, and where the time goes.");
    }
  };
  return r;
}

Row FpsPositionRow() {
  Row r;
  r.label = tr(u"FPS Position");
  r.values = [](Env&) {
    return std::vector<std::u16string>{tr(u"Top Left"), tr(u"Top Centre"), tr(u"Top Right"), tr(u"Bottom Left"),
                                       tr(u"Bottom Right")};
  };
  r.get = [](Env&) {
    return std::clamp(int(rex::cvar::Query<int32_t>("fps_overlay_position")), 0, 4);
  };
  r.set = [](Env&, int i) { SetFlag("fps_overlay_position", std::to_string(i)); };
  r.describe = [](Env&, int) {
    return std::u16string(std::u16string());
  };
  return r;
}

// HUD SIZE (ui/hud_scale.h, findings/53): 30-100 %, each HUD part shrinks
// toward its own screen corner; and the extra shrink while players 3-4 play.
constexpr int kHudSizes[] = {30, 40, 50, 60, 70, 80, 90, 100};

Row HudSizeRow() {
  Row r;
  r.label = tr(u"HUD Size");
  r.values = [](Env&) {
    std::vector<std::u16string> v;
    for (int size : kHudSizes) {
      const std::string text = std::to_string(size) + "%";
      v.emplace_back(text.begin(), text.end());
    }
    return v;
  };
  r.get = [](Env&) {
    const int now = rex::cvar::Query<int32_t>("hud_size");
    int best = 0;  // the nearest offered size (a value set by hand in the file)
    for (int i = 0; i < int(std::size(kHudSizes)); ++i) {
      if (std::abs(kHudSizes[i] - now) < std::abs(kHudSizes[best] - now)) best = i;
    }
    return best;
  };
  r.set = [](Env&, int i) { SetFlag("hud_size", std::to_string(kHudSizes[i])); };
  r.describe = [](Env&, int i) -> std::u16string {
    return i == int(std::size(kHudSizes)) - 1
               ? std::u16string()
               : tr(u"Each piece shrinks toward its own corner.");
  };
  return r;
}

Row HudFourPlayersRow() {
  return OnOffRow(tr(u"Smaller for 3-4 Players"), "hud_smaller_four_players", tr(u"On"), tr(u"Off"),
                  tr(u"With 3-4 players the HUD is at most 80% so four corners fit."),
                  tr(u"The HUD keeps its size with any number of players."));
}

// WINDOW MODE (ui/window_mode.h, findings/50): Windowed, Fullscreen (always
// the borderless kind: a window covering the monitor at its own mode, quick
// to switch away, the same on every system) or Borderless Window (an ordinary
// window without a border over the monitor: other windows and overlays sit
// on top of it; window_mode.h "BORDERLESS WINDOW").
Row WindowModeRow() {
  Row r;
  r.label = tr(u"Window Mode");
  r.values = [](Env&) {
    return std::vector<std::u16string>{tr(u"Windowed"), tr(u"Fullscreen"), tr(u"Borderless Window")};
  };
  r.get = [](Env&) { return int(window_mode::Current()); };
  r.set = [](Env&, int i) {
    const auto mode = i == 1 ? window_mode::Mode::kFullscreen
                      : i == 2 ? window_mode::Mode::kBorderlessWindow
                               : window_mode::Mode::kWindowed;
    window_mode::Set(mode, [](const char* name, const std::string& value) { SetFlag(name, value); });
  };
  r.describe = [](Env&, int i) -> std::u16string {
    if (i == 0) return std::u16string();
    if (i == 1) return std::u16string();
    return tr(u"A window without a border that fills the monitor. Switching programs and overlays work as in a window.");
  };
  return r;
}

// A monitor's name as the game font can write it: plain letters only (a long
// one scrolls in its row: options_menu.cpp FitRowTexts).
std::u16string MonitorName(const std::string& name) {
  std::u16string out;
  for (const char c : name) {
    if (c >= 0x20 && c < 0x7F) out += char16_t(c);
  }
  while (!out.empty() && out.back() == u' ') out.pop_back();
  // (No cut at 16 letters any more: a long value scrolls in its row, FitRowTexts.)
  return out.empty() ? std::u16string(tr(u"Monitor")) : out;
}

// MONITOR (ui/window_mode.h): the SDK's monitor flag, 0 = Automatic, 1..N =
// the connected monitors (SDL's order), read again each time it's shown.
Row MonitorRow() {
  Row r;
  r.label = tr(u"Monitor");
  r.values = [](Env&) {
    window_mode::RefreshDisplays();  // monitors plugged in since: next time
    const auto displays = window_mode::Displays();
    std::vector<std::u16string> values{tr(u"Automatic")};
    for (size_t i = 0; i < displays.size(); ++i) {
      values.push_back(Utf16(std::to_string(i + 1)) + u": " + MonitorName(displays[i].short_name));
    }
    // A monitor picked earlier that isn't connected now keeps its place.
    const int now = int(rex::cvar::Query<int32_t>("monitor"));
    while (now >= int(values.size())) {
      // TR: {0} = the monitor's number.
      values.push_back(trf(tr(u"{0}: Not Connected"), {Utf16(std::to_string(values.size()))}));
    }
    return values;
  };
  r.get = [](Env&) { return std::max(0, int(rex::cvar::Query<int32_t>("monitor"))); };
  r.set = [](Env&, int i) {
    SetFlag("monitor", std::to_string(std::max(0, i)));
    window_mode::AfterChange();
  };
  r.describe = [](Env&, int i) -> std::u16string {
    if (i == 0) return std::u16string();
    if (i > int(window_mode::Displays().size())) {
      return tr(u"Not connected: the game stays on its current monitor.");
    }
    return std::u16string();
  };
  return r;
}

// ---------------------------------------------------------------------------
// Graphics: the picture's effects (effects/post_effects.h)
// ---------------------------------------------------------------------------

// A row for an int port flag whose values are 0..N-1, one label each.
Row LevelRow(std::u16string label, const char* flag, std::vector<std::u16string> values,
             std::vector<std::u16string> texts) {
  Row r;
  r.label = std::move(label);
  const int top = int(values.size()) - 1;
  r.values = [values](Env&) { return values; };
  r.get = [flag, top](Env&) { return std::clamp(int(rex::cvar::Query<int32_t>(flag)), 0, top); };
  r.set = [flag](Env&, int i) { SetFlag(flag, std::to_string(i)); };
  r.describe = [texts](Env&, int i) {
    return i >= 0 && i < int(texts.size()) ? texts[size_t(i)] : std::u16string();
  };
  return r;
}

// Rows only the native renderer draws: GREYED OUT while the main window
// shows the emulated picture (Row::unavailable), with the way to turn it on.
void NeedsNative(Row& r) {
  r.unavailable = [](Env&) {
    const bool native = g_hooks.native_shown && g_hooks.native_shown();
    return native ? std::u16string()
                  : std::u16string(tr(u"Needs the port's renderer: set Renderer to Native on the Graphics tab."));
  };
}

// WIDESCREEN (native/widescreen.h): a window wider than 16:9 shows more at
// the sides. Only with the port's picture drawn alone (Renderer: Native
// Only): the emulated picture is always 16:9.
void NeedsNativeOnly(Row& r) {
  r.unavailable = [](Env&) {
    const bool native = g_hooks.native_shown && g_hooks.native_shown();
    return native && rex::cvar::Query<bool>("native_only")
               ? std::u16string()
               : std::u16string(tr(u"Needs Renderer: Native Only on the Graphics tab."));
  };
}

// ASPECT RATIO (native/widescreen.h): the picture's shape. Wider than 16:9
// = more of the world at the sides (the top and bottom stay the game's).
Row AspectRatioRow() {
  // Shown NARROWEST FIRST (2026-12-14): Match Window, 4:3, 16:9, 21:9, 32:9.
  // The flag keeps its numbers (0 window, 1 16:9, 2 21:9, 3 32:9, 4 4:3: 4:3
  // came last, and settings files already hold the others), so the row maps
  // its places to them.
  static constexpr int kFlagOf[5] = {0, 4, 1, 2, 3};
  Row r = LevelRow(tr(u"Aspect Ratio"), "aspect_ratio",
                   {tr(u"Match Window"), tr(u"4:3"), tr(u"16:9 (original)"), tr(u"21:9"), tr(u"32:9")},
                   {tr(u"A wider window shows more of the world. Nothing is stretched."),
                    tr(u"The game's own mode for old 4:3 TVs."),
                    tr(u"The original shape. Wider windows get black bars."),
                    tr(u"More of the world at the sides. Nothing is stretched."),
                    tr(u"Much more of the world at the sides.")});
  r.get = [](Env&) {
    const int flag = int(rex::cvar::Query<int32_t>("aspect_ratio"));
    for (int i = 0; i < 5; ++i) {
      if (kFlagOf[i] == flag) return i;
    }
    return 0;
  };
  r.set = [](Env&, int i) { SetFlag("aspect_ratio", std::to_string(kFlagOf[std::clamp(i, 0, 4)])); };
  NeedsNativeOnly(r);
  return r;
}

Row WidescreenHudRow() {
  Row r = LevelRow(tr(u"Widescreen HUD"), "widescreen_hud", {tr(u"In Place"), tr(u"Screen Edges")},
                   {tr(u"Wide pictures: the HUD stays where it is at 16:9."),
                    tr(u"Wide pictures: the HUD moves out to the screen's corners.")});
  NeedsNativeOnly(r);
  return r;
}

// MOVIE SIDES (native_renderer.cpp, flag movie_sides): what fills the sides
// of a 16:9 movie in a wider picture; Blurred / Aurora also narrow the 3D
// cutscenes to their 16:9 framing with the same sides (present.frag).
Row MovieSidesRow() {
  Row r = LevelRow(tr(u"Movie Sides"), "movie_sides", {tr(u"Black"), tr(u"Blurred"), tr(u"Aurora")},
                   {tr(u"Wide pictures: black bars beside movies."),
                    tr(u"Wide pictures: a blurred copy beside movies and cutscenes."),
                    tr(u"Wide pictures: the movie's edge colours glow beside it.")});
  NeedsNativeOnly(r);
  return r;
}

// MOTION BLUR (findings/34): ours (the 360 game has none), native only.
Row MotionBlurRow() {
  Row r = LevelRow(tr(u"Motion Blur"), "motion_blur", {tr(u"Off (original)"), tr(u"Low"), tr(u"Medium"), tr(u"High")},
                   {std::u16string(),
                    tr(u"The scenery smears a little when the camera moves. Players stay sharp."),
                    tr(u"More smear when the camera moves. Players stay sharp."),
                    tr(u"A strong smear. Players stay sharp.")});
  NeedsNative(r);
  return r;
}

// RENDER RESOLUTION (findings/45): how many pixels the native renderer draws
// the game with, native only. The flag holds the picture's HEIGHT (-1 = the
// window's, effects/post_effects.cpp); the width follows the aspect ratio, so
// each choice shows the real size at the shape in use (2560 x 1080 at 21:9).
// 480 and 540 (2026-12-22): below the Xbox 360's own 720 rows, for small
// GPUs (issue #42: a GeForce 920M is held back by its GPU even at 720p);
// 480p draws under half of 720p's pixels (findings/57 s.20).
constexpr int kRenderHeights[] = {-1, 480, 540, 720, 900, 1080, 1440, 1800, 2160};

std::u16string SizeText(int height) {
  const int width = int(std::lround(height * widescreen::CurrentAspect()));
  const std::string text = std::to_string(width) + " x " + std::to_string(height);
  return std::u16string(text.begin(), text.end());
}

Row RenderResolutionRow() {
  Row r;
  r.label = tr(u"Resolution");
  r.values = [](Env&) {
    std::vector<std::u16string> v;
    for (int h : kRenderHeights) {
      if (h < 0) {
        v.push_back(trf(tr(u"Match Window ({0})"), {SizeText(native::RenderHeightSettingFor(-1))}));
      } else if (h == 720) {
        v.push_back(trf(tr(u"{0} (original)"), {SizeText(h)}));
      } else {
        v.push_back(SizeText(h));
      }
    }
    return v;
  };
  r.get = [](Env&) {
    const int now = rex::cvar::Query<int32_t>("render_resolution");
    if (now < 0) return 0;
    const int height = native::RenderHeightSettingFor(now);
    int best = 1;  // the nearest offered height (one set by hand in the file)
    for (int i = 1; i < int(std::size(kRenderHeights)); ++i) {
      if (std::abs(kRenderHeights[i] - height) < std::abs(kRenderHeights[best] - height)) best = i;
    }
    return best;
  };
  r.set = [](Env&, int i) { SetFlag("render_resolution", std::to_string(kRenderHeights[i])); };
  r.describe = [](Env&, int i) -> std::u16string {
    const int h = kRenderHeights[i];
    if (h < 0) return tr(u"The window's own size. Heavy on big screens.");
    if (h == 720) return tr(u"The Xbox 360's size.");
    if (h < 720) return tr(u"Below the Xbox 360's size: a softer picture, much lighter for small GPUs.");
    if (h <= 1080) return std::u16string();
    if (h <= 1440) return std::u16string();
    return tr(u"The heaviest.");
  };
  NeedsNative(r);
  return r;
}

// RENDER SCALE (2026-12-22): a percentage of the Resolution above actually
// drawn (render_scale), scaled up to the window. For small GPUs: 50% is a
// quarter of the pixels. The value shows the size it draws.
constexpr int kRenderScales[] = {50, 60, 67, 75, 80, 90, 100};

Row RenderScaleRow() {
  Row r;
  r.label = tr(u"Render Scale");
  r.values = [](Env&) {
    std::vector<std::u16string> v;
    const int base = native::RenderHeightSettingFor(rex::cvar::Query<int32_t>("render_resolution"));
    for (int p : kRenderScales) {
      const std::string percent = std::to_string(p) + "%";
      const std::u16string text(percent.begin(), percent.end());
      v.push_back(p == 100 ? trf(tr(u"{0} (full)"), {text})
                           : trf(tr(u"{0} ({1})"), {text, SizeText(std::max(base * p / 100, std::min(base, 200)))}));
    }
    return v;
  };
  r.get = [](Env&) {
    const int now = rex::cvar::Query<int32_t>("render_scale");
    int best = 0;  // the nearest offered percentage (one set by hand in the file)
    for (int i = 1; i < int(std::size(kRenderScales)); ++i) {
      if (std::abs(kRenderScales[i] - now) < std::abs(kRenderScales[best] - now)) best = i;
    }
    return best;
  };
  r.set = [](Env&, int i) { SetFlag("render_scale", std::to_string(kRenderScales[i])); };
  r.describe = [](Env&, int i) -> std::u16string {
    if (kRenderScales[i] == 100) return std::u16string();
    return tr(u"Draws fewer pixels and scales the picture up to the window: much lighter for small GPUs, softer. "
              "Sharpening helps.");
  };
  NeedsNative(r);
  return r;
}

// ANTI-ALIASING (findings/35): the MSAA sample count of the game's
// multisampled 3D surfaces, native only. Values up to what this GPU can do
// (they're in order, so the list is just cut).
Row AntiAliasingRow() {
  Row r = LevelRow(tr(u"Anti-aliasing"), "anti_aliasing", {tr(u"Off"), tr(u"2x (original)"), tr(u"4x"), tr(u"8x")},
                   {tr(u"Jagged edges. The lightest."),
                    tr(u"Like the Xbox 360."),
                    std::u16string(),
                    tr(u"The heaviest.")});
  const auto all = r.values;
  r.values = [all](Env& e) {
    auto values = all(e);
    const int max = native::MaxSurfaceSamples();
    const size_t keep = max >= 8 ? 4 : max >= 4 ? 3 : max >= 2 ? 2 : 1;
    values.resize(std::min(values.size(), keep));
    return values;
  };
  NeedsNative(r);
  return r;
}

// SMOOTH LEAVES AND FENCES (findings/35 s.3): the cut-out shapes' edges (alpha
// tested, so the multisampling can't smooth them) get coverage from their
// alpha, native only; needs anti-aliasing on.
Row SmoothCutoutsRow() {
  Row r = LevelRow(tr(u"Smooth Leaves"), "smooth_cutouts", {tr(u"Off (original)"), tr(u"On")},
                   {tr(u"Leaves, fences and other cut-out shapes keep their hard, shimmering edges, like the "
                    u"original game."),
                    tr(u"Smooths the edges of leaves, fences and other cut-out shapes. Needs Anti-aliasing "
                    u"on.")});
  NeedsNative(r);
  return r;
}

// TEXTURE SHARPNESS (findings/36): a more detailed mip level for the
// mipmapped textures (the native renderer's samplers), native only.
Row TextureSharpnessRow() {
  Row r = LevelRow(tr(u"Texture Sharpness"), "texture_sharpness", {tr(u"Original"), tr(u"Sharper"), tr(u"Sharpest")},
                   {tr(u"Like the Xbox 360."),
                    tr(u"Crisper in the distance."),
                    tr(u"Crispest, with a little shimmer when moving.")});
  NeedsNative(r);
  return r;
}

// SHADOW SOFTNESS (findings/41): how wide the characters' soft shadows fade
// at their edge (the shadow material's blur), native only.
Row ShadowSoftnessRow() {
  Row r = LevelRow(tr(u"Shadow Softness"), "shadow_softness", {tr(u"Sharper"), tr(u"Original"), tr(u"Softer"), tr(u"Softest")},
                   {tr(u"Crisper shadow edges."),
                    tr(u"Like the Xbox 360."),
                    std::u16string(),
                    std::u16string()});
  NeedsNative(r);
  return r;
}

// PARTICLE RESOLUTION (findings/14 s.8): see-through glows, smoke and mist
// drawn into a half- or quarter-size layer, then put on the picture
// (native_renderer.cpp "PARTICLE LAYER"). Where many overlap (waterfalls,
// explosions, enemies vanishing) that is most of a small GPU's work. Native only.
Row ParticleResolutionRow() {
  Row r = LevelRow(tr(u"Particle Resolution"), "particle_resolution", {tr(u"Full (original)"), tr(u"Half"), tr(u"Quarter")},
                   {std::u16string(),
                    tr(u"Glows and smoke at half size: much lighter for the GPU, looks the same."),
                    tr(u"Lightest. Edges of mist and glows look a little blocky.")});
  NeedsNative(r);
  return r;
}

// WATER REFLECTIONS (world/far_objects.h): the scenery drawn a second time,
// upside down, for the water. Off = 9-15 % less work per frame near water.
Row WaterReflectionsRow() {
  // TR: Water Reflections: "Half Rate" = the mirror image is drawn every second frame.
  return LevelRow(tr(u"Water Reflections"), "water_reflections", {tr(u"Off"), tr(u"Half Rate"), tr(u"Full (original)")},
                  {tr(u"Plain water. Runs better near water on slow PCs."),
                   tr(u"The mirror image is drawn every second frame. Nearly the same look, less work."),
                   std::u16string()});
}

// SHARPENING (findings/41): a contrast-adaptive sharpening filter over the
// whole finished picture (our present pass), native only.
Row SharpeningRow() {
  Row r = LevelRow(tr(u"Sharpening"), "sharpening", {tr(u"Off (original)"), tr(u"Low"), tr(u"Medium"), tr(u"High")},
                   {std::u16string(),
                    std::u16string(),
                    std::u16string(),
                    tr(u"May look grainy in places.")});
  NeedsNative(r);
  return r;
}

// DEPTH OF FIELD (findings/15): the game's own gentle blur of the distance,
// scaled on the way into its renderer, so both pictures follow.
Row DepthOfFieldRow() {
  return LevelRow(tr(u"Depth of Field"), "depth_of_field", {tr(u"Off"), tr(u"Original"), tr(u"Strong")},
                  {std::u16string(),
                   tr(u"The distance is gently blurred."),
                   std::u16string()});
}

// ---------------------------------------------------------------------------
// Audio: the game's own volumes, kept in user/settings.toml (global_options.h:
// the same for every save, no longer read back from save files)
// ---------------------------------------------------------------------------

struct Volume {
  global_options::Volume which;
  uint32_t sound_bank, sound;  // 0 = no sound of its own
};

void SetStars(Env& e, const Volume& v, int stars) {
  SetFlag(global_options::VolumeFlag(v.which), std::to_string(stars));
  global_options::ApplyVolumes(e.ctx, e.base);
  if (!v.sound_bank) return;
  const uint32_t fe = FrontEnd(e.base);
  if (!fe) return;
  const PPCContext saved = e.ctx;
  e.ctx.r3.u64 = fe;
  e.ctx.r4.u64 = v.sound_bank;
  e.ctx.r5.u64 = v.sound;
  e.ctx.f1.f64 = 1.0;
  e.ctx.f2.f64 = 0.0;
  e.ctx.f3.f64 = 1.0;
  __imp__sub_82261800(e.ctx, e.base);
  e.ctx = saved;
}

Row VolumeRow(std::u16string label, Volume v, std::u16string text, bool music) {
  Row r;
  r.label = std::move(label);
  r.kind = Kind::kStars;
  r.get = [v](Env&) { return std::clamp(global_options::Stars(v.which), 0, 5); };
  r.set = [v](Env& e, int stars) { SetStars(e, v, stars); };
  r.describe = [text](Env&, int) { return text; };
  if (music) {
    r.focus = [](Env& e, bool on) {
      if (const uint32_t fe = FrontEnd(e.base)) {
        Call(on ? __imp__sub_822615D0 : __imp__sub_822615E8, e.ctx, e.base, fe);
      }
    };
  }
  return r;
}

// OUTPUT DEVICE (audio/sound_out.h): "System Default" (follows the system's
// own choice when it changes) or one device by name, read again each time the
// row is shown; a device picked earlier that's unplugged keeps its place.
// The value box gets a short name (filler words dropped; a long one scrolls);
// the card beside the rows the full one.
std::u16string DeviceName(std::string name) {
  // Filler that makes names too long for the box ("HD Audio Controller").
  for (const char* filler : {"High Definition Audio Controller ", "HD Audio Controller ",
                             "Audio Controller ", "Controller "}) {
    if (const size_t at = name.find(filler); at != std::string::npos) name.erase(at, std::strlen(filler));
  }
  // "Vendor/Chip rest" -> "Chip rest".
  if (const size_t slash = name.rfind('/'); slash != std::string::npos) name = name.substr(slash + 1);
  std::u16string out;
  for (const char c : name) {
    if (c >= 0x20 && c < 0x7F) out += char16_t(c);   // the game font: plain letters
  }
  while (!out.empty() && out.back() == u' ') out.pop_back();
  // (Was cut at 16 letters + "." for the value box. Since 2026-11-05 a long
  // value scrolls in its row instead: options_menu.cpp FitRowTexts.)
  return out.empty() ? std::u16string(tr(u"Device")) : out;
}

std::u16string FullName(const std::string& name) {
  std::u16string out;
  for (const char c : name) {
    if (c >= 0x20 && c < 0x7F) out += char16_t(c);
  }
  return out;
}

// The list as the row shows it: "" first (System Default), then the
// connected devices, then the chosen one if it isn't connected.
std::vector<std::string> DeviceChoices() {
  std::vector<std::string> list{""};
  for (const std::string& name : sound_out::PlaybackDevices()) list.push_back(name);
  const std::string chosen = rex::cvar::Query<std::string>("sound_device");
  if (!chosen.empty() && std::find(list.begin(), list.end(), chosen) == list.end()) {
    list.push_back(chosen);
  }
  return list;
}

Row OutputDeviceRow() {
  Row r;
  r.label = tr(u"Output Device");
  r.values = [](Env&) {
    const auto connected = sound_out::PlaybackDevices();
    std::vector<std::u16string> values;
    for (const std::string& name : DeviceChoices()) {
      if (name.empty()) {
        values.push_back(tr(u"System Default"));
      } else if (std::find(connected.begin(), connected.end(), name) == connected.end()) {
        values.push_back(tr(u"Not Connected"));
      } else {
        values.push_back(DeviceName(name));
      }
    }
    return values;
  };
  r.get = [](Env&) {
    const auto list = DeviceChoices();
    const std::string chosen = rex::cvar::Query<std::string>("sound_device");
    const auto it = std::find(list.begin(), list.end(), chosen);
    return it == list.end() ? 0 : int(it - list.begin());
  };
  r.set = [](Env&, int i) {
    const auto list = DeviceChoices();
    SetFlag("sound_device", i > 0 && i < int(list.size()) ? list[size_t(i)] : std::string());
    sound_out::Reopen();
  };
  r.describe = [](Env&, int i) -> std::u16string {
    const auto list = DeviceChoices();
    if (i <= 0 || i >= int(list.size())) {
      const std::string now = sound_out::CurrentDevice();
      // TR: {0} = the sound device's full name.
      return now.empty() ? tr(u"Follows the system's sound output.")
                         : trf(tr(u"Follows the system's sound output (now: {0})."),
                               {FullName(now)});
    }
    const auto connected = sound_out::PlaybackDevices();
    if (std::find(connected.begin(), connected.end(), list[size_t(i)]) == connected.end()) {
      // TR: {0} = the sound device's full name.
      return trf(tr(u"{0} isn't connected: the system's output plays instead."), {FullName(list[size_t(i)])});
    }
    // TR: {0} = the sound device's full name.
    return trf(std::u16string(), {FullName(list[size_t(i)])});
  };
  return r;
}

// SPEAKERS (audio/sound_out.h Speakers): how the game's 5.1 mix is laid out.
Row SpeakersRow() {
  Row r;
  r.label = tr(u"Speakers");
  r.values = [](Env&) {
    return std::vector<std::u16string>{tr(u"Automatic"), tr(u"Stereo"), tr(u"Headphones"),
                                       tr(u"5.1 Surround"), tr(u"7.1 Surround")};
  };
  r.get = [](Env&) { return std::clamp(int(rex::cvar::Query<int32_t>("sound_speakers")), 0, 4); };
  r.set = [](Env&, int i) {
    SetFlag("sound_speakers", std::to_string(std::clamp(i, 0, 4)));
    sound_out::Reopen();
  };
  r.describe = [](Env&, int i) -> std::u16string {
    switch (i) {
      case 1: return tr(u"Surround sound folded into two speakers.");
      case 2: return tr(u"Each side leaks a little into the other ear, like speakers in a room.");
      case 3: return tr(u"As the game mixes it.");
      case 4: return tr(u"The surround pair plays on the side and back speakers.");
      default: return tr(u"Your system fits the game's surround sound to your speakers.");
    }
  };
  return r;
}

// ---------------------------------------------------------------------------
// Controls
// ---------------------------------------------------------------------------

// The menu owner's controller slot (the front end's Invert Axis byte index),
// -1 = none.
int InvertAxisSlot(Env& e) {
  const uint32_t fe = FrontEnd(e.base);
  if (!fe) return -1;
  const int slot = int(Call(__imp__sub_82266130, e.ctx, e.base, fe, uint32_t(e.player)));
  return slot >= 0 && slot < 4 ? slot : -1;
}

Row InvertAxisRow() {
  Row r;
  r.label = tr(u"Invert Axis");
  r.values = [](Env&) { return std::vector<std::u16string>{tr(u"Off"), tr(u"On")}; };
  r.get = [](Env& e) {
    const int slot = InvertAxisSlot(e);
    return slot >= 0 && global_options::InvertAxis(slot) ? 1 : 0;
  };
  r.set = [](Env& e, int i) {
    const int slot = InvertAxisSlot(e);
    if (slot < 0) return;
    SetFlag(global_options::InvertAxisFlag(slot), i == 1 ? "true" : "false");
    global_options::ApplyInvertAxis(e.base, FrontEnd(e.base));
  };
  r.describe = [](Env&, int i) {
    return i == 1 ? std::u16string(std::u16string())
                  : std::u16string(std::u16string());
  };
  return r;
}

// ---------------------------------------------------------------------------
// Keyboard and mouse keys (the Controls tab; 2026-10-15)
// ---------------------------------------------------------------------------
// The keys themselves live in user/controls.toml (input/bindings.h), the
// same file the F6 window edits; the rows change them through the keyboard
// driver's copy (SetBindings: in effect at once) and write the file at every
// change, as F6 does. Only the moves you make IN PLAY are listed: the menus'
// keys (Enter, Esc, Backspace, Q / E, the arrows) stay as they are, so a
// player can never lock themselves out of the menus, and the controller's
// leftovers with no use in the game (D-pad, right stick, LB, stick clicks)
// stay in F6 only (playtest, 2026-10-15).

// The moves listed, in order, with what each does (one short sentence each).
struct KeyRowInfo {
  kbm::Action action;
  const char16_t* text;
  // The controller's way, a sentence around its picture {0}: "{0} up." (the
  // four moves), "lean {0} part of the way." (Walk). Null = the picture alone
  // (no full stop after a picture: it stood apart, playtest photo).
  const char16_t* way = nullptr;
};
constexpr KeyRowInfo kKeyRows[] = {
    {kbm::kMoveUp, trn(u"Move up."), trn(u"{0} up.")},
    {kbm::kMoveDown, trn(u"Move down."), trn(u"{0} down.")},
    {kbm::kMoveLeft, trn(u"Move left."), trn(u"{0} left.")},
    {kbm::kMoveRight, trn(u"Move right."), trn(u"{0} right.")},
    {kbm::kWalk, trn(u"Hold while moving to walk instead of run."), trn(u"lean {0} part of the way.")},
    {kbm::kSpin, trn(u"The spin attack.")},  // its controller line: SpinCard below
    {kbm::kJump, trn(u"Jump. Press again in the air to double jump.")},
    // Right after Jump: the key players need most after moving and jumping, and
    // the one the floating B over save totems and stunned titans shows.
    {kbm::kJack, trn(u"Use a save totem, or jump on a stunned titan. Again to get off.")},
    {kbm::kLightAttack, trn(u"A quick attack.")},
    {kbm::kHeavyAttack, trn(u"A strong attack.")},
    {kbm::kBlock, trn(u"Hold to block attacks.")},
    {kbm::kTitanSpecial, trn(u"Your titan's special attack.")},
    {kbm::kPocket, trn(u"Store your titan, and bring it back later.")},
    {kbm::kRightStickClick, trn(u"Switch between the original camera and the free one. Needs Camera Mode: Free Camera."), trn(u"click {0}.")},
    {kbm::kMap, trn(u"Open the map. In the pause menu: drop out (someone else stays in).")},
};

// "Light attack" -> "Light Attack", "Walk (hold)" -> "Walk (Hold)": the
// Options rows' Title Case.
std::u16string TitleCase(std::string_view s) {
  std::u16string out;
  bool start = true;
  for (const char c : s) {
    out.push_back(start && c >= 'a' && c <= 'z' ? char16_t(c - 'a' + 'A') : char16_t(c));
    start = c == ' ' || c == '(' || c == '-' || c == '/';
  }
  return out;
}

// A key's name in words, for where its picture can't be drawn (the font
// patch missing). Keys with WORDS on them are translated; letters, digits,
// F-keys and symbols stay as the keyboard prints them.
struct KeyWord {
  const char* label;          // kbm::InputLabel's English
  const char16_t* name;       // as the Options rows write it
};
constexpr KeyWord kKeyWords[] = {
    {"Left mouse", trcn("key name", u"Left Mouse")},     {"Right mouse", trcn("key name", u"Right Mouse")},
    {"Middle mouse", trcn("key name", u"Middle Mouse")}, {"Mouse 4 (back)", trcn("key name", u"Mouse 4 (Back)")},
    {"Mouse 5 (forward)", trcn("key name", u"Mouse 5 (Forward)")}, {"Wheel up", trcn("key name", u"Wheel Up")},
    {"Wheel down", trcn("key name", u"Wheel Down")},     {"Space", trcn("key name", u"Space")},
    {"Enter", trcn("key name", u"Enter")},               {"Backspace", trcn("key name", u"Backspace")},
    {"Caps Lock", trcn("key name", u"Caps Lock")},       {"Up arrow", trcn("key name", u"Up Arrow")},
    {"Down arrow", trcn("key name", u"Down Arrow")},     {"Left arrow", trcn("key name", u"Left Arrow")},
    {"Right arrow", trcn("key name", u"Right Arrow")},   {"Insert", trcn("key name", u"Insert")},
    {"Delete", trcn("key name", u"Delete")},             {"Home", trcn("key name", u"Home")},
    {"End", trcn("key name", u"End")},                   {"Page Up", trcn("key name", u"Page Up")},
    {"Page Down", trcn("key name", u"Page Down")},       {"Pause", trcn("key name", u"Pause")},
    {"Scroll Lock", trcn("key name", u"Scroll Lock")},   {"Num Lock", trcn("key name", u"Num Lock")},
    {"Print Screen", trcn("key name", u"Print Screen")}, {"Menu key", trcn("key name", u"Menu Key")},
};

std::u16string KeyName(kbm::Input key) {
  const std::string label = kbm::InputLabel(key);
  for (const KeyWord& w : kKeyWords) {
    if (label == w.label) return trc("key name", w.name);
  }
  return TitleCase(label);  // "Numpad 4", "F1", "Q": no words to translate
}

std::u16string NoKeyboard(Env&) {
  return kbm::KeyboardMouseDriver::Get() ? std::u16string()
                                         : std::u16string(tr(u"The keyboard and mouse are turned off."));
}

// The pictures in the game's button prompts (input/prompt_icons.h): one
// style for the keys, one for controllers. The prompts still follow the
// device used last (keys after a key press, buttons after a controller's).
Row KeyboardIconsRow() {
  Row r;
  r.label = tr(u"Keyboard Icons");
  r.values = [](Env&) { return std::vector<std::u16string>{tr(u"Light"), tr(u"Dark")}; };
  r.get = [](Env&) { return std::clamp(int(REXCVAR_GET(keyboard_icons)), 0, 1); };
  r.set = [](Env&, int i) { SetFlag("keyboard_icons", std::to_string(i)); };
  r.describe = [](Env&, int i) {
    // An example in the style now on (the slots follow it): Jump's key.
    const std::u16string example = Key(kbm::kJump);
    if (example.empty()) {
      return std::u16string(i == 1 ? std::u16string() : std::u16string());
    }
    // (no "." after a picture: it stood apart)
    // TR: {0} = a key's picture (Jump's key), drawn in this style.
    return trf(i == 1 ? tr(u"Dark keys in the button prompts, like {0}") : tr(u"Light keys in the button prompts, like {0}"),
               {example});
  };
  return r;
}

Row ControllerIconsRow() {
  Row r;
  r.label = tr(u"Controller Icons");
  r.values = [](Env&) {
    // The controllers' own names (DualSense = PlayStation 5's, DualShock =
    // PlayStation 4's, Joy-Con = Switch's) stay as they are in every language.
    return std::vector<std::u16string>{tr(u"Automatic"), u"Xbox 360", u"Xbox Series", u"DualSense",
                                       u"DualShock", u"Joy-Con"};
  };
  r.get = [](Env&) { return std::clamp(int(REXCVAR_GET(controller_icons)), 0, 5); };
  r.set = [](Env&, int i) { SetFlag("controller_icons", std::to_string(i)); };
  r.describe = [](Env&, int i) {
    // A short sentence, then the style's A B X Y pictures on a LINE OF THEIR
    // OWN under it (the card centres each line: the four sit in a row at the
    // bottom, not wrapped into the sentence). Playtest 2026-11-05: the old
    // two-sentence text was too long and the pictures broke across lines.
    const std::u16string buttons = Pad("A") + u"  " + Pad("B") + u"  " + Pad("X") + u"  " + Pad("Y");
    const std::u16string text = i == 0   ? tr(u"Matches the controller in use.")
                                : i == 1 ? tr(u"The game's own buttons.")
                                         : tr(u"Always these buttons.");
    return text + u"\n" + buttons;
  };
  return r;
}

Row DefaultKeysRow() {
  Row r;
  r.label = tr(u"Default Keys");
  r.kind = Kind::kAction;
  r.describe = [](Env&, int) {
    return std::u16string(tr(u"Every key back as it came."));
  };
  r.unavailable = NoKeyboard;
  r.confirm = tr(u"Revert Keybinds to Defaults?");
  r.activate = [](Env&) {
    kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
    if (!driver) return;
    // Who plays as which player stays: only the keys and the Spin / Walk
    // tunables go back.
    kbm::Bindings b = kbm::Bindings::Defaults();
    b.players = driver->bindings().players;
    driver->SetBindings(b);
    kbm::SaveBindings(b, kbm::ControlsFilePath());
    REXLOG_INFO("Options: every key back to its default");
  };
  return r;
}

// MOUSE AIMING (findings/47): how a keyboard-and-mouse player aims as a mask,
// and the Wii-style cursor in play (input/mouse_reticle.h, ui/wii_cursor.h).
Row MouseAimingRow() {
  Row r = LevelRow(tr(u"Mouse Aiming"), "mouse_reticle", {tr(u"Off"), tr(u"Reticle"), tr(u"Crosshair")},
                   {tr(u"The reticle moves with the movement keys."),
                    tr(u"Control the reticle with your mouse."),
                    tr(u"Like the Wii version: your mouse pointer becomes the Wii cursor. It pulls in mojo, and the "
                    u"reticle follows it.")});
  r.unavailable = NoKeyboard;
  return r;
}

// CURSOR FADES (ui/wii_cursor.cpp, 2026-11-08): the mouse cursor shows only
// after the mouse moves, hides at once on a controller press, and fades out
// after this long without a move.
Row CursorFadeRow() {
  Row r = LevelRow(tr(u"Cursor Fades"), "wii_cursor_fade", {tr(u"Never"), tr(u"After 1 s"), tr(u"After 3 s"), tr(u"After 5 s")},
                   {std::u16string(),
                    std::u16string(),
                    std::u16string(),
                    std::u16string()});
  r.unavailable = NoKeyboard;
  return r;
}

// VIBRATION (input/native_controllers.cpp, 2026-11-12): the controllers' rumble
// off, at the game's strength (Low, the default), or twice it (High). The
// original only had on / off (its own Vibration option, gone with the port's
// Options page).
Row VibrationRow() {
  Row r = LevelRow(tr(u"Vibration"), "vibration", {tr(u"Off"), tr(u"Low"), tr(u"High")},
                   {std::u16string(),
                    std::u16string(),
                    tr(u"Twice the original strength.")});
  const auto set = r.set;
  // Off stops a rumble that is running right now, not at the game's next one.
  r.set = [set](Env& e, int i) {
    set(e, i);
    if (i == 0) native_controllers::StopRumble();
  };
  return r;
}

// IN THE BACKGROUND (input/background_input.h, 2026-10-30): what a controller
// does while the game window isn't focused: keep playing, or the game pauses
// itself the moment the window loses the focus.
Row BackgroundInputRow() {
  Row r = OnOffRow(tr(u"Window Not Focused"), "background_input", tr(u"Keep Playing"), tr(u"Pause"),
                   tr(u"Controllers keep playing while another window is in front. The keyboard and mouse "
                      u"stop until you click back into the game."),
                   tr(u"The game pauses when its window loses focus."));
  // ONLINE: menus never pause a session (net/session_sync.h NON-PAUSING
  // MENUS): Pause opens the pause menu, the game goes on. Said under Pause.
  // TR: Options, "Window Not Focused" set to Pause: online play doesn't stop.
  r.warn = [](Env&, int i) {
    return i == 1 ? std::u16string(tr(u"The game keeps going online."))
                  : std::u16string();
  };
  const auto set = r.set;
  // SDL is told at once (its background-events hint), not at the next frame.
  r.set = [set](Env& e, int i) {
    set(e, i);
    background_input::Apply();
  };
  return r;
}

// Press once instead of holding (2027-01-01).
Row ToggleWalkRow() {
  Row r = OnOffRow(tr(u"Toggle Walk"), "toggle_walk", tr(u"On"), tr(u"Off"), u"", u"");
  r.describe = [](Env&, int i) {
    return std::u16string(i == 0 ? tr(u"Press the Walk key once to walk, again to run.") : tr(u"Hold the Walk key to walk."));
  };
  r.unavailable = NoKeyboard;
  return r;
}
Row ToggleBlockRow() {
  Row r = OnOffRow(tr(u"Toggle Block"), "toggle_block", tr(u"On"), tr(u"Off"), u"", u"");
  r.describe = [](Env& e, int i) {
    const std::u16string button = OnKeys(e) ? std::u16string() : Pad("RT");
    if (button.empty()) {
      return std::u16string(i == 0 ? tr(u"Press the Block key once to block, again to stop.") : tr(u"Hold the Block key to block."));
    }
    // TR: {0} = the RT button's picture.
    return i == 0 ? trf(tr(u"Press {0} once to block, again to stop."), {button})
                  // TR: {0} = the RT button's picture.
                  : trf(tr(u"Hold {0} to block."), {button});
  };
  return r;
}

// BUMPERS AND TRIGGERS SWAPPED (2027-01-01, gameplay/game_mods.cpp).
Row SwapShouldersRow() {
  return OnOffRow(tr(u"Bumpers and Triggers"), "swap_bumpers_triggers", tr(u"Swapped"), tr(u"Original"),
                  tr(u"Each bumper does what its trigger did, and the other way around. Menus keep theirs."), u"");
}

std::vector<Row> ControlsRows() {
  std::vector<Row> rows{InvertAxisRow(), VibrationRow(), BackgroundInputRow(), ToggleWalkRow(), ToggleBlockRow(),
                        SwapShouldersRow(),
                        Heading(tr(u"Mouse")), MouseAimingRow(), CursorFadeRow(),
                        Heading(tr(u"Button Pictures")), ControllerIconsRow(), KeyboardIconsRow()};
  // The keys start under a heading of their own.
  rows.push_back(Heading(tr(u"Keyboard and Mouse Keys")));
  for (const KeyRowInfo& k : kKeyRows) {
    Row r;
    r.label = ActionName(k.action);
    r.kind = Kind::kKey;
    r.key_action = k.action;
    r.describe = [k](Env& e, int) -> std::u16string {
      // On keys: what the move does only (the key is the row's value).
      if (k.action == kbm::kWalk && rex::cvar::Query<bool>("toggle_walk")) return std::u16string(tr(u"Press to walk, again to run."));
      if (k.action == kbm::kBlock && rex::cvar::Query<bool>("toggle_block")) return std::u16string(tr(u"Press to block, again to stop."));
      if (OnKeys(e)) return std::u16string(tr(k.text));
      // The controller's button as a picture in the Controller Icons style
      // (Pad: a card-sized picture), its way around it ("[stick] up.").
      std::u16string way;
      if (k.action == kbm::kSpin) {
        // Simple Spinning on: LB too (the stick still works).
        // TR: {0} = the LB button's picture, {1} = the left stick's picture.
        way = rex::cvar::Query<bool>("simple_spinning") ? trf(tr(u"{0}, or circle {1}"), {Pad("LB"), Pad("Left stick")})
                                                        // TR: {0} = the left stick's picture.
                                                        : trf(tr(u"circle {0}"), {Pad("Left stick")});
      } else {
        // (The stick's click has no picture of its own: the stick's, "click" before it.)
        const std::u16string pad = Pad(k.action == kbm::kRightStickClick ? "Right stick" : kbm::Info(k.action).pad);
        way = k.way ? trf(tr(k.way), {pad}) : pad;
      }
      // TR: {0} = what the move does (a sentence above), {1} = how a controller does it, with its picture.
      return trf(tr(u"{0} Controller: {1}"), {tr(k.text), way});
    };
    r.unavailable = NoKeyboard;
    // The Spin key works only with Simple Spinning (Options -> Gameplay):
    // while it's off the row is GREYED (it can't be rebound: the key does
    // nothing) and the card says how to spin instead (playtest, 2026-10-15).
    if (k.action == kbm::kSpin) {
      r.unavailable = [](Env& env) {
        const std::u16string keyboard = NoKeyboard(env);
        if (!keyboard.empty()) return keyboard;
        return rex::cvar::Query<bool>("simple_spinning")
                   ? std::u16string()
                   // TR: {0} = the left stick's picture.
                   : trf(tr(u"To spin, circle a controller's {0}, or turn on Simple Spinning (Gameplay tab) to spin "
                            u"with this key."), {Pad("Left stick")});
      };
    }
    rows.push_back(std::move(r));
  }
  rows.push_back(DefaultKeysRow());
  return rows;
}

// ---------------------------------------------------------------------------
// The tabs
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Gameplay: GAME MODIFICATIONS (gameplay/game_mods.h, 2026-10-15). Changes to
// the original game's rules; every row's first value is the original.
// ---------------------------------------------------------------------------

// A rule of the online session (net/lobby.h THE SESSION'S RULES) greys its
// row out while a session is open: the host learns where it was set, a
// guest that only the host could (empty text = not online, row usable).
std::u16string SessionRuleReason() {
  if (!net::Active()) return std::u16string();
  // TR: Options, a greyed row during an online session, seen by the HOST:
  // TR: "Session Settings" = Play Online -> Host Game -> Session Settings (same words as there).
  if (net::IsHost()) return std::u16string(tr(u"Set in Session Settings before hosting."));
  // TR: Options, a greyed row during an online session, seen by a GUEST.
  return std::u16string(tr(u"Only the host can change this setting."));
}

// The two rows Gameplay and the online Session Settings share.
Row FriendlyFireRow() {
  return OnOffRow(tr(u"Friendly Fire"), "friendly_fire", tr(u"On"), tr(u"Off"),
                  tr(u"Players' attacks hurt each other."),
                  tr(u"A partner's hits do nothing."));
}
Row PartnerHitsRow() {
  return OnOffRow(tr(u"Partner Hits"), "friendly_hits_break_combo", tr(u"End Combos"), tr(u"Keep Combos"),
                  tr(u"A partner's hit ends your combo."),
                  std::u16string());
}

// Bosses and the number of players (cheats/cheats.cpp BossShare; 2027-01-01).
Row BossHealthRow() {
  Row r = OnOffRow(tr(u"Boss Health"), "boss_health_by_players", tr(u"By Players"), tr(u"Original"),
                   tr(u"The more players are in when a boss fight starts, the more the boss can take."),
                   std::u16string(), /*off_first=*/true);
  r.unavailable = [](Env&) {
    return net::Active() && !net::IsHost() ? std::u16string(tr(u"The host decides this online.")) : std::u16string();
  };
  return r;
}

// Conversations with villagers (gameplay/talk_skip.h): Gameplay's row, and a
// rule of the online session since 2026-12-29 (a skip ends the conversation on
// every PC, so one player's choice would be everybody's).
Row SkipTalksRow() {
  Row row = OnOffRow(tr(u"Skip Conversations"), "skip_conversations", tr(u"On"), tr(u"Off"), u"", u"");
  row.describe = [](Env& e, int i) -> std::u16string {
    if (i == 1) return tr(u"Characters you talk to always finish what they say.");
    const std::u16string key = Key(kbm::kJump);
    // TR: {0} = the jump button's or key's picture.
    return trf(tr(u"{0} skips what a character you talk to is saying."), {OnKeys(e) && !key.empty() ? key : Pad("A")});
  };
  return row;
}

// SESSION SETTINGS (options_settings.h HostTabs).
std::vector<Row> HostRows() {
  Row access;
  // TR: Online Session Settings: who can join the host's session.
  access.label = tr(u"Who Can Join");
  // On Direct IP there is nothing to choose: no friends list, whoever has the
  // address can join. The row says that, greyed out; the Steam choice is kept.
  access.values = [](Env&) {
    if (net::lobby::WhoCanJoin() == net::lobby::kAnyone) {
      return std::vector<std::u16string>{net::lobby::AccessName(net::lobby::kAnyone)};
    }
    std::vector<std::u16string> names;
    for (int a = 0; a < net::lobby::kAccessChoices; ++a) names.push_back(net::lobby::AccessName(a));
    return names;
  };
  access.get = [](Env&) {
    const int now = net::lobby::WhoCanJoin();
    return now == net::lobby::kAnyone ? 0 : now;
  };
  access.set = [](Env&, int i) { SetFlag("online_access", std::to_string(i)); };
  access.describe = [](Env&, int i) -> std::u16string {
    if (net::lobby::WhoCanJoin() == net::lobby::kAnyone) return {};
    switch (i) {
      // TR: Online Session Settings, Who Can Join = Friends Only.
      case net::lobby::kFriendsOnly: return tr(u"Your Steam friends see your lobby in Join Game and can join it.");
      // TR: Online Session Settings, Who Can Join = Friends of Friends.
      case net::lobby::kFriendsOfFriends:
        return tr(u"Steam friends of any player in the lobby can join it too, without being your friend.");
      // TR: Online Session Settings, Who Can Join = Invite Only.
      default: return tr(u"Only players invited through Steam can join. Nobody else sees the lobby.");
    }
  };
  access.unavailable = [](Env&) {
    return net::lobby::WhoCanJoin() == net::lobby::kAnyone
               // TR: Online Session Settings, Who Can Join, greyed out: the network is Direct IP.
               ? std::u16string(tr(u"On Direct IP, anyone with your address can join."))
               : std::u16string();
  };
  Row players;
  // TR: Online Session Settings and the lobby: the most players in the session, the host included.
  players.label = tr(u"Max Players");
  players.values = [](Env&) { return std::vector<std::u16string>{u"1", u"2", u"3", u"4"}; };
  players.get = [](Env&) { return net::lobby::MaxPlayers() - 1; };
  players.set = [](Env&, int i) { SetFlag("online_max_players", std::to_string(i + 1)); };
  players.describe = [](Env&, int i) {
    // TR: Online Session Settings, Max Players = 1.
    return i == 0 ? std::u16string(tr(u"You play alone: nobody can join."))
                  // TR: Online Session Settings, Max Players = 2 to 4. {0} = the number.
                  : trf(tr(u"Up to {0} players, you included."), {Utf16(std::to_string(i + 1))});
  };
  Row partner_hits = PartnerHitsRow();
  partner_hits.unavailable = [](Env&) {
    return rex::cvar::Query<bool>("friendly_fire") ? std::u16string()
                                                   : std::u16string(tr(u"Friendly Fire is off: partners can't hit you."));
  };
  Row cheats = OnOffRow(tr(u"Allow Cheats"), "online_allow_cheats", tr(u"On"), tr(u"Off"),
                        // TR: Online Session Settings, Allow Cheats = On.
                        tr(u"Every player can use the cheat menu. Using it turns achievements off for everyone."),
                        // TR: Online Session Settings, Allow Cheats = Off.
                        tr(u"Nobody can use the cheat menu in this session."), /*off_first=*/true);
  return {access, players, Heading(tr(u"Rules")), FriendlyFireRow(), partner_hits, SkipTalksRow(), cheats};
}

// THE CAMERA (players/free_look.h, 2027-01-01): the original one or the free
// one, for the player whose menu this is (each has their own, like Invert
// Axis). Greyed while everybody shares one picture: the co-op camera has it.
// The rows under it are greyed until the free camera is on.
std::u16string SharedPicture(Env& e) {
  const free_look::Blocked why = free_look::Why(e.player);
  // TR: Options, the Camera rows greyed in Crash's house (its camera never moves in the original).
  if (why == free_look::Blocked::kPinnedRoom) return std::u16string(tr(u"This room has a fixed camera. Outside, the camera is yours again."));
  if (why != free_look::Blocked::kSharedPicture) return std::u16string();
  // TR: Options, the Camera rows greyed: two or more players share one picture.
  return std::u16string(tr(u"Everyone shares one picture, so the Co-op Camera is used. With Split Screen, each player can pick."));
}
std::u16string NeedsFreeCamera(Env& e) {
  const std::u16string shared = SharedPicture(e);
  if (!shared.empty()) return shared;
  return free_look::Chosen(e.player) ? std::u16string() : std::u16string(tr(u"Turn on the Free Camera first."));
}
Row FreeCameraRow(std::u16string label, free_look::Setting setting, std::vector<std::u16string> values, bool on_off) {
  Row r;
  r.label = std::move(label);
  const int last = int(values.size()) - 1;
  r.values = [values](Env&) { return values; };
  r.get = [setting, on_off, last](Env& e) {
    const char* flag = free_look::FlagName(setting, e.player);
    if (!flag) return 0;
    return on_off ? int(rex::cvar::Query<bool>(flag)) : std::clamp(int(rex::cvar::Query<int32_t>(flag)), 0, last);
  };
  r.set = [setting, on_off](Env& e, int i) {
    const char* flag = free_look::FlagName(setting, e.player);
    if (flag) SetFlag(flag, on_off ? std::string(i ? "true" : "false") : std::to_string(i));
  };
  r.describe = [](Env&, int) { return std::u16string(); };
  r.unavailable = NeedsFreeCamera;
  return r;
}
std::vector<Row> CameraRows() {
  using free_look::Setting;
  // TR: Options, Camera: who steers it. Original = it follows by itself; Free Camera = the player turns it.
  Row camera = FreeCameraRow(tr(u"Camera Mode"), Setting::kOn, {tr(u"Original"), tr(u"Free Camera")}, true);
  camera.unavailable = SharedPicture;
  camera.describe = [](Env& e, int i) -> std::u16string {
    const std::u16string key = Key(kbm::kRightStickClick);
    if (OnKeys(e)) {
      if (!i) return std::u16string(tr(u"The camera follows by itself."));
      if (key.empty()) return std::u16string(tr(u"Turn the camera with the mouse."));
      // TR: {0} = the Free Camera key's picture.
      return trf(tr(u"Turn the camera with the mouse. {0} switches while you play."), {key});
    }
    // TR: {0} = the right stick's picture.
    return i ? trf(tr(u"Turn the camera with {0}. Click {0} to switch while you play."), {Pad("Right stick")})
             : std::u16string(tr(u"The camera follows by itself."));
  };
  // SENSITIVITY: the mouse and the controller each have their own (1-10, the flags' numbers).
  auto sensitivity = [](std::u16string label, Setting setting) {
    std::vector<std::u16string> numbers;
    for (int i = 1; i <= 10; ++i) numbers.push_back(Utf16(std::to_string(i)));
    Row r = FreeCameraRow(std::move(label), setting, numbers, false);
    r.get = [setting](Env& e) {
      const char* flag = free_look::FlagName(setting, e.player);
      return flag ? std::clamp(int(rex::cvar::Query<int32_t>(flag)), 1, 10) - 1 : 4;
    };
    r.set = [setting](Env& e, int i) {
      if (const char* flag = free_look::FlagName(setting, e.player)) SetFlag(flag, std::to_string(i + 1));
    };
    r.describe = [](Env&, int i) { return i == 4 ? std::u16string(tr(u"The normal speed.")) : std::u16string(); };
    return r;
  };
  Row mouse_speed = sensitivity(tr(u"Mouse Sensitivity"), Setting::kMouseSpeed);
  Row stick_speed = sensitivity(tr(u"Controller Sensitivity"), Setting::kStickSpeed);
  Row smoothing = FreeCameraRow(tr(u"Camera Smoothing"), Setting::kSmoothing,
                                {tr(u"Off"), tr(u"Low"), tr(u"Normal"), tr(u"High")}, false);
  smoothing.describe = [](Env&, int i) -> std::u16string {
    return i ? std::u16string(tr(u"The camera turns softly, and small moves like landings don't shake it."))
             : std::u16string(tr(u"The camera answers at once and follows every move."));
  };
  Row distance = FreeCameraRow(tr(u"Camera Distance"), Setting::kDistance, {tr(u"Near"), tr(u"Normal"), tr(u"Far")}, false);
  // THE LENS (free_look.cpp THE LENS): the free camera's only. Split screen's
  // wider view (Two Players Lens) comes on top of it.
  static constexpr int kFovs[] = {64, 70, 75, 80, 85, 90, 100, 110};
  Row fov;
  fov.label = tr(u"Field of View");
  fov.values = [](Env&) {
    std::vector<std::u16string> out;
    // TR: Options, Field of View: the original game's value. {0} = the number.
    for (const int f : kFovs) out.push_back(f == 64 ? trf(tr(u"{0} (original)"), {Utf16(std::to_string(f))}) : Utf16(std::to_string(f)));
    return out;
  };
  fov.get = [](Env& e) {
    const char* flag = free_look::FlagName(Setting::kFov, e.player);
    const int now = flag ? int(rex::cvar::Query<int32_t>(flag)) : 80;
    int best = 0;
    for (int i = 1; i < int(std::size(kFovs)); ++i) {
      if (std::abs(kFovs[i] - now) < std::abs(kFovs[best] - now)) best = i;
    }
    return best;
  };
  fov.set = [](Env& e, int i) {
    if (const char* flag = free_look::FlagName(Setting::kFov, e.player)) SetFlag(flag, std::to_string(kFovs[i]));
  };
  fov.describe = [](Env&, int) {
    return std::u16string(tr(u"Higher shows more of the world and gives it more depth. Lower is flatter, like a zoom."));
  };
  fov.unavailable = NeedsFreeCamera;
  Row invert = FreeCameraRow(tr(u"Invert Up and Down"), Setting::kInvert, {tr(u"Off"), tr(u"On")}, true);
  Row follow = FreeCameraRow(tr(u"Turn While Running"), Setting::kFollow, {tr(u"Off"), tr(u"On")}, true);
  follow.describe = [](Env&, int i) -> std::u16string {
    return i ? std::u16string(tr(u"The camera slowly turns the way you run when you leave the stick alone."))
             : std::u16string(tr(u"The camera only turns when you turn it."));
  };
  follow.unavailable = [](Env& e) -> std::u16string {
    const std::u16string why = NeedsFreeCamera(e);
    if (!why.empty()) return why;
    return OnKeys(e) ? std::u16string(tr(u"For controllers: the mouse always has the camera to itself.")) : std::u16string();
  };
  return {camera, mouse_speed, stick_speed, smoothing, distance, fov, invert, follow};
}

std::vector<Row> GameplayRows() {
  Row friendly_fire = FriendlyFireRow();
  Row partner_hits = PartnerHitsRow();
  // ONLINE (2026-12-19): both are rules of the session (net/lobby.h THE
  // SESSION'S RULES): the host picks them in the lobby, a guest plays with the
  // host's. Changed in a session, PCs would play by different rules (a
  // guest's choice is undone when it leaves; the host's isn't sent after the
  // lobby), so both rows grey out while a session is open, and say who can
  // change them where. The host's text names the lobby's Rules panel; if a
  // host-only menu in play gets these rules one day, name that menu instead.
  friendly_fire.unavailable = [](Env&) { return SessionRuleReason(); };
  // Nothing to keep when partners can't hit each other at all.
  partner_hits.unavailable = [](Env&) {
    if (net::Active()) return SessionRuleReason();
    return rex::cvar::Query<bool>("friendly_fire") ? std::u16string()
                                                   : std::u16string(tr(u"Friendly Fire is off: partners can't hit you."));
  };
  Row simple_spinning = OnOffRow(tr(u"Simple Spinning"), "simple_spinning", tr(u"On"), tr(u"Off"), u"", u"",
                                 /*off_first=*/true);
  // The texts show the buttons (the Spin key as it's bound now).
  simple_spinning.describe = [](Env& e, int i) -> std::u16string {
    const std::u16string key = Key(kbm::kSpin);
    const bool keys = OnKeys(e) && !key.empty();
    if (i == 1) {
      // TR: {0} = the spin button's or key's picture.
      return trf(tr(u"{0} spins."), {keys ? key : Pad("LB")});
    }
    // TR: {0} = the left stick's picture.
    if (!keys) return trf(tr(u"Circle {0} to spin."), {Pad("Left stick")});
    return tr(u"Circle the movement keys to spin.");
  };
  Row keep_spinning = OnOffRow(tr(u"Keep Spinning"), "keep_spinning", tr(u"Hold to Spin"), tr(u"Original"), u"", u"",
                               /*off_first=*/true);
  keep_spinning.describe = [](Env& e, int i) -> std::u16string {
    // TR: {0} = the spin button's or key's picture.
    if (i == 1) return trf(tr(u"Hold {0} to keep spinning."), {PadOrKey(e, "LB", kbm::kSpin)});
    // TR: {0} = the light attack's button or key picture.
    return trf(tr(u"Spin, then tap {0} to keep spinning."), {PadOrKey(e, "X", kbm::kLightAttack)});
  };
  // Holding the spin needs a spin you can hold: the button of Simple Spinning.
  keep_spinning.unavailable = [](Env&) {
    return rex::cvar::Query<bool>("simple_spinning") ? std::u16string()
                                                     : std::u16string(tr(u"Turn on Simple Spinning first."));
  };
  // SPLIT SCREEN (players/split_screen.h, findings/70): one view per player,
  // each with the game's own camera; drawn by the port's renderer only.
  Row split_screen = OnOffRow(tr(u"Split Screen"), "split_screen", tr(u"On"), tr(u"Off"),
                              tr(u"Every player gets their own view and camera."),
                              std::u16string(), true);
  NeedsNative(split_screen);
  // NOT ONLINE (2026-12-18, user: "useless" there): every PC shows its own
  // player full screen; split_screen::Wanted() is false while a session is
  // open whatever the flag says. The row and the ones below grey out then.
  {
    auto native_reason = split_screen.unavailable;
    split_screen.unavailable = [native_reason](Env& env) -> std::u16string {
      if (net::Active()) return tr(u"Not Available in Online Mode");
      return native_reason ? native_reason(env) : std::u16string();
    };
  }
  // NOT DURING A STORY TALK (2026-12-23): it was started for one kind of
  // picture (split: only the talker is held; shared: everyone), and stays so.
  {
    auto other_reason = split_screen.unavailable;
    split_screen.unavailable = [other_reason](Env& env) -> std::u16string {
      const std::u16string why = other_reason ? other_reason(env) : std::u16string();
      if (!why.empty()) return why;
      return talk_skip::HoldsPlayers() ? std::u16string(tr(u"Available after the conversation.")) : std::u16string();
    };
  }
  // TWO PLAYERS' VIEW (2026-12-03, players/split_screen.cpp split_screen_layout):
  // side by side (the first layout) or top and bottom. Only matters with split
  // screen on (greyed otherwise); 3 players: the rows below, 4: quarters.
  Row split_layout;
  split_layout.label = tr(u"Two Players View");
  split_layout.values = [](Env&) {
    return std::vector<std::u16string>{tr(u"Side by Side"), tr(u"Top and Bottom")};
  };
  split_layout.get = [](Env&) { return std::clamp(int(rex::cvar::Query<int32_t>("split_screen_layout")), 0, 1); };
  split_layout.set = [](Env&, int i) { SetFlag("split_screen_layout", std::to_string(i)); };
  split_layout.describe = [](Env&, int i) -> std::u16string {
    return i == 0 ? std::u16string(tr(u"Two players: one tall view each."))
                  : std::u16string(tr(u"Two players: one wide view each."));
  };
  NeedsNative(split_layout);
  {
    // (NeedsNative's reason first, then "needs split screen")
    auto native_reason = split_layout.unavailable;
    split_layout.unavailable = [native_reason](Env& env) -> std::u16string {
      if (net::Active()) return tr(u"Not Available in Online Mode");
      if (native_reason) {
        std::u16string why = native_reason(env);
        if (!why.empty()) return why;
      }
      return rex::cvar::Query<bool>("split_screen") ? std::u16string()
                                                    : std::u16string(tr(u"Turn on Split Screen first."));
    };
  }
  // TWO PLAYERS' LENS (2026-12-03, a playtest: "it can barely be played" in
  // either two-player layout). Each half shows the middle half of a picture
  // (s.3 of findings/70), so it sees half of the world it would alone; the
  // half's lens is widened by this factor (players/split_screen.cpp
  // split_screen_wider_view: tan of half the field of view times it).
  // Quarters keep the game's lens (they show the whole picture, smaller).
  // PLAYER 1'S SIDE (2027-01-01): named by what the layout makes of it.
  Row split_side;
  split_side.label = tr(u"Player 1's View");
  split_side.values = [](Env&) {
    const bool stacked = rex::cvar::Query<int32_t>("split_screen_layout") == 1;
    return stacked ? std::vector<std::u16string>{tr(u"Top"), tr(u"Bottom")}
                   : std::vector<std::u16string>{tr(u"Left"), tr(u"Right")};
  };
  split_side.get = [](Env&) { return std::clamp(int(rex::cvar::Query<int32_t>("split_screen_player_one")), 0, 1); };
  split_side.set = [](Env&, int i) { SetFlag("split_screen_player_one", std::to_string(i)); };
  split_side.describe = [](Env&, int) -> std::u16string { return tr(u"Player 2 gets the other one."); };
  split_side.unavailable = split_layout.unavailable;
  Row split_lens;
  split_lens.label = tr(u"Two Players Lens");
  static constexpr double kLenses[] = {1.0, 1.25, 1.5, 1.75};
  split_lens.values = [](Env&) {
    return std::vector<std::u16string>{tr(u"Original"), tr(u"Wide"), tr(u"Wider"), tr(u"Widest")};
  };
  split_lens.get = [](Env&) {
    const double now = rex::cvar::Query<double>("split_screen_wider_view");
    int best = 0;
    for (int i = 1; i < 4; ++i) {
      if (std::abs(kLenses[i] - now) < std::abs(kLenses[best] - now)) best = i;
    }
    return best;
  };
  split_lens.set = [](Env&, int i) { SetFlag("split_screen_wider_view", fmt::format("{}", kLenses[i])); };
  split_lens.describe = [](Env&, int i) -> std::u16string {
    return i == 0 ? std::u16string(tr(u"The game's own lens: close up."))
                  : std::u16string(tr(u"A wider lens: more of the world around each player."));
  };
  split_lens.unavailable = split_layout.unavailable;
  // THREE PLAYERS (2026-12-09, players/split_screen.cpp split_screen_three_view /
  // split_screen_three_alone): players 1-2 share a row, player 3 has the other
  // one alone: over the whole row, or a quarter in its middle with blurred or
  // black sides; and which row that is.
  Row split_three;
  split_three.label = tr(u"Three Players View");
  split_three.values = [](Env&) {
    return std::vector<std::u16string>{tr(u"Wide"), tr(u"Blurred Sides"), tr(u"Black Sides")};
  };
  split_three.get = [](Env&) { return std::clamp(int(rex::cvar::Query<int32_t>("split_screen_three_view")), 0, 2); };
  split_three.set = [](Env&, int i) { SetFlag("split_screen_three_view", std::to_string(i)); };
  split_three.describe = [](Env&, int i) -> std::u16string {
    if (i == 0) return tr(u"Player 3's view takes its whole row.");
    if (i == 1) {
      return tr(u"Player 3's view is a quarter, its picture blurred beside it.");
    }
    return tr(u"Player 3's view is a quarter, black beside it.");
  };
  split_three.unavailable = split_layout.unavailable;
  Row split_three_row;
  split_three_row.label = tr(u"Third Player's Row");
  split_three_row.values = [](Env&) { return std::vector<std::u16string>{tr(u"Bottom"), tr(u"Top")}; };
  split_three_row.get = [](Env&) { return std::clamp(int(rex::cvar::Query<int32_t>("split_screen_three_alone")), 0, 1); };
  split_three_row.set = [](Env&, int i) { SetFlag("split_screen_three_alone", std::to_string(i)); };
  split_three_row.describe = [](Env&, int i) -> std::u16string {
    return i == 0 ? std::u16string(tr(u"Player 3 at the bottom."))
                  : std::u16string(tr(u"Player 3 at the top."));
  };
  split_three_row.unavailable = split_layout.unavailable;
  // CO-OP CAMERA: not online (2026-12-19): every PC's camera follows its own
  // player only (split_screen.cpp RunOnlineCamera; coop_camera::Wanted is false),
  // so the row greys out there like Split Screen.
  Row coop_camera = OnOffRow(tr(u"Co-op Camera"), "coop_camera", tr(u"Frame Everyone"), tr(u"Original"),
                             tr(u"The camera pulls back to keep everyone on screen."),
                             std::u16string());
  coop_camera.unavailable = [](Env&) {
    if (net::Active()) return std::u16string(tr(u"Not Available in Online Mode"));
    // (Split screen gives everybody their own camera: nothing to share.)
    return split_screen::Wanted() ? std::u16string(tr(u"With Split Screen, every player has their own camera.")) : std::u16string();
  };
  // Co-op first (the camera rows were a tab of their own until 2026-10-24:
  // both only matter with partners), then spinning.
  // (2026-12-15) Spinning first: it matters to every player, alone too.
  // CONVERSATIONS WITH VILLAGERS can be skipped (gameplay/talk_skip.h).
  Row skip_talks = SkipTalksRow();
  skip_talks.unavailable = [](Env&) { return SessionRuleReason(); };
  std::vector<Row> rows{skip_talks, simple_spinning, keep_spinning, Heading(tr(u"Camera"))};
  for (Row& r : CameraRows()) rows.push_back(std::move(r));
  for (Row& r : std::vector<Row>{
          Heading(tr(u"Co-op")),
          coop_camera,
          friendly_fire,
          partner_hits,
          BossHealthRow(),
          Heading(tr(u"Split Screen")),
          split_screen,
          split_layout,
          split_side,
          split_lens,
          split_three,
          split_three_row}) {
    rows.push_back(std::move(r));
  }
  return rows;
}

// ---------------------------------------------------------------------------
// LANGUAGE (findings/49): the game's text and its voices, chosen apart. The
// game loads only the chosen language's strings and voices at start-up, so a
// change shows at the next start: the rows say so, and X = "Restart Now"
// (in game after a question: progress since the last save would be lost).
// ---------------------------------------------------------------------------

// The voices offered: only those whose archive is in the game folder.
std::vector<int> VoicesOnDisc() {
  std::vector<int> out;
  const auto& voices = language::VoiceLanguages();
  for (size_t i = 0; i < voices.size(); ++i) {
    if (language::Available(voices[i])) out.push_back(int(i));
  }
  return out;
}

// ONLINE (2026-12-19): Restart Now stays, with a SECOND question while a
// session is open (Row::x_confirm2): restarting drops this PC from the
// session, and a host's restart closes it for everyone. The first question
// is the usual one (in game: unsaved progress); Yes there asks the second.
void AddRestart(Row& r) {
  r.warn = [](Env&, int) {
    return language::RestartNeeded() ? std::u16string(tr(u"Takes effect after a restart.")) : std::u16string();
  };
  r.x_label = tr(u"Restart Now");
  r.x_shown = [](Env&, int) { return language::RestartNeeded(); };
  r.x_confirm = [](Env&) {
    return options_menu::InMainMenu() ? std::u16string()
                                      : std::u16string(tr(u"Restart now? Anything since your last save will be lost."));
  };
  r.x_confirm2 = [](Env&) {
    if (!net::Active()) return std::u16string();
    // TR: Question box before a restart during an online session, seen by the HOST.
    if (net::IsHost()) return std::u16string(tr(u"This will close the online session and disconnect everyone. Restart?"));
    // TR: Question box before a restart during an online session, seen by a GUEST.
    return std::u16string(tr(u"You will leave the online session. Restart?"));
  };
  r.x_action = [](Env&) {
    SaveChanged();  // the new choice must be in settings.toml for the next start
    app_restart::RestartNow();
  };
}

// The labels are short ("Text", "Voices": the tab says Language) and the
// values just the names: longer ones ran into the labels (playtest photo,
// 2026-10-24).
Row TextLanguageRow() {
  Row r;
  r.label = tr(u"Text");
  r.values = [](Env&) {
    std::vector<std::u16string> v;
    for (const auto& t : language::TextLanguages()) v.push_back(t.name);
    return v;
  };
  r.get = [](Env&) { return language::ChosenText(); };
  r.set = [](Env&, int i) { SetFlag("text_language", language::TextLanguages()[size_t(i)].key); };
  r.describe = [](Env&, int i) {
    const auto& langs = language::TextLanguages();
    std::u16string text = std::u16string();
    // Brazilian Portuguese is the port's texts only (texts.h): the disc has
    // no Portuguese, so the game's own menus and subtitles stay English.
    if (i >= 0 && i < int(langs.size()) && std::string(langs[size_t(i)].key) == "pt-br") {
      text = tr(u"The port's own menus in this language. The game's own texts stay in English: the disc has no "
                u"Portuguese.");
    }
    // The language running now: its port texts are machine drafts nobody
    // has checked yet (languages/*.po "fuzzy" entries).
    if (i == language::RunningText() && texts::CheckedPercent() < 100) {
      text += u" " + tr(u"The port's own texts are a machine translation, not yet checked by a native speaker.");
    }
    return text;
  };
  AddRestart(r);
  return r;
}

// Arabic only: which digits numbers are written in (language/arabic.h). At
// once, no restart. The two values are the digits themselves, each in its own
// kind whatever is chosen (codes no setting changes: arabic.h).
Row NumeralsRow() {
  Row r;
  r.label = tr(u"Numerals");
  r.values = [](Env&) {
    std::u16string western, eastern;
    for (int d = 1; d <= 3; ++d) {
      western += char16_t(arabic::kGameSign + d);
      eastern += char16_t(arabic::kTallDigit + d);
    }
    return std::vector<std::u16string>{western, eastern};
  };
  r.get = [](Env&) { return REXCVAR_GET(arabic_digits) ? 1 : 0; };
  r.set = [](Env&, int i) { SetFlag("arabic_digits", i == 1 ? "true" : "false"); };
  r.describe = [](Env&, int i) {
    return std::u16string(i == 1 ? tr(u"Eastern Arabic numerals.") : tr(u"Western Arabic numerals."));
  };
  return r;
}

Row VoiceLanguageRow() {
  Row r;
  r.label = tr(u"Voices");
  r.values = [](Env&) {
    const auto& voices = language::VoiceLanguages();
    std::vector<std::u16string> v{tr(u"Same as Text")};
    for (int i : VoicesOnDisc()) v.push_back(voices[size_t(i)].name);
    return v;
  };
  r.get = [](Env&) {
    const std::vector<int> on_disc = VoicesOnDisc();
    const auto it = std::find(on_disc.begin(), on_disc.end(), language::ChosenVoice());
    return it == on_disc.end() ? 0 : int(it - on_disc.begin()) + 1;
  };
  r.set = [](Env&, int i) {
    const std::vector<int> on_disc = VoicesOnDisc();
    SetFlag("voice_language", i == 0 || i > int(on_disc.size())
                                  ? std::string("auto")
                                  : std::string(language::VoiceLanguages()[size_t(on_disc[size_t(i - 1)])].key));
  };
  r.describe = [](Env&, int i) {
    if (i == 0) {
      // The text's own voices, or English when the disc has none (Russian).
      const auto& voices = language::VoiceLanguages();
      const auto& text = language::TextLanguages()[size_t(language::ChosenText())];
      const auto& voice = voices[size_t(language::AutomaticVoice(language::ChosenText()))];
      if (std::string(voice.key) != text.voice) {
        return std::u16string(tr(u"The disc has no voices in the text's language: English plays."));
      }
      // TR: {0} = the language's name in its own language ("Deutsch").
      return trf(tr(u"Same as the text: {0}."), {voice.name});
    }
    return std::u16string(std::u16string());
  };
  AddRestart(r);
  return r;
}

// ACHIEVEMENTS (achievements/achievements.h): the notification (through the
// game's message bar), and its sound (the game's own reward stinger; the row
// was "Jingle", renamed "Sound" with a description, 2026-12-15).
Row AchievementPopupsRow() {
  return OnOffRow(tr(u"Notifications"), "achievement_popups", tr(u"On"), tr(u"Off"),
                  std::u16string(),
                  tr(u"Achievements are still earned."));
}
Row AchievementJingleRow() {
  Row r = OnOffRow(tr(u"Sound"), "achievement_sound", tr(u"On"), tr(u"Off"),
                   tr(u"The sound you hear when you earn an achievement."),
                   tr(u"No sound when you earn an achievement."));
  r.unavailable = [](Env&) {
    return rex::cvar::Query<bool>("achievement_popups") ? std::u16string()
                                                        : std::u16string(tr(u"Notifications are off."));
  };
  return r;
}

// THE GAME'S MESSAGES (achievements.cpp "game messages on the card"): the
// bottom bar's own messages (voodoo dolls, objectives) on the achievement card.
Row MessageBarRow() {
  return OnOffRow(tr(u"Messages"), "message_bar_card", tr(u"Card"), tr(u"Original"),
                  tr(u"The game's messages at the bottom (voodoo dolls, missions) use the achievement card, "
                     u"with the voodoo doll turning on it."),
                  tr(u"The game's own message bar."));
}

// LEVEL-UPS (ui/level_up_screen.h, 2026-12-11): a card on the same message
// bar instead of the game's paused "Level Up!" screen.
// With two or more players it is always the card (level_up_screen::CardForced):
// the row shows Card, greyed, and can't be changed until one player is left.
Row LevelUpCardRow() {
  Row r = OnOffRow(tr(u"Level Ups"), "level_up_card", tr(u"Card"), tr(u"Screen"),
                   tr(u"A card at the bottom: play goes on."),
                   tr(u"The game's own \"Level Up!\" screen, which pauses the game until it is closed."));
  auto get = r.get;
  r.get = [get](Env& e) { return level_up_screen::CardForced() ? 0 : get(e); };
  r.unavailable = [](Env&) {
    return level_up_screen::CardForced()
               ? std::u16string(tr(u"Always a card with two or more players: the screen would pause everyone."))
               : std::u16string();
  };
  return r;
}

// ---------------------------------------------------------------------------
// Accessibility: colour blindness (findings/64)
// ---------------------------------------------------------------------------
// A daltonisation in the native renderer's last pass (shaders/present.frag):
// colours that player would confuse are pushed into ones they tell apart.
// Live: the game behind the Options screen shows each mode at once. Off by
// default (the original's colours). Native renderer only (NeedsNative).
Row ColourblindnessModeRow() {
  Row r = LevelRow(tr(u"Correction"), "colourblindness_mode",
                   {tr(u"Off"), tr(u"Protanopia"), tr(u"Protanomaly"), tr(u"Deuteranopia"),
                    tr(u"Deuteranomaly"), tr(u"Tritanopia"), tr(u"Tritanomaly"), tr(u"Achromatopsia"),
                    tr(u"Achromatomaly")},
                   {std::u16string(),
                    tr(u"No red cones: reds and greens that look alike are pushed apart."),
                    tr(u"Weak red cones: reds and greens that look alike are pushed apart."),
                    tr(u"No green cones: greens and reds that look alike are pushed apart."),
                    tr(u"Weak green cones: greens and reds that look alike are pushed apart."),
                    tr(u"No blue cones: blues and yellows that look alike are pushed apart."),
                    tr(u"Weak blue cones: blues and yellows that look alike are pushed apart."),
                    tr(u"No colour vision: colours of the same brightness get a little lighter or darker."),
                    tr(u"Weak colour vision: colours of the same brightness get a little lighter or darker.")});
  NeedsNative(r);
  return r;
}

// How strong the correction is: 0 % = the original colours, 100 % = full.
constexpr int kColourblindStep = 10;
Row ColourblindnessIntensityRow() {
  Row r;
  r.label = tr(u"Correction Strength");
  r.values = [](Env&) {
    std::vector<std::u16string> v;
    for (int i = 0; i <= 100; i += kColourblindStep) {
      const std::string text = std::to_string(i) + "%";
      v.push_back(std::u16string(text.begin(), text.end()));
    }
    return v;
  };
  r.get = [](Env&) {
    const int i = std::clamp(int(rex::cvar::Query<int32_t>("colourblindness_intensity")), 0, 100);
    return (i + kColourblindStep / 2) / kColourblindStep;  // the nearest step
  };
  r.set = [](Env&, int i) { SetFlag("colourblindness_intensity", std::to_string(i * kColourblindStep)); };
  r.describe = [](Env&, int) -> std::u16string {
    return std::u16string();
  };
  NeedsNative(r);
  return r;
}

// ---------------------------------------------------------------------------
// Accessibility: visual sensitivity (findings/65)
// ---------------------------------------------------------------------------
// REDUCE SCREEN FLASHES: the game's light effects (screen-wide glows,
// glowing particles, attack ribbons, effects' proximity lights) at a
// fraction of their strength. Off by default (the original). Native only.
Row ReduceScreenFlashesRow() {
  Row r = OnOffRow(tr(u"Reduce Screen Flashes"), "reduce_screen_flashes", tr(u"On"), tr(u"Off"),
                   tr(u"Flashes and glows are much weaker."),
                   std::u16string(), true);
  NeedsNative(r);
  return r;
}

// ---------------------------------------------------------------------------
// Accessibility: motion (findings/66)
// ---------------------------------------------------------------------------
// CAMERA SHAKE (gameplay/camera_shake.cpp): how big the camera's wobble is
// when something heavy lands, explodes or hits. Off / Low (30 %) / Medium
// (60 %) / Original (the default); a shake lasts as long as in the original.
// The game's camera logic, so both pictures, live at once. NOT cutscenes:
// their shaking can be baked into their camera animation (findings/66 s.4),
// which never reaches this path: the descriptions say so.
Row CameraShakeRow() {
  return LevelRow(tr(u"Camera Shake"), "camera_shake", {tr(u"Off"), tr(u"Low"), tr(u"Medium"), tr(u"Original")},
                  {tr(u"No shaking in play. Cutscenes are unchanged."),
                   tr(u"A little shaking in play. Cutscenes are unchanged."),
                   tr(u"About half the shaking in play. Cutscenes are unchanged."),
                   std::u16string()});
}

// ---------------------------------------------------------------------------
// Accessibility: motion (findings/67)
// ---------------------------------------------------------------------------
// REDUCE MOTION (gameplay/reduce_motion.cpp): menu animations end at once,
// menu items and texts stop pulsing, slow motion runs at normal speed, the
// port's motion blur stays off. Off by default (the original). The game's own
// logic, so both pictures, live at once.
Row ReduceMotionRow() {
  return OnOffRow(tr(u"Reduce Motion"), "reduce_motion", tr(u"On"), tr(u"Off"),
                  tr(u"Menus appear without sliding or bouncing, nothing pulses, slow-motion moments run at "
                     u"normal speed and motion blur stays off."),
                  std::u16string(), true);
}

// ---------------------------------------------------------------------------
// Accessibility: the subtitles (subtitles/subtitles.h, findings/63 s.21)
// ---------------------------------------------------------------------------
// Every row is live: the subtitles' drawing reads the flags each frame, and
// the tab shows a sample line in the chosen look while one of these rows
// has the cursor (Tab / Row subtitle_preview).

// A subtitle row: the sample line shows while it has the cursor.
Row SubtitleSample(Row r) {
  r.subtitle_preview = true;
  return r;
}

// On / off. Off by default (the original has no subtitles: AGENTS.md "keep
// the original's defaults"). Only the drawing stops: the voices play as
// always, and the lines go on being followed so that turning the subtitles
// on mid-scene shows the line being spoken.
Row SubtitlesRow() {
  Row r;
  r.label = tr(u"Show Subtitles");
  r.values = [](Env&) { return std::vector<std::u16string>{tr(u"Off"), tr(u"On")}; };
  r.get = [](Env&) { return rex::cvar::Query<int32_t>("subtitles") != 0 ? 1 : 0; };
  r.set = [](Env&, int i) { SetFlag("subtitles", i ? "1" : "0"); };
  r.describe = [](Env&, int i) {
    return i ? std::u16string(tr(u"The spoken lines as text at the bottom of the screen: the story cartoons, "
                                 u"cutscenes, characters and Aku Aku."))
             : std::u16string(std::u16string());
  };
  return r;
}

Row SubtitleSizeRow() {
  Row r;
  r.label = tr(u"Subtitle Size");
  r.values = [](Env&) {
    return std::vector<std::u16string>{tr(u"Small"), tr(u"Medium"), tr(u"Large")};
  };
  r.get = [](Env&) { return std::clamp(int(rex::cvar::Query<int32_t>("subtitles_size")), 0, 2); };
  r.set = [](Env&, int i) { SetFlag("subtitles_size", std::to_string(i)); };
  r.describe = [](Env&, int) {
    return std::u16string(std::u16string());
  };
  return r;
}

// The box behind the text, 0-100 % in steps of 10 (default 70). Kept in two
// flags: subtitles_background (on / off, the older setting, still honoured:
// off = no box) and subtitles_background_opacity. 0 % turns the box off.
constexpr int kOpacityStep = 10;

Row SubtitleBackgroundRow() {
  Row r;
  r.label = tr(u"Subtitle Background");
  r.values = [](Env&) {
    std::vector<std::u16string> v;
    for (int o = 0; o <= 100; o += kOpacityStep) {
      const std::string text = std::to_string(o) + "%";
      v.push_back(std::u16string(text.begin(), text.end()));
    }
    return v;
  };
  r.get = [](Env&) {
    if (!rex::cvar::Query<bool>("subtitles_background")) return 0;
    const int o = std::clamp(int(rex::cvar::Query<int32_t>("subtitles_background_opacity")), 0, 100);
    return (o + kOpacityStep / 2) / kOpacityStep;  // the nearest step (a hand-set 75 shows as 80)
  };
  r.set = [](Env&, int i) {
    SetFlag("subtitles_background_opacity", std::to_string(i * kOpacityStep));
    SetFlag("subtitles_background", i > 0 ? "true" : "false");
  };
  r.describe = [](Env&, int i) -> std::u16string {
    if (i == 0) return tr(u"Only the letters and their outline.");
    if (i * kOpacityStep >= 100) return std::u16string();
    return std::u16string();
  };
  return r;
}

Row SubtitleSpeakersRow() {
  return OnOffRow(tr(u"Speaker Names"), "subtitles_speakers", tr(u"On"), tr(u"Off"),
                  std::u16string(),
                  std::u16string(), true);
}

// The speakers' names in their characters' colours (subtitles/speakers.tsv,
// findings/63 s.26) or all in the menus' yellow: subtitles_speaker_colours.
// On by default (the colours are part of the subtitles, which the original
// didn't have). Only matters with Speaker Names on.
Row SubtitleSpeakerColoursRow() {
  return OnOffRow(tr(u"Character Colours"), "subtitles_speaker_colours", tr(u"On"), tr(u"Off"),
                  std::u16string(),
                  std::u16string(), true);
}

// How long a line stays on screen after it has been spoken (its sound's
// end, or the end time its text file gives it) before it disappears:
// subtitles_linger_ms (subtitles/subtitles.cpp LingerSeconds; default 2 s).
// The fade-out itself stays 0.4 s. A hand-set value shows as the nearest step.
constexpr int kLingerSteps[] = {0, 500, 1000, 1500, 2000, 3000, 4000, 5000};

Row SubtitleLingerRow() {
  Row r;
  r.label = tr(u"Stay on Screen");
  r.values = [](Env&) {
    std::vector<std::u16string> v;
    for (int ms : kLingerSteps) {
      const std::string text = ms % 1000 ? fmt::format("{}.{} s", ms / 1000, (ms % 1000) / 100)
                                         : fmt::format("{} s", ms / 1000);
      v.push_back(std::u16string(text.begin(), text.end()));
    }
    return v;
  };
  r.get = [](Env&) {
    const int ms = int(rex::cvar::Query<int32_t>("subtitles_linger_ms"));
    int best = 0;
    for (int i = 1; i < int(std::size(kLingerSteps)); ++i) {
      if (std::abs(kLingerSteps[i] - ms) < std::abs(kLingerSteps[best] - ms)) best = i;
    }
    return best;
  };
  r.set = [](Env&, int i) { SetFlag("subtitles_linger_ms", std::to_string(kLingerSteps[i])); };
  r.describe = [](Env&, int i) -> std::u16string {
    if (kLingerSteps[i] == 0) return std::u16string();
    return std::u16string();
  };
  return r;
}

// THE DEVELOPER TAB (2026-12-28): switches for finding problems, nothing a
// player needs to play. Last, so nobody meets it on the way to the others.
// All of them work at once, except Session Logs (read when the game starts).
Row DeveloperSwitch(std::u16string label, const char* flag, std::u16string on_text) {
  Row r;
  r.label = std::move(label);
  r.values = [](Env&) { return std::vector<std::u16string>{tr(u"Off"), tr(u"On")}; };
  r.get = [flag](Env&) { return rex::cvar::Query<bool>(flag) ? 1 : 0; };
  r.set = [flag](Env&, int i) { SetFlag(flag, i ? "true" : "false"); };
  r.describe = [text = std::move(on_text)](Env&, int) { return text; };
  return r;
}

std::vector<Row> DeveloperRows() {
  return {
      Heading(tr(u"Performance")),
      // TR: Developer options: a box with live measurements over the picture.
      DeveloperSwitch(tr(u"Performance Panel"), "performance_panel",
                      tr(u"Shows what holds the frame rate back, in place of the FPS counter.")),
      // TR: Developer options: a text file written while playing, for problem reports.
      DeveloperSwitch(tr(u"Performance Report"), "debug_performance_report",
                      tr(u"Writes what was slow, and where, into the logs folder.")),
      // TR: Developer options: measures how long the graphics card needs for each thing drawn.
      DeveloperSwitch(tr(u"Measure Every Object"), "debug_performance_draws",
                      tr(u"Finds the heaviest things in each area. For the panel and the report.")),
      // TR: Developer options: looks which program code the processor is busy with.
      DeveloperSwitch(tr(u"Watch the Processor"), "performance_sampler",
                      tr(u"The report also says which code the processor was busy with.")),
      Heading(tr(u"Logs")),
      // TR: Developer options: the log file of each play session.
      DeveloperSwitch(tr(u"Session Logs"), "event_logs",
                      tr(u"Problem reports need them. Changes the next time the game starts.")),
  };
}

std::vector<Tab> Build() {
  // THE LAYOUT (sorted 2026-10-24: Display = the screen and the window,
  // Graphics = how the picture is drawn; Camera folded into Gameplay's Co-op
  // heading). Headings are rows that can't be selected.
  std::vector<Tab> tabs;
  Row renderer = RendererRow();
  AddDualMode(renderer);
  // REORGANIZED 2026-12-15 (playtest: "they all look off, in weird
  // places"): each tab opens with what players change most, short groups
  // under centred headings. Display = the screen and the frame rate;
  // Interface (new) = the HUD and the messages that were Display's second
  // half; Graphics = picture quality, then effects.
  tabs.push_back({tr(u"Display"),
                  {WindowModeRow(), MonitorRow(), AspectRatioRow(), BrightnessRow(),
                   Heading(tr(u"Frame Rate")), FrameRateRow(), VsyncRow(), FpsCounterRow(), FpsPositionRow(),
                   Heading(tr(u"Movies")), MovieSidesRow()}});
  // Renderer first: it decides which rows under it are greyed out.
  tabs.push_back({tr(u"Graphics"),
                  {renderer, RenderResolutionRow(), RenderScaleRow(), AntiAliasingRow(),
                   Heading(tr(u"Detail")), TextureSharpnessRow(), SharpeningRow(), SmoothCutoutsRow(),
                   Heading(tr(u"Effects")), MotionBlurRow(), DepthOfFieldRow(), ShadowSoftnessRow(),
                   WaterReflectionsRow(), ParticleResolutionRow()}});
  tabs.push_back({tr(u"Interface"),
                  {HudSizeRow(), HudFourPlayersRow(), WidescreenHudRow(),
                   Heading(tr(u"Messages")), MessageBarRow(), LevelUpCardRow(),
                   // achievements/achievements.h: the card at the bottom centre.
                   Heading(tr(u"Achievements")), AchievementPopupsRow(), AchievementJingleRow()}});
  tabs.push_back(
      {tr(u"Audio"),
       // (2026-12-15) No Movies row: a movie's music and effects follow
       // Music, its dialogue Dialogue (global_options.cpp, MOVIE AUDIO SPLIT
       // BY TRACK).
       {VolumeRow(tr(u"Music"), {global_options::Volume::kMusic, 0, 0},
                  tr(u"Also the music and effects in movies."), true),
        VolumeRow(tr(u"Dialogue"), {global_options::Volume::kDialogue, kSoundDialogueBank, kSoundDialogue},
                  tr(u"Also the dialogue in movies."), false),
        VolumeRow(tr(u"SFX"), {global_options::Volume::kSfx, kSoundSfxBank, kSoundSfx},
                  tr(u"Hits, crates, footsteps and the rest."), false),
        Heading(tr(u"Output")), OutputDeviceRow(), SpeakersRow()}});
  tabs.push_back({tr(u"Controls"), ControlsRows()});
  tabs.push_back({tr(u"Gameplay"), GameplayRows()});
  tabs.push_back({tr(u"Language"), {TextLanguageRow(), VoiceLanguageRow()}});
  if (arabic::Running()) tabs.back().rows.push_back(NumeralsRow());
  // The subtitles' rows under their heading (cyan, like Display's "HUD"),
  // with a sample line on screen while one of them has the cursor.
  tabs.push_back({tr(u"Accessibility"),
                  {Heading(tr(u"Colour Blindness")), ColourblindnessModeRow(), ColourblindnessIntensityRow(),
                   Heading(tr(u"Visual Sensitivity")), ReduceScreenFlashesRow(),
                   Heading(tr(u"Motion")), CameraShakeRow(), ReduceMotionRow(),
                   Heading(tr(u"Subtitles")), SubtitleSample(SubtitlesRow()), SubtitleSample(SubtitleSizeRow()),
                   SubtitleSample(SubtitleBackgroundRow()), SubtitleSample(SubtitleSpeakersRow()),
                   SubtitleSample(SubtitleSpeakerColoursRow()), SubtitleSample(SubtitleLingerRow())},
                  true});
  tabs.push_back({tr(u"Developer"), DeveloperRows()});
  // BREATHING ROOM (playtest, 2026-10-24: the cyan headings alone still read
  // as one crowded list): an EMPTY heading row (blank, never selected) before
  // every heading that doesn't open its tab.
  for (Tab& tab : tabs) {
    std::vector<Row> spaced;
    for (Row& row : tab.rows) {
      if (row.kind == Kind::kHeader && !row.label.empty() && !spaced.empty()) spaced.push_back(Heading(u""));
      spaced.push_back(std::move(row));
    }
    tab.rows = std::move(spaced);
  }
  return tabs;
}

// ---------------------------------------------------------------------------
// user/settings.toml: change only the keys we set
// ---------------------------------------------------------------------------

// The value as settings.toml writes it: strings in single quotes, the rest
// as is (the file's other writers, the launcher and F4, do the same).
std::string TomlValue(const rex::cvar::FlagEntry& flag, const std::string& value) {
  if (flag.type == rex::cvar::FlagType::String) return "'" + value + "'";
  return value;
}

}  // namespace

const std::vector<Tab>& Tabs() {
  static const std::vector<Tab> tabs = Build();
  return tabs;
}

const std::vector<Tab>& HostTabs() {
  // TR: Play Online, Host Game: the screen with who can join, how many players and the session's rules.
  static const std::vector<Tab> tabs = {{tr(u"Session Settings"), HostRows()}};
  return tabs;
}


std::u16string KeysText(int action) {
  const kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
  if (!driver || action < 0 || action >= kbm::kActionCount) return u"";
  const kbm::Bindings b = driver->bindings();
  std::u16string text;
  for (const kbm::Input key : b.keys[size_t(action)]) {
    if (key == kbm::kNoInput) continue;
    if (!text.empty()) text += u", ";
    text += KeyName(key);
  }
  return text.empty() ? tr(u"None") : text;
}

std::u16string KeyPictures(int action) {
  const kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
  if (!driver || action < 0 || action >= kbm::kActionCount) return u"";
  const kbm::Bindings b = driver->bindings();
  std::u16string text;
  for (const kbm::Input key : b.keys[size_t(action)]) {
    if (key == kbm::kNoInput) continue;
    const char16_t glyph = prompt_icons::KeyGlyph(key);
    if (!glyph) return u"";  // no key slots: the names instead
    if (!text.empty()) text += u" ";
    text += glyph;
  }
  return text;
}

// The moves' names as the Options rows show them (Title Case), in the
// order of kbm::Action (input/bindings.h). bindings.cpp keeps its own
// English labels for controls.toml and the F6 developer window.
constexpr const char16_t* kActionNames[] = {
    trn(u"Move Up"), trn(u"Move Down"), trn(u"Move Left"), trn(u"Move Right"), trn(u"Walk (Hold)"),
    trn(u"Spin"), trn(u"Jump"), trn(u"Light Attack"), trn(u"Heavy Attack"), trn(u"Block (Hold)"),
    trn(u"Jack / Use"), trn(u"Titan Special Attack"), trn(u"Pocket / Unpocket"), trn(u"Map"), trn(u"Pause"),
    trn(u"Menu: Confirm"), trn(u"Menu: Back"), trn(u"Menu: Previous Tab"), trn(u"Menu: Next Tab"),
    trn(u"Menu: X Action"), trn(u"Menu: Y Action"), trn(u"D-pad Up"), trn(u"D-pad Down"), trn(u"D-pad Left"),
    trn(u"D-pad Right"), trn(u"Right Stick Up"), trn(u"Right Stick Down"), trn(u"Right Stick Left"),
    trn(u"Right Stick Right"), trn(u"Left Bumper"), trn(u"Left Stick Click"), trn(u"Right Stick Click"),
};
static_assert(std::size(kActionNames) == kbm::kActionCount, "one name per action, in kbm::Action order");

std::u16string KeyLabel(int input) { return KeyName(kbm::Input(input)); }

std::u16string ActionName(int action) {
  if (action < 0 || action >= kbm::kActionCount) return {};
  return tr(kActionNames[action]);
}

void SetHooks(Hooks hooks) { g_hooks = std::move(hooks); }

void SetFlagToSave(const char* name, const std::string& value) { SetFlag(name, value); }

void SaveChanged() {
  std::set<std::string> changed;
  {
    std::lock_guard lock(g_changed_mutex);
    changed.swap(g_changed);
  }
  if (changed.empty()) return;
  const std::filesystem::path path = game_folder::UserFolder() / "settings.toml";
  std::vector<std::string> lines;
  {
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) lines.push_back(line);
  }
  for (const std::string& name : changed) {
    const rex::cvar::FlagEntry* flag = rex::cvar::GetFlagInfo(name);
    if (!flag) continue;
    const std::string value = rex::cvar::GetFlagByName(name);
    // The line of this key, if any ("name = ...", maybe spaced differently).
    auto it = std::find_if(lines.begin(), lines.end(), [&](const std::string& l) {
      const size_t start = l.find_first_not_of(" \t");
      if (start == std::string::npos || l.compare(start, name.size(), name) != 0) return false;
      const size_t after = l.find_first_not_of(" \t", start + name.size());
      return after != std::string::npos && l[after] == '=';
    });
    if (value == flag->default_value) {
      if (it != lines.end()) lines.erase(it);  // back to its default: the file holds changes only
      continue;
    }
    const std::string line = name + " = " + TomlValue(*flag, value);
    if (it != lines.end()) {
      *it = line;
    } else {
      lines.push_back(line);
    }
  }
  // Temp file + rename: a crash mid-write never leaves half a file.
  const std::filesystem::path temp = path.string() + ".tmp";
  {
    std::ofstream out(temp, std::ios::trunc);
    for (const std::string& l : lines) out << l << '\n';
    if (!out) {
      REXLOG_WARN("Options: couldn't write {}", temp.string());
      return;
    }
  }
  std::error_code ec;
  std::filesystem::rename(temp, path, ec);
  if (ec) {
    REXLOG_WARN("Options: couldn't save {}: {}", path.string(), ec.message());
    return;
  }
  REXLOG_INFO("Options: saved {} setting(s) to {}", changed.size(), path.string());
}

}  // namespace options_settings
