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
#include "../guest_memory.h"
#include "../input/bindings.h"
#include "../input/keyboard_mouse.h"
#include "../input/background_input.h"
#include "../input/native_controllers.h"
#include "../input/prompt_icons.h"
#include "../ui/scrooby.h"
#include "../ui/level_up_screen.h"
#include "../ui/window_mode.h"
#include "../native/render_targets.h"
#include "../native/widescreen.h"
#include "../language/language.h"
#include "../language/texts.h"
#include "global_options.h"
#include "options_menu.h"
#include "../system/command_ring.h"

REXCVAR_DECLARE(int32_t, fps_cap);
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
// "[pad] or [key]" for a move both have; the pad alone without a key.
std::u16string PadOrKey(std::string_view pad, kbm::Action action) {
  const std::u16string key = Key(action);
  // TR: {0} = a controller button's picture, {1} = a key's picture ("[LB] or [Q]").
  return key.empty() ? Pad(pad) : trf(tr(u"{0} or {1}"), {Pad(pad), key});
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
    return std::u16string(tr(u"The most frames a second the game draws. The original runs at 30."));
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
    if (none()) return tr(u"The Xbox 360's graphics chip, imitated step by step: looks like the original.");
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
      default: return tr(u"The port's own renderer alone: the lightest on your PC.");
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
    return std::u16string(tr(u"Raise it until the darkest squares above can just be told apart."));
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
      case 0: return tr(u"No frame-rate counter.");
      case 1: return tr(u"The frame rate, in a corner of the screen (FPS Position).");
      case 2: return tr(u"The frame rate, its average and its slowest 1 % (the 1% low).");
      default: return tr(u"Also how long a frame takes, and how much of it the game works or waits.");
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
    return std::u16string(tr(u"Where the frame-rate counter sits on the screen."));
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
               ? tr(u"The original size.")
               : tr(u"The portraits, bars, counters and combo meters drawn smaller, each toward its own corner of the screen.");
  };
  return r;
}

Row HudFourPlayersRow() {
  return OnOffRow(tr(u"Smaller for 3-4 Players"), "hud_smaller_four_players", tr(u"On"), tr(u"Off"),
                  tr(u"With a third or fourth player in the game, the HUD is at most 80% so four corners fit. A HUD Size of 80% or less stays as it is."),
                  tr(u"The HUD keeps the HUD Size above with any number of players."));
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
    if (i == 0) return tr(u"Plays in a window you can move and resize.");
    if (i == 1) return tr(u"Fills the whole monitor (the one picked under Monitor).");
    return tr(u"Fills the whole monitor as an ordinary window without a border. The system treats it like any other window: switching to other programs and overlays work as in Windowed.");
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
    if (i == 0) return tr(u"Fullscreen fills the monitor the game is on.");
    if (i > int(window_mode::Displays().size())) {
      return tr(u"This monitor isn't connected: fullscreen fills the one the game is on.");
    }
    return tr(u"Fullscreen fills this monitor.");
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
                   {tr(u"The picture takes the window's shape: a wider window shows more of the world at the sides. Nothing is stretched."),
                    tr(u"The game's own mode for old 4:3 TVs: the menus and HUD fill a square-ish screen."),
                    tr(u"The game's own picture shape. A wider window gets black bars at the sides."),
                    tr(u"Ultrawide: more of the world at the sides. Nothing is stretched."),
                    tr(u"Super ultrawide, like two screens side by side: much more of the world at the sides.")});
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
                   {tr(u"In a wide picture, the HUD stays where the 16:9 game has it."),
                    tr(u"In a wide picture, the HUD's corner pieces move out to the corners of the screen.")});
  NeedsNativeOnly(r);
  return r;
}

// MOVIE SIDES (native_renderer.cpp, flag movie_sides): what fills the sides
// of a 16:9 movie in a wider picture; Blurred / Aurora also narrow the 3D
// cutscenes to their 16:9 framing with the same sides (present.frag).
Row MovieSidesRow() {
  Row r = LevelRow(tr(u"Movie Sides"), "movie_sides", {tr(u"Black"), tr(u"Blurred"), tr(u"Aurora")},
                   {tr(u"In a wide picture, movies have black bars at the sides, like on a 16:9 TV. Cutscenes use the whole width."),
                    tr(u"In a wide picture, movies and cutscenes keep their 16:9 framing; the sides show a blurred, darker copy."),
                    tr(u"In a wide picture, movies and cutscenes keep their 16:9 framing; the sides glow with the colours at their edges.")});
  NeedsNativeOnly(r);
  return r;
}

