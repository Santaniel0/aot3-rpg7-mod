"""
Procedural Studio-Grade RPG-7 "Argument" SFX Synthesizer (48 kHz Stereo WAV + OGG)
for Attack on Titan 3 (A.O.T. 3) RPG-7 / Bazooka Mod.

Zero external DSP dependencies beyond numpy + wave + imageio_ffmpeg (for OGG export).
Generates:
  - rpg7_draw.wav / .ogg           (shoulder mount, 40mm steel tube ring, PG-7V latch & hammer cock)
  - rpg7_fire_and_blast.wav / .ogg (combined launch THOOMP + rocket sustainer whoosh + apocalyptic shockwave blast)
  - rpg7_fire_only.wav / .ogg      (modular launch THOOMP + rocket sustainer tail, synced to SE 0x69)
  - rpg7_blast_only.wav / .ogg     (modular sub-bass detonation + debris + Shiganshina canyon echo, synced to SE 0x1c3)
"""

import os
import wave
import subprocess
import numpy as np

SR = 48000
OUT_DIR = os.path.dirname(os.path.abspath(__file__))


def _fft_filter(x: np.ndarray, low_hz: float = None, high_hz: float = None, order: int = 4) -> np.ndarray:
    """Zero-phase Butterworth-like frequency-domain filter using rFFT (pure numpy)."""
    n = len(x)
    nfft = 1 << (n - 1).bit_length()
    freqs = np.fft.rfftfreq(nfft, d=1.0 / SR)
    H = np.ones_like(freqs)
    eps = 1e-9
    if low_hz is not None and low_hz > 0:
        H *= 1.0 / np.sqrt(1.0 + (low_hz / np.maximum(freqs, eps)) ** (2 * order))
        H[0] = 0.0
    if high_hz is not None and high_hz < SR * 0.5:
        H *= 1.0 / np.sqrt(1.0 + (freqs / high_hz) ** (2 * order))
    X = np.fft.rfft(x, n=nfft)
    y = np.fft.irfft(X * H, n=nfft)[:n]
    return y


def _biquad_resonator(x: np.ndarray, f0: float, q: float) -> np.ndarray:
    """Constant-peak-gain bandpass resonator in frequency domain."""
    n = len(x)
    nfft = 1 << (n - 1).bit_length()
    freqs = np.fft.rfftfreq(nfft, d=1.0 / SR)
    w = freqs / max(f0, 1.0)
    bw = 1.0 / max(q, 0.25)
    # Second-order resonant transfer magnitude
    denom = np.sqrt((1.0 - w * w) ** 2 + (bw * w) ** 2)
    H = (bw * w) / np.maximum(denom, 1e-6)
    return np.fft.irfft(np.fft.rfft(x, n=nfft) * H, n=nfft)[:n]


def _soft_clip(x: np.ndarray, drive: float = 1.5) -> np.ndarray:
    """Warm analog-style asymmetric saturation."""
    y = np.tanh(x * drive) / np.tanh(drive)
    return y


def _add_at(buf: np.ndarray, seg: np.ndarray, t_sec: float, gain_l: float = 1.0, gain_r: float = None):
    if gain_r is None:
        gain_r = gain_l
    i0 = int(round(t_sec * SR))
    if i0 >= buf.shape[0]:
        return
    seg_arr = seg
    if seg_arr.ndim == 1:
        n = min(len(seg_arr), buf.shape[0] - i0)
        if n > 0:
            buf[i0:i0 + n, 0] += seg_arr[:n] * gain_l
            buf[i0:i0 + n, 1] += seg_arr[:n] * gain_r
    else:
        n = min(seg_arr.shape[0], buf.shape[0] - i0)
        if n > 0:
            buf[i0:i0 + n, 0] += seg_arr[:n, 0] * gain_l
            buf[i0:i0 + n, 1] += seg_arr[:n, 1] * gain_r


