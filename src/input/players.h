// =============================================================================
// input/players.h -- which input device plays as which player (local co-op)
// =============================================================================
//
// WHAT: the game has drop-in co-op for two players (its pause menu offers
// "Join Game" / "Drop Out"; findings/23). The Xbox 360 game asks for each
// player's controller by number (XInputGetState for user 0, 1, 2, 3). This
// decides which of our devices answers for which number: e.g. keyboard and
// mouse = player 1, the controller = player 2. Chosen in the Controls menu's
// Players tab (F6), remembered in controls.toml (input/bindings.h).
//
// WHY OUR OWN: ReXGlue's InputSystem asks a "device assignment" object which
// devices feed each player. Its default (SlotAssignment) is fixed: every
// synthetic device (the keyboard) goes to player 1, real pads by connection
// order (first pad player 1 too, second pad player 2). So with one pad, the
// keyboard and the pad were always the same player.
//
// THE RULE, per device:
//   * Keyboard and mouse: ALWAYS player 1 (or off, for test runs). Every
//     keyboard and mouse is this one device; players 2-4 never get it.
//   * A controller: the chosen player, off, or Automatic = the SDK's rule
//     (the Nth controller connected = player N), the default.
//   * Other synthetic devices (the SDK's "None" stand-in that keeps player 1
//     connected): always player 1.
//   * The debug input script's fake controllers ("debug-pad-1".."-4",
//     debug_input_script.h): player 1-4 by default, or the chosen player.
// Several devices on one player are merged (buttons OR'ed, the bigger stick
// push wins), as before.
//
// ONE MEANING OF "PLAYER N" (2026-10-04, findings/26 s.21): the 360 game has
// four controller SOCKETS (XInput user 0-3) and decides by itself which socket
// belongs to which of its players (whoever presses START). Our choice used to
// pick a SOCKET, so "Player 2" here and the game's player 2 could differ, and
// moving one device could leave a player with an empty socket. Now:
//   * socket N = the game's player N, always (players/more_players.cpp: a
//     device on socket N joins as player N, player 1 is socket 1);
//   * moving a device to a player SWAPS: the devices that were on that player
//     take the moved device's old player (SetChoice reports every change);
//   * outside play (title, main menu, loading: --in-play check) every device
//     also answers as player 1, so any device can start the game and use the
//     main menu, which listens to player 1 only.
//
// ONE CONTROLLER PER PLAYER (2026-11-05): giving a player a controller
// clears that player from controllers remembered but unplugged (they play as
// nobody when back: a button press joins them); and if two connected
// controllers still land on one player, the one connected first keeps it.
// The keyboard doesn't count (player 1 = the keyboard plus one controller).
//
// Controllers are remembered by their SDL GUID (the model; it's the same
// for two identical pads, so the 2nd one connected gets ":2"), keyboard and
// mouse as "keyboard". A choice for a pad that isn't connected stays in the
// file for next time.
//
// SIGNED IN: a 360 game wants a gamer profile signed in on each player's
// controller; a PC has one profile. Players 2-4 count as signed in, sharing
// player 1's profile (same saves, settings, name), while a device plays as
// them: SDK patch 0011 asks HasDeviceFor, and a change of that set is
// announced to the game as "sign-in changed". Found 2026-10-02: player 2's
// Start on "Press START" gave "You do not have an active gamer profile".
//
// Threads: the input system calls in from the game's threads (every poll),
// the Controls menu from the UI thread; one mutex.
// =============================================================================
#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <rex/input/device_assignment.h>
#include <rex/input/input.h>

namespace kbm {

// A device's choice: kAuto (controllers only), kOff, or a player 0-3.
constexpr int kPlayerAuto = -2;
constexpr int kPlayerOff = -1;

class PlayerAssignment final : public rex::input::DeviceAssignment {
 public:
  // `keyboard_id`: the keyboard driver's device. `choices`: device key ->
  // choice, from controls.toml (Bindings::players).
  PlayerAssignment(rex::input::DeviceId keyboard_id, std::map<std::string, int> choices);
  ~PlayerAssignment() override;
  // The one installed (null if none): for the Controls menu.
  static PlayerAssignment* Get();

  // DeviceAssignment (game threads).
  void OnDevicesChanged(const std::vector<rex::input::DeviceInfo>& devices) override;
  void DevicesForUser(uint32_t user_index, std::vector<rex::input::DeviceId>& out) const override;

