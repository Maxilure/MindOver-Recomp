// =============================================================================
// options/global_options.cpp -- see global_options.h
// =============================================================================
#include "global_options.h"

#include <algorithm>
#include <cstring>
#include <string>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>

#include <cmath>

#include "../guest_memory.h"
#include "../pddi/intercept.h"

// DEFAULTS 3 of 5 stars = 60 % (2026-11-06: the port starts at about half
// volume; the original's own default is full, 5. A star = 0.2, so exactly half
// (2.5) can't be shown: 3 is the nearest step.)
REXCVAR_DEFINE_INT32(volume_music, 3, "CrashMoM",
                     "Music volume in stars, 0-5 (Options -> Audio; the same for every save)")
    .range(0, 5);
REXCVAR_DEFINE_INT32(volume_dialogue, 3, "CrashMoM",
                     "Dialogue volume in stars, 0-5 (Options -> Audio; the same for every save)")
    .range(0, 5);
REXCVAR_DEFINE_INT32(volume_sfx, 3, "CrashMoM",
                     "Sound effects volume in stars, 0-5 (Options -> Audio; the same for every save)")
    .range(0, 5);
// MOVIES (2026-11-13, playtest: the Bink movies ignored every volume): the
// same 3 of 5 stars as the others, so a movie isn't louder than the game.
REXCVAR_DEFINE_INT32(volume_movies, 3, "CrashMoM",
                     "UNUSED since 2026-12-15 (movies follow Music and Dialogue); kept so old settings files still load")
    .range(0, 5);
REXCVAR_DEFINE_BOOL(invert_axis_player1, false, "CrashMoM",
                    "Player 1: up and down flipped when aiming the reticle (Options -> Controls)");
REXCVAR_DEFINE_BOOL(invert_axis_player2, false, "CrashMoM",
                    "Player 2: up and down flipped when aiming the reticle (Options -> Controls)");
REXCVAR_DEFINE_BOOL(invert_axis_player3, false, "CrashMoM",
                    "Player 3: up and down flipped when aiming the reticle (Options -> Controls)");
REXCVAR_DEFINE_BOOL(invert_axis_player4, false, "CrashMoM",
                    "Player 4: up and down flipped when aiming the reticle (Options -> Controls)");

// The game's volume setters (f1 = 0.0-1.0; r3 ignored: they find the audio
// object themselves) and the front end's saveable slots (global_options.h).
extern "C" REX_FUNC(sub_82428908);         // PlayerBink::SetVolume (the interceptor's wrapper)
extern "C" REX_FUNC(__imp__sub_82266218);  // Music volume: set
extern "C" REX_FUNC(__imp__sub_82266268);  // Dialogue volume: set
extern "C" REX_FUNC(__imp__sub_822662B8);  // SFX volume: set
extern "C" REX_FUNC(__imp__sub_82262170);  // front end saveable: new game reset
extern "C" REX_FUNC(__imp__sub_822622F8);  // front end saveable: load from a save block
extern "C" REX_FUNC(__imp__sub_82262410);  // front end saveable: write into a save block

