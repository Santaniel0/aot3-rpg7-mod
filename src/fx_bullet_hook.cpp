#include "fx_bullet_hook.h"
#include "decap_hook.h"
#include "fx_aim.h"
#include "fx_events.h"
#include "fx_launch.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

// =====================================================================================
// Real RPG launch / detonation events from the engine bullet code (Agent C). Offline RE:
//
//  * Spawner 0x142A9E7A0 (per actor ActionUnit controller): for a due ActionData sec2 row it calls
//      0x1429A37A0(pool, &{handle, obj})                     allocate (obj+0x54C = handle)
//      0x1429ADF10(obj, def, actor, owner, ...)              init     (obj+0x400 = runtime def,
//                                                                      [def+0] = bullet key)
//      0x1429A8E10(obj, actor+0x170 matrix, 0)               SetTransform: copies the 4x4 to
//                                                            obj+0x170..0x1AF (row 3 = translation),
//                                                            then 0x1429BDD70 / 0x1429BB9F0 update
//    Sub-bullets (blast children) are created by 0x1429B44A0, which also ends in SetTransform.
//  * Bullet manager 0x1429A3BE0 walks live bullets and calls 0x1429B4BF0(bullet) when the bullet is
//    dead ([obj+0x3F4]&2) or its age [obj+0x42C] reached its life [obj+0x4A8]. 0x1429B4BF0 walks the
//    def's BulletSub rows ([def+0x1A0]) and spawns the blast children through 0x1429B44A0 -> this is
//    the detonation moment and obj+0x1A0 is the detonation point.
// Prologues (AOT3.exe, unique 20-byte matches, no RIP-relative / branch in the stolen range):
//   0x1429A8E10: 48 89 5C 24 08 | 57 | 48 83 EC 30 | 0F 28 02 | 41 0F B6 D8      (17 bytes)
//   0x1429B4BF0: 48 89 54 24 10 | 55 | 56 | 48 83 EC 58 | 48 8B F1               (14 bytes)
// =====================================================================================

namespace rpg7 {

namespace {

using SetTransformFn = void(__fastcall*)(uint8_t* obj, const float* mat, uint8_t flag);
using BulletEndFn = uint64_t(__fastcall*)(uint8_t* obj, void* arg);

constexpr uintptr_t kSetTransformRva = 0x29A8E10;
constexpr int kSetTransformSig[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x0F, 0x28, 0x02,
    0x41, 0x0F, 0xB6, 0xD8, 0x0F, 0x11, 0x81, 0x70, 0x01, 0x00, 0x00
};
constexpr size_t kSetTransformStolen = 17;

constexpr uintptr_t kBulletEndRva = 0x29B4BF0;
constexpr int kBulletEndSig[] = {
    0x48, 0x89, 0x54, 0x24, 0x10, 0x55, 0x56, 0x48, 0x83, 0xEC, 0x58, 0x48, 0x8B, 0xF1,
    0xE8, -1, -1, -1, -1, 0x48, 0x8B, 0xE8, 0x48, 0x85, 0xC0
};
constexpr size_t kBulletEndStolen = 14;

constexpr size_t kOffMatrix = 0x170;   // 4 rows x 16 B; row 3 (+0x1A0) = world position
constexpr size_t kOffDef = 0x400;      // runtime bullet def*, [def+0] = bullet key
constexpr size_t kOffHandle = 0x54C;   // pool handle (matches the {handle,obj} pair of the allocator)

constexpr uint32_t kParentRockets[] = {0xD428911Eu, 0x35D7BB9Du, 0x6A7B5420u, 0x4CCEAA93u};
constexpr ULONGLONG kTrackLifeMs = 15000;

SetTransformFn g_origSetTransform = nullptr;
BulletEndFn g_origBulletEnd = nullptr;

struct Track {
    uint8_t* obj;
    uint32_t handle;
    uint32_t key;
    unsigned shot;
    ULONGLONG spawnMs;
    float spawnPos[3];
    float rows[3][3];
    float aimDir[3];
    bool aimed;
    bool detonated;
};
constexpr int kMaxTracks = 8;
Track g_tracks[kMaxTracks] = {};
SRWLOCK g_trackLock = SRWLOCK_INIT;
std::atomic<int> g_liveTrackCount{0};

std::atomic<unsigned> g_realLaunches{0};
std::atomic<unsigned> g_detSeq{0};
std::atomic<unsigned> g_foreignLogs{0};
SRWLOCK g_detLock = SRWLOCK_INIT;
float g_lastDetPos[3] = {};
ULONGLONG g_lastDetMs = 0;
std::atomic<ULONGLONG> g_lastDetMsAtomic{0};
std::atomic<ULONGLONG> g_lastSpawnMsAtomic{0}; // [Round 10 review] newest tracked spawn (lets stale tracks expire)

int RecountLiveTracksLocked() {
    int live = 0;
    for (int i = 0; i < kMaxTracks; ++i) {
        if (g_tracks[i].obj && !g_tracks[i].detonated) ++live;
    }
    return live;
}

bool IsParentRocket(uint32_t k) {
    for (uint32_t r : kParentRockets) {
        if (r == k) return true;
    }
    return false;
}

bool Readable(const void* p, size_t len) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const auto end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return reinterpret_cast<uintptr_t>(p) + len <= end;
}

bool Finite3(const float* v) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

bool Normalize(float* v) {
    const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!(l > 1e-6f) || !std::isfinite(l)) return false;
    v[0] /= l; v[1] /= l; v[2] /= l;
    return true;
}

