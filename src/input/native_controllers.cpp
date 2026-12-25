// SDL gamepads owned by the port. The original Xbox wrappers define the
// buffer layouts at the guest boundary (findings/38 s.8).
#include "native_controllers.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_init.h>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/input/input_system.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"
#include "players.h"
#include "../net/state_sync.h"
#include "../net/steam_api.h"  // which controllers Steam Input handles

REXCVAR_DEFINE_BOOL(native_controller_state, true, "CrashMoM",
                    "Use the port's SDL controller backend (false = original ReXGlue input)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(debug_no_gamepads, false, "CrashMoM",
                    "Testing: ignore all physical SDL gamepads (for two-window one-PC testing)");
REXCVAR_DECLARE(bool, guide_button);

// VIBRATION STRENGTH (Options -> Controls -> Vibration). The game itself only
// knows on / off (its front end's flags +8593 bit 7, which who_plays.cpp turns
// on at start and leaves on). The port scales the two motor speeds the game
// sends, in the rumble wrapper below, on BOTH input paths (this backend and the
// SDK's): 0 = off (every command becomes "stop"), 1 = low (the game's own
// speeds, the original's feel: the default), 2 = high (twice the game's,
// up to the motors' full speed). Playtest 2026-11-12: a first version had
// low = half and high = the game's; half vs full felt the same, and the
// game's own strength was wanted as the default with a stronger choice.
// What makes this game rumble at all (2026-11-12, found while testing): no
// hit or death does (a test that hurt and killed Crash sent no command); it's
// mostly the actor templates' CProximityVibrationEmitterBehaviour (pulses that
// get stronger and faster near the emitter: script fields
// lowest/highest_intensity_pulse_strength, _pulse_time, _vibration_time) and
// the scripts' SetControllerRumble.
REXCVAR_DEFINE_INT32(vibration, 1, "CrashMoM",
                     "Controller vibration: 0 = off, 1 = low (the original's), 2 = high (twice as strong)")
    .range(0, 2);

extern "C" REX_FUNC(__imp__sub_824742E8);
extern "C" REX_FUNC(__imp__sub_82474300);

