#pragma once

#include <windows.h>
#include <cstdint>

namespace rpg7 {

// Crosshair aim for the player's RPG rocket (Agent C, round 5).
//
// Camera source (offline RE, AOT3.exe):
//   0x140FDDBA0 CameraViewCopy(dst, src) copies a render-view camera block (src+0x10..+0x1D0). In the main
//   scene renderer 0x141430590 it is called at 0x141430714 (return 0x141430719) with
//   src = [view + 0x180 + i*8]. The same block is used there as:
//     +0x10 eye position (vec4), +0x20 look-at point (vec4)  (0x141436D94: normalize(eye - at))
//     +0x100 ViewProj 4x4 (0x14139C3EA passes it as the "ViewProj" camera property), +0x140.. fov/far/near
//   The hook snapshots eye / at / ViewProj per caller (render thread); the game thread reads the snapshot.
//
// Rocket orientation (0x1429BB9F0 motion update, non-0x10 path of the TS rockets):
//   straight flight: pos(obj+0x1A0) += (vel(obj+0xE0) x N(M1F0 x M170) + obj+0x260) * dt*60
//   (row-vector convention, N = rows normalised by 0x1400F8940). FxAimRocket rotates the three basis
//   rows of obj+0x170 by the minimal rotation that maps the engine's current flight direction onto
//   normalize(aimPoint - muzzle), aimPoint = eye + fwd * depth (depth = closest tracked titan on the ray,
//   else [Combat] RocketAimDistanceM).
struct FxCamSnap {
    float eye[3];
    float at[3];
    float viewProj[16];
    ULONGLONG ms;
    uintptr_t callerRva;   // return address RVA of the CameraViewCopy call that produced it
    unsigned hits;
};

bool InstallFxAimCameraHook(HMODULE hExe);

// Freshest usable camera snapshot: the main-scene caller (RVA 0x1430719) when fresh, otherwise the fresh
// entry whose eye is nearest to nearPos (within 60 m). False when none is younger than maxAgeMs.
bool FxAimGetCamera(FxCamSnap* out, ULONGLONG now, ULONGLONG maxAgeMs, const float* nearPos);

// ---- pure math (offline unit-tested in the harness) ----
// Engine flight direction of a bullet: vel x N(M1F0 x M170) (only xyz of vel, rows 0..2).
bool FxAimEngineFlightDir(const float m1f0[16], const float m170[16], const float vel[4], float outDir[3]);
// Right-multiplies rows 0..2 of m (xyz) by the minimal rotation Q with from*Q == to (unit vectors).
bool FxAimRotateRows(float m[16], const float from[3], const float to[3]);
// Camera forward from a ViewProj matrix (w-gradient), rowConvention: clip = [p 1] * M (D3D style).
bool FxAimViewProjForward(const float vp[16], bool rowConvention, float outFwd[3]);

struct FxAimResult {
    bool applied;
    const char* why;       // reason when not applied / camera source note
    float camFwd[3];
    float camEye[3];
    float aimPoint[3];
    float dirBefore[3];
    float dirAfter[3];
    float depth;           // cm along the camera ray
    bool titanDepth;       // depth came from a tracked titan on the ray
    float eyeToMuzzle;     // cm
    float dotCamDir;       // dot(camFwd, dirAfter)
    float dotVpRow;        // dot(camFwd, ViewProj forward) row convention (diagnostic)
    float dotVpCol;        // same, column convention
    uintptr_t camCaller;
};

// Game thread, right after the original BulletSetTransform of the player's rocket. Fails closed
// (rocket untouched) on any implausible input; res->why says why.
bool FxAimRocket(uint8_t* obj, ULONGLONG now, FxAimResult* res);

// Diagnostics: one log line per distinct CameraViewCopy caller seen so far.
void FxAimLogCameraCallers();

// [Round 10] Main-scene aim camera pin control + diagnostic snapshot (displayed vs raw unpinned).
struct FxCamPinDiag {
    bool        valid = false;
    uint32_t    episode = 0;             // aim episode id that produced the pin status flags below
    bool        pinActive = false;       // true on the latest main-scene frame if pin modified dst
    bool        pinEngagedEver = false;  // true if pin engaged during this episode
    bool        pinFailed = false;       // true if pin failed closed during this episode
    const char* failReason = nullptr;    // static literal when pinFailed is true
    float       shownEye[3] = {};
    float       shownAt[3] = {};
    float       shownVp[16] = {};
    float       rawEye[3] = {};
    float       rawAt[3] = {};
    float       rawVp[16] = {};
    ULONGLONG   ms = 0;
    uintptr_t   callerRva = 0;
};

// Worker thread (~120 Hz): publishes RPG aim hold state for the main-scene CameraViewCopy pin.
// Returns the current aim episode id (incremented on each rising edge of rpgAimHeld).
uint32_t FxAimUpdatePinControl(bool rpgAimHeld, uint32_t heldMs, uint32_t settleMs, uint32_t releaseMs, ULONGLONG nowMs);
// Any thread (mod OFF / reset): immediately disengages any active or releasing camera pin.
void FxAimResetCameraPin();
// Worker thread ([AimCam] probe): reads latest main-scene shown + raw snapshots and pin status.
bool FxAimGetPinDiag(FxCamPinDiag* out, ULONGLONG nowMs, ULONGLONG maxAgeMs);

} // namespace rpg7
