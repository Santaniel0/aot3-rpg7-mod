#include "sfx_player.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"
#include "sfx_synth.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace rpg7 {

namespace {

constexpr uint32_t kMixSampleRate = 48000;
constexpr int kMaxVoices = 24;
constexpr int kNumBuffers = 4;
constexpr uint32_t kFramesPerBuf = 512; // ~10.7 ms per buffer
constexpr float kPi = 3.14159265f;

struct Clip {
    std::vector<float> l, r;
    uint32_t frames = 0;
};

struct Voice {
    const Clip* clip = nullptr;
    uint32_t pos = 0;
    int64_t delay = 0;   // frames before the clip starts
    float gl = 1.0f, gr = 1.0f;
    float lpA = 0.0f;    // one-pole coefficient (0 = bypass)
    float zl1 = 0, zl2 = 0, zr1 = 0, zr2 = 0;
    uint32_t gen = 0;
    bool active = false;
};

Clip g_clips[static_cast<int>(SfxId::Count)];
bool g_clipsReady = false;

// Clip index for every SfxId (legacy ids share clips)
int ClipIndexFor(SfxId id) {
    switch (id) {
        case SfxId::FireAndBlast: return static_cast<int>(SfxId::FireOnly);
        default: return static_cast<int>(id);
    }
}

SynthSound SynthFor(int idx) {
    switch (static_cast<SfxId>(idx)) {
        case SfxId::Draw: return SynthSound::Draw;
        case SfxId::Stow: return SynthSound::Stow;
        case SfxId::FireOnly: return SynthSound::Launch;
        case SfxId::ScopeIn: return SynthSound::ScopeIn;
        case SfxId::ScopeOut: return SynthSound::ScopeOut;
        case SfxId::BlastCrack: return SynthSound::BlastCrack;
        case SfxId::BlastBoom: return SynthSound::BlastBoom;
        case SfxId::BlastDebris: return SynthSound::BlastDebris;
        case SfxId::BlastTail: return SynthSound::BlastTail;
        case SfxId::TitanKill: return SynthSound::TitanKill;
        case SfxId::Reload: return SynthSound::Reload;
        default: return SynthSound::Count;
    }
}

// ---- voice DSP (shared by the realtime mixer and the offline renderer) ----
void StartVoice(Voice& v, const Clip* clip, const SfxParams& p, float masterGain) {
    v = Voice{};
    v.clip = clip;
    v.delay = static_cast<int64_t>(std::max(0.0f, p.delayMs) * 0.001f * kMixSampleRate);
    const float pan = std::clamp(p.pan, -1.0f, 1.0f);
    const float a = (pan + 1.0f) * 0.25f * kPi;
    const float g = std::max(0.0f, p.gain) * masterGain;
    v.gl = g * std::cos(a) * 1.41421356f;
    v.gr = g * std::sin(a) * 1.41421356f;
    if (p.lowpassHz > 10.0f && p.lowpassHz < 18000.0f) {
        v.lpA = 1.0f - std::exp(-2.0f * kPi * p.lowpassHz / kMixSampleRate);
    }
    v.active = clip && clip->frames > 0;
}

void RunVoice(Voice& v, float* mixL, float* mixR, uint32_t frames) {
    uint32_t i = 0;
    if (v.delay > 0) {
        const uint32_t skip = static_cast<uint32_t>(std::min<int64_t>(v.delay, frames));
        v.delay -= skip;
        i = skip;
    }
    const Clip* c = v.clip;
    for (; i < frames && v.pos < c->frames; ++i, ++v.pos) {
        float l = c->l[v.pos];
        float r = c->r[v.pos];
        if (v.lpA > 0.0f) {
            v.zl1 += v.lpA * (l - v.zl1);
            v.zl2 += v.lpA * (v.zl1 - v.zl2);
            v.zr1 += v.lpA * (r - v.zr1);
            v.zr2 += v.lpA * (v.zr1 - v.zr2);
            l = v.zl2;
            r = v.zr2;
        }
        mixL[i] += l * v.gl;
        mixR[i] += r * v.gr;
    }
    if (v.pos >= c->frames) v.active = false;
}

inline float SoftClip(float x) {
    const float a = std::fabs(x);
    if (a <= 0.70f) return x; // soft knee -> ceiling 0.891 (-1 dBFS), same curve as the clip finisher
    const float y = 0.70f + 0.191f * std::tanh((a - 0.70f) / 0.191f);
    return x < 0 ? -y : y;
}

// ---- WAV override loader (PCM16 mono/stereo, any rate -> 48 kHz linear resample) ----
bool LoadWavOverride(const std::wstring& path, Clip& out) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    uint8_t riff[12]{};
    if (fread(riff, 1, 12, f) != 12 || std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WAVE", 4) != 0) {
        fclose(f);
        return false;
    }
    uint16_t fmtTag = 0, channels = 0, bits = 0;
    uint32_t rate = 0;
    std::vector<int16_t> raw;
    while (!feof(f)) {
        uint8_t h[8]{};
        if (fread(h, 1, 8, f) != 8) break;
        uint32_t size = 0;
        std::memcpy(&size, h + 4, 4);
        if (std::memcmp(h, "fmt ", 4) == 0 && size >= 16) {
            uint8_t fm[16]{};
            if (fread(fm, 1, 16, f) != 16) break;
            std::memcpy(&fmtTag, fm, 2);
            std::memcpy(&channels, fm + 2, 2);
            std::memcpy(&rate, fm + 4, 4);
            std::memcpy(&bits, fm + 14, 2);
            if (size > 16) fseek(f, static_cast<long>(size - 16), SEEK_CUR);
        } else if (std::memcmp(h, "data", 4) == 0) {
            if (fmtTag == 1 && bits == 16 && (channels == 1 || channels == 2) && size > 0) {
                raw.resize(size / 2);
                raw.resize(fread(raw.data(), 2, raw.size(), f));
            } else {
                fseek(f, static_cast<long>(size), SEEK_CUR);
            }
        } else {
            fseek(f, static_cast<long>(size), SEEK_CUR);
        }
        if (size & 1) fseek(f, 1, SEEK_CUR);
    }
    fclose(f);
    if (raw.empty() || rate == 0 || channels == 0) return false;
    const uint32_t src = static_cast<uint32_t>(raw.size() / channels);
    const double ratio = static_cast<double>(rate) / kMixSampleRate;
    const uint32_t dst = static_cast<uint32_t>(src / ratio);
    if (dst < 2) return false;
    out.l.resize(dst);
    out.r.resize(dst);
    out.frames = dst;
    for (uint32_t i = 0; i < dst; ++i) {
        const double sp = i * ratio;
        const uint32_t i0 = std::min(static_cast<uint32_t>(sp), src - 1), i1 = std::min(i0 + 1, src - 1);
        const float fr = static_cast<float>(sp - i0);
        auto at = [&](uint32_t k, int ch) { return raw[static_cast<size_t>(k) * channels + (channels == 2 ? ch : 0)] / 32768.0f; };
        out.l[i] = at(i0, 0) * (1 - fr) + at(i1, 0) * fr;
        out.r[i] = at(i0, 1) * (1 - fr) + at(i1, 1) * fr;
    }
    return true;
}

