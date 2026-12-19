#!/usr/bin/env python3
"""
Blender 3.6 / 4.x / 5.x Procedural Generator for the A.O.T. 3 RPG-7V Bazooka Mod.

Usage:
    blender --background --factory-startup --python build_rpg7_blender.py

Generates inside the script's directory (aot3-ru-mod-rpg7/assets_3d/):
    - rpg7_bazooka.blend     (full rigged scene, packed 2K PBR textures, 3 NLA actions)
    - rpg7_bazooka.glb       (game-ready glTF 2.0 binary with PBR, armature, 3 animations)
    - rpg7_bazooka.fbx       (rigged FBX with 3 animations)
    - rpg7_bazooka.obj/.mtl  (clean static mesh + UVs + normals)
    - rpg7_anims.json        (60 fps bone transform curves + VFX events for Katana .g1a)
    - renders/shot_*.png     (4 Cycles studio preview shots)

Coordinate System (Blender right-handed Z-up):
    - Origin (0, 0, 0) : Center of front pistol grip palm hold point
    - Forward (+Y)     : Muzzle / firing direction
    - Up (+Z)          : Top sights
    - Left (-X)        : PGO-7V optical scope side (right-shoulder carry)
    - Tube Centerline  : X = 0.0, Z = 0.098 m
    - Total Length     : ~1.375 m (Venturi rear Y=-0.630 to PG-7V fuse tip Y=+0.745)
"""

import json
import math
import os
import sys
from pathlib import Path

import bpy
import bmesh
from mathutils import Euler, Matrix, Quaternion, Vector

ASSETS_DIR = Path(__file__).resolve().parent
TEX_DIR = ASSETS_DIR / "textures"
RENDERS_DIR = ASSETS_DIR / "renders"

Z_TUBE = 0.098
FPS = 60

# Shared UV Atlas Rectangles (u0, v0, u1, v1) matching generate_pbr_textures.py
UV_STEEL_TUBE = (0.01, 0.51, 0.49, 0.99)
UV_WOOD_SHIELD = (0.51, 0.51, 0.99, 0.99)
UV_WARHEAD = (0.01, 0.01, 0.49, 0.49)
UV_BAKELITE = (0.51, 0.26, 0.74, 0.49)
UV_SCOPE_BODY = (0.76, 0.26, 0.99, 0.49)
UV_DARK_STEEL = (0.51, 0.01, 0.74, 0.24)
UV_RUBBER = (0.76, 0.01, 0.87, 0.24)
UV_LENS = (0.88, 0.01, 0.99, 0.24)


def clear_scene():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.fps = FPS
    scene.render.fps_base = 1.0
    scene.unit_settings.system = "METRIC"
    scene.unit_settings.scale_length = 1.0


def map_uv(u, v, rect):
    u0, v0, u1, v1 = rect
    return (u0 + u * (u1 - u0), v0 + v * (v1 - v0))


def add_revolved_tube(
    bm,
    uv_layer,
    profile,
    uv_rect,
    segs=32,
    center_xz=(0.0, Z_TUBE),
    flute_fn=None,
    v_range=None,
    sharp_rings=None,
):
    """
    Revolve a list of (y, radius) profile points around an axis parallel to +Y.
    Uses right-handed outward cylindrical UVs:
        x = cx - r * sin(2*pi*u)
        z = cz - r * cos(2*pi*u)
      => u=0.25 is LEFT (-X), u=0.50 is TOP (+Z), u=0.75 is RIGHT (+X), u=0/1 is BOTTOM (-Z).
    flute_fn(y, r, u_frac) -> modulated radius (optional, e.g. for wooden heat shield ribs).
    sharp_rings: set of ring indices whose perimeter edge loop should be marked sharp.
    """
    cx, cz = center_xz
    sharp_rings = set(sharp_rings or [])

    if v_range is None:
        ys = [p[0] for p in profile]
        y_min, y_max = min(ys), max(ys)
    else:
        y_min, y_max = v_range
    y_span = max(y_max - y_min, 1e-6)

    rings = []
    ring_vs = []
    for y, r in profile:
        v_frac = max(0.0, min(1.0, (y - y_min) / y_span))
        ring_vs.append(v_frac)
        ring = []
        for i in range(segs):
            u_frac = i / segs
            theta = 2.0 * math.pi * u_frac
            rad = flute_fn(y, r, u_frac) if flute_fn else r
            x = cx - rad * math.sin(theta)
            z = cz - rad * math.cos(theta)
            ring.append(bm.verts.new((x, y, z)))
        rings.append(ring)

    created_faces = []
    for ri in range(len(profile) - 1):
        r0 = rings[ri]
        r1 = rings[ri + 1]
        v0 = ring_vs[ri]
        v1 = ring_vs[ri + 1]
        for i in range(segs):
            inext = (i + 1) % segs
            u0 = i / segs
            u1 = (i + 1) / segs
            verts = (r0[i], r0[inext], r1[inext], r1[i])
            try:
                f = bm.faces.new(verts)
            except ValueError:
                continue
            f.smooth = True
            uvs = [
                map_uv(u0, v0, uv_rect),
                map_uv(u1, v0, uv_rect),
                map_uv(u1, v1, uv_rect),
                map_uv(u0, v1, uv_rect),
            ]
            for loop, uv in zip(f.loops, uvs):
                loop[uv_layer].uv = uv
            created_faces.append(f)

    # Mark sharp creases where requested
    for ri in sharp_rings:
        if 0 <= ri < len(rings):
            ring = rings[ri]
            for i in range(segs):
                e = bm.edges.get((ring[i], ring[(i + 1) % segs]))
                if e:
                    e.smooth = False

    return created_faces, rings


def add_cap_disc(bm, uv_layer, ring, uv_rect, flip=False, planar_circle_uv=False):
    """Cap a circular ring of vertices with a clean fan/ngon triangulated cleanly."""
    verts = list(reversed(ring)) if flip else list(ring)
    center = sum((v.co for v in verts), Vector((0, 0, 0))) / len(verts)
    cv = bm.verts.new(center)

    # Compute local 2D axes for circular UV
    n = len(verts)
    faces = []
    for i in range(n):
        v0 = verts[i]
        v1 = verts[(i + 1) % n]
        try:
            f = bm.faces.new((cv, v0, v1))
        except ValueError:
            continue
        f.smooth = False
        if planar_circle_uv:
            a0 = 2.0 * math.pi * (i / n)
            a1 = 2.0 * math.pi * ((i + 1) / n)
            uvs = [
                map_uv(0.5, 0.5, uv_rect),
                map_uv(0.5 + 0.46 * math.cos(a0), 0.5 + 0.46 * math.sin(a0), uv_rect),
                map_uv(0.5 + 0.46 * math.cos(a1), 0.5 + 0.46 * math.sin(a1), uv_rect),
            ]
        else:
            uvs = [
                map_uv(0.5, 0.5, uv_rect),
                map_uv(0.3, 0.3, uv_rect),
                map_uv(0.7, 0.3, uv_rect),
            ]
        for loop, uv in zip(f.loops, uvs):
            loop[uv_layer].uv = uv
        faces.append(f)
    return faces


def add_box_part(
    bm,
    uv_layer,
    size_xyz,
    matrix,
    uv_rect,
    bevel_width=0.0018,
    bevel_segs=1,
    left_face_rect=None,
    smooth=False,
):
    """Create a beveled box transformed by matrix, with clean box-projected UVs into uv_rect."""
    sx, sy, sz = size_xyz
    scale_m = Matrix.Diagonal((sx, sy, sz, 1.0))
    ret = bmesh.ops.create_cube(bm, size=1.0, matrix=matrix @ scale_m)
    verts = ret["verts"]
    edges = list({e for v in verts for e in v.link_edges})
    if bevel_width > 0.0:
        bev = bmesh.ops.bevel(
            bm,
            geom=edges,
            offset=bevel_width,
            segments=bevel_segs,
            profile=0.5,
            affect="EDGES",
            clamp_overlap=True,
        )
        # Collect BOTH newly created bevel faces AND the shrunken original planar faces!
        faces = list(
            {f for f in bev["faces"] if f.is_valid}
            | {f for v in bev["verts"] if v.is_valid for f in v.link_faces if f.is_valid}
        )
    else:
        faces = list({f for v in verts for f in v.link_faces})

    inv_m = matrix.inverted()
    for f in faces:
        if not f.is_valid:
            continue
        f.smooth = smooth
        n_local = (inv_m.to_3x3() @ f.normal).normalized()
        ax, ay, az = abs(n_local.x), abs(n_local.y), abs(n_local.z)

        # Optional dedicated UV on the -X face (e.g. PGO-7V scope label plate!)
        is_left_plate = left_face_rect is not None and n_local.x < -0.85 and ax >= ay and ax >= az
        rect = left_face_rect if is_left_plate else uv_rect

        for loop in f.loops:
            p = inv_m @ loop.vert.co
            if ax >= ay and ax >= az:
                # Left/right face: map Y horizontally, Z vertically
                # On -X face viewed from -X: viewer RIGHT is -Y, viewer UP is +Z
                if n_local.x < 0:
                    u = 0.5 - p.y / max(sy, 1e-5)
                else:
                    u = 0.5 + p.y / max(sy, 1e-5)
                v = 0.5 + p.z / max(sz, 1e-5)
            elif ay >= ax and ay >= az:
                u = 0.5 + p.x / max(sx, 1e-5)
                v = 0.5 + p.z / max(sz, 1e-5)
            else:
                u = 0.5 + p.x / max(sx, 1e-5)
                v = 0.5 + p.y / max(sy, 1e-5)
            u = max(0.02, min(0.98, u))
            v = max(0.02, min(0.98, v))
            loop[uv_layer].uv = map_uv(u, v, rect)
    return faces


