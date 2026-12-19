#include "fx_aim.h"
#include "camera_hook.h"
#include "decap_hook.h"
#include "equip_hook.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace rpg7 {

namespace {

using CamCopyFn = void*(__fastcall*)(void* dst, const void* src);

// 0x140FDDBA0: 48 89 5C 24 08 | 57 | 48 83 EC 20 | 48 8B FA | 48 8D 41 10   (17 bytes, no RIP-relative)
constexpr uintptr_t kCamCopyRva = 0xFDDBA0;
constexpr int kCamCopySig[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xFA,
    0x48, 0x8D, 0x41, 0x10, 0x48, 0x8B, 0xD9, 0x4C, 0x8D, 0x42, 0x10
};
constexpr size_t kCamCopyStolen = 17;
constexpr uintptr_t kMainSceneCallerRva = 0x1430719; // 0x141430714 call in the main scene renderer

constexpr size_t kOffWorld = 0x170;    // rocket / actor world matrix (row 3 = position)
constexpr size_t kOffMotion = 0x1F0;   // motion matrix pre-multiplied in the straight-flight path
constexpr size_t kOffVel = 0xE0;       // local velocity (x, y, z, w)
constexpr size_t kOffHomeTarget = 0x150; // fallback homing target (no lock component)

CamCopyFn g_origCamCopy = nullptr;   // set once the hook is fully installed
void* volatile g_camTramp = nullptr;  // published before the target is patched
uintptr_t g_exeBase = 0;
std::atomic<bool> g_fxAimListenerAdded{false};

// [Round 10] Raised from 8 -> 32 (startup alone has 12+ callers, which evicted slots in round 9).
// Slot 0 is permanently reserved for kMainSceneCallerRva (0x1430719) so it can never be evicted.
constexpr int kMaxCallers = 32;
FxCamSnap g_cams[kMaxCallers] = {};
FxCamPinDiag g_pinDiag{};
SRWLOCK g_camLock = SRWLOCK_INIT;
std::atomic<unsigned> g_newCallerLogs{0};
std::atomic<bool> g_mainCallerLogged{false};

// [Round 10] Aim camera pin control (written on worker thread, read on render thread).
std::atomic<bool>      g_pinWantHeld{false};
std::atomic<uint32_t>  g_pinHeldMs{0};
std::atomic<uint32_t>  g_pinSettleMs{350};
std::atomic<uint32_t>  g_pinReleaseMs{150};
std::atomic<uint32_t>  g_pinEpisode{0};
std::atomic<uint32_t>  g_pinResetGen{0};
std::atomic<ULONGLONG> g_pinCtrlTickMs{0};
std::atomic<bool>      g_prevPinWant{false};
std::atomic<bool>      g_pinMayBeActive{false}; // lock-free fast skip when mod OFF / idle
constexpr ULONGLONG kPinCtrlFreshMs = 250;

enum class VpLayout : uint8_t { Invalid = 0, RowVec = 1, ColVec = 2 };
enum class PinPhase : uint8_t { Idle = 0, Holding = 1, Releasing = 2 };

struct PinRuntime {
    PinPhase    phase = PinPhase::Idle;
    uint32_t    episode = 0;
    uint32_t    resetGen = 0;
    void*       actor = nullptr;
    float       localOffset[3] = {}; // eye - playerPos projected onto normalized player (right, up, fwd)
    ULONGLONG   releaseStartMs = 0;
    float       worldOffset[3] = {};
    uint32_t    shoulderStartMs = 0;
    bool        engagedThisEpisode = false;
    bool        failedThisEpisode = false;
    const char* failReason = nullptr;
    bool        layoutLogged = false;
    uint32_t    failLogCount = 0;
};
PinRuntime g_pinRt;
SRWLOCK g_pinLock = SRWLOCK_INIT;

bool Fin(const float* v, int n) {
    for (int i = 0; i < n; ++i) {
        if (!std::isfinite(v[i])) return false;
    }
    return true;
}

float Dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

bool Norm3(float* v) {
    const float l = std::sqrt(Dot3(v, v));
    if (!(l > 1e-6f) || !std::isfinite(l)) return false;
    v[0] /= l; v[1] /= l; v[2] /= l;
    return true;
}

void Cross3(const float* a, const float* b, float* o) {
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}

float Dist3(const float* a, const float* b) {
    const float d[3] = {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
    return std::sqrt(Dot3(d, d));
}

// [Round 10] Safe read + rigid-transform validation of the player's world matrix (actor+0x170).
bool SafeReadPlayerFrame(void* actor, float outPos[3], float outBasis[3][3]) {
    if (!actor) return false;
    const auto addr = reinterpret_cast<uintptr_t>(actor) + kOffWorld;
    if (addr < 0x10000 || addr > 0x00007FFFFFFEFFFFull) return false;
    float m[16] = {};
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(addr), m, sizeof(m), &got) ||
        got != sizeof(m)) {
        return false;
    }
    if (!Fin(m, 16)) return false;
    if (std::fabs(m[12]) > 1e7f || std::fabs(m[13]) > 1e7f || std::fabs(m[14]) > 1e7f) return false;
    for (int r = 0; r < 3; ++r) {
        const float row[3] = {m[r * 4 + 0], m[r * 4 + 1], m[r * 4 + 2]};
        const float len = std::sqrt(Dot3(row, row));
        if (!(len >= 0.5f && len <= 2.0f) || !std::isfinite(len)) return false;
        outBasis[r][0] = row[0] / len;
        outBasis[r][1] = row[1] / len;
        outBasis[r][2] = row[2] / len;
    }
    if (std::fabs(Dot3(outBasis[0], outBasis[1])) > 0.08f ||
        std::fabs(Dot3(outBasis[0], outBasis[2])) > 0.08f ||
        std::fabs(Dot3(outBasis[1], outBasis[2])) > 0.08f) {
        return false;
    }
    outPos[0] = m[12];
    outPos[1] = m[13];
    outPos[2] = m[14];
    return true;
}

