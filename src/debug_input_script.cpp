// =============================================================================
// debug_input_script.cpp -- see debug_input_script.h for the why and how
// =============================================================================

#include "debug_input_script.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <string_view>

#if defined(__unix__)
#include <fcntl.h>     // open
#include <poll.h>      // poll: wait for FIFO data with a timeout
#include <sys/stat.h>  // mkfifo
#include <unistd.h>    // read, close
#endif

#include <rex/logging.h>

#include "achievements/achievements.h"
#include "cheats/cheat_menu.h"
#include "cheats/cheats.h"
#include "debug_console.h"
#include "input/keyboard_mouse.h"
#include "players/dummy_players.h"
#include "players/players_setup.h"
#include "subtitles/subtitles.h"

REXCVAR_DEFINE_STRING(debug_input_script, "", "CrashMoM",
                      "Debug: timed input taps, e.g. \"8000:start,30000:lsright:2000\" "
                      "(ms since launch[:hold ms, default 150]; empty = off)");
REXCVAR_DEFINE_STRING(debug_input_fifo, "", "CrashMoM",
                      "Debug: named pipe to read live input commands from, one per "
                      "line: \"<inputs> [hold ms]\" (Linux; empty = off)");
REXCVAR_DEFINE_INT32(debug_fake_pads, 0, "CrashMoM",
                     "Dummy controllers for testing co-op: 1-3 fake controllers (players 2-4 by default), "
                     "driven from the Cheats menu's Dummy players section (follow / copy a player, buttons) "
                     "or by \"p<N>.\" commands in --debug_input_script / --debug_input_fifo (0 = off)");
REXCVAR_DEFINE_STRING(debug_fake_pad_names, "", "CrashMoM",
                      "Debug: the names --debug_fake_pads' controllers 2, 3, 4 show (Players screen, "
                      "logs), comma-separated, e.g. \"DualSense Wireless Controller,Nintendo Switch Pro "
                      "Controller\" (screenshots); empty = \"Debug fake controller N\"");

// Xbox types (X_RESULT, X_ERROR_*, X_INPUT_STATE...) live in these.
using namespace rex;
using namespace rex::input;

