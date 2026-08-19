#!/usr/bin/env python3
"""Convert the player SVG startup animation into a C asset the firmware draws.

WHAT IT PRODUCES, AND WHY IT IS SHAPED THIS WAY
-----------------------------------------------
Two 8-bit COVERAGE masks, both rendered at FINAL PANEL RESOLUTION and both
4x supersampled, emitted as sparse point lists:

  * "record" - the static disc: black body, white label ring, black centre.
  * "note"   - the six arcs, exported ONCE PER ROTATION STEP.

Three decisions here are load-bearing, and each replaced something that was
visibly wrong on the panel.

1. RENDERED AT FINAL SIZE, NOT MAGNIFIED ON DEVICE. An earlier version
   rasterised a 240 px mask and the firmware scaled it 2x while drawing. That
   is what made the animation look jagged: nearest-neighbour magnification of
   an already-quantised mask throws away the antialiasing the rasteriser
   produced, and no amount of care in the draw loop can put it back. The SVG's
   own disc is only 275 px on a 480 px canvas, so the canvas is scaled up here
   (CANVAS_D) until the disc fills the panel, and the firmware blits 1:1.

2. THE ROTATION IS BAKED, ONE MASK PER STEP. The arcs used to be rotated on
   device with an integer sin/cos table, one destination pixel per source
   pixel. That is a point-sampled rotation - it has no antialiasing at all, and
   it is where the "funky edges" came from. Baking N steps offline means each
   one is rasterised from the original bezier paths at 4x supersample, so the
   edges are correct by construction. It costs memory instead of quality, and
   memory is what this board has spare (PSRAM measured 4.6 MB free).

3. COVERAGE, NOT COLOUR. Every fill in the source is pure white or pure black,
   so a colour channel would store nothing an alpha channel does not. The ink
   /paper distinction is one bit per point.

PACKING
-------
    (ink << 31) | (y << 20) | (x << 8) | alpha

Bit 31, NOT bit 19: the x field is read as (v >> 8) & 0xFFF, twelve bits
spanning 8..19, so a flag at 19 lands inside the coordinate. That bug offset
every ink pixel by 2048, put the whole disc off-mask, and showed on the panel
as a green field with one stray arc.

A fully-opaque contiguous run is emitted as a SPAN (alpha == 0, with the run's
end column in the following word) because the disc is a filled shape and would
otherwise be ~13,000 individual blend calls per frame for what is a memset.

USAGE
    python tools/svg_to_c.py "<player music.svg>" <out.c> <out.h>
"""

import re
import sys
import math

from PIL import Image, ImageChops, ImageDraw

# Final size of the static disc mask: the panel itself.
MASK_D = 480

# The SVG draws its disc at 275/480 of the canvas. Scale the canvas up so the
# disc lands at DISC_TARGET px on the real panel, and the firmware never has to
# magnify - which is what preserves the rasteriser's antialiasing.
DISC_AT_480 = 275.0
DISC_TARGET = 390.0
CANVAS_SCALE = DISC_TARGET / DISC_AT_480

# Rotation steps for the arcs. 36 is 10 degrees apart; the arcs turn once per
# second, so at ~30 FPS the panel shows about every step and the motion reads as
# continuous. Raising it costs 50 KB each and buys nothing the eye resolves.
SPIN_STEPS = 36

SS = 4              # supersample; done once, offline, so quality is free
ALPHA_FLOOR = 8     # below this a point is invisible once blended


TOKEN = re.compile(r"([MmCcLlZzHhVv])|(-?\d*\.?\d+(?:[eE][-+]?\d+)?)")


