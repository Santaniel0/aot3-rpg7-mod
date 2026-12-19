#include "fx_events.h"
#include "fx_director.h"
#include "fx_launch.h"

#include "ads_overlay.h"
#include "camera_hook.h"
#include "decap_hook.h"
#include "fx_bullet_hook.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"
#include "sfx_player.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

// Event-driven gameplay FX (Agent B).
//
//   game thread                         mod worker thread (~120 Hz, woken by g_wake)
//   FxEvents_Emit*  --(lock-free MPMC ring, SetEvent)-->  FxDirector_Tick -> SFX / camera / overlay
//
// The game thread never takes a lock, never logs, never touches audio: an Emit call is a bounded
// CAS loop plus SetEvent (drops the event and counts it if the 64-slot ring is ever full).

namespace rpg7 {

namespace {

enum class EvType : uint8_t { Launch = 1, Detonation, Kill, Reload };

struct FxEvent {
    EvType type = EvType::Launch;
    bool hasPos = false;
    bool hasDir = false;
    bool flag = false;  // hitTitan / decapitated
    float pos[3]{};
    float dir[3]{};
    ULONGLONG tickMs = 0;
    uint32_t offEpoch = 0;
};

// Vyukov bounded MPMC queue. Cell sequence numbers are stored relative to the cell index so that a
// zero-initialised static ring is already valid (no init-order dependency with the game thread).
constexpr size_t kRing = 64;
constexpr size_t kMask = kRing - 1;
struct Cell {
    std::atomic<size_t> seqRel{0};
    FxEvent ev;
};
Cell g_ring[kRing];
std::atomic<size_t> g_enq{0};
std::atomic<size_t> g_deq{0};
std::atomic<uint32_t> g_dropped{0};
std::atomic<HANDLE> g_wake{nullptr};
std::atomic<uint32_t> g_refusedShots{0}; // [test 5] game-thread "this shot will never launch" signals
std::atomic<uint32_t> g_offEpoch{0};

void OnModStateChanged(bool on) {
    if (!on) g_offEpoch.fetch_add(1, std::memory_order_acq_rel);
    FxLaunchOnModStateChanged(on);
    if (HANDLE h = g_wake.load(std::memory_order_acquire)) SetEvent(h);
}

bool Push(const FxEvent& ev) {
    size_t pos = g_enq.load(std::memory_order_relaxed);
    Cell* c = nullptr;
    for (int guard = 0; guard < 1024; ++guard) {
        c = &g_ring[pos & kMask];
        const size_t seq = c->seqRel.load(std::memory_order_acquire) + (pos & kMask);
        const intptr_t dif = static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos);
        if (dif == 0) {
            if (g_enq.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                c->ev = ev;
                c->seqRel.store(pos + 1 - (pos & kMask), std::memory_order_release);
                const HANDLE h = g_wake.load(std::memory_order_acquire);
                if (h) SetEvent(h);
                return true;
            }
        } else if (dif < 0) {
            break; // full
        } else {
            pos = g_enq.load(std::memory_order_relaxed);
        }
    }
    g_dropped.fetch_add(1, std::memory_order_relaxed);
    return false;
}

bool Pop(FxEvent& out) {
    size_t pos = g_deq.load(std::memory_order_relaxed);
    for (int guard = 0; guard < 1024; ++guard) {
        Cell* c = &g_ring[pos & kMask];
        const size_t seq = c->seqRel.load(std::memory_order_acquire) + (pos & kMask);
        const intptr_t dif = static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos + 1);
        if (dif == 0) {
            if (g_deq.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                out = c->ev;
                c->seqRel.store(pos + kRing - (pos & kMask), std::memory_order_release);
                return true;
            }
        } else if (dif < 0) {
            return false; // empty
        } else {
            pos = g_deq.load(std::memory_order_relaxed);
        }
    }
    return false;
}

