"""One script-lift iteration in one call: build, cached census, merge, diff against the committed census.

    python -I tools/scripts/census_cycle.py <build dir> <tag> [--corpus <dir>] [--targets mod_load ...]
        [--no-build] [--jobs 4] [--recheck 5] [--only <asset>] [--no-judge-raw] [--write-census]
        [--no-dll-store] [--dll-recheck 5]

Run from the worktree root, in the foreground (a cached cycle fits the 10-minute call limit). The census goes
to <build>/scratch/cycle/<tag>, the verdict cache to <build>/ccache (shared by every tag of that build dir;
only scripts whose lifted graph, applied facts or C++ changed are judged again, and --recheck N% of the hits
are judged anyway and must agree). Prints at most 25 lines: the build result, the two counts (equivalent
including Raw parts, fully typed), cache hits and recheck mismatches, flipped verdicts, the differs queue,
the refusal-kind delta and the solo lift blockers (scripts held by exactly one blocker class, from the
census pass's own --blockers-out) against the previous cycle of this build dir.
--write-census rewrites data/scripts/lift_census.tsv from this run (do it under the landing lock), and
data/scripts/lift_verdicts.tsv, the verdicts the editor opens stock scripts by. Run it when mod_load --lift-oracle
--fingerprints reports a changed script: with the verdict cache only the changed ones are judged again.
Script DLLs come from <build>/dllstore when every input of their compile is unchanged (mod_load --dll-store): only
the build is reused, every differential runs, and --dll-recheck N% of the hits are rebuilt and must be byte-identical.
--no-dll-store builds every DLL. Shards claim scripts slowest-first by the last full cycle's census (census_last.tsv).

BATCH MODE (how every lane works): write 5 to 10 fixes or node kinds before one cycle, then read the verdict
delta as a whole. Attribute each new differ by its first diverging record (the differs-queue line, or
MODLOAD_DUMP_DIFF=1 with --only <asset>); bisect inside the batch only when that record does not name a fix.
Back out or queue just that fix and land the rest. The editor refuses any script the committed census marks
`differs` (verify_stock_lift), so a differ costs one script's editability, never correctness, and does not
hold up the batch's other gains.
"""
import argparse
import collections
import glob
import os
import re
import shutil
import subprocess
import sys
import time

COMMITTED = os.path.join('data', 'scripts', 'lift_census.tsv')
SHIPPED_VERDICTS = os.path.join('data', 'scripts', 'lift_verdicts.tsv')
CENSUS_COLUMNS = ('asset', 'verdict', 'stage', 'nodes', 'routes', 'reason', 'raw')
VCVARS = r'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
IDLE = 0x40
NO_WINDOW = 0x08000000


def run(cmd, log, timeout=590):
    with open(log, 'w', encoding='utf-8', errors='replace') as out:
        p = subprocess.run(cmd, stdout=out, stderr=subprocess.STDOUT, creationflags=IDLE | NO_WINDOW,
                           timeout=timeout, shell=isinstance(cmd, str))
    return p.returncode


def read_rows(path):
    rows = {}
    header = None
    for line in open(path, encoding='utf-8', errors='replace'):
        if line.startswith('#'):
            continue
        cols = line.rstrip('\n').split('\t')
        if header is None:
            header = cols
            continue
        cols += [''] * (len(header) - len(cols))
        if len(cols) == len(header):
            rows[cols[0]] = dict(zip(header, cols))
    return rows


def refusal_kind(reason):
    m = re.match(r'[^:]*', reason)
    return re.sub(r'\d+', 'N', m.group(0))[:70]


