// =============================================================================
// net/loading_sync.cpp -- see loading_sync.h
// =============================================================================
#include "loading_sync.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <mutex>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/string.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../data/data_patcher.h"
#include "../data/pure3d.h"
#include "../guest_memory.h"
#include "../language/texts.h"
#include "../native/widescreen.h"
#include "../players/more_players.h"
#include "../ui/scrooby.h"
#include "leave_session.h"
#include "lobby.h"
#include "state_sync.h"
#include "world_sync.h"

// For tests: this PC says "I'm in" this much later than it is (a slow disk).
REXCVAR_DEFINE_INT32(debug_loading_delay_ms, 0, "CrashMoM/Debug",
                     "Online: this PC reports its level as loaded this many ms late (a slow PC, for tests)");

REXCVAR_DEFINE_INT32(debug_loading_kick_s, 120, "CrashMoM/Debug",
                     "Online, host: a player still loading this many seconds after the host is removed (tests shorten it)");

namespace net {
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
void SendToHost(const uint8_t* data, size_t size, bool reliable);
}  // namespace net

namespace net::loading_sync {
namespace {

using Clock = std::chrono::steady_clock;
constexpr int kPlayers = 4;
constexpr uint32_t kUber = 0x8259B190;
constexpr uint32_t kFrontEnd = 52, kLoadingScreen = 304, kScreenActive = 4;  // byte, bit 0x80

// How often a report / the host's state goes out while a load is under way.
constexpr auto kEvery = std::chrono::milliseconds(200);
// A guest who answers but isn't in this long after the host was: removed.
std::chrono::seconds Slowest() { return std::chrono::seconds(std::max(1, REXCVAR_GET(debug_loading_kick_s))); }
// A guest in its menus for this long isn't coming: a level change finds it
// there already; a start from the lobby reaches it there first, so it gets
// longer.
constexpr auto kMenusGone = std::chrono::seconds(4), kMenusGoneAtStart = std::chrono::seconds(20);
// The host's state is repeated this long after "go" (a guest may have missed it).
constexpr auto kAfterGo = std::chrono::seconds(4);

enum Phase : uint8_t { kMenus = 0, kLoading = 1, kIn = 2, kPlaying = 3 };

struct Guest {
  bool heard = false;
  uint8_t phase = kMenus;
  uint32_t epoch = 0;
  Clock::time_point menus_since{};  // in its menus without a break since then
};

std::mutex g_mutex;  // (never held while sending: the receive side holds the net lock)
std::array<Guest, kPlayers> g_guests;
// This PC
bool g_ready = false;           // everything of the level is loaded here
Clock::time_point g_ready_at{};
Clock::time_point g_load_began{};
bool g_load_open = false;       // a load is under way here that isn't let go yet
uint32_t g_load_epoch = 0;      // ... of this area epoch
std::atomic<uint32_t> g_let_go{0};       // the last epoch let go here ...
std::atomic<bool> g_let_go_any{false};   // ... once there was one
Clock::time_point g_no_load_since{};     // a wait is open but nothing loads here since then ...
int g_no_load_frames = 0;                // ... and for this many frames
Clock::time_point g_let_go_at{};
Clock::time_point g_sent{};
uint8_t g_sent_phase = 0xFF;
// Guest: the host's state
struct HostState {
  bool heard = false;
  uint32_t expected = 0, in = 0, epoch = 0, let_go = 0;
};
HostState g_host;
std::atomic<uint32_t> g_expected{0}, g_in{0};
std::u16string g_shown;  // the count on screen now
bool g_text_ours = false;

// THE COUNT'S BOX (canvas units, y up; the 16:9 screen = x -107..747): its
// right end 47 units (5.5 %) from the edge, its letters about as far from the
// bottom. The game's 4:3 mode shows x 0..640 only: ShowCount moves it in.
constexpr int kCountRight = 700, kCountWidth = 420, kCountY = 23, kCountHeight = 36;

uint32_t Read32(uint32_t a) {
  if (!guest_memory::Readable(a, 4)) return 0;
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Put32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
uint32_t Get32(const uint8_t* p) {
  return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

// (NOT "a loading screen is up": the bit is set from the first load on and stays
// set in play, read on healthy copies 2026-12-24. It only says there was one.
// more_players::Loading() = it was DRAWN a moment ago = really up.)
bool ScreenUp() {
  const uint32_t uber = Read32(kUber);
  const uint32_t fe = uber ? Read32(uber + kFrontEnd) : 0;
  return fe && (Read32(fe + kLoadingScreen + kScreenActive) >> 24 & 0x80);
}

// A start from the lobby begins a new block of epochs (session_sync BeginStart).
bool FromTheLobby(uint32_t epoch) { return (epoch & 0xFFFF) == 0; }

bool LetGo(uint32_t epoch) { return g_let_go_any && int32_t(epoch - g_let_go) <= 0; }

// HOST: who this load waits for, who of them is in. Under g_mutex.
void HostCount(uint32_t epoch, Clock::time_point now, uint32_t& expected, uint32_t& in) {
  expected = 1u << LocalSlot();
  in = g_ready ? expected : 0;
  const uint32_t connected = ConnectedMask();
  for (int p = 0; p < kPlayers; ++p) {
    if (p == LocalSlot() || !((connected >> p) & 1)) continue;
    const Guest& g = g_guests[size_t(p)];
    if (g.heard && g.phase == kMenus) {
      const bool start = FromTheLobby(epoch);
      const auto since = start ? std::max(g.menus_since, g_load_began) : g.menus_since;
      if (now - since > (start ? kMenusGoneAtStart : kMenusGone)) continue;  // not coming
    }
    expected |= 1u << p;
    if (g.heard && g.epoch == epoch && (g.phase == kIn || g.phase == kPlaying)) in |= 1u << p;
  }
}

void SendState(uint32_t epoch, uint32_t expected, uint32_t in) {
  uint8_t msg[12] = {kMsgLoading, 2, uint8_t(expected), uint8_t(in)};
  Put32(msg + 4, epoch);
  // (Never let go yet: an epoch no guest can be waiting for.)
  Put32(msg + 8, g_let_go_any ? g_let_go.load() : epoch - 1);
  BroadcastFromHost(msg, sizeof(msg), /*reliable=*/false);
}

void BeginLoad(uint32_t epoch, Clock::time_point now) {
  g_load_open = true;
  g_load_epoch = epoch;
  g_ready = false;
  g_load_began = now;
  REXLOG_INFO("Online: loading: area epoch {}", epoch);
}

void Go(uint32_t epoch, const char* why) {
  g_let_go = epoch;
  g_let_go_any = true;
  g_let_go_at = Clock::now();
  g_load_open = false;
  REXLOG_INFO("Online: loading: everyone starts ({}; area epoch {}, {:.1f} s after this PC was in)", why, epoch,
              g_ready ? std::chrono::duration<double>(Clock::now() - g_ready_at).count() : 0.0);
}

std::u16string Utf16(const std::string& s) { return rex::string::to_utf16(s); }

// The count's words ("" = none shown).
std::u16string Count(uint32_t expected, uint32_t in) {
  const int all = std::popcount(expected), done = std::popcount(expected & in);
  if (all < 2) return {};
  const HostLink link = GetHostLink();
  // TR: Online, the loading screen: this PC is in, the host's PC has gone quiet.
  if (g_ready && link == HostLink::kSilent) return tr(u"Waiting for the host...");
  const std::u16string count =
      u"[" + Utf16(std::to_string(done)) + u"/" + Utf16(std::to_string(all)) + u"]";
  const uint32_t missing = expected & ~in;
  if (g_ready && std::popcount(missing) == 1) {
    const std::string name = lobby::Players()[size_t(std::countr_zero(missing))].name;
    // TR: Online, the loading screen's corner: {0} = the one player still loading, {1} = "[3/4]".
    if (!name.empty()) return trf(tr(u"Waiting for {0} {1}"), {Utf16(name), count});
  }
  // TR: Online, the loading screen's corner: {0} = how many are done of how many, "[3/4]".
  return trf(tr(u"Players Loaded {0}"), {count});
}

void ShowCount(PPCContext& ctx, uint8_t* base, const std::u16string& words) {
  if (words == g_shown && (g_text_ours || words.empty())) return;
  const uint32_t page = scrooby::FindPage(ctx, base, "GameLoad_Loading");
  const uint32_t text = page ? scrooby::FindTextElement(ctx, base, page, "LoadingCount") : 0;
  if (!text) return;
  const float edge = (853.3f - widescreen::GameCanvasWidth()) / 2;
  scrooby::SetBox(base, text, float(kCountRight - kCountWidth) - edge, float(kCountY), float(kCountWidth),
                  float(kCountHeight));
  if (words.empty()) {
    scrooby::ResetText(ctx, base, text);  // its own words: the bank's empty string
  } else {
    scrooby::SetText(ctx, base, text, words);
  }
  g_text_ours = !words.empty();
  g_shown = words;
}

uint8_t PhaseNow() {
  if (g_load_open) return g_ready ? kIn : kLoading;
  // (The picture still fades in for a moment after "go": playing.)
  return more_players::InPlay() ? kPlaying : kMenus;
}

}  // namespace

bool IsLetGo(uint32_t epoch) { return LetGo(epoch); }
uint32_t Expected() { return g_expected.load(); }
uint32_t In() { return g_in.load(); }

void Reset() {
  std::lock_guard lock(g_mutex);
  g_guests = {};
  g_host = {};
  g_let_go_any = false;
  g_let_go = 0;
  g_load_open = false;
  g_ready = false;
  g_sent_phase = 0xFF;
  // (The text on the page needs the game: Offline.)
}

void Offline(PPCContext& ctx, uint8_t* base) {
  g_expected = 0;
  g_in = 0;
  if (g_text_ours) ShowCount(ctx, base, {});
}

void OnReceive(const uint8_t* data, size_t size) {
  if (size < 8) return;
  const auto now = Clock::now();
  std::lock_guard lock(g_mutex);
  if (data[1] == 1 && IsHost()) {
    const int p = data[2];
    if (p <= 0 || p >= kPlayers) return;
    Guest& g = g_guests[size_t(p)];
    const uint8_t phase = std::min<uint8_t>(data[3], kPlaying);
    if (phase == kMenus && (!g.heard || g.phase != kMenus)) g.menus_since = now;
    if (!g.heard || g.phase != phase || g.epoch != Get32(data + 4)) {
      static const char* kNames[] = {"in its menus", "loading", "in", "playing"};
      REXLOG_INFO("Online: loading: player {} is {} (area epoch {})", p + 1, kNames[phase], Get32(data + 4));
    }
    g.heard = true;
    g.phase = phase;
    g.epoch = Get32(data + 4);
  } else if (data[1] == 2 && !IsHost() && size >= 12) {
    g_host = {true, data[2], data[3], Get32(data + 4), Get32(data + 8)};
  }
}

void Tick(PPCContext& ctx, uint8_t* base) {
  const int me = LocalSlot();
  if (me < 0) return Offline(ctx, base);
  const auto now = Clock::now();
  const uint32_t epoch = world_sync::Epoch();
  const bool screen = ScreenUp();
  // A load begins: a new area epoch, and the loading screen is up. (Epoch 0 =
  // no level of this session yet: the title's own loading screen, or a test's
  // PC that loaded a level by itself.)
  if (g_load_open && g_load_epoch != epoch) g_load_open = false;  // (sent on before anyone was in)
  if (!g_load_open && screen && epoch != 0 && !LetGo(epoch)) BeginLoad(epoch, now);
  // A WAIT WITH NO LOAD BEHIND IT IS CLOSED (2026-12-24, findings/72 s.27): a new
  // number for a level this PC is in already opened one. Only the end of a load
  // closes a wait, so it stayed open: this PC played on, the others stood at
  // "Waiting for ..." until it was thrown out, and the next load of this PC alone
  // (the house's screens take the level away and bring it back) waited for all.
  // Nothing loading = in play and no loading screen drawn, 2 s and 30 frames long
  // (a real change draws its screen within a few frames of the new number).
  if (g_load_open && !g_ready && more_players::InPlay() && !more_players::Loading()) {
    if (g_no_load_frames++ == 0) g_no_load_since = now;
    if (g_no_load_frames > 30 && now - g_no_load_since > std::chrono::seconds(2)) Go(epoch, "nothing was loading");
  } else {
    g_no_load_frames = 0;
  }
  // A guest that dropped out forgets its last report (a new one may take its slot).
  uint32_t expected = 0, in = 0;
  uint32_t too_slow = 0;
  {
    std::lock_guard lock(g_mutex);
    const uint32_t connected = ConnectedMask();
    for (int p = 0; p < kPlayers; ++p) {
      if (p != me && !((connected >> p) & 1)) g_guests[size_t(p)] = {};
    }
    if (g_load_open) {
      if (IsHost()) {
        HostCount(epoch, now, expected, in);
        if (g_ready && now - g_ready_at > Slowest()) too_slow = expected & ~in;
      } else if (g_host.heard && g_host.epoch == epoch) {
        expected = g_host.expected | 1u << me;
        in = (g_host.in & ~(1u << me)) | (g_ready ? 1u << me : 0);
      } else {
        // (The host hasn't said yet: everyone here, nobody in but us.)
        expected = (connected | 1u << me) & 0xF;
        in = g_ready ? 1u << me : 0;
      }
    }
  }
  for (int p = 0; p < kPlayers; ++p) {
    if (!((too_slow >> p) & 1)) continue;
    REXLOG_WARN("Online: loading: player {} isn't in {} s after the host: removed", p + 1,
                Slowest().count());
    HostKickSlow(p);
  }
  g_expected = expected;
  g_in = in;
  ShowCount(ctx, base, g_load_open ? Count(expected, in) : std::u16string());

  // Tell the others.
  const uint8_t phase = PhaseNow();
  const bool busy = g_load_open || (g_let_go_any && now - g_let_go_at < kAfterGo);
  const bool due = now - g_sent > (busy ? kEvery : std::chrono::milliseconds(1000)) || phase != g_sent_phase;
  if (!due) return;
  g_sent = now;
  g_sent_phase = phase;
  if (IsHost()) {
    SendState(epoch, expected, in);
  } else {
    uint8_t msg[8] = {kMsgLoading, 1, uint8_t(me), phase};
    Put32(msg + 4, epoch);
    SendToHost(msg, sizeof(msg), /*reliable=*/false);
  }
}

// Everything of the level is loaded here. True = stay on the loading screen.
static bool Hold() {
  const uint32_t epoch = world_sync::Epoch();
  if (epoch == 0 || LetGo(epoch)) return false;
  const auto now = Clock::now();
  if (!g_load_open || g_load_epoch != epoch) BeginLoad(epoch, now);  // (loaded before a Tick saw the screen)
  const char* go = nullptr;
  if (!IsHost()) {  // no session to wait for any more: into the level, which then leaves the usual way
    const HostLink link = GetHostLink();
    if (link == HostLink::kGone || link == HostLink::kEnded || link == HostLink::kRefused) go = "the host is gone";
    if (leave_session::Wanted()) go = "leaving";
  }
  if (!g_ready && !go) {
    if (now - g_load_began < std::chrono::milliseconds(REXCVAR_GET(debug_loading_delay_ms))) return true;
    g_ready = true;
    g_ready_at = now;
    REXLOG_INFO("Online: loading: this PC is in after {:.1f} s (area epoch {})",
                std::chrono::duration<double>(now - g_load_began).count(), epoch);
  }
  uint32_t expected = 0, in = 0;
  if (go) {
  } else if (IsHost()) {
    std::lock_guard lock(g_mutex);
    HostCount(epoch, now, expected, in);
    if ((expected & ~in) == 0) go = std::popcount(expected) > 1 ? "all in" : "nobody else to wait for";
  } else {
    std::lock_guard lock(g_mutex);
    if (g_host.heard && (int32_t(epoch - g_host.let_go) <= 0 || int32_t(g_host.epoch - epoch) > 0)) {
      go = "the host says so";
    }
  }
  if (!go) return true;
  Go(epoch, go);
  if (IsHost()) SendState(epoch, expected, in);  // "go" now, not at the next tick
  return false;
}

std::string DebugStatus() {
  std::lock_guard lock(g_mutex);
  std::string guests;
  for (int p = 1; p < kPlayers; ++p) {
    if (g_guests[size_t(p)].heard) {
      guests += fmt::format(" P{}:{}@{}", p + 1, g_guests[size_t(p)].phase, g_guests[size_t(p)].epoch);
    }
  }
  return fmt::format("  loading_sync: epoch={} phase={} expected={:X} in={:X} let_go={}{}{}\n",
                     world_sync::Epoch(), PhaseNow(), g_expected.load(), g_in.load(),
                     g_let_go_any ? int64_t(g_let_go) : -1, guests.empty() ? "" : " guests:", guests);
}

// THE COUNT'S TEXT on the loading page (package b4c85fe7, project GameLoad.prj,
// GameLoad_Loading.pag): a copy of the prompts' text (FE_Buttons.pag
// LowerRightText: the font, colour and size of every prompt) as "LoadingCount",
// right-justified in the CORNER of the 16:9 screen (kCountRight: as far from its
// edge as the HUD's portraits). It first had the box of the movies' "Skip"
// (InGame_MovieSkip.pag), which ends at x 550, the corner of a 4:3 TV: on the
// black 16:9 loading screen the words floated at three quarters of the way
// across, belonging to nothing (2026-12-25 playtest). In a LAYER OF ITS OWN:
// the page's first layer fades in and out with the word "Loading".
static bool PatchPage(const pure3d::Bytes& host, pure3d::Bytes* out) {
  using namespace pure3d;
  Chunk root;
  std::vector<Chunk> top;
  if (!Parse(host, &root, &top)) return false;
  Bytes file_children;
  bool done = false;
  for (const Chunk& c : top) {
    if (c.id != kChunkProject || NameOf(host, c) != "GameLoad.prj") {
      const Bytes copy = Copy(host, c);
      file_children.insert(file_children.end(), copy.begin(), copy.end());
      continue;
    }
    Node project = ToNode(host, c);
    const auto page = [&](std::string_view name) -> Node* {
      for (Node& n : project.children) {
        if (n.id == kChunkPage && NodeName(n) == name) return &n;
      }
      return nullptr;
    };
    Node* loading = page("GameLoad_Loading.pag");
    const Node* buttons = page("FE_Buttons.pag");
    if (loading && buttons) {
      Node layer;
      for (const Node& l : loading->children) {
        if (l.id == 0x18020) layer = l;
      }
      for (const Node& l : buttons->children) {
        for (const Node& t : l.children) {
          if (NodeName(t) != "LowerRightText" || !layer.id) continue;
          Node text = t;
          SetNodeName(text, "LoadingCount");
          const size_t at = NameEnd(text) + 4;  // (?, x, y, w, h)
          SetNodeLe32(text, at, uint32_t(kCountRight - kCountWidth));
          SetNodeLe32(text, at + 4, uint32_t(kCountY));
          SetNodeLe32(text, at + 8, uint32_t(kCountWidth));
          SetNodeLe32(text, at + 12, uint32_t(kCountHeight));
          layer.children = {text};
          SetNodeName(layer, "CountLayer");
          loading->children.push_back(layer);
          done = true;
          break;
        }
        if (done) break;
      }
    }
    AppendNode(project, file_children);
  }
  if (!done) return false;
  *out = WithChildren(host, root, file_children);
  return true;
}

void Install() {
  data_patcher::Register("online loading count", data_patcher::kCategoryFrontend, "b4c85fe7", &PatchPage);
}

}  // namespace net::loading_sync

// THE GAME'S LOAD STEP (CUberManager slot 6, sub_8227C368: r3 = the manager of
// managers, r4 = the game state being entered; 5 = a level). While a level
// loads, a task calls it again and again: the managers that are done have
// their byte at +0x7C + number set (the list of numbers is 0x8201F248,
// 0-ended). Not all done: slot 5 (sub_8227C268) asks the others for a bit more
// (their slot 5) and posts the task once more. All done: they are told so
// (slot 6), "loading" is cleared (+168 bit 0x40), the loading screen goes and
// the level runs from the next frame.
// THE HOLD: all done here, but not on everyone's PC: one manager counts as not
// done for this call, so the original takes its "once more" way. Only a
// manager whose load step is the empty default ("li r3,1; blr") is asked
// again: the others would load a second time.
// (Holding later, at the front end's question "is the level there?" (state
// 486), was too late: the loading screen was gone, the half-ready world stood
// on screen. The menus load through slots 1-2, sub_8227BD90 / sub_8227BFC8.)
extern "C" REX_FUNC(__imp__sub_8227C368);
extern "C" REX_FUNC(sub_8227C368) {
  using net::loading_sync::Read32;
  constexpr uint32_t kManagerNumbers = 0x8201F248, kDone = 0x7C, kLoadStep = 0x14;
  const uint32_t uber = ctx.r3.u32;
  if (ctx.r4.u32 == 5 && net::Active() && net::LocalSlot() >= 0) {
    bool all = true;
    uint32_t idle = 0;  // a manager with nothing to load
    for (uint32_t at = kManagerNumbers; const uint32_t n = Read32(at); at += 4) {
      all = all && *GuestPtr(base, uber + kDone + n) == 1;
      const uint32_t manager = Read32(uber + 4 * (n + 6));
      const uint32_t step = manager ? Read32(Read32(manager) + kLoadStep) : 0;
      if (!idle && step && Read32(step) == 0x38600001 && Read32(step + 4) == 0x4E800020) idle = n;
    }
    if (all && idle && net::loading_sync::Hold()) *GuestPtr(base, uber + kDone + idle) = 0;
  }
  __imp__sub_8227C368(ctx, base);
}
