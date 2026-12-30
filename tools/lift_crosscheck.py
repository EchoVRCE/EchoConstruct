"""Cross-check script lifters' exit tables, script by script.

    python tools/lift_crosscheck.py diff   <a.tsv> <b.tsv> <out.tsv> [--names a,b]
    python tools/lift_crosscheck.py digest <a.tsv> <out.tsv>
    python tools/lift_crosscheck.py verify <a.tsv> <table.tsv>

Inputs use lift_dump's row form (tools/script-harness/liftdump/main.cpp), hex without 0x:
    S <asset> ok|refused ...    E <asset> <from> <pin> <to>    D <asset> <from> <to>    N <asset> <node>
A lifter with no separate default-exit row may write its "any pin" edge as E with pin fffffffffffffffe; it is
read as a D row.

diff    one row per asset: verdict, rows both / only-a / only-b, the first differing rows. Exit 0 (a report).
digest  one row per asset: status, edge and default counts, PDB node count, sha256 of the sorted rows.
verify  re-lifts nothing: compares a fresh lift_dump file with a digest table. Exit 1 on any asset whose
        status or digest moved, so a lifter change that alters a stock table is caught without the
        reference graphs.
"""
import collections
import hashlib
import sys

PIN_ANY = "fffffffffffffffe"


def load(path):
    st = {}
    e, d, n = collections.defaultdict(set), collections.defaultdict(set), collections.defaultdict(set)
    for line in open(path, encoding="utf-8"):
        f = line.rstrip("\r\n").split("\t")
        if len(f) < 3 or f[0].startswith("#"):
            continue
        k, a = f[0], f[1].lower()
        if k == "S":
            st[a] = "ok" if f[2] == "ok" else "refused:" + (f[3] if len(f) > 3 else "")
        elif k == "E" and len(f) >= 5:
            if f[3] == PIN_ANY:
                d[a].add((f[2], f[4]))
            else:
                e[a].add((f[2], f[3], f[4]))
        elif k == "D" and len(f) >= 4:
            d[a].add((f[2], f[3]))
        elif k == "N":
            n[a].add(f[2])
    return st, e, d, n


def digest(e, d):
    h = hashlib.sha256()
    for r in sorted(e):
        h.update(("E %s %s %s\n" % r).encode())
    for r in sorted(d):
        h.update(("D %s %s\n" % r).encode())
    return h.hexdigest()


def fmt(rows, k=3):
    rows = sorted(rows)
    return ";".join("/".join(r) for r in rows[:k]) + (";..." if len(rows) > k else "")


def cmd_diff(a_path, b_path, out_path, an, bn):
    sa, ea, da, _ = load(a_path)
    sb, eb, db, _ = load(b_path)
    tally = collections.Counter()
    with open(out_path, "w", encoding="utf-8", newline="\n") as out:
        out.write("\t".join(["asset", "verdict", an + "_status", bn + "_status", "edges_both", "edges_only_" + an,
                             "edges_only_" + bn, "defaults_both", "defaults_only_" + an, "defaults_only_" + bn,
                             "example_only_" + an, "example_only_" + bn]) + "\n")
        for a in sorted(set(sa) | set(sb)):
            A, B = sa.get(a, "absent"), sb.get(a, "absent")
            e1, e2, d1, d2 = ea[a], eb[a], da[a], db[a]
            if A != "ok" or B != "ok":
                v = "not_both_lifted"
            elif e1 == e2 and d1 == d2:
                v = "identical"
            else:
                v = "differs"
            tally[v] += 1
            only1 = (e1 - e2) | {(f, "*", t) for f, t in d1 - d2}
            only2 = (e2 - e1) | {(f, "*", t) for f, t in d2 - d1}
            out.write("\t".join(map(str, [a, v, A, B, len(e1 & e2), len(e1 - e2), len(e2 - e1), len(d1 & d2),
                                          len(d1 - d2), len(d2 - d1), fmt(only1), fmt(only2)])) + "\n")
    print("assets", sum(tally.values()), " ".join("%s=%d" % kv for kv in sorted(tally.items())))
    return 0


def cmd_digest(a_path, out_path):
    st, e, d, n = load(a_path)
    with open(out_path, "w", encoding="utf-8", newline="\n") as out:
        out.write("asset\tstatus\tedges\tdefaults\tpdb_nodes\trows_sha256\n")
        for a in sorted(st):
            out.write("%s\t%s\t%d\t%d\t%d\t%s\n" % (a, st[a], len(e[a]), len(d[a]), len(n[a]), digest(e[a], d[a])))
    print("assets", len(st))
    return 0


def cmd_verify(a_path, table_path):
    st, e, d, _ = load(a_path)
    want = {}
    for line in open(table_path, encoding="utf-8"):
        f = line.rstrip("\r\n").split("\t")
        if len(f) >= 6 and f[0] != "asset" and not f[0].startswith("#"):
            want[f[0]] = (f[1], f[5])
    bad = 0
    for a, (status, sha) in sorted(want.items()):
        got = (st.get(a, "absent"), digest(e[a], d[a]))
        if got != (status, sha):
            bad += 1
            print("MOVED  %s  want %s %s  got %s %s" % (a, status, sha[:16], got[0], got[1][:16]))
    extra = sorted(set(st) - set(want))
    for a in extra:
        print("NEW    %s  not in the table" % a)
    print("verify: %d assets, %d moved, %d new" % (len(want), bad, len(extra)))
    return 1 if bad or extra else 0


def main(argv):
    names = ["a", "b"]
    if "--names" in argv:
        i = argv.index("--names")
        names = argv[i + 1].split(",")
        argv = argv[:i] + argv[i + 2:]
    if len(argv) == 4 and argv[0] == "diff":
        return cmd_diff(argv[1], argv[2], argv[3], names[0], names[1])
    if len(argv) == 3 and argv[0] == "digest":
        return cmd_digest(argv[1], argv[2])
    if len(argv) == 3 and argv[0] == "verify":
        return cmd_verify(argv[1], argv[2])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
