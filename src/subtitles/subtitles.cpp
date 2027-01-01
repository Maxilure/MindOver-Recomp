// =============================================================================
// subtitles/subtitles.cpp -- subtitles for the game's spoken lines (findings/63)
// =============================================================================
//
// See subtitles.h for what the player sees and where the timing comes from.
// This file holds:
//   1. the settings (REXCVARs, kept in user/settings.toml like the others);
//   2. the text file (user/subtitles/<code>.tsv, else the shipped
//      subtitles/<code>.tsv: next to the exe, or the repository's own
//      subtitles/ when the exe was built in the source tree; read at
//      start-up and AGAIN whenever one of the files changes on disk, so a
//      line saved in tools/subtitle_editor shows the next time it plays):
//      whole lines of a sound, and timed lines (cues) inside a Bink movie or
//      inside a sound that holds several lines (an in-engine cutscene track);
//   3. the lines on screen: a short list fed by voice_trace.cpp (audio
//      thread) and read by the drawing (UI thread), under one mutex;
//   4. what stands on screen (Presenter: which line, which page of it, its
//      fades and its place) and the drawing: into the game's own picture
//      (GameCanvas, native/recorder.h AddOwnDraw), or, where that can't be,
//      on the layer over it (OverlayCanvas, an ImGui "dialog" without a window).
//
// THE PICTURE'S RECTANGLE: the game's 16:9 screen = widescreen::Game(), the
// middle of the picture the presenter fits into the window (bars at the
// sides, or above and below a picture wider than the window). The subtitle is centred in
// it, so a wider window (ultrawide, the widescreen option) keeps it in the
// middle, where the eye is, and never under the HUD's corners.
// =============================================================================

#include "subtitles/subtitles.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/immediate_drawer.h>

#include "game_folder.h"
#include "achievements/achievements.h"
#include "language/language.h"
#include "language/texts.h"
#include "data/fight_tree.h"
#include "native/frame.h"
#include "native/guest_picture.h"
#include "native/native_renderer.h"
#include "native/recorder.h"
#include "native/render_targets.h"
#include "input/prompt_icons.h"
#include "mods/mods.h"
#include "language/arabic.h"
#include "native/widescreen.h"
#include "subtitles/button_tags.h"
#include "subtitles/layout.h"
#include "ui/font_letters.h"
#include "ui/hud_scale.h"
#include "options/options_menu.h"
#include "players/more_players.h"
#include "ui/game_font.h"

REXCVAR_DEFINE_INT32(subtitles, 0, "CrashMoM",
                     "Subtitles for spoken lines (cutscenes, characters, Aku Aku): 0 off, 1 on; "
                     "takes effect at once (findings/63)")
    .range(0, 1);
REXCVAR_DEFINE_INT32(subtitles_size, 1, "CrashMoM", "Subtitle size: 0 small, 1 medium, 2 large")
    .range(0, 2);
REXCVAR_DEFINE_BOOL(subtitles_background, true, "CrashMoM",
                    "A dark box behind the subtitles (off = none, whatever its opacity)");
REXCVAR_DEFINE_INT32(subtitles_background_opacity, 70, "CrashMoM",
                     "How opaque the box behind the subtitles is, 0-100 % (the text stays solid)")
    .range(0, 100);
REXCVAR_DEFINE_BOOL(subtitles_speakers, true, "CrashMoM",
                    "The speaker's name in front of a subtitle, when it is known");
// THE SPEAKERS' COLOURS (findings/63 s.26): each character's name in its own
// colour, from subtitles/speakers.tsv; off = every name in the menus' yellow
// (kSpeakerColour), as before. Read every frame: the Options row works at once.
REXCVAR_DEFINE_BOOL(subtitles_speaker_colours, true, "CrashMoM",
                    "Each speaker's name in its character's colour (subtitles/speakers.tsv); off = "
                    "every name in yellow");
REXCVAR_DEFINE_INT32(subtitles_linger_ms, 2000, "CrashMoM",
                     "How long a subtitle stays after its line has ended (its sound, or the end time "
                     "its text file gives it), in milliseconds, before it fades out")
    .range(0, 10000);
REXCVAR_DEFINE_BOOL(subtitles_placeholders, false, "CrashMoM",
                    "Developer: where a voice line has no text yet, show its speaker folder and "
                    "sound file name instead (for checking subtitle timing)");
REXCVAR_DEFINE_BOOL(debug_subtitle_clock, false, "CrashMoM",
                    "Developer: the playing movie's name and clock in the picture's top left corner "
                    "(for timing subtitle lines); never part of the subtitles");

