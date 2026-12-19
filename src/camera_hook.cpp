#include "camera_hook.h"
#include "equip_hook.h"   // GetLastKnownPlayerActor (aim camera probe)
#include "fx_aim.h"       // FxAimGetCamera (aim camera probe)
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace rpg7 {

namespace {

using FindPropFn = void*(__fastcall*)(void* propTable, const char* propName);
using SetPropFn  = bool(__fastcall*)(void* propTable, void* propEntry, const void* srcData, size_t sizeBytes);

FindPropFn g_origFindProp = nullptr;
SetPropFn  g_origSetProp  = nullptr;

// Runtime property entry hashes (discovered automatically via FindCameraProperty)
std::atomic<uint32_t> g_hashCameraFov{0};
std::atomic<uint32_t> g_hashViewProj{0};
std::atomic<uint32_t> g_hashDeltaTime{0};
std::atomic<uint32_t> g_hashWhitePoint{0};

// Shared FX state (lock-free atomics read by render thread and PGO-7V overlay thread)
std::atomic<float> g_adsAlpha{0.0f};       // Eased FOV blend 0..1 (ease-in-out of g_adsProgress)
std::atomic<float> g_scopeAlpha{0.0f};     // PGO-7V overlay opacity 0..1 (fades in after shoulder blend)
float g_adsProgress = 0.0f;                // Linear ADS timeline 0..1 (worker thread only)
float g_scopeProgress = 0.0f;              // Linear scope fade timeline 0..1 (worker thread only)
float g_aimHeldSec = 0.0f;                 // Seconds since ADS was requested (worker thread only)
float g_rpgAimHeldSec = 0.0f;              // [Round 10] Seconds since real RPG aim (excluding F8 preview) started
std::atomic<float> g_fovScale{1.0f};
std::atomic<float> g_shakeAmp{0.0f};
std::atomic<float> g_shakeTime{0.0f};
std::atomic<float> g_recoilKick{0.0f};
std::atomic<float> g_blastFlash{0.0f};
std::atomic<float> g_hitstopRem{0.0f};
std::atomic<float> g_screenFlash{0.0f};
std::atomic<float> g_timeScale{1.0f};      // DeltaTime multiplier (min of hitstop / kill-cam), read on render thread
std::atomic<float> g_killCamDepth{0.0f};   // 0..1 kill-cam weight (overlay / FOV punch)
std::atomic<bool>  g_recoilPending{false};
std::atomic<bool>  g_killCamPending{false};
float g_recoilT = -1.0f;                   // seconds since launch recoil started (worker thread only, <0 = idle)
float g_killCamT = -1.0f;                  // seconds since kill-cam started (worker thread only, <0 = idle)
std::atomic<ULONGLONG> g_lastKillCamMs{0};

// Draw / Stow shoulder-lift camera micro-motion (~3 deg heave onto/off shoulder)
std::atomic<bool>  g_heaveActive{false};
std::atomic<float> g_heaveDir{1.0f};        // +1.0f = draw lift, -1.0f = stow drop
std::atomic<float> g_heaveElapsed{0.0f};
std::atomic<float> g_heaveDuration{0.55f};
std::atomic<float> g_heaveX{0.0f};
std::atomic<float> g_heaveY{0.0f};

std::atomic<bool> g_listenerRegistered{false};
std::atomic<bool> g_resetWorkerPending{false};

// Round 8: the render-thread property hook only applies our values while the worker that eases them back
// to neutral is alive (UpdateCameraFx ran < 250 ms ago). A stalled worker can never leave a slowed
// DeltaTime / zoomed FOV / shaken ViewProj behind.
std::atomic<ULONGLONG> g_fxTickMs{0};
constexpr ULONGLONG kFxTickFreshMs = 250;
float g_slowSec = 0.0f;                    // worker only: how long the time scale has been < 1
constexpr float kMaxSlowSec = 3.0f;        // watchdog: no hitstop / kill-cam slow-mo lasts longer than this
std::atomic<uint32_t> g_watchdogLogs{0};

bool FxTickFresh() {
    const ULONGLONG t = g_fxTickMs.load(std::memory_order_relaxed);
    if (t == 0) return false;
    const ULONGLONG now = GetTickCount64();
    return now >= t && now - t < kFxTickFreshMs;
}

void ClearCameraFxAtomics() {
    g_adsAlpha.store(0.0f, std::memory_order_relaxed);
    g_scopeAlpha.store(0.0f, std::memory_order_relaxed);
    g_fovScale.store(1.0f, std::memory_order_relaxed);
    g_shakeAmp.store(0.0f, std::memory_order_relaxed);
    g_shakeTime.store(0.0f, std::memory_order_relaxed);
    g_recoilKick.store(0.0f, std::memory_order_relaxed);
    g_blastFlash.store(0.0f, std::memory_order_relaxed);
    g_hitstopRem.store(0.0f, std::memory_order_relaxed);
    g_screenFlash.store(0.0f, std::memory_order_relaxed);
    g_timeScale.store(1.0f, std::memory_order_relaxed);
    g_killCamDepth.store(0.0f, std::memory_order_relaxed);
    g_recoilPending.store(false, std::memory_order_release);
    g_killCamPending.store(false, std::memory_order_release);
    g_heaveActive.store(false, std::memory_order_release);
    g_heaveElapsed.store(0.0f, std::memory_order_relaxed);
    g_heaveX.store(0.0f, std::memory_order_relaxed);
    g_heaveY.store(0.0f, std::memory_order_relaxed);
    g_lastKillCamMs.store(0, std::memory_order_relaxed);
    g_fxTickMs.store(0, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------------------------
// Aim camera probe (round 9, extended in round 10). Diagnostic only: reads memory, never writes,
// never logs per frame (at most 6 held milestone lines + 1 release summary line per aim hold).
// Measures displayed eye offset in the player's local frame (actor+0x170), raw unpinned eye drift,
// vertical FOV min/max, time scale min/max, and whether [Camera] AimCameraPin was active.
struct AimCamProbe {
    bool        held = false;
    float       t = 0.0f;               // seconds since aim start
    float       sampleAccum = 0.0f;     // throttle periodic metric sampling (~20 Hz while aiming)
    int         next = 0;               // next held milestone index
    int         samples = 0;
    bool        haveEarlyBase = false;
    float       earlyShownLoc[3] = {};
    float       earlyRawLoc[3] = {};
    bool        haveSettledBase = false;
    float       settledShownLoc[3] = {};
    float       settledRawLoc[3] = {};
    float       maxDriftEarlyShown = 0.0f;
    float       maxDriftEarlyRaw = 0.0f;
    float       maxDriftSettledShown = 0.0f;
    float       maxDriftSettledRaw = 0.0f;
    bool        haveFov = false;
    float       fovMin = 0.0f;
    float       fovMax = 0.0f;
    bool        haveTs = false;
    float       tsMin = 1.0f;
    float       tsMax = 1.0f;
    bool        pinEverActive = false;
    bool        pinFailed = false;
    const char* pinFailReason = nullptr;
    uint32_t    pinEpisode = 0;
};
AimCamProbe g_probe;              // worker thread only
bool g_probeNoCamLogged = false;  // worker thread only
constexpr float kProbeHeldSec[] = {0.30f, 1.00f, 2.00f, 4.00f, 7.00f, 10.00f};
constexpr int kProbeHeldCount = static_cast<int>(sizeof(kProbeHeldSec) / sizeof(kProbeHeldSec[0]));
constexpr float kProbeSampleIntervalSec = 0.05f;

float ProbeDot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
float ProbeLen3(const float* v) { return std::sqrt(ProbeDot3(v, v)); }
float ProbeDist3(const float* a, const float* b) {
    const float d[3] = {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
    return ProbeLen3(d);
}

// Safe read + rigid-frame validation of player world matrix (actor+0x170; rows: right, up, forward, pos).
bool ProbePlayerFrame(float outPos[3], float outBasis[3][3]) {
    void* actor = GetLastKnownPlayerActor();
    if (!actor) return false;
    const auto addr = reinterpret_cast<uintptr_t>(actor) + 0x170;
    if (addr < 0x10000 || addr > 0x00007FFFFFFEFFFFull) return false;
    float m[16] = {};
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(addr), m, sizeof(m), &got) ||
        got != sizeof(m)) {
        return false;
    }
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(m[i])) return false;
    }
    for (int r = 0; r < 3; ++r) {
        const float row[3] = {m[r * 4 + 0], m[r * 4 + 1], m[r * 4 + 2]};
        const float len = ProbeLen3(row);
        if (!(len >= 0.5f && len <= 2.0f) || !std::isfinite(len)) return false;
        outBasis[r][0] = row[0] / len;
        outBasis[r][1] = row[1] / len;
        outBasis[r][2] = row[2] / len;
    }
    if (std::fabs(ProbeDot3(outBasis[0], outBasis[1])) > 0.08f ||
        std::fabs(ProbeDot3(outBasis[0], outBasis[2])) > 0.08f ||
        std::fabs(ProbeDot3(outBasis[1], outBasis[2])) > 0.08f) {
        return false;
    }
    outPos[0] = m[12];
    outPos[1] = m[13];
    outPos[2] = m[14];
    return true;
}

float ProbeFovYDeg(const float vp[16]) {
    const float c1[3] = {vp[1], vp[5], vp[9]};
    const float c3[3] = {vp[3], vp[7], vp[11]};
    const float l1 = ProbeLen3(c1), l3 = ProbeLen3(c3);
    if (!(l1 > 1e-6f) || !(l3 > 1e-6f) || !std::isfinite(l1) || !std::isfinite(l3)) return -1.0f;
    const float fov = 2.0f * std::atan(l3 / l1) * 57.2957795f;
    return (std::isfinite(fov) && fov > 1.0f && fov < 179.0f) ? fov : -1.0f;
}

void ProbeCollect(float settleSec, float curTimeScale, ULONGLONG now, bool emitLog, float milestoneSec) {
    if (!g_probe.haveTs) {
        g_probe.haveTs = true;
        g_probe.tsMin = curTimeScale;
        g_probe.tsMax = curTimeScale;
    } else {
        g_probe.tsMin = std::min(g_probe.tsMin, curTimeScale);
        g_probe.tsMax = std::max(g_probe.tsMax, curTimeScale);
    }

    float pPos[3] = {}, pBasis[3][3] = {};
    const bool havePl = ProbePlayerFrame(pPos, pBasis);

    FxCamPinDiag diag{};
    bool haveCam = FxAimGetPinDiag(&diag, now, 500);
    if (!haveCam) {
        FxCamSnap cam{};
        if (FxAimGetCamera(&cam, now, 500, havePl ? pPos : nullptr)) {
            haveCam = true;
            diag.valid = true;
            std::memcpy(diag.shownEye, cam.eye, 12);
            std::memcpy(diag.shownAt, cam.at, 12);
            std::memcpy(diag.shownVp, cam.viewProj, 64);
            std::memcpy(diag.rawEye, cam.eye, 12);
            std::memcpy(diag.rawAt, cam.at, 12);
            std::memcpy(diag.rawVp, cam.viewProj, 64);
            diag.ms = cam.ms;
            diag.callerRva = cam.callerRva;
        }
    }
    if (!haveCam) {
        if (emitLog && !g_probeNoCamLogged) {
            g_probeNoCamLogged = true;
            Log("[AimCam] aim +%.2f s: no fresh camera snapshot (logged once; probe samples skipped)", milestoneSec);
        }
        return;
    }

    ++g_probe.samples;
    const bool epMatch = (g_probe.pinEpisode != 0 && diag.episode == g_probe.pinEpisode);
    const bool curPinActive = epMatch && diag.pinActive;
    if (epMatch && (diag.pinActive || diag.pinEngagedEver)) g_probe.pinEverActive = true;
    if (epMatch && diag.pinFailed) {
        g_probe.pinFailed = true;
        g_probe.pinFailReason = diag.failReason;
    }

    const float fovY = ProbeFovYDeg(diag.shownVp);
    if (fovY > 0.0f) {
        if (!g_probe.haveFov) {
            g_probe.haveFov = true;
            g_probe.fovMin = fovY;
            g_probe.fovMax = fovY;
        } else {
            g_probe.fovMin = std::min(g_probe.fovMin, fovY);
            g_probe.fovMax = std::max(g_probe.fovMax, fovY);
        }
    }

    float shownLoc[3] = {}, rawLoc[3] = {};
    float distCm = -1.0f;
    float curDriftShown = -1.0f;
    float curDriftRaw = -1.0f;
    if (havePl) {
        const float dShown[3] = {diag.shownEye[0] - pPos[0], diag.shownEye[1] - pPos[1], diag.shownEye[2] - pPos[2]};
        const float dRaw[3]   = {diag.rawEye[0] - pPos[0],   diag.rawEye[1] - pPos[1],   diag.rawEye[2] - pPos[2]};
        distCm = ProbeLen3(dShown);
        for (int r = 0; r < 3; ++r) {
            shownLoc[r] = ProbeDot3(dShown, pBasis[r]);
            rawLoc[r]   = ProbeDot3(dRaw, pBasis[r]);
        }
        if (!g_probe.haveEarlyBase) {
            std::memcpy(g_probe.earlyShownLoc, shownLoc, 12);
            std::memcpy(g_probe.earlyRawLoc, rawLoc, 12);
            g_probe.haveEarlyBase = true;
        } else {
            g_probe.maxDriftEarlyShown = std::max(g_probe.maxDriftEarlyShown, ProbeDist3(shownLoc, g_probe.earlyShownLoc));
            g_probe.maxDriftEarlyRaw   = std::max(g_probe.maxDriftEarlyRaw,   ProbeDist3(rawLoc, g_probe.earlyRawLoc));
        }
        if (g_probe.t >= settleSec) {
            if (!g_probe.haveSettledBase) {
                std::memcpy(g_probe.settledShownLoc, shownLoc, 12);
                std::memcpy(g_probe.settledRawLoc, rawLoc, 12);
                g_probe.haveSettledBase = true;
            }
            curDriftShown = ProbeDist3(shownLoc, g_probe.settledShownLoc);
            curDriftRaw   = ProbeDist3(rawLoc, g_probe.settledRawLoc);
            g_probe.maxDriftSettledShown = std::max(g_probe.maxDriftSettledShown, curDriftShown);
            g_probe.maxDriftSettledRaw   = std::max(g_probe.maxDriftSettledRaw, curDriftRaw);
        } else if (g_probe.haveEarlyBase) {
            curDriftShown = ProbeDist3(shownLoc, g_probe.earlyShownLoc);
            curDriftRaw   = ProbeDist3(rawLoc, g_probe.earlyRawLoc);
        }
    }

    if (!emitLog) return;

    float fwd[3] = {diag.shownAt[0] - diag.shownEye[0], diag.shownAt[1] - diag.shownEye[1], diag.shownAt[2] - diag.shownEye[2]};
    const float fl = ProbeLen3(fwd);
    const float fwdY = (fl > 1e-6f) ? (fwd[1] / fl) : 0.0f;

    const char* pinTag = curPinActive ? "ON"
                       : (!GetConfig().aimCameraPin ? "OFF"
                       : (g_probe.pinFailed ? "FAIL" : "wait"));
    if (havePl) {
        Log("[AimCam] aim +%.2f s: eye=(%.1f, %.1f, %.1f) dist=%.1f cm drift=%.1f cm (rawDrift=%.1f cm) "
            "fovY=%.1f deg fwd.y=%.3f ts=%.2f pin=%s caller=0x%llX",
            milestoneSec, shownLoc[0], shownLoc[1], shownLoc[2], distCm, curDriftShown, curDriftRaw,
            fovY, fwdY, curTimeScale, pinTag, static_cast<unsigned long long>(diag.callerRva));
    } else {
        Log("[AimCam] aim +%.2f s: eye=player_n/a fovY=%.1f deg fwd.y=%.3f ts=%.2f pin=%s caller=0x%llX",
            milestoneSec, fovY, fwdY, curTimeScale, pinTag, static_cast<unsigned long long>(diag.callerRva));
    }
}

// Called from UpdateCameraFx (worker thread) only while the mod is ON.
void AimCamProbeTick(float dtSec, bool held, float settleSec, float curTimeScale, uint32_t pinEp, ULONGLONG now) {
    if (held) {
        bool sampledThisTick = false;
        if (!g_probe.held) {
            g_probe = AimCamProbe{};
            g_probe.held = true;
            g_probe.pinEpisode = pinEp;
            ProbeCollect(settleSec, curTimeScale, now, false, 0.0f);
            sampledThisTick = true;
        } else {
            g_probe.t += dtSec;
            g_probe.sampleAccum += dtSec;
            if (g_probe.pinEpisode == 0 && pinEp != 0) g_probe.pinEpisode = pinEp;
        }
        while (g_probe.next < kProbeHeldCount && g_probe.t >= kProbeHeldSec[g_probe.next]) {
            ProbeCollect(settleSec, curTimeScale, now, true, kProbeHeldSec[g_probe.next]);
            ++g_probe.next;
            g_probe.sampleAccum = 0.0f;
            sampledThisTick = true;
        }
        if (!sampledThisTick && g_probe.sampleAccum >= kProbeSampleIntervalSec) {
            g_probe.sampleAccum = 0.0f;
            ProbeCollect(settleSec, curTimeScale, now, false, g_probe.t);
        }
    } else if (g_probe.held) {
        ProbeCollect(settleSec, curTimeScale, now, false, g_probe.t);
        const char* baseTag = g_probe.haveSettledBase ? "post-settle"
                            : (g_probe.haveEarlyBase ? "pre-settle" : "no-player");
        const float maxDriftShown = g_probe.haveSettledBase ? g_probe.maxDriftSettledShown
                                  : (g_probe.haveEarlyBase ? g_probe.maxDriftEarlyShown : -1.0f);
        const float maxDriftRaw   = g_probe.haveSettledBase ? g_probe.maxDriftSettledRaw
                                  : (g_probe.haveEarlyBase ? g_probe.maxDriftEarlyRaw : -1.0f);
        const float fovMin = g_probe.haveFov ? g_probe.fovMin : -1.0f;
        const float fovMax = g_probe.haveFov ? g_probe.fovMax : -1.0f;
        const float tsMin  = g_probe.haveTs ? g_probe.tsMin : curTimeScale;
        const float tsMax  = g_probe.haveTs ? g_probe.tsMax : curTimeScale;

        char pinBuf[96];
        if (g_probe.pinEverActive) {
            std::snprintf(pinBuf, sizeof(pinBuf), "ACTIVE");
        } else if (!GetConfig().aimCameraPin) {
            std::snprintf(pinBuf, sizeof(pinBuf), "INACTIVE(disabled)");
        } else if (g_probe.pinFailed) {
            std::snprintf(pinBuf, sizeof(pinBuf), "INACTIVE(failed:%s)",
                          g_probe.pinFailReason ? g_probe.pinFailReason : "unknown");
        } else if (g_probe.t < settleSec) {
            std::snprintf(pinBuf, sizeof(pinBuf), "INACTIVE(shortHold<%.2fs)", settleSec);
        } else if (g_probe.samples == 0) {
            std::snprintf(pinBuf, sizeof(pinBuf), "INACTIVE(noCam)");
        } else {
            std::snprintf(pinBuf, sizeof(pinBuf), "INACTIVE");
        }

        Log("[AimCam] release summary (hold=%.2f s, %s): maxEyeDrift=%.1f cm (rawUnpinned=%.1f cm) "
            "fov=[%.1f..%.1f] deg timeScale=[%.2f..%.2f] pin=%s",
            g_probe.t, baseTag, maxDriftShown, maxDriftRaw, fovMin, fovMax, tsMin, tsMax, pinBuf);
        g_probe = AimCamProbe{};
    }
}

void ClearCameraFxWorkerState() {
    g_adsProgress = 0.0f;
    g_scopeProgress = 0.0f;
    g_aimHeldSec = 0.0f;
    g_rpgAimHeldSec = 0.0f;
    g_recoilT = -1.0f;
    g_killCamT = -1.0f;
    g_slowSec = 0.0f;
    g_probe = AimCamProbe{};
    ClearCameraFxAtomics();
    FxAimResetCameraPin();
}

void OnCameraModStateChanged(bool on) {
    g_resetWorkerPending.store(true, std::memory_order_release);
    ClearCameraFxAtomics();
    FxAimResetCameraPin();
    if (!on) {
        Log("[Camera] mod OFF -> time scale 1.0, effects cleared");
    } else {
        Log("[Camera] mod ON");
    }
}

// Verified AOT3.exe RVAs and prologues (100% unique across 55 MB .text):
// FindCameraProperty (RVA 0xCF4A90): 17 bytes stolen, 0 RIP-relative ops, 0 branches
//   140cf4a90: 48 89 5C 24 10  mov [rsp+0x10], rbx
//   140cf4a95: 57              push rdi
//   140cf4a96: 48 83 EC 20     sub rsp, 0x20
//   140cf4a9a: 8B 79 20        mov edi, [rcx+0x20]
//   140cf4a9d: 48 8B 59 18     mov rbx, [rcx+0x18]
//   140cf4aa1: 48 8B CA        mov rcx, rdx  (clean continuation boundary)
constexpr uintptr_t kFindPropRva = 0xCF4A90;
constexpr int kFindPropSig[] = {
    0x48, 0x89, 0x5C, 0x24, 0x10,
    0x57,
    0x48, 0x83, 0xEC, 0x20,
    0x8B, 0x79, 0x20,
    0x48, 0x8B, 0x59, 0x18
};

// SetCameraProperty (RVA 0xCF4B90): 15 bytes stolen (13 linear + `74 3E` je +0x3E -> 0x140CF4BDD)
//   140cf4b90: 48 83 EC 28     sub rsp, 0x28
//   140cf4b94: 4D 8B D8        mov r11, r8
//   140cf4b97: 4C 8B D2        mov r10, rdx
//   140cf4b9a: 48 85 D2        test rdx, rdx
//   140cf4b9d: 74 3E           je +0x3E (0x140CF4BDD: xor al, al; add rsp, 0x28; ret)
//   140cf4b9f: 48 8B 51 18     mov rdx, [rcx+0x18] (clean continuation boundary)
constexpr uintptr_t kSetPropRva = 0xCF4B90;
constexpr int kSetPropSig[] = {
    0x48, 0x83, 0xEC, 0x28,
    0x4D, 0x8B, 0xD8,
    0x4C, 0x8B, 0xD2,
    0x48, 0x85, 0xD2,
    0x74, 0x3E
};

void* __fastcall Hook_FindCameraProperty(void* propTable, const char* propName) {
    void* entry = g_origFindProp(propTable, propName);
    if (entry && propName) {
        uint32_t h = *reinterpret_cast<const uint32_t*>(entry);
        if (h != 0) {
            if (g_hashCameraFov.load(std::memory_order_relaxed) == 0 && std::strcmp(propName, "CameraFov") == 0) {
                g_hashCameraFov.store(h, std::memory_order_relaxed);
                Log("[CameraHook] Bound CameraFov property hash = 0x%08x", h);
            } else if (g_hashViewProj.load(std::memory_order_relaxed) == 0 && std::strcmp(propName, "ViewProj") == 0) {
                g_hashViewProj.store(h, std::memory_order_relaxed);
                Log("[CameraHook] Bound ViewProj property hash = 0x%08x", h);
            } else if (g_hashDeltaTime.load(std::memory_order_relaxed) == 0 && std::strcmp(propName, "DeltaTime") == 0) {
                g_hashDeltaTime.store(h, std::memory_order_relaxed);
                Log("[CameraHook] Bound DeltaTime property hash = 0x%08x", h);
            } else if (g_hashWhitePoint.load(std::memory_order_relaxed) == 0 && std::strcmp(propName, "WhitePoint") == 0) {
                g_hashWhitePoint.store(h, std::memory_order_relaxed);
                Log("[CameraHook] Bound WhitePoint property hash = 0x%08x", h);
            }
        }
    }
    return entry;
}

bool __fastcall Hook_SetCameraProperty(void* propTable, void* propEntry, const void* srcData, size_t sizeBytes) {
    // [Round 10] Fast path: reject unrelated sizes/hashes before calling FxTickFresh() (GetTickCount64).
    if ((sizeBytes != 4 && sizeBytes != 64) || !propEntry || !srcData || !ModEnabled()) {
        return g_origSetProp(propTable, propEntry, srcData, sizeBytes);
    }

    const uint32_t h = *reinterpret_cast<const uint32_t*>(propEntry);
    if (h == 0) {
        return g_origSetProp(propTable, propEntry, srcData, sizeBytes);
    }

    // 1. Smooth Hold-to-Aim PGO-7V ADS FOV zoom
    if (sizeBytes == 4 && h == g_hashCameraFov.load(std::memory_order_relaxed)) {
        if (FxTickFresh()) {
            const float scale = g_fovScale.load(std::memory_order_relaxed);
            if (std::fabs(scale - 1.0f) > 0.0005f) {
                float fov = *reinterpret_cast<const float*>(srcData);
                if (fov > 0.05f && fov < 175.0f) {
                    float zoomed = fov * scale;
                    return g_origSetProp(propTable, propEntry, &zoomed, 4);
                }
            }
        }
        return g_origSetProp(propTable, propEntry, srcData, sizeBytes);
    }

    // 2. Multi-axis Explosion Shockwave Camera Shake + Recoil Kick + Draw/Stow Shoulder Heave on ViewProj (4x4 matrix)
    if (sizeBytes == 64 && h == g_hashViewProj.load(std::memory_order_relaxed)) {
        if (FxTickFresh()) {
            const float amp = g_shakeAmp.load(std::memory_order_relaxed);
            const float kick = g_recoilKick.load(std::memory_order_relaxed);
            const float heaveX = g_heaveX.load(std::memory_order_relaxed);
            const float heaveY = g_heaveY.load(std::memory_order_relaxed);
            if (amp > 0.0002f || std::fabs(kick) > 0.001f || std::fabs(heaveX) > 0.0002f || std::fabs(heaveY) > 0.0002f) {
                float m[16];
                std::memcpy(m, srcData, 64);

                const float t = g_shakeTime.load(std::memory_order_relaxed);
                const float dx = amp * (0.65f * std::sin(t * 182.0f) + 0.35f * std::cos(t * 79.0f))
                               + heaveX;
                const float dy = amp * (0.60f * std::cos(t * 157.0f) + 0.40f * std::sin(t * 53.0f))
                               + kick * 0.032f + heaveY;

                m[12] += dx;
                m[13] += dy;
                m[3]  += dx * 0.15f;
                m[7]  += dy * 0.15f;

                return g_origSetProp(propTable, propEntry, m, 64);
            }
        }
        return g_origSetProp(propTable, propEntry, srcData, sizeBytes);
    }

    // 3. Dramatic brief impact Hitstop (DeltaTime scale dip)
    if (sizeBytes == 4 && h == g_hashDeltaTime.load(std::memory_order_relaxed)) {
        if (FxTickFresh()) {
            const float ts = g_timeScale.load(std::memory_order_relaxed);
            if (ts < 0.999f) {
                float dt = *reinterpret_cast<const float*>(srcData);
                if (dt > 0.0f && dt < 0.2f) {
                    float slowDt = dt * std::clamp(ts, 0.05f, 1.0f);
                    return g_origSetProp(propTable, propEntry, &slowDt, 4);
                }
            }
        }
        return g_origSetProp(propTable, propEntry, srcData, sizeBytes);
    }

    // 4. HDR White-Hot Detonation Exposure Flash on WhitePoint
    if (sizeBytes == 4 && h == g_hashWhitePoint.load(std::memory_order_relaxed)) {
        if (FxTickFresh()) {
            const float flash = g_blastFlash.load(std::memory_order_relaxed);
            if (flash > 0.01f) {
                float wp = *reinterpret_cast<const float*>(srcData);
                if (wp > 0.1f && wp < 100.0f) {
                    float modWp = wp * (1.0f - 0.38f * flash);
                    return g_origSetProp(propTable, propEntry, &modWp, 4);
                }
            }
        }
        return g_origSetProp(propTable, propEntry, srcData, sizeBytes);
    }

    return g_origSetProp(propTable, propEntry, srcData, sizeBytes);
}

bool InstallFindPropHook(HMODULE hExe) {
    uint8_t* target = ResolveHookTarget(
        hExe,
        kFindPropRva,
        kFindPropSig,
        sizeof(kFindPropSig) / sizeof(kFindPropSig[0]),
        "FindCameraProperty"
    );
    if (!target) return false;

    auto* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    std::memcpy(tramp, target, 17);
    WriteAbsJmp64(tramp + 17, target + 17);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    g_origFindProp = reinterpret_cast<FindPropFn>(tramp);

    uint8_t patch[17];
    WriteAbsJmp64(patch, reinterpret_cast<const void*>(&Hook_FindCameraProperty));
    patch[14] = 0x90; patch[15] = 0x90; patch[16] = 0x90;
    if (!PatchCodeBytes(target, patch, sizeof(patch))) return false;

    Log("[CameraHook] Installed FindCameraProperty hook at %p (trampoline %p)", target, tramp);
    return true;
}

bool InstallSetPropHook(HMODULE hExe) {
    uint8_t* target = ResolveHookTarget(
        hExe,
        kSetPropRva,
        kSetPropSig,
        sizeof(kSetPropSig) / sizeof(kSetPropSig[0]),
        "SetCameraProperty"
    );
    if (!target) return false;

    // First 15 bytes: 13 linear bytes + `74 3E` (je target + 15 + 0x3E)
    int8_t jeRel8 = static_cast<int8_t>(target[14]);
    uint8_t* jeTarget = (target + 15) + jeRel8;
    uint8_t* contTarget = target + 15;

    auto* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    std::memcpy(tramp, target, 13);
    tramp[13] = 0x75; tramp[14] = 0x0E; // jne +14 -> jump to contTarget jmp at offset 29
    WriteAbsJmp64(tramp + 15, jeTarget);
    WriteAbsJmp64(tramp + 29, contTarget);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    g_origSetProp = reinterpret_cast<SetPropFn>(tramp);

    uint8_t patch[15];
    WriteAbsJmp64(patch, reinterpret_cast<const void*>(&Hook_SetCameraProperty));
    patch[14] = 0x90;
    if (!PatchCodeBytes(target, patch, sizeof(patch))) return false;

    Log("[CameraHook] Installed SetCameraProperty hook at %p (trampoline %p)", target, tramp);
    return true;
}

} // namespace

