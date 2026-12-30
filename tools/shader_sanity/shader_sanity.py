"""Per pose, per ported draw: the captures' draw ids (<pose>.ids, batches.tsv) name the draw that wrote each pixel,
the programs-on capture's first and, where no draw wrote it with programs on (a ported draw discarded it), the
programs-off capture's (the same batches, so the same ids). The programs-on <pose>.tids, the translucent draws at
any alpha the stock keeps, comes between the two (.ids takes a translucent draw only at alpha >= 0.5). A ported draw (a shader program, a backdrop program, an fx or lit-backdrop PS) of at least MIN_DRAW_PX
pixels fails where more than DRAW_BLACK_MAX of them are black (max channel <= BLACK_LEVEL) while the generic shading
(programs off) is not black there, or where any of them is an editor placeholder colour (SHADE_MISSING magenta,
the placeholder probe cyan) that the generic shading is not. The owned pixels (on vs off differ by > 2 in any
channel) are reported per pose, and must not be placeholders either. Writes cmp_<pose>.png (on | off | owned mask).

--probes DIR LEVEL: the same over probe_capture_tests' dumps DIR/probe_on and DIR/probe_off (p<i>.f32: our six
mip-0 luminance faces, then the stock's). Owned texels differ by more than 1e-3 + 1 %; a probe fails where one is
not finite or negative (a NaN survives here, unlike in a PNG), or more than BLACK_MAX of them are 0."""
import glob
import os
import sys

import numpy as np
from PIL import Image

BLACK_MAX = 0.25
PLACEHOLDERS = [(255, 0, 255), (0, 255, 255)]
MIN_DRAW_PX = 16          # a draw seen in fewer pixels is listed, not judged: its edge pixels are mostly AA-free fringe
DRAW_BLACK_MAX = 0.5
BLACK_LEVEL = 2
DARK_LEVEL = 16           # the identical-to-generic rule judges only pixels brighter than this on either side
NO_PASS_ROW = 0xFFFFFFFF
COLOUR_SHADER_PROGRAM = 2   # <pose>.cps, u8 per batch: render::ColourShader {NotDrawn, Generic, Program}
NOT_SHADER_PROGRAMS = ("-", "backdrop_program", "fx", "lit_backdrop")
# Programs whose output is black exactly where their own map is, judged by every rule but the black share (ruling
# SHADER_INT4.md): ea60 is unlit, rgb = map.rgb * (k0 + k1 * rim) with k0, k1 > 0 and rim >= 0.
BLACK_IS_THE_MAP = {"ea60f55cd90d"}
# Draws whose stock PS discards most of their pixels at the capture's k_time0_x (ruling SHADER_INT8a R4): gauss's
# flipbook ring (dyson's 592BE1D9E465AA27 PS) keeps alpha under the 1e-4 discard over most of z2's ring at t = 0, and
# the oracle matches the stock there 256/256, discards included. Keyed on level, draw id, shaderset and the
# shader_time batches.tsv records, so any other draw, program or capture time is judged as before (SHADER_INT8A.md).
DISCARDS_AT_CAPTURE_TIME = {
    ("mpl_combat_gauss", 326, "9665ce94bc242e5a", 0.0),
    ("mpl_combat_gauss", 327, "9665ce94bc242e5a", 0.0),
}


def discards_at_capture_time(level, draw, row):
    if "shader_time" not in row:
        return False
    return (level, int(draw), row["shaderset"].lower(), float(row["shader_time"])) in DISCARDS_AT_CAPTURE_TIME


def batch_table(path):
    rows = {}
    with open(path, encoding="utf-8") as f:
        header = f.readline().rstrip("\n").split("\t")
        for line in f:
            cols = dict(zip(header, line.rstrip("\n").split("\t")))
            rows[int(cols["id"])] = cols
    return rows


