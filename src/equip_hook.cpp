// =====================================================================================
// Fire sequence & reload cooldown timeline (RPG-7V state machine):
//
// 1. Reload cooldown (single gate in TryAcceptFireLocked / RequestFireBazooka):
//    - Starts at t = 0 when a shot is accepted; lasts [Equip] FireCooldownMs (default 3000 ms, 0 = off).
//    - Refused presses leave state/SFX/FX/camera untouched and log once per window:
//      `[Equip] Fire refused: reloading (N ms left)`.
//    - Reset on Mod OFF/ON and battle/actor change; preserved across Stow/Draw (no reload exploit).
//    - kEquipCmdFire dispatch is additionally gated by g_fireDispatchArmed so no path bypasses it.
//
// 2. Scoped fire (Aiming -> Firing -> Aiming / Equipped):
//    - t = 0:               kEquipCmdFire queued immediately (action 14010 / 0xAB7E0EC0, 48f; rocket @ f3 = 50 ms).
//    - t = 0 .. ~670 ms:    State stays Firing with scope/ADS steady (g_firingScoped=true); draw/stow ignored;
//                           aim release is remembered in g_aimDesired and applied after recoil settles.
//    - t = ~670 ms (f40):   Recoil settled -> if aim held: Firing -> Aiming + immediate kEquipCmdReaim (14000);
//                           else: Firing -> Equipped + kEquipCmdExitAim (scope/ADS exits).
//
// 3. Hip-fire (Equipped -> Firing [HipRaising -> Recoil] -> Equipped / Aiming):
//    - t = 0:               kEquipCmdHipRaise queued (aim action 14000 / 0x7C509706); g_firingScoped=false
//                           (no camera zoom / no PGO-7V scope).
//    - t = AimBlendInMs:    (220 ms default) HipRaising -> Recoil, kEquipCmdFire queued (action 14010).
//    - t = +670 ms after    Recoil settled -> Firing -> Equipped (or Aiming + kEquipCmdReaim if aim was held).
//          fire queued:
// =====================================================================================

