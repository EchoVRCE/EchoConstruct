"""Checks a format-2 .kfclvl against kfclvl_format.hpp with Python's own zip, JSON, SHA-256 and
rad_hash, independently of the miniz writer that produced it. A file of any other format is refused
with the loader's sentence (kfclvl::format2::wrong_format_sentence).

    python tools/echo_play/check_kfclvl.py [--reference <source.kfclvl>] <file.kfclvl> [...]
    python tools/echo_play/check_kfclvl.py --self-test [<corpus>]   (the shaderset-row check on stock models)

Needs Python 3.14+ (compression.zstd) or, on older Pythons, the zstandard package (zstd_compat.py).

It also checks the level resources inside the package (kfclvl_refs.py). With --reference, a map whose
resources still name actors the reference has but this map deleted is reported by type.
"""
import hashlib
import json
import os
import re
import struct
import sys
import zipfile
import zstd_compat as zstd

import kfclvl_refs

KEYS = ["format", "name", "level_hash", "parent", "parent_hash", "gametypes", "author", "version",
        "loader_min", "loader_max", "replaces_stock", "clone_source_hash", "adds", "overrides",
        "config_redirects", "scripts", "members", "thumbnail"]
FORMAT = 2
MAX_CONFIG_REDIRECTS = 4
TEXTURE_PACKFILE_TYPES = {"RawTexturePackfileWin10", "RawTexturePackfileWin10_cache"}
HEX16 = re.compile(r"^[0-9a-f]{16}$")
HEX64 = re.compile(r"^[0-9a-f]{64}$")
ROSTER = os.path.join(os.path.dirname(__file__), "..", "..", "registry", "level_roster.tsv")

_MASK = (1 << 64) - 1
_RAD_POLY = 0x95AC9329AC4BC9B5   # SR-HASH-RADHASH; the table and the fold are rebuilt here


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


def hex16(value):
    return "%016x" % value


def roster_hashes():
    """rad_hash -> name for every stock level; each row's hash is re-derived from its name."""
    levels = {}
    with open(ROSTER, encoding="utf-8") as f:
        for line in f:
            cells = line.rstrip("\r\n").split("\t")
            if line.startswith("#") or len(cells) < 2 or not cells[0].startswith("0x"):
                continue
            if int(cells[0], 16) != rad_hash(cells[1]):
                raise ValueError("roster row does not hash to its name: " + line.strip())
            levels[hex16(rad_hash(cells[1]))] = cells[1]
    return levels


def wrong_format_sentence(file, fmt):
    if fmt < FORMAT:
        return ("%s was made by an older editor (format %d). Open its project in EchoConstruct and export it again; "
                "this game's map loader reads format 2 only." % (file, fmt))
    return "%s was made by a newer editor (format %d). Update EchoMapLoader.dll; this one reads format 2 only." % (file, fmt)


