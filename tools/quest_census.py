"""Quest format census: the Quest (Android) stock corpus against the PC (Win10) corpus, type by type.

    python -I tools/quest_census.py --pc <PC extract> --quest <Quest extract>
        [--pc-manifests <dir>] [--quest-manifests <dir>] [--out <dir>] [--mutant stride|order|foreign]
    python -I tools/quest_census.py --self-test [--self-test-disable stride|columns|hashrule]
    python -I tools/quest_census.py --probe-output <dir> --quest <Quest extract>
--probe-output is the Quest export's V5 check (QUEST_EXPORT_DESIGN §10.1): the component tables an export wrote,
dumped by `quest_export_verify --dump-tables <dir>`, probed against the layout the Quest stock tables of each type
agree on. It prints one PASS, FAIL or SKIP line per type and exits 1 on any FAIL.

Both corpora and their manifests are opened read-only. Every table describes game files, so the tables go to the app
cache (%LOCALAPPDATA%/EchoConstruct/cache/quest by default) and never into the repository; docs/QUEST_CENSUS.md
lists them and the classification rules.
"""
import argparse
import collections
import os
import re
import struct
import sys
import tempfile
import time
from pathlib import Path

try:
    from compression import zstd
except ImportError:
    zstd = None

PLATFORMS = ("Win10", "Android")
BUCKET = re.compile(r"^[0-9a-f]{16}$")
HEX_NAME = re.compile(r"^0x[0-9a-fA-F]{16}$")
ZSTD_MAGIC = b"\x28\xb5\x2f\xfd"
REPO = Path(__file__).resolve().parents[1]
TYPE_NAMES_INC = REPO / "src" / "distribution" / "corpus_type_names.inc"
NAME_POOL = REPO / "recon" / "name_recovery" / "symbol_pool.txt"

# The generic component-table container: u64 record bytes at +8, u64 record count at +40, records from +56.
CR_HEADER = 56
CR_FIXED_WORDS = (0, 4, 16, 20, 24, 28, 32, 36, 48, 52)
# Bars fixed before the first measurement (QUEST_AUDIT M5).
COLUMN_CONFLICT_MAX = 0.01
HASH_COLUMN_PC_MIN = 0.9
HASH_COLUMN_QUEST_MIN = 0.5
MIN_COLUMN_SAMPLES = 8
PROBE_MAX_FILES = 400
PROBE_MAX_BYTES = 8 << 20
PROBE_SAMPLE_BYTES = 64 << 20
MAX_COLUMN_RECORDS = 2000
MAX_STRIDE = 4096
FIELD_DIFF_MAX_TWINS = 300
FIELD_DIFF_MAX_BYTES = 1 << 20

# QUEST_PLAN rev 1 §3.2: kinds whose twins may differ, and who owns them. Keys are lower-case type names.
TRANSFORM_OWNERS = {
    "cgtextureresource": "Q4", "cgtextureresource#gpu": "Q4", "rawtexturepackfile": "Q4",
    "cgtexturestreamingresource": "Q4", "cgmaterialresource": "Q6", "streamingscript": "Q7",
    "cphysicsresource": "Q8", "cglightmapresource": "Q8", "cgreflectionproberesource": "Q8",
    "cuicanvasresource": "Q8",
}
CARRY_ONLY = {"cgshadersetresource", "cgstandaloneshaderresource", "cgstandaloneshaderresource#gpu",
              "cwwisesoundbankresource", "canimsetresource", "carchiveresource"}
GAP_CLASSES = ("GAP", "LAYOUT_UNPROVEN")

_MASK = (1 << 64) - 1
_RAD_POLY = 0x95AC9329AC4BC9B5


def _rad_table():
    table = []
    for i in range(256):
        acc = 0
        for bit in range(7, -1, -1):
            if (i >> bit) & 1:
                acc ^= _RAD_POLY
            acc = (acc << 1) & _MASK
        table.append(acc)
    return table


_TABLE = _rad_table()


def rad_hash(text):
    h = _MASK
    for byte in text.encode("utf-8"):
        c = (byte if byte < 0x80 else byte - 0x100) & _MASK
        if 0x41 <= byte <= 0x5A:
            c = (c + 0x20) & _MASK
        h = ((c ^ _TABLE[(h >> 56) & 0xFF]) ^ ((h << 8) & _MASK)) & _MASK
    return h


def stem_hash(stem):
    return int(stem, 16) if HEX_NAME.match(stem) else rad_hash(stem)


class Corpus:
    """One platform's extract: type key (lower-case name, '#gpu' for a sidecar) -> file key -> (path, size)."""

    def __init__(self, platform, roots):
        self.platform = platform
        self.types = collections.defaultdict(dict)
        self.display = {}
        self.sidecar_dirs = collections.defaultdict(dict)
        self.buckets = []
        for root in roots:
            for bucket in find_buckets(Path(root)):
                self.buckets.append(bucket)
                self._index_bucket(bucket)

    def _index_bucket(self, bucket):
        for entry in os.scandir(bucket):
            if not entry.is_dir():
                continue
            if HEX_NAME.match(entry.name):
                target = self.sidecar_dirs[int(entry.name, 16)]
            elif entry.name.endswith(self.platform) and len(entry.name) > len(self.platform):
                name = entry.name[:-len(self.platform)]
                self.display.setdefault(name.lower(), name)
                target = self.types[name.lower()]
            else:
                continue
            for f in os.scandir(entry.path):
                if f.is_file():
                    stem = f.name[:-4] if f.name.endswith(".bin") else f.name
                    target[bucket.name + "/" + stem.lower()] = (f.path, f.stat().st_size)

    def resolve_sidecars(self, names):
        """Names each hex sidecar folder by rad_hash(<type><platform>gpu); returns the hashes no name explains."""
        by_hash = {rad_hash(n + self.platform + "gpu"): n for n in names}
        unresolved = []
        for h, files in self.sidecar_dirs.items():
            name = by_hash.get(h)
            if name is None:
                unresolved.append(h)
                key = "0x%016x" % h
                self.display[key] = key
            else:
                key = name.lower() + "#gpu"
                self.display.setdefault(key, name + "#gpu")
            self.types[key].update(files)
        return unresolved

    def roster(self):
        return {stem_hash(fk.split("/", 1)[1]) for files in self.types.values() for fk in files}