bool InstallCameraHook(HMODULE hExe) {
    if (!g_listenerRegistered.exchange(true, std::memory_order_acq_rel)) {
        if (!AddModStateListener(&OnCameraModStateChanged)) {
            Log("[Camera] WARNING: failed to register mod state listener");
        }
    }
    if (!GetConfig().enableCameraHook) return true;
    bool a = InstallFindPropHook(hExe);
    bool b = InstallSetPropHook(hExe);
    return a && b;
}

// Cubic ease-in-out: zero velocity at both ends, so the FOV glides in/out with the shoulder pose.
inline float EaseInOutCubic(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return (t < 0.5f) ? (4.0f * t * t * t) : (1.0f - 0.5f * (-2.0f * t + 2.0f) * (-2.0f * t + 2.0f) * (-2.0f * t + 2.0f));
}

void UpdateCameraFx(float dtSec, bool aimHeld) {
    if (!ModEnabled()) {
        g_resetWorkerPending.store(false, std::memory_order_release);
        ClearCameraFxWorkerState();
        return;
    }
    if (g_resetWorkerPending.exchange(false, std::memory_order_acq_rel)) {
        g_adsProgress = 0.0f;
        g_scopeProgress = 0.0f;
        g_aimHeldSec = 0.0f;
        g_rpgAimHeldSec = 0.0f;
        g_recoilT = -1.0f;
        g_killCamT = -1.0f;
        g_slowSec = 0.0f;
        g_probe = AimCamProbe{};
        FxAimResetCameraPin();
    }

    const auto& cfg = GetConfig();
    dtSec = std::clamp(dtSec, 0.0005f, 0.05f);

    // ADS timeline (worker thread only). aimHeld = scope requested (bazooka in Aiming state or F8 preview).
    //   t=0                 : FOV starts easing (ease-in-out, AdsEnterMs) together with the shoulder blend
    //   t=ShoulderBlendMs   : shoulder pose is up -> PGO-7V scope starts fading in (ScopeFadeInMs)
    //   release             : scope fades out at once (ScopeFadeOutMs), FOV eases back (AdsExitMs)
    const bool want = aimHeld;
    g_aimHeldSec = want ? (g_aimHeldSec + dtSec) : 0.0f;

    float alpha = 0.0f;
    if (cfg.adsEnterMs <= 0 || cfg.adsExitMs <= 0) {
        // Legacy exponential smoothing (AdsEnterMs=0 or AdsExitMs=0)
        alpha = g_adsAlpha.load(std::memory_order_relaxed);
        const float target = want ? 1.0f : 0.0f;
        const float k = 1.0f - std::exp(-cfg.adsLerpSpeed * dtSec);
        alpha += (target - alpha) * k;
        if (alpha < 0.002f && target == 0.0f) alpha = 0.0f;
        if (alpha > 0.998f && target == 1.0f) alpha = 1.0f;
        g_adsProgress = alpha;
    } else {
        const float rate = want ? (1000.0f / static_cast<float>(cfg.adsEnterMs))
                                : (1000.0f / static_cast<float>(cfg.adsExitMs));
        g_adsProgress = std::clamp(g_adsProgress + (want ? rate : -rate) * dtSec, 0.0f, 1.0f);
        alpha = EaseInOutCubic(g_adsProgress);
    }
    g_adsAlpha.store(alpha, std::memory_order_relaxed);

    // Shoulder blend length: [Camera] ShoulderBlendMs, or (-1) the equip pose blend [Equip] AimBlendInMs
    const int shoulderMs = (cfg.shoulderBlendMs >= 0) ? cfg.shoulderBlendMs : std::max(0, cfg.aimBlendInMs);
    const bool scopeWanted = want && (g_aimHeldSec * 1000.0f >= static_cast<float>(shoulderMs));
    if (scopeWanted) {
        g_scopeProgress = (cfg.scopeFadeInMs <= 0)
            ? 1.0f
            : std::min(1.0f, g_scopeProgress + dtSec * 1000.0f / static_cast<float>(cfg.scopeFadeInMs));
    } else {
        g_scopeProgress = (cfg.scopeFadeOutMs <= 0)
            ? 0.0f
            : std::max(0.0f, g_scopeProgress - dtSec * 1000.0f / static_cast<float>(cfg.scopeFadeOutMs));
    }
    // The scope never shows more than the zoom has progressed (keeps exit fully in sync).
    const float scopeEased = g_scopeProgress * g_scopeProgress * (3.0f - 2.0f * g_scopeProgress);
    g_scopeAlpha.store(std::min(scopeEased, alpha), std::memory_order_relaxed);

    // Subtle ~3-degree weighty shoulder-lift / shoulder-drop micro-motion on Draw / Stow
    float heaveX = 0.0f;
    float heaveY = 0.0f;
    float fovBreath = 0.0f;
    if (g_heaveActive.load(std::memory_order_acquire)) {
        constexpr float kPi = 3.14159265f;
        const float dur = std::max(0.10f, g_heaveDuration.load(std::memory_order_relaxed));
        float elapsed = g_heaveElapsed.load(std::memory_order_relaxed) + dtSec;
        if (elapsed >= dur) {
            g_heaveActive.store(false, std::memory_order_relaxed);
            g_heaveElapsed.store(0.0f, std::memory_order_relaxed);
        } else {
            g_heaveElapsed.store(elapsed, std::memory_order_relaxed);
            const float u = std::clamp(elapsed / dur, 0.0f, 1.0f);
            const float sinPiU = std::sin(kPi * u);
            const float dir = g_heaveDir.load(std::memory_order_relaxed);
            if (dir >= 0.0f) {
                // Draw: brief grab dip -> strong ~3 deg heave onto right shoulder -> damped settle
                const float pitchNorm = sinPiU * std::sin(kPi * (u * 1.28f - 0.14f));
                const float swayNorm = sinPiU * sinPiU;
                heaveY = pitchNorm * 0.050f;
                heaveX = swayNorm * 0.022f;
                fovBreath = -0.016f * swayNorm;
            } else {
                // Stow: heavy downward drop off shoulder -> clean settle to neutral
                const float pitchNorm = -0.82f * sinPiU * (0.88f - 0.12f * std::cos(2.0f * kPi * u));
                const float swayNorm = -0.75f * sinPiU * sinPiU;
                heaveY = pitchNorm * 0.050f;
                heaveX = swayNorm * 0.022f;
                fovBreath = 0.012f * sinPiU * sinPiU;
            }
        }
    }
    g_heaveX.store(heaveX, std::memory_order_relaxed);
    g_heaveY.store(heaveY, std::memory_order_relaxed);

    const float s = alpha; // already eased (ease-in-out cubic)
    const float baseFovScale = 1.0f + (std::clamp(cfg.adsFovScale, 0.30f, 1.0f) - 1.0f) * s;
    // Kill-cam: brief FOV narrowing that follows the slow-mo envelope
    float killDepth = 0.0f;
    float killScale = 1.0f;
    if (g_killCamPending.exchange(false, std::memory_order_acq_rel)) g_killCamT = 0.0f;
    if (g_killCamT >= 0.0f) {
        const float tin = std::max(1, cfg.killCamRampInMs) * 0.001f;
        const float thold = std::max(0, cfg.killCamHoldMs) * 0.001f;
        const float tout = std::max(1, cfg.killCamRampOutMs) * 0.001f;
        const float t = g_killCamT;
        if (t < tin) {
            const float u = t / tin;
            killDepth = u * u * (3.0f - 2.0f * u);
        } else if (t < tin + thold) {
            killDepth = 1.0f;
        } else if (t < tin + thold + tout) {
            const float u = 1.0f - (t - tin - thold) / tout;
            killDepth = u * u * (3.0f - 2.0f * u);
        } else {
            g_killCamT = -1.0f;
        }
        if (g_killCamT >= 0.0f) g_killCamT += dtSec;
        if (!ModEnabled() || !cfg.killCam) {
            g_killCamT = -1.0f;
            killDepth = 0.0f;
        }
        killScale = 1.0f + (std::clamp(cfg.killCamTimeScale, 0.05f, 1.0f) - 1.0f) * killDepth;
    }
    g_killCamDepth.store(killDepth, std::memory_order_relaxed);
    const float killFov = -cfg.killCamFovPunch * killDepth;
    const float fovScale = std::clamp(baseFovScale + fovBreath + killFov, 0.30f, 1.05f);
    g_fovScale.store(fovScale, std::memory_order_relaxed);

    float amp = g_shakeAmp.load(std::memory_order_relaxed);
    if (amp > 0.0f) {
        const float decayRate = 4.2f / std::max(cfg.shakeDurationSec, 0.1f);
        amp *= std::exp(-decayRate * dtSec);
        if (amp < 0.0002f) amp = 0.0f;
        g_shakeAmp.store(amp, std::memory_order_relaxed);
        g_shakeTime.store(g_shakeTime.load(std::memory_order_relaxed) + dtSec, std::memory_order_relaxed);
    }

    // Launch recoil: kick(t) = p(t, 45 ms) - 0.22 * p(t - 80 ms, 120 ms), p(t,tau) = (t/tau) e^(1 - t/tau)
    // -> peaks at 45 ms, dips slightly below rest (muscle over-correction) around 200 ms, settles by ~1 s.
    if (g_recoilPending.exchange(false, std::memory_order_acq_rel)) g_recoilT = 0.0f;
    float kick = 0.0f;
    if (g_recoilT >= 0.0f) {
        g_recoilT += dtSec;
        auto pulse = [](float t, float tau) { return t <= 0.0f ? 0.0f : (t / tau) * std::exp(1.0f - t / tau); };
        kick = (pulse(g_recoilT, 0.045f) - 0.22f * pulse(g_recoilT - 0.08f, 0.12f)) * cfg.recoilPitch;
        if (g_recoilT > 1.2f || !ModEnabled()) {
            g_recoilT = -1.0f;
            kick = 0.0f;
        }
    }
    g_recoilKick.store(kick, std::memory_order_relaxed);

    float flash = g_blastFlash.load(std::memory_order_relaxed);
    if (flash > 0.0f) {
        flash *= std::exp(-7.5f * dtSec);
        if (flash < 0.002f) flash = 0.0f;
        g_blastFlash.store(flash, std::memory_order_relaxed);
    }

    // Overlay flash: fast attack already applied at trigger; ~110 ms time constant
    float sflash = g_screenFlash.load(std::memory_order_relaxed);
    if (sflash > 0.0f) {
        sflash *= std::exp(-9.0f * dtSec);
        if (sflash < 0.004f) sflash = 0.0f;
        g_screenFlash.store(sflash, std::memory_order_relaxed);
    }

    float hs = g_hitstopRem.load(std::memory_order_relaxed);
    float hitScale = 1.0f;
    if (hs > 0.0f) {
        hs = std::max(0.0f, hs - dtSec);
        g_hitstopRem.store(hs, std::memory_order_relaxed);
        hitScale = std::clamp(cfg.hitstopTimeScale, 0.05f, 1.0f);
    }
    // Drops are instant (hitstop punch); recoveries are slew-limited (4/s) so hitstop -> kill-cam
    // hand-overs and hitstop exits never "hiccup" fast-slow-fast.
    const float tsTarget = ModEnabled() ? std::min(hitScale, killScale) : 1.0f;
    float ts = g_timeScale.load(std::memory_order_relaxed);
    ts = (tsTarget <= ts) ? tsTarget : std::min(tsTarget, ts + 4.0f * dtSec);
    if (!(ts >= 0.0f) || !std::isfinite(ts)) ts = 1.0f;
    // Watchdog: hitstop (~65 ms) + kill-cam (~1 s) can never add up to 3 s of slow-mo. Anything longer is
    // a stuck state -> force everything back to neutral (time scale 1, kill-cam off, hitstop off).
    if (ts < 0.999f) {
        g_slowSec += dtSec;
        if (g_slowSec > kMaxSlowSec) {
            if (g_watchdogLogs.fetch_add(1, std::memory_order_relaxed) < 8) {
                Log("[Camera] watchdog: time scale %.2f for %.1f s -> forced back to 1.0 (kill-cam/hitstop cleared)",
                    ts, g_slowSec);
            }
            ts = 1.0f;
            g_killCamT = -1.0f;
            g_hitstopRem.store(0.0f, std::memory_order_relaxed);
            g_killCamDepth.store(0.0f, std::memory_order_relaxed);
            g_slowSec = 0.0f;
        }
    } else {
        g_slowSec = 0.0f;
    }
    if (!ModEnabled()) {
        g_resetWorkerPending.store(false, std::memory_order_release);
        ClearCameraFxWorkerState();
        return;
    }
    const ULONGLONG now = GetTickCount64();
    g_timeScale.store(ts, std::memory_order_relaxed);
    g_fxTickMs.store(now, std::memory_order_relaxed);

    // [Round 10] Main-scene aim camera pin & extended probe (real RPG aim only, excluding F8 director preview).
    const bool rpgAimHeld = aimHeld && IsBazookaScopeActive();
    g_rpgAimHeldSec = rpgAimHeld ? (g_rpgAimHeldSec + dtSec) : 0.0f;
    const uint32_t settleMs = static_cast<uint32_t>(cfg.adsEnterMs > 0 ? std::max(cfg.adsEnterMs, 350) : 350);
    const uint32_t heldMs = static_cast<uint32_t>(std::min(g_rpgAimHeldSec, 3600.0f) * 1000.0f);
    const uint32_t pinEp = FxAimUpdatePinControl(rpgAimHeld && cfg.aimCameraPin, heldMs, settleMs,
                                                static_cast<uint32_t>(std::max(150, cfg.adsExitMs)), now);
    AimCamProbeTick(dtSec, rpgAimHeld, static_cast<float>(settleMs) * 0.001f, ts, pinEp, now);
}

