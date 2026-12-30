"""Committed data-edge graph JSON -> the canonical rows script_data_edges_tests compares.

usage: script_data_edges_rows.py <graphs dir> <out.tsv> <asset>...
Writes "<asset>\t<row>" lines, one row form per kind, as documented in data_edges.hpp.
"""
import json
import os
import sys


def c1(x):
    return "-" if x is None else str(x)


def contrib(xs):
    return "{" + ",".join(sorted(":".join(c1(e) for e in x) for x in xs)) + "}"


def src(s):
    if s[0] == "derived":
        return "derived:" + contrib(s[1])
    return ":".join(c1(e) for e in s)


def rows(d):
    out = []
    for e in d["data_edges"]:
        if e.get("kind") == "derived":
            out.append(["D", e["proc"], contrib(e["src"]), e["dst_node"], e["dst_cls"], c1(e["dst_port"]), c1(e["addr"])])
        else:
            out.append(["E", e["proc"], e["src_node"], e["src_cls"], c1(e["src_port"]), e["dst_node"], e["dst_cls"],
                        c1(e["dst_port"]), c1(e["addr"])])
    for v in d["variable_edges"]:
        out.append(["V", v["proc"], v["var"], v["dst_node"], v["dst_cls"], c1(v["dst_port"]), c1(v["addr"])] +
                   ([v["component"]] if v.get("component") else []))
    for c in d["constants"]:
        bits = c["value"] if c["kind"] == "const" else c["rdata"]
        out.append(["C", c["proc"], c["kind"], c1(bits), c["dst_node"], c["dst_cls"], c1(c["dst_port"]), c1(c["addr"])])
    for r in d["root_edges"]:
        out.append(["R", r["proc"], r["expr"], r["dst_node"], r["dst_cls"], c1(r["dst_port"]), c1(r["addr"])])
    for w in d["wired_port_edges"]:
        out.append(["W", w["proc"], w["dst_node"] or "", w["dst_port"] or "", src(w["src"])])
    for w in d["variable_writes"]:
        out.append(["X", w["proc"], w["var"], src(w["src"]), c1(w["addr"])])
    for b in d["bodies"]:
        if "err" in b:
            out.append(["B", b["proc"], "err:" + b["err"]])
            continue
        locals_ = ";".join("%s@%d:%s:%d" % (l["name"], l["off"], l["cls"], l["size"]) for l in b["locals"])
        pins = ";".join("%s=%s" % (k, b["pins"][k]) for k in sorted(b["pins"], key=int))
        out.append(["B", b["proc"], c1(b["ins"]), c1(b["blocks"]), c1(b["joins"]), locals_,
                    "/".join(c1(x) for x in b["mem"]), pins])
    return sorted("\t".join(r) for r in out)


def main():
    graphs, dst = sys.argv[1], sys.argv[2]
    with open(dst, "w", encoding="utf-8", newline="\n") as f:
        for asset in sys.argv[3:]:
            with open(os.path.join(graphs, asset + ".json"), encoding="utf-8") as g:
                d = json.load(g)
            for r in rows(d):
                f.write(asset + "\t" + r + "\n")


if __name__ == "__main__":
    main()