namespace {

// The driver while it exists (Live()).
std::atomic<ScriptedInputDriver*> g_live{nullptr};

// Any value no other driver uses. The SDK's own synthetic devices use ASCII
// tags ("NOP\0", "MNK\0"); this is "SCR\0". SDL pads count up from small ints.
// The extra fake controllers are "SCR\1".."SCR\3".
constexpr DeviceId kScriptDevice = static_cast<DeviceId>(0x53435200);
DeviceId PadDevice(int pad) { return static_cast<DeviceId>(0x53435200 + pad); }

// Stick directions, above the 16 XInput button bits.
constexpr uint32_t kStickLUp = 1u << 16, kStickLDown = 1u << 17;
constexpr uint32_t kStickLLeft = 1u << 18, kStickLRight = 1u << 19;
constexpr uint32_t kStickRUp = 1u << 20, kStickRDown = 1u << 21;
constexpr uint32_t kStickRLeft = 1u << 22, kStickRRight = 1u << 23;
// Triggers, pressed all the way (LT = the titan special, RT = block).
constexpr uint32_t kTriggerL = 1u << 24, kTriggerR = 1u << 25;

// Input name -> bit (buttons are X_INPUT_GAMEPAD_* from rex/input/input.h).
uint32_t InputFromName(std::string_view name) {
  struct Entry {
    std::string_view name;
    uint32_t bit;
  };
  static constexpr Entry kInputs[] = {
      {"up", 0x0001},         {"down", 0x0002},        {"left", 0x0004},
      {"right", 0x0008},      {"start", 0x0010},       {"back", 0x0020},
      {"l3", 0x0040},         {"r3", 0x0080},  // the sticks' clicks
      {"lb", 0x0100},         {"rb", 0x0200},          {"a", 0x1000},
      {"b", 0x2000},          {"x", 0x4000},           {"y", 0x8000},
      {"lsup", kStickLUp},    {"lsdown", kStickLDown}, {"lsleft", kStickLLeft},
      {"lsright", kStickLRight}, {"rsup", kStickRUp},  {"rsdown", kStickRDown},
      {"rsleft", kStickRLeft},   {"rsright", kStickRRight},
      {"lt", kTriggerL},         {"rt", kTriggerR},
  };
  for (const Entry& e : kInputs) {
    if (e.name == name) {
      return e.bit;
    }
  }
  return 0;
}

// "a+lsright" -> bits. 0 if empty or any name is unknown.
uint32_t ParseInputs(std::string_view names) {
  uint32_t inputs = 0;
  while (!names.empty()) {
    size_t plus = names.find('+');
    uint32_t bit = InputFromName(names.substr(0, plus));
    if (!bit) {
      return 0;
    }
    inputs |= bit;
    names = plus == std::string_view::npos ? std::string_view() : names.substr(plus + 1);
  }
  return inputs;
}

// "p3.lsup+a" -> pad 2 (zero-based) and "lsup+a"; no prefix = pad 0. -1 if
// the prefix names a pad that doesn't exist (pads = how many there are).
int SplitPad(std::string_view& command, int pads) {
  if (command.size() >= 3 && command[0] == 'p' && command[2] == '.' && command[1] >= '1' &&
      command[1] <= '9') {
    const int pad = command[1] - '1';
    command.remove_prefix(3);
    return pad < pads ? pad : -1;
  }
  return 0;
}

// Stick axis from two opposite directions: full tilt one way, the other, or 0.
int16_t Axis(uint32_t inputs, uint32_t negative, uint32_t positive) {
  if (inputs & positive) return 32767;
  if (inputs & negative) return -32768;
  return 0;
}

}  // namespace

std::unique_ptr<ScriptedInputDriver> ScriptedInputDriver::CreateFromCvars() {
  std::string_view rest = REXCVAR_GET(debug_input_script);
  const std::string& fifo = REXCVAR_GET(debug_input_fifo);
  const int pads = 1 + std::clamp(REXCVAR_GET(debug_fake_pads), 0, kMaxPads - 1);
  // The debug console (debug_console.h) forwards input lines to this driver,
  // so it needs one too.
  if (rest.empty() && fifo.empty() && pads == 1 && REXCVAR_GET(debug_console).empty()) {
    return nullptr;
  }
  std::vector<Tap> taps;
  while (!rest.empty()) {
    // Split off one "<time>:<inputs>[:<hold>]" token.
    size_t comma = rest.find(',');
    std::string_view token = rest.substr(0, comma);
    rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);

    size_t colon1 = token.find(':');
    size_t colon2 = colon1 == std::string_view::npos ? colon1 : token.find(':', colon1 + 1);
    int64_t time_ms = -1, hold_ms = kDefaultHoldMs;
    uint32_t inputs = 0;
    int pad = 0;
    if (colon1 != std::string_view::npos) {
      std::from_chars(token.data(), token.data() + colon1, time_ms);
      std::string_view names = token.substr(colon1 + 1, colon2 - colon1 - 1);
      pad = SplitPad(names, pads);
      inputs = pad < 0 ? 0 : ParseInputs(names);
      if (colon2 != std::string_view::npos) {
        std::from_chars(token.data() + colon2 + 1, token.data() + token.size(), hold_ms);
      }
    }
    if (time_ms < 0 || !inputs || hold_ms <= 0) {
      REXLOG_ERROR("debug_input_script: can't parse \"{}\", script ignored", token);
      return nullptr;
    }
    taps.push_back({time_ms, hold_ms, inputs, pad});
  }
  REXLOG_INFO("debug_input_script: {} scripted taps, {} fake controller{}{}", taps.size(), pads,
              pads == 1 ? "" : "s",
              fifo.empty() ? std::string() : ", live commands from " + fifo);
  std::unique_ptr<ScriptedInputDriver> driver(new ScriptedInputDriver(std::move(taps), pads));
  if (!fifo.empty()) {
    driver->fifo_thread_ = std::thread([d = driver.get(), fifo] { d->FifoThread(fifo); });
  }
  return driver;
}

