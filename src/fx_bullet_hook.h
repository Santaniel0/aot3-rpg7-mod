#pragma once

#include <windows.h>

namespace rpg7 {

// Real launch / detonation events from the engine's own bullet code (Agent C).
//
//   * BulletSetTransform 0x1429A8E10 (17 stolen bytes): called by the action-unit spawner
//     0x142A9E7A0 right after a rocket is created. When the bullet def key is a TS/RPG parent rocket
//     (0xD428911E / 0x35D7BB9D / 0x6A7B5420 / 0x4CCEAA93) AND fx_launch has a queued player shot
//     waiting, the rocket is tracked and FxEvents_EmitLaunch(pos, dir) fires.
//   * BulletEnd 0x1429B4BF0 (14 stolen bytes): called by the bullet manager 0x1429A3BE0 when a bullet
//     dies (hit or lifetime); it spawns the blast children (BulletSub). For a tracked rocket this fires
//     FxEvents_EmitDetonation(pos, hitTitan) once, before the blast children spawn.
//
// Both run on the engine's game-update thread. Hooks fail closed: on any signature mismatch nothing
// is patched and the old timer/warhead paths keep working.
bool InstallFxBulletHooks(HMODULE hExe);

// True once a real rocket spawn was observed through the bullet hook this session. Agent B can use
// this to disable the Timer-Sync fallback FX (the real EmitDetonation path is active).
bool FxRealEventsActive();

// Last real detonation (world position, GetTickCount64 time, sequence number). False if none yet.
bool FxGetLastDetonation(float outPos[3], ULONGLONG* outMs, unsigned* outSeq);

// True when both bullet hooks are installed (real launch/detonation events exist; no timer fallbacks).
bool FxBulletHooksActive();

// Lock-free pre-check (no locks, no GetTickCount64): true when any tracked rocket is live or a
// recent detonation timestamp is still active.
bool FxHasLiveRocketOrRecentBlast();

// Round 8 gate for everything that may touch vanilla Thunder Spear hits: true only while one of OUR
// rockets (spawned for a LaunchRpgRocket request, i.e. tracked here) is in flight (<= 8 s, not yet
// detonated) or detonated less than `afterDetMs` ago. Any thread; ModEnabled()==false -> false.
bool FxOwnRocketBlastLive(ULONGLONG nowMs, ULONGLONG afterDetMs = 3000);

} // namespace rpg7
