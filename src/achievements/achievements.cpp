// =============================================================================
// achievements/achievements.cpp -- see achievements.h
// =============================================================================
#include "achievements.h"

#include <algorithm>
#include <cctype>
#include <atomic>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <ctime>
#include <deque>
#include <filesystem>
#include <vector>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string_view>
#include <unordered_map>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/image_decode.h>
#include <rex/system/util/xdbf_utils.h>
#include <toml++/toml.hpp>

#include "../cheats/cheats.h"
#include "../game_folder.h"
#include "../guest_memory.h"
#include "../ui/marquee.h"
#include "../ui/menu_pictures.h"
#include "../ui/voodoo_card.h"
#include "../ui/level_up_screen.h"
#include "../ui/scrooby.h"
#include "../ui/font_letters.h"
#include "../language/game_text_banks.h"
#include "../language/texts.h"
#include "../net/achievement_sync.h"


extern "C" REX_FUNC(__imp__sub_8226C5E8);  // the game's message bar: add a message (the game's)
extern "C" REX_FUNC(sub_8226C5E8);         // the same through our wrapper (end of file: the game's adds wait for ours)

REXCVAR_DEFINE_BOOL(achievement_popups, true, "CrashMoM",
                    "A notification at the bottom of the screen when an achievement is earned");
REXCVAR_DEFINE_BOOL(achievement_sound, true, "CrashMoM",
                    "The game's reward jingle with the achievement notification");
REXCVAR_DEFINE_BOOL(message_bar_card, true, "CrashMoM",
                    "The game's own bottom messages (voodoo dolls, objectives) in the achievement card's look "
                    "(false = the original wide bar)");

namespace achievements {
namespace {

using Clock = std::chrono::steady_clock;

// ---------------------------------------------------------------------------
// The list (title data, through the SDK) and the record (our file)
// ---------------------------------------------------------------------------

std::mutex g_mutex;              // everything below (game thread, UI thread, console)
std::vector<Info> g_list;        // title data order; .unlocked filled from g_record
std::unordered_map<uint32_t, int64_t> g_record;  // id -> Unix seconds
bool g_record_loaded = false;

// The record's file: next to the saves (it IS progress, like them; test runs
// on a copy of the saves (--user_data_root) keep their own).
std::filesystem::path RecordPath() { return game_folder::SavesFolder() / "achievements.toml"; }
// The SDK's old record (before 2026-10-25): copied once, never written.
std::filesystem::path OldRecordPath() { return game_folder::SavesFolder() / "achievements" / "565507FA.toml"; }

// Windows FILETIME (100 ns since 1601) -> Unix seconds.
int64_t FromFileTime(int64_t ft) { return (ft - 116444736000000000LL) / 10000000LL; }

std::string IsoDate(int64_t unix_seconds) {
  const std::time_t t = std::time_t(unix_seconds);
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &t);
#else
  gmtime_r(&t, &tm);
#endif
  char text[32];
  std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return text;
}

int64_t UnixFromToml(const toml::date_time& dt) {
  std::tm tm{};
  tm.tm_year = dt.date.year - 1900;
  tm.tm_mon = dt.date.month - 1;
  tm.tm_mday = dt.date.day;
  tm.tm_hour = dt.time.hour;
  tm.tm_min = dt.time.minute;
  tm.tm_sec = dt.time.second;
#if defined(_WIN32)
  int64_t t = _mkgmtime(&tm);
#else
  int64_t t = timegm(&tm);
#endif
  if (dt.offset) t -= int64_t(dt.offset->minutes) * 60;
  return t;
}

const Info* FindLocked(uint32_t id) {
  for (const Info& i : g_list) {
    if (i.id == id) return &i;
  }
  return nullptr;
}

// Written whole: temp file + rename (a crash mid-write leaves the old one).
void SaveLocked() {
  std::ostringstream out;
  out << "# Mind over Recomp: the achievements earned in Crash: Mind over Mutant.\n"
         "# One record for the whole game: every save counts, as on the Xbox 360.\n"
         "# Each line: achievement id = when it was earned (UTC). Removing a line locks it again.\n\n"
         "[unlocked]\n";
  std::vector<std::pair<uint32_t, int64_t>> sorted(g_record.begin(), g_record.end());
  std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
  for (const auto& [id, when] : sorted) {
    const Info* info = FindLocked(id);
    out << id << " = " << IsoDate(when);
    if (info) out << "  # " << info->name;
    out << "\n";
  }
  const std::filesystem::path path = RecordPath();
  std::filesystem::path temporary = path;
  temporary += ".tmp";
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  {
    std::ofstream f(temporary, std::ios::binary | std::ios::trunc);
    f << out.str();
    if (!f) {
      REXLOG_WARN("Achievements: can't write {}", temporary.string());
      return;
    }
  }
  std::filesystem::rename(temporary, path, ec);
  if (ec) REXLOG_WARN("Achievements: can't save {} ({})", path.string(), ec.message());
}

// The SDK's old record: [unlocked.<id>] filetime = N.
void ImportOldLocked() {
  const std::filesystem::path old = OldRecordPath();
  std::error_code ec;
  if (!std::filesystem::exists(old, ec)) return;
  try {
    const toml::table t = toml::parse_file(old.string());
    if (const toml::table* unlocked = t["unlocked"].as_table()) {
      for (const auto& [key, value] : *unlocked) {
        const toml::table* entry = value.as_table();
        const auto filetime = entry ? (*entry)["filetime"].value<int64_t>() : std::nullopt;
        const uint32_t id = uint32_t(std::strtoul(std::string(key.str()).c_str(), nullptr, 10));
        if (filetime && id) g_record.emplace(id, FromFileTime(*filetime));
      }
    }
    REXLOG_INFO("Achievements: copied {} earlier unlocks from {} (that file is kept as it is)", g_record.size(),
                old.string());
  } catch (const toml::parse_error& e) {
    REXLOG_WARN("Achievements: can't read the old record {} ({})", old.string(), e.what());
  }
}

void LoadRecordLocked() {
  if (g_record_loaded || game_folder::SavesFolder().empty()) return;
  g_record_loaded = true;
  const std::filesystem::path path = RecordPath();
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    ImportOldLocked();
    SaveLocked();  // from now on ours is the record (even an empty one)
    return;
  }
  try {
    const toml::table t = toml::parse_file(path.string());
    if (const toml::table* unlocked = t["unlocked"].as_table()) {
      for (const auto& [key, value] : *unlocked) {
        const uint32_t id = uint32_t(std::strtoul(std::string(key.str()).c_str(), nullptr, 10));
        int64_t when = 0;
        if (const auto dt = value.value<toml::date_time>()) when = UnixFromToml(*dt);
        else if (const auto n = value.value<int64_t>()) when = *n;
        if (id) g_record.emplace(id, when);
      }
    }
    REXLOG_INFO("Achievements: {} earned (record {})", g_record.size(), path.string());
  } catch (const toml::parse_error& e) {
    // Never overwritten while unreadable: a hand edit gone wrong keeps its
    // data; unlocks this session are kept in memory only.
    REXLOG_WARN("Achievements: can't read {} ({}): unlocks this session won't be saved", path.string(), e.what());
    g_record_loaded = false;
  }
}

// --- The list in the player's language ---------------------------------------
// The title data (XDBF) has the achievements' texts in English, German,
// French, Spanish and Italian only: the 360 wording. For the disc's other
// text languages (Dutch, Danish, Finnish, Norwegian, Swedish, Russian) the
// game's IN-GAME TEXT BANK has the same 48 achievements, as the list the
// other consoles show in their pause menus (findings/51 s.8): a numbered
// title ("08. Can U Dig It?"), an earned line ("You learned how to dig") and
// a to-do line ("Dig to get past the thorns in Wumpa Island"), in every disc
// language. Their wording is close to the 360's, sometimes plainer. Read
// from the player's disc (language/game_text_banks.h): no game text ships
// with the port. Brazilian Portuguese runs the game in English (letter U):
// its list comes from the port's translation of the game's text (texts.h
// GameTranslation), when there is one.