bool CheckVpMatchesEyeAt(const float vp[16], const float eye[3], const float at[3], bool rowVec) {
    if (!Fin(vp, 16) || !Fin(eye, 3) || !Fin(at, 3)) return false;
    const float dist = Dist3(eye, at);
    if (!(dist > 1e-2f) || !std::isfinite(dist)) return false;

    float l0 = 0.0f, l1 = 0.0f, l3 = 0.0f;
    float ce[4] = {}, ca[4] = {};
    if (rowVec) {
        const float c0[3] = {vp[0], vp[4], vp[8]};
        const float c1[3] = {vp[1], vp[5], vp[9]};
        const float c3[3] = {vp[3], vp[7], vp[11]};
        l0 = std::sqrt(Dot3(c0, c0));
        l1 = std::sqrt(Dot3(c1, c1));
        l3 = std::sqrt(Dot3(c3, c3));
        for (int c = 0; c < 4; ++c) {
            ce[c] = eye[0] * vp[0 + c] + eye[1] * vp[4 + c] + eye[2] * vp[8 + c] + vp[12 + c];
            ca[c] = at[0] * vp[0 + c] + at[1] * vp[4 + c] + at[2] * vp[8 + c] + vp[12 + c];
        }
    } else {
        const float r0[3] = {vp[0], vp[1], vp[2]};
        const float r1[3] = {vp[4], vp[5], vp[6]};
        const float r3[3] = {vp[12], vp[13], vp[14]};
        l0 = std::sqrt(Dot3(r0, r0));
        l1 = std::sqrt(Dot3(r1, r1));
        l3 = std::sqrt(Dot3(r3, r3));
        for (int r = 0; r < 4; ++r) {
            ce[r] = vp[r * 4 + 0] * eye[0] + vp[r * 4 + 1] * eye[1] + vp[r * 4 + 2] * eye[2] + vp[r * 4 + 3];
            ca[r] = vp[r * 4 + 0] * at[0] + vp[r * 4 + 1] * at[1] + vp[r * 4 + 2] * at[2] + vp[r * 4 + 3];
        }
    }
    if (!(l0 > 1e-4f) || !(l1 > 1e-4f) || !(l3 > 1e-4f)) return false; // rejects orthographic / degenerate
    const float eyeScale = std::max(1.0f, std::sqrt(Dot3(eye, eye)));
    const float wAt = std::fabs(ca[3]);
    if (!(wAt > 0.5f * dist * l3)) return false;
    if (std::fabs(ce[3]) > std::max(0.05f, 1e-4f * eyeScale * l3)) return false;
    if (std::fabs(ce[3]) > 0.05f * wAt) return false;
    if (std::fabs(ce[0]) > std::max(0.15f, 1e-3f * eyeScale * l0)) return false;
    if (std::fabs(ce[1]) > std::max(0.15f, 1e-3f * eyeScale * l1)) return false;
    if (std::fabs(ca[0] / ca[3]) > 0.15f) return false;
    if (std::fabs(ca[1] / ca[3]) > 0.15f) return false;
    return true;
}

VpLayout DetectVpLayout(const float vp[16], const float eye[3], const float at[3]) {
    // [Round 10 review] a matrix that fits both layouts is ambiguous -> no pin this frame (never guess)
    const bool rowOk = CheckVpMatchesEyeAt(vp, eye, at, true);
    const bool colOk = CheckVpMatchesEyeAt(vp, eye, at, false);
    if (rowOk && !colOk) return VpLayout::RowVec;
    if (colOk && !rowOk) return VpLayout::ColVec;
    return VpLayout::Invalid;
}

void TranslateVp(const float vp[16], const float d[3], bool rowVec, float out[16]) {
    std::memcpy(out, vp, 64);
    if (rowVec) {
        for (int c = 0; c < 4; ++c) {
            out[12 + c] -= d[0] * vp[0 + c] + d[1] * vp[4 + c] + d[2] * vp[8 + c];
        }
    } else {
        for (int r = 0; r < 4; ++r) {
            out[r * 4 + 3] -= d[0] * vp[r * 4 + 0] + d[1] * vp[r * 4 + 1] + d[2] * vp[r * 4 + 2];
        }
    }
}

bool Orthonormal3x3(const float m[16]) {
    float r[3][3];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) r[i][j] = m[i * 4 + j];
        const float l = std::sqrt(Dot3(r[i], r[i]));
        if (!(l > 0.98f && l < 1.02f)) return false;
    }
    return std::fabs(Dot3(r[0], r[1])) < 0.02f &&
           std::fabs(Dot3(r[0], r[2])) < 0.02f &&
           std::fabs(Dot3(r[1], r[2])) < 0.02f;
}

bool IsViewMatrix(const float m[16], const float eye[3], const float at[3], bool rowVec) {
    if (!Fin(m, 16) || !Orthonormal3x3(m)) return false;
    const float dist = Dist3(eye, at);
    if (!(dist > 1e-2f)) return false;
    const float eyeScale = std::max(1.0f, std::sqrt(Dot3(eye, eye)));
    const float tol = std::max(0.5f, 1e-3f * eyeScale);
    float ve[3] = {}, va[3] = {};
    if (rowVec) {
        if (std::fabs(m[3]) > 1e-3f || std::fabs(m[7]) > 1e-3f ||
            std::fabs(m[11]) > 1e-3f || std::fabs(m[15] - 1.0f) > 1e-3f) return false;
        for (int c = 0; c < 3; ++c) {
            ve[c] = eye[0] * m[0 + c] + eye[1] * m[4 + c] + eye[2] * m[8 + c] + m[12 + c];
            va[c] = at[0] * m[0 + c] + at[1] * m[4 + c] + at[2] * m[8 + c] + m[12 + c];
        }
    } else {
        if (std::fabs(m[12]) > 1e-3f || std::fabs(m[13]) > 1e-3f ||
            std::fabs(m[14]) > 1e-3f || std::fabs(m[15] - 1.0f) > 1e-3f) return false;
        for (int r = 0; r < 3; ++r) {
            ve[r] = m[r * 4 + 0] * eye[0] + m[r * 4 + 1] * eye[1] + m[r * 4 + 2] * eye[2] + m[r * 4 + 3];
            va[r] = m[r * 4 + 0] * at[0] + m[r * 4 + 1] * at[1] + m[r * 4 + 2] * at[2] + m[r * 4 + 3];
        }
    }
    return std::fabs(ve[0]) < tol && std::fabs(ve[1]) < tol && std::fabs(ve[2]) < tol &&
           std::fabs(va[0]) < 0.1f * dist && std::fabs(va[1]) < 0.1f * dist &&
           std::fabs(va[2]) > 0.9f * dist;
}

void TranslateViewMatrix(const float m[16], const float d[3], bool rowVec, float out[16]) {
    std::memcpy(out, m, 64);
    if (rowVec) {
        for (int c = 0; c < 3; ++c) {
            out[12 + c] -= d[0] * m[0 + c] + d[1] * m[4 + c] + d[2] * m[8 + c];
        }
    } else {
        for (int r = 0; r < 3; ++r) {
            out[r * 4 + 3] -= d[0] * m[r * 4 + 0] + d[1] * m[r * 4 + 1] + d[2] * m[r * 4 + 2];
        }
    }
}