namespace subtitles {
namespace {

using Clock = std::chrono::steady_clock;

// THE LINGER (subtitles_linger_ms, default 2 s): every line stays this long
// AFTER its time is up -- after its sound ends, and after the end time its
// text file gives it (a cutscene track's or a movie's timed line) -- so it
// can be read to the end; then it fades out. A line the game cuts off (a skipped
// cutscene) still goes at once, and so does one whose place the next line takes.
double LingerSeconds() { return std::clamp(int(REXCVAR_GET(subtitles_linger_ms)), 0, 10000) / 1000.0; }

// The voices and movies are FOLLOWED (lines queued, movie clock kept) when
// there is anything to show: a text file, or a developer option. Decided at
// start-up (audio_trace builds its sound index only then). Whether lines are
// DRAWN is the `subtitles` flag, read every frame: the Options row works at
// once, and turning it on mid-scene shows the line being spoken.
bool g_on = false;

// The pause menu's decision runs every frame the menu is up
// (achievements_screen.cpp calls NoteMenuFrame): the time of the last one.
std::atomic<int64_t> g_menu_seen_ms{0};

// FROZEN WHILE PAUSED (2026-12-19, playtest: a line that had just appeared
// when the pause menu opened was gone after resuming: the lines' clocks are
// the wall clock, so they ran out under the menu). While the pause menu (or
// the Options screen opened from it) stands over a level the lines
// are hidden, their fades stand still and their clocks stop:
// g_paused_at is "now" for them meanwhile, and at the resume every line's
// start/end moves on by the time paused. Leaving the pause any other way
// (Quit, a level exit) clears them at once. Under g_mutex.
bool g_paused = false;
Clock::time_point g_paused_at;
int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// 2. The text file
// ---------------------------------------------------------------------------
// A timed line: from `start` to `end` seconds of its movie / sound.
struct Cue {
  double start = 0, end = 0;
  std::u16string speaker;  // "" = none
  // WHO speaks, for the name's colour: the speaker's ENGLISH name (the
  // en.tsv cue at the same place), so a translated name ("Anciã
  // RhinoRoller") gets the same colour as its English one ("RhinoRoller
  // Elder") without a colour list per language. LinkSpeakers fills it.
  std::u16string speaker_key;
  std::u16string text;
};
// Everything the files say, read in one go. A reload builds a NEW set and
// swaps the pointer under g_mutex (below); readers take the pointer under
// it and keep their copy alive while they use it, so a set is never
// changed once published.
struct Texts {
  std::unordered_map<uint64_t, std::u16string> texts;          // sound ID -> its whole line
  std::unordered_map<uint64_t, std::vector<Cue>> sound_cues;   // sound ID -> its lines
  std::unordered_map<std::string, std::vector<Cue>> movie_cues;  // movie name (lower case) -> its lines
  // speakers.tsv: a speaker's English name -> the colour of its name.
  std::unordered_map<std::u16string, ImU32> colours;
  // The same file's third column: the name to show instead (a mod with another
  // character in the original's place).
  std::unordered_map<std::u16string, std::u16string> shown_names;
};
std::shared_ptr<const Texts> g_data = std::make_shared<Texts>();  // under g_mutex

// THE SHIPPED FOLDER: subtitles/ next to the exe (the build copies the
// repository's folder there, an install has it in program/). An exe in the
// source tree's BUILD folder (<repo>/out/build/<preset>/, the repo = the
// folder with crash_mom_manifest.toml) reads the repository's subtitles/
// itself instead, so what the subtitle editor saves "to the repository" is
// what the game shows, without building again. Only out/build: an
// installed-style test copy elsewhere under out/ keeps its own files.
std::filesystem::path ShippedFolder() {
  static const std::filesystem::path folder = [] {
    const std::filesystem::path exe = rex::filesystem::GetExecutableFolder();
    const std::filesystem::path build = exe.parent_path();  // out/build
    const std::filesystem::path repo = build.parent_path().parent_path();
    std::error_code ec;
    if (build.filename() == "build" && build.parent_path().filename() == "out" &&
        std::filesystem::is_regular_file(repo / "crash_mom_manifest.toml", ec) &&
        std::filesystem::is_directory(repo / "subtitles", ec)) {
      return repo / "subtitles";
    }
    return exe / "subtitles";
  }();
  return folder;
}
// The player's own copy of a file if there is one, else the shipped one
// (`name` relative to a subtitles folder: "en.tsv", "timing/french.tsv").
std::filesystem::path FileFor(const std::filesystem::path& name) {
  const std::filesystem::path own = game_folder::UserFolder() / "subtitles" / name;
  std::error_code ec;
  return std::filesystem::is_regular_file(own, ec) ? own : ShippedFolder() / name;
}

// UTF-8 -> UTF-16 (the font's characters are all in the BMP).
std::u16string Utf16(std::string_view s) {
  std::u16string out;
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    uint32_t cp = c;
    size_t n = 1;
    if (c >= 0xF0 && i + 3 < s.size()) { cp = ((c & 7u) << 18) | ((s[i + 1] & 0x3Fu) << 12) | ((s[i + 2] & 0x3Fu) << 6) | (s[i + 3] & 0x3Fu); n = 4; }
    else if (c >= 0xE0 && i + 2 < s.size()) { cp = ((c & 0xFu) << 12) | ((s[i + 1] & 0x3Fu) << 6) | (s[i + 2] & 0x3Fu); n = 3; }
    else if (c >= 0xC0 && i + 1 < s.size()) { cp = ((c & 0x1Fu) << 6) | (s[i + 1] & 0x3Fu); n = 2; }
    i += n;
    if (cp < 0x10000) out += char16_t(cp);
  }
  return out;
}

std::string Lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

// A movie's key: its file name without folder and ".bik", lower case
// ("d:\movies\Crash_02_51.bik" -> "crash_02_51").
std::string MovieKey(std::string_view name) {
  if (const size_t slash = name.find_last_of("\\/"); slash != std::string_view::npos) {
    name.remove_prefix(slash + 1);
  }
  if (name.size() > 4 && Lower(name.substr(name.size() - 4)) == ".bik") name.remove_suffix(4);
  return Lower(name);
}

// 16 hex digits -> a sound ID.
bool ParseId(std::string_view s, uint64_t* id) {
  if (s.size() != 16) return false;
  uint64_t v = 0;
  for (char c : s) {
    const int d = c >= '0' && c <= '9' ? c - '0'
                  : c >= 'a' && c <= 'f' ? c - 'a' + 10
                  : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                         : -1;
    if (d < 0) return false;
    v = (v << 4) | uint64_t(d);
  }
  *id = v;
  return true;
}

// "mm:ss.cc" or "ss.cc" -> seconds (-1 if it isn't a time).
double ParseTime(std::string_view s) {
  double minutes = 0;
  if (const size_t colon = s.find(':'); colon != std::string_view::npos) {
    try { minutes = std::stod(std::string(s.substr(0, colon))); } catch (...) { return -1; }
    s.remove_prefix(colon + 1);
  }
  try { return minutes * 60.0 + std::stod(std::string(s)); } catch (...) { return -1; }
}

// BUTTON TAGS (2026-11-16, findings/63 s.27): a control named in a line
// ("press the Y button") can be written as a TAG, which the subtitle shows
// as the PLAYER'S OWN button picture: their key on the keyboard and mouse,
// else their controller's button (PlayStation, Switch, Xbox Series, or the
// game's own Xbox 360 pictures), exactly as the game's own button prompts
// do (input/prompt_icons.h). A tag is the 360 control's name in braces,
// upper or lower case:
//   {A} {B} {X} {Y}  {LB} {RB} {LT} {RT}  {Back} {Start}
//   {LS} {RS}        the left / right stick (keys: the four move keys)
//   {Rotate}         the "rotate" arrow alone
//   {Spin}           left stick + rotate arrow, the game's own way of
//                    writing a spin (circle the stick)
// The tags become the game's prompt characters (U+00A5..U+00BE, the ones
// its text bank writes), which the drawing below swaps for pictures. An
// unknown tag stays as it is written (a typo shows). Whose pictures: player
// 1's, like the game's own hints and tutorials (shared texts follow player 1).
// (The tag list: subtitles/button_tags.h, shared with the subtitle editor.)

// The tags of a line -> prompt characters (after font_letters::ForFont: its
// « » codes are U+00AB / U+00BB, in the same range, and must not catch ours).
// From the end backwards, so the places found stay right while replacing.
void ReplaceTags(std::u16string& text) {
  struct Hit {
    size_t at, length;
    const button_tags::Tag* tag;
  };
  std::vector<Hit> hits;
  button_tags::ForEach(std::u16string_view(text), [&](size_t at, size_t length, const button_tags::Tag* tag) {
    if (tag) hits.push_back({at, length, tag});
  });
  for (size_t k = hits.size(); k-- > 0;) text.replace(hits[k].at, hits[k].length, hits[k].tag->glyphs);
}

// "\n" written as two characters breaks the line.
std::u16string TextOf(std::string text) {
  for (size_t p = text.find("\\n"); p != std::string::npos; p = text.find("\\n", p + 1)) {
    text.replace(p, 2, "\n");
  }
  std::u16string out = Utf16(text);
  font_letters::ForFont(out);  // « » -> the font's private codes (ui/font_letters.h)
  ReplaceTags(out);            // {Y} -> the game's Y prompt character
  return arabic::Shape(out);  // (Arabic letters joined; any other text as it is)
}

// A speaker's name from a file, ready to draw. An Arabic one needs its letters
// joined like the words: the font only holds the joined shapes, so a name taken
// as written was drawn as nothing but its brackets and the colon (found in the
// first photos of ar.tsv, 2027-01-01). Any other name stays as it is.
std::u16string NameText(const std::string& name) { return arabic::Shape(Utf16(name)); }

// Reads `<user>/subtitles/<code>.tsv`, or, when the player has none, the
// shipped one (ShippedFolder: next to the exe, or the repository's in a
// source-tree build) into `out`; false if there is neither.
// A line is TAB-separated, one of:
//   <sound ID>  <text>                               a sound's whole line
//   <key>  <start>  <end>  <speaker>  <text>         a timed line (cue)
// where <key> = a sound ID (a sound holding several lines) or a movie's file
// name (Crash_02_51), the times are seconds from the start of that sound /
// movie ("mm:ss.cc" or "ss.cc"), <speaker> may be empty. # starts a comment.
// `where` = the file's name for the log.
void ReadTextLines(std::istream& in, const std::string& where, Texts& out) {
  std::string line;
  size_t whole = 0, cues = 0, skipped = 0;
  // A key's timed lines in THIS file replace those an earlier file gave it
  // (the language's file over English), so its first line here clears them.
  std::unordered_map<std::string, bool> movie_seen;
  std::unordered_map<uint64_t, bool> sound_seen;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();  // files written on Windows
    if (line.empty() || line[0] == '#') continue;
    std::vector<std::string> f;
    for (size_t p = 0;;) {
      const size_t tab = line.find('\t', p);
      f.push_back(line.substr(p, tab == std::string::npos ? std::string::npos : tab - p));
      if (tab == std::string::npos) break;
      p = tab + 1;
    }
    uint64_t id = 0;
    const bool is_id = ParseId(f[0], &id);
    if (f.size() == 2 && is_id) {
      out.texts[id] = TextOf(f[1]);
      ++whole;
    } else if (f.size() == 5) {
      Cue cue;
      cue.start = ParseTime(f[1]);
      cue.end = ParseTime(f[2]);
      cue.speaker = NameText(f[3]);
      cue.speaker_key = cue.speaker;  // the English name: LinkSpeakers fixes translated ones
      cue.text = TextOf(f[4]);
      if (cue.start < 0 || cue.end <= cue.start) { ++skipped; continue; }
      if (is_id) {
        if (!sound_seen[id]) { out.sound_cues[id].clear(); sound_seen[id] = true; }
        out.sound_cues[id].push_back(std::move(cue));
      } else {
        const std::string key = MovieKey(f[0]);
        if (!movie_seen[key]) { out.movie_cues[key].clear(); movie_seen[key] = true; }
        out.movie_cues[key].push_back(std::move(cue));
      }
      ++cues;
    } else {
      ++skipped;
    }
  }
  REXLOG_INFO("Subtitles: {} whole line(s), {} timed line(s) from {}{}", whole, cues,
              where, skipped ? fmt::format(" ({} line(s) not understood)", skipped) : "");
}

// THE MODS' FILES (mods/mods.h): subtitles/<name> of every mod in use, in
// load order, over what was read before: line by line (key by key), so a mod
// holds only what it changes and several add up. `read` gets each one.
void ForEachMod(const std::string& name, const std::function<void(std::istream&, const std::string&)>& read) {
  for (const mods::File& f : mods::Find("subtitles/" + name)) {
    mods::Bytes bytes;
    if (!mods::Read(f, &bytes)) continue;
    std::istringstream in(std::string(bytes.begin(), bytes.end()));
    read(in, "mod " + mods::Describe(f));
  }
}

bool ReadTexts(const std::string& code, Texts& out) {
  // The player's own file wins whole (not line by line): it is usually the
  // shipped one copied and edited.
  const std::filesystem::path path = FileFor(code + ".tsv");
  std::ifstream in(path, std::ios::binary);
  bool any = bool(in);
  if (in) ReadTextLines(in, path.string(), out);
  ForEachMod(code + ".tsv", [&](std::istream& mod, const std::string& where) {
    ReadTextLines(mod, where, out);
    any = true;
  });
  return any;
}

// THE VOICE LANGUAGE'S OWN TIMES (findings/63 s.24): the text files' times
// were made on the ENGLISH voices; a French line is not as long, nor are its
// pauses in the same places. `subtitles/timing/<voice>.tsv` (voice = the
// running voice language's key: french, german, norwegian...; the player's
// own <user>/subtitles/timing/<voice>.tsv wins whole over the shipped one)
// gives a sound's or a movie's pieces their times for that voice:
//   <key>  <piece number, from 1>  <start>  <end>
// It only changes WHEN pieces show, never which pieces there are: a key's
// times are used only if they cover exactly the pieces the text gave that
// key (same count), else that key keeps the text file's times (a text split
// later, a translation cut differently). Made with tools/subtitle_editor.
// The running voice language's key ("english", "french"...), "" if none.
std::string VoiceKey() {
  const auto& voices = language::VoiceLanguages();
  const int running = language::RunningVoice();
  return running >= 0 && running < int(voices.size()) ? voices[size_t(running)].key : std::string();
}