// The title data's language for a text letter (kInvalid = it has none).
rex::system::XLanguage XdbfLanguageOf(char letter) {
  using L = rex::system::XLanguage;
  switch (letter) {
    case 'U': case 'E': return L::kEnglish;
    case 'G': return L::kGerman;
    case 'F': case 'Z': return L::kFrench;   // French (Canada) = the French texts
    case 'S': return L::kSpanish;
    case 'I': return L::kItalian;
    default: return L::kInvalid;
  }
}

// Achievement id -> its in-game bank keys: title, earned line, to-do line.
// Paired by meaning (findings/51 s.8; titles by name, the lines by what
// they ask). The arena minigames have no earned line there: their to-do
// line stands for both. "Happy To See Me" (32) is "Mutant Recycle" there
// (the same "stash a mutant" goal, in the same place of the list).
struct BankKeys { uint32_t title, earned, todo; };
const std::unordered_map<uint32_t, BankKeys>& BankKeysById() {
  static const std::unordered_map<uint32_t, BankKeys> keys = {
      {17, {8924, 5718, 64703}}, {18, {9056, 5850, 64835}}, {21, {8993, 64772, 64772}},
      {23, {8928, 5722, 64707}}, {25, {8867, 5661, 64646}}, {27, {9052, 5846, 64831}},
      {28, {8860, 5654, 64639}}, {29, {8803, 5597, 64582}}, {30, {8992, 5786, 64771}},
      {32, {8868, 5662, 64647}}, {33, {8990, 5784, 64769}}, {35, {9117, 5911, 64896}},
      {36, {8989, 5783, 64768}}, {38, {9057, 5851, 64836}}, {39, {9051, 64830, 64830}},
      {40, {8864, 5658, 64643}}, {41, {9116, 5910, 64895}}, {43, {9124, 5918, 64903}},
      {44, {8802, 5596, 64581}}, {45, {8866, 5660, 64645}}, {46, {8988, 5782, 64767}},
      {47, {8862, 5656, 64641}}, {48, {8930, 5724, 64709}}, {49, {8799, 5593, 64578}},
      {50, {8796, 5590, 64575}}, {51, {8923, 5717, 64702}}, {52, {9179, 5973, 64958}},
      {53, {8995, 64774, 64774}}, {54, {8991, 5785, 64770}}, {59, {9121, 5915, 64900}},
      {60, {8798, 5592, 64577}}, {61, {8994, 64773, 64773}}, {62, {8861, 5655, 64640}},
      {63, {8996, 64775, 64775}}, {64, {8797, 5591, 64576}}, {65, {9115, 5909, 64894}},
      {66, {9119, 5913, 64898}}, {68, {8804, 5598, 64583}}, {69, {9060, 5854, 64839}},
      {70, {9054, 5848, 64833}}, {71, {8863, 5657, 64642}}, {72, {9055, 5849, 64834}},
      {73, {8859, 5653, 64638}}, {74, {9058, 5852, 64837}}, {75, {8801, 5595, 64580}},
      {76, {8865, 5659, 64644}}, {77, {9053, 5847, 64832}}, {78, {8800, 5594, 64579}},
  };
  return keys;
}

std::string Utf8Of(std::u16string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    uint32_t c = s[i];
    if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size()) c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00);
    if (c < 0x80) out += char(c);
    else if (c < 0x800) { out += char(0xC0 | c >> 6); out += char(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) { out += char(0xE0 | c >> 12); out += char(0x80 | (c >> 6 & 0x3F)); out += char(0x80 | (c & 0x3F)); }
    else { out += char(0xF0 | c >> 18); out += char(0x80 | (c >> 12 & 0x3F)); out += char(0x80 | (c >> 6 & 0x3F)); out += char(0x80 | (c & 0x3F)); }
  }
  return out;
}

// A bank line without the list's "NN. " number and the trailing new line
// one title has in the title data.
std::string CleanTitle(std::u16string_view s) {
  if (s.size() > 4 && s[0] >= u'0' && s[0] <= u'9' && s[1] >= u'0' && s[1] <= u'9' && s[2] == u'.' && s[3] == u' ') {
    s.remove_prefix(4);
  }
  return Utf8Of(s);
}
std::string Trimmed(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
  return s;
}

// The list from the title data (the SDK reads it at start-up), then its
// texts in the running text language.
void LoadListLocked() {
  if (!g_list.empty()) return;
  rex::system::KernelState* ks = rex::system::kernel_state();
  if (!ks) return;
  for (const rex::system::AchievementInfo& a : ks->achievements().ListAchievements()) {
    Info i;
    i.id = a.id;
    i.name = Trimmed(a.label);
    i.description = a.description;
    i.locked_description = a.unachieved_description;
    i.gamerscore = a.gamerscore;
    i.image_id = a.image_id;
    g_list.push_back(std::move(i));
  }
  if (g_list.empty()) return;
  const char letter = game_text_banks::RunningLetter();
  // A translation of the game's own text (Brazilian Portuguese runs as U)
  // has the in-game list too: the bank route then, not the title data's English.
  const rex::system::XLanguage xdbf_language =
      texts::GameTranslation().empty() ? XdbfLanguageOf(letter) : rex::system::XLanguage::kInvalid;
  int translated = 0;
  if (xdbf_language != rex::system::XLanguage::kInvalid) {
    // The title data's own words (the SDK read English).
    const auto db = ks->title_xdbf();
    if (db.is_valid() && db.GetExistingLanguage(xdbf_language) == xdbf_language) {
      for (const auto& entry : db.GetAchievements()) {
        for (Info& i : g_list) {
          if (i.id != uint32_t(entry.id)) continue;
          const std::string name = Trimmed(db.GetStringTableEntry(xdbf_language, entry.label_id));
          if (name.empty()) break;
          i.name = name;
          i.description = db.GetStringTableEntry(xdbf_language, entry.description_id);
          i.locked_description = db.GetStringTableEntry(xdbf_language, entry.unachieved_id);
          ++translated;
          break;
        }
      }
    }
  } else {
    // The in-game bank's list.
    for (Info& i : g_list) {
      const auto keys = BankKeysById().find(i.id);
      if (keys == BankKeysById().end()) continue;
      const std::u16string title = game_text_banks::InGame(keys->second.title);
      const std::u16string earned = game_text_banks::InGame(keys->second.earned);
      const std::u16string todo = game_text_banks::InGame(keys->second.todo);
      if (title.empty() || earned.empty() || todo.empty()) continue;  // keep English
      i.name = CleanTitle(title);
      i.description = Utf8Of(earned);
      i.locked_description = Utf8Of(todo);
      ++translated;
    }
  }
  REXLOG_INFO("Achievements: texts in language '{}' for {} of {} ({})", letter, translated, g_list.size(),
              xdbf_language != rex::system::XLanguage::kInvalid ? "title data" : "the game's in-game list");
  {
    int score = 0;
    for (const Info& i : g_list) score += int(i.gamerscore);
    REXLOG_INFO("Achievements: {} in the title data, {} gamerscore in all", g_list.size(), score);
  }
}

void EnsureLocked() {
  LoadListLocked();
  LoadRecordLocked();
}

