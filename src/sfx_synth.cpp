#include "sfx_synth.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

// Procedural sound design for the RPG-7V mod. See sfx_synth.h and research/controls_and_ads.md §8.
// All times in seconds, all filters at 48 kHz. Deterministic seeds -> identical output every run.

namespace rpg7 {

namespace {

constexpr float kSR = 48000.0f;
constexpr float kPi = 3.14159265358979f;
constexpr float kTwoPi = 6.28318530717959f;
constexpr float kCeiling = 0.891f; // -1 dBFS

using Buf = std::vector<float>;

inline size_t Frames(float sec) { return static_cast<size_t>(std::max(0.0f, sec) * kSR); }
inline float Clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 0x632BE59BD9B4E019ull) {}
    uint32_t Next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<uint32_t>(s >> 32);
    }
    float Uni() { return static_cast<float>(Next() >> 8) * (1.0f / 16777216.0f); }
    float Bi() { return Uni() * 2.0f - 1.0f; }
    float Range(float a, float b) { return a + (b - a) * Uni(); }
};

// RBJ biquad, transposed direct form II
struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    float Run(float x) {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
    void Set(float B0, float B1, float B2, float A0, float A1, float A2) {
        b0 = B0 / A0; b1 = B1 / A0; b2 = B2 / A0; a1 = A1 / A0; a2 = A2 / A0;
    }
    void Lp(float f, float q = 0.7071f) {
        const float w = kTwoPi * Clampf(f, 10.0f, 0.45f * kSR) / kSR, cs = std::cos(w), al = std::sin(w) / (2 * q);
        Set((1 - cs) / 2, 1 - cs, (1 - cs) / 2, 1 + al, -2 * cs, 1 - al);
    }
    void Hp(float f, float q = 0.7071f) {
        const float w = kTwoPi * Clampf(f, 10.0f, 0.45f * kSR) / kSR, cs = std::cos(w), al = std::sin(w) / (2 * q);
        Set((1 + cs) / 2, -(1 + cs), (1 + cs) / 2, 1 + al, -2 * cs, 1 - al);
    }
    void Bp(float f, float q) { // 0 dB peak
        const float w = kTwoPi * Clampf(f, 10.0f, 0.45f * kSR) / kSR, cs = std::cos(w), al = std::sin(w) / (2 * q);
        Set(al, 0, -al, 1 + al, -2 * cs, 1 - al);
    }
    void Peak(float f, float q, float db) {
        const float A = std::pow(10.0f, db / 40.0f);
        const float w = kTwoPi * Clampf(f, 10.0f, 0.45f * kSR) / kSR, cs = std::cos(w), al = std::sin(w) / (2 * q);
        Set(1 + al * A, -2 * cs, 1 - al * A, 1 + al / A, -2 * cs, 1 - al / A);
    }
};

void Filter(Buf& b, Biquad f) {
    for (float& x : b) x = f.Run(x);
}
void LpBuf(Buf& b, float f, float q = 0.7071f) { Biquad k; k.Lp(f, q); Filter(b, k); }
void HpBuf(Buf& b, float f, float q = 0.7071f) { Biquad k; k.Hp(f, q); Filter(b, k); }
void BpBuf(Buf& b, float f, float q) { Biquad k; k.Bp(f, q); Filter(b, k); }

Buf Noise(Rng& r, size_t n) {
    Buf b(n);
    for (float& x : b) x = r.Bi();
    return b;
}

// Slowly varying positive random envelope (|noise| low-passed at ~hz), peak-normalised to 1
Buf SmoothRand(Rng& r, size_t n, float hz) {
    Buf b = Noise(r, n);
    Biquad a, c;
    a.Lp(hz, 0.6f);
    c.Lp(hz, 0.6f);
    float mx = 1e-9f;
    for (float& x : b) {
        x = std::fabs(c.Run(a.Run(x)));
        mx = std::max(mx, x);
    }
    for (float& x : b) x /= mx;
    return b;
}

// Cosine fade over the last `sec` of a layer (no layer may end abruptly)
void FadeTail(Buf& b, float sec) {
    const size_t n = std::min(b.size(), Frames(sec));
    for (size_t i = 0; i < n; ++i) {
        const float w = 0.5f * (1.0f - std::cos(kPi * static_cast<float>(i) / static_cast<float>(n)));
        b[b.size() - 1 - i] *= w;
    }
}

void Saturate(Buf& b, float drive) {
    const float norm = 1.0f / std::tanh(drive);
    for (float& x : b) x = std::tanh(drive * x) * norm;
}

void Ensure(StereoClip& c, size_t n) {
    if (c.l.size() < n) {
        c.l.resize(n, 0.0f);
        c.r.resize(n, 0.0f);
    }
}

void MixMono(StereoClip& c, const Buf& b, float startSec, float gl, float gr) {
    const size_t s0 = Frames(startSec);
    Ensure(c, s0 + b.size());
    for (size_t i = 0; i < b.size(); ++i) {
        c.l[s0 + i] += b[i] * gl;
        c.r[s0 + i] += b[i] * gr;
    }
}

void MixPan(StereoClip& c, const Buf& b, float startSec, float gain, float pan) {
    const float a = (Clampf(pan, -1.0f, 1.0f) + 1.0f) * 0.25f * kPi; // equal power
    MixMono(c, b, startSec, gain * std::cos(a) * 1.4142f, gain * std::sin(a) * 1.4142f);
}

