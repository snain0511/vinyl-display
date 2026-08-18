#!/usr/bin/env python3
"""Convert the Lottie startup animation into a C asset the firmware can draw.

WHY A CONVERTER AND NOT A RUNTIME PARSER
----------------------------------------
Lottie is JSON describing bezier paths, keyframes and transforms. Parsing and
tessellating that on an ESP32-S3, every frame, on the core that is already the
render bottleneck, is not a sensible trade - and the animation is fully
deterministic, so all of that work can be done once, here.

WHAT IT PRODUCES
----------------
The source animation ("29 - Music") is two layers:

  * "Record Outlines" - static: two white rings and a black centre dot.
  * "Spin Outlines"   - a music-note glyph, rotating 0..360 degrees over the
                        48-frame loop.

Only the NOTE needs to be per-frame, and it only ever rotates about its own
anchor. So the exported asset is a single 8-bit alpha mask of the note plus a
static mask of the record, and the firmware rotates the note itself using the
same integer sin/cos table it already has. That is a few KB instead of a
frame sequence, and the rotation stays smooth at any angle rather than being
quantised to 48 steps.

Alpha masks rather than RGB565 because every fill in this file is pure white or
pure black - the colour carries no information, so storing three channels of it
would be waste. The firmware tints the mask, which also lets the animation
match the UI's palette instead of being locked to the designer's.

USAGE
    python tools/lottie_to_c.py "<lottie.json>" <out.c> <out.h>
"""

import json
import math
import sys

from PIL import Image, ImageChops, ImageDraw

# Output resolution of each mask. 240 px covers the disc at half scale, which
# is plenty: the note is a simple glyph and is drawn magnified 2x by the
# firmware, where a little softness reads as anti-aliasing rather than blur.
MASK_D = 240

# Supersampling factor for the rasteriser. The masks are built once, offline,
# so quality is free here - 4x4 is what makes the curved edges of the note
# smooth enough that the firmware does not have to anti-alias anything itself.
SS = 4


def bezier_points(vertices, in_tangents, out_tangents, closed, steps=18):
    """Flatten one Lottie bezier path to a polygon.

    Lottie stores tangents RELATIVE to their vertex, which is the detail that
    makes a naive reading produce a shape folded in on itself.
    """
    pts = []
    n = len(vertices)
    if n == 0:
        return pts
    last = n if closed else n - 1
    for i in range(last):
        p0 = vertices[i]
        p3 = vertices[(i + 1) % n]
        c1 = [p0[0] + out_tangents[i][0], p0[1] + out_tangents[i][1]]
        c2 = [p3[0] + in_tangents[(i + 1) % n][0],
              p3[1] + in_tangents[(i + 1) % n][1]]
        for s in range(steps):
            t = s / steps
            mt = 1.0 - t
            x = (mt ** 3) * p0[0] + 3 * (mt ** 2) * t * c1[0] + \
                3 * mt * (t ** 2) * c2[0] + (t ** 3) * p3[0]
            y = (mt ** 3) * p0[1] + 3 * (mt ** 2) * t * c1[1] + \
                3 * mt * (t ** 2) * c2[1] + (t ** 3) * p3[1]
            pts.append((x, y))
    if closed and pts:
        pts.append(pts[0])
    return pts


def collect_groups(items, offset=(0.0, 0.0), scale=1.0):
    """Yield (paths, fill_rgb, offset, scale) for each drawable group.

    THE GROUP TRANSFORM IS LOAD-BEARING. Every group in this file carries a
    `tr` item whose `p` positions the group inside the layer, and the paths
    themselves are stored centred on the origin. Ignoring it - which the first
    version of this script did - stacks all six pieces of the note on top of
    each other at the layer origin, producing a mask with 639 lit pixels
    instead of a glyph.

    Groups nest, so the transform accumulates down the tree.
    """
    # The transform applies to the whole group, and it may appear after the
    # shapes in `it`, so it has to be found before anything is emitted.
    my_off, my_scale = (0.0, 0.0), 1.0
    for s in items:
        if s.get("ty") == "tr":
            k = s.get("p", {}).get("k")
            if isinstance(k, list) and len(k) >= 2:
                my_off = (k[0], k[1])
            sk = s.get("s", {}).get("k")
            if isinstance(sk, list) and sk:
                my_scale = sk[0] / 100.0

    total_off = (offset[0] + my_off[0] * scale, offset[1] + my_off[1] * scale)
    total_scale = scale * my_scale

    paths = []
    fill = None
    for s in items:
        ty = s.get("ty")
        if ty == "gr":
            yield from collect_groups(s.get("it", []), total_off, total_scale)
        elif ty == "sh":
            k = s.get("ks", {}).get("k", {})
            if isinstance(k, dict):
                paths.append((k.get("v", []), k.get("i", []),
                              k.get("o", []), k.get("c", False)))
        elif ty == "fl":
            c = s.get("c", {}).get("k")
            if isinstance(c, list) and len(c) >= 3:
                fill = c[:3]
    if paths:
        yield paths, (fill if fill is not None else [1, 1, 1]), total_off, total_scale


