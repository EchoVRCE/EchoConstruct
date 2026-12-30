# Combat level scripts: how Fission and Gauss load their sublevels

Interoperability notes on the level scripts of the four combat maps, written for the "copy of a game level"
feature (New Map > Copy refuses Fission and Gauss today because their level scripts cannot be rebuilt). They
contain no game data. Script assets and level names are the ones already in `registry/level_script_streams.tsv`;
node ids are the ids the corpus readers print.

Source: static reads of the stock PC script DLLs (the node bodies, where each node writes its port values), done
for a port of the combat maps to another build of the game. The load stages were then watched in play on that
build: the stage-1 loads of both maps were seen in play there. "Inferred" marks what was read but not run.

| level | level script | sublevels it names |
|---|---|---|
| mpl_combat_dyson | e9a57ec3de8f10ac | celebration rooms only |
| mpl_combat_combustion | 7c461983e8f8979c | celebration rooms only |
| mpl_combat_fission | ec45140bac45242c | cargobay, climax, pantheon, prologue, celebration rooms |
| mpl_combat_gauss | e9a57ec0c6890cb1 | section01a, section01b, section02, section03, celebration rooms |

Celebration rooms = mpl_combat_celebration_room_blue / _orange.

## The mechanism

- A level script turns sublevels on and off only with LOADLEVELNODE. There is no separate "enable level" node
  in either script. A node carries a whole set: up to 14 `levels.N.levelname` / `levels.N.startdisabled`
  entries, `levels.used`, `waitonload`, `waitonactiveonly` and `channel` (the port names in
  `tools/script-harness/catalog/DLL_BIND_PORTS.tsv`).
- Fission and Gauss always list all 7 levels (main, four sections, two rooms) and change only which ones are
  `startdisabled`. Re-running a node with a different set is how the script moves from one stage to the next.
- Fission's constant sets all have `levels.used` = 7, `waitonload` = 1 and `channel` = 1 (Gauss's constant
  sets read the same way). With `waitonload` set, the script thread waits on that node until the set has loaded.
- The main level and the sections stream from the level's own package. The celebration rooms belong to
  r14_glb_global_mp but are named in these sets, so a copy must ship its own rooms (as
  `tools/level_script_streams.py` already says).
- A copy that renames levels must rename every `levels.N.levelname` in every LOADLEVELNODE. The names are
  always constants; in a few nodes only `startdisabled` is computed at run time (below).

## Fission (ec45140bac45242c)

"On" = in the set with `startdisabled` 0; the rest of the 7 levels are in the set with `startdisabled` 1.

| node | runs on | on |
|---|---|---|
| 2076d3d2 | Initialize | none (all 7 disabled) |
| 48c008fe | autorun (stage 1) | main, cargobay, pantheon, prologue |
| 60192d5f | checkpoint_1_reached_load_immediate | main + all four sections |
| a05be6db | checkpoint 1 reached, after a gate (stage 2) | main, cargobay, climax, pantheon |
| 2da4d4b6 | checkpoint 2 reached, after a gate (stage 3) | main, climax, pantheon |
| 2c2ae4f6 | checkpoint_2_reached_load_immediate | transition set (not decoded cleanly here) |
| 8546c2db / 9b7f4200 | nevt_game_restart | main, cargobay, pantheon, prologue + the blue or the orange room (by winner) |
| 4957b000 / c882d613 | nevt_round_restart | main + sections; rooms computed (below) |
| c7cde11e c2f3c3d3 f7e1e462 cf9c1bc7 70e46e1d d3eec0c6 | the GameOver function | end-of-match sets, one per winner x stage |

- Stage-1 path: autorun clears MATCH_OVER, sets levels_loading = 1, checks R15NETGAMEEXPRESSION `gameover` is
  false and the net int level_load_progression_state is < 1, runs 48c008fe, waits 0.1 s, clears
  levels_loading, waits 0.1 s. It reads no event, no other script and no external value.
- If level_load_progression_state is already >= 1 at autorun (a late joiner), the script goes to the
  checkpoint 1 or checkpoint 2 sets instead (state < 3 picks checkpoint 1).