bool CopyVec(const float* src, float* dst) {
    if (!src) return false;
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(src[i]) || std::fabs(src[i]) > 1.0e8f) return false;
        dst[i] = src[i];
    }
    return true;
}

// -------------------------------------------------------------------------------------------------
// Director state (worker thread only)
// -------------------------------------------------------------------------------------------------
struct Director {
    bool modOn = true;
    uint32_t handledOffEpoch = 0;

    bool shotOpen = false;
    ULONGLONG shotRequestMs = 0;
    const char* shotSource = "";

    ULONGLONG lastLaunchMs = 0;
    bool launchHasPos = false;
    float launchPos[3]{};

    // [test 5 fix] One fallback deadline per rocket in flight. A real detonation event retires the
    // earliest-deadline entry. Engine-observed launches wait RocketLifetimeSec + 1 s (stretched by our
    // own slow-mo) before any fallback; once real detonation events were seen this session, expiry only logs.
    struct InFlight {
        ULONGLONG launchMs = 0;
        ULONGLONG deadlineMs = 0;
        float stretchMs = 0.0f;
        bool engine = false;
    };
    static constexpr int kMaxInFlight = 8;
    InFlight inFlight[kMaxInFlight]{};
    int numInFlight = 0;
    ULONGLONG lastTickMs = 0;
    ULONGLONG lastBlastMs = 0;
    float lastBlastDistM = 60.0f;
    float lastSoundDelaySec = 0.0f;
    bool lastBlastHasPos = false;
    float lastBlastPos[3]{};

    ULONGLONG lastKillMs = 0;
    ULONGLONG lastReloadMs = 0;
    ULONGLONG lastEngineDetMs = 0;     // last real detonation of OUR rocket (FxEvents, worker clock)
    ULONGLONG lastIgnoredKillLogMs = 0;

    bool emitLaunchSeen = false;     // Agent C's real launch events are flowing -> legacy launch signals ignored
    bool emitDetonationSeen = false;
    ULONGLONG lastLegacyIgnoreLogMs = 0;

    float autoUnitsPerMeter = 100.0f; // engine units look like cm (blast radii 1500 = 15 m); refined from rocket speed
    bool unitsDetected = false;

    ULONGLONG previewDetAtMs = 0;

    struct PendingShake {
        ULONGLONG atMs;
        float intensity;
        bool hitstop;
    };
    PendingShake shakes[8]{};
    int numShakes = 0;
};
Director g_d;

enum class DetKind : uint8_t { Engine, ImpliedByKill, Preview, Fallback };

void ClearPendingFxState() {
    g_d.shotOpen = false;
    g_d.shotRequestMs = 0;
    g_d.numInFlight = 0;
    g_d.previewDetAtMs = 0;
    g_d.numShakes = 0;
    g_d.lastLaunchMs = 0;
    g_d.launchHasPos = false;
    g_d.lastBlastMs = 0;
    g_d.lastBlastHasPos = false;
    g_d.lastKillMs = 0;
    g_d.lastReloadMs = 0;
    g_d.lastEngineDetMs = 0;
}

void RetireEarliestInFlight(ULONGLONG* outLaunchMs = nullptr) {
    if (g_d.numInFlight <= 0) return;
    int best = 0;
    for (int i = 1; i < g_d.numInFlight; ++i) {
        if (g_d.inFlight[i].deadlineMs < g_d.inFlight[best].deadlineMs) best = i;
    }
    if (outLaunchMs) *outLaunchMs = g_d.inFlight[best].launchMs;
    for (int i = best + 1; i < g_d.numInFlight; ++i) g_d.inFlight[i - 1] = g_d.inFlight[i];
    --g_d.numInFlight;
}

long long EngineDetonationFallbackMs(const ModConfig& cfg) {
    const long long baseWait = std::max(0, cfg.detonationFallbackMs);
    const float lifeSec = std::max(0.0f, cfg.rocketLifetimeSec);
    const long long lifeWait = static_cast<long long>(std::ceil(lifeSec * 1000.0f)) + 1000;
    return std::max(baseWait, lifeWait);
}

