// =============================================================================
// tools/subtitle_editor/subtitle_page.cpp -- the subtitle editor, a tab of the Mod Kit
// =============================================================================
//
// WHAT IT IS FOR (notes: plans.md "SUBTITLE EDITOR"; findings/63)
//   The subtitles' times have to fit each line's real sound, and some sounds
//   hold more than one sentence ("I smell evil and lunacy on the wind." then
//   "N. Gin must be up ahead somewhere!"), which then need one subtitle each.
//   This program lists every voice line of the player's own disc, in every
//   voice language, plays it, and shows its waveform with the subtitles the
//   game would show over it.
//
// STEP 1: list + filters + waveform + play. STEP 2: editing a line's
// subtitles (split, drag, type, merge, delete, undo) and saving the file;
// how, at the top of the Editor class below.
//
// HOW IT FINDS THINGS
//   The game folder: --game_folder=<path>, else the first folder at or above
//   the editor's own folder (or the current folder) that has game/*.rcf.
//   The voices: <game folder>/game/<language>.rcf (voice_archive.h).
//   The texts: the shipped subtitles/ (next to the editor in an install,
//   <repo>/subtitles in the source tree, <game folder>/program/subtitles) and
//   the player's own <game folder>/user/subtitles/, read like the game does.
//
// THE WINDOW: a top row (voices, subtitle language | undo, save, name), the
//   list on the left (search, filter, progress, lines), the picked line on
//   the right (its name and state, one toolbar, the subtitle preview, the
//   waveform, the pieces), a message line at the bottom.
//
// KEYS: Up / Down = previous / next line, Space = play / pause, S split,
//   N new piece, Delete, Enter play the piece, Ctrl+Enter checked + next,
//   Ctrl+Shift+C / V copy / paste a whole line's subtitles, Ctrl+Z undo,
//   Ctrl+Y or Ctrl+Shift+Z redo (both anywhere, text boxes too), Ctrl+S save.
//
// IN A MOD (subtitle_page.h): the files are read as the game reads them, the
// mod's lines over the port's; checks, flags and notes are the port's business
// and hidden.
//
// TEST OPTIONS (tools/mod_kit/main.cpp): --mute (no sound device: the play head runs on the clock),
//   --select=<sound ID>, --play (play the selected line at start),
//   --voices=<archive stem>, --filter=no_character (that filter on, its box
//   open), --screenshot=<file.png> [--screenshot_after=s].
// =============================================================================

#include "subtitle_page.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_internal.h>  // ImGui::ClearActiveID: Ctrl+Z leaves a text box first
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <atomic>
#include <optional>
#include <set>
#include <cctype>
#include <iterator>
#include <map>
#include <chrono>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "subtitles/button_tags.h"
#include "subtitles/layout.h"  // the game's rows (src/)
#include "arabic_text.h"
#include "button_pictures.h"
#include "exchange.h"
#include "icons.h"
#include "movie_archive.h"
#include "subtitle_texts.h"
#include "voice_archive.h"

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace subtitle_editor {

namespace {

std::string Hex(uint64_t id) {
  char buf[20];
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(id));
  return buf;
}

std::string Lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// A text as the search compares it: small letters, no Arabic vowel marks (few
// people type them, the subtitles are full of them).
std::string Searched(const std::string& s) { return Lower(arabic_text::WithoutMarks(s)); }

// -----------------------------------------------------------------------------
// Sound out: one SDL audio stream, kept open from the first play on
// -----------------------------------------------------------------------------
// (2027-01-02, "clicking, stopping and playing lags": every play used to open
// the sound device again and hand it the whole rest of the sound, over 100 MB
// for a cartoon. Now the device stays open and FETCHES the sound in small
// bits, on its own thread, straight from where the editor keeps it: a play or
// a jump only changes the place it reads from.)

// Volume (%) until one is picked (then kept: ReadSettings). Speech at full
// scale is loud on headphones.
constexpr float kDefaultVolume = 40;

class Player {
 public:
  explicit Player(bool mute) : mute_(mute) {}
  ~Player() {
    Stop();
    if (stream_) SDL_DestroyAudioStream(stream_);
  }

  // Plays `pcm` from `from` seconds, up to `to` (< 0 = to the end). `pcm` must
  // stay as it is until Stop() (or the next Play).
  void Play(const Pcm& pcm, double from, double to = -1) {
    Stop();
    if (!pcm.rate) return;
    const size_t first = std::min(pcm.frames(), size_t(std::max(0.0, from) * pcm.rate));
    const size_t last = to < 0 ? pcm.frames() : std::clamp(size_t(to * pcm.rate), first, pcm.frames());
    start_ = double(first) / pcm.rate;
    until_ = to;
    total_frames_ = last - first;
    started_ = Clock::now();
    playing_ = true;
    if (mute_ || total_frames_ == 0) {
      rate_ = pcm.rate;
      return;
    }
    if (!stream_) {
      const SDL_AudioSpec spec{SDL_AUDIO_F32, 2, int(pcm.rate)};
      stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &Player::Fetch, this);
      if (!stream_) std::fprintf(stderr, "subtitle editor: no sound device: %s\n", SDL_GetError());
    } else if (rate_ != pcm.rate) {
      const SDL_AudioSpec spec{SDL_AUDIO_F32, 2, int(pcm.rate)};
      SDL_SetAudioStreamFormat(stream_, &spec, nullptr);
    }
    rate_ = pcm.rate;
    if (!stream_) return;  // the play head still runs on the clock
    SDL_SetAudioStreamGain(stream_, volume_);
    SDL_LockAudioStream(stream_);
    SDL_ClearAudioStream(stream_);
    samples_ = pcm.stereo.data() + first * 2;
    given_ = heard_ = 0;
    heard_at_ = Clock::now();
    SDL_UnlockAudioStream(stream_);
    SDL_ResumeAudioStreamDevice(stream_);
  }

  // The playback volume, 0 (silent) .. 2 (twice as loud); live on a playing line.
  float volume() const { return volume_; }
  void SetVolume(float v) {
    volume_ = std::clamp(v, 0.0f, 2.0f);
    if (stream_) SDL_SetAudioStreamGain(stream_, volume_);
  }

  // Silent at once; the device stays open, asleep.
  void Stop() {
    if (stream_) {
      SDL_LockAudioStream(stream_);
      samples_ = nullptr;
      SDL_ClearAudioStream(stream_);
      SDL_UnlockAudioStream(stream_);
      SDL_PauseAudioStreamDevice(stream_);
    }
    playing_ = false;
  }

  bool playing() {
    if (playing_ && Elapsed() >= double(total_frames_) / std::max(1u, rate_)) Stop();
    return playing_;
  }

  // Where the play head is, in seconds of the line.
  double Position() {
    return start_ + std::min(Elapsed(), double(total_frames_) / std::max(1u, rate_));
  }
  // Where the last Play began, and where it was to end (< 0 = the line's end).
  double start() const { return start_; }
  double until() const { return until_; }

 private:
  // The device wants `need` more bytes (its own thread; SDL holds the lock).
  static void SDLCALL Fetch(void* user, SDL_AudioStream* stream, int need, int) {
    Player* p = static_cast<Player*>(user);
    // What it has taken by now is being heard.
    p->heard_ = p->given_;
    p->heard_at_ = Clock::now();
    if (!p->samples_ || need <= 0) return;
    constexpr size_t kFrame = 2 * sizeof(float);
    const size_t frames = std::min((size_t(need) + kFrame - 1) / kFrame, p->total_frames_ - p->given_);
    if (!frames) return;
    SDL_PutAudioStreamData(stream, p->samples_ + p->given_ * 2, int(frames * kFrame));
    p->given_ += frames;
    if (p->given_ == p->total_frames_) SDL_FlushAudioStream(stream);
  }

  // Seconds played since Play: the device's own pace (what it had taken at its
  // last visit, and the time since, at most one such bit), else the clock.
  double Elapsed() const {
    if (stream_ && !mute_) {
      SDL_LockAudioStream(stream_);
      const double rate = std::max(1u, rate_);
      const double since = std::chrono::duration<double>(Clock::now() - heard_at_).count();
      const double at = std::min(double(heard_) / rate + since, double(given_) / rate);
      SDL_UnlockAudioStream(stream_);
      return at;
    }
    return std::chrono::duration<double>(Clock::now() - started_).count();
  }

  bool mute_;
  float volume_ = kDefaultVolume / 100.0f;
  SDL_AudioStream* stream_ = nullptr;
  uint32_t rate_ = 0;
  double start_ = 0, until_ = -1;
  size_t total_frames_ = 0;
  // Shared with the device's thread (under the stream's lock).
  const float* samples_ = nullptr;
  size_t given_ = 0, heard_ = 0;  // frames
  Clock::time_point heard_at_{};
  Clock::time_point started_;
  bool playing_ = false;
};

// -----------------------------------------------------------------------------
// The editor
// -----------------------------------------------------------------------------
//
// EDITING (step 2). A line's subtitles are PIECES: a time span of the sound
// with a speaker and a text. On the waveform:
//   * click            = put the cursor there (yellow); no sound starts (Space
//                        plays from it); while playing, playing jumps there;
//   * click a piece = select it (white frame, grips on its edges);
//   * drag the SELECTED piece's edge (pointer <->) = move that edge; drag
//     inside it (pointer +) = move the whole piece, its length kept;
//   * right-click      = Split here / New piece here;
// keys (outside the text boxes): S split at the play head (or the cursor),
// N new piece at the cursor, Delete the selected piece, Enter play the
// selected piece, Space play / pause / go on, R play again, Ctrl+Z undo, Ctrl+Y redo, Ctrl+S save, Up / Down the
// list. Below the waveform each piece's start, end, speaker and text can be
// typed. A "whole line" (no times) becomes a timed piece over the whole
// sound the first time it is edited.
//
// SAVING writes the WHOLE text file (subtitle_texts.h: untouched lines kept
// as they were), to the source tree's subtitles/ (to share: commit it) or to
// the player's own user/subtitles/ (which the game then reads INSTEAD of the
// shipped file). A copy of the file it replaces goes to
// user/subtitles/backups/ first.
//
// TIMES AND VOICE LANGUAGES (step 3): the text files' times are made on the
// English voices. With another voice language picked, the pieces show that
// voice's OWN times when subtitles/timing/<voice>.tsv has them (else the
// English ones, marked so), and dragging / typing a time writes there (the
// whole line's pieces get their times from then on). The pieces themselves
// (split, new, merge, delete) are shared by every voice: changed with the
// English voices only. Words and speakers are the text file's, whatever
// voice plays.

// Colours of the pieces on the waveform, one after the other.
const ImU32 kPieceColours[] = {IM_COL32(245, 140, 33, 90), IM_COL32(80, 170, 255, 90),
                               IM_COL32(120, 210, 120, 90), IM_COL32(220, 110, 220, 90)};
const ImVec4 kGoodColour(0.47f, 0.83f, 0.52f, 1.0f);  // checked (by you), done
const ImVec4 kOthersColour(0.42f, 0.72f, 1.0f, 1.0f);   // checked by somebody else
const ImVec4 kWarnColour(1.0f, 0.80f, 0.35f, 1.0f);
const ImVec4 kUnusedColour(0.62f, 0.62f, 0.78f, 1.0f);  // lines marked unused
const ImVec4 kBadColour(1.0f, 0.42f, 0.38f, 1.0f);
const ImVec4 kReviewColour(1.0f, 0.6f, 0.25f, 1.0f);  // lines flagged "needs reviewing"
constexpr double kMinPiece = 0.10;  // seconds: a piece is never shorter

// `text` cut in its MIDDLE to fit `width` pixels ("l1_s1_r1b_..._pl2"): file
// names differ at their ends. (ASCII names: cut by bytes.)
std::string Elide(const std::string& text, float width) {
  if (ImGui::CalcTextSize(text.c_str()).x <= width) return text;
  for (size_t keep = text.size() - 1; keep > 2; --keep) {
    const size_t tail = keep / 2, head = keep - tail;
    const std::string cut = text.substr(0, head) + "..." + text.substr(text.size() - tail);
    if (ImGui::CalcTextSize(cut.c_str()).x <= width) return cut;
  }
  return "...";
}

// A thin vertical line between two groups of a row; the next item goes on
// the same row.
void Divider() {
  const float gap = ImGui::GetFontSize() * 0.7f, h = ImGui::GetFrameHeight();
  ImGui::SameLine(0, gap);
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImGui::Dummy(ImVec2(1, h));
  ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y + h * 0.18f), ImVec2(p.x, p.y + h * 0.82f),
                                      ImGui::GetColorU32(ImGuiCol_Separator), 1.0f);
  ImGui::SameLine(0, gap);
}

// A slider as a thin line with a round knob; its value is written beside it
// (SliderValue), never under the knob. Drag or click = that value, wheel = a
// 20th of the way, double-click = `reset`. `log` = a logarithmic scale.
bool SlimSlider(const char* id, float* value, float min, float max, float width, bool log, float reset) {
  const float h = ImGui::GetFrameHeight(), knob = h * 0.24f;
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const auto to01 = [&](float v) {
    v = std::clamp(v, min, max);
    return log ? std::log(v / min) / std::log(max / min) : (v - min) / (max - min);
  };
  const auto from01 = [&](float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return log ? min * std::pow(max / min, t) : min + (max - min) * t;
  };
  ImGui::InvisibleButton(id, ImVec2(width, h));
  ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);  // the wheel is the slider's here, not the panel's
  const bool active = ImGui::IsItemActive(), hovered = ImGui::IsItemHovered();
  const ImGuiIO& io = ImGui::GetIO();
  const float x0 = p.x + knob, x1 = p.x + width - knob;
  const float before = *value;
  if (active && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) *value = reset;
  else if (active && (ImGui::IsItemActivated() || io.MouseDelta.x != 0)) *value = from01((io.MousePos.x - x0) / (x1 - x0));
  else if (hovered && io.MouseWheel != 0) *value = from01(to01(*value) + io.MouseWheel * 0.05f);
  const float x = x0 + (x1 - x0) * to01(*value), y = p.y + h * 0.5f, line = std::max(3.0f, h * 0.11f);
  ImDrawList* dl = ImGui::GetWindowDrawList();
  dl->AddRectFilled(ImVec2(x0, y - line * 0.5f), ImVec2(x1, y + line * 0.5f), ImGui::GetColorU32(ImGuiCol_Button), line);
  dl->AddRectFilled(ImVec2(x0, y - line * 0.5f), ImVec2(x, y + line * 0.5f), ImGui::GetColorU32(ImGuiCol_SliderGrab), line);
  dl->AddCircleFilled(ImVec2(x, y), active || hovered ? knob * 1.12f : knob,
                      ImGui::GetColorU32(active || hovered ? ImGuiCol_SliderGrabActive : ImGuiCol_SliderGrab), 20);
  return *value != before;
}

// The value beside a SlimSlider, in room for `widest` (the row never shifts
// while dragging).
void SliderValue(const char* widest, const char* format, float value) {
  char text[32];
  std::snprintf(text, sizeof(text), format, double(value));
  ImGui::SameLine(0, ImGui::GetStyle().ItemInnerSpacing.x);
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImGui::Dummy(ImVec2(ImGui::CalcTextSize(widest).x, ImGui::GetFrameHeight()));
  ImGui::GetWindowDrawList()->AddText(ImVec2(p.x, p.y + ImGui::GetStyle().FramePadding.y),
                                      ImGui::GetColorU32(ImGuiCol_Text), text);
}

// How tall a wrapping text box of `width` has to be for `text` (1 to `most`
// rows).
float BoxHeight(const std::string& text, float width, int most) {
  const ImGuiStyle& style = ImGui::GetStyle();
  const float line = ImGui::GetTextLineHeight();
  const float wrap = std::max(line, width - style.FramePadding.x * 2 - 2);
  if (arabic_text::HasArabic(text)) {  // (its box: rows of joined letters, all of them if it can)
    const size_t rows = arabic_text::Rows(ImGui::GetFont(), ImGui::GetFontSize(), text, wrap + 2).size();
    return line * float(std::clamp(int(rows), 1, most)) + style.FramePadding.y * 2;
  }
  // (A space after the text: a line break at its end counts as a row.)
  const float needed = ImGui::CalcTextSize((text + " ").c_str(), nullptr, false, wrap).y;
  return line * std::clamp(std::round(needed / line), 1.0f, float(most)) + style.FramePadding.y * 2;
}

// A divider the pointer drags to share space between two panels: `vertical`
// = a column divider (left / right, changes a width), else a row divider
// (above / below, changes a height). `size` = the first panel's size,
// kept within [min, max].
void Splitter(const char* id, bool vertical, float* size, float min, float max) {
  const float thick = ImGui::GetFontSize() * 0.45f;
  const ImVec2 avail = ImGui::GetContentRegionAvail();
  const ImVec2 box = vertical ? ImVec2(thick, avail.y) : ImVec2(avail.x, thick);
  const ImVec2 p0 = ImGui::GetCursorScreenPos();
  ImGui::InvisibleButton(id, box);
  const bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
  if (hot) ImGui::SetMouseCursor(vertical ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_ResizeNS);
  if (ImGui::IsItemActive()) {
    *size += vertical ? ImGui::GetIO().MouseDelta.x : ImGui::GetIO().MouseDelta.y;
  }
  *size = std::clamp(*size, min, std::max(min, max));
  // A short grip in the middle of the bar, brighter while hovered / dragged.
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImU32 colour = hot ? IM_COL32(245, 140, 33, 255) : IM_COL32(90, 90, 100, 255);
  const ImVec2 c(p0.x + box.x * 0.5f, p0.y + box.y * 0.5f);
  const float half = ImGui::GetFontSize() * 1.2f;
  if (vertical) dl->AddLine(ImVec2(c.x, c.y - half), ImVec2(c.x, c.y + half), colour, 3.0f);
  else dl->AddLine(ImVec2(c.x - half, c.y), ImVec2(c.x + half, c.y), colour, 3.0f);
}

}  // namespace

class Editor {
 public:
  Editor(fs::path root, bool mute, SDL_Renderer* renderer)
      : root_(std::move(root)), renderer_(renderer), player_(mute) {
    archives_ = VoiceArchives(root_ / "game");
    user_dir_ = root_ / "user" / "subtitles";
    backup_dir_ = user_dir_ / "backups";
    std::error_code ec;
    // The source tree (its subtitles/ is what ships): saving there = to share.
    if (fs::is_regular_file(root_ / "crash_mom_manifest.toml", ec) && fs::is_directory(root_ / "subtitles", ec)) {
      source_dir_ = root_ / "subtitles";
    }
    save_to_source_ = !source_dir_.empty();
    movies_.Open(root_ / "game");
    // The button tags' pictures: the source tree's assets/, an installed
    // game's program/assets/, or next to the editor; the keys = the player's
    // own controls.toml (else the defaults).
    buttons_ = std::make_unique<ButtonPictures>(
        renderer_, std::vector<fs::path>{root_, root_ / "program",
                                         fs::path(SDL_GetBasePath() ? SDL_GetBasePath() : ".")});
    buttons_->ReadControls({root_ / "user" / "controls.toml"});
    // Who checks lines on this PC (kept in the player's own folder, never shared
    // by itself: it only goes out inside the checks they save).
    {
      std::ifstream in(user_dir_ / "checker-name.txt");
      std::getline(in, checker_);
      std::snprintf(name_buf_, sizeof(name_buf_), "%s", checker_.c_str());
    }
    ReadSettings();
    ReloadTexts();
  }
  ~Editor() {
    if (loader_.joinable()) loader_.join();
    if (video_texture_) SDL_DestroyTexture(video_texture_);
  }

  void ReloadTexts() {
    // The shipped files: next to the editor (an install), the source tree's,
    // or an installed game's program/subtitles.
    fs::path shipped;
    std::error_code ec;
    for (const fs::path& candidate :
         {fs::path(SDL_GetBasePath() ? SDL_GetBasePath() : ".") / "subtitles", root_ / "subtitles",
          root_ / "program" / "subtitles"}) {
      if (fs::is_directory(candidate, ec)) {
        shipped = candidate;
        break;
      }
    }
    shipped_dir_ = shipped;
    texts_ = ReadTextFiles(shipped, user_dir_);
    timings_.clear();
    checks_.clear();
    for (const TextFile& t : texts_) {
      checks_[t.code] = ReadCheckFile(t.code, shipped_dir_ / "checked", user_dir_ / "checked");
    }
    unused_ = ReadUnusedFile(shipped_dir_, user_dir_);
    base_.clear();
    if (InMod()) {
      // The game reads the mod's lines over these. A language the port has no
      // file for shows its English lines: so does this.
      std::set<std::string> codes;
      for (const TextFile& t : texts_) codes.insert(t.code);
      for (const auto& e : fs::directory_iterator(mod_dir_, ec)) {
        const std::string code = e.path().stem().string();
        if (e.path().extension() == ".tsv" && code != "speakers" && codes.insert(code).second) AddLanguage(code);
      }
      base_ = texts_;
      for (TextFile& t : texts_) OverlayTextFile(t, mod_dir_ / (t.code + ".tsv"));
    }
    review_ = ReadReviewFile(shipped_dir_, user_dir_);
    note_key_.clear();  // the note box re-reads the selected line's note
    text_index_ = std::clamp(text_index_, 0, std::max(0, int(texts_.size()) - 1));
    undo_.clear();
    redo_.clear();
    box_undo_.reset();
    sel_piece_ = -1;
    CollectSpeakers();
  }

