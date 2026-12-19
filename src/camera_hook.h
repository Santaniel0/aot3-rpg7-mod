#pragma once

#include <windows.h>

namespace rpg7 {

struct CameraFxState {
    float adsAlpha = 0.0f;          // 0.0 (hip) .. 1.0 (full PGO-7 ADS), ease-in-out eased FOV blend
    float scopeAlpha = 0.0f;        // PGO-7V reticle/vignette opacity (fades in after the shoulder blend)
    float fovScale = 1.0f;          // 1.0 .. adsFovScale (~0.58)
    float shakeAmplitude = 0.0f;    // Current damped shake intensity
    float shakeTime = 0.0f;         // Elapsed shake phase timer
    float recoilKick = 0.0f;        // Launch tube upward recoil kick (0..1)
    float blastFlash = 0.0f;        // Detonation white-hot flash intensity (0..1)
    float hitstopRemaining = 0.0f;  // Remaining dramatic hitstop seconds
    float shoulderHeaveX = 0.0f;    // Subtle lateral shoulder heave during draw/stow
    float shoulderHeaveY = 0.0f;    // Subtle ~3 deg vertical shoulder heave during draw/stow
    float screenFlash = 0.0f;       // Full-screen warm-white flash for close blasts (0..1, already distance-scaled)
    float killCam = 0.0f;           // Kill-cam slow-mo depth (0 = off, 1 = full KillCamTimeScale)
    float timeScale = 1.0f;         // DeltaTime multiplier currently applied (min of hitstop / kill-cam)
};

// Installs AOB-verified hooks on Katana Engine camera property table:
//   - FindCameraProperty (RVA 0xCF4A90): resolves runtime name hashes for CameraFov / ViewProj / DeltaTime / WhitePoint
//   - SetCameraProperty  (RVA 0xCF4B90): smoothly applies ADS FOV zoom, multi-axis explosion shake, hitstop, & HDR flash
bool InstallCameraHook(HMODULE hExe);

// Update smoothed ADS / shake / hitstop / shoulder-heave state from worker thread (called at ~120 Hz).
// aimHeld = scope requested (bazooka in Aiming / scoped Firing, or F8 preview). FOV eases with a
// cubic ease-in-out over [Camera] AdsEnterMs/AdsExitMs; the scope fades in after ShoulderBlendMs.
void UpdateCameraFx(float dtSec, bool aimHeld);

// Main-scene projection fallback only when the CameraFov property never bound.
float UnboundAdsFovScale();

// Trigger weighty ~3-degree camera shoulder-lift (isDrawing=true) or shoulder-drop (isDrawing=false)
void TriggerDrawStowMotion(bool isDrawing, float durationSec = 0.50f);

// Trigger rocket launch recoil kick (on fire): fast pitch-up (~45 ms) + small undershoot + settle,
// scaled by [Camera] RecoilPitch, plus a short high-frequency tube shake.
void TriggerLaunchRecoil();

// Legacy full-strength detonation: shake + hitstop + white-hot flash (= Shake(1,true) + Flash(1)).
void TriggerExplosionImpact();

// Distance-scaled detonation shake (intensity 0..1 of [Camera] ShakeStrength); hitstop if requested.
void TriggerExplosionShake(float intensity01, bool hitstop);

// HDR exposure dip + overlay full-screen flash (0..1).
void TriggerScreenFlash(float intensity01);

// Slow-mo kill-cam ([Camera] KillCam*). Returns false if disabled or still in cooldown.
bool TriggerKillCam();

// Snapshot current state for the PGO-7 overlay renderer
CameraFxState GetCameraFxSnapshot();

} // namespace rpg7
