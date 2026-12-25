// =============================================================================
// net/cutscene_sync.cpp -- the skip vote (see cutscene_sync.h for the game's
// own skip code and the rules)
// =============================================================================
#include "cutscene_sync.h"

#include <array>
#include <cstring>
#include <bit>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>

#include "../data/fight_tree.h"
#include "../guest_memory.h"
#include "../input/movie_skip.h"
#include "../ui/scrooby.h"
#include "action_sync.h"
#include "session_sync.h"
#include "state_sync.h"

namespace net::cutscene_sync {
namespace {

constexpr int kPlayers = 4;
using Clock = std::chrono::steady_clock;
enum Kind : uint8_t { kNothing = 0, kScene = 1, kMovie = 2 };

// The four questions (cutscene_sync.h).
constexpr uint32_t kSceneStartAsk = 0x82242E98, kSceneSkipAsk = 0x82242E1C;  // IsButtonPressed
constexpr uint32_t kMovieStartAsk = 0x82188028, kMovieSkipAsk = 0x82188040;  // sub_82274BE8
constexpr uint32_t kButtonStart = 36, kButtonA = 1;                          // IsButtonPressed numbers
constexpr uint32_t kEventStart = 36, kEventSkip = 12;                        // MOVIE map events

std::mutex g_mutex;
std::array<uint8_t, kPlayers> g_votes{};  // what each player votes to skip (Kind), this PC's view
Kind g_here = kNothing;                   // what this PC shows now (main thread)
// The prompt's text, once found, its own string, and the count shown in it.
uint32_t g_text = 0;
std::u16string g_text_own;
int g_shown_count = -1, g_shown_needed = -1;
std::string g_describe = "no vote";
bool g_told_all = false;  // "everyone voted" logged for this scene

bool Trace() { return net::DebugTraceOn(); }

Kind KindNow() {
  const int32_t state = fight_tree::CurrentFrontEnd().state;
  if (state >= 517 && state <= 729) return kScene;
  // A level's movie: its player's Update ran in the last 250 ms (prompt shown
  // or hidden). Not the front end's state: during a movie in a level its
  // dispatcher isn't asked, the last state stays 489 (2-PC test, Coco's
  // cartoon).
  if (movie_skip::PromptShown() || movie_skip::WaitsForAnyButton()) return kMovie;
  return kNothing;
}

// Players who have a say: every player whose PC is in the session and was
// heard in the last 3 s (a crashed PC counts as connected for 16 s: the vote
// waited for it, 2-PC test with the guest killed mid-cutscene).
uint32_t Voters() {
  uint32_t voters = net::ConnectedMask() & 0xFu;
  for (int p = 0; p < kPlayers; ++p) {
    if (((voters >> p) & 1u) && net::SilentFor(p, 3000)) voters &= ~(1u << p);
  }
  return voters;
}

void Send(Kind kind) {
  const int me = net::LocalSlot();
  if (me < 0 || me >= kPlayers) return;
  std::vector<uint8_t> msg(kVoteSize, 0);
  msg[0] = kMsgSkipVote;
  msg[1] = uint8_t(me);
  msg[2] = kind;
  action_sync::QueueMessage(std::move(msg));  // reliable, host relays (state_sync)
}

// Votes for what this PC shows now, and how many are needed (g_mutex held;
// `voters` = Voters(), asked BEFORE taking g_mutex: it takes state_sync's lock).
void Count(Kind kind, uint32_t voters, int& votes, int& needed) {
  votes = 0;
  needed = std::popcount(voters);
  for (int p = 0; p < kPlayers; ++p) {
    if ((voters >> p) & 1u) votes += g_votes[size_t(p)] == kind;
  }
}

std::u16string Utf16Of(uint8_t* base, uint32_t text) {
  // A text's drawn string: +156, UTF-16 big-endian, 0-ended.
  std::u16string out;
  const uint8_t* t = GuestPtr(base, text + 156);
  const uint32_t at = uint32_t(t[0]) << 24 | uint32_t(t[1]) << 16 | uint32_t(t[2]) << 8 | t[3];
  if (!at || !guest_memory::Readable(at, 2)) return out;
  for (uint32_t a = at; out.size() < 64 && guest_memory::Readable(a, 2); a += 2) {
    const uint8_t* c = GuestPtr(base, a);
    const char16_t ch = char16_t(c[0] << 8 | c[1]);
    if (!ch) break;
    out.push_back(ch);
  }
  return out;
}

// The prompt reads "<its own text> 1/3" while a vote is open.
void ShowCount(PPCContext& ctx, uint8_t* base, int votes, int needed) {
  if (votes == g_shown_count && needed == g_shown_needed) return;
  if (!g_text) {
    const uint32_t page = scrooby::FindPage(ctx, base, "InGame_MovieSkip");
    g_text = page ? scrooby::FindTextElement(ctx, base, page, "Skip") : 0;
    if (!g_text) return;
    g_text_own = Utf16Of(base, g_text);
  }
  g_shown_count = votes;
  g_shown_needed = needed;
  if (votes <= 0) {
    scrooby::SetText(ctx, base, g_text, g_text_own);
    return;
  }
  std::u16string s = g_text_own;
  for (char c : fmt::format(" {}/{}", votes, needed)) s.push_back(char16_t(c));
  scrooby::SetText(ctx, base, g_text, s);
}

// ONE YES PER SKIP (2026-12-25). In the original the answer is a button press:
// yes for one frame. A finished vote stays finished, so it said yes in EVERY
// frame until the movie was gone, and the movie player (sub_82187EF0) starts
// its sound at each yes: some ten copies of it at once, far too loud (online
// only). Asked again a second later (the skip didn't take) = another yes.
bool SkipOnce(Kind kind) {
  static Clock::time_point last[kMovie + 1];
  const auto now = Clock::now();
  if (now - last[kind] < std::chrono::seconds(1)) return false;
  last[kind] = now;
  return true;
}

}  // namespace

bool InCutsceneOrMovie() { return net::Active() && KindNow() != kNothing; }

bool Asks(uint32_t lr, uint32_t button) {
  if (!net::Active()) return false;
  return (lr == kSceneStartAsk && button == kButtonStart) || (lr == kSceneSkipAsk && button == kButtonA) ||
         (lr == kMovieStartAsk && button == kEventStart) || (lr == kMovieSkipAsk && button == kEventSkip);
}

bool Answer(PPCContext& ctx, uint8_t* base, uint32_t lr, uint32_t button, bool local) {
  const bool scene = lr == kSceneStartAsk || lr == kSceneSkipAsk;
  const bool start_question = lr == kSceneStartAsk || lr == kMovieStartAsk;
  const Kind kind = scene ? kScene : kMovie;
  // Another PC already LEFT this cutscene (skipped or ended): ours follows
  // through its own prompt (session_sync's answer, both questions).
  if (scene && net::session_sync::AnswerRemoteSceneSkip(lr, button)) return start_question || SkipOnce(kind);
  int votes = 0, needed = 0;
  bool voted_now = false;
  const uint32_t voters = Voters();
  {
    std::lock_guard lock(g_mutex);
    const int me = net::LocalSlot();
    if (!start_question && local && me >= 0 && me < kPlayers && g_votes[size_t(me)] != kind) {
      g_votes[size_t(me)] = kind;
      voted_now = true;
    }
    Count(kind, voters, votes, needed);
    g_describe = fmt::format("votes {}/{} ({})", votes, needed, scene ? "cutscene" : "movie");
  }
  if (voted_now) {
    Send(kind);
    if (Trace()) REXLOG_INFO("Skip vote: this PC's player votes to skip the {} ({}/{})",
                             scene ? "cutscene" : "movie", votes, needed);
  }
  if (start_question) {
    // Show the prompt: our own START, or a vote is open and it went away
    // (the game hides it after 2 s). A movie's START TOGGLES the prompt, so
    // only while it is hidden there.
    if (local) return true;
    if (votes > 0 && (scene || !movie_skip::PromptShown())) return true;
    return false;
  }
  ShowCount(ctx, base, votes, needed);
  const bool all = needed > 0 && votes >= needed;
  if (all && Trace() && !g_told_all) {
    g_told_all = true;
    REXLOG_INFO("Skip vote: everyone voted ({}/{}): the {} skips here", votes, needed,
                                 scene ? "cutscene" : "movie");
  }
  // (A movie's skip counts only while its prompt is up; a yes before that
  // would be the one yes, unheard. The START answer above brings it up.)
  if (!all || (!scene && !movie_skip::PromptShown())) return false;
  return SkipOnce(kind);
}

void Tick(PPCContext& ctx, uint8_t* base) {
  if (!net::Active()) return;
  const Kind now = KindNow();
  if (now == g_here) return;
  // What this PC shows changed: votes for the old scene are over (ours and
  // everyone's, here); the others hear we have nothing to skip any more.
  const Kind was = g_here;
  g_here = now;
  bool had_vote = false;
  {
    std::lock_guard lock(g_mutex);
    const int me = net::LocalSlot();
    had_vote = me >= 0 && me < kPlayers && g_votes[size_t(me)] != kNothing;
    for (auto& v : g_votes) {
      if (v == was) v = kNothing;
    }
    g_describe = "no vote";
  }
  if (had_vote) Send(kNothing);
  if (g_text && g_shown_count > 0) {
    scrooby::SetText(ctx, base, g_text, g_text_own);
  }
  g_shown_count = g_shown_needed = -1;
  g_told_all = false;
  g_text = 0;  // found again next time (the page may be another level's)
  if (Trace() && was != kNothing) REXLOG_INFO("Skip vote: the {} is over here: votes cleared",
                                              was == kScene ? "cutscene" : "movie");
}

void OnReceive(const uint8_t* data, size_t size) {
  if (size < kVoteSize) return;
  const int p = data[1];
  if (p < 0 || p >= kPlayers || p == net::LocalSlot() || data[2] > kMovie) return;
  std::lock_guard lock(g_mutex);
  g_votes[size_t(p)] = data[2];
  if (Trace()) REXLOG_INFO("Skip vote: P{} {}", p + 1,
                           data[2] == kNothing ? "has nothing to skip any more"
                           : data[2] == kScene ? "votes to skip the cutscene" : "votes to skip the movie");
}

bool VoteOpen(bool scene) {
  if (!net::Active()) return false;
  const Kind kind = scene ? kScene : kMovie;
  const uint32_t voters = Voters();
  std::lock_guard lock(g_mutex);
  int votes = 0, needed = 0;
  Count(kind, voters, votes, needed);
  return votes > 0;
}

const char* Describe() {
  static std::string copy;
  std::lock_guard lock(g_mutex);
  copy = g_describe;
  return copy.c_str();
}

}  // namespace net::cutscene_sync

// The 3D cutscene step's playing state (r3 = the step: +420 prompt time
// left, counted down each frame; +428 bit 0x01 = prompt shown). While a vote
// is open the prompt doesn't time out (cutscene_sync.h VoteOpen).
extern "C" REX_FUNC(__imp__sub_82242D50);
extern "C" REX_FUNC(sub_82242D50) {
  const uint32_t step = ctx.r3.u32;
  if (step && net::cutscene_sync::VoteOpen(true) && guest_memory::Readable(step + 420, 9) &&
      (*GuestPtr(base, step + 428) & 0x01)) {
    uint8_t* t = GuestPtr(base, step + 420);
    uint32_t bits = uint32_t(t[0]) << 24 | uint32_t(t[1]) << 16 | uint32_t(t[2]) << 8 | t[3];
    float left;
    std::memcpy(&left, &bits, 4);
    if (!(left >= 1.0f)) {
      const float keep = 1.0f;
      std::memcpy(&bits, &keep, 4);
      for (int i = 0; i < 4; ++i) t[i] = uint8_t(bits >> (24 - 8 * i));
    }
  }
  __imp__sub_82242D50(ctx, base);
}