void OnBulletModStateChanged(bool on) {
    if (!on) {
        unsigned cleared = 0;
        AcquireSRWLockExclusive(&g_trackLock);
        for (int i = 0; i < kMaxTracks; ++i) {
            if (g_tracks[i].obj && !g_tracks[i].detonated) ++cleared;
            g_tracks[i] = Track{};
        }
        g_liveTrackCount.store(0, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_trackLock);
        AcquireSRWLockExclusive(&g_detLock);
        g_lastDetMs = 0; // no "recent detonation of ours" survives an OFF
        g_lastDetMsAtomic.store(0, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_detLock);
        Log("[FxBullet] mod OFF -> cleared %u in-flight rocket(s), aim/bullet hooks passthrough",
            static_cast<unsigned>(cleared));
    } else {
        Log("[FxBullet] mod ON");
    }
}

void __fastcall Hook_BulletSetTransform(uint8_t* obj, const float* mat, uint8_t flag) {
    g_origSetTransform(obj, mat, flag);
    if (!obj || !FxLaunchHasPendingShot() || !ModEnabled()) return;
    const uint32_t startGen = ModStateGeneration();

    // The engine itself just wrote obj+0x170.. and reads obj+0x400 in the update it called; the
    // VirtualQuery checks only guard against an unexpected layout.
    uint8_t* def = nullptr;
    std::memcpy(&def, obj + kOffDef, sizeof(def));
    if (!def || !Readable(def, 4)) return;
    uint32_t key = 0;
    std::memcpy(&key, def, 4);
    if (!IsParentRocket(key)) return;

    const ULONGLONG now = GetTickCount64();
    if (!FxLaunchIsAwaitingRocket(now)) {
        if (g_foreignLogs.fetch_add(1, std::memory_order_relaxed) < 6) {
            Log("[FxBullet] rocket 0x%08X spawned with no pending player shot (NPC / other source) -> no FX events",
                static_cast<unsigned>(key));
        }
        return;
    }

    float pos[3], rows[3][3];
    std::memcpy(pos, obj + kOffMatrix + 0x30, 12);
    for (int r = 0; r < 3; ++r) std::memcpy(rows[r], obj + kOffMatrix + r * 0x10, 12);
    if (!Finite3(pos)) return;
    if (!ModEnabled() || ModStateGeneration() != startGen) return;

    const unsigned shot = FxLaunchOnRocketSpawned(key, pos, now);
    if (shot == 0) return; // another thread claimed it

    // Crosshair aim: re-orient the rocket's basis rows so the engine's straight-flight formula points at
    // the screen-centre aim point (fx_aim.h). Fails closed: rocket untouched, reason logged.
    FxAimResult aim{};
    const bool aimed = FxAimRocket(obj, now, &aim);
    for (int r = 0; r < 3; ++r) std::memcpy(rows[r], obj + kOffMatrix + r * 0x10, 12);
    static std::atomic<unsigned> s_aimLogs{0};
    const unsigned aimLog = s_aimLogs.fetch_add(1, std::memory_order_relaxed);
    if (aimLog == 0) FxAimLogCameraCallers();
    if (aimLog < 40) {
        if (aimed) {
            Log("[FxAim] shot #%u AIM via %s (caller RVA 0x%llX): camFwd=(%.3f, %.3f, %.3f) eye->muzzle=%.0f "
                "depth=%.0f%s aimPoint=(%.1f, %.1f, %.1f) dirBefore=(%.3f, %.3f, %.3f) dirAfter=(%.3f, %.3f, %.3f) "
                "dot(camFwd, dir)=%.4f dot(before, after)=%.3f | ViewProj check dot(fwd, w-row/w-col)=%.3f/%.3f",
                shot, aim.why, static_cast<unsigned long long>(aim.camCaller), aim.camFwd[0], aim.camFwd[1],
                aim.camFwd[2], aim.eyeToMuzzle, aim.depth, aim.titanDepth ? " (titan on ray)" : " (default)",
                aim.aimPoint[0], aim.aimPoint[1], aim.aimPoint[2], aim.dirBefore[0], aim.dirBefore[1],
                aim.dirBefore[2], aim.dirAfter[0], aim.dirAfter[1], aim.dirAfter[2], aim.dotCamDir,
                aim.dirBefore[0] * aim.dirAfter[0] + aim.dirBefore[1] * aim.dirAfter[1] +
                    aim.dirBefore[2] * aim.dirAfter[2],
                aim.dotVpRow, aim.dotVpCol);
        } else {
            Log("[FxAim] shot #%u NOT aimed (vanilla direction kept): %s", shot, aim.why);
        }
    }

    uint32_t handle = 0;
    std::memcpy(&handle, obj + kOffHandle, 4);
    AcquireSRWLockExclusive(&g_trackLock);
    if (!ModEnabled() || ModStateGeneration() != startGen) {
        ReleaseSRWLockExclusive(&g_trackLock);
        return;
    }
    int slot = 0;
    for (int i = 0; i < kMaxTracks; ++i) {
        if (!g_tracks[i].obj || now < g_tracks[i].spawnMs || now - g_tracks[i].spawnMs > kTrackLifeMs || g_tracks[i].detonated) { slot = i; break; }
        if (g_tracks[i].spawnMs < g_tracks[slot].spawnMs) slot = i;
    }
    Track& t = g_tracks[slot];
    t.obj = obj;
    t.handle = handle;
    t.key = key;
    t.shot = shot;
    t.spawnMs = now;
    g_lastSpawnMsAtomic.store(now ? now : 1, std::memory_order_release);
    std::memcpy(t.spawnPos, pos, 12);
    std::memcpy(t.rows, rows, sizeof(rows));
    t.aimed = aimed;
    std::memcpy(t.aimDir, aim.dirAfter, 12);
    t.detonated = false;
    g_liveTrackCount.store(RecountLiveTracksLocked(), std::memory_order_release);
    ReleaseSRWLockExclusive(&g_trackLock);

    if (!ModEnabled() || ModStateGeneration() != startGen) return;

    const unsigned n = g_realLaunches.fetch_add(1, std::memory_order_relaxed);
    NotifyRpgLaunch();

    // Launch direction: row 2 of the bullet matrix (verified at detonation below, see "axis check").
    float dir[3] = {rows[2][0], rows[2][1], rows[2][2]};
    if (aimed) std::memcpy(dir, aim.dirAfter, 12);
    const bool dirOk = Normalize(dir);
    if (n < 4) {
        float mt[3] = {0, 0, 0};
        if (mat) std::memcpy(mt, mat + 12, 12);
        Log("[FxBullet] shot #%u LAUNCH rocket 0x%08X obj=%p handle=0x%08X pos=(%.2f, %.2f, %.2f) "
            "passedT=(%.2f, %.2f, %.2f) row0=(%.2f, %.2f, %.2f) row1=(%.2f, %.2f, %.2f) row2=(%.2f, %.2f, %.2f)",
            shot, static_cast<unsigned>(key), static_cast<void*>(obj), static_cast<unsigned>(handle),
            pos[0], pos[1], pos[2], mt[0], mt[1], mt[2],
            rows[0][0], rows[0][1], rows[0][2], rows[1][0], rows[1][1], rows[1][2],
            rows[2][0], rows[2][1], rows[2][2]);
    }
    if (ModEnabled() && ModStateGeneration() == startGen) {
        FxEvents_EmitLaunch(pos, dirOk ? dir : nullptr);
    }
}

