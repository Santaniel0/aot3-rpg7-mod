#pragma once

#include <windows.h>
#include <cstdint>

namespace rpg7 {

// Launches a real RPG-7 rocket (native projectile -> flight -> detonation -> decap chain) from the
// player actor. MAIN GAME THREAD ONLY. Implemented in fx_launch.cpp (Agent C); called from
// equip_engine onFire (Agent A).
//
// How (see fx_launch.cpp header): the engine spawns the Thunder Spear rocket only from ActionData
// unit-spawn rows (d3[75] section 2: bullet 0xD428911E at action frame 8.0) of the native TS fire
// actions (special action 41 = motions 106xx). This function finds such an action in the player's
// CURRENT action-mode list and queues it on channel 0 through StartAction (0x142AA5C90), exactly
// like TryFireThunderSpear -> ExecuteSpecialAction would, but with full diagnostics.
//
// Returns true when a native TS fire action was queued (the engine then spawns the projectile a
// few frames later; FxLaunchPoll / the warhead tracker log whether it really launched).
// Returns false (and logs exactly why) when nothing could be queued; the caller may still try
// TryFireThunderSpear, which uses the same mechanism and will fail the same way.
bool LaunchRpgRocket(void* playerActor);

// [test 5] True when the last LaunchRpgRocket call refused because of the action mode (2 = grabbed/dead/
// cutscene/fall, or out of range). Game thread.
bool FxLaunchLastShotBlocked();

// [Round 9] True if `key` is one of the vanilla Thunder Spear fire actions LaunchRpgRocket may queue when the
// fire host 14010 is not available (special-41 / table path). Any thread (constant table).
bool FxLaunchIsTsFireKey(uint32_t key);

// Any thread: the queued shot will not launch (blocked, or the mod went OFF) -> drops the pending
// shot and tells the FX director to close the fire request without launch/detonation fallbacks.
void FxLaunchReportRefusedShot(const char* why);

// Any thread (called from ModStateListener): clears pending launch tracking on OFF and resets
// the one-shot OFF refusal log latch.
void FxLaunchOnModStateChanged(bool on);

// Optional, MAIN GAME THREAD, cheap: call once per frame (e.g. from onMaintain) with the player
// actor. Follows up the last queued shot: logs when channel 0 starts playing the fire action and
// reports "NO launch observed" if no warhead launch was seen within 2.5 s. Safe to never call.
void FxLaunchPoll(void* playerActor);

// Called by decap_hook when a single TS/RPG warhead part goes visible->hidden (engine launch).
// Thread-safe. Logs the launch against the last queued shot.
void FxLaunchOnWarheadHidden(int warheadIdx, ULONGLONG nowMs);

// Real-spawn detection (fx_bullet_hook.cpp, engine bullet SetTransform 0x1429A8E10). Thread-safe.
// Cheap lock-free check (no GetTickCount64): true only while a queued player shot is awaiting spawn.
bool FxLaunchHasPendingShot();
// True while a queued shot has not produced its rocket yet (within the 2.5 s timeout).
bool FxLaunchIsAwaitingRocket(ULONGLONG nowMs);
// Marks the pending shot as launched (exactly once) and logs the queue->spawn latency.
// Returns the shot number, or 0 if no shot was pending.
unsigned FxLaunchOnRocketSpawned(unsigned bulletKey, const float* pos, ULONGLONG nowMs);

} // namespace rpg7
