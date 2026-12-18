// =============================================================================
// net/leave_session.cpp -- an online guest goes back to the main menu
// (see leave_session.h for the route and why it is the game's own)
// =============================================================================
#include "leave_session.h"
#include "../data/fight_tree.h"

#include <atomic>

#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"

#include "../players/more_players.h"
#include "../saves/quick_load.h"
#include "state_sync.h"

namespace net {
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
}  // namespace net

namespace net::leave_session {
namespace {

// Front-end exits (Frontend.bfig node numbers, notes/scratch-tools/fig_tree.py).
constexpr int32_t kStay = -1;
constexpr int32_t kExitPause = 516;          // GameRunning 489 -> PauseScreen 868 (START's own exit)
constexpr int32_t kExitQuit = 875;           // PauseScreen 868: ExitGame / ExitXenon -> 53 (title)
constexpr int32_t kExitQuitNoSave = 907;     // NoSavePauseScreen 901: ExitSaveAndExit / ExitXenon -> 53
constexpr int32_t kExitUnpause = 899;        // PauseScreen 868: ExitOnePlayer / ExitUnpause -> 489
constexpr int32_t kExitUnpauseNoSave = 925;  // NoSavePauseScreen 901: ExitOnePlayer / ExitUnpause -> 489

// The front end's MENU OWNER (+8536, "who paused"; players/menu_input.cpp).
// The pause screen's quit runs the game's Drop Out on it (sub_82267030 ->
// sub_82266040): a pause opened by us has none (-1) and that Drop Out read a
// null player (crash at sub_820B0B70, first test 2026-11-28). So the quit
// says it's THIS PC's player who leaves.
constexpr uint32_t kGameGlobal = 0x8259B190, kFrontEnd = 52, kOwner = 8536;
void SetOwnerToUs() {
  uint8_t* base = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(0);
  auto read32 = [&](uint32_t a) {
    const uint8_t* p = GuestPtr(base, a);
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  };
  const uint32_t game = read32(kGameGlobal);
  const uint32_t fe = game ? read32(game + kFrontEnd) : 0;
  const int slot = LocalSlot();
  if (!fe || slot < 0) return;
  uint8_t* p = GuestPtr(base, fe + kOwner);
  const uint32_t v = uint32_t(slot);
  p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}

std::atomic<bool> g_wanted{false};
std::atomic<bool> g_keep_session{false};
std::atomic<bool> g_saw_level_go{false};
// QUIT = LEAVE (2026-12-18): a player who quits leaves the game AND the
// session (lobby included), sent back the way the game's own local quit
// does. This PC's player chose Quit Game: once the level is gone the
// session closes, and the game goes on to its title as a local quit does.
std::atomic<bool> g_close_after_level{false};

bool HostLinkBad() {
  const HostLink link = GetHostLink();
  return link == HostLink::kSilent || link == HostLink::kGone || link == HostLink::kEnded ||
         link == HostLink::kRefused;
}

}  // namespace

void Request(const char* why, bool keep_session) {
  if (g_wanted.exchange(true)) return;
  g_keep_session = keep_session;
  g_saw_level_go = false;
  REXLOG_INFO("Online: back to the {} ({})", keep_session ? "lobby" : "main menu", why);
}

bool Wanted() { return g_wanted.load(); }

int32_t GameRunningExit(int32_t game_exit) {
  if (!g_wanted.load() || game_exit != kStay) return game_exit;
  if (!more_players::InPlay() || more_players::Loading()) return game_exit;
  REXLOG_INFO("Online: leaving: pause screen first (the game's own way out)");
  return kExitPause;
}

int32_t PauseExit(int32_t game_exit, bool no_save) {
  if (g_wanted.load()) {
    REXLOG_INFO("Online: leaving: the pause screen's quit exit (as player {})", LocalSlot() + 1);
    SetOwnerToUs();
    return no_save ? kExitQuitNoSave : kExitQuit;
  }
  if (HostLinkBad() && game_exit == kStay) {
    // The host box shows only with no menu up: this PC's pause gives way.
    static bool logged = false;
    if (!logged) REXLOG_INFO("Online: the host link is bad: the pause menu closes for the host box");
    logged = true;
    return no_save ? kExitUnpauseNoSave : kExitUnpause;
  }
  return game_exit;
}

void FrontEndFrame() {
  if (g_close_after_level.load() && !more_players::InPlay()) {
    g_close_after_level = false;
    g_wanted = false;
    REXLOG_INFO("Online: this player quit: the level is gone, the session closes (out of the lobby too)");
    quick_load::ForgetMainMenuLoad("the online session closed");
    net::Leave();
    return;
  }
  if (!g_wanted.load()) return;
  if (more_players::InPlay()) return;  // still in the level (or its pause / quit fade)
  g_wanted = false;
  if (g_keep_session.exchange(false)) {
    REXLOG_INFO("Online: the level is gone: back to the lobby");
    return;
  }
  REXLOG_INFO("Online: the level is gone: closing the session");
  net::Leave();
}

void Install() {
  // The host's own quit from its pause menu (875 / 907, after "Quit Game" ->
  // Yes): every guest's game quits its level too.
  fight_tree::AddFrontEndExitListener([](PPCContext&, uint8_t*, int32_t from, int32_t exit) {
    (void)from;
    if ((exit != kExitQuit && exit != kExitQuitNoSave) || !Active()) return;
    // Any quit (our player's own, or the automatic one below): this PC leaves
    // the session once the level is gone.
    g_close_after_level = true;
    if (!IsHost() || g_wanted.load()) return;
    // The HOST quit: the game was its; every guest's game quits too and
    // leaves the session (was: back to the lobby, 2026-12-05).
    const uint8_t msg[1] = {kMsgBackToLobby};
    BroadcastFromHost(msg, sizeof(msg), /*reliable=*/true);
    REXLOG_INFO("Online: the host quit its level: the game ends for everyone");
  });
}

void OnReceive(const uint8_t* data, size_t size) {
  (void)data;
  if (size < 1 || IsHost() || !more_players::InPlay()) return;
  Request("the host ended the game");
}

}  // namespace net::leave_session