// ---------------------------------------------------------------------------
// THE NOTIFICATION = THE GAME'S OWN MESSAGE BAR (2026-10-25, findings/51 s.4)
// ---------------------------------------------------------------------------
// The game has a pop-up at the bottom of the screen: InGame_MessageBar
// (glass 600 x 180, a title, a message, a counter "2/5"), a queue of
// messages the level scripts add (voodoo doll pick-ups, objectives,
// "concept art unlocked"). An earned achievement becomes one more message
// in that queue, so it is drawn by the game (in photos, under the port's
// ImGui windows), slides like the game's own, waits its turn behind them
// and through cutscenes (the bar's own rules).
// The bar: an object inside the front end at +1428 (vtable 0x8203B128):
//   +4    bit 0x80 = set up (in play; adds are ignored otherwise)
//   +8    the queue: up to 5 entries of 20 bytes, its end pointer at +108;
//         entry +0 f32 seconds, +4 title key, +8 message key, +12 counter
//         value, +16 counter max
//   +128  its page, +132 title text, +136 message text, +140 counter text
//   add   sub_8226C5E8 (r3 bar, r5 flag byte, r6 message key, r7 title key,
//         r8 / r9 counter, f1 seconds): queues, shows the page, starts the
//         slide, plays FE_SFX "back"
//   Update sub_8226C2F8: every frame while a message is up, its title and
//         message from their KEYS (sub_82371C58: text from the bank by key;
//         title key 0 = no title), the counter shown when value >= 0 and
//         max > 0, the time counted down; then the next, or slide away.
// Ours: title key 1, message key 0, counter value -1 (hidden) and max =
// kMarker | id: that's how an entry is known to be ours. While ours is up it
// LOOKS LIKE THE PORT'S ACHIEVEMENT CARD, not the bar: the bar's page has
// our card's elements (options_page.cpp: AchPopGlass, AchBarIcon / Ring,
// AchPopTitle / Name), shown instead of the bar's own glass and texts
// (hidden every frame: the bar's Update shows them again each frame); the
// bar's by-key text calls on its title and message are skipped
// (sub_82371C58 wrapped below). The add's own "back" sound is muted for
// ours: the jingle plays when ours comes up.
constexpr uint32_t kGameGlobal = 0x8259B190;  // the game (front end at +52)
constexpr uint32_t kMessageBar = 1428;        // front end: the message bar object
constexpr uint32_t kBarFlags = 4, kBarQueue = 8, kBarQueueEnd = 108;
constexpr uint32_t kBarPage = 128, kBarTitle = 132, kBarMessage = 136, kBarCounter = 140;
constexpr uint32_t kEntrySize = 20, kEntryCounterMax = 16, kBarCapacity = 5;
constexpr uint32_t kMarker = 0xAC4E0000, kMarkerMask = 0xFFFF0000;
// LONGER MESSAGES (2026-12-14, a player's request: a voodoo doll's message
// went by before some people could read it): every message on the bar stays
// kExtraSeconds longer, the game's own (their time, f1 of the add, gets it in
// the wrapper at the end of this file) and the port's cards (kSeconds, was 4).
constexpr double kExtraSeconds = 2.0;
constexpr double kSeconds = 4.0 + kExtraSeconds;

// FIRST COME, FIRST SERVED (2026-12-15): every message waiting for the bar
// (an earned achievement, a notice of ours, a held game message) gets a
// number when it starts waiting; the idle bar takes the lowest. (Before, the
// game's held messages always went first: a level-up asked before three
// voodoo dolls came after them.)
std::atomic<uint64_t> g_arrival{0};
uint64_t NextArrival() { return ++g_arrival; }
struct Waiting {
  uint32_t id = 0;
  uint64_t arrival = 0;
};
std::deque<Waiting> g_waiting;     // earned, not yet in the bar's queue
// NOTICES (ShowNotice): the port's own messages on the same card. They ride
// the bar as id kNoticeId (no achievement has it: ids are 17-78); the words of
// the one up are g_notice_up, the rest wait in g_notices.
constexpr uint32_t kNoticeId = 0xFFFE;
struct Notice {
  std::u16string heading, line;
  uint32_t picture = 0;    // an achievement whose picture the card shows (0 = none: test cards)
  bool game_look = false;  // the bar's OWN wide look (glass, title, message, counter) instead of our card
  std::u16string counter;  // the counter's text ("2/5"), empty = hidden (game look; our card too since 2026-12-11)
  // Sounds of its own (FE_SFX cues, comma-separated), played even with
  // achievement_sound off; "" = the achievement jingle (g_cue). Plain notices
  // (exit on hold, cheats on, HUD hidden...) use the game's own message-bar
  // sound "back": the jingle was a reward sound and annoying on a card that
  // only says "wait" (2026-11-28 playtest: keep it for achievements).
  std::string cue;
  bool level_up = false;   // a level-up card (ShowLevelUp): a newer one replaces it while it waits
  int frame = -1;          // the card picture's FRAME itself (Crash's portrait on a level-up), -1 = by `picture`
  int portrait = -1;       // a mutant's portrait: frame of AchBarPortrait (options_page.h), -1 = none
  uint32_t model = 0;      // a character drawn on the card instead (voodoo_card ShowCharacter), 0 = none
  uint32_t model_object = 0;  // its CCharacterObject
  float model_height = 0;  // its height in world units
  uint64_t arrival = 0;    // its place in the line (NextArrival)
};
// FE_SFX "back" = what the game's bar plays itself when one of ITS messages
// arrives (add sub_8226C5E8, findings/51): the plain notices sound the same.
constexpr const char* kNoticeCue = "back";
std::deque<Notice> g_notices;  // asked for, not yet in the bar's queue
// THE GAME'S MESSAGES WAIT FOR OURS (2026-12-13, a playtest: a level-up card
// turned into a game message and back, its sound played twice). The game's
// add (sub_8226C5E8) with a non-zero flag byte r5 puts its message at the
// FRONT of the queue (the others shifted back, 0x8226C630..): in front of a
// card of ours that was already up = a swap without animation; when it was
// done, our entry was first again = shown again, its sound again. Without the
// flag it goes behind ours and swaps in statically when ours ends. So while
// an entry of ours is in the queue the game's adds are HELD here (game
// thread only) and made once the bar is idle, in order, at the back: each
// then slides in as the game's own.
struct HeldGameMessage {
  uint32_t front = 0, message = 0, title = 0, value = 0, max = 0;
  double seconds = 0;
  uint64_t arrival = 0;  // its place in the line (NextArrival)
};
std::vector<HeldGameMessage> g_held;
Notice g_notice_up;            // the one the bar shows (or showed last)
uint32_t g_showing_id = 0;          // the achievement the bar shows now (0 = none)
std::atomic<double> g_test_bar_seconds{0};  // console "achievement bar <s>"
// Console "achievement game <title key> <message key> <value> <max> [s]": a
// message of the game's own with real text-bank keys (a doll pick-up =
// "achievement game 8802 17129 1 13"). Picked up by the next front-end frame.
struct TestGameMessage {
  uint32_t title = 0, message = 0, value = 0, max = 0;
  double seconds = 0;
};
std::mutex g_test_game_mutex;
std::deque<TestGameMessage> g_test_game;
// Our card's elements on the bar's page (found once per page), and the
// bar's own glass (hidden while ours shows).
struct Card {
  uint32_t glass = 0, icon = 0, ring = 0, title = 0, name = 0, count = 0;
  uint32_t portrait = 0;  // AchBarPortrait: a mutant's portrait, in the icon's box (level-ups)
  uint32_t disc = 0;      // AchBarDisc: the pocket display's disc behind a level-up's face
};
// GAME MESSAGES ON THE CARD (message_bar_card, 2026-11-08): the bar's own
// messages (a voodoo doll picked up, a mission done) shown on the same card
// instead of the wide bar. g_showing_id = kGameMessageId while one is up; its
// queue entry (keys + counter) is remembered to see the next one come.
constexpr uint32_t kGameMessageId = 0xFFFD;
struct GameMessage {
  uint32_t title_key = 0, message_key = 0, value = 0, max = 0;
  bool operator==(const GameMessage&) const = default;
};
GameMessage g_game_up;
// THE VOODOO DOLL MISSIONS: the bar's title for a doll picked up is its
// optional mission's name (text bank "ingame", keys 8796-8802 = "01. No
// Place Like Wumpa" .. "07. Crash Grab"), the message "Optional mission
// partially complete" (17129), the counter dolls found / all. The 7 missions
// = the 7 doll templates (default.rcf "Collectables:c_voodoo<Kind>"), in
// mission order: Wumpa Island, Ratcicle Kingdom, Evil School, Wasteland,
// Junkyard, Mount Grimly, Crash dolls.
constexpr uint32_t kFirstDollMission = 8796, kDollMissions = 7;
constexpr uint32_t kMissionPartlyDone = 17129;
// -1 = not a doll; else 0..6 in the order above.
int DollOf(const GameMessage& m) {
  if (m.message_key != kMissionPartlyDone) return -1;
  if (m.title_key < kFirstDollMission || m.title_key >= kFirstDollMission + kDollMissions) return -1;
  return int(m.title_key - kFirstDollMission);
}
uint32_t g_icon_page = 0, g_bar_glass = 0;
Card g_card;