float UnitsPerMeter() {
    const float u = GetConfig().worldUnitsPerMeter;
    return u > 0.0f ? u : g_d.autoUnitsPerMeter;
}

float DistanceUnits(const float* a, const float* b) {
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// Listener ~ the shooter (third-person camera is a few metres behind the muzzle).
float BlastDistanceM(ULONGLONG now, const float* pos, bool hasPos, const char** how, ULONGLONG refLaunchMs = 0) {
    const auto& cfg = GetConfig();
    if (!hasPos || !g_d.launchHasPos) {
        *how = "default";
        return cfg.defaultBlastDistanceM;
    }
    const float du = DistanceUnits(pos, g_d.launchPos);
    const ULONGLONG launchMs = refLaunchMs != 0 ? refLaunchMs : g_d.lastLaunchMs;
    if (cfg.worldUnitsPerMeter <= 0.0f && !g_d.unitsDetected && launchMs != 0 && now >= launchMs) {
        const float dt = static_cast<float>(now - launchMs) * 0.001f;
        if (dt >= 0.08f && du > 1.0f) {
            const float speed = du / dt; // engine units per second
            g_d.autoUnitsPerMeter = speed > 1500.0f ? 100.0f : 1.0f;
            g_d.unitsDetected = true;
            Log("[Fx] World units auto-detected: rocket covered %.0f units in %.2f s (%.0f u/s) -> %s",
                du, dt, speed, g_d.autoUnitsPerMeter > 1.0f ? "centimetres" : "metres");
        }
    }
    float d = du / UnitsPerMeter() + 2.0f;
    if (!std::isfinite(d) || d > 3000.0f) {
        *how = "implausible->default";
        return cfg.defaultBlastDistanceM;
    }
    *how = cfg.worldUnitsPerMeter > 0.0f ? "measured(ini units)" : "measured";
    return std::max(1.0f, d);
}

void DoLaunch(ULONGLONG now, const char* via, const float* pos, bool hasPos, bool engineLaunch,
              bool armDetFallback = true) {
    const auto& cfg = GetConfig();
    const long long waitMs = engineLaunch ? EngineDetonationFallbackMs(cfg) : std::max(0, cfg.detonationFallbackMs);
    if (g_d.lastLaunchMs != 0 && now - g_d.lastLaunchMs < 350) {
        bool upgraded = false;
        if (engineLaunch && armDetFallback && g_d.numInFlight > 0) {
            Director::InFlight& top = g_d.inFlight[g_d.numInFlight - 1];
            const ULONGLONG minDeadline = now + static_cast<ULONGLONG>(waitMs);
            if (!top.engine || top.deadlineMs < minDeadline) {
                top.engine = true;
                if (top.deadlineMs < minDeadline) top.deadlineMs = minDeadline;
                upgraded = true;
            }
            if (hasPos) {
                g_d.launchHasPos = true;
                std::copy(pos, pos + 3, g_d.launchPos);
                upgraded = true;
            }
        }
        Log("[Fx] LAUNCH via %s ignored (duplicate, %llu ms after previous%s)", via,
            static_cast<unsigned long long>(now - g_d.lastLaunchMs), upgraded ? "; in-flight upgraded" : "");
        return;
    }
    const long long sinceRequest = g_d.shotOpen ? static_cast<long long>(now - g_d.shotRequestMs) : -1;
    const char* reqSrc = g_d.shotOpen ? g_d.shotSource : "none";
    g_d.shotOpen = false;
    g_d.lastLaunchMs = now;
    g_d.launchHasPos = hasPos;
    if (hasPos) std::copy(pos, pos + 3, g_d.launchPos);
    if (armDetFallback) {
        if (g_d.numInFlight >= Director::kMaxInFlight) { // oldest first out (cannot happen with 320 ms fire cooldown + 6 s life)
            for (int i = 1; i < Director::kMaxInFlight; ++i) g_d.inFlight[i - 1] = g_d.inFlight[i];
            g_d.numInFlight = Director::kMaxInFlight - 1;
        }
        g_d.inFlight[g_d.numInFlight++] =
            Director::InFlight{now, now + static_cast<ULONGLONG>(waitMs), 0.0f, engineLaunch};
    }

    NotifyRpgLaunch(); // arms decap_hook's DecapRequiresRpgShot window at the real launch as well
    TriggerLaunchRecoil();
    SfxParams p;
    p.gain = cfg.launchVolume;
    PlaySfxEx(SfxId::Launch, p);
    if (sinceRequest >= 0) {
        Log("[Fx] LAUNCH via %s (+%lld ms after fire request from %s)%s", via, sinceRequest, reqSrc,
            hasPos ? "" : " [no muzzle pos]");
    } else {
        Log("[Fx] LAUNCH via %s (no mod fire request: native fire)%s", via, hasPos ? "" : " [no muzzle pos]");
    }
}

void ScheduleShake(ULONGLONG at, float intensity, bool hitstop) {
    if (g_d.numShakes >= 8) {
        TriggerExplosionShake(intensity, hitstop);
        return;
    }
    g_d.shakes[g_d.numShakes++] = Director::PendingShake{at, intensity, hitstop};
}

void DoDetonation(ULONGLONG now, const char* via, const float* pos, bool hasPos, bool hitTitan, DetKind kind) {
    const auto& cfg = GetConfig();
    ULONGLONG refLaunchMs = 0;
    switch (kind) {
        case DetKind::Engine:
            if (g_d.numInFlight > 0) {
                RetireEarliestInFlight(&refLaunchMs);
            } else if (g_d.lastBlastMs != 0 && now - g_d.lastBlastMs < 1500) {
                Log("[Fx] DETONATION via %s ignored (already handled %llu ms ago)", via,
                    static_cast<unsigned long long>(now - g_d.lastBlastMs));
                return;
            }
            break;
        case DetKind::Fallback:
            if (g_d.lastBlastMs != 0 && now - g_d.lastBlastMs < 250) {
                Log("[Fx] DETONATION via %s ignored (duplicate, %llu ms after previous)", via,
                    static_cast<unsigned long long>(now - g_d.lastBlastMs));
                return;
            }
            break;
        case DetKind::ImpliedByKill:
            if (g_d.lastBlastMs != 0 && now - g_d.lastBlastMs < 250) {
                Log("[Fx] DETONATION via %s ignored (duplicate, %llu ms after previous)", via,
                    static_cast<unsigned long long>(now - g_d.lastBlastMs));
                return;
            }
            RetireEarliestInFlight(&refLaunchMs);
            break;
        case DetKind::Preview:
            break;
    }

    g_d.lastBlastMs = now;
    if (kind == DetKind::Engine) g_d.lastEngineDetMs = now;
    const char* how = "";
    const float d = BlastDistanceM(now, pos, hasPos, &how, refLaunchMs);
    g_d.lastBlastDistM = d;
    g_d.lastBlastHasPos = hasPos;
    if (hasPos) std::copy(pos, pos + 3, g_d.lastBlastPos);

    const float delay = PlayExplosionSfx(d, 1.0f);
    g_d.lastSoundDelaySec = delay;

    // Light arrives now: flash immediately (close blasts only)
    const float close = std::clamp(1.0f - d / std::max(1.0f, cfg.flashRangeM), 0.0f, 1.0f);
    const float flash = std::pow(close, 1.3f);
    if (flash > 0.01f) {
        TriggerScreenFlash(flash);
        WakeAdsOverlay();
    }

    // Pressure wave arrives with the sound: shake then
    const float r = d / std::max(5.0f, cfg.shakeRangeM);
    const float shake = 1.0f / (1.0f + 2.0f * r * std::sqrt(r));
    const bool hitstop = hitTitan || shake > 0.6f;
    ScheduleShake(now + static_cast<ULONGLONG>(delay * 1000.0f), shake, hitstop);

    Log("[Fx] DETONATION via %s%s: %.0f m (%s) -> sound delay %d ms, shake %.2f%s, flash %.2f", via,
        hitTitan ? " [titan hit]" : "", d, how, static_cast<int>(delay * 1000.0f), shake, hitstop ? "+hitstop" : "",
        flash);
}

// Round 8: a kill gets mod FX (gore SFX + kill-cam) only right after a REAL detonation of OUR rocket.
// Test 7: two vanilla kills (no RPG drawn) produced "implied-by-kill" blasts + kill-cams. Never again:
// no implied detonation, no kill FX without our own blast in the last 2.5 s.
constexpr ULONGLONG kKillAfterOwnBlastMs = 2500;

void DoKill(ULONGLONG now, const char* via, const float* pos, bool hasPos, bool decap, bool allowImpliedBlast) {
    (void)allowImpliedBlast;
    const bool ownBlast = g_d.lastEngineDetMs != 0 && now >= g_d.lastEngineDetMs &&
                          now - g_d.lastEngineDetMs <= kKillAfterOwnBlastMs;
    if (!ownBlast) {
        if (now - g_d.lastIgnoredKillLogMs > 2000) {
            g_d.lastIgnoredKillLogMs = now;
            Log("[Fx] TITAN KILL via %s ignored (no detonation of our rocket in the last %llu ms: vanilla kill)",
                via, static_cast<unsigned long long>(kKillAfterOwnBlastMs));
        }
        return;
    }
    if (g_d.lastKillMs != 0 && now - g_d.lastKillMs < 600) {
        Log("[Fx] TITAN KILL via %s merged (%llu ms after previous kill)", via,
            static_cast<unsigned long long>(now - g_d.lastKillMs));
        return;
    }
    g_d.lastKillMs = now;
    float d = g_d.lastBlastDistM;
    if (hasPos) {
        const char* how = "";
        d = BlastDistanceM(now, pos, true, &how);
    }
    PlayTitanKillSfx(d, std::min(g_d.lastSoundDelaySec, 0.25f));
    const bool cam = TriggerKillCam();
    Log("[Fx] TITAN KILL via %s%s: gore+steam at %.0f m, kill-cam %s", via, decap ? " [decapitated]" : "", d,
        cam ? "ON" : "skipped (off/cooldown)");
}

void HandleLegacyLaunch(ULONGLONG now, const char* name) {
    if (g_d.emitLaunchSeen) {
        if (now - g_d.lastLegacyIgnoreLogMs > 2000) {
            Log("[Fx] legacy launch signal %s ignored (FxEvents launch events are authoritative)", name);
            g_d.lastLegacyIgnoreLogMs = now;
        }
        return;
    }
    if (g_d.shotOpen) {
        DoLaunch(now, name, nullptr, false, true);
    } else if (now - g_d.lastLegacyIgnoreLogMs > 2000) {
        // Round 8: no open mod fire request -> vanilla Thunder Spear (shared model / item): no FX.
        g_d.lastLegacyIgnoreLogMs = now;
        Log("[Fx] legacy launch signal %s ignored (no mod fire request open: vanilla Thunder Spear)", name);
    }
}

} // namespace

