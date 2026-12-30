#!/usr/bin/env python3
"""Counts the engine's "set to Auto" parent warnings after a test map's level load (FROMSCRATCH plan F6, §4.2a).

    autoline_count.py <game.log> <map name> (--at-least N | --at-most N)

CTransformCS::ComponentTransformAttachInit logs one line per actor whose parent type is Auto (below 2),
whose node it finds in a node graph, and whose graph parent is not an actor with a transform. Every session logs 7 of them while 0x43934C379CF1E366 loads, before the
test map (r14_glb_global_root in the roster; the plan calls it r14_glb_global_mp). Only the lines after
"[LEVELLOAD] Loading level '<rad_hash(map)>'" count. An optional diagnostic (tools/echo_play/batches/K3B_autoline.tsv:
the carried map logs 0), not a gate: an actor whose node is in no graph is skipped silently, so
omitted gun nodes log 0 as well and the count cannot tell them from carried ones.
Exit 0 on PASS, 1 on FAIL, 2 when the log never loads the map.
"""

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from check_kfclvl import rad_hash  # noqa: E402

AUTO_LINES = (
    "has parent set to Auto but parent in Maya does not have an ncaTransform",
    "set to Auto must be an actor with an ncaTransform",
)


def count(lines, map_name):
    load = "[LEVELLOAD] Loading level '0x%016X'" % rad_hash(map_name)
    start = None
    for i, line in enumerate(lines):
        if load.lower() in line.lower():
            start = i
    if start is None:
        return None
    before = sum(1 for line in lines[:start] if any(t in line for t in AUTO_LINES))
    after = [line for line in lines[start + 1:] if any(t in line for t in AUTO_LINES)]
    return before, after


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("log")
    parser.add_argument("map")
    bound = parser.add_mutually_exclusive_group(required=True)
    bound.add_argument("--at-least", type=int)
    bound.add_argument("--at-most", type=int)
    args = parser.parse_args()

    with open(args.log, encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()
    counted = count(lines, args.map)
    if counted is None:
        print("FAIL  %s: the log never loads '%s' (0x%016X)" % (args.log, args.map, rad_hash(args.map)))
        return 2
    before, after = counted
    if args.at_least is not None:
        ok = len(after) >= args.at_least
        rule = ">= %d" % args.at_least
    else:
        ok = len(after) <= args.at_most
        rule = "<= %d" % args.at_most
    print("%s  %s: %d Auto lines after the map's level load (%s); %d before it (baseline: 7 from r14_glb_global_root)"
          % ("PASS" if ok else "FAIL", args.map, len(after), rule, before))
    for line in after[:5]:
        print("      " + line.strip())
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