def add_cylinder_part(
    bm,
    uv_layer,
    radius1,
    radius2,
    depth,
    matrix,
    uv_rect,
    segs=16,
    cap_ends=True,
    smooth=True,
):
    """Add a cylinder/cone aligned along local Z, transformed by matrix, with clean cylindrical UVs."""
    ret = bmesh.ops.create_cone(
        bm,
        cap_ends=cap_ends,
        cap_tris=False,
        segments=segs,
        radius1=radius1,
        radius2=radius2,
        depth=depth,
        matrix=matrix,
    )
    verts = ret["verts"]
    faces = list({f for v in verts for f in v.link_faces})
    inv_m = matrix.inverted()
    for f in faces:
        n_local = (inv_m.to_3x3() @ f.normal).normalized()
        is_cap = abs(n_local.z) > 0.85
        f.smooth = smooth and not is_cap
        for loop in f.loops:
            p = inv_m @ loop.vert.co
            if is_cap:
                rmax = max(radius1, radius2, 1e-5)
                u = 0.5 + 0.45 * (p.x / rmax)
                v = 0.5 + 0.45 * (p.y / rmax)
            else:
                ang = math.atan2(p.y, p.x)
                u = (ang + math.pi) / (2.0 * math.pi)
                v = (p.z / max(depth, 1e-5)) + 0.5
            u = max(0.02, min(0.98, u))
            v = max(0.02, min(0.98, v))
            loop[uv_layer].uv = map_uv(u, v, uv_rect)
    return faces


def add_lofted_sections(bm, uv_layer, sections, uv_rect, cap_start=True, cap_end=True, smooth=True):
    """
    Loft a closed loop of 3D cross-section rings (list of lists of Vector points, all same length).
    Great for sculpted ergonomic grips, curved trigger guards, scope mounting arms, and triggers!
    """
    n_rings = len(sections)
    n_pts = len(sections[0])
    v_rings = [[bm.verts.new(pt) for pt in ring] for ring in sections]
    faces = []

    for ri in range(n_rings - 1):
        r0 = v_rings[ri]
        r1 = v_rings[ri + 1]
        v0 = ri / max(n_rings - 1, 1)
        v1 = (ri + 1) / max(n_rings - 1, 1)
        for i in range(n_pts):
            inext = (i + 1) % n_pts
            u0 = i / n_pts
            u1 = (i + 1) / n_pts
            try:
                f = bm.faces.new((r0[i], r0[inext], r1[inext], r1[i]))
            except ValueError:
                continue
            f.smooth = smooth
            for loop, (uu, vv) in zip(f.loops, [(u0, v0), (u1, v0), (u1, v1), (u0, v1)]):
                loop[uv_layer].uv = map_uv(0.04 + 0.92 * uu, 0.04 + 0.92 * vv, uv_rect)
            faces.append(f)

    if cap_start:
        faces.extend(add_cap_disc(bm, uv_layer, v_rings[0], uv_rect, flip=True))
    if cap_end:
        faces.extend(add_cap_disc(bm, uv_layer, v_rings[-1], uv_rect, flip=False))

    bmesh.ops.recalc_face_normals(bm, faces=faces)
    return faces


def make_superellipse_ring(center, tangent, up_hint, rx, ry, n=16, power=2.3):
    """Create an ergonomic rounded-rectangle/oval cross-section ring orthogonal to tangent."""
    t = tangent.normalized()
    side = t.cross(up_hint)
    if side.length < 1e-5:
        side = t.cross(Vector((1, 0, 0)))
    side.normalize()
    up = side.cross(t).normalized()

    pts = []
    for i in range(n):
        a = 2.0 * math.pi * (i / n)
        ca, sa = math.cos(a), math.sin(a)
        sx = math.copysign(abs(ca) ** (2.0 / power), ca) * rx
        sy = math.copysign(abs(sa) ** (2.0 / power), sa) * ry
        pts.append(center + side * sx + up * sy)
    return pts


def finalize_bmesh_to_object(bm, name, material, split_angle_deg=38.0):
    """Apply clean sharp-edge splits along creases > split_angle_deg and build a Blender mesh object."""
    bmesh.ops.remove_doubles(bm, verts=bm.verts, dist=1e-5)

    # Split edges marked sharp OR exceeding split_angle_deg for crisp hard-surface normals across all exporters
    split_edges = []
    angle_rad = math.radians(split_angle_deg)
    for e in bm.edges:
        if len(e.link_faces) == 2:
            f0, f1 = e.link_faces
            if (not e.smooth) or (not f0.smooth) or (not f1.smooth):
                split_edges.append(e)
            else:
                ang = f0.normal.angle(f1.normal, 0.0)
                if ang > angle_rad:
                    split_edges.append(e)
    if split_edges:
        bmesh.ops.split_edges(bm, edges=split_edges)

    # Triangulate any n-gons (> 4 verts) so glTF MikkTSpace tangents export cleanly with zero warnings
    ngons = [f for f in bm.faces if len(f.verts) > 4]
    if ngons:
        bmesh.ops.triangulate(bm, faces=ngons)

    mesh = bpy.data.meshes.new(name + "_Mesh")
    bm.to_mesh(mesh)
    bm.free()
    mesh.update()

    obj = bpy.data.objects.new(name, mesh)
    bpy.context.scene.collection.objects.link(obj)
    obj.data.materials.append(material)
    return obj