def judge_draws(level, pose, ids, batches, a, b, colour_shaders):
    """Per ported draw in view: (bad, lines). A shader-program draw the colour pass drew with the generic shader
    (colour_shaders, from <pose>.cps) fails whatever its pixels look like: it is not the port."""
    black_on = a.max(axis=2) <= BLACK_LEVEL
    black_off = b.max(axis=2) <= BLACK_LEVEL
    placeholder_on = np.zeros(ids.shape, bool)
    placeholder_off = np.zeros(ids.shape, bool)
    for c in PLACEHOLDERS:
        placeholder_on |= np.all(a == np.array(c), axis=2)
        placeholder_off |= np.all(b == np.array(c), axis=2)
    unchanged = np.abs(a - b).max(axis=2) == 0
    counts = np.bincount(ids[ids != NO_PASS_ROW].ravel())
    bad, lines, judged, small = 0, [], 0, 0
    for draw in np.nonzero(counts)[0]:
        row = batches.get(int(draw))
        if row is None:
            if draw != 0:
                bad += 1
                lines.append("FAIL %s %s draw %d: not in batches.tsv" % (level, pose, draw))
            continue
        if row["program"] == "-":
            continue
        mask = ids == draw
        n = int(counts[draw])
        black = int((mask & black_on & ~black_off).sum())
        placeholder = int((mask & placeholder_on & ~placeholder_off).sum())
        share = black / n
        lit_mask = mask & (np.maximum(a.max(axis=2), b.max(axis=2)) > DARK_LEVEL)
        lit = int(lit_mask.sum())
        desc = "%s %s draw %6d %-8s %-16s model %s material %s: %7d px  black where generic is not %5.1f %% (%d px, %d black in both)  placeholder %d" % (
            level, pose, draw, row["kind"], row["program"], row["model"], row["material"], n, 100.0 * share, black,
            int((mask & black_on & black_off).sum()), placeholder)
        if n < MIN_DRAW_PX:
            small += 1
            if black or placeholder:
                lines.append("note " + desc + "  (under %d px: not judged)" % MIN_DRAW_PX)
            continue
        judged += 1
        if row["program"] not in NOT_SHADER_PROGRAMS and colour_shaders[draw - 1] != COLOUR_SHADER_PROGRAM:
            bad += 1
            lines.append("FAIL " + desc + "  drawn with the generic shader (cps %d)" % colour_shaders[draw - 1])
        elif lit >= MIN_DRAW_PX and int((lit_mask & unchanged).sum()) == lit:
            # A port equal to the generic shading on every pixel either lights is the generic shading: its
            # program never ran.
            bad += 1
            lines.append("FAIL " + desc + "  identical to the generic shading on all %d px brighter than %d" % (lit, DARK_LEVEL))
        elif placeholder or (share > DRAW_BLACK_MAX and row["program"] not in BLACK_IS_THE_MAP
                             and not discards_at_capture_time(level, draw, row)):
            bad += 1
            lines.append("FAIL " + desc)
        elif share > DRAW_BLACK_MAX:
            lines.append("ok   " + desc + "  (exception: %s)" % ("black is the map" if row["program"] in BLACK_IS_THE_MAP
                                                               else "the stock PS discards at shader_time " + row["shader_time"]))
        elif black:
            lines.append("ok   " + desc)
    lines.append("     %s %s: %d ported draws judged, %d under %d px" % (level, pose, judged, small, MIN_DRAW_PX))
    return bad, lines


def probes(d, level):
    on_dir, off_dir = os.path.join(d, "probe_on"), os.path.join(d, "probe_off")
    files = sorted(glob.glob(os.path.join(on_dir, "p*.f32")), key=lambda f: int(os.path.basename(f)[1:-4]))
    if not files:
        log = os.path.join(d, "probe_on.txt")
        text = open(log, encoding="utf-8", errors="replace").read() if os.path.exists(log) else ""
        if "capture, prefilter, encode: 0 probes" in text:
            print("note %s probes: the level has no reflection probe to capture" % level)
            return 0
        print("FAIL %s probes: no dump in %s (see probe_on.txt)" % (level, on_dir))
        return 1
    bad = 0
    owned_total = 0
    for on_f in files:
        name = os.path.basename(on_f)
        off_f = os.path.join(off_dir, name)
        if not os.path.exists(off_f):
            print("FAIL %s probe %s: no off dump" % (level, name))
            bad += 1
            continue
        a, b = np.fromfile(on_f, dtype=np.float32), np.fromfile(off_f, dtype=np.float32)
        ours = a.size // 2
        a, b = a[:ours], b[:ours]   # the second half is the stock capture, the same on both sides
        with np.errstate(invalid="ignore"):
            nonfinite = ~np.isfinite(a) & np.isfinite(b)
            owned = nonfinite | (np.abs(a - b) > 1e-3 + 0.01 * np.abs(b))
        n = int(owned.sum())
        owned_total += n
        negative = int((owned & np.isfinite(a) & (a < 0)).sum())
        zero = int((owned & (a == 0)).sum())
        share = zero / n if n else 0.0
        ok = int(nonfinite.sum()) == 0 and negative == 0 and share <= BLACK_MAX
        bad += 0 if ok else 1
        print("%s %s probe %-8s owned %7d texels (%5.2f %%)  zero %5.1f %%  non-finite %d  negative %d  mean on %.4g off %.4g" % (
            "ok  " if ok else "FAIL", level, name[:-4], n, 100.0 * n / max(ours, 1), 100.0 * share, int(nonfinite.sum()),
            negative, float(np.nanmean(a)), float(np.nanmean(b))))
    if owned_total == 0:
        print("note %s probes: no texel differs: no ported draw is in any probe's view (or none is bound)" % level)
    return 1 if bad else 0