bool IsInvViewMatrix(const float m[16], const float eye[3], const float fwd[3], bool rowVec) {
    if (!Fin(m, 16) || !Orthonormal3x3(m)) return false;
    const float eyeScale = std::max(1.0f, std::sqrt(Dot3(eye, eye)));
    const float tol = std::max(0.5f, 1e-3f * eyeScale);
    if (rowVec) {
        if (std::fabs(m[3]) > 1e-3f || std::fabs(m[7]) > 1e-3f ||
            std::fabs(m[11]) > 1e-3f || std::fabs(m[15] - 1.0f) > 1e-3f) return false;
        if (std::fabs(m[12] - eye[0]) > tol || std::fabs(m[13] - eye[1]) > tol ||
            std::fabs(m[14] - eye[2]) > tol) return false;
        const float zAxis[3] = {m[8], m[9], m[10]};
        return std::fabs(Dot3(zAxis, fwd)) > 0.98f;
    }
    if (std::fabs(m[12]) > 1e-3f || std::fabs(m[13]) > 1e-3f ||
        std::fabs(m[14]) > 1e-3f || std::fabs(m[15] - 1.0f) > 1e-3f) return false;
    if (std::fabs(m[3] - eye[0]) > tol || std::fabs(m[7] - eye[1]) > tol ||
        std::fabs(m[11] - eye[2]) > tol) return false;
    const float zAxis[3] = {m[2], m[6], m[10]};
    return std::fabs(Dot3(zAxis, fwd)) > 0.98f;
}

void TranslateInvViewMatrix(const float m[16], const float d[3], bool rowVec, float out[16]) {
    std::memcpy(out, m, 64);
    if (rowVec) {
        out[12] += d[0]; out[13] += d[1]; out[14] += d[2];
    } else {
        out[3] += d[0]; out[7] += d[1]; out[11] += d[2];
    }
}

bool MatMulIsIdentity(const float a[16], const float b[16], float tol) {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            const float v = a[r * 4 + 0] * b[0 + c] + a[r * 4 + 1] * b[4 + c] +
                            a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
            const float want = (r == c) ? 1.0f : 0.0f;
            if (!std::isfinite(v) || std::fabs(v - want) > tol) return false;
        }
    }
    return true;
}

bool IsInvVpMatrix(const float vp[16], const float m[16]) {
    if (!Fin(m, 16)) return false;
    return MatMulIsIdentity(vp, m, 2e-2f) && MatMulIsIdentity(m, vp, 2e-2f);
}

void TranslateInvVpMatrix(const float m[16], const float d[3], bool rowVec, float out[16]) {
    std::memcpy(out, m, 64);
    if (rowVec) {
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 3; ++c) out[r * 4 + c] += m[r * 4 + 3] * d[c];
        }
    } else {
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) out[r * 4 + c] += d[r] * m[12 + c];
        }
    }
}

struct PinApplyResult {
    uint32_t    episode = 0;
    bool        pinActive = false;
    bool        engagedEver = false;
    bool        failed = false;
    const char* failReason = nullptr;
};

