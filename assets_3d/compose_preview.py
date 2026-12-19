#!/usr/bin/env python3
"""Composite the 4 Cycles studio renders into a clean 2x2 annotated showcase preview_rpg7.png."""

import json
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

ASSETS_DIR = Path(__file__).resolve().parent
RENDERS_DIR = ASSETS_DIR / "renders"


def load_font(size, bold=True):
    for p in [
        r"C:\Windows\Fonts\bahnschrift.ttf",
        r"C:\Windows\Fonts\arialbd.ttf" if bold else r"C:\Windows\Fonts\arial.ttf",
        r"C:\Windows\Fonts\consolab.ttf",
    ]:
        if Path(p).exists():
            try:
                return ImageFont.truetype(p, size)
            except Exception:
                pass
    return ImageFont.load_default()


def main():
    stats_path = ASSETS_DIR / "rpg7_mesh_stats.json"
    stats = json.loads(stats_path.read_text(encoding="utf-8")) if stats_path.exists() else {}

    shots = [
        ("shot_1_hero_34.png", "HERO 3/4 FRONT-LEFT — PGO-7V SCOPE & PG-7V HEAT"),
        ("shot_2_side_profile.png", "LEFT PROFILE — 1.375 m PROPORTIONS & STENCILS"),
        ("shot_3_right_venturi.png", "RIGHT 3/4 REAR — HOLLOW VENTURI CONE & GRIPS"),
        ("shot_4_fire_recoil.png", "RIG ANIMATION: fire_recoil (FRAME 06 @ 60 FPS)"),
    ]

    tile_w, tile_h = 1024, 576
    pad = 16
    header_h = 74
    footer_h = 44
    canvas_w = tile_w * 2 + pad * 3
    canvas_h = header_h + tile_h * 2 + pad * 3 + footer_h

    canvas = Image.new("RGB", (canvas_w, canvas_h), (14, 17, 22))
    draw = ImageDraw.Draw(canvas)

    # Top title bar
    f_title = load_font(30, bold=True)
    f_sub = load_font(18, bold=False)
    f_badge = load_font(17, bold=True)
    f_foot = load_font(16, bold=False)

    draw.rectangle([0, 0, canvas_w, header_h], fill=(20, 24, 32))
    draw.line([0, header_h - 1, canvas_w, header_h - 1], fill=(196, 146, 54), width=2)
    draw.text((pad + 6, 12), "RPG-7V  «АРГУМЕНТ-01»  —  A.O.T. 3 BAZOOKA MOD 3D ASSET", fill=(238, 240, 244), font=f_title)
    draw.text(
        (pad + 6, 47),
        "Blender 5.2 LTS Cycles (OPTIX)  |  2048×2048 PBR Atlas (Albedo / Normal / Roughness / Metallic)  |  7-Bone Rig + 3 Animations @ 60 FPS",
        fill=(158, 168, 184),
        font=f_sub,
    )

    # Paste 2x2 shots with subtle border and label pill
    positions = [
        (pad, header_h + pad),
        (pad * 2 + tile_w, header_h + pad),
        (pad, header_h + pad * 2 + tile_h),
        (pad * 2 + tile_w, header_h + pad * 2 + tile_h),
    ]
    for (fname, label), (x, y) in zip(shots, positions):
        img = Image.open(RENDERS_DIR / fname).convert("RGB").resize((tile_w, tile_h), Image.Resampling.LANCZOS)
        canvas.paste(img, (x, y))
        draw.rectangle([x, y, x + tile_w - 1, y + tile_h - 1], outline=(52, 60, 74), width=2)
        # Subtle bottom-left translucent-look dark label pill
        bbox = draw.textbbox((0, 0), label, font=f_badge)
        tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
        bx0, by0 = x + 12, y + tile_h - th - 22
        bx1, by1 = bx0 + tw + 22, y + tile_h - 10
        draw.rectangle([bx0, by0, bx1, by1], fill=(16, 20, 28), outline=(196, 146, 54), width=1)
        draw.text((bx0 + 11, by0 + 4), label, fill=(235, 236, 230), font=f_badge)

    # Footer telemetry bar
    fy = canvas_h - footer_h
    draw.rectangle([0, fy, canvas_w, canvas_h], fill=(20, 24, 32))
    draw.line([0, fy, canvas_w, fy], fill=(44, 52, 66), width=1)
    tris = stats.get("triangles", "?")
    verts = stats.get("vertices", "?")
    uvs = stats.get("uv_loops", "?")
    length_m = stats.get("dimensions_m", {}).get("length_y", 1.375)
    foot_txt = (
        f"Topology: {tris:,} tris  /  {verts:,} verts  /  {uvs:,} UV loops   |   "
        f"Length: {length_m:.3f} m   |   "
        f"Clips: draw_equip (0.65s), aim_hold (1.00s loop), fire_recoil (0.85s)   |   "
        f"Formats: .blend  .glb  .fbx  .obj  rpg7_anims.json"
    )
    draw.text((pad + 6, fy + 13), foot_txt, fill=(172, 182, 198), font=f_foot)

    out_path = ASSETS_DIR / "preview_rpg7.png"
    canvas.save(out_path, optimize=True)
    print(f"[OK] Saved composite studio preview: {out_path} ({canvas_w}x{canvas_h}, {out_path.stat().st_size / 1024:.1f} KB)")


if __name__ == "__main__":
    main()