#include "equip_hook.h"
#include "action_trace.h"
#include "ads_overlay.h"
#include "camera_hook.h"
#include "equip_engine.h"
#include "fx_launch.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"
#include "sfx_player.h"
#include "unlock_hook.h"

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace rpg7 {

namespace {

constexpr uint64_t kToggleDebounceMs   = 120;
constexpr uint64_t kFireRecoilSettleMs = 670; // Action 14010 frame 40/48 @ 60 fps (~0.667 s): back in aim pose
constexpr uint64_t kAimHostGraceMs     = 200; // [Round 10] grace window for StartAction(14000) to take ch0 in the air

constexpr uint32_t kAllAimCmdFlags =
    kEquipCmdEnterAim | kEquipCmdExitAim | kEquipCmdHipRaise | kEquipCmdReaim;

enum class FirePhase : uint8_t {
    None = 0,
    HipRaising, // Hip-fire: aim action 14000 queued, waiting cfg.aimBlendInMs before queuing kEquipCmdFire
    Recoil      // Fire action 14010 queued, waiting kFireRecoilSettleMs for recoil to settle
};

CRITICAL_SECTION& GetEquipLock() {
    static CRITICAL_SECTION cs;
    static LONG initState = 0;
    if (InterlockedCompareExchange(&initState, 1, 0) == 0) {
        InitializeCriticalSection(&cs);
        InterlockedExchange(&initState, 2);
    } else {
        while (InterlockedCompareExchange(&initState, 2, 2) != 2) {
            Sleep(0);
        }
    }
    return cs;
}

// Lock-free mirrored state read by render / camera / overlay / main threads
std::atomic<int>      g_state{static_cast<int>(BazookaState::Stowed)};
std::atomic<bool>     g_aimDesired{false};
std::atomic<bool>     g_firingScoped{false};    // True only while Firing was entered from Aiming (no zoom on hip-fire)
std::atomic<bool>     g_fireDispatchArmed{false}; // Single-use token armed strictly by TryAcceptFireLocked
std::atomic<uint32_t> g_pendingCmds{kEquipCmdNone};
std::atomic<void*>    g_lastPlayerActor{nullptr};
std::atomic<uint64_t> g_stateStartMirror{0};   // copy of g_stateStartMs for lock-free progress queries
std::atomic<uint64_t> g_aimChangeMs{0};        // last Equipped<->Aiming change (GetBazookaAimBlend)
std::atomic<float>    g_aimBlendAtChange{0.0f};
std::atomic<bool>     g_aimTarget{false};
// [Round 9/10] Stance of the player's action channel, refreshed every game frame by OnEquipMainThreadTick:
// 1 = ground stance / RPG host, 0 = not a ground stance (ODM flight, jump, fall, hit ...), -1 = unknown
// (key unreadable, ground table not built, or not armed for this actor).
std::atomic<int>      g_stance{-1};
std::atomic<uint32_t> g_stanceKey{0};
// Gating is armed per player actor only after one ground-stance key was seen on its channel: a character whose
// ActionData is not M0000's (keys not in the table) never arms and keeps the round-8 behaviour.
std::atomic<bool>     g_stanceArmed{false};
// [Round 10] Lock-free airborne-entry flags so IsMoveLockWanted() stays false in the air even while our own
// 14000/14010 host (which EquipEngineStanceOfKey maps to 1) is playing on channel 0.
std::atomic<bool>     g_aimEnteredInAir{false};
std::atomic<bool>     g_fireEnteredInAir{false};

// Protected by GetEquipLock()
uint64_t  g_stateStartMs         = 0;
uint64_t  g_lastFireMs           = 0;
bool      g_cooldownRefusalLogged = false;
FirePhase g_firePhase            = FirePhase::None;
uint64_t  g_firePhaseStartMs     = 0;
bool      g_wasInBattle          = false;
uint32_t  g_lastBattleGen        = 0;
bool      g_hookInitialized      = false;
bool      g_airAimWaitLogged     = false; // [Round 9] one log line per airborne aim-hold episode (AirAim=0)
bool      g_airFireRefusalLogged = false; // [Round 9] one log line per airborne episode with fire presses (AirFire=0)
// [Round 10] Air aim / ODM takeover tracking + one-line-per-air-episode logging latches.
bool      g_aimHostSeen          = false; // true once ch0 played cfg.aimActionKey during current Aiming
bool      g_expectAimHost        = false; // true while current Aiming expects cfg.aimActionKey to take ch0
uint64_t  g_aimCmdDispatchedMs   = 0;     // tick when kEquipCmdEnterAim / kEquipCmdReaim dispatched (0 = pending)
uint32_t  g_aimEntryAirKey       = 0;     // ch0 key when air aim entered / dispatched
bool      g_aimCanceledByOdm     = false; // wire won: stay Equipped until Mouse4 released or player lands
bool      g_fireHostSeen         = false; // true once ch0 played 14000/14010/TS fire during current Firing
bool      g_airAimLogged         = false; // one `[Equip] air aim start` per air episode
bool      g_airFireLogged        = false; // one `[Equip] air fire dispatched` per air episode
std::atomic<bool> g_modListenerAdded{false};

// Main-game-thread-only helpers
bool g_wasAirborne = false; // tracks real air <-> ground transitions (ignores RPG hosts 14000/14010/14030)
// [Round 10 review] Main thread only. After an aim exit dispatched while airborne, our own AimExitActionKey (idle
// 0x3E8) sits on channel 0 for a frame or two before the engine switches to the fall action. Until this time it
// is not taken as "back on the ground" (otherwise a quick re-aim would count as a ground aim and lock movement
// mid-air).
uint64_t g_airExitGraceUntilMs = 0;
constexpr uint64_t kAirExitGraceMs = 300;
thread_local bool t_bypassStanceGate = false; // RAII bypass for GetPlayerStance during air-allowed aim/fire callbacks

struct StanceBypassGuard {
    bool prev;
    explicit StanceBypassGuard(bool enable) : prev(t_bypassStanceGate) {
        if (enable) t_bypassStanceGate = true;
    }
    ~StanceBypassGuard() { t_bypassStanceGate = prev; }
};

// Wait-free atomic engine hook function pointers (published by RegisterEquipEngineHooks)
using OnDrawFn     = void(*)(void*, bool, bool);
using OnStowFn     = void(*)(void*, bool);
using OnFireFn     = bool(*)(void*);
using OnMaintainFn = void(*)(void*, BazookaState, bool, bool);
using OnAimFn      = void(*)(void*, bool);
using OnActionFn   = void(*)(void*);

std::atomic<OnDrawFn>     g_fnOnDraw{nullptr};
std::atomic<OnStowFn>     g_fnOnStow{nullptr};
std::atomic<OnFireFn>     g_fnOnFire{nullptr};
std::atomic<OnMaintainFn> g_fnOnMaintain{nullptr};
std::atomic<OnAimFn>      g_fnOnAimChanged{nullptr};
std::atomic<OnActionFn>   g_fnOnHipRaise{nullptr};
std::atomic<OnActionFn>   g_fnOnReaim{nullptr};

inline void QueueCommand(uint32_t addFlags, uint32_t clearFlags = 0) {
    uint32_t cur = g_pendingCmds.load(std::memory_order_relaxed);
    for (;;) {
        const uint32_t next = (cur & ~clearFlags) | addFlags;
        if (g_pendingCmds.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            break;
        }
    }
}

// [Round 9/10] True while channel 0 is known to be on a non-ground stance (ODM flight, jump, fall, hit ...).
inline bool AirborneNow() {
    return g_stance.load(std::memory_order_acquire) == 0;
}

float ComputeAimBlend(uint64_t now) {
    const auto& cfg = GetConfig();
    const uint64_t t0 = g_aimChangeMs.load(std::memory_order_acquire);
    const float v0 = g_aimBlendAtChange.load(std::memory_order_acquire);
    const bool target = g_aimTarget.load(std::memory_order_acquire);
    const float dt = static_cast<float>(now >= t0 ? now - t0 : 0);
    if (target) {
        if (cfg.aimBlendInMs <= 0) return 1.0f;
        return std::clamp(v0 + dt / static_cast<float>(cfg.aimBlendInMs), 0.0f, 1.0f);
    }
    if (cfg.aimBlendOutMs <= 0) return 0.0f;
    return std::clamp(v0 - dt / static_cast<float>(cfg.aimBlendOutMs), 0.0f, 1.0f);
}

// Re-evaluates whether the aim pose should be blending in or out (GetBazookaAimBlend()).
void RefreshAimBlendTarget() {
    const BazookaState rawSt = static_cast<BazookaState>(g_state.load(std::memory_order_acquire));
    const bool target = ModEnabled() &&
                        ((rawSt == BazookaState::Aiming) ||
                         (rawSt == BazookaState::Firing && g_firingScoped.load(std::memory_order_acquire)));
    if (g_aimTarget.load(std::memory_order_acquire) == target) return;
    EnterCriticalSection(&GetEquipLock());
    if (g_aimTarget.load(std::memory_order_acquire) != target) {
        const uint64_t now = GetTickCount64();
        g_aimBlendAtChange.store(ComputeAimBlend(now), std::memory_order_release);
        g_aimChangeMs.store(now, std::memory_order_release);
        g_aimTarget.store(target, std::memory_order_release);
    }
    LeaveCriticalSection(&GetEquipLock());
}

void ResetAimBlendImmediateLocked(uint64_t now) {
    g_aimTarget.store(false, std::memory_order_release);
    g_aimBlendAtChange.store(0.0f, std::memory_order_release);
    g_aimChangeMs.store(now, std::memory_order_release);
}

void ResetAimTrackingLocked() {
    g_aimEnteredInAir.store(false, std::memory_order_release);
    g_aimHostSeen = false;
    g_expectAimHost = false;
    g_aimCmdDispatchedMs = 0;
    g_aimEntryAirKey = 0;
}

void ResetAirEpisodeLogsLocked() {
    g_airAimWaitLogged = false;
    g_airFireRefusalLogged = false;
    g_airAimLogged = false;
    g_airFireLogged = false;
}

void EnterAimingLocked(uint64_t now, bool inAir, uint32_t airKey, uint32_t aimCmd, const ModConfig& cfg,
                       bool& outLogAirAim, uint32_t& outAirAimKey) {
    g_airAimWaitLogged = false;
    g_aimCanceledByOdm = false;
    g_aimEnteredInAir.store(inAir, std::memory_order_release);
    g_aimHostSeen = false;
    g_expectAimHost = (cfg.aimActionKey != 0) && (aimCmd != kEquipCmdReaim || cfg.reaimAfterFireMs > 0);
    g_aimCmdDispatchedMs = 0;
    g_aimEntryAirKey = inAir ? airKey : 0;
    g_state.store(static_cast<int>(BazookaState::Aiming), std::memory_order_release);
    g_stateStartMs = now;
    g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
    QueueCommand(aimCmd, (kAllAimCmdFlags & ~aimCmd) | kEquipCmdFire);
    if (inAir && !g_airAimLogged) {
        g_airAimLogged = true;
        outLogAirAim = true;
        outAirAimKey = airKey;
    }
}

// Clears fire sub-phase bookkeeping. Returns true if an accepted shot had not yet been dispatched.
bool ResetFireSequenceLocked() {
    const bool hadArmed = g_fireDispatchArmed.exchange(false, std::memory_order_acq_rel);
    g_firePhase = FirePhase::None;
    g_firePhaseStartMs = 0;
    g_firingScoped.store(false, std::memory_order_release);
    g_fireEnteredInAir.store(false, std::memory_order_release);
    g_fireHostSeen = false;
    return hadArmed;
}

void ResetCooldownLocked() {
    g_lastFireMs = 0;
    g_cooldownRefusalLogged = false;
}

// Single reload/cooldown + fire-sequence gate (caller holds GetEquipLock()).
bool TryAcceptFireLocked(uint64_t now, const ModConfig& cfg, BazookaState prevState,
                         uint64_t& outRefusedLeftMs, uint64_t& outHipRaiseMs, uint32_t& outAirKey) {
    outRefusedLeftMs = 0;
    outHipRaiseMs = 0;
    outAirKey = 0;
    if (prevState != BazookaState::Equipped &&
        prevState != BazookaState::Aiming &&
        prevState != BazookaState::Firing) {
        return false;
    }

    // [Round 9/10] AirFire=0 refuses airborne shots before the cooldown is consumed.
    const bool scoped = (prevState == BazookaState::Aiming);
    const bool airNow = AirborneNow();
    const bool inAir = airNow || (scoped && g_aimEnteredInAir.load(std::memory_order_acquire));
    if (prevState != BazookaState::Firing && !cfg.airFire && inAir) {
        if (!g_airFireRefusalLogged) {
            g_airFireRefusalLogged = true;
            outAirKey = g_stanceKey.load(std::memory_order_acquire);
            if (outAirKey == 0) outAirKey = 0xFFFFFFFFu;
        }
        return false;
    }

    const uint64_t cooldownMs = static_cast<uint64_t>(std::max(0, cfg.fireCooldownMs));
    if (cooldownMs > 0 && g_lastFireMs != 0) {
        const uint64_t sinceLast = (now >= g_lastFireMs) ? (now - g_lastFireMs) : 0;
        if (sinceLast < cooldownMs) {
            if (!g_cooldownRefusalLogged) {
                g_cooldownRefusalLogged = true;
                outRefusedLeftMs = cooldownMs - sinceLast;
            }
            return false;
        }
    }

    if (prevState == BazookaState::Firing) {
        return false;
    }

    const uint64_t raiseMs = (!scoped && cfg.aimActionKey != 0)
        ? static_cast<uint64_t>(std::max(0, cfg.aimBlendInMs))
        : 0;

    // [Round 10] When the direct engine fire callback is bound, consume the reload cooldown only when
    // OnEquipMainThreadTick actually dispatches the shot (a blocked/dropped shot never eats cooldown).
    if (g_fnOnFire.load(std::memory_order_acquire) == nullptr) {
        g_lastFireMs = now;
        g_cooldownRefusalLogged = false;
    }
    g_firingScoped.store(scoped, std::memory_order_release);
    g_fireEnteredInAir.store(inAir, std::memory_order_release);
    g_fireHostSeen = false;
    g_state.store(static_cast<int>(BazookaState::Firing), std::memory_order_release);
    g_stateStartMs = now;
    g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
    g_firePhaseStartMs = now;
    g_fireDispatchArmed.store(true, std::memory_order_release);

    if (raiseMs > 0) {
        g_firePhase = FirePhase::HipRaising;
        outHipRaiseMs = raiseMs;
        QueueCommand(kEquipCmdHipRaise, kAllAimCmdFlags | kEquipCmdFire);
    } else {
        g_firePhase = FirePhase::Recoil;
        QueueCommand(kEquipCmdFire, kAllAimCmdFlags);
    }
    return true;
}

// [Round 9/10] Game thread, once per frame. Refreshes g_stance from the player's action channel and drops
// Aiming -> Equipped WITHOUT queueing AimExit when:
//  - AirAim=0 and channel 0 is not a ground stance (round-9 wait-for-landing mode), or
//  - AirAim=1 and a NEW ODM / air action takes channel 0 over Aiming (the wire always wins).
void UpdateStanceAndSuspendAim(void* playerActor, uint64_t now) {
    const auto& cfg = GetConfig();
    const uint32_t key = EquipEngineChannelKey(playerActor, cfg.actionChannel);
    int stance = EquipEngineStanceOfKey(key);
    if (stance == 1 && !g_stanceArmed.exchange(true, std::memory_order_acq_rel)) {
        Log("[Equip] ground-stance gating armed for this player actor (first ground action 0x%08X on channel %d)",
            static_cast<unsigned>(key), cfg.actionChannel);
    }
    if (stance == 0 && !g_stanceArmed.load(std::memory_order_acquire)) stance = -1; // not armed yet
    if (stance == 1 && g_wasAirborne && cfg.aimExitActionKey != 0 && key == cfg.aimExitActionKey &&
        now < g_airExitGraceUntilMs) {
        stance = 0; // [Round 10 review] our own aim-exit idle in mid-air, not a landing
    }

    g_stanceKey.store(key, std::memory_order_release);
    g_stance.store(stance, std::memory_order_release);

    const bool isRpgHost = (key != 0) && (EquipEngineIsAimOrFireHost(key) || key == cfg.drawActionKey);
    const bool isGenuineGround = (stance == 1 && !isRpgHost);

    bool suspended = false;
    bool suspendedByOdm = false;
    BazookaState st = BazookaState::Stowed;

    EnterCriticalSection(&GetEquipLock());
    st = static_cast<BazookaState>(g_state.load(std::memory_order_acquire));
    if (isGenuineGround) {
        ResetAirEpisodeLogsLocked();
        g_aimCanceledByOdm = false;
        if (st == BazookaState::Aiming) {
            if (g_aimEnteredInAir.exchange(false, std::memory_order_acq_rel) &&
                g_aimEntryAirKey == 0x4CB && !g_expectAimHost && cfg.aimActionKey != 0) {
                g_expectAimHost = true;
                QueueCommand(kEquipCmdEnterAim, kEquipCmdReaim);
            }
        } else if (st == BazookaState::Firing) {
            g_fireEnteredInAir.store(false, std::memory_order_release);
        }
    } else if (stance == -1) {
        g_airFireRefusalLogged = false;
    }

    if (st == BazookaState::Aiming) {
        if (cfg.aimActionKey != 0 && key == cfg.aimActionKey) {
            g_aimHostSeen = true;
        }
        if (stance == 0) {
            if (!cfg.airAim) {
                g_state.store(static_cast<int>(BazookaState::Equipped), std::memory_order_release);
                g_stateStartMs = now;
                g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
                ResetAimTrackingLocked();
                QueueCommand(kEquipCmdNone, kAllAimCmdFlags); // no AimExit / idle forced over the flight action
                g_airAimWaitLogged = true;                    // this line already explains the wait
                suspended = true;
            } else {
                const bool inAirEntry = g_aimEnteredInAir.load(std::memory_order_acquire);
                const bool dispatchedPastGrace =
                    (g_aimCmdDispatchedMs != 0) &&
                    (now >= g_aimCmdDispatchedMs) &&
                    (now - g_aimCmdDispatchedMs >= kAimHostGraceMs);
                const bool newAirKey = (g_aimEntryAirKey != 0 && key != 0 && key != g_aimEntryAirKey);
                // 14000 can fall straight back to 0x4CB during flight (twice
                // within 20 ms in the solo log). Let the engine keep that motion
                // and keep the sight up. A new wire still owns channel 0.
                // [Round 12 review] Only after 14000 was actually dispatched: the stance update runs before the
                // command queue in the same tick, so a pending entry must not be "retained" (and logged) early.
                const bool airContinuation = inAirEntry && key == 0x4CB && g_aimCmdDispatchedMs != 0 &&
                    ((g_aimEntryAirKey == key && !g_aimHostSeen) || !dispatchedPastGrace);
                if (airContinuation && (g_expectAimHost || g_aimHostSeen)) {
                    g_aimEntryAirKey = key;
                    g_expectAimHost = false;
                    g_aimHostSeen = false;
                    Log("[Equip] air aim retained on 0x4CB (scope only, no action retry)");
                }
                const bool odmTookCh0 = !airContinuation &&
                    (g_aimHostSeen || !inAirEntry || (dispatchedPastGrace && (g_expectAimHost || newAirKey)));

                if (odmTookCh0) {
                    g_state.store(static_cast<int>(BazookaState::Equipped), std::memory_order_release);
                    g_stateStartMs = now;
                    g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
                    ResetAimTrackingLocked();
                    g_aimCanceledByOdm = true;
                    QueueCommand(kEquipCmdNone, kAllAimCmdFlags); // wire wins: no AimExit forced over ODM
                    suspended = true;
                    suspendedByOdm = true;
                }
            }
        }
    } else if (st == BazookaState::Firing) {
        if (key != 0 && (EquipEngineIsAimOrFireHost(key) || FxLaunchIsTsFireKey(key))) {
            g_fireHostSeen = true;
        } else if (stance == 0 && g_fireHostSeen &&
                   !(cfg.airAim && key == 0x4CB && g_fireEnteredInAir.load(std::memory_order_acquire))) {
            // ODM / air action took ch0 away from the fire host during recoil -> let the wire win on settle.
            g_aimCanceledByOdm = true;
        }
    }
    LeaveCriticalSection(&GetEquipLock());

    static uint32_t s_stanceLogs = 0;
    if (stance == 0 && !g_wasAirborne) {
        g_wasAirborne = true;
        if (st != BazookaState::Stowed && s_stanceLogs < 64u) {
            ++s_stanceLogs;
            Log("[Equip] RPG in hand (%s): channel %d left the ground stance (0x%08X; drawAnim=%s airAim=%d airFire=%d)",
                BazookaStateToString(st), cfg.actionChannel, static_cast<unsigned>(key),
                cfg.groundOnlyRpgActions ? "off" : "on", cfg.airAim ? 1 : 0, cfg.airFire ? 1 : 0);
        }
    } else if (isGenuineGround && g_wasAirborne) {
        g_wasAirborne = false;
        if (st != BazookaState::Stowed && s_stanceLogs < 64u) {
            ++s_stanceLogs;
            Log("[Equip] RPG in hand (%s): channel %d back on a ground stance (0x%08X)",
                BazookaStateToString(st), cfg.actionChannel, static_cast<unsigned>(key));
        }
    }

    if (suspended) {
        RefreshAimBlendTarget();
        if (suspendedByOdm) {
            Log("[Equip] Aim dropped by ODM/air action: channel %d plays 0x%08X -> Equipped (wire wins, no AimExit)",
                cfg.actionChannel, static_cast<unsigned>(key));
        } else {
            Log("[Equip] Aim suspended: channel %d plays 0x%08X (ODM / jump / fall) -> Equipped, no action queued; "
                "aim resumes on the ground while the aim key is held", cfg.actionChannel, static_cast<unsigned>(key));
        }
    }
}

void OnEquipModStateChanged(bool on) {
    const uint64_t now = GetTickCount64();
    if (!on) {
        BazookaState prevState = BazookaState::Stowed;
        uint32_t dropped = kEquipCmdNone;
        bool hadPendingFire = false;
        EnterCriticalSection(&GetEquipLock());
        prevState = static_cast<BazookaState>(g_state.load(std::memory_order_acquire));
        g_state.store(static_cast<int>(BazookaState::Stowed), std::memory_order_release);
        g_aimDesired.store(false, std::memory_order_release);
        ResetAimTrackingLocked();
        g_aimCanceledByOdm = false;
        ResetAirEpisodeLogsLocked();
        hadPendingFire = ResetFireSequenceLocked();
        ResetCooldownLocked();
        ResetAimBlendImmediateLocked(now);
        dropped = g_pendingCmds.exchange(kEquipCmdNone, std::memory_order_acq_rel);
        g_stateStartMs = now;
        g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
        LeaveCriticalSection(&GetEquipLock());

        EquipEngineRequestImmediateDetach();
        if ((dropped & kEquipCmdFire) || hadPendingFire) {
            EquipEngineNotifyDroppedFire("mod OFF");
        }
        ActionTrace_Mark("mod OFF", now);
        Log("[Equip] mod OFF -> Stowed (was %s), aim/cooldown/pending commands cleared",
            BazookaStateToString(prevState));
    } else {
        EnterCriticalSection(&GetEquipLock());
        g_state.store(static_cast<int>(BazookaState::Stowed), std::memory_order_release);
        g_aimDesired.store(false, std::memory_order_release);
        ResetAimTrackingLocked();
        g_aimCanceledByOdm = false;
        ResetAirEpisodeLogsLocked();
        ResetFireSequenceLocked();
        ResetCooldownLocked();
        ResetAimBlendImmediateLocked(now);
        g_pendingCmds.store(kEquipCmdNone, std::memory_order_release);
        g_stateStartMs = now;
        g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
        LeaveCriticalSection(&GetEquipLock());

        ActionTrace_Mark("mod ON", now);
        Log("[Equip] mod ON (starting from Stowed)");
    }
}

} // namespace

const char* BazookaStateToString(BazookaState state) {
    switch (state) {
        case BazookaState::Stowed:   return "Stowed";
        case BazookaState::Drawing:  return "Drawing";
        case BazookaState::Equipped: return "Equipped";
        case BazookaState::Aiming:   return "Aiming";
        case BazookaState::Firing:   return "Firing";
        case BazookaState::Stowing:  return "Stowing";
        default:                     return "Unknown";
    }
}

void RegisterEquipEngineHooks(const EquipEngineHooks& hooks) {
    g_fnOnDraw.store(hooks.onDraw, std::memory_order_release);
    g_fnOnStow.store(hooks.onStow, std::memory_order_release);
    g_fnOnFire.store(hooks.onFire, std::memory_order_release);
    g_fnOnMaintain.store(hooks.onMaintainEquipped, std::memory_order_release);
    g_fnOnAimChanged.store(hooks.onAimChanged, std::memory_order_release);
    g_fnOnHipRaise.store(hooks.onHipRaise, std::memory_order_release);
    g_fnOnReaim.store(hooks.onReaim, std::memory_order_release);

    Log("[EquipHook] Engine callbacks registered: onDraw=%d onStow=%d onFire=%d onMaintain=%d onAim=%d onHipRaise=%d onReaim=%d",
        hooks.onDraw ? 1 : 0,
        hooks.onStow ? 1 : 0,
        hooks.onFire ? 1 : 0,
        hooks.onMaintainEquipped ? 1 : 0,
        hooks.onAimChanged ? 1 : 0,
        hooks.onHipRaise ? 1 : 0,
        hooks.onReaim ? 1 : 0);
}

bool HasDirectEngineFireHook() {
    return g_fnOnFire.load(std::memory_order_acquire) != nullptr;
}

bool InstallEquipHook(HMODULE hExe) {
    (void)hExe;
    const auto& cfg = GetConfig();
    if (!cfg.enableEquipHook) {
        Log("[EquipHook] Disabled via EnableEquipHook=0");
        return true;
    }

    EnterCriticalSection(&GetEquipLock());
    g_state.store(static_cast<int>(BazookaState::Stowed), std::memory_order_release);
    g_aimDesired.store(false, std::memory_order_release);
    ResetAimTrackingLocked();
    g_aimCanceledByOdm = false;
    ResetAirEpisodeLogsLocked();
    ResetFireSequenceLocked();
    ResetCooldownLocked();
    g_pendingCmds.store(kEquipCmdNone, std::memory_order_release);
    g_stateStartMs = GetTickCount64();
    g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
    g_wasInBattle = IsBattleActive();
    g_lastBattleGen = GetBattleGeneration();
    g_hookInitialized = true;
    LeaveCriticalSection(&GetEquipLock());

    // Engine integration (research/equip_hold_re.md): AttachTS_Primary / RestoreBlades hook /
    // TryFireThunderSpear / StartAction, registered through RegisterEquipEngineHooks().
    // Fail-closed: anything unresolved is logged and only that feature is skipped.
    const bool engineOk = InstallEquipEngine(hExe);
    Log("[EquipHook] Engine model path=%d action path=%d direct fire=%d",
        engineOk ? 1 : 0, IsEquipEngineActionPathReady() ? 1 : 0, HasDirectEngineFireHook() ? 1 : 0);

    if (!g_modListenerAdded.exchange(true, std::memory_order_acq_rel)) {
        AddModStateListener(&OnEquipModStateChanged);
    }

    Log("[EquipHook] BazookaState controller active (DrawVK=%d AimVK=%d FireVK=%d DrawMs=%d StowMs=%d CooldownMs=%d "
        "KeepInHand=%d HideBlades=%d AirAim=%d AirFire=%d GroundOnlyDraw=%d)",
        cfg.vkDrawToggleKey, cfg.vkAltAimKey, cfg.vkFireKey,
        cfg.drawAnimDurationMs, cfg.stowAnimDurationMs, cfg.fireCooldownMs,
        cfg.keepBazookaInHand ? 1 : 0, cfg.hideBladesWhileEquipped ? 1 : 0,
        cfg.airAim ? 1 : 0, cfg.airFire ? 1 : 0, cfg.groundOnlyRpgActions ? 1 : 0);
    return true;
}

void RequestToggleBazooka() {
    const auto& cfg = GetConfig();
    if (!ModEnabled() || !cfg.enableEquipHook) return;

    const uint64_t now = GetTickCount64();

    // [Round 10] Refuse the draw BEFORE entering Drawing / hiding blades when this actor or action mode cannot
    // hold the RPG (hub mode 2, a character without the RPG action keys, unreadable weapon manager).
    // Outside the equip lock: EquipEngineCanDraw reads game memory and logs.
    {
        const BazookaState cur = static_cast<BazookaState>(g_state.load(std::memory_order_acquire));
        const uint64_t start = g_stateStartMirror.load(std::memory_order_acquire);
        const bool willDraw = (cur == BazookaState::Stowed) ||
                              (cur == BazookaState::Stowing && now >= start && (now - start) >= kToggleDebounceMs);
        if (willDraw) {  // EquipEngineCanDraw allows everything (but still logs) when ValidateActorBeforeDraw=0
            const char* why = nullptr;
            void* actor = g_lastPlayerActor.load(std::memory_order_acquire);
            if (!EquipEngineCanDraw(actor, &why)) {
                Log("[Equip] Toggle DRAW refused (%s): state stays %s, blades untouched",
                    why ? why : "unsupported actor", BazookaStateToString(cur));
                return;
            }
        }
    }

    enum class Action { None, StartDraw, StartStow, IgnoredFiring };
    Action action = Action::None;
    BazookaState prevState = BazookaState::Stowed;

    EnterCriticalSection(&GetEquipLock());
    if (!ModEnabled()) {
        LeaveCriticalSection(&GetEquipLock());
        return;
    }
    prevState = static_cast<BazookaState>(g_state.load(std::memory_order_acquire));
    const uint64_t elapsed = (now >= g_stateStartMs) ? (now - g_stateStartMs) : 0;

    switch (prevState) {
        case BazookaState::Stowed:
            g_state.store(static_cast<int>(BazookaState::Drawing), std::memory_order_release);
            g_stateStartMs = now;
            g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
            g_aimDesired.store(false, std::memory_order_release);
            ResetAimTrackingLocked();
            g_aimCanceledByOdm = false;
            QueueCommand(kEquipCmdDraw, kEquipCmdStow | kEquipCmdFire | kAllAimCmdFlags);
            action = Action::StartDraw;
            break;

        case BazookaState::Stowing:
            if (elapsed >= kToggleDebounceMs) {
                g_state.store(static_cast<int>(BazookaState::Drawing), std::memory_order_release);
                g_stateStartMs = now;
                g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
                g_aimDesired.store(false, std::memory_order_release);
                ResetAimTrackingLocked();
                g_aimCanceledByOdm = false;
                QueueCommand(kEquipCmdDraw, kEquipCmdStow | kEquipCmdFire | kAllAimCmdFlags);
                action = Action::StartDraw;
            }
            break;

        case BazookaState::Drawing:
            if (elapsed >= kToggleDebounceMs) {
                g_state.store(static_cast<int>(BazookaState::Stowing), std::memory_order_release);
                g_stateStartMs = now;
                g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
                g_aimDesired.store(false, std::memory_order_release);
                ResetAimTrackingLocked();
                g_aimCanceledByOdm = false;
                QueueCommand(kEquipCmdStow, kEquipCmdDraw | kEquipCmdFire | kAllAimCmdFlags);
                action = Action::StartStow;
            }
            break;

        case BazookaState::Equipped:
        case BazookaState::Aiming: {
            const uint32_t extra = (prevState == BazookaState::Aiming) ? kEquipCmdExitAim : kEquipCmdNone;
            g_state.store(static_cast<int>(BazookaState::Stowing), std::memory_order_release);
            g_stateStartMs = now;
            g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
            g_aimDesired.store(false, std::memory_order_release);
            ResetAimTrackingLocked();
            g_aimCanceledByOdm = false;
            QueueCommand(kEquipCmdStow | extra,
                         kEquipCmdDraw | kEquipCmdFire | kEquipCmdEnterAim | kEquipCmdHipRaise | kEquipCmdReaim);
            action = Action::StartStow;
            break;
        }

        case BazookaState::Firing:
            // Do not accept draw/stow toggles during Firing (queue nothing).
            action = Action::IgnoredFiring;
            break;
    }
    LeaveCriticalSection(&GetEquipLock());

    if (!ModEnabled()) return;

    if (action == Action::StartDraw) {
        PlaySfx(SfxId::Draw, 0.95f);
        TriggerDrawStowMotion(true, static_cast<float>(cfg.drawAnimDurationMs) * 0.001f);
        Log("[Equip] Toggle DRAW: %s -> Drawing (%d ms, KeepInHand=%d, HideBlades=%d)",
            BazookaStateToString(prevState), cfg.drawAnimDurationMs,
            cfg.keepBazookaInHand ? 1 : 0, cfg.hideBladesWhileEquipped ? 1 : 0);
    } else if (action == Action::StartStow) {
        PlaySfx(SfxId::Stow, 0.95f);
        TriggerDrawStowMotion(false, static_cast<float>(cfg.stowAnimDurationMs) * 0.001f);
        if (cfg.showToasts) {
            ShowOverlayToast(L"РПГ-7В «АРГУМЕНТ-01» УБРАН", 1.15f);
        }
        Log("[Equip] Toggle STOW: %s -> Stowing (%d ms)",
            BazookaStateToString(prevState), cfg.stowAnimDurationMs);
    } else if (action == Action::IgnoredFiring) {
        Log("[Equip] Toggle STOW ignored while Firing");
    }
}

void SetAimHeld(bool held) {
    const auto& cfg = GetConfig();
    if (!ModEnabled() || !cfg.enableEquipHook) return;

    bool loggedEnter = false;
    bool loggedExit = false;
    bool logAirWait = false;
    bool logAirAim = false;
    uint32_t airWaitKey = 0;
    uint32_t airAimKey = 0;

    EnterCriticalSection(&GetEquipLock());
    if (!ModEnabled()) {
        LeaveCriticalSection(&GetEquipLock());
        return;
    }
    const BazookaState st = static_cast<BazookaState>(g_state.load(std::memory_order_acquire));

    if (st == BazookaState::Stowed || st == BazookaState::Stowing) {
        // Strictly ignore Aim while stowed or stowing!
        g_aimDesired.store(false, std::memory_order_release);
        g_aimCanceledByOdm = false;
        g_airAimWaitLogged = false;
    } else if (st == BazookaState::Drawing || st == BazookaState::Firing) {
        // Remember hold intent so Aiming engages/exits seamlessly as soon as Drawing/Firing finishes
        g_aimDesired.store(held, std::memory_order_release);
        if (!held) {
            g_aimCanceledByOdm = false;
            g_airAimWaitLogged = false;
        }
    } else if (st == BazookaState::Equipped) {
        g_aimDesired.store(held, std::memory_order_release);
        if (!held) {
            g_airAimWaitLogged = false;
            g_aimCanceledByOdm = false;
        } else if (g_aimCanceledByOdm) {
            // [Round 10] A new ODM action took ch0 while aiming: wire wins until Mouse4 is released or landing.
        } else {
            const bool airNow = AirborneNow();
            if (airNow && !cfg.airAim) {
                // [Round 9/10] AirAim=0: aim waits for the ground; engages on landing while the key is still held.
                if (!g_airAimWaitLogged) {
                    g_airAimWaitLogged = true;
                    airWaitKey = g_stanceKey.load(std::memory_order_acquire);
                    logAirWait = true;
                }
            } else {
                EnterAimingLocked(GetTickCount64(), airNow, g_stanceKey.load(std::memory_order_acquire),
                                  kEquipCmdEnterAim, cfg, logAirAim, airAimKey);
                loggedEnter = true;
            }
        }
    } else if (st == BazookaState::Aiming) {
        g_aimDesired.store(held, std::memory_order_release);
        if (!held) {
            g_airAimWaitLogged = false;
            g_aimCanceledByOdm = false;
            ResetAimTrackingLocked();
            g_state.store(static_cast<int>(BazookaState::Equipped), std::memory_order_release);
            g_stateStartMs = GetTickCount64();
            g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
            QueueCommand(kEquipCmdExitAim, kEquipCmdEnterAim | kEquipCmdHipRaise | kEquipCmdReaim);
            loggedExit = true;
        }
    }
    LeaveCriticalSection(&GetEquipLock());

    if (logAirWait) {
        Log("[Equip] Aim held while not on the ground (channel %d plays 0x%08X, AirAim=0) -> no aim pose over ODM / "
            "jump / fall; aim engages on landing if still held", cfg.actionChannel, static_cast<unsigned>(airWaitKey));
    }
    if (logAirAim) {
        Log("[Equip] air aim start ch0=0x%08X stance=air", static_cast<unsigned>(airAimKey));
    }
    if (loggedEnter) {
        Log("[Equip] Aim ENTER: Equipped -> Aiming (PGO-7V sight active)");
    } else if (loggedExit) {
        Log("[Equip] Aim EXIT: Aiming -> Equipped");
    }
}

bool RequestFireBazooka() {
    const auto& cfg = GetConfig();
    if (!ModEnabled() || !cfg.enableEquipHook) return false;

    const uint64_t now = GetTickCount64();
    bool accepted = false;
    uint64_t refusedLeftMs = 0;
    uint64_t hipRaiseMs = 0;
    uint32_t airKey = 0;
    BazookaState prevState = BazookaState::Stowed;

    EnterCriticalSection(&GetEquipLock());
    if (!ModEnabled()) {
        LeaveCriticalSection(&GetEquipLock());
        return false;
    }
    prevState = static_cast<BazookaState>(g_state.load(std::memory_order_acquire));
    accepted = TryAcceptFireLocked(now, cfg, prevState, refusedLeftMs, hipRaiseMs, airKey);
    LeaveCriticalSection(&GetEquipLock());

    if (airKey != 0) {
        Log("[Equip] Fire refused: not on the ground (channel %d plays 0x%08X: ODM / jump / fall); no cooldown used, "
            "further presses this time in the air are refused silently", cfg.actionChannel, static_cast<unsigned>(airKey));
    }

    if (accepted) {
        if (hipRaiseMs > 0) {
            Log("[Equip] Fire ACCEPTED: %s -> Firing (hip-fire: raise %llu ms -> fire)",
                BazookaStateToString(prevState), static_cast<unsigned long long>(hipRaiseMs));
        } else {
            Log("[Equip] Fire ACCEPTED: %s -> Firing (queued kEquipCmdFire)",
                BazookaStateToString(prevState));
        }
    } else if (refusedLeftMs > 0) {
        Log("[Equip] Fire refused: reloading (%llu ms left)",
            static_cast<unsigned long long>(refusedLeftMs));
    }
    return accepted;
}

void ForceStowBazooka(const char* reason) {
    bool changed = false;
    BazookaState prevState = BazookaState::Stowed;
    uint32_t dropped = kEquipCmdNone;
    bool hadPendingFire = false;
    const uint64_t now = GetTickCount64();

    EnterCriticalSection(&GetEquipLock());
    prevState = static_cast<BazookaState>(g_state.load(std::memory_order_acquire));
    g_aimDesired.store(false, std::memory_order_release);
    ResetAimTrackingLocked();
    g_aimCanceledByOdm = false;
    ResetAirEpisodeLogsLocked();
    if (prevState != BazookaState::Stowed) {
        g_state.store(static_cast<int>(BazookaState::Stowed), std::memory_order_release);
        g_stateStartMs = now;
        g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
        changed = true;
    }
    hadPendingFire = ResetFireSequenceLocked();
    ResetAimBlendImmediateLocked(now);
    dropped = g_pendingCmds.exchange(kEquipCmdNone, std::memory_order_acq_rel);
    LeaveCriticalSection(&GetEquipLock());

    EquipEngineRequestImmediateDetach();
    if ((dropped & kEquipCmdFire) || hadPendingFire) {
        EquipEngineNotifyDroppedFire(reason ? reason : "force-stow");
    }

    if (changed) {
        Log("[Equip] Force-reset %s -> Stowed (%s)",
            BazookaStateToString(prevState), reason ? reason : "unspecified");
    }
}

BazookaState GetBazookaState() {
    if (!ModEnabled()) return BazookaState::Stowed;
    return static_cast<BazookaState>(g_state.load(std::memory_order_acquire));
}

bool IsBazookaDrawn() {
    if (!ModEnabled()) return false;
    const BazookaState st = GetBazookaState();
    return st == BazookaState::Equipped || st == BazookaState::Aiming || st == BazookaState::Firing;
}

bool IsBazookaAiming() {
    if (!ModEnabled()) return false;
    return GetBazookaState() == BazookaState::Aiming;
}

bool IsBazookaScopeActive() {
    if (!ModEnabled()) return false;
    const BazookaState st = GetBazookaState();
    return st == BazookaState::Aiming ||
           (st == BazookaState::Firing && g_firingScoped.load(std::memory_order_acquire));
}

int GetPlayerStance(void* playerActor, uint32_t* keyOut) {
    if (keyOut) *keyOut = g_stanceKey.load(std::memory_order_acquire);
    // [Round 10] Main-thread bypass scoped around air-allowed aim/fire callbacks so equip_engine's
    // GroundStanceForAction permits 14000/14010 while still gating 14030 draw via GroundOnlyRpgActions.
    if (t_bypassStanceGate) return -1;
    if (!playerActor || playerActor != g_lastPlayerActor.load(std::memory_order_acquire)) return -1;
    return g_stance.load(std::memory_order_acquire);
}

bool IsMoveLockWanted() {
    return GetConfig().freezeMoveWhileAiming && IsGroundAimLockEligible();
}

// [Round 10 review] Ground Aiming/Firing, independent of FreezeMoveWhileAiming (also used by aim_lock.cpp).
bool IsGroundAimLockEligible() {
    const auto& cfg = GetConfig();
    if (!ModEnabled() || !cfg.enableEquipHook) return false;
    const BazookaState st = GetBazookaState();
    // [Round 10] FreezeMoveWhileAiming stays strictly ground-only, even while 14000/14010 plays in the air.
    if (st == BazookaState::Aiming) {
        if (g_aimEnteredInAir.load(std::memory_order_acquire)) return false;
    } else if (st == BazookaState::Firing) {
        if (g_fireEnteredInAir.load(std::memory_order_acquire)) return false;
    } else {
        return false;
    }
    return g_stance.load(std::memory_order_acquire) == 1; // unknown, ODM, jump and fall all fail closed
}

void TickEquipState(uint64_t nowMs) {
    const auto& cfg = GetConfig();
    if (!ModEnabled() || !cfg.enableEquipHook) {
        if (static_cast<BazookaState>(g_state.load(std::memory_order_acquire)) != BazookaState::Stowed) {
            ForceStowBazooka("ModDisabled");
        }
        return;
    }

    const bool inBattle = IsBattleActive();
    const uint32_t battleGen = GetBattleGeneration();

    bool resetOnBattleChange = false;
    const char* resetReason = nullptr;
    uint32_t droppedCmds = kEquipCmdNone;
    bool hadPendingFire = false;
    bool hipFireQueued = false;
    bool droppedUnfired = false;
    const char* droppedReason = "fire timeout";
    bool logAirAim = false;
    uint32_t airAimKey = 0;
    BazookaState transitionedFrom = BazookaState::Stowed;
    BazookaState transitionedTo = BazookaState::Stowed;

    EnterCriticalSection(&GetEquipLock());
    if (!ModEnabled()) {
        LeaveCriticalSection(&GetEquipLock());
        return;
    }
    if (!g_hookInitialized) {
        g_wasInBattle = inBattle;
        g_lastBattleGen = battleGen;
        g_hookInitialized = true;
    }

    // Reset cleanly if exiting battle or entering a brand-new battle mission
    bool battleChanged = false;
    if (g_wasInBattle && !inBattle) {
        battleChanged = true;
        resetOnBattleChange = (static_cast<BazookaState>(g_state.load(std::memory_order_acquire)) != BazookaState::Stowed);
        resetReason = "BattleExited";
        g_lastPlayerActor.store(nullptr, std::memory_order_relaxed);
    } else if (battleGen != g_lastBattleGen && battleGen != 0) {
        battleChanged = true;
        resetOnBattleChange = (static_cast<BazookaState>(g_state.load(std::memory_order_acquire)) != BazookaState::Stowed);
        resetReason = "NewBattleStarted";
    }
    g_wasInBattle = inBattle;
    g_lastBattleGen = battleGen;

    if (battleChanged) {
        ResetCooldownLocked();
    }

    if (resetOnBattleChange) {
        transitionedFrom = static_cast<BazookaState>(g_state.load(std::memory_order_acquire));
        g_state.store(static_cast<int>(BazookaState::Stowed), std::memory_order_release);
        g_aimDesired.store(false, std::memory_order_release);
        ResetAimTrackingLocked();
        g_aimCanceledByOdm = false;
        ResetAirEpisodeLogsLocked();
        hadPendingFire = ResetFireSequenceLocked();
        ResetAimBlendImmediateLocked(nowMs);
        droppedCmds = g_pendingCmds.exchange(kEquipCmdNone, std::memory_order_acq_rel);
        g_stateStartMs = nowMs;
        g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
        transitionedTo = BazookaState::Stowed;
    } else {
        const BazookaState st = static_cast<BazookaState>(g_state.load(std::memory_order_acquire));
        const uint64_t elapsed = (nowMs >= g_stateStartMs) ? (nowMs - g_stateStartMs) : 0;

        if (st == BazookaState::Drawing) {
            const uint64_t dur = static_cast<uint64_t>(std::max(50, cfg.drawAnimDurationMs));
            if (elapsed >= dur) {
                // [Round 9/10] Honor AirAim when draw completes in the air (and keep ODM cancel precedence).
                const bool airNow = AirborneNow();
                const bool aimNow = g_aimDesired.load(std::memory_order_acquire) &&
                                    !g_aimCanceledByOdm &&
                                    (!airNow || cfg.airAim);
                transitionedFrom = BazookaState::Drawing;
                transitionedTo = aimNow ? BazookaState::Aiming : BazookaState::Equipped;
                if (aimNow) {
                    EnterAimingLocked(nowMs, airNow, g_stanceKey.load(std::memory_order_acquire),
                                      kEquipCmdEnterAim, cfg, logAirAim, airAimKey);
                } else {
                    g_state.store(static_cast<int>(BazookaState::Equipped), std::memory_order_release);
                    g_stateStartMs = nowMs;
                    g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
                }
            }
        } else if (st == BazookaState::Stowing) {
            const uint64_t dur = static_cast<uint64_t>(std::max(50, cfg.stowAnimDurationMs));
            if (elapsed >= dur) {
                transitionedFrom = BazookaState::Stowing;
                transitionedTo = BazookaState::Stowed;
                g_state.store(static_cast<int>(BazookaState::Stowed), std::memory_order_release);
                g_aimDesired.store(false, std::memory_order_release);
                ResetAimTrackingLocked();
                g_aimCanceledByOdm = false;
                g_stateStartMs = nowMs;
                g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
            }
        } else if (st == BazookaState::Firing) {
            const uint64_t phaseElapsed = (nowMs >= g_firePhaseStartMs) ? (nowMs - g_firePhaseStartMs) : 0;
            if (g_firePhase == FirePhase::HipRaising) {
                const uint64_t raiseMs = (cfg.aimActionKey != 0)
                    ? static_cast<uint64_t>(std::max(0, cfg.aimBlendInMs))
                    : 0;
                if (phaseElapsed >= raiseMs) {
                    if (!cfg.airFire && AirborneNow()) {
                        // [Round 10] AirFire=0 and player left ground during hip-raise: abort without cooldown.
                        transitionedFrom = BazookaState::Firing;
                        transitionedTo = BazookaState::Equipped;
                        g_state.store(static_cast<int>(BazookaState::Equipped), std::memory_order_release);
                        droppedUnfired = ResetFireSequenceLocked();
                        droppedReason = "not on the ground";
                        ResetAimTrackingLocked();
                        g_stateStartMs = nowMs;
                        g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
                        QueueCommand(kEquipCmdNone, kAllAimCmdFlags | kEquipCmdFire);
                    } else {
                        g_firePhase = FirePhase::Recoil;
                        g_firePhaseStartMs = nowMs;
                        if (g_fireDispatchArmed.load(std::memory_order_acquire)) {
                            QueueCommand(kEquipCmdFire, kAllAimCmdFlags);
                            hipFireQueued = true;
                        }
                    }
                }
            } else if (phaseElapsed >= kFireRecoilSettleMs) {
                // [Round 9/10] Honor AirAim after recoil settles; never clobber an ODM swing started mid-recoil.
                const bool airNow = AirborneNow();
                const bool wasFireInAir = g_fireEnteredInAir.load(std::memory_order_acquire);
                const bool wasScoped = g_firingScoped.load(std::memory_order_acquire);
                const bool aimNow = g_aimDesired.load(std::memory_order_acquire) &&
                                    !g_aimCanceledByOdm &&
                                    (!airNow || cfg.airAim);
                transitionedFrom = BazookaState::Firing;
                transitionedTo = aimNow ? BazookaState::Aiming : BazookaState::Equipped;
                droppedUnfired = ResetFireSequenceLocked();
                if (aimNow) {
                    const uint32_t aimCmd = wasScoped ? kEquipCmdReaim : kEquipCmdEnterAim;
                    EnterAimingLocked(nowMs, airNow || wasFireInAir, g_stanceKey.load(std::memory_order_acquire),
                                      aimCmd, cfg, logAirAim, airAimKey);
                } else {
                    ResetAimTrackingLocked();
                    g_state.store(static_cast<int>(BazookaState::Equipped), std::memory_order_release);
                    g_stateStartMs = nowMs;
                    g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
                    if (g_aimCanceledByOdm) {
                        QueueCommand(kEquipCmdNone, kAllAimCmdFlags | kEquipCmdFire);
                    } else {
                        QueueCommand(kEquipCmdExitAim, kEquipCmdEnterAim | kEquipCmdReaim | kEquipCmdHipRaise | kEquipCmdFire);
                    }
                }
            }
        }
    }
    LeaveCriticalSection(&GetEquipLock());

    if (logAirAim) {
        Log("[Equip] air aim start ch0=0x%08X stance=air", static_cast<unsigned>(airAimKey));
    }
    if (resetOnBattleChange) {
        if ((droppedCmds & kEquipCmdFire) || hadPendingFire) {
            EquipEngineNotifyDroppedFire(resetReason ? resetReason : "BattleChange");
        }
        Log("[Equip] %s -> reset %s -> Stowed",
            resetReason ? resetReason : "BattleChange",
            BazookaStateToString(transitionedFrom));
    } else {
        if (hipFireQueued) {
            Log("[Equip] Hip-fire raise complete -> queued kEquipCmdFire");
        }
        if (droppedUnfired) {
            EquipEngineNotifyDroppedFire(droppedReason);
        }
        if (transitionedFrom != transitionedTo) {
            Log("[Equip] State transition: %s -> %s",
                BazookaStateToString(transitionedFrom),
                BazookaStateToString(transitionedTo));
        }
    }
}

uint32_t ConsumePendingEquipCommands() {
    uint32_t cmds = g_pendingCmds.exchange(kEquipCmdNone, std::memory_order_acq_rel);
    if (!ModEnabled()) {
        g_fireDispatchArmed.store(false, std::memory_order_release);
        return kEquipCmdNone;
    }
    if ((cmds & kEquipCmdFire) && !g_fireDispatchArmed.exchange(false, std::memory_order_acq_rel)) {
        cmds &= ~kEquipCmdFire;
    }
    return cmds;
}

void OnEquipMainThreadTick(void* playerActor) {
    if (!playerActor) return;

    // Re-entrancy guard: onFire -> TryFireThunderSpear -> CanFireThunderSpear hook -> here again.
    static thread_local int t_depth = 0;
    if (t_depth > 0) return;
    struct DepthGuard {
        DepthGuard() { ++t_depth; }
        ~DepthGuard() { --t_depth; }
    } guard;

    const auto& cfg = GetConfig();
    const uint64_t now = GetTickCount64();

    // New battle or a different player actor (respawn / character switch): the previous actor's
    // engine-side RPG bookkeeping is stale -> drop it without touching the old actor.
    static uint32_t s_lastGen = 0;
    const uint32_t gen = GetBattleGeneration();
    void* prevActor = g_lastPlayerActor.exchange(playerActor, std::memory_order_acq_rel);
    if (gen != s_lastGen || (prevActor && prevActor != playerActor)) {
        const bool genChanged = (gen != s_lastGen);
        s_lastGen = gen;
        const char* changeReason = genChanged ? "BattleGenerationChanged" : "PlayerActorChanged";
        ResetEquipEngineState(changeReason);
        g_stance.store(-1, std::memory_order_release);
        g_stanceKey.store(0, std::memory_order_release);
        g_stanceArmed.store(false, std::memory_order_release);
        g_wasAirborne = false;
        bool wasDrawn = false;
        uint32_t dropped = kEquipCmdNone;
        bool hadPendingFire = false;
        EnterCriticalSection(&GetEquipLock());
        ResetCooldownLocked();
        ResetAimTrackingLocked();
        g_aimCanceledByOdm = false;
        ResetAirEpisodeLogsLocked();
        if (static_cast<BazookaState>(g_state.load(std::memory_order_acquire)) != BazookaState::Stowed) {
            g_state.store(static_cast<int>(BazookaState::Stowed), std::memory_order_release);
            g_aimDesired.store(false, std::memory_order_release);
            ResetAimBlendImmediateLocked(now);
            dropped = g_pendingCmds.exchange(kEquipCmdNone, std::memory_order_acq_rel);
            g_stateStartMs = now;
            g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
            wasDrawn = true;
        }
        hadPendingFire = ResetFireSequenceLocked();
        LeaveCriticalSection(&GetEquipLock());
        if ((dropped & kEquipCmdFire) || hadPendingFire) {
            EquipEngineNotifyDroppedFire(changeReason);
        }
        if (wasDrawn) {
            Log("[Equip] Player actor/battle changed -> reset to Stowed");
        }
    }

    const bool modOn = ModEnabled() && cfg.enableEquipHook;

    // Flush any pending immediate detach / timer cancel from a mod-OFF or ForceStow transition
    // BEFORE dispatching new commands so an OFF->ON cycle cleans up the old weapon cleanly.
    EquipEngineFlushImmediateDetach(playerActor, !modOn);

    if (!modOn) {
        g_stance.store(-1, std::memory_order_release);
        g_stanceKey.store(0, std::memory_order_release);
        g_wasAirborne = false;
        if (static_cast<BazookaState>(g_state.load(std::memory_order_acquire)) != BazookaState::Stowed) {
            ForceStowBazooka("ModDisabled");
            EquipEngineFlushImmediateDetach(playerActor, true);
        }
        const uint32_t dropped = g_pendingCmds.exchange(kEquipCmdNone, std::memory_order_acq_rel);
        const bool hadArmed = g_fireDispatchArmed.exchange(false, std::memory_order_acq_rel);
        if ((dropped & kEquipCmdFire) || hadArmed) {
            EquipEngineNotifyDroppedFire("mod OFF");
        }
        RefreshAimBlendTarget();
        return;
    }

    // [Round 9/10] Stance of the action channel, once per game frame (read by the worker / input thread gates).
    UpdateStanceAndSuspendAim(playerActor, now);

    // Advance timed transitions at frame rate on the main thread as well (idempotent with the
    // 120 Hz worker), so Drawing -> Equipped and Firing transitions are exact even if the worker stalls.
    TickEquipState(now);
    RefreshAimBlendTarget();

    const uint32_t cmds = g_pendingCmds.exchange(kEquipCmdNone, std::memory_order_acq_rel);
    if (!ModEnabled()) {
        EquipEngineFlushImmediateDetach(playerActor, true);
        const bool hadArmed = g_fireDispatchArmed.exchange(false, std::memory_order_acq_rel);
        if ((cmds & kEquipCmdFire) || hadArmed) {
            EquipEngineNotifyDroppedFire("mod OFF");
        }
        return;
    }

    if (cmds & kEquipCmdStow) {
        if (auto fn = g_fnOnStow.load(std::memory_order_acquire)) {
            fn(playerActor, cfg.hideBladesWhileEquipped);
        }
    }
    if (cmds & kEquipCmdDraw) {
        // [Round 9/10] GroundOnlyRpgActions still gates the 14030 draw animation in the air (attach only).
        if (auto fn = g_fnOnDraw.load(std::memory_order_acquire)) {
            fn(playerActor, cfg.keepBazookaInHand, cfg.hideBladesWhileEquipped);
        }
    }
    if (cmds & kEquipCmdHipRaise) {
        StanceBypassGuard bypass(cfg.airFire);
        if (auto fn = g_fnOnHipRaise.load(std::memory_order_acquire)) {
            fn(playerActor);
        } else if (auto fnAim = g_fnOnAimChanged.load(std::memory_order_acquire)) {
            fnAim(playerActor, true);
        }
    } else if (cmds & kEquipCmdReaim) {
        {
            StanceBypassGuard bypass(cfg.airAim);
            if (auto fn = g_fnOnReaim.load(std::memory_order_acquire)) {
                fn(playerActor);
            } else if (auto fnAim = g_fnOnAimChanged.load(std::memory_order_acquire)) {
                fnAim(playerActor, true);
            }
        }
        EnterCriticalSection(&GetEquipLock());
        if (static_cast<BazookaState>(g_state.load(std::memory_order_acquire)) == BazookaState::Aiming) {
            g_aimCmdDispatchedMs = now;
            if (g_stance.load(std::memory_order_acquire) == 0) {
                g_aimEntryAirKey = g_stanceKey.load(std::memory_order_acquire);
            }
        }
        LeaveCriticalSection(&GetEquipLock());
    } else if (cmds & kEquipCmdEnterAim) {
        {
            StanceBypassGuard bypass(cfg.airAim);
            if (auto fn = g_fnOnAimChanged.load(std::memory_order_acquire)) {
                fn(playerActor, true);
            }
        }
        EnterCriticalSection(&GetEquipLock());
        if (static_cast<BazookaState>(g_state.load(std::memory_order_acquire)) == BazookaState::Aiming) {
            g_aimCmdDispatchedMs = now;
            if (g_stance.load(std::memory_order_acquire) == 0) {
                g_aimEntryAirKey = g_stanceKey.load(std::memory_order_acquire);
            }
        }
        LeaveCriticalSection(&GetEquipLock());
    } else if (cmds & kEquipCmdExitAim) {
        if (g_wasAirborne) g_airExitGraceUntilMs = now + kAirExitGraceMs; // [Round 10 review]
        if (auto fn = g_fnOnAimChanged.load(std::memory_order_acquire)) {
            fn(playerActor, false);
        }
    }
    if (cmds & kEquipCmdFire) {
        if (g_fireDispatchArmed.exchange(false, std::memory_order_acq_rel)) {
            const uint32_t curKey = g_stanceKey.load(std::memory_order_acquire);
            const bool airNow = (g_stance.load(std::memory_order_acquire) == 0);
            if (!cfg.airFire && airNow) {
                // [Round 10] AirFire=0 and player left ground before dispatch: refuse without consuming cooldown.
                EnterCriticalSection(&GetEquipLock());
                if (static_cast<BazookaState>(g_state.load(std::memory_order_acquire)) == BazookaState::Firing) {
                    g_state.store(static_cast<int>(BazookaState::Equipped), std::memory_order_release);
                    g_stateStartMs = now;
                    g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
                    ResetFireSequenceLocked();
                    ResetAimTrackingLocked();
                }
                LeaveCriticalSection(&GetEquipLock());
                EquipEngineNotifyDroppedFire("not on the ground");
                RefreshAimBlendTarget();
            } else if (auto fn = g_fnOnFire.load(std::memory_order_acquire)) {
                bool fnOk = false;
                {
                    StanceBypassGuard bypass(cfg.airFire);
                    fnOk = fn(playerActor);
                }
                const bool dispatched = fnOk && !FxLaunchLastShotBlocked();
                const uint64_t dispatchedMs = GetTickCount64();
                bool logAirFire = false;
                bool resetBlend = false;
                EnterCriticalSection(&GetEquipLock());
                const BazookaState curSt = static_cast<BazookaState>(g_state.load(std::memory_order_acquire));
                const bool fireInAir = airNow || g_fireEnteredInAir.load(std::memory_order_acquire);
                if (dispatched) {
                    g_lastFireMs = dispatchedMs;
                    g_cooldownRefusalLogged = false;
                    if (curSt == BazookaState::Firing && g_firePhase == FirePhase::Recoil) {
                        g_firePhaseStartMs = dispatchedMs;
                    }
                    if (fireInAir && !g_airFireLogged) {
                        g_airFireLogged = true;
                        logAirFire = true;
                    }
                } else if (curSt == BazookaState::Firing) {
                    // [Round 10] Shot was not dispatched (mode 2 / busy channel / callback false):
                    // leave fire cooldown untouched and exit Firing cleanly.
                    const bool wasScoped = g_firingScoped.load(std::memory_order_acquire);
                    const bool resumeAim = wasScoped &&
                                           g_aimDesired.load(std::memory_order_acquire) &&
                                           !g_aimCanceledByOdm &&
                                           (!airNow || cfg.airAim);
                    const BazookaState nextSt = resumeAim ? BazookaState::Aiming : BazookaState::Equipped;
                    g_state.store(static_cast<int>(nextSt), std::memory_order_release);
                    g_stateStartMs = dispatchedMs;
                    g_stateStartMirror.store(g_stateStartMs, std::memory_order_release);
                    ResetFireSequenceLocked();
                    if (resumeAim) {
                        g_aimEnteredInAir.store(fireInAir, std::memory_order_release);
                        g_aimHostSeen = (cfg.aimActionKey != 0 && curKey == cfg.aimActionKey);
                        g_expectAimHost = (cfg.aimActionKey != 0);
                        g_aimCmdDispatchedMs = dispatchedMs;
                        g_aimEntryAirKey = airNow ? curKey : 0;
                    } else {
                        ResetAimTrackingLocked();
                        // [Round 10 review] the hip-raise already put the 14000 aim pose on channel 0; without an
                        // aim exit it would loop there (AimStanceWindowPatch) while the state says Equipped.
                        if (g_aimCanceledByOdm) {
                            QueueCommand(kEquipCmdNone, kAllAimCmdFlags | kEquipCmdFire);
                        } else {
                            QueueCommand(kEquipCmdExitAim,
                                         kEquipCmdEnterAim | kEquipCmdReaim | kEquipCmdHipRaise | kEquipCmdFire);
                        }
                    }
                    resetBlend = true;
                }
                LeaveCriticalSection(&GetEquipLock());
                if (!fnOk) {
                    EquipEngineNotifyDroppedFire("engine fire callback returned false");
                }
                if (logAirFire) {
                    Log("[Equip] air fire dispatched ch0=0x%08X stance=air", static_cast<unsigned>(curKey));
                }
                if (resetBlend) {
                    RefreshAimBlendTarget();
                }
            }
        }
    }

    // Called in EVERY state: performs delayed attach (draw), delayed detach (stow), re-attach repair
    // while drawn, and launch polling.
    if (auto fn = g_fnOnMaintain.load(std::memory_order_acquire)) {
        fn(playerActor, GetBazookaState(), cfg.keepBazookaInHand, cfg.hideBladesWhileEquipped);
    }

    // [Round 10] EquipEngine aborted the attach or gave up after repeated weapon-slot drops (the blades are
    // already restored there) -> return the state machine cleanly to Stowed.
    if (EquipEngineTakeAttachFailure()) {
        const BazookaState prevSt = GetBazookaState();
        bool odmOwnsCh0 = false;
        EnterCriticalSection(&GetEquipLock());
        odmOwnsCh0 = g_aimCanceledByOdm;
        LeaveCriticalSection(&GetEquipLock());
        ForceStowBazooka("AttachFailed");
        EquipEngineFlushImmediateDetach(playerActor, false);
        // [Round 10 review] leave the looping 14000/14010 pose too (the callback only acts while channel 0 still
        // holds an RPG host and the actor is not in hub mode).
        if ((prevSt == BazookaState::Aiming || prevSt == BazookaState::Firing) &&
            !odmOwnsCh0) {
            if (auto fnAim = g_fnOnAimChanged.load(std::memory_order_acquire)) {
                fnAim(playerActor, false);
            }
        }
        RefreshAimBlendTarget();
    }
}

float GetBazookaDrawProgress() {
    if (!ModEnabled()) return 0.0f;
    const auto& cfg = GetConfig();
    const BazookaState st = GetBazookaState();
    const uint64_t now = GetTickCount64();
    const uint64_t start = g_stateStartMirror.load(std::memory_order_acquire);
    const float elapsed = static_cast<float>(now >= start ? now - start : 0);
    switch (st) {
        case BazookaState::Stowed:   return 0.0f;
        case BazookaState::Drawing:
            return std::clamp(elapsed / static_cast<float>(std::max(50, cfg.drawAnimDurationMs)), 0.0f, 1.0f);
        case BazookaState::Stowing:
            return 1.0f - std::clamp(elapsed / static_cast<float>(std::max(50, cfg.stowAnimDurationMs)), 0.0f, 1.0f);
        default:                     return 1.0f;
    }
}

float GetBazookaAimBlend() {
    if (!ModEnabled()) return 0.0f;
    RefreshAimBlendTarget();
    return ComputeAimBlend(GetTickCount64());
}

void* GetLastKnownPlayerActor() {
    return g_lastPlayerActor.load(std::memory_order_relaxed);
}

} // namespace rpg7