  // A mod's subtitles folder ("" = the port's own files).
  void SetMod(const fs::path& mod_dir) {
    mod_dir_ = mod_dir;
    in_mod_only_ = unchecked_only_ = review_only_ = false;
    text_index_ = 0;
    ReloadTexts();
    Refilter();
  }
  bool InMod() const { return !mod_dir_.empty(); }
  // A text language the port has no file for: its English lines to start from.
  void AddLanguage(const std::string& code) {
    if (texts_.empty()) return;
    TextFile t = texts_[0];
    t.code = code;
    t.raw.clear();
    t.edited.clear();
    t.edited_movies.clear();
    texts_.push_back(std::move(t));
  }
  // Is the line another one in the mod than in the port?
  bool ChangedInMod(const Clip& c) {
    if (text_index_ >= int(base_.size())) return false;
    const TextFile& b = base_[size_t(text_index_)];
    const std::vector<Piece>* mine = PiecesOf(c);
    static const std::vector<Piece> kNone;
    if (!c.movie.empty()) {
      const auto it = b.movies.find(MovieKeyIn(b, c.movie));
      return (it == b.movies.end() ? kNone : it->second) != (mine ? *mine : kNone);
    }
    const auto it = b.sounds.find(c.id);
    return (it == b.sounds.end() ? kNone : it->second) != (mine ? *mine : kNone);
  }
  // The port's own pieces again (undoable, like any change).
  void UsePortsLine() {
    const Clip* c = clip();
    std::vector<Piece>* ps = Change();
    if (!c || !ps) return;
    const TextFile& b = base_[size_t(text_index_)];
    if (!c->movie.empty()) {
      const auto it = b.movies.find(MovieKeyIn(b, c->movie));
      *ps = it == b.movies.end() ? std::vector<Piece>{} : it->second;
    } else {
      const auto it = b.sounds.find(c->id);
      *ps = it == b.sounds.end() ? std::vector<Piece>{} : it->second;
    }
    sel_piece_ = -1;
    Status("The port's own line again. Save (Ctrl+S) takes it out of the mod.");
  }

  void LoadVoices(int index, uint64_t keep_id) {
    if (index < 0 || index >= int(archives_.size())) return;
    if (loader_.joinable()) loader_.join();
    voice_index_ = index;
    loaded_ = false;
    progress_ = 0;
    total_ = 0;
    keep_id_ = keep_id;
    player_.Stop();
    pcm_ = {};
    loader_ = std::thread([this, path = archives_[size_t(index)]] {
      auto archive = std::make_unique<VoiceArchive>();
      archive->Open(path, &progress_, &total_);
      pending_ = std::move(archive);
      loaded_ = true;
    });
  }

  int VoiceIndex(const std::string& name) const {
    for (size_t i = 0; i < archives_.size(); ++i) {
      if (!name.empty() && Lower(archives_[i].stem().string()) == Lower(name)) return int(i);
    }
    return 0;
  }
  void Select(uint64_t id) { select_id_ = id; }
  void SelectMovie(std::string movie) { select_movie_ = std::move(movie); }
  void PlayAtStart() { play_at_start_ = true; }
  // --music: a cartoon's music and effects on from the start.
  // (see --filter below)
  void FilterTooLong() { too_long_only_ = show_filters_ = true; }
  void FilterNamesButton() { names_button_only_ = show_filters_ = true; }
  void FilterNoCharacter() { no_character_only_ = show_filters_ = true; }
  void SetMusic(bool on) {
    for (const char* part : {"Front (music + effects)", "Back (music + effects)"}) {
      mixer_[part].on = on;
      mixer_[part].chosen = true;
    }
  }
  // --do=: actions run once the selected line is loaded (tests without a
  // mouse): cursor:<s> split new delete:<n> merge:<n> text:<n>:<words>
  // speaker:<n>:<name> times:<n>:<s>:<e> zoom:<from>:<len> undo save
  // select:<sound ID> copy paste check:<name> next open:<popup>
  // tag:<n>:{Y} pictures:<n> buttons:<n> (the buttons menu, open)
  // (pieces numbered from 1, as on screen).
  void QueueActions(std::vector<std::string> actions) { actions_ = std::move(actions); }

  // Unsaved changes in any text language.
  int Unsaved() const {
    int n = 0;
    for (const TextFile& t : texts_) n += int(t.Edits());
    for (const auto& [voice, timing] : timings_) n += int(timing.edited.size());
    if (InMod()) return n;
    for (const auto& [code, file] : checks_) n += file.edited ? 1 : 0;
    n += unused_.edited ? 1 : 0;
    n += review_.edited ? 1 : 0;
    return n;
  }
  void Draw() {
    // A finished load takes over (on this thread: the UI reads it).
    if (loaded_ && pending_) {
      if (loader_.joinable()) loader_.join();
      archive_ = std::move(pending_);
      if (!select_movie_.empty()) {  // --select=<movie>: the Cartoons tab, that movie
        cartoons_ = true;
        force_tab_ = true;
        Refilter();
        for (size_t i = 0; i < shown_.size(); ++i) {
          if (Lower(movies_.clips()[size_t(shown_[i])].movie) == Lower(select_movie_)) SelectRow(int(i), true);
        }
        select_movie_.clear();
        if (play_at_start_ && clip()) {
          play_at_start_ = false;
          player_.Play(pcm_, 0);
        }
      } else if (cartoons_) {
        // The cartoon stays; its dialogue track is now the new voice's.
        DecodeSelected();
      } else {
        LoadedVoices();
      }
      RunActions();
    }
    DrawWindow();
  }

  // A voice archive just loaded: the list again, the same line selected.
  void LoadedVoices() {
    {
      Refilter();
      const uint64_t want = select_id_ ? select_id_ : keep_id_;
      select_id_ = 0;
      selected_ = -1;
      for (size_t i = 0; i < shown_.size(); ++i) {
        if (archive_->clips()[size_t(shown_[i])].id == want) SelectRow(int(i), true);
      }
      if (selected_ < 0 && want) {
        // Hidden by the filters: show everything so it can be selected.
        in_scope_only_ = false;
        without_text_only_ = false;
        no_character_only_ = names_button_only_ = too_long_only_ = false;
        search_.clear();
        Refilter();
        for (size_t i = 0; i < shown_.size(); ++i) {
          if (archive_->clips()[size_t(shown_[i])].id == want) SelectRow(int(i), true);
        }
      }
      if (play_at_start_ && clip()) {
        play_at_start_ = false;
        player_.Play(pcm_, 0);
      }
    }
  }

  void DrawWindow() {
    TakePendingImport();

    TestInput();
    HandleUndoKeys();  // before the widgets: a text box mustn't take Ctrl+Z first
    DrawTopBar();
    if (!archive_) {
      ImGui::TextDisabled("Reading %s ... %d of %d", archives_.empty() ? "?" :
                          archives_[size_t(voice_index_)].filename().string().c_str(),
                          progress_.load(), total_.load());
    } else {
      // The list | the line, with a divider to drag between them.
      const float font = ImGui::GetFontSize();
      const float avail = ImGui::GetContentRegionAvail().x;
      const float most = std::max(font * 18, avail - font * 46);  // the line's toolbar needs that much
      if (list_w_ <= 0) list_w_ = std::clamp(avail * 0.32f, font * 24, font * 36);
      float width = std::min(list_w_, most);
      const float bottom = 0;  // (the kit keeps the status line's room)
      ImGui::BeginChild("list", ImVec2(width, bottom), ImGuiChildFlags_AlwaysUseWindowPadding);
      DrawList();
      ImGui::EndChild();
      ImGui::SameLine(0, 0);
      {
        // The divider only as tall as the panels.
        ImGui::BeginChild("split_col", ImVec2(font * 0.6f, bottom), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);
        const float before = width;
        Splitter("##list_split", true, &width, font * 18, most);
        if (width != before) list_w_ = width;
        ImGui::EndChild();
      }
      ImGui::SameLine(0, 0);
      ImGui::BeginChild("line", ImVec2(0, bottom), ImGuiChildFlags_AlwaysUseWindowPadding);
      DrawLine();
      ImGui::EndChild();
    }
    HandleKeys();
    DrawReloadQuestion();
    if (settle_ > 0) --settle_;
  }

  void StopSound() { player_.Stop(); }
  std::string FreshStatus(bool* bad) const {
    *bad = status_bad_;
    return Clock::now() - status_time_ < std::chrono::seconds(8) ? status_ : std::string();
  }

  bool testing() const { return !test_input_.empty() || test_held_; }
  bool busy() { return !loaded_ || testing() || player_.playing() || drag_piece_ >= 0 || settle_ > 0 || video_.waiting(); }
  bool ready() const { return archive_ != nullptr && !testing(); }

 private:
  const Clip* clip() const {
    if (selected_ < 0 || selected_ >= int(shown_.size()) || !List()) return nullptr;
    return &(*List())[size_t(shown_[size_t(selected_)])];
  }
  TextFile* text() {
    return text_index_ >= 0 && text_index_ < int(texts_.size()) ? &texts_[size_t(text_index_)] : nullptr;
  }
  // The list shown: the voice lines of the picked voice, or the cartoons.
  const std::vector<Clip>* List() const {
    if (cartoons_) return &movies_.clips();
    return archive_ ? &archive_->clips() : nullptr;
  }

  // A line's key in the files: a sound ID's 16 hex digits or a movie's name.
  static std::string KeyFor(const Clip& c) { return c.movie.empty() ? KeyOf(c.id) : c.movie; }
  // A movie's key as the text file writes it (its case), else the movie's own.
  static std::string MovieKeyIn(const TextFile& t, const std::string& movie) {
    if (t.movies.count(movie)) return movie;
    for (const auto& [key, pieces] : t.movies) {
      if (Lower(key) == Lower(movie)) return key;
    }
    return movie;
  }
  const std::vector<Piece>* PiecesOf(const Clip& c) {
    TextFile* t = text();
    if (!t) return nullptr;
    if (!c.movie.empty()) {
      const auto it = t->movies.find(MovieKeyIn(*t, c.movie));
      return it == t->movies.end() ? nullptr : &it->second;
    }
    const auto it = t->sounds.find(c.id);
    return it == t->sounds.end() ? nullptr : &it->second;
  }
  static bool IsEdited(const TextFile& t, const Clip& c) {
    return c.movie.empty() ? t.edited.count(c.id) != 0 : t.edited_movies.count(MovieKeyIn(t, c.movie)) != 0;
  }
  double Length() const { return pcm_.rate ? double(pcm_.frames()) / pcm_.rate : 0; }

  // The voice language picked, as the game names it (voice_language key):
  // the archive's name, but norway.rcf = "norwegian".
  std::string VoiceKey() const {
    if (archives_.empty()) return "english";
    const std::string stem = Lower(archives_[size_t(voice_index_)].stem().string());
    return stem == "norway" ? "norwegian" : stem;
  }
  bool OwnTimes() const { return VoiceKey() != "english"; }
  // The picked voice's timing file (read once, kept with its edits).
  VoiceTiming& Timing() {
    const std::string voice = VoiceKey();
    auto it = timings_.find(voice);
    if (it == timings_.end()) {
      it = timings_.emplace(voice, ReadVoiceTiming(voice, shipped_dir_ / "timing", user_dir_ / "timing")).first;
      if (InMod()) OverlayVoiceTiming(it->second, mod_dir_ / "timing" / (voice + ".tsv"));
    }
    return it->second;
  }

  // Whether a line was checked by hand (StateOf): never / yes / changed since.
  enum class CheckState { kNone, kOk, kChanged };
  // What the pieces' times are for the picked voice.
  enum class Times { kEnglish, kOwn, kNoneYet, kNotMatching };
  // The selected line's pieces as the game would time them with the picked
  // voice: the text's pieces, with the voice's own times when its timing
  // file covers exactly these pieces (as the game decides).
  std::vector<Piece> View(const Clip& c, Times* state = nullptr) {
    std::vector<Piece> view;
    if (const auto* pieces = PiecesOf(c)) view = *pieces;
    Times st = Times::kEnglish;
    if (OwnTimes()) {
      st = Times::kNoneYet;
      const auto& times = Timing().times;
      if (const auto it = times.find(KeyFor(c)); it != times.end()) {
        const auto& list = it->second;
        const bool complete = list.size() == view.size() &&
                              std::all_of(list.begin(), list.end(), [](const auto& t) { return t.first >= 0; });
        st = complete ? Times::kOwn : Times::kNotMatching;
        if (complete) {
          for (size_t i = 0; i < view.size(); ++i) {
            if (view[i].whole()) continue;
            view[i].start = list[i].first;
            view[i].end = list[i].second;
          }
        }
      }
    }
    if (state) *state = st;
    return view;
  }

  // Piece i's times changed (drag / typed): with the English voices into the
  // text file, with another voice into its timing file (the line's whole
  // list, starting from the times shown, so the game sees every piece).
  // Moves piece `i` to start at `start`, its length kept, never over its
  // neighbours or past the sound's ends. False if it can't move (a whole
  // line, no such piece).
  bool MovePiece(int i, double start) {
    const Clip* c = clip();
    if (!c) return false;
    const std::vector<Piece> ps = View(*c);
    if (i < 0 || i >= int(ps.size()) || ps[size_t(i)].whole()) return false;
    const double length = Length();
    const Piece& p = ps[size_t(i)];
    const double len = p.end - p.start;
    const double lo = i > 0 && !ps[size_t(i - 1)].whole() ? ps[size_t(i - 1)].end : 0.0;
    const double hi = i + 1 < int(ps.size()) && !ps[size_t(i + 1)].whole() ? ps[size_t(i + 1)].start : length;
    const double a = std::clamp(start, lo, std::max(lo, hi - len));
    SetTimes(i, a, a + len);
    return true;
  }

  void SetTimes(int i, double start, double end) {
    const Clip* c = clip();
    if (!c) return;
    if (OwnTimes()) {
      const std::vector<Piece> view = View(*c);
      if (i < 0 || i >= int(view.size()) || view[size_t(i)].whole()) return;
      VoiceTiming& timing = Timing();
      auto& list = timing.times[KeyFor(*c)];
      if (list.size() != view.size()) {
        list.assign(view.size(), {-1.0, -1.0});
        for (size_t k = 0; k < view.size(); ++k) list[k] = {view[k].start, view[k].end};
      }
      for (size_t k = 0; k < view.size(); ++k) {
        if (list[k].first < 0) list[k] = {view[k].start, view[k].end};
      }
      list[size_t(i)] = {start, end};
      timing.edited.insert(KeyFor(*c));
      return;
    }
    std::vector<Piece>* ps = Change(false);
    if (ps && i >= 0 && i < int(ps->size())) {
      (*ps)[size_t(i)].start = start;
      (*ps)[size_t(i)].end = end;
    }
  }

  // Pieces are shared by every voice: changed with the English voices only.
  bool StructureLocked() {
    if (!OwnTimes()) return false;
    Status("Split, add, merge and delete pieces with the English voices: the pieces are shared by every "
           "voice language (here only their times and words change).", true);
    return true;
  }

  // ---- changes ---------------------------------------------------------------

  // The selected line's pieces, ready to change: the state before goes on the
  // undo list (unless `remember` is false: a text box already remembered it),
  // a whole line becomes a piece over the whole sound, and the line counts
  // as edited (saved by Save).
  std::vector<Piece>* Change(bool remember = true) {
    TextFile* t = text();
    const Clip* c = clip();
    if (!t || !c) return nullptr;
    if (remember) {
      Remember();
      caret_piece_ = -1;  // not typing: the pieces may move, the kept caret with them
    }
    std::vector<Piece>& pieces =
        c->movie.empty() ? t->sounds[c->id] : t->movies[MovieKeyIn(*t, c->movie)];
    for (Piece& p : pieces) {
      if (p.whole()) {
        p.start = 0;
        p.end = Length();
      }
    }
    if (c->movie.empty()) t->edited.insert(c->id);
    else t->edited_movies.insert(MovieKeyIn(*t, c->movie));
    return &pieces;
  }

  struct Undo {
    int text_index = 0;
    uint64_t id = 0;
    std::string movie;      // a cartoon's key in the text file (id = 0)
    bool existed = false;   // the sound had an entry
    bool was_edited = false;
    std::vector<Piece> pieces;
    // The picked voice's own times of the line (another voice than English).
    std::string voice;
    bool timing_existed = false, timing_was_edited = false;
    std::vector<std::pair<double, double>> timing;
  };
  // UNDO AND REDO: an entry = one line's pieces (and the picked voice's own
  // times of it) as they were. Undo puts the entry back and keeps the state
  // it replaced on the redo list; redo does the reverse. A new change empties
  // the redo list (the usual rule: a new step forgets the undone ones).

  // The selected line as it is now.
  std::optional<Undo> Snapshot() {
    TextFile* t = text();
    const Clip* c = clip();
    if (!t || !c) return std::nullopt;
    Undo u;
    u.text_index = text_index_;
    u.id = c->id;
    if (!c->movie.empty()) u.movie = MovieKeyIn(*t, c->movie);
    if (OwnTimes()) u.voice = Timing().voice;
    return Capture(u);
  }
  // The line `where` names (text file, sound / movie, voice) as it is now.
  Undo Capture(const Undo& where) {
    Undo u;
    u.text_index = where.text_index;
    u.id = where.id;
    u.movie = where.movie;
    u.voice = where.voice;
    if (u.text_index >= int(texts_.size())) return u;
    TextFile& t = texts_[size_t(u.text_index)];
    if (!u.movie.empty()) {
      const auto it = t.movies.find(u.movie);
      u.existed = it != t.movies.end();
      if (u.existed) u.pieces = it->second;
      u.was_edited = t.edited_movies.count(u.movie) != 0;
    } else {
      const auto it = t.sounds.find(u.id);
      u.existed = it != t.sounds.end();
      if (u.existed) u.pieces = it->second;
      u.was_edited = t.edited.count(u.id) != 0;
    }
    if (!u.voice.empty()) {
      if (const auto it = timings_.find(u.voice); it != timings_.end()) {
        const std::string tkey = u.movie.empty() ? KeyOf(u.id) : u.movie;
        const auto tt = it->second.times.find(tkey);
        u.timing_existed = tt != it->second.times.end();
        if (u.timing_existed) u.timing = tt->second;
        u.timing_was_edited = it->second.edited.count(tkey) != 0;
      }
    }
    return u;
  }
  void Push(Undo u) {
    undo_.push_back(std::move(u));
    if (undo_.size() > 300) undo_.erase(undo_.begin());
    redo_before_ = std::move(redo_);  // kept for Forget()
    redo_.clear();
  }
  // Before a change: the selected line goes on the undo list.
  void Remember() {
    if (auto u = Snapshot()) Push(std::move(*u));
  }
  // A change that didn't happen after all (a split too near an edge): its
  // undo entry goes, the redo list comes back.
  void Forget() {
    if (!undo_.empty()) undo_.pop_back();
    redo_ = std::move(redo_before_);
    redo_before_.clear();
  }
  // Puts an entry's state back into the text file (and the voice's times).
  void Restore(const Undo& u) {
    if (u.text_index >= int(texts_.size())) return;
    TextFile& t = texts_[size_t(u.text_index)];
    if (!u.movie.empty()) {
      if (u.existed) t.movies[u.movie] = u.pieces;
      else t.movies.erase(u.movie);
      if (u.was_edited) t.edited_movies.insert(u.movie);
      else t.edited_movies.erase(u.movie);
    } else {
      if (u.existed) t.sounds[u.id] = u.pieces;
      else t.sounds.erase(u.id);
      if (u.was_edited) t.edited.insert(u.id);
      else t.edited.erase(u.id);
    }
    const std::string tkey = u.movie.empty() ? KeyOf(u.id) : u.movie;
    if (!u.voice.empty()) {
      if (const auto it = timings_.find(u.voice); it != timings_.end()) {
        VoiceTiming& timing = it->second;
        if (u.timing_existed) timing.times[tkey] = u.timing;
        else timing.times.erase(tkey);
        if (u.timing_was_edited) timing.edited.insert(tkey);
        else timing.edited.erase(tkey);
      }
    }
    sel_piece_ = -1;
  }
  void UndoLast() {
    LeaveTextBox();
    if (undo_.empty()) {
      Status("Nothing to undo.");
      return;
    }
    Undo u = std::move(undo_.back());
    undo_.pop_back();
    redo_.push_back(Capture(u));
    Restore(u);
    Status("Undone (Ctrl+Y redoes it).");
  }
  void RedoLast() {
    LeaveTextBox();
    if (redo_.empty()) {
      Status("Nothing to redo.");
      return;
    }
    Undo u = std::move(redo_.back());
    redo_.pop_back();
    undo_.push_back(Capture(u));
    Restore(u);
    Status("Redone.");
  }
  // A text box being typed in lets go (its words are already in the piece),
  // so Ctrl+Z / Ctrl+Y act on the whole editor and the box then shows the
  // restored words. ImGui's own per-box undo is not used.
  void LeaveTextBox() {
    if (ImGui::GetCurrentContext() && ImGui::GetActiveID() != 0) ImGui::ClearActiveID();
    box_undo_.reset();
  }

  // The piece under `t` seconds, or -1.
  int PieceAt(double t) {
    if (!clip()) return -1;
    const std::vector<Piece> view = View(*clip());
    const auto* pieces = &view;
    for (int i = 0; i < int(pieces->size()); ++i) {
      const Piece& p = (*pieces)[size_t(i)];
      const double a = p.whole() ? 0 : p.start, b = p.whole() ? Length() : p.end;
      if (t >= a && t < b) return i;
    }
    return -1;
  }