def parse_path(d):
    """Flatten one path's 'd' attribute to a list of closed polygons."""
    toks = []
    for m in TOKEN.finditer(d):
        toks.append(m.group(1) if m.group(1) else float(m.group(2)))

    polys, cur = [], []
    x = y = 0.0
    sx = sy = 0.0
    i = 0
    cmd = None
    while i < len(toks):
        t = toks[i]
        if isinstance(t, str):
            cmd = t
            i += 1
            if cmd in "Zz":
                if len(cur) >= 3:
                    polys.append(cur)
                cur = []
                x, y = sx, sy
            continue

        if cmd in "Mm":
            nx, ny = toks[i], toks[i + 1]
            i += 2
            if cmd == "m":
                nx, ny = x + nx, y + ny
            if len(cur) >= 3:
                polys.append(cur)
            cur = [(nx, ny)]
            x, y = nx, ny
            sx, sy = nx, ny
            cmd = "L" if cmd == "M" else "l"
        elif cmd in "Ll":
            nx, ny = toks[i], toks[i + 1]
            i += 2
            if cmd == "l":
                nx, ny = x + nx, y + ny
            cur.append((nx, ny))
            x, y = nx, ny
        elif cmd in "Cc":
            x1, y1, x2, y2, nx, ny = toks[i:i + 6]
            i += 6
            if cmd == "c":
                x1, y1 = x + x1, y + y1
                x2, y2 = x + x2, y + y2
                nx, ny = x + nx, y + ny
            for s in range(1, 17):
                u = s / 16.0
                v = 1.0 - u
                px = (v * v * v * x + 3 * v * v * u * x1
                      + 3 * v * u * u * x2 + u * u * u * nx)
                py = (v * v * v * y + 3 * v * v * u * y1
                      + 3 * v * u * u * y2 + u * u * u * ny)
                cur.append((px, py))
            x, y = nx, ny
        else:
            i += 1

    if len(cur) >= 3:
        polys.append(cur)
    return polys


def parse_matrix(s):
    m = re.search(r"matrix\(([^)]*)\)", s or "")
    if m:
        return tuple(float(t) for t in m.group(1).replace(" ", "").split(","))
    m = re.search(r"translate\(([^)]*)\)", s or "")
    if m:
        v = [float(t) for t in m.group(1).replace(" ", "").split(",")]
        if len(v) == 1:
            v.append(0.0)
        return (1, 0, 0, 1, v[0], v[1])
    m = re.search(r"scale\(([^)]*)\)", s or "")
    if m:
        v = [float(t) for t in m.group(1).replace(" ", "").split(",")]
        if len(v) == 1:
            v.append(v[0])
        return (v[0], 0, 0, v[1], 0, 0)
    return (1, 0, 0, 1, 0, 0)


def mat_mul(a, b):
    a0, a1, a2, a3, a4, a5 = a
    b0, b1, b2, b3, b4, b5 = b
    return (a0 * b0 + a2 * b1,
            a1 * b0 + a3 * b1,
            a0 * b2 + a2 * b3,
            a1 * b2 + a3 * b3,
            a0 * b4 + a2 * b5 + a4,
            a1 * b4 + a3 * b5 + a5)


def apply(m, x, y):
    return (m[0] * x + m[2] * y + m[4], m[1] * x + m[3] * y + m[5])


GROUP = re.compile(r"<g\b([^>]*)>|</g>|<path\b([^>]*)/>", re.S)
ATTR = re.compile(r'(\w[\w:-]*)\s*=\s*"([^"]*)"')


def walk(svg):
    """Yield (transform, fill, path_d) for every path, outermost first."""
    stack = [(1, 0, 0, 1, 0, 0)]
    for m in GROUP.finditer(svg):
        if m.group(0).startswith("</g"):
            if len(stack) > 1:
                stack.pop()
            continue
        if m.group(0).startswith("<g"):
            attrs = dict(ATTR.findall(m.group(1) or ""))
            stack.append(mat_mul(stack[-1],
                                 parse_matrix(attrs.get("transform"))))
            continue
        attrs = dict(ATTR.findall(m.group(2) or ""))
        yield stack[-1], attrs.get("fill", "#000000"), attrs.get("d", "")