void MixStereo(StereoClip& dst, const StereoClip& src, float startSec, float gain) {
    const size_t s0 = Frames(startSec);
    Ensure(dst, s0 + src.frames());
    for (size_t i = 0; i < src.frames(); ++i) {
        dst.l[s0 + i] += src.l[i] * gain;
        dst.r[s0 + i] += src.r[i] * gain;
    }
}

// Decaying sine with a pitch glide f(t) = fEnd + (fStart - fEnd) * exp(-t / glideTau)
Buf Thump(float dur, float fStart, float fEnd, float glideTau, float attack, float decayTau) {
    Buf b(Frames(dur));
    float ph = 0.0f;
    for (size_t i = 0; i < b.size(); ++i) {
        const float t = i / kSR;
        const float f = fEnd + (fStart - fEnd) * std::exp(-t / glideTau);
        ph += kTwoPi * f / kSR;
        if (ph > kTwoPi) ph -= kTwoPi;
        const float env = (1.0f - std::exp(-t / std::max(attack, 1e-5f))) * std::exp(-t / decayTau);
        b[i] = std::sin(ph) * env;
    }
    FadeTail(b, dur * 0.3f);
    return b;
}

// Modal (struck metal) synthesis: sum of exponentially decaying inharmonic partials + strike noise
Buf Modal(Rng& r, const float* f, const float* tau, const float* amp, int n, float dur, float strike, float pitch = 1.0f) {
    Buf b(Frames(dur), 0.0f);
    for (int k = 0; k < n; ++k) {
        const float fr = f[k] * pitch * r.Range(0.985f, 1.015f);
        const float ph0 = r.Range(0.0f, kTwoPi);
        for (size_t i = 0; i < b.size(); ++i) {
            const float t = i / kSR;
            b[i] += amp[k] * std::sin(ph0 + kTwoPi * fr * t) * std::exp(-t / tau[k]) * (1.0f - std::exp(-t / 0.0004f));
        }
    }
    if (strike > 0.0f) {
        Buf s = Noise(r, Frames(0.02f));
        for (size_t i = 0; i < s.size(); ++i) s[i] *= std::exp(-(i / kSR) / 0.0015f);
        HpBuf(s, 1800.0f);
        for (size_t i = 0; i < s.size() && i < b.size(); ++i) b[i] += s[i] * strike;
    }
    FadeTail(b, dur * 0.3f);
    return b;
}

// Exponential-decay noise burst through a filter type: 0 = LP, 1 = HP, 2 = BP
Buf NoiseBurst(Rng& r, float dur, float attack, float tau, int type, float f, float q = 0.7071f) {
    Buf b = Noise(r, Frames(dur));
    Biquad k;
    if (type == 0) k.Lp(f, q); else if (type == 1) k.Hp(f, q); else k.Bp(f, q);
    for (size_t i = 0; i < b.size(); ++i) {
        const float t = i / kSR;
        b[i] = k.Run(b[i]) * (1.0f - std::exp(-t / std::max(attack, 1e-5f))) * std::exp(-t / tau);
    }
    FadeTail(b, dur * 0.3f);
    return b;
}

// Cloth rustle: band-limited noise with an erratic, crinkly envelope inside [t0, t1]
Buf Rustle(Rng& r, float dur, float t0, float t1, float centre, float crinkleHz) {
    const size_t n = Frames(dur);
    Buf b = Noise(r, n);
    Buf env = SmoothRand(r, n, crinkleHz);
    Biquad bp, hp;
    bp.Bp(centre, 0.7f);
    hp.Hp(450.0f);
    for (size_t i = 0; i < n; ++i) {
        const float t = i / kSR;
        float w = 0.0f;
        if (t > t0 && t < t1) w = std::sin(kPi * (t - t0) / (t1 - t0));
        b[i] = hp.Run(bp.Run(b[i])) * env[i] * std::sqrt(env[i]) * w;
    }
    return b;
}

// ---------------------------------------------------------------------------------------------
// Freeverb-style stereo reverb (8 damped combs + 4 allpasses per channel)
// ---------------------------------------------------------------------------------------------
struct Comb {
    Buf buf;
    size_t i = 0;
    float fb = 0.8f, damp = 0.3f, store = 0.0f;
    float Run(float x) {
        const float y = buf[i];
        store = y * (1.0f - damp) + store * damp;
        buf[i] = x + store * fb;
        if (++i >= buf.size()) i = 0;
        return y;
    }
};
struct Allpass {
    Buf buf;
    size_t i = 0;
    float g = 0.5f;
    float Run(float x) {
        const float b = buf[i];
        // H(z) = (z^-N - g)/(1 - g*z^-N). Keep unity magnitude even
        // through all five echo stages. The old -x + b amplified bass
        // by up to ~11x in that cascade, louder than the direct shot.
        const float y = b - g * x;
        buf[i] = x + g * y;
        if (++i >= buf.size()) i = 0;
        return y;
    }
};