// [Round 10] Main-scene-only camera eye pin. Modifies dst (never src) by a pure camera translation d,
// keeping eye offset constant in the player's local frame while mouse look (at - eye) stays untouched.
PinApplyResult ApplyMainSceneCameraPin(
    uint8_t* dst, const void* src, VpLayout layout, ULONGLONG now,
    const float rawEye[3], const float rawAt[3], const float rawVp[16],
    float shownEye[3], float shownAt[3], float shownVp[16]
) {
    PinApplyResult res{};
    if (!ModEnabled() || !GetConfig().aimCameraPin || dst == src) {
        if (g_pinMayBeActive.load(std::memory_order_acquire)) {
            AcquireSRWLockExclusive(&g_pinLock);
            g_pinRt.phase = PinPhase::Idle;
            g_pinRt.actor = nullptr;
            g_pinMayBeActive.store(false, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_pinLock);
        }
        return res;
    }

    const ULONGLONG ctrlMs = g_pinCtrlTickMs.load(std::memory_order_acquire);
    const bool ctrlFresh = (ctrlMs != 0 && now >= ctrlMs && now - ctrlMs <= kPinCtrlFreshMs);
    const bool wantHeld = ctrlFresh && g_pinWantHeld.load(std::memory_order_acquire);
    const uint32_t ep = g_pinEpisode.load(std::memory_order_acquire);
    const uint32_t heldMs = g_pinHeldMs.load(std::memory_order_relaxed);
    const uint32_t settleMs = g_pinSettleMs.load(std::memory_order_relaxed);
    const uint32_t releaseMs = g_pinReleaseMs.load(std::memory_order_relaxed);
    const uint32_t resetGen = g_pinResetGen.load(std::memory_order_acquire);

    // Fast path outside aim & release: zero ReadProcessMemory, zero lock when already Idle.
    if (!wantHeld && !g_pinMayBeActive.load(std::memory_order_acquire)) {
        return res;
    }
    if (!wantHeld) {
        AcquireSRWLockShared(&g_pinLock);
        const bool idle = (g_pinRt.phase == PinPhase::Idle && g_pinRt.resetGen == resetGen);
        res.episode = g_pinRt.episode;
        res.engagedEver = g_pinRt.engagedThisEpisode;
        res.failed = g_pinRt.failedThisEpisode;
        res.failReason = g_pinRt.failReason;
        ReleaseSRWLockShared(&g_pinLock);
        if (idle) return res;
    }

    bool doLogEngage = false;
    bool doLogFail = false;
    const char* logFailWhy = nullptr;
    uint32_t logEp = 0;
    float logOff[3] = {};
    float logDist = 0.0f;
    size_t logViewOff = 0, logInvViewOff = 0, logInvVpOff = 0;

    AcquireSRWLockExclusive(&g_pinLock);
    PinRuntime& s = g_pinRt;
    if (s.resetGen != resetGen || !ctrlFresh) {
        s.phase = PinPhase::Idle;
        s.resetGen = resetGen;
        s.actor = nullptr;
        g_pinMayBeActive.store(false, std::memory_order_release);
    }

    auto failEpisode = [&](const char* why) {
        s.phase = PinPhase::Idle;
        s.failedThisEpisode = true;
        s.failReason = why;
        g_pinMayBeActive.store(false, std::memory_order_release);
        if (s.failLogCount < 8) {
            ++s.failLogCount;
            doLogFail = true;
            logFailWhy = why;
            logEp = ep;
        }
    };

    // Start of a new aim episode: if a previous release is still easing out and heldMs < settleMs,
    // let the release finish cleanly before switching to the new episode's capture.
    if (wantHeld && ep != s.episode && (s.phase != PinPhase::Releasing || heldMs >= settleMs)) {
        s.phase = PinPhase::Idle;
        s.episode = ep;
        s.actor = nullptr;
        s.engagedThisEpisode = false;
        s.failedThisEpisode = false;
        s.failReason = nullptr;
        g_pinMayBeActive.store(false, std::memory_order_release);
    }

    res.episode = s.episode;
    if (wantHeld && s.episode == ep && s.failedThisEpisode) {
        res.engagedEver = s.engagedThisEpisode;
        res.failed = true;
        res.failReason = s.failReason;
        ReleaseSRWLockExclusive(&g_pinLock);
        return res;
    }

    // Secondary non-perspective / UI / ortho pass inside 0x141430590: skip without altering pin state.
    if (layout == VpLayout::Invalid) {
        res.engagedEver = s.engagedThisEpisode;
        res.failed = s.failedThisEpisode;
        res.failReason = s.failReason;
        ReleaseSRWLockExclusive(&g_pinLock);
        return res;
    }
    const bool rowVec = (layout == VpLayout::RowVec);

    // Let the ground host turn first, then ease from the live camera into
    // the shoulder position during ADS. Air aim retains the native offset.
    if (wantHeld && s.episode == ep && s.phase == PinPhase::Idle) {
        const bool ground = IsGroundAimLockEligible();
        if (heldMs < (ground ? 100u : settleMs)) {
            res.engagedEver = s.engagedThisEpisode;
            ReleaseSRWLockExclusive(&g_pinLock);
            return res;
        }
        void* actor = GetLastKnownPlayerActor();
        float pPos[3] = {}, pBasis[3][3] = {};
        if (!SafeReadPlayerFrame(actor, pPos, pBasis)) {
            failEpisode("player matrix unreadable/invalid");
            res.failed = true;
            res.failReason = s.failReason;
            ReleaseSRWLockExclusive(&g_pinLock);
            if (doLogFail) Log("[AimCam] pin skipped (ep=%u): %s", logEp, logFailWhy);
            return res;
        }
        const float distPl = Dist3(rawEye, pPos);
        if (distPl < 10.0f || distPl > 3000.0f) {
            // Not the player's gameplay camera (e.g. distant/menu camera): skip without poisoning episode.
            res.engagedEver = s.engagedThisEpisode;
            ReleaseSRWLockExclusive(&g_pinLock);
            return res;
        }
        const float rel[3] = {rawEye[0] - pPos[0], rawEye[1] - pPos[1], rawEye[2] - pPos[2]};
        s.localOffset[0] = Dot3(rel, pBasis[0]);
        s.localOffset[1] = Dot3(rel, pBasis[1]);
        s.localOffset[2] = Dot3(rel, pBasis[2]);
        float look[3] = {rawAt[0] - rawEye[0], rawAt[1] - rawEye[1], rawAt[2] - rawEye[2]};
        s.shoulderStartMs = 0;
        // [Round 12 review] Compare yaw only: aiming up at a titan's nape (pitch > 32 deg) must still get the shoulder pose.
        const bool lookOk = Norm3(look);
        const float lookX = Dot3(look, pBasis[0]), lookZ = Dot3(look, pBasis[2]);
        const float lookPlanar = std::sqrt(lookX * lookX + lookZ * lookZ);
        if (ground && heldMs < settleMs && lookOk && lookPlanar > 0.1f && lookZ > 0.85f * lookPlanar &&
            s.localOffset[2] < -120.0f && distPl < 800.0f) {
            // Preserve the game's shoulder side. Keep the head and raised
            // arms outside the narrow sight even during the fire animation.
            s.localOffset[0] = s.localOffset[0] > 0.0f ? 55.0f : -55.0f;
            s.localOffset[1] = 155.0f;
            s.localOffset[2] = -90.0f;
            s.shoulderStartMs = heldMs;
        } else if (heldMs < settleMs) {
            ReleaseSRWLockExclusive(&g_pinLock);
            return res;
        }
        s.actor = actor;
        std::memcpy(s.worldOffset, rel, sizeof(rel));
        s.phase = PinPhase::Holding;
        s.engagedThisEpisode = true;
        g_pinMayBeActive.store(true, std::memory_order_release);
        res.pinActive = true;
        res.engagedEver = true;

        if (!s.layoutLogged) {
            s.layoutLogged = true;
            doLogEngage = true;
            logEp = ep;
            std::memcpy(logOff, s.localOffset, 12);
            logDist = std::sqrt(Dot3(s.localOffset, s.localOffset));
            float fwd[3] = {rawAt[0] - rawEye[0], rawAt[1] - rawEye[1], rawAt[2] - rawEye[2]};
            const bool fwdOk = Norm3(fwd);
            constexpr size_t kMatSlots[] = {0x40, 0x80, 0xC0};
            for (size_t off : kMatSlots) {
                float cand[16];
                std::memcpy(cand, dst + off, 64);
                if (!logViewOff && IsViewMatrix(cand, rawEye, rawAt, rowVec)) logViewOff = off;
                else if (!logInvViewOff && fwdOk && IsInvViewMatrix(cand, rawEye, fwd, rowVec)) logInvViewOff = off;
            }
            constexpr size_t kInvVpSlots[] = {0x40, 0x80, 0xC0, 0x140, 0x150, 0x160, 0x170, 0x180, 0x190};
            for (size_t off : kInvVpSlots) {
                if (off == logViewOff || off == logInvViewOff) continue;
                float cand[16];
                std::memcpy(cand, dst + off, 64);
                if (IsInvVpMatrix(rawVp, cand)) { logInvVpOff = off; break; }
            }
        }
        ReleaseSRWLockExclusive(&g_pinLock);
        if (doLogEngage) {
            char vBuf[24] = "none", ivBuf[24] = "none", ivpBuf[24] = "none";
            if (logViewOff) std::snprintf(vBuf, sizeof(vBuf), "0x%llX", static_cast<unsigned long long>(logViewOff));
            if (logInvViewOff) std::snprintf(ivBuf, sizeof(ivBuf), "0x%llX", static_cast<unsigned long long>(logInvViewOff));
            if (logInvVpOff) std::snprintf(ivpBuf, sizeof(ivpBuf), "0x%llX", static_cast<unsigned long long>(logInvVpOff));
            Log("[AimCam] pin engaged (ep=%u): localOffset=(%.1f, %.1f, %.1f) dist=%.1f cm layout=%s "
                "(VP@0x100 View=%s InvView=%s InvVP=%s)",
                logEp, logOff[0], logOff[1], logOff[2], logDist,
                rowVec ? "rowVec" : "colVec", vBuf, ivBuf, ivpBuf);
        }
        return res;
    }

    // Active Holding or smooth Releasing.
    if (s.phase == PinPhase::Holding || s.phase == PinPhase::Releasing) {
        if (!wantHeld && s.phase == PinPhase::Holding) {
            s.phase = PinPhase::Releasing;
            s.releaseStartMs = now;
        }
        void* actor = GetLastKnownPlayerActor();
        if (!actor || actor != s.actor) {
            s.phase = PinPhase::Idle;
            s.actor = nullptr;
            g_pinMayBeActive.store(false, std::memory_order_release);
            res.engagedEver = s.engagedThisEpisode;
            ReleaseSRWLockExclusive(&g_pinLock);
            return res;
        }
        float pPos[3] = {}, pBasis[3][3] = {};
        if (!SafeReadPlayerFrame(actor, pPos, pBasis)) {
            failEpisode("player matrix lost during hold");
            res.engagedEver = s.engagedThisEpisode;
            res.failed = true;
            res.failReason = s.failReason;
            ReleaseSRWLockExclusive(&g_pinLock);
            if (doLogFail) Log("[AimCam] pin dropped (ep=%u): %s", logEp, logFailWhy);
            return res;
        }
        if (Dist3(rawEye, pPos) > 20000.0f) {
            // Unrelated distant camera pass inside the same caller loop.
            res.engagedEver = s.engagedThisEpisode;
            ReleaseSRWLockExclusive(&g_pinLock);
            return res;
        }

        float w = 1.0f;
        if (s.phase == PinPhase::Holding && s.shoulderStartMs && heldMs < settleMs) {
            const float span = static_cast<float>(settleMs) - s.shoulderStartMs;
            const float u = std::clamp((static_cast<float>(heldMs) - s.shoulderStartMs) / std::max(1.0f, span),
                                       0.0f, 1.0f);
            w = u * u * (3.0f - 2.0f * u);
        } else if (s.phase == PinPhase::Releasing) {
            const float elapsed = (now >= s.releaseStartMs) ? static_cast<float>(now - s.releaseStartMs) : 0.0f;
            const float dur = static_cast<float>(std::max<uint32_t>(1, releaseMs));
            const float u = std::clamp(elapsed / dur, 0.0f, 1.0f);
            if (u >= 1.0f) {
                s.phase = PinPhase::Idle;
                g_pinMayBeActive.store(false, std::memory_order_release);
                res.engagedEver = s.engagedThisEpisode;
                ReleaseSRWLockExclusive(&g_pinLock);
                Log("[AimCam] release complete (ep=%u, %.0f ms, correction=0)", res.episode, elapsed);
                return res;
            }
            w = 1.0f - (u * u * (3.0f - 2.0f * u));
        }

        // Ease out from the last world-space offset, independent of any sudden
        // actor turn when movement resumes or the idle action takes over.
        float d[3];
        for (int k = 0; k < 3; ++k) {
            if (s.phase == PinPhase::Holding) {
                const float target = s.localOffset[0] * pBasis[0][k] +
                                     s.localOffset[1] * pBasis[1][k] + s.localOffset[2] * pBasis[2][k];
                d[k] = (pPos[k] + target - rawEye[k]) * w;
                s.worldOffset[k] = rawEye[k] + d[k] - pPos[k];
            } else {
                d[k] = (pPos[k] + s.worldOffset[k] - rawEye[k]) * w;
            }
        }
        const float dLen = std::sqrt(Dot3(d, d));
        if (!Fin(d, 3) || !std::isfinite(dLen) || dLen > 20000.0f) {
            failEpisode("computed pin delta implausible");
            res.engagedEver = s.engagedThisEpisode;
            res.failed = true;
            res.failReason = s.failReason;
            ReleaseSRWLockExclusive(&g_pinLock);
            if (doLogFail) Log("[AimCam] pin dropped (ep=%u): %s", logEp, logFailWhy);
            return res;
        }

        if (dLen > 1e-4f) {
            const float newEye[3] = {rawEye[0] + d[0], rawEye[1] + d[1], rawEye[2] + d[2]};
            const float newAt[3]  = {rawAt[0] + d[0],  rawAt[1] + d[1],  rawAt[2] + d[2]};
            float newVp[16];
            TranslateVp(rawVp, d, rowVec, newVp);
            if (!CheckVpMatchesEyeAt(newVp, newEye, newAt, rowVec)) {
                failEpisode("post-translation ViewProj check failed");
                res.engagedEver = s.engagedThisEpisode;
                res.failed = true;
                res.failReason = s.failReason;
                ReleaseSRWLockExclusive(&g_pinLock);
                if (doLogFail) Log("[AimCam] pin dropped (ep=%u): %s", logEp, logFailWhy);
                return res;
            }

            // Detect & prepare matching View / InvView / InvViewProj in dst before committing anything.
            float fwd[3] = {rawAt[0] - rawEye[0], rawAt[1] - rawEye[1], rawAt[2] - rawEye[2]};
            const bool fwdOk = Norm3(fwd);
            size_t viewOff = 0, invViewOff = 0, invVpOff = 0;
            float newView[16] = {}, newInvView[16] = {}, newInvVp[16] = {};

            constexpr size_t kMatSlots[] = {0x40, 0x80, 0xC0};
            for (size_t off : kMatSlots) {
                float cand[16];
                std::memcpy(cand, dst + off, 64);
                if (!viewOff && IsViewMatrix(cand, rawEye, rawAt, rowVec)) {
                    TranslateViewMatrix(cand, d, rowVec, newView);
                    if (Fin(newView, 16)) viewOff = off;
                } else if (!invViewOff && fwdOk && IsInvViewMatrix(cand, rawEye, fwd, rowVec)) {
                    TranslateInvViewMatrix(cand, d, rowVec, newInvView);
                    if (Fin(newInvView, 16)) invViewOff = off;
                }
            }
            constexpr size_t kInvVpSlots[] = {0x40, 0x80, 0xC0, 0x140, 0x150, 0x160, 0x170, 0x180, 0x190};
            for (size_t off : kInvVpSlots) {
                if (off == viewOff || off == invViewOff) continue;
                float cand[16];
                std::memcpy(cand, dst + off, 64);
                if (IsInvVpMatrix(rawVp, cand)) {
                    TranslateInvVpMatrix(cand, d, rowVec, newInvVp);
                    if (Fin(newInvVp, 16)) { invVpOff = off; break; }
                }
            }

            // Commit to dst (main scene copy only; src is never touched).
            std::memcpy(dst + 0x10, newEye, 12);
            std::memcpy(dst + 0x20, newAt, 12);
            std::memcpy(dst + 0x100, newVp, 64);
            if (viewOff) std::memcpy(dst + viewOff, newView, 64);
            if (invViewOff) std::memcpy(dst + invViewOff, newInvView, 64);
            if (invVpOff) std::memcpy(dst + invVpOff, newInvVp, 64);

            std::memcpy(shownEye, newEye, 12);
            std::memcpy(shownAt, newAt, 12);
            std::memcpy(shownVp, newVp, 64);
        }

        res.pinActive = true;
        res.engagedEver = s.engagedThisEpisode;
    }

    ReleaseSRWLockExclusive(&g_pinLock);
    return res;
}