def render(svg, want_spin, out_d, rotate_deg=0.0):
    """Rasterise one half of the artwork into (ink, paper) coverage masks.

    `rotate_deg` turns the artwork about the canvas centre before rasterising,
    which is how the spin frames are baked: each is a fresh rasterisation from
    the original curves rather than a resampling of a finished bitmap, so every
    step is as clean as the first.
    """
    big = out_d * SS
    ink = Image.new("L", (big, big), 0)
    paper = Image.new("L", (big, big), 0)

    spin_start = svg.find("<animateTransform")
    if spin_start < 0:
        spin_start = len(svg)

    ca = math.cos(math.radians(rotate_deg))
    sa = math.sin(math.radians(rotate_deg))

    for mat, fill, d in walk(svg):
        if not d:
            continue
        at = svg.find(d[:40])
        if (at >= spin_start) != want_spin:
            continue

        white = fill.lower() in ("#ffffff", "#fff", "white")

        for poly in parse_path(d):
            pts = [apply(mat, px, py) for (px, py) in poly]
            mapped = []
            for (px, py) in pts:
                # comp (500x500) -> panel, scaled so the disc fills it
                cx = (px - 250.0) * (out_d / 500.0) * CANVAS_SCALE
                cy = (py - 250.0) * (out_d / 500.0) * CANVAS_SCALE
                rx = cx * ca - cy * sa
                ry = cx * sa + cy * ca
                mapped.append(((rx + out_d / 2.0) * SS,
                               (ry + out_d / 2.0) * SS))
            if len(mapped) < 3:
                continue

            # Even-odd within a group, so an outer/inner path pair leaves a
            # ring rather than two solid discs. Pillow has no even-odd polygon
            # fill, so each path is XOR-ed in, which is the same thing for the
            # non-self-intersecting shapes this file contains.
            scratch = Image.new("L", (big, big), 0)
            ImageDraw.Draw(scratch).polygon(mapped, fill=255)
            target = paper if white else ink
            merged = ImageChops.logical_xor(
                target.point(lambda v: 255 if v else 0).convert("1"),
                scratch.point(lambda v: 255 if v else 0).convert("1"),
            ).convert("L")
            if white:
                paper = merged
            else:
                ink = merged

    # The downsample IS the antialiasing: 16 subpixels average into each
    # output pixel, giving 0..255 coverage on every curve.
    return (ink.resize((out_d, out_d), Image.LANCZOS),
            paper.resize((out_d, out_d), Image.LANCZOS))


def pack_rows(ink, paper, w, h):
    """Sparse point list with run-length spans, sorted by row."""
    ip = list(ink.getdata()) if ink is not None else None
    pp = list(paper.getdata())

    rows = [[] for _ in range(h)]
    for y in range(h):
        x = 0
        while x < w:
            i = y * w + x
            a_pap = pp[i]
            a_ink = ip[i] if ip is not None else 0
            # Paper wins where both cover: the rings sit ON the disc.
            if a_pap >= ALPHA_FLOOR:
                rows[y].append((y << 20) | (x << 8) | a_pap)
                x += 1
                continue
            if a_ink < ALPHA_FLOOR:
                x += 1
                continue
            if a_ink >= 250:
                x1 = x
                while x1 + 1 < w:
                    j = y * w + x1 + 1
                    if pp[j] >= ALPHA_FLOOR or ip[j] < 250:
                        break
                    x1 += 1
                if x1 - x >= 3:
                    rows[y].append((1 << 31) | (y << 20) | (x << 8) | 0x00)
                    rows[y].append(x1 & 0xFFF)
                    x = x1 + 1
                    continue
            rows[y].append((1 << 31) | (y << 20) | (x << 8) | a_ink)
            x += 1

    entries, index = [], []
    for y in range(h):
        index.append(len(entries))
        entries.extend(rows[y])
    index.append(len(entries))
    return entries, index