def _modal_hit(duration: float, modes, noise_burst_ms: float = 4.0, rng=None) -> np.ndarray:
    """Synthesize metallic/wooden impact from modal frequencies (freq, amp, decay_s)."""
    if rng is None:
        rng = np.random.default_rng(42)
    n = int(duration * SR)
    t = np.arange(n, dtype=np.float64) / SR
    out = np.zeros(n, dtype=np.float64)
    # Fast attack envelope (0.6 ms)
    atk = np.minimum(1.0, t / 0.0006)
    for freq, amp, dec in modes:
        ph = rng.uniform(0, 2 * np.pi)
        # Subtle pitch drop on impact strike
        f_inst = freq * (1.0 + 0.015 * np.exp(-t / 0.006))
        phase = 2.0 * np.pi * np.cumsum(f_inst) / SR + ph
        out += amp * np.sin(phase) * np.exp(-t / dec) * atk
    # Add short broadband contact click
    bn = int((noise_burst_ms / 1000.0) * SR)
    if bn > 0 and bn <= n:
        burst = rng.standard_normal(bn) * np.exp(-np.linspace(0, 6.0, bn))
        out[:bn] += _fft_filter(burst, low_hz=900, high_hz=11000, order=2) * 0.45
    return out


def _canyon_reverb(stereo: np.ndarray, wet: float = 0.34, rng=None) -> np.ndarray:
    """Outdoor Shiganshina urban wall / street canyon multi-tap echoes + diffuse tail."""
    if rng is None:
        rng = np.random.default_rng(777)
    n = stereo.shape[0]
    out = stereo.copy()
    # Early street-wall reflections: (delay_s, gain_l, gain_r, lpf_hz)
    taps = [
        (0.042, 0.22, 0.14, 4200),
        (0.079, 0.13, 0.24, 3400),
        (0.128, 0.20, 0.11, 2600),
        (0.189, 0.10, 0.19, 2000),
        (0.275, 0.15, 0.12, 1400),
        (0.385, 0.09, 0.13, 980),
        (0.520, 0.09, 0.08, 680),
        (0.690, 0.06, 0.07, 480),
    ]
    mono = 0.5 * (stereo[:, 0] + stereo[:, 1])
    rev = np.zeros_like(stereo)
    for dly, gl, gr, lpf in taps:
        d = int(dly * SR)
        if d >= n:
            continue
        filt = _fft_filter(mono[:n - d], low_hz=30, high_hz=lpf, order=2)
        rev[d:, 0] += filt * gl
        rev[d:, 1] += filt * gr
    # Diffuse low-end thunder tail via short noise-IR convolution (FFT)
    ir_len = int(1.6 * SR)
    t_ir = np.arange(ir_len, dtype=np.float64) / SR
    ir_l = rng.standard_normal(ir_len) * np.exp(-t_ir / 0.48) * (1.0 - np.exp(-t_ir / 0.035))
    ir_r = rng.standard_normal(ir_len) * np.exp(-t_ir / 0.51) * (1.0 - np.exp(-t_ir / 0.038))
    ir_l = _fft_filter(ir_l, low_hz=28, high_hz=720, order=2)
    ir_r = _fft_filter(ir_r, low_hz=28, high_hz=720, order=2)
    ir_l /= (np.sqrt(np.sum(ir_l ** 2)) + 1e-9)
    ir_r /= (np.sqrt(np.sum(ir_r ** 2)) + 1e-9)

    nfft = 1 << (n + ir_len - 1).bit_length()
    M = np.fft.rfft(mono, n=nfft)
    tail_l = np.fft.irfft(M * np.fft.rfft(ir_l, n=nfft), n=nfft)[:n]
    tail_r = np.fft.irfft(M * np.fft.rfft(ir_r, n=nfft), n=nfft)[:n]
    rev[:, 0] += tail_l * 0.42
    rev[:, 1] += tail_r * 0.42

    out += rev * wet
    return out