void OnFxAimModStateChanged(bool on) {
    if (!on) FxAimResetCameraPin();
}

// Some builds only bind DeltaTime. Zoom the verified row-vector scene copy
// when we can identify BOTH the projection and its product with the view.
// No changes to the engine's source camera or to overlay/UI passes.
void ApplyAdsZoom(uint8_t* dst, FxCamSnap& cam) {
    const float scale = UnboundAdsFovScale();
    if (!(scale >= 0.30f && scale < 0.9999f)) return;
    float view[16], proj[16] = {};
    std::memcpy(view, dst + 0x40, sizeof(view));
    if (!IsViewMatrix(view, cam.eye, cam.at, true)) return;
    // The observed layout has no inverse VP. Don't leave a stale inverse
    // in another layout by updating only the forward matrices there.
    for (size_t off : {0x80, 0xC0, 0x140, 0x150, 0x160, 0x170, 0x180, 0x190}) {
        float candidate[16];
        std::memcpy(candidate, dst + off, sizeof(candidate));
        if (IsInvVpMatrix(cam.viewProj, candidate)) return;
    }
    size_t projOff = 0;
    for (size_t off : {0x80, 0xC0}) {
        float p[16];
        std::memcpy(p, dst + off, sizeof(p));
        if (!Fin(p, 16) || std::fabs(p[15]) > 1e-5f || std::fabs(std::fabs(p[11]) - 1.0f) > 1e-4f ||
            p[0] <= 0.0f || p[5] < 0.5f || p[5] > 10.0f) continue;
        bool match = true;
        for (int i = 0; i < 16; ++i) {
            float v = 0.0f;
            for (int k = 0; k < 4; ++k) v += view[(i / 4) * 4 + k] * p[k * 4 + i % 4];
            if (!(std::fabs(v - cam.viewProj[i]) <= 0.001f + 1e-5f * std::fabs(v))) match = false;
        }
        if (!match) continue;
        if (projOff) return;
        projOff = off;
        std::memcpy(proj, p, sizeof(proj));
    }
    if (!projOff) return;
    const float gain = 1.0f / (proj[5] * std::tan(scale * std::atan(1.0f / proj[5])));
    float vp[16];
    std::memcpy(vp, cam.viewProj, sizeof(vp));
    for (int i = 0; i < 16; ++i) {
        if (i % 4 < 2) {
            vp[i] *= gain;
            proj[i] *= gain;
        }
    }
    if (!Fin(proj, 16) || !CheckVpMatchesEyeAt(vp, cam.eye, cam.at, true)) return;
    std::memcpy(dst + projOff, proj, sizeof(proj));
    std::memcpy(dst + 0x100, vp, sizeof(vp));
    std::memcpy(cam.viewProj, vp, sizeof(vp));
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) Log("[AimCam] ADS zoom via scene projection +0x%X", unsigned(projOff));
}