uint64_t __fastcall Hook_BulletEnd(uint8_t* obj, void* arg) {
    if (!obj || g_liveTrackCount.load(std::memory_order_acquire) == 0 || !ModEnabled()) {
        return g_origBulletEnd(obj, arg);
    }

    const uint32_t startGen = ModStateGeneration();
    const ULONGLONG now = GetTickCount64();
    Track hit{};
    bool found = false;
    AcquireSRWLockExclusive(&g_trackLock);
    if (ModEnabled() && ModStateGeneration() == startGen) {
        for (int i = 0; i < kMaxTracks; ++i) {
            Track& t = g_tracks[i];
            if (!t.obj || t.detonated) continue;
            if (now < t.spawnMs || now - t.spawnMs > kTrackLifeMs) {
                t.obj = nullptr;
                continue;
            }
            if (t.obj != obj) continue;
            uint32_t handle = 0;
            std::memcpy(&handle, obj + kOffHandle, 4);
            if (handle != t.handle) {   // pooled object reused by another bullet
                t.obj = nullptr;
                continue;
            }
            t.detonated = true;
            hit = t;
            found = true;
            break;
        }
        g_liveTrackCount.store(RecountLiveTracksLocked(), std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_trackLock);

    if (found && ModEnabled() && ModStateGeneration() == startGen) {
        float pos[3];
        std::memcpy(pos, obj + kOffMatrix + 0x30, 12);
        if (Finite3(pos)) {
            AcquireSRWLockExclusive(&g_detLock);
            std::memcpy(g_lastDetPos, pos, 12);
            g_lastDetMs = now;
            g_lastDetMsAtomic.store(now, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_detLock);
            const unsigned seq = g_detSeq.fetch_add(1, std::memory_order_release) + 1;

            const bool hitTitan = DecapOnDetonation(pos, now);

            // Axis check: which matrix row points along the real flight path?
            float fl[3] = {pos[0] - hit.spawnPos[0], pos[1] - hit.spawnPos[1], pos[2] - hit.spawnPos[2]};
            const float dist = std::sqrt(fl[0] * fl[0] + fl[1] * fl[1] + fl[2] * fl[2]);
            float dots[3] = {0, 0, 0};
            float aimDot = -9.0f;
            if (Normalize(fl)) {
                for (int r = 0; r < 3; ++r) {
                    float a[3] = {hit.rows[r][0], hit.rows[r][1], hit.rows[r][2]};
                    if (Normalize(a)) dots[r] = a[0] * fl[0] + a[1] * fl[1] + a[2] * fl[2];
                }
                if (hit.aimed) aimDot = hit.aimDir[0] * fl[0] + hit.aimDir[1] * fl[1] + hit.aimDir[2] * fl[2];
            }
            Log("[FxBullet] shot #%u DETONATION #%u rocket 0x%08X at (%.2f, %.2f, %.2f) after %llu ms flight, "
                "%.1f units from launch, hitTitan=%d; axis check dot(row0/1/2, flight)=%.2f/%.2f/%.2f; "
                "dot(aimDir, flight)=%.3f%s",
                hit.shot, seq, static_cast<unsigned>(hit.key), pos[0], pos[1], pos[2],
                static_cast<unsigned long long>(now - hit.spawnMs), dist, hitTitan ? 1 : 0,
                dots[0], dots[1], dots[2], aimDot, hit.aimed ? "" : " (not aimed)");
            if (ModEnabled() && ModStateGeneration() == startGen) {
                FxEvents_EmitDetonation(pos, hitTitan);
            }
        }
    }
    return g_origBulletEnd(obj, arg);
}

} // namespace