def render_layer(layer, out_d, use_anchor_centre):
    """Rasterise one Lottie layer to an 8-bit alpha mask.

    `use_anchor_centre` puts the layer's own anchor point at the centre of the
    output. That is what makes the note rotate about the right point when the
    firmware spins it: Lottie rotates about the anchor, so the exported mask
    has to be built with the anchor at the mask's centre or the glyph will
    orbit instead of spin.
    """
    ks = layer["ks"]
    scale = ks["s"]["k"][0] / 100.0
    anchor = ks["a"]["k"]
    pos = ks["p"]["k"]

    big = out_d * SS
    img = Image.new("L", (big, big), 0)
    drw = ImageDraw.Draw(img)

    # Map layer space -> mask space. The Lottie comp is 500x500 and the mask is
    # out_d, so everything is scaled by that ratio as well as by the layer's
    # own scale.
    comp_to_mask = out_d / 500.0

    # Each GROUP is filled with the even-odd rule, and groups are composited
    # in document order.
    #
    # This is the detail that decides whether the record layer renders at all.
    # Its first two groups each contain TWO concentric paths - an outer circle
    # and an inner one - which together describe a RING. Filling them
    # separately paints two solid discs and the ring disappears; filling the
    # pair with even-odd leaves the hole. Pillow has no even-odd polygon fill,
    # so each group is rasterised into its own scratch image and XOR-ed, which
    # is exactly what even-odd means for non-self-intersecting rings.
    #
    # The third group is a large BLACK disc that sits UNDER the rings in the
    # original artwork and gives the label its dark face. In a coverage mask
    # there is nothing to darken - the panel is already black - so it is
    # skipped entirely rather than painted, which is what previously erased
    # the whole layer and produced an empty mask.
    for paths, fill, g_off, g_scale in collect_groups(layer.get("shapes", [])):
        if sum(fill) <= 1.5:
            continue                      # black backdrop: nothing to draw

        layer_img = Image.new("L", (big, big), 0)
        layer_drw = ImageDraw.Draw(layer_img)

        for verts, ins, outs, closed in paths:
            if not verts:
                continue
            poly = bezier_points(verts, ins, outs, closed)
            if len(poly) < 3:
                continue
            mapped = []
            for (x, y) in poly:
                # Group-local -> layer-local -> comp coords.
                lx = x * g_scale + g_off[0]
                ly = y * g_scale + g_off[1]
                if use_anchor_centre:
                    cx = (lx - anchor[0]) * scale + 250.0
                    cy = (ly - anchor[1]) * scale + 250.0
                else:
                    cx = (lx - anchor[0]) * scale + pos[0]
                    cy = (ly - anchor[1]) * scale + pos[1]
                mapped.append((cx * comp_to_mask * SS, cy * comp_to_mask * SS))

            # XOR this path into the group: overlapping fills cancel, which
            # turns an outer/inner pair into a ring.
            path_img = Image.new("L", (big, big), 0)
            ImageDraw.Draw(path_img).polygon(mapped, fill=255)
            layer_img = ImageChops.logical_xor(
                layer_img.point(lambda v: 255 if v else 0).convert("1"),
                path_img.point(lambda v: 255 if v else 0).convert("1"),
            ).convert("L")

        img = ImageChops.lighter(img, layer_img)

    return img.resize((out_d, out_d), Image.LANCZOS)