def find_buckets(root):
    if BUCKET.match(root.name.lower()):
        return [root]
    return sorted(p for p in root.iterdir() if p.is_dir() and BUCKET.match(p.name.lower()))


def read_bytes(path, limit=None):
    with open(path, "rb") as f:
        return f.read() if limit is None else f.read(limit)


def same_bytes(a, b):
    with open(a, "rb") as fa, open(b, "rb") as fb:
        while True:
            ca, cb = fa.read(1 << 20), fb.read(1 << 20)
            if ca != cb:
                return False
            if not ca:
                return True


def manifest_bytes(manifest_dir):
    """Decompressed rows of every manifest in the folder, joined; None when it cannot be read here."""
    if manifest_dir is None or zstd is None:
        return None
    parts = []
    for p in sorted(Path(manifest_dir).iterdir()):
        if not p.is_file():
            continue
        data = read_bytes(p)
        start = data.find(ZSTD_MAGIC, 8)
        if not data.startswith(b"ZSTD") or start < 0:
            raise SystemExit(f"FAIL manifest {p}: no ZSTD wrapper")
        parts.append(zstd.decompress(data[start:]))
    return b"\0" * 8 + (b"\0" * 8).join(parts) + b"\0" * 8


def inc_names():
    """(hash, name) rows of corpus_type_names.inc."""
    rows = []
    if TYPE_NAMES_INC.is_file():
        for m in re.finditer(r'\{0x([0-9A-Fa-f]{16})ULL,\s*"([^"]+)"\}', TYPE_NAMES_INC.read_text(encoding="utf-8")):
            rows.append((int(m.group(1), 16), m.group(2)))
    return rows


def name_pool_hashes():
    if not NAME_POOL.is_file():
        return set()
    with open(NAME_POOL, encoding="utf-8", errors="replace") as f:
        return {rad_hash(line.strip()) for line in f if line.strip()}


# ---- layout probe ---------------------------------------------------------------------------------------------

def cr_parse(data, size=None):
    """(count, stride, extra bytes after the records) or None when data is not a component table.
    With size, data may be just the header of a file that long."""
    size = len(data) if size is None else size
    if len(data) < CR_HEADER:
        return None
    record_bytes, = struct.unpack_from("<Q", data, 8)
    count, = struct.unpack_from("<Q", data, 40)
    if count == 0:
        return (0, 0, size - CR_HEADER - record_bytes) if CR_HEADER + record_bytes <= size else None
    if count > size or not record_bytes or record_bytes % count or CR_HEADER + record_bytes > size:
        return None
    return count, record_bytes // count, size - CR_HEADER - record_bytes


def word_class(w):
    if w == 0:
        return "Z"
    if w < 0x10000:
        return "I"
    if w == 0xFFFFFFFF:
        return "M"
    exponent = (w >> 23) & 0xFF
    if exponent == 0xFF:
        return "N"
    return "F" if 0x60 <= exponent <= 0x9F else "H"


def records(data, count, stride):
    for i in range(count):
        start = CR_HEADER + i * stride
        yield data[start:start + stride]


class LayoutModel:
    """What every PC file of a type agrees on: stride, fixed header words, trailing bytes, per-column classes."""

    def __init__(self, stride, fixed, extra_zero, classes, samples, hash_cols):
        self.stride = stride
        self.fixed = fixed
        self.extra_zero = extra_zero
        self.classes = classes
        self.samples = samples
        self.hash_cols = hash_cols


def learn_model(pc_datas, pc_resolved):
    """A LayoutModel from the PC files, or (None, reason)."""
    if not pc_datas:
        return None, "no PC files"
    parsed = [cr_parse(d) for d in pc_datas]
    if any(p is None for p in parsed):
        return None, "not a component table on PC"
    strides = {p[1] for p in parsed if p[0]}
    if len(strides) != 1:
        return None, "no records on PC" if not strides else "PC strides disagree"
    stride = strides.pop()
    if stride % 4:
        return None, "stride not word-aligned"
    if stride > MAX_STRIDE:
        return None, "%d-byte records: not a component table" % stride
    fixed = {}
    for pos in CR_FIXED_WORDS:
        values = {struct.unpack_from("<I", d, pos)[0] for d in pc_datas}
        if len(values) == 1:
            fixed[pos] = values.pop()
    columns = stride // 4
    classes = [collections.Counter() for _ in range(columns)]
    resolved = [[0, 0] for _ in range(columns)]
    budget = MAX_COLUMN_RECORDS
    for data, (count, _, _) in zip(pc_datas, parsed):
        take = min(count, budget)
        budget -= take
        for rec in records(data, take, stride):
            for col, w in enumerate(struct.unpack("<%dI" % columns, rec)):
                classes[col][word_class(w)] += 1
            for col in range(0, columns - 1, 2):
                value, = struct.unpack_from("<Q", rec, col * 4)
                if value:
                    resolved[col][0] += 1
                    resolved[col][1] += value in pc_resolved
    sets = [{c for c in counter if c != "Z"} for counter in classes]
    samples = [sum(n for c, n in counter.items() if c != "Z") for counter in classes]
    hash_cols = [col for col, (seen, hit) in enumerate(resolved)
                 if seen >= MIN_COLUMN_SAMPLES and hit / seen >= HASH_COLUMN_PC_MIN]
    return LayoutModel(stride, fixed, all(p[2] == 0 for p in parsed), sets, samples, hash_cols), ""


