# Scripting: the lift and verify loop

One lifting round implements several kinds, then verifies them together. Commands run from the worktree, with
`O = mod_load.exe --lift-oracle <corpus> tools/script-harness/catalog data/script_exit_pins.tsv`:

1. Build only `mod_load`. A lift file rebuilds in 5 to 10 s.
2. Incremental census: `O <scratch>\census --jobs 6 --census-cache <cache-dir> --recheck 5 --out census.tsv`. It must
   stay at 182 equivalent and 0 differing (or better), with no verdict change against the last census TSV.
   - A verdict is cached under the generated C++, the stock container, the lifted graph text, the flow facts the
     differential reads, the catalogue and exit pins, the MSVC version and a fingerprint of the oracle's own sources
     (`cmake/oracle_fingerprint.cmake`). The lift, flow-fact, import and codegen TUs are not in that fingerprint, so a
     lift change re-judges only the scripts whose graph or C++ changed. Any other change to mod_load's sources
     re-judges everything.
   - `--recheck 5` judges about 5% of the cache hits again and fails the run on any disagreement
     (`CACHE-MISMATCH`). Delete the cache directory whenever you like; the next run rebuilds it.
   - The shards take scripts from one queue, biggest first.
3. A kind's must-fail, with no rebuild: `O <scratch>\off --only <host> --lift-off <kind>`. It passes only if the host
   is equivalent with every kind on and is not equivalent with the kind off. It returns 3 (`SKIP (no site)`) if the
   kind never fired on that host. A kind is a flow recognizer kind (FUNCALL, VARWRITE_STRING, ...) or a rule switch in
   `src/scripting/lift_switches.cpp`. A new rule gets its switch there: one `lift_kind_off("<name>")` at the rule.
   On a full census, `--lift-off` shows which verdicts depend on the kind.
4. Graph mutants as one batch: `O <scratch>\mut --only <host> --mutate a,b,c --jobs 4 --census-cache <cache-dir>`.
   Each mutant runs as its own child in its own work directory. The batch passes only if every mutant is caught.
5. Run `tools\run_tests.ps1 -Changed`.

Run a census with no cache before a release candidate.