uint32_t Read32(const uint8_t* base, uint32_t a) {
  const uint8_t* p = GuestPtr(base, a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

// UTF-8 (the title data) -> UTF-16 (the game's texts).
std::u16string Utf16(std::string_view s) {
  std::u16string out;
  for (size_t i = 0; i < s.size();) {
    const uint8_t c = uint8_t(s[i]);
    uint32_t cp = c;
    int extra = 0;
    if (c >= 0xF0) cp = c & 0x07, extra = 3;
    else if (c >= 0xE0) cp = c & 0x0F, extra = 2;
    else if (c >= 0xC0) cp = c & 0x1F, extra = 1;
    ++i;
    for (int k = 0; k < extra && i < s.size(); ++k, ++i) cp = (cp << 6) | (uint8_t(s[i]) & 0x3F);
    if (cp < 0x10000) out.push_back(char16_t(cp));
  }
  return out;
}

uint32_t Bar(const uint8_t* base) {
  const uint32_t game = Read32(base, kGameGlobal);
  const uint32_t fe = game ? Read32(base, game + 52) : 0;
  return fe ? fe + kMessageBar : 0;
}

// The achievement of the bar's current message, 0 = none / not ours.
uint32_t OursUp(const uint8_t* base, uint32_t bar) {
  if (!bar || Read32(base, bar + kBarQueueEnd) == bar + kBarQueue) return 0;
  const uint32_t marker = Read32(base, bar + kBarQueue + kEntryCounterMax);
  return (marker & kMarkerMask) == kMarker ? marker & ~kMarkerMask : 0;
}

// The jingle: a cue of the menus' sound bank FE_SFX (loaded in menus and
// every level). Candidates (findings/51 s.4): objective1 stinger_reward,
// objective3 free_life, objective4 upgrade_reveal + voodoo_doll_reveal_02,
// objective5 stinger_unlock, multiplier mojo_collect_timer_01.
// Console "achievement cue <name>" tries another for the session.
// Picked by ear 2026-10-25 (an unmuted demo of the four): objective1.
std::string g_cue = "objective1";

// The card's second line: its width box and scale (FrontEndFrame places it
// with these; the queue asks too, for how long the card must stay). A long
// line gets smaller down to 0.75, then scrolls (ui/marquee.h).
struct NameLayout {
  float x, room, scale, width;  // width = drawn width at `scale`
};
// `cut` = units kept free on the right (a game message's counter).
NameLayout LayoutName(const std::u16string& name, bool has_picture, float cut = 0) {
  NameLayout l;
  l.x = has_picture ? 214.0f : 160.0f;  // a notice has no picture: its words start there
  l.room = (has_picture ? 268.0f : 320.0f) - cut;
  const float w = scrooby::TextWidth(name, 1.0f);
  constexpr float kMinNameScale = 0.75f;  // (was 0.6: too small on the card; longer lines scroll)
  l.scale = w * 0.9f > l.room && w > 0 ? std::max(kMinNameScale, l.room / w) : 0.9f;
  l.width = w * l.scale;
  return l;
}

}  // namespace

std::vector<Info> List() {
  std::lock_guard lock(g_mutex);
  EnsureLocked();
  std::vector<Info> out = g_list;
  for (Info& i : out) {
    const auto it = g_record.find(i.id);
    i.unlocked = it != g_record.end();
    i.unlocked_at = i.unlocked ? it->second : 0;
  }
  return out;
}

void Count(int* earned, int* total, int* score, int* max_score) {
  int e = 0, t = 0, s = 0, m = 0;
  for (const Info& i : List()) {
    ++t;
    m += int(i.gamerscore);
    if (i.unlocked) {
      ++e;
      s += int(i.gamerscore);
    }
  }
  if (earned) *earned = e;
  if (total) *total = t;
  if (score) *score = s;
  if (max_score) *max_score = m;
}

namespace {
void QueueNotice(Notice n) {
  std::lock_guard lock(g_mutex);
  // A LEVEL-UP while another still waits (the cheat "max level": one a
  // frame): the waiting card shows the newest instead of a row of cards.
  if (n.level_up) {
    for (Notice& w : g_notices) {
      if (!w.level_up) continue;
      const uint64_t place = w.arrival;  // (the newest card keeps the old one's place in the line)
      w = std::move(n);
      w.arrival = place;
      return;
    }
  }
  // The same words already waiting (a key pressed twice): once is enough.
  for (const Notice& w : g_notices) {
    if (w.heading == n.heading && w.line == n.line && w.game_look == n.game_look) return;
  }
  REXLOG_INFO("Achievements: notice queued for the game's bar: \"{}\"",
              std::string(n.heading.begin(), n.heading.end()));
  n.arrival = NextArrival();
  g_notices.push_back(std::move(n));
}
// The card's picture for a bar entry of ours (-1 = none).
int PictureFrame(uint32_t id) {
  if (id == kNoticeId) {
    if (g_notice_up.portrait >= 0) return g_notice_up.portrait;  // (a frame of AchBarPortrait)
    if (g_notice_up.frame >= 0) return g_notice_up.frame;
    return g_notice_up.picture ? SpriteFrame(g_notice_up.picture) : -1;
  }
  return SpriteFrame(id);
}
}  // namespace

void ShowNotice(std::u16string heading, std::u16string line) {
  Notice n;
  n.heading = std::move(heading), n.line = std::move(line);
  n.cue = kNoticeCue;
  QueueNotice(std::move(n));
}

void ShowLevelUp(std::u16string heading, std::u16string line, std::u16string counter, uint32_t picture,
                 int frame, int portrait, uint32_t model, uint32_t model_object, float model_height) {
  Notice n;
  n.heading = std::move(heading), n.line = std::move(line), n.counter = std::move(counter);
  n.picture = picture;
  n.frame = frame;
  n.portrait = portrait;
  n.model = model;
  n.model_object = model_object;
  n.model_height = model_height;
  // The level-up screen's own sounds (2026-12-11, a playtest: "sounds nothing
  // like the original"): its opening step plays three FE_SFX cues at once,
  // "back" (lr 0x820E61E0), "arm_wipe" (0x820E6204) and "objective2" (the
  // reward sting, 0x820E6228), heard by logging the front end's sound player
  // sub_82261800 with the screen up. (Was "objective4" = upgrade_reveal, a
  // guess from the cue names.)
  n.cue = "back,arm_wipe,objective2";
  n.level_up = true;
  QueueNotice(std::move(n));
}

bool LevelUpModelWanted(uint32_t model) {
  std::lock_guard lock(g_mutex);
  if (g_showing_id == kNoticeId && g_notice_up.model == model) return true;
  for (const Notice& n : g_notices) {
    if (n.model == model) return true;
  }
  return false;
}

uint32_t AchievementWithDescription(std::string_view words) {
  auto lower = [](std::string_view t) {
    std::string out(t);
    for (char& c : out) c = char(std::tolower(uint8_t(c)));
    return out;
  };
  const std::string want = lower(words);
  for (const Info& i : List()) {
    if (lower(i.description).find(want) != std::string::npos) return i.id;
  }
  return 0;
}

void ShowTestCard(bool long_name) {
  // A real achievement's picture (the first in the list), a made-up name:
  // nothing is earned or recorded.
  Notice n;
  n.heading = u"Achievement Unlocked";
  n.line = long_name ? u"A Fake Achievement With A Very Long Name That Has To Scroll Across The Card"
                     : u"Fake Achievement";
  {
    std::lock_guard lock(g_mutex);
    EnsureLocked();
    if (!g_list.empty()) n.picture = g_list.front().id;
  }
  QueueNotice(std::move(n));
}

void ShowTestGameMessage() {
  // The bar as the game uses it for a voodoo doll or an objective: its wide
  // glass, a title, a message, a counter.
  Notice n;
  n.game_look = true;
  n.heading = u"Test Message";
  n.line = u"Shown in the game's own message bar, like a voodoo doll";
  n.counter = u"2/5";
  QueueNotice(std::move(n));
}

void DropWaitingNotices() {
  std::lock_guard lock(g_mutex);
  if (!g_notices.empty()) REXLOG_INFO("Achievements: {} waiting notice(s) dropped", g_notices.size());
  g_notices.clear();
}

void DropWaitingNotice(std::u16string_view heading) {
  std::lock_guard lock(g_mutex);
  std::erase_if(g_notices, [&](const Notice& n) { return n.heading == heading; });
}

bool Unlock(uint32_t id, const char* why) {
  std::lock_guard lock(g_mutex);
  EnsureLocked();
  const Info* info = FindLocked(id);
  if (!info) {
    REXLOG_WARN("Achievements: unknown achievement {} ({})", id, why);
    return false;
  }
  if (g_record.count(id)) {
    REXLOG_INFO("Achievements: \"{}\" ({}) already earned ({})", info->name, id, why);
    return true;
  }
  g_record.emplace(id, int64_t(std::time(nullptr)));
  if (g_record_loaded) SaveLocked();
  if (REXCVAR_GET(achievement_popups)) g_waiting.push_back({id, NextArrival()});
  REXLOG_INFO("Achievements: EARNED \"{}\" ({}, {}G) ({}); {} of {}", info->name, id, info->gamerscore, why,
              g_record.size(), g_list.size());
  return true;
}

// The card's words. Line 1: the heading, small; line 2: the name, smaller
// when it's long. Both scaled around their box's centre: the box moves so the
// LEFT edge stays (canvas units, the card is x 147-493, y 20-87). Without a
// picture the words start where the picture would be (x 160). A counter
// ("1/13", game messages) goes on the right and the name makes room for it;
// no heading = the name alone, in the card's middle.
static void CardTexts(PPCContext& ctx, uint8_t* base, const std::u16string& heading, const std::u16string& name,
               bool has_picture, const std::u16string& counter) {
  constexpr float kCountScale = 0.75f;
  const float count_w = counter.empty() ? 0 : scrooby::TextWidth(counter, kCountScale) + 10;
  const NameLayout l = LayoutName(name, has_picture, count_w);
  const float kTextX = l.x, kTextW = l.room;
  auto place = [&](uint32_t t, float top, float scale) {
    const float box_x = kTextX - (1 - scale) * kTextW / 2;
    const float centre = top - scale * 18;  // lines hang from the top of a 36-unit box
    scrooby::SetBox(base, t, box_x, centre - 18, kTextW, 36);
    scrooby::SetScale(ctx, base, t, scale);
  };
  scrooby::SetText(ctx, base, g_card.title, heading);
  place(g_card.title, 81, 0.6f);
  // ONE LINE, centred in the glass under the title (2026-12-13, a playtest:
  // a long line shrank to 0.6, small, with empty glass under it; two rows
  // were tried and dropped): a long name gets smaller only down to
  // kMinNameScale, then SCROLLS inside the card (ui/marquee.h); its middle
  // stays at kNameCentre whatever its size (with a heading; a notice without
  // one keeps the old place).
  // (kMinNameScale lives in LayoutName: the queue's time for a scrolling
  // line is measured there too.)
  constexpr float kNameCentre = 44.0f;
  scrooby::SetText(ctx, base, g_card.name, name);
  place(g_card.name, heading.empty() ? 53.5f + l.scale * 18 : kNameCentre + l.scale * 18, l.scale);
  marquee::Fit(g_card.name, l.width, l.room);
  if (g_card.count) {
    // Right-aligned in a box ending 11 units inside the card's right edge;
    // scaled around the box's centre, so the box moves right by what the
    // scale takes off.
    constexpr float kRight = 147 + 346 - 11, kW = 80;
    const float box_x = kRight - kW + (1 - kCountScale) * kW / 2;
    scrooby::SetText(ctx, base, g_card.count, counter);
    // (its middle level with the name's: kNameCentre; 53.5 without a heading)
    scrooby::SetBox(base, g_card.count, box_x, (heading.empty() ? 53.5f : kNameCentre) - 18, kW, 36);
    scrooby::SetScale(ctx, base, g_card.count, kCountScale);
  }
}

// What the bar shows this frame, for the subtitles (BarOnScreen): written by
// FrontEndFrame (game main thread), read by the subtitles' drawing (UI thread).
// With the time of that frame: when the front end stops updating (a Bink
// movie plays, a load), the last answer goes stale and counts as nothing.
namespace {
std::atomic<int> g_bar_on_screen{0};
std::atomic<int64_t> g_bar_seen_ms{0};
int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
}  // namespace

void FrontEndFrame(PPCContext& ctx, uint8_t* base) {
  level_up_screen::Tick(ctx, base);  // the level-up models on (or waiting for) the card
  g_bar_seen_ms.store(NowMs(), std::memory_order_relaxed);
  const uint32_t bar = Bar(base);
  if (!bar) {
    g_bar_on_screen.store(int(BarLook::kNone), std::memory_order_relaxed);
    return;
  }
  auto add = [&](uint32_t r6, uint32_t r7, uint32_t r8, uint32_t r9, double seconds) {
    const PPCContext saved = ctx;
    ctx.r3.u64 = bar;
    ctx.r5.u64 = 0;
    ctx.r6.u64 = r6;
    ctx.r7.u64 = r7;
    ctx.r8.u64 = r8;
    ctx.r9.u64 = r9;
    ctx.f1.f64 = seconds;
    __imp__sub_8226C5E8(ctx, base);
    ctx = saved;
  };
  // Console "achievement bar <s>": a test message of the game's kind (no
  // words, counter 2/5).
  if (const double seconds = g_test_bar_seconds.exchange(0); seconds > 0) {
    add(Read32(base, 0x825A58E8), 0, 2, 5, seconds);
    REXLOG_INFO("Achievements: test message added to the game's bar ({} s)", seconds);
  }
  {
    std::lock_guard lock(g_test_game_mutex);
    while (!g_test_game.empty()) {
      const TestGameMessage t = g_test_game.front();
      g_test_game.pop_front();
      // Through the GAME'S route (the wrapper, HoldGameMessage), asking for
      // the front as the game's interrupting messages do: a test of the hold.
      {
        const PPCContext saved = ctx;
        ctx.r3.u64 = bar;
        ctx.r5.u64 = 1;
        ctx.r6.u64 = t.message;
        ctx.r7.u64 = t.title;
        ctx.r8.u64 = t.value;
        ctx.r9.u64 = t.max;
        ctx.f1.f64 = t.seconds;
        sub_8226C5E8(ctx, base);
        ctx = saved;
      }
      REXLOG_INFO("Achievements: game message {} / {} ({}/{}) added to the bar ({} s)", t.title, t.message,
                  int32_t(t.value), int32_t(t.max), t.seconds);
    }
  }
  // 1. An earned one joins the bar's queue once the bar is set up (in play)
  //    AND IDLE: queue empty and the page gone (its slide-away finished).
  //    WHY: the bar goes from one queued message to the next WITHOUT any
  //    animation (the old one vanishes, the next pops in) and only slides
  //    away after the last. Added while a game message (a voodoo doll pick-up)
  //    was up, ours swapped in statically. Waiting for an idle bar gives the
  //    game's message its slide-away and ours its own slide-in.
  //    Notices first (they say something about what happens next).
  const uint32_t idle_page = Read32(base, bar + kBarPage);
  const bool bar_idle = (*GuestPtr(base, bar + kBarFlags) & 0x80) &&
                      Read32(base, bar + kBarQueueEnd) == bar + kBarQueue &&
                      !(idle_page && scrooby::Visible(base, idle_page));
  // 0. The game's messages held while ours was in the queue (g_held) come
  //    first, once the bar is idle (and ours wait a frame more).
  bool flushed = false;
  if (!(*GuestPtr(base, bar + kBarFlags) & 0x80)) {
    g_held.clear();  // (out of play: the game's add would ignore them too)
  } else if (bar_idle && !g_held.empty() && [&] {
               // (only when it came before every message of ours still waiting)
               std::lock_guard lock(g_mutex);
               const uint64_t mine = g_held.front().arrival;
               const bool notice_first = !g_notices.empty() && g_notices.front().arrival < mine;
               const bool earned_first = !g_waiting.empty() && g_waiting.front().arrival < mine;
               return !notice_first && !earned_first;
             }()) {
    // ONE at a time (2026-12-15): two added together would swap statically
    // too (the bar goes from one queued message to the next without an
    // animation); the next held one waits for this one's slide-away.
    const HeldGameMessage h = g_held.front();
    g_held.erase(g_held.begin());
    add(h.message, h.title, h.value, h.max, h.seconds);
    REXLOG_INFO("Achievements: the game's held message {} / {} added to the bar ({} still waiting)", h.title,
                h.message, g_held.size());
    flushed = true;  // (the bar isn't idle any more: ours wait)
  }
  uint32_t next = 0;
  {
    std::lock_guard lock(g_mutex);
    if (!REXCVAR_GET(achievement_popups)) g_waiting.clear();
    const uint32_t queued = (Read32(base, bar + kBarQueueEnd) - (bar + kBarQueue)) / kEntrySize;
    // One notice in the bar's queue at a time: its words live in g_notice_up
    // until it shows (a second would overwrite them).
    bool notice_queued = false;
    for (uint32_t q = 0; q < queued; ++q) {
      if (Read32(base, bar + kBarQueue + q * kEntrySize + kEntryCounterMax) == (kMarker | kNoticeId)) {
        notice_queued = true;
      }
    }
    // (ours: the older of the two kinds first, and only before every held game message)
    const uint64_t held_first = g_held.empty() ? UINT64_MAX : g_held.front().arrival;
    const uint64_t notice_at = g_notices.empty() ? UINT64_MAX : g_notices.front().arrival;
    const uint64_t earned_at = g_waiting.empty() ? UINT64_MAX : g_waiting.front().arrival;
    if (bar_idle && !flushed && queued < kBarCapacity && !g_notices.empty() && !notice_queued &&
        g_showing_id != kNoticeId && notice_at < held_first && notice_at < earned_at) {
      next = kNoticeId;
      g_notice_up = std::move(g_notices.front());
      g_notices.pop_front();
    } else if (bar_idle && !flushed && !g_waiting.empty() && queued < kBarCapacity && earned_at < held_first) {
      next = g_waiting.front().id;
      g_waiting.pop_front();
    }
  }
  if (next) {
    // Long enough for a long name to scroll to its end once (ui/marquee.h).
    std::u16string name;
    {
      std::lock_guard lock(g_mutex);
      if (next == kNoticeId) {
        name = g_notice_up.line;
      } else if (const Info* info = FindLocked(next)) {
        name = Utf16(info->name);
      }
    }
    const NameLayout l = LayoutName(name, PictureFrame(next) >= 0);
    const double seconds = std::max(kSeconds, marquee::OnePassSeconds(l.width, l.room) + 0.5);
    // The add's "back" sound: muted for our card (the jingle comes when it
    // shows); kept for a message in the game's own look, as the game's own.
    const bool game_look = next == kNoticeId && g_notice_up.game_look;
    scrooby::SetSoundsMuted(!game_look);
    add(0, 1, 0xFFFFFFFFu, kMarker | next, seconds);
    scrooby::SetSoundsMuted(false);
    REXLOG_INFO("Achievements: {} queued in the game's message bar", next);
  }
  // 2. Ours up: OUR CARD on the bar's page (options_page.cpp: AchPopGlass,
  //    AchBarIcon / Ring, AchPopTitle / Name) instead of the bar's own wide
  //    glass and texts; its words and picture once per achievement; the
  //    jingle.
  const uint32_t page = Read32(base, bar + kBarPage);
  if (page != g_icon_page) {
    g_icon_page = page;
    auto pic = [&](const char* n) { return page ? scrooby::FindPicture(ctx, base, page, n) : 0u; };
    auto text = [&](const char* n) { return page ? scrooby::FindTextElement(ctx, base, page, n) : 0u; };
    g_card = {pic("AchPopGlass"), pic("AchBarIcon"), pic("AchBarRing"),
              text("AchPopTitle"), text("AchPopName"),  text("AchPopCount"), pic("AchBarPortrait"),
              pic("AchBarDisc")};
    g_bar_glass = pic("Glass");
  }
  const uint32_t id = OursUp(base, bar);
  const bool page_shown = page && scrooby::Visible(base, page);
  const bool game_look = id == kNoticeId && g_notice_up.game_look;
  if (id && page_shown && game_look) {
    // A message of ours in the bar's own look: the bar's own title and
    // message texts with our words (its by-key setter is skipped while ours
    // is up, sub_82371C58 below), its counter by hand every frame.
    if (id != g_showing_id) {
      g_showing_id = id;
      scrooby::SetText(ctx, base, Read32(base, bar + kBarTitle), g_notice_up.heading);
      scrooby::SetText(ctx, base, Read32(base, bar + kBarMessage), g_notice_up.line);
      scrooby::SetText(ctx, base, Read32(base, bar + kBarCounter), g_notice_up.counter);
      REXLOG_INFO("Achievements: the bar shows a message in its own look");
    }
  } else if (id && page_shown) {
    if (id != g_showing_id) {
      g_showing_id = id;
      std::u16string heading = tr(u"Achievement Unlocked"), name;
      {
        std::lock_guard lock(g_mutex);
        if (id == kNoticeId) {
          heading = g_notice_up.heading;
          name = g_notice_up.line;
        } else if (const Info* info = FindLocked(id)) {
          name = Utf16(info->name);
        }
      }
      std::u16string counter;
      std::string own_cue;
      if (id == kNoticeId) {
        std::lock_guard lock(g_mutex);
        counter = g_notice_up.counter;
        own_cue = g_notice_up.cue;
      }
      CardTexts(ctx, base, heading, name, PictureFrame(id) >= 0, counter);
      const int frame = PictureFrame(id);
      bool portrait = false;
      if (id == kNoticeId) {
        std::lock_guard lock(g_mutex);
        portrait = g_notice_up.portrait >= 0;
      }
      const uint32_t shows = portrait ? g_card.portrait : g_card.icon;
      if (shows && frame >= 0) scrooby::SetFrame(ctx, base, shows, uint32_t(frame));
      // A LEVEL-UP'S CHARACTER (ui/level_up_screen.h): drawn standing on the
      // card in the icon's place, like a voodoo doll (its picture is the
      // fallback if it can't be).
      uint32_t model = 0, model_object = 0;
      float model_height = 0;
      if (id == kNoticeId) {
        std::lock_guard lock(g_mutex);
        model = g_notice_up.model;
        model_object = g_notice_up.model_object;
        model_height = g_notice_up.model_height;
      }
      voodoo_card::HideCharacter();
      if (model) voodoo_card::ShowCharacter(model, model_object, model_height, g_card.icon);
      if (!own_cue.empty()) {
        // (a level-up's: the game's own sounds, always; a list = played together)
        for (size_t at = 0; at <= own_cue.size();) {
          const size_t comma = std::min(own_cue.find(',', at), own_cue.size());
          if (comma > at) scrooby::PlayCue(ctx, base, std::string_view(own_cue).substr(at, comma - at));
          at = comma + 1;
        }
      } else if (REXCVAR_GET(achievement_sound)) {
        std::string cue;
        {
          std::lock_guard lock(g_mutex);
          cue = id == kNoticeId && !g_notice_up.cue.empty() ? g_notice_up.cue : g_cue;
        }
        scrooby::PlayCue(ctx, base, cue);
      }
      REXLOG_INFO("Achievements: the bar shows {}", id);
    }
  } else if (const bool queued = Read32(base, bar + kBarQueueEnd) != bar + kBarQueue;
             queued && page_shown && REXCVAR_GET(message_bar_card)) {
    // 3. THE GAME'S OWN MESSAGE ON OUR CARD: its words from the game's text
    //    bank by the same keys the bar uses (the running language, Brazilian
    //    Portuguese included: game_text_banks::InGame), the counter as the bar
    //    shows it (value >= 0 and max > 0), a voodoo doll pick-up with its
    //    doll turning on the card (voodoo_card.h, the native renderer).
    const uint32_t head = bar + kBarQueue;
    GameMessage m{Read32(base, head + 4), Read32(base, head + 8), Read32(base, head + 12), Read32(base, head + 16)};
    if (g_showing_id != kGameMessageId || !(m == g_game_up)) {
      g_showing_id = kGameMessageId;
      g_game_up = m;
      const std::u16string title = m.title_key ? game_text_banks::InGame(m.title_key) : std::u16string();
      const std::u16string message = game_text_banks::InGame(m.message_key);
      std::u16string counter;
      if (int32_t(m.value) >= 0 && int32_t(m.max) > 0) {
        const std::string c = fmt::format("{}/{}", int32_t(m.value), int32_t(m.max));
        counter.assign(c.begin(), c.end());
      }
      const int doll = DollOf(m);
      const bool doll_shown = doll >= 0 && voodoo_card::Show(ctx, base, doll, g_card.icon);
      if (!doll_shown) voodoo_card::Hide();
      CardTexts(ctx, base, title, message, doll_shown, counter);
      // A long message gets the time to scroll to its end once (the entry's
      // +0 = its seconds left, counted down by the bar's Update).
      const NameLayout l = LayoutName(message, doll_shown);
      const float need = float(marquee::OnePassSeconds(l.width, l.room) + 0.5);
      float left;
      const uint32_t bits = Read32(base, head);
      std::memcpy(&left, &bits, 4);
      if (need > left) {
        uint32_t nb;
        std::memcpy(&nb, &need, 4);
        uint8_t* p = GuestPtr(base, head);
        for (int i = 0; i < 4; ++i) p[i] = uint8_t(nb >> (24 - 8 * i));
      }
      REXLOG_INFO("Achievements: the bar's message {} / {} ({}/{}) on the card{}", m.title_key, m.message_key,
                  int32_t(m.value), int32_t(m.max), doll >= 0 ? fmt::format(", voodoo doll {}", doll) : "");
    }
  } else if (!page_shown || queued) {
    // (After ours the bar slides away still showing our card: it goes with
    // it. Back to the bar's own look when the bar is gone or shows one of
    // the game's messages in its own look.)
    g_showing_id = 0;
  }
  if (g_showing_id != kGameMessageId || !page_shown) voodoo_card::Hide();
  if (g_showing_id != kNoticeId || !page_shown) voodoo_card::HideCharacter();
  voodoo_card::FrontEndFrame(ctx, base);
  // Every frame (the bar's Update shows its own texts again each frame):
  // our card while ours is up or sliding away, else the bar's own.
  // (A message in the game's own look keeps the bar as it is, plus its counter.)
  const bool own_look = g_showing_id == kNoticeId && g_notice_up.game_look;
  if (g_showing_id != 0 && page_shown && own_look) {
    for (const uint32_t e : {g_card.glass, g_card.title, g_card.name, g_card.icon, g_card.ring, g_card.count, g_card.disc}) {
      scrooby::SetVisible(base, e, false);
    }
    scrooby::SetVisible(base, Read32(base, bar + kBarCounter), !g_notice_up.counter.empty());
    scrooby::SetVisible(base, g_bar_glass, true);
    g_bar_on_screen.store(int(BarLook::kWideBar), std::memory_order_relaxed);
    return;
  }
  const bool ours = g_showing_id != 0 && page_shown;
  // The page up with our card on it, or with the bar's own wide glass (a game
  // message with message_bar_card off; the bar's slide in / away included:
  // the page is shown for all of it).
  g_bar_on_screen.store(int(ours ? BarLook::kCard : page_shown ? BarLook::kWideBar : BarLook::kNone),
                        std::memory_order_relaxed);
  for (const uint32_t e : {g_card.glass, g_card.title, g_card.name}) scrooby::SetVisible(base, e, ours);
  const bool game_message = ours && g_showing_id == kGameMessageId;
  // (A counter: a game message's "2/5", or a notice of ours that has one: a
  // level-up's "3/32", level_up_screen.h.)
  bool notice_counter = false;
  if (ours && g_showing_id == kNoticeId) {
    std::lock_guard lock(g_mutex);
    notice_counter = !g_notice_up.counter.empty();
  }
  scrooby::SetVisible(base, g_card.count,
                      notice_counter ||
                          (game_message && int32_t(g_game_up.value) >= 0 && int32_t(g_game_up.max) > 0));
  // A game message's picture: a voodoo doll's 3D model, drawn in the icon's
  // place (the icon element shown, its draw replaced: voodoo_card.cpp).
  const bool doll = game_message && voodoo_card::Showing() >= 0;
  const bool picture = ours && !game_message && PictureFrame(g_showing_id) >= 0;
  bool portrait = false;  // (a level-up's mutant portrait: its own element)
  bool level_up = false;  // a level-up: a character's face, no square frame (2026-12-12: the HUD faces are round)
  if (picture && g_showing_id == kNoticeId) {
    std::lock_guard lock(g_mutex);
    portrait = g_notice_up.portrait >= 0;
    level_up = g_notice_up.level_up;
  }
  // A level-up's character stands on the card instead (the icon element
  // shown, its draw replaced: voodoo_card.cpp), no frame round it.
  const bool character = ours && g_showing_id == kNoticeId && voodoo_card::ShowingCharacter();
  scrooby::SetVisible(base, g_card.icon, (picture && !portrait) || doll || character);
  scrooby::SetVisible(base, g_card.portrait, portrait && !character);
  scrooby::SetVisible(base, g_card.ring, picture && !character && !level_up);
  scrooby::SetVisible(base, g_card.disc, picture && !character && level_up);
  if (ours) {
    for (const uint32_t e : {Read32(base, bar + kBarTitle), Read32(base, bar + kBarMessage),
                             Read32(base, bar + kBarCounter)}) {
      scrooby::SetVisible(base, e, false);
    }
  }
  scrooby::SetVisible(base, g_bar_glass, !ours);
}

BarLook BarOnScreen() {
  if (NowMs() - g_bar_seen_ms.load(std::memory_order_relaxed) > 250) return BarLook::kNone;  // stale
  return BarLook(g_bar_on_screen.load(std::memory_order_relaxed));
}

// THE ACHIEVEMENTS SCREEN's sprites (achievements.h MenuSprites).
const std::vector<MenuSprite>& MenuSprites() {
  static std::mutex mutex;
  static std::vector<MenuSprite> sprites;
  std::lock_guard lock(mutex);
  if (!sprites.empty()) return sprites;
  rex::system::KernelState* ks = rex::system::kernel_state();
  if (!ks) return sprites;
  const auto db = ks->title_xdbf();
  if (!db.is_valid()) return sprites;
  std::vector<MenuSprite> made;
  for (const Info& a : List()) {
    const auto block = db.GetEntry(rex::system::util::XdbfSection::kImage, uint64_t(a.image_id));
    if (!block) continue;
    int w = 0, h = 0;
    const std::vector<uint8_t> rgba = rex::ui::DecodeImageRGBA(block.buffer, block.size, w, h);
    if (rgba.empty() || w <= 0 || h <= 0 || w > 256 || h > 256) continue;
    MenuSprite s;
    s.id = a.id;
    s.name = fmt::format("AchIcon{}.tga", a.id);
    s.chunk = menu_pictures::MakeSprite(s.name, uint32_t(w), uint32_t(h),
                                        menu_pictures::PaletteTga(uint32_t(w), uint32_t(h), rgba.data()));
    made.push_back(std::move(s));
  }
  if (made.empty()) return sprites;
  // The ring: a white square outline (5 of 64 pixels wide), see-through
  // inside. Drawn by the port (no such picture on the disc).
  constexpr int kSide = 64, kBorder = 5;
  std::vector<uint8_t> ring(size_t(kSide) * kSide * 4, 0);
  for (int y = 0; y < kSide; ++y) {
    for (int x = 0; x < kSide; ++x) {
      if (x < kBorder || y < kBorder || x >= kSide - kBorder || y >= kSide - kBorder) {
        std::memset(&ring[(size_t(y) * kSide + x) * 4], 255, 4);
      }
    }
  }
  MenuSprite r;
  r.name = "AchRing.tga";
  r.chunk = menu_pictures::MakeSprite(r.name, kSide, kSide, menu_pictures::PaletteTga(kSide, kSide, ring.data()));
  made.push_back(std::move(r));
  size_t bytes = 0;
  for (const MenuSprite& m : made) bytes += m.chunk.size();
  REXLOG_INFO("Achievements: {} pictures made into menu sprites ({} KB)", made.size() - 1, bytes / 1024);
  sprites = std::move(made);
  return sprites;
}

int SpriteFrame(uint32_t id) {
  int frame = 0;
  for (const MenuSprite& s : MenuSprites()) {
    if (!s.id) continue;
    if (s.id == id) return frame;
    ++frame;
  }
  return -1;
}

bool DebugCommand(std::string_view command) {
  auto number = [](std::string_view s) { return uint32_t(std::strtoul(std::string(s).c_str(), nullptr, 10)); };
  if (command == "list") {
    for (const Info& i : List()) {
      REXLOG_INFO("Achievements: {:3} {:3}G {} \"{}\" image {} ({})", i.id, i.gamerscore,
                  i.unlocked ? IsoDate(i.unlocked_at) : std::string("locked"), i.name, i.image_id, i.description);
    }
    return true;
  }
  if (command.substr(0, 5) == "show ") {
    std::lock_guard lock(g_mutex);
    EnsureLocked();
    const uint32_t id = number(command.substr(5));
    if (!FindLocked(id)) return false;
    g_waiting.push_back({id, NextArrival()});
    return true;
  }
  if (command.substr(0, 7) == "unlock ") return Unlock(number(command.substr(7)), "console");
  // "earn <id>": as if the GAME earned it (the writer's path: record +
  // online announcement, net/achievement_sync.h). Tests the shared moment.
  if (command.substr(0, 5) == "earn ") {
    const uint32_t id = number(command.substr(5));
    const bool known = Unlock(id, "console, as the game");
    if (known) net::achievement_sync::Announce(id);
    return known;
  }
  // "test card|long|message": the Tools menu's test buttons.
  if (command == "test card") return ShowTestCard(false), true;
  if (command == "test long") return ShowTestCard(true), true;
  if (command == "test message") return ShowTestGameMessage(), true;
  // "notice [<title>|]<text>": a notice of the port's (ShowNotice) with that
  // line, UTF-8 (a long one tests the scrolling text, ui/marquee.h; letters
  // the disc's font lacks test ui/font_letters.h, « » included).
  if (command.substr(0, 7) == "notice ") {
    const std::string_view text = command.substr(7);
    const size_t bar = text.find('|');
    std::u16string title = bar == std::string_view::npos ? u"Test Notice" : Utf16(text.substr(0, bar));
    std::u16string line = Utf16(bar == std::string_view::npos ? text : text.substr(bar + 1));
    font_letters::ForFont(title);
    font_letters::ForFont(line);
    ShowNotice(title, line);
    return true;
  }
  // "bar <seconds>": a test message in the game's own message bar (no text,
  // counter 2/5), added the next front-end frame through the same path as a
  // level script's (so it takes turns like a real one).
  if (command.substr(0, 4) == "cue ") {
    std::lock_guard lock(g_mutex);
    g_cue = std::string(command.substr(4));
    REXLOG_INFO("Achievements: jingle = FE_SFX cue \"{}\"", g_cue);
    return !g_cue.empty();
  }
  if (command.substr(0, 5) == "game ") {
    TestGameMessage t;
    long long v = 0, m = 0;
    double sec = 4;
    if (std::sscanf(std::string(command.substr(5)).c_str(), "%u %u %lld %lld %lf", &t.title, &t.message, &v, &m,
                    &sec) < 4) {
      return false;
    }
    t.value = uint32_t(v), t.max = uint32_t(m), t.seconds = sec;
    std::lock_guard lock(g_test_game_mutex);
    g_test_game.push_back(t);
    return true;
  }
  if (command.substr(0, 4) == "bar ") {
    g_test_bar_seconds = std::strtod(std::string(command.substr(4)).c_str(), nullptr);
    return g_test_bar_seconds > 0;
  }
  return false;
}

// The game's add while the bar is BUSY: held (g_held above). True = held
// (the wrapper below skips the original).
// ONE MESSAGE AT A TIME, EVERY KIND (2026-12-15, a playtest: a mission
// message was up, a voodoo doll picked up right after = the doll's message
// swapped in statically, then the mission's came back statically, then slid
// away). The first rule held the game's adds only while an entry of OURS was
// queued; between two of the GAME'S messages the bar still swapped (a front
// add jumps the queue; a back add swaps in when the first ends). Now the
// bar is one queue for everything: while anything is queued, its page is
// still on screen (sliding away) or older held messages wait, a new one is
// held, and FrontEndFrame adds them one by one, each once the bar is idle:
// every message slides in and out on its own, in the order they came.
bool HoldGameMessage(PPCContext& ctx, uint8_t* base) {
  const uint32_t bar = ctx.r3.u32;
  if (!(*GuestPtr(base, bar + kBarFlags) & 0x80)) return false;  // (not set up: the original ignores it)
  const uint32_t end = Read32(base, bar + kBarQueueEnd);
  const uint32_t page = Read32(base, bar + kBarPage);
  const bool busy = end != bar + kBarQueue || (page && scrooby::Visible(base, page)) || !g_held.empty();
  if (!busy) return false;
  HeldGameMessage h;
  h.front = ctx.r5.u32 & 0xFF;
  h.message = ctx.r6.u32, h.title = ctx.r7.u32, h.value = ctx.r8.u32, h.max = ctx.r9.u32;
  h.seconds = ctx.f1.f64;
  h.arrival = NextArrival();
  g_held.push_back(h);
  REXLOG_INFO("Achievements: the game's message {} / {} held while the bar is busy (it asked for the {})",
              h.title, h.message, h.front ? "front" : "back");
  return true;
}

}  // namespace achievements