def probe(model, quest_datas, quest_resolved, checks, ref="PC"):
    """(verdict, reason, conflict rate) of Quest files against a LayoutModel learned from `ref` (the PC files)."""
    evaluated = conflicts = 0
    budget = MAX_COLUMN_RECORDS
    hash_seen = collections.Counter()
    hash_hit = collections.Counter()
    for data in quest_datas:
        parsed = cr_parse(data)
        if parsed is None:
            return "FAIL", "not a component table", 0.0
        count, stride, extra = parsed
        if "stride" in checks:
            if count and stride != model.stride:
                return "FAIL", "stride %d, %s %d" % (stride, ref, model.stride), 0.0
            for pos, value in model.fixed.items():
                if struct.unpack_from("<I", data, pos)[0] != value:
                    return "FAIL", "header word +%d differs from every %s file" % (pos, ref), 0.0
            if model.extra_zero and extra:
                return "FAIL", "%d bytes after the records; %s has none" % (extra, ref), 0.0
        if not count or stride != model.stride:
            continue
        columns = stride // 4
        take = min(count, budget)
        budget -= take
        for rec in records(data, take, stride):
            if "columns" in checks:
                for col, w in enumerate(struct.unpack("<%dI" % columns, rec)):
                    if w == 0 or model.samples[col] < MIN_COLUMN_SAMPLES:
                        continue
                    evaluated += 1
                    conflicts += word_class(w) not in model.classes[col]
            for col in model.hash_cols:
                value, = struct.unpack_from("<Q", rec, col * 4)
                if value:
                    hash_seen[col] += 1
                    hash_hit[col] += value in quest_resolved
    rate = conflicts / evaluated if evaluated else 0.0
    if rate > COLUMN_CONFLICT_MAX:
        return "FAIL", "%.1f%% of words disagree with the %s column classes" % (100 * rate, ref), rate
    if "columns" in checks:
        for col in model.hash_cols:
            if hash_seen[col] and hash_hit[col] / hash_seen[col] < HASH_COLUMN_QUEST_MIN:
                return "FAIL", "hash column +%d resolves %d/%d on Quest" % (col * 4, hash_hit[col], hash_seen[col]), rate
    return "PASS", "", rate


def mutate_stride(data):
    parsed = cr_parse(data)
    if not parsed or not parsed[0]:
        return data
    count, stride, _ = parsed
    body = b"".join(rec + b"\0\0\0\0" for rec in records(data, count, stride))
    header = bytearray(data[:CR_HEADER])
    struct.pack_into("<Q", header, 8, count * (stride + 4))
    return bytes(header) + body + data[CR_HEADER + count * stride:]


def mutate_order(data):
    parsed = cr_parse(data)
    if not parsed or not parsed[0]:
        return data
    count, stride, _ = parsed
    body = b"".join(rec[4:] + rec[:4] for rec in records(data, count, stride))
    return data[:CR_HEADER] + body + data[CR_HEADER + count * stride:]


def load_sample(files):
    sample, total = [], 0
    for key in sorted(files)[:PROBE_MAX_FILES]:
        path, size = files[key]
        if size > PROBE_MAX_BYTES:
            continue
        if total + size > PROBE_SAMPLE_BYTES:
            break
        total += size
        sample.append(read_bytes(path))
    return sample


def looks_like_table(files):
    """Cheap pre-check on the first 56 bytes of every file, so texture folders are never read whole."""
    for path, size in files.values():
        if cr_parse(read_bytes(path, CR_HEADER), size) is None:
            return False
    return bool(files)


def layout_probes(pc, quest, keys, pc_resolved, quest_resolved, checks, mutant):
    models, reasons = {}, {}
    for key in keys:
        files = pc.types.get(key)
        if not quest.types.get(key):
            continue
        if not files:
            reasons[key] = "no PC files"
        elif not looks_like_table(files):
            reasons[key] = "not a component table on PC"
        else:
            model, reasons[key] = learn_model(load_sample(files), pc_resolved)
            if model:
                models[key] = model
    by_stride = collections.defaultdict(list)
    for key, model in models.items():
        by_stride[model.stride].append(key)
    rows = {}
    for key in keys:
        qfiles = quest.types.get(key)
        if not qfiles:
            continue
        model = models.get(key)
        if model is None:
            rows[key] = dict(model="none", stride="-", verdict="NO_MODEL", reason=reasons[key], rate=0.0,
                             hash_cols=0, mut_stride="-", mut_order="-", mut_foreign="-")
            continue
        qdatas = load_sample(qfiles)
        foreign_key = next((k for k in sorted(by_stride[model.stride]) if k != key), None)
        if mutant == "stride":
            qdatas = [mutate_stride(d) for d in qdatas]
        elif mutant == "order":
            qdatas = [mutate_order(d) for d in qdatas]
        elif mutant == "foreign":
            other = next((k for k in sorted(models) if models[k].stride != model.stride), None)
            if other:
                qdatas = load_sample(pc.types[other])
        verdict, reason, rate = probe(model, qdatas, quest_resolved, checks)

        def caught(datas):
            return "caught" if probe(model, datas, quest_resolved, checks)[0] == "FAIL" else "MISSED"

        has_records = any((cr_parse(d) or (0,))[0] for d in qdatas)
        rows[key] = dict(
            model="cr", stride=model.stride, verdict=verdict, reason=reason, rate=rate, hash_cols=len(model.hash_cols),
            mut_stride=caught([mutate_stride(d) for d in qdatas]) if has_records else "no-records",
            mut_order=caught([mutate_order(d) for d in qdatas]) if has_records else "no-records",
            mut_foreign=caught(load_sample(pc.types[foreign_key])) if foreign_key else "no-same-stride-type")
    return rows


