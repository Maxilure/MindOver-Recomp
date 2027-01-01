// =============================================================================
// gameplay/talk_skip.cpp -- see talk_skip.h
// =============================================================================
#include "talk_skip.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "achievements/achievements.h"
#include "game_bugs/speech_waits.h"
#include "guest_memory.h"
#include "input/keyboard_mouse.h"
#include "input/prompt_icons.h"
#include "language/texts.h"
#include "players/more_players.h"
#include "players/split_screen.h"
#include "subtitles/subtitles.h"
#include "ui/scrooby.h"
#include "world/trigger_volume_hooks.h"

REXCVAR_DEFINE_BOOL(skip_conversations, true, "CrashMoM",
                    "Talking to a villager shows \"Skip\"; its button ends the conversation (off = the original: "
                    "every line is heard to its end)");
REXCVAR_DEFINE_BOOL(debug_talk_trace, false, "CrashMoM",
                    "Log every villager conversation: the steps of its script, line starts, waits and ends");

extern "C" REX_FUNC(__imp__sub_82297260);  // CActionPlayVillagerDialog: do it (r3 = step, r4 = objective)
extern "C" REX_FUNC(__imp__sub_822A2688);  // CRequirementIsVillagerDialogComplete: r3 = step -> 1 = over
extern "C" REX_FUNC(__imp__sub_8222CD80);  // CSoundDialogueBehaviour: Update (r3 = it, r4 = its actor)
extern "C" REX_FUNC(__imp__sub_822E6E08);  // the actor with this name (r3 = *(game + 100), r4 = &name)
extern "C" REX_FUNC(__imp__sub_822DD8F0);  // fade a playing sound out, 200 ms (r3 = the sound instance)
extern "C" REX_FUNC(__imp__sub_82262730);  // front end: show a screen (r4, 0 = none)
extern "C" REX_FUNC(__imp__sub_820C5A28);  // the loaded screen with this name (r3 = layer, r4 = &hash)
extern "C" REX_FUNC(__imp__sub_822962E0);  // CActionLockController's work: r3 step, r4 objective, r5 lock?
extern "C" REX_FUNC(__imp__sub_822746A0);  // every player's controller: r3 = list, r4 lock?, r5 objective
extern "C" REX_FUNC(__imp__sub_8214A080);  // handle -> usable thing (a part of it), 0 = gone
extern "C" REX_FUNC(__imp__sub_8214A030);  // CInteractableBehaviour: usable right now? (r3 = it)
extern "C" REX_FUNC(sub_822652B0);         // front end: IsButtonPressed (with menu_input.cpp's owner rules)

