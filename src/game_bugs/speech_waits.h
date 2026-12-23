// =============================================================================
// game_bugs/speech_waits.h -- is Aku Aku giving a hint right now?
// =============================================================================
// See speech_waits.cpp. Used by gameplay/talk_skip.cpp: villagers can't be
// talked to while he speaks (a villager's line would cut his off).
// =============================================================================
#pragma once

#include <cstdint>

struct PPCContext;

namespace speech_waits {

// A hint line asked for by a level script is playing (or loading). Main thread.
bool HintSpeaking(PPCContext& ctx, uint8_t* base);

}  // namespace speech_waits