void ApplyTimes(std::istream& in, const std::string& voice, const std::string& where, Texts& out) {
  // key (a sound ID's 16 hex digits in lower case, or a movie's key) ->
  // piece number - 1 -> (start, end); (-1, -1) = not given.
  std::unordered_map<std::string, std::vector<std::pair<double, double>>> times;
  std::string line;
  size_t skipped = 0;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line[0] == '#') continue;
    std::vector<std::string> f;
    for (size_t p = 0;;) {
      const size_t tab = line.find('\t', p);
      f.push_back(line.substr(p, tab == std::string::npos ? std::string::npos : tab - p));
      if (tab == std::string::npos) break;
      p = tab + 1;
    }
    const int number = f.size() == 4 ? std::atoi(f[1].c_str()) : 0;
    const double start = f.size() == 4 ? ParseTime(f[2]) : -1, end = f.size() == 4 ? ParseTime(f[3]) : -1;
    if (number < 1 || number > 500 || start < 0 || end <= start) {
      ++skipped;
      continue;
    }
    uint64_t id = 0;
    const std::string key = ParseId(f[0], &id) ? fmt::format("{:016x}", id) : MovieKey(f[0]);
    auto& list = times[key];
    if (list.size() < size_t(number)) list.resize(size_t(number), {-1.0, -1.0});
    list[size_t(number - 1)] = {start, end};
  }
  // Onto the cues, key by key, only where every piece has its time.
  size_t used = 0, not_matching = 0;
  const auto apply = [&](const std::string& key, std::vector<Cue>& cues) {
    const auto it = times.find(key);
    if (it == times.end()) return;
    const auto& list = it->second;
    const bool complete = list.size() == cues.size() &&
                          std::all_of(list.begin(), list.end(), [](const auto& t) { return t.first >= 0; });
    if (!complete) {
      ++not_matching;
      return;
    }
    for (size_t i = 0; i < cues.size(); ++i) {
      cues[i].start = list[i].first;
      cues[i].end = list[i].second;
    }
    ++used;
  };
  for (auto& [id, cues] : out.sound_cues) apply(fmt::format("{:016x}", id), cues);
  for (auto& [key, cues] : out.movie_cues) apply(key, cues);
  REXLOG_INFO("Subtitles: {} voices' own times for {} sound(s) / movie(s) from {}{}{}", voice, used,
              where,
              not_matching ? fmt::format("; {} kept the text's times (pieces differ)", not_matching) : "",
              skipped ? fmt::format("; {} line(s) not understood", skipped) : "");
}

void ApplyVoiceTimes(Texts& out) {
  const std::string voice = VoiceKey();
  if (voice.empty()) return;
  const std::filesystem::path path = FileFor(std::filesystem::path("timing") / (voice + ".tsv"));
  if (std::ifstream in(path, std::ios::binary); in) ApplyTimes(in, voice, path.string(), out);
  ForEachMod("timing/" + voice + ".tsv", [&](std::istream& in, const std::string& where) {
    ApplyTimes(in, voice, where, out);
  });
}

// ---------------------------------------------------------------------------
// Which sounds get a subtitle, and who speaks (findings/63 s.13)
// ---------------------------------------------------------------------------
// The designer's names look like character\<language>\<folder>\<file>.wav.
struct Kind {
  bool in_scope = false;
  std::string folder;  // the speaker folder ("akuaku", "coco", ...)
  std::string file;    // the file name without ".wav"
};

Kind KindOf(const std::string& name) {
  Kind k;
  std::vector<std::string_view> parts;
  std::string_view rest(name);
  for (size_t p; (p = rest.find('\\')) != std::string_view::npos; rest.remove_prefix(p + 1)) {
    parts.push_back(rest.substr(0, p));
  }
  parts.push_back(rest);
  if (parts.size() < 3 || parts[0] != "character") return k;  // not a voice archive sound
  k.folder = std::string(parts[2]);
  std::string_view file = parts.back();
  if (file.ends_with(".wav")) file.remove_suffix(4);
  k.file = std::string(file);
  const bool cutscene = k.folder == "nis";              // in-engine cutscene tracks
  const bool aku = k.folder == "akuaku";                // Aku Aku
  const bool tutorial = k.folder == "tutorial";         // the tutorial voice
  const bool story = file.starts_with("ingame");        // NPC / story lines
  const bool loudspeaker = file.starts_with("loudspeaker");  // Cortex's announcements
  k.in_scope = cutscene || aku || tutorial || story || loudspeaker;
  return k;
}

// The speaker's name, only where the folder names the character for sure
// (official names; the NPCs' are still (name TBD), findings/63 s.13.2, so
// they get none; nor do the tutorial voice and the cutscene tracks, whose
// lines can have several speakers).
std::u16string SpeakerOf(const Kind& k) {
  static const std::unordered_map<std::string, std::u16string> kNames = {
      {"akuaku", u"Aku Aku"}, {"coco", u"Coco"},   {"crunch", u"Crunch"},
      {"cortex", u"Cortex"},  {"ukauka", u"Uka Uka"}, {"nina", u"Nina"},
  };
  const auto it = kNames.find(k.folder);
  return it == kNames.end() ? std::u16string() : it->second;
}

// ---------------------------------------------------------------------------
// 3. The lines on screen
// ---------------------------------------------------------------------------
struct Line {
  uint64_t id = 0;
  // Which subtitle this is, for the drawing's fades and pages (section 4):
  // every queued line gets its own number (g_next_uid); a movie's timed line
  // is named by the movie and its place in the file (MovieUid). 0 = a sample.
  uint64_t uid = 0;
  std::u16string speaker;
  // The name's colour (speakers.tsv via ColourOf), 0 = the yellow. Drawn
  // only while subtitles_speaker_colours is on (read at drawing time).
  ImU32 speaker_colour = 0;
  std::u16string text;
  Clock::time_point start;
  Clock::time_point end;  // with the linger; moved earlier by a cut
  double spoken = 0;      // how long its voice speaks, seconds
  double age = 0;         // how long ago it began (filled for the drawing: LinesNow)
};
std::mutex g_mutex;
std::vector<Line> g_lines;  // oldest first; a cue's line may start in the future
uint64_t g_next_uid = 1;    // under g_mutex; the next queued line's uid

// A movie's n-th timed line's uid: the movie key's FNV-1a hash with the
// number mixed in, top bit set (never equal to a queued line's counter).
uint64_t MovieUid(const std::string& movie, size_t n) {
  uint64_t h = 1469598103934665603ull;
  for (char c : movie) h = (h ^ uint8_t(c)) * 1099511628211ull;
  h = (h ^ uint64_t(n)) * 1099511628211ull;
  return h | (1ull << 63);
}

// The Bink movie playing now (voice_trace.cpp's frame-end watcher, main
// thread): its key and its clock (seconds from its first frame).
std::string g_movie;  // "" = none
double g_movie_time = 0;

Clock::time_point After(Clock::time_point t, double seconds) {
  return t + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
}

}  // namespace

bool On() { return g_on; }

void NoteMenuFrame() { g_menu_seen_ms.store(NowMs(), std::memory_order_relaxed); }

namespace {

// The text language's code ("pt-br"): the language the game runs in
// (Options -> Language -> Text, language.h RunningText). It is fixed for
// the session (a change there restarts the game), so the subtitles follow
// it from the next start; no separate subtitle language exists.
std::string TextCode() {
  const auto& langs = language::TextLanguages();
  const int running = language::RunningText();
  return running >= 0 && running < int(langs.size()) ? langs[size_t(running)].key : "en-us";
}

// THE COLOURS FILE (findings/63 s.26): subtitles/speakers.tsv (the
// player's own <user>/subtitles/speakers.tsv wins whole, as for the texts),
// one line per character:
//   <speaker's English name, as in en.tsv>  TAB  #RRGGBB  [TAB  <name to show>]
// A name not in it keeps the yellow; so does every name with
// subtitles_speaker_colours off. One list for every language: a cue's
// colour is looked up by its English name (Cue::speaker_key).
void ReadColourLines(std::istream& in, const std::string& where, Texts& out) {
  std::string line;
  size_t skipped = 0;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line[0] == '#') continue;
    const size_t tab = line.find('\t');
    if (tab == std::string::npos) { ++skipped; continue; }
    std::string hex = line.substr(tab + 1), shown;
    if (const size_t next = hex.find('\t'); next != std::string::npos) {
      shown = hex.substr(next + 1);
      hex.resize(next);
    }
    if (!hex.empty() && hex[0] == '#') hex.erase(0, 1);
    uint32_t rgb = 0;
    bool ok = hex.size() == 6;
    for (char c : hex) {
      const int d = c >= '0' && c <= '9' ? c - '0'
                    : c >= 'a' && c <= 'f' ? c - 'a' + 10
                    : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                           : -1;
      if (d < 0) { ok = false; break; }
      rgb = (rgb << 4) | uint32_t(d);
    }
    if (!ok) { ++skipped; continue; }
    out.colours[Utf16(line.substr(0, tab))] =
        IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, 0xFF);
    if (!shown.empty()) out.shown_names[Utf16(line.substr(0, tab))] = NameText(shown);
  }
  REXLOG_INFO("Subtitles: {} speaker colour(s) from {}{}", out.colours.size(), where,
              skipped ? fmt::format(" ({} line(s) not understood)", skipped) : "");
}
void ReadColours(Texts& out) {
  const std::filesystem::path path = FileFor("speakers.tsv");
  if (std::ifstream in(path, std::ios::binary); in) ReadColourLines(in, path.string(), out);
  ForEachMod("speakers.tsv",
             [&](std::istream& in, const std::string& where) { ReadColourLines(in, where, out); });
}

// The English speakers of every key's cues, in order, taken right after
// en.tsv is read (the language's file then REPLACES a key's cues).
struct EnglishSpeakers {
  std::unordered_map<uint64_t, std::vector<std::u16string>> sounds;
  std::unordered_map<std::string, std::vector<std::u16string>> movies;
};
EnglishSpeakers SpeakersOf(const Texts& data) {
  EnglishSpeakers en;
  for (const auto& [id, cues] : data.sound_cues) {
    for (const Cue& c : cues) en.sounds[id].push_back(c.speaker);
  }
  for (const auto& [key, cues] : data.movie_cues) {
    for (const Cue& c : cues) en.movies[key].push_back(c.speaker);
  }
  return en;
}

// After the language's file: every translated speaker name -> its English
// name, learnt from the cues at the same place of the same key in both
// files (the n-th cue of a key in pt-br.tsv against the n-th in en.tsv:
// a translation keeps the pieces in order). The first pair seen wins; a
// name never paired keeps itself (it may be English already). Then every
// cue's speaker_key is set from that map, so the colour follows the
// character even where a translation cut a key into other pieces.
void LinkSpeakers(const EnglishSpeakers& en, Texts& data) {
  std::unordered_map<std::u16string, std::u16string> english_of;
  auto pair = [&](const std::vector<Cue>& cues, const std::vector<std::u16string>& english) {
    for (size_t n = 0; n < cues.size() && n < english.size(); ++n) {
      if (!cues[n].speaker.empty() && !english[n].empty()) english_of.emplace(cues[n].speaker, english[n]);
    }
  };
  for (const auto& [id, cues] : data.sound_cues) {
    if (const auto it = en.sounds.find(id); it != en.sounds.end()) pair(cues, it->second);
  }
  for (const auto& [key, cues] : data.movie_cues) {
    if (const auto it = en.movies.find(key); it != en.movies.end()) pair(cues, it->second);
  }
  auto link = [&](std::vector<Cue>& cues) {
    for (Cue& c : cues) {
      const auto it = english_of.find(c.speaker);
      c.speaker_key = it != english_of.end() ? it->second : c.speaker;
    }
  };
  for (auto& [id, cues] : data.sound_cues) link(cues);
  for (auto& [key, cues] : data.movie_cues) link(cues);
}