def solo_blockers(path):
    solo = collections.Counter()
    if os.path.exists(path):
        for row in read_rows(path).values():
            classes = [b.split('=')[0] for b in row['blockers'].split(',') if b]
            if len(classes) == 1:
                solo[classes[0]] += 1
    return solo


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build')
    ap.add_argument('tag')
    ap.add_argument('--corpus', default=r'<ECHO_ROOT>\types\echovr_clean_extract\48037dc70b0ecab2')
    ap.add_argument('--targets', nargs='+', default=['mod_load'])
    ap.add_argument('--no-build', action='store_true')
    ap.add_argument('--jobs', default='4')
    ap.add_argument('--recheck', default='5')
    ap.add_argument('--only')
    ap.add_argument('--no-judge-raw', action='store_true')
    ap.add_argument('--write-census', action='store_true')
    ap.add_argument('--no-dll-store', action='store_true')
    ap.add_argument('--dll-recheck', default='5')
    ap.add_argument('--timeout', type=int, default=590, help='seconds for the whole census run')
    a = ap.parse_args()

    cycles = os.path.join(a.build, 'scratch', 'cycle')
    work = os.path.join(cycles, a.tag)
    os.makedirs(work, exist_ok=True)
    if not a.no_build:
        t = time.time()
        rc = run('call "%s" -vcvars_ver=14.38 >nul 2>nul && ninja -C "%s" -j6 %s' % (VCVARS, a.build, ' '.join(a.targets)),
                 work + '.build.log')
        errors = [l.strip() for l in open(work + '.build.log', errors='replace') if ' error ' in l or 'FAILED' in l]
        print('build rc=%d %.0f s%s' % (rc, time.time() - t, ''.join('\n  ' + e[:200] for e in errors[:4])))
        if rc:
            return 1

    census = os.path.join(work, 'census.tsv')
    blockers = os.path.join(work, 'blockers.tsv')
    verdicts = os.path.join(work, 'verdicts.tsv')
    for old in glob.glob(os.path.join(work, 'shard_*')) + [census, blockers, verdicts]:
        if os.path.exists(old):
            os.remove(old)
    cmd = [os.path.join(a.build, 'mod_load.exe'), '--lift-oracle', a.corpus, 'tools/script-harness/catalog',
           'data/script_exit_pins.tsv', work, '--jobs', a.jobs, '--census-cache', os.path.join(a.build, 'ccache'),
           '--recheck', a.recheck, '--out', census, '--blockers-out', blockers]
    if not a.no_judge_raw:
        cmd.append('--judge-raw')
    if a.only:
        cmd += ['--only', a.only]
    elif not a.no_judge_raw:
        cmd += ['--verdicts-out', verdicts]
    if not a.no_dll_store:
        cmd += ['--dll-store', os.path.join(a.build, 'dllstore'), '--dll-recheck', a.dll_recheck]
    census_last = os.path.join(cycles, 'census_last.tsv')
    if not a.only and os.path.exists(census_last):
        cmd += ['--claim-order', census_last]
    t = time.time()
    rc = run(cmd, work + '.log', a.timeout)
    seconds = time.time() - t

    logs = [work + '.log'] + sorted(glob.glob(os.path.join(work, 'shard_*.log')))
    text = '\n'.join(open(l, encoding='utf-8', errors='replace').read() for l in logs)
    hits = rechecked = mismatched = 0
    for h, r, m in re.findall(r'CENSUS-CACHE (\d+) hits, (\d+) rechecked, (\d+) mismatched', text):
        hits, rechecked, mismatched = hits + int(h), rechecked + int(r), mismatched + int(m)
    print('census rc=%d %.0f s; cache %d hits, %d rechecked, %d mismatched' % (rc, seconds, hits, rechecked, mismatched))
    store = [0] * 5
    for counts in re.findall(r'DLL-STORE (\d+) hits, (\d+) built, (\d+) bypassed, (\d+) rechecked, (\d+) mismatched', text):
        store = [s + int(c) for s, c in zip(store, counts)]
    if not a.no_dll_store:
        print('  dll store: %d hits, %d built, %d bypassed, %d rechecked, %d mismatched' % tuple(store))
    for line in re.findall(r'(?m)^(?:LIFT-ORACLE census:|  --judge-raw:|FAIL ).*', open(work + '.log', errors='replace').read())[:3]:
        print('  ' + line.strip()[:200])

    ours = read_rows(census) if os.path.exists(census) else {}
    if not ours:
        print('no census rows: see %s.log' % work)
        return 1
    committed = read_rows(COMMITTED)
    if not a.only and rc == 0:
        shutil.copyfile(census, census_last)

    def counts(rows):
        verdicts = collections.Counter(r['verdict'] for r in rows.values())
        typed = sum(1 for r in rows.values() if r['verdict'] == 'equivalent' and not r.get('raw'))
        return 'equivalent %d (fully typed %d), differs %d, refused %d' % (
            verdicts['equivalent'], typed, verdicts['differs'], verdicts['refused'])
    print('committed: %s' % counts(committed))
    print('this run:  %s' % counts(ours))

    flips = []
    for asset in sorted(set(committed) | set(ours)):
        if a.only and asset not in ours:
            continue
        old = committed.get(asset, {}).get('verdict', '-')
        new = ours.get(asset, {}).get('verdict', '-')
        if old != new:
            flips.append('  %s %s -> %s %s' % (asset, old, new, '' if new == 'equivalent' else ours.get(asset, {}).get('reason', '')[:100]))
    print('%d flipped%s' % (len(flips), ''.join('\n' + f for f in flips[:8])))

    differs = [r for r in ours.values() if r['verdict'] == 'differs']
    for r in differs[:3]:
        print('  differs queue: %s %s' % (r['asset'], r['reason'][:120]))

    def kinds(rows):
        return collections.Counter(refusal_kind(r['reason']) for r in rows.values() if r['verdict'] == 'refused')

    delta = kinds(ours)
    delta.subtract(kinds({k: v for k, v in committed.items() if k in ours}))
    moved = [(k, n) for k, n in delta.items() if n]
    for k, n in sorted(moved, key=lambda kn: -abs(kn[1]))[:3]:
        print('  refusals %+d: %s' % (n, k))

    if not a.only and os.path.exists(blockers):
        last = os.path.join(cycles, 'blockers_last.tsv')
        now, before = solo_blockers(blockers), solo_blockers(last)
        top = sorted(now.items(), key=lambda kn: -kn[1])[:4]
        print('solo blockers: %s' % ', '.join('%s %d (%+d)' % (k[:48], n, n - before[k]) for k, n in top))
        new = [k for k in now if k not in before]
        if before and new:
            print('  newly solo: %s' % ', '.join(sorted(new)[:6]))
        shutil.copyfile(blockers, last)

    if a.write_census:
        if a.only or a.no_judge_raw or rc != 0:
            print('--write-census needs a full census that ran to its end, judged with Raw parts')
            return 1
        shutil.copyfile(verdicts, SHIPPED_VERDICTS)
        print('wrote %s' % SHIPPED_VERDICTS)
        head = [l for l in open(COMMITTED, encoding='utf-8') if l.startswith('#')]
        with open(COMMITTED, 'w', encoding='utf-8', newline='\n') as out:
            out.writelines(head)
            out.write('\t'.join(CENSUS_COLUMNS) + '\n')
            for asset in sorted(ours):
                row = dict(ours[asset])
                if row['stage'] == 'cache':
                    row['stage'] = 'compare'   # a cached verdict is a filed compare
                out.write('\t'.join(row.get(c, '') for c in CENSUS_COLUMNS) + '\n')
        print('wrote %s (%d rows)' % (COMMITTED, len(ours)))
    return 0 if rc == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