  // For the menu: the devices connected now, keyboard first, then the
  // controllers in connection order.
  struct Device {
    std::string key;   // "keyboard", "pad:<guid>[:n]"
    std::string name;  // "Keyboard and mouse", SDL's controller name
    bool keyboard = false;
    int choice = kPlayerAuto;  // what's chosen (see above)
    int player = kPlayerOff;   // what it plays as right now (0-3 / kPlayerOff)
  };
  std::vector<Device> Devices() const;
  // Changes one device's choice (takes effect at the next poll). A device
  // moved onto a player swaps with the devices already there (they take its
  // old player). Returns every device whose choice changed, the moved one
  // first, for the caller to remember (controls.toml).
  struct Change {
    std::string key, name;
    int choice;
  };
  // (The keyboard is never moved by a swap: player 1 keeps the keyboard and
  // mouse whoever moves onto player 1; only moving the keyboard itself moves
  // it. The Players screen, players/players_setup.h, 2026-10-29.)
  std::vector<Change> SetChoice(const std::string& key, int choice);
  // ONE DEVICE'S OWN STATE (the Players screen's "press anything to join":
  // a controller that plays as nobody answers on no socket, so the game
  // never sees it). Asks the input system for a socket only this call
  // answers (kProbeUser, past the four: the SDK's "which pad was used last"
  // bookkeeping ignores it), with this one device on it. False = not
  // connected / not found. Game main thread (or any thread but the input
  // system's own callers' lock: it takes no lock of ours while asking).
  bool ProbeState(const std::string& key, rex::input::X_INPUT_STATE* out) const;
  // "Is a level being played?" (game thread safe). While it says no, every
  // device also plays as player 1 (see above). Unset = always in play.
  void SetInPlayCheck(std::function<bool()> in_play);
  // Does a real device (keyboard or pad, fake ones included) play as `player`
  // (0-3)? For the game's "who plays" fields (players/who_plays.h) and the lost-controller pause
  // (players/lost_controller.h). Takes the lock; any thread.
  bool HasDeviceFor(int player) const;
  // Does the keyboard answer on socket `user` (0-3) right now? Its player, and
  // outside play also socket 1 (DevicesForUser's rule). The keyboard's state
  // goes into the game by our XInputGetState wrapper (keyboard_mouse.h
  // MergeInto), not through the SDK. Any thread.
  bool KeyboardAnswersFor(uint32_t user) const;
  // ONLINE (2026-12-05 playtest: keys + mouse dead in a guest's menus): in a
  // level, a GUEST's own player is 2-4 (socket 0 = the host's copy there; the
  // network puts this PC's controller on its player: net/state_sync.h), so
  // KeyboardAnswersFor answers for THAT player instead of player 1 (menus it
  // owns, its button pictures, its reticle, its Spin key...). The one place
  // that mixes the keys into the RAW controller state asks KeyboardOnSocket:
  // the device's own socket (the network moves that state onto the player).
  bool KeyboardOnSocket(uint32_t user) const;
  // The device key ("pad:<guid>[:n]") of the first controller answering on
  // socket `user` (DevicesForUser's rule: outside play, any controller on
  // socket 1), "" if none. For the prompt pictures' Automatic style
  // (prompt_icons.h: the controller's maker and model are in its GUID). Any
  // thread.
  std::string PadKeyFor(uint32_t user) const;
  // Is the device with this key ("pad:<guid>[:n]", "debug-pad-N",
  // "keyboard") connected now? Any thread.
  bool IsConnected(const std::string& key) const;
  // Tells the game when the set of players with a device changed (a "sign-in
  // changed" notification; also called on online host/join/leave so device
  // routing immediately switches between 1-player online and 4-player local).
  void AnnounceIfChanged();

 private:
  struct Known {
    rex::input::DeviceId id;
    std::string key, name;
    bool synthetic, keyboard;
    uint32_t ordinal;
  };
  // What `d` plays as with the current choices (mutex held).
  int PlayerOf(const Known& d) const;
  // Bit N = a real device (keyboard or pad) plays as player N (mutex held).
  uint32_t PresentMask() const;
  void UpdateDevices(const std::vector<rex::input::DeviceInfo>& devices);

  const rex::input::DeviceId keyboard_id_;
  mutable std::mutex mutex_;
  std::vector<Known> devices_;     // connected, in connection order
  std::map<std::string, int> choices_;
  std::function<bool()> in_play_;  // set once at start, before the game polls
  uint32_t announced_mask_ = 1;  // what the game was last told (boot: player 1)
};

}  // namespace kbm