bool InstallFxBulletHooks(HMODULE hExe) {
    static bool done = false;
    if (done) return true;
    done = true;

    uint8_t* st = ResolveHookTarget(hExe, kSetTransformRva, kSetTransformSig,
                                    sizeof(kSetTransformSig) / sizeof(kSetTransformSig[0]), "BulletSetTransform");
    uint8_t* be = ResolveHookTarget(hExe, kBulletEndRva, kBulletEndSig,
                                    sizeof(kBulletEndSig) / sizeof(kBulletEndSig[0]), "BulletEnd");
    if (!st || !be) {
        Log("[FxBullet] bullet hooks NOT installed (signature mismatch) -> no real launch/detonation events");
        return false;
    }
    void* t1 = InstallStolenBytesDetour(st, kSetTransformStolen, reinterpret_cast<const void*>(&Hook_BulletSetTransform),
                                        "BulletSetTransform");
    if (!t1) return false;
    g_origSetTransform = reinterpret_cast<SetTransformFn>(t1);
    AddModStateListener(&OnBulletModStateChanged);
    void* t2 = InstallStolenBytesDetour(be, kBulletEndStolen, reinterpret_cast<const void*>(&Hook_BulletEnd),
                                        "BulletEnd");
    if (!t2) {
        Log("[FxBullet] BulletEnd hook failed -> launch events only");
        return false;
    }
    g_origBulletEnd = reinterpret_cast<BulletEndFn>(t2);
    Log("[FxBullet] real launch/detonation events active (SetTransform %p, BulletEnd %p)",
        static_cast<void*>(st), static_cast<void*>(be));
    InstallFxAimCameraHook(hExe); // crosshair aim; independent, fails closed (vanilla rocket direction)
    return true;
}