void SynthesizeAllClips() {
    if (g_clipsReady) return;
    for (int i = 0; i < static_cast<int>(SfxId::Count); ++i) {
        const SynthSound s = SynthFor(i);
        if (s == SynthSound::Count) continue;
        StereoClip sc;
        SynthesizeSound(s, sc);
        g_clips[i].frames = sc.frames();
        g_clips[i].l = std::move(sc.l);
        g_clips[i].r = std::move(sc.r);
    }
    g_clipsReady = true;
}

// ---- realtime output ----
Voice g_voices[kMaxVoices];
CRITICAL_SECTION g_voiceLock;
bool g_lockInit = false;
HWAVEOUT g_hWaveOut = nullptr;
HANDLE g_hMixThread = nullptr;
HANDLE g_hBufEvent = nullptr;
std::atomic<bool> g_running{false};
std::atomic<unsigned> g_queueDrains{0}, g_submitErrors{0};
WAVEHDR g_hdrs[kNumBuffers]{};
int16_t g_pcmBufs[kNumBuffers][kFramesPerBuf * 2]{};
std::atomic<bool> g_listenerRegistered{false};
std::atomic<bool> g_offPending{false};
std::atomic<bool> g_onPending{false};
std::atomic<uint32_t> g_stopGen{0};

void OnSfxModStateChanged(bool on) {
    if (!on) {
        g_stopGen.store(ModStateGeneration(), std::memory_order_release);
        g_offPending.store(true, std::memory_order_release);
    } else {
        g_onPending.store(true, std::memory_order_release);
    }
}

