#pragma once

// [Round 10] Game-thread engine locomotion lock during ground Aiming / Firing.
// Stops planar movement immediately from the first frame of Aiming/Firing (keyboard and gamepad)
// without touching vertical velocity or mouse turning, and logs one diagnostic line per episode.

#include <windows.h>

namespace rpg7 {

// Verifies the engine input-component and MoveCtrl velocity layout signatures once at startup.
// Fails closed with one log line on any mismatch. Idempotent.
bool InstallAimLock(HMODULE hExe);

// Game-thread per-frame tick called from frame_tick_hook.cpp right after OnEquipMainThreadTick.
// Almost zero cost when no lock is active; inert while the mod is OFF or layout verification failed.
void OnAimLockFrameTick(void* playerActor);

// Closes any open lock episode cleanly when the frame tick exits early (mod OFF, battle end, no actor).
// Game thread only; no-op when no episode is active.
void OnAimLockEnd(const char* reason);

} // namespace rpg7