# ---- twin census ----------------------------------------------------------------------------------------------

def probe_output(quest_roots, output_dir, checks=("stride", "columns")):
    """V5: [(verdict, type, reason)] for each type of our dumped tables, against a model of the Quest stock's tables."""
    stock = Corpus("Android", quest_roots)
    ours = Corpus("Android", [output_dir])
    verdicts = []
    for key in sorted(ours.types):
        name = ours.display.get(key, key)
        files = ours.types[key]
        stock_files = stock.types.get(key, {})
        if not stock_files:
            verdicts.append(("SKIP", name, "the Quest stock has no %s files to learn the layout from" % name))
            continue
        if not looks_like_table(stock_files):
            verdicts.append(("SKIP", name, "the Quest stock's files of this type are not component tables"))
            continue
        model, why = learn_model(load_sample(stock_files), set())
        if model is None:
            verdicts.append(("SKIP", name, "no layout model from the Quest stock: " + why))
            continue
        datas = [read_bytes(path) for path, _ in sorted(files.values())]
        verdict, reason, _ = probe(model, datas, set(), checks, ref="Quest stock")
        verdicts.append((verdict, name, reason or "stride %d, %d table(s)" % (model.stride, len(datas))))
    return verdicts


def _build_output_tree(root, arm):
    """A Quest stock type and our dump of it, laid out as quest_export_verify --dump-tables writes it."""
    refs = [0x1111111111111111 + i for i in range(4)]
    stock = root / "quest" / "48037dc70b0ecab2" / "CFooCRAndroid"
    stock.mkdir(parents=True)
    (stock / "0x4444444444444441.bin").write_bytes(_cr_table(_foo_rows(7, 12, refs), 32))
    (stock / "lvl_a_lowspec.bin").write_bytes(_cr_table(_foo_rows(3, 9, refs), 32))
    ours = _cr_table(_foo_rows(5, 11, refs), 32)
    if arm == "output-stride":
        ours = mutate_stride(ours)
    elif arm == "output-columns":
        ours = mutate_order(ours)
    out = root / "out" / "0000000000000000" / "CFooCRAndroid"
    out.mkdir(parents=True)
    (out / "0x5555555555555551.bin").write_bytes(ours)


def common_prefix(a, b):
    n, i, step = min(len(a), len(b)), 0, 4096
    while i + step <= n and a[i:i + step] == b[i:i + step]:
        i += step
    while i < n and a[i] == b[i]:
        i += 1
    return i


def common_suffix(a, b, limit):
    i, step = 0, 4096
    while i + step <= limit and a[len(a) - i - step:len(a) - i] == b[len(b) - i - step:len(b) - i]:
        i += step
    while i < limit and a[len(a) - 1 - i] == b[len(b) - 1 - i]:
        i += 1
    return i


def read_tail(path, size, limit):
    with open(path, "rb") as f:
        f.seek(max(0, size - limit))
        return f.read()


def field_diff(pp, ps, qp, qs, counters):
    """Adds one differing twin's difference to counters: where a grown file inserts bytes, or which words changed
    (record-relative in a component table). Only the first and last MB of a file are read."""
    a, b = read_bytes(pp, FIELD_DIFF_MAX_BYTES), read_bytes(qp, FIELD_DIFF_MAX_BYTES)
    if ps != qs:
        prefix = common_prefix(a, b)
        ta, tb = read_tail(pp, ps, FIELD_DIFF_MAX_BYTES), read_tail(qp, qs, FIELD_DIFF_MAX_BYTES)
        suffix = common_suffix(ta, tb, min(len(ta), len(tb), min(ps, qs) - prefix))
        counters["growth"]["delta=%+d at=+0x%x" % (qs - ps, prefix & ~3)] += 1
        counters["growth_tail"]["delta=%+d tail=%d" % (qs - ps, suffix)] += 1
        return
    table = cr_parse(a)
    stride = table[1] if table and table[1] else 0
    changed = 0
    for base in range(0, len(a), 64):
        if a[base:base + 64] == b[base:base + 64]:
            continue
        for off in range(base, min(base + 64, len(a)) - 3, 4):
            wa, wb = struct.unpack_from("<I", a, off)[0], struct.unpack_from("<I", b, off)[0]
            if wa != wb:
                changed += 1
                where = "rec+0x%x" % ((off - CR_HEADER) % stride) if stride and off >= CR_HEADER else "+0x%x" % off
                counters["word"][where] += 1
                counters["xor"]["xor=0x%08x" % (wa ^ wb)] += 1
    counters["words_changed"]["n=%d" % changed] += 1