struct MixStepResult {
    uint32_t stoppedVoices = 0;
    int remainingVoices = 0;
    bool producedAudio = false;
    bool logOff = false;
    bool logOn = false;
};

void LogMixTransitions(const MixStepResult& r) {
    if (r.logOff) {
        Log("[SfxPlayer] mod OFF -> stopped %u voice(s)", static_cast<unsigned>(r.stoppedVoices));
    }
    if (r.logOn) {
        Log("[SfxPlayer] mod ON");
    }
}

MixStepResult FillMixBuffer(int16_t* dst, uint32_t frames) {
    MixStepResult res{};
    float mixL[kFramesPerBuf]{};
    float mixR[kFramesPerBuf]{};
    float fadeL[kFramesPerBuf]{};
    float fadeR[kFramesPerBuf]{};

    const bool offNow = g_offPending.exchange(false, std::memory_order_acq_rel);
    const bool onNow = g_onPending.exchange(false, std::memory_order_acq_rel);
    const bool modOff = !ModEnabled();
    const uint32_t stopGen = g_stopGen.load(std::memory_order_acquire);
    res.logOff = offNow;
    res.logOn = onNow;

    bool anyFaded = false;
    bool anyVoiceRan = false;
    int remaining = 0;
    EnterCriticalSection(&g_voiceLock);
    for (auto& v : g_voices) {
        if (!v.active) continue;
        anyVoiceRan = true;
        const bool stopVoice = modOff || (offNow && static_cast<int32_t>(v.gen - stopGen) <= 0);
        if (stopVoice) {
            if (v.delay <= 0) {
                RunVoice(v, fadeL, fadeR, frames);
                anyFaded = true;
            }
            v.active = false;
            ++res.stoppedVoices;
        } else {
            RunVoice(v, mixL, mixR, frames);
            if (v.active) ++remaining;
        }
    }
    LeaveCriticalSection(&g_voiceLock);

    res.remainingVoices = remaining;
    res.producedAudio = anyVoiceRan || anyFaded;
    if (!res.producedAudio) {
        std::memset(dst, 0, static_cast<size_t>(frames) * 2 * sizeof(int16_t)); // [Round 11] idle: queue silence
        return res;
    }

    if (anyFaded && frames > 0) {
        const float denom = static_cast<float>(frames > 1u ? frames - 1u : 1u);
        for (uint32_t i = 0; i < frames; ++i) {
            const float w = 0.5f * (1.0f + std::cos(kPi * static_cast<float>(i) / denom));
            mixL[i] += fadeL[i] * w;
            mixR[i] += fadeR[i] * w;
        }
    }

    for (uint32_t i = 0; i < frames; ++i) {
        dst[i * 2] = static_cast<int16_t>(std::clamp(SoftClip(mixL[i]) * 32767.0f, -32767.0f, 32767.0f));
        dst[i * 2 + 1] = static_cast<int16_t>(std::clamp(SoftClip(mixR[i]) * 32767.0f, -32767.0f, 32767.0f));
    }
    return res;
}