namespace native_controllers {
namespace {

using namespace rex;
using namespace rex::input;
using Clock = std::chrono::steady_clock;

// Player 1 keeps a neutral socket when no physical pad is connected. This
// lets the front end start and lets the keyboard merge run on that socket.
constexpr auto kIdle = static_cast<DeviceId>(1);
constexpr uint32_t kSyntheticOrder = UINT32_MAX;

struct Pad {
  DeviceInfo info;
  std::unique_ptr<SDL_Gamepad, decltype(&SDL_CloseGamepad)> handle{nullptr, SDL_CloseGamepad};
  X_INPUT_STATE last{};
};

std::mutex g_mutex;
std::unique_ptr<kbm::PlayerAssignment> g_assignment;
std::unique_ptr<InputDriver> g_keyboard, g_scripted;
std::map<SDL_JoystickID, Pad> g_pads;
std::vector<DeviceInfo> g_devices;
std::map<DeviceId, InputDriver*> g_synthetic;
std::array<DeviceId, 4> g_active_devices{};
std::function<bool()> g_active_check;
Clock::time_point g_next_poll;
bool g_sdl = false;
// The controller list as last written to the log (LogControllers).
std::vector<SDL_JoystickID> g_logged_ids, g_logged_hidden;
std::string g_logged_slots;
Clock::time_point g_log_again;  // one more look a few seconds after the start

memory::PageAccess GuestAccess(uint32_t address, uint32_t size) {
  if (!address || !size) return memory::PageAccess::kNoAccess;
  // Committed pages only: a reserved-only page reports its protection but has
  // no memory behind it on Windows (GitHub issue #25; guest_memory.cpp).
  if (!guest_memory::Readable(address, size)) return memory::PageAccess::kNoAccess;
  auto* runtime = Runtime::instance();
  auto* memory = runtime ? runtime->memory() : nullptr;
  auto* heap = memory ? memory->LookupHeap(address) : nullptr;
  return heap ? heap->QueryRangeAccess(address, address + size - 1)
              : memory::PageAccess::kNoAccess;
}

DeviceId PhysicalId(SDL_JoystickID id) {
  // Keep SDL instance IDs separate from the keyboard and scripted IDs.
  return static_cast<DeviceId>((uint64_t{1} << 32) | id);
}

Pad* FindPad(DeviceId id) {
  if (uint64_t(id) >> 32 != 1) return nullptr;
  auto found = g_pads.find(SDL_JoystickID(uint64_t(id)));
  return found == g_pads.end() ? nullptr : &found->second;
}

// STEAM'S COPIES (2026-12-25, findings/72 s.28). With Steam connected, a
// controller can come from Steam Input instead of the hardware: a virtual pad
// (maker 28de, model 11ff) that repeats a real one. On Windows Steam's overlay
// puts it INTO this process in the real pad's place, however the game was
// started; on Linux it's a system device, only for games started from Steam.
// Normally only one of the two is visible. When both are (Windows, for a pad
// SDL reads by a road the overlay doesn't cover), one controller would play as
// two players: Steam's copy is used, the real pad it repeats is skipped.
constexpr uint32_t kSteamPad = 0x28DE'11FF;  // maker << 16 | model

// Maker and model of the device itself, from its GUID.
uint32_t HardwareOf(SDL_JoystickID id) {
  uint16_t vendor = 0, product = 0;
  SDL_GetJoystickGUIDInfo(SDL_GetJoystickGUIDForID(id), &vendor, &product, nullptr, nullptr);
  return uint32_t(vendor) << 16 | product;
}
// The same, but for Steam's pad the REAL controller behind it, when Steam says
// which (SDL reads the file named by SteamVirtualGamepadInfo); kSteamPad if not.
uint32_t RealControllerOf(SDL_JoystickID id) {
  return uint32_t(SDL_GetJoystickVendorForID(id)) << 16 | SDL_GetJoystickProductForID(id);
}
// Is it on Steam's list of controllers it handles ("0x045e/0x0b12,...")?
bool SteamHandles(uint32_t controller) {
  const std::string& list = net::steam::HandledControllers();
  for (const char* at = list.c_str(); (at = std::strstr(at, "0x")) != nullptr;) {
    char* end = nullptr;
    const auto vendor = uint32_t(std::strtoul(at, &end, 16));
    const char* second = std::strstr(end, "0x");
    if (!second) break;
    const auto product = uint32_t(std::strtoul(second, &end, 16));
    if (controller == (vendor << 16 | (product & 0xFFFF))) return true;
    at = end;
  }
  return false;
}

// The real pads to skip: one for each of Steam's.
std::vector<SDL_JoystickID> SteamDuplicates(std::span<const SDL_JoystickID> ids) {
  std::vector<SDL_JoystickID> hidden;
  auto hide_one = [&](auto&& matches) {
    for (const auto id : ids) {
      const uint32_t hardware = HardwareOf(id);
      if (hardware == kSteamPad || std::ranges::find(hidden, id) != hidden.end()) continue;
      if (!matches(hardware)) continue;
      hidden.push_back(id);
      return;
    }
  };
  // Copies that say what they repeat first; then the nameless ones, each for
  // any pad left that Steam handles (a pad it doesn't handle has no copy).
  for (const bool named : {true, false}) {
    for (const auto id : ids) {
      if (HardwareOf(id) != kSteamPad) continue;
      const uint32_t real = RealControllerOf(id);
      if ((real != kSteamPad) != named) continue;
      hide_one([&](uint32_t hardware) { return named ? hardware == real : SteamHandles(hardware); });
    }
  }
  return hidden;
}

// Every change of the controller list in the log: what SDL sees and, on
// Windows, what the system's own interface answers in this process. (Added
// when a player's controller was missing and nothing in the log said why.)
void LogControllers(std::span<const SDL_JoystickID> ids, const std::vector<SDL_JoystickID>& hidden,
                    Clock::time_point now) {
  const bool again = g_log_again != Clock::time_point{} && now >= g_log_again;
  if (again) g_log_again = {};
  if (!again && std::ranges::equal(ids, g_logged_ids) && hidden == g_logged_hidden) return;
  const std::string slots = net::steam::WindowsControllerSlots();
  if (again && slots == g_logged_slots) return;  // the second look found nothing new
  g_logged_ids.assign(ids.begin(), ids.end());
  g_logged_hidden = hidden;
  g_logged_slots = slots;
  std::string text;
  for (const auto id : ids) {
    const char* name = SDL_GetJoystickNameForID(id);
    const uint32_t hardware = HardwareOf(id), real = RealControllerOf(id);
    text += fmt::format("{}{} ({:04x}:{:04x})", text.empty() ? "" : ", ", name ? name : "?", hardware >> 16,
                        hardware & 0xFFFF);
    if (hardware == kSteamPad && real != kSteamPad) {
      text += fmt::format(" = Steam's copy of {:04x}:{:04x}", real >> 16, real & 0xFFFF);
    } else if (hardware == kSteamPad) {
      text += " = Steam's";
    } else if (std::ranges::find(hidden, id) != hidden.end()) {
      text += " skipped: Steam's copy plays";
    }
  }
  REXLOG_INFO("Native controllers: connected: {}{}{}", text.empty() ? "none" : text,
              slots.empty() ? "" : "; Windows (XInput): ", slots);
}

void Refresh() {
  if (!g_assignment) return;
  const auto now = Clock::now();
  if (now < g_next_poll) return;
  // Cap SDL sampling independently of how many guest sockets are polled.
  g_next_poll = now + std::chrono::milliseconds(4);
  if (g_sdl) {
    SDL_UpdateGamepads();
    int count = 0;
    std::unique_ptr<SDL_JoystickID, decltype(&SDL_free)> ids(SDL_GetGamepads(&count), SDL_free);
    if (ids) {
      auto* end = ids.get() + count;
      const std::span<const SDL_JoystickID> all(ids.get(), size_t(count));
      const auto hidden = SteamDuplicates(all);
      auto skipped = [&](SDL_JoystickID id) { return std::ranges::find(hidden, id) != hidden.end(); };
      LogControllers(all, hidden, now);
      std::erase_if(g_pads, [&](const auto& entry) {
        return std::find(ids.get(), end, entry.first) == end || skipped(entry.first);
      });
      for (const auto* id = ids.get(); id != end; ++id) {
        if (g_pads.contains(*id) || skipped(*id)) continue;
        Pad pad;
        pad.handle.reset(SDL_OpenGamepad(*id));
        if (!pad.handle) continue;
        pad.info.id = PhysicalId(*id);
        if (const char* name = SDL_GetGamepadName(pad.handle.get())) pad.info.name = name;
        SDL_GUID identity = SDL_GetJoystickGUID(SDL_GetGamepadJoystick(pad.handle.get()));
        // Steam's copy carries the maker and model of the controller behind it
        // (bytes 4-5 and 8-9, little-endian): the button pictures follow it
        // (prompt_icons.cpp StyleOfPad).
        if (const uint32_t real = RealControllerOf(*id); HardwareOf(*id) == kSteamPad && real != kSteamPad) {
          identity.data[4] = uint8_t(real >> 16);
          identity.data[5] = uint8_t(real >> 24);
          identity.data[8] = uint8_t(real);
          identity.data[9] = uint8_t(real >> 8);
        }
        char guid[33]{};
        SDL_GUIDToString(identity, guid, sizeof(guid));
        pad.info.guid = guid;
        // Preserve live pads' ordinals when another pad disconnects.
        uint32_t ordinal = 0;
        while (std::any_of(g_pads.begin(), g_pads.end(), [&](const auto& entry) {
          return entry.second.info.ordinal == ordinal;
        })) ++ordinal;
        pad.info.ordinal = ordinal;
        g_pads.emplace(*id, std::move(pad));
      }
    }
  }

  std::vector<DeviceInfo> devices;
  for (const auto& [id, pad] : g_pads) devices.push_back(pad.info);
  std::sort(devices.begin(), devices.end(),
            [](const auto& a, const auto& b) { return a.ordinal < b.ordinal; });
  devices.push_back({kIdle, kSyntheticOrder, "None", {}, true});
  g_synthetic.clear();
  for (auto* driver : {g_scripted.get(), g_keyboard.get()}) {
    if (!driver) continue;
    const auto first = devices.size();
    driver->EnumerateDevices(devices);
    for (size_t i = first; i < devices.size(); ++i) {
      devices[i].ordinal = kSyntheticOrder;
      g_synthetic.emplace(devices[i].id, driver);
    }
  }
  if (devices.size() != g_devices.size() ||
      !std::equal(devices.begin(), devices.end(), g_devices.begin(),
                  [](const auto& a, const auto& b) { return a.id == b.id; })) {
    g_devices = std::move(devices);
    g_assignment->OnDevicesChanged(g_devices);
  }
}

// SDL reports triggers as 0..32767 and positive Y down. The game's
// triggers are bytes and its signed stick Y points up.
X_INPUT_GAMEPAD Sample(SDL_Gamepad* pad) {
  constexpr std::pair<SDL_GamepadButton, uint16_t> buttons[] = {
      {SDL_GAMEPAD_BUTTON_SOUTH, X_INPUT_GAMEPAD_A},
      {SDL_GAMEPAD_BUTTON_EAST, X_INPUT_GAMEPAD_B},
      {SDL_GAMEPAD_BUTTON_WEST, X_INPUT_GAMEPAD_X},
      {SDL_GAMEPAD_BUTTON_NORTH, X_INPUT_GAMEPAD_Y},
      {SDL_GAMEPAD_BUTTON_BACK, X_INPUT_GAMEPAD_BACK},
      {SDL_GAMEPAD_BUTTON_START, X_INPUT_GAMEPAD_START},
      {SDL_GAMEPAD_BUTTON_LEFT_STICK, X_INPUT_GAMEPAD_LEFT_THUMB},
      {SDL_GAMEPAD_BUTTON_RIGHT_STICK, X_INPUT_GAMEPAD_RIGHT_THUMB},
      {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, X_INPUT_GAMEPAD_LEFT_SHOULDER},
      {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, X_INPUT_GAMEPAD_RIGHT_SHOULDER},
      {SDL_GAMEPAD_BUTTON_DPAD_UP, X_INPUT_GAMEPAD_DPAD_UP},
      {SDL_GAMEPAD_BUTTON_DPAD_DOWN, X_INPUT_GAMEPAD_DPAD_DOWN},
      {SDL_GAMEPAD_BUTTON_DPAD_LEFT, X_INPUT_GAMEPAD_DPAD_LEFT},
      {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, X_INPUT_GAMEPAD_DPAD_RIGHT},
  };
  uint16_t mask = 0;
  for (auto [button, bit] : buttons) {
    if (SDL_GetGamepadButton(pad, button)) mask |= bit;
  }
  if (REXCVAR_GET(guide_button) && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_GUIDE)) {
    mask |= X_INPUT_GAMEPAD_GUIDE;
  }
  auto axis = [&](SDL_GamepadAxis a) { return SDL_GetGamepadAxis(pad, a); };
  auto trigger = [&](SDL_GamepadAxis a) { return uint8_t(std::max(0, int(axis(a))) >> 7); };
  X_INPUT_GAMEPAD state{};
  state.buttons = mask;
  state.left_trigger = trigger(SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
  state.right_trigger = trigger(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
  state.thumb_lx = axis(SDL_GAMEPAD_AXIS_LEFTX);
  state.thumb_ly = int16_t(~axis(SDL_GAMEPAD_AXIS_LEFTY));
  state.thumb_rx = axis(SDL_GAMEPAD_AXIS_RIGHTX);
  state.thumb_ry = int16_t(~axis(SDL_GAMEPAD_AXIS_RIGHTY));
  return state;
}

bool ReadOne(DeviceId id, X_INPUT_STATE& out) {
  if (id == kIdle) return true;
  if (auto* pad = FindPad(id)) {
    const bool active = !g_active_check || g_active_check();
    SDL_LockJoysticks();
    const auto state = active ? Sample(pad->handle.get()) : X_INPUT_GAMEPAD{};
    SDL_UnlockJoysticks();
    if (std::memcmp(&state, &pad->last.gamepad, sizeof(state)) != 0) {
      pad->last.packet_number = uint32_t(pad->last.packet_number) + 1;
      pad->last.gamepad = state;
    }
    out = pad->last;
    return true;
  }
  const auto driver = g_synthetic.find(id);
  return driver != g_synthetic.end() && driver->second->GetDeviceState(id, &out) == X_ERROR_SUCCESS;
}

int16_t Stronger(int16_t a, int16_t b) {
  return std::abs(int(a)) >= std::abs(int(b)) ? a : b;
}

void Merge(X_INPUT_STATE& a, const X_INPUT_STATE& b) {
  a.packet_number = std::max(uint32_t(a.packet_number), uint32_t(b.packet_number));
  a.gamepad.buttons = uint16_t(a.gamepad.buttons) | uint16_t(b.gamepad.buttons);
  a.gamepad.left_trigger = std::max(a.gamepad.left_trigger, b.gamepad.left_trigger);
  a.gamepad.right_trigger = std::max(a.gamepad.right_trigger, b.gamepad.right_trigger);
  a.gamepad.thumb_lx = Stronger(a.gamepad.thumb_lx, b.gamepad.thumb_lx);
  a.gamepad.thumb_ly = Stronger(a.gamepad.thumb_ly, b.gamepad.thumb_ly);
  a.gamepad.thumb_rx = Stronger(a.gamepad.thumb_rx, b.gamepad.thumb_rx);
  a.gamepad.thumb_ry = Stronger(a.gamepad.thumb_ry, b.gamepad.thumb_ry);
}

bool HasInput(const X_INPUT_GAMEPAD& pad) {
  return pad.buttons || pad.left_trigger >= 30 || pad.right_trigger >= 30 ||
         std::max({std::abs(int16_t(pad.thumb_lx)), std::abs(int16_t(pad.thumb_ly)),
                   std::abs(int16_t(pad.thumb_rx)), std::abs(int16_t(pad.thumb_ry))}) >= 7849;
}

std::vector<DeviceId> DevicesFor(uint32_t user) {
  Refresh();
  std::vector<DeviceId> devices;
  if (g_assignment && user < g_active_devices.size()) g_assignment->DevicesForUser(user, devices);
  return devices;
}

X_RESULT Capabilities(uint32_t user, uint32_t flags, X_INPUT_CAPABILITIES& caps) {
  std::lock_guard lock(g_mutex);
  if ((flags & 0xff) && !(flags & X_INPUT_FLAG_GAMEPAD)) return X_ERROR_DEVICE_NOT_CONNECTED;
  // The title's import accepts the any-user marker and resolves it to socket 0.
  if ((user & 0xff) == 0xff || (flags & (1u << 30))) user = 0;
  const auto ids = DevicesFor(user);
  if (ids.empty()) return X_ERROR_DEVICE_NOT_CONNECTED;
  const auto active = g_active_devices[user];
  const auto id = std::find(ids.begin(), ids.end(), active) == ids.end() ? ids.front() : active;
  if (const auto driver = g_synthetic.find(id); driver != g_synthetic.end()) {
    return driver->second->GetDeviceCapabilities(id, flags, &caps);
  }
  // Gamepad ABI: type/subtype 1, flags and motor limits describe the host pad.
  caps.type = caps.sub_type = 1;
  caps.gamepad.buttons = 0xf3ff | (REXCVAR_GET(guide_button) ? X_INPUT_GAMEPAD_GUIDE : 0);
  caps.gamepad.left_trigger = caps.gamepad.right_trigger = 255;
  caps.gamepad.thumb_lx = caps.gamepad.thumb_ly = caps.gamepad.thumb_rx = caps.gamepad.thumb_ry = -1;
  if (const auto* pad = FindPad(id)) {
    auto* handle = pad->handle.get();
    uint16_t features = 0;
    if (SDL_GetJoystickConnectionState(SDL_GetGamepadJoystick(handle)) == SDL_JOYSTICK_CONNECTION_WIRELESS) {
      features |= X_INPUT_CAPS_WIRELESS;
    }
    if (SDL_GetBooleanProperty(SDL_GetGamepadProperties(handle), SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false)) {
      features |= X_INPUT_CAPS_FFB_SUPPORTED;
      caps.vibration.left_motor_speed = caps.vibration.right_motor_speed = 65535;
    }
    caps.flags = features;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT Vibrate(uint32_t user, const X_INPUT_VIBRATION& vibration) {
  std::lock_guard lock(g_mutex);
  if ((user & 0xff) == 0xff) user = 0;
  const auto ids = DevicesFor(user);
  if (ids.empty()) return X_ERROR_DEVICE_NOT_CONNECTED;
  bool physical = false;
  bool sent = false;
  for (const auto id : ids) {
    if (auto* pad = FindPad(id)) {
      physical = true;
      // Xbox motors persist until the next command. SDL accepts a duration
      // and replaces the old effect on each call, including the zero command.
      sent |= SDL_RumbleGamepad(pad->handle.get(), vibration.left_motor_speed,
                                vibration.right_motor_speed, 65535);
    }
  }
  return !physical || sent ? X_ERROR_SUCCESS : X_ERROR_FUNCTION_FAILED;
}

// One motor speed (0..65535) after the Vibration setting.
uint16_t Scaled(uint16_t speed) {
  switch (std::clamp(int(REXCVAR_GET(vibration)), 0, 2)) {
    case 0: return 0;
    case 2: return uint16_t(std::min(65535, int(speed) * 2));
    default: return speed;
  }
}

}  // namespace

bool Enabled() { return REXCVAR_GET(native_controller_state); }

void StopRumble() {
  // Only this backend: the SDK path's motors stop with the game's next
  // command (the game re-sends whenever a motor value changes).
  if (!Enabled()) return;
  std::lock_guard lock(g_mutex);
  for (auto& [id, pad] : g_pads) SDL_RumbleGamepad(pad.handle.get(), 0, 0, 0);
}

void Start(std::unique_ptr<kbm::PlayerAssignment> assignment, std::unique_ptr<InputDriver> keyboard,
           std::unique_ptr<InputDriver> scripted) {
  std::lock_guard lock(g_mutex);
  g_assignment = std::move(assignment);
  g_keyboard = std::move(keyboard);
  g_scripted = std::move(scripted);
  g_sdl = REXCVAR_GET(debug_no_gamepads) ? false : SDL_InitSubSystem(SDL_INIT_GAMEPAD);
  if (g_sdl) {
    // Read snapshots directly and avoid queuing input events nobody consumes.
    SDL_SetGamepadEventsEnabled(false);
    SDL_SetJoystickEventsEnabled(false);
    REXLOG_INFO("Native controllers: polling SDL gamepads directly");
  } else {
    REXLOG_WARN("Native controllers: SDL gamepad initialization failed: {}", SDL_GetError());
  }
  g_next_poll = {};
  g_log_again = Clock::now() + std::chrono::seconds(5);
  Refresh();
}

void Stop() {
  std::lock_guard lock(g_mutex);
  g_active_check = {};
  g_devices.clear();
  g_synthetic.clear();
  g_active_devices = {};
  g_assignment.reset();
  g_keyboard.reset();
  g_scripted.reset();
  g_pads.clear();
  if (g_sdl) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
  g_sdl = false;
}

void SetActiveCheck(std::function<bool()> check) {
  std::lock_guard lock(g_mutex);
  g_active_check = std::move(check);
}

rex::X_RESULT Read(uint32_t user, X_INPUT_STATE* state) {
  if (!Enabled()) {
    auto* runtime = rex::Runtime::instance();
    auto* input = runtime ? static_cast<InputSystem*>(runtime->input_system()) : nullptr;
    return input ? input->GetState(user, state) : X_ERROR_DEVICE_NOT_CONNECTED;
  }
  std::lock_guard lock(g_mutex);
  if ((user & 0xff) == 0xff) user = 0;
  X_INPUT_STATE merged{};
  bool connected = false;
  for (const auto id : DevicesFor(user)) {
    X_INPUT_STATE sample{};
    if (!ReadOne(id, sample)) continue;
    if (HasInput(sample.gamepad)) g_active_devices[user] = id;
    Merge(merged, sample);
    connected = true;
  }
  if (connected && state) *state = merged;
  return connected ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
}

bool ReadDevice(DeviceId id, X_INPUT_STATE* state) {
  std::lock_guard lock(g_mutex);
  Refresh();
  X_INPUT_STATE sample{};
  if (!ReadOne(id, sample)) return false;
  if (state) *state = sample;
  return true;
}

bool Writable(uint32_t address, uint32_t size) {
  return GuestAccess(address, size) == memory::PageAccess::kReadWrite;
}

}  // namespace native_controllers

// Capabilities is a tail call with user, flags and a 20-byte output in r3–r5.
extern "C" REX_FUNC(sub_824742E8) {
  using namespace rex;
  using namespace native_controllers;
  if (!Enabled()) {
    __imp__sub_824742E8(ctx, base);
    return;
  }
  const uint32_t address = ctx.r5.u32;
  rex::input::X_INPUT_CAPABILITIES caps{};
  if (!Writable(address, sizeof(caps))) {
    ctx.r3.u64 = X_ERROR_BAD_ARGUMENTS;
    return;
  }
  // Online state-sync co-op: remote players appear as standard connected pads
  // so Radical's input manager creates controller objects for their slots.
  if (net::HasVirtualController(ctx.r3.u32)) {
    caps.type = 0x01;      // XINPUT_DEVTYPE_GAMEPAD
    caps.sub_type = 0x01;  // XINPUT_DEVSUBTYPE_GAMEPAD
    caps.flags = 0;
    caps.gamepad.buttons = 0xF3FF;
    caps.gamepad.left_trigger = 0xFF;
    caps.gamepad.right_trigger = 0xFF;
    caps.gamepad.thumb_lx = -64;
    caps.gamepad.thumb_ly = -64;
    caps.gamepad.thumb_rx = -64;
    caps.gamepad.thumb_ry = -64;
    std::memcpy(GuestPtr(base, address), &caps, sizeof(caps));
    ctx.r3.u64 = X_ERROR_SUCCESS;
    return;
  }
  ctx.r3.u64 = Capabilities(ctx.r3.u32, ctx.r4.u32, caps);
  if (ctx.r3.u32 == X_ERROR_SUCCESS) std::memcpy(GuestPtr(base, address), &caps, sizeof(caps));
}

// The game's vibration wrapper takes user in r3 and two big-endian motor
// speeds in r4. Its special case for an old console wheel does not apply
// to the standard SDL gamepad subtype exposed here.
extern "C" REX_FUNC(sub_82474300) {
  using namespace rex;
  using namespace native_controllers;
  const uint32_t address = ctx.r4.u32;
  rex::input::X_INPUT_VIBRATION vibration{};
  if (GuestAccess(address, sizeof(vibration)) == memory::PageAccess::kNoAccess) {
    if (!Enabled()) {
      __imp__sub_82474300(ctx, base);  // the original answers a bad pointer itself
      return;
    }
    ctx.r3.u64 = X_ERROR_BAD_ARGUMENTS;
    return;
  }
  // The speeds as the game asked (big-endian in its record), then the
  // Vibration setting applied (Scaled above).
  std::memcpy(&vibration, GuestPtr(base, address), sizeof(vibration));
  const rex::input::X_INPUT_VIBRATION asked = vibration;
  vibration.left_motor_speed = Scaled(uint16_t(asked.left_motor_speed));
  vibration.right_motor_speed = Scaled(uint16_t(asked.right_motor_speed));
  // Every command in the log: the game sends few (only when a motor value
  // changes), and the speeds it uses were unknown (to tune Low / High by).
  REXLOG_INFO("Vibration: player {} asked {} / {} -> sent {} / {} (setting {})", ctx.r3.u32 + 1,
              uint16_t(asked.left_motor_speed), uint16_t(asked.right_motor_speed),
              uint16_t(vibration.left_motor_speed), uint16_t(vibration.right_motor_speed),
              int(REXCVAR_GET(vibration)));
  if (!Enabled()) {
    // The SDK path reads the speeds from the game's record: the scaled ones
    // go in for the call only, then the game's own values come back (its
    // input manager keeps them there and compares against them every frame
    // to decide when to send again: 0x8235D2E4). A record we can't write
    // (never seen) goes through unscaled.
    if (!Writable(address, sizeof(vibration))) {
      __imp__sub_82474300(ctx, base);
      return;
    }
    std::memcpy(GuestPtr(base, address), &vibration, sizeof(vibration));
    __imp__sub_82474300(ctx, base);
    std::memcpy(GuestPtr(base, address), &asked, sizeof(asked));
    return;
  }
  ctx.r3.u64 = Vibrate(ctx.r3.u32, vibration);
}