  // Splits the piece under `t` there: the first part keeps the start and
  // ALL the text, the second (from `t` to the end, same speaker) starts
  // EMPTY and selected, its text box ready for its own words.
  void SplitAt(double t) {
    if (StructureLocked()) return;
    const int i = PieceAt(t);
    if (i < 0) {
      Status("No piece under the cursor to split.");
      return;
    }
    std::vector<Piece>* pieces = Change();
    Piece& a = (*pieces)[size_t(i)];
    if (t - a.start < kMinPiece || a.end - t < kMinPiece) {
      Forget();
      Status("Too close to the piece's edge to split.");
      return;
    }
    Piece b = a;
    a.end = t;
    b.text.clear();
    b.start = t;
    pieces->insert(pieces->begin() + i + 1, b);
    sel_piece_ = i + 1;
    focus_text_ = i + 1;
    Status("Split at " + FormatTime(t) + ": type the new piece's text.");
  }

  // A new empty piece at `t`, up to 2 s long (never over the next piece or
  // the sound's end), with the nearest piece's speaker.
  void AddAt(double t) {
    if (StructureLocked()) return;
    const double length = Length();
    if (length <= 0 || PieceAt(t) >= 0) {
      Status("There is a piece there already: split it instead.");
      return;
    }
    std::vector<Piece>* pieces = Change();
    Piece p;
    p.start = std::clamp(t, 0.0, std::max(0.0, length - kMinPiece));
    p.end = std::min(p.start + 2.0, length);
    for (const Piece& q : *pieces) {
      if (q.start > p.start) p.end = std::min(p.end, q.start);
    }
    if (p.end - p.start < kMinPiece) {
      Forget();
      Status("No room for a piece there.");
      return;
    }
    // The speaker of the nearest piece, else (one known speaker) the folder's.
    double best = 1e9;
    for (const Piece& q : *pieces) {
      const double d = std::min(std::abs(q.end - p.start), std::abs(q.start - p.end));
      if (d < best) {
        best = d;
        p.speaker = q.speaker;
      }
    }
    pieces->push_back(p);
    std::sort(pieces->begin(), pieces->end(), [](const Piece& x, const Piece& y) { return x.start < y.start; });
    for (int i = 0; i < int(pieces->size()); ++i) {
      if ((*pieces)[size_t(i)].start == p.start) sel_piece_ = i;
    }
    Status("New piece at " + FormatTime(p.start) + ": type its text below.");
  }

  void DeletePiece(int i) {
    if (StructureLocked()) return;
    const auto* now = clip() ? PiecesOf(*clip()) : nullptr;
    if (!now || i < 0 || i >= int(now->size())) return;
    std::vector<Piece>* pieces = Change();
    pieces->erase(pieces->begin() + i);
    sel_piece_ = std::min(i, int(pieces->size()) - 1);
    Status("Piece deleted (Ctrl+Z brings it back).");
  }

  void MergeWithNext(int i) {
    if (StructureLocked()) return;
    const auto* now = clip() ? PiecesOf(*clip()) : nullptr;
    if (!now || i < 0 || i + 1 >= int(now->size())) return;
    std::vector<Piece>* pieces = Change();
    Piece& a = (*pieces)[size_t(i)];
    const Piece& b = (*pieces)[size_t(i + 1)];
    a.end = b.end;
    if (!b.text.empty()) a.text = a.text.empty() ? b.text : a.text + " " + b.text;
    pieces->erase(pieces->begin() + i + 1);
    sel_piece_ = i;
    Status("Merged.");
  }

  // A path as the messages show it: from the game folder on.
  std::string Short(const fs::path& path) const {
    const fs::path inside = path.lexically_relative(root_);
    return inside.empty() || *inside.begin() == ".." ? path.string() : inside.generic_string();
  }

 public:
  // Saves every text language's file and every voice's times that
  // changed, into the chosen place (the repository's subtitles/ or the
  // player's user/subtitles/; the times under timing/).
  bool Save() {
    if (InMod()) return SaveToMod();
    const fs::path dir = save_to_source_ && !source_dir_.empty() ? source_dir_ : user_dir_;
    std::string done, error;
    for (TextFile& t : texts_) {
      if (!t.Edits()) continue;
      const int n = int(t.Edits());
      const fs::path target = dir / (t.code + ".tsv");
      if (!SaveTextFile(t, target, backup_dir_, &error)) {
        Status("NOT saved: " + error, true);
        return false;
      }
      t.players_own = dir == user_dir_;
      done += (done.empty() ? "" : ", ") + std::to_string(n) + " line(s) to " + Short(target);
    }
    for (auto& [voice, timing] : timings_) {
      if (timing.edited.empty()) continue;
      const int n = int(timing.edited.size());
      const fs::path target = dir / "timing" / (voice + ".tsv");
      if (!SaveVoiceTiming(timing, target, backup_dir_, &error)) {
        Status("NOT saved: " + error, true);
        return false;
      }
      timing.players_own = dir == user_dir_;
      done += (done.empty() ? "" : ", ") + std::to_string(n) + " " + voice + " time(s) to " + Short(target);
    }
    for (auto& [code, file] : checks_) {
      if (!file.edited) continue;
      const fs::path target = dir / "checked" / (code + ".tsv");
      if (!SaveCheckFile(file, target, backup_dir_, &error)) {
        Status("NOT saved: " + error, true);
        return false;
      }
      done += (done.empty() ? "" : ", ") + std::string("the ") + code + " checks to " + Short(target);
    }
    if (unused_.edited) {
      const fs::path target = dir / "unused.tsv";
      if (!SaveUnusedFile(unused_, target, backup_dir_, &error)) {
        Status("NOT saved: " + error, true);
        return false;
      }
      done += (done.empty() ? "" : ", ") + std::string("the unused marks to ") + Short(target);
    }
    if (review_.edited) {
      const fs::path target = dir / "review.tsv";
      if (!SaveReviewFile(review_, target, backup_dir_, &error)) {
        Status("NOT saved: " + error, true);
        return false;
      }
      done += (done.empty() ? "" : ", ") + std::string("the review flags and notes to ") + Short(target);
    }
    Status(done.empty() ? std::string("Nothing to save.") : "Saved " + done + ".");
    return true;
  }


  // Only what the mod changes, into the mod's own files.
  bool SaveToMod() {
    std::string done, error;
    for (size_t i = 0; i < texts_.size(); ++i) {
      TextFile& t = texts_[i];
      if (!t.Edits()) continue;
      // A line that is the port's again has nothing to say: its lines go.
      TextFile out = t;
      const TextFile& b = base_[i];
      for (const uint64_t id : t.edited) {
        const auto was = b.sounds.find(id);
        const auto now = t.sounds.find(id);
        if (was != b.sounds.end() && now != t.sounds.end() && was->second == now->second) out.sounds.erase(id);
      }
      for (const std::string& key : t.edited_movies) {
        const auto was = b.movies.find(key);
        const auto now = t.movies.find(key);
        if (was != b.movies.end() && now != t.movies.end() && was->second == now->second) out.movies.erase(key);
      }
      const fs::path target = mod_dir_ / (t.code + ".tsv");
      if (!SaveTextFile(out, target, backup_dir_, &error)) {
        Status("NOT saved: " + error, true);
        return false;
      }
      done += (done.empty() ? "" : ", ") + std::to_string(t.Edits()) + " line(s) to " + Short(target);
      t.raw = out.raw;
      t.edited.clear();
      t.edited_movies.clear();
      // Nothing left in it: no file, or the mod would seem to have subtitles.
      if (std::none_of(t.raw.begin(), t.raw.end(), [](const std::string& l) { return !l.empty() && l[0] != '#'; })) {
        std::error_code ec;
        fs::remove(target, ec);
      }
    }
    for (auto& [voice, timing] : timings_) {
      if (timing.edited.empty()) continue;
      const size_t n = timing.edited.size();
      const fs::path target = mod_dir_ / "timing" / (voice + ".tsv");
      if (!SaveVoiceTiming(timing, target, backup_dir_, &error)) {
        Status("NOT saved: " + error, true);
        return false;
      }
      done += (done.empty() ? "" : ", ") + std::to_string(n) + " " + voice + " time(s) to " + Short(target);
    }
    Status(done.empty() ? std::string("Nothing to save.") : "Saved " + done + ".");
    return true;
  }

 private:
  void Status(std::string text, bool bad = false) {
    status_ = std::move(text);
    status_bad_ = bad;
    status_time_ = Clock::now();
  }

  void CollectSpeakers() {
    speakers_.clear();
    const auto add = [&](const std::string& name) {
      if (!name.empty() && std::find(speakers_.begin(), speakers_.end(), name) == speakers_.end()) speakers_.push_back(name);
    };
    // Everybody with a colour of their own (speakers.tsv), also who has no line
    // yet (Crash: playtest 2027-01-01), then who speaks in the cartoons.
    std::ifstream colours(shipped_dir_ / "speakers.tsv");
    for (std::string line; std::getline(colours, line);) {
      const size_t tab = line.find('\t');
      if (line.empty() || line[0] == '#' || line.starts_with("folder:") || tab == std::string::npos) continue;
      add(line.substr(0, tab));
    }
    for (const TextFile& t : texts_) {
      for (const auto& [movie, pieces] : t.movies) {
        for (const Piece& p : pieces) add(p.speaker);
      }
      for (const auto& [id, pieces] : t.sounds) {
        for (const Piece& p : pieces) {
          if (!p.speaker.empty() &&
              std::find(speakers_.begin(), speakers_.end(), p.speaker) == speakers_.end()) {
            speakers_.push_back(p.speaker);
          }
        }
      }
    }
    std::sort(speakers_.begin(), speakers_.end());
  }

  // ---- drawing ---------------------------------------------------------------

  // --do=open:<name>: a popup opened without a mouse (screenshots of it):
  // target who help filters row_menu line_menu mixer view.
  bool Asked(const char* popup) {
    if (test_popup_ != popup) return false;
    test_popup_.clear();
    return true;
  }

