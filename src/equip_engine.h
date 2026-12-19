#pragma once

#include <windows.h>
#include <cstdint>

namespace rpg7 {

// True only for the native weapon visibility pass on our local slot 0.
bool EquipEngineOwnsPart(void* model, const uint32_t* part, const void* caller);

// Engine-side RPG-7V hold / draw / aim / stow / fire integration (research/equip_hold_re.md).
//
// Resolves (fail-closed, AOB-verified) the AOT3.exe functions the native Thunder Spear action
// itself uses, and registers them as EquipEngineHooks callbacks:
//   AttachTS_Primary   0x1433F1D80  (despawn ODM blades 0..2, request M2600 in weapon slot 0)
//   RestoreBlades      0x1433F0C50  (despawn slot 0, respawn blades) - hooked: suppressed while drawn
//   TryFireThunderSpear 0x1433D7100 (CanFireThunderSpear + BattleArts[0x19] + ExecuteSpecialAction)
//   StartAction        0x142AA5C90  (queue an ActionData record by key on an action channel)
//   Status 0xB2 set/clear/test via the action-event handlers 26/27 (0x142AA94F0 / 0x142AA95B5)
//
// Idempotent; safe to call from InstallEquipHook and InstallUnlockHook. Returns true when at least
// the model attach path is available.
bool InstallEquipEngine(HMODULE hExe);

// True when `retAddr` is the return address of one of the two per-frame HUD call sites of
// CanFireThunderSpear (0x142BD8891 / 0x142C22901) that always pass the local player actor.
// When the call sites could not be verified, returns `fallback`.
bool IsPlayerHudTickCaller(const void* retAddr, bool fallback);

// Diagnostics for logs / other agents.
bool IsEquipEngineModelPathReady();
bool IsEquipEngineActionPathReady();

// Clears engine-side bookkeeping (attached actor, pending timers) without touching the engine.
// Used when the player actor changes (new battle, respawn) or the battle ends.
void ResetEquipEngineState(const char* reason);

// [OffSwitch] Any thread: the next stow executed on the game thread detaches the RPG and restores the
// blades in the same frame (no stow delay / motion). Pair with ForceStowBazooka().
void EquipEngineRequestImmediateDetach();

// MAIN GAME THREAD ONLY: cancels pending attach/detach/re-aim timers and detaches the RPG (restoring
// ODM blades) in the same frame if EquipEngineRequestImmediateDetach() was set or forceCleanup is true.
void EquipEngineFlushImmediateDetach(void* playerActor, bool forceCleanup);

// Reports a queued fire command that was dropped before reaching Cb_OnFire (e.g. mod switched OFF).
void EquipEngineNotifyDroppedFire(const char* why);

// [Round 9] Key of the action playing on channel `ch` of `actor` (*(*(actor+0x2D0) + 0x20 + ch*0x160)),
// 0 if unreadable. Fault-tolerant reads only; any thread.
uint32_t EquipEngineChannelKey(void* actor, int ch);

// [Round 9] Stance of an action key for the RPG's own ground actions (draw motion, aim, fire):
//   1 = ground stance (equip_data_patch ground table) or one of the RPG hosts (draw / aim / fire host),
//   0 = not a ground stance (ODM flight, jump, fall, hit, riding ...),
//  -1 = unknown (key 0 or ground table not built) -> callers keep the round-8 behaviour.
int EquipEngineStanceOfKey(uint32_t key);

// [Round 9] True if `key` is the aim host or the fire host (the RPG's own planted stances).
bool EquipEngineIsAimOrFireHost(uint32_t key);

// [Round 10] Fail-closed eligibility check BEFORE hiding ODM blades or entering Drawing.
// Inspects actor+0x36 (charId), actor+0x38 (costumeId), weapon manager (+0x318 / +0x1B3B),
// ActionCtrl (+0x2D0), action mode (+0x185C), ch0 current action key, and whether the RPG
// draw/aim/fire action keys exist in the current mode's action list. Logs one diagnostic line
// per draw attempt. Returns false (and sets *whyOut) when the draw must be refused; always
// returns false without touching memory while ModEnabled() is false. Thread-safe (SafeRead only).
bool EquipEngineCanDraw(void* actor, const char** whyOut = nullptr);

// [Round 10] One-shot poll for the state machine (equip_hook.cpp): returns true once when
// EquipEngine aborted a draw/attach or gave up after repeated weapon-slot drops (having already
// detached the RPG and restored ODM blades). Caller should transition back to Stowed.
// Always returns false while ModEnabled() is false. Thread-safe.
bool EquipEngineTakeAttachFailure();

} // namespace rpg7
