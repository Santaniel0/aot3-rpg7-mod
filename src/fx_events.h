#pragma once

// Gameplay FX event bus (contract between agents; main session owns this header).
//   Emitters (Agent C: fx_launch.cpp / decap_hook.cpp / decrypt-side hooks) call the Emit* functions
//   from the GAME thread the moment the engine really does the thing (not on timers).
//   Agent B implements them in fx_events.cpp (SFX, camera recoil/shake, screen flash, kill-cam).
// Positions are engine world coordinates (same space as actor transforms); pass nullptr if unknown.

namespace rpg7 {

// Rocket actually left the launcher (engine bullet spawned / warhead part hidden).
void FxEvents_EmitLaunch(const float* muzzlePos, const float* dir);

// Rocket actually detonated (engine bullet hit / blast spawned).
void FxEvents_EmitDetonation(const float* worldPos, bool hitTitan);

// A titan was killed (or decapitated) by an RPG blast. headPos may be nullptr.
void FxEvents_EmitTitanKill(const float* headPos, bool decapitated);

} // namespace rpg7