// -------------------------------------------------------------------------------------------------
// Emitters (any thread, non-blocking)
// -------------------------------------------------------------------------------------------------
void FxEvents_EmitLaunch(const float* muzzlePos, const float* dir) {
    if (!ModEnabled()) return;
    const uint32_t epoch = g_offEpoch.load(std::memory_order_acquire);
    if (!ModEnabled()) return;
    FxEvent ev;
    ev.type = EvType::Launch;
    ev.hasPos = CopyVec(muzzlePos, ev.pos);
    ev.hasDir = CopyVec(dir, ev.dir);
    ev.tickMs = GetTickCount64();
    ev.offEpoch = epoch;
    Push(ev);
}

void FxEvents_EmitDetonation(const float* worldPos, bool hitTitan) {
    if (!ModEnabled()) return;
    const uint32_t epoch = g_offEpoch.load(std::memory_order_acquire);
    if (!ModEnabled()) return;
    FxEvent ev;
    ev.type = EvType::Detonation;
    ev.hasPos = CopyVec(worldPos, ev.pos);
    ev.flag = hitTitan;
    ev.tickMs = GetTickCount64();
    ev.offEpoch = epoch;
    Push(ev);
}

void FxEvents_EmitTitanKill(const float* headPos, bool decapitated) {
    if (!ModEnabled()) return;
    const uint32_t epoch = g_offEpoch.load(std::memory_order_acquire);
    if (!ModEnabled()) return;
    FxEvent ev;
    ev.type = EvType::Kill;
    ev.hasPos = CopyVec(headPos, ev.pos);
    ev.flag = decapitated;
    ev.tickMs = GetTickCount64();
    ev.offEpoch = epoch;
    Push(ev);
}