// The game's message bar add (sub_8226C5E8, see HoldGameMessage). The port's
// own adds call __imp__sub_8226C5E8 and never come here.
extern "C" REX_FUNC(sub_8226C5E8) {
  // Longer on screen (kExtraSeconds above), held or not.
  static double told = -1;
  if (ctx.f1.f64 != told) {
    told = ctx.f1.f64;
    REXLOG_INFO("Achievements: a game message asked for {:.1f} s on the bar, shown {:.1f} s", ctx.f1.f64,
                ctx.f1.f64 + achievements::kExtraSeconds);
  }
  ctx.f1.f64 += achievements::kExtraSeconds;
  if (achievements::HoldGameMessage(ctx, base)) return;
  __imp__sub_8226C5E8(ctx, base);
}

// =============================================================================
// THE GAME'S ACHIEVEMENT WRITER (sub_82292938), replaced (achievements.h)
// =============================================================================
// r3 = Radical's achievement manager. Its queue's end pointer at +168, 28
// bytes per entry, the writer takes the LAST one (end - 28), as the original
// does: +4 = the achievement id. The entry leaves the queue (end -= 28); the
// copy at +180 the original made for the Xbox call is left alone (nothing
// reads it afterwards: the manager only polls the overlapped at +136, which
// stays idle).
extern "C" REX_FUNC(sub_82292938) {
  const uint32_t manager = ctx.r3.u32;
  auto read32 = [&](uint32_t a) {
    const uint8_t* p = GuestPtr(base, a);
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  };
  const uint32_t end = read32(manager + 168);
  const uint32_t entry = end - 28;
  const uint32_t id = read32(entry + 4);
  uint8_t* p = GuestPtr(base, manager + 168);
  p[0] = uint8_t(entry >> 24), p[1] = uint8_t(entry >> 16), p[2] = uint8_t(entry >> 8), p[3] = uint8_t(entry);
  // After a progress cheat (cheats.h): not earned, as before.
  if (cheats::AchievementsBlocked()) {
    REXLOG_INFO("Achievements: {} not earned (cheats were used this session)", id);
    return;
  }
  achievements::Unlock(id, "the game");
  // Online (net/achievement_sync.h): the moment is shared, even when this
  // player had it already: whoever hasn't earns it on their own PC.
  net::achievement_sync::Announce(id);
}

// The bar's by-key text setter (sub_82371C58: a text's string from the
// bank by key): skipped for the bar's title and message while OUR entry is
// up (the bar's Update sets them every frame; ours stay).
extern "C" REX_FUNC(__imp__sub_82371C58);
extern "C" REX_FUNC(sub_82371C58) {
  using namespace achievements;
  const uint32_t bar = Bar(base);
  if (bar && OursUp(base, bar)) {
    const uint32_t text = ctx.r3.u32;
    if (text && (text == Read32(base, bar + kBarTitle) || text == Read32(base, bar + kBarMessage))) return;
  }
  __imp__sub_82371C58(ctx, base);
}
