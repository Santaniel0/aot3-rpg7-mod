#pragma once

#include <string>
#include <vector>

namespace rpg7 {

// Sound ids. The first five keep their historical values (equip_hook / older callers).
enum class SfxId : int {
    Draw = 0,
    Stow = 1,
    FireOnly = 2,      // = Launch
    BlastOnly = 3,     // legacy: plays the layered explosion at [Audio] DefaultBlastDistanceM
    FireAndBlast = 4,  // legacy: = Launch
    ScopeIn = 5,
    ScopeOut = 6,
    BlastCrack = 7,
    BlastBoom = 8,
    BlastDebris = 9,
    BlastTail = 10,
    TitanKill = 11,
    Reload = 12,
    Count = 13,
    Launch = FireOnly
};

struct SfxParams {
    float gain = 1.0f;
    float pan = 0.0f;       // -1 left .. +1 right (equal power)
    float delayMs = 0.0f;   // start delay (speed of sound etc.)
    float lowpassHz = 0.0f; // 0 = off; 2-pole low-pass for distance / air absorption
};

// 48 kHz stereo polyphonic waveOut mixer (24 voices, no COM / XAudio2 interaction with AOT3).
// All sounds are synthesised procedurally at start-up (sfx_synth.cpp); a WAV placed at
// <sfxDir>\override\<name>.wav (e.g. override\launch.wav) replaces the synthesised one.
bool InitSfxPlayer(const std::wstring& sfxDir);
void ShutdownSfxPlayer();

// Thread-safe, never blocks for longer than a voice-table update (do NOT call from the game thread;
// fx_events queues game-thread events for the worker).
void PlaySfx(SfxId id, float gainMultiplier = 1.0f);
void PlaySfxEx(SfxId id, const SfxParams& p);

// Distance-modelled explosion: crack/boom/debris/tail layers with per-layer attenuation, air
// absorption low-pass and (optionally) the speed-of-sound delay. Returns the delay applied (s).
float PlayExplosionSfx(float distanceM, float gain = 1.0f);

// Gore + steam, mildly attenuated with distance, played after delaySec.
void PlayTitanKillSfx(float distanceM, float delaySec);

// ---- offline rendering (previews / tests); uses the same clips, voice DSP and distance model ----
struct ScheduledSfx {
    float atSec = 0.0f;
    SfxId id = SfxId::Draw;
    SfxParams p;
};
void BuildExplosionLayers(float distanceM, float gain, float atSec, std::vector<ScheduledSfx>& out,
                          float* outDelaySec = nullptr);
void BuildTitanKillLayer(float distanceM, float atSec, std::vector<ScheduledSfx>& out);
// Renders events into interleaved stereo float at 48 kHz (synthesises clips on first use).
bool RenderSfxOffline(const std::vector<ScheduledSfx>& events, float seconds, std::vector<float>& interleaved);

} // namespace rpg7