DWORD WINAPI MixThreadProc(LPVOID) {
    // [Round 11] Back to the round-9 continuous stream: all buffers always queued, silence mixed while idle. Round 10's
    // sleep-when-idle mode let the waveOut queue run dry between sounds and restarted it on the next one (test 12:
    // "sound glitches"); the idle cost of mixing silence is a few microseconds per 10.7 ms buffer.
    // Submit in ring order. A rejected write still owns its PCM: never
    // advance a voice a second time just to retry the same block.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    bool prepared[kNumBuffers]{};
    int next = 0, queued = 0;
    bool pending = false, loggedErr = false;  // [Round 14 review] first device error per failure streak
    uint32_t pendingGen = 0;
    while (g_running.load(std::memory_order_acquire)) {
        const bool wasFull = queued == kNumBuffers;
        while (queued > 0) {
            const int oldest = (next + kNumBuffers - queued) % kNumBuffers;
            if (!(g_hdrs[oldest].dwFlags & WHDR_DONE)) break;
            --queued;
        }
        if (wasFull && queued == 0) g_queueDrains.fetch_add(1, std::memory_order_relaxed);
        while (queued < kNumBuffers) {
            WAVEHDR& hdr = g_hdrs[next];
            if (!prepared[next]) {
                hdr = {};
                hdr.lpData = reinterpret_cast<LPSTR>(g_pcmBufs[next]);
                hdr.dwBufferLength = kFramesPerBuf * 2 * sizeof(int16_t);
                const MMRESULT pr = waveOutPrepareHeader(g_hWaveOut, &hdr, sizeof(hdr));
                if (pr != MMSYSERR_NOERROR) {
                    g_submitErrors.fetch_add(1, std::memory_order_relaxed);
                    if (!loggedErr) {
                        loggedErr = true;
                        Log("[SfxPlayer] waveOutPrepareHeader failed (err=%u) -> retrying", static_cast<unsigned>(pr));
                    }
                    break;
                }
                prepared[next] = true;
            }
            const uint32_t generation = ModStateGeneration();
            if (!pending || generation != pendingGen) {
                pendingGen = generation;
                LogMixTransitions(FillMixBuffer(g_pcmBufs[next], kFramesPerBuf));
                pending = true;
            }
            const MMRESULT wr = waveOutWrite(g_hWaveOut, &hdr, sizeof(hdr));
            if (wr != MMSYSERR_NOERROR) {
                g_submitErrors.fetch_add(1, std::memory_order_relaxed);
                if (!loggedErr) {
                    loggedErr = true;
                    Log("[SfxPlayer] waveOutWrite failed (err=%u) -> retrying the same block", static_cast<unsigned>(wr));
                }
                break;
            }
            if (loggedErr) {
                loggedErr = false;
                Log("[SfxPlayer] waveOut recovered");
            }
            pending = false;
            next = (next + 1) % kNumBuffers;
            ++queued;
        }
        WaitForSingleObject(g_hBufEvent, queued == kNumBuffers ? 12 : 30);
    }
    waveOutReset(g_hWaveOut);
    for (int i = 0; i < kNumBuffers; ++i) {
        if (prepared[i]) waveOutUnprepareHeader(g_hWaveOut, &g_hdrs[i], sizeof(WAVEHDR));
    }
    return 0;
}

} // namespace