// MOTION BLUR (findings/34): ours (the 360 game has none), native only.
Row MotionBlurRow() {
  Row r = LevelRow(tr(u"Motion Blur"), "motion_blur", {tr(u"Off (original)"), tr(u"Low"), tr(u"Medium"), tr(u"High")},
                   {tr(u"No motion blur, like the original game."),
                    tr(u"A light smear of the scenery when the camera moves. The players stay sharp."),
                    tr(u"The scenery smears more when the camera moves. The players stay sharp."),
                    tr(u"A strong smear, as long as one frame of the original game's movement.")});
  NeedsNative(r);
  return r;
}

// RENDER RESOLUTION (findings/45): how many pixels the native renderer draws
// the game with, native only. The flag holds the picture's HEIGHT (-1 = the
// window's, effects/post_effects.cpp); the width follows the aspect ratio, so
// each choice shows the real size at the shape in use (2560 x 1080 at 21:9).
constexpr int kRenderHeights[] = {-1, 720, 900, 1080, 1440, 1800, 2160};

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
    if (h < 0) return tr(u"Drawn at the window's own size: the sharpest it can look on this screen. A big screen is heavy on your graphics card.");
    if (h == 720) return tr(u"Drawn at the Xbox 360's size.");
    if (h <= 1080) return tr(u"Sharper than the original. Light on your graphics card.");
    if (h <= 1440) return tr(u"Sharper still, heavier on your graphics card.");
    return tr(u"The sharpest picture, the heaviest on your graphics card.");
  };
  NeedsNative(r);
  return r;
}

// ANTI-ALIASING (findings/35): the MSAA sample count of the game's
// multisampled 3D surfaces, native only. Values up to what this GPU can do
// (they're in order, so the list is just cut).
Row AntiAliasingRow() {
  Row r = LevelRow(tr(u"Anti-aliasing"), "anti_aliasing", {tr(u"Off"), tr(u"2x (original)"), tr(u"4x"), tr(u"8x")},
                   {tr(u"No smoothing: jagged, shimmering edges, the lightest on your graphics card."),
                    tr(u"Edges smoothed with 2 samples per pixel, like the Xbox 360."),
                    tr(u"Smoother edges, 4 samples per pixel."),
                    tr(u"The smoothest edges, 8 samples per pixel: the heaviest on your graphics card.")});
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
                   {tr(u"Textures soften in the distance like the Xbox 360's."),
                    tr(u"Textures stay crisper in the distance and on slanted ground."),
                    tr(u"The crispest distance, with a little more shimmer when moving.")});
  NeedsNative(r);
  return r;
}

// SHADOW SOFTNESS (findings/41): how wide the characters' soft shadows fade
// at their edge (the shadow material's blur), native only.
Row ShadowSoftnessRow() {
  Row r = LevelRow(tr(u"Shadow Softness"), "shadow_softness", {tr(u"Sharper"), tr(u"Original"), tr(u"Softer"), tr(u"Softest")},
                   {tr(u"Shadows under the characters get a crisper edge."),
                    tr(u"Shadows fade at their edge like the Xbox 360's."),
                    tr(u"Shadows fade over a wider edge."),
                    tr(u"The softest shadows, fading the widest.")});
  NeedsNative(r);
  return r;
}

// SHARPENING (findings/41): a contrast-adaptive sharpening filter over the
// whole finished picture (our present pass), native only.
Row SharpeningRow() {
  Row r = LevelRow(tr(u"Sharpening"), "sharpening", {tr(u"Off (original)"), tr(u"Low"), tr(u"Medium"), tr(u"High")},
                   {tr(u"No sharpening, like the original game."),
                    tr(u"Fine detail a little crisper. Hard edges stay clean."),
                    tr(u"Crisper detail across the picture."),
                    tr(u"The crispest picture: may look grainy in places.")});
  NeedsNative(r);
  return r;
}

