// =============================================================================
// net/leave_session.cpp -- an online guest goes back to the main menu
// (see leave_session.h for the route and why it is the game's own)
// =============================================================================
#include "leave_session.h"
#include "../data/fight_tree.h"

#include <atomic>
#include <bit>
#include <chrono>
#include <mutex>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"

#include "../language/texts.h"
#include "../players/more_players.h"
#include "../saves/quick_load.h"
#include "online_menu.h"
#include "state_sync.h"

extern "C" REX_FUNC(__imp__sub_823574E8);  // make heap r3 the current one, returns the previous
extern "C" REX_FUNC(__imp__sub_8225E1D8);  // the game's question box: put away (reset, hidden)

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

// The message for the player (any thread writes it, the game's main thread
// takes it once the level is gone).
std::mutex g_reason_mutex;
std::u16string g_reason;

// THE FADE (front end +140 = its speed per second: +2 to black, -2 back, as
// the game's own cutscene ends use it; +144 = how black, 0..1; findings/29
// s.2 for the reading). Started once per leave; the level's quit waits until
// the picture is black, at most kFadeAtMost (a fade nobody runs must not
// keep the player here).
constexpr uint32_t kFadeSpeed = 140, kFadeNow = 144;
constexpr auto kFadeAtMost = std::chrono::milliseconds(1500);
using Clock = std::chrono::steady_clock;
Clock::time_point g_fade_began{};  // zero = no fade of ours
uint8_t* FrontEndField(uint32_t offset) {
  uint8_t* base = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(0);
  const uint8_t* g = GuestPtr(base, kGameGlobal);
  const uint32_t game = uint32_t(g[0]) << 24 | uint32_t(g[1]) << 16 | uint32_t(g[2]) << 8 | g[3];
  if (!game) return nullptr;
  const uint8_t* f = GuestPtr(base, game + kFrontEnd);
  const uint32_t fe = uint32_t(f[0]) << 24 | uint32_t(f[1]) << 16 | uint32_t(f[2]) << 8 | f[3];
  return fe ? GuestPtr(base, fe + offset) : nullptr;
}
void WriteFadeSpeed(float speed) {
  uint8_t* p = FrontEndField(kFadeSpeed);
  if (!p) return;
  const uint32_t v = std::bit_cast<uint32_t>(speed);
  p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
// True once the picture is black (starts the fade the first time).
bool FadedOut() {
  const auto now = Clock::now();
  if (g_fade_began == Clock::time_point{}) {
    g_fade_began = now;
    WriteFadeSpeed(2.0f);
    REXLOG_INFO("Online: leaving: the picture fades to black");
    return false;
  }
  if (now - g_fade_began >= kFadeAtMost) return true;
  const uint8_t* p = FrontEndField(kFadeNow);
  if (!p) return true;
  return std::bit_cast<float>(uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]) >= 1.0f;
}

bool HostLinkBad() {
  const HostLink link = GetHostLink();
  return link == HostLink::kSilent || link == HostLink::kGone || link == HostLink::kEnded ||
         link == HostLink::kRefused;
}

}  // namespace

void Request(const char* why, std::u16string reason, bool keep_session) {
  if (g_wanted.exchange(true)) return;
  {
    std::lock_guard lock(g_reason_mutex);
    g_reason = std::move(reason);
  }
  g_keep_session = keep_session;
  g_saw_level_go = false;
  REXLOG_INFO("Online: back to the {} ({})", keep_session ? "lobby" : "main menu", why);
}

bool Wanted() { return g_wanted.load(); }

int32_t GameRunningExit(int32_t game_exit) {
  if (!g_wanted.load() || game_exit != kStay) return game_exit;
  if (!more_players::InPlay() || more_players::Loading()) return game_exit;
  if (!FadedOut()) return kStay;
  REXLOG_INFO("Online: leaving: pause screen first (the game's own way out)");
  return kExitPause;
}