def emit(name, img, out):
    """Emit the mask as a sparse point list, SORTED BY ROW, plus a row index.

    Sparse rather than dense: the artwork is thin strokes on a large empty
    field, so a 240x240 dense mask was 57,600 bytes of which ~96% were zeros.

    Sorted, with a row index, for a second and equally important reason. The
    record composites the frame in 16-row BANDS, so the draw function is
    called ~30 times per frame. Scanning the whole point list on each call
    meant ~100,000 iterations per frame to paint ~3,000 pixels, and it
    measured 15 ms/frame on hardware - about 7 FPS. The row index turns that
    into "start at the first point in this band, stop at the last", so each
    point is visited exactly once per frame.

    Points are packed as (y << 20) | (x << 8) | alpha. The index has one
    uint16_t per mask row giving the offset of the first point on that row,
    plus a terminator, so a band [y0, y1) is points [idx[y0], idx[y1]).

    Pixels below a small alpha are dropped: they are the faintest edge of the
    anti-aliasing, invisible once tinted and blended.
    """
    px = list(img.getdata())
    w, h = img.width, img.height
    ALPHA_FLOOR = 12

    rows = [[] for _ in range(h)]
    for i, v in enumerate(px):
        if v >= ALPHA_FLOOR:
            y, x = divmod(i, w)
            rows[y].append((y << 20) | (x << 8) | v)

    entries = []
    index = []
    for y in range(h):
        index.append(len(entries))
        entries.extend(rows[y])
    index.append(len(entries))          # terminator

    out.append(f"const uint32_t {name}[{len(entries)}] = {{")
    for i in range(0, len(entries), 10):
        row = ",".join(f"0x{v:08X}" for v in entries[i:i + 10])
        out.append("    " + row + ",")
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
    with open(src, encoding="utf-8") as f:
        doc = json.load(f)

    layers = {L["nm"]: L for L in doc["layers"]}
    note = render_layer(layers["Spin Outlines"], MASK_D, True)
    record = render_layer(layers["Record Outlines"], MASK_D, False)

    body = [
        "/* GENERATED by tools/lottie_to_c.py - do not edit by hand.",
        " *",
        f' * Source: "{doc.get("nm")}" ({doc.get("w")}x{doc.get("h")},'
        f' {doc.get("fr")} fps, {doc.get("op")} frames).',
        " *",
        " * Two 8-bit alpha masks. The note is stored with its rotation anchor at",
        " * the centre of the mask so the firmware can spin it about that point;",
        " * the record layer is static. Colour is applied at draw time - every",
        " * fill in the source is pure white or pure black, so only coverage is",
        " * kept here. */",
        "",
        '#include "Vinyl_Lottie.h"',
        "",
    ]
    n_note = emit("vinyl_lottie_note", note, body)
    n_rec = emit("vinyl_lottie_record", record, body)

    with open(out_c, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(body))

    hdr = [
        "/* GENERATED by tools/lottie_to_c.py - do not edit by hand. */",
        "#pragma once",
        "",
        "#include <stdint.h>",
        "",
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        "",
        f"#define VINYL_LOTTIE_D  {MASK_D}",
        "",
        "/* 8-bit coverage masks, VINYL_LOTTIE_D square, row-major.",
        " * note:   spinning glyph, anchor at the mask centre.",
        " * record: static disc outline with its centre carved out. */",
        "/* Packed as (y << 20) | (x << 8) | alpha. See emit() in the",
        " * converter for why this is sparse rather than a dense bitmap. */",
        f"#define VINYL_LOTTIE_NOTE_N    {n_note}",
        f"#define VINYL_LOTTIE_RECORD_N  {n_rec}",
        "",
        "/* Points are sorted by row; _rows[y] is the index of the first point",
        " * on row y, so a band [y0,y1) is points [_rows[y0], _rows[y1]). */",
        f"extern const uint32_t vinyl_lottie_note[{n_note}];",
        "extern const uint32_t vinyl_lottie_note_len;",
        f"extern const uint16_t vinyl_lottie_note_rows[{MASK_D + 1}];",
        f"extern const uint32_t vinyl_lottie_record[{n_rec}];",
        "extern const uint32_t vinyl_lottie_record_len;",
        f"extern const uint16_t vinyl_lottie_record_rows[{MASK_D + 1}];",
        "",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "",
    ]
    with open(out_h, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(hdr))

    print(f"note   mask: {n_note} points")
    print(f"record mask: {n_rec} points")
    print(f"wrote {out_c} and {out_h}")


if __name__ == "__main__":
    main()
