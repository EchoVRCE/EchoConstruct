"""Offline lightmap parity gate (DIAG_LB3 recommendation 1): our exported GI against stock, per lightmap set.

For each set, over texels in chart in both lightmaps and not touched by the edit, the log2 ratio of the summed
slice-0 GI luminance (ours / stock) must be within +-0.5 EV. In chart means decoded AO0.x > 0 in both maps; the
AO0 fill (0, 128) test is not used because BC5 does not keep the fill exact in blocks shared with chart texels.
Texels touched by the edit are those whose slice-0 GI differs between --map and --edited (two of our bakes that
differ only by the edit), so what is left is the unedited region.

python lightmap_gate.py --corpus <dir> --level <stock level> --map <ours.kfclvl> [--edited <other ours.kfclvl>]
Exit 0 on PASS, 1 on FAIL, 2 when an input cannot be read. Needs texconv on PATH or in --texconv.
"""
import argparse, os, shutil, struct, subprocess, sys, tempfile, zipfile

import numpy as np
from check_kfclvl import rad_hash
import zstandard as zstd

TEX = 0xBEAC1969CB7B8861
LM_PAGE = 10   # arena and dyson keep their lightmap on page 10; --page names another level's
N = 1024
LUMA = np.array([0.2126, 0.7152, 0.0722], np.float32)


def package_entries(path):
    z = zipfile.ZipFile(path)
    names = z.namelist()
    man = next(n for n in names if "/manifests/" in n)
    part = next(n for n in names if "/packages/" in n)
    raw = z.read(man)
    pay = zstd.ZstdDecompressor().decompress(raw[24:], max_output_size=struct.unpack_from("<Q", raw, 8)[0] + 1024)
    n = struct.unpack_from("<Q", pay, 48)[0]
    nf = struct.unpack_from("<Q", pay, 176)[0]
    t2 = 192 + n * 72
    ents = [struct.unpack_from("<QQIIII", pay, 192 + i * 32) for i in range(n)]
    frames = [struct.unpack_from("<IIII", pay, t2 + i * 16) for i in range(nf)]
    return z, part, ents, frames


def read_entry(z, part, frames, e):
    _, _, fi, off, size, _ = e
    out = bytearray()
    with z.open(part) as f:
        while len(out) < size:
            _, cum, cs, ds = frames[fi]
            f.seek(cum)
            data = zstd.ZstdDecompressor().decompress(f.read(cs), max_output_size=ds + 1024)
            out += data[off:off + size - len(out)]
            off = 0
            fi += 1
    return bytes(out)


def page_ids(lm, page=None):
    return struct.unpack_from("<5Q", lm, 12 + 40 * (LM_PAGE if page is None else page))


