// =============================================================================
// subtitles/subtitles.h -- subtitles for the game's spoken lines (findings/63)
// =============================================================================
//
// WHAT THE PLAYER SEES (Options -> Accessibility, or --subtitles=1; off by
// default like the original, which had none): the line being spoken,
// centred near the bottom of the picture, in the game's own font
// (Titans_Small, ui/game_font.h) with its dark outline, over a dark box
// (0-100 % opaque, default 70 %). ONE line at a time, always in the same
// place, at most two rows of about 40 letters: a longer one is cut into pages
// where the sentence breathes, each shown while it is spoken (layout.h). The
// next line takes the place of the one before, also when two voices overlap:
// never two boxes, nothing that moves up. The speaker's name
// comes with the first line after a change of speaker, not with every one.
// Kept out of the way (findings/63 s.29): clear of the place of "Skip" in
// every movie, cutscene and conversation, above the game's message bar, gone
// under the pause menu and back after it. The Options screen's descriptions
// and the sample of the look (options_menu.h) are drawn here too, in the empty
// band under its glass.
//
// WHERE THE TIMING COMES FROM (findings/63 s.16): voice_trace.cpp ties every
// sound the game decodes to its sound ID and reports
//   * the start: the decoder's first Read (10-40 ms after the line is asked
//     for, the moment its samples go to the mixer),
//   * a cut: the decoder destroyed before all of the line was decoded (a
//     skipped cutscene; only visible for lines longer than 4.52 s).
// A line then stays for its own length (the clip's end sample / rate) plus
// the linger (subtitles_linger_ms, default 2 s; timed lines from the text
// files get it too), or until it is cut. The game's pause menu does not stop the
// voices (findings/63 s.16.3), so the subtitle keeps its clock too.
//
// WHICH LINES (findings/63 s.11, s.13): the in-scope groups of the voice
// archive, by the sound designer's file name: Aku Aku, the tutorial voice,
// the NPC / story lines (`ingameNN_...`), Cortex's loudspeaker lines and the
// in-engine cutscene tracks. Combat lines are not subtitled.
//
// THE TEXT: `en.tsv`, then `<code>.tsv` (<code> = the text language's code,
// "pt-br"...) over it key by key. Each file is the player's own
// `<user folder>/subtitles/<name>` if there is one, else the shipped copy
// next to the exe (the repository's subtitles/ folder: the story cartoons'
// lines in English, transcribed, findings/63 s.20; an exe built in the
// source tree reads that folder itself). The files are watched: a change on
// disk is read again within about a second (log "Subtitles: reloaded"), so
// lines saved in tools/subtitle_editor show without a restart. TAB-separated:
//   <16 hex digits of a sound ID>  <text>            a sound's whole line
//   <key>  <start>  <end>  <speaker>  <text>         a timed line (cue)
// <key> = a movie's file name (Crash_02_51: its lines follow the movie's
// own clock, findings/63 s.15.1) or a sound ID (a sound with several lines:
// an in-engine cutscene track, timed from its start); times "mm:ss.cc" or
// seconds; the speaker may be empty. "\n" in a text breaks the line; # starts
// a comment. Those times are made on the ENGLISH voices; another voice
// language's own times come from `timing/<voice>.tsv` (the same two places;
// `<key> <piece number> <start> <end>`, used for a key only when they cover
// exactly its pieces: findings/63 s.24; made with tools/subtitle_editor).
// MODS (mods/mods.h) add their own subtitles/<name> files of the same kinds
// over these, in load order and line by line: only the changed keys.
// Developer options (never in the Options screen):
// --subtitles_placeholders shows a voice line without text as its speaker
// folder and file name; --debug_subtitle_clock shows the playing movie's
// name and clock in the top left corner (for timing lines). Neither is ever
// part of a subtitle.
//
// Drawn into the GAME'S OWN PICTURE, over the HUD and menus (native renderer;
// in F10 photos too). On the layer over it, looking the same, where that would
// spoil the letters or can't be done: the emulated picture, a render resolution
// below the window's (they would be stretched and soft), a 3D cutscene in a wide
// picture (shown enlarged). subtitles.cpp DrawInGame.
// =============================================================================
#pragma once

#include <cstdint>
#include <string>

#include <rex/cvar.h>

namespace rex::ui {
class ImGuiDrawer;
class ImmediateDrawer;
}  // namespace rex::ui

REXCVAR_DECLARE(int32_t, subtitles);

namespace subtitles {

// The voices and movies are being followed (there is a text file, or a
// developer option is on). Decided at start-up. Whether subtitles are SHOWN
// is the `subtitles` flag, read every frame.
bool On();

// The pause menu is up this frame (its decision, achievements_screen.cpp):
// the subtitles stay hidden while this keeps coming. Any thread.
void NoteMenuFrame();

// Once at start-up, after the text language is known: reads the text file.
void Start();

// From voice_trace.cpp (the audio thread): a sound began playing / was cut
// off. `name` = the sound designer's file name (audio_trace), `seconds` = its
// length.
void OnVoiceStart(uint64_t id, const std::string& name, double seconds);
void OnVoiceCut(uint64_t id);
// The player skipped a villager's conversation (gameplay/talk_skip.cpp, main
// thread): the lines on screen go now.
void OnTalkSkipped();

// From voice_trace.cpp's frame-end watcher (the main thread): the Bink movie
// playing (its file name, d:\movies\Crash_02_51.bik) and its clock in seconds
// (the current frame / frame rate, findings/63 s.15.1); then its close.
void OnMovie(const std::string& name, double seconds);
void OnMovieEnd();

// Developer (console / FIFO "subtitle <seconds> <text>"): a test line, as if
// a voice of that length had just started; shown even with no text file.
void DebugLine(double seconds, const std::string& text);

// The drawing (CrashMomApp::OnCreateDialogs, UI thread).
void Create(rex::ui::ImGuiDrawer* drawer, rex::ui::ImmediateDrawer* immediate);

}  // namespace subtitles