bool FxRealEventsActive() {
    return g_realLaunches.load(std::memory_order_relaxed) > 0;
}

bool FxBulletHooksActive() {
    return g_origSetTransform != nullptr && g_origBulletEnd != nullptr;
}

bool FxHasLiveRocketOrRecentBlast() {
    const bool anyTrack = g_liveTrackCount.load(std::memory_order_acquire) != 0;
    const ULONGLONG det0 = g_lastDetMsAtomic.load(std::memory_order_acquire);
    if (!anyTrack && det0 == 0) return false; // fast path: two atomic loads
    const ULONGLONG now = GetTickCount64();
    bool live = false;
    if (anyTrack) {
        // [Round 10 review] A rocket despawned without BulletEnd (mission end, reload) must not keep this true
        // forever: once the newest spawn is older than the track life, prune the expired tracks once.
        const ULONGLONG sp = g_lastSpawnMsAtomic.load(std::memory_order_acquire);
        if (sp == 0 || now < sp || now - sp <= kTrackLifeMs) {
            live = true;
        } else {
            AcquireSRWLockExclusive(&g_trackLock);
            for (int i = 0; i < kMaxTracks; ++i) {
                Track& t = g_tracks[i];
                if (t.obj && !t.detonated && now >= t.spawnMs && now - t.spawnMs > kTrackLifeMs) t = Track{};
            }
            const int n = RecountLiveTracksLocked();
            g_liveTrackCount.store(n, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_trackLock);
            live = n != 0;
        }
    }
    if (live) return true;
    // [Round 10 review] the 10 s post-detonation window also expires here (not only in the self-blast guard)
    ULONGLONG det = g_lastDetMsAtomic.load(std::memory_order_acquire);
    if (det == 0) return false;
    if (now >= det && now - det > 10000) {
        g_lastDetMsAtomic.compare_exchange_strong(det, 0, std::memory_order_acq_rel);
        return false;
    }
    return true;
}

bool FxOwnRocketBlastLive(ULONGLONG nowMs, ULONGLONG afterDetMs) {
    if (!ModEnabled()) return false;
    constexpr ULONGLONG kMaxFlightMs = 8000; // rocket life is 5 s ([Combat] RocketLifetimeSec) + margin
    if (g_liveTrackCount.load(std::memory_order_acquire) != 0) {
        bool live = false;
        AcquireSRWLockShared(&g_trackLock);
        for (int i = 0; i < kMaxTracks && !live; ++i) {
            const Track& t = g_tracks[i];
            if (!t.obj || nowMs < t.spawnMs) continue;
            if (!t.detonated) {
                live = nowMs - t.spawnMs <= kMaxFlightMs;
            }
        }
        ReleaseSRWLockShared(&g_trackLock);
        if (live) return true;
    }
    ULONGLONG det = g_lastDetMsAtomic.load(std::memory_order_acquire);
    if (det == 0 || nowMs < det) return false;
    if (nowMs - det <= afterDetMs) return true;
    if (nowMs - det > 10000) {
        g_lastDetMsAtomic.compare_exchange_strong(det, 0, std::memory_order_acq_rel);
    }
    return false;
}

bool FxGetLastDetonation(float outPos[3], ULONGLONG* outMs, unsigned* outSeq) {
    const unsigned seq = g_detSeq.load(std::memory_order_acquire);
    if (seq == 0) return false;
    AcquireSRWLockShared(&g_detLock);
    if (outPos) std::memcpy(outPos, g_lastDetPos, 12);
    if (outMs) *outMs = g_lastDetMs;
    ReleaseSRWLockShared(&g_detLock);
    if (outSeq) *outSeq = seq;
    return true;
}

} // namespace rpg7