float UnboundAdsFovScale() {
    if (!ModEnabled() || !GetConfig().enableCameraHook || g_hashCameraFov.load(std::memory_order_relaxed) ||
        g_adsAlpha.load(std::memory_order_relaxed) <= 0.0f || !FxTickFresh()) return 1.0f;
    return g_fovScale.load(std::memory_order_relaxed);
}

void TriggerDrawStowMotion(bool isDrawing, float durationSec) {
    if (!ModEnabled()) return;
    g_heaveDir.store(isDrawing ? 1.0f : -1.0f, std::memory_order_relaxed);
    g_heaveDuration.store(std::clamp(durationSec, 0.15f, 2.0f), std::memory_order_relaxed);
    g_heaveElapsed.store(0.0f, std::memory_order_relaxed);
    g_heaveActive.store(true, std::memory_order_release);
}

void TriggerLaunchRecoil() {
    if (!ModEnabled()) return;
    g_recoilPending.store(true, std::memory_order_release);
    float cur = g_shakeAmp.load(std::memory_order_relaxed);
    const float launchShake = GetConfig().shakeStrength * 0.30f * std::min(1.0f, GetConfig().recoilPitch);
    if (launchShake > cur) {
        g_shakeAmp.store(launchShake, std::memory_order_relaxed);
        g_shakeTime.store(0.0f, std::memory_order_relaxed);
    }
}

