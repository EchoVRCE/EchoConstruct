"""Converts echo-symbols' name table into data/echo_symbols.tsv, the editor's lower-priority name source.

    python -I tools/import_echo_symbols.py <echo-symbols checkout> [out.tsv]

echo-symbols (github.com/Dualgame/echo-symbols) publishes its data under CC0 1.0. Only data files are read; none
of its scripts run. A row is kept when Echo VR supplied the name, when it is a legacy row (no recorded game), or
when Echo VR ships the hash (data/membership/echo_vr-*.tsv) even though a Lone Echo file supplied the spelling.
Every kept row is re-hashed here, and the editor re-hashes it again on load.

Output: two '#' header lines, then `0x<16 hex>\t<name>\t<flag>` sorted by hash, where flag is `~` for an
UNCONFIRMED verdict (the id is real, the spelling unproven) and empty otherwise.
"""
import csv
import os
import sys

P = 0x95AC9329AC4BC9B5
MASK = (1 << 64) - 1


def _clmul(a, b):
    r = 0
    while b:
        if b & 1:
            r ^= a
        a <<= 1
        b >>= 1
    return r & MASK


TABLE = [_clmul(P, 2 * i) for i in range(256)]


def csymbol64(name):
    h = MASK
    for c in name.lower().encode("ascii"):
        h = ((h << 8) & MASK) ^ TABLE[h >> 56] ^ c
    return h


def read_tsv(path):
    with open(path, encoding="utf-8", newline="") as f:
        yield from csv.DictReader(f, delimiter="\t", quoting=csv.QUOTE_NONE)


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    repo = sys.argv[1]
    out_path = sys.argv[2] if len(sys.argv) == 3 else os.path.join(os.path.dirname(__file__), "..", "data", "echo_symbols.tsv")

    echo_vr_ships = set()
    for lane in ("echo_vr-pc", "echo_vr-quest"):
        echo_vr_ships.update(row["hash"] for row in read_tsv(os.path.join(repo, "data", "membership", lane + ".tsv")))

    rows = []
    for row in read_tsv(os.path.join(repo, "data", "names.tsv")):
        game, key, name = row["source_game"], row["hash"], row["name"]
        if game not in ("echo_vr", "") and key not in echo_vr_ships:
            continue
        if not name.isascii() or not name.isprintable():
            sys.exit(f"{key}: name is not printable ASCII")
        if int(key, 16) != csymbol64(name) or key != f"0x{int(key, 16):016x}":
            sys.exit(f"{key}: '{name}' does not hash to its key")
        rows.append((int(key, 16), name, "~" if row["verdict"] == "UNCONFIRMED" else ""))

    rows.sort()
    with open(out_path, "w", encoding="ascii", newline="\n") as out:
        out.write("# echo-symbols (github.com/Dualgame/echo-symbols) data/names.tsv, data CC0 1.0. Regenerate with tools/import_echo_symbols.py.\n")
        out.write("# hash\tname\tflag (~ = UNCONFIRMED spelling)\n")
        for key, name, flag in rows:
            out.write(f"0x{key:016x}\t{name}\t{flag}\n")
    print(f"{len(rows)} rows, {sum(1 for r in rows if r[2])} unconfirmed -> {out_path}")


if __name__ == "__main__":
    main()