// InputDriver's constructor wants a window + z-order for drivers that read
// window events. We read none, so null / 0.
ScriptedInputDriver::ScriptedInputDriver(std::vector<Tap> taps, int pads)
    : InputDriver(nullptr, 0),
      start_(std::chrono::steady_clock::now()),
      pads_(pads),
      taps_(std::move(taps)) {
  g_live = this;
}

ScriptedInputDriver* ScriptedInputDriver::Live() { return g_live; }

int ScriptedInputDriver::PadOf(DeviceId id) const {
  for (int pad = 0; pad < pads_; ++pad) {
    if (id == PadDevice(pad)) return unplugged_[pad] ? -1 : pad;  // unplugged: not connected
  }
  return -1;
}

ScriptedInputDriver::~ScriptedInputDriver() {
  g_live = nullptr;
  stop_ = true;
  if (fifo_thread_.joinable()) {
    fifo_thread_.join();  // it polls with a timeout, so this is quick
  }
}

int64_t ScriptedInputDriver::NowMs() const {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                               start_)
      .count();
}

// One live command (a FIFO line, or a debug console line: debug_console.h).
// Returns false (and logs why) when it isn't understood.
bool ScriptedInputDriver::HandleLine(const std::string& line) {
  bool ok = true;
  std::string_view view(line);
  // "key <Name> [<hold_ms>]": a keyboard / mouse key, through the
  // keyboard driver's bindings (input/keyboard_mouse.h), as if typed.
  if (view.substr(0, 4) == "key ") {
    std::string_view rest = view.substr(4);
    size_t space = rest.find(' ');
    int64_t hold_ms = kDefaultHoldMs;
    if (space != std::string_view::npos) {
      std::from_chars(rest.data() + space + 1, rest.data() + rest.size(), hold_ms);
    }
    if (hold_ms > 0 && kbm::KeyboardMouseDriver::DebugTap(rest.substr(0, space), hold_ms)) {
      REXLOG_INFO("debug_input_fifo: t={} ms \"{}\"", NowMs(), line);
    } else {
      REXLOG_WARN("debug_input_fifo: ignoring \"{}\" (unknown key, or no keyboard driver)",
                  line);
      ok = false;
    }
    return ok;
  }
  // "type <text>": characters typed on a name screen (keyboard text mode,
  // input/name_typing.h), as SDL's text input would hand them.
  if (view.substr(0, 5) == "type ") {
    if (kbm::KeyboardMouseDriver::DebugType(view.substr(5))) {
      REXLOG_INFO("debug_input_fifo: t={} ms \"{}\"", NowMs(), line);
      return true;
    }
    REXLOG_WARN("debug_input_fifo: ignoring \"{}\" (no name screen up)", line);
    return false;
  }
  // "mouse <x> <y>": the pointer over the picture (0..1 across, 0..1 down),
  // as if the mouse moved there (input/mouse_menus.h). Clicks: "key LMB".
  if (view.substr(0, 6) == "mouse ") {
    float x = -1, y = -1;
    if (std::sscanf(line.c_str() + 6, "%f %f", &x, &y) == 2 && kbm::KeyboardMouseDriver::DebugPointer(x, y)) {
      REXLOG_INFO("debug_input_fifo: t={} ms \"{}\"", NowMs(), line);
      return true;
    }
    REXLOG_WARN("debug_input_fifo: ignoring \"{}\" (mouse <x 0-1> <y 0-1>)", line);
    return false;
  }
  // "look <dx> <dy>": the mouse moved that many pixels while it turns the free
  // camera (players/free_look.h).
  if (view.substr(0, 5) == "look ") {
    float x = 0, y = 0;
    if (std::sscanf(line.c_str() + 5, "%f %f", &x, &y) == 2 && kbm::KeyboardMouseDriver::DebugLook(x, y)) return true;
    REXLOG_WARN("debug_input_fifo: ignoring \"{}\" (look <dx> <dy>, only while the mouse turns the camera)", line);
    return false;
  }
  // "dummy <N> follow <P>" / "dummy <N> copy <P>" / "dummy <N> idle": dummy
  // controller N (2-4) follows / copies player P (1-4) (players/dummy_players.h).
  if (view.substr(0, 6) == "dummy ") {
    int n = 0, p = 1;
    char what[16] = {};
    const int got = std::sscanf(line.c_str() + 6, "%d %15s %d", &n, what, &p);
    const std::string mode = what;
    // "dummy <N> model <M>": which controller it pretends to be (0 = none).
    if (got == 3 && n >= 2 && n <= 4 && mode == "model" && p >= 0 && p < dummy_players::ModelCount()) {
      dummy_players::SetModel(n - 2, p);
      return true;
    }
    if (got >= 2 && n >= 2 && n <= 4 && (mode == "idle" || ((mode == "follow" || mode == "copy") && got == 3 &&
                                                             p >= 1 && p <= 4))) {
      dummy_players::SetMode(n - 2,
                             mode == "idle"     ? dummy_players::Mode::kIdle
                             : mode == "follow" ? dummy_players::Mode::kFollow
                                                : dummy_players::Mode::kCopy,
                             p - 1);
      return true;
    }
    REXLOG_WARN("debug_input_fifo: ignoring \"{}\" (dummy <2-4> follow|copy <1-4> / dummy <2-4> idle)", line);
    return false;
  }
  // "subtitle <seconds> <text>": a test line on the subtitles' stack, as if a
  // voice of that length had started (subtitles/subtitles.h DebugLine).
  if (view.substr(0, 9) == "subtitle ") {
    double seconds = 0;
    int used = 0;
    if (std::sscanf(line.c_str() + 9, "%lf %n", &seconds, &used) >= 1 && seconds > 0 &&
        size_t(9 + used) < line.size()) {
      subtitles::DebugLine(seconds, line.substr(size_t(9 + used)));
      REXLOG_INFO("debug_input_fifo: t={} ms \"{}\"", NowMs(), line);
      return ok;
    }
    REXLOG_WARN("debug_input_fifo: ignoring \"{}\" (subtitle <seconds> <text>)", line);
    return false;
  }
  // "achievement list|show <id>|unlock <id>" (achievements/achievements.h).
  if (view.substr(0, 12) == "achievement ") {
    if (achievements::DebugCommand(view.substr(12))) {
      REXLOG_INFO("debug_input_fifo: t={} ms \"{}\"", NowMs(), line);
      return ok;
    }
    REXLOG_WARN("debug_input_fifo: ignoring \"{}\" (achievement list|show <id>|unlock <id>)", line);
    return false;
  }
  // "players [list]": the Players screen's cards into the log (players/players_setup.h).
  if (view == "players" || view.substr(0, 8) == "players ") {
    if (players_setup::DebugCommand(view.size() > 8 ? view.substr(8) : std::string_view{})) {
      REXLOG_INFO("debug_input_fifo: t={} ms \"{}\"", NowMs(), line);
      return ok;
    }
    REXLOG_WARN("debug_input_fifo: ignoring \"{}\" (players [list])", line);
    return false;
  }
  // "cheat <command>": a cheat menu switch / action (cheats/cheats.h).
  if (view.substr(0, 6) == "cheat ") {
    // "cheat menu" opens / closes the F5 window (draws it: a crash check).
    if (view.substr(6) == "menu") {
      cheat_menu::Toggle();
      REXLOG_INFO("debug_input_fifo: t={} ms \"{}\"", NowMs(), line);
    } else if (cheats::DebugCommand(view.substr(6))) {
      REXLOG_INFO("debug_input_fifo: t={} ms \"{}\"", NowMs(), line);
    } else {
      REXLOG_WARN("debug_input_fifo: ignoring \"{}\" (unknown cheat command)", line);
      ok = false;
    }
    return ok;
  }
  // "[p<N>.]<inputs> [<hold_ms>]"
  const int pad = SplitPad(view, pads_);
  // "p<N>.unplug" / "p<N>.plug": an extra fake controller pulled out / back.
  if (pad >= 0 && (view == "unplug" || view == "plug")) {
    unplugged_[pad] = view == "unplug";
    REXLOG_INFO("debug_input_fifo: fake controller {} {}", pad + 1,
                view == "unplug" ? "unplugged" : "plugged back in");
    return ok;
  }
  size_t space = view.find(' ');
  uint32_t inputs = ParseInputs(view.substr(0, space));
  int64_t hold_ms = kDefaultHoldMs;
  if (space != std::string_view::npos) {
    std::from_chars(view.data() + space + 1, view.data() + view.size(), hold_ms);
  }
  if (pad < 0 || !inputs || hold_ms <= 0) {
    REXLOG_WARN("debug_input_fifo: ignoring \"{}\"", line);
    return false;
  }
  int64_t now = NowMs();
  REXLOG_INFO("debug_input_fifo: t={} ms \"{}\"", now, line);
  std::lock_guard<std::mutex> lock(mutex_);
  taps_.push_back({now, hold_ms, inputs, pad});
  return true;
}