bool InitSfxPlayer(const std::wstring& primarySfxDir) {
    const auto& cfg = GetConfig();
    if (!cfg.enableSfx) return true;
    if (!g_lockInit) {
        InitializeCriticalSection(&g_voiceLock);
        g_lockInit = true;
    }

    const ULONGLONG t0 = GetTickCount64();
    SynthesizeAllClips();
    Log("[SfxPlayer] Synthesised %d procedural clips in %llu ms", static_cast<int>(SfxId::Count) - 2,
        static_cast<unsigned long long>(GetTickCount64() - t0));

    // Optional user overrides: <dir>\override\<name>.wav
    std::vector<std::wstring> dirs;
    auto push = [&](const std::wstring& d) {
        if (d.empty()) return;
        for (const auto& e : dirs) if (_wcsicmp(e.c_str(), d.c_str()) == 0) return;
        dirs.push_back(d);
    };
    push(primarySfxDir);
    if (!cfg.gameDir.empty()) {
        push(cfg.gameDir + L"\\rpg7_sfx");
        push(cfg.gameDir + L"\\rpg7_mod\\sfx");
    }
    for (int i = 0; i < static_cast<int>(SfxId::Count); ++i) {
        const SynthSound s = SynthFor(i);
        if (s == SynthSound::Count) continue;
        const std::string n = SynthSoundName(s);
        const std::wstring wn(n.begin(), n.end());
        for (const auto& d : dirs) {
            Clip c;
            const std::wstring p = d + L"\\override\\" + wn + L".wav";
            if (LoadWavOverride(p, c)) {
                g_clips[i] = std::move(c);
                Log("[SfxPlayer] Override loaded: %s (%u frames)", WideToUtf8(p).c_str(), g_clips[i].frames);
                break;
            }
        }
    }

    g_hBufEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_hBufEvent) {
        Log("[SfxPlayer] CreateEvent failed (err=%lu)", GetLastError());
        return false;
    }
    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = kMixSampleRate;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 4;
    wfx.nAvgBytesPerSec = kMixSampleRate * 4;
    const MMRESULT res = waveOutOpen(&g_hWaveOut, WAVE_MAPPER, &wfx, reinterpret_cast<DWORD_PTR>(g_hBufEvent), 0,
                                     CALLBACK_EVENT);
    if (res != MMSYSERR_NOERROR) {
        Log("[SfxPlayer] waveOutOpen failed (err=%u)", static_cast<unsigned>(res));
        if (g_hBufEvent) { CloseHandle(g_hBufEvent); g_hBufEvent = nullptr; }
        return false;
    }
    g_running.store(true, std::memory_order_release);
    g_hMixThread = CreateThread(nullptr, 0, MixThreadProc, nullptr, 0, nullptr);
    if (!g_hMixThread) {
        g_running.store(false, std::memory_order_release);
        waveOutClose(g_hWaveOut);
        g_hWaveOut = nullptr;
        if (g_hBufEvent) { CloseHandle(g_hBufEvent); g_hBufEvent = nullptr; }
        Log("[SfxPlayer] CreateThread failed");
        return false;
    }
    if (!g_listenerRegistered.exchange(true, std::memory_order_acq_rel)) {
        if (!AddModStateListener(&OnSfxModStateChanged)) {
            Log("[SfxPlayer] WARNING: failed to register mod state listener");
        }
    }
    Log("[SfxPlayer] 48kHz %d-voice mixer active (continuous stream, %d buffers)", kMaxVoices, kNumBuffers);
    return true;
}

void ShutdownSfxPlayer() {
    g_running.store(false, std::memory_order_release);
    if (g_hBufEvent) SetEvent(g_hBufEvent);
    bool threadExited = true;
    if (g_hMixThread) {
        threadExited = WaitForSingleObject(g_hMixThread, 500) == WAIT_OBJECT_0;
        CloseHandle(g_hMixThread);
        g_hMixThread = nullptr;
    }
    // [Round 11 review] a mixer thread still inside waveOut keeps the device and its event (process exit frees them)
    if (!threadExited) return;
    if (g_hWaveOut) {
        waveOutClose(g_hWaveOut);
        g_hWaveOut = nullptr;
    }
    if (g_hBufEvent) {
        CloseHandle(g_hBufEvent);
        g_hBufEvent = nullptr;
    }
}

