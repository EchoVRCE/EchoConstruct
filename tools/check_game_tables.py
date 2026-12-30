"""Fails a shipped binary that embeds values from the game-derived tables tools/package/game_derived.txt keeps out of
the release: the stock script graphs' literal ids (data/scripts/imported/*.graph, rlit rows) and the stock script
positions and actor ids (data/scripts/home_pairs.tsv). Each 64-bit id is searched as 8 little-endian bytes at every
offset, each literal position as its three float32s in a row. The kit anchors, template placements and light-solver
values (data/kits, data/templates: kept for the tests, generated on the user's PC by the release; data/solved_lighting:
shipped only at bake/solved_lighting, which tools/check_package.ps1 allow-lists) join the positions, and --text
finds any of them in a text file as three numbers in a row. --text also
fails a written coordinate, "(x, y, z)" with a component that is not a round number, whether or not it is in a table
here: evidence prose copied from a stock level ("goal at (2.5,0.13,-17.42)") rounds the value, so no needle matches it.
The binaries
are not searched for the light values: a light's colour and intensity in a row (0.6 0.7733425 1) are as likely
in a compiler's float constant pool as in a copied table, and the release builds no light table into code.
tools/package/game_tables_allow.txt lists ids a binary may hold, each with its reason.

    python tools/check_game_tables.py <binary>...      prints "FAIL game table value in <binary>: ..." per hit, exit 1
    python tools/check_game_tables.py --text <file>... the same for stock positions and values written as text, and
                                                       for any written coordinate tuple (see coordinate_hits)
    python tools/check_game_tables.py --self-test      plants an id, a position and a kit anchor into clean data
    python tools/check_game_tables.py --needle         prints one id no binary may hold (check_package's planted arm)
    python tools/check_game_tables.py --value-needle   prints one kit anchor value as text (the same, for text files)
"""
import re
import struct
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
GRAPHS = REPO / "data" / "scripts" / "imported"
HOME_PAIRS = REPO / "data" / "scripts" / "home_pairs.tsv"
ALLOW = REPO / "tools" / "package" / "game_tables_allow.txt"
KITS = REPO / "data" / "kits"
TEMPLATES = REPO / "data" / "templates"
SOLVED = REPO / "data" / "solved_lighting"
NUMBER = re.compile(r"[-+]?(?:[0-9]+[.][0-9]*|[.][0-9]+|[0-9]+)(?:[eE][-+]?[0-9]+)?")
PARENTHESISED = re.compile(r"\(([-+0-9.eE|, \t]{5,160})\)")   # numbers and separators only: a coordinate, not prose
NOT_A_FLOAT = b"\xff\xff\xff\xff"   # a NaN pattern no needle holds


def f32(text):
    try:
        return struct.pack("<f", float(text))
    except (OverflowError, ValueError):
        return NOT_A_FLOAT


def names_a_value(xyz):
    """A triple a table copied from a stock level, not a constant any code or table may hold: at most one zero,
    and not every component a multiple of one half (room bounds, unit vectors, small integers)."""
    if sum(c == bytes(4) for c in (xyz[0:4], xyz[4:8], xyz[8:12])) >= 2 or NOT_A_FLOAT in (xyz[0:4], xyz[4:8], xyz[8:12]):
        return False
    return any(not (2 * v).is_integer() for v in struct.unpack("<3f", xyz))


def value_triples(fields):
    packed = [f32(f) for f in fields if NUMBER.fullmatch(f)]
    for i in range(len(packed) - 2):
        xyz = packed[i] + packed[i + 1] + packed[i + 2]
        if names_a_value(xyz):
            yield xyz


def load_stock_values(positions, light_values):
    """The kit anchors, template placements and light-solver values the checkout keeps for its tests and the
    release regenerates on the user's PC (ui/generated_content): none may reappear in a shipped file."""
    tables = [(KITS, ("anchor",)), (TEMPLATES, ("entry", "kit", "box"))]
    if light_values:
        tables.append((SOLVED, ("light", "sky", "derived")))
    for folder, kinds in tables:
        for table in sorted(folder.glob("*.tsv")):
            for line in table.read_text(encoding="utf-8").splitlines():
                fields = line.split("\t")
                if fields[0] in kinds:
                    for xyz in value_triples(fields[1:]):
                        positions.setdefault(xyz, f"{folder.name}/{table.name} {fields[0]}")