void* __fastcall Hook_CamCopy(void* dst, const void* src) {
    void* ret = reinterpret_cast<CamCopyFn>(g_camTramp)(dst, src);
    if (!dst || !src || !g_exeBase) return ret;
    const auto ra = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    const uintptr_t rva = ra - g_exeBase;
    const auto* s = static_cast<const uint8_t*>(src);
    float rawEye[3], rawAt[3], rawVp[16];
    std::memcpy(rawEye, s + 0x10, 12);
    std::memcpy(rawAt, s + 0x20, 12);
    std::memcpy(rawVp, s + 0x100, 64);
    if (!Fin(rawEye, 3) || !Fin(rawAt, 3)) return ret;

    const ULONGLONG now = GetTickCount64();
    FxCamSnap snap{};
    std::memcpy(snap.eye, rawEye, 12);
    std::memcpy(snap.at, rawAt, 12);
    std::memcpy(snap.viewProj, rawVp, 64);
    snap.ms = now;
    snap.callerRva = rva;

    if (rva == kMainSceneCallerRva) {
        const VpLayout layout = DetectVpLayout(rawVp, rawEye, rawAt);
        const PinApplyResult pr = ApplyMainSceneCameraPin(
            static_cast<uint8_t*>(dst), src, layout, now,
            rawEye, rawAt, rawVp, snap.eye, snap.at, snap.viewProj);
        if (dst != src && layout == VpLayout::RowVec && !pr.failed)
            ApplyAdsZoom(static_cast<uint8_t*>(dst), snap);

        AcquireSRWLockExclusive(&g_camLock);
        // Protect a fresh perspective main-scene snapshot in slot 0 from secondary ortho/UI passes in 0x141430590.
        const bool existingFresh = (g_cams[0].ms != 0 && now >= g_cams[0].ms && now - g_cams[0].ms < 500);
        if (layout != VpLayout::Invalid || !existingFresh) {
            snap.hits = g_cams[0].hits + 1;
            g_cams[0] = snap;
            if (layout != VpLayout::Invalid) {
                g_pinDiag.valid = true;
                g_pinDiag.pinActive = pr.pinActive;
                if (pr.episode != 0) {
                    g_pinDiag.episode = pr.episode;
                    g_pinDiag.pinEngagedEver = pr.engagedEver;
                    g_pinDiag.pinFailed = pr.failed;
                    g_pinDiag.failReason = pr.failReason;
                }
                std::memcpy(g_pinDiag.shownEye, snap.eye, 12);
                std::memcpy(g_pinDiag.shownAt, snap.at, 12);
                std::memcpy(g_pinDiag.shownVp, snap.viewProj, 64);
                std::memcpy(g_pinDiag.rawEye, rawEye, 12);
                std::memcpy(g_pinDiag.rawAt, rawAt, 12);
                std::memcpy(g_pinDiag.rawVp, rawVp, 64);
                g_pinDiag.ms = now;
                g_pinDiag.callerRva = rva;
            }
        }
        ReleaseSRWLockExclusive(&g_camLock);

        if (!g_mainCallerLogged.exchange(true, std::memory_order_acq_rel)) {
            Log("[FxAim] CameraViewCopy caller RVA 0x%llX (main scene, vpLayout=%s): "
                "eye=(%.1f, %.1f, %.1f) at=(%.1f, %.1f, %.1f)",
                static_cast<unsigned long long>(rva),
                layout == VpLayout::RowVec ? "rowVec" : (layout == VpLayout::ColVec ? "colVec" : "other"),
                snap.eye[0], snap.eye[1], snap.eye[2], snap.at[0], snap.at[1], snap.at[2]);
        }
        return ret;
    }

    bool added = false;
    AcquireSRWLockExclusive(&g_camLock);
    int slot = -1, oldest = 1;
    for (int i = 1; i < kMaxCallers; ++i) {
        if (g_cams[i].callerRva == rva) { slot = i; break; }
        if (g_cams[i].ms < g_cams[oldest].ms) oldest = i;
    }
    if (slot < 0) {
        slot = oldest;
        added = true;
        g_cams[slot].hits = 0;
    }
    snap.hits = g_cams[slot].hits + 1;
    g_cams[slot] = snap;
    ReleaseSRWLockExclusive(&g_camLock);

    if (added && g_newCallerLogs.fetch_add(1, std::memory_order_relaxed) < 12) {
        Log("[FxAim] CameraViewCopy caller RVA 0x%llX: eye=(%.1f, %.1f, %.1f) at=(%.1f, %.1f, %.1f)",
            static_cast<unsigned long long>(rva),
            snap.eye[0], snap.eye[1], snap.eye[2], snap.at[0], snap.at[1], snap.at[2]);
    }
    return ret;
}

} // namespace

