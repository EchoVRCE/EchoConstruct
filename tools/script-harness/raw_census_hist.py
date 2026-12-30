import sys, collections, re
rows = [l.rstrip("\n").split("\t") for l in open(sys.argv[1], encoding="utf-8")][1:]

def reason_class(why):
    why = re.sub(r"0x[0-9a-f]+", "X", why)
    why = re.sub(r"\b[0-9a-f]{16}\b", "H", why)
    why = re.sub(r"'[^']*'", lambda m: m.group(0) if m.group(0) in ("'listen.event'", "'entry.initialize'", "'ccactor'") else "'P'", why)
    why = re.sub(r"\d+", "N", why)
    return why[:110]

by_type = collections.Counter()
by_type_scripts = collections.defaultdict(set)
by_reason = collections.Counter()
by_reason_scripts = collections.defaultdict(set)
for asset, typ, why in rows:
    if why.startswith("root body"):
        by_reason[why] += 1
        by_reason_scripts[why].add(asset)
        continue
    by_type[typ or "?"] += 1
    by_type_scripts[typ or "?"].add(asset)
    rc = reason_class(why)
    by_reason[rc] += 1
    by_reason_scripts[rc].add(asset)
print("scripts with raw rows:", len({r[0] for r in rows}))
print("== Raw node reasons by node type (rows, scripts)")
for t, n in by_type.most_common(25):
    print(f"{n:6} {len(by_type_scripts[t]):4}  {t}")
print("== by reason class (rows, scripts)")
for t, n in by_reason.most_common(30):
    print(f"{n:6} {len(by_reason_scripts[t]):4}  {t}")