int32_t PauseExit(int32_t game_exit, bool no_save) {
  if (g_wanted.load()) {
    if (!FadedOut()) return kStay;  // (already black when we came through 489)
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

void FadeBackIn() {
  if (g_fade_began == Clock::time_point{}) return;
  g_fade_began = {};
  WriteFadeSpeed(-2.0f);
}

// The level is gone: the message screen gets the reason (none = nothing).
static void TellThePlayer() {
  std::u16string reason;
  {
    std::lock_guard lock(g_reason_mutex);
    reason.swap(g_reason);
  }
  if (!reason.empty()) online_menu::ShowSessionEnded(std::move(reason));
}

// A SCREEN OPENED FROM THE PAUSE MENU OR IN CRASH'S HOUSE (2026-12-24): only
// GameRunning and the pause menus asked the two functions above, so a guest
// with e.g. Players open stayed there after the host was gone, until they
// backed out themselves. Each such screen has the exit its B takes; that one
// is taken for them, to the pause menu / the game, which then leave as usual.
// (The screens that save aren't here: never out of a save halfway.)
struct Screen {
  int32_t state, back;
  bool from_pause;  // gives way to the "Waiting for the host..." box too
};
constexpr Screen kScreens[] = {
    {927, 928, true},    // MapScreen: ExitToPauseScreen
    {931, 932, true},    // TutorialScreen: ExitToPauseScreen
    {956, 961, true},    // InGameOptions (Options, Players, Achievements): ExitBack
    {386, 443, false},   // GameSlotScreen (the list, nothing being saved yet): ExitBack
    {847, 852, false},   // SkinSelectionScreen (the outfit chest): ExitBack
    {854, 856, false},   // CrashStatsScreen: ExitBack
    {860, 861, false},   // EnemyInfoScreen: ExitDone
    {865, 866, false},   // ConceptArtScreen: ExitDone
    {970, 972, false},   // MiniGameScreen: Exit
    {988, 991, false},   // MovieSelectionScreen: ExitBack
};
static int32_t ScreenWayOut(int32_t state) {
  if (!Active()) return kStay;
  const bool leaving = g_wanted.load();
  if (!leaving && !HostLinkBad()) return kStay;
  for (const Screen& s : kScreens) {
    if (s.state != state) continue;
    if (!leaving && !s.from_pause) return kStay;
    if (leaving && !FadedOut()) return kStay;
    REXLOG_INFO("Online: the screen of state {} closes ({})", state, leaving ? "leaving" : "the host link is bad");
    return s.back;
  }
  return kStay;
}

// THE GAME'S QUESTION BOX LEFT OPEN (2026-12-25, test: the host's PC gone
// while a guest was at the outfit chest's "put on this skin?"): the box is an
// object of its own (front end +172; players/lost_controller.cpp has the map),
// so it outlived the screen that asked. It then stood behind "The host isn't
// responding" in the menus and kept every press to itself: the guest was stuck.
// Now it's put away (the box's own reset, no answer given) once the picture is
// black, whichever screen asked.
static void PutQuestionAway(PPCContext& ctx, uint8_t* base) {
  constexpr uint32_t kBox = 172, kBoxFlags = 4, kFrontEndHeap = 7;
  constexpr uint8_t kBoxShowing = 0x40;
  if (!g_wanted.load() && !g_close_after_level.load()) return;
  if (g_fade_began == Clock::time_point{} || !FadedOut()) return;
  const uint8_t* flags = FrontEndField(kBox + kBoxFlags);
  if (!flags || !(*flags & kBoxShowing)) return;
  PPCContext call = ctx;  // (our caller's registers stay as they are)
  call.r3.u64 = kFrontEndHeap;
  __imp__sub_823574E8(call, base);  // the heap the box's texts live in; answers the one before
  const uint64_t heap = call.r3.u64;
  const uint8_t* f = GuestPtr(base, kGameGlobal);
  const uint32_t game = uint32_t(f[0]) << 24 | uint32_t(f[1]) << 16 | uint32_t(f[2]) << 8 | f[3];
  f = GuestPtr(base, game + kFrontEnd);
  const uint32_t fe = uint32_t(f[0]) << 24 | uint32_t(f[1]) << 16 | uint32_t(f[2]) << 8 | f[3];
  call.r3.u64 = fe + kBox;
  __imp__sub_8225E1D8(call, base);
  call.r3.u64 = heap;
  __imp__sub_823574E8(call, base);
  REXLOG_INFO("Online: leaving: the open question is put away");
}

void FrontEndFrame(PPCContext& ctx, uint8_t* base) {
  PutQuestionAway(ctx, base);
  // Normally online_menu's title decision ends the black; should the menus
  // come another way, it ends by itself.
  if (g_fade_began != Clock::time_point{} && !more_players::InPlay() &&
      Clock::now() - g_fade_began >= std::chrono::seconds(5)) {
    FadeBackIn();
  }
  if (g_close_after_level.load() && !more_players::InPlay()) {
    g_close_after_level = false;
    g_wanted = false;
    REXLOG_INFO("Online: the level is gone, the session closes (out of the lobby too)");
    quick_load::ForgetMainMenuLoad("the online session closed");
    net::Leave();
    TellThePlayer();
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
  TellThePlayer();
}

void Install() {
  fight_tree::SetFrontEndWayOut(ScreenWayOut);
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
  Request("the host ended the game", std::u16string(tr(u"The host ended the session.")));
}

}  // namespace net::leave_session