void FxEvents_EmitReload() {
    if (!ModEnabled()) return;
    const uint32_t epoch = g_offEpoch.load(std::memory_order_acquire);
    if (!ModEnabled()) return;
    FxEvent ev;
    ev.type = EvType::Reload;
    ev.tickMs = GetTickCount64();
    ev.offEpoch = epoch;
    Push(ev);
}

// -------------------------------------------------------------------------------------------------
// Director (worker thread)
// -------------------------------------------------------------------------------------------------
void FxDirector_Init() {
    if (!g_wake.load(std::memory_order_acquire)) {
        g_wake.store(CreateEventW(nullptr, FALSE, FALSE, nullptr), std::memory_order_release);
    }
    static bool s_listenerAdded = false;
    if (!s_listenerAdded) {
        s_listenerAdded = true;
        AddModStateListener(&OnModStateChanged);
    }
    g_d.modOn = ModEnabled();
    g_d.handledOffEpoch = g_offEpoch.load(std::memory_order_acquire);
    g_d.lastBlastDistM = GetConfig().defaultBlastDistanceM;
    Log("[Fx] Event director ready (launch fallback %d ms, detonation fallback %d ms, default distance %.0f m, units %s)",
        GetConfig().launchFallbackMs, GetConfig().detonationFallbackMs, GetConfig().defaultBlastDistanceM,
        GetConfig().worldUnitsPerMeter > 0.0f ? "ini" : "auto");
}

