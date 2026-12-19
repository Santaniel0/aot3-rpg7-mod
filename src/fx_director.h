#pragma once

// Worker-side FX director (Agent B). Consumes the game-thread events from fx_events.h through a
// lock-free queue and drives sound, camera recoil/shake, screen flash and the kill-cam.
// Everything here except FxEvents_EmitReload runs on the mod worker thread only.

#include <windows.h>

namespace rpg7 {

// Extra emitter (game thread or any thread, non-blocking): a reload animation started.
void FxEvents_EmitReload();

// Creates the wake event; call once before the worker loop.
void FxDirector_Init();
// Auto-reset event signalled whenever an Emit* call queued something (wait on it with the stop event).
HANDLE FxDirector_WakeEvent();

// The mod accepted a fire request (click / key / pad) at `now`. Opens a "shot": the launch FX play on
// the first real launch signal, or after [Audio] LaunchFallbackMs if no engine signal ever arrives.
void FxDirector_OnFireRequested(ULONGLONG now, const char* source);

// [test 5] Any thread: the shot just requested was refused by the game (action mode blocked / mod OFF).
// The director closes the open fire request without launch or detonation fallbacks.
void FxDirector_OnShotRefused(const char* why);

// F8 preview: launch FX now + a synthetic detonation at [Audio] DefaultBlastDistanceM.
void FxDirector_PreviewShot(ULONGLONG now);

// Drain queued events, apply legacy engine signals (poll-based hooks), run fallbacks/schedules.
void FxDirector_Tick(ULONGLONG now, bool legacyEngineLaunch, bool legacyUnlockFire, bool legacyDecap);

// Worker thread: true while any FX shot/flight/shake/preview/event is pending (keeps worker at ~120 Hz).
bool FxDirector_IsActive();

} // namespace rpg7