void Reverb(const StereoClip& in, StereoClip& out, float fb, float damp, float width, float tailSec, float predelay) {
    static const int kComb[8] = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617};
    static const int kAp[4] = {556, 441, 341, 225};
    const float sc = kSR / 44100.0f;
    Comb cl[8], cr[8];
    Allpass al[4], ar[4];
    for (int k = 0; k < 8; ++k) {
        cl[k].buf.assign(static_cast<size_t>(kComb[k] * sc), 0.0f);
        cr[k].buf.assign(static_cast<size_t>((kComb[k] + 23) * sc), 0.0f);
        cl[k].fb = cr[k].fb = fb;
        cl[k].damp = cr[k].damp = damp;
    }
    for (int k = 0; k < 4; ++k) {
        al[k].buf.assign(static_cast<size_t>(kAp[k] * sc), 0.0f);
        ar[k].buf.assign(static_cast<size_t>((kAp[k] + 23) * sc), 0.0f);
    }
    const size_t pd = Frames(predelay);
    const size_t n = in.frames() + Frames(tailSec) + pd;
    out.l.assign(n, 0.0f);
    out.r.assign(n, 0.0f);
    const float wet1 = width * 0.5f + 0.5f;
    const float wet2 = (1.0f - width) * 0.5f;
    for (size_t i = 0; i < n; ++i) {
        float x = 0.0f;
        if (i >= pd && i - pd < in.frames()) x = (in.l[i - pd] + in.r[i - pd]) * 0.015f;
        float l = 0.0f, r = 0.0f;
        for (int k = 0; k < 8; ++k) {
            l += cl[k].Run(x);
            r += cr[k].Run(x);
        }
        for (int k = 0; k < 4; ++k) {
            l = al[k].Run(l);
            r = ar[k].Run(r);
        }
        out.l[i] = l * wet1 + r * wet2;
        out.r[i] = r * wet1 + l * wet2;
    }
}

// Discrete terrain echo: low-passed, diffused (5 allpasses), panned copy of src
void AddEcho(StereoClip& dst, const StereoClip& src, float delaySec, float gain, float lpHz, float pan) {
    Buf m(src.frames());
    for (size_t i = 0; i < m.size(); ++i) m[i] = 0.5f * (src.l[i] + src.r[i]);
    LpBuf(m, lpHz);
    LpBuf(m, lpHz * 1.4f);
    Allpass ap[5];
    const float d[5] = {0.0071f, 0.0113f, 0.0173f, 0.029f, 0.041f};
    for (int k = 0; k < 5; ++k) {
        ap[k].buf.assign(Frames(d[k]), 0.0f);
        ap[k].g = k < 3 ? 0.6f : 0.5f;
    }
    m.resize(m.size() + Frames(0.08f), 0.0f);
    for (float& x : m) {
        for (auto& a : ap) x = a.Run(x);
    }
    MixPan(dst, m, delaySec, gain, pan);
}

// ---------------------------------------------------------------------------------------------
// Loudness (ITU-R BS.1770 K-weighting, 400 ms momentary windows) + finishing
// ---------------------------------------------------------------------------------------------
float MaxMomentary(const StereoClip& c) {
    if (c.frames() == 0) return -100.0f;
    Biquad s1l, s2l, s1r, s2r;
    s1l.Set(1.53512485958697f, -2.69169618940638f, 1.19839281085285f, 1.0f, -1.69065929318241f, 0.73248077421585f);
    s2l.Set(1.0f, -2.0f, 1.0f, 1.0f, -1.99004745483398f, 0.99007225036621f);
    s1r = s1l;
    s2r = s2l;
    std::vector<double> sq(c.frames());
    for (size_t i = 0; i < c.frames(); ++i) {
        const float l = s2l.Run(s1l.Run(c.l[i]));
        const float r = s2r.Run(s1r.Run(c.r[i]));
        sq[i] = static_cast<double>(l) * l + static_cast<double>(r) * r;
    }
    const size_t win = Frames(0.4f), hop = Frames(0.05f);
    double best = 1e-12;
    if (sq.size() <= win) {
        double s = 0;
        for (double v : sq) s += v;
        best = std::max(best, s / static_cast<double>(win));
    } else {
        double s = 0;
        for (size_t i = 0; i < win; ++i) s += sq[i];
        best = std::max(best, s / win);
        for (size_t start = hop; start + win <= sq.size(); start += hop) {
            for (size_t i = start - hop; i < start; ++i) s -= sq[i];
            for (size_t i = start + win - hop; i < start + win; ++i) s += sq[i];
            best = std::max(best, s / win);
        }
    }
    return static_cast<float>(-0.691 + 10.0 * std::log10(best));
}

float Peak(const StereoClip& c) {
    float p = 0.0f;
    for (size_t i = 0; i < c.frames(); ++i) p = std::max(p, std::max(std::fabs(c.l[i]), std::fabs(c.r[i])));
    return p;
}