void ScriptedInputDriver::FifoThread(std::string path) {
#if defined(__unix__)
  // Create the pipe if it isn't there yet (EEXIST is fine). Opening it
  // read+write means the open doesn't block waiting for a writer, and we
  // never see end-of-file when one `echo` finishes.
  mkfifo(path.c_str(), 0600);
  int fd = open(path.c_str(), O_RDWR | O_NONBLOCK);
  if (fd < 0) {
    REXLOG_ERROR("debug_input_fifo: can't open {}: {}", path, std::strerror(errno));
    return;
  }
  std::string pending;  // bytes read but not yet a complete line
  char buf[256];
  while (!stop_) {
    pollfd p{fd, POLLIN, 0};
    if (poll(&p, 1, 200) <= 0) {
      continue;  // timeout: re-check stop_
    }
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n <= 0) {
      continue;
    }
    pending.append(buf, size_t(n));
    size_t eol;
    while ((eol = pending.find('\n')) != std::string::npos) {
      std::string line = pending.substr(0, eol);
      pending.erase(0, eol + 1);
      HandleLine(line);
    }
  }
  close(fd);
#else
  REXLOG_ERROR("debug_input_fifo: only supported on Linux ({} ignored)", path);
#endif
}

X_STATUS ScriptedInputDriver::Setup() {
  return X_STATUS_SUCCESS;  // nothing to open
}

