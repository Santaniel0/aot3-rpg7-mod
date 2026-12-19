#!/usr/bin/env python3
"""
Generate 2048x2048 PBR texture atlas for the A.O.T. 3 RPG-7V Bazooka Mod.

Outputs inside textures/:
  - rpg7_albedo.png     (RGB sRGB)
  - rpg7_normal.png     (RGB tangent-space OpenGL +Y normal map)
  - rpg7_roughness.png  (L grayscale linear)
  - rpg7_metallic.png   (L grayscale linear)

UV Atlas Layout (Blender UV space: U left->right [0..1], V bottom->top [0..1]):
  Region A [U: 0.01..0.49, V: 0.51..0.99] : Main Steel Launch Tube & Venturi Cone
  Region B [U: 0.51..0.99, V: 0.51..0.99] : Varnished Soviet Birch/Bakelite Wooden Heat Shields
  Region C [U: 0.01..0.49, V: 0.01..0.49] : PG-7V HEAT Rocket Warhead (olive-drab + stencils + steel fuse)
  Region D [U: 0.51..0.99, V: 0.01..0.49] : Sub-quadrants:
      D1 [U: 0.51..0.74, V: 0.26..0.49]   : Bakelite Checkered Grips
      D2 [U: 0.76..0.99, V: 0.26..0.49]   : PGO-7V Hammered Olive-Grey Scope Body
      D3 [U: 0.51..0.74, V: 0.01..0.24]   : Dark Parkerized Steel Hardware (clamps, sights, mounts, trigger)
      D4a[U: 0.76..0.87, V: 0.01..0.24]   : Matte Ribbed Black Rubber (eyecup & pad)
      D4b[U: 0.88..0.99, V: 0.01..0.24]   : Anti-Reflective Optical Scope Glass Lens
"""

from pathlib import Path
import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageFilter
import cv2

SIZE = 2048
ASSETS_DIR = Path(__file__).resolve().parent
TEX_DIR = ASSETS_DIR / "textures"


def uv_to_px_rect(u0, v0, u1, v1, size=SIZE):
    """Convert Blender UV rect (bottom-left origin) to numpy array slice (y0, y1, x0, x1) top-left origin."""
    x0 = int(round(u0 * size))
    x1 = int(round(u1 * size))
    y0 = int(round((1.0 - v1) * size))
    y1 = int(round((1.0 - v0) * size))
    return y0, y1, x0, x1


def fbm_noise(h, w, scales=(8, 24, 64, 192), weights=(0.45, 0.30, 0.17, 0.08), seed=42, stretch_x=1.0, stretch_y=1.0):
    """Fast multi-octave value noise via cv2 bicubic upsampling."""
    rng = np.random.default_rng(seed)
    acc = np.zeros((h, w), dtype=np.float32)
    w_sum = 0.0
    for sc, wt in zip(scales, weights):
        gh = max(2, int(round(h / (sc * stretch_y))))
        gw = max(2, int(round(w / (sc * stretch_x))))
        grid = rng.random((gh, gw), dtype=np.float32)
        up = cv2.resize(grid, (w, h), interpolation=cv2.INTER_CUBIC)
        acc += up * wt
        w_sum += wt
    acc /= max(w_sum, 1e-6)
    return np.clip(acc, 0.0, 1.0)


def load_cyrillic_font(size_px, bold=True):
    """Find a crisp Windows TrueType font with full Cyrillic glyph support."""
    candidates = [
        r"C:\Windows\Fonts\bahnschrift.ttf",
        r"C:\Windows\Fonts\impact.ttf" if bold else r"C:\Windows\Fonts\consola.ttf",
        r"C:\Windows\Fonts\arialbd.ttf" if bold else r"C:\Windows\Fonts\arial.ttf",
        r"C:\Windows\Fonts\consolab.ttf",
    ]
    for p in candidates:
        if Path(p).exists():
            try:
                return ImageFont.truetype(p, size_px)
            except Exception:
                pass
    return ImageFont.load_default()