void TriggerExplosionShake(float intensity01, bool hitstop) {
    if (!ModEnabled()) return;
    const auto& cfg = GetConfig();
    const float amp = cfg.shakeStrength * std::clamp(intensity01, 0.0f, 1.5f);
    if (amp > g_shakeAmp.load(std::memory_order_relaxed)) {
        g_shakeAmp.store(amp, std::memory_order_relaxed);
        g_shakeTime.store(0.0f, std::memory_order_relaxed);
    }
    if (hitstop && cfg.hitstopMs > 0) {
        g_hitstopRem.store(static_cast<float>(cfg.hitstopMs) / 1000.0f, std::memory_order_relaxed);
    }
}

void TriggerScreenFlash(float intensity01) {
    if (!ModEnabled()) return;
    const float f = std::clamp(intensity01, 0.0f, 1.0f);
    if (f > g_blastFlash.load(std::memory_order_relaxed)) g_blastFlash.store(f, std::memory_order_relaxed);
    if (f > g_screenFlash.load(std::memory_order_relaxed)) g_screenFlash.store(f, std::memory_order_relaxed);
}

void TriggerExplosionImpact() {
    if (!ModEnabled()) return;
    TriggerExplosionShake(1.0f, true);
    TriggerScreenFlash(1.0f);
}