  // A group of items at the RIGHT end of the current row (or, when it doesn't
  // fit beside what is there, at the right end of a new row). Its width is
  // MEASURED, not computed: the width it had last frame places it this frame,
  // so a button added to a group can never push the last one off the window.
  // When the width changes (a label grew) two more frames are drawn at once.
  template <class DrawGroup>
  void RightGroup(const char* id, DrawGroup draw) {
    float& known = group_widths_[id];
    const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
    ImGui::SameLine();
    if (known > 0 && ImGui::GetCursorScreenPos().x + known > right) ImGui::NewLine();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(known > 0 ? std::max(at.x, right - known) : at.x, at.y));
    ImGui::BeginGroup();
    draw();
    ImGui::EndGroup();
    const float width = ImGui::GetItemRectSize().x;
    if (std::abs(width - known) > 0.5f) {
      known = width;
      settle_ = 2;
    }
  }

  // THE TOP ROW: which voices and which subtitle language (left); undo, redo,
  // Save with where it writes, who checks, help and the rest (right).
  void DrawTopBar() {
    const float font = ImGui::GetFontSize();
    const std::string voice_name =
        archives_.empty() ? "none" : archives_[size_t(voice_index_)].stem().string();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Voices");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(font * 8);
    if (ImGui::BeginCombo("##voices", voice_name.c_str())) {
      for (int i = 0; i < int(archives_.size()); ++i) {
        if (ImGui::Selectable(archives_[size_t(i)].stem().string().c_str(), i == voice_index_) &&
            i != voice_index_) {
          LoadVoices(i, clip() ? clip()->id : 0);
        }
      }
      ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("The voice language you listen to (its own times)");
    ImGui::SameLine(0, font * 1.2f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Subtitles");
    ImGui::SameLine();
    TextFile* t = text();
    ImGui::SetNextItemWidth(font * 6);
    if (ImGui::BeginCombo("##text", t ? t->code.c_str() : "none")) {
      for (int i = 0; i < int(texts_.size()); ++i) {
        const std::string label = texts_[size_t(i)].code + (texts_[size_t(i)].Edits() ? " *" : "");
        if (ImGui::Selectable(label.c_str(), i == text_index_)) {
          text_index_ = i;
          sel_piece_ = -1;
          Refilter();
        }
      }
      if (InMod()) {
        // The game's other text languages (src/language/language.cpp).
        ImGui::SeparatorText("Add");
        for (const char* code : {"fr", "fr-ca", "de", "it", "es", "nl", "da", "fi", "no", "sv", "ru", "pt-br", "ar"}) {
          if (std::any_of(texts_.begin(), texts_.end(), [&](const TextFile& f) { return f.code == code; })) continue;
          if (ImGui::Selectable(code)) {
            AddLanguage(code);
            base_.push_back(texts_.back());
            text_index_ = int(texts_.size()) - 1;
            sel_piece_ = -1;
            Refilter();
            break;
          }
        }
      }
      ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("The subtitles' language (the file %s)", t ? t->path.string().c_str() : "-");
    }

    RightGroup("top", [&] {
      ImGui::BeginDisabled(undo_.empty());
      if (IconButton("undo", Icon::kUndo, "Undo (Ctrl+Z)")) UndoLast();
      ImGui::EndDisabled();
      ImGui::SameLine();
      ImGui::BeginDisabled(redo_.empty());
      if (IconButton("redo", Icon::kRedo, "Redo (Ctrl+Y or Ctrl+Shift+Z)")) RedoLast();
      ImGui::EndDisabled();
      ImGui::SameLine();
      // Save: orange while something isn't saved. The small arrow = where to.
      const int unsaved = Unsaved();
      const bool own = !InMod() && (!save_to_source_ || source_dir_.empty());
      const std::string save_label =
          (unsaved ? "Save (" + std::to_string(unsaved) + ")" : std::string("Saved")) +
          (own && !source_dir_.empty() ? " - my own file" : "");
      ImGui::BeginDisabled(unsaved == 0);
      if (IconButton("save", Icon::kSave, "Save every change (Ctrl+S)", save_label.c_str(), unsaved > 0)) Save();
      ImGui::EndDisabled();
      if (!source_dir_.empty() && !InMod()) {
        ImGui::SameLine(0, 2);
        if (ImGui::ArrowButtonEx("##target", ImGuiDir_Down,
                                 ImVec2(ImGui::GetFrameHeight(), ImGui::GetFrameHeight())) ||
            Asked("target")) {
          ImGui::OpenPopup("target");
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Where Save writes");
        if (ImGui::BeginPopup("target")) {
          ImGui::TextDisabled("Save writes to");
          if (ImGui::MenuItem("The repository (to share: commit it)", nullptr, save_to_source_)) save_to_source_ = true;
          if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", source_dir_.string().c_str());
          if (ImGui::MenuItem("My own file (only this PC)", nullptr, !save_to_source_)) save_to_source_ = false;
          if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s\nThe game reads it instead of the shipped one.", user_dir_.string().c_str());
          }
          ImGui::EndPopup();
        }
      }
      Divider();
      // Who checks: the name on the button, changed in its popup.
      if (InMod()) {
      } else if (IconButton("who", Icon::kCheck, "Who marks lines as checked on this PC",
                     checker_.empty() ? "Your name?" : checker_.c_str(), checker_.empty()) ||
          Asked("who")) {
        ImGui::OpenPopup("who");
      }
      if (ImGui::BeginPopup("who")) {
        ImGui::TextUnformatted("Your name, saved with every check, flag and note");
        ImGui::TextDisabled("Public if they go into the repository: a nickname is fine.");
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::InputTextWithHint("##checker", "your name", name_buf_, sizeof(name_buf_),
                                     ImGuiInputTextFlags_EnterReturnsTrue)) {
          ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemEdited()) {
          checker_ = name_buf_;
          std::error_code ec;
          fs::create_directories(user_dir_, ec);
          std::ofstream(user_dir_ / "checker-name.txt", std::ios::trunc) << checker_;
        }
        ImGui::EndPopup();
      }
      ImGui::SameLine();
      if (IconButton("help", Icon::kHelp, "Mouse and keys") || Asked("help")) ImGui::OpenPopup("help");
      DrawHelp();
      ImGui::SameLine();
      if (IconButton("reload", Icon::kReload, "Read the subtitle files again")) {
        if (Unsaved()) {
          ask_reload_ = true;
        } else {
          ReloadTexts();
          Refilter();
          Status("Read the subtitle files again.");
        }
      }
    });
    ImGui::Spacing();
  }

  // Reload with unsaved changes: asked first.
  void DrawReloadQuestion() {
    if (ask_reload_) {
      ImGui::OpenPopup("Reload?");
      ask_reload_ = false;
    }
    if (!ImGui::BeginPopupModal("Reload?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::Text("Throw away %d unsaved change(s) and read the files again?", Unsaved());
    if (ImGui::Button("Throw away and reload")) {
      ReloadTexts();
      Refilter();
      ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }

  // Searching and narrowing the list (the first row of the list's panel).
  void DrawSearchRow() {
    const int filters = int(in_scope_only_) + int(without_text_only_) + int(unchecked_only_) + int(hide_unused_) +
                        int(review_only_) + int(no_character_only_) + int(names_button_only_) +
                        int(too_long_only_) + int(in_mod_only_);
    const std::string filter_label = filters ? "Filter (" + std::to_string(filters) + ")" : std::string("Filter");
    const float filter_w =
        ImGui::GetFrameHeight() + ImGui::CalcTextSize(filter_label.c_str()).x + ImGui::GetStyle().FramePadding.x;
    IconLabel(Icon::kSearch);
    float left = filter_w + ImGui::GetStyle().ItemSpacing.x;
    if (!search_.empty()) left += ImGui::GetFrameHeight() + 2;
    ImGui::SetNextItemWidth(-left);
    if (arabic_text::InputText("##search", "file, speaker, words, ID", &search_)) Refilter();
    if (!search_.empty()) {
      ImGui::SameLine(0, 2);
      if (IconButton("clear_search", Icon::kDelete, "Clear the search")) {
        search_.clear();
        Refilter();
        scroll_to_ = true;
      }
    }
    ImGui::SameLine();
    if (IconButton("filter", Icon::kFilter, "Which lines the list shows", filter_label.c_str(), filters > 0) ||
        Asked("filters")) {
      ImGui::OpenPopup("filters");
    }
    if (show_filters_) {  // --filter=: its box open, once the lines are there
      if (List() && !List()->empty()) {
        show_filters_ = false;
        Refilter();
        ImGui::OpenPopup("filters");
      }
    }
    if (!ImGui::BeginPopup("filters")) return;
    bool changed = false;
    changed |= ImGui::Checkbox("Only lines the game subtitles", &in_scope_only_);
    changed |= ImGui::Checkbox("Only lines without text", &without_text_only_);
    if (InMod()) changed |= ImGui::Checkbox("Only lines this mod changes", &in_mod_only_);
    else changed |= ImGui::Checkbox("Only lines not checked", &unchecked_only_);
    changed |= ImGui::Checkbox("Hide lines marked unused", &hide_unused_);
    if (!InMod()) changed |= ImGui::Checkbox("Only lines that need reviewing", &review_only_);
    // How many are left, of this tab's lines (unused ones aren't work to do).
    int no_character = 0;
    if (List()) {
      for (const Clip& c : *List()) no_character += NoCharacter(c) && !UnusedMark(c);
    }
    changed |= ImGui::Checkbox(
        ("Only subtitles with no character chosen (" + std::to_string(no_character) + ")").c_str(),
        &no_character_only_);
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Lines that have a subtitle, but at least one of its pieces doesn't say who speaks.\n"
                        "Pick the character in the box beside the piece's words.");
    }
    int names_button = 0;
    if (List()) {
      for (const Clip& c : *List()) names_button += NamesButton(c) && !UnusedMark(c);
    }
    changed |= ImGui::Checkbox(
        ("Only lines naming a button without its picture (" + std::to_string(names_button) + ")").c_str(),
        &names_button_only_);
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("\"the Y button\", \"the right trigger\"... written as words. \"Show as pictures\" under the\n"
                        "piece's words puts the pictures in.");
    }
    int too_long = 0;
    if (List()) {
      for (const Clip& c : *List()) too_long += TooLong(c) && !UnusedMark(c);
    }
    changed |= ImGui::Checkbox(("Only lines with a long subtitle (" + std::to_string(too_long) + ")").c_str(),
                               &too_long_only_);
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("A piece with more letters than two rows take (about %d).\n"
                        "The game shows it in smaller letters; splitting it reads better.",
                        2 * subtitles::layout::kLettersARow);
    }
    if (changed) Refilter();
    ImGui::EndPopup();
  }

  void DrawHelp() {
    if (!ImGui::BeginPopup("help")) return;
    const auto row = [](const char* what, const char* how) {
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      ImGui::TextUnformatted(what);
      ImGui::TableNextColumn();
      ImGui::TextDisabled("%s", how);
    };
    if (ImGui::BeginTable("help_table", 2, ImGuiTableFlags_SizingFixedFit)) {
      row("Play from the cursor / pause / go on", "Space");
      row("Once more from where it last began", "R");
      row("Play the whole line from the start", "Shift+Space");
      row("Play the selected piece", "Enter");
      row("Put the cursor there", "click the waveform (Space plays)");
      row("Select a piece", "click it on the waveform, or its number");
      row("Resize the selected piece", "drag its edge");
      row("Move the selected piece", "drag inside it");
      row("Split / new piece", "S / N, or right-click the waveform");
      row("Delete the selected piece", "Delete");
      row("Zoom / scroll / height", "Ctrl+wheel / wheel / Shift+wheel");
      row("Volume", "drag or wheel over it, double-click = 40 %");
      row("Previous / next line", "Up / Down");
      row("Mark as checked, go to the next unchecked", "Ctrl+Enter");
      row("Whose check it is", "green tick = yours, blue tick = somebody else's (the name: point at the line)");
      row("Sort the list", "click a column's title; again = the other way round, then the original order");
      row("Choose where the second row begins", "Enter while typing (else the game picks the best place)");
      row("Copy the file name", "Click the name over the waveform, or right-click the line in the list");
      row("Copy / paste a whole line's subtitles", "Ctrl+Shift+C / Ctrl+Shift+V, or right-click it in the list");
      row("Put a button's picture into the words", "Ctrl+B while typing, or the piece's controller symbol");
      row("Undo / redo", "Ctrl+Z / Ctrl+Y or Ctrl+Shift+Z");
      row("Save", "Ctrl+S");
      ImGui::EndTable();
    }
    ImGui::EndPopup();
  }

  // A line whose words name a button that isn't shown as its picture yet.
  // TOO LONG (2026-12-26): the game shows a piece in two rows, never three, worked out by
  // its own code (src/subtitles/layout.h): at most kLettersARow letters a row, a button's
  // picture as two. More than that = smaller letters for that piece.
  struct RowsInGame {
    int letters = 0;
    bool long_ = false;
    bool too_long() const { return long_; }
  };
  const RowsInGame& RowsOf(const std::string& words) {
    if (rows_in_game_.size() > 20000) rows_in_game_.clear();  // (every state of a text while typing)
    const auto [it, made] = rows_in_game_.try_emplace(words);
    if (!made) return it->second;
    std::u16string text;
    for (const RichRun& run : SplitTags(words)) {
      if (run.is_tag) {
        text += u"##";
        continue;
      }
      const std::string plain = arabic_text::WithoutMarks(run.text);  // (a mark sits on its letter in the game)
      const char* at = plain.c_str();
      const char* const end = at + plain.size();
      while (at < end) {
        unsigned c = 0;
        at += std::max(1, ImTextCharFromUtf8(&c, at, end));
        text += c < 0x10000 ? char16_t(c) : u'?';
      }
    }
    using subtitles::layout::kLettersARow;
    const auto pages = subtitles::layout::Pages(
        text, [](std::u16string_view s) { return float(s.size()); }, float(kLettersARow), kLettersARow, 0);
    RowsInGame& r = it->second;
    r.letters = int(text.size());
    r.long_ = pages.size() > 1;
    return r;
  }
  bool TooLong(const Clip& c) {
    const auto* pieces = PiecesOf(c);
    return pieces && std::any_of(pieces->begin(), pieces->end(), [&](const Piece& p) { return RowsOf(p.text).too_long(); });
  }

  bool NamesButton(const Clip& c) {
    const auto* pieces = PiecesOf(c);
    return pieces && std::any_of(pieces->begin(), pieces->end(),
                                 [](const Piece& p) { return WithButtonTags(p.text) != p.text; });
  }

  // A line with words, at least one piece of which names no speaker.
  bool NoCharacter(const Clip& c) {
    const auto* pieces = PiecesOf(c);
    return pieces && std::any_of(pieces->begin(), pieces->end(), [](const Piece& p) {
             return p.speaker.find_first_not_of(" \t") == std::string::npos;
           });
  }

  // SORTING THE LIST (2027-01-02): a click on a column's title sorts by it, a
  // second click turns it round, a third goes back to the disc's own order. The
  // small arrow in the title shows which way. Up / Down and "next unchecked"
  // follow the order shown. A line doesn't move while it is being worked on:
  // the list is sorted again at the next click on a title, or a new filter.
  enum SortColumn { kSortState, kSortFile, kSortSpeaker, kSortLength, kSortSubs };
  void DrawSortHeaders() {
    static constexpr const char* kTips[] = {
        "Sort by state: to do, changed since checked, checked, unused",
        "Sort by name", "Sort by speaker", "Sort by length", "Sort by number of subtitles"};
    ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
    for (int i = 0; i < ImGui::TableGetColumnCount(); ++i) {
      if (!ImGui::TableSetColumnIndex(i)) continue;
      ImGui::PushID(i);
      ImGui::TableHeader(ImGui::TableGetColumnName(i));
      ImGui::PopID();
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ImGui::SetTooltip("%s\nClick again: the other way round, then the original order", kTips[i]);
      }
    }
    if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs(); specs && specs->SpecsDirty) {
      const bool any = specs->SpecsCount > 0;
      SortBy(any ? specs->Specs[0].ColumnIndex : -1,
             any && specs->Specs[0].SortDirection == ImGuiSortDirection_Descending);
      specs->SpecsDirty = false;
    }
  }
  void SortBy(int column, bool down) {
    if (column == sort_column_ && down == sort_down_) return;
    sort_column_ = column;
    sort_down_ = down;
    Refilter();
    scroll_to_ = true;  // the selected line stays in view
  }
  // shown_ (in the disc's order) -> the order picked. Equal ones keep the disc's.
  void SortShown() {
    if (sort_column_ < 0) return;
    const auto& clips = *List();
    struct Key {
      double number = 0;
      std::string words;
      int index = 0;
    };
    std::vector<Key> keys;
    keys.reserve(shown_.size());
    for (const int i : shown_) {
      const Clip& c = clips[size_t(i)];
      Key k;
      k.index = i;
      const auto* pieces = PiecesOf(c);
      switch (sort_column_) {
        case kSortState: {
          const CheckState state = pieces && !pieces->empty() ? StateOf(c) : CheckState::kNone;
          if (InMod()) k.number = ChangedInMod(c) ? 0 : 1;
          else k.number = UnusedMark(c) ? 4 : state == CheckState::kOk ? 2 : state == CheckState::kChanged ? 1
                          : InScope(c.family) ? 0 : 3;
          break;
        }
        case kSortFile: k.words = Lower(c.file.empty() ? c.movie : c.file); break;
        case kSortSpeaker: k.words = Lower(c.speaker); break;
        case kSortLength: k.number = c.seconds(); break;
        // ("none" where there should be some counts less than an empty cell.)
        case kSortSubs: k.number = pieces && !pieces->empty() ? double(pieces->size()) : InScope(c.family) ? -1 : 0; break;
      }
      keys.push_back(std::move(k));
    }
    std::stable_sort(keys.begin(), keys.end(), [&](const Key& a, const Key& b) {
      const Key &x = sort_down_ ? b : a, &y = sort_down_ ? a : b;
      return x.number != y.number ? x.number < y.number : x.words < y.words;
    });
    for (size_t i = 0; i < keys.size(); ++i) shown_[i] = keys[i].index;
  }

  void Refilter() {
    if (!List()) return;
    const Clip* was = clip();
    const std::string keep = was ? KeyFor(*was) : std::string();
    shown_.clear();
    const std::string needle = Searched(search_);
    const auto& clips = *List();
    for (size_t i = 0; i < clips.size(); ++i) {
      const Clip& c = clips[i];
      if (in_scope_only_ && !InScope(c.family)) continue;
      const auto* pieces = PiecesOf(c);
      if (without_text_only_ && pieces && !pieces->empty()) continue;
      if (in_mod_only_ && !ChangedInMod(c)) continue;
      if (unchecked_only_ && StateOf(c) == CheckState::kOk) continue;
      if (hide_unused_ && UnusedMark(c)) continue;
      const Review* review = ReviewOf(c);
      if (review_only_ && !(review && review->needs_review)) continue;
      if (no_character_only_ && !NoCharacter(c)) continue;
      if (names_button_only_ && !NamesButton(c)) continue;
      if (too_long_only_ && !TooLong(c)) continue;
      if (!needle.empty()) {
        bool hit = Lower(c.name).find(needle) != std::string::npos || Hex(c.id).find(needle) == 0;
        if (pieces) {
          for (const Piece& p : *pieces) {
            hit |= Searched(p.text).find(needle) != std::string::npos || Searched(p.speaker).find(needle) != std::string::npos;
          }
        }
        if (review) hit |= Searched(review->note).find(needle) != std::string::npos;  // notes are searched too
        if (!hit) continue;
      }
      shown_.push_back(int(i));
    }
    SortShown();
    selected_ = -1;
    for (size_t i = 0; i < shown_.size(); ++i) {
      if (!keep.empty() && KeyFor(clips[size_t(shown_[i])]) == keep) selected_ = int(i);
    }
  }

  void SelectRow(int row, bool scroll) {
    if (row < 0 || row >= int(shown_.size()) || row == selected_) return;
    selected_ = row;
    scroll_to_ = scroll;
    sel_piece_ = -1;
    caret_piece_ = -1;
    cursor_ = paused_at_ = -1;
    again_from_ = 0;
    player_.Stop();
    pcm_ = {};
    decode_error_.clear();
    DecodeSelected();
  }

  // The selected line's sound: a voice clip, or a cartoon's dialogue track
  // in the picked voice language (+ its music and effects if asked).
  void DecodeSelected() {
    player_.Stop();
    pcm_ = {};
    decode_error_.clear();
    view_from_ = 0;
    view_len_ = 0;
    peaks_key_ = {};
    const Clip* c = clip();
    if (!c) return;
    video_.Close();
    if (!c->movie.empty()) {
      std::string video_error;
      if (!video_.Open(movies_.ArchiveOf(*c), *c, &video_error)) {
        std::printf("video: %s\n", video_error.c_str());
      }
      const auto t0 = Clock::now();
      movies_.Decode(*c, VoiceKey(), &stems_, &decode_error_);
      Remix();
      std::printf("decoded %s (%s) in %.2f s, %.1f s of sound\n", c->movie.c_str(), VoiceKey().c_str(),
                  std::chrono::duration<double>(Clock::now() - t0).count(),
                  pcm_.rate ? double(pcm_.frames()) / pcm_.rate : 0.0);
      std::fflush(stdout);
    } else if (archive_) {
      archive_->Decode(*c, &stems_, &decode_error_);
      Remix();
    }
  }

  void DrawList() {
    DrawSearchRow();
    // Voice lines or cartoons.
    if (ImGui::BeginTabBar("kind")) {
      const bool was = cartoons_;
      // (force_tab_: the code picked the tab, e.g. --select=<movie>.)
      // ImGui moves to a tab asked for this way a frame later: until then
      // the tabs' answers are not the player's choice and are ignored.
      const bool forced = force_tab_;
      const ImGuiTabItemFlags voices_flags = forced && !cartoons_ ? ImGuiTabItemFlags_SetSelected : 0;
      const ImGuiTabItemFlags cartoons_flags = forced && cartoons_ ? ImGuiTabItemFlags_SetSelected : 0;
      force_tab_ = false;
      bool picked_cartoons = cartoons_;
      if (ImGui::BeginTabItem("Voice lines", nullptr, voices_flags)) {
        picked_cartoons = false;
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem("Cartoons", nullptr, cartoons_flags)) {
        picked_cartoons = true;
        ImGui::EndTabItem();
      }
      if (tab_settle_ > 0) --tab_settle_;
      else if (!forced) cartoons_ = picked_cartoons;
      if (forced) tab_settle_ = 2;
      ImGui::EndTabBar();
      if (was != cartoons_) {
        selected_ = -1;
        Refilter();
        SelectRow(0, true);
      }
    }
    if (InMod()) ImGui::TextDisabled("%zu listed", shown_.size());
    else DrawCheckCounter();
    // The columns: state (a symbol) | file | who | length | pieces. All but
    // the file are as wide as their contents need; the file name gets the
    // rest, and a name too long loses its MIDDLE (its end tells takes apart:
    // "..._ch*" / "..._pl2"). Everything else about a line is in its tooltip.
    const float font = ImGui::GetFontSize();
    const ImGuiTableFlags flags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_NoSavedSettings |
                                  ImGuiTableFlags_Sortable | ImGuiTableFlags_SortTristate;
    const bool narrow = ImGui::GetContentRegionAvail().x < font * 25;  // no room for who: in the tooltip
    const bool tiny = ImGui::GetContentRegionAvail().x < font * 20;    // nor for the length
    if (!ImGui::BeginTable("lines", 5, flags)) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("##state", ImGuiTableColumnFlags_WidthFixed, font * 2.5f);  // (kSort... = these, in order)
    ImGui::TableSetupColumn("Line", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("Speaker", ImGuiTableColumnFlags_WidthFixed |
                                           (narrow ? ImGuiTableColumnFlags_Disabled : 0), font * 5.0f);
    ImGui::TableSetupColumn("Length", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending |
                                          (tiny ? ImGuiTableColumnFlags_Disabled : 0), font * 3.8f);
    ImGui::TableSetupColumn("Subs", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending,
                            font * 3.6f);
    DrawSortHeaders();
    TextFile* t = text();
    bool open_menu = false;
    ImGuiListClipper clipper;
    clipper.Begin(int(shown_.size()));
    if (scroll_to_ && selected_ >= 0) clipper.IncludeItemByIndex(selected_);
    while (clipper.Step()) {
      for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
        const Clip& c = (*List())[size_t(shown_[size_t(row)])];
        const auto* pieces = PiecesOf(c);
        const bool has_text = pieces && !pieces->empty();
        const Check* found = nullptr;
        const CheckState check = has_text ? StateOf(c, &found) : CheckState::kNone;
        const Unused* unused = UnusedMark(c);
        const Review* review = ReviewOf(c);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::PushID(row);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::Selectable("##row", row == selected_, ImGuiSelectableFlags_SpanAllColumns)) SelectRow(row, false);
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {  // right-click: select it, then its menu
          SelectRow(row, false);
          open_menu = true;
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) RowTooltip(c, found, check, unused, review);
        if (scroll_to_ && row == selected_) {
          ImGui::SetScrollHereY(0.4f);
          scroll_to_ = false;
        }
        ImGui::PopID();
        // The state symbols: checked / changed / unused / to do, then flag or note.
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const auto symbol = [&](Icon icon, const ImVec4& colour, float x) {
          DrawIcon(dl, icon, ImVec2(at.x + x, at.y), font, ImGui::GetColorU32(colour));
        };
        if (InMod()) {
          if (ChangedInMod(c)) {
            dl->AddCircleFilled(ImVec2(at.x + font * 0.5f, at.y + font * 0.5f), font * 0.3f,
                                ImGui::GetColorU32(ImGuiCol_CheckMark));
          }
        } else if (unused) symbol(Icon::kHide, check == CheckState::kOk ? CheckColour(*found) : kUnusedColour, 0);
        else if (check == CheckState::kOk) symbol(Icon::kCheck, CheckColour(*found), 0);
        else if (check == CheckState::kChanged) symbol(Icon::kReload, kWarnColour, 0);
        else if (InScope(c.family)) {
          dl->AddCircle(ImVec2(at.x + font * 0.5f, at.y + font * 0.5f), font * 0.26f,
                        ImGui::GetColorU32(ImGuiCol_TextDisabled), 16, 1.4f);
        }
        if (review) {
          symbol(review->needs_review ? Icon::kFlag : Icon::kNote,
                 review->needs_review ? kReviewColour : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), font * 1.25f);
        }
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(Elide(c.file.empty() ? c.movie : c.file, ImGui::GetContentRegionAvail().x).c_str());
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", c.speaker.c_str());
        ImGui::TableNextColumn();
        ImGui::Text("%.2f s", c.seconds());
        ImGui::TableNextColumn();
        const bool edited = t && IsEdited(*t, c);
        if (has_text && TooLong(c)) ImGui::TextColored(kWarnColour, "%zu%s", pieces->size(), edited ? " *" : "");
        else if (has_text) ImGui::Text("%zu%s", pieces->size(), edited ? " *" : "");
        else if (InScope(c.family)) ImGui::TextColored(kBadColour, "none%s", edited ? " *" : "");
      }
    }
    ImGui::EndTable();
    if (open_menu || Asked("row_menu")) ImGui::OpenPopup("row_menu");
    if (clip() && ImGui::BeginPopup("row_menu")) {
      ImGui::TextDisabled("%s", clip()->movie.empty() ? clip()->file.c_str() : clip()->movie.c_str());
      if (!InMod() && StateOf(*clip()) != CheckState::kOk && ImGui::MenuItem("Mark as checked")) MarkChecked(true);
      CopyPasteItems();
      ImGui::EndPopup();
    }
  }

  // All about a list row that its columns don't say.
  void RowTooltip(const Clip& c, const Check* found, CheckState check, const Unused* unused, const Review* review) {
    std::string tip = (c.movie.empty() ? c.file : c.movie) + "\n" + FamilyName(c.family) + ", " + c.speaker + ", " +
                      std::to_string(int(std::lround(c.seconds()))) + " s";
    if (unused) tip += "\nUnused: the game never plays it (" + unused->name + ", " + unused->date + ")";
    if (check == CheckState::kOk && found) tip += "\nChecked by " + found->name + " on " + found->date + (Mine(*found) ? "" : " (blue: not you)");
    else if (check == CheckState::kChanged && found) {
      tip += "\nChanged since " + found->name + " checked it on " + found->date;
    } else if (InScope(c.family)) {
      tip += "\nNot checked yet";
    }
    if (TooLong(c)) tip += "\nHas a long subtitle (smaller letters in the game)";
    if (review) {
      if (review->needs_review) tip += "\nNeeds reviewing";
      if (!review->note.empty()) tip += "\nNote: " + review->note;
      tip += "\n(" + review->name + ", " + review->date + ")";
    }
    arabic_text::SetTooltip(tip);
  }

  // The visible part of the waveform as min / max per pixel column, made
  // again only when the view or the width changes.
  void BuildPeaks(double from, double len, int width) {
    const PeaksKey key{from, len, width};
    if (key == peaks_key_) return;
    peaks_key_ = key;
    peaks_.assign(size_t(std::max(width, 1)), {0.0f, 0.0f});
    if (pcm_.frames() == 0 || len <= 0 || width <= 0) return;
    for (int x = 0; x < width; ++x) {
      const size_t a = size_t(std::max(0.0, (from + len * x / width) * pcm_.rate));
      const size_t b = std::max(a + 1, size_t(std::max(0.0, (from + len * (x + 1) / width) * pcm_.rate)));
      float lo = 0, hi = 0;
      for (size_t f = a; f < b && f < pcm_.frames(); ++f) {
        const float v = 0.5f * (pcm_.stereo[f * 2] + pcm_.stereo[f * 2 + 1]);
        lo = std::min(lo, v);
        hi = std::max(hi, v);
      }
      peaks_[size_t(x)] = {lo, hi};
    }
  }

  void DrawLine() {
    const Clip* c = clip();
    if (!c) {
      ImGui::TextDisabled("Pick a line on the left.");
      return;
    }
    const double length = Length();
    DrawLineHeader(*c);
    if (!decode_error_.empty()) ImGui::TextColored(kWarnColour, "%s", decode_error_.c_str());
    if (OwnTimes()) {
      Times state;
      const std::vector<Piece> view = View(*c, &state);
      const std::string voice = VoiceKey();
      bool all_whole = !view.empty();
      for (const Piece& p : view) all_whole &= p.whole();
      if (view.empty()) {
      } else if (all_whole) {
        ImGui::TextDisabled("A whole line: it lasts as long as the %s sound, nothing to time.", voice.c_str());
      } else if (state == Times::kOwn) {
        ImGui::TextColored(kGoodColour, "Own %s times.", voice.c_str());
      } else if (state == Times::kNotMatching) {
        ImGui::TextColored(kWarnColour, "The %s times no longer fit the pieces: showing the English times.",
                           voice.c_str());
      } else {
        ImGui::TextColored(kWarnColour, "No %s times yet: showing the English times (drag an edge to change).",
                           voice.c_str());
      }
    }
    ImGui::Spacing();
    DrawToolbar(length);

    // The subtitles as they'd show at the play head / cursor, then the
    // waveform, then the pieces; dividers between. A cartoon has a picture
    // (tall); a voice line has none, so its preview is only a strip with the
    // subtitle and the pieces get the room.
    const float font = ImGui::GetFontSize();
    const float room = ImGui::GetContentRegionAvail().y;
    const float least_wave = font * 4, least_pieces = font * 8;  // always left for the others
    if (wave_h_ <= 0) wave_h_ = font * 8;
    if (show_preview_) {
      float& wanted = video_.open() ? preview_h_ : strip_h_;
      if (wanted <= 0) wanted = video_.open() ? room * 0.42f : font * 4.6f;
      const float most = std::max(font * 3, room - least_wave - least_pieces);
      float height = std::min(wanted, most);
      ImGui::BeginChild("preview", ImVec2(0, height), ImGuiChildFlags_None,
                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
      DrawPreview(*c, length);
      ImGui::EndChild();
      const float before = height;
      Splitter("##preview_split", false, &height, font * 3, most);
      if (height != before) wanted = height;  // dragged (a small window alone doesn't change the choice)
    }
    const float wave_room = std::max(least_wave, ImGui::GetContentRegionAvail().y - least_pieces);
    const float wave = std::min(wave_h_, wave_room);
    DrawWaveform(*c, length, wave);
    float height = wave;
    Splitter("##wave_split", false, &height, font * 3, wave_room);
    if (height != wave) wave_h_ = height;
    DrawPieces(*c, length);
  }

  // The line's name with its state beside it, its facts in grey below, the
  // note's box when there is one (or it was asked for).
  void DrawLineHeader(const Clip& c) {
    const std::string name = c.movie.empty() ? c.file : c.movie;
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.3f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(name.c_str());
    ImGui::PopFont();
    if (ImGui::IsItemClicked()) CopyFileName(c);
    if (ImGui::IsItemHovered()) {
      ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
      ImGui::SetTooltip("Click to copy the file name\n%s\n%s%u Hz, %u stream(s)", c.name.c_str(),
                        c.movie.empty() ? ("sound ID " + Hex(c.id) + "\n").c_str() : "", c.rate, c.streams);
    }
    const Unused* unused = UnusedMark(c);
    const Review* review = ReviewOf(c);
    const Check* check = nullptr;
    const CheckState state = StateOf(c, &check);
    const std::string key = KeyFor(c);
    if (note_key_ != key) {  // another line selected (or reloaded): its note into the box
      note_key_ = key;
      note_buf_ = review ? review->note : std::string();
      show_note_ = !note_buf_.empty();
    }
    RightGroup("line_state", [&] {
      if (InMod()) {
        ImGui::BeginDisabled(!ChangedInMod(c));
        if (IconButton("ports", Icon::kReload, "Back to the port's own line", "Use the original")) UsePortsLine();
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (IconButton("line_menu", Icon::kMenu, "More for this line") || Asked("line_menu")) {
          ImGui::OpenPopup("line_menu");
        }
        DrawLineMenu(c);
        return;
      }
      DrawCheckButton(state, check);
      Divider();
      const bool needs = review && review->needs_review;
      if (IconButton("needs_review", Icon::kFlag,
                     needs ? "Flagged for another look (click to take the flag off).\nThe list's filter can show only "
                             "flagged lines."
                           : "Something here needs another look (times, words, the speaker...): flag it,\nfor every "
                             "language and everyone (saved in review.tsv with your name).\nSay what in the note.",
                     needs ? "Needs review" : "Flag", needs)) {
        MarkNeedsReview(!needs);
        if (!needs) show_note_ = true;  // room to say why
      }
      ImGui::SameLine();
      if (IconButton("note", Icon::kNote, "Show / hide the note on this line (all languages)", "Note", show_note_)) {
        show_note_ = !show_note_;
        focus_note_ = show_note_ && note_buf_.empty();
      }
      ImGui::SameLine();
      if (IconButton("unused", Icon::kHide,
                     unused ? "Marked unused: the game never plays it (click: it is used after all)"
                            : "The game never plays this sound: mark it unused, for every language and everyone\n"
                              "(saved in unused.tsv with your name). It can still be checked.",
                     "Unused", unused != nullptr)) {
        MarkUnused(!unused);
      }
      ImGui::SameLine();
      if (IconButton("line_menu", Icon::kMenu, "More for this line") || Asked("line_menu")) {
        ImGui::OpenPopup("line_menu");
      }
      DrawLineMenu(c);
    });
    // The facts: what it is, who checked it, who marked it unused.
    ImGui::TextDisabled("%s, %.2f s, %s", FamilyName(c.family), c.seconds(),
                        c.movie.empty() ? c.speaker.c_str() : (VoiceKey() + " dialogue").c_str());
    const auto fact = [](const ImVec4& colour, const std::string& words) {
      ImGui::SameLine(0, ImGui::GetFontSize());
      ImGui::TextColored(colour, "%s", words.c_str());
    };
    if (state == CheckState::kOk) fact(CheckColour(*check), "Checked by " + check->name + " on " + check->date);
    else if (state == CheckState::kChanged) {
      fact(kWarnColour, "Changed since " + check->name + " checked it on " + check->date);
    }
    if (unused) fact(kUnusedColour, "Unused (" + unused->name + ", " + unused->date + ")");
    if (show_note_) DrawNote(review);
  }

  // The check button: "Mark as checked" (grey), "Checked" (green; its popup
  // can take the check off), "Check again" (changed since).
  void DrawCheckButton(CheckState state, const Check* check) {
    const std::string voice = VoiceKey();
    if (state == CheckState::kOk) {
      const bool mine = Mine(*check);  // green; blue = somebody else's
      ImGui::PushStyleColor(ImGuiCol_Button, mine ? ImVec4(0.18f, 0.42f, 0.24f, 1.0f) : ImVec4(0.16f, 0.34f, 0.56f, 1.0f));
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                            mine ? ImVec4(0.22f, 0.50f, 0.29f, 1.0f) : ImVec4(0.20f, 0.42f, 0.68f, 1.0f));
      if (IconButton("checked", Icon::kCheck, nullptr, "Checked")) ImGui::OpenPopup("check_menu");
      ImGui::PopStyleColor(2);
      if (ImGui::BeginPopup("check_menu")) {
        ImGui::TextDisabled("Checked by %s on %s (%s voices)", check->name.c_str(), check->date.c_str(), voice.c_str());
        if (ImGui::MenuItem("Remove the check")) MarkChecked(false);
        ImGui::EndPopup();
      }
      return;
    }
    const char* label = state == CheckState::kChanged ? "Check again" : "Mark as checked";
    if (IconButton("mark_checked", Icon::kCheck, nullptr, label)) MarkChecked(true);
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("You listened to this line with the %s voices and its pieces, times, speakers and words "
                        "are right.\nSaved with your name and today's date; any later change shows it as changed.\n"
                        "Ctrl+Enter does it and goes to the next unchecked line.",
                        voice.c_str());
    }
  }

  // THE TOOLBAR: play, time, split, new (left) | volume, zoom, view (right).
  void DrawToolbar(double length) {
    const bool playing = player_.playing();
    if (IconButton("from_start", Icon::kPlayFromStart, "Play the whole line from the start (Shift+Space)")) {
      player_.Play(pcm_, 0);
    }
    ImGui::SameLine();
    // One button for play and pause, like Space.
    if (IconButton("play", playing ? Icon::kPause : Icon::kPlay,
                   playing ? "Pause (Space)" : "Play from the cursor, or go on after a pause (Space)", nullptr,
                   playing)) {
      PlayOrPause();
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(FormatTime(playing ? player_.Position() : std::max(0.0, cursor_)).c_str());
    ImGui::SameLine(0, ImGui::GetStyle().ItemInnerSpacing.x);
    ImGui::TextDisabled("/ %s", FormatTime(length).c_str());
    Divider();
    if (IconButton("split", Icon::kSplit, "Split the piece at the play head / cursor (S)", "Split")) {
      SplitAt(SplitPoint());
    }
    ImGui::SameLine();
    if (IconButton("new", Icon::kAdd, "A new piece at the cursor (N)", "New")) AddAt(std::max(0.0, cursor_));

    RightGroup("tools", [&] {
      IconLabel(Icon::kVolume);
      float volume = player_.volume() * 100.0f;
      if (SlimSlider("##volume", &volume, 0, 200, ImGui::GetFontSize() * 6, false, kDefaultVolume)) {
        player_.SetVolume(std::round(volume) / 100.0f);
        settings_dirty_ = true;
      }
      if (ImGui::IsItemHovered()) ImGui::SetTooltip("Volume, kept for next time (double-click: %.0f %%)", kDefaultVolume);
      SliderValue("200 %", "%.0f %%", player_.volume() * 100.0f);
      if (stems_.parts.size() > 1) {  // a cutscene's or cartoon's separate parts
        ImGui::SameLine();
        if (ImGui::Button("Mixer") || Asked("mixer")) ImGui::OpenPopup("mixer");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Dialogue, music and effects: each on / off and its volume");
        if (ImGui::BeginPopup("mixer")) {
          DrawMixer();
          ImGui::EndPopup();
        }
      }
      Divider();
      DrawZoom(length);
      Divider();
      if (IconButton("view", Icon::kPreview, "What is shown, and how", "View") || Asked("view")) {
        ImGui::OpenPopup("view");
      }
      DrawViewMenu();
    });
    // Written once the volume is let go, not at every step of a drag.
    if (settings_dirty_ && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) WriteSettings();
  }

  // A part's name in the mixer: the dialogue is one part whatever language.
  static std::string MixKey(const std::string& name) {
    return name.starts_with("Dialogue") ? std::string("Dialogue") : name;
  }

  // pcm_ (what plays and what the waveform shows) = the parts that are on,
  // each at its game balance x its volume. A playing line goes on from the
  // same moment with the new mix.
  void Remix() {
    const bool playing = player_.playing();
    const double at = playing ? player_.Position() : 0;
    player_.Stop();  // (the sound device reads pcm_ while it plays)
    pcm_.rate = stems_.rate;
    size_t samples = 0;
    for (const Stem& part : stems_.parts) samples = std::max(samples, part.stereo.size());
    pcm_.stereo.assign(samples, 0.0f);
    for (const Stem& part : stems_.parts) {
      const auto it = mixer_.find(MixKey(part.name));
      const bool chosen = it != mixer_.end() && it->second.chosen;
      const bool on = chosen ? it->second.on : part.on;
      if (!on) continue;
      const float gain = part.balance * (it != mixer_.end() ? it->second.percent : 100) / 100.0f;
      for (size_t i = 0; i < part.stereo.size(); ++i) pcm_.stereo[i] += part.stereo[i] * gain;
    }
    for (float& v : pcm_.stereo) v = std::clamp(v, -1.0f, 1.0f);
    peaks_key_ = {};
    if (playing) player_.Play(pcm_, at);
  }

  // The mixer's popup (sounds with more than one part): each part on / off
  // and its volume (0-200 %), applied at once.
  void DrawMixer() {
    bool changed = false;
    if (ImGui::BeginTable("mixer_table", 3, ImGuiTableFlags_SizingFixedFit)) {
      for (const Stem& part : stems_.parts) {
        MixPart& m = mixer_[MixKey(part.name)];
        if (!m.chosen) m.on = part.on;
        ImGui::PushID(part.name.c_str());
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        if (ImGui::Checkbox(part.name.c_str(), &m.on)) {
          m.chosen = true;
          changed = true;
        }
        ImGui::BeginDisabled(!m.on);
        ImGui::TableNextColumn();
        float level = float(m.percent);
        if (SlimSlider("##level", &level, 0, 200, ImGui::GetFontSize() * 8, false, 100)) {
          m.percent = int(std::lround(level));
          m.chosen = true;
          changed = true;
        }
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%d %%", m.percent);
        ImGui::EndDisabled();
        ImGui::PopID();
      }
      ImGui::EndTable();
    }
    if (changed) Remix();
  }

  // ZOOM: how many seconds the waveform shows (time stretch: - / + / Fit, or
  // the slider). The wheel over the waveform does the same (Ctrl+wheel: zoom,
  // Shift+wheel: height; the wheel alone scrolls).
  void DrawZoom(double length) {
    ImGui::BeginDisabled(length <= 0);
    const double shown = view_len_ > 0 ? std::min(view_len_, length) : length;
    const auto zoom_to = [&](double len) {
      len = std::clamp(len, std::min(length, 0.5), length);
      const double centre = (cursor_ >= view_from_ && cursor_ <= view_from_ + shown) ? cursor_
                                                                                     : view_from_ + shown * 0.5;
      view_from_ = centre - len * 0.5;
      view_len_ = len;
    };
    if (IconButton("zoom_out", Icon::kZoomOut, "Zoom out (Ctrl+wheel)")) zoom_to(shown * 1.5);
    ImGui::SameLine();
    // The slider: right = closer (1 = 0.5 s shown, 0 = the whole sound), so
    // it goes the same way as the - and + around it.
    const double least = std::min(length, 0.5);
    const double span = length > least ? std::log(length / least) : 0;
    float close = span > 0 && shown > 0 ? float(std::log(length / shown) / span) : 0.0f;
    if (SlimSlider("##zoom", &close, 0, 1, ImGui::GetFontSize() * 6, false, 0) && span > 0) {
      zoom_to(length * std::exp(-double(close) * span));
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("The waveform shows %.1f s of %.1f s", shown, length);
    ImGui::SameLine();
    if (IconButton("zoom_in", Icon::kZoomIn, "Zoom in (Ctrl+wheel)")) zoom_to(shown / 1.5);
    ImGui::SameLine();
    if (IconButton("fit", Icon::kFit, "Show the whole line")) {
      view_from_ = 0;
      view_len_ = length;
    }
    ImGui::EndDisabled();
  }

  // The "View" popup: things set once in a while, out of the toolbar's way.
  void DrawViewMenu() {
    if (!ImGui::BeginPopup("view")) return;
    if (ImGui::Checkbox("Preview the subtitles", &show_preview_)) settings_dirty_ = true;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Waveform height");
    ImGui::SameLine();
    SlimSlider("##height", &amp_, 0.5f, 16.0f, ImGui::GetFontSize() * 8, true, 1);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("For quiet speech (Shift+wheel over the waveform; double-click: 1x)");
    SliderValue("16.0x", "%.1fx", amp_);
    // BUTTON TAGS: which pictures the preview and the "Shows as" lines draw
    // ({Y} -> the key bound to heavy attack, or a controller's button).
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Button pictures");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.0f);
    if (ImGui::BeginCombo("##button_style", StyleName(buttons_->style))) {
      for (int i = 0; i < int(ButtonStyle::kCount); ++i) {
        const ButtonStyle st = ButtonStyle(i);
        if (ImGui::Selectable(StyleName(st), st == buttons_->style)) buttons_->style = st;
      }
      ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Button tags ({A} {B} {X} {Y} {LB} {RB} {LT} {RT} {Back} {Start} {LS} {RS} {Rotate} {Spin})\n"
                        "show as this device's pictures. On keyboard + mouse a tag is the ACTION on that\n"
                        "button ({Y} = heavy attack): the key shown is the one bound to it%s.",
                        buttons_->controls_file().empty() ? " (the default keys: no controls.toml found)"
                                                          : " in user/controls.toml");
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Reset the panel sizes")) list_w_ = preview_h_ = strip_h_ = wave_h_ = 0;
    ImGui::EndPopup();
  }

  // ---- settings kept between runs ------------------------------------------
  // user/subtitles/editor-settings.txt, "name=value" lines (only this PC's).
  void ReadSettings() {
    std::ifstream in(user_dir_ / "editor-settings.txt");
    for (std::string line; std::getline(in, line);) {
      const size_t eq = line.find('=');
      if (eq == std::string::npos) continue;
      const std::string name = line.substr(0, eq);
      const int value = std::atoi(line.c_str() + eq + 1);
      if (name == "volume") player_.SetVolume(float(value) / 100.0f);
      else if (name == "preview") show_preview_ = value != 0;
    }
  }
  void WriteSettings() {
    settings_dirty_ = false;
    std::error_code ec;
    fs::create_directories(user_dir_, ec);
    std::ofstream out(user_dir_ / "editor-settings.txt", std::ios::trunc);
    out << "volume=" << std::lround(player_.volume() * 100.0f) << "\npreview=" << int(show_preview_) << "\n";
  }

  // THE PREVIEW: the picture (a cartoon's frame at that moment, else black)
  // in 16:9 with the subtitles the game would show at the play head (or the
  // cursor when stopped): the pieces under that moment, the newest at the
  // bottom, at most two, wrapped at 70 % of the picture's width, white with
  // a dark outline and the speaker in yellow over a dark box, like the game
  // (src/subtitles/subtitles.cpp; drawn here in the desktop's font, not the
  // game's). A voice line has no picture: a black strip with the subtitle.
  void DrawPreview(const Clip& c, double length) {
    buttons_->KeepControlsFresh();  // a rebind in the game shows here at once
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const bool picture = video_.open();
    float w = avail.x, h = avail.x * 9.0f / 16.0f;
    if (h > avail.y) {
      h = avail.y;
      w = h * 16.0f / 9.0f;
    }
    if (!picture) {  // a voice line: a strip over the whole width
      w = avail.x;
      h = avail.y;
    }
    const ImVec2 p0(ImGui::GetCursorScreenPos().x + (avail.x - w) * 0.5f, ImGui::GetCursorScreenPos().y);
    const ImVec2 p1(p0.x + w, p0.y + h);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, IM_COL32(0, 0, 0, 255), 5);
    const double t = player_.playing() ? player_.Position() : std::max(0.0, cursor_);
    // The cartoon's picture at t.
    if (video_.open()) {
      const uint32_t n = uint32_t(std::max(0.0, t * video_.fps()));
      if (const uint8_t* rgba = video_.Frame(n)) {
        if (!video_texture_ || video_tex_w_ != video_.width() || video_tex_h_ != video_.height()) {
          if (video_texture_) SDL_DestroyTexture(video_texture_);
          video_texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING,
                                             video_.width(), video_.height());
          video_tex_w_ = video_.width();
          video_tex_h_ = video_.height();
          shown_frame_ = UINT32_MAX;
        }
        if (video_texture_ && shown_frame_ != video_.current()) {
          SDL_UpdateTexture(video_texture_, nullptr, rgba, video_.width() * 4);
          shown_frame_ = video_.current();
        }
        if (video_texture_) dl->AddImage(ImTextureID(reinterpret_cast<intptr_t>(video_texture_)), p0, p1);
      }
      // A jump further than the movie is read yet: say so, it isn't stuck.
      if (const uint32_t walked = video_.walked(); video_.waiting() && n > walked + 90) {
        const std::string wait = "Reading the cartoon: " + std::to_string(walked * 100 / std::max(1u, n)) + " %";
        const float font = ImGui::GetFontSize();
        const ImVec2 size = ImGui::CalcTextSize(wait.c_str()), at(p0.x + font, p0.y + font * 0.7f);
        dl->AddRectFilled(ImVec2(at.x - font * 0.5f, at.y - font * 0.3f),
                          ImVec2(at.x + size.x + font * 0.5f, at.y + size.y + font * 0.3f), IM_COL32(0, 0, 0, 190), 5);
        dl->AddText(at, IM_COL32(255, 255, 255, 230), wait.c_str());
      }
    }
    ImGui::Dummy(avail);

    // The subtitles at t.
    std::vector<const Piece*> now;
    const std::vector<Piece> view = View(c);
    for (const Piece& p : view) {
      const double a = p.whole() ? 0 : p.start, b = p.whole() ? length : p.end;
      if (t >= a && t < b && !p.text.empty()) now.push_back(&p);
    }
    if (now.size() > 2) now.erase(now.begin(), now.end() - 2);
    if (now.empty()) {
      if (!picture) {
        const char* none = "(no subtitle at this moment)";
        const ImVec2 sz = ImGui::CalcTextSize(none);
        dl->AddText(ImVec2((p0.x + p1.x - sz.x) * 0.5f, (p0.y + p1.y - sz.y) * 0.5f), IM_COL32(95, 97, 108, 255), none);
      }
      return;
    }
    ImFont* font = ImGui::GetFont();
    // Text widths count button tags as their pictures (button_pictures.h).
    ButtonPictures* pics = buttons_.get();
    const auto width = [&](float sz, const std::string& t) { return RichWidth(font, sz, pics, t); };
    // ~ the game's Medium size on a 720p picture, 70 % of its width. In the
    // strip: a readable size, and the same number of letters per row.
    const float size = picture ? h * 0.042f : ImGui::GetFontSize() * 1.35f;
    const float max_w = picture ? w * 0.70f : std::min(w * 0.95f, size * (0.70f * 16.0f / 9.0f) / 0.042f);
    const ImU32 white = IM_COL32(255, 255, 255, 255), yellow = IM_COL32(255, 217, 64, 255);
    // Rows: (speaker part, text part) per row, wrapped by words.
    struct Row {
      std::string speaker, text;
    };
    std::vector<Row> rows;
    for (const Piece* p : now) {
      std::string label = p->speaker.empty() ? "" : p->speaker + ": ";
      std::string row_text;
      float row_w = width(size, label);
      const auto flush = [&]() {
        rows.push_back({label, row_text});
        label.clear();
        row_text.clear();
        row_w = 0;
      };
      size_t i = 0;
      const std::string& text = p->text;
      while (i < text.size()) {
        if (text[i] == '\n') {
          flush();
          ++i;
          continue;
        }
        size_t j = i;
        while (j < text.size() && text[j] != ' ' && text[j] != '\n') ++j;
        const std::string word = text.substr(i, j - i);
        const std::string piece = row_text.empty() ? word : " " + word;
        const float pw = width(size, piece);
        if (row_w + pw > max_w && row_w > 0) {
          flush();
          row_text = word;
          row_w = width(size, word);
        } else {
          row_text += piece;
          row_w += pw;
        }
        i = j;
        while (i < text.size() && text[i] == ' ') ++i;
      }
      flush();
    }
    const float line_h = size * 1.15f;
    const float bottom = picture ? p0.y + h * 0.89f : (p0.y + p1.y + line_h * float(rows.size())) * 0.5f;
    float top = bottom - line_h * float(rows.size());
    float widest = 0;
    for (const Row& r : rows) {
      widest = std::max(widest, width(size, r.speaker + r.text));
    }
    const float cx = (p0.x + p1.x) * 0.5f;
    dl->AddRectFilled(ImVec2(cx - widest * 0.5f - size * 0.5f, top - size * 0.15f),
                      ImVec2(cx + widest * 0.5f + size * 0.5f, bottom + size * 0.15f), IM_COL32(0, 0, 0, 150),
                      size * 0.25f);
    for (const Row& r : rows) {
      const float rw = width(size, r.speaker + r.text);
      float x = cx - rw * 0.5f;
      // Words outlined like the game's; tags as button pictures.
      const auto outlined = [&](const std::string& s, ImU32 colour) {
        if (!s.empty()) x += DrawRich(dl, font, size, pics, x, top, colour, s, true);
      };
      if (!r.speaker.empty() && arabic_text::HasArabic(r.text)) {
        // Right to left: the name first = rightmost, its colon on its left.
        outlined(r.text, white);
        if (arabic_text::HasArabic(r.speaker)) outlined(r.speaker, yellow);
        else outlined(" :" + r.speaker.substr(0, r.speaker.find_last_of(':')), yellow);
      } else {
        outlined(r.speaker, yellow);
        outlined(r.text, white);
      }
      top += line_h;
    }
  }

  // ---- checks: who looked at a line by hand (subtitle_texts.h) ------------

  CheckFile* Checks() {
    TextFile* t = text();
    return t ? &checks_[t->code] : nullptr;
  }
  // The line's check for the picked voice, and whether the line is still as
  // it was when checked (the fingerprint of the pieces as shown).
  CheckState StateOf(const Clip& c, const Check** found = nullptr) {
    CheckFile* file = Checks();
    if (!file || InMod()) return CheckState::kNone;
    const auto it = file->checks.find({KeyFor(c), VoiceKey()});
    if (it == file->checks.end()) return CheckState::kNone;
    if (found) *found = &it->second;
    return it->second.fingerprint == Fingerprint(View(c)) ? CheckState::kOk : CheckState::kChanged;
  }
  // WHOSE CHECK (2027-01-02): yours is green, somebody else's blue, so a list
  // several people work on shows at a glance who listened to what. A name can
  // hold several people ("A - B", "A, B") and one person two names ("A/B"):
  // the FIRST one typed top right is you, and a check is yours when you are
  // among its names. No name typed yet: nobody is "you", all stay green.
  static std::vector<std::vector<std::string>> People(const std::string& names) {
    std::vector<std::vector<std::string>> people(1, std::vector<std::string>(1));
    const std::string low = Lower(names);
    for (size_t i = 0; i < low.size(); ++i) {
      const bool dash = low.compare(i, 3, " - ") == 0;
      if (dash || std::strchr(",;&+|", low[i])) people.push_back({""});
      else if (low[i] == '/') people.back().push_back("");
      else if (low[i] != ' ' || !people.back().back().empty()) people.back().back() += low[i];
      if (dash) i += 2;
    }
    for (auto& person : people) {
      for (std::string& name : person) name.erase(name.find_last_not_of(' ') + 1);
      std::erase(person, std::string());
    }
    std::erase_if(people, [](const auto& person) { return person.empty(); });
    return people;
  }
  bool Mine(const Check& check) const {
    const auto mine = People(checker_);
    if (mine.empty()) return true;
    for (const auto& person : People(check.name)) {
      for (const std::string& name : person) {
        if (std::find(mine[0].begin(), mine[0].end(), name) != mine[0].end()) return true;
      }
    }
    return false;
  }
  ImVec4 CheckColour(const Check& check) const { return Mine(check) ? kGoodColour : kOthersColour; }

  // THE CHECK COUNTER (above the list), for the picked voice in this tab:
  // the lines the game shows (in scope: not combat / credits; not marked
  // unused): how many are checked and still as checked, how many are left
  // (lines checked but changed since count as left). The lines marked unused
  // are counted on their own, in the grey row under the bar.
  void DrawCheckCounter() {
    if (!List()) return;
    // [0] = lines the game uses, [1] = lines marked unused: checked / changed / all.
    size_t total[2] = {}, done[2] = {}, changed[2] = {}, others = 0;
    for (const Clip& c : *List()) {
      const int u = UnusedMark(c) ? 1 : 0;
      if (!u && !InScope(c.family)) continue;  // unused marks count whatever their group
      ++total[u];
      const Check* by = nullptr;
      const CheckState state = StateOf(c, &by);
      if (state == CheckState::kOk && !u && !Mine(*by)) ++others;
      if (state == CheckState::kOk) ++done[u];
      else if (state == CheckState::kChanged) ++changed[u];
    }
    const char* what = cartoons_ ? "cartoons" : "lines";
    ImGui::BeginGroup();
    ImGui::Text("%zu of %zu checked", done[0], total[0]);
    if (others) {
      ImGui::SameLine();
      ImGui::TextColored(kOthersColour, "%zu by others", others);
    }
    const std::string left = std::to_string(total[0] - done[0]) + " left";
    ImGui::SameLine();
    const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
    ImGui::SetCursorScreenPos(ImVec2(right - ImGui::CalcTextSize(left.c_str()).x, ImGui::GetCursorScreenPos().y));
    ImGui::TextDisabled("%s", left.c_str());
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.30f, 0.66f, 0.38f, 1.0f));
    ImGui::ProgressBar(total[0] ? float(done[0]) / float(total[0]) : 0.0f,
                       ImVec2(-1, ImGui::GetFontSize() * 0.4f), "");
    ImGui::PopStyleColor();
    ImGui::EndGroup();
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("%s the game shows (not combat or credits, not marked unused), with the %s voices:\n"
                        "%zu checked, %zu changed since their check, %zu never checked.",
                        what, VoiceKey().c_str(), done[0], changed[0], total[0] - done[0] - changed[0]);
    }
    if (total[1]) {
      ImGui::TextDisabled("%zu listed, %zu unused (%zu checked)", shown_.size(), total[1], done[1]);
    } else {
      ImGui::TextDisabled("%zu listed", shown_.size());
    }
  }

  // UNUSED MARKS (subtitle_texts.h): one list for every language.
  const Unused* UnusedMark(const Clip& c) const {
    const auto it = unused_.marks.find(KeyFor(c));
    return it == unused_.marks.end() ? nullptr : &it->second;
  }
  void MarkUnused(bool on) {
    const Clip* c = clip();
    if (!c) return;
    if (!on) {
      unused_.marks.erase(KeyFor(*c));
      unused_.edited = true;
      Status("No longer marked unused.");
      return;
    }
    if (checker_.empty()) {
      Status("Type your name (top right) first: a mark says who made it.", true);
      return;
    }
    unused_.marks[KeyFor(*c)] = Unused{checker_, TodayUtc()};
    unused_.edited = true;
    Status("Marked unused by " + checker_ + " (all languages). Save (Ctrl+S) to keep it.");
  }

  void MarkChecked(bool on) {
    const Clip* c = clip();
    CheckFile* file = Checks();
    if (!c || !file) return;
    const std::pair<std::string, std::string> key{KeyFor(*c), VoiceKey()};
    if (!on) {
      file->checks.erase(key);
      file->edited = true;
      Status("Check removed.");
      return;
    }
    if (checker_.empty()) {
      Status("Type your name (top right) first: a check says who checked.", true);
      return;
    }
    file->checks[key] = Check{checker_, TodayUtc(), Fingerprint(View(*c))};
    file->edited = true;
    Status("Checked by " + checker_ + ". Save (Ctrl+S) to keep it.");
  }

  // "Checked, next": marks the line and goes to the next one of the list that
  // isn't checked (unused ones and lines without text skipped; from the end
  // it goes on at the top).
  void CheckAndNext() {
    if (!clip() || InMod()) return;
    if (StateOf(*clip()) != CheckState::kOk) {
      if (checker_.empty() || !PiecesOf(*clip()) || PiecesOf(*clip())->empty()) {
        Status(checker_.empty() ? "Type your name (top right) first: a check says who checked."
                                : "Nothing to check: this line has no subtitle yet.",
               true);
        return;
      }
      MarkChecked(true);
    }
    const int count = int(shown_.size());
    for (int step = 1; step < count; ++step) {
      const int row = (selected_ + step) % count;
      const Clip& c = (*List())[size_t(shown_[size_t(row)])];
      const auto* pieces = PiecesOf(c);
      if (UnusedMark(c) || !pieces || pieces->empty() || StateOf(c) == CheckState::kOk) continue;
      SelectRow(row, true);
      return;
    }
    Status("Every line listed is checked.");
  }

  // ---- a whole line's subtitles copied to another line --------------------
  // For takes of the same speech (a cutscene's one-player and two-player
  // sound): pieces, times, speakers and words. The times are the text file's
  // (the English voices'), as pasting changes the text file.
  void CopyPieces() {
    const Clip* c = clip();
    const auto* pieces = c ? PiecesOf(*c) : nullptr;
    if (!pieces || pieces->empty()) {
      Status("No subtitles here to copy.", true);
      return;
    }
    copied_ = *pieces;
    copied_from_ = c->movie.empty() ? c->file : c->movie;
    Status("Copied " + std::to_string(copied_.size()) + " subtitle(s) of " + copied_from_ +
           ". Pick another line and paste (Ctrl+Shift+V).");
  }
  // The copied pieces REPLACE the line's (one undo step). What lies past the
  // end of a shorter sound is cut; the message says how much.
  void PastePieces() {
    if (!clip() || StructureLocked()) return;
    const double length = Length();
    if (copied_.empty() || length <= 0) {
      Status(copied_.empty() ? "Nothing copied yet: Ctrl+Shift+C on the line to copy from." : "This line has no sound.",
             true);
      return;
    }
    std::vector<Piece> fresh;
    for (Piece p : copied_) {
      if (p.whole()) {
        p.start = 0;
        p.end = length;
      }
      p.end = std::min(p.end, length);
      if (p.end - p.start >= kMinPiece) fresh.push_back(std::move(p));
    }
    std::vector<Piece>* pieces = Change();
    if (!pieces) return;
    const size_t cut = copied_.size() - fresh.size();
    *pieces = std::move(fresh);
    sel_piece_ = -1;
    Status("Pasted " + std::to_string(pieces->size()) + " subtitle(s) from " + copied_from_ +
               (cut ? "; " + std::to_string(cut) + " left out: past the end of this sound" : std::string()) +
               " (Ctrl+Z undoes it).",
           cut > 0);
  }
  // The file name as the list shows it ("tutorial08_114_360"), a cartoon's its name.
  void CopyFileName(const Clip& c) {
    const std::string& name = c.movie.empty() ? c.file : c.movie;
    ImGui::SetClipboardText(name.c_str());
    Status("Copied " + name + ".");
  }

  // The menu entries of the line's "..." and the list's right-click.
  void CopyPasteItems() {
    if (clip() && ImGui::MenuItem("Copy the file name")) CopyFileName(*clip());
    const auto* pieces = clip() ? PiecesOf(*clip()) : nullptr;
    if (ImGui::MenuItem("Copy all its subtitles", "Ctrl+Shift+C", false, pieces && !pieces->empty())) CopyPieces();
    const std::string label =
        copied_.empty() ? "Paste subtitles over it" : "Paste the subtitles of " + copied_from_ + " over it";
    if (ImGui::MenuItem(label.c_str(), "Ctrl+Shift+V", false, !copied_.empty() && !OwnTimes())) PastePieces();
  }

  // "..." for the line: less used actions.
  void DrawLineMenu(const Clip& c) {
    if (!ImGui::BeginPopup("line_menu")) return;
    CopyPasteItems();
    if (c.movie.empty() && ImGui::MenuItem("Copy the sound ID", Hex(c.id).c_str())) {
      ImGui::SetClipboardText(Hex(c.id).c_str());
    }
    if (StateOf(c) == CheckState::kChanged && ImGui::MenuItem("Remove the check")) MarkChecked(false);
    ImGui::SeparatorText("Other subtitle programs");
    if (ImGui::MenuItem("Export .srt + .wav")) ExportSrt();
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("This line's subtitles (.srt) and its sound as you hear it (.wav), into\n%s",
                        ExchangeDir().string().c_str());
    }
    if (ImGui::MenuItem("Import .srt...")) AskImport();
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("With the English voices: pieces, times, speakers, words.\nWith another voice: only "
                        "times (same number of pieces). Ctrl+Z undoes it.");
    }
    if (ImGui::MenuItem("Open the exchange folder")) {
      std::error_code ec;
      fs::create_directories(ExchangeDir(), ec);
      SDL_OpenURL(("file://" + ExchangeDir().string()).c_str());
    }
    ImGui::EndPopup();
  }

  // REVIEW (subtitle_texts.h): "Needs reviewing" + a free note, per line, for
  // every language (one review.tsv). Not part of undo: a flag / note is kept
  // as typed until saved (Ctrl+S) or reloaded.
  const Review* ReviewOf(const Clip& c) const {
    if (InMod()) return nullptr;
    const auto it = review_.reviews.find(KeyFor(c));
    return it == review_.reviews.end() ? nullptr : &it->second;
  }
  // Changes the selected line's review (flag and / or note); signs it with
  // the name and today's date; a review left with neither is dropped.
  bool ChangeReview(bool needs_review, const std::string& note) {
    const Clip* c = clip();
    if (!c) return false;
    if (checker_.empty()) {
      Status("Type your name (top right) first: a review flag or note says who wrote it.", true);
      return false;
    }
    const std::string key = KeyFor(*c);
    Review review{needs_review, checker_, TodayUtc(), note};
    if (review.empty()) review_.reviews.erase(key);
    else review_.reviews[key] = std::move(review);
    review_.edited = true;
    return true;
  }
  void MarkNeedsReview(bool on) {
    const Review* now = clip() ? ReviewOf(*clip()) : nullptr;
    if (!ChangeReview(on, now ? now->note : std::string())) return;
    Status(on ? "Flagged \"needs reviewing\" (all languages). Save (Ctrl+S) to keep it."
              : "No longer flagged for reviewing.");
  }
  void SetNote(const std::string& note) {
    const Review* now = clip() ? ReviewOf(*clip()) : nullptr;
    if (!ChangeReview(now && now->needs_review, note)) note_key_.clear();  // no name: the box shows the saved note again
  }

  // The note's box, as tall as what is written in it (up to 4 rows).
  void DrawNote(const Review* review) {
    if (focus_note_) {
      ImGui::SetKeyboardFocusHere();
      focus_note_ = false;
    }
    const float width = ImGui::GetContentRegionAvail().x;
    if (arabic_text::InputTextMultiline("##note", &note_buf_, ImVec2(width, BoxHeight(note_buf_, width, 4)),
                                  ImGuiInputTextFlags_WordWrap)) {
      SetNote(note_buf_);
    }
    if (ImGui::IsItemHovered() && !ImGui::IsItemActive()) {
      ImGui::SetTooltip("%s", review && !review->note.empty()
                            ? ("A note on this line (all languages), last written by " + review->name + " on " +
                               review->date + ".")
                                  .c_str()
                            : "A note on this line, for every language: what is wrong, what to ask, who should "
                              "listen.\nSaved in review.tsv with your name; the list's search finds notes too.");
    }
    if (note_buf_.empty() && !ImGui::IsItemActive()) {  // a hint (multi-line boxes have none of their own)
      const ImVec2 at(ImGui::GetItemRectMin().x + ImGui::GetStyle().FramePadding.x,
                      ImGui::GetItemRectMin().y + ImGui::GetStyle().FramePadding.y);
      ImGui::GetWindowDrawList()->AddText(at, ImGui::GetColorU32(ImGuiCol_TextDisabled), "Note for this line");
    }
  }

  // ---- .srt to and from other programs (exchange.h) ----------------------

  // user/subtitles/exchange/<voice>/ (made on first use).
  fs::path ExchangeDir() const { return user_dir_ / "exchange" / VoiceKey(); }
  // The files' name for the selected line: the cartoon's, or file + ID.
  // Only letters, digits, "_", "-" and "." (the game's own names can hold
  // "*", which no Windows file name may).
  std::string ExchangeName(const Clip& c) const {
    std::string name = c.movie.empty() ? c.file + "_" + KeyOf(c.id) : c.movie;
    for (char& ch : name) {
      if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_' && ch != '-' && ch != '.') ch = '_';
    }
    return name;
  }

  void ExportSrt() {
    const Clip* c = clip();
    if (!c) return;
    const fs::path dir = ExchangeDir();
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path srt = dir / (ExchangeName(*c) + ".srt");
    const fs::path wav = dir / (ExchangeName(*c) + ".wav");
    {
      std::ofstream o(srt, std::ios::binary | std::ios::trunc);
      o << WriteSrt(View(*c), Length());
      if (!o) {
        Status("NOT exported: can't write " + srt.string(), true);
        return;
      }
    }
    std::string error;
    if (!WriteWav(wav, pcm_, &error)) {
      Status("NOT exported: " + error, true);
      return;
    }
    Status("Exported " + srt.filename().string() + " + " + wav.filename().string() + " to " + dir.string() + ".");
  }

  // The system's file picker, opened in the exchange folder on this line's
  // .srt. Its answer arrives later (SDL calls back, maybe on another thread).
  void AskImport() {
    const Clip* c = clip();
    if (!c) return;
    std::error_code ec;
    fs::create_directories(ExchangeDir(), ec);
    import_default_ = (ExchangeDir() / (ExchangeName(*c) + ".srt")).string();
    static const SDL_DialogFileFilter kFilters[] = {{"SubRip subtitles", "srt"}, {"All files", "*"}};
    SDL_ShowOpenFileDialog(
        [](void* self, const char* const* files, int) {
          if (!files || !files[0]) return;  // cancelled or failed
          Editor* editor = static_cast<Editor*>(self);
          std::lock_guard<std::mutex> lock(editor->import_mutex_);
          editor->import_pending_ = files[0];
        },
        this, nullptr, kFilters, 2, import_default_.c_str(), false);
  }

  // A picked file, taken on the UI thread (from Draw).
  void TakePendingImport() {
    std::string file;
    {
      std::lock_guard<std::mutex> lock(import_mutex_);
      file.swap(import_pending_);
    }
    if (!file.empty()) ImportSrt(file);
  }

  void ImportSrt(const fs::path& file) {
    const Clip* c = clip();
    if (!c) return;
    std::vector<SrtEntry> entries;
    std::string error;
    if (!ReadSrt(file, &entries, &error)) {
      Status("NOT imported: " + error, true);
      return;
    }
    const double length = Length();
    if (OwnTimes()) {
      // Another voice: the times only, piece by piece.
      const std::vector<Piece> view = View(*c);
      if (view.size() != entries.size()) {
        Status("NOT imported: the file has " + std::to_string(entries.size()) + " subtitle(s), the line " +
                   std::to_string(view.size()) + " piece(s). With the " + VoiceKey() +
                   " voices only times can change: split or merge with the English voices first.",
               true);
        return;
      }
      Remember();
      for (size_t i = 0; i < entries.size(); ++i) {
        if (view[i].whole()) continue;
        const double a = std::clamp(entries[i].start, 0.0, length);
        SetTimes(int(i), a, std::clamp(entries[i].end, a + kMinPiece, std::max(length, a + kMinPiece)));
      }
      Status("Imported " + std::to_string(entries.size()) + " " + VoiceKey() + " time(s) from " +
             file.filename().string() + " (words unchanged).");
      return;
    }
    // English voices: the file's pieces replace the line's.
    std::vector<std::string> known = speakers_;
    for (const Piece& p : View(*c)) {
      if (!p.speaker.empty()) known.push_back(p.speaker);
    }
    std::vector<Piece>* pieces = Change();
    if (!pieces) return;
    pieces->clear();
    for (const SrtEntry& e : entries) {
      Piece p;
      p.start = std::clamp(e.start, 0.0, length);
      p.end = std::clamp(e.end, p.start + kMinPiece, std::max(length, p.start + kMinPiece));
      SplitSpeaker(e.text, known, &p.speaker, &p.text);
      pieces->push_back(std::move(p));
    }
    sel_piece_ = -1;
    Status("Imported " + std::to_string(entries.size()) + " subtitle(s) from " + file.filename().string() +
           " (Ctrl+Z undoes it).");
  }

  // Where S splits: the play head while playing, else the cursor.
  double SplitPoint() { return player_.playing() ? player_.Position() : cursor_; }

  void DrawWaveform(const Clip& c, double length, float height) {
    const ImVec2 size(ImGui::GetContentRegionAvail().x, height);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("wave", size, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(p0.x + size.x, p0.y + size.y);
    dl->AddRectFilled(p0, p1, IM_COL32(14, 15, 18, 255), 5);
    // The part shown: all of it, or a zoomed window (wheel = zoom around the
    // pointer, Shift+wheel = scroll; a playing head off screen is followed).
    const float mouse_x = ImGui::GetIO().MousePos.x;
    if (view_len_ <= 0 || view_len_ > length) {
      view_len_ = length;
      view_from_ = 0;
    }
    // The wheel over the waveform, like most sound editors: Ctrl+wheel =
    // zoom around the pointer, wheel (or a sideways wheel / touchpad swipe) =
    // scroll along the sound, Shift+wheel = the peaks' height.
    const ImGuiIO& io = ImGui::GetIO();
    if (hovered && length > 0 && (io.MouseWheel != 0 || io.MouseWheelH != 0)) {
      const float wheel = io.MouseWheel != 0 ? io.MouseWheel : io.MouseWheelH;
      if (io.KeyCtrl) {
        const double at = view_from_ + double(mouse_x - p0.x) / size.x * view_len_;
        const double len = std::clamp(view_len_ * std::pow(0.8, wheel), std::min(length, 0.5), length);
        view_from_ = at - (at - view_from_) * len / view_len_;
        view_len_ = len;
      } else if (io.KeyShift && io.MouseWheel != 0) {
        amp_ = std::clamp(amp_ * std::pow(1.25f, wheel), 0.5f, 16.0f);  // height, like the slider
      } else {
        view_from_ -= wheel * view_len_ * 0.15;
      }
    }
    if (player_.playing() && drag_piece_ < 0) {
      const double at = player_.Position();
      if (at > view_from_ + view_len_ || at < view_from_) view_from_ = at - view_len_ * 0.1;
    }
    view_from_ = std::clamp(view_from_, 0.0, std::max(0.0, length - view_len_));
    const double v0 = view_from_, vl = std::max(view_len_, 1e-6);
    const auto x_of = [&](double t) { return p0.x + float(length > 0 ? (t - v0) / vl : 0) * size.x; };
    const auto t_of = [&](float x) { return std::clamp(v0 + double(x - p0.x) / size.x * vl, 0.0, length); };
    dl->PushClipRect(p0, p1, true);
    const std::vector<Piece> view = View(c);
    const std::vector<Piece>* pieces = view.empty() ? nullptr : &view;

    // The edge under the pointer (6 px), for dragging: only the SELECTED
    // piece's edges (click a piece first, then resize it), so a click near a
    // border selects instead of resizing by accident.
    int edge_piece = -1, edge_side = 0;
    if (hovered && pieces && drag_piece_ < 0 && sel_piece_ >= 0 && sel_piece_ < int(pieces->size())) {
      float best = 6.0f;
      for (int i = sel_piece_; i == sel_piece_; ++i) {
        const Piece& p = (*pieces)[size_t(i)];
        if (p.whole() && OwnTimes()) continue;  // a whole line follows any voice's length
        const double a = p.whole() ? 0 : p.start, b = p.whole() ? length : p.end;
        for (int side = 0; side < 2; ++side) {
          const float d = std::abs(x_of(side ? b : a) - mouse_x);
          if (d < best) {
            best = d;
            edge_piece = i;
            edge_side = side;
          }
        }
      }
    }
    // Inside the selected piece (not on an edge): a drag MOVES it.
    const bool on_selected = hovered && pieces && edge_piece < 0 && drag_piece_ < 0 && length > 0 &&
                             sel_piece_ >= 0 && PieceAt(t_of(mouse_x)) == sel_piece_ &&
                             !(*pieces)[size_t(sel_piece_)].whole();
    if (edge_piece >= 0 || (drag_piece_ >= 0 && drag_side_ < 2)) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    else if (on_selected || (drag_piece_ >= 0 && drag_side_ == 2)) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    if (on_selected && ImGui::IsItemActivated() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      // Not moving yet: a press without a drag stays a click (moves the cursor).
      drag_piece_ = sel_piece_;
      drag_side_ = 2;
      move_grab_ = t_of(mouse_x);
      move_start_ = (*pieces)[size_t(sel_piece_)].start;
      moving_ = false;
    }
    if (edge_piece >= 0 && ImGui::IsItemActivated() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      if (OwnTimes()) Remember();  // remembered once for the whole drag
      else Change();               // (English: a whole line becomes a timed piece first)
      drag_piece_ = edge_piece;
      drag_side_ = edge_side;
      sel_piece_ = edge_piece;
    }
    if (drag_piece_ >= 0 && drag_side_ == 2) {
      // Moving the whole piece: starts after 4 px of drag (one undo step).
      if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        if (!moving_ && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4.0f)) {
          if (OwnTimes()) Remember();
          else Change();
          moving_ = true;
        }
        if (moving_) MovePiece(drag_piece_, move_start_ + (t_of(mouse_x) - move_grab_));
      } else {
        if (!moving_) {  // just a click inside the selected piece
          SeekTo(move_grab_);
        } else {
          Status("Piece " + std::to_string(drag_piece_ + 1) + " moved.");
        }
        drag_piece_ = -1;
        moving_ = false;
      }
    } else if (drag_piece_ >= 0) {
      if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        std::vector<Piece> ps = View(c);
        if (drag_piece_ < int(ps.size())) {
          Piece p = ps[size_t(drag_piece_)];
          if (p.whole()) {
            p.start = 0;
            p.end = length;
          }
          const double prev_end = drag_piece_ > 0 && !ps[size_t(drag_piece_ - 1)].whole()
                                      ? ps[size_t(drag_piece_ - 1)].end : 0.0;
          const double next_start = drag_piece_ + 1 < int(ps.size()) && !ps[size_t(drag_piece_ + 1)].whole()
                                        ? ps[size_t(drag_piece_ + 1)].start : length;
          const double t = t_of(mouse_x);
          if (drag_side_ == 0) p.start = std::clamp(t, prev_end, p.end - kMinPiece);
          else p.end = std::clamp(t, p.start + kMinPiece, next_start);
          SetTimes(drag_piece_, p.start, p.end);
        }
      } else {
        drag_piece_ = -1;
      }
    } else if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && edge_piece < 0 && !on_selected && length > 0) {
      SeekTo(t_of(mouse_x));
      const int under = PieceAt(cursor_);
      if (under >= 0) sel_piece_ = under;
    }
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && length > 0) {
      cursor_ = t_of(mouse_x);
      ImGui::OpenPopup("wave menu");
    }
    if (ImGui::BeginPopup("wave menu")) {
      ImGui::TextDisabled("At %s", FormatTime(cursor_).c_str());
      if (ImGui::MenuItem("Split here", "S", false, PieceAt(cursor_) >= 0)) SplitAt(cursor_);
      if (ImGui::MenuItem("New piece here", "N", false, PieceAt(cursor_) < 0)) AddAt(cursor_);
      ImGui::EndPopup();
    }

    // Pieces, the waveform over them, the cursor, the play head, the seconds.
    if (pieces) {
      for (size_t i = 0; i < pieces->size(); ++i) {
        const Piece& piece = (*pieces)[i];
        const double a = piece.whole() ? 0 : piece.start;
        const double b = piece.whole() ? length : std::min(piece.end, length);
        ImU32 colour = kPieceColours[i % std::size(kPieceColours)];
        if (int(i) == sel_piece_) colour = (colour & 0x00FFFFFF) | 0xA0000000;
        dl->AddRectFilled(ImVec2(x_of(a), p0.y), ImVec2(x_of(b), p1.y), colour);
        if (int(i) == sel_piece_) {
          dl->AddRect(ImVec2(x_of(a), p0.y), ImVec2(x_of(b), p1.y), IM_COL32(255, 255, 255, 200), 0, 0, 2);
          // Grips: the edges that can be dragged now.
          if (!(piece.whole() && OwnTimes())) {
            const float gh = size.y * 0.18f, gy = (p0.y + p1.y) * 0.5f;
            for (const double e : {a, b}) {
              const float gx = x_of(e);
              dl->AddRectFilled(ImVec2(gx - 3, gy - gh), ImVec2(gx + 3, gy + gh), IM_COL32(255, 255, 255, 230), 2);
            }
          }
        }
        dl->AddText(ImVec2(x_of(a) + 4, p0.y + 2), IM_COL32(255, 255, 255, 220), std::to_string(i + 1).c_str());
      }
    }
    const float mid = (p0.y + p1.y) * 0.5f, half = size.y * 0.45f * amp_;
    BuildPeaks(v0, vl, int(size.x));
    for (size_t x = 0; x < peaks_.size(); ++x) {
      const float px = p0.x + float(x);
      dl->AddLine(ImVec2(px, mid - peaks_[x].second * half), ImVec2(px, mid - peaks_[x].first * half + 1),
                  IM_COL32(170, 200, 230, 255));
    }
    if (cursor_ >= 0) dl->AddLine(ImVec2(x_of(cursor_), p0.y), ImVec2(x_of(cursor_), p1.y), IM_COL32(255, 220, 60, 255), 1.5f);
    if (player_.playing()) {
      const float x = x_of(player_.Position());
      dl->AddLine(ImVec2(x, p0.y), ImVec2(x, p1.y), IM_COL32(255, 255, 255, 255), 2.0f);
    }
    // A tick per second (longer and labelled every 5 / 10 s when there's room).
    const int label_every = vl > 60 ? 10 : 5;
    for (int s = int(v0); s <= int(v0 + vl) + 1; ++s) {
      if (s <= 0 || s >= length) continue;
      const bool big = s % label_every == 0;
      dl->AddLine(ImVec2(x_of(s), p1.y - (big ? 12 : 6)), ImVec2(x_of(s), p1.y), IM_COL32(120, 120, 130, 255));
      if (big) {
        dl->AddText(ImVec2(x_of(s) + 3, p1.y - ImGui::GetFontSize() - 2), IM_COL32(140, 140, 150, 255),
                    FormatTime(s).substr(0, 5).c_str());
      }
    }
    dl->PopClipRect();
    if (hovered || drag_piece_ >= 0) ImGui::SetTooltip("%s", FormatTime(t_of(mouse_x)).c_str());
    // Zoomed: a bar to scroll the view along the sound.
    if (vl < length - 1e-3) {
      ImGui::SetNextItemWidth(size.x);
      float from = float(view_from_);
      if (ImGui::SliderFloat("##scroll", &from, 0.0f, float(length - vl), "")) view_from_ = from;
    }
  }

  // THE PIECES: one row each, its number on the colour it has on the
  // waveform, the text box as tall as its words. The selected row is lit,
  // the one being heard tinted orange; a piece picked on the waveform is
  // scrolled into view.
  void DrawPieces(const Clip& c, double length) {
    TextFile* t = text();
    const std::vector<Piece> view = View(c);
    const std::vector<Piece>* pieces = &view;
    if (pieces->empty()) {
      if (InScope(c.family)) {
        ImGui::TextDisabled("No subtitle for this line in %s yet: click in the waveform where it starts, then N.",
                            t ? t->code.c_str() : "?");
      } else {
        ImGui::TextDisabled("The game doesn't subtitle %s lines (findings/63 s.11).", FamilyName(c.family));
      }
      return;
    }
    if (!ImGui::BeginTable("pieces", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                            ImGuiTableFlags_NoSavedSettings)) {
      return;
    }
    const float font = ImGui::GetFontSize(), frame = ImGui::GetFrameHeight();
    // A row's four symbols: side by side, or two by two in a narrow window
    // (the words need the room more).
    const float per_row = ImGui::GetContentRegionAvail().x > font * 55 ? 4 : 2;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, frame);
    ImGui::TableSetupColumn("Start", ImGuiTableColumnFlags_WidthFixed, font * 4.6f);
    ImGui::TableSetupColumn("End", ImGuiTableColumnFlags_WidthFixed, font * 4.6f);
    ImGui::TableSetupColumn("Speaker", ImGuiTableColumnFlags_WidthFixed,
                            ImGui::GetContentRegionAvail().x > font * 55 ? font * 11.5f : font * 9);
    ImGui::TableSetupColumn("Text", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthFixed,
                            frame * per_row + ImGui::GetStyle().ItemSpacing.x * (per_row - 1));
    ImGui::TableHeadersRow();
    const double heard = player_.playing() ? player_.Position() : -1;
    int act_delete = -1, act_merge = -1, act_play = -1, act_tag = -1, act_tags_all = -1;
    std::string tag;  // act_tag's: "{Y}"
    for (int i = 0; i < int(pieces->size()); ++i) {
      // Copies for the widgets: a change goes in through Change() (undo).
      Piece p = (*pieces)[size_t(i)];
      ImGui::PushID(i);
      ImGui::TableNextRow();
      bool changed = false, times_changed = false;
      double start = p.whole() ? 0 : p.start, end = p.whole() ? length : p.end;
      if (heard >= start && heard < end) {
        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, IM_COL32(245, 140, 33, 45));
      } else if (i == sel_piece_) {
        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, IM_COL32(255, 255, 255, 22));
      }
      // The number: click = select the piece, the cursor at its start.
      ImGui::TableNextColumn();
      {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##number", ImVec2(frame, frame))) {
          sel_piece_ = shown_piece_ = i;
          if (!player_.playing()) cursor_ = start;
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 to(at.x + frame, at.y + frame);
        const ImU32 colour = (kPieceColours[size_t(i) % std::size(kPieceColours)] & 0x00FFFFFF) | 0x90000000;
        dl->AddRectFilled(at, to, colour, 5);
        if (i == sel_piece_ || ImGui::IsItemHovered()) dl->AddRect(at, to, IM_COL32(255, 255, 255, 220), 5, 0, 1.5f);
        const std::string number = std::to_string(i + 1);
        const ImVec2 size = ImGui::CalcTextSize(number.c_str());
        dl->AddText(ImVec2(at.x + (frame - size.x) * 0.5f, at.y + (frame - size.y) * 0.5f),
                    ImGui::GetColorU32(ImGuiCol_Text), number.c_str());
        if (i == sel_piece_ && shown_piece_ != sel_piece_) {  // picked on the waveform: into view
          shown_piece_ = sel_piece_;
          if (!ImGui::IsItemVisible() || to.y > ImGui::GetWindowPos().y + ImGui::GetWindowHeight() ||
              at.y < ImGui::GetWindowPos().y + frame) {
            ImGui::SetScrollHereY(0.3f);
          }
        }
      }
      // Start / end: drag (0.01 s steps) or Ctrl+click to type.
      // A whole line keeps no times of its own for another voice (it lasts the sound).
      const bool fixed = p.whole() && OwnTimes();
      const double lo = 0, hi = std::max(length, end);
      ImGui::TableNextColumn();
      ImGui::BeginDisabled(fixed);
      ImGui::SetNextItemWidth(-FLT_MIN);
      times_changed |= ImGui::DragScalar("##start", ImGuiDataType_Double, &start, 0.01f, &lo, &hi, "%.2f s");
      RememberWhenActivated(i);
      ImGui::TableNextColumn();
      ImGui::SetNextItemWidth(-FLT_MIN);
      times_changed |= ImGui::DragScalar("##end", ImGuiDataType_Double, &end, 0.01f, &lo, &hi, "%.2f s");
      RememberWhenActivated(i);
      ImGui::EndDisabled();
      // Speaker: typed, or picked from the names already used.
      ImGui::TableNextColumn();
      ImGui::SetNextItemWidth(-ImGui::GetFrameHeight());
      std::string speaker = p.speaker;
      changed |= arabic_text::InputText("##speaker", "who?", &speaker);
      RememberWhenActivated(i);
      ImGui::SameLine(0, 0);
      if (ImGui::BeginCombo("##speakers", nullptr, ImGuiComboFlags_NoPreview | ImGuiComboFlags_PopupAlignLeft)) {
        if (ImGui::Selectable("(none)")) {
          speaker.clear();
          changed = true;
          Remember();
        }
        for (const std::string& name : speakers_) {
          if (arabic_text::Selectable(name, name == speaker)) {
            speaker = name;
            changed = true;
            Remember();
          }
        }
        ImGui::EndCombo();
      }
      // Text: wraps; Enter = a line break in the subtitle.
      ImGui::TableNextColumn();
      std::string words = p.text;
      if (focus_text_ == i) {  // a fresh split: straight into its text
        ImGui::SetKeyboardFocusHere();
        focus_text_ = -1;
      }
      const float box_w = ImGui::GetContentRegionAvail().x;
      changed |= arabic_text::InputTextMultiline("##text", &words, ImVec2(box_w, BoxHeight(words, box_w, 5)),
                                           ImGuiInputTextFlags_WordWrap | ImGuiInputTextFlags_CallbackAlways,
                                           &Editor::FollowCaret, this);
      if (ImGui::IsItemActive()) {
        caret_piece_ = i;
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_B)) open_buttons_ = i;
      }
      RememberWhenActivated(i);
      // Problems the game would show.
      std::string problems;
      // BUTTON TAGS: the line as it will look (pictures in the style picked
      // in View), live while typing.
      if (const std::string unknown = UnknownButtonTags(words); words.find('{') != std::string::npos) {
        const std::vector<RichRun> runs = SplitTags(words);
        if (std::any_of(runs.begin(), runs.end(), [](const RichRun& r) { return r.is_tag; })) {
          ImGui::TextDisabled("Shows as:");
          ImGui::SameLine();
          const ImVec2 at = ImGui::GetCursorScreenPos();
          const float avail = std::max(ImGui::GetContentRegionAvail().x, ImGui::GetFontSize() * 4);
          const float h = DrawRichWrapped(ImGui::GetWindowDrawList(), ImGui::GetFont(), ImGui::GetFontSize(),
                                          buttons_.get(), at.x, at.y, avail,
                                          ImGui::GetColorU32(ImGuiCol_Text), words);
          ImGui::Dummy(ImVec2(avail, h));
        }
        if (!unknown.empty()) problems = "Not a button tag: " + unknown + "  ";
      }
      if (WithButtonTags(words) != words) {
        if (ImGui::SmallButton("Show as pictures")) act_tags_all = i;
        if (ImGui::IsItemHovered()) {
          ImGui::SetTooltip("These words name a button. Change them to:\n%s", WithButtonTags(words).c_str());
        }
      }
      if (const std::string missing = MissingFontCharacters(words); !missing.empty()) {
        problems += "The game's font can't show: " + missing + "  ";
      }
      if (!p.whole() && p.end > length + 0.05) problems += "Past the sound's end.  ";
      if (i > 0 && !p.whole() && !(*pieces)[size_t(i - 1)].whole() && p.start < (*pieces)[size_t(i - 1)].end - 0.005) {
        problems += "Overlaps the piece before.  ";
      }
      if (words.empty()) problems += "No text yet.";
      // (A hint, not a mistake: the game shows it whole. Wrapped: it is a sentence.)
      if (const RowsInGame& r = RowsOf(words); r.too_long()) {
        problems += "Long: " + std::to_string(r.letters) + " letters, more than two rows take (about " +
                    std::to_string(2 * subtitles::layout::kLettersARow) +
                    "). The game shows it in smaller letters. Consider splitting it at a pause.  ";
      }
      if (!problems.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kWarnColour);
        ImGui::TextWrapped("%s", problems.c_str());
        ImGui::PopStyleColor();
      }
      // Buttons.
      ImGui::TableNextColumn();
      if (IconButton("play_piece", Icon::kPlay, "Play this piece (Enter)")) act_play = i;
      ImGui::SameLine();
      if (IconButton("buttons", Icon::kGamepad, "Put a button's picture into the words, at the text cursor (Ctrl+B)") ||
          open_buttons_ == i) {
        open_buttons_ = -1;
        ImGui::OpenPopup("buttons_menu");
      }
      if (std::string picked = DrawButtonsMenu(); !picked.empty()) {
        act_tag = i;
        tag = std::move(picked);
      }
      if (per_row > 2) ImGui::SameLine();
      ImGui::BeginDisabled(i + 1 >= int(pieces->size()));
      if (IconButton("merge", Icon::kMerge, "Join with the next piece")) act_merge = i;
      ImGui::EndDisabled();
      ImGui::SameLine();
      if (IconButton("delete", Icon::kDelete, "Delete this piece (Delete)")) act_delete = i;
      // The undo entry was made at the box's first change (RememberWhenActivated).
      if (changed) {  // words / speaker: the text file's, whatever voice plays
        std::vector<Piece>* ps = Change(false);
        if (ps && i < int(ps->size())) {
          (*ps)[size_t(i)].speaker = speaker;
          (*ps)[size_t(i)].text = words;
          sel_piece_ = i;
        }
      }
      if (times_changed) {
        const double a = std::min(start, end - kMinPiece);
        SetTimes(i, a, std::max(end, a + kMinPiece));
        sel_piece_ = i;
      }
      ImGui::PopID();
    }
    ImGui::EndTable();
    if (act_tag >= 0) InsertInText(act_tag, tag);
    if (act_tags_all >= 0) ShowButtons(act_tags_all);
    if (act_play >= 0) PlayPiece(act_play);
    if (act_merge >= 0) MergeWithNext(act_merge);
    if (act_delete >= 0) DeletePiece(act_delete);
  }

  // The text box's caret, noted every frame it has the keyboard (and set
  // once after a button went in: behind it, ready to type on).
  static int FollowCaret(ImGuiInputTextCallbackData* data) {
    Editor* e = static_cast<Editor*>(data->UserData);
    if (e->set_caret_ >= 0) {
      data->CursorPos = data->SelectionStart = data->SelectionEnd = std::min(e->set_caret_, data->BufTextLen);
      e->set_caret_ = -1;
    }
    const bool selection = data->SelectionStart != data->SelectionEnd;
    e->caret_ = selection ? data->SelectionStart : data->CursorPos;
    e->caret_other_ = selection ? data->SelectionEnd : data->CursorPos;
    return 0;
  }

  // THE BUTTONS MENU (a piece's controller symbol, Ctrl+B while typing): each
  // tag as the picture it shows in the style picked in View, what it does in
  // the game, and the tag itself. Returns the tag picked ("{Y}"), else "".
  std::string DrawButtonsMenu() {
    std::string picked;
    if (!ImGui::BeginPopup("buttons_menu")) return picked;
    // In the order the hints use them most.
    static constexpr const char* kMenu[][2] = {
        {"A", "Jump"},          {"B", "Jack / use"},      {"X", "Light attack"}, {"Y", "Heavy attack"},
        {"RT", "Block"},        {"LT", "Titan special"},  {"RB", "Pocket the titan"},
        {"LB", "Left bumper"},  {"LS", "Move (left stick)"}, {"RS", "Right stick"},
        {"Rotate", "Rotate (the arrow alone)"}, {"Spin", "Spin (left stick + arrow)"},
        {"Back", "Map"},        {"Start", "Pause"},
    };
    const float h = ImGui::GetFrameHeight(), gap = ImGui::GetStyle().ItemSpacing.x;
    const float name_x = h * 4.2f, tag_x = name_x + ImGui::GetFontSize() * 12, width = tag_x + ImGui::GetFontSize() * 4;
    for (const auto& [name, does] : kMenu) {
      const button_tags::Tag* known = button_tags::Find(std::string_view(name));
      if (!known) continue;
      ImGui::PushID(name);
      const ImVec2 at = ImGui::GetCursorScreenPos();
      if (ImGui::Selectable("##tag", false, 0, ImVec2(width, h))) picked = "{" + std::string(name) + "}";
      ImDrawList* dl = ImGui::GetWindowDrawList();
      buttons_->Draw(dl, known->buttons, at.x + gap * 0.5f, at.y + 2, h - 4);
      const float text_y = at.y + (h - ImGui::GetFontSize()) * 0.5f;
      dl->AddText(ImVec2(at.x + name_x, text_y), ImGui::GetColorU32(ImGuiCol_Text), does);
      dl->AddText(ImVec2(at.x + tag_x, text_y), ImGui::GetColorU32(ImGuiCol_TextDisabled),
                  ("{" + std::string(name) + "}").c_str());
      ImGui::PopID();
    }
    ImGui::EndPopup();
    return picked;
  }

  // `tag` into piece i's words: at its text cursor (instead of the words
  // selected there), or at their end if that box wasn't used. A space is
  // added where it would touch a word. The box gets the keyboard back.
  void InsertInText(int i, const std::string& tag) {
    const int caret = caret_piece_ == i ? std::min(caret_, caret_other_) : -1;
    const int other = caret_piece_ == i ? std::max(caret_, caret_other_) : -1;
    std::vector<Piece>* ps = Change();
    if (!ps || i < 0 || i >= int(ps->size())) return;
    std::string& words = (*ps)[size_t(i)].text;
    // (Never inside a longer UTF-8 letter: an undo may have changed the words.)
    const auto place = [&](int kept) {
      size_t at = kept < 0 ? words.size() : std::min(size_t(kept), words.size());
      while (at > 0 && at < words.size() && (static_cast<unsigned char>(words[at]) & 0xC0) == 0x80) --at;
      return at;
    };
    const size_t from = place(caret), to = place(other);
    const auto touches = [&](size_t at) {  // a letter, a digit, or another tag
      const auto c = static_cast<unsigned char>(words[at]);
      return std::isalnum(c) || c >= 0x80 || c == '{' || c == '}';
    };
    std::string piece = tag;
    if (from > 0 && (touches(from - 1) || std::strchr(",.!?;:", words[from - 1]))) piece = " " + piece;
    if (to < words.size() && touches(to)) piece += " ";
    words.replace(from, to - from, piece);
    sel_piece_ = i;
    caret_piece_ = focus_text_ = i;
    caret_ = caret_other_ = set_caret_ = int(from + piece.size());
  }

  // Every button piece i names in words, as its picture (WithButtonTags).
  void ShowButtons(int i) {
    std::vector<Piece>* ps = Change();
    if (!ps || i < 0 || i >= int(ps->size())) return;
    (*ps)[size_t(i)].text = WithButtonTags((*ps)[size_t(i)].text);
    sel_piece_ = i;
    if (caret_piece_ == i) caret_piece_ = -1;  // its place in the old words
  }

  void RunActions() {
    for (const std::string& a : actions_) {
      const size_t colon = a.find(':');
      const std::string verb = a.substr(0, colon);
      const std::string arg = colon == std::string::npos ? "" : a.substr(colon + 1);
      const int n = std::atoi(arg.c_str()) - 1;
      const auto set = [&](bool speaker) {
        const size_t c2 = arg.find(':');
        std::vector<Piece>* ps = Change();
        if (ps && c2 != std::string::npos && n >= 0 && n < int(ps->size())) {
          (speaker ? (*ps)[size_t(n)].speaker : (*ps)[size_t(n)].text) = arg.substr(c2 + 1);
        }
      };
      if (verb == "cursor") cursor_ = std::atof(arg.c_str());
      else if (verb == "split") SplitAt(cursor_);
      else if (verb == "new") AddAt(std::max(0.0, cursor_));
      else if (verb == "delete") DeletePiece(n);
      else if (verb == "merge") MergeWithNext(n);
      else if (verb == "text") set(false);
      else if (verb == "speaker") set(true);
      else if (verb == "tag") InsertInText(n, arg.substr(arg.find(':') + 1));  // tag:<n>:{Y}
      else if (verb == "pictures") ShowButtons(n);                             // pictures:<n>
      else if (verb == "buttons") open_buttons_ = n;                           // buttons:<n> = the menu, open
      else if (verb == "times") {  // times:<n>:<start>:<end>
        const size_t c2 = arg.find(':'), c3 = arg.find(':', c2 + 1);
        Remember();
        SetTimes(n, std::atof(arg.c_str() + c2 + 1), std::atof(arg.c_str() + c3 + 1));
      }
      else if (verb == "zoom") {  // zoom:<from>:<length> (seconds)
        view_from_ = std::atof(arg.c_str());
        view_len_ = std::atof(arg.c_str() + arg.find(':') + 1);
      }
      else if (verb == "unused") MarkUnused(arg != "off");  // unused / unused:off (name = checker_)
      else if (verb == "review") MarkNeedsReview(arg != "off");  // review / review:off (name = checker_)
      else if (verb == "note") {  // note:<text> ("" = remove the note)
        SetNote(arg);
        note_key_.clear();
      }
      else if (verb == "check") {  // check:<name> = mark the line checked by <name>
        checker_ = arg;
        MarkChecked(true);
      }
      else if (verb == "export") ExportSrt();
      else if (verb == "import") ImportSrt(arg.empty() ? ExchangeDir() / (ExchangeName(*clip()) + ".srt") : fs::path(arg));
      else if (verb == "select") {  // select:<sound ID or movie> = another line of the list shown
        for (size_t i = 0; i < shown_.size(); ++i) {
          if (KeyFor((*List())[size_t(shown_[i])]) == arg) SelectRow(int(i), true);
        }
        if (!clip() || KeyFor(*clip()) != arg) {  // the actions after it are for THAT line: stop
          std::printf("do %s -> no such line in the list, the rest left undone\n", a.c_str());
          break;
        }
      }
      else if (verb == "open") test_popup_ = arg;  // open:<popup>: see Asked()
      else if (verb == "copy") CopyPieces();
      else if (verb == "paste") PastePieces();
      else if (verb == "next") CheckAndNext();
      else if (verb == "undo") UndoLast();
      else if (verb == "redo") RedoLast();
      else if (verb == "move") {  // move:<n>:<start> = what dragging inside piece n does
        Remember();
        if (!MovePiece(n, std::atof(arg.c_str() + arg.find(':') + 1))) Forget();
        else Status("Piece " + std::to_string(n + 1) + " moved.");
      }
      else if (verb == "save") Save();
      else if (verb == "sort") SortBy(std::atoi(arg.c_str()), arg.ends_with("down"));  // sort:<column 0-4>[down]
      else if (verb == "focus") focus_text_ = n;      // focus:<n> = into piece n's text box
      else if (verb == "space") PlayOrPause();
      else if (verb == "lang") {  // lang:<code> = the subtitles' language
        for (int i = 0; i < int(texts_.size()); ++i)
          if (texts_[size_t(i)].code == arg) text_index_ = i, Refilter();
      }
      else if (verb == "search") search_ = arg, Refilter();
      else if (verb == "input") test_input_ = arg;  // input:<step>|<step>...: TestInput, a step a frame
      std::printf("do %s -> %s\n", a.c_str(), status_.c_str());
    }
    std::fflush(stdout);
    actions_.clear();
  }

  // A box was clicked into: the line as it was is kept aside, and goes on
  // the undo list at the box's FIRST change (a click without typing leaves
  // no empty undo step). One undo step per visit to a box.
  void RememberWhenActivated(int piece) {
    if (ImGui::IsItemActivated()) {
      box_undo_ = Snapshot();
      sel_piece_ = piece;
    }
    if (ImGui::IsItemEdited() && box_undo_) {
      Push(std::move(*box_undo_));
      box_undo_.reset();
    }
  }

  // PAUSE AND GO ON (Space, the play button): a pause leaves the cursor where the
  // sound stopped, and the next play goes on from there, a piece that was being
  // played to its end. Click anywhere in between = play from there instead.
  void PlayOrPause() {
    if (player_.playing()) {
      cursor_ = paused_at_ = player_.Position();
      paused_until_ = player_.until();
      player_.Stop();
      return;
    }
    const double from = std::max(0.0, cursor_);
    const bool going_on = paused_at_ >= 0 && cursor_ == paused_at_;
    if (!going_on) again_from_ = from;
    player_.Play(pcm_, from, going_on ? paused_until_ : -1);
  }
  // R: once more from where the last play began (before any pause), to hear a
  // spot again without looking for it.
  void PlayAgain() { player_.Play(pcm_, std::max(0.0, again_from_)); }
  // A click on the sound or the picture: the cursor there; a playing line goes
  // on from there.
  void SeekTo(double at) {
    cursor_ = at;
    paused_at_ = -1;
    if (player_.playing()) player_.Play(pcm_, cursor_);
    again_from_ = cursor_;
  }

  void PlayPiece(int i) {
    if (!clip()) return;
    const std::vector<Piece> view = View(*clip());
    const auto* pieces = &view;
    if (i < 0 || i >= int(pieces->size())) return;
    const Piece& p = (*pieces)[size_t(i)];
    sel_piece_ = i;
    player_.Play(pcm_, p.whole() ? 0 : p.start, p.whole() ? -1 : p.end);
    again_from_ = p.whole() ? 0 : p.start;
  }

  // Ctrl+Z undo, Ctrl+Y / Ctrl+Shift+Z redo: anywhere, text boxes too.
  void HandleUndoKeys() {
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.KeyCtrl || !archive_) return;
    if (ImGui::IsKeyPressed(ImGuiKey_Z)) {
      if (io.KeyShift) RedoLast();
      else UndoLast();
    } else if (ImGui::IsKeyPressed(ImGuiKey_Y)) {
      RedoLast();
    }
  }

  // TESTS: keys, letters and clicks as if from the player, one step each few
  // frames: "key Left", "shift+key Left", "type abc", "click <x> <y>", "move <x> <y>", "wait <frames>", "say".
  void TestInput() {
    ImGuiIO& io = ImGui::GetIO();
    // How long the window stood still since the last step, and how long a jump's
    // exact picture took.
    test_worst_ = std::max(test_worst_, io.DeltaTime * 1000);
    if (test_exact_ < 0 && video_.open() && !video_.waiting() && ImGui::GetFrameCount() > test_frame_ + 3) {
      test_exact_ = std::chrono::duration<double>(Clock::now() - test_since_).count() * 1000;
    }
    if (test_mouse_.x >= 0) io.AddMousePosEvent(test_mouse_.x, test_mouse_.y);  // (the real pointer is elsewhere)
    if ((test_input_.empty() && !test_held_) || --test_wait_ > 0) return;
    test_wait_ = 4;
    if (test_held_) {  // let go of what the last step pressed
      if (test_up_) io.AddKeyEvent(test_up_, false);
      io.AddKeyEvent(ImGuiMod_Shift, false);
      io.AddMouseButtonEvent(0, false);
      test_up_ = ImGuiKey_None;
      test_held_ = false;
      return;
    }
    std::string step = test_input_.substr(0, test_input_.find('|'));
    test_input_.erase(0, std::min(step.size() + 1, test_input_.size()));
    std::printf("input: %s\n", step.c_str());
    test_held_ = true;
    if (step != "say" && !step.starts_with("wait ")) {
      test_worst_ = 0;
      test_exact_ = -1;
      test_since_ = Clock::now();
      test_frame_ = ImGui::GetFrameCount();  // (a click takes a frame or two to arrive)
    }
    if (step.starts_with("shift+")) io.AddKeyEvent(ImGuiMod_Shift, true), step.erase(0, 6);
    float x = 0, y = 0;
    if (step.starts_with("key ")) {
      for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k) {
        if (step.substr(4) == ImGui::GetKeyName(ImGuiKey(k))) test_up_ = ImGuiKey(k);
      }
      if (test_up_) io.AddKeyEvent(test_up_, true);
    } else if (step.starts_with("type ")) {
      io.AddInputCharactersUTF8(step.c_str() + 5);
    } else if (std::sscanf(step.c_str(), "click %f %f", &x, &y) == 2) {
      test_mouse_ = ImVec2(x, y);
      io.AddMousePosEvent(x, y);
      io.AddMouseButtonEvent(0, true);
    } else if (std::sscanf(step.c_str(), "move %f %f", &x, &y) == 2) {
      test_mouse_ = ImVec2(x, y);
      io.AddMousePosEvent(x, y);
    } else if (step.starts_with("wait ")) {
      test_wait_ = std::atoi(step.c_str() + 5);
    } else if (step == "say") {  // what the keys did
      std::printf("  caret %d..%d of piece %d, cursor %.3f, playing %d at %.3f, selected %s, longest frame %.0f ms, "
                  "exact picture after %.0f ms, pointer %.0f %.0f\n", caret_, caret_other_,
                  caret_piece_ + 1, cursor_, int(player_.playing()), player_.Position(),
                  clip() ? KeyFor(*clip()).c_str() : "-", test_worst_, test_exact_, io.MousePos.x, io.MousePos.y);
    }
    std::fflush(stdout);
  }
  std::string test_input_;
  int test_wait_ = 0;
  bool test_held_ = false;
  float test_worst_ = 0;
  double test_exact_ = 0;
  int test_frame_ = 0;
  Clock::time_point test_since_{};
  ImVec2 test_mouse_{-1, -1};
  ImGuiKey test_up_ = ImGuiKey_None;

  void HandleKeys() {
    const ImGuiIO& io = ImGui::GetIO();
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S, false)) Save();
    if (!archive_ || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) return;
    if (io.KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))) {
      LeaveTextBox();  // also from a text box: its words are already in the piece
      CheckAndNext();
      return;
    }
    if (io.WantTextInput) return;
    if (io.KeyCtrl) {
      if (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_C, false)) CopyPieces();
      if (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_V, false)) PastePieces();
      return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) SelectRow(std::min(selected_ + 1, int(shown_.size()) - 1), true);
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) SelectRow(std::max(selected_ - 1, 0), true);
    if (!clip()) return;
    if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
      if (io.KeyShift) player_.Play(pcm_, again_from_ = 0);  // the whole line from the start
      else PlayOrPause();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_R, false)) PlayAgain();
    if (ImGui::IsKeyPressed(ImGuiKey_S, false)) SplitAt(SplitPoint());
    if (ImGui::IsKeyPressed(ImGuiKey_N, false)) AddAt(std::max(0.0, cursor_));
    if (ImGui::IsKeyPressed(ImGuiKey_Delete, false) && sel_piece_ >= 0) DeletePiece(sel_piece_);
    if ((ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) &&
        sel_piece_ >= 0) {
      PlayPiece(sel_piece_);
    }
  }

  fs::path root_, user_dir_, backup_dir_, source_dir_, shipped_dir_, mod_dir_;
  std::vector<TextFile> base_;  // in a mod: the port's files, same order as texts_
  bool in_mod_only_ = false;
  std::map<std::string, VoiceTiming> timings_;  // by voice key, read on first use
  std::map<std::string, CheckFile> checks_;     // by text language code
  std::string checker_;                         // who checks on this PC
  char name_buf_[64] = {};
  bool unchecked_only_ = false;
  int sort_column_ = -1;  // SortColumn, -1 = the disc's order
  bool sort_down_ = false;
  bool hide_unused_ = false;
  UnusedFile unused_;  // one list for every language
  bool review_only_ = false;
  bool no_character_only_ = false;  // only subtitles that don't say who speaks
  bool too_long_only_ = false;      // only lines with a piece too long for two rows
  std::unordered_map<std::string, RowsInGame> rows_in_game_;  // RowsOf, by text
  bool names_button_only_ = false;  // only subtitles naming a button in words
  bool show_filters_ = false;       // open the filter box (--filter=)
  ReviewFile review_;      // one list for every language
  std::string note_key_;   // the line whose note is in note_buf_
  std::string note_buf_;   // the note box's text
  bool save_to_source_ = false;
  std::vector<fs::path> archives_;
  int voice_index_ = 0;
  std::vector<TextFile> texts_;
  int text_index_ = 0;
  std::vector<std::string> speakers_;
  std::vector<Undo> undo_, redo_;
  std::vector<Undo> redo_before_;  // the redo list a Forget() brings back
  std::optional<Undo> box_undo_;   // a text box's line before its first change
  int focus_text_ = -1;            // piece whose text box gets the keyboard next
  // The text box used last: its piece, the caret and the selection's other end
  // (bytes), kept after the box loses the keyboard, so a button picked in the
  // menu goes in where the caret was. set_caret_ >= 0 = put it there once.
  int caret_piece_ = -1, caret_ = 0, caret_other_ = 0, set_caret_ = -1;

  std::thread loader_;
  std::atomic<bool> loaded_{false};
  std::atomic<int> progress_{0}, total_{0};
  std::unique_ptr<VoiceArchive> pending_, archive_;
  uint64_t keep_id_ = 0, select_id_ = 0;
  bool play_at_start_ = false;

  std::string search_;
  bool in_scope_only_ = true;
  bool without_text_only_ = false;
  std::vector<int> shown_;  // indexes into archive_->clips()
  int selected_ = -1;
  bool scroll_to_ = false;

  Pcm pcm_;
  std::string decode_error_;
  std::vector<std::pair<float, float>> peaks_;
  MovieArchive movies_;
  SDL_Renderer* renderer_ = nullptr;
  // The button tags' pictures (button_pictures.h): made with the renderer.
  std::unique_ptr<ButtonPictures> buttons_;
  MovieVideo video_;                       // the selected cartoon's picture
  SDL_Texture* video_texture_ = nullptr;   // its frame on screen
  int video_tex_w_ = 0, video_tex_h_ = 0;
  uint32_t shown_frame_ = UINT32_MAX;
  bool show_preview_ = true;
  float amp_ = 1.0f;  // waveform height (1 = full scale fills it)
  // Panel sizes (pixels; 0 = not laid out yet): the list's width, the
  // preview's and the waveform's heights. Dragged with the dividers.
  float list_w_ = 0, preview_h_ = 0, wave_h_ = 0;
  float strip_h_ = 0;  // the preview of a line without a picture
  std::map<std::string, float> group_widths_;  // RightGroup: each group's width last frame
  int settle_ = 0;                             // frames still to draw at once (a group moved)
  bool settings_dirty_ = false;                // the volume / preview choice isn't written yet
  bool ask_reload_ = false;
  std::string test_popup_;  // Asked()
  bool show_note_ = false, focus_note_ = false;  // the note's box: shown, takes the keyboard next
  int open_buttons_ = -1;                        // the piece whose buttons menu opens next
  int shown_piece_ = -1;                         // the selected piece the table last scrolled to
  std::vector<Piece> copied_;                    // CopyPieces: the subtitles, and the line they are from
  std::string copied_from_;
  bool cartoons_ = false;  // the list shows the cartoons
  bool force_tab_ = false;
  int tab_settle_ = 0;
  std::string select_movie_;
  // THE MIXER: the selected sound's parts (stems_) and, by part name, the
  // player's choice (on / off, volume in %), kept from line to line.
  Stems stems_;
  struct MixPart {
    bool on = true;
    int percent = 100;
    bool chosen = false;  // false = the part's own default (Stem::on) still applies
  };
  std::map<std::string, MixPart> mixer_;
  // A file picked in the import dialog (written by SDL's callback).
  std::mutex import_mutex_;
  std::string import_pending_, import_default_;
  // The waveform's visible part (seconds; len 0 = all) and what peaks_ holds.
  double view_from_ = 0, view_len_ = 0;
  struct PeaksKey {
    double from = -1, len = -1;
    int width = 0;
    bool operator==(const PeaksKey&) const = default;
  } peaks_key_;
  Player player_;

  int sel_piece_ = -1;
  double cursor_ = -1;  // seconds; -1 = none
  double paused_at_ = -1, paused_until_ = -1;  // PlayOrPause
  double again_from_ = 0;                      // PlayAgain
  int drag_piece_ = -1, drag_side_ = 0;  // side 0 start, 1 end, 2 = the whole piece
  double move_grab_ = 0, move_start_ = 0;  // a whole-piece drag: where it was grabbed, its start then
  bool moving_ = false;                    // that drag has really moved (past 4 px)
  std::string status_;
  bool status_bad_ = false;
  Clock::time_point status_time_;
  std::vector<std::string> actions_;
};