def emit_array(name, entries, index, out):
    out.append("const uint32_t %s[%d] = {" % (name, len(entries)))
    for i in range(0, len(entries), 10):
        out.append("    " + ",".join("0x%08X" % v for v in entries[i:i + 10]) + ",")
    out.append("};")
    out.append("const uint32_t %s_len = %d;" % (name, len(entries)))
    out.append("")
    out.append("const uint16_t %s_rows[%d] = {" % (name, len(index)))
    for i in range(0, len(index), 16):
        out.append("    " + ",".join(str(v) for v in index[i:i + 16]) + ",")
    out.append("};")
    out.append("")


def main():
    src, out_c, out_h = sys.argv[1], sys.argv[2], sys.argv[3]
    svg = open(src, encoding="utf-8").read()

    body = [
        "/* GENERATED by tools/svg_to_c.py - do not edit.",
        " *",
        " * Startup animation, rendered at FINAL PANEL RESOLUTION and 4x",
        " * supersampled, so the firmware blits 1:1 and never magnifies. The",
        " * arcs' rotation is baked one mask per step for the same reason:",
        " * an on-device point-sampled rotate has no antialiasing at all.",
        " */",
        '#include "Vinyl_Lottie.h"',
        "",
    ]

    ink, paper = render(svg, False, MASK_D)
    e, idx = pack_rows(ink, paper, MASK_D, MASK_D)
    emit_array("vinyl_lottie_record", e, idx, body)
    n_rec = len(e)

    # One baked mask per rotation step.
    frame_lens = []
    for f in range(SPIN_STEPS):
        deg = 360.0 * f / SPIN_STEPS
        si, sp = render(svg, True, MASK_D, deg)
        e, idx = pack_rows(None, sp, MASK_D, MASK_D)
        emit_array("vinyl_lottie_spin%02d" % f, e, idx, body)
        frame_lens.append(len(e))
        print("  spin %2d/%d: %5d pts" % (f + 1, SPIN_STEPS, len(e)))

    body.append("const uint32_t *const vinyl_lottie_spin[%d] = {" % SPIN_STEPS)
    for f in range(SPIN_STEPS):
        body.append("    vinyl_lottie_spin%02d," % f)
    body.append("};")
    body.append("const uint16_t *const vinyl_lottie_spin_rows[%d] = {" % SPIN_STEPS)
    for f in range(SPIN_STEPS):
        body.append("    vinyl_lottie_spin%02d_rows," % f)
    body.append("};")
    body.append("const uint32_t vinyl_lottie_spin_len[%d] = {" % SPIN_STEPS)
    for f in range(0, SPIN_STEPS, 8):
        body.append("    " + ",".join(str(v) for v in frame_lens[f:f + 8]) + ",")
    body.append("};")
    body.append("")

    open(out_c, "w", encoding="utf-8").write("\n".join(body) + "\n")

    hdr = [
        "#pragma once",
        "#include <stdint.h>",
        "",
        "/* Masks are FINAL PANEL SIZE - the firmware blits them 1:1. */",
        "#define VINYL_LOTTIE_D %d" % MASK_D,
        "#define VINYL_LOTTIE_SPIN_STEPS %d" % SPIN_STEPS,
        "",
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        "extern const uint32_t vinyl_lottie_record[];",
        "extern const uint32_t vinyl_lottie_record_len;",
        "extern const uint16_t vinyl_lottie_record_rows[];",
        "",
        "/* One baked mask per rotation step; index with the frame number. */",
        "extern const uint32_t *const vinyl_lottie_spin[VINYL_LOTTIE_SPIN_STEPS];",
        "extern const uint16_t *const vinyl_lottie_spin_rows[VINYL_LOTTIE_SPIN_STEPS];",
        "extern const uint32_t vinyl_lottie_spin_len[VINYL_LOTTIE_SPIN_STEPS];",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "",
    ]
    open(out_h, "w", encoding="utf-8").write("\n".join(hdr))
    print("record %d pts, %d spin frames" % (n_rec, SPIN_STEPS))


if __name__ == "__main__":
    main()