namespace talk_skip {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kGameGlobal = 0x8259B190;
constexpr uint32_t kGameFrontEnd = 52, kGameZones = 100;
constexpr uint32_t kStepActorName = 8;       // both steps: the villager's name
constexpr uint32_t kFrontEndScreen = 24;     // the front end's shown screen, 0 = none (the HUD isn't one)
constexpr uint32_t kSkipScreenKey = 0x825A5614;  // hash of "InGame_MovieSkip" (the cutscenes' own key)
constexpr uint32_t kVoiceList = 0x8C;        // CSoundDialogueBehaviour: first playing sound's node, 0 = silent
constexpr uint32_t kNodeInInstance = 0x10;   // a node sits this far into its sound instance; word 0 = next
constexpr uint32_t kInstanceVoice = 0x2C;    // the instance's voice, 0 while loading / once over
constexpr uint32_t kInteractableActor = 0x1C;  // CInteractableBehaviour: whose it is
constexpr uint32_t kActorController = 0x1C;    // actor: its behaviour controller
constexpr uint32_t kVillagerVtable = 0x82036D0C;
constexpr uint32_t kButtonA = 1;             // IsButtonPressed's number for A (what cutscenes ask)
// The A / Jump that was already on its way when the line began must not skip it.
constexpr auto kListenDelay = std::chrono::milliseconds(300);
// The next line of a conversation follows the last one within this.
constexpr auto kNextLine = std::chrono::milliseconds(1000);
// "Still being asked" (the question comes every frame while a line is waited for).
constexpr auto kFresh = std::chrono::milliseconds(200);
// A skipped line is over about 0.55 s later (measured). A villager whose area
// went to sleep never says so: his player dropped out and nobody else is near.
// The script then waited with that player's controls still taken (they
// couldn't join again) until somebody came by. After this long it goes on.
constexpr auto kSkipLongest = std::chrono::milliseconds(1500);
// Between two lines the prompt stays up this long (measured: the next speaker
// begins within a frame or two of the last one's end).
constexpr auto kPromptGap = std::chrono::milliseconds(700);
constexpr int kAllLines = 1 << 30;

uint32_t Read32(uint8_t* base, uint32_t a) {
  const uint8_t* p = GuestPtr(base, a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

// The conversations going on (main thread only). Offline there is one at a
// time (a story talk holds every player); online each PC's player can be in
// one of their own while a partner's plays here too.
struct Talk {
  uint32_t name = 0;       // the villager's name (hash, in the script: the same on every PC)
  uint32_t objective = 0;  // whose chain of steps it is
  uint32_t actor = 0;      // the villager speaking
  int player = 0;          // who talks to them
  int lines = 0;           // lines so far
  int traced_held = -1;    // (trace) the last PlayerHeld told
  // The line has ended. Some scripts go on asking the same villager later
  // (still "busy" for the 10 s of Aku Aku's hint after it): that is no talk.
  bool over = false;
  bool skip = false;       // the player asked: THIS line fades out (the next one is spoken again)
  // Lines up to this number are skipped: a partner's PC was ahead (online), or
  // the talker is gone (all of them). One that hasn't begun isn't spoken at all.
  int skip_through = 0;
  bool unspoken = false;   // such a line: the villager was never told to speak
  bool more = false;       // another speaking step follows this line in its script
  uint32_t first = 0;      // who spoke the first line (hash): names the talk between PCs
  Clock::time_point began, line, asked, skipped;
  std::set<uint32_t> faded;  // the line's sound instances already told to fade
};
std::vector<Talk> g_talks;
const Session* g_session = nullptr;  // online play (SetSession), nullptr = none
uint32_t g_screen_shown = 0;  // the Skip screen while WE show it

bool Trace() { return REXCVAR_GET(debug_talk_trace); }
double Seconds(Clock::duration d) { return std::chrono::duration<double>(d).count(); }

// (trace) A game object's C++ class: the word before its vtable = the
// "complete object locator", +12 = the type descriptor, +8 = ".?AVName@@".
std::string ClassOf(uint8_t* base, uint32_t object) {
  if (object < 0x40000000 || !guest_memory::Readable(object, 4)) return "?";
  const uint32_t vtable = Read32(base, object);
  if (vtable < 0x82000000 || vtable >= 0x82650000) return "?";
  const uint32_t locator = Read32(base, vtable - 4);
  if (locator < 0x82000000 || locator >= 0x82650000) return fmt::format("{:08X}", vtable);
  const uint32_t type = Read32(base, locator + 12);
  if (type < 0x82000000 || type >= 0x82650000) return fmt::format("{:08X}", vtable);
  std::string name;
  for (uint32_t a = type + 12; name.size() < 60; ++a) {
    const char c = char(*GuestPtr(base, a));
    if (!c || c == '@') break;
    name.push_back(c);
  }
  return name;
}
// (trace) The objective's steps in order; "a CBooleanAnd(x, y)" opened up.
std::string Describe(uint8_t* base, uint32_t step, int depth = 0) {
  std::string s = ClassOf(base, step);
  if (depth < 4 && s.rfind("CBoolean", 0) == 0) {
    s += "(" + Describe(base, Read32(base, step + 8), depth + 1);
    if (s.rfind("CBooleanNot", 0) != 0) s += ", " + Describe(base, Read32(base, step + 12), depth + 1);
    s += ")";
  }
  return s;
}
void TraceObjective(uint8_t* base, uint32_t objective, uint32_t current) {
  int n = 0;
  for (uint32_t s = Read32(base, objective + 0x10); s >= 0x40000000 && n < 48; s = Read32(base, s + 4), ++n) {
    REXLOG_INFO("Talk:   {} step {:2}: {:08X} {}", s == current ? "->" : "  ", n, s, Describe(base, s));
  }
}

// --- ONLY THE TALKER IS HELD (online, and in split screen) -------------------
// A story talk's lock step (CActionLockController: +1 on every controller's
// lock counter +0x204; the unlock step takes 1 off again) holds everybody. On
// one shared picture that is right: the original's way stays. With a view or a
// PC of one's own the others can go on playing: only the talker's controller
// is locked. (Online their COPY on the other PCs too: it follows its owner's
// stick and walked away otherwise, two-copy test: 9 units.) Every other lock
// (cutscenes, scripted moments) holds everyone as before.
constexpr uint32_t kPlayDialogVt = 0x8203FC10;  // CActionPlayVillagerDialog
constexpr uint32_t kLockStepVt = 0x8203FA54;    // CActionLockController
constexpr uint32_t kIfElseVt = 0x820414B8;      // CObjectiveIfThenElseEnd
constexpr uint32_t kLockCounter = 0x204;        // controller: > 0 = locked (a signed byte)
constexpr uint32_t kListBegin = 8, kListEnd = 12;  // the controller list: one per player
// The lock comes in the frame of the "use" (traced: 0.00 s); a talk script
// that waits for its villager first gets a little room.
constexpr auto kUseToLock = std::chrono::seconds(3);
// How soon after its lock a talk must have a line running to count as one.
constexpr auto kLockToLine = std::chrono::seconds(2);

// A talk's lock: the controllers it really locked, so the unlock gives back
// those and no others (also when split screen is switched off meanwhile).
struct TalkLock {
  uint32_t objective = 0;
  int talker = -1;
  Clock::time_point at;
  std::vector<uint32_t> held;
  // One shared picture: the original's lock holds everyone; noted only so the
  // Options know a talk is going on (HoldsPlayers), never acted on.
  bool everyone = false;
  bool gone = false;  // its script vanished without an unlock (level left, restart)
};
std::vector<TalkLock> g_locks;
std::atomic<bool> g_in_conversation{false};  // InConversation
bool g_talk_lock_call = false;  // inside sub_822962E0 for a talk's lock / unlock

TalkLock* LockOf(uint32_t objective) {
  for (TalkLock& l : g_locks) {
    if (l.objective == objective && !l.everyone) return &l;
  }
  return nullptr;
}
int LastUser() { return g_session ? g_session->last_user() : menu_input::LastInteractor(); }
Clock::time_point LastUse() { return g_session ? g_session->last_use() : menu_input::LastInteraction(); }

// Does this lock belong to a villager talk? Somewhere between it and its
// unlock stands a speaking step: next in the chain, or inside an if / else.
// (Read out of a level's script in memory: "lock, if first time: speak, wait,
// unlock, mission messages; else ...": step +4 = next, an if / else holds its
// two branches at +0x10 and +0x14.)
bool SpeaksBeforeUnlock(uint8_t* base, uint32_t step, int depth = 0) {
  for (int n = 0; step >= 0x40000000 && n < 24 && depth < 5 && guest_memory::Readable(step, 0x18); ++n) {
    const uint32_t vt = Read32(base, step);
    if (vt == kPlayDialogVt) return true;
    if (vt == kLockStepVt && !*GuestPtr(base, step + 8)) return false;  // the unlock (+8 = lock?)
    if (vt == kIfElseVt && (SpeaksBeforeUnlock(base, Read32(base, step + 0x10), depth + 1) ||
                            SpeaksBeforeUnlock(base, Read32(base, step + 0x14), depth + 1))) {
      return true;
    }
    step = Read32(base, step + 4);
  }
  return false;
}

// Is the player who talks held in place by the game (kbm::CharacterLocked)? A
// villager's first, story talk takes control away; the short remark they
// repeat afterwards doesn't: the player just walks on, and the skip button
// is still their jump. "Skip" is for the first kind only.
bool Locked(PPCContext& ctx, uint8_t* base, int player) {
  const uint32_t titan = more_players::TitanOfPlayer(player);
  const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(player);
  return body && kbm::CharacterLocked(ctx, base, body);
}
bool PlayerHeld(PPCContext& ctx, uint8_t* base, Talk& t) {
  const bool held = Locked(ctx, base, t.player);
  if (Trace() && int(held) != t.traced_held) {
    t.traced_held = held;
    REXLOG_INFO("Talk: player {} is {} ({:.2f} s into the line)", t.player + 1,
                held ? "held in place" : "free to move", Seconds(Clock::now() - t.line));
  }
  return held;
}

// The prompt's words: "Skip" + the button. The game's characters are player
// 1's device; the button is the TALKING player's, so their own look goes in
// (prompt_icons::TextForPlayer) while we show it, and the original's words
// come back after (a cutscene's Skip uses the same screen).
uint32_t g_words = 0;             // the text element while ours are in it
uint32_t g_words_page = 0;        // its page
int g_words_player = 0;           // whose conversation it is about
std::u16string g_words_original, g_words_now;

std::u16string WordsOf(uint8_t* base, uint32_t text) {  // drawn string: +156, UTF-16 big-endian
  std::u16string out;
  const uint32_t at = Read32(base, text + 156);
  for (uint32_t a = at; at && out.size() < 64 && guest_memory::Readable(a, 2); a += 2) {
    const uint8_t* c = GuestPtr(base, a);
    if (!c[0] && !c[1]) break;
    out.push_back(char16_t(c[0] << 8 | c[1]));
  }
  return out;
}
void ShowWords(PPCContext& ctx, uint8_t* base, int player) {
  if (!g_words) {
    const uint32_t page = scrooby::FindPage(ctx, base, "InGame_MovieSkip");
    g_words = page ? scrooby::FindTextElement(ctx, base, page, "Skip") : 0;
    if (!g_words) return;
    g_words_page = page;
    g_words_original = g_words_now = WordsOf(base, g_words);
  }
  g_words_player = player;
  // (every frame: the picture slots are lent, and the device may change)
  std::u16string words = prompt_icons::TextForPlayer(g_words_original, player);
  if (words == g_words_now) return;
  scrooby::SetText(ctx, base, g_words, words);
  g_words_now = std::move(words);
}
void PutWordsBack(PPCContext& ctx, uint8_t* base) {
  if (g_words && g_words_now != g_words_original) scrooby::SetText(ctx, base, g_words, g_words_original);
  g_words = 0;
}

bool Waiting(const Talk& t) { return !t.over && Clock::now() - t.asked < kFresh; }

Talk* TalkOf(uint32_t objective) {
  for (Talk& t : g_talks) {
    if (t.objective == objective) return &t;
  }
  return nullptr;
}

// ONE PRESS = ONE LINE (2026-12-25; before, a press ended the whole talk). The
// villager who is speaking falls silent, the next one has their say, with a
// Skip of its own. `through` = the last line that is skipped.
void Skip(Talk& t, int through) {
  t.skip = true;
  t.skip_through = std::max(t.skip_through, through);
  t.skipped = Clock::now();
  REXLOG_INFO("Talk: player {} skips line {} after {:.1f} s{}", t.player + 1, t.lines, Seconds(t.skipped - t.line),
              through == kAllLines ? " and all that follow" : t.more ? " (another follows)" : "");
}

// ONE CONVERSATION AT A TIME WITH PARTNERS (rule of 2026-12-23): while a
// villager speaks, the others can't be talked to by anyone, with two or more
// players in the game. (Alone it stays the original's way: using another
// villager cuts the first one's short remark off.)
//
// AND WHILE AKU AKU GIVES A HINT, alone too: a villager who speaks silences
// everybody else, so using one cut his hint off. (The gate keeper's script
// keeps the others quiet until the hint after him is over; most don't.)
bool OthersMustWait(PPCContext& ctx, uint8_t* base, uint32_t interactable) {
  if (!more_players::InPlay()) return false;
  const bool hint = speech_waits::HintSpeaking(ctx, base);
  if (g_talks.empty() && !hint) return false;
  const uint32_t actor = Read32(base, interactable + kInteractableActor);
  if (actor < 0x40000000 || !guest_memory::Readable(actor + kActorController, 4)) return false;
  const uint32_t controller = Read32(base, actor + kActorController);
  if (controller < 0x40000000 || !guest_memory::Readable(controller, 4) ||
      Read32(base, controller) != kVillagerVtable) {
    return false;  // (a totem, a lever...: always usable)
  }
  bool other_speaks = false;
  for (const Talk& t : g_talks) {
    if (!Waiting(t)) continue;
    if (t.actor == actor) return false;
    other_speaks = true;
  }
  if (hint) return true;
  if (!other_speaks) return false;
  int players = 0;
  for (int p = 0; p < 4; ++p) players += menu_input::PlayerPlays(p);
  return players > 1;
}

}  // namespace

bool KeepsRunning(uint32_t objective) {
  const TalkLock* l = LockOf(objective);
  // (bounded: a lock whose script vanished with its level never ends)
  return l && Clock::now() - l->at < std::chrono::minutes(2);
}

bool ThingWaits(PPCContext& ctx, uint8_t* base, uint32_t interactable);  // (at the end of this file)

bool HoldsPlayers() {
  if (!more_players::InPlay()) return false;
  return std::any_of(g_locks.begin(), g_locks.end(), [](const TalkLock& l) { return !l.gone; });
}

bool InConversation() { return g_in_conversation.load(std::memory_order_relaxed); }

int StoryTalker() {
  for (const TalkLock& l : g_locks) {
    if (l.everyone) continue;
    if (!l.gone) return l.talker;  // (to the unlock: about 1 s after the last line)
  }
  return -1;
}

int PromptView(uint32_t page) {
  return page && page == g_words_page && g_screen_shown && !g_session && split_screen::On() ? g_words_player : -1;
}

void SetSession(const Session* session) { g_session = session; }

bool Talking(uint32_t but_not) {
  for (const Talk& t : g_talks) {
    if (t.objective != but_not && Waiting(t)) return true;
  }
  return false;
}

bool SkipPartners(int player, uint32_t name, int line) {
  for (Talk& t : g_talks) {
    if (t.first != name || t.player != player || Clock::now() - t.asked > kNextLine) continue;
    if (line < t.lines) return true;  // (that line is over here already)
    if (line > t.lines) t.skip_through = std::max(t.skip_through, line);  // (this PC is behind)
    if (!t.skip && Waiting(t)) Skip(t, line);
    return true;
  }
  return false;
}

void FrontEndFrame(PPCContext& ctx, uint8_t* base) {
  const uint32_t game = Read32(base, kGameGlobal);
  const uint32_t fe = game > 0x40000000 ? Read32(base, game + kGameFrontEnd) : 0;
  if (fe < 0x40000000) return;
  const uint32_t shown = Read32(base, fe + kFrontEndScreen);
  // A lock whose script vanished (level left, checkpoint restart) no longer
  // holds anyone: its talker moves again in play. (Not judged in a menu.) The
  // entry itself stays: should its unlock still come, it must give back only
  // what was taken.
  for (TalkLock& l : g_locks) {
    if (l.gone) continue;
    l.gone = !more_players::InPlay() || (!menu_input::MenuOnScreen() && Clock::now() - l.at > kLockToLine &&
                                         !Locked(ctx, base, l.talker));
  }
  g_in_conversation.store(g_screen_shown != 0 || HoldsPlayers(), std::memory_order_relaxed);
  // Between two lines of a talk (the skipped voice fades, the next villager is
  // about to begin) the prompt stays: it went and came back with every line.
  Talk* between = nullptr;
  // The conversation this prompt is for: one whose player is held in place
  // (and plays on THIS PC). Asked every frame of a line, for the trace too.
  Talk* talk = nullptr;
  if (more_players::InPlay()) {
    for (Talk& t : g_talks) {
      // The talker dropped out (controller unplugged, pause menu): nobody is
      // left to press Skip, and they couldn't join again before the line's
      // end. It ends by itself. (Online the others hear it out.)
      if (Waiting(t) && !t.skip && !g_session && !menu_input::PlayerPlays(t.player)) {
        REXLOG_INFO("Talk: player {} is gone: their conversation ends", t.player + 1);
        Skip(t, kAllLines);
      }
      if (Waiting(t) && (!g_session || g_session->mine(t.player)) && PlayerHeld(ctx, base, t) && !t.skip) talk = &t;
      if ((t.skip || t.over) && t.more && g_screen_shown && t.player == g_words_player &&
          t.skip_through != kAllLines && Clock::now() - std::max(t.asked, t.skipped) < kPromptGap) {
        between = &t;
      }
    }
  }
  const bool offer = (talk || between) && REXCVAR_GET(skip_conversations) && !menu_input::MenuOnScreen();
  // The prompt: only over an EMPTY front-end screen (a menu, a tutorial page
  // or the message box keeps its place), and only OUR showing is taken away.
  if (offer && !shown) {
    const uint32_t screen = scrooby::Call(__imp__sub_820C5A28, ctx, base, 4, kSkipScreenKey);
    if (screen) {
      scrooby::Call(__imp__sub_82262730, ctx, base, fe, screen);
      g_screen_shown = screen;
    }
  } else if (!offer && g_screen_shown) {
    // (the page leaves with its level: only while it is still ours)
    if (shown == g_screen_shown) PutWordsBack(ctx, base);
    g_words = 0;
    if (shown == g_screen_shown) scrooby::Call(__imp__sub_82262730, ctx, base, fe, 0);
    g_screen_shown = 0;
  }
  if (offer && g_screen_shown) ShowWords(ctx, base, talk ? talk->player : between->player);
  // (A press between two lines does nothing: it can't skip a line nobody heard
  // begin. Pressed again and again, each line goes 0.3 s after it began.)
  if (!offer || !talk || Clock::now() - talk->line < kListenDelay) return;
  // The button, asked the way a cutscene asks it, of the player who talks
  // (a partner's jump elsewhere in the level isn't an answer).
  const PPCContext saved = ctx;
  ctx.r3.u64 = fe;
  ctx.r4.u64 = kButtonA;
  ctx.r5.u64 = 0;
  ctx.r6.u64 = uint32_t(talk->player);
  ctx.r7.u64 = ctx.r8.u64 = 0;
  sub_822652B0(ctx, base);
  const bool pressed = ctx.r3.u32 & 0xFF;
  ctx = saved;
  if (!pressed) return;
  Skip(*talk, talk->lines);
  if (g_session) g_session->skipped(talk->player, talk->first, talk->lines);
}

}  // namespace talk_skip

// A villager is told to speak.
extern "C" REX_FUNC(sub_82297260) {
  using namespace talk_skip;
  const uint32_t step = ctx.r3.u32, objective = ctx.r4.u32;
  const uint32_t game = Read32(base, kGameGlobal);
  const uint32_t actor =
      scrooby::Call(__imp__sub_822E6E08, ctx, base, Read32(base, game + kGameZones), step + kStepActorName);
  const auto now = Clock::now();
  const auto used = LastUse();
  Talk* t = TalkOf(objective);
  // A further line of the same conversation: the same chain, and nobody has
  // pressed "use" again since the first one (or it follows the last line at
  // once: online, a partner may have used something else meanwhile).
  const bool same = t && (used < t->began || (now - t->asked < kNextLine && used < t->asked));
  // A line skipped before it began (Talk::skip_through) isn't spoken: started
  // and silenced at once, the villager would move their mouth and arms for half
  // a second without a sound. "Finished?" (below) then hears yes.
  const bool unspoken = same && t->lines + 1 <= t->skip_through;
  if (!unspoken) {
    if (g_session) g_session->line(objective, true);
    __imp__sub_82297260(ctx, base);
    if (g_session) g_session->line(objective, false);
  }
  if (!same) {
    std::erase_if(g_talks, [&](const Talk& o) { return o.objective == objective || !Waiting(o); });
    t = &g_talks.emplace_back();
    t->objective = objective;
    t->began = now;
    const int who = LastUser();
    t->player = who >= 0 ? who : 0;
    t->first = Read32(base, step + kStepActorName);
  }
  t->skip = unspoken;
  t->more = SpeaksBeforeUnlock(base, Read32(base, step + 4));
  t->name = Read32(base, step + kStepActorName);
  t->actor = actor;
  t->line = now;
  t->asked = now;
  t->over = false;
  t->unspoken = unspoken;
  t->faded.clear();
  ++t->lines;
  if (Trace()) {
    REXLOG_INFO("Talk: line {} by actor {:08X} for player {} (objective {:08X}{})", t->lines, actor,
                t->player + 1, objective, unspoken ? ", skipped: not spoken" : "");
    if (!same) TraceObjective(base, objective, step);
  }
}

// "Has the villager finished?", every frame until yes.
extern "C" REX_FUNC(sub_822A2688) {
  using namespace talk_skip;
  const uint32_t step = ctx.r3.u32, objective = ctx.r4.u32;
  Talk* t = TalkOf(objective);
  if (t && t->unspoken && !t->over) {
    ctx.r3.u64 = 1;  // (a line that was never begun)
  } else {
    __imp__sub_822A2688(ctx, base);
  }
  if (!t) return;
  if (t->over) return;
  if (t->skip && !(ctx.r3.u32 & 0xFF) && Clock::now() - std::max(t->skipped, t->line) > kSkipLongest) ctx.r3.u64 = 1;
  const bool over = ctx.r3.u32 & 0xFF;
  if (!over) {
    t->asked = Clock::now();
    return;
  }
  t->over = true;
  if (Trace()) {
    REXLOG_INFO("Talk: line {} over after {:.2f} s{} (step {:08X})", t->lines, Seconds(Clock::now() - t->line),
                t->skip ? fmt::format(", {:.2f} s after the skip", Seconds(Clock::now() - t->skipped)) : "", step);
  }
}

// The villager's voice: its playing sounds fade out once the player skips
// (here, on the villager's own update: a sound still loading when the button
// came is caught when it starts). The original's update then finds the list
// empty and tells the character the line is over.
extern "C" REX_FUNC(sub_8222CD80) {
  using namespace talk_skip;
  const uint32_t self = ctx.r3.u32;
  for (Talk& t : g_talks) {
    if (!t.skip || !t.actor || ctx.r4.u32 != t.actor || !Waiting(t)) continue;
    int n = 0;
    for (uint32_t node = Read32(base, self + kVoiceList); node > 0x40000000 && n < 32; node = Read32(base, node), ++n) {
      const uint32_t instance = node - kNodeInInstance;
      if (!Read32(base, instance + kInstanceVoice) || !t.faded.insert(instance).second) continue;
      scrooby::Call(__imp__sub_822DD8F0, ctx, base, instance);
      // (with a partner's conversation still going, its subtitle stays)
      if (!Talking(t.objective)) subtitles::OnTalkSkipped();
      if (Trace()) REXLOG_INFO("Talk: sound {:08X} fades out", instance);
    }
  }
  __imp__sub_8222CD80(ctx, base);
}

// "Usable right now?", asked by a usable thing about itself: every frame (its
// Update 0x82149840: "no" sends away whoever stands near, and the button with
// them) and when somebody comes near (0x82149B84). The answer for villagers
// waiting for another's conversation is no; they notice the player again by
// themselves afterwards. Other askers (sub_821B4618) hear the original.
extern "C" REX_FUNC(sub_8214A030) {
  const uint32_t lr = uint32_t(ctx.lr);
  const uint32_t interactable = ctx.r3.u32;
  __imp__sub_8214A030(ctx, base);
  if ((lr == 0x82149844 || lr == 0x82149B88) && (ctx.r3.u32 & 0xFF) &&
      (talk_skip::OthersMustWait(ctx, base, interactable) || talk_skip::ThingWaits(ctx, base, interactable))) {
    ctx.r3.u64 = 0;
  }
}

// CActionLockController at work: is it a villager talk's lock (or its unlock)?
extern "C" REX_FUNC(sub_822962E0) {
  using namespace talk_skip;
  const uint32_t step = ctx.r3.u32, objective = ctx.r4.u32;
  const bool lock = ctx.r5.u32 & 0xFF;
  if (!lock) {
    g_talk_lock_call = LockOf(objective) != nullptr;
  } else {
    std::erase_if(g_locks, [&](const TalkLock& l) { return l.objective == objective; });  // (its unlock never came)
    const int talker = LastUser();
    if (talker >= 0 && Clock::now() - LastUse() < kUseToLock && SpeaksBeforeUnlock(base, step)) {
      const bool everyone = !g_session && !split_screen::On();
      g_locks.push_back({objective, talker, Clock::now(), {}, everyone});
      g_talk_lock_call = !everyone;
    }
  }
  __imp__sub_822962E0(ctx, base);  // (the list of lockers + the call below)
  g_talk_lock_call = false;
  if (!lock) {
    std::erase_if(g_locks, [&](const TalkLock& l) { return l.objective == objective && l.everyone; });
  }
}

// The lock itself, over the list of controllers.
extern "C" REX_FUNC(sub_822746A0) {
  using namespace talk_skip;
  const uint32_t list = ctx.r3.u32, objective = ctx.r5.u32;
  TalkLock* l = g_talk_lock_call ? LockOf(objective) : nullptr;
  if (!l) {
    __imp__sub_822746A0(ctx, base);
    return;
  }
  const uint32_t begin = Read32(base, list + kListBegin), end = Read32(base, list + kListEnd);
  if (ctx.r4.u32 & 0xFF) {
    const uint32_t at = begin + 4 * uint32_t(l->talker);
    if (at < end) {
      const uint32_t controller = Read32(base, at);
      ++*GuestPtr(base, controller + kLockCounter);
      l->held.push_back(controller);
    }
    REXLOG_INFO("Co-op: P{} talks to a villager: only they are held", l->talker + 1);
    return;
  }
  for (uint32_t controller : l->held) {
    for (uint32_t at = begin; at < end; at += 4) {
      if (Read32(base, at) == controller) --*GuestPtr(base, controller + kLockCounter);
    }
  }
  REXLOG_INFO("Co-op: P{}'s conversation is over after {:.1f} s", l->talker + 1, Seconds(Clock::now() - l->at));
  std::erase_if(g_locks, [&](const TalkLock& o) { return o.objective == objective; });
}

// NOTHING PULLS A TALKER AWAY (split screen + online; rules of 2026-12-23).
// While somebody is in a story talk, a partner can't start what takes everybody
// along or stops the game for all: leaving the level, a movie, a cutscene, a
// minigame, the save totem's question. (The original's lock on everyone made
// all of it impossible.) Such a thing is a script ("objective") that begins
// with a trigger volume or with a usable thing and holds one of the steps
// below: the volume answers "nobody inside", the thing "not usable now" (its
// button goes away). A player still standing in the volume when the talk ends
// starts it then.
namespace talk_skip {
namespace {
enum Pull : int { kNothing = 0, kExit = 1, kScene = 2, kScreen = 3 };
Pull PullOf(uint32_t vt) {
  switch (vt) {
    case 0x8203F2E8:  // CActionBeginChangeLevel
    case 0x8203F36C:  // CActionChangeLevel
      return kExit;
    case 0x8203FBE4:  // CActionPlayMovie
    case 0x8204103C:  // CRequirementPlayCinematic
    case 0x82040D24:  // CRequirementDisplayMiniGameMenu
    case 0x82040F08:  // CRequirementLaunchMiniGame
    case 0x82040CF8:  // CRequirementDisplayGameCompleteScreen
      return kScene;
    case 0x8203F838:  // CActionDisplaySavePrompt
      return kScreen;
    case 0x8203F96C:  // CActionGoToFEScreenFromIngame (house screens): online each player's own
      return g_session ? kNothing : kScreen;
  }
  return kNothing;
}
constexpr uint32_t kInteractionVt = 0x82040E2C;  // CRequirementInteraction: +8 handle of the usable thing

// Asks every step of an objective, the branches of an if / else included.
template <typename F>
void EachStep(uint8_t* base, uint32_t step, F&& f, int depth = 0) {
  for (int n = 0; step >= 0x40000000 && n < 64 && depth < 5 && guest_memory::Readable(step, 0x18); ++n) {
    f(step, Read32(base, step));
    if (Read32(base, step) == kIfElseVt) {
      EachStep(base, Read32(base, step + 0x10), f, depth + 1);
      EachStep(base, Read32(base, step + 0x14), f, depth + 1);
    }
    step = Read32(base, step + 4);
  }
}
bool Holds(uint8_t* base, uint32_t step, uint32_t requirement, int depth = 0) {
  if (step == requirement) return true;
  if (step < 0x40000000 || depth > 6 || !guest_memory::Readable(step, 0x10)) return false;
  const uint32_t vt = Read32(base, step);  // CBooleanAnd / Not / Or: parts at +8, +0xC
  if (vt != 0x820413DC && vt != 0x82041408 && vt != 0x82041434) return false;
  return Holds(base, Read32(base, step + 8), requirement, depth + 1) ||
         Holds(base, Read32(base, step + 0xC), requirement, depth + 1);
}
// What do the scripts that `asks(step, vtable)` finds itself in lead to?
template <typename F>
Pull LeadsTo(uint8_t* base, F&& asks) {
  const uint32_t manager = Read32(base, Read32(base, kGameGlobal) + 68);  // the objectives' manager
  if (manager < 0x40000000 || Read32(base, manager) != 0x8203F10C) return kNothing;
  for (uint32_t list : {16u, 32u}) {
    const uint32_t begin = Read32(base, manager + list), end = Read32(base, manager + list + 4);
    if (!begin || end < begin || end - begin > 4096 || !guest_memory::Readable(begin, end - begin)) continue;
    for (uint32_t at = begin; at < end; at += 4) {
      const uint32_t objective = Read32(base, at);
      if (objective < 0x40000000 || !guest_memory::Readable(objective + 0x10, 4)) continue;
      bool ours = false;
      Pull pull = kNothing;
      bool dig = false, door = false;
      EachStep(base, Read32(base, objective + 0x10), [&](uint32_t step, uint32_t vt) {
        if (pull == kNothing) pull = PullOf(vt);
        if (!ours) ours = asks(step, vt);
        // CActionTeleportActor: everybody to another place of the level, the
        // talker too (2026-12-25). A dig spot's (CActionForceEnterBackpack in
        // the same script) moves its digger only.
        door |= vt == 0x820405C0;
        dig |= vt == 0x8203F8E8;
      });
      if (pull == kNothing && door && !dig) pull = kExit;
      if (ours && pull != kNothing) return pull;
    }
  }
  return kNothing;
}

// Answers for the talk going on (levels rebuild their scripts, so none are kept longer).
std::unordered_map<uint32_t, Pull> g_volumes, g_things;
bool g_told = false;
int TalkerToWaitFor() {
  const int talker = more_players::InPlay() ? StoryTalker() : -1;
  if (talker < 0 && (g_told || !g_volumes.empty() || !g_things.empty())) {
    g_volumes.clear();
    g_things.clear();
    g_told = false;
  }
  return talker;
}

void VolumeWaits(PPCContext& ctx, uint8_t* base, uint32_t requirement) {
  const int talker = TalkerToWaitFor();
  if (talker < 0 || !(ctx.r3.u32 & 0xFF)) return;
  auto it = g_volumes.find(requirement);
  if (it == g_volumes.end()) {
    const Pull pull = LeadsTo(base, [&](uint32_t step, uint32_t) { return Holds(base, step, requirement); });
    it = g_volumes.emplace(requirement, pull).first;
  }
  if (it->second == kNothing) return;
  // (online level exits: net/session_sync.cpp's own, wider rule, with its card)
  if (it->second == kExit && g_session) return;
  ctx.r3.u64 = 0;
  if (g_told) return;
  g_told = true;
  const std::u16string player(1, char16_t(u'1' + talker));
  achievements::ShowNotice(it->second == kExit ? tr(u"Exit on Hold") : tr(u"Story on Hold"),
                           trf(tr(u"Waiting for Player {0} to finish talking."), {player}));
  REXLOG_INFO("Co-op: {} waits: player {} is talking", it->second == kExit ? "level exit" : "a scene", talker + 1);
}
trigger_volume_hooks::Register g_volume_waits(&trigger_volume_hooks::AfterCheckAnswer, &VolumeWaits);
}  // namespace

// Does this trigger volume's script take everybody to another place?
bool VolumeIsADoor(uint8_t* base, uint32_t requirement) {
  return LeadsTo(base, [&](uint32_t step, uint32_t) { return Holds(base, step, requirement); }) == kExit;
}

// A usable thing (its interactable) that must wait for the talk to end.
bool ThingWaits(PPCContext& ctx, uint8_t* base, uint32_t interactable) {
  if (TalkerToWaitFor() < 0) return false;
  auto it = g_things.find(interactable);
  if (it == g_things.end()) {
    const Pull pull = LeadsTo(base, [&](uint32_t step, uint32_t vt) {
      if (vt != kInteractionVt) return false;
      // (the handle resolves to a part inside the interactable, its +0x44)
      const uint32_t part = scrooby::Call(__imp__sub_8214A080, ctx, base, step + 8);
      return part >= interactable && part < interactable + 0x100;
    });
    it = g_things.emplace(interactable, pull).first;
    if (pull != kNothing) REXLOG_INFO("Co-op: usable thing {:08X} waits for the talk", interactable);
  }
  return it->second != kNothing;
}
}  // namespace talk_skip