bool TriggerKillCam() {
    const auto& cfg = GetConfig();
    if (!ModEnabled() || !cfg.killCam || !cfg.enableCameraHook) return false;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG lastMs = g_lastKillCamMs.load(std::memory_order_relaxed);
    if (lastMs != 0 && now - lastMs < static_cast<ULONGLONG>(std::max(0, cfg.killCamCooldownMs))) {
        return false;
    }
    g_lastKillCamMs.store(now, std::memory_order_relaxed);
    g_killCamPending.store(true, std::memory_order_release);
    return true;
}

CameraFxState GetCameraFxSnapshot() {
    if (!ModEnabled()) return CameraFxState{};
    CameraFxState st;
    st.adsAlpha         = g_adsAlpha.load(std::memory_order_relaxed);
    st.scopeAlpha       = g_scopeAlpha.load(std::memory_order_relaxed);
    st.fovScale         = g_fovScale.load(std::memory_order_relaxed);
    st.shakeAmplitude   = g_shakeAmp.load(std::memory_order_relaxed);
    st.shakeTime        = g_shakeTime.load(std::memory_order_relaxed);
    st.recoilKick       = g_recoilKick.load(std::memory_order_relaxed);
    st.blastFlash       = g_blastFlash.load(std::memory_order_relaxed);
    st.hitstopRemaining = g_hitstopRem.load(std::memory_order_relaxed);
    st.shoulderHeaveX   = g_heaveX.load(std::memory_order_relaxed);
    st.shoulderHeaveY   = g_heaveY.load(std::memory_order_relaxed);
    st.screenFlash      = g_screenFlash.load(std::memory_order_relaxed);
    st.killCam          = g_killCamDepth.load(std::memory_order_relaxed);
    st.timeScale        = g_timeScale.load(std::memory_order_relaxed);
    return st;
}

} // namespace rpg7