// ------------------------------------------------------------------------------------------------
bool FxAimEngineFlightDir(const float m1f0[16], const float m170[16], const float vel[4], float outDir[3]) {
    if (!Fin(m1f0, 16) || !Fin(m170, 16) || !Fin(vel, 4)) return false;
    // T = M1F0 x M170 (rows 0..2, columns 0..2; full 4-term sum like 0x1400FACB0)
    float t[3][3];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += m1f0[i * 4 + k] * m170[k * 4 + j];
            t[i][j] = s;
        }
        if (!Norm3(t[i])) return false; // 0x1400F8940 per row
    }
    float d[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) d[j] += vel[i] * t[i][j];
    }
    if (!Norm3(d)) return false;
    std::memcpy(outDir, d, 12);
    return true;
}

bool FxAimRotateRows(float m[16], const float from[3], const float to[3]) {
    float f[3] = {from[0], from[1], from[2]};
    float g[3] = {to[0], to[1], to[2]};
    if (!Norm3(f) || !Norm3(g)) return false;
    const float c = Dot3(f, g);
    float axis[3];
    Cross3(f, g, axis);
    float s = std::sqrt(Dot3(axis, axis));
    if (s < 1e-6f) {
        if (c > 0.0f) return true; // already aligned
        // 180 deg: any axis perpendicular to f
        const float ref[3] = {std::fabs(f[0]) < 0.9f ? 1.0f : 0.0f, std::fabs(f[0]) < 0.9f ? 0.0f : 1.0f, 0.0f};
        Cross3(f, ref, axis);
        if (!Norm3(axis)) return false;
        s = 0.0f;
    } else {
        axis[0] /= s; axis[1] /= s; axis[2] /= s;
    }
    // Rodrigues R (column-vector, R*f = g); row-vector form uses Q = R^T so that f*Q = g.
    const float x = axis[0], y = axis[1], z = axis[2], C = 1.0f - c;
    const float R[3][3] = {
        {c + x * x * C,     x * y * C - z * s, x * z * C + y * s},
        {y * x * C + z * s, c + y * y * C,     y * z * C - x * s},
        {z * x * C - y * s, z * y * C + x * s, c + z * z * C},
    };
    for (int r = 0; r < 3; ++r) {
        const float v[3] = {m[r * 4 + 0], m[r * 4 + 1], m[r * 4 + 2]};
        // v * Q = v * R^T  ->  out_j = sum_k v_k * R[j][k]
        for (int j = 0; j < 3; ++j) m[r * 4 + j] = v[0] * R[j][0] + v[1] * R[j][1] + v[2] * R[j][2];
    }
    return Fin(m, 16);
}

bool FxAimViewProjForward(const float vp[16], bool rowConvention, float outFwd[3]) {
    float w[3];
    if (rowConvention) { w[0] = vp[3]; w[1] = vp[7]; w[2] = vp[11]; }
    else               { w[0] = vp[12]; w[1] = vp[13]; w[2] = vp[14]; }
    if (!Fin(w, 3) || !Norm3(w)) return false;
    std::memcpy(outFwd, w, 12);
    return true;
}

bool FxAimGetCamera(FxCamSnap* out, ULONGLONG now, ULONGLONG maxAgeMs, const float* nearPos) {
    bool ok = false;
    AcquireSRWLockShared(&g_camLock);
    int best = -1;
    float bestD = 6000.0f;
    for (int i = 0; i < kMaxCallers; ++i) {
        const FxCamSnap& c = g_cams[i];
        if (!c.ms || now < c.ms || now - c.ms > maxAgeMs) continue;
        if (c.callerRva == kMainSceneCallerRva) { best = i; break; }
        if (nearPos) {
            const float d = Dist3(c.eye, nearPos);
            if (d < bestD) { bestD = d; best = i; }
        }
    }
    if (best >= 0) {
        *out = g_cams[best];
        ok = true;
    }
    ReleaseSRWLockShared(&g_camLock);
    return ok;
}

void FxAimLogCameraCallers() {
    const ULONGLONG now = GetTickCount64();
    AcquireSRWLockShared(&g_camLock);
    for (int i = 0; i < kMaxCallers; ++i) {
        const FxCamSnap& c = g_cams[i];
        if (!c.ms) continue;
        Log("[FxAim]   camera caller RVA 0x%llX hits=%u age=%llu ms eye=(%.1f, %.1f, %.1f) at=(%.1f, %.1f, %.1f)",
            static_cast<unsigned long long>(c.callerRva), c.hits, static_cast<unsigned long long>(now - c.ms),
            c.eye[0], c.eye[1], c.eye[2], c.at[0], c.at[1], c.at[2]);
    }
    ReleaseSRWLockShared(&g_camLock);
}

