"""Re-render diff (HELPER_CLASS_DESIGN 4.8): the scripts whose imported node-type multiset differs between two
`mod_load --lift-blockers ... --node-types <tsv>` runs, for example one with `--lift-off helper_table` and one without.

usage: python node_type_diff.py <base.tsv> <new.tsv> [--expect <asset,...>]

A script that imports on one side only counts as changed. Exits 0 when the changed set equals --expect (empty when
not given), 1 otherwise, 2 on bad input."""
import sys


def read(path):
    rows = {}
    with open(path, encoding='utf-8') as f:
        header = f.readline().rstrip('\r\n')
        if header != 'asset\tnode_types':
            sys.exit('%s: not a --node-types table (header %r)' % (path, header))
        for line in f:
            asset, _, types = line.rstrip('\r\n').partition('\t')
            counts = {}
            for item in filter(None, types.split(',')):
                name, _, n = item.rpartition('=')
                counts[name] = int(n)
            rows[asset] = counts
    return rows


def main(argv):
    if len(argv) not in (3, 5) or (len(argv) == 5 and argv[3] != '--expect'):
        print(__doc__)
        return 2
    base, new = read(argv[1]), read(argv[2])
    expected = set(filter(None, argv[4].lower().split(','))) if len(argv) == 5 else set()
    changed = []
    for asset in sorted(set(base) | set(new)):
        before, after = base.get(asset), new.get(asset)
        if before == after:
            continue
        if before is None or after is None:
            changed.append((asset, 'imports only in ' + ('new' if before is None else 'base')))
            continue
        delta = ['%s %+d' % (t, after.get(t, 0) - before.get(t, 0)) for t in sorted(set(before) | set(after))
                 if after.get(t, 0) != before.get(t, 0)]
        changed.append((asset, ', '.join(delta)))
    for asset, what in changed:
        print('CHANGED %s %s' % (asset, what))
    got = {asset for asset, _ in changed}
    print('NODE-TYPE DIFF: %d scripts in both, %d changed, expected %d' % (len(set(base) & set(new)), len(got), len(expected)))
    if got != expected:
        for asset in sorted(got - expected):
            print('FAIL unexpected change: %s' % asset)
        for asset in sorted(expected - got):
            print('FAIL expected change missing: %s' % asset)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
