"""Registration check for authored script rows in a .kfclvl: each graph's CScriptCRWin10 row must carry the
registration the level's stock rows carry (the modal lookup_flags, component_flags, actorid, numpooled and
maxadditionalstates over the rows that are not the graphs'). A row that differs, for instance one with
DisableComponentOnInit (component_flags bit 0), is loaded but never starts its graph.

usage: script_rows.py <map.kfclvl> <script asset hex>...
Prints one ROW line per asset and exits 1 when any asset has no row or a row that differs.
"""
import json
import struct
import sys
import zipfile
from collections import Counter

import check_kfclvl
import kfclvl_refs

RECORD = 720   # SScriptCD::SProperties
DESCRIPTOR = 56
REGISTRATION = (("actorid", 16, "<H"), ("numpooled", 18, "<H"), ("lookup_flags", 20, "<I"),
                ("component_flags", 24, "<I"), ("maxadditionalstates", 40, "<I"))


def script_records(path):
    with zipfile.ZipFile(path) as z:
        manifest = json.loads(z.read("manifest.json").decode("utf-8"))
        package = kfclvl_refs.Package(z, manifest["adds"]["package"])
        table = (check_kfclvl.rad_hash("CScriptCRWin10"), int(manifest["level_hash"], 16))
        if table not in package.entries:
            raise ValueError("the map's own level has no CScriptCRWin10 table")
        data = package.read(table)
    count, = struct.unpack_from("<Q", data, 48)
    if DESCRIPTOR + RECORD * count > len(data):
        raise ValueError("CScriptCRWin10 is shorter than its %d records" % count)
    records = []
    for i in range(count):
        at = DESCRIPTOR + RECORD * i
        owner, = struct.unpack_from("<Q", data, at + 8)
        asset, = struct.unpack_from("<Q", data, at + 32)
        registration = tuple(struct.unpack_from(fmt, data, at + off)[0] for _, off, fmt in REGISTRATION)
        records.append((owner, asset, registration))
    return records


def describe(registration):
    return " ".join("%s=0x%X" % (name, value) for (name, _, _), value in zip(REGISTRATION, registration))


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    authored = {int(a, 16) for a in argv[2:]}
    records = script_records(argv[1])
    stock = Counter(r for _, asset, r in records if asset not in authored)
    if not stock:
        print("FAIL the level has no stock script rows to compare with")
        return 1
    modal, modal_count = stock.most_common(1)[0]
    print("STOCK %d rows; modal registration %s on %d" % (sum(stock.values()), describe(modal), modal_count))
    failed = False
    for asset in sorted(authored):
        rows = [(owner, r) for owner, a, r in records if a == asset]
        if not rows:
            print("ROW %016X FAIL no CScriptCRWin10 row names it" % asset)
            failed = True
        for owner, registration in rows:
            same = registration == modal
            failed |= not same
            print("ROW %016X owner %016X %s %s" % (asset, owner, describe(registration), "OK" if same else "FAIL differs from stock"))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