def twin_census(pc, quest, keys):
    roster, diffs = {}, {}
    for key in keys:
        pfiles, qfiles = pc.types.get(key, {}), quest.types.get(key, {})
        shared = sorted(pfiles.keys() & qfiles.keys())
        row = dict(files_pc=len(pfiles), files_quest=len(qfiles), twins=len(shared), identical=0, samesize_diff=0,
                   size_diff=0)
        counters = collections.defaultdict(collections.Counter)
        sampled = 0
        for fk in shared:
            (pp, ps), (qp, qs) = pfiles[fk], qfiles[fk]
            if ps == qs and same_bytes(pp, qp):
                row["identical"] += 1
                continue
            row["size_diff" if ps != qs else "samesize_diff"] += 1
            if sampled < FIELD_DIFF_MAX_TWINS:
                sampled += 1
                field_diff(pp, ps, qp, qs, counters)
        roster[key] = row
        if counters:
            diffs[key] = counters
    return roster, diffs


def texture_formats(pc, quest):
    """Sidecar payload against the PC DDS header, and CPU-header word pairs, over cgtextureresource twins."""
    counts = collections.Counter()
    pfiles, qfiles = pc.types.get("cgtextureresource#gpu", {}), quest.types.get("cgtextureresource#gpu", {})
    for fk in sorted(pfiles.keys() & qfiles.keys()):
        (pp, ps), (_, qs) = pfiles[fk], qfiles[fk]
        head = read_bytes(pp, 148)
        if ps == 16 and qs == 16:
            counts[("sidecar", "16-byte stub on both")] += 1
            continue
        if not head.startswith(b"DDS ") or len(head) < 128:
            counts[("sidecar", "PC sidecar is not DDS")] += 1
            continue
        height, width = struct.unpack_from("<II", head, 12)
        mips = max(1, struct.unpack_from("<I", head, 28)[0])
        fourcc = head[84:88]
        if fourcc == b"DX10" and len(head) >= 148:
            fmt, payload = "dxgi%d" % struct.unpack_from("<I", head, 128)[0], ps - 148
        else:
            fmt, payload = fourcc.decode("latin-1").strip("\0") or "rgb", ps - 128
        texels = sum(max(1, width >> i) * max(1, height >> i) for i in range(mips))
        ratio = payload / qs if qs else 0.0
        counts[("sidecar", "pc=%s pc_over_quest=%.2f quest_bits_per_full_texel=%.2f"
                % (fmt, ratio, 8.0 * qs / texels if texels else 0.0))] += 1
    pfiles, qfiles = pc.types.get("cgtextureresource", {}), quest.types.get("cgtextureresource", {})
    pairs = collections.defaultdict(collections.Counter)
    for fk in sorted(pfiles.keys() & qfiles.keys()):
        a, b = read_bytes(pfiles[fk][0], 64), read_bytes(qfiles[fk][0], 64)
        for off in range(0, min(len(a), len(b)) - 3, 4):
            pairs[off][(struct.unpack_from("<I", a, off)[0], struct.unpack_from("<I", b, off)[0])] += 1
    for off in sorted(pairs):
        for (wa, wb), n in pairs[off].most_common(6):
            counts[("cpu+0x%02x" % off, "pc=%08x quest=%08x" % (wa, wb))] += n
    return counts


def level_coverage(pc, quest, keys):
    """Per Quest level stem: the PC level it stands for, and how many of that level's tables Quest carries."""
    def named(corpus):
        by_stem = collections.defaultdict(dict)
        for key in keys:
            for fk, (path, size) in corpus.types.get(key, {}).items():
                stem = fk.split("/", 1)[1]
                if not HEX_NAME.match(stem):
                    by_stem[stem][key] = (path, size)
        return by_stem
    pstems, qstems = named(pc), named(quest)
    rows = []
    for qs in sorted(qstems):
        base = qs[:-len("_lowspec")] if qs.endswith("_lowspec") else qs
        ps = base if base in pstems else None
        ptables, qtables = (pstems[ps] if ps else {}), qstems[qs]
        both = ptables.keys() & qtables.keys()
        same = sum(1 for k in both if ptables[k][1] == qtables[k][1] and same_bytes(ptables[k][0], qtables[k][0]))
        rows.append((qs, ps or "-", len(ptables), len(qtables), len(both), same,
                     "%.3f" % (len(both) / len(ptables)) if ptables else "-"))
    return rows, sorted(set(pstems) - {r[1] for r in rows})


# ---- hash rule ------------------------------------------------------------------------------------------------

def hash_rule(pc, quest, keys, pc_manifest, quest_manifest):
    def present(blob, h):
        return "-" if blob is None else ("yes" if blob.find(struct.pack("<Q", h)) >= 0 else "no")
    rows = []
    for key in keys:
        sidecar = key.endswith("#gpu")
        name = (pc.display.get(key) or quest.display.get(key)).replace("#gpu", "")
        hashes = []
        for platform, corpus, blob in (("Win10", pc, pc_manifest), ("Android", quest, quest_manifest)):
            if key.startswith("0x"):
                h = int(key, 16)
            else:
                h = rad_hash(name + platform + ("gpu" if sidecar else ""))
            hashes.append((h, present(blob, h), len(corpus.types.get(key, {}))))
        verdict = "OK"
        if key.startswith("0x"):
            verdict = "FAIL sidecar folder no type name explains"
        for (h, seen, files), platform in zip(hashes, PLATFORMS):
            if files and seen == "no":
                verdict = "FAIL %s hash missing from the raw manifest" % platform
        if pc_manifest is None or quest_manifest is None:
            verdict = verdict if verdict.startswith("FAIL") else "NOT-RUN (no manifest read)"
        rows.append((pc.display.get(key) or quest.display.get(key), "%016x" % hashes[0][0], hashes[0][1],
                     "%016x" % hashes[1][0], hashes[1][1], verdict))
    return rows


# ---- classification -------------------------------------------------------------------------------------------