// Loudness-normalise to targetLufs (max momentary), never boosting peaks beyond +4 dB over the
// ceiling, then soft-knee limit to <= -1 dBFS, remove DC, trim silence, short fade-out.
void Finish(StereoClip& c, float targetLufs) {
    Biquad dl, dr;
    dl.Hp(16.0f);
    dr.Hp(16.0f);
    for (size_t i = 0; i < c.frames(); ++i) {
        c.l[i] = dl.Run(c.l[i]);
        c.r[i] = dr.Run(c.r[i]);
    }
    const float lufs = MaxMomentary(c);
    const float pk = std::max(1e-6f, Peak(c));
    float g = std::pow(10.0f, (targetLufs - lufs) / 20.0f);
    g = std::min(g, 1.6f * kCeiling / pk);
    const float knee = 0.70f;
    auto lim = [&](float x) {
        const float a = std::fabs(x);
        if (a <= knee) return x;
        const float y = knee + (kCeiling - knee) * std::tanh((a - knee) / (kCeiling - knee));
        return x < 0 ? -y : y;
    };
    for (size_t i = 0; i < c.frames(); ++i) {
        c.l[i] = lim(c.l[i] * g);
        c.r[i] = lim(c.r[i] * g);
    }
    // trim trailing silence below -72 dBFS, then 15 ms cosine fade
    size_t end = c.frames();
    const float floorA = 0.00025f;
    while (end > 0 && std::fabs(c.l[end - 1]) < floorA && std::fabs(c.r[end - 1]) < floorA) --end;
    end = std::min<size_t>(c.frames(), end + Frames(0.02f));
    c.l.resize(end);
    c.r.resize(end);
    const size_t fade = std::min<size_t>(Frames(0.015f), end);
    for (size_t i = 0; i < fade; ++i) {
        const float w = 0.5f * (1.0f - std::cos(kPi * static_cast<float>(i) / static_cast<float>(fade)));
        c.l[end - 1 - i] *= w;
        c.r[end - 1 - i] *= w;
    }
}

// ---------------------------------------------------------------------------------------------
// Sounds
// ---------------------------------------------------------------------------------------------
void SynthLaunch(StereoClip& out) {
    Rng r(101);
    StereoClip dry;
    Ensure(dry, Frames(3.0f));

    // Trigger sear / hammer click just before ignition
    {
        const float f[] = {3100, 4700, 7900}, tau[] = {0.006f, 0.004f, 0.003f}, a[] = {0.5f, 0.35f, 0.2f};
        MixMono(dry, Modal(r, f, tau, a, 3, 0.05f, 0.3f), 0.0f, 0.10f, 0.10f);
    }
    const float t0 = 0.012f;

    // Booster charge: N-wave pressure pulse + white-hot crack + low thump, driven into saturation
    {
        const size_t n = Frames(0.4f);
        Buf crack = Noise(r, n);
        for (size_t i = 0; i < n; ++i) {
            const float t = i / kSR;
            const float nw = (t < 0.0013f) ? (1.0f - 2.0f * t / 0.0013f) : 0.0f;
            crack[i] = 0.9f * nw + 0.8f * crack[i] * std::exp(-t / 0.006f);
        }
        HpBuf(crack, 120.0f);
        Buf body = NoiseBurst(r, 0.4f, 0.0007f, 0.045f, 0, 3500.0f);
        Buf thump = Thump(0.4f, 113.0f, 38.0f, 0.03f, 0.001f, 0.11f);
        for (size_t i = 0; i < n; ++i) crack[i] += 0.6f * body[i] + 0.9f * thump[i];
        Saturate(crack, 2.2f);
        MixMono(dry, crack, t0, 1.0f, 1.0f);
    }

    // Backblast roar (sweeping band of gas noise) + low rumble
    {
        const size_t n = Frames(0.9f);
        Buf bl = Noise(r, n), br = Noise(r, n);
        Biquad kl, kr;
        for (size_t i = 0; i < n; ++i) {
            const float t = i / kSR;
            if ((i & 31) == 0) {
                const float fc = 1800.0f * std::exp(-t / 0.35f) + 500.0f;
                kl.Bp(fc, 0.8f);
                kr.Bp(fc * 1.06f, 0.8f);
            }
            const float env = (1.0f - std::exp(-t / 0.003f)) * std::exp(-t / 0.17f);
            bl[i] = kl.Run(bl[i]) * env * 0.9f;
            br[i] = kr.Run(br[i]) * env * 0.9f;
        }
        FadeTail(bl, 0.2f);
        FadeTail(br, 0.2f);
        StereoClip bb;
        bb.l = std::move(bl);
        bb.r = std::move(br);
        MixStereo(dry, bb, t0, 1.0f);
        Buf rum = NoiseBurst(r, 0.9f, 0.005f, 0.33f, 0, 220.0f);
        FadeTail(rum, 0.3f);
        MixMono(dry, rum, t0, 1.1f, 1.1f);
    }

    // Sustainer ignition + flight: Doppler-swept motor noise receding (1/r, air absorption) + crackle
    {
        const float dur = 2.3f;
        const size_t n = Frames(dur);
        StereoClip w;
        Ensure(w, n);
        for (int ch = 0; ch < 2; ++ch) {
            Rng rc(200 + ch);
            Biquad b1, b2, lpA, crkHp, roar;
            crkHp.Hp(2500.0f);
            roar.Lp(480.0f, 0.8f);
            float* o = ch == 0 ? w.l.data() : w.r.data();
            float lpf = 9000.0f;
            for (size_t i = 0; i < n; ++i) {
                const float t = i / kSR;
                const float dop = 1.0f - 0.36f * (1.0f - std::exp(-t / 0.22f));
                const float dist = 4.0f + 120.0f * t + 60.0f * t * t;
                if ((i & 31) == 0) {
                    lpf = 9000.0f * std::exp(-dist / 220.0f) + 1200.0f;
                    b1.Bp(2600.0f * dop, 1.1f);
                    b2.Bp(950.0f * dop, 0.9f);
                    lpA.Lp(lpf, 0.7f);
                }
                const float amp = std::min(1.0f, t / 0.025f) * std::pow(4.0f / dist, 0.9f);
                const float nz = rc.Bi();
                float s = b1.Run(nz) * 0.8f + b2.Run(nz) * 0.7f;
                s = lpA.Run(s);
                float crk = (rc.Uni() < 260.0f / kSR) ? rc.Range(0.3f, 1.0f) * (rc.Uni() < 0.5f ? -1.0f : 1.0f) : 0.0f;
                crk = crkHp.Run(crk);
                const float lo = roar.Run(nz);
                o[i] = (s + 0.5f * crk + 0.9f * lo) * amp;
            }
        }
        FadeTail(w.l, 0.6f);
        FadeTail(w.r, 0.6f);
        MixStereo(dry, w, t0 + 0.085f, 1.0f);
    }

    // Outdoor space: diffuse reverb + terrain slap-back echoes
    StereoClip wet;
    Reverb(dry, wet, 0.86f, 0.45f, 1.0f, 1.8f, 0.02f);
    out = dry;
    MixStereo(out, wet, 0.0f, 0.28f);
    AddEcho(out, dry, 0.17f, 0.20f, 3000.0f, -0.4f);
    AddEcho(out, dry, 0.43f, 0.12f, 1800.0f, 0.5f);
    AddEcho(out, dry, 0.95f, 0.07f, 1100.0f, -0.2f);
    Finish(out, -10.5f);
}

