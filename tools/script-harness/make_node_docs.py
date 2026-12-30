"""Authoring aid for data/scripts/node_docs: reports how the category rules place the catalogue's node
classes, which F9 family types still lack a written doc, and prints a docs.tsv row to fill in for a type.
The row's pin lines are left empty: `node_docs_tests --ports TYPE ...` prints the type's live pins to write
them against (the bind-port table misses expression and intrinsic pins).

usage: python tools/script-harness/make_node_docs.py [--uncovered N] [--stub TYPE ...]

node_docs_tests is the check; this tool only helps write rows that pass it.
"""
import csv
import os
import re
import sys
from collections import Counter

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CATALOG = os.path.join(ROOT, "tools", "script-harness", "catalog")
DOCS = os.path.join(ROOT, "data", "scripts", "node_docs")
FAMILIES = os.path.join(ROOT, "data", "scripts", "f9_families.tsv")

# Same split as node_docs.cpp's name_words.
WORD = re.compile(r"[A-Z]?[a-z]+[0-9]*|[A-Z]+[0-9]*(?![a-z])|[0-9]+")


def rows(path):
    with open(path, newline="", encoding="utf-8") as f:
        lines = [line for line in f if not line.startswith("#")]
    return list(csv.DictReader(lines, delimiter="\t"))


def name_words(name):
    return [w.lower() for w in WORD.findall(name)]


def category(name, rules):
    words = name_words(name)
    for rule in rules:
        for want in rule["words"].split(","):
            if any(w.startswith(want[:-1]) if want.endswith("*") else w == want for w in words):
                return rule["category"]
    return "Other"


def main(argv):
    rules = rows(os.path.join(DOCS, "categories.tsv"))
    written = {r["type"]: r for r in rows(os.path.join(DOCS, "docs.tsv"))}
    classes = [r["name"] for r in rows(os.path.join(CATALOG, "SCRIPT_TYPE_CATALOG.tsv"))]

    placed = Counter()
    uncovered = []
    for name in classes:
        cat = written[name]["category"] if name in written and written[name]["category"] else category(name, rules)
        placed[cat] += 1
        if cat == "Other":
            uncovered.append(name)
    print(f"{len(classes)} game classes; Other {placed['Other']} ({100.0 * placed['Other'] / len(classes):.1f}%)")
    for cat, n in placed.most_common():
        print(f"  {n:5d}  {cat}")

    families = rows(FAMILIES)
    missing = sorted({r["type"] for r in families} - set(written))
    print(f"F9 family types without a written doc: {len(missing)}" + (": " + " ".join(missing) if missing else ""))

    if "--uncovered" in argv:
        n = int(argv[argv.index("--uncovered") + 1])
        print("Other:", " ".join(uncovered[:n]))

    if "--stub" in argv:
        for name in argv[argv.index("--stub") + 1:]:
            print("\t".join([name, category(name, rules), "", "", ""]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