// A speaker's name colour from the colours file, 0 = none (the yellow).
// First by the speaker's English name; then, for a voice line, by its
// SPEAKER FOLDER: a "folder:<name>" line of speakers.tsv, the folder's
// trailing digits dropped, so labrat1 ... labrat6 (the six voices of one
// enemy kind) share "folder:labrat". The common enemies' lines (combat
// barks, findings/63 s.13) have no speaker names in the text files yet:
// keyed by folder, their colours hold whatever names they are given later
// (findings/63 s.26).
ImU32 ColourOf(const Texts& data, const std::u16string& speaker_key, std::string_view folder = {}) {
  if (!speaker_key.empty()) {
    if (const auto it = data.colours.find(speaker_key); it != data.colours.end()) return it->second;
  }
  while (!folder.empty() && folder.back() >= '0' && folder.back() <= '9') folder.remove_suffix(1);
  if (folder.empty()) return 0;
  const auto it = data.colours.find(Utf16("folder:" + std::string(folder)));
  return it == data.colours.end() ? 0 : it->second;
}

// The name to show for a speaker: speakers.tsv's own one, or as written.
const std::u16string& ShownName(const Texts& data, const std::u16string& speaker_key, const std::u16string& speaker) {
  const auto it = data.shown_names.find(speaker_key);
  return it == data.shown_names.end() ? speaker : it->second;
}

// Reads every file into a new set and publishes it. `english` / `own` say
// which text files were there.
void Load(bool* english, bool* own) {
  const std::string code = TextCode();
  auto data = std::make_shared<Texts>();
  // English first, then the language's own file over it (its lines replace
  // English ones key by key; what it doesn't have stays English).
  *english = ReadTexts("en", *data);
  const EnglishSpeakers en = SpeakersOf(*data);  // before the language's file replaces them
  *own = code != "en" && ReadTexts(code, *data);
  if (*own) LinkSpeakers(en, *data);
  ReadColours(*data);
  // Then the voice language's own times over theirs (timing/<voice>.tsv).
  ApplyVoiceTimes(*data);
  std::lock_guard<std::mutex> lock(g_mutex);
  g_data = std::move(data);
}

// THE WATCHER: once a second, the files the subtitles come from (both
// places of each: a player's own copy can appear or go too) are compared
// with what was read; any newer, new or gone file = everything read again
// (Load), so a line saved in the subtitle editor shows the next time it
// plays, without restarting. Lines already on screen keep their words.
// A stamp = the file's write time, or "none".
std::vector<std::filesystem::path> WatchedFiles() {
  std::vector<std::filesystem::path> names = {"en.tsv", "speakers.tsv"};
  if (const std::string code = TextCode(); code != "en") names.push_back(code + ".tsv");
  if (const std::string voice = VoiceKey(); !voice.empty()) {
    names.push_back(std::filesystem::path("timing") / (voice + ".tsv"));
  }
  std::vector<std::filesystem::path> files;
  for (const auto& name : names) {
    files.push_back(game_folder::UserFolder() / "subtitles" / name);
    files.push_back(ShippedFolder() / name);
    // The mods that are folders (one being worked on).
    for (auto& path : mods::PathsToWatch("subtitles/" + name.generic_string())) files.push_back(std::move(path));
  }
  return files;
}
std::vector<std::filesystem::file_time_type> Stamps(const std::vector<std::filesystem::path>& files) {
  std::vector<std::filesystem::file_time_type> out;
  for (const auto& f : files) {
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(f, ec);
    out.push_back(ec ? std::filesystem::file_time_type::min() : t);
  }
  return out;
}
void Watch() {
  const std::vector<std::filesystem::path> files = WatchedFiles();
  auto seen = Stamps(files);
  while (true) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    auto now = Stamps(files);
    if (now == seen) continue;
    // A file being saved (the editor writes a temporary file and renames
    // it; another program may write in place): wait for it to settle.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    now = Stamps(files);
    seen = now;
    bool english = false, own = false;
    Load(&english, &own);
    REXLOG_INFO("Subtitles: reloaded (a subtitle file changed)");
  }
}

}  // namespace

void Start() {
  bool english = false, own = false;
  Load(&english, &own);
  const std::string code = TextCode();
  // A language without its own file shows English (the fallback); with
  // neither, nothing (never an empty box or a sound's name: the placeholders
  // are a developer option).
  if (!english && !own) {
    REXLOG_INFO("Subtitles: no text file in {} or {} ({}.tsv or en.tsv){}",
                (game_folder::UserFolder() / "subtitles").string(), ShippedFolder().string(), code,
                REXCVAR_GET(subtitles_placeholders) ? "; placeholders shown" : "");
  } else if (!own && code != "en" && code != "en-us") {
    REXLOG_INFO("Subtitles: no {}.tsv, English lines shown", code);
  }
  g_on = english || own || REXCVAR_GET(subtitles_placeholders) || REXCVAR_GET(debug_subtitle_clock);
  REXLOG_INFO("Subtitles: {} (shown: {})", g_on ? "following the voices and movies" : "nothing to show",
              REXCVAR_GET(subtitles) ? "on" : "off");
  // Watched only when the voices are followed (decided here, at start-up).
  if (g_on) std::thread(Watch).detach();
}

void OnVoiceStart(uint64_t id, const std::string& name, double seconds) {
  if (!g_on) return;
  const Kind k = KindOf(name);
  if (!k.in_scope) return;
  const Clock::time_point now = Clock::now();
  const bool speakers = REXCVAR_GET(subtitles_speakers);
  std::shared_ptr<const Texts> data;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    data = g_data;
  }
  std::vector<Line> add;
  if (const auto cues = data->sound_cues.find(id); cues != data->sound_cues.end()) {
    // A sound with several lines (an in-engine cutscene track): each at its
    // time inside the sound, never past the sound's end.
    for (const Cue& c : cues->second) {
      Line line;
      line.id = id;
      line.text = c.text;
      if (speakers) {
        line.speaker = ShownName(*data, c.speaker_key, c.speaker);
        line.speaker_colour = ColourOf(*data, c.speaker_key, k.folder);
      }
      line.start = After(now, c.start);
      line.spoken = std::min(c.end, seconds) - c.start;
      line.end = After(now, std::min(c.end, seconds) + LingerSeconds());
      if (line.end > line.start) add.push_back(std::move(line));
    }
  } else {
    Line line;
    line.id = id;
    if (const auto it = data->texts.find(id); it != data->texts.end()) {
      line.text = it->second;
      if (speakers) {
        line.speaker = SpeakerOf(k);  // the official English names: their own colour keys
        line.speaker_colour = ColourOf(*data, line.speaker, k.folder);
        line.speaker = ShownName(*data, line.speaker, line.speaker);
      }
    } else if (REXCVAR_GET(subtitles_placeholders)) {
      // Test text: no words of the game, only where the line comes from.
      line.text = Utf16("[" + k.folder + "] " + k.file);
    } else {
      return;  // nothing to show (never an invented line)
    }
    line.start = now;
    line.spoken = seconds;
    line.end = After(now, seconds + LingerSeconds());
    add.push_back(std::move(line));
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  for (Line& l : add) {
    l.uid = g_next_uid++;
    g_lines.push_back(std::move(l));
  }
}

void DebugLine(double seconds, const std::string& text) {
  Line line;
  line.id = 0;  // no sound: never cut
  // "[Aku Aku] text" = with that speaker's name.
  std::string words = text;
  if (const size_t end = words.find("] "); words.starts_with('[') && end != std::string::npos) {
    line.speaker = NameText(words.substr(1, end - 1));
    words.erase(0, end + 2);
  }
  line.text = TextOf(words);
  line.start = Clock::now();
  line.spoken = seconds;
  line.end = After(line.start, seconds + LingerSeconds());
  std::lock_guard<std::mutex> lock(g_mutex);
  g_on = true;  // a test line shows even without a text file
  line.uid = g_next_uid++;
  g_lines.push_back(std::move(line));
}

void OnVoiceCut(uint64_t id) {
  if (!g_on) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  // Paused: the lines' clock stands at the moment of the pause.
  const Clock::time_point now = g_paused ? g_paused_at : Clock::now();
  // The line on screen ends now; its later cues never come.
  std::erase_if(g_lines, [&](const Line& l) { return l.id == id && l.start > now; });
  for (Line& l : g_lines) {
    if (l.id == id) l.end = std::min(l.end, now);
  }
}

void OnTalkSkipped() {
  if (!g_on) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  const Clock::time_point now = g_paused ? g_paused_at : Clock::now();
  // Every line goes: a villager only speaks with everybody else silenced
  // (the step that makes them speak fades all speech out first). Without this
  // a SHORT line's subtitle stayed for its full length: a cut is only noticed
  // from the decoder when the line wasn't fully decoded yet (> 4.5 s).
  std::erase_if(g_lines, [&](const Line& l) { return l.start > now; });
  for (Line& l : g_lines) l.end = std::min(l.end, now);
}

void OnMovie(const std::string& name, double seconds) {
  if (!g_on) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_movie = MovieKey(name);
  g_movie_time = seconds;
}

void OnMovieEnd() {
  if (!g_on) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_movie.clear();  // skipped or played out: its lines go at once
}