# ==============================================================================
# 1. MAIN LAUNCHER BODY (Steel tube, Venturi cone, Wooden heat shields,
#    Clamp bands, Grips, Trigger housing, Sights, PGO-7V Scope, Sling swivels)
# ==============================================================================
def build_launcher_body(material):
    bm = bmesh.new()
    uv_layer = bm.loops.layers.uv.new("UVMap")

    # ------------------------------------------------------------------
    # 1A. MAIN STEEL LAUNCH TUBE + HOLLOW VENTURI NOZZLE (Region A)
    # ------------------------------------------------------------------
    # Continuous profile from deep inner Venturi exhaust -> rolled rim -> outer Venturi ->
    # stepped barrel -> muzzle crown -> inner hollow muzzle bore!
    tube_profile = [
        # Inner hollow Venturi exhaust cone (goes inward so rear looks truly hollow!)
        (-0.425, 0.0175),
        (-0.460, 0.0220),
        (-0.540, 0.0365),
        (-0.612, 0.0470),
        # Thick rolled Venturi rear bumper flange rim
        (-0.626, 0.0485),
        (-0.630, 0.0515),
        (-0.628, 0.0545),
        (-0.614, 0.0548),
        (-0.608, 0.0515),
        # Outer conical Venturi bell with 2 reinforcement ribs
        (-0.562, 0.0432),
        (-0.558, 0.0452),
        (-0.550, 0.0452),
        (-0.546, 0.0410),
        (-0.496, 0.0332),
        (-0.492, 0.0352),
        (-0.484, 0.0352),
        (-0.480, 0.0315),
        # Venturi throat constriction
        (-0.445, 0.0242),
        (-0.432, 0.0238),
        (-0.420, 0.0258),
        # Rear clamping flange & sling collar
        (-0.415, 0.0290),
        (-0.402, 0.0290),
        (-0.398, 0.0318),
        (-0.392, 0.0318),
        # Inner steel barrel under wooden heat shield (swollen combustion chamber)
        (-0.388, 0.0275),
        (-0.270, 0.0315),
        (-0.185, 0.0330),
        (-0.080, 0.0290),
        (-0.056, 0.0318),
        (-0.046, 0.0318),
        # Forward bare steel launch tube
        (-0.042, 0.0265),
        (0.085, 0.0265),
        (0.089, 0.0285),
        (0.115, 0.0285),
        (0.119, 0.0262),
        (0.245, 0.0262),
        # Forward reinforcement step & muzzle crown
        (0.250, 0.0282),
        (0.268, 0.0282),
        (0.272, 0.0265),
        (0.296, 0.0265),
        (0.300, 0.0312),
        (0.322, 0.0312),
        (0.326, 0.0292),
        # Inner hollow muzzle bore (deep enough so warhead tail sits inside)
        (0.326, 0.0228),
        (0.320, 0.0218),
        (0.170, 0.0218),
    ]
    sharp_tube = {4, 6, 7, 8, 10, 11, 14, 15, 20, 22, 23, 28, 29, 32, 33, 36, 37, 40, 41, 43}
    _, tube_rings = add_revolved_tube(
        bm,
        uv_layer,
        tube_profile,
        UV_STEEL_TUBE,
        segs=28,
        v_range=(-0.630, 0.326),
        sharp_rings=sharp_tube,
    )
    # Close deep inside bore caps (never visible outside, keeps mesh watertight)
    add_cap_disc(bm, uv_layer, tube_rings[0], UV_STEEL_TUBE, flip=True)
    add_cap_disc(bm, uv_layer, tube_rings[-1], UV_STEEL_TUBE, flip=False)

    # Muzzle top alignment lug / indexing notch block at Y=+0.312, +Z
    add_box_part(
        bm, uv_layer,
        (0.011, 0.024, 0.010),
        Matrix.Translation((0.0, 0.312, Z_TUBE + 0.032)),
        UV_DARK_STEEL,
        bevel_width=0.0014,
    )

    # ------------------------------------------------------------------
    # 1B. RIBBED WOODEN / BAKELITE HEAT-SHIELD GUARDS (Region B)
    # ------------------------------------------------------------------
    # Contoured over the combustion chamber swell with sculpted longitudinal cooling flutes
    # and clean smooth side stencil flats at left (-X, u=0.25) and right (+X, u=0.75)!
    def wood_radius_profile(y):
        # Smooth organic RPG-7V barrel bulge peaking near y=-0.19
        t = (y - (-0.392)) / (-0.056 - (-0.392))  # 0 at rear, 1 at front
        bulge = math.sin(max(0.0, min(1.0, t)) * math.pi) ** 0.72
        return 0.0322 + 0.0082 * bulge

    def wood_flute_fn(y, r, u_frac):
        # End bevel regions stay round; middle has sculpted cooling grooves + top/bottom clamshell seam
        t = (y - (-0.392)) / (-0.056 - (-0.392))
        end_fade = math.sin(max(0.0, min(1.0, t)) * math.pi)
        end_fade = min(1.0, end_fade * 4.5)
        # Keep side stencil strips around u=0.25 (-X) and u=0.75 (+X) smooth and flat-ish!
        dist_left = abs(((u_frac - 0.25 + 0.5) % 1.0) - 0.5)
        dist_right = abs(((u_frac - 0.75 + 0.5) % 1.0) - 0.5)
        stencil_flat = min(dist_left, dist_right)
        flute_mask = max(0.0, min(1.0, (stencil_flat - 0.085) / 0.045))
        # Subtle clamshell split groove at top (u=0.50) and bottom (u=0.0/1.0)
        dist_top = abs(((u_frac - 0.50 + 0.5) % 1.0) - 0.5)
        dist_bot = abs(((u_frac + 0.5) % 1.0) - 0.5)
        seam = math.exp(-((min(dist_top, dist_bot) / 0.018) ** 2))
        grooves = math.cos(u_frac * 2.0 * math.pi * 16.0) * 0.0018 * flute_mask
        return r + end_fade * (grooves - 0.0028 * seam)

    # Rear wooden section (Y = -0.392 .. -0.226) and Front wooden section (Y = -0.184 .. -0.056)
    # Separated cleanly by the rear support grip steel mounting collar!
    for y_start, y_end in [(-0.392, -0.226), (-0.184, -0.056)]:
        n_steps = 11
        prof = []
        prof.append((y_start, 0.0290))
        for k in range(n_steps + 1):
            yk = y_start + (y_end - y_start) * (k / n_steps)
            rk = wood_radius_profile(yk)
            if k == 0 or k == n_steps:
                rk -= 0.0016
            prof.append((yk, rk))
        prof.append((y_end, 0.0290))
        add_revolved_tube(
            bm,
            uv_layer,
            prof,
            UV_WOOD_SHIELD,
            segs=28,
            flute_fn=wood_flute_fn,
            v_range=(-0.392, -0.056),
            sharp_rings={0, 1, len(prof) - 2, len(prof) - 1},
        )

    # Central steel collar between front & rear wood shields (at rear grip mount Y = -0.226..-0.184)
    collar_r = wood_radius_profile(-0.205) + 0.0008
    add_revolved_tube(
        bm,
        uv_layer,
        [
            (-0.226, 0.0315),
            (-0.224, collar_r),
            (-0.186, collar_r),
            (-0.184, 0.0315),
        ],
        UV_DARK_STEEL,
        segs=28,
        sharp_rings={1, 2},
    )

    # 4 Stamped blued-steel retaining clamp bands + underside pinch lugs + hex bolts
    for y_band in [-0.378, -0.242, -0.168, -0.070]:
        rb = wood_radius_profile(y_band) + 0.0024
        band_prof = [
            (y_band - 0.0085, rb - 0.0032),
            (y_band - 0.0075, rb),
            (y_band + 0.0075, rb),
            (y_band + 0.0085, rb - 0.0032),
        ]
        add_revolved_tube(bm, uv_layer, band_prof, UV_DARK_STEEL, segs=24, sharp_rings={1, 2})
        # Bottom clamp pinch lugs & cross-bolt
        for side_x in (-0.0065, 0.0065):
            add_box_part(
                bm, uv_layer,
                (0.0045, 0.013, 0.014),
                Matrix.Translation((side_x, y_band, Z_TUBE - rb - 0.004)),
                UV_DARK_STEEL,
                bevel_width=0.0008,
            )
        add_cylinder_part(
            bm, uv_layer, 0.0036, 0.0036, 0.022,
            Matrix.Translation((0.0, y_band, Z_TUBE - rb - 0.006)) @ Matrix.Rotation(math.pi / 2, 4, "Y"),
            UV_DARK_STEEL, segs=6,
        )

    # ------------------------------------------------------------------
    # 1C. FRONT TRIGGER RECEIVER HOUSING, PISTOL GRIP & TRIGGER GUARD
    # ------------------------------------------------------------------
    # Machined steel trigger receiver housing welded beneath forward barrel
    add_box_part(
        bm, uv_layer,
        (0.030, 0.132, 0.038),
        Matrix.Translation((0.0, 0.030, 0.062)),
        UV_DARK_STEEL,
        bevel_width=0.0025,
    )
    # Tapered front nose fairing of receiver housing
    add_box_part(
        bm, uv_layer,
        (0.026, 0.034, 0.026),
        Matrix.Translation((0.0, 0.106, 0.068)) @ Matrix.Rotation(math.radians(-18), 4, "X"),
        UV_DARK_STEEL,
        bevel_width=0.002,
    )
    # Twin cross-rivet pins on trigger receiver sides
    for ry, rz in [(0.005, 0.062), (0.056, 0.056), (0.082, 0.065)]:
        add_cylinder_part(
            bm, uv_layer, 0.0038, 0.0038, 0.034,
            Matrix.Translation((0.0, ry, rz)) @ Matrix.Rotation(math.pi / 2, 4, "Y"),
            UV_DARK_STEEL, segs=10,
        )
    # External firing hammer spur (signature RPG-7 cocking hammer behind grip tang!)
    add_box_part(
        bm, uv_layer,
        (0.009, 0.028, 0.011),
        Matrix.Translation((0.0, -0.044, 0.052)) @ Matrix.Rotation(math.radians(32), 4, "X"),
        UV_DARK_STEEL,
        bevel_width=0.0014,
    )
    # Cross-bolt safety button behind trigger
    add_cylinder_part(
        bm, uv_layer, 0.0052, 0.0052, 0.038,
        Matrix.Translation((0.0, 0.024, 0.049)) @ Matrix.Rotation(math.pi / 2, 4, "Y"),
        UV_DARK_STEEL, segs=12,
    )

    # Sculpted Ergonomic Front Pistol Grip centered around origin (0, 0, 0)!
    # Cantilevered ~19 deg rearward with realistic palm swell & finger contour
    grip_spine = [
        (Vector((0.0, 0.016, 0.046)), 0.0145, 0.0225),
        (Vector((0.0, 0.010, 0.028)), 0.0155, 0.0210),  # web of thumb recess
        (Vector((0.0, 0.002, 0.006)), 0.0175, 0.0238),  # palm swell center ~ (0,0,0)
        (Vector((0.0, -0.008, -0.018)), 0.0172, 0.0235),
        (Vector((0.0, -0.019, -0.044)), 0.0162, 0.0225),
        (Vector((0.0, -0.029, -0.068)), 0.0168, 0.0245),  # flared grip heel
    ]
    grip_sections = []
    for idx, (pt, rx, ry) in enumerate(grip_spine):
        if idx == 0:
            tang = grip_spine[1][0] - pt
        elif idx == len(grip_spine) - 1:
            tang = pt - grip_spine[-2][0]
        else:
            tang = grip_spine[idx + 1][0] - grip_spine[idx - 1][0]
        grip_sections.append(make_superellipse_ring(pt, tang, Vector((0, 1, 0)), rx, ry, n=16, power=2.4))
    add_lofted_sections(bm, uv_layer, grip_sections, UV_BAKELITE, cap_start=True, cap_end=True, smooth=True)

    # Steel grip buttcap at heel
    add_box_part(
        bm, uv_layer,
        (0.033, 0.048, 0.008),
        Matrix.Translation((0.0, -0.030, -0.071)) @ Matrix.Rotation(math.radians(-20), 4, "X"),
        UV_DARK_STEEL,
        bevel_width=0.0018,
    )

    # Stamped Steel Trigger Guard Loop wrapping cleanly around trigger
    tg_pts = [
        Vector((0.0, 0.020, 0.002)),
        Vector((0.0, 0.034, -0.008)),
        Vector((0.0, 0.056, -0.012)),
        Vector((0.0, 0.078, -0.005)),
        Vector((0.0, 0.090, 0.014)),
        Vector((0.0, 0.093, 0.045)),
    ]
    tg_sections = []
    for idx, pt in enumerate(tg_pts):
        if idx == 0:
            tang = tg_pts[1] - pt
        elif idx == len(tg_pts) - 1:
            tang = pt - tg_pts[-2]
        else:
            tang = tg_pts[idx + 1] - tg_pts[idx - 1]
        tg_sections.append(make_superellipse_ring(pt, tang, Vector((1, 0, 0)), 0.0028, 0.0072, n=8, power=4.0))
    add_lofted_sections(bm, uv_layer, tg_sections, UV_DARK_STEEL, cap_start=True, cap_end=True, smooth=False)

    # ------------------------------------------------------------------
    # 1D. REAR SUPPORT GRIP & SLING SWIVELS
    # ------------------------------------------------------------------
    # Steel mounting block under rear collar (Y = -0.205)
    add_box_part(
        bm, uv_layer,
        (0.028, 0.038, 0.022),
        Matrix.Translation((0.0, -0.205, 0.055)),
        UV_DARK_STEEL,
        bevel_width=0.002,
    )
    # Ergonomic Rear Bakelite Support Grip
    rg_spine = [
        (Vector((0.0, -0.205, 0.048)), 0.0140, 0.0195),
        (Vector((0.0, -0.208, 0.026)), 0.0160, 0.0205),
        (Vector((0.0, -0.212, 0.000)), 0.0168, 0.0215),
        (Vector((0.0, -0.216, -0.028)), 0.0158, 0.0202),
        (Vector((0.0, -0.220, -0.052)), 0.0164, 0.0218),
    ]
    rg_sections = []
    for idx, (pt, rx, ry) in enumerate(rg_spine):
        if idx == 0:
            tang = rg_spine[1][0] - pt
        elif idx == len(rg_spine) - 1:
            tang = pt - rg_spine[-2][0]
        else:
            tang = rg_spine[idx + 1][0] - rg_spine[idx - 1][0]
        rg_sections.append(make_superellipse_ring(pt, tang, Vector((0, 1, 0)), rx, ry, n=16, power=2.4))
    add_lofted_sections(bm, uv_layer, rg_sections, UV_BAKELITE, cap_start=True, cap_end=True, smooth=True)

    # Steel pommel cap on rear grip
    add_box_part(
        bm, uv_layer,
        (0.031, 0.043, 0.007),
        Matrix.Translation((0.0, -0.221, -0.055)) @ Matrix.Rotation(math.radians(-8), 4, "X"),
        UV_DARK_STEEL,
        bevel_width=0.0016,
    )

    # Front & Rear Sling Swivel Lugs + D-Rings (right-underside)
    for sy in (0.258, -0.408):
        add_box_part(
            bm, uv_layer,
            (0.012, 0.016, 0.016),
            Matrix.Translation((0.014, sy, Z_TUBE - 0.027)) @ Matrix.Rotation(math.radians(32), 4, "Y"),
            UV_DARK_STEEL,
            bevel_width=0.0012,
        )
        # Sling loop ring (squashed torus / 4-bar D-ring)
        loop_m = Matrix.Translation((0.024, sy, Z_TUBE - 0.040)) @ Matrix.Rotation(math.radians(28), 4, "Y")
        ring_pts = [
            loop_m @ Vector((0.0, -0.014, 0.008)),
            loop_m @ Vector((0.0, 0.014, 0.008)),
            loop_m @ Vector((0.0, 0.016, -0.008)),
            loop_m @ Vector((0.0, -0.016, -0.008)),
        ]
        for k in range(4):
            p0 = ring_pts[k]
            p1 = ring_pts[(k + 1) % 4]
            mid = (p0 + p1) * 0.5
            d = p1 - p0
            rot = Vector((0, 0, 1)).rotation_difference(d.normalized()).to_matrix().to_4x4()
            add_cylinder_part(bm, uv_layer, 0.0024, 0.0024, d.length + 0.002, Matrix.Translation(mid) @ rot, UV_DARK_STEEL, segs=8)

    # ------------------------------------------------------------------
    # 1E. FLIP-UP IRON SIGHTS (Front Hooded Post + Rear Ladder Sight)
    # ------------------------------------------------------------------
    # Front Hooded Sight (Y = +0.282) — open protective circular steel hood + sharp center sight post
    add_box_part(
        bm, uv_layer,
        (0.022, 0.026, 0.014),
        Matrix.Translation((0.0, 0.282, Z_TUBE + 0.028)),
        UV_DARK_STEEL,
        bevel_width=0.0014,
    )
    # Protective open circular sight hood ring (built from clean beveled arch segments around center!)
    hood_cz = Z_TUBE + 0.052
    hood_r = 0.0135
    n_arc = 14
    arc_angles = [math.radians(-115 + 230 * (k / n_arc)) for k in range(n_arc + 1)]
    for k in range(n_arc):
        a0, a1 = arc_angles[k], arc_angles[k + 1]
        p0 = Vector((hood_r * math.sin(a0), 0.282, hood_cz + hood_r * math.cos(a0)))
        p1 = Vector((hood_r * math.sin(a1), 0.282, hood_cz + hood_r * math.cos(a1)))
        mid = (p0 + p1) * 0.5
        seg_v = p1 - p0
        ang_y = math.atan2(seg_v.x, seg_v.z)
        add_box_part(
            bm, uv_layer,
            (0.0028, 0.015, seg_v.length + 0.0012),
            Matrix.Translation(mid) @ Matrix.Rotation(ang_y, 4, "Y"),
            UV_DARK_STEEL,
            bevel_width=0.0003,
        )
    # Vertical front sight blade post centered inside the open hood
    add_box_part(
        bm, uv_layer,
        (0.0024, 0.0042, 0.021),
        Matrix.Translation((0.0, 0.282, Z_TUBE + 0.044)),
        UV_DARK_STEEL,
        bevel_width=0.0003,
    )
    # Front sight hinge pin
    add_cylinder_part(
        bm, uv_layer, 0.0032, 0.0032, 0.026,
        Matrix.Translation((0.0, 0.282, Z_TUBE + 0.031)) @ Matrix.Rotation(math.pi / 2, 4, "Y"),
        UV_DARK_STEEL, segs=10,
    )

    # Rear Folding Ladder Sight (Y = +0.155)
    add_box_part(
        bm, uv_layer,
        (0.024, 0.028, 0.014),
        Matrix.Translation((0.0, 0.155, Z_TUBE + 0.028)),
        UV_DARK_STEEL,
        bevel_width=0.0015,
    )
    # Ladder twin vertical uprights
    for sx in (-0.0105, 0.0105):
        add_box_part(
            bm, uv_layer,
            (0.0034, 0.0055, 0.052),
            Matrix.Translation((sx, 0.155, Z_TUBE + 0.060)),
            UV_DARK_STEEL,
            bevel_width=0.0005,
        )
    # Ladder top bar + 3 graduation rungs
    for rz, thick in [(0.085, 0.0042), (0.072, 0.0024), (0.059, 0.0024), (0.046, 0.0024)]:
        add_box_part(
            bm, uv_layer,
            (0.022, 0.0048, thick),
            Matrix.Translation((0.0, 0.155, Z_TUBE + rz)),
            UV_DARK_STEEL,
            bevel_width=0.0004,
        )
    # Sliding tangent aperture bar with side knurled thumb buttons
    add_box_part(
        bm, uv_layer,
        (0.029, 0.0085, 0.0085),
        Matrix.Translation((0.0, 0.155, Z_TUBE + 0.066)),
        UV_DARK_STEEL,
        bevel_width=0.0008,
    )

    # ------------------------------------------------------------------
    # 1F. ICONIC PGO-7V SIDE-MOUNTED OPTICAL SCOPE (-X LEFT SIDE)
    # ------------------------------------------------------------------
    # Dovetail side rail welded to left side of launch tube
    add_box_part(
        bm, uv_layer,
        (0.012, 0.088, 0.018),
        Matrix.Translation((-0.029, 0.086, Z_TUBE + 0.002)),
        UV_DARK_STEEL,
        bevel_width=0.0016,
    )
    # Quick-release clamping shoe + throw lever
    add_box_part(
        bm, uv_layer,
        (0.016, 0.062, 0.024),
        Matrix.Translation((-0.039, 0.086, Z_TUBE + 0.002)),
        UV_DARK_STEEL,
        bevel_width=0.0018,
    )
    # Quick-release locking lever arm
    add_box_part(
        bm, uv_layer,
        (0.006, 0.042, 0.009),
        Matrix.Translation((-0.049, 0.068, Z_TUBE - 0.004)) @ Matrix.Rotation(math.radians(-12), 4, "Z"),
        UV_DARK_STEEL,
        bevel_width=0.0010,
    )
    # Clean offset riser bracket arm rising strictly into the BOTTOM of the prism housing
    # (never overlaps the left '-X' label face of the PGO-7V prism!)
    arm_pts = [
        Vector((-0.039, 0.082, Z_TUBE + 0.006)),
        Vector((-0.056, 0.082, Z_TUBE + 0.018)),
        Vector((-0.064, 0.082, Z_TUBE + 0.033)),
        Vector((-0.064, 0.082, Z_TUBE + 0.040)),
    ]
    arm_secs = []
    for idx, pt in enumerate(arm_pts):
        tang = (arm_pts[min(idx + 1, len(arm_pts) - 1)] - arm_pts[max(idx - 1, 0)])
        arm_secs.append(make_superellipse_ring(pt, tang, Vector((0, 1, 0)), 0.017, 0.0065, n=10, power=3.2))
    add_lofted_sections(bm, uv_layer, arm_secs, UV_DARK_STEEL, cap_start=True, cap_end=True, smooth=False)

    # Scope Optical Axis Center: X = -0.068, Z = Z_TUBE + 0.072 = 0.170
    sx_c = -0.068
    sz_c = Z_TUBE + 0.072

    # Iconic tall rectangular PGO-7V prism housing body (with dedicated 'ПГО-7В / 2.7x' label on left face!)
    UV_SCOPE_CLEAN = (0.765, 0.405, 0.985, 0.485)
    add_box_part(
        bm, uv_layer,
        (0.034, 0.074, 0.064),
        Matrix.Translation((sx_c, 0.078, sz_c - 0.008)),
        UV_SCOPE_CLEAN,
        bevel_width=0.0032,
        bevel_segs=2,
        left_face_rect=UV_SCOPE_BODY,
    )
    # Upper cylindrical optical housing crest (UV mapped to clean corner of D2 without repeating text!)
    add_revolved_tube(
        bm,
        uv_layer,
        [
            # Rear eyepiece sleeve
            (-0.008, 0.0145),
            (-0.005, 0.0165),
            (0.012, 0.0165),
            (0.016, 0.0155),
            (0.042, 0.0175),
            # Mid bridge through prism top
            (0.112, 0.0175),
            # Forward objective bell & hooded sunshade
            (0.120, 0.0195),
            (0.145, 0.0225),
            (0.178, 0.0238),
            (0.184, 0.0238),
            # Recessed inner objective hood lip
            (0.184, 0.0195),
            (0.166, 0.0185),
        ],
        UV_SCOPE_CLEAN,
        segs=20,
        center_xz=(sx_c, sz_c),
        sharp_rings={1, 2, 6, 8, 9, 10},
    )
    # Anti-reflective coated sapphire/emerald objective glass lens inside front bell!
    lens_ring = []
    for i in range(20):
        a = 2.0 * math.pi * (i / 20.0)
        lens_ring.append(bm.verts.new((sx_c - 0.0188 * math.sin(a), 0.167, sz_c - 0.0188 * math.cos(a))))
    add_cap_disc(bm, uv_layer, lens_ring, UV_LENS, flip=False, planar_circle_uv=True)

    # Top Elevation Turret Drum + Side Windage Drum (mounted cleanly on upper-front edge, clear of label!)
    add_cylinder_part(
        bm, uv_layer, 0.0105, 0.0100, 0.016,
        Matrix.Translation((sx_c, 0.088, sz_c + 0.027)),
        UV_DARK_STEEL, segs=16,
    )
    add_cylinder_part(
        bm, uv_layer, 0.0082, 0.0078, 0.011,
        Matrix.Translation((sx_c - 0.020, 0.114, sz_c + 0.010)) @ Matrix.Rotation(math.pi / 2, 4, "Y"),
        UV_DARK_STEEL, segs=14,
    )
    # Cylindrical illumination battery housing on lower front of prism
    add_cylinder_part(
        bm, uv_layer, 0.0105, 0.0105, 0.028,
        Matrix.Translation((sx_c - 0.004, 0.118, sz_c - 0.024)) @ Matrix.Rotation(math.pi / 2, 4, "X"),
        UV_DARK_STEEL, segs=14,
    )

    # Hollow Accordioned Matte Black Rubber Eyecup (Region D4a) extending rearward to Y = -0.072
    # With deep hollow interior tunnel so rear eyepiece looks authentically recessed!
    eyecup_prof = [
        # Deep hollow rubber interior tapering in to recessed eyepiece lens
        (-0.018, 0.0115),
        (-0.056, 0.0145),
        (-0.070, 0.0195),
        # Flared rubber eye rim lip
        (-0.072, 0.0218),
        (-0.068, 0.0234),
        (-0.062, 0.0225),
        (-0.056, 0.0160),
        # 3 sculpted rubber accordion bellows folds
        (-0.050, 0.0195),
        (-0.044, 0.0155),
        (-0.038, 0.0192),
        (-0.032, 0.0155),
        (-0.026, 0.0188),
        (-0.020, 0.0155),
        (-0.008, 0.0162),
    ]
    _, eye_rings = add_revolved_tube(
        bm, uv_layer, eyecup_prof, UV_RUBBER, segs=20, center_xz=(sx_c, sz_c), sharp_rings={3, 4}
    )
    # Recessed dark eyepiece optical glass tucked deep inside the rubber tunnel!
    add_cap_disc(bm, uv_layer, eye_rings[0], UV_LENS, flip=True, planar_circle_uv=True)

    # Rubber forehead bumper pad on top of rear eyepiece
    add_box_part(
        bm, uv_layer,
        (0.018, 0.014, 0.024),
        Matrix.Translation((sx_c, -0.012, sz_c + 0.026)) @ Matrix.Rotation(math.radians(-15), 4, "X"),
        UV_RUBBER,
        bevel_width=0.0035,
        bevel_segs=2,
        smooth=True,
    )

    return finalize_bmesh_to_object(bm, "RPG7_LauncherBody", material)