void SynthBlastCrack(StereoClip& out) {
    Rng r(301);
    const size_t n = Frames(0.7f);
    StereoClip dry;
    Ensure(dry, n);
    for (int ch = 0; ch < 2; ++ch) {
        Rng rc(310 + ch);
        Buf b = Noise(rc, n);
        Buf mid = NoiseBurst(rc, 0.7f, 0.001f, 0.04f, 2, 1400.0f, 0.6f);
        Biquad hp, crkHp;
        hp.Hp(250.0f);
        crkHp.Hp(2000.0f);
        for (size_t i = 0; i < n; ++i) {
            const float t = i / kSR;
            const float nw = (t < 0.0028f) ? (1.0f - 2.0f * t / 0.0028f) : 0.0f;
            const float burst = hp.Run(b[i]) * std::exp(-t / 0.010f);
            const float rate = 2500.0f * std::exp(-t / 0.06f);
            float crk = (rc.Uni() < rate / kSR) ? rc.Bi() : 0.0f;
            crk = crkHp.Run(crk) * std::exp(-t / 0.09f);
            b[i] = nw + burst + 0.7f * mid[i] + 0.45f * crk;
        }
        Saturate(b, 3.0f);
        (ch == 0 ? dry.l : dry.r) = std::move(b);
    }
    StereoClip wet;
    Reverb(dry, wet, 0.70f, 0.30f, 1.0f, 0.5f, 0.008f);
    out = dry;
    MixStereo(out, wet, 0.0f, 0.12f);
    (void)r;
    Finish(out, -12.0f);
}

void SynthBlastBoom(StereoClip& out) {
    Rng r(401);
    const float dur = 3.0f;
    const size_t n = Frames(dur);
    Buf sub = Thump(dur, 85.0f, 27.0f, 0.07f, 0.003f, 0.5f);
    Buf body = NoiseBurst(r, dur, 0.002f, 0.2f, 0, 700.0f);
    StereoClip c;
    Ensure(c, n);
    for (int ch = 0; ch < 2; ++ch) {
        Rng rc(410 + ch);
        Buf rum = NoiseBurst(rc, dur, 0.008f, 0.9f, 0, 110.0f, 0.8f);
        LpBuf(rum, 140.0f, 0.7f);
        Buf s(n);
        for (size_t i = 0; i < n; ++i) s[i] = sub[i] + 2.2f * rum[i] + 0.45f * body[i];
        Saturate(s, 1.6f);
        FadeTail(s, 0.8f);
        (ch == 0 ? c.l : c.r) = std::move(s);
    }
    out = c;
    Finish(out, -11.0f);
}