// ---------------------------------------------------------------------------
// 4. What stands on screen, and drawing it (findings/63 s.29)
// ---------------------------------------------------------------------------
namespace {

constexpr float kCapHeights[3] = {15.0f, 20.0f, 27.0f};  // a capital's height at 720p
constexpr float kSmallest720 = 12.0f;   // a capital, in a line shrunk to fit (Fitted)
constexpr float kWidthShare = 0.84f;    // the widest row, of the game's screen (its most letters: layout.h)
constexpr ImU32 kTextColour = IM_COL32(0xFF, 0xFF, 0xFF, 0xFF);
constexpr ImU32 kSpeakerColour = IM_COL32(0xFF, 0xD9, 0x40, 0xFF);  // the menus' selected yellow
constexpr ImU32 kOutlineColour = IM_COL32(0, 0, 0, 220);

// WHERE THE LOWEST ROW ENDS (rows of a 720-row picture): 13 % above the
// bottom, the same in play and in every movie, cutscene and conversation, and
// clear of "Skip" in the corner (its letters begin at row 638; ui/hud_scale.h
// kSkipCorner), so nothing jumps when that comes. With players 3-4's HUD up a
// conversation's "Skip" stands higher (from row 612, SkipBesideHud).
constexpr float kBottom720 = 628.0f, kBesideHudBottom720 = 602.0f;
// The game's message bar at the bottom centre (achievements.h BarOnScreen):
// our card's glass begins at row 589.5, the game's own wide glass at 517.5.
constexpr float kCardTop720 = 589.5f, kWideBarTop720 = 517.5f, kBarGap720 = 10.0f;
constexpr int32_t kFirstCutsceneState = 517, kLastCutsceneState = 729;  // front end: 3D cutscenes (native_renderer.cpp)

// THE FADES, seconds. A line appears fast (it is being spoken) and leaves
// softly; one that makes room for the next leaves fast, and the next comes
// only when it is gone: that short gap (~0.1 s) shows the eye that the words
// have changed.
constexpr float kFadeIn = 0.10f, kFadeOut = 0.30f, kMakeRoom = 0.08f, kMenuFade = 0.12f;
constexpr float kLiftRate = 14.0f;  // up above the message bar: an exponential follow, 95 % in 0.2 s
// A speaker's name comes back after this long WITHOUT ANY LINE on screen, even
// if nobody else spoke. (Until 2026-12-26 it counted from the last time the name
// was shown: somebody talking for longer than that was named again in between.)
constexpr float kNameAgainSeconds = 20.0f;

// --- The two canvases ---------------------------------------------------------
// Everything is laid out in "canvas units" and drawn through this: IN THE
// GAME'S PICTURE (GameCanvas: draws added to the frame the native renderer
// records, over the HUD and menus) or OVER IT (OverlayCanvas: the window's
// ImGui layer), where the first isn't possible. Same letters, same places.
struct Picture {  // a button picture (BUTTON TAGS above), in font pixels
  uint32_t image_width = 0, image_height = 0;
  std::vector<uint8_t> rgba;
  float width = 0, height = 0, advance = 0;
  // Made on first use, one per canvas.
  std::unique_ptr<rex::ui::ImmediateTexture> overlay;
  native::GuestTexture game;
  bool game_tried = false;
};
struct Quad {
  float x0, y0, x1, y1, u0, v0, u1, v1;
};
class Canvas {
 public:
  virtual ~Canvas() = default;
  // A page of the font, one of its two layers.
  virtual void Letter(uint32_t page, bool fill, const Quad& q, ImU32 colour) = 0;
  virtual void Button(Picture& picture, const Quad& q, ImU32 colour) = 0;
  virtual void Box(float x0, float y0, float x1, float y1, float radius, ImU32 colour) = 0;
  // What is drawn from here on lies over what was drawn before.
  virtual void NextLayer() {}
  float pixel = 1.0f;  // one real pixel of what is drawn into, in canvas units
  float Snap(float v) const { return std::round(v / pixel) * pixel; }
};

class OverlayCanvas : public Canvas {
 public:
  struct Pages {
    std::unique_ptr<rex::ui::ImmediateTexture> fill, outline;
  };
  OverlayCanvas(ImDrawList* list, rex::ui::ImmediateDrawer* immediate, game_font::Font& font, std::vector<Pages>& pages)
      : list_(list), immediate_(immediate), font_(font), pages_(pages) {}
  void Letter(uint32_t page, bool fill, const Quad& q, ImU32 colour) override {
    if (!immediate_) return;
    if (pages_.size() <= page) pages_.resize(page + 1);
    auto& slot = fill ? pages_[page].fill : pages_[page].outline;
    if (!slot) {
      const game_font::PageLayers& l = font_.Layers(page);
      slot = immediate_->CreateTexture(l.width, l.height, rex::ui::ImmediateTextureFilter::kLinear, false,
                                       fill ? l.fill.data() : l.outline.data());
    }
    Image(slot.get(), q, colour);
  }
  void Button(Picture& p, const Quad& q, ImU32 colour) override {
    if (!immediate_) return;
    if (!p.overlay) {
      p.overlay = immediate_->CreateTexture(p.image_width, p.image_height, rex::ui::ImmediateTextureFilter::kLinear,
                                            false, p.rgba.data());
    }
    Image(p.overlay.get(), q, colour);
  }
  void Box(float x0, float y0, float x1, float y1, float radius, ImU32 colour) override {
    list_->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), colour, radius);
  }

 private:
  void Image(rex::ui::ImmediateTexture* t, const Quad& q, ImU32 colour) {
    if (!t) return;
    list_->AddImage(ImTextureID(reinterpret_cast<uintptr_t>(t)), ImVec2(q.x0, q.y0), ImVec2(q.x1, q.y1),
                    ImVec2(q.u0, q.v0), ImVec2(q.u1, q.v1), colour);
  }
  ImDrawList* list_;
  rex::ui::ImmediateDrawer* immediate_;
  game_font::Font& font_;
  std::vector<Pages>& pages_;
};

// The box's corner for the game's picture: a white square with one rounded
// corner (top left), its edge soft over one pixel.
constexpr uint32_t kCornerTexels = 16;
std::vector<uint8_t> MakeCorner() {
  std::vector<uint8_t> rgba(size_t(kCornerTexels) * kCornerTexels * 4, 255);
  const float r = float(kCornerTexels) - 1.0f;
  for (uint32_t y = 0; y < kCornerTexels; ++y) {
    for (uint32_t x = 0; x < kCornerTexels; ++x) {
      const float d = std::hypot(r - float(x), r - float(y));
      rgba[(size_t(y) * kCornerTexels + x) * 4 + 3] = uint8_t(std::clamp(r + 0.5f - d, 0.0f, 1.0f) * 255 + 0.5f);
    }
  }
  return rgba;
}

class GameCanvas : public Canvas {
 public:
  struct Textures {
    struct Page {
      native::GuestTexture fill, outline;
      bool fill_tried = false, outline_tried = false;
    };
    std::vector<Page> pages;
    native::GuestTexture corner;
    bool corner_tried = false;
  };
  GameCanvas(game_font::Font& font, Textures& textures, float width, float height, float real_pixel)
      : font_(font), textures_(textures), width_(width), height_(height) {
    pixel = real_pixel;
  }
  void Letter(uint32_t page, bool fill, const Quad& q, ImU32 colour) override {
    if (textures_.pages.size() <= page) textures_.pages.resize(page + 1);
    Textures::Page& p = textures_.pages[page];
    bool& tried = fill ? p.fill_tried : p.outline_tried;
    native::GuestTexture& t = fill ? p.fill : p.outline;
    if (!tried) {
      tried = true;
      const game_font::PageLayers& l = font_.Layers(page);
      Made(native::MakeGuestPicture(l.width, l.height, fill ? l.fill.data() : l.outline.data(), &t));
    }
    Add(t, q, colour);
  }
  void Button(Picture& p, const Quad& q, ImU32 colour) override {
    if (!p.game_tried) {
      p.game_tried = true;
      Made(native::MakeGuestPicture(p.image_width, p.image_height, p.rgba.data(), &p.game));
    }
    Add(p.game, q, colour);
  }
  void Box(float x0, float y0, float x1, float y1, float r, ImU32 colour) override {
    if (!textures_.corner_tried) {
      textures_.corner_tried = true;
      Made(native::MakeGuestPicture(kCornerTexels, kCornerTexels, MakeCorner().data(), &textures_.corner));
    }
    x0 = Snap(x0), y0 = Snap(y0), x1 = Snap(x1), y1 = Snap(y1), r = Snap(r);
    // 3 x 3 pieces: the corners from the picture (mirrored), the rest from
    // its solid inside.
    constexpr float in = (float(kCornerTexels) - 0.5f) / float(kCornerTexels);
    const float xs[4] = {x0, x0 + r, x1 - r, x1}, ys[4] = {y0, y0 + r, y1 - r, y1};
    const float from[3] = {0, in, in}, to[3] = {in, in, 0};
    for (int j = 0; j < 3; ++j) {
      for (int i = 0; i < 3; ++i) {
        Add(textures_.corner, Quad{xs[i], ys[j], xs[i + 1], ys[j + 1], from[i], from[j], to[i], to[j]}, colour);
      }
    }
  }
  void NextLayer() override { layer_ = batches_.size(); }

  // Everything into the frame being recorded (recorder.h AddOwnDraw).
  void Flush() {
    native::DrawCommand d;
    d.material = native::Material::kSimple;
    d.topology = native::Topology::kTriangleList;
    d.layout.stride = 24;  // position 3 floats, colour (D3DCOLOR), uv 2 floats
    d.layout.colour = 12;
    d.layout.uv = 16;
    std::fill(std::begin(d.mvp), std::end(d.mvp), 0.0f);  // canvas units -> D3D clip (y up)
    d.mvp[0] = 2.0f / width_;
    d.mvp[5] = -2.0f / height_;
    d.mvp[10] = 1.0f;
    d.mvp[12] = -1.0f;
    d.mvp[13] = 1.0f;
    d.mvp[15] = 1.0f;
    d.textured = true;
    d.blend = native::Blend{true, 0, 6, 7};  // src alpha, 1 - src alpha
    d.colour_mask = 0x7;
    d.texture_sampler.address_u = d.texture_sampler.address_v = 2;  // clamp to edge
    d.texture_sampler.linear = d.texture_sampler.min_linear = true;
    for (const Batch& b : batches_) {
      d.texture = b.texture;
      native::recorder::AddOwnDraw(d, b.words.data(), uint32_t(b.words.size() / 6));
    }
  }