class Ours:
    def __init__(self, path):
        self.z, self.part, ents, self.frames = package_entries(path)
        self.tex = {e[1]: e for e in ents if e[0] == TEX}
        # Our export writes its lightmap on page 10 whichever page stock used, so every page is searched.
        self.ids = None
        for e in ents:
            if e[0] == TEX or e[1] == 0:
                continue
            lm = read_entry(self.z, self.part, self.frames, e)
            for page in range(max(0, (len(lm) - 12) // 40)):
                ids = page_ids(lm, page)
                if all(i in self.tex for i in ids):
                    self.ids = ids
        if self.ids is None:
            raise ValueError(f"{path}: no lightmap page whose textures ship in the package")

    def texture(self, slot):
        return read_entry(self.z, self.part, self.frames, self.tex[self.ids[slot]])


def textured_page_ids(lm):
    """The one page whose textures are baked, as the baker's read_lit_page picks it."""
    count = struct.unpack_from("<I", lm, 8)[0]
    pages = [struct.unpack_from("<5Q", lm, 12 + 40 * p) for p in range(count)]
    lit = [ids for ids in pages if ids[0] != 0xFFFFFFFFFFFFFFFF]
    if len(lit) != 1:
        raise ValueError(f"{len(lit)} textured lightmap pages; expected exactly one")
    return lit[0]


class Stock:
    def __init__(self, corpus, level):
        self.corpus = corpus
        folder = os.path.join(corpus, "CGLightMapResourceWin10")
        # The level's light map is the CGLightMap entry named by the level itself; some levels ship it
        # under that name's hash rather than the plain name.
        path = os.path.join(folder, level + ".bin")
        if not os.path.exists(path):
            path = os.path.join(folder, "0x%016X.bin" % (rad_hash(level) & 0xFFFFFFFFFFFFFFFF))
        with open(path, "rb") as f:
            self.ids = textured_page_ids(f.read())

    def texture(self, slot):
        with open(os.path.join(self.corpus, "0x%016X" % TEX, "0x%016X.bin" % self.ids[slot]), "rb") as f:
            return f.read()


def decode(dds, fmt, texconv, work, tag):
    src = os.path.join(work, tag + ".dds")
    with open(src, "wb") as f:
        f.write(dds)
    out = os.path.join(work, "out")
    os.makedirs(out, exist_ok=True)
    subprocess.run([texconv, "-nologo", "-y", "-m", "1", "-f", fmt, "-o", out, src], check=True, stdout=subprocess.DEVNULL)
    return os.path.join(out, tag + ".dds")


def load(src, texconv, work, tag):
    gi = decode(src.texture(0), "R16G16B16A16_FLOAT", texconv, work, tag + "_gi")
    ao = decode(src.texture(1), "R8G8_UNORM", texconv, work, tag + "_ao0")
    return layers(gi, np.float16, 4), layers(ao, np.uint8, 2)


def layers(path, dtype, channels):
    """The array's layers at N x N. A stock array may be shorter than N rows (its DDS height); the lightmap UVs are
    normalised, so our row y reads the stock row covering the same v, (2y + 1) h / 2N."""
    with open(path, "rb") as f:
        rows, width = struct.unpack_from("<II", f.read(20), 12)
    if width != N or rows > N:
        raise ValueError(f"{path}: {width} x {rows} texels per layer, expected {N} wide and at most {N} rows")
    raw = np.fromfile(path, dtype, offset=148).reshape(-1, rows, N, channels)
    return raw[:, (2 * np.arange(N) + 1) * rows // (2 * N)]


def main():
    global LM_PAGE
    ap = argparse.ArgumentParser()
    ap.add_argument("--corpus", required=True)
    ap.add_argument("--level", required=True)
    ap.add_argument("--map", required=True)
    ap.add_argument("--edited")
    ap.add_argument("--texconv", default=shutil.which("texconv") or "texconv")
    ap.add_argument("--limit-ev", type=float, default=0.5)
    ap.add_argument("--min-texels", type=int, default=1000)
    ap.add_argument("--page", type=int, default=LM_PAGE, help="the CGLightMap page that holds the level's lightmap")
    a = ap.parse_args()
    LM_PAGE = a.page
    work = tempfile.mkdtemp(prefix="lightmap_gate_")
    try:
        try:
            og, oa = load(Ours(a.map), a.texconv, work, "ours")
            sg, sa = load(Stock(a.corpus, a.level), a.texconv, work, "stock")
            eg = load(Ours(a.edited), a.texconv, work, "edited")[0] if a.edited else None
        except (OSError, ValueError, subprocess.CalledProcessError, StopIteration) as err:
            print(f"UNREADABLE {err}")
            return 2
        sets = oa.shape[0]
        if sa.shape[0] != sets or og.shape[0] % sets or sg.shape[0] != og.shape[0]:
            print(f"UNREADABLE set/slice layout differs: ours GI {og.shape[0]} AO0 {sets}, stock GI {sg.shape[0]} AO0 {sa.shape[0]}")
            return 2
        slices = og.shape[0] // sets
        ok = True
        tot_o = tot_s = 0.0
        for s in range(sets):
            o = (og[s * slices, ..., :3].astype(np.float32) * LUMA).sum(-1)
            st = (sg[s * slices, ..., :3].astype(np.float32) * LUMA).sum(-1)
            mask = (oa[s, ..., 0] > 0) & (sa[s, ..., 0] > 0)
            edited = 0
            if eg is not None:
                touched = (eg[s * slices:(s + 1) * slices] != og[s * slices:(s + 1) * slices]).any(axis=(0, 3))
                edited = int((mask & touched).sum())
                mask &= ~touched
            n = int(mask.sum())
            if n < a.min_texels or st[mask].sum() <= 0:
                print(f"set {s}: {n} texels in chart in both, not gated (< {a.min_texels})")
                continue
            ev = float(np.log2(o[mask].sum() / st[mask].sum()))
            tot_o += float(o[mask].sum()); tot_s += float(st[mask].sum())
            passed = abs(ev) <= a.limit_ev
            ok &= passed
            print(f"set {s}: {n} texels (edit footprint {edited} excluded), ours/stock {ev:+.3f} EV -> {'PASS' if passed else 'FAIL'}")
        if tot_s > 0:
            print(f"all sets: ours/stock {np.log2(tot_o / tot_s):+.3f} EV")
        print(f"{'PASS' if ok else 'FAIL'}: every gated set within +-{a.limit_ev} EV of stock ({slices} GI slices per set, slice 0)")
        return 0 if ok else 1
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