def classify(key, row, probe_row):
    differs = row["samesize_diff"] + row["size_diff"]
    if row["files_pc"] and not row["files_quest"]:
        return "E1", "Q0 libr15 check, Q9", "no Quest files; E0/E1 split needs libr15 (NOT-RUN)"
    if not row["files_pc"]:
        return "GAP", "-", "Quest-only type"
    if differs:
        if key in TRANSFORM_OWNERS:
            return "T", TRANSFORM_OWNERS[key], ""
        if key in CARRY_ONLY:
            return "S", "Q3, Q9", ""
        return "GAP", "-", "twins differ and no packet owns the kind"
    verdict = probe_row["verdict"] if probe_row else "NO_MODEL"
    if verdict == "FAIL":
        return "LAYOUT_UNPROVEN", "-", "probe: " + probe_row["reason"]
    if row["twins"]:
        return "L", "Q9 retype", "%d/%d twins identical" % (row["identical"], row["twins"])
    if verdict == "PASS":
        weak = "" if probe_row["mut_order"] == "caught" else "; weak: a field-order shift is not visible"
        return "L-provisional", "Q0 gate (libr15 pending), Q9 retype", "zero twins; probe PASS" + weak
    return "LAYOUT_UNPROVEN", "-", "zero twins; probe " + (probe_row["reason"] if probe_row else "not run")


def run_census(pc_roots, quest_roots, pc_manifests, quest_manifests, checks=("stride", "columns", "hashrule"),
               mutant=None, verbose=False):
    started = time.monotonic()

    def phase(name):
        if verbose:
            print("census: %s at %.0f s" % (name, time.monotonic() - started), file=sys.stderr, flush=True)

    pc, quest = Corpus("Win10", pc_roots), Corpus("Android", quest_roots)
    phase("indexed")
    names = {pc.display[k] for k in pc.types} | {quest.display[k] for k in quest.types}
    names |= {n[:-len("Win10")] for _, n in inc_names() if n.endswith("Win10")}
    unresolved = pc.resolve_sidecars(names) + quest.resolve_sidecars(names)
    keys = sorted(set(pc.types) | set(quest.types))
    pool = name_pool_hashes()
    pc_resolved, quest_resolved = pc.roster() | pool, quest.roster() | pool
    roster, diffs = twin_census(pc, quest, keys)
    phase("twins compared")
    probes = layout_probes(pc, quest, keys, pc_resolved, quest_resolved, checks, mutant)
    phase("layout probed")
    pc_manifest = manifest_bytes(pc_manifests)
    quest_manifest = manifest_bytes(quest_manifests)
    inc_only = sorted({n[:-len("Win10")].lower(): n[:-len("Win10")] for _, n in inc_names()
                       if n.endswith("Win10")}.items())
    hash_keys = keys + [k for k, _ in inc_only if k not in pc.types and k not in quest.types]
    for key, name in inc_only:
        pc.display.setdefault(key, name)
    hashes = hash_rule(pc, quest, hash_keys, pc_manifest, quest_manifest)
    if "hashrule" not in checks:
        hashes = [r[:5] + ("OK",) for r in hashes]
    inc_bad = [n for h, n in inc_names() if rad_hash(n) != h]
    classes = {k: classify(k, roster[k], probes.get(k)) for k in keys}
    phase("hash rule checked")
    return dict(pc=pc, quest=quest, keys=keys, roster=roster, diffs=diffs, probes=probes, hashes=hashes,
                classes=classes, unresolved=unresolved, inc_bad=inc_bad, textures=texture_formats(pc, quest),
                levels=level_coverage(pc, quest, keys))


# ---- output ---------------------------------------------------------------------------------------------------

PREAMBLE = "# generated by tools/quest_census.py from the user's corpora; describes game files: never commit\n"


def write_tsv(path, header, rows):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(PREAMBLE + "\t".join(header) + "\n")
        for row in rows:
            f.write("\t".join(str(c) for c in row) + "\n")


def write_outputs(result, out):
    out.mkdir(parents=True, exist_ok=True)
    pc, quest, keys = result["pc"], result["quest"], result["keys"]
    show = lambda k: pc.display.get(k) or quest.display.get(k)
    write_tsv(out / "roster.tsv",
              ("type", "files_pc", "files_quest", "twins", "identical", "samesize_diff", "size_diff", "class", "owner",
               "note"),
              [(show(k),) + tuple(result["roster"][k].values()) + result["classes"][k] for k in keys])
    write_tsv(out / "layout_probe.tsv",
              ("type", "twins", "model", "stride", "verdict", "reason", "column_conflict_rate", "hash_columns",
               "mutant_stride", "mutant_order", "mutant_foreign_same_stride"),
              [(show(k), result["roster"][k]["twins"], p["model"], p["stride"], p["verdict"], p["reason"] or "-",
                "%.4f" % p["rate"], p["hash_cols"], p["mut_stride"], p["mut_order"], p["mut_foreign"])
               for k, p in sorted(result["probes"].items())])
    write_tsv(out / "field_diff.tsv", ("type", "aspect", "value", "count"),
              [(show(k), aspect, value, n) for k in sorted(result["diffs"])
               for aspect, counter in sorted(result["diffs"][k].items()) for value, n in counter.most_common(16)])
    write_tsv(out / "texture_formats.tsv", ("aspect", "value", "count"),
              [(a, v, n) for (a, v), n in sorted(result["textures"].items())])
    level_rows, pc_only = result["levels"]
    write_tsv(out / "levels.tsv",
              ("quest_level", "pc_level", "tables_pc", "tables_quest", "tables_both", "identical_both", "coverage"),
              level_rows + [("-", s, "-", "-", "-", "-", "PC only") for s in pc_only])
    write_tsv(out / "hash_rule.tsv",
              ("type", "win10_hash", "in_pc_manifest", "android_hash", "in_quest_manifest", "verdict"),
              result["hashes"])
    (out / "libr15_check.txt").write_text(
        "NOT-RUN: the libr15 reference was unreachable when this census ran. E1 types stay refused, zero-twin types\n"
        "stay L-provisional, and E0 (engine-absent) cannot be told apart from E1.\n", encoding="utf-8")
    (out / "summary.txt").write_text(summary(result), encoding="utf-8")