 private:
  struct Batch {
    native::GuestTexture texture;
    std::vector<uint32_t> words;
  };
  void Made(bool ok) {
    if (!ok) REXLOG_WARN("Subtitles: no guest memory for a picture of the letters");
  }
  void Add(const native::GuestTexture& t, const Quad& q, ImU32 colour) {
    if (!t.present()) return;
    Batch* batch = nullptr;
    for (size_t i = layer_; i < batches_.size(); ++i) {
      if (batches_[i].texture.fetch[1] == t.fetch[1]) batch = &batches_[i];
    }
    if (!batch) batch = &batches_.emplace_back(Batch{t, {}});
    const uint32_t argb = ((colour >> IM_COL32_A_SHIFT) & 0xFF) << 24 | ((colour >> IM_COL32_R_SHIFT) & 0xFF) << 16 |
                          ((colour >> IM_COL32_G_SHIFT) & 0xFF) << 8 | ((colour >> IM_COL32_B_SHIFT) & 0xFF);
    const float v[6][4] = {{q.x0, q.y0, q.u0, q.v0}, {q.x1, q.y0, q.u1, q.v0}, {q.x1, q.y1, q.u1, q.v1},
                           {q.x0, q.y0, q.u0, q.v0}, {q.x1, q.y1, q.u1, q.v1}, {q.x0, q.y1, q.u0, q.v1}};
    const auto word = [&](float f) {
      uint32_t w;
      std::memcpy(&w, &f, 4);
      batch->words.push_back(w);
    };
    for (const auto& p : v) {
      word(p[0]), word(p[1]), word(0.5f);
      batch->words.push_back(argb);
      word(p[2]), word(p[3]);
    }
  }
  game_font::Font& font_;
  Textures& textures_;
  float width_, height_;
  std::vector<Batch> batches_;
  size_t layer_ = 0;  // batches before this one belong to a layer below
};

// One piece of a drawn row: a run of characters in one colour.
struct Run {
  std::u16string text;
  ImU32 colour;
};
using Row = std::vector<Run>;

// --- The presenter --------------------------------------------------------------
// Decides what stands on screen each frame and draws it on a canvas. ONE for
// both canvases (g_presenter, under g_present_mutex), so a line looks and
// fades the same whichever draws it.
class Presenter {
 public:
  // `game` = the game's 16:9 screen in canvas units.
  void Draw(Canvas& canvas, const widescreen::Rect& game) {
    if (game.w <= 0 || game.h <= 0 || !FontReady()) return;
    canvas_ = &canvas;
    pic_ = game;
    unit_ = game.h / 720.0f;
    const Clock::time_point now = Clock::now();
    // Never more than 0.1 s: a hitch would jump the fades.
    const float dt = std::clamp(std::chrono::duration<float>(now - last_draw_).count(), 0.0f, 0.1f);
    last_draw_ = now;

    const bool in_level = more_players::InPlay();
    const bool menu = in_level && (NowMs() - g_menu_seen_ms.load(std::memory_order_relaxed) < 200 ||
                                   options_menu::Open());
    UpdatePause(menu, in_level);
    if (DrawOptions()) return;

    std::string movie;
    double movie_time = 0;
    const std::vector<Line> shown = LinesNow(&movie, &movie_time);
    // THE DEVELOPER CLOCK (debug_subtitle_clock): the movie's name and time.
    if (REXCVAR_GET(debug_subtitle_clock) && !movie.empty()) DrawClock(movie, movie_time);

    if (!g_on || !REXCVAR_GET(subtitles)) {
      entries_.clear();
      return;
    }
    // UNDER A MENU the lines are hidden (they lay over its last rows and its
    // button prompts) and stand still; after it they are back as they were.
    menu_alpha_ = std::clamp(menu_alpha_ + (menu ? -dt : dt) / kMenuFade, 0.0f, 1.0f);
    SetScale(kCapHeights[std::clamp(int(REXCVAR_GET(subtitles_size)), 0, 2)]);
    if (!menu) Step(shown, dt);
    if (entries_.empty()) return;
    if (!menu) MoveBase(dt);
    const float full = scale_;
    for (const Entry& e : entries_) {
      if (e.waits) continue;
      scale_ = full * e.shrink;
      DrawBlock(e.rows, base_, Eased(e.alpha) * Eased(menu_alpha_));
    }
    scale_ = full;
  }

 private:
  // One line (one page of it) on screen.
  struct Entry {
    uint64_t uid = 0;
    size_t page = 0;
    std::vector<Row> rows;
    float shrink = 1;      // its letters' size (Fitted)
    bool named = false;    // its first page carries the speaker's name
    bool leaving = false;  // fading out
    bool replaced = false;  // ... to make room for the next: fast
    bool waits = false;    // not begun: the one before is still leaving
    float alpha = 0;
  };