void SynthBlastDebris(StereoClip& out) {
    Rng r(501);
    StereoClip c;
    Ensure(c, Frames(3.2f));
    for (int g = 0; g < 320; ++g) {
        const float t = 0.10f + 1.9f * std::pow(r.Uni(), 1.7f);
        const float tau = r.Range(0.003f, 0.02f);
        const float fc = r.Range(1200.0f, 6500.0f);
        const float amp = r.Range(0.05f, 0.35f) * std::exp(-(t - 0.1f) / 1.1f);
        Buf gr = NoiseBurst(r, tau * 6.0f, 0.0003f, tau, 2, fc, 1.4f);
        MixPan(c, gr, t, amp, r.Bi() * 0.8f);
    }
    for (int g = 0; g < 30; ++g) {
        const float t = 0.2f + 1.6f * std::pow(r.Uni(), 1.3f);
        const float tau = r.Range(0.02f, 0.06f);
        const float amp = r.Range(0.15f, 0.45f) * std::exp(-(t - 0.2f) / 1.4f);
        Buf th = NoiseBurst(r, tau * 6.0f, 0.001f, tau, 0, r.Range(200.0f, 600.0f));
        Buf tone = Thump(tau * 6.0f, r.Range(90.0f, 160.0f), r.Range(60.0f, 80.0f), 0.02f, 0.001f, tau);
        for (size_t i = 0; i < th.size(); ++i) th[i] += 0.5f * tone[i];
        MixPan(c, th, t, amp, r.Bi() * 0.6f);
    }
    for (int ch = 0; ch < 2; ++ch) {
        Rng rc(520 + ch);
        Buf h = Noise(rc, Frames(3.0f));
        HpBuf(h, 3000.0f);
        for (size_t i = 0; i < h.size(); ++i) {
            const float t = i / kSR;
            const float rise = Clampf((t - 0.15f) / 0.25f, 0.0f, 1.0f);
            const float dec = t > 0.4f ? std::exp(-(t - 0.4f) / 0.9f) : 1.0f;
            h[i] *= 0.06f * rise * rise * (3 - 2 * rise) * dec;
        }
        FadeTail(h, 0.6f);
        MixMono(c, h, 0.0f, ch == 0 ? 1.0f : 0.0f, ch == 0 ? 0.0f : 1.0f);
    }
    StereoClip wet;
    Reverb(c, wet, 0.78f, 0.4f, 1.0f, 0.8f, 0.01f);
    out = c;
    MixStereo(out, wet, 0.0f, 0.15f);
    Finish(out, -19.0f);
}

void SynthBlastTail(StereoClip& out) {
    Rng r(601);
    StereoClip exc;
    {
        Buf e = NoiseBurst(r, 1.2f, 0.005f, 0.18f, 0, 1200.0f);
        Buf s = Thump(1.2f, 60.0f, 38.0f, 0.1f, 0.004f, 0.3f);
        for (size_t i = 0; i < e.size(); ++i) e[i] += 0.6f * s[i];
        MixMono(exc, e, 0.0f, 1.0f, 1.0f);
    }
    StereoClip wet;
    Reverb(exc, wet, 0.95f, 0.55f, 1.0f, 6.0f, 0.06f);
    StereoClip c;
    Ensure(c, Frames(6.8f));
    MixStereo(c, wet, 0.0f, 0.8f);
    const float times[] = {0.30f, 0.62f, 0.98f, 1.42f, 1.95f, 2.60f, 3.30f};
    const float gains[] = {0.50f, 0.42f, 0.33f, 0.25f, 0.18f, 0.12f, 0.08f};
    const float lps[] = {2000, 1600, 1300, 1000, 800, 650, 500};
    const float pans[] = {-0.5f, 0.45f, -0.3f, 0.55f, -0.6f, 0.3f, -0.2f};
    for (int k = 0; k < 7; ++k) AddEcho(c, exc, times[k], gains[k], lps[k], pans[k]);
    // rolling modulation + overall darkening + fade-in (the direct sound lives in the other layers)
    Buf mod = SmoothRand(r, c.frames(), 4.0f);
    Biquad ll, lr;
    ll.Lp(2500.0f);
    lr.Lp(2500.0f);
    for (size_t i = 0; i < c.frames(); ++i) {
        const float t = i / kSR;
        const float fi = Clampf(t / 0.12f, 0.0f, 1.0f);
        const float m = (0.8f + 0.4f * mod[i]) * fi * fi;
        c.l[i] = ll.Run(c.l[i]) * m;
        c.r[i] = lr.Run(c.r[i]) * m;
    }
    out = c;
    Finish(out, -17.0f);
}

