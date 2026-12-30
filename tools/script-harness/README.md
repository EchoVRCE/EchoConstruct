# script-harness

The scripting lane's measurement harness. Drives `src/scripting`'s graph model, stage-2 lifter,
stage-3 assembly, validator, exit-table emitter, emit gate and frozen-contract bridge over all 567
shipped scripts, then runs the ablations and the guard provocations.

```
tools\build.ps1 -Target script_harness
build\script_harness.exe <recon root> <output tsv> <StreamingScriptWin10 dir>
```

- `argv[1]` — the recon root. Reads `script_lift/graphs/*.json` and `script_data_edges/graphs/*.json`,
  the FREEZE-B spikes' per-script fact files.
- `argv[2]` — where the measurement record is written. `SCRIPT_LANE_MEASUREMENTS.tsv` is that record,
  checked in, and it is the artifact every number the lane publishes comes from.
- `argv[3]` — the shipped `StreamingScriptWin10` container directory. This drives STAGE 2: the
  product's own container, PE and PDB readers and its `next_node` symbolic lifter, over the real
  DLLs, and compares the table it produces against the reference lifter's entry for entry. Omit it
  and that section reports NOT-RUN rather than passing vacuously.

Exit codes: `0` every oracle green and every guard admissible · `1` an oracle failed, a stage-2
control failed, or a guard was inadmissible (fired on fewer cases than its population, or its
accept-control failed) · `2` NOT-RUN, the recon fact files are not where `argv[1]` says.

## Code generation differential (`mod_load --literals`)

Lifts every shipped script, generates and compiles its C++ and runs our DLL beside the stock one on a fake
engine, comparing every node record.

```
tools\build.ps1 -Target mod_load
build\mod_load.exe --literals <corpus>\48037dc70b0ecab2 recon tools\script-harness\catalog <work> --all ^
    --expect data\scripts\roundtrip_status.tsv
```

The gate (exit 0, `S2+S3+S4 DIFFERENTIAL = 0`) is: nothing that lifts differs (whole scripts, writer probe,
operator probe), 12/12 ablations caught, and the scripts identical now are exactly the ones
`data/scripts/roundtrip_status.tsv` lists as `script=identical`. It does not wait for the whole corpus to lift;
a refused script is reported by name and first refusal, never failed. When a lift change makes a new script
identical, the run fails as `NEWLY IDENTICAL`: regenerate the table with `--status data\scripts\roundtrip_status.tsv`
and commit it. `--status` and `--expect` may name the same file. About 90 s. Env: `MODLOAD_REFUSALS=1`,
`MODLOAD_DUMP_NODES=1`, `MODLOAD_DUMP_OPS=1`.

## Regenerating the lift facts (dev-only)

The Python under `recon/` is research tooling, not product and not run by any gate. It rewrites the checked-in
fact files the harness reads. Each script is single-process and streams the corpus. Run in this order from the
repo root, then rerun the differential and regenerate the status table:

1. `python recon/script_flow/flow_facts.py` (flow facts; its corpus path is hard-coded at the top).
2. `python recon/script_data_edges/lift_all.py --json` (data edges, ~2 min). It rewrites every graph's
   `summary`; restore files whose other content is unchanged.
3. `python recon/script_data_edges/oplift.py` (operator roots, ~60 s).
4. `python recon/script_expr/expr_inputs.py` (writes `tools/script-harness/catalog/EXPRESSION_INPUTS.tsv`).