namespace global_options {
namespace {

// The audio settings object (sub_822D8130 returns it): +4 / +8 / +12 =
// music / dialogue / SFX buses, volume float at bus +36. Null before the
// audio starts.
constexpr uint32_t kAudioSettings = 0x8259B23C;
// Front end +8588 + controller slot: Invert Axis (1 = on), 4 bytes.
constexpr uint32_t kInvertAxis = 8588;

uint32_t Load32(uint8_t* base, uint32_t address) {
  const uint8_t* p = GuestPtr(base, address);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Store32(uint8_t* base, uint32_t address, uint32_t value) {
  uint8_t* p = GuestPtr(base, address);
  p[0] = uint8_t(value >> 24);
  p[1] = uint8_t(value >> 16);
  p[2] = uint8_t(value >> 8);
  p[3] = uint8_t(value);
}

}  // namespace

int Stars(Volume v) {
  switch (v) {
    case Volume::kMusic: return REXCVAR_GET(volume_music);
    case Volume::kDialogue: return REXCVAR_GET(volume_dialogue);
    case Volume::kSfx: return REXCVAR_GET(volume_sfx);
    case Volume::kMovies: return REXCVAR_GET(volume_movies);
  }
  return 5;
}

const char* VolumeFlag(Volume v) {
  switch (v) {
    case Volume::kMusic: return "volume_music";
    case Volume::kDialogue: return "volume_dialogue";
    case Volume::kSfx: return "volume_sfx";
    case Volume::kMovies: return "volume_movies";
  }
  return "";
}

bool InvertAxis(int slot) {
  switch (slot) {
    case 0: return REXCVAR_GET(invert_axis_player1);
    case 1: return REXCVAR_GET(invert_axis_player2);
    case 2: return REXCVAR_GET(invert_axis_player3);
    case 3: return REXCVAR_GET(invert_axis_player4);
  }
  return false;
}

const char* InvertAxisFlag(int slot) {
  static const char* const kNames[] = {"invert_axis_player1", "invert_axis_player2",
                                       "invert_axis_player3", "invert_axis_player4"};
  return slot >= 0 && slot < 4 ? kNames[slot] : "";
}

// -----------------------------------------------------------------------------
// MOVIE VOLUME (2026-11-13). The Bink movies (intros, story cartoons) don't
// play through the game's music / dialogue / SFX buses: Radical's movie
// player PlayerBink (vtable 0x8201609C) hands Bink its own volume. Slot 11
// sub_82428908 = SetVolume(this, f1): keeps f1 at +32, then for each audio
// track (count +0xD8, ids +0xDC) BinkSetVolume(+0x1C the Bink handle, track,
// int(f1 x f1 x 65536)) (sub_824BE190: its only caller). The open (slot 6
// sub_82428E58) calls it with +32 when a movie starts, and the movie screen
// every frame while one plays (0.9 in the boot movies): never with the
// player's volumes, so the movies always played at the designer's level.
// Found by reading PlayerBink's vtable (tools/rtti_vtables.py) + xexdis.
//
// The port: a handler on slot 11 (the renderer interceptor already wraps
// every PlayerBink method: pddi/functions.inc). Until 2026-12-15 it scaled
// f1 by sqrt(Movies stars x 0.2); now it sets each track itself (MOVIE AUDIO
// SPLIT BY TRACK, below). The last player and
// the game's own f1 are kept, so a change in Options reaches a movie that is
// playing (ApplyVolumes calls slot 11 again); the close (slot 8 sub_82428FA8:
// BinkClose, +0x1C = 0) forgets it.
// -----------------------------------------------------------------------------
namespace {
uint32_t g_movie_player = 0;  // the PlayerBink with a movie open (game thread)
double g_movie_volume = 1.0;  // the game's own f1 for it

// MOVIE AUDIO SPLIT BY TRACK (2026-12-15, a player's request: "if a movie
// has music, the Music option covers it too, dialogue and such"). Every
// movie has 4 audio tracks (language.cpp, "Movies: dialogue in the VOICE
// language"): ids 0 / 2 / 3 = the surround mix of music AND sound effects
// (front, LFE, back: one premixed bed, music and effects can't be told
// apart) and ONE dialogue track (1 = English, 4-13 the other languages).
// So: the dialogue track follows the Dialogue stars, the others the Music
// stars. The Movies row (volume_movies) is gone from Options; the flag stays
// defined but is no longer read.
bool IsDialogueTrack(uint32_t id) { return id == 1 || (id >= 4 && id <= 13); }
double TrackShare(uint32_t id) {
  return std::clamp(Stars(IsDialogueTrack(id) ? Volume::kDialogue : Volume::kMusic), 0, 5) * 0.2;
}

// PlayerBink::SetVolume (sub_82428908) REPLACED (read with xexdis): keep f1
// at +32; with a Bink handle at +0x1C, for each track id (+0xD8 count, ids
// from +0xDC) BinkSetVolume(handle, id, int(f1 * f1 * 65536)) (sub_824BE190;
// 65536 = the float at 0x82016088). Ours: the same, times the track's share
// (the sound itself ends at stars x 0.2 of the original, like a bus).
extern "C" REX_FUNC(sub_824BE190);  // BinkSetVolume(r3 handle, r4 track, r5 volume)
void OnMovieSetVolume(PPCContext& ctx, uint8_t* base, PPCFunc* /*original: replaced*/) {
  const uint32_t player = ctx.r3.u32;
  g_movie_player = player;
  g_movie_volume = ctx.f1.f64;
  const float own = float(g_movie_volume);
  uint32_t bits;
  std::memcpy(&bits, &own, 4);
  Store32(base, player + 32, bits);  // what the original keeps (+32)
  const uint32_t handle = Load32(base, player + 0x1C);
  if (!handle) return;
  const uint32_t count = std::min<uint32_t>(Load32(base, player + 0xD8), 16);
  const float loud = float(own * own) * 65536.0f;  // the original's fmuls x2
  const PPCContext saved = ctx;
  std::string tracks;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t id = Load32(base, player + 0xDC + 4 * i);
    const int32_t volume = int32_t(double(loud) * TrackShare(id));
    ctx.r3.u64 = handle;
    ctx.r4.u64 = id;
    ctx.r5.u64 = uint64_t(int64_t(volume));
    sub_824BE190(ctx, base);
    ctx = saved;
    tracks += fmt::format("{}{}={}", i ? " " : "", id, volume);
  }
  // (The movie screen calls it EVERY FRAME while a movie plays, 0.9 in the
  // boot movies, measured: logged only when what Bink gets changes.)
  static std::string s_logged;
  if (tracks != s_logged) {
    s_logged = tracks;
    REXLOG_INFO("Movies: track volumes {} (the game's {:.3f}; music {} / dialogue {} stars)", tracks, own,
                Stars(Volume::kMusic), Stars(Volume::kDialogue));
  }
}
void OnMovieClose(PPCContext& ctx, uint8_t* base, PPCFunc* original) {
  if (ctx.r3.u32 == g_movie_player) g_movie_player = 0;
  original(ctx, base);
}
// The playing movie gets the setting now (slot 11 through its handler above).
void ApplyMovieVolume(PPCContext& ctx, uint8_t* base) {
  if (!g_movie_player || !Load32(base, g_movie_player + 0x1C)) return;  // no movie open
  const PPCContext saved = ctx;
  ctx.r3.u64 = g_movie_player;
  ctx.f1.f64 = g_movie_volume;
  sub_82428908(ctx, base);  // (the interceptor's wrapper: our handler runs)
  ctx = saved;
}
}  // namespace

// -----------------------------------------------------------------------------
// THE VICTORY MUSIC (2026-12-26, playtest: Music off, the victory dance still
// played its tune). A sound's volume is worked out from the CATEGORIES its cue
// lists in the level's sound script (sound/zscripts/level<N>.p3d): the player's three
// sliders are the "MUSIC", "Dialogue" and "SFX" channels of the mixer
// "user_control". In all eight levels the two victory cues (crashdance_victory,
// crashdance_jacked_victory) list "NISDialogue" and "Dialogue": cutscene speech,
// so the tune followed the Dialogue stars. (Found by listing every cue that
// plays a file of sounds/music/: all the others say "music".)
//
// A streamed sound's volume is set through sub_8232FEA8, from its event's two
// updates (sub_82349020 starts it, sub_823490E0 runs every audio frame; r3 = the
// event, its definition at +4 with the sound's 64-bit ID at +8; r4 = its track:
// +0x3C -> +0x60 the categories' mix, +0x34 the voice). Measured: 0.8975 (the
// default mixer's level for "NISDialogue") x the Dialogue slider. For these two sounds
// the Dialogue slider is taken out and Music put in; the cue keeps its
// category otherwise ("MUSIC" is turned down during cutscenes and plays only one
// sound at a time). (sub_8232FEB8 beside it, same shape, is the PLAYBACK SPEED:
// a first version set that, and "silence" was a tune standing still.)
constexpr uint64_t kVictoryMusic[] = {0xfcd313c30df7d825,   // music/victory_sequence.wav
                                      0x8f64b31806eb22a6};  // music/fanfare.wav
float LoadFloat(uint8_t* base, uint32_t address) {
  const uint32_t bits = Load32(base, address);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}
bool IsVictoryMusic(uint8_t* base, uint32_t event) {
  const uint32_t definition = event ? Load32(base, event + 4) : 0;
  if (!definition) return false;
  const uint64_t id = uint64_t(Load32(base, definition + 8)) << 32 | Load32(base, definition + 12);
  return std::find(std::begin(kVictoryMusic), std::end(kVictoryMusic), id) != std::end(kVictoryMusic);
}
// Its volume, `volume` = the game's.
thread_local uint32_t t_victory_track = 0;  // the track being updated, 0 = another sound's
double VictoryVolume(uint8_t* base, double volume) {
  const uint32_t settings = Load32(base, kAudioSettings);
  const uint32_t music_bus = settings ? Load32(base, settings + 4) : 0;
  const uint32_t dialogue_bus = settings ? Load32(base, settings + 8) : 0;
  if (!music_bus || !dialogue_bus) return volume;
  const float music = LoadFloat(base, music_bus + 36), dialogue = LoadFloat(base, dialogue_bus + 36);
  // (Dialogue at 0 leaves nothing to go by: that default level then.)
  constexpr double kNisDialogueLevel = 0.8975;
  const double ours = (dialogue > 0.001f ? volume / dialogue : kNisDialogueLevel) * music;
  static float s_music = -1, s_dialogue = -1;  // (the audio thread; logged when a slider is new)
  if (music != s_music || dialogue != s_dialogue) {
    s_music = music, s_dialogue = dialogue;
    REXLOG_INFO("Victory music: volume {:.3f} (the game's {:.3f}; music {:.2f}, dialogue {:.2f})", ours, volume, music,
                dialogue);
  }
  return std::isfinite(ours) ? ours : volume;
}

void Install() {
  pddi::SetHandler(pddi::kFn_82428908, &OnMovieSetVolume);
  pddi::SetHandler(pddi::kFn_82428FA8, &OnMovieClose);
}

void ApplyVolumes(PPCContext& ctx, uint8_t* base) {
  ApplyMovieVolume(ctx, base);
  if (!Load32(base, kAudioSettings)) return;  // no audio yet: the set-up applies them later
  const PPCContext saved = ctx;
  const struct {
    Volume v;
    void (*set)(PPCContext&, uint8_t*);
  } kSetters[] = {{Volume::kMusic, __imp__sub_82266218},
                  {Volume::kDialogue, __imp__sub_82266268},
                  {Volume::kSfx, __imp__sub_822662B8}};
  for (const auto& s : kSetters) {
    ctx.f1.f64 = Stars(s.v) * 0.2;  // as the original screen: one star = 0.2
    s.set(ctx, base);
  }
  ctx = saved;
}

void ApplyInvertAxis(uint8_t* base, uint32_t fe) {
  if (!fe) return;
  for (int slot = 0; slot < 4; ++slot) {
    *GuestPtr(base, fe + kInvertAxis + slot) = InvertAxis(slot) ? 1 : 0;
  }
}

void ApplyOnceAudioReady(PPCContext& ctx, uint8_t* base, uint32_t fe) {
  static bool done = false;
  if (done) return;
  const uint32_t audio = Load32(base, kAudioSettings);
  if (!audio) return;
  for (uint32_t bus = 4; bus <= 12; bus += 4) {
    if (!Load32(base, audio + bus)) return;  // buses not made yet: next frame
  }
  done = true;
  ApplyVolumes(ctx, base);
  ApplyInvertAxis(base, fe);
  REXLOG_INFO("Options: volumes ({} / {} / {} stars) and Invert Axis applied at boot", Stars(Volume::kMusic),
              Stars(Volume::kDialogue), Stars(Volume::kSfx));
}

}  // namespace global_options

