#pragma once

#include <windows.h>
#include <cstdint>

namespace rpg7 {

// Installs AOB-verified x64 inline hooks for Season 1 Always-Available RPG-7V
// («АРГУМЕНТ-01» / Thunder Spears) & True Infinite Rocket Stock, with ZERO
// persistent save-file mutation:
//
//   1. CheckFeatureUnlocked      (RVA 0x32EF3A0): unlocks feature 0x3E (62) in battle
//   2. IsItemUnlocked            (RVA 0x33A33F0): unlocks Item 5 at battle-start stock init
//   3. CanFireThunderSpear       (RVA 0x33D7450): runs every battle frame on the main game
//      thread, setting transient g_BattleManager flags (+0x7C2D0 bit 62 force-enable,
//      clearing +0x7C2C0 bit 62 force-disable, +0x18C960 bit 50 official infinite TS),
//      clearing transient battle disable bytes (+0x32976/+0x32977), and keeping live
//      Item 5 rocket stock (+0x3B5FA) primed to 8 (or 8 at battle start when InfiniteRpgAmmo=0).
//   4. ConsumePlayerItemStock    (RVA 0x33D9B30): detects every real RPG-7V launch (itemId=5)
//      for frame-exact recoil/SFX sync and suppresses stock consumption when InfiniteRpgAmmo=1.
//   5. BattleMgr_SetForceDisable (RVA 0x337BCB0): blocks Season 1 mission scripts from
//      force-disabling feature 0x3E during battle.
//
// Model loading proof (Gate 2): LoadCommonBattleModels (RVA 0x311F260) unconditionally
// preloads M2600_Thunder_Spears (assetId 0x019D) and M2610_Thunder_Spears_N (assetId 0x027E)
// on every battle including Season 1 Episode 1 with zero feature-flag gates.
bool InstallUnlockHook(HMODULE hExe);

// Returns true if ConsumePlayerItemStock(5, amount>0) detected a real engine RPG-7V launch
// since the last check (works even when InfiniteRpgAmmo=1 keeps visual warheads full).
bool ConsumeUnlockFireEvent(ULONGLONG* outTickMs = nullptr);

// Returns true while an AOT3 battle session is active (g_BattleManager != nullptr).
bool IsBattleActive();

// Address of the g_BattleManager pointer variable (0x143F675A0 unrelocated), resolved by InstallUnlockHook
// before it detours CheckFeatureUnlocked; 0 if the unlock hook did not resolve it.
uintptr_t BattleManagerGlobalAddr();

// Monotonically increasing counter incremented each time a new battle starts (0 before first battle).
uint32_t GetBattleGeneration();

// [Round 8b] Battle bookkeeping (battle generation, transient unlock state) for the TS-independent
// frame tick (frame_tick_hook.cpp); same work the CanFireThunderSpear hook does. MAIN GAME THREAD ONLY.
void UnlockHookFrameSync();

// Diagnostics: calls the ORIGINAL CanFireThunderSpear (no equip tick, no unlock sync).
// Returns 1/0, or -1 when the CanFire hook is not installed. MAIN GAME THREAD ONLY.
int CallOriginalCanFireThunderSpear(void* actor);

} // namespace rpg7