# ==============================================================================
# 2. PG-7V HEAT ROCKET WARHEAD (Independently rigged to 'warhead_rocket' bone!)
# ==============================================================================
def build_warhead_rocket(material):
    bm = bmesh.new()
    uv_layer = bm.loops.layers.uv.new("UVMap")

    # Continuous revolved profile from internal tail pipe (Y=0.180) to steel fuse tip (Y=0.745)
    # Note: UV V spans Y=0.180 (v=0.0) -> Y=0.745 (v=1.0) matching generate_pbr_textures.py!
    # Check key V stations vs texture:
    #   Tail boom:     Y=0.180..0.305 => v=0.00..0.22
    #   Booster ring:  Y=0.305..0.368 => v=0.22..0.33
    #   Aft cone:      Y=0.368..0.440 => v=0.33..0.46  (white band at v=0.455 => Y=0.437)
    #   Bulb cylinder: Y=0.440..0.585 => v=0.46..0.72  (АРГУМЕНТ-01 centered v=0.605 => Y=0.522!)
    #   Ogive nose:    Y=0.585..0.675 => v=0.72..0.876 (yellow band at v=0.755 => Y=0.606!)
    #   Brass piezo:   Y=0.675..0.692 => v=0.876..0.906
    #   Steel fuse:    Y=0.692..0.745 => v=0.906..1.00
    warhead_profile = [
        # Tail boom (inside barrel at rest, emerges dynamically when fired!)
        (0.180, 0.0095),
        (0.184, 0.0115),
        (0.285, 0.0115),
        (0.302, 0.0165),
        # Stepped booster motor collar & nozzle ring (sits right at muzzle Y=0.325)
        (0.312, 0.0205),
        (0.326, 0.0235),
        (0.332, 0.0265),
        (0.358, 0.0265),
        (0.366, 0.0230),
        # Tapered rear cone expanding to iconic bulbous warhead
        (0.376, 0.0255),
        (0.405, 0.0365),
        (0.438, 0.0472),
        # Main PG-7V HEAT cylindrical warhead body (hosts crisp 'АРГУМЕНТ-01' stencil!)
        (0.452, 0.0488),
        (0.502, 0.0492),
        (0.508, 0.0502),  # subtle circumferential weld rib
        (0.514, 0.0492),
        (0.562, 0.0486),
        (0.584, 0.0462),
        # Smooth ballistic curved ogive nose cone
        (0.606, 0.0405),
        (0.628, 0.0325),
        (0.650, 0.0235),
        (0.668, 0.0162),
        # Brass piezo collar
        (0.676, 0.0132),
        (0.692, 0.0124),
        # Stepped machined steel impact fuse probe
        (0.694, 0.0108),
        (0.714, 0.0095),
        (0.718, 0.0105),
        (0.724, 0.0105),
        (0.728, 0.0072),
        (0.742, 0.0056),
        (0.745, 0.0038),
    ]
    sharp_wh = {4, 6, 7, 8, 14, 22, 24, 26, 27, 29, 30}
    _, wh_rings = add_revolved_tube(
        bm,
        uv_layer,
        warhead_profile,
        UV_WARHEAD,
        segs=28,
        v_range=(0.180, 0.745),
        sharp_rings=sharp_wh,
    )
    add_cap_disc(bm, uv_layer, wh_rings[0], UV_WARHEAD, flip=True)
    add_cap_disc(bm, uv_layer, wh_rings[-1], UV_WARHEAD, flip=False)

    # 6 Angled mini rocket booster exhaust nozzles radially arranged around booster collar (Y=0.345)
    for k in range(6):
        ang = 2.0 * math.pi * (k / 6.0) + math.radians(15)
        nx = math.cos(ang)
        nz = math.sin(ang)
        pos = Vector((nx * 0.0255, 0.345, Z_TUBE + nz * 0.0255))
        # Axis pointing outward and rearward (-Y)
        dir_v = Vector((nx * 0.65, -0.76, nz * 0.65)).normalized()
        rot = Vector((0, 0, 1)).rotation_difference(dir_v).to_matrix().to_4x4()
        add_cylinder_part(bm, uv_layer, 0.0038, 0.0052, 0.015, Matrix.Translation(pos) @ rot, UV_DARK_STEEL, segs=10)

    # 4 Folded/Curved Stabilizer Tail Fins tucked cleanly inside bore radius (R <= 0.0205m)
    for k in range(4):
        ang = math.radians(45 + 90 * k)
        rot_y = Matrix.Rotation(ang, 4, "Y")
        fin_m = Matrix.Translation((0.0, 0.232, Z_TUBE)) @ rot_y @ Matrix.Translation((0.0145, 0.0, 0.0))
        add_box_part(
            bm, uv_layer,
            (0.0105, 0.092, 0.0020),
            fin_m,
            UV_DARK_STEEL,
            bevel_width=0.0004,
        )

    return finalize_bmesh_to_object(bm, "RPG7_WarheadRocket", material)


