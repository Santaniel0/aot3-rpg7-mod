#pragma once

#include <cstdint>
#include <vector>

// Procedural RPG-7V sound set (48 kHz stereo float), rendered once at start-up by sfx_player.
// Every sound is built from physical layers (N-wave pressure pulse, filtered noise bodies, modal
// metal resonances, granular debris, Doppler-swept motor noise, outdoor reverb + discrete echoes),
// loudness-normalised (BS.1770 K-weighted max-momentary) and soft-limited to <= -1 dBFS.

namespace rpg7 {

enum class SynthSound : int {
    Draw = 0,      // cloth rustle + metal clank + latch
    Stow,          // latch release + rustle + clank + settle
    ScopeIn,       // eyecup contact + tick
    ScopeOut,      // tick + soft release
    Launch,        // trigger click + booster crack + backblast + motor ignition whoosh (Doppler) + echoes
    BlastCrack,    // close-range transient crack / shrapnel crackle
    BlastBoom,     // deep sub boom + body
    BlastDebris,   // dirt / rubble rattle and thuds
    BlastTail,     // long rolling echo off the terrain
    TitanKill,     // wet gore burst + titan steam hiss
    Reload,        // PG-7V grenade insert: scrape, clunk, lock click
    Count
};

struct StereoClip {
    std::vector<float> l;
    std::vector<float> r;
    uint32_t frames() const { return static_cast<uint32_t>(l.size()); }
};

constexpr uint32_t kSynthSampleRate = 48000;

// File-friendly name ("launch", "blast_crack", ...), used for override WAVs and previews.
const char* SynthSoundName(SynthSound s);

// Renders one sound (deterministic: same output every time).
void SynthesizeSound(SynthSound s, StereoClip& out);

// BS.1770 K-weighted loudness of the loudest 400 ms window (LUFS) and sample peak (dBFS).
float MeasureMaxMomentaryLufs(const StereoClip& c);
float MeasurePeakDbfs(const StereoClip& c);

} // namespace rpg7