void ScriptedInputDriver::EnumerateDevices(std::vector<DeviceInfo>& out) {
  if (!unplugged_[0]) {  // "p1.unplug": the first one pulled out too
  DeviceInfo info;
  info.id = kScriptDevice;
  info.name = "Debug input script";
  // Synthetic, named like the extra ones below: player 1 by default, and it
  // counts as a real device for player 1 (input/players.h), so a test run
  // without the keyboard isn't "player 1 lost its controller"
  // (players/lost_controller.h).
  info.guid = "debug-pad-1";
  info.synthetic = true;
  out.push_back(info);
  }
  // The extra fake controllers: synthetic too, told apart by their guid
  // "debug-pad-<N>" (N = 2-4), which input/players.h turns into player N.
  for (int pad = 1; pad < pads_; ++pad) {
    if (unplugged_[pad]) continue;  // "p<N>.unplug": not connected any more
    DeviceInfo extra;
    extra.id = PadDevice(pad);
    extra.name = "Debug fake controller " + std::to_string(pad + 1);
    {  // --debug_fake_pad_names: the pad-th name of the list, if given
      std::string_view list = REXCVAR_GET(debug_fake_pad_names);
      for (int n = pad - 1; n > 0 && !list.empty(); --n) {
        const size_t comma = list.find(',');
        list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
      }
      const std::string_view name = list.substr(0, list.find(','));
      if (!name.empty()) extra.name = std::string(name);
    }
    extra.guid = "debug-pad-" + std::to_string(pad + 1);
    extra.synthetic = true;
    out.push_back(extra);
  }
}