# ==============================================================================
# 3. CURVED TRIGGER BLADE (Independently rigged to 'trigger' bone!)
# ==============================================================================
def build_trigger_blade(material):
    bm = bmesh.new()
    uv_layer = bm.loops.layers.uv.new("UVMap")

    # Sculpted curved steel trigger hanging from upper pivot (0, 0.056, 0.044)
    trig_pts = [
        Vector((0.0, 0.056, 0.046)),
        Vector((0.0, 0.057, 0.034)),
        Vector((0.0, 0.054, 0.021)),
        Vector((0.0, 0.049, 0.010)),
        Vector((0.0, 0.045, 0.002)),
    ]
    secs = []
    for idx, pt in enumerate(trig_pts):
        tang = trig_pts[min(idx + 1, len(trig_pts) - 1)] - trig_pts[max(idx - 1, 0)]
        secs.append(make_superellipse_ring(pt, tang, Vector((1, 0, 0)), 0.0034, 0.0042, n=8, power=3.0))
    add_lofted_sections(bm, uv_layer, secs, UV_DARK_STEEL, cap_start=True, cap_end=True, smooth=False)

    return finalize_bmesh_to_object(bm, "RPG7_Trigger", material)


# ==============================================================================
# 4. PBR MATERIAL (Single Unified 2K Atlas Material 'RPG7_PBR')
# ==============================================================================
def create_pbr_material():
    mat = bpy.data.materials.new("RPG7_PBR")
    if bpy.app.version < (5, 0, 0) and hasattr(mat, "use_nodes"):
        mat.use_nodes = True
    nt = mat.node_tree
    nodes = nt.nodes
    links = nt.links
    nodes.clear()

    out = nodes.new("ShaderNodeOutputMaterial")
    out.location = (500, 0)

    bsdf = nodes.new("ShaderNodeBsdfPrincipled")
    bsdf.location = (180, 0)
    links.new(bsdf.outputs["BSDF"], out.inputs["Surface"])

    def load_tex(fname, colorspace, loc):
        path = TEX_DIR / fname
        if not path.exists():
            raise FileNotFoundError(f"Missing PBR texture: {path}. Run generate_pbr_textures.py first.")
        img = bpy.data.images.load(str(path), check_existing=True)
        img.colorspace_settings.name = colorspace
        tex = nodes.new("ShaderNodeTexImage")
        tex.image = img
        tex.location = loc
        return tex

    t_alb = load_tex("rpg7_albedo.png", "sRGB", (-360, 260))
    t_met = load_tex("rpg7_metallic.png", "Non-Color", (-360, 20))
    t_rgh = load_tex("rpg7_roughness.png", "Non-Color", (-360, -220))
    t_nrm = load_tex("rpg7_normal.png", "Non-Color", (-560, -460))

    nrm_node = nodes.new("ShaderNodeNormalMap")
    nrm_node.location = (-160, -460)
    nrm_node.inputs["Strength"].default_value = 0.60

    links.new(t_alb.outputs["Color"], bsdf.inputs["Base Color"])
    links.new(t_met.outputs["Color"], bsdf.inputs["Metallic"])
    links.new(t_rgh.outputs["Color"], bsdf.inputs["Roughness"])
    links.new(t_nrm.outputs["Color"], nrm_node.inputs["Color"])
    links.new(nrm_node.outputs["Normal"], bsdf.inputs["Normal"])

    return mat


# ==============================================================================
# 5. ARMATURE RIG & 3 KEYFRAMED 60-FPS ANIMATIONS
# ==============================================================================
BONE_DEFS = [
    # (name, parent, head, tail)
    ("root", None, (0.0, 0.0, 0.0), (0.0, 0.14, 0.0)),
    ("launcher_body", "root", (0.0, 0.0, Z_TUBE), (0.0, 0.32, Z_TUBE)),
    ("warhead_rocket", "launcher_body", (0.0, 0.32, Z_TUBE), (0.0, 0.745, Z_TUBE)),
    ("trigger", "launcher_body", (0.0, 0.056, 0.044), (0.0, 0.050, 0.008)),
    ("scope_eye_target", "launcher_body", (-0.068, -0.072, Z_TUBE + 0.072), (-0.068, 0.060, Z_TUBE + 0.072)),
    ("muzzle_fx", "launcher_body", (0.0, 0.335, Z_TUBE), (0.0, 0.50, Z_TUBE)),
    ("backblast_fx", "launcher_body", (0.0, -0.635, Z_TUBE), (0.0, -0.84, Z_TUBE)),
]


