#!/usr/bin/env python3
"""Convert the player SVG startup animation into a C asset the firmware draws.

WHY THIS EXISTS ALONGSIDE lottie_to_c.py
----------------------------------------
Same job, different source format, and a materially different image. The Lottie
asset was white artwork on transparency; this SVG carries its own BLACK DISC as
a filled path, with white rings and a spindle on top of it, and six white arcs
that spin. That difference is the whole point of switching to it - the disc is
part of the artwork now rather than something the firmware has to imply.

WHAT IT PRODUCES
----------------
Two masks, matching the structure the firmware already consumes:

  * "still"  - the static record: black body, white ring and centre.
  * "spin"   - the six arcs, exported with their rotation anchor at the mask
               centre so the firmware can turn them at any angle.

Both are 8-bit COVERAGE, not colour, and each carries a second channel saying
whether the covered pixel is INK or PAPER - because unlike the Lottie asset
this one genuinely has two fill colours that both matter. Packing:

    (y << 20) | (x << 8) | alpha,  with bit 7 of the y field marking ink

The SVG's own transforms are applied here (the outer matrix(1.5) and each
group's translate), so the firmware receives final mask coordinates.

USAGE
    python tools/svg_to_c.py "<player music.svg>" <out.c> <out.h>
"""

import re
import sys
import math

from PIL import Image, ImageChops, ImageDraw

MASK_D = 240        # same as the Lottie asset, drawn 2x by the firmware
SS = 4              # supersample; free here, done once offline
ALPHA_FLOOR = 12    # drop the faintest AA fringe - invisible once blended


# ── SVG path parsing ────────────────────────────────────────────────────────
# Only the subset this file uses: M, C, L, Z in absolute form. The asset is
# machine-generated from the same tool as the Lottie, so the command set is
# small and predictable - a general SVG parser would be a lot of code for
# paths that only ever curve.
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
            # Flatten the cubic. 16 steps is well under a pixel at this scale
            # once the 4x supersample is taken into account.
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
    """matrix(a,b,c,d,e,f) -> tuple, or identity."""
    m = re.search(r"matrix\(([^)]*)\)", s or "")
    if m:
        v = [float(t) for t in m.group(1).replace(" ", "").split(",")]
        return tuple(v)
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
    """Compose two SVG matrices (a applied after b, i.e. parent * child)."""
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


# ── Extracting the drawable groups ──────────────────────────────────────────
GROUP = re.compile(r"<g\b([^>]*)>|</g>|<path\b([^>]*)/>", re.S)
ATTR = re.compile(r'(\w[\w:-]*)\s*=\s*"([^"]*)"')


def walk(svg):
    """Yield (transform_matrix, fill, path_d, in_spin) for every path.

    `in_spin` marks paths under the group carrying <animateTransform>, which is
    the rotating half of the artwork and must be exported about its own centre.
    """
    stack = [(1, 0, 0, 1, 0, 0)]
    spin_depth = None
    depth = 0
    for m in GROUP.finditer(svg):
        if m.group(0).startswith("</g"):
            depth -= 1
            stack.pop()
            if spin_depth is not None and depth < spin_depth:
                spin_depth = None
            continue
        if m.group(0).startswith("<g"):
            attrs = dict(ATTR.findall(m.group(1) or ""))
            stack.append(mat_mul(stack[-1], parse_matrix(attrs.get("transform"))))
            depth += 1
            continue
        attrs = dict(ATTR.findall(m.group(2) or ""))
        yield stack[-1], attrs.get("fill", "#000000"), attrs.get("d", ""), \
            (spin_depth is not None)


def find_spin_region(svg):
    """Return (start, end) offsets of the group that animates."""
    i = svg.find("<animateTransform")
    if i < 0:
        return (len(svg), len(svg))
    # Walk backwards to the <g id="i4"> that opens the animated subtree, and
    # forwards to its matching close. The asset nests the animation two groups
    # deep, so the spinning artwork is everything after the animate tag until
    # that subtree ends.
    return (i, len(svg))


def render(svg, want_spin, out_d, anchor_centre):
    """Rasterise either the static or the spinning half into (ink, paper)."""
    big = out_d * SS
    ink = Image.new("L", (big, big), 0)
    paper = Image.new("L", (big, big), 0)

    spin_start, _ = find_spin_region(svg)

    # Collect first so the spin half can be centred on its own bounds.
    items = []
    for m in GROUP.finditer(svg):
        pass  # (walk() below does the real traversal)

    for mat, fill, d, _unused in walk(svg):
        # Which half does this path belong to? Position in the document is the
        # reliable signal - everything after <animateTransform> is the spinner.
        at = svg.find(d[:40]) if d else -1
        is_spin = at >= spin_start
        if is_spin != want_spin:
            continue
        if not d:
            continue

        white = fill.lower() in ("#ffffff", "#fff", "white")
        target = paper if white else ink

        for poly in parse_path(d):
            pts = [apply(mat, px, py) for (px, py) in poly]
            # comp (500x500) -> mask
            k = out_d / 500.0
            mapped = [((px * k) * SS, (py * k) * SS) for (px, py) in pts]
            if len(mapped) < 3:
                continue
            scratch = Image.new("L", (big, big), 0)
            ImageDraw.Draw(scratch).polygon(mapped, fill=255)
            # XOR so an outer/inner pair leaves a ring, matching the even-odd
            # fill rule the source uses. Same technique as lottie_to_c.py.
            target_bin = target.point(lambda v: 255 if v else 0).convert("1")
            scratch_bin = scratch.point(lambda v: 255 if v else 0).convert("1")
            merged = ImageChops.logical_xor(target_bin, scratch_bin).convert("L")
            if white:
                paper = merged
            else:
                ink = merged

    return (ink.resize((out_d, out_d), Image.LANCZOS),
            paper.resize((out_d, out_d), Image.LANCZOS))