void PlaySfxEx(SfxId id, const SfxParams& p) {
    if (!g_running.load(std::memory_order_acquire) || !ModEnabled()) return;
    if (id == SfxId::BlastOnly) {
        PlayExplosionSfx(GetConfig().defaultBlastDistanceM, p.gain);
        return;
    }
    const int idx = ClipIndexFor(id);
    if (idx < 0 || idx >= static_cast<int>(SfxId::Count) || g_clips[idx].frames == 0) return;
    const float master = std::clamp(GetConfig().sfxVolume, 0.0f, 1.5f);
    EnterCriticalSection(&g_voiceLock);
    if (!ModEnabled()) {
        LeaveCriticalSection(&g_voiceLock);
        return;
    }
    const uint32_t gen = ModStateGeneration();
    int slot = -1;
    uint32_t bestPos = 0;
    int oldest = 0;
    for (int i = 0; i < kMaxVoices; ++i) {
        if (!g_voices[i].active) { slot = i; break; }
        if (g_voices[i].pos >= bestPos) { bestPos = g_voices[i].pos; oldest = i; }
    }
    if (slot < 0) slot = oldest;
    StartVoice(g_voices[slot], &g_clips[idx], p, master);
    g_voices[slot].gen = gen;
    LeaveCriticalSection(&g_voiceLock);
}

void PlaySfx(SfxId id, float gainMultiplier) {
    if (!ModEnabled()) return;
    SfxParams p;
    p.gain = gainMultiplier;
    PlaySfxEx(id, p);
}

void BuildExplosionLayers(float distanceM, float gain, float atSec, std::vector<ScheduledSfx>& out, float* outDelaySec) {
    const auto& cfg = GetConfig();
    const float d = std::max(1.0f, distanceM);
    float delay = 0.0f;
    if (cfg.soundSpeedDelay) delay = std::min(d / 343.0f, std::max(0, cfg.maxSoundDelayMs) * 0.001f);
    if (outDelaySec) *outDelaySec = delay;
    const float g = gain * std::clamp(cfg.blastVolume, 0.0f, 2.0f);
    auto lpFor = [](float d0, float fMax, float scale, float fMin) {
        const float f = fMax * std::exp(-d0 / scale);
        return f >= 17000.0f ? 0.0f : std::max(fMin, f);
    };
    auto add = [&](SfxId id, float lg, float lp, float extraDelay) {
        ScheduledSfx e;
        e.atSec = atSec;
        e.id = id;
        e.p.gain = lg * g;
        e.p.delayMs = (delay + extraDelay) * 1000.0f;
        e.p.lowpassHz = lp;
        out.push_back(e);
    };
    // Game-feel distance law: physically motivated but flatter than 1/r so a far blast still lands.
    add(SfxId::BlastCrack, std::pow(1.0f / (1.0f + d / 15.0f), 1.1f) * 1.25f, d < 8.0f ? 0.0f : lpFor(d, 20000.0f, 70.0f, 900.0f), 0.0f);
    add(SfxId::BlastBoom, 1.05f / std::pow(1.0f + d / 120.0f, 0.9f), lpFor(d, 9000.0f, 130.0f, 350.0f), 0.0f);
    add(SfxId::BlastDebris, std::pow(1.0f / (1.0f + d / 12.0f), 1.3f) * 1.25f, d < 8.0f ? 0.0f : lpFor(d, 20000.0f, 60.0f, 800.0f), 0.0f);
    // Keep the near gain, but roll off the 6.8 s tail with distance too.
    // A rocket timing out at 265 m used to echo louder than a close hit.
    add(SfxId::BlastTail, 0.7425f / (1.0f + d / 120.0f),
        lpFor(d, 6000.0f, 200.0f, 700.0f), 0.02f);
}