def build_rig_and_skin(body_obj, warhead_obj, trigger_obj):
    arm_data = bpy.data.armatures.new("RPG7_Rig")
    arm_obj = bpy.data.objects.new("RPG7_Rig", arm_data)
    bpy.context.scene.collection.objects.link(arm_obj)
    bpy.context.view_layer.objects.active = arm_obj
    arm_obj.select_set(True)

    bpy.ops.object.mode_set(mode="EDIT")
    ebones = {}
    for name, parent, head, tail in BONE_DEFS:
        eb = arm_data.edit_bones.new(name)
        eb.head = Vector(head)
        eb.tail = Vector(tail)
        eb.roll = 0.0
        if parent:
            eb.parent = ebones[parent]
            eb.use_connect = False
        ebones[name] = eb
    bpy.ops.object.mode_set(mode="OBJECT")

    # Join the 3 mesh parts into a single clean game-ready skinned mesh ('RPG7_Bazooka')
    # with exact 1.0 rigid vertex weights per bone!
    for obj, bone_name in [
        (body_obj, "launcher_body"),
        (warhead_obj, "warhead_rocket"),
        (trigger_obj, "trigger"),
    ]:
        vg = obj.vertex_groups.new(name=bone_name)
        vg.add(list(range(len(obj.data.vertices))), 1.0, "REPLACE")

    bpy.ops.object.select_all(action="DESELECT")
    body_obj.select_set(True)
    warhead_obj.select_set(True)
    trigger_obj.select_set(True)
    bpy.context.view_layer.objects.active = body_obj
    bpy.ops.object.join()

    merged = bpy.context.active_object
    merged.name = "RPG7_Bazooka"
    merged.data.name = "RPG7_Bazooka_Mesh"

    # Parent to armature with Armature modifier
    merged.parent = arm_obj
    mod = merged.modifiers.new("Armature", "ARMATURE")
    mod.object = arm_obj

    return arm_obj, merged


def get_action_fcurves(action):
    """Cross-version helper (Blender 3.6/4.x action.fcurves AND Blender 4.4+/5.x slotted channelbags)."""
    if hasattr(action, "fcurves"):
        return list(action.fcurves)
    fcurves = []
    if hasattr(action, "layers"):
        for layer in action.layers:
            for strip in layer.strips:
                if hasattr(strip, "channelbags"):
                    for cb in strip.channelbags:
                        fcurves.extend(cb.fcurves)
    return fcurves


def set_pose_world_delta(arm_obj, bone_name, loc_world_delta, euler_world_deg, scale=(1.0, 1.0, 1.0)):
    """
    Set pose bone transform so that a clean world-axis translation (dx, dy, dz) and
    world-axis XYZ Euler rotation (rx, ry, rz deg) are accurately mapped into the bone's
    local rest-frame coordinates!
    """
    pb = arm_obj.pose.bones[bone_name]
    pb.rotation_mode = "QUATERNION"
    # Bone rest rotation matrix (maps bone-local -> armature space)
    rest_rot = pb.bone.matrix_local.to_3x3()
    rest_inv = rest_rot.inverted()

    loc_local = rest_inv @ Vector(loc_world_delta)
    q_world = Euler([math.radians(a) for a in euler_world_deg], "XYZ").to_quaternion()
    # Conjugate rotation into bone local space: R_local = R_rest^-1 * R_world * R_rest
    m_local = rest_inv @ q_world.to_matrix() @ rest_rot
    q_local = m_local.to_quaternion()

    pb.location = loc_local
    pb.rotation_quaternion = q_local
    pb.scale = Vector(scale)
    return loc_local, q_local


def eval_catmull_or_smooth_keyframes(keyframes, frame):
    """Evaluate smooth cosine-eased interpolation between sorted (frame, loc, euler_deg) keyframes."""
    if frame <= keyframes[0][0]:
        return keyframes[0][1], keyframes[0][2]
    if frame >= keyframes[-1][0]:
        return keyframes[-1][1], keyframes[-1][2]
    for i in range(len(keyframes) - 1):
        f0, l0, e0 = keyframes[i]
        f1, l1, e1 = keyframes[i + 1]
        if f0 <= frame <= f1:
            t = (frame - f0) / max(f1 - f0, 1e-6)
            # Smooth Hermite ease (3t^2 - 2t^3)
            s = t * t * (3.0 - 2.0 * t)
            loc = tuple(l0[k] + (l1[k] - l0[k]) * s for k in range(3))
            eul = tuple(e0[k] + (e1[k] - e0[k]) * s for k in range(3))
            return loc, eul
    return (0.0, 0.0, 0.0), (0.0, 0.0, 0.0)


def build_animation_specs():
    """
    Define the 3 required 60-fps animations:
      1. draw_equip  (0.65 s = 40 frames, 0..39): brisk shoulder-hoist pull-out + weight settle
      2. aim_hold    (1.00 s = 61 frames, 0..60): seamless shoulder-aim breathing sway loop
      3. fire_recoil (0.85 s = 52 frames, 0..51): trigger squeeze -> violent recoil kick + muzzle rise
                                                  + warhead launches forward at high speed -> settle
    """
    # 1. draw_equip (frames 0..39, 0.65s)
    draw_launcher_kfs = [
        (0,  (0.160, -0.175, -0.330), (-50.0, 26.0, -36.0)),
        (8,  (0.115, -0.095, -0.190), (-30.0, 18.0, -22.0)),
        (17, (0.042, -0.025, -0.045), (-9.0,  8.0,  -6.0)),
        (26, (-0.012, 0.026,  0.024), (4.8,  -2.4,   1.8)),  # kinetic shoulder hoist overshoot
        (33, (0.004, -0.008, -0.011), (-1.6,  0.8,  -0.5)),  # heavy steel weight settle
        (39, (0.0,    0.0,    0.0),   (0.0,   0.0,   0.0)),
    ]

    def sample_draw(f):
        loc, eul = eval_catmull_or_smooth_keyframes(draw_launcher_kfs, f)
        return {
            "launcher_body": (loc, eul),
            "warhead_rocket": ((0.0, 0.0, 0.0), (0.0, 0.0, 0.0)),
            "trigger": ((0.0, 0.0, 0.0), (0.0, 0.0, 0.0)),
        }

    # 2. aim_hold (frames 0..60, 1.00s seamless periodic loop)
    def sample_aim(f):
        phase = 2.0 * math.pi * (f / 60.0)
        dx = 0.0032 * math.sin(phase)
        dy = 0.0018 * math.cos(phase)
        dz = 0.0046 * math.sin(phase - 0.4) + 0.0010 * math.sin(2.0 * phase)
        pitch = 0.68 * math.sin(phase - 0.3)
        roll = 0.36 * math.cos(phase)
        yaw = 0.48 * math.sin(phase + 0.5)
        return {
            "launcher_body": ((dx, dy, dz), (pitch, roll, yaw)),
            "warhead_rocket": ((0.0, 0.0, 0.0), (0.0, 0.0, 0.0)),
            "trigger": ((0.0, 0.0, 0.0), (0.0, 0.0, 0.0)),
        }

    # 3. fire_recoil (frames 0..51, 0.85s)
    fire_launcher_kfs = [
        (0,  (0.0,    0.0,    0.0),   (0.0,   0.0,  0.0)),
        (4,  (0.0,   -0.004, -0.002), (-0.4,  0.0,  0.0)),   # trigger break / ignition!
        (6,  (0.006, -0.088,  0.022), (9.5,  -2.6,  1.2)),   # explosive initial kick
        (9,  (0.011, -0.145,  0.038), (15.5, -4.2,  2.2)),   # peak shoulder recoil + muzzle rise!
        (15, (0.005, -0.092,  0.020), (10.2, -2.5,  1.4)),   # high recovery
        (24, (-0.004, 0.016, -0.014), (-3.6,  1.1, -0.6)),   # heavy downward rebound dip
        (36, (0.002, -0.006,  0.005), (1.1,  -0.3,  0.2)),   # damped settle
        (51, (0.0,    0.0,    0.0),   (0.0,   0.0,  0.0)),   # neutral aim restored
    ]
    fire_trigger_kfs = [
        (0,  (0.0, 0.0, 0.0), (0.0,   0.0, 0.0)),
        (4,  (0.0, 0.0, 0.0), (-26.0, 0.0, 0.0)),  # finger squeezes trigger back!
        (10, (0.0, 0.0, 0.0), (-26.0, 0.0, 0.0)),
        (19, (0.0, 0.0, 0.0), (0.0,   0.0, 0.0)),  # trigger resets
        (51, (0.0, 0.0, 0.0), (0.0,   0.0, 0.0)),
    ]

    def sample_fire(f):
        l_loc, l_eul = eval_catmull_or_smooth_keyframes(fire_launcher_kfs, f)
        t_loc, t_eul = eval_catmull_or_smooth_keyframes(fire_trigger_kfs, f)
        # Warhead stays seated until f=4 ignition, then rockets forward along +Y with booster acceleration + spin!
        if f <= 4:
            w_loc = (0.0, 0.0, 0.0)
            w_eul = (0.0, 0.0, 0.0)
        else:
            dt = (f - 4) / float(FPS)  # seconds after ignition
            # Realistic PG-7V booster + sustainer acceleration curve (exits tube in ~0.05s, blasts to ~38m by 0.85s)
            dist_y = 6.5 * dt + 56.0 * (dt ** 2)
            spin_deg = 720.0 * dt  # aerodynamic fin stabilization spin
            w_loc = (0.0, dist_y, 0.0)
            w_eul = (0.0, spin_deg, 0.0)
        return {
            "launcher_body": (l_loc, l_eul),
            "warhead_rocket": (w_loc, w_eul),
            "trigger": (t_loc, t_eul),
        }

    return [
        {
            "name": "draw_equip",
            "frame_start": 0,
            "frame_end": 39,
            "duration_s": round(39 / FPS, 4),
            "loop": False,
            "key_frames": [0, 8, 17, 26, 33, 39],
            "sampler": sample_draw,
            "events": [
                {"frame": 0, "time_s": 0.0, "event": "equip_start"},
                {"frame": 26, "time_s": round(26 / FPS, 4), "event": "shoulder_lock"},
                {"frame": 39, "time_s": round(39 / FPS, 4), "event": "equip_ready"},
            ],
        },
        {
            "name": "aim_hold",
            "frame_start": 0,
            "frame_end": 60,
            "duration_s": round(60 / FPS, 4),
            "loop": True,
            "key_frames": list(range(0, 61, 5)),
            "sampler": sample_aim,
            "events": [],
        },
        {
            "name": "fire_recoil",
            "frame_start": 0,
            "frame_end": 51,
            "duration_s": round(51 / FPS, 4),
            "loop": False,
            "key_frames": [0, 4, 6, 9, 12, 15, 19, 24, 30, 36, 44, 51],
            "sampler": sample_fire,
            "events": [
                {"frame": 4, "time_s": round(4 / FPS, 4), "event": "fire_ignition", "sockets": ["muzzle_fx", "backblast_fx"]},
                {"frame": 5, "time_s": round(5 / FPS, 4), "event": "warhead_detach", "bone": "warhead_rocket"},
                {"frame": 9, "time_s": round(9 / FPS, 4), "event": "recoil_peak"},
                {"frame": 51, "time_s": round(51 / FPS, 4), "event": "recoil_recover"},
            ],
        },
    ]