// DEPTH OF FIELD (findings/15): the game's own gentle blur of the distance,
// scaled on the way into its renderer, so both pictures follow.
Row DepthOfFieldRow() {
  return LevelRow(tr(u"Depth of Field"), "depth_of_field", {tr(u"Off"), tr(u"Original"), tr(u"Strong")},
                  {tr(u"The distance stays sharp."),
                   tr(u"The distance is gently blurred, like the original game."),
                   tr(u"The distance is blurred twice as much.")});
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
      return now.empty() ? tr(u"Plays on the system's sound output, and follows it when you switch.")
                         : trf(tr(u"Plays on the system's sound output (now: {0}), and follows it when you switch."),
                               {FullName(now)});
    }
    const auto connected = sound_out::PlaybackDevices();
    if (std::find(connected.begin(), connected.end(), list[size_t(i)]) == connected.end()) {
      // TR: {0} = the sound device's full name.
      return trf(tr(u"{0} isn't connected: the system's sound output plays instead."), {FullName(list[size_t(i)])});
    }
    // TR: {0} = the sound device's full name.
    return trf(tr(u"Plays on {0} only."), {FullName(list[size_t(i)])});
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
      case 1: return tr(u"Two speakers: the game's surround sound folded into left and right.");
      case 2: return tr(u"Stereo for headphones: a little of each side reaches the other ear, like speakers in a room, so nothing sits inside one ear.");
      case 3: return tr(u"Six speakers: front, centre, bass and the two behind you, as the game mixes them.");
      case 4: return tr(u"Eight speakers: the surround pair plays on both the side and the back speakers.");
      default: return tr(u"The game's surround sound goes to the device as it is, and your system fits it to your speakers.");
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
    return i == 1 ? std::u16string(tr(u"Up and down are flipped when you aim the reticle."))
                  : std::u16string(tr(u"Aiming the reticle: up is up."));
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
      return std::u16string(i == 1 ? tr(u"Dark keys in the button prompts.") : tr(u"Light keys in the button prompts."));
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
    const std::u16string text = i == 0   ? tr(u"Matches player 1's controller.")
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
    return std::u16string(tr(u"Every keyboard and mouse key back as it came."));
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
                   {tr(u"The cursor stays on screen until a controller is used."),
                    tr(u"The cursor fades out 1 second after the mouse stops. Move the mouse to bring it back."),
                    tr(u"The cursor fades out 3 seconds after the mouse stops. Move the mouse to bring it back."),
                    tr(u"The cursor fades out 5 seconds after the mouse stops. Move the mouse to bring it back.")});
  r.unavailable = NoKeyboard;
  return r;
}

// VIBRATION (input/native_controllers.cpp, 2026-11-12): the controllers' rumble
// off, at the game's strength (Low, the default), or twice it (High). The
// original only had on / off (its own Vibration option, gone with the port's
// Options page).
Row VibrationRow() {
  Row r = LevelRow(tr(u"Vibration"), "vibration", {tr(u"Off"), tr(u"Low"), tr(u"High")},
                   {tr(u"Controllers never vibrate."),
                    tr(u"Controllers vibrate like the original game."),
                    tr(u"Controllers vibrate twice as strongly as the original game.")});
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
                   tr(u"The game pauses by itself when its window loses the focus in a level."));
  const auto set = r.set;
  // SDL is told at once (its background-events hint), not at the next frame.
  r.set = [set](Env& e, int i) {
    set(e, i);
    background_input::Apply();
  };
  return r;
}