def _master_normalize(stereo: np.ndarray, target_peak_db: float = -0.5) -> np.ndarray:
    """DC-block, gentle limiter, fade-out tail, peak normalize."""
    # Remove sub-18Hz DC rumble
    out = np.zeros_like(stereo)
    out[:, 0] = _fft_filter(stereo[:, 0], low_hz=20.0, high_hz=20500.0, order=2)
    out[:, 1] = _fft_filter(stereo[:, 1], low_hz=20.0, high_hz=20500.0, order=2)
    # Soft peak safety
    peak = np.max(np.abs(out))
    if peak > 1e-9:
        out = out / peak
    # Smooth 30ms fade-out at the very end to prevent click
    fade_n = min(int(0.03 * SR), out.shape[0] // 8)
    fade = np.linspace(1.0, 0.0, fade_n) ** 2
    out[-fade_n:, 0] *= fade
    out[-fade_n:, 1] *= fade
    target_lin = 10.0 ** (target_peak_db / 20.0)
    out *= target_lin
    return np.clip(out, -0.999, 0.999)


def synthesize_rpg7_draw() -> np.ndarray:
    """
    1.15s crisp RPG-7 equip/ready Foley:
      - Canvas sling & shoulder mount thump
      - 40mm steel tube resonant knock & wood heat-shield clack
      - PG-7V warhead slide & bayonet detent lock
      - Hammer cock & safety pin crisp metallic snap
    """
    rng = np.random.default_rng(1961)  # RPG-7 adoption year 1961
    dur = 1.15
    buf = np.zeros((int(dur * SR), 2), dtype=np.float64)

    # 1. Canvas sling brush + heavy shoulder thump (0.01s..0.22s)
    n1 = int(0.24 * SR)
    t1 = np.arange(n1) / SR
    cloth = rng.standard_normal(n1)
    cloth = _fft_filter(cloth, low_hz=240, high_hz=1850, order=2)
    env1 = np.sin(np.pi * np.clip(t1 / 0.19, 0, 1)) ** 1.6 * np.exp(-t1 / 0.14)
    _add_at(buf, cloth * env1 * 0.40, 0.01, 0.85, 1.0)

    # Shoulder mount low thud at 0.14s
    n_th = int(0.14 * SR)
    t_th = np.arange(n_th) / SR
    thud_f = 95.0 * np.exp(-t_th / 0.03) + 48.0
    thud = np.sin(2 * np.pi * np.cumsum(thud_f) / SR) * np.exp(-t_th / 0.032) * np.minimum(1.0, t_th / 0.003)
    thud += _fft_filter(rng.standard_normal(n_th), low_hz=60, high_hz=320, order=2) * np.exp(-t_th / 0.025) * 0.55
    _add_at(buf, thud * 0.72, 0.13, 0.92, 1.0)

    # 2. Hollow 40mm steel launch tube ring + wooden grip knock (0.18s)
    tube_hit = _modal_hit(
        0.34,
        modes=[
            (288.0, 0.42, 0.085),
            (576.0, 0.34, 0.068),
            (1148.0, 0.26, 0.048),
            (2380.0, 0.18, 0.032),
            (4160.0, 0.11, 0.018),
            (635.0, 0.28, 0.022),  # wood guard knock
        ],
        noise_burst_ms=5.0,
        rng=rng,
    )
    _add_at(buf, tube_hit * 0.65, 0.18, 0.78, 1.0)

    # 3. Warhead sleeve metal-on-metal slide (0.31s..0.48s)
    n_sl = int(0.19 * SR)
    t_sl = np.arange(n_sl) / SR
    raw_sl = rng.standard_normal(n_sl)
    slide = (_biquad_resonator(raw_sl, 2150.0, 6.0) * 0.6 +
             _biquad_resonator(raw_sl, 3850.0, 8.0) * 0.45 +
             _fft_filter(raw_sl, low_hz=1200, high_hz=6500, order=2) * 0.25)
    env_sl = np.minimum(1.0, t_sl / 0.025) * np.exp(-np.maximum(0, t_sl - 0.10) / 0.035)
    _add_at(buf, slide * env_sl * 0.34, 0.31, 0.72, 1.0)

    # 4. PG-7V bayonet locking latch CLACK-CLINK (0.47s & 0.505s)
    latch1 = _modal_hit(
        0.22,
        modes=[
            (1680.0, 0.45, 0.026),
            (3120.0, 0.40, 0.020),
            (5420.0, 0.30, 0.014),
            (7950.0, 0.18, 0.009),
            (410.0,  0.38, 0.032),  # tube body thump
        ],
        noise_burst_ms=3.2,
        rng=rng,
    )
    _add_at(buf, _soft_clip(latch1, 1.8) * 0.92, 0.47, 0.85, 1.0)

    latch2 = _modal_hit(
        0.16,
        modes=[
            (2440.0, 0.42, 0.018),
            (4680.0, 0.38, 0.013),
            (8400.0, 0.24, 0.008),
        ],
        noise_burst_ms=2.0,
        rng=rng,
    )
    _add_at(buf, latch2 * 0.78, 0.508, 0.90, 0.95)

    # 5. External hammer cock + safety flip crisp snap (0.69s & 0.735s)
    cock1 = _modal_hit(
        0.15,
        modes=[
            (2980.0, 0.46, 0.016),
            (5620.0, 0.42, 0.011),
            (9200.0, 0.26, 0.007),
            (920.0,  0.22, 0.020),
        ],
        noise_burst_ms=1.8,
        rng=rng,
    )
    _add_at(buf, _soft_clip(cock1, 1.5) * 0.85, 0.69, 0.96, 0.88)

    # Tiny spring settle ping
    cock2 = _modal_hit(
        0.14,
        modes=[
            (3820.0, 0.28, 0.022),
            (6950.0, 0.22, 0.014),
        ],
        noise_burst_ms=1.2,
        rng=rng,
    )
    _add_at(buf, cock2 * 0.46, 0.732, 0.92, 0.86)

    # Subtle tight outdoor dry reflection (very low wet so foley stays ultra-crisp)
    buf = _canyon_reverb(buf, wet=0.07, rng=rng)
    return _master_normalize(buf, target_peak_db=-1.0)


def synthesize_rpg7_fire_segment(rng) -> np.ndarray:
    """
    0.95s authentic RPG-7 launch:
      - Supersonic primer & booster crack
      - Hollow 40mm tube pressure THOOMP (pitch-dropped cylindrical resonance)
      - Wide venturi backblast roar
      - 2-stage PG-7V rocket sustainer ignition + Doppler supersonic hiss/whoosh
    """
    dur = 0.95
    n = int(dur * SR)
    t = np.arange(n, dtype=np.float64) / SR
    buf = np.zeros((n, 2), dtype=np.float64)

    # A. Primer crack + sharp muzzle pressure impulse (0.000..0.035s)
    crack = rng.standard_normal(int(0.05 * SR))
    t_c = np.arange(len(crack)) / SR
    crack_env = np.minimum(1.0, t_c / 0.0004) * np.exp(-t_c / 0.0065)
    crack_sig = _fft_filter(crack, low_hz=450, high_hz=15000, order=2) * crack_env
    crack_sig = _soft_clip(crack_sig * 2.2, 2.2)
    _add_at(buf, crack_sig * 0.95, 0.0, 1.0, 0.96)

    # B. Iconic hollow tube THOOMP (cylindrical resonance sweeping 215 Hz -> 58 Hz)
    n_th = int(0.32 * SR)
    t_th = np.arange(n_th) / SR
    f0 = 58.0 + 160.0 * np.exp(-t_th / 0.022)
    ph = 2.0 * np.pi * np.cumsum(f0) / SR
    thoomp = (
        1.00 * np.sin(ph) +
        0.52 * np.sin(2.0 * ph + 0.4) * np.exp(-t_th / 0.065) +
        0.28 * np.sin(3.02 * ph + 1.1) * np.exp(-t_th / 0.042) +
        0.16 * np.sin(5.1 * ph) * np.exp(-t_th / 0.025)
    )
    # Add metallic launch tube bark (290 Hz & 580 Hz)
    tube_bark = _modal_hit(0.28, [(292.0, 0.45, 0.055), (585.0, 0.30, 0.038), (1180.0, 0.16, 0.022)], 3.0, rng)
    thoomp_env = np.minimum(1.0, t_th / 0.0022) * np.exp(-t_th / 0.088)
    thoomp = _soft_clip(thoomp * thoomp_env * 1.9, 2.4)
    _add_at(buf, thoomp * 1.15, 0.002, 1.0, 1.0)
    _add_at(buf, tube_bark * 0.48, 0.001, 0.92, 1.0)

    # C. Venturi backblast broadband exhaust roar (stereo wide!)
    n_bb = int(0.38 * SR)
    t_bb = np.arange(n_bb) / SR
    bb_l = rng.standard_normal(n_bb)
    bb_r = rng.standard_normal(n_bb)
    bb_lo_l = _fft_filter(bb_l, low_hz=55, high_hz=680, order=2)
    bb_lo_r = _fft_filter(bb_r, low_hz=55, high_hz=680, order=2)
    bb_hi_l = _fft_filter(bb_l, low_hz=700, high_hz=5600, order=2)
    bb_hi_r = _fft_filter(bb_r, low_hz=700, high_hz=5600, order=2)
    env_bb_lo = np.minimum(1.0, t_bb / 0.004) * np.exp(-t_bb / 0.115)
    env_bb_hi = np.minimum(1.0, t_bb / 0.003) * np.exp(-t_bb / 0.068)
    bb_st = np.column_stack([
        _soft_clip((bb_lo_l * env_bb_lo * 0.95 + bb_hi_l * env_bb_hi * 0.72), 1.8),
        _soft_clip((bb_lo_r * env_bb_lo * 0.95 + bb_hi_r * env_bb_hi * 0.72), 1.8),
    ])
    _add_at(buf, bb_st * 0.88, 0.004, 1.0, 1.0)

    # D. 2-Stage PG-7V Rocket Sustainer Ignition (0.14s) + Supersonic Flight Hiss/Whoosh (0.14s..0.88s)
    n_rk = int(0.76 * SR)
    t_rk = np.arange(n_rk) / SR
    # Secondary ignition flare at 0.03s into segment
    rk_l = rng.standard_normal(n_rk)
    rk_r = rng.standard_normal(n_rk)
    # Multi-band time-crossfaded Doppler sweep (high hiss -> mid-low roar as rocket races away)
    hi_band_l = _fft_filter(rk_l, low_hz=2200, high_hz=9200, order=2)
    hi_band_r = _fft_filter(rk_r, low_hz=2200, high_hz=9200, order=2)
    mid_band_l = _fft_filter(rk_l, low_hz=620, high_hz=2600, order=2)
    mid_band_r = _fft_filter(rk_r, low_hz=620, high_hz=2600, order=2)
    # Subtle whistling turbine/fin harmonic sweeping down 1450 Hz -> 680 Hz
    whistle_f = 680.0 + 820.0 * np.exp(-t_rk / 0.24)
    whistle = np.sin(2.0 * np.pi * np.cumsum(whistle_f) / SR) * 0.08 * np.exp(-t_rk / 0.35)

    env_hi = np.minimum(1.0, t_rk / 0.025) * np.exp(-t_rk / 0.18)
    env_mid = np.minimum(1.0, t_rk / 0.045) * np.exp(-t_rk / 0.36)
    rk_st = np.column_stack([
        hi_band_l * env_hi * 0.58 + mid_band_l * env_mid * 0.65 + whistle,
        hi_band_r * env_hi * 0.58 + mid_band_r * env_mid * 0.65 + whistle,
    ])
    # Sustainer kick pop at ignition
    ign_pop = _fft_filter(rng.standard_normal(int(0.07 * SR)), low_hz=120, high_hz=2400, order=2)
    ign_pop *= np.exp(-np.arange(len(ign_pop)) / (0.018 * SR))
    _add_at(buf, ign_pop * 0.52, 0.145, 0.94, 1.0)
    _add_at(buf, _soft_clip(rk_st, 1.4) * 0.72, 0.14, 1.0, 1.0)

    return buf


def synthesize_rpg7_blast_segment(rng) -> np.ndarray:
    """
    2.95s APOCALYPTIC TITAN-HEAD-OBLITERATING SHOCKWAVE EXPLOSION:
      - Instant 1.5 ms supersonic detonation shockfront crack
      - Seismic chest-rattling sub-bass drop (62 Hz -> 24 Hz) + harmonic exciter
      - Massive fireball mid-low roar & violent pressure wave
      - Shrapnel / bone / masonry debris crackle bursts + Titan steam hiss
      - Shiganshina Wall / Street canyon echoes & rolling thunder tail
    """
    dur = 2.95
    n = int(dur * SR)
    t = np.arange(n, dtype=np.float64) / SR
    buf = np.zeros((n, 2), dtype=np.float64)

    # 1. Supersonic Shockfront Transient Crack (0.000..0.090s)
    n_tr = int(0.11 * SR)
    t_tr = np.arange(n_tr) / SR
    tr_l = rng.standard_normal(n_tr)
    tr_r = rng.standard_normal(n_tr)
    env_tr = np.minimum(1.0, t_tr / 0.0005) * np.exp(-t_tr / 0.018)
    # Sharp white-hot blast snap & tearing air crack
    snap_l = _fft_filter(tr_l, low_hz=280, high_hz=16500, order=2) * env_tr
    snap_r = _fft_filter(tr_r, low_hz=280, high_hz=16500, order=2) * env_tr
    _add_at(buf, np.column_stack([_soft_clip(snap_l * 2.8, 2.5), _soft_clip(snap_r * 2.8, 2.5)]) * 1.65, 0.0, 1.0, 1.0)

    # 2. Chest-Kick Punch (165 Hz -> 42 Hz over 110ms)
    n_pk = int(0.45 * SR)
    t_pk = np.arange(n_pk) / SR
    f_pk = 42.0 + 135.0 * np.exp(-t_pk / 0.030)
    ph_pk = 2.0 * np.pi * np.cumsum(f_pk) / SR
    punch = (np.sin(ph_pk) + 0.55 * np.sin(2.0 * ph_pk) * np.exp(-t_pk / 0.09) + 0.28 * np.sin(3.0 * ph_pk) * np.exp(-t_pk / 0.06))
    punch *= np.minimum(1.0, t_pk / 0.0015) * np.exp(-t_pk / 0.14)
    punch = _soft_clip(punch * 2.2, 2.5)
    _add_at(buf, punch * 1.25, 0.001, 1.0, 1.0)

    # 3. Deep Sub-Bass Seismic Shockwave Drop (58 Hz -> 25 Hz sustained rumble over 1.7s)
    n_sb = int(1.95 * SR)
    t_sb = np.arange(n_sb) / SR
    f_sb = 25.0 + 35.0 * np.exp(-t_sb / 0.24)
    ph_sb = 2.0 * np.pi * np.cumsum(f_sb) / SR
    # Modulate sub rumble slowly with low-passed noise for organic rolling shockwave feel
    mod = 1.0 + 0.28 * _fft_filter(rng.standard_normal(n_sb), low_hz=1.5, high_hz=11.0, order=2)
    sub = (0.76 * np.sin(ph_sb) + 0.42 * np.sin(2.0 * ph_sb + 0.2) + 0.24 * np.sin(3.0 * ph_sb)) * mod
    sub_env = np.minimum(1.0, t_sb / 0.012) * np.exp(-t_sb / 0.58)
    sub = _soft_clip(sub * sub_env * 1.7, 2.0)
    _add_at(buf, sub * 0.90, 0.004, 1.0, 1.0)

    # 4. Massive Fireball Low-Mid Roar (40..1800 Hz, stereo turbulent!)
    n_fb = int(2.25 * SR)
    t_fb = np.arange(n_fb) / SR
    fb_l = rng.standard_normal(n_fb)
    fb_r = rng.standard_normal(n_fb)
    # Slow turbulent billowing LFO
    billow_l = 1.0 + 0.48 * _fft_filter(rng.standard_normal(n_fb), low_hz=2.0, high_hz=15.0, order=2)
    billow_r = 1.0 + 0.48 * _fft_filter(rng.standard_normal(n_fb), low_hz=2.0, high_hz=15.0, order=2)
    roar_lo_l = _fft_filter(fb_l, low_hz=45, high_hz=320, order=2) * billow_l
    roar_lo_r = _fft_filter(fb_r, low_hz=45, high_hz=320, order=2) * billow_r
    roar_md_l = _fft_filter(fb_l, low_hz=260, high_hz=1850, order=2) * billow_l
    roar_md_r = _fft_filter(fb_r, low_hz=260, high_hz=1850, order=2) * billow_r
    roar_hi_l = _fft_filter(fb_l, low_hz=1600, high_hz=5800, order=2) * billow_l
    roar_hi_r = _fft_filter(fb_r, low_hz=1600, high_hz=5800, order=2) * billow_r

    env_rlo = np.minimum(1.0, t_fb / 0.008) * np.exp(-t_fb / 0.64)
    env_rmd = np.minimum(1.0, t_fb / 0.005) * np.exp(-t_fb / 0.38)
    env_rhi = np.minimum(1.0, t_fb / 0.003) * np.exp(-t_fb / 0.16)
    fireball = np.column_stack([
        _soft_clip(roar_lo_l * env_rlo * 1.45 + roar_md_l * env_rmd * 1.35 + roar_hi_l * env_rhi * 0.78, 2.1),
        _soft_clip(roar_lo_r * env_rlo * 1.45 + roar_md_r * env_rmd * 1.35 + roar_hi_r * env_rhi * 0.78, 2.1),
    ])
    _add_at(buf, fireball * 1.25, 0.003, 1.0, 1.0)

    # 5. Shrapnel / Shattering Titan Bone & Debris Crackle + Hot Titan Steam Rush
    n_db = int(1.65 * SR)
    t_db = np.arange(n_db) / SR
    # Sparse high-energy impulses for violent crackle / rock-debris pops
    crackle_l = np.zeros(n_db)
    crackle_r = np.zeros(n_db)
    n_pops = 155
    pop_times = rng.exponential(scale=0.34, size=n_pops)
    pop_times = pop_times[pop_times < 1.45]
    for pt in pop_times:
        idx = int(pt * SR)
        plen = min(int(rng.uniform(0.004, 0.018) * SR), n_db - idx)
        if plen <= 8:
            continue
        pan = rng.uniform(0.15, 0.85)
        amp = rng.uniform(0.24, 0.95) * np.exp(-pt / 0.55)
        pseg = rng.standard_normal(plen) * np.exp(-np.linspace(0, 5.2, plen))
        crackle_l[idx:idx + plen] += pseg * amp * (1.0 - pan)
        crackle_r[idx:idx + plen] += pseg * amp * pan
    crackle_l = _fft_filter(crackle_l, low_hz=850, high_hz=10500, order=2)
    crackle_r = _fft_filter(crackle_r, low_hz=850, high_hz=10500, order=2)
    _add_at(buf, np.column_stack([crackle_l, crackle_r]) * 1.15, 0.020, 1.0, 1.0)

    # High-pressure Titan steam hiss (signature AOT detail!)
    steam_l = _fft_filter(rng.standard_normal(n_db), low_hz=2600, high_hz=11000, order=2)
    steam_r = _fft_filter(rng.standard_normal(n_db), low_hz=2600, high_hz=11000, order=2)
    env_st = np.minimum(1.0, t_db / 0.07) * np.exp(-t_db / 0.58)
    _add_at(buf, np.column_stack([steam_l * env_st, steam_r * env_st]) * 0.34, 0.045, 1.0, 1.0)

    # 6. Shiganshina urban wall canyon reflections & rolling thunder tail
    buf = _canyon_reverb(buf, wet=0.44, rng=rng)
    return buf


def save_wav_and_ogg(stereo: np.ndarray, stem: str):
    wav_path = os.path.join(OUT_DIR, stem + '.wav')
    ogg_path = os.path.join(OUT_DIR, stem + '.ogg')

    pcm = np.round(np.clip(stereo, -1.0, 1.0) * 32767.0).astype('<i2')
    with wave.open(wav_path, 'wb') as wf:
        wf.setnchannels(2)
        wf.setsampwidth(2)
        wf.setframerate(SR)
        wf.writeframes(pcm.tobytes())

    # Convert to high-quality 48kHz Ogg Vorbis via imageio_ffmpeg
    import imageio_ffmpeg
    ffmpeg = imageio_ffmpeg.get_ffmpeg_exe()
    cmd = [
        ffmpeg, '-y', '-loglevel', 'error',
        '-i', wav_path,
        '-ar', str(SR), '-ac', '2',
        '-c:a', 'libvorbis', '-q:a', '7',
        ogg_path,
    ]
    subprocess.run(cmd, check=True)

    rms_db = 20.0 * np.log10(np.sqrt(np.mean(stereo ** 2)) + 1e-12)
    peak_db = 20.0 * np.log10(np.max(np.abs(stereo)) + 1e-12)
    print(f'Generated {stem}.wav ({os.path.getsize(wav_path):,} B) + .ogg ({os.path.getsize(ogg_path):,} B) | '
          f'dur={stereo.shape[0]/SR:.2f}s peak={peak_db:.2f} dBFS rms={rms_db:.2f} dBFS')


def main():
    os.makedirs(OUT_DIR, exist_ok=True)

    # 1. Draw / Ready Foley
    draw = synthesize_rpg7_draw()
    save_wav_and_ogg(draw, 'rpg7_draw')

    # 2. Modular Launch Only
    rng_f = np.random.default_rng(7001)
    fire_raw = synthesize_rpg7_fire_segment(rng_f)
    fire_rev = _canyon_reverb(fire_raw, wet=0.22, rng=rng_f)
    fire_only = _master_normalize(fire_rev, target_peak_db=-0.5)
    save_wav_and_ogg(fire_only, 'rpg7_fire_only')

    # 3. Modular Blast Only
    rng_b = np.random.default_rng(7002)
    blast_raw = synthesize_rpg7_blast_segment(rng_b)
    blast_only = _master_normalize(blast_raw, target_peak_db=-0.3)
    save_wav_and_ogg(blast_only, 'rpg7_blast_only')

    # 4. Combined Master: Fire THOOMP -> Supersonic Rocket Flight -> Apocalyptic Impact Shockwave @ 0.62s
    rng_c = np.random.default_rng(7007)
    total_dur = 3.60
    comb = np.zeros((int(total_dur * SR), 2), dtype=np.float64)
    _add_at(comb, synthesize_rpg7_fire_segment(rng_c) * 0.92, 0.00, 1.0, 1.0)
    _add_at(comb, synthesize_rpg7_blast_segment(rng_c) * 1.18, 0.62, 1.0, 1.0)
    comb = _master_normalize(comb, target_peak_db=-0.3)
    save_wav_and_ogg(comb, 'rpg7_fire_and_blast')


if __name__ == '__main__':
    main()