// -----------------------------------------------------------------------------
// Front end saveable, slot 0: a new game's reset (r3 = front end + 4).
// 360: the progress AND the volumes back to full. PC: the progress as before,
// the volumes stay the player's.
// -----------------------------------------------------------------------------
extern "C" REX_FUNC(sub_82262170) {
  const uint32_t fe = ctx.r3.u32 - 4;
  __imp__sub_82262170(ctx, base);
  global_options::ApplyVolumes(ctx, base);
  global_options::ApplyInvertAxis(base, fe);
}

// -----------------------------------------------------------------------------
// Front end saveable, slot 1: loading a save (r3 = front end + 4, r4 = its
// part of the save block). 360: the save's volumes and Invert Axis come back
// with it. PC: the rest of the block as before, then the settings go back.
// -----------------------------------------------------------------------------
extern "C" REX_FUNC(sub_822622F8) {
  const uint32_t fe = ctx.r3.u32 - 4;
  __imp__sub_822622F8(ctx, base);
  global_options::ApplyVolumes(ctx, base);
  global_options::ApplyInvertAxis(base, fe);
  REXLOG_INFO("Options: the save's own volumes and Invert Axis ignored (user/settings.toml's kept)");
}

// -----------------------------------------------------------------------------
// Front end saveable, slot 2: saving (r3 = front end + 4, r4 = its part of
// the save block). 360: block +0 / +4 / +8 = Music / Dialogue / SFX volume
// (floats), +12 = flags (bits 0-3 Invert Axis per controller slot, bit 4 the
// save handler's "device chosen"), then the progress. PC: the settings are
// NOT saved: the volumes are written as 1.0 and the Invert Axis bits as off,
// the game's own New Game values (= "no setting"). The bytes stay: the block
// is a fixed-size image read at fixed positions, so cutting them would shift
// everything after them and break every existing save (and the 360 / Xenia
// format). Bit 4 isn't a setting and stays as the game wrote it.
// -----------------------------------------------------------------------------
extern "C" REX_FUNC(sub_82262410) {
  const uint32_t block = ctx.r4.u32;
  __imp__sub_82262410(ctx, base);
  constexpr uint32_t kOne = 0x3F800000;  // 1.0f
  global_options::Store32(base, block + 0, kOne);
  global_options::Store32(base, block + 4, kOne);
  global_options::Store32(base, block + 8, kOne);
  global_options::Store32(base, block + 12, global_options::Load32(base, block + 12) & ~0xFu);
}

// THE VICTORY MUSIC (above): the two updates of a streamed sound (r3 = the event,
// r4 = its track), and the volume they set (sub_8232FEA8: r3 = the track's voice
// at +0x34, f1).
#define VICTORY_UPDATE(address)                                                                     \
  extern "C" REX_FUNC(__imp__sub_##address);                                                        \
  extern "C" REX_FUNC(sub_##address) {                                                              \
    const uint32_t before = global_options::t_victory_track;                                        \
    global_options::t_victory_track = global_options::IsVictoryMusic(base, ctx.r3.u32) ? ctx.r4.u32 : 0; \
    __imp__sub_##address(ctx, base);                                                                \
    global_options::t_victory_track = before;                                                       \
  }
VICTORY_UPDATE(82349020)
VICTORY_UPDATE(823490E0)
#undef VICTORY_UPDATE
extern "C" REX_FUNC(__imp__sub_8232FEA8);
extern "C" REX_FUNC(sub_8232FEA8) {
  if (const uint32_t track = global_options::t_victory_track; track && ctx.r3.u32 == track + 0x34) {
    ctx.f1.f64 = global_options::VictoryVolume(base, ctx.f1.f64);
  }
  __imp__sub_8232FEA8(ctx, base);
}