  // The pause's bookkeeping (g_paused), once per drawn frame. `menu` = the
  // pause menu or Options over a level now; `in_level` = a level is played.
  void UpdatePause(bool menu, bool in_level) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const Clock::time_point now = Clock::now();
    if (menu && !g_paused) {
      g_paused = true;
      g_paused_at = now;
    } else if (!menu && g_paused) {
      g_paused = false;
      // Back to play (the level's GameRunning state 489, or a 3D cutscene
      // 517-729 that the pause stood over) = the clocks go on from where they
      // stopped. Anything else (Quit Game, a level exit) = gone at once.
      const int state = int(fight_tree::CurrentFrontEnd().state);
      const bool resumed =
          in_level && (state == 489 || (state >= kFirstCutsceneState && state <= kLastCutsceneState));
      if (resumed) {
        const auto paused_for = now - g_paused_at;
        for (Line& l : g_lines) {
          l.start += paused_for;
          l.end += paused_for;
        }
      } else {
        g_lines.clear();
        entries_.clear();
      }
      REXLOG_INFO("Subtitles: pause over after {} ms (front end state {}): lines {}",
                  std::chrono::duration_cast<std::chrono::milliseconds>(now - g_paused_at).count(), state,
                  resumed ? "go on" : "cleared");
    }
    // A level left (Quit Game from anywhere, the game over): nothing of it stays.
    if (was_in_level_ && !in_level) {
      g_lines.clear();
      entries_.clear();
      last_speaker_.clear();
    }
    was_in_level_ = in_level;
  }

  // Every line between its start and its end (the linger included), oldest
  // first, with how long it has been spoken.
  std::vector<Line> LinesNow(std::string* movie, double* movie_time) {
    std::vector<Line> shown;
    std::lock_guard<std::mutex> lock(g_mutex);
    const Clock::time_point now = g_paused ? g_paused_at : Clock::now();
    *movie = g_movie;
    *movie_time = g_movie_time;
    // A movie's lines at its own clock (it stops when the movie pauses).
    if (!g_movie.empty()) {
      if (const auto cues = g_data->movie_cues.find(g_movie); cues != g_data->movie_cues.end()) {
        for (size_t n = 0; n < cues->second.size(); ++n) {
          const Cue& c = cues->second[n];
          if (g_movie_time < c.start || g_movie_time >= c.end + LingerSeconds()) continue;
          Line line;
          line.uid = MovieUid(g_movie, n);
          line.text = c.text;
          line.age = g_movie_time - c.start;
          line.spoken = c.end - c.start;
          if (REXCVAR_GET(subtitles_speakers)) {
            line.speaker = ShownName(*g_data, c.speaker_key, c.speaker);
            line.speaker_colour = ColourOf(*g_data, c.speaker_key);
          }
          shown.push_back(std::move(line));
        }
      }
    }
    // (Arabic subtitles in the digits chosen; English ones under Arabic menus
    // keep theirs.)
    const auto digits = [](Line& l) {
      if (arabic::HasArabic(l.text)) l.text = arabic::OnScreen(l.text);
    };
    for (Line& l : shown) digits(l);
    std::erase_if(g_lines, [&](const Line& l) { return l.end <= now; });
    for (const Line& l : g_lines) {
      if (l.start > now) continue;
      shown.push_back(l);
      digits(shown.back());
      shown.back().age = std::chrono::duration<double>(now - l.start).count();
    }
    return shown;
  }

  // WHAT STANDS ON SCREEN: ONE line, the newest, always in the same place
  // (one at a time also when two voices overlap: two boxes over each other, or
  // one moving up for the other, pull the eye away from the game; playtest
  // 2026-12-25). The next line takes the place the moment it begins.
  void Step(const std::vector<Line>& shown, float dt) {
    const Line* const line = shown.empty() ? nullptr : &shown.back();
    if (!line) quiet_ += dt;  // (not counted under a menu: Step doesn't run then)
    Entry* was = nullptr;
    for (Entry& e : entries_) {
      if (e.leaving) continue;
      if (line && e.uid == line->uid) {
        was = &e;
      } else {
        e.leaving = true;
        e.replaced = line != nullptr;
      }
    }
    if (line) {
      const bool named = was ? was->named : NameNow(*line);
      quiet_ = 0;
      const Fit& fit = Fitted(*line, named);
      const std::vector<layout::Page>& pages = fit.pages;
      // The page being spoken: each has its letters' share of the voice's time.
      size_t page = 0;
      const double at = line->spoken > 0 ? line->age / line->spoken : 1.0;
      while (page + 1 < pages.size() && pages[page + 1].from <= at) ++page;
      if (!pages.empty()) {
        std::vector<Row> rows = RowsOf(*line, pages[page], named && page == 0);
        if (was && was->page == page) {
          was->shrink = fit.shrink;
          was->rows = std::move(rows);  // (the size, the device or the text file may have changed)
        } else {
          if (was) was->leaving = was->replaced = true;
          Entry e;
          e.uid = line->uid;
          e.page = page;
          e.named = named;
          e.shrink = fit.shrink;
          e.rows = std::move(rows);
          entries_.push_back(std::move(e));
        }
      }
    }
    // The fades.
    const bool making_room = std::any_of(entries_.begin(), entries_.end(),
                                         [](const Entry& e) { return e.leaving && e.replaced; });
    for (Entry& e : entries_) {
      if (e.leaving) {
        e.alpha -= dt / (e.replaced ? kMakeRoom : kFadeOut);
      } else {
        e.waits = e.alpha <= 0 && making_room;
        if (!e.waits) e.alpha = std::min(1.0f, e.alpha + dt / kFadeIn);
      }
    }
    std::erase_if(entries_, [](const Entry& e) { return e.leaving && (e.alpha <= 0 || e.waits); });
  }

  // THE SPEAKER'S NAME is said once: with the first line after somebody else
  // (or nobody) spoke, not in front of every sentence.
  bool NameNow(const Line& l) {
    const bool again = l.speaker != last_speaker_ || quiet_ > kNameAgainSeconds;
    last_speaker_ = l.speaker;
    return again && !l.speaker.empty();
  }

  // WHERE THE LINE STANDS (kBottom720), above the message bar while that is
  // up. Up at once (eased) when something comes; back down only while no line
  // is on screen.
  void MoveBase(float dt) {
    float row = hud_scale::SkipBesideHud() ? kBesideHudBottom720 : kBottom720;
    switch (achievements::BarOnScreen()) {
      case achievements::BarLook::kCard: row = std::min(row, kCardTop720 - kBarGap720 - hud_scale::MessageBarLiftPx()); break;
      case achievements::BarLook::kWideBar: row = std::min(row, kWideBarTop720 - kBarGap720 - hud_scale::MessageBarLiftPx()); break;
      case achievements::BarLook::kNone: break;
    }
    // (A boss's health bar stands there: above it, or above the card that does.)
    if (const float boss = hud_scale::BossBarTop720(); boss > 0) row = std::min(row, boss - kBarGap720);
    const bool nothing_yet = std::none_of(entries_.begin(), entries_.end(),
                                          [&](const Entry& e) { return e.alpha > dt / kFadeIn + 0.001f; });
    if (nothing_yet) base_row_ = row;
    else if (row < base_row_) base_row_ += (row - base_row_) * (1.0f - std::exp(-kLiftRate * dt));
    base_ = canvas_->Snap(pic_.y + base_row_ * unit_);
  }

  static float Eased(float a) {
    a = std::clamp(a, 0.0f, 1.0f);
    return a * a * (3.0f - 2.0f * a);
  }

  // THE OPTIONS SCREEN (options_menu.h Description, SubtitlePreview): the
  // selected row's description and its warning ("Note"), and on a subtitle
  // row a sample in the chosen look. All of it stands in the EMPTY BAND UNDER
  // THE GLASS (rows 622-714): at the bottom of the picture it lay over the
  // last rows and the button prompts, at the top over the scenery and the
  // cogs. No box there, only the letters' outline. Too long = smaller letters.
  bool DrawOptions() {
    constexpr float kTop720 = 624.0f, kBottom720 = 714.0f, kWidth720 = 630.0f;
    constexpr float kBiggest = 17.0f, kSmallest = 9.0f;  // capitals, 720p rows
    std::u16string description, warning;
    options_menu::Description(&description, &warning);
    const bool sample = options_menu::SubtitlePreview();
    if (!sample && description.empty() && warning.empty()) return false;
    float top = pic_.y + kTop720 * unit_;
    const float bottom = pic_.y + kBottom720 * unit_;
    if (sample) {
      Line line;
      if (REXCVAR_GET(subtitles_speakers)) {
        line.speaker = u"Aku Aku";
        std::lock_guard<std::mutex> lock(g_mutex);
        line.speaker_colour = ColourOf(*g_data, line.speaker);
        line.speaker = ShownName(*g_data, line.speaker, line.speaker);
      }
      line.text = tr(u"This is how the subtitles look.");
      SetScale(kCapHeights[std::clamp(int(REXCVAR_GET(subtitles_size)), 0, 2)]);
      std::vector<Row> rows(1);
      if (!line.speaker.empty()) rows[0].push_back(NameOf(line));
      rows[0].push_back({line.text, kTextColour});
      const float height = BlockHeight(1);
      DrawBlock(rows, top + height, 1.0f);
      top += height + 6.0f * unit_;
    }
    std::vector<Line> texts;
    if (!description.empty()) texts.emplace_back().text = std::move(description);
    if (!warning.empty()) {
      Line& line = texts.emplace_back();
      // TR: in front of a warning under an option's description (Options screen).
      line.speaker = tr(u"Note");
      line.text = std::move(warning);
    }
    if (texts.empty()) return true;
    for (Line& l : texts) l.text = arabic::OnScreen(l.text);  // (the digits chosen: arabic.h)
    std::vector<Row> rows;
    for (float cap = kBiggest; cap >= kSmallest; cap -= 0.5f) {
      SetScale(cap);
      rows.clear();
      for (const Line& l : texts) {
        const Run name = NameOf(l);
        const float indent = l.speaker.empty() ? 0.0f : Width(name.text);
        bool first = true;
        for (std::u16string& s : layout::Wrap(l.text, [&](std::u16string_view t) { return Width(t); },
                                              kWidth720 * unit_, indent)) {
          Row& row = rows.emplace_back();
          if (first && !l.speaker.empty()) row.push_back(name);
          row.push_back({std::move(s), kTextColour});
          first = false;
        }
      }
      if (top + BlockHeight(rows.size()) <= bottom) break;
    }
    DrawBlock(rows, top + BlockHeight(rows.size()), 1.0f, /*box=*/false);
    return true;
  }

  void DrawClock(const std::string& movie, double time) {
    SetScale(kCapHeights[0]);
    const int tenths = int(time * 10.0);
    const Row row{{Utf16(fmt::format("[{}] {:02d}:{:02d}.{}", movie, tenths / 600, (tenths / 10) % 60, tenths % 10)),
                   kTextColour}};
    for (int layer = 0; layer < 2; ++layer) {
      canvas_->NextLayer();
      DrawRow(row, canvas_->Snap(pic_.x + 12.0f * unit_), canvas_->Snap(pic_.y + 8.0f * unit_), layer, 1.0f);
    }
  }

  // --- Letters ---
  // `cap` = a capital's height in 720p rows.
  void SetScale(float cap) { scale_ = cap * unit_ / font_.cap_height(); }
  // Rows are this far apart (the font's cell has room above / below).
  float RowHeight() const { return font_.cell_height() * scale_ * 0.78f; }
  float BlockHeight(size_t rows) const {
    return rows ? RowHeight() * float(rows - 1) + font_.cell_height() * scale_ : 0.0f;
  }

  Run NameOf(const Line& l) const {
    const bool own = REXCVAR_GET(subtitles_speaker_colours) && l.speaker_colour != 0;
    return {l.speaker + u": ", own ? l.speaker_colour : kSpeakerColour};
  }
  // THE LINE IN TWO ROWS (layout.h: whole, never a third row): at the chosen size, or in
  // letters just small enough (the biggest ones, above all in 4:3; more than two full
  // rows of letters). Under kSmallest720 it is cut into pages at the chosen size after all.
  // Kept: worked out again only when something it depends on changes.
  struct Fit {
    std::vector<layout::Page> pages;
    float shrink = 1;
    std::u16string text;
    float indent = -1, widest = 0, whole = 0;
  };
  const Fit& Fitted(const Line& l, bool named) {
    const float indent = named ? Width(NameOf(l).text) : 0.0f, widest = pic_.w * kWidthShare, whole = Width(l.text);
    Fit& f = fit_;
    if (f.text == l.text && f.indent == indent && f.widest == widest && f.whole == whole) return f;
    f.text = l.text, f.indent = indent, f.widest = widest, f.whole = whole;
    const auto measure = [&](std::u16string_view t) { return Width(t); };
    f.shrink = 1;
    f.pages = layout::Pages(l.text, measure, widest, layout::kLettersARow, indent);
    const float cap = scale_ * font_.cap_height() / unit_;  // the letters' height now, 720p rows
    const int letters = std::max(layout::kLettersARow, int(l.text.size()) / 2 + 12);
    for (float s = 1.0f; f.pages.size() > 1 && s * cap >= std::min(kSmallest720, cap); s -= 0.04f) {
      std::vector<layout::Page> one = layout::Pages(l.text, measure, widest / s, letters, indent);
      if (one.size() != 1) continue;
      f.pages = std::move(one);
      f.shrink = s;
    }
    return f;
  }
  std::vector<Row> RowsOf(const Line& l, const layout::Page& page, bool name) const {
    std::vector<Row> rows;
    for (const std::u16string& s : page.rows) {
      Row& row = rows.emplace_back();
      if (name && rows.size() == 1) row.push_back(NameOf(l));
      row.push_back({s, kTextColour});
    }
    return rows;
  }

  // One block: the box, then the outline layer, then the letters, all at
  // `alpha` (0..1, a fade).
  void DrawBlock(const std::vector<Row>& rows, float bottom, float alpha, bool box = true) {
    if (rows.empty() || alpha <= 0.0f) return;
    const float height = BlockHeight(rows.size());
    const float top = canvas_->Snap(std::max(pic_.y, bottom - height));
    const int opacity = box && REXCVAR_GET(subtitles_background)
                            ? std::clamp(int(REXCVAR_GET(subtitles_background_opacity)), 0, 100)
                            : 0;
    canvas_->NextLayer();
    if (opacity > 0) {
      float widest = 0;
      for (const Row& r : rows) widest = std::max(widest, RowWidth(r));
      const float pad = 14.0f * unit_;  // the cells' own blank space pads it above and below
      const float cx = pic_.x + pic_.w * 0.5f;
      // (the cells have less blank room under a "y" than over a capital)
      canvas_->Box(cx - widest * 0.5f - pad, top, cx + widest * 0.5f + pad, top + height + 3.0f * unit_, 8.0f * unit_,
                   IM_COL32(0, 0, 0, int(std::lround(float(opacity) * 2.55f * alpha))));
    }
    for (int layer = 0; layer < 2; ++layer) {
      canvas_->NextLayer();
      float y = top;
      for (const Row& r : rows) {
        DrawRow(r, canvas_->Snap(pic_.x + (pic_.w - RowWidth(r)) * 0.5f), y, layer, alpha);
        y += RowHeight();
      }
    }
  }

  // One row from `pen`, its top at `y`: layer 0 = the dark outline, 1 = the letters.
  void DrawRow(const Row& r, float pen, float y, int layer, float alpha) {
    const bool own_signs = !HasArabic(r);
    for (const Run& run : arabic::InDrawingOrder(r)) {  // (Arabic rows: right to left)
      for (char16_t c : run.text) {
        // A BUTTON PICTURE (a tag, ReplaceTags): player 1's own picture of it,
        // with the letters, centred on the capitals' middle.
        if (prompt_icons::IsPromptGlyph(c)) {
          if (Picture* pic = PictureOf(c)) {
            if (layer == 1) {
              const float w = pic->width * scale_, h = pic->height * scale_;
              const float x0 = canvas_->Snap(pen), y0 = canvas_->Snap(y + (own_signs ? font_.cap_middle() : font_.arabic_middle()) * scale_ - h * 0.5f);
              canvas_->Button(*pic, Quad{x0, y0, x0 + w, y0 + h, 0, 0, 1, 1}, Faded(kTextColour, alpha));
            }
            pen += pic->advance * scale_;
          }
          continue;
        }
        const game_font::Glyph* g = GlyphOf(c, own_signs);
        if (!g) continue;
        if (g->width > 0) {
          const float x = pen + g->left * scale_;
          const float x0 = g->joined ? x : canvas_->Snap(x), y0 = canvas_->Snap(y + g->top * scale_);
          canvas_->Letter(g->page, layer == 1,
                          Quad{x0, y0, x0 + g->width * scale_, y0 + g->height * scale_, g->u0, g->v0, g->u1, g->v1},
                          Faded(layer == 0 ? kOutlineColour : run.colour, alpha));
        }
        pen += g->advance * scale_;
      }
    }
  }

  // IN ARABIC the font's digits and signs are fitted to the Arabic letters
  // (arabic.h NUMBERS IN ARABIC). A row without any Arabic (the subtitles are
  // English) takes the game's own, full size.
  static bool HasArabic(const Row& r) {
    return std::any_of(r.begin(), r.end(), [](const Run& run) { return arabic::HasArabic(run.text); });
  }
  const game_font::Glyph* GlyphOf(char16_t c, bool own_signs) const {
    if (own_signs) {
      if (const game_font::Glyph* g = font_.Find(arabic::OwnSign(c))) return g;
    }
    return font_.Find(c);
  }

  // A line's width: the font's advances (a button picture's own: PictureOf).
  float Width(std::u16string_view s) { return Width(s, !arabic::HasArabic(s)); }
  float Width(std::u16string_view s, bool own_signs) {
    float w = 0;
    for (char16_t c : s) {
      if (prompt_icons::IsPromptGlyph(c)) {
        if (const Picture* pic = PictureOf(c)) w += pic->advance;
      } else if (const game_font::Glyph* g = GlyphOf(c, own_signs)) {
        w += g->advance;
      }
    }
    return w * scale_;
  }
  float RowWidth(const Row& r) {
    const bool own_signs = !HasArabic(r);
    float w = 0;
    for (const Run& run : r) w += Width(run.text, own_signs);
    return w;
  }

  // Player 1's picture of prompt character `c` as it looks NOW (shared texts
  // follow player 1, as the game's hints), null if it isn't ready (the game's
  // fonts not read yet). Asked every frame for each picture on screen: a
  // change of device / binding / style shows at once. Kept once made: the few
  // buttons the lines name, in the looks used.
  Picture* PictureOf(char16_t c) {
    // The first player still in the game (2026-12-25: it was always player 1).
    const int player = prompt_icons::SharedLookPlayer();
    const std::string key = prompt_icons::PromptPictureKey(c, player);
    if (key.empty()) return nullptr;
    const std::string full = std::to_string(uint32_t(c)) + " " + key;
    auto it = pictures_.find(full);
    if (it == pictures_.end()) {
      prompt_icons::PromptPictureData data;
      Picture pic;
      if (prompt_icons::PromptPicture(c, player, &data) && data.width && data.height) {
        pic.image_width = data.width;
        pic.image_height = data.height;
        pic.rgba = std::move(data.rgba);
        pic.width = data.draw_width;
        pic.height = data.draw_height;
        // The game's pen step for the picture (its glyph record), less what a
        // narrowed picture gave up (the rotate arrow on keys, drawn square).
        const float record = font_.Measure(std::u16string(1, c));
        pic.advance = record > 0 ? record - (float(data.width) - data.draw_width) : pic.width;
        REXLOG_INFO("Subtitles: button picture U+{:04X} = {} ({}x{} px, drawn {:.0f}x{:.0f}, step {:.0f})",
                    uint32_t(c), data.key, data.width, data.height, pic.width, pic.height, pic.advance);
      }
      it = pictures_.emplace(full, std::move(pic)).first;  // (a failure is kept too: not retried)
    }
    return it->second.image_width ? &it->second : nullptr;
  }

  // A colour with its alpha scaled by `alpha` (0..1).
  static ImU32 Faded(ImU32 colour, float alpha) {
    if (alpha >= 1.0f) return colour;
    const uint32_t a = (colour >> IM_COL32_A_SHIFT) & 0xFF;
    const uint32_t faded = uint32_t(std::lround(float(a) * std::max(alpha, 0.0f)));
    return (colour & ~IM_COL32_A_MASK) | (faded << IM_COL32_A_SHIFT);
  }

  // The font, read on first use (as fps_overlay.cpp). A failure is final.
  bool FontReady() {
    if (font_.loaded()) return true;
    if (font_failed_ || !rex::Runtime::instance()) return false;
    font_failed_ = !font_.Load("Titans_Small");
    return !font_failed_;
  }

 public:
  game_font::Font& font() { return font_; }
  std::vector<OverlayCanvas::Pages> overlay_pages;
  GameCanvas::Textures game_textures;

 private:
  Canvas* canvas_ = nullptr;  // this Draw's
  game_font::Font font_;
  bool font_failed_ = false;
  std::map<std::string, Picture> pictures_;  // button pictures by "<glyph> <key>": PictureOf
  float scale_ = 1.0f;
  widescreen::Rect pic_;  // the game's 16:9 screen this frame, and 720p's row in it
  float unit_ = 1.0f;
  Clock::time_point last_draw_{};
  bool was_in_level_ = false;  // UpdatePause: a level was played at the last frame
  float menu_alpha_ = 1.0f;    // 0 = hidden under a menu
  float base_row_ = kBottom720, base_ = 0;  // MoveBase: 720p row, canvas units
  Fit fit_;                      // Fitted
  std::vector<Entry> entries_;   // the line on screen, and the one just leaving its place
  std::u16string last_speaker_;
  float quiet_ = 0;  // seconds without a line on screen
};