X_RESULT ScriptedInputDriver::GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) {
  const int pad = PadOf(id);
  if (pad < 0) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  const int64_t now_ms = NowMs();
  std::lock_guard<std::mutex> lock(mutex_);
  Inputs inputs = 0;
  for (const Tap& tap : taps_) {
    if (tap.pad == pad && now_ms >= tap.start_ms && now_ms < tap.start_ms + tap.hold_ms) {
      inputs |= tap.inputs;
    }
  }
  if (inputs != last_inputs_[pad]) {
    if (inputs) {
      REXLOG_INFO("debug_input_script: t={} ms pad {} inputs={:06X}", now_ms, pad + 1, inputs);
    }
    last_inputs_[pad] = inputs;
  }
  // The taps (full tilt), with the held live state (dummy players) under them:
  // buttons OR'ed, a tap's stick / trigger wins where it says something.
  const LiveState& live = live_[pad];
  auto axis = [&](uint32_t negative, uint32_t positive, int16_t held) {
    return (inputs & (negative | positive)) ? Axis(inputs, negative, positive) : held;
  };
  X_INPUT_GAMEPAD state{};
  state.buttons = uint16_t((inputs & 0xFFFF) | live.buttons);
  // XInput sticks: +y is up, +x is right.
  state.thumb_lx = axis(kStickLLeft, kStickLRight, live.lx);
  state.thumb_ly = axis(kStickLDown, kStickLUp, live.ly);
  state.thumb_rx = axis(kStickRLeft, kStickRRight, live.rx);
  state.thumb_ry = axis(kStickRDown, kStickRUp, live.ry);
  state.left_trigger = (inputs & kTriggerL) ? 0xFF : live.lt;
  state.right_trigger = (inputs & kTriggerR) ? 0xFF : live.rt;
  if (std::memcmp(&state, &last_state_[pad], sizeof(state)) != 0) {
    // XInput games compare packet_number to spot a new state.
    ++packet_number_[pad];
    last_state_[pad] = state;
  }
  if (out_state) {
    out_state->packet_number = packet_number_[pad];
    out_state->gamepad = state;
  }
  return X_ERROR_SUCCESS;
}

void ScriptedInputDriver::SetLiveState(int pad, const LiveState& state) {
  if (pad < 0 || pad >= pads_) return;
  std::lock_guard<std::mutex> lock(mutex_);
  live_[pad] = state;
}

X_RESULT ScriptedInputDriver::GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                                    X_INPUT_CAPABILITIES* out_caps) {
  if (PadOf(id) < 0) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (out_caps) {
    // Same answer as the SDK's keyboard driver: a standard gamepad
    // (type 1 = gamepad, sub_type 1 = standard controller) with every
    // button and axis available.
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->type = 0x01;
    out_caps->sub_type = 0x01;
    out_caps->gamepad.buttons = 0xFFFF;
    out_caps->gamepad.left_trigger = 0xFF;
    out_caps->gamepad.right_trigger = 0xFF;
    out_caps->gamepad.thumb_lx = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_ly = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_rx = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_ry = static_cast<int16_t>(0x7FFF);
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ScriptedInputDriver::SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION*) {
  return PadOf(id) >= 0 ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT ScriptedInputDriver::GetDeviceKeystroke(DeviceId id, uint32_t, X_INPUT_KEYSTROKE*) {
  // No keystroke events: games that poll XInputGetKeystroke see "empty".
  return PadOf(id) >= 0 ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}