def text_hits(text, positions):
    packed = [f32(n) for n in NUMBER.findall(text)]
    hits = []
    for i in range(len(packed) - 2):
        xyz = packed[i] + packed[i + 1] + packed[i + 2]
        if xyz in positions:
            hits.append(f"values {struct.unpack('<3f', xyz)} ({positions[xyz]})")
    return hits


def coordinate_hits(text):
    """Three numbers in one pair of parentheses that name a place by names_a_value's rule: "(-3.0,0.07,2.14)" and
    "(0.18|0|-0.18,-42.38,41.14)" fail, "(0, 0, 1)" and "(0.5, 1, -2)" pass. Shipped text has no reason to write a
    position: kits and templates are made on the user's PC."""
    hits = []
    for group in PARENTHESISED.finditer(text):
        for xyz in value_triples(NUMBER.findall(group.group(1))):
            hits.append(f"coordinate ({group.group(1).strip()})")
            break
    return hits


def check_text(paths):
    ids, positions = load_needles(light_values=True)
    failed = 0
    for path in paths:
        text = Path(path).read_text(encoding="utf-8", errors="replace")
        hits = text_hits(text, positions) + coordinate_hits(text)
        for hit in hits[:5]:
            print(f"FAIL game table value in {path}: {hit}")
        failed += bool(hits)
    if not failed:
        print(f"ok   {len(paths)} text files: no coordinate and none of {len(positions)} stock positions and values")
    return 1 if failed else 0


def parse_u64(text):
    text = text.lstrip("#")
    if not 9 <= len(text) <= 16:   # a 32-bit value is too common in code to name a table row
        return None
    try:
        value = int(text, 16)
    except ValueError:
        return None
    return None if value == 0xFFFFFFFFFFFFFFFF else value   # the "none" sentinel every format uses


def load_needles(light_values=False):
    ids = {}        # u64 -> where it came from
    positions = {}  # (x, y, z) float32 bytes -> where it came from
    for graph in sorted(GRAPHS.glob("*.graph")):
        for line in graph.read_text(encoding="utf-8").splitlines():
            fields = line.split("\t")
            if fields[0] == "rlit" and len(fields) >= 6:
                value = parse_u64(fields[-1])
                if value is not None:
                    ids.setdefault(value, f"{graph.name} rlit {fields[3]}")
    header = None
    home_pairs = HOME_PAIRS.read_text(encoding="utf-8").splitlines() if HOME_PAIRS.exists() else []
    for line in home_pairs:
        if line.startswith("#"):
            continue
        fields = line.split("\t")
        if header is None:
            header = fields
            continue
        row = dict(zip(header, fields))
        for column in ("host", "asset", "moved_actor"):
            value = parse_u64(row.get(column, ""))
            if value is not None:
                ids.setdefault(value, f"home_pairs.tsv {column} ({row['level']})")
        try:
            xyz = struct.pack("<3f", float(row["x"]), float(row["y"]), float(row["z"]))
        except (KeyError, ValueError):
            continue
        # An offset along one axis, (0, 0.01, 0), is a constant any code may hold; a position names a place.
        if sum(c == bytes(4) for c in (xyz[0:4], xyz[4:8], xyz[8:12])) < 2:
            positions.setdefault(xyz, f"home_pairs.tsv position ({row['level']} {row['node']})")
    load_stock_values(positions, light_values)
    return ids, positions


def load_allow():
    allowed = set()
    if not ALLOW.exists():
        return allowed
    for line in ALLOW.read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        allowed.add(int(line.split("\t", 1)[0], 16))
    return allowed


def words_at_every_offset(blob):
    words = set()
    for offset in range(8):
        usable = (len(blob) - offset) // 8 * 8
        words.update(v for (v,) in struct.iter_unpack("<Q", blob[offset:offset + usable]))
    return words


def find_hits(blob, ids, positions, allowed):
    hits = []
    words = words_at_every_offset(blob)
    for value in sorted(words.intersection(ids)):
        if value not in allowed:
            hits.append(f"{value:016x} ({ids[value]})")
    lead = {}   # several needles can share their first two floats (a quaternion's 0, 1)
    for xyz in positions:
        lead.setdefault(struct.unpack("<Q", xyz[:8])[0], []).append(xyz)
    for value in sorted(words.intersection(lead)):
        for xyz in lead[value]:
            if xyz in blob:
                hits.append(f"position {struct.unpack('<3f', xyz)} ({positions[xyz]})")
    return hits