std::mutex g_present_mutex;
Presenter g_presenter;  // under g_present_mutex
// The game's picture carries the subtitles now (DrawInGame decides, once per
// recorded frame): the overlay draws nothing.
std::atomic<bool> g_in_game{false};
std::atomic<int> g_window_rows{0};  // the picture's height in the window (the overlay's)

// recorder::AddBeforeFrontbuffer's callback (game thread, once per recorded
// frame). LEFT TO THE OVERLAY:
//   * a picture drawn with fewer rows than it has in the window (Render
//     Resolution / Render Scale below it): the letters would be stretched with
//     it and turn soft;
//   * the cinema frame (a 3D cutscene in a wide picture): the frame's middle
//     is shown enlarged, and its edges blurred at the sides.
void DrawInGame(uint8_t* base, uint32_t surface_width, uint32_t surface_height) {
  (void)base;
  const int rows = int(std::lround(float(surface_height) * native::RenderScaleSetting()));
  const bool in_game = native::MainWindowShowsNative() && rows >= g_window_rows.load() - 1 &&
                       !native::CinemaFrameShown();
  g_in_game.store(in_game);
  if (!in_game) return;
  std::lock_guard<std::mutex> lock(g_present_mutex);
  // Laid out in SQUARE pixels: the picture is drawn into a 16:9 buffer and shown
  // 3/4 as wide in the game's 4:3 mode (widescreen.h SquareWidth). Counted in the
  // buffer's pixels, letters came out squashed there (playtest, 2026-12-26).
  const float h = float(surface_height), w = widescreen::SquareWidth(float(surface_width), h);
  // The surface = the whole picture, the game's 16:9 (or 4:3) screen its middle.
  const float game_w = w / widescreen::Wide();
  GameCanvas canvas(g_presenter.font(), g_presenter.game_textures, w, h, 1.0f / native::RenderScaleSetting());
  g_presenter.Draw(canvas, widescreen::Rect{(w - game_w) * 0.5f, 0, game_w, h});
  canvas.Flush();
}

class SubtitleDialog : public rex::ui::ImGuiDialog {
 public:
  SubtitleDialog(rex::ui::ImGuiDrawer* drawer, rex::ui::ImmediateDrawer* immediate)
      : ImGuiDialog(drawer), immediate_(immediate) {}
  // The window repaints with every game frame anyway.
  bool WantsContinuousRepaint() const override { return false; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    const widescreen::Rect game = widescreen::Game(io.DisplaySize.x, io.DisplaySize.y);
    g_window_rows.store(int(std::lround(game.h)));
    if (g_in_game.load() && native::MainWindowShowsNative()) return;
    std::lock_guard<std::mutex> lock(g_present_mutex);
    OverlayCanvas canvas(ImGui::GetForegroundDrawList(), immediate_, g_presenter.font(), g_presenter.overlay_pages);
    g_presenter.Draw(canvas, game);
  }

 private:
  rex::ui::ImmediateDrawer* immediate_;
};

// The one dialog, kept for the whole session (as fps_overlay's).
SubtitleDialog* g_dialog = nullptr;

}  // namespace

void Create(rex::ui::ImGuiDrawer* drawer, rex::ui::ImmediateDrawer* immediate) {
  if (!drawer || g_dialog) return;
  g_dialog = new SubtitleDialog(drawer, immediate);  // registers itself
  native::recorder::AddBeforeFrontbuffer(&DrawInGame, /*on_top=*/false);
}

}  // namespace subtitles