def blender_vec_to_gltf(v):
    """Blender (X, Y, Z) Z-up -> glTF (X, Z, -Y) Y-up."""
    return [round(v[0], 6), round(v[2], 6), round(-v[1], 6)]


def blender_quat_to_gltf_xyzw(q):
    """Convert Blender Quaternion(w, x, y, z) in Z-up to glTF [x, y, z, w] in Y-up."""
    # Axis basis change R_z2y maps (x, y, z) -> (x, z, -y): rotate -90 deg around X
    m_z2y = Matrix.Rotation(-math.pi / 2.0, 3, "X")
    m_gl = m_z2y @ q.to_matrix() @ m_z2y.transposed()
    qg = m_gl.to_quaternion()
    return [round(qg.x, 6), round(qg.y, 6), round(qg.z, 6), round(qg.w, 6)]


def create_animations_and_export_json(arm_obj):
    bpy.context.view_layer.objects.active = arm_obj
    bpy.ops.object.mode_set(mode="POSE")
    for pb in arm_obj.pose.bones:
        pb.rotation_mode = "QUATERNION"

    arm_obj.animation_data_create()
    specs = build_animation_specs()

    # Prepare rpg7_anims.json payload
    bones_meta = []
    for name, parent, head, tail in BONE_DEFS:
        bones_meta.append({
            "name": name,
            "parent": parent,
            "head_blender_m": [round(c, 5) for c in head],
            "tail_blender_m": [round(c, 5) for c in tail],
            "head_gltf_m": blender_vec_to_gltf(head),
            "tail_gltf_m": blender_vec_to_gltf(tail),
        })

    json_payload = {
        "asset": "AOT3_RPG7V_Bazooka",
        "fps": FPS,
        "coordinate_systems": {
            "blender": "right-handed, Z-up, +Y forward (muzzle), -X left (PGO-7V scope), origin at front pistol grip",
            "gltf": "right-handed, Y-up, -Z forward (muzzle), -X left (PGO-7V scope), origin at front pistol grip",
        },
        "bones": bones_meta,
        "animations": {},
    }

    actions = []
    for spec in specs:
        name = spec["name"]
        act = bpy.data.actions.new(name)
        act.use_fake_user = True
        arm_obj.animation_data.action = act

        # Reset all pose bones before keying
        for pb in arm_obj.pose.bones:
            pb.location = (0.0, 0.0, 0.0)
            pb.rotation_quaternion = (1.0, 0.0, 0.0, 0.0)
            pb.scale = (1.0, 1.0, 1.0)

        f0, f1 = spec["frame_start"], spec["frame_end"]
        sampler = spec["sampler"]
        animated_bones = ["launcher_body", "warhead_rocket", "trigger"]

        # Dense 60fps per-frame curve recording + exact Blender keyframes
        dense_frames = {bn: [] for bn in animated_bones}
        for f in range(f0, f1 + 1):
            pose_map = sampler(f)
            for bn in animated_bones:
                loc_w, eul_w = pose_map[bn]
                loc_local, q_local = set_pose_world_delta(arm_obj, bn, loc_w, eul_w)
                q_w = Euler([math.radians(a) for a in eul_w], "XYZ").to_quaternion()
                dense_frames[bn].append({
                    "frame": f,
                    "time_s": round(f / float(FPS), 5),
                    "pos_blender": [round(c, 6) for c in loc_w],
                    "euler_deg_blender": [round(c, 4) for c in eul_w],
                    "quat_xyzw_blender": [round(q_w.x, 6), round(q_w.y, 6), round(q_w.z, 6), round(q_w.w, 6)],
                    "pos_gltf": blender_vec_to_gltf(loc_w),
                    "quat_xyzw_gltf": blender_quat_to_gltf_xyzw(q_w),
                    "bone_local_pos": [round(c, 6) for c in loc_local],
                    "bone_local_quat_xyzw": [round(q_local.x, 6), round(q_local.y, 6), round(q_local.z, 6), round(q_local.w, 6)],
                })
                # Insert dense keyframes for butter-smooth exact glTF/FBX playback
                if f in spec["key_frames"] or (name == "fire_recoil" and f >= 4 and f % 2 == 0) or f == f1:
                    pb = arm_obj.pose.bones[bn]
                    pb.keyframe_insert(data_path="location", frame=f)
                    pb.keyframe_insert(data_path="rotation_quaternion", frame=f)

        # Ensure smooth Bezier interpolation on all fcurves
        for fc in get_action_fcurves(act):
            for kp in fc.keyframe_points:
                kp.interpolation = "BEZIER"
                kp.handle_left_type = "AUTO_CLAMPED"
                kp.handle_right_type = "AUTO_CLAMPED"

        # Push onto NLA track so glTF & FBX export all 3 animations cleanly!
        tr = arm_obj.animation_data.nla_tracks.new()
        tr.name = name
        strip = tr.strips.new(name, f0, act)
        if hasattr(strip, "action_slot") and hasattr(act, "slots") and act.slots:
            strip.action_slot = act.slots[0]
        tr.mute = True  # mute NLA by default so rest pose shows cleanly until activated

        actions.append(act)
        json_payload["animations"][name] = {
            "fps": FPS,
            "frame_start": f0,
            "frame_end": f1,
            "frame_count": f1 - f0 + 1,
            "duration_s": spec["duration_s"],
            "loop": spec["loop"],
            "events": spec["events"],
            "tracks": dense_frames,
        }

    # Clear active action & restore clean neutral rest pose
    arm_obj.animation_data.action = None
    for pb in arm_obj.pose.bones:
        pb.location = (0.0, 0.0, 0.0)
        pb.rotation_quaternion = (1.0, 0.0, 0.0, 0.0)
        pb.scale = (1.0, 1.0, 1.0)
    bpy.ops.object.mode_set(mode="OBJECT")

    anim_json_path = ASSETS_DIR / "rpg7_anims.json"
    with open(anim_json_path, "w", encoding="utf-8") as fp:
        json.dump(json_payload, fp, indent=2, ensure_ascii=False)
    print(f"[OK] Saved animation curves JSON: {anim_json_path}")
    return actions


# ==============================================================================
# 6. EXPORT .blend / .glb / .fbx / .obj
# ==============================================================================
def export_assets(arm_obj, mesh_obj):
    # Pack textures into .blend so the file is completely self-contained
    try:
        bpy.ops.file.pack_all()
    except Exception as ex:
        print(f"[WARN] pack_all skipped: {ex}")

    # 1. Save .blend
    blend_path = ASSETS_DIR / "rpg7_bazooka.blend"
    bpy.ops.wm.save_as_mainfile(filepath=str(blend_path))
    print(f"[OK] Saved Blender scene: {blend_path}")

    # Select only rig + mesh for clean exports (before adding studio lights/cameras!)
    bpy.ops.object.select_all(action="DESELECT")
    arm_obj.select_set(True)
    mesh_obj.select_set(True)
    bpy.context.view_layer.objects.active = arm_obj

    # Unmute NLA tracks during glTF/FBX export so all 3 named animations export cleanly
    for tr in arm_obj.animation_data.nla_tracks:
        tr.mute = False

    # 2. Export .glb (glTF 2.0 binary with embedded textures, armature & all 3 actions)
    glb_path = ASSETS_DIR / "rpg7_bazooka.glb"
    bpy.ops.export_scene.gltf(
        filepath=str(glb_path),
        export_format="GLB",
        use_selection=True,
        export_yup=True,
        export_texcoords=True,
        export_normals=True,
        export_tangents=True,
        export_materials="EXPORT",
        export_animations=True,
        export_animation_mode="ACTIONS",
        export_anim_slide_to_zero=True,
        export_bake_animation=True,
        export_rest_position_armature=True,
    )
    print(f"[OK] Exported glTF binary: {glb_path}")

    # 3. Export .fbx (rigged with all 3 actions)
    fbx_path = ASSETS_DIR / "rpg7_bazooka.fbx"
    bpy.ops.export_scene.fbx(
        filepath=str(fbx_path),
        use_selection=True,
        object_types={"ARMATURE", "MESH"},
        add_leaf_bones=False,
        bake_anim=True,
        bake_anim_use_all_actions=True,
        bake_anim_use_nla_strips=False,
        path_mode="COPY",
        embed_textures=True,
    )
    print(f"[OK] Exported FBX: {fbx_path}")

    # Mute NLA again for clean static OBJ export & rest-pose hero renders
    for tr in arm_obj.animation_data.nla_tracks:
        tr.mute = True
    arm_obj.animation_data.action = None

    # 4. Export .obj + .mtl (mesh only, clean UVs + normals)
    bpy.ops.object.select_all(action="DESELECT")
    mesh_obj.select_set(True)
    bpy.context.view_layer.objects.active = mesh_obj
    obj_path = ASSETS_DIR / "rpg7_bazooka.obj"
    if hasattr(bpy.ops.wm, "obj_export"):
        bpy.ops.wm.obj_export(
            filepath=str(obj_path),
            export_selected_objects=True,
            export_uv=True,
            export_normals=True,
            export_materials=True,
            export_pbr_extensions=True,
            export_triangulated_mesh=False,
        )
    else:
        bpy.ops.export_scene.obj(
            filepath=str(obj_path),
            use_selection=True,
            use_uvs=True,
            use_normals=True,
            use_materials=True,
        )
    print(f"[OK] Exported OBJ/MTL: {obj_path}")