HANDLE FxDirector_WakeEvent() { return g_wake.load(std::memory_order_acquire); }

void FxDirector_OnShotRefused(const char* why) {
    (void)why; // logged by the caller (game thread); the director logs when it closes the request
    if (!ModEnabled()) return;
    g_refusedShots.fetch_add(1, std::memory_order_acq_rel);
    if (HANDLE h = g_wake.load(std::memory_order_acquire)) SetEvent(h);
}

void FxDirector_OnFireRequested(ULONGLONG now, const char* source) {
    if (!ModEnabled()) return;
    NotifyRpgLaunch(); // keep the old behaviour: decap window opens at the trigger pull
    g_d.shotOpen = true;
    g_d.shotRequestMs = now;
    g_d.shotSource = source ? source : "?";
    Log("[Fx] Fire request (%s): waiting for the real launch event", g_d.shotSource);
}

void FxDirector_PreviewShot(ULONGLONG now) {
    if (!ModEnabled()) return;
    g_d.shotOpen = false;
    g_d.lastLaunchMs = 0;
    DoLaunch(now, "F8-Preview", nullptr, false, false, false);
    g_d.previewDetAtMs = now + 900;
}

void FxDirector_Tick(ULONGLONG now, bool legacyEngineLaunch, bool legacyUnlockFire, bool legacyDecap) {
    const auto& cfg = GetConfig();
    const bool modOn = ModEnabled();
    const uint32_t curOffEpoch = g_offEpoch.load(std::memory_order_acquire);

    if (!modOn || curOffEpoch != g_d.handledOffEpoch) {
        int droppedOff = 0;
        if (!modOn) {
            FxEvent ev;
            while (droppedOff < static_cast<int>(kRing * 2) && Pop(ev)) ++droppedOff;
        }
        g_dropped.exchange(0, std::memory_order_relaxed);
        g_refusedShots.exchange(0, std::memory_order_acq_rel);

        const int hadOpen = g_d.shotOpen ? 1 : 0;
        const int hadInFlight = g_d.numInFlight;
        const int hadShakes = g_d.numShakes;
        const bool hadPreview = g_d.previewDetAtMs != 0;
        ClearPendingFxState();

        if (g_d.modOn || curOffEpoch != g_d.handledOffEpoch) {
            Log("[Fx] mod OFF -> dropped %d queued, cleared %d open, %d in-flight, %d shakes%s",
                droppedOff, hadOpen, hadInFlight, hadShakes, hadPreview ? ", preview" : "");
        }
        g_d.handledOffEpoch = curOffEpoch;
        g_d.lastTickMs = now;
        g_d.modOn = false;
        if (!modOn) return;
    }

    if (!g_d.modOn) {
        g_d.modOn = true;
        Log("[Fx] mod ON");
    }

    // 1. Real game-thread events, in emission order
    FxEvent ev;
    int drained = 0;
    while (drained < 32 && Pop(ev)) {
        ++drained;
        if (!ModEnabled()) break;
        if (ev.offEpoch != curOffEpoch) continue;
        switch (ev.type) {
            case EvType::Launch:
                if (!g_d.emitLaunchSeen) Log("[Fx] First FxEvents launch event received: legacy launch signals now ignored");
                g_d.emitLaunchSeen = true;
                DoLaunch(now, "FxEvents(engine)", ev.pos, ev.hasPos, true);
                break;
            case EvType::Detonation:
                g_d.emitDetonationSeen = true;
                g_d.previewDetAtMs = 0;
                DoDetonation(now, "FxEvents(engine)", ev.pos, ev.hasPos, ev.flag, DetKind::Engine);
                break;
            case EvType::Kill:
                DoKill(now, "FxEvents(engine)", ev.pos, ev.hasPos, ev.flag, true);
                break;
            case EvType::Reload:
                if (now - g_d.lastReloadMs > 400) {
                    g_d.lastReloadMs = now;
                    SfxParams p;
                    p.gain = cfg.reloadVolume;
                    PlaySfxEx(SfxId::Reload, p);
                    Log("[Fx] RELOAD via FxEvents");
                }
                break;
        }
        if (now >= ev.tickMs && now - ev.tickMs > 100) {
            Log("[Fx] note: event handled %llu ms after emission", static_cast<unsigned long long>(now - ev.tickMs));
        }
    }
    if (g_dropped.load(std::memory_order_relaxed) != 0) {
        const uint32_t dropped = g_dropped.exchange(0, std::memory_order_relaxed);
        if (dropped) Log("[Fx] WARNING: %u FX events dropped (ring full)", static_cast<unsigned>(dropped));
    }

    if (!ModEnabled()) return;

    const ULONGLONG tickDt = g_d.lastTickMs ? now - g_d.lastTickMs : 0;
    g_d.lastTickMs = now;

    if (g_refusedShots.load(std::memory_order_relaxed) != 0) {
        const uint32_t refused = g_refusedShots.exchange(0, std::memory_order_acq_rel);
        if (refused && g_d.shotOpen) {
            Log("[Fx] Fire request (%s) refused by the game (%u) - no launch/detonation FX",
                g_d.shotSource, static_cast<unsigned>(refused));
            g_d.shotOpen = false;
        }
    }

    // Our own slow-mo (kill-cam / hitstop) stretches the rocket flight: push the deadlines out.
    if (g_d.numInFlight > 0 && tickDt > 0 && tickDt < 1000) {
        const float tsNow = GetCameraFxSnapshot().timeScale;
        if (tsNow < 0.999f) {
            const float add = static_cast<float>(tickDt) * (1.0f - std::clamp(tsNow, 0.0f, 1.0f));
            for (int i = 0; i < g_d.numInFlight; ++i) {
                if (!g_d.inFlight[i].engine) continue;
                g_d.inFlight[i].stretchMs += add;
                const ULONGLONG whole = static_cast<ULONGLONG>(g_d.inFlight[i].stretchMs);
                g_d.inFlight[i].deadlineMs += whole;
                g_d.inFlight[i].stretchMs -= static_cast<float>(whole);
            }
        }
    }

    // 2. Legacy poll-based engine signals (until/unless Agent C's emitters are live)
    if (legacyUnlockFire) HandleLegacyLaunch(now, "legacy:Engine-RPG7");
    if (legacyEngineLaunch) HandleLegacyLaunch(now, "legacy:Engine-Warhead");
    if (legacyDecap) {
        DoKill(now, "legacy:Titan-Decap", g_d.lastBlastHasPos ? g_d.lastBlastPos : nullptr, g_d.lastBlastHasPos, true,
               cfg.decapTriggersImpactFx);
    }

    // 3. Fallbacks
    if (g_d.shotOpen && now - g_d.shotRequestMs >= static_cast<ULONGLONG>(std::max(0, cfg.launchFallbackMs))) {
        if (g_d.emitLaunchSeen || FxBulletHooksActive()) {
            Log("[Fx] Fire request (%s) expired after %d ms without an engine launch (game refused the shot?) - no FX",
                g_d.shotSource, cfg.launchFallbackMs);
            g_d.shotOpen = false;
        } else {
            DoLaunch(now, "Fallback-Timer(no launch signal)", nullptr, false, false);
        }
    }
    if (g_d.previewDetAtMs != 0 && now >= g_d.previewDetAtMs) {
        g_d.previewDetAtMs = 0;
        DoDetonation(now, "F8-Preview", nullptr, false, false, DetKind::Preview);
    }
    for (int i = 0; i < g_d.numInFlight;) {
        if (now >= g_d.inFlight[i].deadlineMs) {
            const bool engine = g_d.inFlight[i].engine;
            for (int j = i + 1; j < g_d.numInFlight; ++j) g_d.inFlight[j - 1] = g_d.inFlight[j];
            --g_d.numInFlight;
            if (engine && g_d.emitDetonationSeen) {
                Log("[Fx] rocket gave no detonation event within RocketLifetime+1 s - fallback suppressed (real "
                    "detonation events are live this session)");
            } else {
                DoDetonation(now,
                             engine ? "Fallback-Timer(no detonation event, lifetime+1s)"
                                    : "Fallback-Timer(no detonation event)",
                             nullptr, false, false, DetKind::Fallback);
            }
        } else {
            ++i;
        }
    }

    // 4. Scheduled pressure-wave shakes
    for (int i = 0; i < g_d.numShakes;) {
        if (now >= g_d.shakes[i].atMs) {
            TriggerExplosionShake(g_d.shakes[i].intensity, g_d.shakes[i].hitstop);
            g_d.shakes[i] = g_d.shakes[--g_d.numShakes];
        } else {
            ++i;
        }
    }
}

bool FxDirector_IsActive() {
    if (g_d.shotOpen || g_d.numInFlight > 0 || g_d.numShakes > 0 || g_d.previewDetAtMs != 0) return true;
    return g_deq.load(std::memory_order_relaxed) != g_enq.load(std::memory_order_acquire);
}

} // namespace rpg7