void SynthTitanKill(StereoClip& out) {
    Rng r(701);
    StereoClip c;
    Ensure(c, Frames(3.3f));
    // Body thump
    MixMono(c, Thump(0.5f, 85.0f, 45.0f, 0.05f, 0.001f, 0.07f), 0.0f, 0.85f, 0.85f);
    // Wet squelch: resonant band sweeping down, bubbly amplitude modulation
    {
        const size_t n = Frames(0.9f);
        Buf s = Noise(r, n);
        Buf am = SmoothRand(r, n, 32.0f);
        Biquad k;
        for (size_t i = 0; i < n; ++i) {
            const float t = i / kSR;
            if ((i & 15) == 0) k.Bp(1100.0f * std::exp(-t / 0.12f) + 260.0f, 3.5f);
            const float env = (1.0f - std::exp(-t / 0.002f)) * std::exp(-t / 0.17f);
            s[i] = k.Run(s[i]) * (0.35f + 0.65f * am[i]) * env * 2.2f;
        }
        FadeTail(s, 0.2f);
        MixMono(c, s, 0.0f, 0.9f, 0.9f);
    }
    // Meat tear: crunchy band noise with fast random gating
    {
        const size_t n = Frames(0.6f);
        Buf s = Noise(r, n);
        Buf gate = SmoothRand(r, n, 90.0f);
        BpBuf(s, 450.0f, 1.8f);
        for (size_t i = 0; i < n; ++i) s[i] *= gate[i] * gate[i] * std::exp(-(i / kSR) / 0.12f) * 1.6f;
        MixMono(c, s, 0.02f, 0.35f, 0.35f);
    }
    // Splatter droplets
    for (int d = 0; d < 140; ++d) {
        const float t = 0.01f + 0.75f * std::pow(r.Uni(), 1.5f);
        const float len = r.Range(0.004f, 0.012f);
        const float f0 = r.Range(900.0f, 2200.0f), f1 = f0 * r.Range(1.4f, 2.2f);
        Buf b(Frames(len));
        float ph = 0.0f;
        for (size_t i = 0; i < b.size(); ++i) {
            const float u = static_cast<float>(i) / static_cast<float>(b.size());
            ph += kTwoPi * (f0 + (f1 - f0) * u) / kSR;
            b[i] = (std::sin(ph) + 0.3f * r.Bi()) * std::sin(kPi * u);
        }
        MixPan(c, b, t, r.Range(0.04f, 0.2f) * std::exp(-t / 0.5f), r.Bi() * 0.7f);
    }
    // Titan steam: hiss swelling and fading, fluttering, wide stereo
    for (int ch = 0; ch < 2; ++ch) {
        Rng rc(720 + ch);
        Buf h = Noise(rc, Frames(3.1f));
        Biquad hp, pk;
        hp.Hp(1800.0f);
        pk.Peak(5500.0f, 1.0f, 6.0f);
        for (size_t i = 0; i < h.size(); ++i) {
            const float t = i / kSR;
            const float rise = 1.0f - std::exp(-t / 0.18f);
            const float dec = t > 0.4f ? std::exp(-(t - 0.4f) / 1.2f) : 1.0f;
            const float flut = 1.0f + 0.18f * std::sin(kTwoPi * 11.0f * t + 0.6f * std::sin(kTwoPi * 0.7f * t + ch));
            h[i] = pk.Run(hp.Run(h[i])) * rise * dec * flut * 0.32f;
        }
        FadeTail(h, 0.9f);
        MixMono(c, h, 0.06f, ch == 0 ? 1.0f : 0.0f, ch == 0 ? 0.0f : 1.0f);
    }
    // Pressure-release burst (rising band)
    {
        const size_t n = Frames(0.8f);
        Buf s = Noise(r, n);
        Biquad k;
        for (size_t i = 0; i < n; ++i) {
            const float t = i / kSR;
            if ((i & 31) == 0) k.Bp(1800.0f + 2400.0f * Clampf(t / 0.35f, 0.0f, 1.0f), 1.5f);
            s[i] = k.Run(s[i]) * std::exp(-t / 0.25f) * (1.0f - std::exp(-t / 0.01f));
        }
        MixMono(c, s, 0.03f, 0.25f, 0.22f);
    }
    StereoClip wet;
    Reverb(c, wet, 0.80f, 0.4f, 1.0f, 0.9f, 0.01f);
    out = c;
    MixStereo(out, wet, 0.0f, 0.12f);
    Finish(out, -14.0f);
}

void Clank(Rng& r, StereoClip& c, float at, float pitch, float gain) {
    const float f[] = {610, 1125, 1790, 2630, 3720}, tau[] = {0.18f, 0.12f, 0.09f, 0.06f, 0.04f},
                a[] = {1.0f, 0.7f, 0.5f, 0.35f, 0.25f};
    Buf m = Modal(r, f, tau, a, 5, 0.6f, 0.4f, pitch);
    Buf th = Thump(0.2f, 160.0f * pitch, 120.0f * pitch, 0.02f, 0.001f, 0.04f);
    for (size_t i = 0; i < th.size(); ++i) m[i] += 0.6f * th[i];
    MixPan(c, m, at, 0.45f * gain, 0.15f);
}

void Latch(Rng& r, StereoClip& c, float at, float pitch, float gain) {
    const float f[] = {2900, 4400, 6100}, tau[] = {0.02f, 0.015f, 0.01f}, a[] = {1.0f, 0.6f, 0.4f};
    MixPan(c, Modal(r, f, tau, a, 3, 0.08f, 0.6f, pitch), at, 0.35f * gain, 0.2f);
}

void SynthDraw(StereoClip& out) {
    Rng r(801);
    StereoClip c;
    Ensure(c, Frames(1.0f));
    MixPan(c, Rustle(r, 0.4f, 0.0f, 0.36f, 2200.0f, 22.0f), 0.0f, 1.1f, -0.2f);
    MixPan(c, Rustle(r, 0.2f, 0.0f, 0.15f, 2800.0f, 30.0f), 0.45f, 0.6f, 0.1f);
    Clank(r, c, 0.36f, 1.0f, 1.0f);
    Latch(r, c, 0.62f, 1.0f, 1.0f);
    Latch(r, c, 0.655f, 1.12f, 0.8f);
    StereoClip wet;
    Reverb(c, wet, 0.72f, 0.4f, 1.0f, 0.4f, 0.005f);
    out = c;
    MixStereo(out, wet, 0.0f, 0.08f);
    Finish(out, -21.0f);
}