def check(path, stock_levels, keys, reference_ids=frozenset()):
    problems = []
    warnings, notes = [], []
    with zipfile.ZipFile(path) as z:
        infos = z.infolist()
        names = [i.filename for i in infos]
        manifest = json.loads(z.read("manifest.json").decode("utf-8"))
        if manifest.get("format") != FORMAT:
            print("FAIL %s: %s" % (path, wrong_format_sentence(os.path.basename(path), int(manifest.get("format", 0)))))
            return False
        bad = z.testzip()
        if bad:
            problems.append("CRC mismatch in " + bad)
        if names[0] != "manifest.json":
            problems.append("manifest.json is not the first member")
        overlay = [n for n in names if n.startswith("overlay/")]
        if overlay != sorted(overlay):
            problems.append("overlay members are not sorted")
        for i in infos:
            if i.compress_type not in (0, 8):
                problems.append("method %d on %s" % (i.compress_type, i.filename))
            if i.extra or i.comment or i.flag_bits & ~0x8:
                problems.append("extra field, comment, UTF-8 or encryption flag on " + i.filename)

        limits = manifest.get("engine_limits")
        submode = manifest.get("submode")
        expected = KEYS + (["submode"] if submode is not None else []) + (["engine_limits"] if limits is not None else []) + [k for k in ("made_with", "server_file_sha256") if k in manifest]
        if submode is not None and submode not in ("payload", "capture_point"):
            problems.append("submode is not payload or capture_point: %r" % (submode,))
        if list(manifest) != expected:
            problems.append("manifest keys differ from the format: %s" % list(manifest))
        if limits is not None and (sorted(limits) != ["physics_zone_stack_mb", "stack_max_allocs", "thread_scratch_mb"]
                                   or not all(isinstance(v, int) and v >= 0 for v in limits.values())
                                   or not any(limits.values())):
            problems.append("engine_limits is not three non-negative integers with one set: %s" % limits)

        name = manifest["name"]
        if manifest["level_hash"] != hex16(rad_hash(name)):
            problems.append("level_hash is not rad_hash(name)")
        api = 3 if any("kind" in s for s in manifest["scripts"]) else 2
        if manifest["loader_min"] != api or manifest["loader_max"] != api:
            problems.append("loader_min/loader_max are not %d" % api)
        if manifest["replaces_stock"] != (manifest["level_hash"] in stock_levels):
            problems.append("replaces_stock is %s but the name %s a stock level" % (
                manifest["replaces_stock"], "is" if manifest["level_hash"] in stock_levels else "is not"))
        if manifest["parent"] == "":
            if manifest["parent_hash"] != "0" * 16 or not manifest["replaces_stock"]:
                problems.append("only a replacement of the root has no parent")
        elif manifest["parent_hash"] != hex16(rad_hash(manifest["parent"])) or manifest["parent_hash"] not in stock_levels:
            problems.append("parent_hash is not rad_hash of a stock parent")
        clone = manifest["clone_source_hash"]
        if clone != "0" * 16 and clone not in stock_levels:
            problems.append("clone_source_hash is neither zero nor a stock level")

        listed = [m["path"] for m in manifest["members"]]
        if listed != names[1:]:
            problems.append("members[] does not list the archive's members in order")
        for m in manifest["members"]:
            data = z.read(m["path"])
            if len(data) != m["size"] or hashlib.sha256(data).hexdigest() != m["sha256"]:
                problems.append("size/sha256 mismatch for " + m["path"])

        adds = manifest["adds"]
        if adds is None:
            problems.append("adds is null (format 2 never writes null)")
            adds = {"package": "", "parts": 0, "rows": []}
        add_keys = [(int(r["type"], 16), int(r["name"], 16)) for r in adds["rows"]]
        if add_keys != sorted(add_keys):
            problems.append("adds rows not sorted")
        if not all(HEX64.match(r["sha256"]) for r in adds["rows"]):
            problems.append("adds row sha256 malformed")
        if adds["rows"]:
            if adds["package"] != hex16(rad_hash(name)) or adds["parts"] < 1:
                problems.append("adds package header malformed")
            if "overlay/pkg/rad15/win10/manifests/" + adds["package"] not in names:
                problems.append("adds manifest member missing")
            for part in range(adds["parts"]):
                if "overlay/pkg/rad15/win10/packages/%s_%d" % (adds["package"], part) not in names:
                    problems.append("adds package part %d missing" % part)

        add_set = set(add_keys)
        override_keys = [(int(o["type"], 16), int(o["name"], 16)) for o in manifest["overrides"]]
        if override_keys != sorted(override_keys):
            problems.append("overrides not sorted")
        for o in manifest["overrides"]:
            alias = hex16(rad_hash("%s/override/%s" % (name, o["name"])))
            if o["alias"] != alias:
                problems.append("override %s.%s: alias %s is not rad_hash(\"%s/override/%s\")" % (o["type"], o["name"], o["alias"], name, o["name"]))
            if (int(o["type"], 16), int(o["alias"], 16)) not in add_set:
                problems.append("override %s.%s: its alias is not an adds row" % (o["type"], o["name"]))
            if (int(o["type"], 16), int(o["name"], 16)) in add_set:
                problems.append("override %s.%s: the stock key is also an adds row" % (o["type"], o["name"]))
            if int(o["type"], 16) in {rad_hash(t) for t in TEXTURE_PACKFILE_TYPES}:
                problems.append("override %s.%s: a texture packfile cannot ship under a stock name" % (o["type"], o["name"]))

        redirects = manifest["config_redirects"]
        if len(redirects) > MAX_CONFIG_REDIRECTS or [r["key"] for r in redirects] != sorted(r["key"] for r in redirects):
            problems.append("config_redirects too many or not sorted")
        for r in redirects:
            if r["alias"] == r["key"] or int(r["alias"], 16) not in {n for _, n in add_set}:
                problems.append("config redirect %s -> %s does not point at an adds row" % (r["key"], r["alias"]))

        for s in manifest["scripts"]:
            dll = "overlay/scripts/%s.dll" % s["asset"]
            if s.get("kind") == "program":
                program = "overlay/scripts/%s.ecsp" % s["asset"]
                if program not in names or dll in names or set(s) != {"asset", "kind", "sha256"}:
                    problems.append("script row malformed: " + s["asset"])
                elif hashlib.sha256(z.read(program)).hexdigest() != s["sha256"]:
                    problems.append("script sha256 mismatch: " + s["asset"])
                continue
            if "kind" in s:
                if s["kind"] != "game" or dll in names or len(s["source"]) != 16 or len(s["sha256"]) != 64:
                    problems.append("script row malformed: " + s["asset"])
                continue
            if dll not in names or s["role"] not in ("add", "override"):
                problems.append("script row malformed: " + s["asset"])
            elif hashlib.sha256(z.read(dll)).hexdigest() != s["sha256"]:
                problems.append("script sha256 mismatch: " + s["asset"])

        if adds["rows"] and not problems:
            try:
                found = kfclvl_refs.check_refs(z, manifest, keys, reference_ids)
            except (ValueError, KeyError, struct.error, zstd.ZstdError) as e:
                found = (["the package's level resources cannot be read: %s" % e], [], [])
            problems += found[0]
            warnings, notes = found[1], found[2]
    methods = sorted({i.compress_type for i in infos})
    print("%s %s: %d members, methods %s, adds=%d overrides=%d redirects=%d scripts=%d replaces_stock=%s" % (
        "OK  " if not problems else "FAIL", path, len(infos), methods, len(adds["rows"]), len(manifest["overrides"]),
        len(manifest["config_redirects"]), len(manifest["scripts"]), manifest["replaces_stock"]))
    for p in problems:
        print("     " + p)
    for w in warnings:
        print("     warning: " + w)
    for n in notes:
        print("     " + n)
    return not problems


if __name__ == "__main__":
    args = sys.argv[1:]
    if args[:1] == ["--self-test"]:
        corpus = args[1] if len(args) > 1 else os.environ.get("ECHO_CORPUS", "")
        sys.exit(1 if kfclvl_refs.model_rows_self_test(corpus) else 0)
    reference = None
    if "--reference" in args:
        at = args.index("--reference")
        if at + 1 >= len(args):
            sys.exit("--reference needs a .kfclvl")
        reference = args.pop(at + 1)
        args.pop(at)
    levels = roster_hashes()
    keys = kfclvl_refs.KeyTable(rad_hash)
    reference_ids = kfclvl_refs.reference_nodeids(reference, keys) if reference else frozenset()
    ok = all([check(p, levels, keys, reference_ids) for p in args])
    sys.exit(0 if ok and args else 1)