std::vector<Row> ControlsRows() {
  std::vector<Row> rows{InvertAxisRow(), VibrationRow(), MouseAimingRow(), CursorFadeRow(), BackgroundInputRow(), Heading(tr(u"Button Pictures")), KeyboardIconsRow(),
                        ControllerIconsRow()};
  // The keys start under a heading of their own.
  rows.push_back(Heading(tr(u"Keyboard and Mouse Keys")));
  for (const KeyRowInfo& k : kKeyRows) {
    Row r;
    r.label = ActionName(k.action);
    r.kind = Kind::kKey;
    r.key_action = k.action;
    r.describe = [k](Env&, int) -> std::u16string {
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
        const std::u16string pad = Pad(kbm::Info(k.action).pad);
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

std::vector<Row> GameplayRows() {
  Row friendly_fire = OnOffRow(tr(u"Friendly Fire"), "friendly_fire", tr(u"On"), tr(u"Off"),
                               tr(u"Players' attacks hurt each other, as in the original game."),
                               tr(u"A partner's hits pass harmlessly: no damage, combos untouched."));
  Row partner_hits = OnOffRow(tr(u"Partner Hits"), "friendly_hits_break_combo", tr(u"End Combos"), tr(u"Keep Combos"),
                              tr(u"Getting hit by a partner ends your hit combo, as in the original game."),
                              tr(u"A partner's hit doesn't end your combo."));
  // Nothing to keep when partners can't hit each other at all.
  partner_hits.unavailable = [](Env&) {
    return rex::cvar::Query<bool>("friendly_fire") ? std::u16string()
                                                   : std::u16string(tr(u"Friendly Fire is off: partners can't hit you."));
  };
  Row simple_spinning = OnOffRow(tr(u"Simple Spinning"), "simple_spinning", tr(u"On"), tr(u"Off"), u"", u"",
                                 /*off_first=*/true);
  // The texts show the buttons (the Spin key as it's bound now).
  simple_spinning.describe = [](Env&, int i) -> std::u16string {
    const std::u16string key = Key(kbm::kSpin);
    if (i == 1) {
      // TR: {0} = the LB button's picture, {1} = the left stick's picture.
      if (key.empty()) return trf(tr(u"One button spins: {0} on a controller. Circling {1} still works."),
                                  {Pad("LB"), Pad("Left stick")});
      // TR: {0} = the LB button's picture, {1} = the Spin key's picture, {2} = the left stick's picture.
      return trf(tr(u"One button spins: {0} on a controller, {1} on the keyboard. Circling {2} still works."),
                 {Pad("LB"), key, Pad("Left stick")});
    }
    // TR: {0} = the left stick's picture.
    if (key.empty()) return trf(tr(u"Circle {0} to spin, as in the original game."), {Pad("Left stick")});
    // TR: {0} = the left stick's picture, {1} = the Spin key's picture.
    return trf(tr(u"Circle {0} to spin, as in the original game. {1} does nothing."), {Pad("Left stick"), key});
  };
  Row keep_spinning = OnOffRow(tr(u"Keep Spinning"), "keep_spinning", tr(u"Hold to Spin"), tr(u"Original"), u"", u"",
                               /*off_first=*/true);
  keep_spinning.describe = [](Env&, int i) -> std::u16string {
    if (i == 1) {
      // TR: {0} = the spin button / key pictures ("[LB] or [Q]"), {1} = the left stick's picture.
      return trf(tr(u"Hold {0} (or keep circling {1}) and Crash keeps spinning, until he gets dizzy."),
                 {PadOrKey("LB", kbm::kSpin), Pad("Left stick")});
    }
    // TR: {0} = the light attack's button / key pictures ("[X] or [LMB]").
    return trf(tr(u"Spin, then press {0} again and again to keep spinning, as in the original game."),
               {PadOrKey("X", kbm::kLightAttack)});
  };
  // Holding the spin needs a spin you can hold: the button of Simple Spinning.
  keep_spinning.unavailable = [](Env&) {
    return rex::cvar::Query<bool>("simple_spinning") ? std::u16string()
                                                     : std::u16string(tr(u"Turn on Simple Spinning first."));
  };
  // SPLIT SCREEN (players/split_screen.h, findings/70): one view per player,
  // each with the game's own camera; drawn by the port's renderer only.
  Row split_screen = OnOffRow(tr(u"Split Screen"), "split_screen", tr(u"On"), tr(u"Off"),
                              tr(u"Every player gets their own part of the screen and their own camera."),
                              tr(u"Everyone shares one screen."), true);
  NeedsNative(split_screen);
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
    return i == 0 ? std::u16string(tr(u"With two players, the screen is split down the middle: one tall view each."))
                  : std::u16string(tr(u"With two players, the screen is split across: one wide view each."));
  };
  NeedsNative(split_layout);
  {
    // (NeedsNative's reason first, then "needs split screen")
    auto native_reason = split_layout.unavailable;
    split_layout.unavailable = [native_reason](Env& env) -> std::u16string {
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
    return i == 0 ? std::u16string(tr(u"Each player's half sees through the game's own lens: close up."))
                  : std::u16string(tr(u"Each player's half sees more of the world around them (a wider lens)."));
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
    if (i == 0) return tr(u"With three players, the third player's view stretches across its whole row: a wide view.");
    if (i == 1) {
      return tr(u"With three players, the third player's view is as big as the others, with its own picture blurred beside it.");
    }
    return tr(u"With three players, the third player's view is as big as the others, with black beside it.");
  };
  split_three.unavailable = split_layout.unavailable;
  Row split_three_row;
  split_three_row.label = tr(u"Third Player's Row");
  split_three_row.values = [](Env&) { return std::vector<std::u16string>{tr(u"Bottom"), tr(u"Top")}; };
  split_three_row.get = [](Env&) { return std::clamp(int(rex::cvar::Query<int32_t>("split_screen_three_alone")), 0, 1); };
  split_three_row.set = [](Env&, int i) { SetFlag("split_screen_three_alone", std::to_string(i)); };
  split_three_row.describe = [](Env&, int i) -> std::u16string {
    return i == 0 ? std::u16string(tr(u"With three players, players 1 and 2 share the top of the screen, player 3 has the bottom."))
                  : std::u16string(tr(u"With three players, player 3 has the top of the screen, players 1 and 2 share the bottom."));
  };
  split_three_row.unavailable = split_layout.unavailable;
  // Co-op first (the camera rows were a tab of their own until 2026-10-24:
  // both only matter with partners), then spinning.
  return {Heading(tr(u"Co-op")),
          friendly_fire,
          partner_hits,
          OnOffRow(tr(u"Co-op Camera"), "coop_camera", tr(u"Frame Everyone"), tr(u"Original"),
                   tr(u"The camera pulls back to keep every player on screen."),
                   tr(u"The camera of the original game.")),
          split_screen,
          split_layout,
          split_lens,
          split_three,
          split_three_row,
          Heading(tr(u"Spinning")),
          simple_spinning,
          keep_spinning};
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

void AddRestart(Row& r) {
  r.warn = [](Env&, int) {
    return language::RestartNeeded()
               ? std::u16string(tr(u"Takes effect when the game starts again: Restart Now, or next time you play."))
               : std::u16string();
  };
  r.x_label = tr(u"Restart Now");
  r.x_shown = [](Env&, int) { return language::RestartNeeded(); };
  r.x_confirm = [](Env&) {
    return options_menu::InMainMenu() ? std::u16string()
                                      : std::u16string(tr(u"Restart now? Anything since your last save will be lost."));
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
    std::u16string text = tr(u"Menus, tutorials and messages in this language. The voices are chosen below.");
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
        return std::u16string(tr(u"The disc has no voices in the text's language: the characters speak English."));
      }
      // TR: {0} = the language's name in its own language ("Deutsch").
      return trf(tr(u"The characters speak the text's language: {0}."), {voice.name});
    }
    return std::u16string(tr(u"The characters speak this language, whatever the text is."));
  };
  AddRestart(r);
  return r;
}

// ACHIEVEMENTS (achievements/achievements.h): the notification (through the
// game's message bar), and its sound (the game's own reward stinger; the row
// was "Jingle", renamed "Sound" with a description, 2026-12-15).
Row AchievementPopupsRow() {
  return OnOffRow(tr(u"Notifications"), "achievement_popups", tr(u"On"), tr(u"Off"),
                  tr(u"A card slides up at the bottom of the screen when you earn an achievement."),
                  tr(u"No card: achievements are still earned and kept."));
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
                  tr(u"The game's own wide message bar."));
}

// LEVEL-UPS (ui/level_up_screen.h, 2026-12-11): a card on the same message
// bar instead of the game's paused "Level Up!" screen.
// With two or more players it is always the card (level_up_screen::CardForced):
// the row shows Card, greyed, and can't be changed until one player is left.
Row LevelUpCardRow() {
  Row r = OnOffRow(tr(u"Level Ups"), "level_up_card", tr(u"Card"), tr(u"Screen"),
                   tr(u"A level-up shows as a card at the bottom, with its sound: play goes on."),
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
                   {tr(u"The game's own colours."),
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
    return tr(u"How strongly the colours are corrected: 0% keeps the original colours.");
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
                   tr(u"The game's flashes and glows are much weaker."),
                   tr(u"Flashes and glows as in the original game."), true);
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
                  {tr(u"The camera doesn't shake in play. Cutscenes keep their own shaking."),
                   tr(u"The camera shakes a little when something heavy lands, explodes or hits. Cutscenes are unchanged."),
                   tr(u"The camera shakes a bit over half as much as in the original game. Cutscenes are unchanged."),
                   tr(u"The camera shakes as in the original game.")});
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
                  tr(u"Menus, pulses and slow motion as in the original game."), true);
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
             : std::u16string(tr(u"No subtitles. The voices play as always."));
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
    return std::u16string(tr(u"How big the subtitles' letters are. Long lines wrap onto a second row."));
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
    if (i == 0) return tr(u"No box behind the subtitles: only the letters and their dark outline.");
    if (i * kOpacityStep >= 100) return tr(u"A solid black box behind the subtitles.");
    return tr(u"A dark box behind the subtitles; the higher, the less of the picture shows through it.");
  };
  return r;
}