def draw_stenciled_text_mask(h, w, text_items, seed=101):
    """
    Render crisp military stencil text into a float32 [0..1] paint mask,
    with subtle stencil break gaps & natural chipped paint distress.
    text_items: list of (cx_frac, cy_frac, text, font_px, angle_deg, bold)
    """
    img = Image.new("L", (w, h), 0)
    draw = ImageDraw.Draw(img)
    for cx_f, cy_f, txt, fpx, angle, bold in text_items:
        font = load_cyrillic_font(fpx, bold=bold)
        bbox = draw.textbbox((0, 0), txt, font=font)
        tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
        pad = max(16, fpx // 2)
        tmp = Image.new("L", (tw + pad * 2, th + pad * 2), 0)
        td = ImageDraw.Draw(tmp)
        td.text((pad - bbox[0], pad - bbox[1]), txt, fill=245, font=font)
        if angle != 0:
            tmp = tmp.rotate(angle, resample=Image.Resampling.BICUBIC, expand=True)
        px = int(round(cx_f * w - tmp.width / 2))
        py = int(round(cy_f * h - tmp.height / 2))
        img.paste(tmp, (px, py), tmp)

    # Slight ink bleed softening + distressed micro-chipping
    img = img.filter(ImageFilter.GaussianBlur(radius=0.6))
    mask = np.asarray(img, dtype=np.float32) / 255.0
    chip = fbm_noise(h, w, scales=(3, 9, 28), weights=(0.5, 0.35, 0.15), seed=seed)
    wear = np.clip((chip - 0.18) / 0.25, 0.0, 1.0)
    # Keep text strongly readable (min 0.72 retention, slight organic wear on edges)
    mask = mask * (0.76 + 0.24 * wear)
    return np.clip(mask, 0.0, 1.0)


def build_region_steel_tube(h, w):
    """Region A: Parkerized/blued Soviet steel barrel + Venturi exhaust carbon soot + lathe grain."""
    # Y in image goes top (v=1, muzzle front) -> bottom (v=0, Venturi rear exhaust)
    v_grad = np.linspace(1.0, 0.0, h, dtype=np.float32)[:, None]  # 1=muzzle, 0=venturi rear
    u_grad = np.linspace(0.0, 1.0, w, dtype=np.float32)[None, :]

    # Subtle circumferential lathe-turning streaks (fine brushed machined steel, NOT bumpy!)
    lathe = fbm_noise(h, w, scales=(4, 16), weights=(0.55, 0.45), seed=11, stretch_x=24.0, stretch_y=0.6)
    mottle = fbm_noise(h, w, scales=(16, 56, 180), weights=(0.25, 0.45, 0.30), seed=12)
    scratches = fbm_noise(h, w, scales=(4, 14), weights=(0.60, 0.40), seed=13, stretch_x=0.8, stretch_y=4.5)
    scratch_hi = np.clip((scratches - 0.80) * 3.0, 0.0, 1.0) * np.clip((mottle - 0.38) * 2.0, 0.0, 1.0)

    # Rich dark Soviet parkerized / blued gunmetal steel color
    base = np.zeros((h, w, 3), dtype=np.float32)
    base[..., 0] = 0.095 + 0.042 * mottle + 0.012 * lathe
    base[..., 1] = 0.106 + 0.045 * mottle + 0.013 * lathe
    base[..., 2] = 0.122 + 0.052 * mottle + 0.015 * lathe

    # Edge wear rings at key V stations (muzzle crown v~0.97, barrel steps, venturi throat, venturi rim)
    edge_wear = np.zeros((h, w), dtype=np.float32)
    for v_pos, width, strength in [
        (0.975, 0.018, 0.65),  # muzzle crown edge
        (0.925, 0.012, 0.38),  # muzzle step ring
        (0.790, 0.012, 0.30),  # front sight collar step
        (0.245, 0.016, 0.38),  # venturi throat flange
        (0.140, 0.010, 0.28),  # venturi rib ring
        (0.025, 0.020, 0.62),  # rear venturi bumper rim
    ]:
        band = np.exp(-0.5 * ((v_grad - v_pos) / width) ** 2)
        edge_wear += band * strength * (0.45 + 0.55 * mottle)
    edge_wear = np.clip(edge_wear + scratch_hi * 0.40, 0.0, 1.0)

    # Bright worn bare steel tint along edges & fine scratches
    worn_col = np.array([0.46, 0.49, 0.53], dtype=np.float32)
    albedo = base * (1.0 - edge_wear[..., None] * 0.58) + worn_col * (edge_wear[..., None] * 0.58)

    # Carbon/soot scorching on rear Venturi cone (v < 0.20) and slight muzzle blast scorching (v > 0.965)
    soot_rear = np.clip((0.20 - v_grad) / 0.20, 0.0, 1.0) ** 1.7 * (0.55 + 0.45 * mottle)
    soot_muzzle = np.clip((v_grad - 0.968) / 0.032, 0.0, 1.0) * 0.40
    soot = np.clip(soot_rear * 0.68 + soot_muzzle, 0.0, 0.82)
    soot_col = np.array([0.038, 0.036, 0.035], dtype=np.float32)
    albedo = albedo * (1.0 - soot[..., None]) + soot_col * soot[..., None]

    # Roughness: satin oiled blued steel ~0.34-0.46, bare edge wear ~0.22, carbon soot ~0.82
    rough = 0.34 + 0.12 * (1.0 - mottle) + 0.03 * lathe
    rough = rough * (1.0 - edge_wear * 0.45) + 0.20 * (edge_wear * 0.45)
    rough = rough * (1.0 - soot) + 0.84 * soot
    rough = np.clip(rough, 0.16, 0.92)

    # Metallic: high blued steel ~0.84-0.94, reduced on soot
    metal = 0.84 + 0.07 * mottle + 0.07 * edge_wear
    metal = metal * (1.0 - soot * 0.78)
    metal = np.clip(metal, 0.15, 0.96)

    # Subtle micro-machined height (keep steel smooth & crisp, NOT wavy/bumpy!)
    height = 0.5 + 0.028 * lathe + 0.018 * mottle - 0.055 * scratch_hi
    return np.clip(albedo, 0.0, 1.0), rough, metal, height


def build_region_wood_shield(h, w):
    """Region B: Rich varnished Soviet birch/bakelite wood heat shield with Cyrillic stencils."""
    y_norm = np.linspace(0.0, 1.0, h, dtype=np.float32)[:, None]  # along barrel
    x_norm = np.linspace(0.0, 1.0, w, dtype=np.float32)[None, :]  # around circumference

    # Organic cathedral birch/laminate wood grain running vertically (along barrel V axis)
    warp1 = fbm_noise(h, w, scales=(28, 96, 240), weights=(0.25, 0.45, 0.30), seed=21, stretch_x=0.6, stretch_y=2.6)
    fine_grain = fbm_noise(h, w, scales=(3, 10, 28), weights=(0.45, 0.35, 0.20), seed=22, stretch_x=0.35, stretch_y=8.0)
    rings = np.sin((x_norm * 36.0 + warp1 * 8.5) * np.pi) * 0.5 + 0.5
    rings = np.power(rings, 0.75)

    # Rich warm Soviet reddish-amber shellac / birch-bakelite laminate wood
    grain_val = np.clip(0.55 * rings + 0.30 * fine_grain + 0.15 * warp1, 0.0, 1.0)
    dark_wood = np.array([0.16, 0.062, 0.022], dtype=np.float32)
    mid_wood = np.array([0.38, 0.160, 0.058], dtype=np.float32)
    light_wood = np.array([0.55, 0.265, 0.102], dtype=np.float32)

    albedo = np.where(
        grain_val[..., None] < 0.5,
        dark_wood + (mid_wood - dark_wood) * (grain_val[..., None] * 2.0),
        mid_wood + (light_wood - mid_wood) * ((grain_val[..., None] - 0.5) * 2.0),
    )

    # Subtle darkening under the 4 clamp-band contact lines (v = 0.04, 0.45, 0.67, 0.96)
    for v_band in [0.042, 0.446, 0.667, 0.958]:
        y_b = 1.0 - v_band
        ao = np.exp(-0.5 * ((y_norm - y_b) / 0.022) ** 2)
        albedo *= (1.0 - 0.30 * ao[..., None])

    # Fine pores / dings in wood
    dings = fbm_noise(h, w, scales=(4, 12), weights=(0.6, 0.4), seed=23)
    ding_mask = np.clip((0.24 - dings) * 4.5, 0.0, 1.0)
    albedo *= (1.0 - 0.24 * ding_mask[..., None])

    # Crisp Soviet military white stencils placed strictly in the CLEAR OPEN WOOD PANELS between clamp bands!
    # Front panel clear zone: Y in [-0.158..-0.080] => v in [0.696..0.928] => center v=0.812 => img_y=0.188!
    # Rear panel clear zone:  Y in [-0.368..-0.252] => v in [0.071..0.417] => center v=0.244 => img_y=0.756!
    stencil_mask = draw_stenciled_text_mask(
        h, w,
        [
            # Left flank (-X, u=0.25)
            (0.25, 0.188, "РПГ-7В", 48, -90, True),
            (0.25, 0.756, "№ 07-41", 38, -90, False),
            # Right flank (+X, u=0.75)
            (0.75, 0.188, "РПГ-7В", 48, 90, True),
            (0.75, 0.756, "№ 07-41", 38, 90, False),
        ],
        seed=29,
    )
    stencil_col = np.array([0.88, 0.86, 0.78], dtype=np.float32)
    albedo = albedo * (1.0 - stencil_mask[..., None]) + stencil_col * stencil_mask[..., None]

    # Roughness: semi-glossy Soviet shellac varnish (0.28..0.46), matte stencil paint (0.68)
    rough = 0.29 + 0.16 * (1.0 - grain_val) + 0.18 * ding_mask
    rough = rough * (1.0 - stencil_mask) + 0.68 * stencil_mask
    rough = np.clip(rough, 0.22, 0.85)

    # Metallic: non-metallic wood/bakelite
    metal = np.full((h, w), 0.02, dtype=np.float32)

    # Fine tactile wood-pore grain normal height
    height = 0.5 + 0.13 * fine_grain + 0.07 * rings - 0.15 * ding_mask + 0.025 * stencil_mask
    return np.clip(albedo, 0.0, 1.0), rough, metal, height


def build_region_warhead(h, w):
    """Region C: PG-7V HEAT Warhead (olive-drab green + tactical band + Cyrillic stencils + brushed steel fuse)."""
    # Image Y top=0 (v=1, fuse tip) -> bottom=h (v=0, tail boom inside muzzle)
    v_grad = np.linspace(1.0, 0.0, h, dtype=np.float32)[:, None]

    speckle = fbm_noise(h, w, scales=(4, 14, 48), weights=(0.35, 0.40, 0.25), seed=31)
    wear = fbm_noise(h, w, scales=(10, 36, 120), weights=(0.30, 0.40, 0.30), seed=32)
    lathe = fbm_noise(h, w, scales=(3, 10), weights=(0.6, 0.4), seed=33, stretch_x=16.0, stretch_y=0.5)

    # Rich authentic dark Soviet military olive-drab green (4BO protective enamel)
    albedo = np.zeros((h, w, 3), dtype=np.float32)
    albedo[..., 0] = 0.165 + 0.050 * wear + 0.018 * speckle
    albedo[..., 1] = 0.215 + 0.058 * wear + 0.022 * speckle
    albedo[..., 2] = 0.105 + 0.032 * wear + 0.012 * speckle

    rough = 0.54 + 0.14 * speckle + 0.08 * (1.0 - wear)
    metal = np.full((h, w), 0.10, dtype=np.float32)
    height = 0.5 + 0.045 * speckle + 0.022 * lathe

    # --- Tail boom & fins (v < 0.22): darker grey-olive steel ---
    tail_mask = np.clip((0.23 - v_grad) / 0.03, 0.0, 1.0)
    tail_col = np.array([0.21, 0.23, 0.20], dtype=np.float32) + 0.04 * lathe[..., None]
    albedo = albedo * (1.0 - tail_mask[..., None]) + tail_col * tail_mask[..., None]
    rough = rough * (1.0 - tail_mask) + (0.42 + 0.12 * speckle) * tail_mask
    metal = metal * (1.0 - tail_mask) + 0.68 * tail_mask

    # --- Booster collar (v in 0.23..0.33): dark gunmetal steel ---
    boost_mask = np.clip((v_grad - 0.22) / 0.02, 0.0, 1.0) * np.clip((0.33 - v_grad) / 0.02, 0.0, 1.0)
    boost_col = np.array([0.19, 0.21, 0.22], dtype=np.float32) + 0.04 * lathe[..., None]
    albedo = albedo * (1.0 - boost_mask[..., None]) + boost_col * boost_mask[..., None]
    rough = rough * (1.0 - boost_mask) + 0.40 * boost_mask
    metal = metal * (1.0 - boost_mask) + 0.80 * boost_mask

    # --- Painted ochre-yellow tactical munitions band at v ~ 0.755 (front ogive shoulder) ---
    band_y = np.clip(1.0 - np.abs(v_grad - 0.755) / 0.015, 0.0, 1.0)
    band_y = np.power(band_y, 0.45) * (0.84 + 0.16 * wear)
    yel_col = np.array([0.85, 0.69, 0.21], dtype=np.float32)
    albedo = albedo * (1.0 - band_y[..., None]) + yel_col * band_y[..., None]
    rough = rough * (1.0 - band_y) + 0.56 * band_y

    # --- Subtle thin white band at aft edge of cylindrical body (v ~ 0.455) ---
    band_w = np.clip(1.0 - np.abs(v_grad - 0.455) / 0.008, 0.0, 1.0)
    band_w = np.power(band_w, 0.45) * 0.82
    albedo = albedo * (1.0 - band_w[..., None]) + np.array([0.86, 0.85, 0.79], dtype=np.float32) * band_w[..., None]

    # --- Crisp Cyrillic Stencils neatly framed between yellow band (v=0.755, y=0.245) and white band (v=0.455, y=0.545) ---
    stencil_mask = draw_stenciled_text_mask(
        h, w,
        [
            # Left flank (-X, u=0.25): center at v=0.605 (img_y=0.395)
            (0.275, 0.395, "АРГУМЕНТ-01", 34, -90, True),
            (0.205, 0.395, "ПГ-7В  HEAT", 24, -90, False),
            # Right flank (+X, u=0.75): center at v=0.605 (img_y=0.395)
            (0.725, 0.395, "АРГУМЕНТ-01", 34, 90, True),
            (0.795, 0.395, "ПГ-7В  HEAT", 24, 90, False),
        ],
        seed=39,
    )
    st_col = np.array([0.91, 0.90, 0.84], dtype=np.float32)
    albedo = albedo * (1.0 - stencil_mask[..., None]) + st_col * stencil_mask[..., None]
    rough = rough * (1.0 - stencil_mask) + 0.65 * stencil_mask

    # --- Brass piezo ring at v in 0.875..0.905 ---
    brass_mask = np.clip((v_grad - 0.870) / 0.010, 0.0, 1.0) * np.clip((0.910 - v_grad) / 0.010, 0.0, 1.0)
    brass_col = np.array([0.76, 0.60, 0.28], dtype=np.float32) * (0.88 + 0.12 * lathe[..., None])
    albedo = albedo * (1.0 - brass_mask[..., None]) + brass_col * brass_mask[..., None]
    rough = rough * (1.0 - brass_mask) + 0.28 * brass_mask
    metal = metal * (1.0 - brass_mask) + 0.92 * brass_mask

    # --- Brushed steel/aluminum impact fuse tip (v > 0.905) ---
    fuse_mask = np.clip((v_grad - 0.905) / 0.010, 0.0, 1.0)
    fuse_col = np.array([0.74, 0.77, 0.80], dtype=np.float32) * (0.86 + 0.14 * lathe[..., None])
    albedo = albedo * (1.0 - fuse_mask[..., None]) + fuse_col * fuse_mask[..., None]
    rough = rough * (1.0 - fuse_mask) + (0.22 + 0.08 * lathe) * fuse_mask
    metal = metal * (1.0 - fuse_mask) + 0.96 * fuse_mask

    # Subtle edge chips along bulb seam (v ~ 0.56)
    seam = np.exp(-0.5 * ((v_grad - 0.56) / 0.008) ** 2) * np.clip((wear - 0.55) * 3.0, 0.0, 1.0)
    albedo = albedo * (1.0 - seam[..., None] * 0.5) + np.array([0.55, 0.57, 0.58], dtype=np.float32) * (seam[..., None] * 0.5)
    metal = np.clip(metal + seam * 0.55, 0.0, 0.98)

    return np.clip(albedo, 0.0, 1.0), np.clip(rough, 0.15, 0.92), np.clip(metal, 0.0, 0.98), height


def build_region_bakelite_grip(h, w):
    """D1: Dark Soviet reddish-brown bakelite grips with crisp raised diamond checkering."""
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    # Diamond checkering pattern (45-deg intersecting ridges)
    freq = 2.0 * np.pi / 18.0
    d1 = np.abs(np.sin((xx + yy) * freq * 0.5))
    d2 = np.abs(np.sin((xx - yy) * freq * 0.5))
    diamond = np.minimum(d1, d2)
    diamond = np.power(diamond, 0.65)

    # Keep clean border margin smooth (grip frame edges)
    bx = np.clip(np.minimum(xx / (0.10 * w), (w - 1 - xx) / (0.10 * w)), 0.0, 1.0)
    by = np.clip(np.minimum(yy / (0.10 * h), (h - 1 - yy) / (0.10 * h)), 0.0, 1.0)
    check_mask = bx * by

    swirl = fbm_noise(h, w, scales=(12, 42, 120), weights=(0.3, 0.4, 0.3), seed=41, stretch_x=0.7, stretch_y=1.8)
    # Rich glossy Soviet reddish-plum bakelite
    base = np.zeros((h, w, 3), dtype=np.float32)
    base[..., 0] = 0.21 + 0.095 * swirl
    base[..., 1] = 0.062 + 0.038 * swirl
    base[..., 2] = 0.032 + 0.018 * swirl

    # Darken grooves, slightly lighten diamond tips
    shade = 1.0 - check_mask * (0.46 * (1.0 - diamond))
    albedo = base * shade[..., None]

    rough = 0.28 + 0.10 * swirl + check_mask * 0.28 * (1.0 - diamond)
    metal = np.full((h, w), 0.02, dtype=np.float32)
    height = 0.5 + check_mask * 0.32 * (diamond - 0.5) + 0.04 * swirl
    return np.clip(albedo, 0.0, 1.0), np.clip(rough, 0.20, 0.85), metal, height


def build_region_scope_body(h, w):
    """D2: PGO-7V fine hammered dark grey-green Soviet crinkle enamel + crisp 'ПГО-7В' marking."""
    dimple = fbm_noise(h, w, scales=(3, 7, 16), weights=(0.55, 0.30, 0.15), seed=51)
    mottle = fbm_noise(h, w, scales=(24, 72), weights=(0.5, 0.5), seed=52)

    albedo = np.zeros((h, w, 3), dtype=np.float32)
    albedo[..., 0] = 0.165 + 0.038 * dimple + 0.022 * mottle
    albedo[..., 1] = 0.195 + 0.042 * dimple + 0.024 * mottle
    albedo[..., 2] = 0.175 + 0.038 * dimple + 0.022 * mottle

    # Subtle silver edge scuffs
    scuff = np.clip((mottle - 0.78) * 4.5, 0.0, 1.0)
    albedo = albedo * (1.0 - scuff[..., None] * 0.42) + np.array([0.55, 0.58, 0.60], dtype=np.float32) * (scuff[..., None] * 0.42)

    # Crisp 'ПГО-7В' marking centered in D2 for the scope prism side plate
    mark = draw_stenciled_text_mask(
        h, w,
        [
            (0.50, 0.45, "ПГО-7В", 58, 0, True),
            (0.50, 0.63, "2.7x", 34, 0, False),
        ],
        seed=55,
    )
    albedo = albedo * (1.0 - mark[..., None]) + np.array([0.90, 0.90, 0.85], dtype=np.float32) * mark[..., None]

    rough = 0.38 + 0.14 * (1.0 - dimple) - 0.12 * scuff
    metal = 0.46 + 0.12 * dimple + 0.38 * scuff
    # Subtle fine hammered grain (NOT chunky rock texture!)
    height = 0.5 + 0.065 * (dimple - 0.5)
    return np.clip(albedo, 0.0, 1.0), np.clip(rough, 0.22, 0.80), np.clip(metal, 0.2, 0.95), height


def build_region_dark_hardware(h, w):
    """D3: Dark blued/parkerized steel for clamp bands, iron sights, trigger housing, scope bracket, sling swivels."""
    brush = fbm_noise(h, w, scales=(4, 14), weights=(0.55, 0.45), seed=61, stretch_x=8.0, stretch_y=0.6)
    mottle = fbm_noise(h, w, scales=(18, 64), weights=(0.5, 0.5), seed=62)

    albedo = np.zeros((h, w, 3), dtype=np.float32)
    albedo[..., 0] = 0.075 + 0.032 * mottle + 0.012 * brush
    albedo[..., 1] = 0.082 + 0.034 * mottle + 0.013 * brush
    albedo[..., 2] = 0.095 + 0.038 * mottle + 0.015 * brush

    # Slight bright edge patina near borders for crisp readability on small parts
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    edge = np.maximum(
        np.exp(-np.minimum(xx, w - 1 - xx) / (0.040 * w)),
        np.exp(-np.minimum(yy, h - 1 - yy) / (0.040 * h)),
    ) * (0.4 + 0.6 * mottle)
    albedo = albedo * (1.0 - edge[..., None] * 0.30) + np.array([0.40, 0.43, 0.47], dtype=np.float32) * (edge[..., None] * 0.30)

    rough = 0.32 + 0.12 * (1.0 - mottle) - 0.08 * edge
    metal = 0.88 + 0.08 * edge
    height = 0.5 + 0.032 * brush + 0.022 * mottle
    return np.clip(albedo, 0.0, 1.0), np.clip(rough, 0.20, 0.72), np.clip(metal, 0.75, 0.98), height


def build_region_rubber(h, w):
    """D4a: Matte ribbed black rubber for PGO-7V accordioned eyecup & forehead pad."""
    grain = fbm_noise(h, w, scales=(3, 10, 32), weights=(0.45, 0.35, 0.20), seed=71)
    y_norm = np.linspace(0.0, 1.0, h, dtype=np.float32)[:, None]
    ribs = np.sin(y_norm * 24.0 * np.pi) * 0.5 + 0.5

    albedo = np.zeros((h, w, 3), dtype=np.float32)
    v = 0.048 + 0.022 * grain + 0.010 * ribs
    albedo[..., 0] = v
    albedo[..., 1] = v * 1.02
    albedo[..., 2] = v * 1.05

    rough = 0.76 + 0.14 * (1.0 - grain)
    metal = np.full((h, w), 0.01, dtype=np.float32)
    height = 0.5 + 0.08 * (ribs - 0.5) + 0.04 * grain
    return np.clip(albedo, 0.0, 1.0), np.clip(rough, 0.62, 0.94), metal, height


def build_region_lens(h, w):
    """D4b: Anti-reflective coated sapphire/emerald scope objective & eyepiece glass lens."""
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    nx = (xx / max(w - 1, 1)) * 2.0 - 1.0
    ny = (yy / max(h - 1, 1)) * 2.0 - 1.0
    r = np.sqrt(nx * nx + ny * ny)

    # Rich dark optical glass with emerald/cobalt AR sheen gradient
    albedo = np.zeros((h, w, 3), dtype=np.float32)
    sheen = np.exp(-((r - 0.38) ** 2) / 0.16)
    albedo[..., 0] = 0.03 + 0.05 * sheen
    albedo[..., 1] = 0.11 + 0.22 * sheen
    albedo[..., 2] = 0.16 + 0.26 * np.exp(-((r - 0.55) ** 2) / 0.20)
    # Dark outer bezel ring
    bezel = np.clip((r - 0.84) / 0.10, 0.0, 1.0)
    albedo *= (1.0 - bezel[..., None] * 0.75)

    rough = np.full((h, w), 0.05, dtype=np.float32) + bezel * 0.35
    metal = np.full((h, w), 0.18, dtype=np.float32) + bezel * 0.55
    height = 0.5 + 0.12 * np.clip(1.0 - r * r, 0.0, 1.0)
    return np.clip(albedo, 0.0, 1.0), np.clip(rough, 0.04, 0.60), np.clip(metal, 0.0, 0.9), height


def height_to_normal(height_map, strength=2.6):
    """Convert scalar height map [0..1] to OpenGL tangent-space normal map (+X right, +Y up, +Z out)."""
    gx = cv2.Sobel(height_map.astype(np.float32), cv2.CV_32F, 1, 0, ksize=3) * strength
    gy = cv2.Sobel(height_map.astype(np.float32), cv2.CV_32F, 0, 1, ksize=3) * strength
    # In image coordinates, +Y is DOWN, whereas OpenGL normal +G is UP (+V)
    nx = -gx
    ny = gy
    nz = np.ones_like(height_map, dtype=np.float32)
    inv_len = 1.0 / np.sqrt(nx * nx + ny * ny + nz * nz + 1e-8)
    nx *= inv_len
    ny *= inv_len
    nz *= inv_len
    normal_rgb = np.stack([nx * 0.5 + 0.5, ny * 0.5 + 0.5, nz * 0.5 + 0.5], axis=-1)
    return np.clip(normal_rgb, 0.0, 1.0)


def fill_region(atlas_a, atlas_r, atlas_m, atlas_h, uv_rect, builder_fn, pad_px=12):
    """Fill a UV region with bleeding padding so mipmaps never seam."""
    y0, y1, x0, x1 = uv_to_px_rect(*uv_rect)
    h, w = y1 - y0, x1 - x0
    a, r, m, ht = builder_fn(h, w)

    # Expand with edge padding
    py0, py1 = max(0, y0 - pad_px), min(SIZE, y1 + pad_px)
    px0, px1 = max(0, x0 - pad_px), min(SIZE, x1 + pad_px)
    pt, pb, pl, pr = y0 - py0, py1 - y1, x0 - px0, px1 - x1

    atlas_a[py0:py1, px0:px1] = np.pad(a, ((pt, pb), (pl, pr), (0, 0)), mode="edge")
    atlas_r[py0:py1, px0:px1] = np.pad(r, ((pt, pb), (pl, pr)), mode="edge")
    atlas_m[py0:py1, px0:px1] = np.pad(m, ((pt, pb), (pl, pr)), mode="edge")
    atlas_h[py0:py1, px0:px1] = np.pad(ht, ((pt, pb), (pl, pr)), mode="edge")


def main():
    TEX_DIR.mkdir(parents=True, exist_ok=True)

    # Neutral dark steel background for any gutter pixels
    atlas_a = np.full((SIZE, SIZE, 3), [0.16, 0.17, 0.18], dtype=np.float32)
    atlas_r = np.full((SIZE, SIZE), 0.45, dtype=np.float32)
    atlas_m = np.full((SIZE, SIZE), 0.70, dtype=np.float32)
    atlas_h = np.full((SIZE, SIZE), 0.50, dtype=np.float32)

    fill_region(atlas_a, atlas_r, atlas_m, atlas_h, (0.01, 0.51, 0.49, 0.99), build_region_steel_tube)
    fill_region(atlas_a, atlas_r, atlas_m, atlas_h, (0.51, 0.51, 0.99, 0.99), build_region_wood_shield)
    fill_region(atlas_a, atlas_r, atlas_m, atlas_h, (0.01, 0.01, 0.49, 0.49), build_region_warhead)
    fill_region(atlas_a, atlas_r, atlas_m, atlas_h, (0.51, 0.26, 0.74, 0.49), build_region_bakelite_grip)
    fill_region(atlas_a, atlas_r, atlas_m, atlas_h, (0.76, 0.26, 0.99, 0.49), build_region_scope_body)
    fill_region(atlas_a, atlas_r, atlas_m, atlas_h, (0.51, 0.01, 0.74, 0.24), build_region_dark_hardware)
    fill_region(atlas_a, atlas_r, atlas_m, atlas_h, (0.76, 0.01, 0.87, 0.24), build_region_rubber, pad_px=8)
    fill_region(atlas_a, atlas_r, atlas_m, atlas_h, (0.88, 0.01, 0.99, 0.24), build_region_lens, pad_px=8)

    atlas_n = height_to_normal(atlas_h, strength=1.8)

    # Save PNGs
    Image.fromarray((atlas_a * 255).round().astype(np.uint8), mode="RGB").save(
        TEX_DIR / "rpg7_albedo.png", optimize=True
    )
    Image.fromarray((atlas_n * 255).round().astype(np.uint8), mode="RGB").save(
        TEX_DIR / "rpg7_normal.png", optimize=True
    )
    Image.fromarray((atlas_r * 255).round().astype(np.uint8), mode="L").save(
        TEX_DIR / "rpg7_roughness.png", optimize=True
    )
    Image.fromarray((atlas_m * 255).round().astype(np.uint8), mode="L").save(
        TEX_DIR / "rpg7_metallic.png", optimize=True
    )

    print(f"[OK] Generated 2048x2048 PBR texture atlas in: {TEX_DIR}")
    for fn in ["rpg7_albedo.png", "rpg7_normal.png", "rpg7_roughness.png", "rpg7_metallic.png"]:
        p = TEX_DIR / fn
        print(f"  - {fn}: {p.stat().st_size / 1024:.1f} KB")


if __name__ == "__main__":
    main()