def check(paths):
    if not HOME_PAIRS.exists() and not any(GRAPHS.glob("*.graph")):
        # The public repo leaves these tables out (tools/make_public_repo.ps1), so a build from it cannot embed them.
        print("ok   game tables: this source tree holds none of the game-derived tables, so no binary built from it embeds them")
        return 0
    ids, positions = load_needles()
    if not ids or not positions:
        print(f"FAIL game tables: no needles read ({len(ids)} ids, {len(positions)} positions) from {GRAPHS} and {HOME_PAIRS}")
        return 1
    allowed = load_allow()
    failed = 0
    for path in paths:
        hits = find_hits(Path(path).read_bytes(), ids, positions, allowed)
        for hit in hits[:5]:
            print(f"FAIL game table value in {Path(path).name}: {hit}")
        if len(hits) > 5:
            print(f"FAIL game table value in {Path(path).name}: {len(hits) - 5} more")
        failed += bool(hits)
        if not hits:
            print(f"ok   {Path(path).name}: none of {len(ids)} ids and {len(positions)} positions")
    return 1 if failed else 0


def self_test():
    ids, positions = load_needles()
    allowed = load_allow()
    clean = bytes(range(256)) * 64
    planted_id = next(v for v in sorted(ids) if v not in allowed)
    planted_xyz = next(iter(sorted(positions)))
    cases = {
        "clean": (clean, 0),
        "id at an odd offset": (clean[:3] + struct.pack("<Q", planted_id) + clean, 1),
        "position": (clean[:5] + planted_xyz + clean, 1),
        "allowed id": (clean + b"".join(struct.pack("<Q", v) for v in sorted(allowed)), 0),
    }
    bad = 0
    for name, (blob, want) in cases.items():
        got = len(find_hits(blob, ids, positions, allowed))
        ok = got == want
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} self-test {name}: {got} hit(s), want {want}")
    text_cases = {"clean text": ("anchor 0 0 0 1 0.5 -3 2", 0)}
    coordinate_cases = {
        "written coordinate": ("goal actor world position (2.5,0.13,-17.42)", 1),
        "coordinate with a range": ("owners at (0.18|0|-0.18,-42.38,41.14)", 1),
        "unit vector": ("normal (0, 0, 1) and scale (0.5, 1, -2)", 0),
        "prose in parentheses": ("(5/5 rows, 0.16 m from the owner)", 0),
    }
    for name, (text, want) in coordinate_cases.items():
        got = len(coordinate_hits(text))
        ok = got == want
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} self-test {name}: {got} hit(s), want {want}")
    for label, prefix in (("kit anchor", "kits/"), ("stock script position", "home_pairs.tsv")):
        value = next((xyz for xyz, where in sorted(positions.items()) if where.startswith(prefix)), None)
        if value is None:
            bad += 1
            print(f"FAIL self-test: no {label} among the needles")
            continue
        text_cases[f"{label} in text"] = ("x = " + ", ".join(f"{v:.9g}" for v in struct.unpack("<3f", value)), 1)
    for name, (text, want) in text_cases.items():
        got = len(text_hits(text, positions))
        ok = got == want
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} self-test {name}: {got} hit(s), want {want}")
    print(f"GAME TABLES SELFTEST {'PASS' if not bad else 'FAIL'} ({len(ids)} ids, {len(positions)} positions)")
    return 1 if bad else 0


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        sys.exit(self_test())
    if sys.argv[1:2] == ["--text"]:
        names = sys.argv[2:]
        if names[:1] == ["--list"]:   # a file of names: a package holds too many for one command line
            names = Path(names[1]).read_text(encoding="utf-8").splitlines()
        sys.exit(check_text(names))
    if sys.argv[1:] == ["--value-needle"]:
        kit_values = sorted(xyz for xyz, where in load_needles()[1].items() if where.startswith("kits/"))
        print(" ".join(f"{v:.9g}" for v in struct.unpack("<3f", kit_values[0])))
        sys.exit(0)
    if sys.argv[1:] == ["--needle"]:
        allowed = load_allow()
        print(f"{next(v for v in sorted(load_needles()[0]) if v not in allowed):016x}")
        sys.exit(0)
    if not sys.argv[1:]:
        print(__doc__)
        sys.exit(2)
    sys.exit(check(sys.argv[1:]))