def summary(result):
    keys, classes, hashes = result["keys"], result["classes"], result["hashes"]
    show = lambda k: result["pc"].display.get(k) or result["quest"].display.get(k)
    lines = ["types %d (PC buckets %d, Quest buckets %d)" % (len(keys), len(result["pc"].buckets),
                                                              len(result["quest"].buckets))]
    for cls, n in sorted(collections.Counter(c[0] for c in classes.values()).items()):
        lines.append("class %-16s %d" % (cls, n))
    verdicts = collections.Counter(r[5].split(" ")[0] for r in hashes)
    lines.append("hash rule: " + ", ".join("%s %d" % kv for kv in sorted(verdicts.items())))
    lines += ["hash rule failure: %s: %s" % (r[0], r[5]) for r in hashes if r[5].startswith("FAIL")]
    lines.append("corpus_type_names.inc rows whose hash is not rad_hash(name): %d" % len(result["inc_bad"]))
    lines.append("unresolved sidecar folders: %d" % len(result["unresolved"]))
    zero = [k for k in keys if result["roster"][k]["files_quest"] and not result["roster"][k]["twins"]]
    lines.append("zero-twin types with Quest files: %d" % len(zero))
    lines += ["  %s: %s (%s)" % (show(k), classes[k][0], classes[k][2]) for k in zero]
    gaps = [k for k in keys if classes[k][0] in GAP_CLASSES]
    lines.append("known gaps (owner column empty): %d" % len(gaps))
    lines += ["  %s: %s (%s)" % (show(k), classes[k][0], classes[k][2]) for k in gaps]
    return "\n".join(lines) + "\n"


# ---- self-test ------------------------------------------------------------------------------------------------

def _cr_table(rows, stride):
    header = bytearray(CR_HEADER)
    struct.pack_into("<Q", header, 8, len(rows) * stride)
    struct.pack_into("<I", header, 28, 1)
    struct.pack_into("<Q", header, 40, len(rows))
    return bytes(header) + b"".join(rows)


def _foo_rows(seed, n, refs):
    """32-byte records: three floats, a small index, a u64 resource reference, a float weight, a zero word."""
    return [struct.pack("<fffIQfI", seed + i * 1.5, -2.0 - i, 0.25 * (i + 1), i + 1, refs[i % len(refs)], 1.0 + i, 0)
            for i in range(n)]


def _manifest(hashes):
    raw = b"".join(struct.pack("<Q", h) for h in hashes)
    frame = zstd.compress(raw)
    return b"ZSTD" + struct.pack("<IQQ", 0x10, len(raw), len(frame)) + frame


def _build_tree(root, arm):
    bucket = "48037dc70b0ecab2"
    refs = [0x1111111111111111 + i for i in range(4)]
    files = {}
    for platform in PLATFORMS:
        side = "pc" if platform == "Win10" else "quest"
        for r in refs:
            files[(side, "CBarResource" + platform, "0x%016X.bin" % r)] = b"bar" + struct.pack("<Q", r)
        files[(side, "CGMaterialResource" + platform, "0x2222222222222222.bin")] = \
            b"m" * 64 + (b"q" * 8 if platform == "Android" else b"")
    for i, stem in enumerate(("0x3333333333333331.bin", "lvl_a.bin", "lvl_b.bin")):
        files[("pc", "CFooCRWin10", stem)] = _cr_table(_foo_rows(i, 10 + i, refs), 32)
    files[("pc", "CQuxCRWin10", "lvl_a.bin")] = _cr_table([struct.pack("<6I", *range(1, 7))] * 9, 24)
    files[("pc", "CPcOnlyCRWin10", "lvl_a.bin")] = _cr_table([b"\1" * 16], 16)
    quest_foo = [_cr_table(_foo_rows(7, 12, refs), 32), _cr_table(_foo_rows(3, 9, refs), 32)]
    if arm == "stride":
        quest_foo[1] = mutate_stride(quest_foo[1])
    elif arm == "order":
        quest_foo[1] = mutate_order(quest_foo[1])
    elif arm == "foreign":
        quest_foo[1] = files[("pc", "CQuxCRWin10", "lvl_a.bin")]
    elif arm == "unowned":
        files[("quest", "CBarResourceAndroid", "0x%016X.bin" % refs[0])] = b"bar!" + b"\0" * 7
    files[("quest", "CFooCRAndroid", "0x4444444444444441.bin")] = quest_foo[0]
    files[("quest", "CFooCRAndroid", "lvl_a_lowspec.bin")] = quest_foo[1]
    for (side, tdir, name), data in files.items():
        path = root / side / bucket / tdir / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    for side, platform in (("pc", "Win10"), ("quest", "Android")):
        types = sorted({t for s, t, _ in files if s == side})
        if arm == "hashrule" and side == "quest":
            types.remove("CFooCRAndroid")
        (root / (side + "_man")).mkdir()
        (root / (side + "_man") / bucket).write_bytes(_manifest([rad_hash(t) for t in types]))