# ==============================================================================
# 7. STUDIO CYCLES GPU RENDERING (4-ANGLE SHOWCASE)
# ==============================================================================
def setup_studio_and_render(arm_obj, actions):
    RENDERS_DIR.mkdir(parents=True, exist_ok=True)
    scene = bpy.context.scene
    scene.render.engine = "CYCLES"

    # Prefer RTX GPU (OPTIX -> CUDA -> CPU fallback)
    try:
        prefs = bpy.context.preferences.addons["cycles"].preferences
        for compute_type in ("OPTIX", "CUDA"):
            try:
                prefs.compute_device_type = compute_type
                prefs.get_devices()
                gpu_found = False
                for d in prefs.devices:
                    if d.type == compute_type:
                        d.use = True
                        gpu_found = True
                    else:
                        d.use = False
                if gpu_found:
                    scene.cycles.device = "GPU"
                    print(f"[OK] Cycles using GPU backend: {compute_type}")
                    break
            except Exception:
                continue
    except Exception as ex:
        print(f"[INFO] Cycles CPU fallback: {ex}")

    scene.cycles.samples = 64
    scene.cycles.use_denoising = True
    scene.render.resolution_x = 1280
    scene.render.resolution_y = 720
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = "PNG"
    scene.view_settings.view_transform = "AgX" if "AgX" in [i.identifier for i in scene.view_settings.bl_rna.properties["view_transform"].enum_items] else "Filmic"
    try:
        scene.view_settings.look = "AgX - Medium High Contrast"
    except Exception:
        pass
    scene.view_settings.exposure = 0.35

    # Rich dark graphite studio world with subtle cool ambient reflections (for metallic gunmetal highlights!)
    world = bpy.data.worlds.new("StudioWorld")
    scene.world = world
    if bpy.app.version < (5, 0, 0) and hasattr(world, "use_nodes"):
        world.use_nodes = True
    wn = world.node_tree.nodes
    wl = world.node_tree.links
    wn.clear()
    w_out = wn.new("ShaderNodeOutputWorld")
    bg = wn.new("ShaderNodeBackground")
    bg.inputs["Color"].default_value = (0.032, 0.038, 0.048, 1.0)
    bg.inputs["Strength"].default_value = 0.70
    wl.new(bg.outputs["Background"], w_out.inputs["Surface"])

    # Dark slate studio floor with subtle matte sheen (zero distracting harsh white floor!)
    bm = bmesh.new()
    bmesh.ops.create_grid(bm, x_segments=2, y_segments=2, size=18.0, matrix=Matrix.Translation((0.0, 0.05, -0.15)))
    fl_mesh = bpy.data.meshes.new("StudioFloor")
    bm.to_mesh(fl_mesh)
    bm.free()
    fl_obj = bpy.data.objects.new("StudioFloor", fl_mesh)
    scene.collection.objects.link(fl_obj)
    fl_mat = bpy.data.materials.new("StudioFloorMat")
    if bpy.app.version < (5, 0, 0) and hasattr(fl_mat, "use_nodes"):
        fl_mat.use_nodes = True
    f_bsdf = fl_mat.node_tree.nodes.get("Principled BSDF")
    f_bsdf.inputs["Base Color"].default_value = (0.012, 0.014, 0.018, 1.0)
    f_bsdf.inputs["Roughness"].default_value = 0.78
    f_bsdf.inputs["Metallic"].default_value = 0.02
    fl_obj.data.materials.append(fl_mat)

    # 4-Light AAA Weapon Showcase Studio Rig (warm key, cool cyan-slate fill, crisp overhead specular strip, bright rim)
    def add_area_light(name, loc, target, energy, color, size_x, size_y):
        ld = bpy.data.lights.new(name, type="AREA")
        ld.energy = energy
        ld.color = color
        ld.shape = "RECTANGLE"
        ld.size = size_x
        ld.size_y = size_y
        lo = bpy.data.objects.new(name, ld)
        scene.collection.objects.link(lo)
        lo.location = Vector(loc)
        direction = Vector(target) - Vector(loc)
        lo.rotation_euler = direction.to_track_quat("-Z", "Y").to_euler()
        return lo

    center_aim = Vector((0.0, 0.06, 0.085))
    add_area_light("KeyLight",     (-1.45,  1.05, 1.15), center_aim, 280.0, (1.00, 0.94, 0.85), 1.6, 0.9)
    add_area_light("OverheadStrip",( 0.00,  0.10, 1.55), center_aim, 190.0, (0.94, 0.97, 1.00), 0.35, 2.2)
    add_area_light("FillLight",    ( 1.65,  0.50, 0.72), center_aim, 145.0, (0.76, 0.86, 1.00), 1.8, 1.0)
    add_area_light("RimLight",     ( 0.35, -1.65, 1.10), center_aim, 230.0, (1.00, 0.92, 0.80), 1.8, 0.55)
    add_area_light("LeftFillLow",  (-1.60, -0.35, 0.28), center_aim, 105.0, (0.96, 0.93, 0.88), 1.4, 0.45)

    # Studio Camera
    cam_data = bpy.data.cameras.new("StudioCam")
    cam_obj = bpy.data.objects.new("StudioCam", cam_data)
    scene.collection.objects.link(cam_obj)
    scene.camera = cam_obj

    def aim_camera(loc, target, lens=50.0):
        cam_data.lens = lens
        cam_obj.location = Vector(loc)
        direction = Vector(target) - Vector(loc)
        cam_obj.rotation_euler = direction.to_track_quat("-Z", "Y").to_euler()

    # Shot 1: Hero 3/4 Front-Left — ENTIRE 1.375m RPG-7V framed cleanly from Venturi rim to fuse tip!
    aim_camera((-1.28, 1.15, 0.44), (-0.01, 0.10, 0.075), lens=42.0)
    scene.render.filepath = str(RENDERS_DIR / "shot_1_hero_34.png")
    bpy.ops.render.render(write_still=True)

    # Shot 2: Full Left Side Profile — entire 1.375m silhouette + crisp stencils framed with margin!
    aim_camera((-2.15, 0.06, 0.11), (0.0, 0.06, 0.070), lens=50.0)
    scene.render.filepath = str(RENDERS_DIR / "shot_2_side_profile.png")
    bpy.ops.render.render(write_still=True)

    # Shot 3: Right 3/4 Rear-Side — hollow Venturi cone, right stencils, grips, sights, warhead tip!
    aim_camera((1.24, -1.04, 0.44), (0.0, 0.04, 0.075), lens=44.0)
    scene.render.filepath = str(RENDERS_DIR / "shot_3_right_venturi.png")
    bpy.ops.render.render(write_still=True)

    # Shot 4: Action Pose! fire_recoil at Frame 6 (muzzle recoil kick + trigger pulled + PG-7V blasting clear!)
    fire_act = next(a for a in actions if a.name == "fire_recoil")
    arm_obj.animation_data.action = fire_act
    if hasattr(arm_obj.animation_data, "action_slot") and hasattr(fire_act, "slots") and fire_act.slots:
        arm_obj.animation_data.action_slot = fire_act.slots[0]
    scene.frame_set(6)
    bpy.context.view_layer.update()
    aim_camera((-1.62, 0.88, 0.44), (0.0, 0.24, 0.105), lens=42.0)
    scene.render.filepath = str(RENDERS_DIR / "shot_4_fire_recoil.png")
    bpy.ops.render.render(write_still=True)

    # Reset back to neutral rest pose
    arm_obj.animation_data.action = None
    scene.frame_set(0)
    print(f"[OK] Rendered 4 Cycles studio views into {RENDERS_DIR}")


def report_mesh_stats(mesh_obj):
    mesh = mesh_obj.data
    mesh.calc_loop_triangles()
    n_verts = len(mesh.vertices)
    n_faces = len(mesh.polygons)
    n_tris = len(mesh.loop_triangles)
    n_uvs = len(mesh.uv_layers[0].data) if mesh.uv_layers else 0
    bbox = [mesh_obj.matrix_world @ Vector(c) for c in mesh_obj.bound_box]
    xs = [p.x for p in bbox]
    ys = [p.y for p in bbox]
    zs = [p.z for p in bbox]
    stats = {
        "vertices": n_verts,
        "polygons": n_faces,
        "triangles": n_tris,
        "uv_loops": n_uvs,
        "dimensions_m": {
            "width_x": round(max(xs) - min(xs), 4),
            "length_y": round(max(ys) - min(ys), 4),
            "height_z": round(max(zs) - min(zs), 4),
        },
        "bounds_y_m": [round(min(ys), 4), round(max(ys), 4)],
    }
    print("=== MESH STATS ===")
    print(json.dumps(stats, indent=2))
    with open(ASSETS_DIR / "rpg7_mesh_stats.json", "w", encoding="utf-8") as fp:
        json.dump(stats, fp, indent=2)
    return stats


def main():
    clear_scene()
    mat = create_pbr_material()
    body_obj = build_launcher_body(mat)
    warhead_obj = build_warhead_rocket(mat)
    trigger_obj = build_trigger_blade(mat)

    arm_obj, merged_obj = build_rig_and_skin(body_obj, warhead_obj, trigger_obj)
    report_mesh_stats(merged_obj)
    actions = create_animations_and_export_json(arm_obj)
    export_assets(arm_obj, merged_obj)
    setup_studio_and_render(arm_obj, actions)


if __name__ == "__main__":
    main()