void BuildTitanKillLayer(float distanceM, float atSec, std::vector<ScheduledSfx>& out) {
    const auto& cfg = GetConfig();
    const float d = std::max(1.0f, distanceM);
    ScheduledSfx e;
    e.atSec = atSec;
    e.id = SfxId::TitanKill;
    // A reward sound: attenuated gently so a far kill still reads
    e.p.gain = std::clamp(cfg.killVolume, 0.0f, 2.0f) / (1.0f + d / 220.0f);
    const float f = 14000.0f * std::exp(-d / 250.0f);
    e.p.lowpassHz = f >= 13000.0f ? 0.0f : std::max(1800.0f, f);
    out.push_back(e);
}

float PlayExplosionSfx(float distanceM, float gain) {
    if (!g_running.load(std::memory_order_relaxed) || !ModEnabled()) return 0.0f;
    std::vector<ScheduledSfx> ev;
    float delay = 0.0f;
    BuildExplosionLayers(distanceM, gain, 0.0f, ev, &delay);
    for (const auto& e : ev) {
        PlaySfxEx(e.id, e.p);
        if (e.id == SfxId::BlastTail) {
            Log("[SfxPlayer] blast tail %.0f m gain=%.3f delay=%.0f ms drains=%u submitErrors=%u",
                distanceM, e.p.gain, e.p.delayMs, g_queueDrains.load(std::memory_order_relaxed),
                g_submitErrors.load(std::memory_order_relaxed));
        }
    }
    return delay;
}

void PlayTitanKillSfx(float distanceM, float delaySec) {
    if (!g_running.load(std::memory_order_relaxed) || !ModEnabled()) return;
    std::vector<ScheduledSfx> ev;
    BuildTitanKillLayer(distanceM, 0.0f, ev);
    for (auto& e : ev) {
        e.p.delayMs += delaySec * 1000.0f;
        PlaySfxEx(e.id, e.p);
    }
}

bool RenderSfxOffline(const std::vector<ScheduledSfx>& events, float seconds, std::vector<float>& interleaved) {
    SynthesizeAllClips();
    const uint32_t total = static_cast<uint32_t>(std::max(0.0f, seconds) * kMixSampleRate);
    interleaved.assign(static_cast<size_t>(total) * 2, 0.0f);
    std::vector<ScheduledSfx> ev;
    for (const auto& e : events) {
        if (e.id == SfxId::BlastOnly) {
            BuildExplosionLayers(GetConfig().defaultBlastDistanceM, e.p.gain, e.atSec, ev);
        } else {
            ev.push_back(e);
        }
    }
    const float master = std::clamp(GetConfig().sfxVolume, 0.0f, 1.5f);
    std::vector<Voice> voices;
    std::vector<bool> started(ev.size(), false);
    float mixL[kFramesPerBuf], mixR[kFramesPerBuf];
    for (uint32_t base = 0; base < total; base += kFramesPerBuf) {
        const uint32_t n = std::min(kFramesPerBuf, total - base);
        for (size_t k = 0; k < ev.size(); ++k) {
            const uint32_t at = static_cast<uint32_t>(ev[k].atSec * kMixSampleRate);
            if (!started[k] && at < base + n) {
                started[k] = true;
                const int idx = ClipIndexFor(ev[k].id);
                if (idx < 0 || idx >= static_cast<int>(SfxId::Count) || g_clips[idx].frames == 0) continue;
                Voice v;
                SfxParams p = ev[k].p;
                p.delayMs += (at > base ? (at - base) : 0) * 1000.0f / kMixSampleRate;
                StartVoice(v, &g_clips[idx], p, master);
                voices.push_back(v);
            }
        }
        std::fill(mixL, mixL + n, 0.0f);
        std::fill(mixR, mixR + n, 0.0f);
        for (auto& v : voices) if (v.active) RunVoice(v, mixL, mixR, n);
        for (uint32_t i = 0; i < n; ++i) {
            interleaved[(base + i) * 2] = SoftClip(mixL[i]);
            interleaved[(base + i) * 2 + 1] = SoftClip(mixR[i]);
        }
    }
    return true;
}

} // namespace rpg7