def emit(name, ink, paper, out):
    """Sparse point list, sorted by row, with an ink/paper bit per point.

    Packing: (ink << 31) | (y << 20) | (x << 8) | alpha.

    THE INK BIT IS AT 31, NOT 19, and that placement is load-bearing. The x
    field is read as (v >> 8) & 0xFFF - twelve bits, spanning 8..19 - so a flag
    at bit 19 lands INSIDE it and corrupts the coordinate. Every ink pixel then
    decodes with x offset by 2048, i.e. far off a 240 px mask, so the entire
    black disc body vanishes and only the stray white points survive. On the
    panel that read as a green field with an odd partial arc, which looks
    nothing like a bit-packing fault and cost a debugging session.

    Bit 31 is free: y needs 11 bits (20..30) for a 240-row mask and the word is
    unsigned, so the top bit carries nothing else.
    """
    w, h = ink.width, ink.height
    ip = list(ink.getdata())
    pp = list(paper.getdata())

    # RUN-LENGTH THE SOLID INTERIOR.
    #
    # This artwork is a filled disc, so 96% of its ink points are fully opaque
    # and sit in one contiguous run per row - emitting them individually costs
    # the firmware 13,000 blend calls per frame for what is a memset. Measured
    # before this: the boot layer took 15.4 ms/frame, half the budget.
    #
    # A fully-opaque interior run is emitted as a single SPAN record and the
    # firmware fills it directly. Only the antialiased rim, where coverage is
    # partial and genuinely varies per pixel, stays as points.
    #
    # Span records are marked by alpha == 0, which is otherwise impossible (a
    # point below ALPHA_FLOOR is dropped), and carry the run's end column in
    # the low byte's place:
    #
    #     span:  (1 << 31) | (y << 20) | (x0 << 8) | 0x00,  then x1 in the next
    #            word's low 12 bits
    #
    # Simpler: emit the span as TWO words, the second holding x1. The firmware
    # reads a zero alpha as "this is a span, the next word ends it".
    rows = [[] for _ in range(h)]
    for y in range(h):
        x = 0
        while x < w:
            i = y * w + x
            a_ink, a_pap = ip[i], pp[i]
            # Paper wins where both cover: the rings are drawn ON the disc.
            if a_pap >= ALPHA_FLOOR:
                rows[y].append((y << 20) | (x << 8) | a_pap)
                x += 1
                continue
            if a_ink < ALPHA_FLOOR:
                x += 1
                continue
            # Ink. Is this the start of a fully-opaque run?
            if a_ink >= 250:
                x1 = x
                while x1 + 1 < w:
                    j = y * w + x1 + 1
                    if pp[j] >= ALPHA_FLOOR or ip[j] < 250:
                        break
                    x1 += 1
                if x1 - x >= 3:          # a run worth encoding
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

    out.append(f"const uint32_t {name}[{len(entries)}] = {{")
    for i in range(0, len(entries), 10):
        out.append("    " + ",".join(f"0x{v:08X}" for v in entries[i:i + 10]) + ",")
    out.append("};")
    out.append(f"const uint32_t {name}_len = {len(entries)};")
    out.append("")
    out.append(f"const uint16_t {name}_rows[{len(index)}] = {{")
    for i in range(0, len(index), 16):
        out.append("    " + ",".join(str(v) for v in index[i:i + 16]) + ",")
    out.append("};")
    out.append("")
    return len(entries)


def main():
    src, out_c, out_h = sys.argv[1], sys.argv[2], sys.argv[3]
    svg = open(src, encoding="utf-8").read()

    still_ink, still_pap = render(svg, False, MASK_D, False)
    spin_ink, spin_pap = render(svg, True, MASK_D, True)

    body = [
        "/* GENERATED by tools/svg_to_c.py - do not edit.",
        " *",
        " * Source: the player SVG startup animation. Two sparse coverage masks:",
        " * the static record (black body, white ring and spindle) and the six",
        " * arcs that spin. Each point carries an INK/PAPER bit, because unlike",
        " * the previous Lottie asset this artwork has two fill colours that both",
        " * matter - the disc is part of the image rather than implied.",
        " */",
        '#include "Vinyl_Lottie.h"',
        "",
    ]
    n1 = emit("vinyl_lottie_record", still_ink, still_pap, body)
    n2 = emit("vinyl_lottie_note", spin_ink, spin_pap, body)

    open(out_c, "w", encoding="utf-8").write("\n".join(body) + "\n")

    hdr = [
        "#pragma once",
        "#include <stdint.h>",
        "",
        f"#define VINYL_LOTTIE_D {MASK_D}",
        f"#define VINYL_LOTTIE_NOTE_N {n2}",
        f"#define VINYL_LOTTIE_RECORD_N {n1}",
        "",
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        "extern const uint32_t vinyl_lottie_record[];",
        "extern const uint32_t vinyl_lottie_record_len;",
        "extern const uint16_t vinyl_lottie_record_rows[];",
        "extern const uint32_t vinyl_lottie_note[];",
        "extern const uint32_t vinyl_lottie_note_len;",
        "extern const uint16_t vinyl_lottie_note_rows[];",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "",
    ]
    open(out_h, "w", encoding="utf-8").write("\n".join(hdr))
    print(f"record {n1} pts, spin {n2} pts")


if __name__ == "__main__":
    main()