Row SubtitleSpeakersRow() {
  return OnOffRow(tr(u"Speaker Names"), "subtitles_speakers", tr(u"On"), tr(u"Off"),
                  tr(u"Who is speaking, in front of the line (when it is known)."),
                  tr(u"Only the spoken words."), true);
}

// The speakers' names in their characters' colours (subtitles/speakers.tsv,
// findings/63 s.26) or all in the menus' yellow: subtitles_speaker_colours.
// On by default (the colours are part of the subtitles, which the original
// didn't have). Only matters with Speaker Names on.
Row SubtitleSpeakerColoursRow() {
  return OnOffRow(tr(u"Character Colours"), "subtitles_speaker_colours", tr(u"On"), tr(u"Off"),
                  tr(u"Each speaker's name in its character's own colour."),
                  tr(u"Every speaker's name in yellow."), true);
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
    if (kLingerSteps[i] == 0) return tr(u"A subtitle disappears as soon as its line has been spoken.");
    return tr(u"How long a subtitle stays after its line has been spoken, so it can be read to the end.");
  };
  return r;
}

std::vector<Tab> Build() {
  // THE LAYOUT (sorted 2026-10-24: Display = the screen and the window,
  // Graphics = how the picture is drawn; Camera folded into Gameplay's Co-op
  // heading). Headings are rows that can't be selected.
  std::vector<Tab> tabs;
  Row renderer = RendererRow();
  AddDualMode(renderer);
  tabs.push_back({tr(u"Display"),
                  {WindowModeRow(), MonitorRow(), VsyncRow(), FrameRateRow(), BrightnessRow(),
                   AspectRatioRow(), MovieSidesRow(),
                   Heading(tr(u"HUD")), HudSizeRow(), HudFourPlayersRow(), WidescreenHudRow(), MessageBarRow(), LevelUpCardRow(),
                   Heading(tr(u"Frame Counter")), FpsCounterRow(), FpsPositionRow(),
                   // achievements/achievements.h: the card at the bottom centre.
                   Heading(tr(u"Achievements")), AchievementPopupsRow(), AchievementJingleRow()}});
  // Renderer first: it decides which rows under it are greyed out.
  tabs.push_back({tr(u"Graphics"),
                  {renderer, Heading(tr(u"Quality")), RenderResolutionRow(), AntiAliasingRow(), SmoothCutoutsRow(),
                   TextureSharpnessRow(), SharpeningRow(), Heading(tr(u"Effects")), ShadowSoftnessRow(),
                   MotionBlurRow(), DepthOfFieldRow()}});
  tabs.push_back(
      {tr(u"Audio"),
       {VolumeRow(tr(u"Music"), {global_options::Volume::kMusic, 0, 0},
                  tr(u"How loud the music plays."), true),
        VolumeRow(tr(u"Dialogue"), {global_options::Volume::kDialogue, kSoundDialogueBank, kSoundDialogue},
                  tr(u"How loud the characters talk."), false),
        VolumeRow(tr(u"SFX"), {global_options::Volume::kSfx, kSoundSfxBank, kSoundSfx},
                  tr(u"How loud hits, crates, footsteps and the rest are."), false),
        VolumeRow(tr(u"Movies"), {global_options::Volume::kMovies, 0, 0},
                  tr(u"How loud the movies play: the intros and the story cartoons."), false),
        Heading(tr(u"Output")), OutputDeviceRow(), SpeakersRow()}});
  tabs.push_back({tr(u"Controls"), ControlsRows()});
  tabs.push_back({tr(u"Gameplay"), GameplayRows()});
  tabs.push_back({tr(u"Language"), {TextLanguageRow(), VoiceLanguageRow()}});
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