def main():
    if sys.argv[1] == "--probes":
        return probes(sys.argv[2], sys.argv[3])
    d, level = sys.argv[1], sys.argv[2]
    bad = 0
    owned_total = 0
    table = os.path.join(d, "on", "batches.tsv")
    batches = batch_table(table) if os.path.exists(table) else None
    for on_png in sorted(glob.glob(os.path.join(d, "on", "*.png"))):
        pose = os.path.basename(on_png)
        off_png = os.path.join(d, "off", pose)
        if not os.path.exists(off_png):
            print("FAIL %s %s: no off capture" % (level, pose))
            bad += 1
            continue
        a = np.asarray(Image.open(on_png).convert("RGB")).astype(np.int32)
        b = np.asarray(Image.open(off_png).convert("RGB")).astype(np.int32)
        owned = np.abs(a - b).max(axis=2) > 2
        n = int(owned.sum())
        owned_total += n
        black = int((owned & (a.max(axis=2) == 0)).sum())
        placeholder = sum(int((owned & np.all(a == np.array(c), axis=2)).sum()) for c in PLACEHOLDERS)
        ids_file = on_png[:-4] + ".ids"
        cps_file = on_png[:-4] + ".cps"
        if batches is None or not os.path.exists(ids_file) or not os.path.exists(cps_file):
            print("FAIL %s %s: no draw ids (%s, .cps, batches.tsv)" % (level, pose, ids_file))
            bad += 1
            continue
        # Not the off capture's .tids: where the generic shading is faintly translucent and the ported draw
        # is not there at all, the pixel is the background, which says nothing about that draw.
        layers = [ids_file, on_png[:-4] + ".tids", off_png[:-4] + ".ids"]
        layers = [np.fromfile(f, dtype=np.uint32) for f in layers if os.path.exists(f)]
        if any(layer.size != a.shape[0] * a.shape[1] for layer in layers):
            print("FAIL %s %s: draw ids %s for %dx%d pixels" % (
                level, pose, [layer.size for layer in layers], a.shape[1], a.shape[0]))
            bad += 1
            continue
        ids = layers[0]
        for layer in layers[1:]:
            ids = np.where(ids == 0, layer, ids)
        ids = ids.reshape(a.shape[:2])
        colour_shaders = np.fromfile(cps_file, dtype=np.uint8)
        if colour_shaders.size != len(batches):
            print("FAIL %s %s: %d colour shaders for %d batches" % (level, pose, colour_shaders.size, len(batches)))
            bad += 1
            continue
        draw_bad, lines = judge_draws(level, pose, ids, batches, a, b, colour_shaders)
        ok = placeholder == 0 and draw_bad == 0
        bad += 0 if ok else 1
        print("%s %s %-24s owned %7d px (%5.2f %%, %d with no draw id)  pure black %5.1f %%  placeholder %d  mean luma on %.1f off %.1f  failing draws %d" % (
            "ok  " if ok else "FAIL", level, pose, n, 100.0 * owned.mean(), int((owned & (ids == 0)).sum()),
            100.0 * black / n if n else 0.0, placeholder, a.mean(), b.mean(), draw_bad))
        for line in lines:
            print("  " + line)
        if n:
            vis = np.concatenate([a, b, np.repeat((owned * 255)[..., None], 3, axis=2)], axis=1).astype(np.uint8)
            Image.fromarray(vis).save(os.path.join(d, "cmp_" + pose))
    if owned_total == 0:
        print("note %s: no pixel differs: no ported draw is in view in these poses (or none is bound)" % level)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