// -----------------------------------------------------------------------------
// The page (subtitle_page.h)
// -----------------------------------------------------------------------------

bool HasVoices(const fs::path& game_folder) { return !VoiceArchives(game_folder / "game").empty(); }

SubtitlePage::SubtitlePage(fs::path root, bool mute, SDL_Renderer* renderer)
    : editor_(std::make_unique<Editor>(std::move(root), mute, renderer)) {}
SubtitlePage::~SubtitlePage() = default;

void SubtitlePage::SetMod(const fs::path& mod_subtitles) { editor_->SetMod(mod_subtitles); }
void SubtitlePage::Start(const StartWith& what) { start_ = what; }

void SubtitlePage::Draw() {
  if (!started_) {
    // The voices are read when the page is first looked at, not before.
    started_ = true;
    if (start_.sound) editor_->Select(start_.sound);
    if (!start_.movie.empty()) editor_->SelectMovie(start_.movie);
    if (start_.music) editor_->SetMusic(true);
    if (start_.filter == "no_character") editor_->FilterNoCharacter();
    if (start_.filter == "names_button") editor_->FilterNamesButton();
    if (start_.filter == "too_long") editor_->FilterTooLong();
    if (start_.play) editor_->PlayAtStart();
    editor_->QueueActions(start_.actions);
    editor_->LoadVoices(editor_->VoiceIndex(start_.voices), 0);
  }
  editor_->Draw();
}

void SubtitlePage::Hidden() { editor_->StopSound(); }
int SubtitlePage::Unsaved() const { return editor_->Unsaved(); }
bool SubtitlePage::Save() { return editor_->Save(); }
bool SubtitlePage::busy() const { return started_ && editor_->busy(); }
bool SubtitlePage::ready() const { return editor_->ready(); }
std::string SubtitlePage::status(bool* bad) const { return editor_->FreshStatus(bad); }

}  // namespace subtitle_editor