- Computed sets: the two round-restart nodes take the rooms' `startdisabled` from the script's own flags.
  The blue room is on only when blue_win is set and orange_win is not; orange mirrors it. A rebuild has to feed
  `startdisabled` from those flags, not from constants.
- Gates: the stage-2 and stage-3 loads wait on ExternalScriptRealExpression gates (for stage 3: two reals each
  > 0.98, or MATCH_OVER; for the round restart: a real within 1e-4 of 1.0). The reals are published by the
  script's own SendEvent pairs; their names occur only in this script, so they are probably net script
  variables kept in step on every peer (inferred).
- External calls (payload): set_autodrive true / false on checkpoint 1 reached / passed; pause true / false on
  checkpoint 2 reached / door opened; set_defender_prep_period(false) and force_team_ready in the
  *_checkpoint_on_start listeners. Most sit behind an isserver branch.
- String global: init writes "fission" into a 64-character string global, map_name. It is not in
  `data/scripts/schemas.tsv` (which lists only the four flags). No node in any of the 567 stock scripts reads
  it; the one by-name map_name read elsewhere (ExternalScriptStringExpression) points at a different script's
  actor (inferred). It looks unused, but a faithful rebuild should keep it.

## Gauss (e9a57ec0c6890cb1)

| node | runs on | on |
|---|---|---|
| f59bb927 | Initialize | none (all 7 disabled) |
| c1448068 | autorun (stage 1) | main, section01a, section01b |
| 8d89d3cb | debug_force_all_levels_loaded set | main + all four sections |
| 2d7ee5b4 | stage change | `startdisabled` computed from two LEVELLOADEDEXPRESSION outputs |
| 42a162b3 | stage change | section02, section03 |
| 62549a29 / de6eb65b | nevt_to_all_team_room_wait_enter | the stage-1 set again |
| b719d525 | force_load_all | all sections (inferred from the event name) |
| 0c46d9fb 00bdb633 051afdec 5a3106ec 2d9ec8a5 e12bd227 ba7f172b | restart / win variants | with the blue or the orange room |

- Stage-1 path: autorun reads the debug_enabled flag, clears levels_loading, reads
  debug_force_all_levels_loaded (if set, 8d89d3cb instead), checks `gameover` and
  level_load_progression_state < 1, then runs c1448068.
- 15 LOADLEVELNODEs in all; 14 carry constant sets.
- Six external calls set the payload's speed per section (payload script adf5c8a958dbf153): payload_set_speed
  with `set_new` = true and `new_speed` from an R15NETBALANCEQUERYEXPRESSION, on the section speed-update and
  mid-section events. A rebuild has to carry an external-call argument wired from an expression output.
- One CreateActivityNotice is debug-only (the debug toggle path).
- String global: init writes "gauss" into map_name, same pattern as Fission.

## Dyson and Combustion

Both level scripts are small (about 30 nodes): one LOADLEVELNODE chain for the main level and the rooms, a net
int and the `gameover` check: the same stage-1 shape without sections (inferred from their node classes; not
read node by node).

## What a rebuild of Fission or Gauss needs, in short

1. Every LOADLEVELNODE with its full 7-entry set, `used`, `waitonload` and `channel` emitted from constants.
2. The computed `startdisabled` entries: Fission's round-restart rooms (from blue_win / orange_win) and Gauss's
   2d7ee5b4 (from LEVELLOADEDEXPRESSION outputs).
3. External calls with expression-fed arguments (Gauss payload speed) and the ExternalScriptRealExpression gates.
4. The map_name string global.

## Not proven

- Which node or channel makes this editor's code generator refuse each script
  (`data/scripts/roundtrip_status.tsv`: NO_SCHEMA for Fission, UNSUPPORTED_CHANNEL for Gauss) is not settled
  by these notes.
- The two "Scriptnode can't find" warnings on combat levels: not traced to these scripts.
- Fission's checkpoint-2 transition set (2c2ae4f6) and the order of Gauss's later stage changes were read from
  code, not watched in play.