bool FxAimRocket(uint8_t* obj, ULONGLONG now, FxAimResult* res) {
    FxAimResult r{};
    r.why = "?";
    const auto& cfg = GetConfig();
    auto done = [&](bool ok, const char* why) {
        r.applied = ok;
        r.why = why;
        if (res) *res = r;
        return ok;
    };
    if (!obj) return done(false, "no bullet");
    if (!ModEnabled()) return done(false, "mod OFF");
    if (!cfg.rocketAimToCrosshair) return done(false, "disabled ([Combat] RocketAimToCrosshair=0)");
    if (!g_origCamCopy) return done(false, "camera hook not installed");

    float m170[16], m1f0[16], vel[4];
    std::memcpy(m170, obj + kOffWorld, 64);
    std::memcpy(m1f0, obj + kOffMotion, 64);
    std::memcpy(vel, obj + kOffVel, 16);
    const float* muzzle = m170 + 12;
    if (!Fin(m170, 16)) return done(false, "bullet matrix not finite");

    FxCamSnap cam{};
    if (!FxAimGetCamera(&cam, now, 500, muzzle)) return done(false, "no fresh camera snapshot (<500 ms)");
    r.camCaller = cam.callerRva;
    float fwd[3] = {cam.at[0] - cam.eye[0], cam.at[1] - cam.eye[1], cam.at[2] - cam.eye[2]};
    if (!Norm3(fwd)) return done(false, "camera eye == look-at");
    std::memcpy(r.camFwd, fwd, 12);
    std::memcpy(r.camEye, cam.eye, 12);
    float vpf[3];
    r.dotVpRow = FxAimViewProjForward(cam.viewProj, true, vpf) ? Dot3(vpf, fwd) : 9.0f;
    r.dotVpCol = FxAimViewProjForward(cam.viewProj, false, vpf) ? Dot3(vpf, fwd) : 9.0f;

    float before[3];
    if (!FxAimEngineFlightDir(m1f0, m170, vel, before)) return done(false, "engine flight dir degenerate");
    std::memcpy(r.dirBefore, before, 12);

    // Ray origin: the real eye when it is near the shooter, else (camera-relative render space) the muzzle.
    r.eyeToMuzzle = Dist3(cam.eye, muzzle);
    const bool eyeOk = r.eyeToMuzzle < 4000.0f;
    const float* rayO = eyeOk ? cam.eye : muzzle;

    const float maxT = std::clamp(cfg.rocketAimDistanceM, 20.0f, 2000.0f) * 100.0f;
    float t = maxT, perp = 0.0f;
    float tt = 0.0f;
    if (DecapRayTitanDepth(rayO, fwd, 700.0f, 300.0f, maxT, &tt, &perp)) {
        t = tt;
        r.titanDepth = true;
    }
    r.depth = t;
    for (int i = 0; i < 3; ++i) r.aimPoint[i] = rayO[i] + fwd[i] * t;

    float dir[3] = {r.aimPoint[0] - muzzle[0], r.aimPoint[1] - muzzle[1], r.aimPoint[2] - muzzle[2]};
    if (!Norm3(dir) || Dot3(dir, fwd) < 0.3f) {
        std::memcpy(dir, fwd, 12); // aim point behind / beside the muzzle: fly along the camera ray
    }

    float m2[16];
    std::memcpy(m2, m170, 64);
    if (!FxAimRotateRows(m2, before, dir)) return done(false, "rotation degenerate");
    float after[3];
    if (!FxAimEngineFlightDir(m1f0, m2, vel, after) || Dot3(after, dir) < 0.999f) {
        return done(false, "verification failed (rotated matrix does not fly along the aim dir)");
    }
    // Commit: three basis rows only (translation / w untouched), plus the no-lock homing fallback target.
    if (!ModEnabled()) return done(false, "mod OFF");
    std::memcpy(obj + kOffWorld, m2, 48);
    float home[4] = {r.aimPoint[0], r.aimPoint[1], r.aimPoint[2], 1.0f};
    std::memcpy(obj + kOffHomeTarget, home, 16);

    std::memcpy(r.dirAfter, after, 12);
    r.dotCamDir = Dot3(after, fwd);
    return done(true, eyeOk ? "camera eye" : "camera dir only (eye far from muzzle -> ray from muzzle)");
}

uint32_t FxAimUpdatePinControl(bool rpgAimHeld, uint32_t heldMs, uint32_t settleMs, uint32_t releaseMs, ULONGLONG nowMs) {
    const bool prev = g_prevPinWant.exchange(rpgAimHeld, std::memory_order_acq_rel);
    uint32_t ep = g_pinEpisode.load(std::memory_order_acquire);
    if (rpgAimHeld && !prev) {
        ep = g_pinEpisode.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    g_pinHeldMs.store(heldMs, std::memory_order_relaxed);
    g_pinSettleMs.store(settleMs, std::memory_order_relaxed);
    g_pinReleaseMs.store(releaseMs, std::memory_order_relaxed);
    g_pinWantHeld.store(rpgAimHeld, std::memory_order_release);
    g_pinCtrlTickMs.store(nowMs, std::memory_order_release);
    return ep;
}

void FxAimResetCameraPin() {
    g_prevPinWant.store(false, std::memory_order_release);
    g_pinWantHeld.store(false, std::memory_order_release);
    g_pinCtrlTickMs.store(0, std::memory_order_release);
    g_pinResetGen.fetch_add(1, std::memory_order_acq_rel);
}

bool FxAimGetPinDiag(FxCamPinDiag* out, ULONGLONG nowMs, ULONGLONG maxAgeMs) {
    if (!out) return false;
    bool ok = false;
    AcquireSRWLockShared(&g_camLock);
    if (g_pinDiag.valid && g_pinDiag.ms != 0 && nowMs >= g_pinDiag.ms && nowMs - g_pinDiag.ms <= maxAgeMs) {
        *out = g_pinDiag;
        ok = true;
    }
    ReleaseSRWLockShared(&g_camLock);
    return ok;
}

bool InstallFxAimCameraHook(HMODULE hExe) {
    static bool done = false;
    if (done) return g_origCamCopy != nullptr;
    done = true;
    const auto& cfg = GetConfig();
    if (!cfg.rocketAimToCrosshair && !cfg.aimCameraPin && !cfg.enableCameraHook) {
        Log("[FxAim] RocketAimToCrosshair=0, AimCameraPin=0, EnableCameraHook=0 -> camera hook not installed");
        return false;
    }
    g_exeBase = reinterpret_cast<uintptr_t>(hExe);
    uint8_t* tgt = ResolveHookTarget(hExe, kCamCopyRva, kCamCopySig, sizeof(kCamCopySig) / sizeof(kCamCopySig[0]),
                                     "CameraViewCopy");
    if (!tgt) {
        Log("[FxAim] CameraViewCopy signature mismatch -> no crosshair aim or aim camera pin");
        return false;
    }
    if (!g_fxAimListenerAdded.exchange(true, std::memory_order_acq_rel)) {
        AddModStateListener(&OnFxAimModStateChanged);
    }
    if (!InstallStolenBytesDetourPublished(tgt, kCamCopyStolen, reinterpret_cast<const void*>(&Hook_CamCopy),
                                           &g_camTramp, "CameraViewCopy")) {
        return false;
    }
    g_origCamCopy = reinterpret_cast<CamCopyFn>(g_camTramp);
    Log("[FxAim] camera hook active at %p (main scene caller RVA 0x%llX, aimCameraPin=%d, rocketAim=%d)",
        tgt, static_cast<unsigned long long>(kMainSceneCallerRva),
        cfg.aimCameraPin ? 1 : 0, cfg.rocketAimToCrosshair ? 1 : 0);
    return true;
}

} // namespace rpg7
