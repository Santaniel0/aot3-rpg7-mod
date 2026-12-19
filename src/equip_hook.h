#pragma once

#include <windows.h>
#include <cstdint>

namespace rpg7 {

enum class BazookaState : int {
    Stowed   = 0,
    Drawing  = 1,
    Equipped = 2,
    Aiming   = 3,
    Firing   = 4,
    Stowing  = 5
};

// Pending one-shot commands queued by the input worker thread and consumed strictly on AOT3's main game thread.
enum EquipCommandFlag : uint32_t {
    kEquipCmdNone     = 0,
    kEquipCmdDraw     = 1u << 0, // Play draw anim + attach persistent M2600 in-hand (+ optional hide blades)
    kEquipCmdStow     = 1u << 1, // Play stow anim + detach M2600 (+ restore blades)
    kEquipCmdFire     = 1u << 2, // Execute direct engine RPG-7V launch
    kEquipCmdEnterAim = 1u << 3, // Optional upper-body aim stance enter
    kEquipCmdExitAim  = 1u << 4, // Optional upper-body aim stance exit
    kEquipCmdHipRaise = 1u << 5, // Hip-fire shoulder raise (aim action 14000, no ADS zoom)
    kEquipCmdReaim    = 1u << 6  // Post-recoil re-queue of aim action 14000 while still aiming
};

// Engine hook callbacks wired by Agent 2's RE addresses (invoked strictly on AOT3 main game thread).
struct EquipEngineHooks {
    void (*onDraw)(void* playerActor, bool keepInHand, bool hideBlades) = nullptr;
    void (*onStow)(void* playerActor, bool restoreBlades) = nullptr;
    bool (*onFire)(void* playerActor) = nullptr; // Returns true if engine launch executed directly
    void (*onMaintainEquipped)(void* playerActor, BazookaState state, bool keepInHand, bool hideBlades) = nullptr;
    void (*onAimChanged)(void* playerActor, bool aiming) = nullptr;
    void (*onHipRaise)(void* playerActor) = nullptr;
    void (*onReaim)(void* playerActor) = nullptr;
};

// Installs equip/stow scaffolding & binds engine attach/detach/action hooks once Agent 2's RVAs are wired in.
bool InstallEquipHook(HMODULE hExe);

// Registers verified AOT3.exe main-thread engine callbacks (thread-safe, wait-free read on main thread).
void RegisterEquipEngineHooks(const EquipEngineHooks& hooks);

// Returns true once a direct main-thread engine fire callback has been bound.
bool HasDirectEngineFireHook();

// Called on 'J' press:
//   Stowed          -> Drawing -> Equipped (plays SfxId::Draw + requests draw anim & in-hand M2600 attach)
//   Equipped/Aiming -> Stowing -> Stowed   (plays SfxId::Stow + requests stow anim & detach)
//   Firing          -> ignored (fire sequence finishes before draw/stow is accepted)
void RequestToggleBazooka();

// Called continuously with Aim ('N') state: ONLY transitions Equipped <-> Aiming while bazooka is drawn!
void SetAimHeld(bool held);

// Called on Fire ('M' or LMB while aiming):
//   Returns false when Stowed / Drawing / Stowing (or on fire cooldown).
//   When Equipped / Aiming, queues a direct engine fire command for main-thread execution and returns true.
bool RequestFireBazooka();

// Immediately resets bazooka to Stowed (e.g. on F9 disable or battle exit).
void ForceStowBazooka(const char* reason);

// Lock-free state queries safe from any thread (worker, camera hook, overlay thread, main game thread).
BazookaState GetBazookaState();
bool IsBazookaDrawn();       // True in Equipped, Aiming, or Firing
bool IsBazookaAiming();      // True strictly in Aiming
bool IsBazookaScopeActive(); // True in Aiming, or scoped Firing until recoil settles (hip-fire never zooms)
// [Round 9/10] Any thread, lock-free: true while the movement keys must be held back from the game
// ([Input] FreezeMoveWhileAiming): Aiming or Firing on a ground stance (never in the air, even while
// 14000/14010 plays during an airborne aim or shot).
bool IsMoveLockWanted();
// [Round 10 review] Ground Aiming/Firing (not entered in the air, channel 0 on a ground stance), regardless of
// [Input] FreezeMoveWhileAiming. aim_lock.cpp uses it for AimZeroMoveInput / AimZeroVelocity.
bool IsGroundAimLockEligible();
// [Round 9/10] Stance of the player's action channel as computed at the start of this game frame:
// 1 = ground stance / RPG host, 0 = not a ground stance (ODM, jump, fall ...; gating armed), -1 = unknown
// (table not built, not armed for this actor, another actor, or bypassed on the game thread for an
// air-allowed aim/fire callback). keyOut = channel key.
int GetPlayerStance(void* playerActor, uint32_t* keyOut);
const char* BazookaStateToString(BazookaState state);

// Advances timed transitions (Drawing -> Equipped, Stowing -> Stowed, Firing -> Equipped/Aiming)
// and resets cleanly if the player exits battle or starts a fresh mission.
void TickEquipState(uint64_t nowMs);

// Consumes pending EquipCommandFlag bitmask atomically (for custom main-thread hook consumers).
uint32_t ConsumePendingEquipCommands();

// Called every battle frame on AOT3's main game thread with the LOCAL PLAYER actor (bridged from
// Hook_CanFireThunderSpear, filtered to the two per-frame HUD call sites; see equip_engine.h).
// Consumes queued commands, runs the engine callbacks, and calls onMaintainEquipped in every state.
void OnEquipMainThreadTick(void* playerActor);

// Returns the most recent main-thread player actor pointer observed in battle (or nullptr).
void* GetLastKnownPlayerActor();

// 0..1 draw progress: 0 = Stowed, ramps up during Drawing ([Equip] DrawAnimDurationMs), 1 while
// Equipped/Aiming/Firing, ramps down during Stowing. Lock-free, any thread.
float GetBazookaDrawProgress();

// 0..1 aim-pose blend: ramps to 1 over [Equip] AimBlendInMs when Aiming (or Firing with aim held)
// starts, back to 0 over AimBlendOutMs when it ends. Continuous across interruptions. Any thread.
float GetBazookaAimBlend();

} // namespace rpg7
