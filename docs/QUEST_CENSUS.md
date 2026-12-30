# Quest format census

`tools/quest_census.py` compares the Quest (Android) stock corpus with the PC (Win10) corpus type by type and
classifies every type for the Quest export (QUEST_PLAN rev 1, packet Q0). It reads both extracts and both raw
manifest folders read-only, needs only the standard library (Python 3.14 for `compression.zstd`), and runs with
`python -I`.

```
python -I tools/quest_census.py --pc <PC extract> --quest <Quest extract> ^
    --pc-manifests <PC rad15\win10\manifests> --quest-manifests <Quest rad15\android\manifests> [--out <dir>]
python -I tools/quest_census.py --self-test
```

`--pc` and `--quest` take an extract folder (the parent of the 16-hex bucket folders) or one bucket, and default to
`ECHO_CORPUS` and `ECHO_QUEST_CORPUS`. A run over the full corpora takes about five minutes on one core.

## Outputs (never committed)

Every table describes the game's files, so the tool writes them to `%LOCALAPPDATA%\EchoConstruct\cache\quest`
(or `--out`, which may not lie inside a corpus) and `tools/package/game_derived.txt` excludes `data/quest/**` from
the public repository. The make_public_repo self-test plants `data/quest/twins.tsv` and fails if it is published.

| File | What it holds |
|---|---|
| `roster.tsv` | per type: files on each platform, name twins, identical / same-size-different / size-different twins, class, owner packet, note |
| `layout_probe.tsv` | per type with Quest files: the PC layout model, the verdict on the Quest files, and whether each built-in mutant was caught |
| `field_diff.tsv` | per differing kind: where grown files insert bytes, which words change (record-relative in a component table), the XOR patterns |
| `texture_formats.tsv` | texture sidecar payload against the PC DDS header (PC/Quest size ratio, Quest bits per full-chain texel); CPU-header word pairs |
| `levels.tsv` | per Quest level: the PC level it stands for, the level-keyed tables on each side, how many are identical |
| `hash_rule.tsv` | per type: `rad_hash(<name>Win10)` and `rad_hash(<name>Android)` (sidecars `rad_hash(<name><platform>gpu)`) and whether each occurs in the raw, decompressed manifest |
| `libr15_check.txt` | NOT-RUN while the libr15 reference is unreachable |
| `summary.txt` | class counts, hash-rule failures, the zero-twin types and the known gaps |

## Classes

| Class | Rule |
|---|---|
| E1 | PC files, no Quest files. E0 (engine-absent) cannot be told apart until `libr15_check` runs |
| L | every name twin byte-identical, and the layout probe does not fail |
| L-provisional | zero twins and the layout probe passes; stays provisional until `libr15_check` confirms struct sizes |
| T | twins differ and a transform packet owns the kind (Q4 textures, Q6 materials, Q7 scripts, Q8 small diffs) |
| S | twins differ and the editor only carries stock rows (shadersets, standalone shaders, sound banks, animation sets, archives) |
| LAYOUT_UNPROVEN | the probe failed, or a zero-twin type has no PC model to probe with; a known gap |
| GAP | twins differ and no packet owns the kind, or a type exists only on Quest; a known gap |

## The layout probe

Component tables share one container: a 56-byte header with the record bytes at +8 and the record count at +40.
From every PC file of a type the probe learns the record stride, the header words all PC files agree on, whether
bytes follow the records, and a class per record word (zero, small integer, -1, finite float, NaN/Inf, other), plus
the 8-byte columns whose PC values resolve as resource names (the PC file roster or `symbol_pool.txt`). A Quest file
fails when its stride or a fixed header word differs, when it has trailing bytes PC never has, when more than 1% of
its non-zero words fall in a class the PC column never holds, or when a PC name column (90%+ resolving) resolves
under 50% against the Quest roster. The bars were fixed before the first measurement.

A byte-preserving round trip cannot fail on a flipped byte (QUEST_AUDIT A1), so each probed type also runs three
mutants on its own Quest files and records whether each was caught: every record padded by 4 bytes (stride), every
record's words rotated by one (field order), and the PC files of another type with the same stride (foreign layout).
A type that passes while missing the field-order mutant is marked weak in its note.

Limits: the probe models component tables only; other zero-twin resource types get no model and stay
LAYOUT_UNPROVEN. Two float columns swapped with each other are invisible to the class profile. Column statistics
use at most 2,000 records per type.

## Self-test

`--self-test` builds a synthetic corpus (a zero-twin component table, identical twins, a material twin with an
appended field, a PC-only type, synthetic manifests) and runs the whole census on it, then on five mutated copies:
a stride shift, a field-order shift, a foreign-layout table fed as the Quest file, a manifest missing a type hash, and
a differing twin of an unowned kind. Each must be refused. `--self-test-disable stride|columns|hashrule` switches a
check off, and the self-test must then fail; `tools/run_tests.ps1` runs the self-test and the columns-off variant in
its preflight.
