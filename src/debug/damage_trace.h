// debug/damage_trace.h -- the "super Crash" trace's hitpoint-change hook (see damage_trace.cpp)
#pragma once
#include <cstdint>

struct PPCContext;

namespace damage_trace {
bool On();                  // --debug_damage_trace
float Health(uint32_t damageable);  // its hitpoints now
// After CDamageableBehaviour's hitpoint change sub_821349E0 ran: one log line.
// caller = the game's return address (who asked), before = hitpoints before.
void NoteHealthChange(uint32_t damageable, double change, uint32_t caller, float before);
// Runs the game's hit check sub_821347B8 (__imp__) with ctx as given, plus one
// log line when the trace is on.
void RunHitCheck(PPCContext& ctx, uint8_t* base);
}  // namespace damage_trace