def self_test(disabled):
    if zstd is None:
        print("FAIL self-test needs Python 3.14 (compression.zstd) to build its synthetic manifests")
        return 1
    checks = tuple(c for c in ("stride", "columns", "hashrule") if c not in disabled)
    expectations = {
        None: lambda r: (r["classes"]["cfoocr"][0] == "L-provisional" and r["classes"]["cbarresource"][0] == "L"
                         and r["classes"]["cgmaterialresource"][:2] == ("T", "Q6")
                         and r["roster"]["cgmaterialresource"]["size_diff"] == 1
                         and r["classes"]["cpconlycr"][0] == "E1"
                         and r["probes"]["cfoocr"]["mut_stride"] == "caught"
                         and r["probes"]["cfoocr"]["mut_order"] == "caught"
                         and all(h[5] == "OK" for h in r["hashes"])),
        "stride": lambda r: r["classes"]["cfoocr"][0] == "LAYOUT_UNPROVEN",
        "order": lambda r: r["classes"]["cfoocr"][0] == "LAYOUT_UNPROVEN",
        "foreign": lambda r: r["classes"]["cfoocr"][0] == "LAYOUT_UNPROVEN",
        "hashrule": lambda r: any(h[0] == "CFooCR" and h[5].startswith("FAIL Android") for h in r["hashes"]),
        "unowned": lambda r: r["classes"]["cbarresource"][0] == "GAP",
    }
    failures = 0
    for arm, expect in expectations.items():
        with tempfile.TemporaryDirectory(prefix="quest_census_selftest_") as tmp:
            root = Path(tmp)
            _build_tree(root, arm)
            result = run_census([root / "pc"], [root / "quest"], root / "pc_man", root / "quest_man", checks)
            ok = expect(result)
        label = "clean tree classifies" if arm is None else "mutant %s is refused" % arm
        print(("PASS  " if ok else "FAIL  ") + label)
        failures += not ok
    probe_checks = tuple(c for c in checks if c != "hashrule")
    for arm, want in ((None, "PASS"), ("output-stride", "FAIL"), ("output-columns", "FAIL")):
        with tempfile.TemporaryDirectory(prefix="quest_census_selftest_") as tmp:
            root = Path(tmp)
            _build_output_tree(root, arm)
            verdicts = probe_output([root / "quest"], root / "out", probe_checks)
        ok = len(verdicts) == 1 and verdicts[0][0] == want
        label = "V5 --probe-output passes our clean table" if arm is None else "V5 --probe-output refuses mutant %s" % arm
        print(("PASS  " if ok else "FAIL  ") + label + ("" if ok else ": %r" % (verdicts,)))
        failures += not ok
    print("QUEST CENSUS SELFTEST " + ("PASS" if not failures else "FAIL (%d)" % failures))
    return 1 if failures else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--pc", action="append", help="PC extract (a bucket folder or its parent); default ECHO_CORPUS")
    parser.add_argument("--quest", action="append", help="Quest extract; default ECHO_QUEST_CORPUS")
    parser.add_argument("--pc-manifests", help="PC manifests folder (raw, ZSTD-wrapped)")
    parser.add_argument("--quest-manifests", help="Quest manifests folder (raw, ZSTD-wrapped)")
    parser.add_argument("--out", help="output folder; default %%LOCALAPPDATA%%/EchoConstruct/cache/quest")
    parser.add_argument("--mutant", choices=("stride", "order", "foreign"),
                        help="corrupt every Quest table in memory first; every probed type must then FAIL")
    parser.add_argument("--probe-output", help="V5: probe the tables quest_export_verify --dump-tables wrote here")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--self-test-disable", action="append", default=[], choices=("stride", "columns", "hashrule"),
                        help="switch a check off; the self-test must then fail")
    args = parser.parse_args()
    if args.self_test:
        return self_test(set(args.self_test_disable))
    pc_roots = args.pc or ([os.environ["ECHO_CORPUS"]] if os.environ.get("ECHO_CORPUS") else [])
    quest_roots = args.quest or ([os.environ["ECHO_QUEST_CORPUS"]] if os.environ.get("ECHO_QUEST_CORPUS") else [])
    if args.probe_output:
        if not quest_roots:
            parser.error("--probe-output needs --quest (or ECHO_QUEST_CORPUS)")
        if not Path(args.probe_output).is_dir():
            print("FAIL V5 layout: %s is not a folder" % args.probe_output)
            return 1
        verdicts = probe_output(quest_roots, args.probe_output)
        for verdict, name, reason in verdicts:
            print("%s V5 layout: %s: %s" % (verdict, name, reason))
        if not verdicts:
            print("FAIL V5 layout: no component tables under %s; write them with quest_export_verify --dump-tables" % args.probe_output)
            return 1
        return 1 if any(v[0] == "FAIL" for v in verdicts) else 0
    if not pc_roots or not quest_roots:
        parser.error("needs --pc and --quest (or ECHO_CORPUS and ECHO_QUEST_CORPUS)")
    out = Path(args.out) if args.out else Path(os.environ.get("LOCALAPPDATA", tempfile.gettempdir())) / "EchoConstruct" / "cache" / "quest"
    inputs = [Path(p).resolve() for p in pc_roots + quest_roots + [args.pc_manifests, args.quest_manifests] if p]
    if any(out.resolve() == p or p in out.resolve().parents for p in inputs):
        parser.error("--out lies inside a corpus; the corpora are read-only")
    result = run_census(pc_roots, quest_roots, args.pc_manifests, args.quest_manifests, mutant=args.mutant,
                        verbose=True)
    write_outputs(result, out)
    sys.stdout.write(summary(result))
    print("tables written to %s" % out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
