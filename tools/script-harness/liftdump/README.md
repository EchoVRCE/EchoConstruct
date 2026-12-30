# lift_dump and the stage-2 cross-check

`lift_dump` writes the stage-2 exit table of every `StreamingScriptWin10` container in a folder as plain rows, so
a second lifter that shares no code with `src/scripting/lift.cpp` can be diffed against it.
`tools/lift_crosscheck.py` does the diff, and keeps a digest of every stock table so a later lifter change that
moves a stock row is caught without the reference graphs (`recon/script_lift/graphs` is not in the public export,
so `script_lift_tests` cannot compare anything there: it reports 0 of 32).

```
tools\build.ps1 -Target lift_dump
build\lift_dump.exe <corpus>\StreamingScriptWin10 <work>\lift_dump.tsv
python tools\lift_crosscheck.py verify <work>\lift_dump.tsv tools\script-harness\liftdump\STOCK_EXIT_DIGESTS.tsv
python tools\lift_crosscheck.py diff   <work>\lift_dump.tsv <other lifter>.tsv <work>\crosscheck.tsv --names lift_dump,other
```

Rows (tab-separated, hex without `0x`): `S` status, `E` exit-table row (from, pin, to), `D` default exit,
`N` an `execute_node_<hex>` the PDB names, `W` an `expression_<node>_<port>` the PDB names, `C` a node class
from the PDB's frame locals. A second lifter only needs to write `S` and `E` rows; an "any pin" edge written as
`E` with pin `fffffffffffffffe` is read as a `D` row.

`verify` exits 1 when any asset's status or row digest moved, or a new asset appears. It caught a single
changed target in one stock script (one `E` row edited by hand) and passes on the unmodified dump.

## Result on the stock corpus (567 scripts, game build of 2026-09)

The second lifter is a symbol-free x64 lifter written for another project. It does not read the PDB: it finds
`next_node` through the `setup_bindings` slot stores (the 35-slot table) and the `execute_graph` call closure,
then concretely evaluates it over the pin constants each node's path compares against. It reads the bare DLL
(byte-identical to the DLL inside each container, checked on all 567).

| measure | result |
|---|---|
| scripts both lifters lift | 567 / 567 (0 refusals either side) |
| exit tables identical | **567 / 567**, 123,698 rows each, 0 rows on one side only |
| default exits | 0 on both sides (no stock `next_node` has one) |
| rows keyed by a 32-bit compare | 0 |
| `lift_dump` wall time, all 567 | ~2 s (the second lifter: ~3 min on 16 processes, slowest script 19 s) |

`STOCK_EXIT_DIGESTS.tsv` holds, per asset: status, edge and default counts, the PDB's `execute_node_` count and
the sha256 of the sorted rows. Both lifters produce the same digest for every asset.

Node sets (not part of the exit table; for context):
- 1,715 exit-table endpoints across the corpus have no `execute_node_<hex>` symbol and no other PDB name. They
  are real nodes (they are targets in `next_node`). `assemble_graph` already adds every endpoint, so the graph
  keeps them; anything that takes `ScriptModule::node_ids()` alone as the instance list would drop them.
- The PDB names 21 isolated nodes (no exec edge) that the symbol-free lifter's isolated-node heuristic misses,
  and that heuristic reports 37 values that are not nodes (MSVC divide-by-constant magics such as `38e38e39`,
  `88888889`, float bit patterns). Those are errors in the second lifter, not in this one.

Node classes: 33,365 of 49,289 graph nodes (by low 32 bits) get no class from the PDB frame locals or
`data/scripts/node_classes.tsv`. A type-hash route recovers some: `setup_bindings` fetches each class's engine
function by its CSymbol64 type hash and stores it to a per-class global; static functions that read exactly one
such global are that class's methods; a node body that reaches exactly one of them has that class. Measured
against the PDB-classed nodes it agrees on 12,940 of 13,614 (95.0%). Every disagreement is an alias family:
the PDB names the wrapper (`ENABLECANVASNODE`, `DEBUGPRINTERRORNODE`, `SETMATERIALPROPERTYCOLORNODE`), the type
hash names the shared engine function (`ENABLECOMPONENTNODE`, `DEBUGPRINTNODE`, `SETMATERIALPROPERTYNODE`).
On the PDB-unclassed nodes it names 4,588 (most often `R15NETGAMEEXPRESSION`, `R15NETBALANCEQUERYEXPRESSION`,
`R15NETISDEDICATEDNODE`, `WAITAFRAMENODE`). This is a possible fallback for `Unknown node` labels, with the
alias caveat; it is not part of this change.

## The lifter fix in this branch: mixed-width compares

`Constraint` carries one 64-bit value per symbolic input. A 32-bit `cmp ecx, imm` reads only the low half, but
its pin was stored as the full value and its exclusions as full values. A later 64-bit compare of the same input
was then decided on the wrong value. `tests/script_lift_width_main.cpp` builds the smallest case:
`cmp ecx,5; je none; movabs rax,0x1_00000005; cmp rcx,rax; jne none; mov eax,0x2B; ret`. The path to `0x2B`
needs low32 != 5 and rcx == 0x1_00000005 (low half 5), so it is impossible. Before the fix the lifter returned
a clean lift with the default exit `0x100000005 -> 0x2b`. Now any input compared at both widths refuses with
`SCR.LIFT.MIXED_WIDTH_COMPARE`. The check also runs before the both-concrete shortcut, because an input pinned
by a 32-bit compare reads as concrete.

- `script_lift_width_tests`: PASS (refusal; the one-width twin still lifts to `0x100000005 -> 0x2b`; the
  64-bit accept control lifts to `(7,3) -> 0x2a`). Against the unpatched `lift.cpp` it FAILs with
  "lifted anyway: default exit 0x100000005 -> 0x2b".
- `script_lift_width_mutant` (MUSTFAIL): feeds the refusal check the one-width body; FAIL as required.
- Corpus control: `lift_dump` over all 567 before and after the fix gives byte-identical output.