void SynthStow(StereoClip& out) {
    Rng r(901);
    StereoClip c;
    Ensure(c, Frames(1.0f));
    Latch(r, c, 0.03f, 0.95f, 0.9f);
    Latch(r, c, 0.065f, 1.05f, 0.7f);
    MixPan(c, Rustle(r, 0.45f, 0.0f, 0.38f, 2000.0f, 20.0f), 0.10f, 1.0f, 0.2f);
    Clank(r, c, 0.50f, 0.92f, 0.75f);
    MixPan(c, NoiseBurst(r, 0.15f, 0.002f, 0.03f, 0, 500.0f), 0.66f, 0.35f, 0.0f);
    StereoClip wet;
    Reverb(c, wet, 0.72f, 0.4f, 1.0f, 0.4f, 0.005f);
    out = c;
    MixStereo(out, wet, 0.0f, 0.08f);
    Finish(out, -22.0f);
}

void SynthScope(StereoClip& out, bool in) {
    Rng r(in ? 1001 : 1002);
    StereoClip c;
    Ensure(c, Frames(0.25f));
    const float f[] = {in ? 2400.0f : 2100.0f, in ? 3900.0f : 3500.0f}, tau[] = {0.006f, 0.004f}, a[] = {1.0f, 0.6f};
    if (in) {
        MixMono(c, NoiseBurst(r, 0.12f, 0.002f, 0.018f, 0, 900.0f), 0.0f, 0.4f, 0.4f);
        MixMono(c, Modal(r, f, tau, a, 2, 0.05f, 0.08f), 0.012f, 0.08f, 0.08f);
    } else {
        MixMono(c, Modal(r, f, tau, a, 2, 0.05f, 0.08f), 0.0f, 0.06f, 0.06f);
        MixMono(c, NoiseBurst(r, 0.12f, 0.003f, 0.025f, 0, 700.0f), 0.01f, 0.25f, 0.25f);
    }
    out = c;
    // The metal strike can start at a nonzero sample. Ease in both
    // contacts and keep short eyecup sounds below dialogue.
    for (size_t i = 0; i < Frames(0.002f); ++i) {
        const float w = 0.5f - 0.5f * std::cos(kPi * i / Frames(0.002f));
        out.l[i] *= w;
        out.r[i] *= w;
    }
    Finish(out, in ? -35.0f : -37.0f);
}

void SynthReload(StereoClip& out) {
    Rng r(1101);
    StereoClip c;
    Ensure(c, Frames(1.2f));
    {
        const size_t n = Frames(0.22f);
        Buf s = Noise(r, n);
        Buf jit = SmoothRand(r, n, 60.0f);
        Biquad k;
        for (size_t i = 0; i < n; ++i) {
            const float t = i / kSR;
            if ((i & 31) == 0) k.Bp(900.0f + 1500.0f * t / 0.22f, 1.2f);
            s[i] = k.Run(s[i]) * jit[i] * std::sin(kPi * t / 0.22f);
        }
        MixPan(c, s, 0.0f, 0.4f, -0.1f);
    }
    {
        const float f[] = {380, 920, 1610, 2480}, tau[] = {0.14f, 0.1f, 0.07f, 0.05f}, a[] = {1.0f, 0.6f, 0.4f, 0.25f};
        Buf m = Modal(r, f, tau, a, 4, 0.5f, 0.5f);
        Buf th = Thump(0.2f, 140.0f, 100.0f, 0.02f, 0.001f, 0.05f);
        for (size_t i = 0; i < th.size(); ++i) m[i] += 0.8f * th[i];
        MixPan(c, m, 0.25f, 0.5f, 0.0f);
    }
    Latch(r, c, 0.45f, 1.1f, 0.9f);
    Latch(r, c, 0.47f, 1.25f, 0.6f);
    out = c;
    Finish(out, -20.0f);
}

} // namespace

const char* SynthSoundName(SynthSound s) {
    switch (s) {
        case SynthSound::Draw: return "draw";
        case SynthSound::Stow: return "stow";
        case SynthSound::ScopeIn: return "scope_in";
        case SynthSound::ScopeOut: return "scope_out";
        case SynthSound::Launch: return "launch";
        case SynthSound::BlastCrack: return "blast_crack";
        case SynthSound::BlastBoom: return "blast_boom";
        case SynthSound::BlastDebris: return "blast_debris";
        case SynthSound::BlastTail: return "blast_tail";
        case SynthSound::TitanKill: return "titan_kill";
        case SynthSound::Reload: return "reload";
        default: return "unknown";
    }
}

void SynthesizeSound(SynthSound s, StereoClip& out) {
    out = StereoClip{};
    switch (s) {
        case SynthSound::Draw: SynthDraw(out); break;
        case SynthSound::Stow: SynthStow(out); break;
        case SynthSound::ScopeIn: SynthScope(out, true); break;
        case SynthSound::ScopeOut: SynthScope(out, false); break;
        case SynthSound::Launch: SynthLaunch(out); break;
        case SynthSound::BlastCrack: SynthBlastCrack(out); break;
        case SynthSound::BlastBoom: SynthBlastBoom(out); break;
        case SynthSound::BlastDebris: SynthBlastDebris(out); break;
        case SynthSound::BlastTail: SynthBlastTail(out); break;
        case SynthSound::TitanKill: SynthTitanKill(out); break;
        case SynthSound::Reload: SynthReload(out); break;
        default: break;
    }
}

float MeasureMaxMomentaryLufs(const StereoClip& c) { return MaxMomentary(c); }

float MeasurePeakDbfs(const StereoClip& c) {
    const float p = Peak(c);
    return p > 0.0f ? 20.0f * std::log10(p) : -120.0f;
}

} // namespace rpg7
